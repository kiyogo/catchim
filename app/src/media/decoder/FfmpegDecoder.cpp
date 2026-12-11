#include "FfmpegDecoder.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace catchim::media {
namespace {

enum class Read { Frame, End, Error };

bool mediaStream(const AVStream& stream, AVMediaType type) {
    return stream.codecpar->codec_type == type &&
           !(type == AVMEDIA_TYPE_VIDEO && (stream.disposition & AV_DISPOSITION_ATTACHED_PIC));
}

bool openMediaInput(AVFormatContext*& context, const std::filesystem::path& path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) return false;
    const auto utf8 = path.u8string();
    std::string location = "file:" + std::string(utf8.begin(), utf8.end());
    AVDictionary* options = nullptr;
    av_dict_set(&options, "protocol_whitelist", "file", 0);
    av_dict_set(&options, "format_whitelist",
                "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi,wav,mp3,flac,ogg,aac,mpegts", 0);
    const auto result = avformat_open_input(&context, location.c_str(), nullptr, &options);
    av_dict_free(&options);
    return result >= 0 && avformat_find_stream_info(context, nullptr) >= 0;
}

class Decoder {
public:
    ~Decoder() {
        av_packet_free(&packet_);
        avcodec_free_context(&codec_);
        avformat_close_input(&format_);
    }

    bool open(const std::filesystem::path& path, AVMediaType type) {
        if (!openMediaInput(format_, path)) return false;
        for (unsigned i = 0; i < format_->nb_streams; ++i) {
            if (mediaStream(*format_->streams[i], type)) {
                stream_ = format_->streams[i];
                break;
            }
        }
        if (!stream_) return false;
        const auto* codec = avcodec_find_decoder(stream_->codecpar->codec_id);
        if (!codec) return false;
        codec_ = avcodec_alloc_context3(codec);
        if (!codec_ || avcodec_parameters_to_context(codec_, stream_->codecpar) < 0) return false;
        codec_->pkt_timebase = stream_->time_base;
        codec_->thread_count = type == AVMEDIA_TYPE_VIDEO ? 2 : 1;
        if (avcodec_open2(codec_, codec, nullptr) < 0) return false;
        packet_ = av_packet_alloc();
        return packet_ != nullptr;
    }

    AVRational timeBase() const { return stream_->time_base; }

    int64_t origin() const {
        // Video and embedded audio share the visible video's source zero.
        for (unsigned i = 0; i < format_->nb_streams; ++i) {
            const auto* video = format_->streams[i];
            if (mediaStream(*video, AVMEDIA_TYPE_VIDEO) && video->start_time != AV_NOPTS_VALUE) {
                return av_rescale_q(video->start_time, video->time_base, timeBase());
            }
        }
        return stream_->start_time == AV_NOPTS_VALUE ? 0 : stream_->start_time;
    }

    bool seek(int64_t pts) {
        if (av_seek_frame(format_, stream_->index, pts, AVSEEK_FLAG_BACKWARD) < 0) return false;
        avcodec_flush_buffers(codec_);
        flushing_ = false;
        return true;
    }

    Read receive(AVFrame& frame) {
        av_frame_unref(&frame);
        for (;;) {
            const int received = avcodec_receive_frame(codec_, &frame);
            if (received == 0) return Read::Frame;
            if (received == AVERROR_EOF) return Read::End;
            if (received != AVERROR(EAGAIN) || flushing_) return Read::Error;

            int demuxed;
            do {
                av_packet_unref(packet_);
                demuxed = av_read_frame(format_, packet_);
            } while (demuxed >= 0 && packet_->stream_index != stream_->index);
            if (demuxed < 0 && demuxed != AVERROR_EOF) return Read::Error;
            flushing_ = demuxed == AVERROR_EOF;
            const int sent = avcodec_send_packet(codec_, flushing_ ? nullptr : packet_);
            av_packet_unref(packet_);
            if (sent < 0) return Read::Error;
        }
    }

private:
    AVFormatContext* format_{};
    AVCodecContext* codec_{};
    AVPacket* packet_{};
    const AVStream* stream_{};
    bool flushing_{false};
};

struct FrameDeleter {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using Frame = std::unique_ptr<AVFrame, FrameDeleter>;

struct ResamplerDeleter {
    void operator()(SwrContext* resampler) const { swr_free(&resampler); }
};
using Resampler = std::unique_ptr<SwrContext, ResamplerDeleter>;

int colorMatrix(const AVFrame& frame) {
    switch (frame.colorspace) {
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
    default: return frame.width >= 1280 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    }
}

} // namespace

std::optional<FfmpegMediaInfo> probeFfmpegMedia(const std::filesystem::path& path) {
    AVFormatContext* format = nullptr;
    if (!openMediaInput(format, path)) {
        avformat_close_input(&format);
        return std::nullopt;
    }

    FfmpegMediaInfo media;
    if (format->duration > 0) media.duration = static_cast<double>(format->duration) / AV_TIME_BASE;
    for (unsigned i = 0; i < format->nb_streams; ++i) {
        auto* stream = format->streams[i];
        if (!media.hasVideo && mediaStream(*stream, AVMEDIA_TYPE_VIDEO)) {
            media.hasVideo = true;
            media.width = stream->codecpar->width;
            media.height = stream->codecpar->height;
            const auto frameRate = av_guess_frame_rate(format, stream, nullptr);
            if (frameRate.num > 0 && frameRate.den > 0) media.fps = av_q2d(frameRate);
        }
        if (mediaStream(*stream, AVMEDIA_TYPE_AUDIO)) media.hasAudio = true;
    }
    avformat_close_input(&format);
    if (!media.hasVideo && !media.hasAudio) return std::nullopt;
    return media;
}

struct FfmpegVideoReader::State {
    Decoder decoder;
    Frame current{av_frame_alloc()};
    Frame next{av_frame_alloc()};
    SwsContext* scaler{};
    bool atEnd{false};
    bool ready{false};
    bool failed{false};

    ~State() { sws_freeContext(scaler); }
};

FfmpegVideoReader::FfmpegVideoReader(std::unique_ptr<State> state) : state_(std::move(state)) {}
FfmpegVideoReader::~FfmpegVideoReader() = default;

std::unique_ptr<FfmpegVideoReader> FfmpegVideoReader::open(const std::filesystem::path& path) {
    auto state = std::make_unique<State>();
    if (!state->current || !state->next || !state->decoder.open(path, AVMEDIA_TYPE_VIDEO)) return {};
    return std::unique_ptr<FfmpegVideoReader>(new FfmpegVideoReader(std::move(state)));
}

bool FfmpegVideoReader::frame(double seconds, int previewWidth, int previewHeight, int& width, int& height,
                              std::vector<uint8_t>& rgba, int* originalWidth, int* originalHeight) {
    auto& state = *state_;
    if (state.failed || !std::isfinite(seconds) || seconds < 0 ||
        seconds > std::numeric_limits<int64_t>::max() / 2.0 / AV_TIME_BASE) return false;
    const auto tb = state.decoder.timeBase();
    const auto origin = state.decoder.origin();
    const auto delta = av_rescale_q(std::llround(seconds * AV_TIME_BASE), {1, AV_TIME_BASE}, tb);
    if (origin > std::numeric_limits<int64_t>::max() - delta) return false;
    const auto target = origin + delta;
    const auto currentPts = state.current->best_effort_timestamp;
    const auto ahead = av_rescale_q(2, {1, 1}, tb);
    if ((state.current->buf[0] && (target < currentPts || target - currentPts > ahead)) ||
        (!state.ready && delta > ahead)) {
        if (state.decoder.seek(target)) {
            av_frame_unref(state.current.get());
            av_frame_unref(state.next.get());
            state.atEnd = false;
        } else if (state.current->buf[0] && target < currentPts) {
            return false;
        }
    }
    state.ready = true;

    while (!state.atEnd && (!state.next->buf[0] || state.next->best_effort_timestamp <= target)) {
        if (state.next->buf[0]) state.current.swap(state.next);
        const auto result = state.decoder.receive(*state.next);
        if (result == Read::Error ||
            (result == Read::Frame && state.next->best_effort_timestamp == AV_NOPTS_VALUE)) {
            state.failed = true;
            return false;
        }
        state.atEnd = result == Read::End;
    }
    // Before the first presentation timestamp, hold the first picture.
    const auto* frame = state.current->buf[0] ? state.current.get() : state.next.get();
    if (!frame->buf[0] || frame->width <= 0 || frame->height <= 0) return false;

    if (originalWidth) *originalWidth = frame->width;
    if (originalHeight) *originalHeight = frame->height;
    const double scale = previewWidth > 0 && previewHeight > 0
        ? std::min({1.0, double(previewWidth) / frame->width, double(previewHeight) / frame->height})
        : 1.0;
    width = std::max(1, static_cast<int>(std::lround(frame->width * scale)));
    height = std::max(1, static_cast<int>(std::lround(frame->height * scale)));

    state.scaler = sws_getCachedContext(state.scaler, frame->width, frame->height,
        static_cast<AVPixelFormat>(frame->format), width, height, AV_PIX_FMT_RGBA,
        SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!state.scaler) return false;
    const int* matrix = sws_getCoefficients(colorMatrix(*frame));
    sws_setColorspaceDetails(state.scaler, matrix, frame->color_range == AVCOL_RANGE_JPEG,
                            matrix, 1, 0, 1 << 16, 1 << 16);
    const size_t size = static_cast<size_t>(width) * height * 4;
    rgba.resize(size + AV_INPUT_BUFFER_PADDING_SIZE);
    uint8_t* planes[4] = {rgba.data()};
    const int strides[4] = {width * 4};
    const bool ok = sws_scale(state.scaler, frame->data, frame->linesize, 0, frame->height, planes, strides) == height;
    rgba.resize(size);
    return ok;
}

std::shared_ptr<std::vector<float>> decodeFfmpegAudio(
    const std::filesystem::path& path, int rate, int channels, int64_t firstSample,
    std::optional<int64_t> sampleCount) {
    if (rate <= 0 || channels <= 0 || channels > 8 || firstSample < 0 ||
        (sampleCount && (*sampleCount <= 0 || firstSample > std::numeric_limits<int64_t>::max() - *sampleCount))) {
        return {};
    }

    Decoder decoder;
    Frame frame{av_frame_alloc()};
    if (!frame || !decoder.open(path, AVMEDIA_TYPE_AUDIO)) return {};
    const auto tb = decoder.timeBase();
    const AVRational sampleTime{1, rate};
    const auto origin = decoder.origin();
    if (firstSample > rate) {
        // Leave pre-roll for codecs with delayed decoding and for resampling.
        const auto start = av_rescale_q(firstSample - rate, sampleTime, tb);
        if (!decoder.seek(origin + start)) return {};
    }
    const auto stop = sampleCount ? firstSample + *sampleCount : std::numeric_limits<int64_t>::max();
    auto pcm = std::make_shared<std::vector<float>>();
    if (sampleCount) pcm->resize(static_cast<size_t>(*sampleCount) * channels);
    Resampler resampler;
    std::vector<float> converted;
    int64_t nextSample = 0;

    const auto copy = [&](int64_t start, int count) {
        if (start >= stop || start + count <= firstSample) return;
        const auto in = std::max(start, firstSample);
        const auto out = std::min(start + count, stop);
        const auto destination = static_cast<size_t>(in - firstSample) * channels;
        const auto samples = static_cast<size_t>(out - in) * channels;
        if (pcm->size() < destination + samples) pcm->resize(destination + samples);
        std::copy_n(converted.data() + static_cast<size_t>(in - start) * channels, samples,
                    pcm->data() + destination);
    };

    Read result;
    while ((result = decoder.receive(*frame)) == Read::Frame) {
        if (frame->sample_rate <= 0 || frame->ch_layout.nb_channels <= 0) return {};
        if (!resampler) {
            AVChannelLayout output{};
            av_channel_layout_default(&output, channels);
            SwrContext* state = nullptr;
            const int created = swr_alloc_set_opts2(&state, &output, AV_SAMPLE_FMT_FLT, rate,
                &frame->ch_layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr);
            av_channel_layout_uninit(&output);
            resampler.reset(state);
            if (created < 0 || !resampler || swr_init(resampler.get()) < 0) return {};
        }
        const auto pts = frame->best_effort_timestamp;
        const auto start = pts == AV_NOPTS_VALUE ? nextSample :
            av_rescale_q(pts - origin, tb, sampleTime) - swr_get_delay(resampler.get(), rate);
        if (start >= stop) break;
        const int capacity = swr_get_out_samples(resampler.get(), frame->nb_samples);
        if (capacity <= 0) return {};
        converted.resize(static_cast<size_t>(capacity) * channels);
        auto* output = reinterpret_cast<uint8_t*>(converted.data());
        const int count = swr_convert(resampler.get(), &output, capacity,
                                     const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
        if (count < 0) return {};
        copy(start, count);
        nextSample = start + count;
    }
    if (result == Read::Error) return {};
    if (result == Read::End && resampler) {
        const int capacity = swr_get_out_samples(resampler.get(), 0);
        if (capacity > 0) {
            converted.resize(static_cast<size_t>(capacity) * channels);
            auto* output = reinterpret_cast<uint8_t*>(converted.data());
            const int count = swr_convert(resampler.get(), &output, capacity, nullptr, 0);
            if (count < 0) return {};
            copy(nextSample, count);
        }
    }
    return !pcm->empty() ? pcm : nullptr;
}

} // namespace catchim::media

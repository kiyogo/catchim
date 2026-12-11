#include "audio/AudioProcessingPresets.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace catchim::audio {

namespace {

constexpr double kPi = 3.14159265358979323846;

const std::vector<AudioProcessingPreset>& presets() {
    static const std::vector<AudioProcessingPreset> values = {
        {"voice_warmth", "Làm ấm giọng", "EQ", "Tăng thân âm thấp, giữ rõ trung âm.", AudioProcessingKind::Equalizer, 2.5, 1.0, -1.0},
        {"speech_clarity", "Giọng rõ lời", "EQ", "Giảm đục và nhấn vùng phát âm.", AudioProcessingKind::Equalizer, -2.0, 2.4, 1.7},
        {"podcast_presence", "Podcast hiện diện", "EQ", "Tạo độ nổi cho giọng nói tự nhiên.", AudioProcessingKind::Equalizer, -1.5, 2.0, 1.2},
        {"deep_voice", "Giọng trầm sâu", "EQ", "Thêm độ dày và dịu dải cao.", AudioProcessingKind::Equalizer, 3.2, 0.8, -1.8},
        {"bright_vocal", "Giọng sáng", "EQ", "Tăng độ sáng mà vẫn giữ thân giọng.", AudioProcessingKind::Equalizer, -0.6, 1.2, 3.0},
        {"balanced_music", "Nhạc cân bằng", "EQ", "Cân bằng dải trầm, trung và cao.", AudioProcessingKind::Equalizer, -0.2, 0.0, 0.3},
        {"bass_reduction", "Giảm ù trầm", "EQ", "Hạ dải trầm để lời thoại sạch hơn.", AudioProcessingKind::Equalizer, -5.0, -0.7, 1.0},
        {"air_boost", "Thêm độ thoáng", "EQ", "Tăng dải cao nhẹ cho bản thu kín.", AudioProcessingKind::Equalizer, 0.0, 0.4, 3.7},

        {"podcast_compressor", "Nén podcast", "Động học", "Giữ âm lượng lời nói đều, có makeup gain.", AudioProcessingKind::Compressor, -22.0, 3.5, 2.0, 10.0, 120.0},
        {"gentle_leveler", "Cân giọng nhẹ", "Động học", "Nén nhẹ với hồi phục chậm, tự nhiên.", AudioProcessingKind::Compressor, -27.0, 2.1, 3.0, 18.0, 210.0},
        {"punch_compressor", "Nén chắc tiếng", "Động học", "Attack nhanh giữ tiếng gọn và rõ.", AudioProcessingKind::Compressor, -18.0, 4.5, 1.0, 4.0, 72.0},
        {"broadcast_compressor", "Phát thanh", "Động học", "Nén chắc cho lời thoại phát thanh.", AudioProcessingKind::Compressor, -19.0, 5.0, 3.0, 7.0, 95.0},
        {"music_bus_glue", "Kết dính nhạc", "Động học", "Nén bus nhạc nhẹ với attack chậm.", AudioProcessingKind::Compressor, -15.0, 2.0, 0.8, 28.0, 230.0},
        {"soft_limiter", "Limiter mềm", "Động học", "Giới hạn đỉnh mềm, giữ headroom an toàn.", AudioProcessingKind::Limiter, -3.5, 85.0, 0.0},
        {"social_limiter", "Limiter mạng xã hội", "Động học", "Kiểm soát đỉnh cho video ngắn.", AudioProcessingKind::Limiter, -1.2, 55.0, 0.2},
        {"voice_peak_control", "Kiểm soát đỉnh giọng", "Động học", "Hạ mềm các đỉnh lớn và hồi phục tự nhiên.", AudioProcessingKind::Compressor, -25.0, 6.0, -1.0, 2.0, 260.0},

        {"deesser_light", "De-esser nhẹ", "Giọng nói", "Giảm âm xì nhẹ ở vùng 6 kHz.", AudioProcessingKind::DeEsser, 6000.0, -25.0, 3.0, 90.0},
        {"deesser_speech", "De-esser lời thoại", "Giọng nói", "Giảm âm xì rõ mà giữ độ sáng.", AudioProcessingKind::DeEsser, 5400.0, -28.0, 5.0, 110.0},
        {"deesser_strong", "De-esser mạnh", "Giọng nói", "Kiểm soát tiếng xì mạnh trong bản thu gắt.", AudioProcessingKind::DeEsser, 5000.0, -32.0, 8.0, 140.0},
        {"breath_smoothing", "Dịu hơi thở", "Giọng nói", "Làm dịu tiếng hơi và phụ âm cao.", AudioProcessingKind::DeEsser, 7200.0, -30.0, 4.5, 180.0},

        {"soft_noise_gate", "Cổng nhiễu nhẹ", "Khử nhiễu", "Giảm nền khi tín hiệu xuống thấp.", AudioProcessingKind::NoiseGate, -48.0, -10.0, 12.0, 180.0},
        {"speech_gate", "Cổng tiếng nói", "Khử nhiễu", "Đóng nền giữa các câu nói.", AudioProcessingKind::NoiseGate, -42.0, -18.0, 5.0, 115.0},
        {"hard_noise_gate", "Cổng nhiễu mạnh", "Khử nhiễu", "Hạ sâu nền trong khoảng lặng.", AudioProcessingKind::NoiseGate, -36.0, -30.0, 2.0, 80.0},
        {"hum_50hz", "Khử ù điện 50 Hz", "Khử nhiễu", "Lọc notch tiếng ù nguồn 50 Hz.", AudioProcessingKind::HumReduction, 50.0, 0.94},
        {"hum_60hz", "Khử ù điện 60 Hz", "Khử nhiễu", "Lọc notch tiếng ù nguồn 60 Hz.", AudioProcessingKind::HumReduction, 60.0, 0.94},
        {"room_noise_reduction", "Giảm nền phòng", "Khử nhiễu", "Hạ nền nhẹ trong khoảng nghỉ, release chậm.", AudioProcessingKind::NoiseGate, -52.0, -14.0, 14.0, 260.0},

        {"small_room", "Phòng nhỏ", "Không gian", "Phản xạ ngắn tạo cảm giác phòng nhỏ.", AudioProcessingKind::Reverb, 32.0, 0.10, 0.16, 0.18},
        {"studio_room", "Phòng thu", "Không gian", "Không gian phòng thu kín, rất ít đuôi.", AudioProcessingKind::Reverb, 48.0, 0.08, 0.10, 0.08},
        {"vocal_plate", "Plate vocal", "Không gian", "Đuôi plate sáng cho giọng hát.", AudioProcessingKind::Reverb, 92.0, 0.31, 0.23, 0.32},
        {"medium_hall", "Hall vừa", "Không gian", "Đuôi vang vừa cho nhạc và lời dẫn.", AudioProcessingKind::Reverb, 178.0, 0.48, 0.25, 0.45},
        {"large_hall", "Hall rộng", "Không gian", "Không gian dài và rộng cho nhạc nền.", AudioProcessingKind::Reverb, 285.0, 0.62, 0.31, 0.58},
        {"slapback_delay", "Slapback ngắn", "Không gian", "Một nhịp phản hồi ngắn kiểu slapback.", AudioProcessingKind::Delay, 112.0, 0.10, 0.27, 0.0},
        {"tape_echo", "Echo băng", "Không gian", "Echo mềm với feedback giảm dần.", AudioProcessingKind::Delay, 265.0, 0.34, 0.30, 0.18},
        {"ping_pong_echo", "Echo ping-pong", "Không gian", "Echo luân phiên hai kênh stereo.", AudioProcessingKind::Delay, 355.0, 0.42, 0.32, 1.0},

        {"telephone_voice", "Điện thoại", "Màu âm", "Giới hạn dải tần như giọng qua điện thoại.", AudioProcessingKind::VoiceBand, 300.0, 3400.0, 1.0, 0.92},
        {"radio_voice", "Radio cổ điển", "Màu âm", "Dải radio hẹp, thêm bão hòa nhẹ.", AudioProcessingKind::VoiceBand, 420.0, 3200.0, 1.6, 0.88},
        {"walkie_talkie", "Bộ đàm", "Màu âm", "Dải bộ đàm hẹp và nén gắt.", AudioProcessingKind::VoiceBand, 650.0, 2600.0, 2.2, 0.90},
        {"warm_tape", "Băng từ ấm", "Màu âm", "Bão hòa ấm, làm dịu đỉnh tín hiệu.", AudioProcessingKind::Saturation, 1.6, 0.42},

        {"quick_fade", "Fade ngắn", "Tự động hóa", "Fade in/out ngắn cho điểm cắt gọn.", AudioProcessingKind::Fade, 0.08, 0.10},
        {"speech_fade", "Fade lời thoại", "Tự động hóa", "Vào và ra mềm cho voiceover.", AudioProcessingKind::Fade, 0.22, 0.32},
        {"music_fade", "Fade nhạc nền", "Tự động hóa", "Fade dài cho nhạc nền video.", AudioProcessingKind::Fade, 0.8, 1.4},
        {"soft_clip", "Soft clip", "Màu âm", "Làm tròn đỉnh lớn bằng saturation mềm.", AudioProcessingKind::Saturation, 2.6, 0.68}
    };
    return values;
}

double onePoleCoefficient(double frequency, uint32_t sampleRate) {
    if (sampleRate == 0) return 1.0;
    const double bounded = std::clamp(frequency, 1.0, sampleRate * 0.45);
    return 1.0 - std::exp(-2.0 * kPi * bounded / sampleRate);
}

double envelopeCoefficient(double milliseconds, uint32_t sampleRate) {
    const double seconds = std::max(0.001, milliseconds / 1000.0);
    return std::exp(-1.0 / (std::max<uint32_t>(1, sampleRate) * seconds));
}

double smoothEnvelope(double previous, double input, double attackMs, double releaseMs, uint32_t sampleRate) {
    const double coefficient = input > previous
        ? envelopeCoefficient(attackMs, sampleRate)
        : envelopeCoefficient(releaseMs, sampleRate);
    return coefficient * previous + (1.0 - coefficient) * input;
}

double dbToLinear(double db) {
    return std::pow(10.0, std::clamp(db, -72.0, 24.0) / 20.0);
}

float finiteSample(float value) {
    return std::isfinite(value) ? std::clamp(value, -8.0f, 8.0f) : 0.0f;
}

double compressionGain(double envelope, double thresholdDb, double ratio, double makeupDb) {
    const double levelDb = 20.0 * std::log10(std::max(1e-8, envelope));
    const double threshold = std::clamp(thresholdDb, -60.0, 0.0);
    const double safeRatio = std::clamp(ratio, 1.0, 30.0);
    const double outputDb = levelDb > threshold
        ? threshold + (levelDb - threshold) / safeRatio
        : levelDb;
    return dbToLinear(outputDb - levelDb + makeupDb);
}

void ensureDelayLine(AudioProcessingState& state, const AudioProcessingPreset& preset, uint32_t sampleRate) {
    const size_t delayFrames = static_cast<size_t>(std::clamp(
        std::lround(std::clamp(preset.a, 1.0, 1000.0) * sampleRate / 1000.0), 1l,
        static_cast<long>(std::max<uint32_t>(1, sampleRate))));
    if (state.delayLine.size() != delayFrames * 2) {
        state.delayLine.assign(delayFrames * 2, 0.0f);
        state.delayIndex = 0;
    }
}

} // namespace

const std::vector<AudioProcessingPreset>& audioProcessingPresets() { return presets(); }

const AudioProcessingPreset* findAudioProcessingPreset(std::string_view id) noexcept {
    const auto& values = presets();
    const auto found = std::find_if(values.begin(), values.end(), [id](const auto& preset) {
        return preset.id == id;
    });
    return found == values.end() ? nullptr : &*found;
}

void processAudioSample(
    const AudioProcessingPreset& preset,
    AudioProcessingState& state,
    float& left,
    float& right,
    uint32_t sampleRate,
    double clipLocalTime,
    double clipDuration
) {
    if (sampleRate == 0) return;
    if (state.presetId != preset.id) {
        state = {};
        state.presetId = preset.id;
        state.gateGain = 1.0;
    }

    const double inputL = finiteSample(left);
    const double inputR = finiteSample(right);
    double outputL = inputL;
    double outputR = inputR;
    switch (preset.kind) {
        case AudioProcessingKind::Equalizer: {
            const double lowAlpha = onePoleCoefficient(220.0, sampleRate);
            const double highAlpha = onePoleCoefficient(3200.0, sampleRate);
            state.lowL += lowAlpha * (inputL - state.lowL);
            state.lowR += lowAlpha * (inputR - state.lowR);
            state.highL += highAlpha * (inputL - state.highL);
            state.highR += highAlpha * (inputR - state.highR);
            const double lowGain = dbToLinear(preset.a);
            const double midGain = dbToLinear(preset.b);
            const double highGain = dbToLinear(preset.c);
            outputL = state.lowL * lowGain + (state.highL - state.lowL) * midGain +
                (inputL - state.highL) * highGain;
            outputR = state.lowR * lowGain + (state.highR - state.lowR) * midGain +
                (inputR - state.highR) * highGain;
            break;
        }
        case AudioProcessingKind::Compressor:
        case AudioProcessingKind::Limiter: {
            const double detector = std::max(std::abs(inputL), std::abs(inputR));
            const double attack = preset.kind == AudioProcessingKind::Compressor ? preset.d : 2.0;
            const double release = preset.kind == AudioProcessingKind::Compressor ? preset.e : preset.b;
            state.envelope = smoothEnvelope(state.envelope, detector, attack, release, sampleRate);
            const double ratio = preset.kind == AudioProcessingKind::Compressor ? preset.b :
                24.0;
            const double makeup = preset.kind == AudioProcessingKind::Compressor ? preset.c : 0.0;
            const double gain = compressionGain(state.envelope, preset.a, ratio, makeup);
            outputL *= gain;
            outputR *= gain;
            if (preset.kind == AudioProcessingKind::Limiter) {
                const double ceiling = dbToLinear(preset.a);
                outputL = std::clamp(outputL, -ceiling, ceiling);
                outputR = std::clamp(outputR, -ceiling, ceiling);
            }
            break;
        }
        case AudioProcessingKind::DeEsser: {
            const double alpha = onePoleCoefficient(preset.a, sampleRate);
            state.highL += alpha * (inputL - state.highL);
            state.highR += alpha * (inputR - state.highR);
            const double sibilantL = inputL - state.highL;
            const double sibilantR = inputR - state.highR;
            const double detector = std::max(std::abs(sibilantL), std::abs(sibilantR));
            state.envelope = smoothEnvelope(state.envelope, detector, 2.0, preset.d, sampleRate);
            const double threshold = dbToLinear(preset.b);
            const double reduction = state.envelope > threshold
                ? dbToLinear(-preset.c * std::min(1.0, state.envelope / std::max(threshold, 1e-6)))
                : 1.0;
            outputL = state.highL + sibilantL * reduction;
            outputR = state.highR + sibilantR * reduction;
            break;
        }
        case AudioProcessingKind::NoiseGate: {
            const double detector = std::max(std::abs(inputL), std::abs(inputR));
            state.envelope = smoothEnvelope(state.envelope, detector, preset.c, preset.d, sampleRate);
            const double threshold = dbToLinear(preset.a);
            const double floor = dbToLinear(preset.b);
            const double target = state.envelope >= threshold ? 1.0 : floor;
            const double ms = target > state.gateGain ? preset.c : preset.d;
            const double coefficient = envelopeCoefficient(ms, sampleRate);
            state.gateGain = coefficient * state.gateGain + (1.0 - coefficient) * target;
            outputL *= state.gateGain;
            outputR *= state.gateGain;
            break;
        }
        case AudioProcessingKind::HumReduction: {
            const double frequency = std::clamp(preset.a, 40.0, 120.0);
            const double radius = std::clamp(preset.b, 0.85, 0.99);
            const double cosine = std::cos(2.0 * kPi * frequency / sampleRate);
            const double yL = inputL - 2.0 * cosine * state.notchXL1 + state.notchXL2 +
                2.0 * radius * cosine * state.notchYL1 - radius * radius * state.notchYL2;
            const double yR = inputR - 2.0 * cosine * state.notchXR1 + state.notchXR2 +
                2.0 * radius * cosine * state.notchYR1 - radius * radius * state.notchYR2;
            state.notchXL2 = state.notchXL1; state.notchXL1 = inputL;
            state.notchXR2 = state.notchXR1; state.notchXR1 = inputR;
            state.notchYL2 = state.notchYL1; state.notchYL1 = yL;
            state.notchYR2 = state.notchYR1; state.notchYR1 = yR;
            outputL = yL; outputR = yR;
            break;
        }
        case AudioProcessingKind::Reverb:
        case AudioProcessingKind::Delay: {
            ensureDelayLine(state, preset, sampleRate);
            const size_t frames = state.delayLine.size() / 2;
            const size_t index = state.delayIndex % frames;
            const size_t leftIndex = index * 2;
            const size_t rightIndex = leftIndex + 1;
            const double delayedL = state.delayLine[leftIndex];
            const double delayedR = state.delayLine[rightIndex];
            const double feedback = std::clamp(preset.b, 0.0, 0.75);
            const double wet = std::clamp(preset.c, 0.0, 0.8);
            const double cross = std::clamp(preset.d, 0.0, 1.0);
            const double feedbackL = delayedL * (1.0 - cross) + delayedR * cross;
            const double feedbackR = delayedR * (1.0 - cross) + delayedL * cross;
            state.delayLine[leftIndex] = static_cast<float>(inputL + feedbackL * feedback);
            state.delayLine[rightIndex] = static_cast<float>(inputR + feedbackR * feedback);
            state.delayIndex = (index + 1) % frames;
            outputL = inputL * (1.0 - wet) + delayedL * wet;
            outputR = inputR * (1.0 - wet) + delayedR * wet;
            break;
        }
        case AudioProcessingKind::VoiceBand: {
            const double lowAlpha = onePoleCoefficient(preset.a, sampleRate);
            const double highAlpha = onePoleCoefficient(preset.b, sampleRate);
            state.lowL += lowAlpha * (inputL - state.lowL);
            state.lowR += lowAlpha * (inputR - state.lowR);
            state.highL += highAlpha * (inputL - state.highL);
            state.highR += highAlpha * (inputR - state.highR);
            const double bandL = state.highL - state.lowL;
            const double bandR = state.highR - state.lowR;
            const double drive = std::max(0.1, preset.c);
            const double norm = std::tanh(drive);
            outputL = (norm > 1e-6 ? std::tanh(bandL * drive) / norm : bandL) * preset.d;
            outputR = (norm > 1e-6 ? std::tanh(bandR * drive) / norm : bandR) * preset.d;
            break;
        }
        case AudioProcessingKind::Saturation: {
            const double drive = std::clamp(preset.a, 1.0, 8.0);
            const double mix = std::clamp(preset.b, 0.0, 1.0);
            const double norm = std::tanh(drive);
            const auto saturate = [drive, norm](double value) {
                return norm > 1e-6 ? std::tanh(value * drive) / norm : value;
            };
            outputL = inputL * (1.0 - mix) + saturate(inputL) * mix;
            outputR = inputR * (1.0 - mix) + saturate(inputR) * mix;
            break;
        }
        case AudioProcessingKind::Fade: {
            double gain = 1.0;
            const double fadeIn = std::max(0.0, preset.a);
            const double fadeOut = std::max(0.0, preset.b);
            if (fadeIn > 0.0 && clipLocalTime < fadeIn)
                gain = std::min(gain, std::clamp(clipLocalTime / fadeIn, 0.0, 1.0));
            const double remaining = clipDuration - clipLocalTime;
            if (fadeOut > 0.0 && remaining < fadeOut)
                gain = std::min(gain, std::clamp(remaining / fadeOut, 0.0, 1.0));
            outputL *= gain;
            outputR *= gain;
            break;
        }
    }

    left = finiteSample(static_cast<float>(outputL));
    right = finiteSample(static_cast<float>(outputR));
}

std::vector<float> renderAudioProcessingDemo(
    const AudioProcessingPreset& preset,
    uint32_t sampleRate,
    double durationSeconds
) {
    sampleRate = std::clamp<uint32_t>(sampleRate, 8000, 48000);
    const size_t frameCount = static_cast<size_t>(std::clamp(
        std::llround(std::clamp(durationSeconds, 0.2, 5.0) * sampleRate), 1ll,
        static_cast<long long>(sampleRate * 5ull)));
    std::vector<float> samples(frameCount);
    AudioProcessingState state;
    const double duration = static_cast<double>(frameCount) / sampleRate;
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const double time = static_cast<double>(frame) / sampleRate;
        double source = 0.22 * std::sin(2.0 * kPi * 180.0 * time) +
            0.13 * std::sin(2.0 * kPi * 720.0 * time) +
            0.08 * std::sin(2.0 * kPi * 3200.0 * time);
        if ((time > 0.28 && time < 0.34) || (time > 0.92 && time < 0.95)) source += 0.55;
        if (time > 0.28 && time < 0.34) {
            source += 0.22 * std::sin(2.0 * kPi * 6500.0 * time) +
                0.12 * std::sin(2.0 * kPi * 7100.0 * time);
        }
        const double noise = 0.015 * std::sin(2.0 * kPi * 53.0 * time) +
            0.008 * std::sin(2.0 * kPi * 287.0 * time);
        float left = static_cast<float>(source + noise);
        float right = static_cast<float>(source - noise * 0.6);
        processAudioSample(preset, state, left, right, sampleRate, time, duration);
        samples[frame] = (left + right) * 0.5f;
    }
    return samples;
}

} // namespace catchim::audio

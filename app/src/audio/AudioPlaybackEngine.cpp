#include "audio/AudioPlaybackEngine.h"
#include "audio/AudioRetimeEngine.h"
#include "editor/retime/RetimeEngine.h"
#include "media/MediaLibrary.h"
#include "media/decoder/NativeAudioDecoder.h"
#include <cmath>
#include <algorithm>
#include <limits>
#include <utility>

namespace catchim::audio {

double AudioPlaybackEngine::clampDb(double db) {
    if (!std::isfinite(db)) return 0.0;
    return std::clamp(db, VOLUME_DB_MIN, VOLUME_DB_MAX);
}

double AudioPlaybackEngine::dBToLinear(double db) {
    return std::pow(10.0, clampDb(db) / 20.0);
}

double AudioPlaybackEngine::linearToDb(double linear) {
    if (linear <= 0.00001) return VOLUME_DB_MIN;
    return 20.0 * std::log10(linear);
}

int64_t AudioPlaybackEngine::sourceFrameIndex(double startFrame, double windowStartFrame,
                                               double speed, size_t offset, bool reversed) noexcept {
    const double sourceFrame = startFrame + (reversed ? -speed : speed) * static_cast<double>(offset);
    const double absoluteFrame = reversed ? std::max(0.0, sourceFrame) : sourceFrame;
    const double position = absoluteFrame - windowStartFrame;
    // Protect integer sample boundaries from floating-point cancellation at
    // long timeline positions while retaining floor for fractional speeds.
    const double tolerance = 8 * std::numeric_limits<double>::epsilon() *
        std::max({1.0, std::abs(absoluteFrame), std::abs(windowStartFrame)});
    if (position < -tolerance) return -1;
    return static_cast<int64_t>(std::floor(std::max(0.0, position) + tolerance));
}

double AudioPlaybackEngine::resolveEffectiveAudioGain(
    const editor::Clip& clip,
    bool trackMuted,
    core::TimelineTime localTime
) {
    if (trackMuted || clip.isMuted() || clip.getParam<bool>("muted", false) ||
        (clip.type()==editor::ClipType::Video&&!clip.getParam<bool>("isSourceAudioEnabled",true))) {
        return 0.0;
    }

    if(const auto* channel=clip.findAnimationChannel("volume");channel&&!channel->empty()) {
        const auto safeTime=localTime.ticks()<0?core::TimelineTime(0):localTime;
        return dBToLinear(channel->getValueAt(safeTime));
    }

    double vol = clip.getParam<double>("volume", 0.0);
    if (clip.getParam<std::string>("audio.volumeUnit", "") == "db") return dBToLinear(vol);
    // 0.0 represents 0 dB in test assertion (unity gain = 1.0)
    if (vol == 0.0) {
        return 1.0;
    }
    // Linear multiplier (e.g. 0.01 to 2.0 from PropertiesPanel)
    if (vol > 0.0 && vol <= 2.0) {
        return vol;
    }
    return dBToLinear(vol);
}

std::vector<float> AudioPlaybackEngine::buildWaveformGainSamples(
    const editor::Clip& clip,
    size_t count
) {
    if (count == 0) return {};

    double gain = resolveEffectiveAudioGain(clip, false, core::TimelineTime(0));
    return std::vector<float>(count, static_cast<float>(gain));
}

AudioPlaybackEngine::AudioPlaybackEngine() = default;

std::shared_ptr<const AudioBuffer> AudioPlaybackEngine::getPitchPreservedBuffer(
    const editor::Clip& clip,
    const std::filesystem::path& sourcePath,
    double rate,
    int sampleRate,
    const std::unordered_set<std::string>& activePitchClipIds
) {
    const std::string clipId = clip.id().str();
    const std::string sourceKey = sourcePath.string();
    const int64_t trimStartTicks = clip.trimStart().ticks();
    const int64_t durationTicks = clip.duration().ticks();
    const auto matches = [&](const PreparedPitchBuffer& entry) {
        return entry.sourcePath == sourceKey && entry.trimStartTicks == trimStartTicks &&
            entry.durationTicks == durationTicks && entry.sampleRate == sampleRate &&
            std::abs(entry.rate - rate) <= AudioRetimeEngine::RATE_EPSILON;
    };

    {
        std::lock_guard lock(pitchBufferMutex_);
        const auto it = pitchBuffers_.find(clipId);
        if (it != pitchBuffers_.end() && matches(it->second)) {
            it->second.lastUsed = ++pitchBufferClock_;
            return it->second.buffer;
        }
    }

    auto& decoder = decoder_ ? *decoder_ : media::NativeAudioDecoder::instance();
    auto decoded = decoder.getAudioBuffer(sourcePath, sampleRate, 2);
    if (!decoded || decoded->empty()) return nullptr;

    AudioBuffer source(2, sampleRate);
    source.samples() = *decoded;
    auto prepared = std::make_shared<AudioBuffer>(AudioRetimeEngine::renderRetimedBuffer(
        source,
        clip.trimStart().toSeconds(),
        clip.duration().toSeconds(),
        rate,
        true,
        sampleRate
    ));
    const size_t preparedBytes = prepared->samples().size() * sizeof(float);

    std::lock_guard lock(pitchBufferMutex_);
    if (const auto it = pitchBuffers_.find(clipId); it != pitchBuffers_.end()) {
        if (matches(it->second)) {
            it->second.lastUsed = ++pitchBufferClock_;
            return it->second.buffer;
        }
        pitchBufferBytes_ -= std::min(pitchBufferBytes_, it->second.byteSize);
        pitchBuffers_.erase(it);
    }

    constexpr size_t cacheBudgetBytes = 128u * 1024u * 1024u;
    while (!pitchBuffers_.empty() && pitchBufferBytes_ + preparedBytes > cacheBudgetBytes) {
        auto oldest = pitchBuffers_.end();
        for (auto it = pitchBuffers_.begin(); it != pitchBuffers_.end(); ++it) {
            if (activePitchClipIds.contains(it->first)) continue;
            if (oldest == pitchBuffers_.end() || it->second.lastUsed < oldest->second.lastUsed) oldest = it;
        }
        // The budget is soft for clips that overlap the current playback slice.
        // Evicting one of them would make the next packet rebuild a full WSOLA buffer.
        if (oldest == pitchBuffers_.end()) break;
        pitchBufferBytes_ -= std::min(pitchBufferBytes_, oldest->second.byteSize);
        pitchBuffers_.erase(oldest);
    }

    PreparedPitchBuffer entry;
    entry.sourcePath = sourceKey;
    entry.trimStartTicks = trimStartTicks;
    entry.durationTicks = durationTicks;
    entry.rate = rate;
    entry.sampleRate = sampleRate;
    entry.byteSize = preparedBytes;
    entry.lastUsed = ++pitchBufferClock_;
    entry.buffer = prepared;
    pitchBufferBytes_ += preparedBytes;
    pitchBuffers_.emplace(clipId, std::move(entry));
    return prepared;
}

AudioBuffer AudioPlaybackEngine::renderAudioSlice(
    const editor::Timeline& timeline,
    core::TimelineTime startTime,
    core::TimelineTime duration,
    int sampleRate,
    const media::MediaLibrary* mediaLibrary,
    bool incremental
) {
    mediaDecodeFailed_ = false;
    if (sampleRate <= 0) sampleRate = 48000;
    size_t numFrames = static_cast<size_t>(std::round(duration.toSeconds() * sampleRate));
    if (numFrames == 0) {
        AudioBuffer emptyBuf(2, sampleRate);
        return emptyBuf;
    }

    AudioBuffer masterBuffer(2, sampleRate);
    masterBuffer.resize(numFrames);
    auto& outSamples = masterBuffer.samples();

    core::TimelineTime endTime = startTime + duration;

    auto tracks = timeline.allTracks();
    std::unordered_set<std::string> activePitchClipIds;
    for (const auto* track : tracks) {
        if (track->isMuted()) continue;
        for (const auto& clip : track->clips()) {
            if ((clip.type() != editor::ClipType::Audio && clip.type() != editor::ClipType::Video) ||
                clip.isMuted() || clip.getParam<bool>("muted", false) ||
                clip.endTime() <= startTime || clip.startTime() >= endTime) continue;
            if (clip.type() == editor::ClipType::Video &&
                !clip.getParam<bool>("isSourceAudioEnabled", true)) continue;
            const double clipRate = AudioRetimeEngine::clampRate(clip.getParam<double>("speed", 1.0));
            if (clip.getParam<bool>("maintainPitch", false) &&
                AudioRetimeEngine::shouldMaintainPitch(clipRate, true) &&
                std::abs(clipRate - 1.0) > AudioRetimeEngine::RATE_EPSILON)
                activePitchClipIds.insert(clip.id().str());
        }
    }
    for (const auto* track : tracks) {
        if (track->isMuted()) continue;

        for (const auto& clip : track->clips()) {
            if (clip.type() != editor::ClipType::Audio && clip.type() != editor::ClipType::Video) {
                continue;
            }

            core::TimelineTime clipStart = clip.startTime();
            core::TimelineTime clipEnd = clipStart + clip.duration();

            if (clipEnd <= startTime || clipStart >= endTime) {
                continue; // No overlap
            }

            // Determine slice overlap window
            core::TimelineTime overlapStart = std::max(startTime, clipStart);
            core::TimelineTime overlapEnd = std::min(endTime, clipEnd);

            size_t frameOffsetInSlice = static_cast<size_t>(
                std::round((overlapStart - startTime).toSeconds() * sampleRate)
            );
            size_t overlapFrames = static_cast<size_t>(
                std::round((overlapEnd - overlapStart).toSeconds() * sampleRate)
            );

            const auto* volumeChannel=clip.findAnimationChannel("volume");
            const bool hasAnimatedGain=volumeChannel&&!volumeChannel->empty();
            const double gain = resolveEffectiveAudioGain(clip, false, overlapStart - clipStart);
            if (!hasAnimatedGain&&gain<=0.0001) continue;
            const auto gainAtLocalTime=[&](double localSec) {
                if(!hasAnimatedGain)return gain;
                return dBToLinear(volumeChannel->getValueAt(core::TimelineTime::fromSeconds(localSec)));
            };

            const auto processingPresetId = clip.getParam<std::string>("audio.processingPresetId", "");
            const auto* processingPreset = findAudioProcessingPreset(processingPresetId);
            AudioProcessingState* processingState = nullptr;
            if (processingPreset) processingState = &clipProcessingStates_[clip.id().str()];
            const auto processSample = [processingPreset, processingState, sampleRate,
                                        clipDuration = clip.duration().toSeconds()](
                                           float& left, float& right, double localSec) {
                if (!processingPreset || !processingState) return;
                processAudioSample(*processingPreset, *processingState, left, right,
                                   static_cast<uint32_t>(sampleRate), localSec, clipDuration);
            };

            const double speed = editor::RetimeEngine::clampRate(clip.getParam<double>("speed", 1.0));
            const bool maintainPitch = clip.getParam<bool>("maintainPitch", false) &&
                AudioRetimeEngine::shouldMaintainPitch(speed, true) &&
                std::abs(speed - 1.0) > AudioRetimeEngine::RATE_EPSILON;
            bool reversed = clip.getParam<bool>("reversed", false);
            double fadeIn = clip.getParam<double>("audio.fadeIn", 0.0);
            double fadeOut = clip.getParam<double>("audio.fadeOut", 0.0);
            const auto transitionType = clip.getParam<std::string>("transition.type", "");
            const double transitionDuration = std::clamp(
                clip.getParam<double>("transition.duration", 0.0), 0.0, clip.duration().toSeconds());
            const bool transitionFadeIn = transitionType == "Fade In" || transitionType == "Fade In/Out";
            const bool transitionFadeOut = transitionType == "Fade Out" || transitionType == "Fade In/Out";
            const double transitionFadeLength = transitionType == "Fade In/Out"
                ? std::min(transitionDuration, clip.duration().toSeconds() * 0.5)
                : transitionDuration;
            const auto transitionFadeAt = [&](double localSec) {
                if (transitionFadeLength <= 0.0) return 1.0;
                double factor = 1.0;
                if (transitionFadeIn) {
                    factor = std::min(factor, std::clamp(localSec / transitionFadeLength, 0.0, 1.0));
                }
                if (transitionFadeOut) {
                    const double remaining = clip.duration().toSeconds() - localSec;
                    factor = std::min(factor, std::clamp(remaining / transitionFadeLength, 0.0, 1.0));
                }
                return factor;
            };

            // Try decoding real audio if media library & mediaId are present
            bool renderedRealAudio = false;
            if (mediaLibrary && !clip.mediaId().isEmpty()) {
                auto asset = mediaLibrary->findAsset(clip.mediaId());
                if (asset && asset->hasAudio()) {
                    double windowStart = 0;
                    auto& decoder = decoder_ ? *decoder_ : media::NativeAudioDecoder::instance();
                    const double localStart = (overlapStart - clipStart).toSeconds();
                    const double localEnd = (overlapEnd - clipStart).toSeconds();
                    const auto sourceAt = [&](double local) {
                        return std::max(0.0, (reversed ? clip.duration().toSeconds() - local : local) * speed + clip.trimStart().toSeconds());
                    };
                    const double sourceStart = sourceAt(localStart), sourceEnd = sourceAt(localEnd);
                    auto pitchPcm = maintainPitch
                        ? getPitchPreservedBuffer(clip, asset->filePath(), speed, sampleRate, activePitchClipIds)
                        : std::shared_ptr<const AudioBuffer>{};
                    auto pcmBuf = pitchPcm ? std::shared_ptr<const std::vector<float>>{} :
                        (incremental ? decoder.getAudioWindow(asset->filePath(), std::min(sourceStart, sourceEnd),
                            std::max(sourceStart, sourceEnd), windowStart, sampleRate, 2)
                            : decoder.getAudioBuffer(asset->filePath(), sampleRate, 2));
                    if (!pcmBuf && incremental) {
                        if (!pitchPcm) {
                            windowStart = 0;
                            pcmBuf = decoder.getAudioBuffer(asset->filePath(), sampleRate, 2);
                        }
                    }
                    if ((pitchPcm && pitchPcm->frameCount() > 0) || (pcmBuf && !pcmBuf->empty())) {
                        const auto& pcm = pitchPcm ? pitchPcm->samples() : *pcmBuf;
                        const int pcmChannels = pitchPcm ? pitchPcm->channels() : 2;
                        size_t totalSourceFrames = pcm.size() / static_cast<size_t>(std::max(1, pcmChannels));
                        const double localTicks = static_cast<double>((overlapStart - clipStart).ticks());
                        const double sourceTicks = static_cast<double>(clip.trimStart().ticks()) +
                            (reversed ? static_cast<double>(clip.duration().ticks()) - localTicks : localTicks) * speed;
                        const double sourceStartFrame = sourceTicks * sampleRate / core::TICKS_PER_SECOND_F64;
                        const double windowStartFrame = windowStart * sampleRate;

                        for (size_t i = 0; i < overlapFrames && (frameOffsetInSlice + i) < numFrames; ++i) {
                            size_t frameIdx = frameOffsetInSlice + i;
                            double localSec = (overlapStart - clipStart).toSeconds() + static_cast<double>(i) / sampleRate;

                            // Fade in / Fade out envelope
                            double fadeFactor = 1.0;
                            if (fadeIn > 0.001 && localSec < fadeIn) {
                                fadeFactor = std::min(fadeFactor, std::clamp(localSec / fadeIn, 0.0, 1.0));
                            }
                            if (fadeOut > 0.001) {
                                double remain = clip.duration().toSeconds() - localSec;
                                if (remain < fadeOut) {
                                    fadeFactor = std::min(fadeFactor, std::clamp(remain / fadeOut, 0.0, 1.0));
                                }
                            }
                            fadeFactor *= transitionFadeAt(localSec);

                            double effectiveGain = gainAtLocalTime(localSec) * fadeFactor;
                            int64_t sourceIndex = -1;
                            if (pitchPcm) {
                                const double retimedTime = reversed
                                    ? std::max(0.0, clip.duration().toSeconds() - localSec)
                                    : localSec;
                                sourceIndex = static_cast<int64_t>(std::floor(retimedTime * sampleRate));
                                if (sourceIndex >= static_cast<int64_t>(totalSourceFrames))
                                    sourceIndex = static_cast<int64_t>(totalSourceFrames) - 1;
                            } else {
                                sourceIndex = sourceFrameIndex(sourceStartFrame, windowStartFrame, speed, i, reversed);
                            }
                            if (sourceIndex >= 0 && static_cast<size_t>(sourceIndex) < totalSourceFrames) {
                                const auto srcFrameIdx = static_cast<size_t>(sourceIndex);
                                const auto leftChannel = srcFrameIdx * static_cast<size_t>(pcmChannels);
                                const auto rightChannel = leftChannel + static_cast<size_t>(std::min(1, pcmChannels - 1));
                                float left = pcm[leftChannel];
                                float right = pcm[rightChannel];
                                processSample(left, right, localSec);
                                outSamples[frameIdx * 2 + 0] += static_cast<float>(left * effectiveGain);
                                outSamples[frameIdx * 2 + 1] += static_cast<float>(right * effectiveGain);
                            }
                        }
                        renderedRealAudio = true;
                    }
                }
                if (!asset || (asset->hasAudio() && !renderedRealAudio)) mediaDecodeFailed_ = true;
            } else if (mediaLibrary && clip.type() == editor::ClipType::Audio) {
                mediaDecodeFailed_ = true;
            }

            // Only the no-library test overload synthesizes a tone. Missing/silent
            // media in production preview and export must stay silent.
            if (!renderedRealAudio && !mediaLibrary) {
                for (size_t i = 0; i < overlapFrames && (frameOffsetInSlice + i) < numFrames; ++i) {
                    size_t frameIdx = frameOffsetInSlice + i;
                    const double localSec = (overlapStart - clipStart).toSeconds() + static_cast<double>(i) / sampleRate;
                    const bool active = localSec < 0.42 || (localSec > 0.76 && localSec < 1.22) || localSec > 1.52;
                    const double activity = active ? 1.0 : 0.035;
                    const double tone = activity * (
                        0.32 * std::sin(2.0 * 3.1415926535 * 180.0 * localSec) +
                        0.23 * std::sin(2.0 * 3.1415926535 * 720.0 * localSec) +
                        0.16 * std::sin(2.0 * 3.1415926535 * 3200.0 * localSec) +
                        0.07 * std::sin(2.0 * 3.1415926535 * 6800.0 * localSec));
                    const double noise =
                        0.018 * std::sin(2.0 * 3.1415926535 * 50.0 * localSec) +
                        0.018 * std::sin(2.0 * 3.1415926535 * 60.0 * localSec);
                    float left = static_cast<float>(tone + noise);
                    float right = static_cast<float>(tone - noise);
                    const auto sourceFrame = static_cast<int64_t>(std::llround(localSec * sampleRate));
                    if (sourceFrame % 5000 < 18) {
                        left += 0.72f;
                        right += 0.72f;
                    }
                    processSample(left, right, localSec);
                    const float gain = static_cast<float>(gainAtLocalTime(localSec) * transitionFadeAt(localSec));
                    outSamples[frameIdx * 2 + 0] += left * gain;
                    outSamples[frameIdx * 2 + 1] += right * gain;
                }
            }
        }
    }

    // Apply master volume
    if (masterVolume_ != 1.0f) {
        for (auto& s : outSamples) {
            s *= masterVolume_;
        }
    }

    // Apply master limiter if enabled
    if (limiterEnabled_ && !outSamples.empty()) {
        AudioMastering::applyLimiter(outSamples.data(), outSamples.size(), static_cast<uint32_t>(sampleRate), {},
            incremental ? &playbackLimiterState_ : nullptr);
    }

    return masterBuffer;
}

} // namespace catchim::audio

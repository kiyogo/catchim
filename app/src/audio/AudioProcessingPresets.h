#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace catchim::audio {

enum class AudioProcessingKind {
    Equalizer,
    Compressor,
    Limiter,
    DeEsser,
    NoiseGate,
    HumReduction,
    Reverb,
    Delay,
    VoiceBand,
    Saturation,
    Fade
};

struct AudioProcessingPreset {
    std::string_view id;
    std::string_view name;
    std::string_view category;
    std::string_view description;
    AudioProcessingKind kind{AudioProcessingKind::Equalizer};
    // The meaning of these values depends on kind; see the preset table.
    double a{0.0};
    double b{0.0};
    double c{0.0};
    double d{0.0};
    double e{0.0};
};

struct AudioProcessingState {
    std::string presetId;
    double envelope{0.0};
    double gateGain{1.0};
    double lowL{0.0};
    double lowR{0.0};
    double highL{0.0};
    double highR{0.0};
    double detectorL{0.0};
    double detectorR{0.0};
    double notchXL1{0.0};
    double notchXL2{0.0};
    double notchXR1{0.0};
    double notchXR2{0.0};
    double notchYL1{0.0};
    double notchYL2{0.0};
    double notchYR1{0.0};
    double notchYR2{0.0};
    std::vector<float> delayLine;
    std::size_t delayIndex{0};
};

const std::vector<AudioProcessingPreset>& audioProcessingPresets();
const AudioProcessingPreset* findAudioProcessingPreset(std::string_view id) noexcept;

void processAudioSample(
    const AudioProcessingPreset& preset,
    AudioProcessingState& state,
    float& left,
    float& right,
    uint32_t sampleRate,
    double clipLocalTime,
    double clipDuration
);

std::vector<float> renderAudioProcessingDemo(
    const AudioProcessingPreset& preset,
    uint32_t sampleRate = 16000,
    double durationSeconds = 1.8
);

} // namespace catchim::audio

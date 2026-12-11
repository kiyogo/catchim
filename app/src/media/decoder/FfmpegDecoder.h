#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace catchim::media {

struct FfmpegMediaInfo {
    double duration{0.0};
    int width{0};
    int height{0};
    double fps{0.0};
    bool hasVideo{false};
    bool hasAudio{false};
};

std::optional<FfmpegMediaInfo> probeFfmpegMedia(const std::filesystem::path& path);

class FfmpegVideoReader {
public:
    static std::unique_ptr<FfmpegVideoReader> open(const std::filesystem::path& path);
    ~FfmpegVideoReader();

    bool frame(double seconds, int previewWidth, int previewHeight, int& width, int& height,
               std::vector<uint8_t>& rgba, int* originalWidth, int* originalHeight);

private:
    struct State;
    explicit FfmpegVideoReader(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

std::shared_ptr<std::vector<float>> decodeFfmpegAudio(
    const std::filesystem::path& path, int rate, int channels, int64_t firstSample = 0,
    std::optional<int64_t> sampleCount = std::nullopt);

} // namespace catchim::media

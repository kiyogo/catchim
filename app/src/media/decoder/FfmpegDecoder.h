#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace catchim::media {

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

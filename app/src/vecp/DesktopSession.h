#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <nlohmann/json.hpp>

namespace catchim::editor { class Clip; class EditorEngine; class Timeline; class Track; }
namespace catchim::media { class MediaAsset; class MediaLibrary; }

namespace catchim::vecp {

bool isPlainVideo(const editor::Clip& clip);
std::optional<nlohmann::json> clipGrade(const editor::Clip& clip, const editor::Track& track,
                                        const media::MediaAsset* asset);
bool isOrderableScene(const editor::Timeline& timeline, bool anchorAudio = false);
std::optional<double> staticGainDb(const editor::Clip& clip, const editor::Track& track,
                                   const media::MediaAsset* asset);
struct DissolveRange {
    std::int64_t duration;
    std::int64_t maximum;
};

std::optional<DissolveRange> dissolveRange(const editor::Timeline& timeline, const editor::Clip& outgoing,
                                          const editor::Clip& incoming);
std::string absoluteMediaPath(const std::filesystem::path& source);

struct DesktopExport {
    std::uint64_t revision;
    std::string path;
    int width;
    int height;
};

struct DesktopProjectSave {
    std::uint64_t revision;
    std::string path;
};

using DesktopResponse = std::variant<nlohmann::json, DesktopExport, DesktopProjectSave>;

// Access from the same thread as the editor and its UI callbacks.
class DesktopSession {
public:
    static constexpr std::size_t maxRequestBytes = 64 * 1024;

    DesktopSession(editor::EditorEngine& engine, const media::MediaLibrary& library, bool exportAvailable = false)
        : engine_(engine), library_(library), exportAvailable_(exportAvailable) {}
    DesktopResponse dispatch(std::string_view line, bool canEdit = true);
    nlohmann::json reply(const char* key, nlohmann::json body) const;

private:
    editor::EditorEngine& engine_;
    const media::MediaLibrary& library_;
    bool exportAvailable_;
};

} // namespace catchim::vecp

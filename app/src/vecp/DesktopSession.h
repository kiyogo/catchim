#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <nlohmann/json_fwd.hpp>

namespace catchim::editor { class Clip; class EditorEngine; }
namespace catchim::media { class MediaAsset; class MediaLibrary; }

namespace catchim::vecp {

bool isPlainVideo(const editor::Clip& clip);
std::string mediaPath(const media::MediaAsset& asset);

// Access from the same thread as the editor and its UI callbacks.
class DesktopSession {
public:
    static constexpr std::size_t maxRequestBytes = 64 * 1024;

    DesktopSession(editor::EditorEngine& engine, const media::MediaLibrary& library)
        : engine_(engine), library_(library) {}
    nlohmann::json dispatch(std::string_view line, bool canEdit = true);

private:
    editor::EditorEngine& engine_;
    const media::MediaLibrary& library_;
};

} // namespace catchim::vecp

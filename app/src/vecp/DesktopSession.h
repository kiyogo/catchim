#pragma once

#include <cstddef>
#include <string_view>
#include <nlohmann/json_fwd.hpp>

namespace catchim::editor { class EditorEngine; }

namespace catchim::vecp {

// Access from the same thread as the editor and its UI callbacks.
class DesktopSession {
public:
    static constexpr std::size_t maxRequestBytes = 64 * 1024;

    explicit DesktopSession(editor::EditorEngine& engine) : engine_(engine) {}
    nlohmann::json dispatch(std::string_view line, bool canEdit = true);

private:
    editor::EditorEngine& engine_;
};

} // namespace catchim::vecp

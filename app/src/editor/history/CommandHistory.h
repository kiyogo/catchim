#pragma once

#include "Command.h"
#include <vector>
#include <memory>
#include <functional>

namespace catchim::editor {

class CommandHistory {
public:
    explicit CommandHistory(size_t maxHistory = 100);

    bool execute(std::unique_ptr<EditorCommand> command);
    // Keeps ownership with the caller on failure so it can inspect the command.
    bool tryExecute(std::unique_ptr<EditorCommand>& command);
    bool undo();
    bool redo();

    bool canUndo() const noexcept { return undoIndex_ > 0; }
    bool canRedo() const noexcept { return undoIndex_ < commands_.size(); }

    enum class Operation { Execute, Undo, Redo };
    // The observer may inspect the committed command and model. It cannot mutate history.
    void setCommitObserver(std::function<void(Operation, const EditorCommand&)> observer) {
        onCommitted_ = std::move(observer);
    }

    void clear();

    size_t size() const noexcept { return commands_.size(); }
    size_t undoIndex() const noexcept { return undoIndex_; }

    void setOnChangedCallback(std::function<void()> callback) {
        onChanged_ = std::move(callback);
    }

private:
    void notifyChanged();

    size_t maxHistory_{100};
    size_t undoIndex_{0};
    std::vector<std::unique_ptr<EditorCommand>> commands_;
    std::function<void()> onChanged_;
    std::function<void(Operation, const EditorCommand&)> onCommitted_;
};

} // namespace catchim::editor

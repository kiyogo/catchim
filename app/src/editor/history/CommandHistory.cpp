#include "CommandHistory.h"

namespace catchim::editor {

CommandHistory::CommandHistory(size_t maxHistory)
    : maxHistory_(maxHistory)
{
}

bool CommandHistory::execute(std::unique_ptr<EditorCommand> command) {
    return tryExecute(command);
}

bool CommandHistory::tryExecute(std::unique_ptr<EditorCommand>& command) {
    if (!command) return false;

    if (!command->execute()) {
        return false;
    }

    // Discard any redos after current undo index
    if (undoIndex_ < commands_.size()) {
        commands_.erase(commands_.begin() + undoIndex_, commands_.end());
    }

    commands_.push_back(std::move(command));

    if (onCommitted_) onCommitted_(Operation::Execute, *commands_.back());

    // Cap history
    if (commands_.size() > maxHistory_) {
        commands_.erase(commands_.begin());
    } else {
        undoIndex_++;
    }

    notifyChanged();
    return true;
}

bool CommandHistory::undo() {
    if (!canUndo()) return false;

    auto& command = *commands_[undoIndex_ - 1];
    if (!command.undo()) return false;
    --undoIndex_;
    if (onCommitted_) onCommitted_(Operation::Undo, command);
    notifyChanged();
    return true;
}

bool CommandHistory::redo() {
    if (!canRedo()) return false;

    auto& command = *commands_[undoIndex_];
    if (!command.execute()) return false;
    ++undoIndex_;
    if (onCommitted_) onCommitted_(Operation::Redo, command);
    notifyChanged();
    return true;
}

void CommandHistory::clear() {
    commands_.clear();
    undoIndex_ = 0;
    notifyChanged();
}

void CommandHistory::notifyChanged() {
    if (onChanged_) {
        onChanged_();
    }
}

} // namespace catchim::editor

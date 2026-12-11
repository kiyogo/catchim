#pragma once

#include <QFile>
#include <set>
#include <string>

#include "editor/history/CommandHistory.h"

namespace catchim::editor { class EditorEngine; }
namespace catchim::media { class MediaLibrary; }

namespace catchim::vecp {

class TrainingRecorder {
public:
    TrainingRecorder(editor::EditorEngine& engine, const media::MediaLibrary& library);
    ~TrainingRecorder();

    bool start(const QString& path);
    QString errorString() const { return file_.errorString(); }

private:
    void record(editor::CommandHistory::Operation operation, const editor::EditorCommand& command);

    editor::EditorEngine& engine_;
    const media::MediaLibrary& library_;
    QFile file_;
    std::set<std::string> tracked_;
    bool observing_{false};
};

} // namespace catchim::vecp

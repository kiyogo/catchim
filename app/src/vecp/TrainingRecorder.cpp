#include "TrainingRecorder.h"

#include "DesktopSession.h"
#include "editor/EditorEngine.h"
#include "editor/history/commands/TimelineCommands.h"
#include "media/MediaLibrary.h"
#include <QDebug>
#include <algorithm>
#include <nlohmann/json.hpp>

namespace catchim::vecp {

TrainingRecorder::TrainingRecorder(editor::EditorEngine& engine, const media::MediaLibrary& library)
    : engine_(engine), library_(library) {}

TrainingRecorder::~TrainingRecorder() {
    if (observing_) engine_.history().setCommitObserver({});
}

bool TrainingRecorder::start(const QString& path) {
    if (observing_) return false;
    file_.setFileName(path);
    if (!file_.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return false;
    engine_.history().setCommitObserver([this](auto operation, const auto& command) { record(operation, command); });
    observing_ = true;
    return true;
}

void TrainingRecorder::record(editor::CommandHistory::Operation operation, const editor::EditorCommand& command) {
    using Operation = editor::CommandHistory::Operation;
    const auto* split = dynamic_cast<const editor::SplitClipCommand*>(&command);
    if (!file_.isOpen() || !split || !split->fromEditor() || !split->rightId()) return;
    const auto& project = engine_.project();
    const auto scene = std::find_if(project.scenes().begin(), project.scenes().end(), [&](const auto& candidate) {
        return &candidate.timeline() == &split->timeline();
    });
    if (scene == project.scenes().end()) return;
    const auto key = project.metadata().id.str() + "/" + scene->id().str() + "/" + split->rightId()->str();
    nlohmann::json entry{{"schema", "kiyoedit.split/1"}, {"event_id", key}};
    if (operation == Operation::Execute) {
        const auto* left = split->timeline().findClip(split->leftId());
        if (!left || !isPlainVideo(*left)) return;
        const auto asset = library_.findAsset(left->mediaId());
        if (!asset) return;
        const auto path = mediaPath(*asset);
        if (path.empty()) return;
        const auto fps = project.settings().fps;
        entry.update({
            {"operation", "split"}, {"project", project.metadata().id.str()},
            {"scene", scene->id().str()},
            {"path", path},
            {"fps", {{"numerator", fps.numerator}, {"denominator", fps.denominator}}},
            {"source_in_ticks", left->trimStart().ticks()},
            {"duration_ticks", split->originalDuration().ticks()},
            {"cut_offset_ticks", (split->position() - left->startTime()).ticks()},
            {"left", split->leftId().str()}, {"right", split->rightId()->str()}
        });
        tracked_.insert(key);
    } else {
        if (!tracked_.contains(key)) return;
        entry["operation"] = operation == Operation::Undo ? "undo" : "redo";
    }

    const auto line = entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (file_.write(line.data(), line.size()) != static_cast<qint64>(line.size()) || !file_.flush()) {
        qWarning() << "VECP recording stopped:" << file_.errorString();
        file_.close();
    }
}

} // namespace catchim::vecp

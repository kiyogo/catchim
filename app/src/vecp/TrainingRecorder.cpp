#include "TrainingRecorder.h"

#include "DesktopSession.h"
#include "editor/EditorEngine.h"
#include "editor/history/commands/TimelineCommands.h"
#include "editor/history/commands/BatchCommand.h"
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
    const auto* trim = dynamic_cast<const editor::ManualTrimCommand*>(&command);
    if (!file_.isOpen() || (!trim && (!split || !split->fromEditor() || !split->rightId()))) return;
    const auto& timeline = trim ? trim->timeline() : split->timeline();
    const auto& project = engine_.project();
    const auto scene = std::find_if(project.scenes().begin(), project.scenes().end(), [&](const auto& candidate) {
        return &candidate.timeline() == &timeline;
    });
    if (scene == project.scenes().end()) return;
    const auto key = project.metadata().id.str() + "/" + scene->id().str() + "/" +
        (trim ? trim->eventId() : split->rightId()->str());
    nlohmann::json entry{{"schema", trim ? "kiyoedit.trim/1" : "kiyoedit.split/1"}, {"event_id", key}};
    if (operation == Operation::Execute) {
        const auto& id = trim ? trim->clip() : split->leftId();
        const auto* clip = timeline.findClip(id);
        if (!clip || !isPlainVideo(*clip)) return;
        const auto asset = library_.findAsset(clip->mediaId());
        if (!asset) return;
        const auto path = mediaPath(*asset);
        if (path.empty()) return;
        const auto fps = project.settings().fps;
        entry.update({
            {"project", project.metadata().id.str()}, {"scene", scene->id().str()}, {"path", path},
            {"fps", {{"numerator", fps.numerator}, {"denominator", fps.denominator}}}
        });
        if (trim) {
            const auto& snapshot = trim->beforeSnapshot();
            const auto find = [&](const auto& tracks) -> const editor::Clip* {
                for (const auto& track : tracks) {
                    if (const auto* before = track.findClip(id)) return before;
                }
                return nullptr;
            };
            const auto* before = snapshot.mainTrack.findClip(id);
            if (!before) before = find(snapshot.overlayTracks);
            if (!before) before = find(snapshot.audioTracks);
            if (!before || (before->trimStart() == clip->trimStart() && before->duration() == clip->duration())) {
                return;
            }
            const auto range = [](const editor::Clip& value) {
                return nlohmann::json{{"source_in_ticks", value.trimStart().ticks()},
                                      {"duration_ticks", value.duration().ticks()},
                                      {"start_ticks", value.startTime().ticks()}};
            };
            entry.update({{"operation", "trim"}, {"clip", id.str()}, {"before", range(*before)}, {"after", range(*clip)}});
        } else {
            entry.update({
                {"operation", "split"},
                {"source_in_ticks", clip->trimStart().ticks()},
                {"duration_ticks", split->originalDuration().ticks()},
                {"cut_offset_ticks", (split->position() - clip->startTime()).ticks()},
                {"left", id.str()}, {"right", split->rightId()->str()}
            });
        }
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

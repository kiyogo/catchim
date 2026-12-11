#include "TrainingRecorder.h"

#include "DesktopSession.h"
#include "core/utils/UuidGenerator.h"
#include "editor/EditorEngine.h"
#include "editor/history/commands/TimelineCommands.h"
#include "editor/history/commands/BatchCommand.h"
#include "media/MediaLibrary.h"
#include <QDebug>
#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>

namespace catchim::vecp {
namespace {

nlohmann::json sampleMetadata(const editor::Project& project, const editor::Scene& scene,
                              const editor::Clip* clip, const media::MediaLibrary& library) {
    if (!clip || !isPlainVideo(*clip)) return nullptr;
    const auto asset = library.findAsset(clip->mediaId());
    if (!asset) return nullptr;
    const auto path = absoluteMediaPath(asset->filePath());
    if (path.empty()) return nullptr;
    const auto rate = project.settings().fps;
    return {{"project", project.metadata().id.str()}, {"scene", scene.id().str()}, {"path", path},
            {"fps", {{"numerator", rate.numerator}, {"denominator", rate.denominator}}}};
}

} // namespace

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

bool TrainingRecorder::recordKeep() {
    const auto& selected = engine_.selectedClips();
    if (!file_.isOpen() || selected.size() != 1) return false;
    const auto& project = engine_.project();
    const auto* scene = project.activeScene();
    if (!scene) return false;
    const auto* clip = scene->timeline().findClip(selected.front());
    auto entry = sampleMetadata(project, *scene, clip, library_);
    if (entry.is_null()) return false;
    const auto rate = project.settings().fps;
    const auto frames = clip->duration().toSeconds() * rate.toFps();
    if (clip->trimStart().ticks() < 0 || std::round(frames) < 2) return false;
    entry.update({
        {"schema", "kiyoedit.keep/1"}, {"operation", "keep"}, {"event_id", core::UuidGenerator::generateUUID()},
        {"clip", clip->id().str()}, {"source_in_ticks", clip->trimStart().ticks()},
        {"duration_ticks", clip->duration().ticks()}
    });
    return write(entry);
}

bool TrainingRecorder::recordOrder() {
    if (!file_.isOpen()) return false;
    const auto& project = engine_.project();
    const auto* scene = project.activeScene();
    if (!scene || !isOrderableScene(scene->timeline())) return false;
    auto clips = nlohmann::json::array();
    const auto rate = project.settings().fps;
    if (rate.denominator <= 0 || rate.numerator < rate.denominator || rate.numerator > 1'000'000 ||
        rate.numerator > 240LL * rate.denominator) return false;
    for (const auto& clip : scene->timeline().mainTrack().clips()) {
        const auto metadata = sampleMetadata(project, *scene, &clip, library_);
        if (metadata.is_null() || std::round(clip.duration().toSeconds() * rate.toFps()) < 2) return false;
        clips.push_back({{"clip", clip.id().str()}, {"path", metadata["path"]},
                         {"source_in_ticks", clip.trimStart().ticks()}, {"duration_ticks", clip.duration().ticks()}});
    }
    return write({{"schema", "kiyoedit.order/1"}, {"operation", "order"},
                  {"event_id", core::UuidGenerator::generateUUID()}, {"project", project.metadata().id.str()},
                  {"scene", scene->id().str()}, {"fps", {{"numerator", rate.numerator}, {"denominator", rate.denominator}}},
                  {"clips", std::move(clips)}});
}

bool TrainingRecorder::recordMix() {
    const auto& selection = engine_.selectedClips();
    if (!file_.isOpen() || selection.size() != 2) return false;
    const auto& project = engine_.project();
    const auto* scene = project.activeScene();
    if (!scene) return false;
    const auto& timeline = scene->timeline();
    const auto annotation = [&](const core::ClipId& id, bool requireUnlocked) -> nlohmann::json {
        const auto* clip = timeline.findClip(id);
        const auto* track = timeline.findTrackContainingClip(id);
        if (!clip || !track || (requireUnlocked && track->isLocked())) return nullptr;
        const auto asset = library_.findAsset(clip->mediaId());
        // The second clip may have an approved envelope. Record its underlying static level.
        const auto* curve = clip->findAnimationChannel("volume");
        std::optional<double> gain;
        if (requireUnlocked && curve && !curve->empty()) {
            auto base = *clip;
            base.removeAnimationChannel("volume");
            gain = staticGainDb(base, *track, asset.get());
        } else {
            gain = staticGainDb(*clip, *track, asset.get());
        }
        if (!gain) return nullptr;
        const auto path = absoluteMediaPath(asset->filePath());
        if (path.empty()) return nullptr;
        return {{"clip", id.str()}, {"path", path}, {"start_ticks", clip->startTime().ticks()},
                {"duration_ticks", clip->duration().ticks()}, {"source_in_ticks", clip->trimStart().ticks()},
                {"gain_db", *gain}};
    };
    auto reference = annotation(selection[0], false);
    auto bed = annotation(selection[1], true);
    if (reference.is_null() || bed.is_null()) return false;
    const auto* first = timeline.findClip(selection[0]);
    const auto* second = timeline.findClip(selection[1]);
    const auto overlap = std::min(first->endTime(), second->endTime()) -
                         std::max(first->startTime(), second->startTime());
    if (overlap.ticks() < core::TICKS_PER_SECOND) return false;
    nlohmann::json entry{{"schema", "kiyoedit.mix/1"}, {"operation", "mix"},
                         {"event_id", core::UuidGenerator::generateUUID()}, {"project", project.metadata().id.str()},
                         {"scene", scene->id().str()}, {"reference", std::move(reference)}, {"bed", std::move(bed)}};
    if (const auto* curve = second->findAnimationChannel("volume"); curve && !curve->empty()) {
        auto points = nlohmann::json::array();
        for (const auto& keyframe : curve->keyframes()) {
            if (keyframe.interpolation != editor::KeyframeInterpolation::Linear || !std::isfinite(keyframe.value) ||
                keyframe.value < -60.0 || keyframe.value > 12.0) return false;
            points.push_back({{"time_ticks", keyframe.time.ticks()}, {"gain_db", keyframe.value}});
        }
        if (points.size() < 2) return false;
        entry["schema"] = "kiyoedit.duck/1";
        entry["operation"] = "duck";
        entry["points"] = std::move(points);
    }
    return write(entry);
}

bool TrainingRecorder::recordGrade() {
    const auto& selected = engine_.selectedClips();
    const auto& project = engine_.project();
    const auto* scene = project.activeScene();
    if (!file_.isOpen() || !scene || selected.size() != 2) return false;
    const auto& timeline = scene->timeline();
    const auto sample = [&](const core::ClipId& id, bool target) -> nlohmann::json {
        const auto* clip = timeline.findClip(id);
        const auto* track = timeline.findTrackContainingClip(id);
        if (!clip || !track || (target && track->isLocked())) return nullptr;
        const auto asset = library_.findAsset(clip->mediaId());
        const auto grade = clipGrade(*clip, *track, asset.get());
        if (!grade || target == grade->empty()) return nullptr;
        const auto metadata = sampleMetadata(project, *scene, clip, library_);
        if (metadata.is_null()) return nullptr;
        return {{"clip", id.str()}, {"path", metadata["path"]}, {"source_in_ticks", clip->trimStart().ticks()},
                {"duration_ticks", clip->duration().ticks()}, {"grade", *grade}};
    };

    auto reference = sample(selected[0], false);
    auto target = sample(selected[1], true);
    if (reference.is_null() || target.is_null()) return false;
    return write({{"schema", "kiyoedit.grade/1"}, {"operation", "grade"},
                  {"event_id", core::UuidGenerator::generateUUID()}, {"project", project.metadata().id.str()},
                  {"scene", scene->id().str()}, {"reference", std::move(reference)}, {"target", std::move(target)}});
}

bool TrainingRecorder::recordTransition() {
    const auto& selected = engine_.selectedClips();
    const auto& project = engine_.project();
    const auto* scene = project.activeScene();
    if (!file_.isOpen() || !scene || selected.size() != 2) return false;
    const auto& timeline = scene->timeline();
    const auto* outgoing = timeline.findClip(selected[0]);
    const auto* incoming = timeline.findClip(selected[1]);
    if (!outgoing || !incoming) return false;
    if (outgoing->startTime() > incoming->startTime()) std::swap(outgoing, incoming);
    const auto range = dissolveRange(timeline, *outgoing, *incoming);
    if (!range || range->duration > range->maximum) return false;
    const auto sample = [&](const editor::Clip& clip) -> nlohmann::json {
        const auto metadata = sampleMetadata(project, *scene, &clip, library_);
        if (metadata.is_null()) return nullptr;
        return {{"clip", clip.id().str()}, {"path", metadata["path"]}, {"start_ticks", clip.startTime().ticks()},
                {"source_in_ticks", clip.trimStart().ticks()}, {"duration_ticks", clip.duration().ticks()}};
    };
    auto before = sample(*outgoing), after = sample(*incoming);
    if (before.is_null() || after.is_null()) return false;
    const auto rate = project.settings().fps;
    return write({{"schema", "kiyoedit.transition/1"}, {"operation", "transition"},
                  {"event_id", core::UuidGenerator::generateUUID()}, {"project", project.metadata().id.str()},
                  {"scene", scene->id().str()}, {"fps", {{"numerator", rate.numerator}, {"denominator", rate.denominator}}},
                  {"before", std::move(before)}, {"after", std::move(after)}, {"duration_ticks", range->duration},
                  {"max_duration_ticks", range->maximum}});
}

void TrainingRecorder::record(editor::CommandHistory::Operation operation, const editor::EditorCommand& command) {
    using Operation = editor::CommandHistory::Operation;
    const auto* split = dynamic_cast<const editor::SplitClipCommand*>(&command);
    const auto* trim = dynamic_cast<const editor::ManualTrimCommand*>(&command);
    const auto* removal = dynamic_cast<const editor::DeleteClipCommand*>(&command);
    if (!file_.isOpen() || (!removal && !trim && (!split || !split->fromEditor() || !split->rightId()))) return;
    const auto& timeline = removal ? removal->timeline() : trim ? trim->timeline() : split->timeline();
    const auto& project = engine_.project();
    const auto scene = std::find_if(project.scenes().begin(), project.scenes().end(), [&](const auto& candidate) {
        return &candidate.timeline() == &timeline;
    });
    if (scene == project.scenes().end()) return;
    const auto key = project.metadata().id.str() + "/" + scene->id().str() + "/" +
        (removal ? removal->eventId() : trim ? trim->eventId() : split->rightId()->str());
    const auto* schema = removal ? "kiyoedit.drop/1" : trim ? "kiyoedit.trim/1" : "kiyoedit.split/1";
    nlohmann::json entry{{"schema", schema}, {"event_id", key}};
    if (operation == Operation::Execute) {
        if (removal && !removal->removedClip()) return;
        const auto* clip = removal ? &*removal->removedClip() : timeline.findClip(trim ? trim->clip() : split->leftId());
        const auto metadata = sampleMetadata(project, *scene, clip, library_);
        if (metadata.is_null()) return;
        entry.update(metadata);
        const auto& id = clip->id();
        if (removal) {
            if (clip->trimStart().ticks() < 0 || std::round(clip->duration().toSeconds() * project.settings().fps.toFps()) < 2) {
                return;
            }
            entry.update({{"operation", "drop"}, {"clip", id.str()}, {"source_in_ticks", clip->trimStart().ticks()},
                          {"duration_ticks", clip->duration().ticks()}});
        } else if (trim) {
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

    write(entry);
}

bool TrainingRecorder::write(const nlohmann::json& entry) {
    const auto line = entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (file_.write(line.data(), line.size()) != static_cast<qint64>(line.size()) || !file_.flush()) {
        qWarning() << "VECP recording stopped:" << file_.errorString();
        file_.close();
        return false;
    }
    return true;
}

} // namespace catchim::vecp

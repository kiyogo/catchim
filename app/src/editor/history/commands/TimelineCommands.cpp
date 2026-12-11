#include "TimelineCommands.h"
#include "BatchCommand.h"
#include "core/utils/UuidGenerator.h"
#include <limits>

namespace catchim::editor {

// --- AddClipCommand ---
AddClipCommand::AddClipCommand(Timeline& timeline, core::TrackId trackId, Clip clip)
    : timeline_(timeline)
    , trackId_(std::move(trackId))
    , clip_(std::move(clip))
{
}

bool AddClipCommand::execute() {
    return timeline_.addClip(trackId_, clip_);
}

bool AddClipCommand::undo() {
    auto removed = timeline_.removeClip(clip_.id());
    return removed.has_value();
}

// --- DeleteClipCommand ---
DeleteClipCommand::DeleteClipCommand(Timeline& timeline, core::ClipId clipId)
    : timeline_(timeline)
    , clipId_(std::move(clipId))
    , eventId_(core::UuidGenerator::generateUUID())
{
}

bool DeleteClipCommand::execute() {
    Track* track = timeline_.findTrackContainingClip(clipId_);
    if (!track) return false;

    originalTrackId_ = track->id();
    removedClip_ = timeline_.removeClip(clipId_);
    return removedClip_.has_value();
}

bool DeleteClipCommand::undo() {
    if (!removedClip_.has_value() || !originalTrackId_.has_value()) return false;
    return timeline_.addClip(*originalTrackId_, *removedClip_);
}

// --- MoveClipCommand ---
MoveClipCommand::MoveClipCommand(
    Timeline& timeline,
    core::ClipId clipId,
    core::TrackId targetTrackId,
    core::TimelineTime targetTime
)
    : timeline_(timeline)
    , clipId_(std::move(clipId))
    , targetTrackId_(std::move(targetTrackId))
    , targetTime_(targetTime)
{
}

bool MoveClipCommand::execute() {
    if (!initialized_) {
        Track* track = timeline_.findTrackContainingClip(clipId_);
        if (!track) return false;
        const Clip* clip = track->findClip(clipId_);
        if (!clip) return false;
        prevTrackId_ = track->id();
        prevTime_ = clip->startTime();
        initialized_ = true;
    }
    return timeline_.moveClip(clipId_, targetTrackId_, targetTime_);
}

bool MoveClipCommand::undo() {
    if (!initialized_) return false;
    return timeline_.moveClip(clipId_, prevTrackId_, prevTime_);
}

// --- TrimClipCommand ---
TrimClipCommand::TrimClipCommand(
    Timeline& timeline,
    core::ClipId clipId,
    Edge edge,
    core::TimelineTime newTime
)
    : timeline_(timeline)
    , clipId_(std::move(clipId))
    , edge_(edge)
    , newTime_(newTime)
{
}

bool TrimClipCommand::execute() {
    const Clip* clip = timeline_.findClip(clipId_);
    if (!clip) return false;

    if (!initialized_) {
        prevStartTime_ = clip->startTime();
        prevDuration_ = clip->duration();
        prevTrimStart_ = clip->trimStart();
        initialized_ = true;
    }

    if (edge_ == Edge::Start) {
        return timeline_.trimClipStart(clipId_, newTime_);
    } else {
        return timeline_.trimClipEnd(clipId_, newTime_);
    }
}

bool TrimClipCommand::undo() {
    if (!initialized_) return false;
    Clip* clip = timeline_.findClip(clipId_);
    if (!clip) return false;

    clip->setStartTime(prevStartTime_);
    clip->setDuration(prevDuration_);
    clip->setTrimStart(prevTrimStart_);
    Track* track = timeline_.findTrackContainingClip(clipId_);
    if (track) track->sortClips();
    return true;
}

std::unique_ptr<EditorCommand> makeTrimClipSourceCommand(Timeline& timeline, const core::ClipId& clipId,
                                                        core::TimelineTime sourceIn, core::TimelineTime sourceOut) {
    const auto* clip = timeline.findClip(clipId);
    if (!clip || sourceIn >= sourceOut || clip->duration().ticks() <= 0 || clip->trimStart().ticks() < 0) {
        return nullptr;
    }
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    const auto oldIn = clip->trimStart();
    const auto duration = clip->duration();
    const auto start = clip->startTime();
    if (oldIn.ticks() > maximum - duration.ticks() || start.ticks() > maximum - duration.ticks()) return nullptr;

    const auto oldOut = oldIn + duration;
    if (sourceIn < oldIn || sourceOut > oldOut || (sourceIn == oldIn && sourceOut == oldOut)) return nullptr;

    auto command = std::make_unique<BatchCommand>("Trim Clip Source");
    if (sourceOut < oldOut) {
        command->addCommand(std::make_unique<TrimClipCommand>(
            timeline, clipId, TrimClipCommand::Edge::End, sourceOut - oldIn));
    }
    if (sourceIn > oldIn) {
        command->addCommand(std::make_unique<TrimClipCommand>(
            timeline, clipId, TrimClipCommand::Edge::Start, start + (sourceIn - oldIn)));
    }
    return command;
}

// --- SplitClipCommand ---
SplitClipCommand::SplitClipCommand(Timeline& timeline, core::ClipId clipId,
                                   core::TimelineTime splitTime, std::optional<core::ClipId> rightId,
                                   bool fromEditor)
    : timeline_(timeline)
    , clipId_(std::move(clipId))
    , splitTime_(splitTime)
    , rightId_(std::move(rightId))
    , fromEditor_(fromEditor)
{
}

bool SplitClipCommand::execute() {
    const Clip* clip = timeline_.findClip(clipId_);
    if (!clip) return false;
    prevDuration_ = clip->duration();

    auto [leftId, rightId] = timeline_.splitClip(clipId_, splitTime_, rightId_);
    if (rightId.has_value()) {
        rightId_ = std::move(rightId);
        return true;
    }
    return false;
}

bool SplitClipCommand::undo() {
    if (!rightId_ || !timeline_.findClip(clipId_)) return false;
    if (!timeline_.removeClip(*rightId_)) return false;

    // Removing from the same track invalidates pointers to its clips.
    timeline_.findClip(clipId_)->setDuration(prevDuration_);
    return true;
}

} // namespace catchim::editor

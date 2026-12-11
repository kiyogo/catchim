#include "editor/history/commands/AdvancedTimelineCommands.h"
#include "core/logging/Logger.h"
#include <algorithm>
#include <iterator>
#include <limits>

namespace catchim::editor {

// ==================== DuplicateClipCommand ====================

DuplicateClipCommand::DuplicateClipCommand(
    Timeline& timeline,
    core::ClipId sourceClipId,
    std::optional<core::TimelineTime> targetStartTime
) : m_timeline(timeline),
    m_sourceClipId(std::move(sourceClipId)),
    m_targetStartTime(targetStartTime),
    m_duplicatedClipId(core::ClipId::generate()) {}

bool DuplicateClipCommand::execute() {
    const Clip* srcClip = m_timeline.findClip(m_sourceClipId);
    if (!srcClip) {
        LOG_ERROR("DuplicateClipCommand failed: source clip {} not found", m_sourceClipId.str());
        return false;
    }

    Track* track = m_timeline.findTrackContainingClip(m_sourceClipId);
    if (!track) {
        LOG_ERROR("DuplicateClipCommand failed: track containing source clip not found");
        return false;
    }

    m_trackId = track->id();

    core::TimelineTime newStart = m_targetStartTime.value_or(srcClip->endTime());
    if (!track->canPlace(newStart, srcClip->duration())) {
        // If target slot is blocked, place at end of track
        newStart = track->maxEndTime();
    }

    Clip clone = srcClip->clone(m_duplicatedClipId);
    clone.setStartTime(newStart);
    m_duplicatedClip = clone;

    track->insertClip(std::move(clone));
    return true;
}

bool DuplicateClipCommand::undo() {
    auto removed = m_timeline.removeClip(m_duplicatedClipId);
    return removed.has_value();
}

// ==================== SplitLeftCommand ====================

SplitLeftCommand::SplitLeftCommand(
    Timeline& timeline,
    core::ClipId clipId,
    core::TimelineTime splitTime
) : m_timeline(timeline),
    m_clipId(std::move(clipId)),
    m_splitTime(splitTime) {}

bool SplitLeftCommand::execute() {
    Clip* clip = m_timeline.findClip(m_clipId);
    if (!clip) return false;

    Track* track = m_timeline.findTrackContainingClip(m_clipId);
    if (!track) return false;
    m_trackId = track->id();

    m_originalClip = *clip;

    auto [leftId, rightId] = m_timeline.splitClip(m_clipId, m_splitTime);
    if (!leftId.has_value() || !rightId.has_value()) {
        return false;
    }

    m_rightClipId = *rightId;

    // Delete left portion
    auto removedLeft = m_timeline.removeClip(*leftId);
    return removedLeft.has_value();
}

bool SplitLeftCommand::undo() {
    // Remove right clip
    m_timeline.removeClip(m_rightClipId);

    // Restore original clip
    if (!m_originalClip.has_value()) return false;

    Track* track = m_timeline.findTrack(m_trackId);
    if (!track) return false;

    Clip restored = *m_originalClip;
    track->insertClip(std::move(restored));
    return true;
}

// ==================== SplitRightCommand ====================

SplitRightCommand::SplitRightCommand(
    Timeline& timeline,
    core::ClipId clipId,
    core::TimelineTime splitTime
) : m_timeline(timeline),
    m_clipId(std::move(clipId)),
    m_splitTime(splitTime) {}

bool SplitRightCommand::execute() {
    Clip* clip = m_timeline.findClip(m_clipId);
    if (!clip) return false;

    if (m_splitTime <= clip->startTime() || m_splitTime >= clip->endTime()) {
        return false;
    }

    m_originalDuration = clip->duration();
    core::TimelineTime newDuration = m_splitTime - clip->startTime();

    return m_timeline.trimClipEnd(m_clipId, newDuration);
}

bool SplitRightCommand::undo() {
    return m_timeline.trimClipEnd(m_clipId, m_originalDuration);
}

// ==================== RippleDeleteCommand ====================

RippleDeleteCommand::RippleDeleteCommand(
    Timeline& timeline,
    core::ClipId clipId
) : m_timeline(timeline),
    m_clipId(std::move(clipId)) {}

bool RippleDeleteCommand::execute() {
    Clip* clip = m_timeline.findClip(m_clipId);
    if (!clip) return false;

    Track* track = m_timeline.findTrackContainingClip(m_clipId);
    if (!track) return false;

    m_trackId = track->id();
    m_deletedStartTime = clip->startTime();
    m_deletedDuration = clip->duration();

    auto removed = m_timeline.removeClip(m_clipId);
    if (!removed.has_value()) return false;
    m_deletedClip = removed;

    // Shift subsequent clips left by deleted duration
    core::TimelineTime negDelta = core::TimelineTime::fromTicks(-m_deletedDuration.ticks());
    m_timeline.applyRipple(m_trackId, m_deletedStartTime, negDelta);
    return true;
}

bool RippleDeleteCommand::undo() {
    if (!m_deletedClip.has_value()) return false;
    Track* track = m_timeline.findTrack(m_trackId);
    if (!track) return false;

    // Shift clips back right
    m_timeline.applyRipple(m_trackId, m_deletedStartTime, m_deletedDuration);

    // Re-insert clip
    Clip restored = *m_deletedClip;
    track->insertClip(std::move(restored));
    return true;
}

bool CloseTimelineGapsCommand::execute() {
    using core::TimelineTime;
    using Span = std::pair<TimelineTime, TimelineTime>;
    struct Gap {
        TimelineTime start, end, removedBefore;
    };

    removed_.reset();
    clipStarts_.clear();
    bookmarkTimings_.clear();
    const auto tracks = timeline_.allTracks();
    const auto limit = std::numeric_limits<std::int64_t>::max();
    std::vector<Span> spans;
    for (const auto* track : tracks) {
        for (const auto& clip : track->clips()) {
            const auto start = clip.startTime();
            const auto duration = clip.duration();
            if (start.ticks() < 0 || duration.ticks() <= 0 || start.ticks() > limit - duration.ticks()) return false;
            spans.emplace_back(start, start + duration);
        }
    }
    std::sort(spans.begin(), spans.end());
    std::vector<Gap> gaps;
    TimelineTime covered;
    TimelineTime removed;
    for (const auto& [start, end] : spans) {
        if (start > covered) {
            gaps.push_back({covered, start, removed});
            removed += start - covered;
        }
        covered = std::max(covered, end);
    }
    if (gaps.empty()) {
        removed_ = TimelineTime::zero();
        return allowNoChange_;
    }

    const auto compact = [&](TimelineTime time) {
        auto next = std::upper_bound(gaps.begin(), gaps.end(), time,
            [](TimelineTime value, const Gap& gap) { return value < gap.start; });
        if (next == gaps.begin()) return time;
        const auto& gap = *std::prev(next);
        return time - gap.removedBefore - (std::min(time, gap.end) - gap.start);
    };

    std::vector<std::pair<Clip*, TimelineTime>> moves;
    for (auto* track : tracks) {
        for (auto& clip : track->clips()) {
            const auto start = compact(clip.startTime());
            if (start == clip.startTime()) continue;
            if (track->isLocked()) return false;
            moves.emplace_back(&clip, start);
            clipStarts_.emplace(clip.id(), clip.startTime());
        }
    }
    auto bookmarks = timeline_.bookmarks();
    for (auto& bookmark : bookmarks) {
        const auto start = compact(bookmark.time);
        auto duration = bookmark.duration;
        if (duration) {
            if (duration->ticks() < 0 || bookmark.time.ticks() > limit - duration->ticks()) return false;
            duration = compact(bookmark.time + *duration) - start;
        }
        if (start != bookmark.time || duration != bookmark.duration) {
            bookmarkTimings_.emplace(bookmark.id, BookmarkTiming{bookmark.time, bookmark.duration});
            bookmark.time = start;
            bookmark.duration = duration;
        }
    }
    for (const auto& [clip, start] : moves) clip->setStartTime(start);
    timeline_.setBookmarks(std::move(bookmarks));
    removed_ = removed;
    return true;
}

bool CloseTimelineGapsCommand::undo() {
    if (!removed_) return false;
    std::vector<std::pair<Clip*, core::TimelineTime>> moves;
    for (auto* track : timeline_.allTracks()) {
        for (auto& clip : track->clips()) {
            if (auto start = clipStarts_.find(clip.id()); start != clipStarts_.end()) {
                moves.emplace_back(&clip, start->second);
            }
        }
    }
    if (moves.size() != clipStarts_.size()) return false;
    for (const auto& [clip, start] : moves) clip->setStartTime(start);
    for (auto& bookmark : timeline_.bookmarks()) {
        if (auto original = bookmarkTimings_.find(bookmark.id); original != bookmarkTimings_.end()) {
            bookmark.time = original->second.start;
            bookmark.duration = original->second.duration;
        }
    }
    if (!bookmarkTimings_.empty()) timeline_.sortBookmarks();
    return true;
}

} // namespace catchim::editor

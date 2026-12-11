#include "DesktopSession.h"

#include "audio/AudioPlaybackEngine.h"

#include "editor/EditorEngine.h"
#include "editor/timeline/ElementUtils.h"
#include "editor/history/commands/AdvancedTimelineCommands.h"
#include "editor/history/commands/BatchCommand.h"
#include "editor/history/commands/ElementCommands.h"
#include "editor/history/commands/EffectCommands.h"
#include "editor/history/commands/KeyframeCommands.h"
#include "editor/history/commands/TimelineCommands.h"
#include "media/MediaLibrary.h"
#include <array>
#include <cmath>
#include <initializer_list>
#include <unordered_map>
#include <limits>
#include <unordered_set>
#include <nlohmann/json.hpp>

namespace catchim::vecp {
namespace {

using nlohmann::json;
using core::TimelineTime;
constexpr auto version = "0.1";
constexpr std::size_t maxBatch = 256;
constexpr std::uint64_t maxFrames = 1'000'000'000;

struct GradeControl {
    const char* name;
    double min;
    double max;
};

constexpr std::array gradeControls{
    GradeControl{"exposure", -4., 4.},
    GradeControl{"saturation", -1., 2.},
    GradeControl{"temperature", -1., 1.}
};

constexpr auto crossDissolve = "Cross Dissolve";
constexpr auto maxDissolveTicks = 10 * core::TICKS_PER_SECOND;

std::optional<std::int64_t> dissolveDuration(const editor::Clip& clip) {
    const auto type = clip.getParam<std::string>("transition.type", "");
    const auto seconds = clip.getParam("transition.duration", 0.0);
    if (type.empty() || seconds == 0.0) return 0;
    if (type != crossDissolve || !std::isfinite(seconds) || seconds < 0.0 || seconds > 10.0) {
        return std::nullopt;
    }
    return TimelineTime::fromSeconds(seconds).ticks();
}

bool validGradeValue(const json& value, const GradeControl& control) {
    if (!value.is_number()) return false;
    const auto amount = value.get<double>();
    return std::isfinite(amount) && amount >= control.min && amount <= control.max;
}

bool fields(const json& object, std::initializer_list<const char*> names) {
    if (!object.is_object() || object.size() != names.size()) return false;
    for (const auto* name : names) {
        if (!object.contains(name)) return false;
    }
    return true;
}

bool validId(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    for (auto ch : id) {
        if (!(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z') &&
            !(ch >= '0' && ch <= '9') && ch != '_' && ch != '-') return false;
    }
    return true;
}

bool validRate(core::FrameRate rate) {
    return rate.denominator > 0 && rate.numerator >= rate.denominator &&
           rate.numerator <= 1'000'000 && rate.numerator <= 240LL * rate.denominator;
}

// Round a frame position to ticks once. Splitting the quotient
// and remainder keeps valid VECP values within int64 on all desktop compilers.
std::int64_t offsetTicks(std::uint64_t frames, core::FrameRate rate) {
    const auto count = static_cast<std::int64_t>(frames);
    const auto scale = core::TICKS_PER_SECOND * rate.denominator;
    return (count / rate.numerator) * scale +
           ((count % rate.numerator) * scale + rate.numerator / 2) / rate.numerator;
}

json inspect(const editor::EditorEngine& engine, const editor::Timeline& timeline,
             const media::MediaLibrary& library) {
    const auto& project = engine.project();
    const auto rate = project.settings().fps;
    auto tracks = json::array();
    auto videoSources = json::object();
    for (const auto* track : timeline.allTracks()) {
        auto clips = json::array();
        for (const auto& clip : track->clips()) {
            const bool video = clip.type() == editor::ClipType::Video;
            const auto asset = video || clip.type() == editor::ClipType::Audio
                ? library.findAsset(clip.mediaId()) : nullptr;
            const auto path = asset ? absoluteMediaPath(asset->filePath()) : std::string{};
            if (video && !videoSources.contains(clip.mediaId().str())) {
                videoSources[clip.mediaId().str()] = path.empty() ? json(nullptr) : json(path);
            }
            json observed{{"id", clip.id().str()}, {"type", editor::clipTypeToString(clip.type())},
                          {"media", clip.mediaId().str()}, {"start_ticks", clip.startTime().ticks()},
                          {"duration_ticks", clip.duration().ticks()}, {"source_in_ticks", clip.trimStart().ticks()},
                          {"plain_video", isPlainVideo(clip)}};
            if (const auto duration = dissolveDuration(clip); video && duration) {
                observed["dissolve_ticks"] = *duration;
            }
            if (const auto grade = clipGrade(clip, *track, asset.get()); grade && !path.empty()) {
                observed["color_grade"] = *grade;
            }
            if (const auto gain = staticGainDb(clip, *track, asset.get()); gain && !path.empty()) {
                observed["static_audio"] = {{"path", path}, {"gain_db", *gain}};
            }
            if (const auto* volume = clip.findAnimationChannel("volume"); volume && !volume->empty()) {
                auto points = json::array();
                for (const auto& point : volume->keyframes()) {
                    points.push_back({{"time_ticks", point.time.ticks()}, {"gain_db", point.value}});
                }
                observed["audio_gain_points"] = std::move(points);
            }
            clips.push_back(std::move(observed));
        }
        tracks.push_back({{"id", track->id().str()}, {"locked", track->isLocked()}, {"clips", std::move(clips)}});
    }
    auto selection = json::array();
    for (const auto& id : engine.selectedClips()) selection.push_back(id.str());
    return {{"project", project.metadata().id.str()}, {"scene", project.currentSceneId().str()},
            {"fps", {{"numerator", rate.numerator}, {"denominator", rate.denominator}}},
            {"canvas", {{"width", project.settings().canvasSize.width}, {"height", project.settings().canvasSize.height}}},
            {"ticks_per_second", core::TICKS_PER_SECOND}, {"tracks", std::move(tracks)},
            {"main_track", timeline.mainTrack().id().str()}, {"orderable", isOrderableScene(timeline)},
            {"orderable_with_anchored_audio", isOrderableScene(timeline, true)},
            {"video_sources", std::move(videoSources)}, {"selected_clips", std::move(selection)}};
}


struct EditError {
    const char* code;
    const char* message;
};

using PreparedEdit = std::variant<std::unique_ptr<editor::EditorCommand>, EditError>;

PreparedEdit prepareEdit(editor::Timeline& timeline, const media::MediaLibrary& library, const json& action,
                         core::FrameRate rate, std::unordered_set<std::string>& targets,
                         std::unordered_set<std::string>& created) {
    if (!action.is_object() || !action.contains("type") || !action.contains("clip") ||
        !action["clip"].is_string()) {
        return EditError{"invalid_action", "Expected a timeline edit with a clip ID"};
    }

    const core::ClipId id(action["clip"].get<std::string>());
    const auto* clip = timeline.findClip(id);
    if (!clip) return EditError{"not_found", "The clip is absent from the active scene"};
    if (!targets.insert(id.str()).second) {
        return EditError{"invalid_action", "A desktop batch may target each original clip only once"};
    }
    if (action["type"] == "color.grade") {
        if (!fields(action, {"type", "clip", "params"}) ||
            !fields(action["params"], {"exposure", "saturation", "temperature"})) {
            return EditError{"invalid_action", "Color grade requires exposure, saturation and temperature"};
        }
        const auto& params = action["params"];
        for (const auto& control : gradeControls) {
            if (!validGradeValue(params[control.name], control)) {
                return EditError{"invalid_action", "Color grade parameters are outside the native renderer range"};
            }
        }
        const auto* track = timeline.findTrackContainingClip(id);
        const auto asset = library.findAsset(clip->mediaId());
        if (!track || track->isLocked() || !clipGrade(*clip, *track, asset.get())) {
            return EditError{"invalid_action", "Color grade requires compatible visible video on an unlocked track"};
        }
        if (clip->effects().empty()) {
            return std::make_unique<editor::AddClipEffectCommand>(timeline, track->id(), id, "color-grading", params);
        }
        return std::make_unique<editor::UpdateClipEffectParamsCommand>(
            timeline, track->id(), id, clip->effects().front().id, params);
    }
    if (action["type"] == "audio.set_gain_envelope") {
        if (!fields(action, {"type", "clip", "points"}) || !action["points"].is_array() ||
            action["points"].size() < 2 || action["points"].size() > 1024) {
            return EditError{"invalid_action", "Expected 2–1024 points for audio.set_gain_envelope"};
        }
        const auto* track = timeline.findTrackContainingClip(id);
        const auto asset = library.findAsset(clip->mediaId());
        const auto base = track ? staticGainDb(*clip, *track, asset.get()) : std::nullopt;
        if (!track || track->isLocked() || !base) {
            return EditError{"invalid_action", "Envelope requires static, audible, unprocessed audio on an unlocked track"};
        }
        const auto duration = static_cast<std::uint64_t>(clip->duration().ticks());
        editor::AnimationChannel channel("volume", *base);
        auto& keyframes = channel.keyframes();
        keyframes.reserve(action["points"].size());
        for (const auto& point : action["points"]) {
            if (!fields(point, {"time_ticks", "gain_db"}) || !point["time_ticks"].is_number_unsigned() ||
                !point["gain_db"].is_number()) {
                return EditError{"invalid_action", "Each envelope point needs clip-local ticks and a gain in dB"};
            }
            const auto ticks = point["time_ticks"].get<std::uint64_t>();
            const auto gain = point["gain_db"].get<double>();
            if (ticks > duration || (!keyframes.empty() && ticks <= static_cast<std::uint64_t>(keyframes.back().time.ticks())) ||
                !std::isfinite(gain) || gain != audio::AudioPlaybackEngine::clampDb(gain)) {
                return EditError{"invalid_action", "Envelope ticks must increase within the clip and gain must be in [-60, 12] dB"};
            }
            keyframes.push_back({TimelineTime::fromTicks(static_cast<std::int64_t>(ticks)), gain});
        }
        if (keyframes.front().time != TimelineTime::zero() || keyframes.back().time != clip->duration()) {
            return EditError{"invalid_action", "The first and last envelope points must cover the full clip"};
        }
        return std::make_unique<editor::ReplaceAnimationChannelCommand>(timeline, id, std::move(channel));
    }
    if (action["type"] == "audio.set_gain") {
        if (!fields(action, {"type", "clip", "gain_db"}) || !action["gain_db"].is_number()) {
            return EditError{"invalid_action", "Expected audio.set_gain with a clip ID and gain in dB"};
        }
        const auto gain = action["gain_db"].get<double>();
        if (!std::isfinite(gain) || gain != audio::AudioPlaybackEngine::clampDb(gain)) {
            return EditError{"invalid_action", "Clip gain must be in [-60, 12] dB"};
        }
        const auto* track = timeline.findTrackContainingClip(id);
        const auto asset = library.findAsset(clip->mediaId());
        if (!track || track->isLocked() || !staticGainDb(*clip, *track, asset.get())) {
            return EditError{"invalid_action", "Gain requires an audible, unprocessed clip on an unlocked track"};
        }
        return std::make_unique<editor::UpdateElementsCommand>(timeline, std::vector<editor::ElementPatch>{
            {track->id(), id, {{"volume", gain}, {"audio.volumeUnit", "db"}}}
        });
    }
    if (!isPlainVideo(*clip)) {
        return EditError{"invalid_action", "Timeline edits require forward 1x video without keyframes"};
    }
    if (action["type"] == "timeline.delete") {
        if (!fields(action, {"type", "clip"})) {
            return EditError{"invalid_action", "Expected timeline.delete with a clip ID"};
        }
        const auto* track = timeline.findTrackContainingClip(id);
        if (!track || track->isLocked()) {
            return EditError{"invalid_action", "Cannot delete a clip on a locked track"};
        }
        return std::make_unique<editor::DeleteClipCommand>(timeline, id);
    }
    if (action["type"] == "timeline.trim") {
        if (!fields(action, {"type", "clip", "source"}) || !fields(action["source"], {"start", "end"}) ||
            !action["source"]["start"].is_number_unsigned() || !action["source"]["end"].is_number_unsigned()) {
            return EditError{"invalid_action", "Expected timeline.trim with source start and end frames"};
        }
        const auto from = action["source"]["start"].get<std::uint64_t>();
        const auto to = action["source"]["end"].get<std::uint64_t>();
        if (from >= to || to > maxFrames) {
            return EditError{"invalid_action", "Trim source range must be nonempty and within the frame limit"};
        }
        auto command = editor::makeTrimClipSourceCommand(timeline, id, TimelineTime::fromTicks(offsetTicks(from, rate)),
                                                        TimelineTime::fromTicks(offsetTicks(to, rate)));
        if (!command) {
            return EditError{"invalid_action", "Desktop trim must shorten the source range within native edit constraints"};
        }
        return command;
    }

    if (action["type"] != "timeline.split" || !fields(action, {"type", "clip", "at", "right"}) ||
        !action["right"].is_string() || !action["at"].is_number_unsigned()) {
        return EditError{"invalid_action", "Expected timeline.split with clip, at and right"};
    }
    const core::ClipId right(action["right"].get<std::string>());
    const auto at = action["at"].get<std::uint64_t>();
    if (!validId(right.str()) || timeline.findClip(right) || !created.insert(right.str()).second ||
        at == 0 || at > maxFrames) {
        return EditError{"invalid_action", "Use a fresh VECP right ID and a positive frame offset"};
    }
    const auto offset = offsetTicks(at, rate);
    if (offset >= clip->duration().ticks() ||
        clip->startTime().ticks() > std::numeric_limits<std::int64_t>::max() - clip->duration().ticks() ||
        clip->trimStart().ticks() > std::numeric_limits<std::int64_t>::max() - offset) {
        return EditError{"invalid_action", "Split offset must be strictly inside the clip"};
    }
    return std::make_unique<editor::SplitClipCommand>(timeline, id,
                                                     clip->startTime() + TimelineTime::fromTicks(offset), right);
}

json editResult(const editor::Timeline& timeline, const json& action,
                const editor::CloseTimelineGapsCommand* closeGaps) {
    if (action["type"] == "timeline.close_gaps") {
        return {{"removed_ticks", closeGaps->removedDuration()->ticks()},
                {"duration_ticks", timeline.totalDuration().ticks()}};
    }
    if (action["type"] == "timeline.split") {
        return {{"left", action["clip"]}, {"right", action["right"]}};
    }
    if (action["type"] == "timeline.delete") return {{"clip", action["clip"]}};
    if (action["type"] == "color.grade") return {{"clip", action["clip"]}, {"params", action["params"]}};
    if (action["type"] == "audio.set_gain_envelope") return {{"clip", action["clip"]}, {"points", action["points"].size()}};
    if (action["type"] == "audio.set_gain") return {{"clip", action["clip"]}, {"gain_db", action["gain_db"]}};
    const auto* clip = timeline.findClip(core::ClipId(action["clip"].get<std::string>()));
    return {{"clip", action["clip"]}, {"start_ticks", clip->startTime().ticks()},
            {"duration_ticks", clip->duration().ticks()}, {"source_in_ticks", clip->trimStart().ticks()}};
}

} // namespace

std::optional<DissolveRange> dissolveRange(const editor::Timeline& timeline, const editor::Clip& outgoing,
                                          const editor::Clip& incoming) {
    const auto eligible = [](const editor::Clip& clip) {
        const auto start = clip.startTime().ticks();
        const auto duration = clip.duration().ticks();
        return isPlainVideo(clip) && !clip.isHidden() && start >= 0 && clip.trimStart().ticks() >= 0 &&
               duration > 0 && duration <= std::numeric_limits<std::int64_t>::max() - start;
    };
    if (!eligible(outgoing) || !eligible(incoming) || outgoing.startTime() >= incoming.startTime() ||
        outgoing.endTime() <= incoming.startTime() || outgoing.endTime() > incoming.endTime()) {
        return std::nullopt;
    }
    const auto oldDuration = dissolveDuration(incoming);
    if (!oldDuration) return std::nullopt;
    int outgoingLayer = -1, incomingLayer = -1;
    const auto checkTrack = [&](const editor::Track& track, int layer) {
        if (track.isHidden()) return true;
        for (const auto& clip : track.clips()) {
            if (&clip == &outgoing || &clip == &incoming) {
                if (track.isLocked()) return false;
                (&clip == &outgoing ? outgoingLayer : incomingLayer) = layer;
            } else if (!clip.isHidden() && editor::ElementUtils::isVisualElement(clip) &&
                       clip.startTime() < outgoing.endTime() && clip.endTime() > incoming.startTime()) {
                return false;
            }
        }
        return true;
    };
    if (!checkTrack(timeline.mainTrack(), 0)) return std::nullopt;
    int layer = 0;
    for (const auto& track : timeline.overlayTracks()) {
        if (!checkTrack(track, ++layer)) return std::nullopt;
    }
    if (outgoingLayer < 0 || incomingLayer <= outgoingLayer) return std::nullopt;
    const auto overlap = (outgoing.endTime() - incoming.startTime()).ticks();
    return DissolveRange{*oldDuration, std::min<std::int64_t>(overlap, maxDissolveTicks)};
}

std::string absoluteMediaPath(const std::filesystem::path& source) {
    if (source.empty()) return {};
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(source, ec);
    if (ec) return {};
    const auto path = absolute.generic_u8string();
    return {path.begin(), path.end()};
}

std::optional<json> clipGrade(const editor::Clip& clip, const editor::Track& track,
                              const media::MediaAsset* asset) {
    if (!isPlainVideo(clip) || clip.isHidden() || track.isHidden() || !clip.masks().empty() ||
        !asset || !asset->hasVideo() || clip.duration().ticks() <= 0 || clip.trimStart().ticks() < 0) return std::nullopt;
    const auto& effects = clip.effects();
    if (effects.empty()) return json::object();
    if (effects.size() != 1) return std::nullopt;
    const auto& grade = effects.front();
    if (!grade.enabled || (grade.type != "color-grading" && grade.type != "color_grading") ||
        !grade.params.is_object()) return std::nullopt;
    for (const auto* neutral : {"brightness", "contrast", "tint", "hue", "gamma"}) {
        const auto item = grade.params.find(neutral);
        const double expected = std::string_view(neutral) == "gamma" ? 1. : 0.;
        if (item != grade.params.end() && (!item->is_number() || item->get<double>() != expected)) return std::nullopt;
    }
    auto params = json::object();
    for (const auto& control : gradeControls) {
        const auto item = grade.params.find(control.name);
        if (item != grade.params.end() && !validGradeValue(*item, control)) return std::nullopt;
        params[control.name] = item == grade.params.end() ? json(0.) : *item;
    }
    return params;
}

std::optional<double> staticGainDb(const editor::Clip& clip, const editor::Track& track,
                                   const media::MediaAsset* asset) {
    const auto duration = clip.duration().ticks();
    const auto start = clip.startTime().ticks();
    const auto source = clip.trimStart().ticks();
    const auto* volume = clip.findAnimationChannel("volume");
    const auto transition = clip.getParam<std::string>("transition.type", "");
    const bool transitionFades = clip.getParam<double>("transition.duration", 0.0) > 0.0 &&
        (transition == "Fade In" || transition == "Fade Out" || transition == "Fade In/Out");
    if (!asset || !asset->hasAudio() || (clip.type() != editor::ClipType::Audio && clip.type() != editor::ClipType::Video) ||
        duration <= 0 || start < 0 || source < 0 || duration > std::numeric_limits<std::int64_t>::max() - start ||
        duration > std::numeric_limits<std::int64_t>::max() - source ||
        clip.getParam<double>("speed", 1.0) != 1.0 || clip.getParam<bool>("reversed", false) ||
        (volume && !volume->empty()) || audio::findAudioProcessingPreset(clip.getParam<std::string>("audio.processingPresetId", "")) ||
        clip.getParam<double>("audio.fadeIn", 0.0) > 0.0 || clip.getParam<double>("audio.fadeOut", 0.0) > 0.0 ||
        transitionFades) return std::nullopt;
    const auto gain = audio::AudioPlaybackEngine::resolveEffectiveAudioGain(clip, track.isMuted(), TimelineTime::zero());
    if (gain <= 0.0 || !std::isfinite(gain)) return std::nullopt;
    return audio::AudioPlaybackEngine::clampDb(audio::AudioPlaybackEngine::linearToDb(gain));
}

bool isOrderableScene(const editor::Timeline& timeline, bool anchorAudio) {
    const auto& main = timeline.mainTrack();
    if (main.isLocked() || main.isHidden() || !timeline.bookmarks().empty() ||
        main.clips().size() < 2 || main.clips().size() > maxBatch) return false;
    for (const auto& track : timeline.overlayTracks()) {
        if (!track.clips().empty()) return false;
    }
    if (!anchorAudio) {
        for (const auto& track : timeline.audioTracks()) {
            if (!track.clips().empty()) return false;
        }
    }
    std::int64_t cursor = 0;
    for (const auto& clip : main.clips()) {
        const auto duration = clip.duration().ticks();
        if (!isPlainVideo(clip) || clip.startTime().ticks() != cursor || clip.trimStart().ticks() < 0 ||
            duration <= 0 || duration > std::numeric_limits<std::int64_t>::max() - cursor) return false;
        cursor += duration;
    }
    return true;
}

bool isPlainVideo(const editor::Clip& clip) {
    return clip.type() == editor::ClipType::Video && clip.getParam("speed", 1.0) == 1.0 &&
           !clip.getParam("reversed", false) && clip.animationChannels().empty();
}

json DesktopSession::reply(const char* key, json body) const {
    return {{"protocol", "VECP"}, {"version", version},
            {"revision", engine_.editRevision()}, {key, std::move(body)}};
}

DesktopResponse DesktopSession::dispatch(std::string_view line, bool canEdit) {
    const auto error = [&](const char* code, const char* message) {
        return reply("error", {{"code", code}, {"message", message}});
    };
    const auto actionError = [&](std::size_t index, const char* code, const char* message) {
        return reply("error", {{"code", code}, {"message", message}, {"action_index", index}});
    };

    if (line.size() >= maxRequestBytes) return error("invalid_request", "Input line exceeds the size limit");
    const auto envelope = json::parse(line, nullptr, false);
    if (!fields(envelope, {"protocol", "version", "request"}) ||
        !envelope["protocol"].is_string() || !envelope["version"].is_string()) {
        return error("invalid_request", "Expected a VECP envelope");
    }
    if (envelope["protocol"] != "VECP" || envelope["version"] != version) {
        return error("unsupported_version", "Use protocol VECP and version 0.1");
    }
    const auto& request = envelope["request"];
    if (!request.is_object() || !request.contains("type") || !request["type"].is_string()) {
        return error("invalid_request", "Expected a request type");
    }
    const auto& type = request["type"];
    if (type == "capabilities" && fields(request, {"type"})) {
        auto requests = json::array({"capabilities", "timeline.inspect", "transition.inspect", "actions.apply", "project.save"});
        if (exportAvailable_) requests.push_back("export.video");
        return reply("result", {{"backend", "catchim.desktop"}, {"requests", std::move(requests)},
                                {"actions", {"timeline.split", "timeline.trim", "timeline.delete", "timeline.close_gaps",
                                             "timeline.reorder", "audio.set_gain", "audio.set_gain_envelope", "color.grade", "transition.set"}},
                                {"max_batch", maxBatch},
                                {"max_line_bytes", maxRequestBytes}});
    }
    auto* timeline = engine_.activeTimeline();
    if (!timeline) return error("no_project", "Open a project first");
    if (type == "timeline.inspect" && fields(request, {"type"})) {
        return reply("result", inspect(engine_, *timeline, library_));
    }
    const auto transitionRange = [&](const json& edit) -> std::optional<DissolveRange> {
        if (!edit["before"].is_string() || !edit["clip"].is_string()) return std::nullopt;
        const auto* outgoing = timeline->findClip(core::ClipId(edit["before"].get<std::string>()));
        const auto* incoming = timeline->findClip(core::ClipId(edit["clip"].get<std::string>()));
        if (!outgoing || !incoming) return std::nullopt;
        return dissolveRange(*timeline, *outgoing, *incoming);
    };
    if (type == "transition.inspect") {
        if (!fields(request, {"type", "before", "clip"})) {
            return error("invalid_request", "Expected transition.inspect with outgoing and incoming clips");
        }
        const auto range = transitionRange(request);
        if (!range) return error("invalid_action", "Transition needs two visible overlapping video clips in layer order");
        return reply("result", {{"duration_ticks", range->duration}, {"max_duration_ticks", range->maximum}});
    }
    if (type == "project.save") {
        if (!fields(request, {"type", "expected_revision", "path"}) ||
            !request["expected_revision"].is_number_unsigned() || !request["path"].is_string()) {
            return error("invalid_request", "Expected project.save with a revision and output path");
        }
        const auto revision = request["expected_revision"].get<std::uint64_t>();
        if (revision != engine_.editRevision()) {
            return error("revision_conflict", "Inspect the current desktop timeline and retry");
        }
        if (!canEdit) return error("editor_busy", "Finish the native gesture or dialog before saving a copy");
        auto path = request["path"].get<std::string>();
        if (path.empty() || path.find('\0') != std::string::npos) {
            return error("save_failed", "Use a new .catchim or .json path");
        }
        return DesktopProjectSave{revision, std::move(path)};
    }
    if (type == "export.video") {
        if (!fields(request, {"type", "expected_revision", "path", "width", "height"}) ||
            !request["expected_revision"].is_number_unsigned() || !request["path"].is_string() ||
            !request["width"].is_number_unsigned() || !request["height"].is_number_unsigned()) {
            return error("invalid_request", "Expected export.video with a revision, output path and dimensions");
        }
        const auto revision = request["expected_revision"].get<std::uint64_t>();
        if (revision != engine_.editRevision()) {
            return error("revision_conflict", "Inspect the current desktop timeline and retry");
        }
        if (!canEdit) return error("editor_busy", "Finish the native gesture or dialog before exporting");
        if (!exportAvailable_) return error("render_failed", "Desktop MP4 export is unavailable");
        const auto width = request["width"].get<std::uint64_t>();
        const auto height = request["height"].get<std::uint64_t>();
        auto path = request["path"].get<std::string>();
        if (width < 2 || width > 4096 || width % 2 || height < 2 || height > 4096 || height % 2 ||
            path.empty() || path.find('\0') != std::string::npos) {
            return error("render_failed", "Use a new MP4 path and even dimensions in [2, 4096]");
        }
        return DesktopExport{revision, std::move(path), static_cast<int>(width), static_cast<int>(height)};
    }
    if (type != "actions.apply" || !fields(request, {"type", "expected_revision", "actions"}) ||
        !request["expected_revision"].is_number_unsigned() || !request["actions"].is_array()) {
        return error("invalid_request", "Unsupported or malformed desktop request");
    }
    if (request["expected_revision"].get<std::uint64_t>() != engine_.editRevision()) {
        return error("revision_conflict", "Inspect the current desktop timeline and retry");
    }
    if (!canEdit) return error("editor_busy", "Finish the native gesture or dialog before editing");
    const auto& actions = request["actions"];
    if (actions.empty() || actions.size() > maxBatch) {
        return error("invalid_action", "Desktop accepts 1–256 actions per batch");
    }
    const auto rate = engine_.project().settings().fps;
    if (!validRate(rate)) return error("invalid_timebase", "Project FPS is outside the VECP range");

    const auto& first = actions.front();
    if (first.is_object() && first.contains("type") && first["type"] == "timeline.reorder") {
        const bool anchors = fields(first, {"type", "clips", "anchor_audio"}) && first["anchor_audio"].is_boolean();
        if (actions.size() != 1 || (!fields(first, {"type", "clips"}) && !anchors) || !first["clips"].is_array()) {
            return actionError(0, "invalid_action", "Reorder must be the only action and supply a clip order");
        }
        const bool anchorAudio = anchors && first["anchor_audio"].get<bool>();
        if (!isOrderableScene(*timeline, anchorAudio)) {
            return actionError(0, "invalid_action",
                               "Reorder requires continuous unlocked video, no overlays or bookmarks, and an explicit choice to anchor audio");
        }
        const auto& clips = timeline->mainTrack().clips();
        const auto& order = first["clips"];
        if (order.size() != clips.size()) {
            return actionError(0, "invalid_action", "Supply every main track clip exactly once");
        }

        std::unordered_map<std::string, const editor::Clip*> remaining;
        for (const auto& clip : clips) remaining.emplace(clip.id().str(), &clip);
        std::vector<editor::Clip> placed;
        placed.reserve(clips.size());
        auto cursor = TimelineTime::zero();
        bool changed = false;
        for (const auto& id : order) {
            if (!id.is_string()) return actionError(0, "invalid_action", "Each clip ID must be a string");
            const auto found = remaining.find(id.get_ref<const std::string&>());
            if (found == remaining.end()) {
                return actionError(0, "invalid_action", "Supply every main track clip exactly once");
            }
            auto clip = *found->second;
            changed |= clip.startTime() != cursor;
            clip.setStartTime(cursor);
            cursor += clip.duration();
            placed.push_back(std::move(clip));
            remaining.erase(found);
        }
        if (changed) {
            auto before = timeline->createSnapshot();
            auto after = before;
            after.mainTrack.clips() = std::move(placed);
            if (!engine_.history().execute(std::make_unique<editor::TracksSnapshotCommand>(
                    *timeline, std::move(before), std::move(after), "KiyoEdit Scene Order"))) {
                return actionError(0, "invalid_action", "The desktop editor rejected the clip order");
            }
        }
        return reply("result", {{"clips", order}, {"duration_ticks", cursor.ticks()}});
    }

    if (first.is_object() && first.contains("type") && first["type"] == "transition.set") {
        std::unordered_set<std::string> targets;
        std::vector<editor::ElementPatch> updates;
        auto results = json::array();
        for (std::size_t index = 0; index < actions.size(); ++index) {
            const auto& action = actions[index];
            if (!fields(action, {"type", "before", "clip", "duration_ticks"}) ||
                action["type"] != "transition.set" || !action["duration_ticks"].is_number_unsigned()) {
                return actionError(index, "invalid_action", "Use only transition.set with clip-local duration ticks");
            }
            const auto range = transitionRange(action);
            const auto ticks = action["duration_ticks"].get<std::uint64_t>();
            if (!range || ticks > static_cast<std::uint64_t>(range->maximum)) {
                return actionError(index, "invalid_action", "Transition must fit an unobstructed overlap in layer order");
            }
            const auto& incoming = action["clip"].get_ref<const std::string&>();
            if (!targets.insert(incoming).second) {
                return actionError(index, "invalid_action", "Choose each incoming clip only once");
            }
            if (ticks != static_cast<std::uint64_t>(range->duration)) {
                const core::ClipId id(incoming);
                const auto* track = timeline->findTrackContainingClip(id);
                updates.emplace_back(track->id(), id, json{{"transition.type", ticks ? crossDissolve : ""},
                    {"transition.duration", TimelineTime::fromTicks(static_cast<std::int64_t>(ticks)).toSeconds()}});
            }
            results.push_back({{"clip", incoming}, {"before", action["before"]}, {"duration_ticks", ticks}});
        }
        if (!updates.empty() && !engine_.history().execute(
                std::make_unique<editor::UpdateElementsCommand>(*timeline, std::move(updates)))) {
            return error("invalid_action", "The desktop editor rejected the transitions");
        }
        return reply("result", {{"transitions", std::move(results)}});
    }

    std::unordered_set<std::string> targets, created;
    auto batch = std::make_unique<editor::BatchCommand>("KiyoEdit Timeline Edits");
    editor::CloseTimelineGapsCommand* closeGaps = nullptr;
    for (std::size_t index = 0; index < actions.size(); ++index) {
        const auto& action = actions[index];
        if (action.is_object() && action.contains("type") && action["type"] == "timeline.close_gaps") {
            if (index + 1 != actions.size() || !fields(action, {"type"})) {
                return actionError(index, "invalid_action", "Close gaps must be the final action and has no parameters");
            }
            auto gapEdit = std::make_unique<editor::CloseTimelineGapsCommand>(*timeline, actions.size() > 1);
            closeGaps = gapEdit.get();
            batch->addCommand(std::move(gapEdit));
            continue;
        }
        auto prepared = prepareEdit(*timeline, library_, action, rate, targets, created);
        if (const auto* rejected = std::get_if<EditError>(&prepared)) {
            return actionError(index, rejected->code, rejected->message);
        }
        batch->addCommand(std::get<0>(std::move(prepared)));
    }

    auto* pending = batch.get();
    std::unique_ptr<editor::EditorCommand> command = std::move(batch);
    if (!engine_.history().tryExecute(command)) {
        if (closeGaps && pending->failedAt() + 1 == actions.size()) {
            if (actions.size() == 1 && closeGaps->removedDuration() == TimelineTime::zero()) {
                return reply("result", editResult(*timeline, actions.front(), closeGaps));
            }
            return actionError(pending->failedAt(), "invalid_action",
                               "Closing gaps would move a locked clip or the timeline has invalid timing");
        }
        return actionError(pending->failedAt(), "invalid_action", "The desktop editor rejected the edit");
    }
    if (actions.size() == 1) return reply("result", editResult(*timeline, actions.front(), closeGaps));

    auto results = json::array();
    for (const auto& action : actions) results.push_back(editResult(*timeline, action, closeGaps));
    return reply("result", {{"actions", std::move(results)}});
}

} // namespace catchim::vecp

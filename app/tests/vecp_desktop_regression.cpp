#include "editor/EditorEngine.h"
#include "editor/project/ProjectSerializer.h"
#include "media/MediaLibrary.h"
#include "media/decoder/NativeVideoDecoder.h"
#include "media/probe/MediaProbe.h"
#include "render/RenderEngine.h"
#include "ui/MainWindow.h"
#include "ui/theme/Metrics.h"
#include "ui/timeline/TimelineTracksWidget.h"
#include "vecp/LocalServer.h"
#include "vecp/TrainingRecorder.h"

#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <cmath>
#include <cstring>
#include <iostream>
#include <numbers>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <vector>

namespace {
using nlohmann::json;
using namespace catchim;
using core::TimelineTime;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool waitFor(auto condition, int timeoutMs = 3000) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < timeoutMs) {
        QApplication::processEvents();
        QThread::msleep(1);
    }
    return condition();
}

class Client {
public:
    explicit Client(const QString& address) {
        socket_.connectToServer(address);
        require(waitFor([&] { return socket_.state() == QLocalSocket::ConnectedState; }), "socket connection failed");
    }

    void send(json body, bool fragmented = false) {
        const auto wire = json{{"protocol", "VECP"}, {"version", "0.1"}, {"request", std::move(body)}}.dump();
        socket_.write(wire.data(), wire.size());
        if (fragmented) {
            socket_.flush();
            QApplication::processEvents();
            require(!socket_.canReadLine(), "incomplete JSON line received a reply");
        }
        socket_.write("\n", 1);
    }

    json receive(int timeoutMs = 3000) {
        require(waitFor([&] { return socket_.canReadLine(); }, timeoutMs), "VECP response timed out");
        return json::parse(socket_.readLine().toStdString());
    }

    json request(json body, bool fragmented = false, int timeoutMs = 3000) {
        send(std::move(body), fragmented);
        return receive(timeoutMs);
    }

private:
    QLocalSocket socket_;
};

void pressKey(QWidget& widget, int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QKeyEvent event(QEvent::KeyPress, key, modifiers);
    QApplication::sendEvent(&widget, &event);
    require(event.isAccepted(), "native key handler rejected the shortcut");
}

void runOrder(const QString& videoPath) {
    editor::EditorEngine engine;
    media::MediaLibrary library;
    auto asset = media::MediaProbe::probe(videoPath.toStdString());
    require(asset.ok() && asset.value()->hasVideo(), "could not import order fixture");
    library.addAsset(asset.value());
    engine.project().settings().fps = {30000, 1001};
    auto* timeline = engine.activeTimeline();
    const auto aDuration = TimelineTime::fromTicks(40040);
    const auto bDuration = TimelineTime::fromTicks(80080);
    const core::ClipId a("shot-a"), b("shot-b");
    for (auto clip : {editor::Clip(a, editor::ClipType::Video, "A", TimelineTime::zero(), aDuration, bDuration),
                      editor::Clip(b, editor::ClipType::Video, "B", aDuration, bDuration)}) {
        clip.setMediaId(asset.value()->id());
        clip.setSourceDuration(asset.value()->duration());
        require(engine.addClip(timeline->mainTrack().id(), std::move(clip)), "could not place order fixture");
    }
    QTemporaryDir temp;
    const auto log = temp.filePath("order.jsonl");
    vecp::TrainingRecorder recorder(engine, library);
    require(temp.isValid() && recorder.start(log) && recorder.recordOrder(), "could not record the native order");
    QFile file(log);
    require(file.open(QIODevice::ReadOnly), "could not read the order record");
    const auto annotation = json::parse(file.readLine().toStdString());
    require(annotation["schema"] == "kiyoedit.order/1" && annotation["operation"] == "order" &&
            annotation["clips"][0]["clip"] == a.str() && annotation["clips"][0]["path"] == videoPath.toStdString() &&
            annotation["clips"][0]["source_in_ticks"] == bDuration.ticks() &&
            annotation["clips"][1]["clip"] == b.str() && annotation["clips"][1]["duration_ticks"] == bDuration.ticks(),
            "order annotation lost its source ranges");

    vecp::LocalServer server(engine, library);
    require(server.start(), "could not open order socket");
    Client client(server.address());
    const auto request = [&](json actions, std::uint64_t revision) {
        return client.request({{"type", "actions.apply"}, {"expected_revision", revision},
                               {"actions", std::move(actions)}});
    };
    const auto reversal = json{{"type", "timeline.reorder"}, {"clips", {b.str(), a.str()}}};
    const auto single = json::array({reversal});
    const auto original = engine.saveProjectToJson();
    const auto revision = engine.editRevision();
    const auto history = engine.history().undoIndex();
    require(request(single, revision - 1)["error"]["code"] == "revision_conflict", "reorder accepted a stale revision");
    auto duplicate = reversal;
    duplicate["clips"] = {a.str(), a.str()};
    require(request(json::array({duplicate}), revision)["error"]["code"] == "invalid_action" &&
            request(json::array({reversal, reversal}), revision)["error"]["code"] == "invalid_action" &&
            engine.editRevision() == revision && engine.saveProjectToJson() == original,
            "reorder accepted malformed input or disturbed the timeline");
    timeline->mainTrack().setLocked(true);
    require(request(single, engine.editRevision())["error"]["code"] == "invalid_action" && !recorder.recordOrder(),
            "reorder or capture accepted a locked scene");
    timeline->mainTrack().setLocked(false);

    const auto result = request(single, revision);
    require(result["result"]["clips"] == reversal["clips"] && result["revision"] == revision + 1 &&
            result["result"]["duration_ticks"] == (aDuration + bDuration).ticks() &&
            timeline->findClip(b)->startTime() == TimelineTime::zero() &&
            timeline->findClip(a)->startTime() == bDuration && timeline->findClip(a)->trimStart() == bDuration &&
            engine.history().undoIndex() == history + 1 && file.atEnd(),
            "reorder lost source range, duration or history, or produced a manual label");
    require(request(single, engine.editRevision())["revision"] == engine.editRevision() &&
            engine.history().undoIndex() == history + 1, "reordering to the current order added history");
    const auto ordered = engine.saveProjectToJson();
    require(engine.undo() && engine.saveProjectToJson() == original && engine.redo() &&
            engine.saveProjectToJson() == ordered, "order history did not round-trip");

    const auto audioTrack = timeline->addTrack(editor::TrackType::Audio, "Anchored audio").id();
    const core::ClipId sound("sound");
    editor::Clip audio(sound, editor::ClipType::Audio, "Anchored sound", aDuration, bDuration);
    require(engine.addClip(audioTrack, std::move(audio)), "could not place anchored audio fixture");
    const auto withAudio = engine.saveProjectToJson();
    const auto observed = client.request({{"type", "timeline.inspect"}})["result"];
    require(observed["main_track"] == timeline->mainTrack().id().str() &&
            observed["orderable"] == false && observed["orderable_with_anchored_audio"] == true,
            "timeline observation did not distinguish anchored audio");
    auto anchored = json{{"type", "timeline.reorder"}, {"clips", {a.str(), b.str()}}};
    const auto anchoredRevision = engine.editRevision();
    require(request(json::array({anchored}), anchoredRevision)["error"]["code"] == "invalid_action",
            "reorder changed a scene with audio without explicit anchoring");
    anchored["anchor_audio"] = "true";
    require(request(json::array({anchored}), anchoredRevision)["error"]["code"] == "invalid_action" &&
            engine.editRevision() == anchoredRevision && engine.saveProjectToJson() == withAudio,
            "reorder accepted a non-boolean audio flag");
    anchored["anchor_audio"] = true;
    require(request(json::array({anchored}), anchoredRevision)["result"]["clips"] == anchored["clips"] &&
            timeline->findClip(a)->startTime() == TimelineTime::zero() &&
            timeline->findClip(sound)->startTime() == aDuration &&
            timeline->findClip(sound)->duration() == bDuration && engine.undo() &&
            engine.saveProjectToJson() == withAudio, "reorder moved the audio or Undo lost the previous order");

    auto& animation = timeline->findClip(a)->getOrCreateAnimationChannel("opacity", 0.75);
    editor::Keyframe shape{};
    shape.value = 0.5;
    shape.interpolation = editor::KeyframeInterpolation::Bezier;
    shape.leftHandle = {-0.12, 0.25};
    shape.rightHandle = {0.34, 0.56};
    shape.bezierX1 = 0.08;
    shape.bezierY1 = 0.19;
    shape.bezierX2 = 0.72;
    shape.bezierY2 = 0.84;
    animation.addOrUpdateKeyframe(shape);
    animation.addOrUpdateKeyframe({TimelineTime::fromTicks(10000), 0.6, editor::KeyframeInterpolation::Hold});
    animation.addOrUpdateKeyframe({TimelineTime::fromTicks(30000), 0.8});
    const auto serialized = editor::ProjectSerializer::toJson(engine.project());
    const auto loaded = editor::ProjectSerializer::fromJson(serialized);
    require(loaded.ok() && editor::ProjectSerializer::toJson(loaded.value()) == serialized,
            "opening a project changed native keyframe interpolation or curve handles");
}

void run() {
    QTemporaryDir temp;
    require(temp.isValid(), "unable to create a fixture directory");
    const auto videoPath = temp.filePath("fixture.mp4");
    QProcess ffmpeg;
    ffmpeg.start("ffmpeg", {"-v", "error", "-nostdin", "-f", "lavfi", "-i",
                             "color=c=red:s=96x64:r=30000/1001:d=2.002", "-c:v", "mpeg4", videoPath});
    require(ffmpeg.waitForFinished(10000) && ffmpeg.exitStatus() == QProcess::NormalExit &&
            ffmpeg.exitCode() == 0, "ffmpeg could not generate the video fixture");
    runOrder(videoPath);

    editor::EditorEngine engine;
    media::MediaLibrary library;
    render::RenderEngine renderer(320, 180);
    ui::MainWindow window(engine, library, renderer);
    window.resize(1280, 840);
    window.show();
    QApplication::processEvents();

    auto asset = media::MediaProbe::probe(videoPath.toStdString());
    require(asset.ok() && asset.value()->hasVideo(), "native video import failed");
    library.addAsset(asset.value());
    engine.project().settings().fps = {30000, 1001};
    auto* timeline = engine.activeTimeline();
    const core::ClipId id("source");
    const core::ClipId right("vecp-right");
    const auto start = TimelineTime::fromTicks(12000);
    const auto sourceIn = TimelineTime::fromTicks(20000);
    const auto duration = TimelineTime::fromTicks(120120);
    const auto offset = TimelineTime::fromTicks(40040);
    editor::Clip clip(id, editor::ClipType::Video, "Native source", start, duration, sourceIn);
    clip.setMediaId(asset.value()->id());
    clip.setSourceDuration(TimelineTime::fromSeconds(2.002));
    require(engine.addClip(timeline->mainTrack().id(), std::move(clip)), "native clip placement failed");

    vecp::TrainingRecorder recorder(engine, library);
    const auto recording = temp.filePath("edits.jsonl");
    require(recorder.start(recording), "training recorder could not open a new file");
    vecp::TrainingRecorder otherRecorder(engine, library);
    require(!otherRecorder.start(recording), "training recorder overwrote an existing file");

    vecp::LocalServer server(engine, library);
    require(server.start(), "local VECP start failed");
    Client client(server.address());
    auto sendSplit = [&](std::uint64_t revision, std::uint64_t at, std::string target = "vecp-right") {
        return client.request({{"type", "actions.apply"}, {"expected_revision", revision},
                               {"actions", {{{"type", "timeline.split"}, {"clip", id.str()},
                                             {"at", at}, {"right", std::move(target)}}}}});
    };
    const auto caps = client.request({{"type", "capabilities"}}, true);
    require(caps["result"]["actions"] == json::array({"timeline.split", "timeline.trim", "timeline.delete", "timeline.close_gaps", "timeline.reorder", "audio.set_gain", "audio.set_gain_envelope", "color.grade", "transition.set"}),
            "incorrect capability discovery");
    const auto observation = [&] { return client.request({{"type", "timeline.inspect"}}); };
    const auto before = observation();
    const auto revision = before.at("revision").get<std::uint64_t>();
    const auto historyBefore = engine.history().undoIndex();
    require(before["result"]["tracks"][0]["clips"].size() == 1 &&
            before["result"]["tracks"][0]["clips"][0]["plain_video"] == true,
            "editable native source missing from observation");
    require(sendSplit(revision, 0)["error"]["code"] == "invalid_action", "accepted a boundary split");
    require(sendSplit(revision, 10, id.str())["error"]["code"] == "invalid_action", "accepted duplicate right ID");
    require(engine.history().undoIndex() == historyBefore && observation() == before,
            "failed request changed the project or history");

    QDialog dialog(&window);
    dialog.setModal(true);
    dialog.show();
    QApplication::processEvents();
    require(sendSplit(revision, 10)["error"]["code"] == "editor_busy", "mutated the timeline during a modal dialog");
    dialog.hide();
    QApplication::processEvents();

    const auto split = sendSplit(revision, 10);
    require(split.contains("result") && split["result"]["right"] == right.str(), "VECP split did not succeed");
    require(engine.history().undoIndex() == historyBefore + 1, "VECP split created incorrect history");
    const auto* first = timeline->findClip(id);
    const auto* second = timeline->findClip(right);
    require(first && second && first->duration() == offset && second->startTime() == start + offset &&
            second->trimStart() == sourceIn + offset && second->duration() == duration - offset &&
            second->mediaId() == first->mediaId(), "unexpected native split range or media ID");
    const auto splitState = observation();
    require(splitState["result"]["tracks"][0]["clips"].size() == 2, "split is absent from the native observation");
    require(sendSplit(revision, 1, "stale")["error"]["code"] == "revision_conflict" &&
            observation() == splitState, "stale revision changed the timeline");

    auto* tracks = window.findChild<ui::TimelineTracksWidget*>();
    require(tracks && tracks->isVisible(), "timeline widget not visible");
    const QPoint hit(tracks->viewportXAtTime(start + offset + TimelineTime::fromTicks(24024)),
                     ui::Metrics::timelineContentTopPadding + ui::Metrics::trackHeightVideo / 2);
    require(tracks->rect().contains(hit), "right clip test position is outside the viewport");
    QMouseEvent down(QEvent::MouseButtonPress, hit, tracks->mapToGlobal(hit),
                     Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent up(QEvent::MouseButtonRelease, hit, tracks->mapToGlobal(hit),
                   Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(tracks, &down);
    QApplication::sendEvent(tracks, &up);
    require(engine.isClipSelected(right), "native timeline widget cannot select the new clip");
    const auto selected = observation();
    require(selected["result"]["selected_clips"] == json::array({right.str()}) &&
            selected["revision"] == splitState["revision"], "selection did not reach the native observation");

    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(!timeline->findClip(right) && timeline->findClip(id)->duration() == duration &&
            !engine.isClipSelected(right), "native Undo did not restore the original clip");
    auto afterUndo = observation();
    auto originalTimeline = before["result"];
    originalTimeline.erase("selected_clips");
    afterUndo["result"].erase("selected_clips");
    require(afterUndo["result"] == originalTimeline && afterUndo["revision"] != revision,
            "Undo did not restore observation with a new revision");
    require(engine.redo() && timeline->findClip(right), "native Redo changed the VECP right ID");
    pressKey(window, Qt::Key_Z, Qt::ControlModifier);

    const auto beforeManual = observation();
    engine.selectClip(id);
    engine.seek(start + offset);
    pressKey(window, Qt::Key_S);
    const auto& pieces = timeline->mainTrack().clips();
    require(pieces.size() == 2 && pieces[0].duration() == offset &&
            pieces[1].startTime() == start + offset && pieces[1].duration() == duration - offset &&
            pieces[1].trimStart() == sourceIn + offset, "native Split and VECP split differ");
    require(sendSplit(beforeManual.at("revision").get<std::uint64_t>(), 1)["error"]["code"] == "revision_conflict",
            "manual Split did not invalidate the revision");

    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(engine.redo(), "could not redo the manual sample");
    QFile captured(recording);
    require(captured.open(QIODevice::ReadOnly), "cannot read the training recording");
    const auto label = json::parse(captured.readLine().toStdString());
    const auto undo = json::parse(captured.readLine().toStdString());
    const auto redo = json::parse(captured.readLine().toStdString());
    require(captured.atEnd() && label["schema"] == "kiyoedit.split/1" && label["operation"] == "split" &&
            label["path"] == videoPath.toStdString() && label["source_in_ticks"] == sourceIn.ticks() &&
            label["duration_ticks"] == duration.ticks() && label["cut_offset_ticks"] == offset.ticks() &&
            undo["event_id"] == label["event_id"] && undo["operation"] == "undo" &&
            redo["event_id"] == label["event_id"] && redo["operation"] == "redo",
            "training journal does not reflect the manual split and its history");

    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    const core::ClipId neighbor("neighbor");
    require(engine.addClip(timeline->mainTrack().id(),
                           editor::Clip(neighbor, editor::ClipType::Video, "Next", start + duration, offset)),
            "could not place a neighbor for non-ripple trim");
    timeline->mainTrack().setLocked(true);
    engine.notifyTimelineChanged();
    const auto locked = observation();
    require(locked["result"]["tracks"][0]["locked"] == true, "VECP observation missed the locked track");
    const auto lockedRevision = locked.at("revision").get<std::uint64_t>();
    const auto rejected = client.request({{"type", "actions.apply"}, {"expected_revision", lockedRevision},
        {"actions", json::array({{{"type", "timeline.trim"}, {"clip", id.str()},
                                  {"source", {{"start", 8}, {"end", 28}}}}})}});
    require(rejected["error"]["code"] == "invalid_action" && observation() == locked,
            "VECP trim modified a locked track");
    timeline->mainTrack().setLocked(false);
    engine.notifyTimelineChanged();

    const auto beforeTrim = observation();
    const auto trimRevision = beforeTrim.at("revision").get<std::uint64_t>();
    const auto historyBeforeTrim = engine.history().undoIndex();
    auto sendTrim = [&](std::uint64_t expected, int begin, int end) {
        return client.request({{"type", "actions.apply"}, {"expected_revision", expected}, {"actions", json::array({
            {{"type", "timeline.trim"}, {"clip", id.str()}, {"source", {{"start", begin}, {"end", end}}}}
        })}});
    };
    require(sendTrim(trimRevision, 0, 28)["error"]["code"] == "invalid_action" &&
            sendTrim(trimRevision, 8, 8)["error"]["code"] == "invalid_action" &&
            engine.history().undoIndex() == historyBeforeTrim && observation() == beforeTrim,
            "invalid trim changed the project");
    const auto trimmed = sendTrim(trimRevision, 8, 28);
    require(trimmed.contains("result") && trimmed["result"]["start_ticks"] == 24032 &&
            trimmed["result"]["source_in_ticks"] == 32032 && trimmed["result"]["duration_ticks"] == 80080 &&
            timeline->findClip(neighbor)->startTime() == start + duration &&
            engine.history().undoIndex() == historyBeforeTrim + 1,
            "both trim edges must be one native edit that preserves the neighbor's placement");
    require(sendTrim(trimRevision, 9, 22)["error"]["code"] == "revision_conflict", "accepted a stale trim");
    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(observation()["result"] == beforeTrim["result"], "Undo did not restore both trim edges");
    require(engine.redo() && timeline->findClip(id)->trimStart().ticks() == 32032, "native trim redo failed");
    pressKey(window, Qt::Key_Z, Qt::ControlModifier);

    engine.setSnappingEnabled(false);
    const int y = ui::Metrics::timelineContentTopPadding + ui::Metrics::trackHeightVideo / 2;
    const QPoint edge(tracks->viewportXAtTime(start) + 1, y);
    const QPoint moved(tracks->viewportXAtTime(start + offset), y);
    QMouseEvent grabEdge(QEvent::MouseButtonPress, edge, tracks->mapToGlobal(edge),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent moveEdge(QEvent::MouseMove, moved, tracks->mapToGlobal(moved),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent dropEdge(QEvent::MouseButtonRelease, moved, tracks->mapToGlobal(moved),
                         Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(tracks, &grabEdge);
    QApplication::sendEvent(tracks, &moveEdge);
    QApplication::sendEvent(tracks, &dropEdge);
    const auto draggedSourceIn = timeline->findClip(id)->trimStart();
    require(draggedSourceIn > sourceIn && timeline->findClip(id)->endTime() == start + duration,
            "manual trim gesture did not preserve the right edge");
    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(engine.redo() && timeline->findClip(id)->trimStart() == draggedSourceIn, "manual trim history failed");
    require(captured.seek(0), "could not reread gesture labels");
    std::vector<json> trimEvents;
    while (!captured.atEnd()) {
        const auto event = json::parse(captured.readLine().toStdString());
        if (event["schema"] == "kiyoedit.trim/1") trimEvents.push_back(event);
    }
    require(trimEvents.size() == 3 && trimEvents[0]["operation"] == "trim" &&
            trimEvents[0]["before"]["source_in_ticks"] == sourceIn.ticks() &&
            trimEvents[0]["after"]["source_in_ticks"] == draggedSourceIn.ticks() &&
            trimEvents[1]["operation"] == "undo" && trimEvents[1]["event_id"] == trimEvents[0]["event_id"] &&
            trimEvents[2]["operation"] == "redo" && trimEvents[2]["event_id"] == trimEvents[0]["event_id"],
            "only the manual mouse trim and its history should become training labels");

    engine.deselectAll();
    require(!recorder.recordKeep(), "keep requires exactly one selected video");
    engine.selectClip(id);
    const auto keepRevision = engine.editRevision();
    const auto keepHistory = engine.history().undoIndex();
    require(recorder.recordKeep(), "could not record a keep decision");
    require(engine.editRevision() == keepRevision && engine.history().undoIndex() == keepHistory,
            "keep annotation changed the editor or its undo history");
    require(captured.seek(0), "could not reread the keep annotation");
    json last;
    while (!captured.atEnd()) last = json::parse(captured.readLine().toStdString());
    require(last["operation"] == "keep" && last["schema"] == "kiyoedit.keep/1" &&
            last["clip"] == id.str() && last["path"] == videoPath.toStdString() &&
            last["source_in_ticks"] == draggedSourceIn.ticks() &&
            last["duration_ticks"] == timeline->findClip(id)->duration().ticks(),
            "keep annotation differs from the selected clip range");

    const auto durationBeforeDelete = timeline->findClip(id)->duration();
    const auto deleteThroughVecp = [&] {
        return client.request({{"type", "actions.apply"}, {"expected_revision", engine.editRevision()},
                               {"actions", {{{"type", "timeline.delete"}, {"clip", id.str()}}}}});
    };
    const auto beforeDelete = engine.saveProjectToJson();
    const auto bytesBeforeDelete = QFileInfo(recording).size();
    require(deleteThroughVecp()["result"]["clip"] == id.str() && !timeline->findClip(id),
            "VECP delete did not remove the clip");
    require(engine.undo() && engine.saveProjectToJson() == beforeDelete &&
            QFileInfo(recording).size() == bytesBeforeDelete, "VECP delete did not undo or produced a manual label");

    engine.selectClip(id);
    pressKey(window, Qt::Key_Delete);
    require(!timeline->findClip(id), "manual Delete did not remove the selected clip");
    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(timeline->findClip(id) && engine.redo() && !timeline->findClip(id), "manual delete history failed");
    require(captured.seek(bytesBeforeDelete), "could not read delete events");
    const auto drop = json::parse(captured.readLine().toStdString());
    const auto undoDrop = json::parse(captured.readLine().toStdString());
    const auto redoDrop = json::parse(captured.readLine().toStdString());
    require(captured.atEnd() && drop["schema"] == "kiyoedit.drop/1" && drop["operation"] == "drop" &&
            drop["clip"] == id.str() && drop["path"] == videoPath.toStdString() &&
            drop["source_in_ticks"] == draggedSourceIn.ticks() && drop["duration_ticks"] == durationBeforeDelete.ticks() &&
            undoDrop["event_id"] == drop["event_id"] && undoDrop["operation"] == "undo" &&
            redoDrop["event_id"] == drop["event_id"] && redoDrop["operation"] == "redo",
            "drop recording does not describe the removed clip or its history");
}
void runBatch() {
    editor::EditorEngine engine;
    engine.project().settings().fps = {24, 1};
    auto* timeline = engine.activeTimeline();
    const auto main = timeline->mainTrack().id();
    const auto overlay = timeline->addTrack(editor::TrackType::Video, "Locked video").id();
    const core::ClipId a("batch-a"), b("batch-b"), right("batch-right");
    const auto zero = TimelineTime::zero();
    const auto second = TimelineTime::fromSeconds(1);
    require(engine.addClip(main, editor::Clip(a, editor::ClipType::Video, "A", zero, second)) &&
            engine.addClip(overlay, editor::Clip(b, editor::ClipType::Video, "B", second, second)),
            "could not place batch fixtures");
    require(engine.addClip(main, editor::Clip(core::ClipId("redo"), editor::ClipType::Video, "Redo", second, second)) &&
            engine.undo(), "could not create a redo branch");
    timeline->findTrack(overlay)->setLocked(true);
    engine.notifyTimelineChanged();

    QTemporaryDir temp;
    const auto recording = temp.filePath("edits.jsonl");
    media::MediaLibrary library;
    vecp::TrainingRecorder recorder(engine, library);
    require(temp.isValid() && recorder.start(recording), "could not start recording the batch test");
    vecp::LocalServer server(engine, library);
    require(server.start(), "could not start the batch server");
    Client client(server.address());
    const auto inspect = [&] { return client.request({{"type", "timeline.inspect"}}); };
    auto before = inspect();
    auto transaction = [&](json actions) {
        return client.request({{"type", "actions.apply"}, {"expected_revision", before["revision"]},
                               {"actions", std::move(actions)}});
    };
    const auto split = json{{"type", "timeline.split"}, {"clip", a.str()}, {"at", 12}, {"right", right.str()}};
    const auto trim = json{{"type", "timeline.trim"}, {"clip", b.str()}, {"source", {{"start", 6}, {"end", 20}}}};
    const auto limit = client.request({{"type", "capabilities"}}).at("result").at("max_batch").get<std::size_t>();
    require(limit == 256 && transaction(json(std::vector<json>(limit + 1, split)))["error"]["code"] == "invalid_action",
            "desktop did not enforce the advertised batch limit");
    auto duplicateRight = split;
    duplicateRight["clip"] = b.str();
    require(transaction(json::array({split, duplicateRight}))["error"]["action_index"] == 1,
            "batch accepted duplicate split IDs");
    require(transaction(json::array({split, split}))["error"]["action_index"] == 1,
            "batch accepted an original clip twice");
    const auto deleteMain = json{{"type", "timeline.delete"}, {"clip", a.str()}};
    const auto deleteLocked = json{{"type", "timeline.delete"}, {"clip", b.str()}};
    require(transaction(json::array({deleteMain, deleteLocked}))["error"]["action_index"] == 1 && inspect() == before,
            "batch deleted a locked clip or kept the preceding deletion");
    const auto failure = transaction(json::array({deleteMain, trim}));
    require(failure["error"]["code"] == "invalid_action" && failure["error"]["action_index"] == 1,
            "runtime failure did not identify the locked action");
    require(inspect() == before && engine.canRedo() && !timeline->findClip(right) &&
            timeline->findClip(a)->duration() == second,
            "failed batch changed the timeline, revision or redo branch");

    timeline->findTrack(overlay)->setLocked(false);
    engine.notifyTimelineChanged();
    before = inspect();
    const auto previousHistory = engine.history().undoIndex();
    const auto result = transaction(json::array({split, trim}));
    require(result["revision"] == before["revision"].get<std::uint64_t>() + 1 &&
            result["result"]["actions"][0]["right"] == right.str() &&
            result["result"]["actions"][1]["source_in_ticks"] == 30000 &&
            engine.history().undoIndex() == previousHistory + 1 && !engine.canRedo(),
            "successful batch did not publish one revision and one ordered result per edit");
    const auto after = inspect();
    require(engine.undo() && inspect()["result"] == before["result"], "one Undo did not restore the whole batch");
    require(engine.redo() && inspect()["result"] == after["result"], "Redo did not restore the whole batch");
    require(QFileInfo(recording).size() == 0, "automatic batch produced manual training labels");
}

void runGapClosure() {
    editor::EditorEngine engine;
    engine.project().settings().fps = {24, 1};
    auto* timeline = engine.activeTimeline();
    const auto main = timeline->mainTrack().id();
    const auto audio = timeline->addTrack(editor::TrackType::Audio, "Music").id();
    const auto overlay = timeline->addTrack(editor::TrackType::Video, "Overlay").id();
    const auto add = [&](const auto& track, const char* id, editor::ClipType type, double start, double duration) {
        require(engine.addClip(track, editor::Clip(core::ClipId(id), type, id,
                TimelineTime::fromSeconds(start), TimelineTime::fromSeconds(duration))), "could not place gap fixture");
    };
    add(main, "a", editor::ClipType::Video, 1, 1.5);
    add(main, "b", editor::ClipType::Video, 4, 1);
    add(main, "c", editor::ClipType::Video, 7, 1);
    add(audio, "music-1", editor::ClipType::Audio, 2, 1);
    add(audio, "music-2", editor::ClipType::Audio, 4.25, 1.25);
    add(overlay, "overlay", editor::ClipType::Video, 7.25, .5);
    timeline->findTrack(audio)->setMuted(true);
    timeline->findTrack(overlay)->setLocked(true);
    const auto point = editor::Bookmark{.time = TimelineTime::fromSeconds(3.5), .note = "Gap marker"};
    const auto range = editor::Bookmark{.time = TimelineTime::fromSeconds(2.5), .note = "Range marker",
                                        .duration = TimelineTime::fromSeconds(5)};
    timeline->addBookmark(point);
    timeline->addBookmark(range);
    timeline->sortBookmarks();

    media::MediaLibrary library;
    vecp::LocalServer server(engine, library);
    require(server.start(), "could not start gap closure VECP");
    Client client(server.address());
    const auto request = [&](json actions) {
        return client.request({{"type", "actions.apply"}, {"expected_revision", engine.editRevision()},
                               {"actions", std::move(actions)}});
    };
    const auto closeGaps = json{{"type", "timeline.close_gaps"}};
    const auto split = json{{"type", "timeline.split"}, {"clip", "a"}, {"at", 12}, {"right", "new-right"}};
    auto state = engine.saveProjectToJson();
    auto revision = engine.editRevision();
    auto history = engine.history().undoIndex();
    require(request(json::array({closeGaps, split}))["error"]["action_index"] == 0,
            "gap closure was accepted before a clip edit");
    const auto failed = request(json::array({split, closeGaps}));
    require(failed["error"]["action_index"] == 1 && engine.saveProjectToJson() == state &&
            engine.editRevision() == revision && engine.history().undoIndex() == history,
            "gap closure moved locked clips or left earlier edits applied");

    timeline->findTrack(overlay)->setLocked(false);
    state = engine.saveProjectToJson();
    const auto result = request(json::array({closeGaps}));
    require(result["revision"] == revision + 1 && result["result"]["removed_ticks"] == 420000 &&
            result["result"]["duration_ticks"] == 540000, "removed space differs from global uncovered intervals");
    const auto position = [&](const char* id) { return timeline->findClip(core::ClipId(id))->startTime().toSeconds(); };
    require(position("a") == 0 && position("music-1") == 1 && position("b") == 2 &&
            position("music-2") == 2.25 && position("c") == 3.5 && position("overlay") == 3.75,
            "gap closure drifted a video, audio clip or overlay");
    require(timeline->bookmarks()[0].id == range.id && timeline->bookmarks()[0].time.toSeconds() == 1.5 &&
            timeline->bookmarks()[0].duration == TimelineTime::fromSeconds(2.5) && timeline->bookmarks()[1].id == point.id &&
            timeline->bookmarks()[1].time.toSeconds() == 2, "gap closure lost a bookmark or changed its content range");

    const auto compacted = engine.saveProjectToJson();
    require(engine.undo() && engine.saveProjectToJson() == state && engine.canRedo(),
            "Undo did not restore clips and bookmarks");
    require(engine.redo() && engine.saveProjectToJson() == compacted, "Redo did not reproduce the gap closure");
    revision = engine.editRevision();
    history = engine.history().undoIndex();
    const auto noop = request(json::array({closeGaps}));
    require(noop["result"]["removed_ticks"] == 0 && engine.saveProjectToJson() == compacted &&
            engine.editRevision() == revision && engine.history().undoIndex() == history,
            "gap closure changed history on a continuous scene");
}

json runPolicy(const QString& python, const QStringList& arguments) {
    QProcess process;
    process.start(python, arguments);
    require(process.waitForStarted(), "could not start the policy CLI");
    require(waitFor([&] { return process.state() == QProcess::NotRunning; }, 30000), "policy CLI timed out");
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        throw std::runtime_error(process.readAllStandardError().toStdString());
    }
    return json::parse(process.readAllStandardOutput().toStdString());
}

void verifyReopenedProject(const editor::EditorEngine& expected, const media::MediaLibrary& sources,
                           const QString& path, const QString& exportPath = {}, int frames = 0) {
    editor::EditorEngine restored;
    media::MediaLibrary library;
    render::RenderEngine renderer(320, 180);
    ui::MainWindow window(restored, library, renderer);
    window.resize(1280, 840);
    window.show();
    QApplication::processEvents();
    require(window.openProjectFile(path), "native project loader rejected the saved file");

    const auto original = json::parse(expected.saveProjectToJson());
    const auto opened = json::parse(restored.saveProjectToJson());
    require(restored.project().metadata().id == expected.project().metadata().id &&
            restored.project().currentSceneId() == expected.project().currentSceneId() &&
            opened.at("scenes") == original.at("scenes") && opened.at("settings") == original.at("settings"),
            "reopened project differs from the edited timeline");
    require(library.assets().size() == sources.assets().size(), "reopened project lost sources from its media library");
    for (const auto& asset : sources.assets()) {
        const auto copy = library.findAsset(asset->id());
        require(copy && copy->filePath().is_absolute() && std::filesystem::equivalent(copy->filePath(), asset->filePath()) &&
                copy->hasAudio() == asset->hasAudio() && copy->hasVideo() == asset->hasVideo(),
                "reopened project did not relink the original media");
    }
    if (exportPath.isEmpty()) return;
    vecp::LocalServer server(restored, library);
    require(server.start(), "could not reopen the VECP socket for the saved project");
    Client client(server.address());
    const auto response = client.request({{"type", "export.video"}, {"expected_revision", restored.editRevision()},
        {"path", exportPath.toStdString()}, {"width", 96}, {"height", 64}}, false, 30000);
    require(response.contains("result") && response["result"]["duration_frames"] == frames &&
            QFileInfo(exportPath).size() > 0, "reopened project could not export its saved timeline");
}

void runModelCase(const QString& python, const QString& policy, const json& sample, const json& heldOut,
                  const json& expectedAction, const QString& output) {
    const auto path = heldOut.at("video").get<std::string>();
    auto asset = media::MediaProbe::probe(path);
    require(asset.ok() && asset.value()->hasVideo(), "could not import the held-out media");
    media::MediaLibrary library;
    library.addAsset(asset.value());
    editor::EditorEngine engine;
    render::RenderEngine renderer(320, 180);
    ui::MainWindow window(engine, library, renderer);
    window.resize(1280, 840);
    window.show();
    QApplication::processEvents();

    const auto fps = sample.at("fps").get<int>();
    engine.project().settings().fps = {fps, 1};
    engine.project().settings().canvasSize = {96, 64};
    const auto duration = TimelineTime::fromTicks(sample.at("frames").get<int>() * core::TICKS_PER_SECOND / fps);
    auto* timeline = engine.activeTimeline();
    const core::ClipId id("held-out");
    editor::Clip clip(id, editor::ClipType::Video, "Held-out footage", TimelineTime::zero(), duration);
    clip.setMediaId(asset.value()->id());
    clip.setSourceDuration(asset.value()->duration());
    require(engine.addClip(timeline->mainTrack().id(), std::move(clip)), "could not add the held-out clip");
    engine.selectClip(id);
    const auto startingRevision = engine.editRevision();
    const auto startingHistory = engine.history().undoIndex();

    vecp::LocalServer server(engine, library);
    require(server.start(), "could not start the model's desktop socket");
    QStringList args{policy, "apply", "--checkpoint", QString::fromStdString(sample.at("checkpoint").get<std::string>()),
                     "--socket", server.address()};
    if (sample.value("task", std::string("split")) != "auto") {
        args << "--clip" << QString::fromStdString(id.str());
    }
    if (!output.isEmpty()) args << "--export" << output;
    const auto result = runPolicy(python, args);
    const auto& action = result.at("action");
    const auto expectedTask = heldOut.value("prediction_task", sample.value("task", std::string("split")));
    const bool keep = expectedTask == "keep";
    const auto& decision = result.at("decision");
    require(decision.at("task") == expectedTask && decision.at("cut") == heldOut.at("prediction_frame"),
            "desktop and held-out evaluations chose different decisions");
    require(engine.editRevision() == startingRevision + (keep ? 0 : 1) &&
            engine.history().undoIndex() == startingHistory + (keep ? 0 : 1),
            "the decision changed an unexpected number of revisions or history entries");
    if (!output.isEmpty()) {
        const auto& exported = result.at("export").at("result");
        const auto expectedFrames = expectedTask == "trim-end"
            ? heldOut.at("prediction_frame").get<int>() : sample.at("frames").get<int>();
        require(exported.at("source_revision") == engine.editRevision() &&
                exported.at("duration_frames") == expectedFrames &&
                QFileInfo(output).size() > 0, "the policy did not export the edited native revision");
        std::cout << "Trained model exported the native active scene to " << output.toStdString() << '\n';
    }
    if (keep) {
        require(action.is_null() && expectedAction.is_null() && result.at("revision") == startingRevision &&
                timeline->mainTrack().clips().size() == 1, "Keep modified the native timeline");
    } else if (expectedTask == "split") {
        require(action.at("type") == expectedAction.at("type") && action.at("type") == "timeline.split",
                "checkpoint emitted a different editing action");
        const auto expected = TimelineTime::fromTicks(
            heldOut.at("prediction_frame").get<int>() * core::TICKS_PER_SECOND / fps);
        const core::ClipId right(action.at("right").get<std::string>());
        const auto* rightClip = timeline->findClip(right);
        require(rightClip && rightClip->startTime() == expected && timeline->findClip(id)->duration() == expected,
                "model split did not reach the native timeline");
        pressKey(window, Qt::Key_Z, Qt::ControlModifier);
        require(!timeline->findClip(right), "native Undo did not remove the model's right clip");
    } else {
        require(action.at("type") == "timeline.trim" && action.at("source") == expectedAction.at("source"),
                "model emitted a different trim range");
        const auto& source = action.at("source");
        const auto sourceIn = TimelineTime::fromTicks(source.at("start").get<int>() * core::TICKS_PER_SECOND / fps);
        const auto sourceOut = TimelineTime::fromTicks(source.at("end").get<int>() * core::TICKS_PER_SECOND / fps);
        const auto* trimmed = timeline->findClip(id);
        require(trimmed && trimmed->startTime() == sourceIn && trimmed->trimStart() == sourceIn &&
                trimmed->duration() == sourceOut - sourceIn, "model trim did not reach the native timeline");
        pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    }
    require(timeline->findClip(id)->duration() == duration && timeline->findClip(id)->trimStart().ticks() == 0,
            "native Undo or Keep did not preserve the original clip");
    std::cout << "Trained model decided " << expectedTask << " on held-out media through the Qt socket";
    if (!keep) std::cout << " at frame " << heldOut.at("prediction_frame");
    std::cout << '\n';
}

void runModelBatch(const QString& python, const QString& policy, const json& sample, const QString& output,
                   bool closeGaps = false) {
    media::MediaLibrary library;
    editor::EditorEngine engine;
    render::RenderEngine renderer(320, 180);
    ui::MainWindow window(engine, library, renderer);
    window.resize(1280, 840);
    window.show();
    QApplication::processEvents();

    const auto fps = sample.at("fps").get<int>();
    const auto frames = sample.at("frames").get<int>();
    const auto tickPerFrame = core::TICKS_PER_SECOND / fps;
    engine.project().settings().fps = {fps, 1};
    engine.project().settings().canvasSize = {96, 64};
    auto* timeline = engine.activeTimeline();
    const auto main = timeline->mainTrack().id();
    const auto overlay = timeline->addTrack(editor::TrackType::Video, "Protected overlay").id();
    const auto duration = TimelineTime::fromTicks(frames * tickPerFrame);
    const auto& cases = sample.at("desktop_cases");
    int offset = 0;
    for (const auto* task : {"keep", "split", "trim-start", "trim-end"}) {
        auto probe = media::MediaProbe::probe(cases.at(task).at("video").get<std::string>());
        require(probe.ok() && probe.value()->hasVideo(), "could not import the batch footage");
        library.addAsset(probe.value());
        editor::Clip clip(core::ClipId(task), editor::ClipType::Video, task,
                          TimelineTime::fromTicks(offset * tickPerFrame), duration);
        clip.setMediaId(probe.value()->id());
        clip.setSourceDuration(probe.value()->duration());
        require(engine.addClip(main, std::move(clip)), "could not add the batch clip");
        if (offset == 0) {
            editor::Clip locked(core::ClipId("protected"), editor::ClipType::Video, "Protected",
                                TimelineTime::zero(), TimelineTime::fromTicks(tickPerFrame));
            locked.setMediaId(probe.value()->id());
            locked.setSourceDuration(probe.value()->duration());
            require(engine.addClip(overlay, std::move(locked)), "could not add the protected overlay");
            timeline->findTrack(overlay)->setLocked(true);
        }
        offset += frames;
    }
    const auto original = engine.saveProjectToJson();
    const auto revision = engine.editRevision();
    const auto undoIndex = engine.history().undoIndex();
    vecp::LocalServer server(engine, library);
    require(server.start(), "could not start the multi-clip model socket");
    QStringList args{policy, "apply", "--scene",
                     "--checkpoint", QString::fromStdString(sample.at("checkpoint").get<std::string>()),
                     "--socket", server.address()};
    if (closeGaps) args << "--close-gaps";
    if (!output.isEmpty()) args << "--export" << output;
    QString projectCopy;
    if (closeGaps && !output.isEmpty()) {
        const QFileInfo file(output);
        projectCopy = file.absoluteDir().filePath(file.completeBaseName() + ".catchim");
        args << "--save-project" << projectCopy;
    }
    const auto result = runPolicy(python, args);
    require(result.at("revision") == revision + 1 && engine.history().undoIndex() == undoIndex + 1 &&
            result.at("response").at("result").at("actions").size() == (closeGaps ? 4 : 3),
            "the model's three edits were not committed as one batch");
    const auto& skipped = result.at("skipped");
    require(skipped.size() == 1 && skipped.at(0).at("clip") == "protected" &&
            timeline->findClip(core::ClipId("protected"))->duration().ticks() == tickPerFrame,
            "model edited the protected video");
    const auto& decisions = result.at("decisions");
    require(decisions.size() == 4, "model did not decide for all four eligible videos");
    for (const auto& item : decisions) {
        const auto id = item.at("clip").get<std::string>();
        const auto& decision = item.at("decision");
        require(decision.at("task") == id && decision.at("cut") == cases.at(id).at("prediction_frame"),
                "multi-clip decision differs from single-clip inference");
        const auto* clip = timeline->findClip(core::ClipId(id));
        require(clip, "model removed an original clip");
        if (id == "keep") {
            require(item.at("action").is_null() && clip->duration() == duration, "Keep modified the selected video");
        } else if (id == "split") {
            const auto* right = timeline->findClip(core::ClipId(item.at("action").at("right").get<std::string>()));
            require(right && right->startTime() == clip->endTime() && right->duration() + clip->duration() == duration,
                    "batch split did not preserve the clip coverage");
        } else {
            const auto& source = cases.at(id).at("executed_action").at("source");
            require(clip->trimStart().ticks() == source.at("start").get<int>() * tickPerFrame &&
                    clip->duration().ticks() == (source.at("end").get<int>() - source.at("start").get<int>()) * tickPerFrame,
                    "batch trim did not reach the predicted source range");
        }
    }
    int removedFrames = 0;
    if (closeGaps) {
        removedFrames = cases.at("trim-start").at("prediction_frame").get<int>();
        require(result.at("close_gaps").at("removed_ticks") == removedFrames * tickPerFrame,
                "the model's trim left an unexpected empty interval");
        auto cursor = TimelineTime::zero();
        for (const auto& clip : timeline->mainTrack().clips()) {
            require(clip.startTime() == cursor, "the assembled video has a gap");
            cursor = clip.endTime();
        }
    }
    if (!output.isEmpty()) {
        const auto& exported = result.at("export").at("result");
        require(exported.at("source_revision") == revision + 1 && QFileInfo(output).size() > 0 &&
                exported.at("duration_frames") ==
                    frames * 3 + cases.at("trim-end").at("prediction_frame").get<int>() - removedFrames,
                "native scene was not exported at the edited revision");
        std::cout << "Trained model exported one edited scene to " << output.toStdString() << '\n';
        if (!projectCopy.isEmpty()) {
            const auto& projectResult = result.at("project").at("result");
            require(projectResult.at("source_revision") == exported.at("source_revision") &&
                    engine.history().undoIndex() == undoIndex + 1,
                    "project and MP4 were saved at different edited revisions");
            const QFileInfo file(output);
            const auto reopened = file.absoluteDir().filePath(file.completeBaseName() + "-reopened.mp4");
            verifyReopenedProject(engine, library, projectCopy, reopened, exported.at("duration_frames").get<int>());
            std::cout << "Saved and reopened the editable Qt project at " << projectCopy.toStdString() << '\n';
        }
    }
    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(engine.saveProjectToJson() == original, "native Undo did not restore the model-edited scene");
    std::cout << "One Qt batch executed four model decisions and restored the scene with one Undo\n";
}

void runModel(const QString& python, const QString& policy, const QString& evaluation, const QString& output) {
    QFile evaluationFile(evaluation);
    require(evaluationFile.open(QIODevice::ReadOnly), "cannot read the model evaluation");
    const auto sample = json::parse(evaluationFile.readAll().toStdString());
    if (sample.value("task", std::string("split")) != "auto") {
        runModelCase(python, policy, sample, sample.at("predictions").at(0), sample.at("executed_action"), output);
        return;
    }
    require(output.isEmpty() || (QDir(output).exists() && QDir(output).isEmpty()),
            "the auto export path must be an existing empty directory");
    for (const auto* task : {"keep", "split", "trim-start", "trim-end"}) {
        const auto& heldOut = sample.at("desktop_cases").at(task);
        const auto path = output.isEmpty() ? QString{} : QDir(output).filePath(QString(task) + ".mp4");
        runModelCase(python, policy, sample, heldOut, heldOut.at("executed_action"), path);
    }
    runModelBatch(python, policy, sample, output.isEmpty() ? QString{} : QDir(output).filePath("scene.mp4"));
    runModelBatch(python, policy, sample, output.isEmpty() ? QString{} : QDir(output).filePath("scene-compacted.mp4"), true);
}
QByteArray mediaCommand(const char* executable, const QStringList& args) {
    QProcess process;
    process.start(executable, args);
    if (!process.waitForFinished(15000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        throw std::runtime_error(std::string(executable) + ": " + process.readAllStandardError().toStdString());
    }
    return process.readAllStandardOutput();
}

QByteArray fileContents(const QString& path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "cannot read exported MP4");
    return file.readAll();
}

void runTransition(const QString& red, const QString& blue, const QDir& output) {
    editor::EditorEngine engine;
    media::MediaLibrary library;
    engine.project().settings().fps = {24, 1};
    engine.project().settings().canvasSize = {96, 64};
    auto* timeline = engine.activeTimeline();
    const auto overlay = timeline->addTrack(editor::TrackType::Video, "Incoming").id();
    const auto add = [&](const QString& path, const char* id, const core::TrackId& track, double start, double length) {
        const auto source = media::MediaProbe::probe(std::filesystem::path(path.toStdU16String()));
        require(source.ok() && source.value()->hasVideo(), "could not import the transition fixture");
        library.addAsset(source.value());
        editor::Clip clip(core::ClipId(id), editor::ClipType::Video, id,
                          TimelineTime::fromSeconds(start), TimelineTime::fromSeconds(length));
        clip.setMediaId(source.value()->id());
        clip.setSourceDuration(source.value()->duration());
        require(engine.addClip(track, std::move(clip)), "could not place transition fixture");
    };
    add(red, "out", timeline->mainTrack().id(), 0, 1.75);
    add(blue, "in", overlay, 1.25, 1.25);
    vecp::LocalServer server(engine, library);
    require(server.start(), "could not open the transition socket");
    Client client(server.address());
    vecp::TrainingRecorder recorder(engine, library);
    const auto journal = output.filePath("transition.jsonl");
    require(recorder.start(journal), "could not start the transition recorder");
    engine.selectClips({core::ClipId("in"), core::ClipId("out")});
    const auto read = [&] {
        return client.request({{"type", "transition.inspect"}, {"before", "out"}, {"clip", "in"}});
    };
    require(read()["result"] == json{{"duration_ticks", 0}, {"max_duration_ticks", 60000}} &&
            recorder.recordTransition(), "could not approve the initial hard cut");
    const auto original = engine.saveProjectToJson();
    const auto revision = engine.editRevision();
    const auto crossfade = json{{"type", "transition.set"}, {"before", "out"}, {"clip", "in"},
                                {"duration_ticks", 60000}};
    const auto apply = [&](const json& actions, std::uint64_t rev) {
        return client.request({{"type", "actions.apply"}, {"actions", actions}, {"expected_revision", rev}});
    };
    auto invalid = crossfade;
    invalid["duration_ticks"] = 60001;
    require(apply(json::array({crossfade, invalid}), revision)["error"]["action_index"] == 1 &&
            apply(json::array({crossfade}), revision - 1)["error"]["code"] == "revision_conflict" &&
            engine.saveProjectToJson() == original, "invalid transition batch changed the project");
    timeline->findTrack(overlay)->setLocked(true);
    require(apply(json::array({crossfade}), revision)["error"]["code"] == "invalid_action",
            "a locked transition target was accepted");
    timeline->findTrack(overlay)->setLocked(false);
    const auto receipt = apply(json::array({crossfade}), revision);
    require(receipt["result"]["transitions"][0]["duration_ticks"] == 60000 && engine.editRevision() == revision + 1 &&
            read()["result"]["duration_ticks"] == 60000 && recorder.recordTransition(), "cross dissolve was not stored");
    const auto rows = fileContents(journal).trimmed().split('\n');
    const auto last = json::parse(rows.back().toStdString());
    require(rows.size() == 2 && last["schema"] == "kiyoedit.transition/1" && last["duration_ticks"] == 60000 &&
            last["before"]["clip"] == "out" && last["after"]["clip"] == "in" &&
            last["after"]["start_ticks"] == 150000, "native approvals lost transition timing or recorded an AI edit");

    const auto path = output.filePath("transition.catchim");
    require(client.request({{"type", "project.save"}, {"expected_revision", engine.editRevision()},
                            {"path", path.toStdString()}}).contains("result"), "could not save the transition");
    const auto mp4 = output.filePath("transition.mp4");
    verifyReopenedProject(engine, library, path, mp4, 60);
    const auto frames = mediaCommand("ffmpeg", {"-v", "error", "-xerror", "-i", mp4, "-an", "-c:v", "rawvideo",
                                               "-threads:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"});
    const auto pixel = [&](int frame, int channel) {
        return static_cast<unsigned char>(frames[3 * (frame * 96 * 64 + 32 * 96 + 48) + channel]);
    };
    require(frames.size() == 60 * 96 * 64 * 3 && pixel(29, 0) > 220 && pixel(42, 2) > 220 &&
            pixel(36, 0) > 95 && pixel(36, 0) < 165 && pixel(36, 2) > 95 && pixel(36, 2) < 165,
            "exported cross dissolve did not blend both shots");
    require(engine.undo() && engine.saveProjectToJson() == original && read()["result"]["duration_ticks"] == 0,
            "undo did not restore the hard cut");
}

void runExport() {
    QTemporaryDir temp;
    require(temp.isValid(), "unable to create the export fixture folder");
    const auto outputDir = qEnvironmentVariable("KIYOEDIT_NATIVE_DEMO_DIR", temp.path());
    require(QDir(outputDir).exists() && QDir(outputDir).isEmpty(), "export fixture folder must be empty");
    const QDir dir(outputDir);
    const auto red = dir.filePath("red.mp4");
    const auto blue = dir.filePath("blue.mp4");
    const auto music = dir.filePath("music.wav");
    const auto output = dir.filePath("output.mp4");

    const auto makeVideo = [](const QString& path, const QString& color, int pitch) {
        mediaCommand("ffmpeg", {"-v", "error", "-nostdin", "-f", "lavfi", "-i",
            "color=c=" + color + ":s=96x64:r=24:d=2", "-f", "lavfi", "-i",
            QString("sine=frequency=%1:sample_rate=44100:duration=2").arg(pitch),
            "-c:v", "libx264", "-threads:v", "1", "-c:a", "aac", path});
    };
    makeVideo(red, "red", 440);
    makeVideo(blue, "blue", 660);
    runTransition(red, blue, dir);
    mediaCommand("ffmpeg", {"-v", "error", "-nostdin", "-f", "lavfi", "-i",
        "sine=frequency=880:sample_rate=48000:duration=2.5", music});

    editor::EditorEngine engine;
    media::MediaLibrary library;
    auto& project = engine.project();
    project.settings().canvasSize = {96, 64};
    project.settings().fps = {24, 1};
    auto* timeline = engine.activeTimeline();
    auto add = [&](const QString& path, const char* clipId, editor::ClipType type,
                   const core::TrackId& track, double start, double duration) {
        auto asset = media::MediaProbe::probe(std::filesystem::path(path.toStdU16String()));
        require(asset.ok() && asset.value()->hasAudio(), "test asset did not have an audio stream");
        library.addAsset(asset.value());
        editor::Clip clip(core::ClipId(clipId), type, clipId, TimelineTime::fromSeconds(start),
                          TimelineTime::fromSeconds(duration));
        clip.setMediaId(asset.value()->id());
        clip.setSourceDuration(asset.value()->duration());
        require(engine.addClip(track, std::move(clip)), "could not insert a test media clip");
    };
    const auto main = timeline->mainTrack().id();
    const auto bed = timeline->addTrack(editor::TrackType::Audio, "Music").id();
    add(QDir::current().relativeFilePath(red), "red", editor::ClipType::Video, main, 0, 1.5);
    add(blue, "blue", editor::ClipType::Video, main, 1.5, 1);
    add(music, "bed", editor::ClipType::Audio, bed, 0, 2.5);
#if defined(CATCHIM_HAVE_FFMPEG_DECODER)
    const auto silentPath = dir.filePath("silent.mkv");
    mediaCommand("ffmpeg", {"-v", "error", "-nostdin", "-f", "lavfi", "-i",
        "color=c=gray:s=96x64:r=24:d=1", "-an", "-c:v", "ffv1", "-threads:v", "1", silentPath});
    auto silent = media::MediaProbe::probe(std::filesystem::path(silentPath.toStdU16String()));
    require(silent.ok() && silent.value()->hasVideo() && !silent.value()->hasAudio() &&
            silent.value()->duration() == TimelineTime::fromSeconds(1),
            "video-only Matroska metadata was guessed from its extension");
    library.addAsset(silent.value());
    const auto overlay = timeline->addTrack(editor::TrackType::Video, "Hidden probe fixture").id();
    editor::Clip fixture(core::ClipId("silent"), editor::ClipType::Video, "Silent video",
                         TimelineTime::zero(), TimelineTime::fromSeconds(1));
    fixture.setMediaId(silent.value()->id());
    require(engine.addClip(overlay, std::move(fixture)), "could not place silent video");
    timeline->findTrack(overlay)->setHidden(true);
#endif

    vecp::LocalServer server(engine, library);
    require(server.start(), "could not start the export socket");
    Client client(server.address());
    const auto initial = client.request({{"type", "timeline.inspect"}});
    const auto requests = client.request({{"type", "capabilities"}}).at("result").at("requests");
    require(std::find(requests.begin(), requests.end(), "export.video") != requests.end(),
            "native export capability unavailable");
    const auto trim = client.request({{"type", "actions.apply"}, {"expected_revision", initial["revision"]},
        {"actions", json::array({{{"type", "timeline.trim"}, {"clip", "red"},
                                  {"source", {{"start", 12}, {"end", 36}}}}})}});
    require(trim.contains("result"), "could not commit the edit before export");
    auto request = json{{"type", "export.video"}, {"expected_revision", initial["revision"]},
        {"path", output.toStdString()}, {"width", 96}, {"height", 64}};
    require(client.request(request)["error"]["code"] == "revision_conflict" && !QFile::exists(output),
            "stale export unexpectedly wrote a file");
    request["expected_revision"] = trim["revision"];
    client.send(request);
    require(waitFor([&] { return !dir.entryList({".kiyoedit-*"}, QDir::Dirs | QDir::Hidden).isEmpty(); }),
            "export never staged its snapshot while the editor was interactive");
    timeline->findTrack(bed)->setMuted(true);
    engine.notifyTimelineChanged();
    auto encoded = client.receive(30000);
    if (!encoded.contains("result")) throw std::runtime_error(encoded.dump());
    require(encoded["result"]["duration_frames"] == 60 && encoded["result"]["source_revision"] == trim["revision"] &&
            encoded["revision"] == engine.editRevision() && encoded["revision"] != trim["revision"],
            "export revision or frame count differs from the native snapshot");

    const auto rgb = mediaCommand("ffmpeg", {"-v", "error", "-i", output, "-an",
        "-c:v", "rawvideo", "-threads:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"});
    require(rgb.size() == 60 * 96 * 64 * 3, "could not decode each exported frame");
    auto channel = [&](int frame, int index) {
        return static_cast<unsigned char>(rgb[3 * (frame * 96 * 64 + 32 * 96 + 48) + index]);
    };
    require(channel(5, 0) < 15 && channel(5, 1) < 15 && channel(5, 2) < 15,
            "trimmed gap should show the canvas background");
    require(channel(20, 0) > 220 && channel(20, 2) < 25, "first trimmed source is missing");
    require(channel(45, 0) < 25 && channel(45, 2) > 220, "second video source is missing");

    const auto pcm = mediaCommand("ffmpeg", {"-v", "error", "-i", output, "-vn", "-ac", "1", "-f", "f32le", "pipe:1"});
    require(pcm.size() >= 120000 * 4, "could not decode the whole mixed audio track");
    auto amplitude = [](const QByteArray& samples, int start, int pitch) {
        double sine = 0, cosine = 0;
        for (int i = 0; i < 4800; ++i) {
            float sample;
            std::memcpy(&sample, samples.constData() + (start + i) * sizeof(float), sizeof(float));
            const auto phase = 2 * std::numbers::pi * pitch * i / 48000;
            sine += sample * std::sin(phase);
            cosine += sample * std::cos(phase);
        }
        return std::hypot(sine, cosine) / 2400;
    };
    require(amplitude(pcm, 4800, 440) < .01 && amplitude(pcm, 4800, 880) > .03,
            "trimmed audio gap or music timeline is wrong");
    require(amplitude(pcm, 38400, 440) > .03 && amplitude(pcm, 38400, 880) > .03 &&
            amplitude(pcm, 86400, 660) > .03 && amplitude(pcm, 86400, 880) > .03,
            "export must keep the snapshot's source audio and music after a later edit");

    timeline->findTrack(bed)->setMuted(false);
    engine.notifyTimelineChanged();
    request["expected_revision"] = engine.editRevision();
    require(amplitude(pcm, 110400, 660) > .03 && amplitude(pcm, 110400, 880) > .03,
            "the last audio slice lost a source after seeking");

    const auto gainAction = json{{"type", "audio.set_gain"}, {"clip", "bed"}, {"gain_db", -12}};
    const auto changeGain = [&](json actions) {
        return client.request({{"type", "actions.apply"}, {"expected_revision", engine.editRevision()},
                               {"actions", std::move(actions)}});
    };
    const auto preMix = engine.saveProjectToJson();
    const auto preMixRevision = engine.editRevision();
    auto invalid = gainAction;
    invalid["gain_db"] = 13;
    require(changeGain(json::array({invalid}))["error"]["code"] == "invalid_action",
            "gain accepted a level beyond the native renderer range");
    timeline->findTrack(bed)->setLocked(true);
    require(changeGain(json::array({gainAction}))["error"]["code"] == "invalid_action",
            "gain accepted a locked track");
    timeline->findTrack(bed)->setLocked(false);
    auto invalidTarget = gainAction;
    invalidTarget["clip"] = "missing";
    require(changeGain(json::array({gainAction, invalidTarget}))["error"]["action_index"] == 1 &&
            engine.editRevision() == preMixRevision && engine.saveProjectToJson() == preMix,
            "invalid gain batch altered the timeline");

    const auto gain = changeGain(json::array({gainAction}));
    require(gain["result"]["gain_db"] == -12 && gain["revision"] == preMixRevision + 1 &&
            timeline->findClip(core::ClipId("bed"))->getParam<std::string>("audio.volumeUnit", "") == "db",
            "gain edit did not set the native dB value");
    const auto mixFile = dir.filePath("mix.jsonl");
    vecp::TrainingRecorder recorder(engine, library);
    require(recorder.start(mixFile), "could not start the mix recorder");
    engine.selectClips({core::ClipId("red"), core::ClipId("bed")});
    require(recorder.recordMix() && engine.editRevision() == preMixRevision + 1, "mix approval changed the timeline");
    const auto label = json::parse(fileContents(mixFile).toStdString());
    require(label["schema"] == "kiyoedit.mix/1" && label["reference"]["clip"] == "red" &&
            label["reference"]["source_in_ticks"] == 60000 && label["bed"]["clip"] == "bed" &&
            std::abs(label["bed"]["gain_db"].get<double>() + 12) < .01, "mix label lost the roles or native gain");

    auto lower = request;
    const auto lowerPath = dir.filePath("lower-bed.mp4");
    lower["path"] = lowerPath.toStdString();
    lower["expected_revision"] = engine.editRevision();
    require(client.request(lower, false, 30000)["result"]["duration_frames"] == 60, "could not export the gain edit");
    const auto quieter = mediaCommand("ffmpeg", {"-v", "error", "-i", lowerPath, "-vn", "-ac", "1",
                                                 "-f", "f32le", "pipe:1"});
    require(quieter.size() >= 120000 * 4, "could not decode the edited audio");
    const auto bedRatio = amplitude(quieter, 38400, 880) / amplitude(pcm, 38400, 880);
    const auto voiceRatio = amplitude(quieter, 38400, 440) / amplitude(pcm, 38400, 440);
    require(bedRatio > .20 && bedRatio < .31 && voiceRatio > .90 && voiceRatio < 1.10,
            "decoded MP4 does not reflect the requested attenuation of only the background");
    require(engine.undo() && engine.saveProjectToJson() == preMix, "Undo did not restore the pre-mix project");
    request["expected_revision"] = engine.editRevision();

    const auto points = json::array({{{"time_ticks", 0}, {"gain_db", -12}},
                                     {{"time_ticks", 120000}, {"gain_db", -12}},
                                     {{"time_ticks", 168000}, {"gain_db", 0}},
                                     {{"time_ticks", 300000}, {"gain_db", 0}}});
    const auto envelope = json{{"type", "audio.set_gain_envelope"}, {"clip", "bed"}, {"points", points}};
    auto invalidEnvelope = envelope;
    invalidEnvelope["points"][2]["time_ticks"] = 120000;
    const auto beforeEnvelope = engine.editRevision();
    require(changeGain(json::array({invalidEnvelope}))["error"]["code"] == "invalid_action" &&
            engine.editRevision() == beforeEnvelope, "envelope accepted duplicate ticks");
    const auto shaped = changeGain(json::array({envelope}));
    require(shaped["result"]["points"] == 4 && shaped["revision"] == beforeEnvelope + 1,
            "envelope did not install one native animation channel");
    require(changeGain(json::array({envelope}))["error"]["code"] == "invalid_action",
            "envelope overwrote existing automation");
    const auto envelopeObservation = client.request({{"type", "timeline.inspect"}})["result"];
    bool foundAutomation = false;
    for (const auto& track : envelopeObservation["tracks"]) {
        for (const auto& clip : track["clips"]) {
            if (clip["id"] == "bed") {
                foundAutomation = clip["audio_gain_points"] == points && !clip.contains("static_audio");
            }
        }
    }
    require(foundAutomation, "timeline observation lost the applied gain keyframes");
    engine.selectClips({core::ClipId("red"), core::ClipId("bed")});
    require(recorder.recordMix(), "could not approve native gain envelope");
    const auto journal = fileContents(mixFile).trimmed().split('\n');
    const auto dynamicLabel = json::parse(journal.back().toStdString());
    require(journal.size() == 2 && dynamicLabel["schema"] == "kiyoedit.duck/1" && dynamicLabel["points"] == points,
            "training record lost the envelope's tick positions or levels");
    auto dynamicExport = request;
    const auto dynamicPath = dir.filePath("envelope.mp4");
    dynamicExport["path"] = dynamicPath.toStdString();
    dynamicExport["expected_revision"] = engine.editRevision();
    require(client.request(dynamicExport, false, 30000)["result"]["duration_frames"] == 60,
            "could not export the envelope");
    const auto ducked = mediaCommand("ffmpeg", {"-v", "error", "-i", dynamicPath, "-vn", "-ac", "1",
                                               "-f", "f32le", "pipe:1"});
    require(ducked.size() >= 120000 * 4, "could not decode the envelope export");
    const auto during = amplitude(ducked, 38400, 880) / amplitude(pcm, 38400, 880);
    const auto after = amplitude(ducked, 86400, 880) / amplitude(pcm, 86400, 880);
    require(during > .20 && during < .31 && after > .90 && after < 1.10 &&
            amplitude(ducked, 38400, 440) / amplitude(pcm, 38400, 440) > .90,
            "decoded AAC did not lower and restore only the bed");
    const auto envelopeProject = dir.filePath("envelope.catchim");
    require(client.request({{"type", "project.save"}, {"expected_revision", engine.editRevision()},
                            {"path", envelopeProject.toStdString()}}).contains("result"),
            "could not save the native envelope");
    const auto savedEnvelope = json::parse(fileContents(envelopeProject).toStdString());
    const auto& originalPaths = initial["result"]["video_sources"];
    for (const auto& asset : savedEnvelope["mediaAssets"]) {
        const auto id = asset["id"].get<std::string>();
        if (originalPaths.contains(id)) {
            require(asset["path"] == originalPaths[id], "save and observation disagreed on the absolute media path");
        }
    }
    const auto reopenedPath = dir.filePath("envelope-reopened.mp4");
    verifyReopenedProject(engine, library, envelopeProject, reopenedPath, 60);
    const auto reopened = mediaCommand("ffmpeg", {"-v", "error", "-i", reopenedPath, "-vn", "-ac", "1",
                                                  "-f", "f32le", "pipe:1"});
    require(reopened.size() == ducked.size() &&
            std::abs(amplitude(reopened, 38400, 880) - amplitude(ducked, 38400, 880)) < .003 &&
            std::abs(amplitude(reopened, 86400, 880) - amplitude(ducked, 86400, 880)) < .003,
            "saved project did not retain the rendered gain envelope");
    require(engine.undo() && engine.saveProjectToJson() == preMix, "Undo did not remove the envelope");
    request["expected_revision"] = engine.editRevision();

    const auto gradeAction = json{{"type", "color.grade"}, {"clip", "red"},
        {"params", {{"exposure", -1.0}, {"saturation", 0.0}, {"temperature", 0.0}}}};
    auto invalidGrade = gradeAction;
    invalidGrade["clip"] = "blue";
    invalidGrade["params"]["temperature"] = 2.0;
    const auto beforeGrade = engine.editRevision();
    require(changeGain(json::array({gradeAction, invalidGrade}))["error"]["action_index"] == 1 &&
            engine.editRevision() == beforeGrade, "invalid grade batch changed the timeline");
    const auto graded = changeGain(json::array({gradeAction}));
    require(graded["result"]["params"] == gradeAction["params"] && engine.editRevision() == beforeGrade + 1 &&
            timeline->findClip(core::ClipId("red"))->effects().size() == 1, "grade did not use a native clip effect");

    engine.selectClips({core::ClipId("blue"), core::ClipId("red")});
    require(recorder.recordGrade(), "explicit approval did not record the reference grade");
    const auto gradeJournal = fileContents(mixFile).trimmed().split('\n');
    const auto gradeLabel = json::parse(gradeJournal.back().toStdString());
    require(gradeLabel["schema"] == "kiyoedit.grade/1" && gradeLabel["reference"]["clip"] == "blue" &&
            gradeLabel["target"]["grade"] == gradeAction["params"], "grade approval lost its labels");

    auto gradeRequest = request;
    const auto gradeOutput = dir.filePath("graded.mp4");
    gradeRequest["path"] = gradeOutput.toStdString();
    gradeRequest["expected_revision"] = engine.editRevision();
    require(client.request(gradeRequest, false, 30000)["result"]["duration_frames"] == 60,
            "could not export the grade");
    const auto gradedRgb = mediaCommand("ffmpeg", {"-v", "error", "-i", gradeOutput, "-an",
        "-c:v", "rawvideo", "-threads:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"});
    require(gradedRgb.size() == rgb.size(), "graded video lost frames");
    const auto redIndex = 3 * (20 * 96 * 64 + 32 * 96 + 48);
    const auto blueIndex = 3 * (45 * 96 * 64 + 32 * 96 + 48) + 2;
    require(static_cast<unsigned char>(gradedRgb[redIndex]) > 105 &&
            static_cast<unsigned char>(gradedRgb[redIndex]) < 145 &&
            gradedRgb[blueIndex] == rgb[blueIndex], "decoded video did not apply only the target grade");

    auto lighter = gradeAction;
    lighter["params"]["exposure"] = -0.50;
    require(changeGain(json::array({lighter}))["result"]["params"] == lighter["params"] &&
            timeline->findClip(core::ClipId("red"))->effects().size() == 1 &&
            engine.undo() && engine.undo() && engine.saveProjectToJson() == preMix,
            "reapplying the grade stacked effects or failed to restore the clip");
    request["expected_revision"] = engine.editRevision();

    // Exercise a forward seek beyond the playback cache and a backward scrub.
    media::NativeVideoDecoder decoder;
    const auto exportedPath = std::filesystem::path(output.toStdU16String());
    int width = 0, height = 0;
    std::vector<uint8_t> pixels;
    auto center = [&](int channel) { return pixels[4 * (32 * width + 48) + channel]; };
    require(decoder.getFrame(exportedPath, .2, width, height, pixels), "decoder could not read the first interval");
    require(decoder.getFrame(exportedPath, 2.4, width, height, pixels) && center(2) > 220,
            "decoder forward seek did not reach the blue clip");
    require(decoder.getFrame(exportedPath, .8, width, height, pixels) && center(0) > 220,
            "decoder backward seek did not reach the red clip");

    const auto original = fileContents(output);
    require(client.request(request)["error"]["code"] == "render_failed" && fileContents(output) == original,
            "renderer replaced an existing file");
    const auto moved = dir.filePath("unavailable.mp4");
    require(QFile::rename(blue, moved), "could not simulate an offline video");
    const auto failed = dir.filePath("failed.mp4");
    request["path"] = failed.toStdString();
    const auto rejected = client.request(request, false, 30000);
    require(QFile::rename(moved, blue), "could not restore the video fixture");
    require(rejected["error"]["code"] == "render_failed" && !QFile::exists(failed),
            "an unreadable source must fail before the MP4 is published");
    const auto movedAudio = dir.filePath("unavailable.wav");
    require(QFile::rename(music, movedAudio), "could not simulate an offline audio track");
    const auto rejectedAudio = client.request(request, false, 30000);
    require(QFile::rename(movedAudio, music), "could not restore the audio fixture");
    require(rejectedAudio["error"]["code"] == "render_failed" && !QFile::exists(failed),
            "an offline audio track must fail even after a previous export decoded it");
    engine.project().createScene("Alternate Scene");
    engine.notifyProjectChanged();
    const auto savedPath = dir.filePath(QString::fromUtf8("Bản dựng.catchim"));
    const auto state = engine.saveProjectToJson();
    const auto saveRevision = engine.editRevision();
    const auto saveHistory = engine.history().undoIndex();
    auto save = json{{"type", "project.save"}, {"expected_revision", saveRevision - 1}, {"path", savedPath.toStdString()}};
    require(client.request(save)["error"]["code"] == "revision_conflict" && !QFile::exists(savedPath),
            "a stale revision unexpectedly wrote a project file");
    save["expected_revision"] = saveRevision;
    const auto saved = client.request(save);
    require(saved["result"]["source_revision"] == saveRevision && saved["revision"] == saveRevision &&
            engine.saveProjectToJson() == state && engine.history().undoIndex() == saveHistory,
            "saving a project copy changed the active project or its history");
    const auto bytes = fileContents(savedPath);
    require(client.request(save)["error"]["code"] == "save_failed" && fileContents(savedPath) == bytes,
            "project save replaced an existing file");
    verifyReopenedProject(engine, library, savedPath);
    require(dir.entryList({".kiyoedit-*"}, QDir::Dirs | QDir::Hidden).isEmpty(),
            "the renderer left a temporary directory");
    std::cout << "Native VECP MP4 export, actual frames, mixed audio and source errors verified\n";
}
} // namespace

int main(int argc, char* argv[]) {
    QApplication application(argc, argv);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--export") {
            runExport();
            return 0;
        }
        run();
        runBatch();
        runGapClosure();
        if (argc == 4 || argc == 5) runModel(QString::fromLocal8Bit(argv[1]), QString::fromLocal8Bit(argv[2]),
            QString::fromLocal8Bit(argv[3]), argc == 5 ? QString::fromLocal8Bit(argv[4]) : QString{});
        std::cout << "VECP local socket, native Split, Trim and Undo verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}

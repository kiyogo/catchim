#include "editor/EditorEngine.h"
#include "media/MediaLibrary.h"
#include "media/probe/MediaProbe.h"
#include "render/RenderEngine.h"
#include "ui/MainWindow.h"
#include "ui/theme/Metrics.h"
#include "ui/timeline/TimelineTracksWidget.h"
#include "vecp/LocalServer.h"
#include "vecp/TrainingRecorder.h"

#include <QApplication>
#include <QDialog>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <iostream>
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

    json request(json body, bool fragmented = false) {
        const auto wire = json{{"protocol", "VECP"}, {"version", "0.1"}, {"request", std::move(body)}}.dump();
        socket_.write(wire.data(), wire.size());
        if (fragmented) {
            socket_.flush();
            QApplication::processEvents();
            require(!socket_.canReadLine(), "incomplete JSON line received a reply");
        }
        socket_.write("\n", 1);
        require(waitFor([&] { return socket_.canReadLine(); }), "VECP response timed out");
        return json::parse(socket_.readLine().toStdString());
    }

private:
    QLocalSocket socket_;
};

void pressKey(QWidget& widget, int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QKeyEvent event(QEvent::KeyPress, key, modifiers);
    QApplication::sendEvent(&widget, &event);
    require(event.isAccepted(), "native key handler rejected the shortcut");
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
    require(caps["result"]["actions"] == json::array({"timeline.split", "timeline.trim"}), "incorrect capability discovery");
    const auto observation = [&] { return client.request({{"type", "timeline.inspect"}}); };
    const auto before = observation();
    const auto revision = before.at("revision").get<std::uint64_t>();
    const auto historyBefore = engine.history().undoIndex();
    require(before["result"]["tracks"][0]["clips"].size() == 1, "native source missing from observation");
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

    pressKey(window, Qt::Key_Z, Qt::ControlModifier);
    require(!timeline->findClip(right) && timeline->findClip(id)->duration() == duration &&
            !engine.isClipSelected(right), "native Undo did not restore the original clip");
    auto afterUndo = observation();
    require(afterUndo["result"] == before["result"] && afterUndo["revision"] != revision,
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
}
void runModel(const QString& python, const QString& policy, const QString& evaluation) {
    QFile evaluationFile(evaluation);
    require(evaluationFile.open(QIODevice::ReadOnly), "cannot read the model evaluation");
    const auto sample = json::parse(evaluationFile.readAll().toStdString());
    const auto& heldOut = sample.at("predictions").at(0);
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
    const auto duration = TimelineTime::fromTicks(sample.at("frames").get<int>() * core::TICKS_PER_SECOND / fps);
    const auto expected = TimelineTime::fromTicks(heldOut.at("prediction_frame").get<int>() * core::TICKS_PER_SECOND / fps);
    auto* timeline = engine.activeTimeline();
    const core::ClipId id("held-out");
    editor::Clip clip(id, editor::ClipType::Video, "Held-out footage", TimelineTime::zero(), duration);
    clip.setMediaId(asset.value()->id());
    clip.setSourceDuration(asset.value()->duration());
    require(engine.addClip(timeline->mainTrack().id(), std::move(clip)), "could not add the held-out clip");

    vecp::LocalServer server(engine, library);
    require(server.start(), "could not start the model's desktop socket");
    QProcess process;
    process.start(python, {policy, "apply", "--checkpoint", QString::fromStdString(sample.at("checkpoint").get<std::string>()),
                           "--socket", server.address(), "--clip", QString::fromStdString(id.str())});
    require(process.waitForStarted(), "could not start the policy CLI");
    require(waitFor([&] { return process.state() == QProcess::NotRunning; }, 30000), "policy CLI timed out");
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        throw std::runtime_error(process.readAllStandardError().toStdString());
    }
    const auto result = json::parse(process.readAllStandardOutput().toStdString());
    const auto& action = result.at("action");
    const auto type = action.at("type").get<std::string>();
    const auto& expectedAction = sample.at("executed_action");
    require(action.at("type") == expectedAction.at("type"), "checkpoint emitted a different editing action");
    if (type == "timeline.split") {
        const core::ClipId right(action.at("right").get<std::string>());
        const auto* rightClip = timeline->findClip(right);
        require(rightClip && rightClip->startTime() == expected && timeline->findClip(id)->duration() == expected,
                "model split did not reach the native timeline");
        pressKey(window, Qt::Key_Z, Qt::ControlModifier);
        require(!timeline->findClip(right), "native Undo did not remove the model's right clip");
    } else {
        require(type == "timeline.trim" && action.at("source") == expectedAction.at("source"),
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
            "native Undo did not restore the model-edited clip");
    std::cout << "Trained model applied " << type << " on held-out media through the Qt socket at frame "
              << heldOut.at("prediction_frame") << '\n';
}
} // namespace

int main(int argc, char* argv[]) {
    QApplication application(argc, argv);
    try {
        run();
        if (argc == 4) runModel(QString::fromLocal8Bit(argv[1]), QString::fromLocal8Bit(argv[2]),
                                QString::fromLocal8Bit(argv[3]));
        std::cout << "VECP local socket, native Split, Trim and Undo verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}

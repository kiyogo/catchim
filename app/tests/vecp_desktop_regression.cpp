#include "editor/EditorEngine.h"
#include "media/MediaLibrary.h"
#include "media/probe/MediaProbe.h"
#include "render/RenderEngine.h"
#include "ui/MainWindow.h"
#include "ui/theme/Metrics.h"
#include "ui/timeline/TimelineTracksWidget.h"
#include "vecp/LocalServer.h"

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

namespace {
using nlohmann::json;
using namespace catchim;
using core::TimelineTime;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool waitFor(auto condition) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < 3000) {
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

    vecp::LocalServer server(engine);
    require(server.start(), "local VECP start failed");
    Client client(server.address());
    auto sendSplit = [&](std::uint64_t revision, std::uint64_t at, std::string target = "vecp-right") {
        return client.request({{"type", "actions.apply"}, {"expected_revision", revision},
                               {"actions", {{{"type", "timeline.split"}, {"clip", id.str()},
                                             {"at", at}, {"right", std::move(target)}}}}});
    };
    const auto caps = client.request({{"type", "capabilities"}}, true);
    require(caps["result"]["actions"] == json::array({"timeline.split"}), "incorrect capability discovery");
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
}
} // namespace

int main(int argc, char* argv[]) {
    QApplication application(argc, argv);
    try {
        run();
        std::cout << "VECP local socket, native timeline, Split and Undo verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}

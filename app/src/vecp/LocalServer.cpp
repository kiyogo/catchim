#include "LocalServer.h"

#include "storage/ProjectStorage.h"
#include "ui/export/ExportWorker.h"
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUuid>
#include <cmath>
#include <filesystem>
#include <limits>

namespace catchim::vecp {
namespace {

bool exportAvailable() {
#if defined(_WIN32) || defined(CATCHIM_HAVE_FFMPEG_DECODER)
    return !QStandardPaths::findExecutable("ffmpeg").isEmpty() &&
           !QStandardPaths::findExecutable("ffprobe").isEmpty();
#else
    return false;
#endif
}

void writeReply(QLocalSocket& client, const nlohmann::json& reply) {
    const auto response = reply.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    client.write(response.data(), response.size());
    client.write("\n", 1);
}

bool hasNewFilePath(const QFileInfo& info) {
    return info.absoluteDir().exists() && !info.exists() && !info.isSymLink();
}

std::error_code publishNewFile(const QString& staged, const QString& destination) {
    std::error_code error;
    std::filesystem::create_hard_link(staged.toStdU16String(), destination.toStdU16String(), error);
    return error;
}

} // namespace

struct LocalServer::ActiveExport {
    QString target;
    QTemporaryDir directory;
    QString intermediate;
    std::unique_ptr<ui::ExportWorker> worker;

    ActiveExport(QString destination, const QDir& parent)
        : target(std::move(destination)), directory(parent.filePath(".kiyoedit-XXXXXX")),
          intermediate(directory.filePath("staged.mp4")) {}
};

LocalServer::LocalServer(editor::EditorEngine& engine, const media::MediaLibrary& library)
    : engine_(engine), library_(library), session_(engine, library, exportAvailable()) {
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    QObject::connect(&server_, &QLocalServer::newConnection, &server_, [this] { acceptClients(); });
}

LocalServer::~LocalServer() {
    if (export_) {
        export_->worker->cancel();
        export_->worker->wait();
    }
}

bool LocalServer::start() {
    return server_.listen("catchim-vecp-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
}

void LocalServer::acceptClients() {
    while (auto* client = server_.nextPendingConnection()) {
        QObject::connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
        if (export_ || (client_ && client_->state() != QLocalSocket::UnconnectedState)) {
            client->disconnectFromServer();
            continue;
        }
        client_ = client;
        client->setReadBufferSize(DesktopSession::maxRequestBytes);
        QObject::connect(client, &QLocalSocket::readyRead, client, [this, client] { readRequests(*client); });
        QObject::connect(client, &QLocalSocket::disconnected, &server_, [this, client] {
            if (export_ && client_ == client) export_->worker->cancel();
        });
        readRequests(*client);
    }
}

void LocalServer::continueRequests(QLocalSocket& client) {
    if (client.canReadLine() || client.bytesAvailable() >= static_cast<qint64>(DesktopSession::maxRequestBytes)) {
        QMetaObject::invokeMethod(&client, [this, &client] { readRequests(client); }, Qt::QueuedConnection);
    }
}

void LocalServer::readRequests(QLocalSocket& client) {
    constexpr auto limit = static_cast<qint64>(DesktopSession::maxRequestBytes);
    // Keep request order while an export is rendering a snapshot in the worker.
    if (export_ || (!client.canReadLine() && client.bytesAvailable() < limit)) return;
    if (client.bytesToWrite() >= 16 * limit) {
        client.abort();
        return;
    }
    const auto bytes = client.canReadLine() ? client.readLine(limit + 1) : client.read(limit);
    const bool complete = bytes.endsWith('\n');
    const auto size = complete ? bytes.size() - 1 : bytes.size();
    const bool canEdit = QGuiApplication::mouseButtons() == Qt::NoButton && !QGuiApplication::modalWindow();
    auto response = session_.dispatch(std::string_view(bytes.constData(), size), canEdit);
    if (auto* request = std::get_if<DesktopExport>(&response)) {
        startExport(client, std::move(*request));
        return;
    }
    if (auto* request = std::get_if<DesktopProjectSave>(&response)) {
        writeReply(client, saveProjectCopy(*request));
    } else {
        writeReply(client, std::get<nlohmann::json>(response));
    }
    if (!complete) client.disconnectFromServer();
    else continueRequests(client);
}

nlohmann::json LocalServer::saveProjectCopy(const DesktopProjectSave& request) {
    const auto fail = [&](std::string message) {
        return session_.reply("error", {{"code", "save_failed"}, {"message", std::move(message)}});
    };
    const QFileInfo destination(QString::fromUtf8(request.path));
    const auto extension = destination.suffix().toLower();
    if (!hasNewFilePath(destination) || (extension != "json" && extension != "catchim")) {
        return fail("Use a new .catchim or .json path in an existing destination directory");
    }
    const QTemporaryDir stage(destination.absoluteDir().filePath(".kiyoedit-XXXXXX"));
    if (!stage.isValid()) return fail("Cannot stage the project in the destination directory");
    const auto staged = stage.filePath("project.json");
    auto snapshot = engine_.project();
    media::saveMediaReferences(snapshot, library_);
    for (auto& asset : snapshot.mediaAssets()) {
        if (asset.path.empty()) continue;
        auto absolute = absoluteMediaPath(QString::fromUtf8(asset.path).toStdU16String());
        if (absolute.empty()) return fail("Cannot resolve a media reference");
        asset.path = std::move(absolute);
    }
    try {
        auto saved = storage::ProjectStorage::saveAtomic(snapshot, staged.toStdU16String());
        if (!saved.ok()) return fail(saved.message());
    } catch (const std::exception& error) {
        return fail(error.what());
    }
    const auto target = destination.absoluteFilePath();
    if (auto error = publishNewFile(staged, target)) {
        return fail("Cannot publish the new project: " + error.message());
    }
    return session_.reply("result", {{"path", target.toStdString()}, {"project", snapshot.metadata().id.str()},
                                     {"scene", snapshot.currentSceneId().str()}, {"source_revision", request.revision}});
}

void LocalServer::startExport(QLocalSocket& client, DesktopExport request) {
    const auto fail = [&](const char* message) {
        writeReply(client, session_.reply("error", {{"code", "render_failed"}, {"message", message}}));
        continueRequests(client);
    };
    const QFileInfo requested(QString::fromUtf8(request.path));
    const auto parent = requested.absoluteDir();
    if (!hasNewFilePath(requested) || requested.suffix().compare("mp4", Qt::CaseInsensitive) != 0) {
        fail("Use a new .mp4 path in an existing destination directory");
        return;
    }
    auto& project = engine_.project();
    const auto fps = project.settings().fps;
    const auto duration = project.totalDuration();
    if (fps.denominator <= 0 || fps.numerator < fps.denominator || fps.numerator > 1'000'000 ||
        fps.numerator > 240LL * fps.denominator || duration.ticks() <= 0) {
        fail("Export requires a nonempty timeline with a valid project frame rate");
        return;
    }
    const auto count = std::ceil(static_cast<long double>(duration.ticks()) * fps.numerator /
                                (core::TICKS_PER_SECOND * static_cast<long double>(fps.denominator)));
    if (count > std::numeric_limits<int>::max()) {
        fail("The timeline exceeds the native exporter frame limit");
        return;
    }
    const auto frames = static_cast<int>(count);
    auto job = std::make_unique<ActiveExport>(requested.absoluteFilePath(), parent);
    if (!job->directory.isValid()) {
        fail("Cannot stage an MP4 in the destination directory");
        return;
    }
    const QString rate = QString("%1/%2").arg(fps.numerator).arg(fps.denominator);
    const QString geometry = QString("%1x%2").arg(request.width).arg(request.height);
    const QStringList args{"-v", "error", "-nostdin", "-xerror", "-y", "-f", "rawvideo",
        "-pixel_format", "rgba", "-video_size", geometry, "-framerate", rate, "-i", "pipe:0",
        "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "fast", "-crf", "18",
        "-movie_timescale", "48000", "-movflags", "+faststart", "-f", "mp4", job->intermediate};
    job->worker = std::make_unique<ui::ExportWorker>(project, library_, request.width, request.height,
        fps.toFps(), frames, QStandardPaths::findExecutable("ffmpeg"), args, job->intermediate,
        nullptr, true, 0, ui::ExportWorker::ContentPolicy::VerifyMedia);

    QObject::connect(job->worker.get(), &ui::ExportWorker::exportFinished, &server_,
        [this, connection = QPointer<QLocalSocket>(&client), frames, revision = request.revision]
        (bool succeeded, const QString& message) {
            auto finished = std::move(export_);
            if (!connection || connection->state() != QLocalSocket::ConnectedState) return;
            auto details = message.toStdString();
            if (succeeded) {
                if (auto error = publishNewFile(finished->intermediate, finished->target)) {
                    succeeded = false;
                    details = "Cannot publish the new MP4: " + error.message();
                }
            }
            if (succeeded) {
                writeReply(*connection, session_.reply("result",
                    {{"path", finished->target.toStdString()}, {"duration_frames", frames},
                     {"source_revision", revision}}));
            } else {
                writeReply(*connection, session_.reply("error", {{"code", "render_failed"}, {"message", details}}));
            }
            continueRequests(*connection);
        });
    export_ = std::move(job);
    export_->worker->start();
}

} // namespace catchim::vecp

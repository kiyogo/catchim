#include "LocalServer.h"

#include <QGuiApplication>
#include <QUuid>
#include <nlohmann/json.hpp>

namespace catchim::vecp {

LocalServer::LocalServer(editor::EditorEngine& engine, const media::MediaLibrary& library)
    : session_(engine, library) {
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    QObject::connect(&server_, &QLocalServer::newConnection, &server_, [this] { acceptClients(); });
}

bool LocalServer::start() {
    return server_.listen("catchim-vecp-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
}

void LocalServer::acceptClients() {
    while (auto* client = server_.nextPendingConnection()) {
        QObject::connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
        if (client_ && client_->state() != QLocalSocket::UnconnectedState) {
            client->disconnectFromServer();
            continue;
        }
        client_ = client;
        client->setReadBufferSize(DesktopSession::maxRequestBytes);
        QObject::connect(client, &QLocalSocket::readyRead, client, [this, client] { readRequests(*client); });
        readRequests(*client);
    }
}

void LocalServer::readRequests(QLocalSocket& client) {
    constexpr auto limit = static_cast<qint64>(DesktopSession::maxRequestBytes);
    // Process at most one request in each event-loop turn. Native timeline
    // mutations and their UI callbacks run on this thread.
    if (!client.canReadLine() && client.bytesAvailable() < limit) return;
    if (client.bytesToWrite() >= 16 * limit) {
        client.abort();
        return;
    }
    const auto bytes = client.canReadLine() ? client.readLine(limit + 1) : client.read(limit);
    const bool complete = bytes.endsWith('\n');
    const auto size = complete ? bytes.size() - 1 : bytes.size();
    const bool canEdit = QGuiApplication::mouseButtons() == Qt::NoButton && !QGuiApplication::modalWindow();
    const auto response = session_.dispatch(std::string_view(bytes.constData(), size), canEdit).dump();
    client.write(response.data(), response.size());
    client.write("\n", 1);
    if (!complete) {
        client.disconnectFromServer();
    } else if (client.canReadLine() || client.bytesAvailable() >= limit) {
        QMetaObject::invokeMethod(&client, [this, &client] { readRequests(client); }, Qt::QueuedConnection);
    }
}

} // namespace catchim::vecp

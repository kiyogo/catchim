#pragma once

#include "DesktopSession.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <memory>

namespace catchim::vecp {

class LocalServer {
public:
    LocalServer(editor::EditorEngine& engine, const media::MediaLibrary& library);
    ~LocalServer();

    bool start();
    QString address() const { return server_.fullServerName(); }
    QString errorString() const { return server_.errorString(); }

private:
    void acceptClients();
    void readRequests(QLocalSocket& client);
    nlohmann::json saveProjectCopy(const DesktopProjectSave& request);
    void startExport(QLocalSocket& client, DesktopExport request);
    void continueRequests(QLocalSocket& client);

    struct ActiveExport;
    editor::EditorEngine& engine_;
    const media::MediaLibrary& library_;
    std::unique_ptr<ActiveExport> export_;

    DesktopSession session_;
    QPointer<QLocalSocket> client_;
    QLocalServer server_;
};

} // namespace catchim::vecp

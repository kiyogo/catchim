#pragma once

#include "DesktopSession.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>

namespace catchim::vecp {

class LocalServer {
public:
    explicit LocalServer(editor::EditorEngine& engine);

    bool start();
    QString address() const { return server_.fullServerName(); }
    QString errorString() const { return server_.errorString(); }

private:
    void acceptClients();
    void readRequests(QLocalSocket& client);

    DesktopSession session_;
    QPointer<QLocalSocket> client_;
    QLocalServer server_;
};

} // namespace catchim::vecp

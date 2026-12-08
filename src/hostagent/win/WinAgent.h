#pragma once
#include <QHash>
#include <QLocalServer>
#include <QObject>

#include "core/MirrorProto.h"

class QLocalSocket;

// The Windows host agent: protocol v3 on a named pipe for this PC's own apps, the counterpart of
// the Linux HostAgent (docs/PHONE_APP.md §3). Serves list-apps and app-icon from the Start menu's
// Apps folder, and new-display sessions (WinSession). A mirror or compose session, "show me the whole screen", is refused, as on Linux:
// what the agent offers is one app on a screen of the client's shape, never the desk itself.
//
// The pipe admits only the user it runs as: whoever reaches it drives the desk.

namespace remora::hostagent::win {

class WinClipboard;
class WinSession;

class WinAgent : public QObject {
    Q_OBJECT
public:
    explicit WinAgent(QObject *parent = nullptr);
    ~WinAgent() override;

    bool start(const QString &address, QString *error);

private:
    void onNewConnection();
    void onConnectionData(QLocalSocket *sock);
    void dispatch(QLocalSocket *sock, const mirror::ConnectionRequest &req, const QByteArray &rest);
    void startSession(QLocalSocket *sock, const mirror::ConnectionRequest &req,
                      const QByteArray &rest);

    QLocalServer server_;
    QHash<QLocalSocket *, QByteArray> handshakes_;  // connections still in hello/request
    QHash<QLocalSocket *, bool> helloDone_;
    QHash<quint32, WinSession *> sessions_;
    QHash<QString, QList<quintptr>> parked_;  // an app's windows its last session left minimized
    WinClipboard *clipboard_ = nullptr;
    quint32 nextSession_ = 1;
    void *instance_ = nullptr;  // the mutex that makes this the desktop's one agent, once started
};

}  // namespace remora::hostagent::win

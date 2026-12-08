#include "WinAgent.h"

#include <QLocalSocket>

#define NOMINMAX
#include <windows.h>

#include "WinApps.h"
#include "WinClipboard.h"
#include "WinMonitor.h"
#include "WinSession.h"

namespace remora::hostagent::win {

using namespace remora::mirror;

WinAgent::WinAgent(QObject *parent) : QObject(parent), clipboard_(new WinClipboard(this)) {
    connect(clipboard_, &WinClipboard::changed, this, [this](const QString &text) {
        for (WinSession *s : std::as_const(sessions_)) s->sendDeskClipboard(text);
    });
}

WinAgent::~WinAgent() {
    qDeleteAll(sessions_);
    sessions_.clear();
    if (!instance_) return;  // the monitors are another agent's
    QString error;
    detachVirtualMonitors(&error);
    CloseHandle(instance_);
}

bool WinAgent::start(const QString &address, QString *error) {
    // One agent to a desktop: a second would take the first one's monitors away below, and
    // Windows would let it listen on the same pipe.
    HANDLE instance = CreateMutexW(nullptr, FALSE, (L"Local\\" + address.toStdWString()).c_str());
    if (!instance || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (instance) CloseHandle(instance);
        *error = QStringLiteral("another host agent is already serving this desktop");
        return false;
    }
    instance_ = instance;
    // A monitor left attached by an agent that did not end cleanly would swallow the desk's
    // windows and pointer.
    QString why;
    if (const int n = detachVirtualMonitors(&why); n > 0)
        qInfo("host agent: detached %d virtual monitor(s) left attached", n);
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server_.listen(address)) {
        *error = QStringLiteral("could not listen on %1: %2 (is another host agent running?)")
                     .arg(address, server_.errorString());
        return false;
    }
    connect(&server_, &QLocalServer::newConnection, this, &WinAgent::onNewConnection);
    return true;
}

void WinAgent::onNewConnection() {
    while (QLocalSocket *sock = server_.nextPendingConnection()) {
        sock->setParent(this);
        handshakes_.insert(sock, {});
        helloDone_.insert(sock, false);
        connect(sock, &QLocalSocket::readyRead, this, [this, sock] { onConnectionData(sock); });
        connect(sock, &QLocalSocket::disconnected, this, [this, sock] {
            if (handshakes_.remove(sock)) {
                helloDone_.remove(sock);
                sock->deleteLater();
            }
        });
    }
}

void WinAgent::onConnectionData(QLocalSocket *sock) {
    auto it = handshakes_.find(sock);
    if (it == handshakes_.end()) return;  // handed on: no longer ours to read
    it->append(sock->readAll());
    if (!helloDone_.value(sock)) {
        if (it->size() < kAgentHelloSize) return;
        const auto hello = parseClientHello(it->left(kAgentHelloSize));
        // Every hello gets ours, even a mismatched one, so the client can name the side to
        // update; only a matching client goes on.
        sock->write(agentHelloReply());
        if (!hello || hello->version != kAgentProtoVersion) {
            sock->flush();
            sock->disconnectFromServer();
            return;
        }
        it->remove(0, kAgentHelloSize);
        helloDone_[sock] = true;
    }
    int consumed = 0;
    QString error;
    const auto req = parseConnectionRequest(*it, &consumed, &error);
    if (!req) {
        if (!error.isEmpty()) sock->disconnectFromServer();
        return;
    }
    const QByteArray rest = it->mid(consumed);
    handshakes_.erase(it);
    helloDone_.remove(sock);
    disconnect(sock, nullptr, this, nullptr);
    dispatch(sock, *req, rest);
}

void WinAgent::dispatch(QLocalSocket *sock, const ConnectionRequest &req, const QByteArray &rest) {
    auto close = [sock] {
        QObject::connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
        sock->flush();
        sock->disconnectFromServer();
    };
    if (req.role == ConnRole::Video) {
        WinSession *s = sessions_.value(req.sessionId);
        if (!s) {
            sock->write(streamEndRecord(kEndFailed, QStringLiteral("no session %1").arg(req.sessionId)));
            return close();
        }
        s->attachVideo(sock);
        return;
    }
    if (req.role == ConnRole::Audio) {
        WinSession *s = sessions_.value(req.sessionId);
        if (!s) {
            // Carry on without: the client treats this as "no audio", never as a failure.
            sock->write(streamEndRecord(kEndUnavailable, QStringLiteral("no session %1").arg(req.sessionId)));
            return close();
        }
        s->attachAudio(sock);
        return;
    }
    switch (req.kind) {
        case SessionKind::ListApps:
            sock->write(listAppsReply(desktop::listAppsBlob(installedApps())));
            return close();
        case SessionKind::AppIcon: {
            QString error;
            const int size = qBound(
                16, req.options.value(QStringLiteral("size"), QStringLiteral("192")).toInt(), 512);
            const QByteArray png = appIconPng(req.options.value(QStringLiteral("app")), size, &error);
            sock->write(png.isEmpty() ? sessionRefused(error) : listAppsReply(png));
            return close();
        }
        case SessionKind::NewDisplay:
            return startSession(sock, req, rest);
        case SessionKind::Mirror:
        case SessionKind::Compose:
            sock->write(sessionRefused(QStringLiteral(
                "this computer serves its apps one at a time on a screen of their own, never the "
                "whole desk: ask for a new display")));
            return close();
    }
}

void WinAgent::startSession(QLocalSocket *sock, const ConnectionRequest &req,
                            const QByteArray &rest) {
    auto refuse = [sock](const QString &why) {
        qInfo("host agent: refused a session: %s", qUtf8Printable(why));
        QObject::connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
        sock->write(sessionRefused(why));
        sock->flush();
        sock->disconnectFromServer();
    };
    QString error;
    const auto params = WinSessionParams::fromOptions(req.options, &error);
    if (!params) return refuse(error);
    const quint32 id = nextSession_++;
    auto *s = new WinSession(id, *params, clipboard_, this);
    s->adopt(parked_.take(params->startApp));
    if (!s->start(&error)) {
        delete s;
        return refuse(error);
    }
    sessions_.insert(id, s);
    connect(s, &WinSession::ended, this, [this](quint32 sid, const QString &why) {
        qInfo("host agent: session %u ended: %s", sid, qUtf8Printable(why));
        if (WinSession *gone = sessions_.take(sid)) {
            if (!gone->parked().isEmpty()) parked_[gone->app()] += gone->parked();
            gone->deleteLater();
        }
    });
    sock->write(sessionAccepted(id));
    sock->flush();
    s->takeControl(sock, rest);
}

}  // namespace remora::hostagent::win

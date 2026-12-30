#include "MirrorSession.h"

#include "engine/MirrorRegistry.h"

#include <unistd.h>

#include <QCoreApplication>
#include <QDir>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QLockFile>
#include <QPointer>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QtEndian>
#include <memory>

namespace remora::mirror {

MirrorSession::MirrorSession(SessionOptions opts, QObject *parent)
    : QObject(parent), opts_(std::move(opts)) {
    // A return right at the hide deadline must not briefly allocate two CUDA devices.
    decoderJobs_.setMaxThreadCount(1);
    videoDrain_.setSingleShot(true);
    connect(&videoDrain_, &QTimer::timeout, this, &MirrorSession::drainVideoStream);
    firstFrameTimer_.setSingleShot(true);
    connect(&firstFrameTimer_, &QTimer::timeout, this, [this] {
        if (!frameSeen_) fail(QStringLiteral("no video frame within the first-frame timeout"));
    });
    refreshTimeout_.setSingleShot(true);
    connect(&refreshTimeout_, &QTimer::timeout, &refreshSocket_, &QLocalSocket::abort);
    connect(&refreshSocket_, &QLocalSocket::readyRead, this, [this] {
        refreshSocket_.readAll();
    });
}

MirrorSession::~MirrorSession() {
    stop();
    decoderJobs_.waitForDone();
}

// Free, not a member, so the worker thread can run it: it owns a LOCAL QProcess and reads no
// member state, which is the whole reason the adb steps are safe to move off the GUI thread while
// every QObject in the session stays on it.
static bool runAdbBlocking(const QStringList &argv, QString *error, QString *output = nullptr) {
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(argv.first(), argv.mid(1));
    if (!p.waitForFinished(15000) || p.exitCode() != 0) {
        if (error)
            *error = QStringLiteral("%1 failed: %2")
                         .arg(argv.join(QLatin1Char(' ')),
                              QString::fromUtf8(p.readAll()).trimmed());
        return false;
    }
    if (output) *output = QString::fromUtf8(p.readAll());
    return true;
}

// adb's own words for "there is no device behind that serial": the daemon cannot see it, it is
// offline or unauthorized, or a TCP serial it never connected to. Every one of these fails a
// `forward` before the device end is even asked, so none says anything about the image.
static bool adbLostDevice(const QString &err) {
    for (const char *sig : {"not found", "device offline", "unauthorized", "no devices/emulators",
                            "failed to connect", "Connection refused", "cannot connect"})
        if (err.contains(QLatin1String(sig))) return true;
    return false;
}

bool MirrorSession::runAdb(const QStringList &argv, QString *error) {
    return runAdbBlocking(argv, error);
}

void MirrorSession::runAdbAsync(const QStringList &argv, std::function<void(bool, QString)> done) {
    // QPointer, because bring-up outlives nothing: a mirror told to quit mid-push would otherwise
    // resume a chain through a destroyed session. adb itself is left to finish — it is a
    // subprocess with its own lifetime, and killing it mid-push corrupts the pushed jar.
    QPointer<MirrorSession> self(this);
    QThreadPool::globalInstance()->start([self, argv, done = std::move(done)]() mutable {
        QString err;
        const bool ok = runAdbBlocking(argv, &err);
        // Back onto the GUI thread. Posted to qApp rather than to `self` so the delivery does not
        // depend on an object that may be gone by now; the guard inside does that job.
        QMetaObject::invokeMethod(
            qApp,
            [self, ok, err, done = std::move(done)]() mutable {
                if (self) done(ok, err);
            },
            Qt::QueuedConnection);
    });
}

void MirrorSession::runAdbCaptureAsync(const QStringList &argv,
                                       std::function<void(bool, QString)> done) {
    // runAdbAsync with the command's merged output on success (an error message on failure).
    QPointer<MirrorSession> self(this);
    QThreadPool::globalInstance()->start([self, argv, done = std::move(done)]() mutable {
        QString text;
        const bool ok = runAdbBlocking(argv, &text, &text);
        QMetaObject::invokeMethod(
            qApp,
            [self, ok, text, done = std::move(done)]() mutable {
                if (self) done(ok, text);
            },
            Qt::QueuedConnection);
    });
}

void MirrorSession::warmDecoder() { decoder_->warmHardware(opts_.hwDecode); }

// The adb server listens on every registered forward itself, so a leaked forward and a live
// session's forward look identical from the outside — ownership has to be recorded. A QLockFile
// per forwarded port does it with kernel truth: the lock dies with the process (SIGKILL
// included), and QLockFile's own PID check reaps a crashed owner's file (bd remora-6f92).
//
// On Windows Qt's runtime location is the user's profile root itself, so the locks would litter
// C:\Users\<name>; they sit beside the mirror registry's entries instead (engine/MirrorRegistry).
static QString tunnelLockPath(quint16 port) { return mirrorTunnelLockPath(port); }

void detail::submitForward(const QString &serial, quint16 port, std::unique_ptr<QLockFile> &lock,
                           const ForwardSubmit &submit, ForwardDone done) {
    lock = std::make_unique<QLockFile>(tunnelLockPath(port));
    lock->setStaleLockTime(0);  // stale = owner PID gone, never mere age
    // Best-effort: a lock that cannot be taken must not fail the bring-up — the cost is only
    // that a sweep may later treat this session's forward as unowned.
    if (!lock->tryLock(0))
        qWarning("mirror: could not lock %s — a stale-tunnel sweep may not spare this session",
                 qUtf8Printable(tunnelLockPath(port)));

    // A sweep can see the listener even before adb returns. Keep ownership with the caller
    // through removal, or drop it before the caller retries or reports a failed create.
    submit(adbAgentTunnelArgv(QStringLiteral("adb"), serial, port, false),
           [&lock, done = std::move(done)](bool ok, QString err) {
               if (!ok) lock.reset();
               done(ok, std::move(err));
           });
}

// The agent's transport: TCP through the adb tunnel for a device, or a unix socket for an agent on
// this machine (SessionOptions::agentSocket). Everything past the connect is QIODevice; these are
// the few places the two socket classes differ.
static QMetaObject::Connection onSocketConnected(QIODevice *d, QObject *ctx,
                                                 std::function<void()> f) {
    if (auto *t = qobject_cast<QTcpSocket *>(d))
        return QObject::connect(t, &QTcpSocket::connected, ctx, std::move(f));
    return QObject::connect(static_cast<QLocalSocket *>(d), &QLocalSocket::connected, ctx,
                            std::move(f));
}
static QMetaObject::Connection onSocketError(QIODevice *d, QObject *ctx, std::function<void()> f) {
    if (auto *t = qobject_cast<QTcpSocket *>(d))
        return QObject::connect(t, &QTcpSocket::errorOccurred, ctx,
                                [f](QAbstractSocket::SocketError) { f(); });
    return QObject::connect(static_cast<QLocalSocket *>(d), &QLocalSocket::errorOccurred, ctx,
                            [f](QLocalSocket::LocalSocketError) { f(); });
}
static QMetaObject::Connection onSocketDisconnected(QIODevice *d, QObject *ctx,
                                                    std::function<void()> f) {
    if (auto *t = qobject_cast<QTcpSocket *>(d))
        return QObject::connect(t, &QTcpSocket::disconnected, ctx, std::move(f));
    return QObject::connect(static_cast<QLocalSocket *>(d), &QLocalSocket::disconnected, ctx,
                            std::move(f));
}
static bool socketConnected(const QIODevice *d) {
    if (auto *t = qobject_cast<const QTcpSocket *>(d))
        return t->state() == QAbstractSocket::ConnectedState;
    auto *l = qobject_cast<const QLocalSocket *>(d);
    return l && l->state() == QLocalSocket::ConnectedState;
}

void MirrorSession::startAgent() {
    // A local agent needs no tunnel: its socket is already the connection's far end.
    if (!opts_.agentSocket.isEmpty()) return agentHandshake();
    tryAgentPort(kTunnelPortFirst);
}

void MirrorSession::tryAgentPort(quint16 from) {
    quint16 p = from;
    for (; p <= kTunnelPortLast; ++p) {
        // Bind-test the port ourselves: adb forward happily reuses a port another client already
        // holds, and the second session would then reach the first one's tunnel. The test is a
        // bind() on a local socket — microseconds, so it stays on this thread; only the adb call
        // below is worth a worker.
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost, p)) continue;
        probe.close();
        break;
    }
    if (p > kTunnelPortLast) {
        agentUnavailable(QStringLiteral("no usable tunnel port in %1..%2 for the agent")
                             .arg(kTunnelPortFirst)
                             .arg(kTunnelPortLast));
        return;
    }
    const quint16 port = p;
    const auto submit = [this](const QStringList &argv, detail::ForwardDone done) {
        runAdbAsync(argv, std::move(done));
    };
    detail::submitForward(opts_.serial, port, tunnelLock_, submit, [this, port](bool ok, QString err) {
        if (ok) {
            port_ = port;
            tunnelOpen_ = true;
            agentHandshake();
        } else if (adbLostDevice(err)) {
            // Walking every port for an unreachable device would blame the image for an adb error.
            finishStart(false, QStringLiteral("device %1 is not reachable over adb — %2")
                                   .arg(opts_.serial, err));
        } else {
            tryAgentPort(port + 1);  // that port forwards for someone else; next
        }
    });
}

// One tunnel connection taken as far as a completed RMRA hello, without blocking.
//
// This shape occurs three times (control, video, audio) and used to be written three times as
// waitForConnected + a waitForReadyRead loop. Those waits are not cheap despite the "localhost"
// address: each one crosses the adb forward to a device that may be on the LAN, and three of them
// in a row cost a measured 45-75 ms of frozen GUI thread — ~4 frames of the boot animation, at the
// exact moment the splash hands over (bd remora-xrlh).
//
// `done` runs exactly once: with the socket on success, or with nullptr and a reason. The socket
// is a child of this session, so a teardown mid-handshake takes it (and, because `this` is the
// connection context, these handlers) with it.
void MirrorSession::openAgentConnection(const QString &connectError, const QString &helloError,
                                        std::function<void(QIODevice *, QString)> done) {
    QIODevice *sock = opts_.agentSocket.isEmpty() ? static_cast<QIODevice *>(new QTcpSocket(this))
                                                  : new QLocalSocket(this);
    struct Dial {
        QByteArray hello;
        bool settled = false;
        QMetaObject::Connection onConnected, onRead, onError;
        QTimer *deadline = nullptr;
    };
    auto d = std::make_shared<Dial>();
    d->deadline = new QTimer(sock);
    d->deadline->setSingleShot(true);

    // Every exit goes through here, so the hello's own handlers are ALWAYS disconnected before
    // the socket is handed on. Leaving them attached would let this readyRead keep consuming the
    // session reply and the video stream behind the real reader's back.
    auto settle = [this, sock, d, done](bool ok, const QString &err) {
        if (d->settled) return;
        d->settled = true;
        QObject::disconnect(d->onConnected);
        QObject::disconnect(d->onRead);
        QObject::disconnect(d->onError);
        d->deadline->stop();
        d->deadline->deleteLater();
        if (!ok) {
            sock->deleteLater();
            done(nullptr, err);
            return;
        }
        done(sock, QString());
    };

    d->onConnected = onSocketConnected(sock, this, [sock] { sock->write(agentHello()); });
    d->onError = onSocketError(sock, this, [settle, connectError] { settle(false, connectError); });
    d->onRead = connect(sock, &QIODevice::readyRead, this, [sock, d, settle, helloError] {
        d->hello.append(sock->readAll());
        if (d->hello.size() < kAgentHelloSize) return;
        // Nothing can follow the hello: the agent answers, it never speaks first, so there is no
        // trailing byte here to carry into the next reader.
        const auto hello = parseAgentHello(d->hello);
        if (!hello) return settle(false, helloError);
        // An agent, but one that speaks another protocol version: its own refusal, which names
        // the side to update — never the "no agent" wording (bd remora-c79i).
        const QString refusal = agentVersionRefusal(*hello);
        settle(refusal.isEmpty(), refusal);
    });
    connect(d->deadline, &QTimer::timeout, this, [settle, connectError] {
        settle(false, connectError);
    });
    d->deadline->start(5000);
    if (auto *tcp = qobject_cast<QTcpSocket *>(sock))
        tcp->connectToHost(QHostAddress::LocalHost, port_);
    else
        static_cast<QLocalSocket *>(sock)->connectToServer(opts_.agentSocket);
}

void MirrorSession::agentHandshake() {
    // No dummy byte: the agent is already listening or it is not there. A forward whose device
    // end has no listener fails the connect outright, which is the probe's "old image" answer —
    // EXCEPT while the boot grace runs (opts_.agentWaitMs, set by the splash flow): a cold boot
    // composites the screen 10+ s before the agent service starts, and the splash used to take
    // the permanent refusal for that gap and die with it (bd remora-j6yf). A refused CONNECT
    // retries until the grace expires; a bad hello is something answering that is not an agent,
    // which no amount of waiting fixes.
    const QString notListening =
        opts_.agentSocket.isEmpty()
            ? QStringLiteral("nothing is listening on localabstract:%1")
                  .arg(QString::fromLatin1(kAgentSocketName))
            : QStringLiteral("nothing is listening on %1").arg(opts_.agentSocket);
    openAgentConnection(notListening, QStringLiteral("no RMRA hello from the device"),
                        [this, notListening](QIODevice *sock, QString err) {
                            if (!sock) {
                                if (err == notListening && !stopping_ &&
                                    QDateTime::currentMSecsSinceEpoch() < agentGraceUntilMs_) {
                                    if (!agentWaitLogged_) {
                                        agentWaitLogged_ = true;
                                        qInfo("mirror: agent not up yet — retrying through the "
                                              "boot grace (%d s)", opts_.agentWaitMs / 1000);
                                    }
                                    QTimer::singleShot(1000, this,
                                                       [this] { if (!stopping_) agentHandshake(); });
                                    return;
                                }
                                agentUnavailable(err);
                                return;
                            }
                            agentControlReady(sock);
                        });
}

void MirrorSession::agentControlReady(QIODevice *sock) {
    // From here it IS an agent, whatever happens next — which is what stop() needs to know to
    // tear down the right tunnel, and what makes every failure below final rather than a fallback.
    agent_ = true;

    ServerOptions so;
    so.videoCompose = compose_;
    so.audio = opts_.audio;  // its own connection (role 2), opened after the session exists
    so.videoCodec = compose_ ? QString() : opts_.videoCodec;
    so.videoEncoder = compose_ ? QString() : opts_.videoEncoder;
    so.videoBitRate = compose_ ? std::nullopt : opts_.videoBitRate;
    so.maxSize = compose_ ? std::nullopt : opts_.maxSize;
    so.maxFps = opts_.maxFps;
    if (!opts_.newDisplay.isEmpty()) so.newDisplay = opts_.newDisplay;
    so.startApp = opts_.startApp;  // a session opt, not a v1 START_APP control message
    so.extraParams = opts_.serverParams;
    // The KIND is the coarse switch, the params refine it. A new display is its own kind — the
    // agent owns the display's whole lifecycle — and it wins over compose, which then rides
    // along as video_compose=true (a new display whose frames the host encoder consumes).
    SessionKind kind = !opts_.newDisplay.isEmpty() ? SessionKind::NewDisplay
                       : compose_                  ? SessionKind::Compose
                                                   : SessionKind::Mirror;
    sock->write(agentSessionRequest(kind, agentSessionParams(so)));

    // The reply arrives in its own time; accumulate until it parses whole. Anything past it is
    // already the control stream's first device message, so it is handed on rather than dropped.
    struct Reply {
        QByteArray buf;
        QMetaObject::Connection onRead;
        QTimer *deadline = nullptr;
    };
    auto r = std::make_shared<Reply>();
    r->deadline = new QTimer(sock);
    r->deadline->setSingleShot(true);

    auto give = [this, sock, r](bool ok, const QString &err, quint32 id, const QByteArray &rest) {
        QObject::disconnect(r->onRead);
        r->deadline->stop();
        r->deadline->deleteLater();
        if (!ok) {
            sock->deleteLater();
            finishStart(false, err);  // it IS an agent, so this is a failure, not a fallback
            return;
        }
        agentSessionOpen(sock, id, rest);
    };

    r->onRead = connect(sock, &QIODevice::readyRead, this, [sock, r, give] {
        r->buf.append(sock->readAll());
        int consumed = 0;
        const auto sr = parseSessionReply(r->buf, &consumed);
        if (!sr) return;
        if (sr->status != 0) {
            give(false, QStringLiteral("the agent declined the session: %1").arg(sr->reason), 0, {});
            return;
        }
        give(true, QString(), sr->sessionId, r->buf.mid(consumed));
    });
    connect(r->deadline, &QTimer::timeout, this, [give] {
        give(false, QStringLiteral("the agent did not answer the session request"), 0, {});
    });
    r->deadline->start(5000);
}

void MirrorSession::agentSessionOpen(QIODevice *sock, quint32 id, const QByteArray &leftover) {
    sessionId_ = id;
    // The connection IS the control socket from here; anything already read past the reply is
    // the first device message.
    control_ = sock;
    if (auto *tcp = qobject_cast<QTcpSocket *>(control_))
        tcp->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    connect(control_, &QIODevice::readyRead, this, &MirrorSession::onControlData);
    onSocketDisconnected(control_, this, [this] {
        if (!stopping_) emit controlLost();
    });
    if (!leftover.isEmpty()) deviceMsgs_.feed(leftover);
    onControlData();

    // Compose mode takes its pixels from the host encoder's socket, so it opens no video
    // connection at all — the same shape as v1's video=false.
    if (compose_) {
        connectExternalVideoAsync([this](bool ok, QString err) {
            if (!ok) {
                finishStart(false, err);
                return;
            }
            agentAudioThenDone();
        });
        return;
    }
    openAgentConnection(QStringLiteral("could not open the agent video connection"),
                        QStringLiteral("no RMRA hello on the agent video connection"),
                        [this](QIODevice *vid, QString err) {
                            if (!vid) {
                                finishStart(false, err);
                                return;
                            }
                            agentVideoReady(vid);
                        });
}

void MirrorSession::agentVideoReady(QIODevice *vid) {
    vid->write(agentVideoAttach(sessionId_));
    video_ = vid;
    connect(video_, &QIODevice::readyRead, this, &MirrorSession::onVideoData);
    onSocketDisconnected(video_, this, [this] {
        if (stopping_) return;
        // Finish decoding the buffered tail, including any recording packets, first.
        videoEof_ = true;
        onVideoData();
    });
    onVideoData();
    agentAudioThenDone();
}

void MirrorSession::agentAudioThenDone() {
    // Audio rides its own connection, so it is independent of both the video connection and
    // compose mode — a compose session gets audio the same way a mirror does. A failure here is
    // NOT fatal: losing audio should never cost the picture (the v1 path treats it as fatal only
    // because the socket order makes a missing audio socket a desync).
    if (!opts_.audio) {
        agentDone();
        return;
    }
    openAgentConnection(QStringLiteral("could not open the agent audio connection"),
                        QStringLiteral("no RMRA hello on the agent audio connection"),
                        [this](QIODevice *aud, QString err) {
                            if (!aud) {
                                qWarning("mirror: %s — audio off", qUtf8Printable(err));
                                agentDone();
                                return;
                            }
                            aud->write(agentAudioAttach(sessionId_));
                            audio_ = aud;
                            connect(audio_, &QIODevice::readyRead, this,
                                    &MirrorSession::onAudioData);
                            onAudioData();
                            agentDone();
                        });
}

void MirrorSession::agentDone() {
    firstFrameTimer_.start(opts_.firstFrameTimeoutMs);
    finishStart(true);
}

void MirrorSession::agentUnavailable(const QString &why) {
    // No fallback since the v1 purge (bd remora-28ix.5): the device half is the agent the image
    // bakes, so an unreachable agent means the image predates the bake or the device is not up —
    // the operator's news either way, never a path to substitute silently. stop() returns the
    // tunnel port if the probe got that far.
    // Only the device END not answering is evidence about the image. Running out of tunnel ports
    // is a host-side fact — seventeen forwards held by other clients, or a device adb never got
    // to — and prescribing a rebuild for it was the wrong advice every time.
    if (why.startsWith(QLatin1String(kAgentVersionRefusalPrefix))) {
        finishStart(false, why);
        return;
    }
    // A local agent is a program on this machine, not an image: no rebuild would bring it.
    if (!opts_.agentSocket.isEmpty()) {
        finishStart(false, why + QStringLiteral(" — is remora-host-agent serving?"));
        return;
    }
    if (why.startsWith(QLatin1String("no usable tunnel port"))) {
        finishStart(false, QStringLiteral("could not open an adb tunnel to the device (%1) — "
                                          "is it up and connected? (`adb devices`)").arg(why));
        return;
    }
    finishStart(false, QStringLiteral("no in-image agent (%1) — rebuild the image with the "
                                      "mirror_agent feature").arg(why));
}

// The encoder is the listening side and binds its socket before any frame exists, so a mirror
// that starts first has to wait for it. Event-driven for exactly the reason the agent handshake
// is: for a host-encoded profile this runs AT HAND-OFF, and blocking here froze the boot
// animation for as long as the encoder took to appear — up to the full retry budget, ~12 s of
// dead GUI thread in the worst case (bd remora-xrlh).
//
// The budget is at most kExtVideoAttempts connects, 50 ms apart, under an overall deadline.
// Per-attempt timeouts are gone — a unix connect either resolves or fails at once, so what the
// old 250 ms wait actually measured was the gap between retries, which is now the retry timer.
void MirrorSession::connectExternalVideoAsync(std::function<void(bool, QString)> done) {
    static constexpr int kExtVideoAttempts = 40;
    static constexpr int kExtVideoRetryMs = 50;
    static constexpr int kExtVideoDeadlineMs = 12000;

    extVideo_ = new QLocalSocket(this);
    struct Dial {
        int attempts = 0;
        bool settled = false;
        QMetaObject::Connection onConnected, onError;
        QTimer *deadline = nullptr;
    };
    auto d = std::make_shared<Dial>();
    d->deadline = new QTimer(extVideo_);
    d->deadline->setSingleShot(true);
    const QString err = QStringLiteral("could not connect to external video socket %1")
                            .arg(opts_.externalVideoSocket);

    auto settle = [this, d, done](bool ok, const QString &why) {
        if (d->settled) return;
        d->settled = true;
        QObject::disconnect(d->onConnected);
        QObject::disconnect(d->onError);
        d->deadline->stop();
        d->deadline->deleteLater();
        if (!ok) {
            done(false, why);
            return;
        }
        startVideoReader();
        done(true, QString());
    };

    d->onConnected = connect(extVideo_, &QLocalSocket::connected, this,
                             [settle] { settle(true, QString()); });
    d->onError = connect(extVideo_, &QLocalSocket::errorOccurred, this,
                         [this, d, settle, err](QLocalSocket::LocalSocketError) {
                             if (d->settled) return;
                             if (++d->attempts >= kExtVideoAttempts) {
                                 settle(false, err);
                                 return;
                             }
                             extVideo_->abort();  // reusable after abort
                             QTimer::singleShot(kExtVideoRetryMs, this, [this, d] {
                                 if (!d->settled) extVideo_->connectToServer(opts_.externalVideoSocket);
                             });
                         });
    connect(d->deadline, &QTimer::timeout, this, [settle, err] { settle(false, err); });
    d->deadline->start(kExtVideoDeadlineMs);
    extVideo_->connectToServer(opts_.externalVideoSocket);
}

// Teardown removes a session's forward tunnel, so what leaks is every exit that never runs it:
// a killed client, a crash — and the engine kills mirrors with TERM/KILL routinely. Sweeping at
// start is the only shape that cleans up after those (bd remora-28ix.2.4, remora-6f92). Liveness
// is the owner's lock file, not a device-side snapshot. Bring-up runs alongside the sweep, so
// the listing may already include our own claimed forward. A live pre-lock-scheme session loses
// only its LISTENER — established streams survive removal, and mirrors never redial mid-session.
void MirrorSession::sweepStaleTunnels() {
    const QString adb = QStringLiteral("adb");
    runAdbCaptureAsync(adbForwardListArgv(adb), [this, adb](bool ok, QString list) {
        if (!ok) return;
        for (quint16 port : mirrorForwardPorts(list, opts_.serial)) {
            auto probe = std::make_shared<QLockFile>(tunnelLockPath(port));
            probe->setStaleLockTime(0);
            if (!probe->tryLock(0)) continue;  // a live session or another sweep
            qInfo("mirror: removing stale forward tunnel tcp:%u", port);
            // A second sweep could queue a late --remove that hits a reused port. Give the
            // claim to this job alone (copyable for Qt 6.4), not a session callback. Release
            // it as soon as adb returns: a new client may already be trying to claim the port.
            const auto argv = adbAgentTunnelArgv(adb, opts_.serial, port, true);
            QThreadPool::globalInstance()->start([argv, probe = std::move(probe)] {
                runAdbBlocking(argv, nullptr);
                probe->unlock();
            });
        }
    });
}

void MirrorSession::startAsync() {
    compose_ = !opts_.externalVideoSocket.isEmpty();
    // The grace clock starts at bring-up, not per attempt: a boot that never produces an agent
    // must still end in the refusal, on schedule, no matter how many retries fit in between.
    agentGraceUntilMs_ = QDateTime::currentMSecsSinceEpoch() + opts_.agentWaitMs;
    if (opts_.agentSocket.isEmpty()) sweepStaleTunnels();
    startAgent();
}

// Every bring-up path ends here, so started() is emitted exactly once however the chain unwound
// — including the fallback, which walks through two failures before its first real attempt.
void MirrorSession::finishStart(bool ok, const QString &error) {
    if (startDone_) return;
    startDone_ = true;
    emit started(ok, error);
}

void MirrorSession::onVideoData() {
    if (!video_) return;
    // No preamble: v1's 64-byte device-name header went with the v1 path — the agent's hello
    // already identified both ends before this socket carried a byte.
    demux_.feed(video_->readAll());
    if (!videoDrain_.isActive()) drainVideoStream();
}

void MirrorSession::onExtVideoData() {
    if (!extVideo_) return;
    // The encoder socket has no preamble: codec id, session packet, frames.
    demux_.feed(extVideo_->readAll());
    drainVideoStream();
}

// Hand the settled connection to a thread that does nothing but read it (bd remora-10bt). Past
// this point extVideo_ is released to the reader and nulled here: two threads must never both hold
// that socket, and the pointer being gone is what makes that unrepresentable rather than merely
// discouraged.
void MirrorSession::startVideoReader() {
    const qintptr fd = extVideo_->socketDescriptor();
    if (fd == -1) {  // nothing to adopt: keep the old same-thread path rather than lose the stream
        connect(extVideo_, &QLocalSocket::readyRead, this, &MirrorSession::onExtVideoData);
        connect(extVideo_, &QLocalSocket::disconnected, this, [this] {
            if (!stopping_) emit finished();
        });
        onExtVideoData();
        return;
    }
    // DUP, not hand-over: a QLocalSocket owns its descriptor and closes it on teardown, so passing
    // the original meant the reader adopted an fd this thread was about to close — measured as
    // "QSocketNotifier: Invalid socket 27" and a mirror that never connected. Each side now owns
    // its own descriptor for the same connection, and each may close its own whenever it likes.
    const qintptr dupFd = ::dup(int(fd));
    if (dupFd == -1) return fail(QStringLiteral("could not duplicate the video socket descriptor"));
    extVideo_->close();
    extVideo_->deleteLater();
    extVideo_ = nullptr;

    readerThread_ = new QThread(this);
    readerThread_->setObjectName(QStringLiteral("mirror-video-reader"));
    reader_ = new VideoReader(dupFd);
    reader_->moveToThread(readerThread_);
    connect(readerThread_, &QThread::started, reader_, &VideoReader::start);
    connect(readerThread_, &QThread::finished, reader_, &QObject::deleteLater);
    // Queued by construction (different threads), which is what preserves ordering between these
    // and keeps every one of them running on the session's thread, exactly as before.
    connect(reader_, &VideoReader::codecReady, this, &MirrorSession::onReaderCodec);
    connect(reader_, &VideoReader::formatReady, this, &MirrorSession::onReaderFormat);
    connect(reader_, &VideoReader::packetReady, this, &MirrorSession::onReaderPacket);
    connect(reader_, &VideoReader::streamFailed, this, &MirrorSession::fail);
    connect(reader_, &VideoReader::socketClosed, this, [this] {
        if (!stopping_) emit finished();
    });
    readerThread_->start();
}

void MirrorSession::onReaderCodec(quint8 codec) {
    if (stopping_) return;
    QString err;
    if (!startVideo(codec, &err)) fail(err);
}

bool MirrorSession::startVideo(quint8 codec, QString *error) {
    videoCodec_ = codec;
    if (!decoder_->init(codec, opts_.hwDecode, error)) return false;
    if (opts_.recordPath.isEmpty()) return true;
    if (!recorder_.open(opts_.recordPath, codec, opts_.audio && !audioStream_.dead, error))
        return false;
    recording_ = true;
    audioStream_.finishEarlyAudio(&recorder_);
    return true;
}

void MirrorSession::onReaderFormat(const FrameFormat &format) {
    canPauseEncoder_ = format.canPauseEncoder;
    videoSize_ = QSize(int(format.width), int(format.height));
    if (recording_) recorder_.setSize(videoSize_);
    emit videoSizeChanged(videoSize_);
}

void MirrorSession::onReaderPacket(const MediaPacket &packet) {
    // Tell the reader this one is off its books BEFORE the decode, not after: the count is how it
    // measures whether we are keeping up, and charging it for time we are already spending would
    // make it drop frames because we are busy decoding the very packet it is waiting on.
    if (reader_) reader_->packetConsumed();
    decodePacket(packet);
}

bool MirrorSession::suspendVideo() {
    // Only the host encoder can be asked for a fresh keyframe on a still screen. A
    // device encoder might never send another frame until something changes.
    if (stopping_ || !compose_ || !frameSeen_ || !decoder_ || !decoder_->usingCuda() ||
        (videoCodec_ != kCodecH264 && videoCodec_ != kCodecH265)) return false;
    merger_.suspend();
    if (reader_ && canPauseEncoder_ && !recording_) {
        encoderPauseRequested_ = true;
        QMetaObject::invokeMethod(reader_, [r = reader_] { r->setVideoPaused(true); },
                                  Qt::QueuedConnection);
    }
    return true;
}

void MirrorSession::releaseSuspendedDevice() {
    if (!merger_.suspended() || !decoder_) return;
    // CUDA teardown and setup can each outlast the audio buffer. The window has
    // detached its textures, so the old decoder can now die off the GUI thread.
    decoderJobs_.start([old = std::move(decoder_)]() mutable {
        old.reset();
        qInfo("mirror: hidden, released CUDA decoder and device");
    });
}

void MirrorSession::setVideoExposed(bool exposed) {
    videoExposed_ = exposed;
    if (!exposed || stopping_ || !merger_.suspended() || warmingDecoder_) return;
    warmingDecoder_ = true;
    // The session owns the pool and joins it before destruction. Only the queued
    // callback accesses session state, and Qt drops it if the receiver is gone.
    decoderJobs_.start([this, mode = opts_.hwDecode] {
        auto decoder = std::make_shared<Decoder>();
        decoder->warmHardware(mode);
        QMetaObject::invokeMethod(this, [this, decoder = std::move(decoder)]() mutable {
            if (!stopping_) finishResume(std::move(decoder));
        }, Qt::QueuedConnection);
    });
}

void MirrorSession::finishResume(std::shared_ptr<Decoder> decoder) {
    // Keep the merger suspended until the decoder is ready. Otherwise a still
    // display's only keyframe could arrive while the device is being recreated.
    decoder_ = std::move(decoder);
    warmingDecoder_ = false;
    if (!videoExposed_) {
        // The user switched away again before warm-up finished. Stay paused.
        releaseSuspendedDevice();
        return;
    }
    decoder_->setKeepHwFrames(keepHwFrames_);
    decoder_->setKeepVaapiFrames(keepVaapiFrames_);
    merger_.resume();
    if (encoderPauseRequested_) {
        encoderPauseRequested_ = false;
        // Resume also requests a keyframe, even when another viewer kept encoding.
        QMetaObject::invokeMethod(reader_, [r = reader_] { r->setVideoPaused(false); },
                                  Qt::QueuedConnection);
        return;
    }
    // Legacy encoders and recordings: attaching a viewer requests a shared IDR, even
    // when only the 300 ms keepalive is running. Drain this temporary connection until
    // the original stream gets the keyframe. A failed attach leaves natural IDRs usable.
    refreshTimeout_.start(2000);
    refreshSocket_.connectToServer(opts_.externalVideoSocket, QIODevice::ReadOnly);
}

// The one place both transports converge (bd remora-e5x.12). Host encode arrives here from the
// reader thread's queued packets, device encode straight off the tunnel's demuxer — identical
// handling either way, which is what makes the two paths comparable at all.
//
// REMORA_MIRROR_STATS instruments exactly what the fps counter cannot see. That one counts frames
// PRESENTED, so it measures the window; this counts bytes and decode time as they arrive, so it
// measures the STREAM. Both are needed: a comparison that reports only presented fps cannot tell a
// slow encoder from a busy compositor, and the duty-cycle trap on this bead's own history came from
// having just the one number.
void MirrorSession::decodePacket(MediaPacket pkt) {
    static const bool statsOn = !qEnvironmentVariableIsEmpty("REMORA_MIRROR_STATS");
    if (statsOn) {
        if (!statsWindowMs_) statsWindowMs_ = QDateTime::currentMSecsSinceEpoch();
        statsBytes_ += pkt.payload.size();
        ++statsPackets_;
    }
    if (recording_) {
        // The recorder sees the RAW packet stream (config → extradata), before the decoder's
        // merger folds parameter sets into frame data.
        QString rerr;
        if (!recorder_.push(pkt, &rerr)) {
            qWarning("mirror: %s — recording stopped", qUtf8Printable(rerr));
            recorder_.finalize();
            recording_ = false;
        }
    }
    const bool reopening = merger_.waitingForKeyFrame();
    auto ready = videoCodec_ == kCodecAv1 ? std::optional<MediaPacket>(std::move(pkt))
                                         : merger_.merge(std::move(pkt));
    if (!ready) return;
    QString err;
    if (reopening) {
        refreshTimeout_.stop();
        refreshSocket_.abort();
        if (!decoder_->init(videoCodec_, opts_.hwDecode, &err)) return fail(err);
    }
    QElapsedTimer decodeTimer;
    if (statsOn) decodeTimer.start();
    const auto frames = decoder_->decode(ready->payload, &err);
    if (statsOn) {
        const qint64 us = decodeTimer.nsecsElapsed() / 1000;
        statsDecodeUs_ += us;
        if (us > statsDecodeMaxUs_) statsDecodeMaxUs_ = us;
        ++statsDecodes_;
    }
    if (!err.isEmpty()) qWarning("mirror: %s", qUtf8Printable(err));
    for (const VideoFrame &f : frames) {
        if (!frameSeen_) {
            frameSeen_ = true;
            firstFrameTimer_.stop();
        }
        emit frameReady(f);
    }
    if (!statsOn) return;
    // Per second, on the same cadence as the fps line so the two can be read side by side.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 span = now - statsWindowMs_;
    if (span < 1000) return;
    qInfo("mirror: stream %.1f Mbit/s, %.0f pkt/s, decode %.1f ms avg / %.1f ms max",
          double(statsBytes_) * 8.0 / double(span) / 1000.0,
          double(statsPackets_) * 1000.0 / double(span),
          statsDecodes_ ? double(statsDecodeUs_) / double(statsDecodes_) / 1000.0 : 0.0,
          double(statsDecodeMaxUs_) / 1000.0);
    statsWindowMs_ = now;
    statsBytes_ = statsPackets_ = statsDecodeUs_ = statsDecodes_ = statsDecodeMaxUs_ = 0;
}

void MirrorSession::drainVideoStream() {
    if (stopping_) return;
    // The agent's video, audio, and controls share this event loop. Let sockets and
    // timers run before processing the next slice of a queued video burst.
    constexpr qint64 kVideoSliceNs = 4'000'000;
    QElapsedTimer slice;
    if (video_) slice.start();
    for (;;) {
        // The external encoder can still be writing as this fallback drains its socket.
        if (extVideo_ && extVideo_->bytesAvailable() > 0) demux_.feed(extVideo_->readAll());
        const auto e = demux_.next();
        if (e == StreamDemuxer::Event::NeedMoreData) {
            if (videoEof_) {
                videoEof_ = false;
                emit finished();
            }
            return;
        }
        switch (e) {
            case StreamDemuxer::Event::Started: {
                QString err;
                if (!startVideo(demux_.codec(), &err)) return fail(err);
                break;
            }
            case StreamDemuxer::Event::Format: {
                const auto s = demux_.format();
                videoSize_ = QSize(int(s.width), int(s.height));
                if (recording_) recorder_.setSize(videoSize_);
                emit videoSizeChanged(videoSize_);
                break;
            }
            case StreamDemuxer::Event::Packet:
                decodePacket(demux_.takePacket());
                if (stopping_) return;
                // Keep compressed packets in order across slices.
                if (video_ && slice.nsecsElapsed() >= kVideoSliceNs) {
                    videoDrain_.start(1);
                    return;
                }
                break;
            case StreamDemuxer::Event::Unavailable:
            case StreamDemuxer::Event::Failed:
                return fail(videoEndMessage(demux_.detail()));
            case StreamDemuxer::Event::Error:
                return fail(QStringLiteral("video stream framing error: %1").arg(demux_.errorString()));
            case StreamDemuxer::Event::NeedMoreData: break;  // unreachable
        }
    }
}

void MirrorSession::onAudioData() {
    if (stopping_ || !audio_ || audioStream_.dead) return;
    audioStream_.demux.feed(audio_->readAll());
    drainAudioStream();
}

void MirrorSession::drainAudioStream() {
    audioStream_.drain(!opts_.recordPath.isEmpty(), recording_ ? &recorder_ : nullptr,
                       [this](quint8 codec, QString *err) { return audioPlayer_.init(codec, err); },
                       [this](const MediaPacket &pkt) { audioPlayer_.submit(pkt); });
}

void detail::EarlyAudio::keep(const MediaPacket &pkt) {
    const auto warn = [this] {
        if (!warned) qWarning("mirror: early audio buffer full — dropping audio from recording");
        warned = true;
    };
    if (pkt.payload.size() > kMaxBytes) {
        warn();
        return;
    }
    if (pkt.config) {
        if (config) bytes -= config->payload.size();
        config = pkt;
    } else {
        packets.append(pkt);
    }
    bytes += pkt.payload.size();
    while (packets.size() > kMaxPackets || bytes > kMaxBytes) {
        bytes -= packets.front().payload.size();
        packets.removeFirst();
        warn();
    }
}

static void recordAudio(Recorder &recorder, const MediaPacket &pkt) {
    QString error;
    if (!recorder.pushAudio(pkt, &error))
        qWarning("mirror: %s — audio write skipped", qUtf8Printable(error));
}

void detail::AudioStream::finishEarlyAudio(Recorder *recorder) {
    if (early && recorder) {
        if (codecSeen) recorder->setAudioCodec(demux.codec());
        if (early->config) recordAudio(*recorder, *early->config);
        for (const MediaPacket &pkt : early->packets) recordAudio(*recorder, pkt);
    }
    early.reset();
}

void detail::AudioStream::drain(bool recordRequested, Recorder *recorder,
                                const std::function<bool(quint8, QString *)> &startPlayer,
                                const std::function<void(const MediaPacket &)> &submit) {
    while (!dead) {
        switch (demux.next()) {
            case StreamDemuxer::Event::NeedMoreData: return;
            case StreamDemuxer::Event::Started: {
                codecSeen = true;
                if (recorder) recorder->setAudioCodec(demux.codec());
                QString err;
                playerStarted = startPlayer(demux.codec(), &err);
                if (playerStarted) {
                    qInfo("mirror: audio on (codec 0x%02x, 48 kHz stereo)", demux.codec());
                } else if (recordRequested) {
                    qWarning("mirror: audio playback disabled: %s", qUtf8Printable(err));
                } else {
                    qWarning("mirror: audio disabled: %s", qUtf8Printable(err));
                    dead = true;
                }
                break;
            }
            case StreamDemuxer::Event::Packet: {
                const MediaPacket pkt = demux.takePacket();
                // Record raw packets before playback can drop audio to catch up.
                if (recorder) recordAudio(*recorder, pkt);
                else if (recordRequested && early) early->keep(pkt);
                if (playerStarted) submit(pkt);
                break;
            }
            case StreamDemuxer::Event::Unavailable:
            case StreamDemuxer::Event::Failed:
                qWarning("mirror: the agent ended the audio stream (%s) — audio off",
                         qUtf8Printable(demux.detail().isEmpty()
                                            ? QStringLiteral("no reason given")
                                            : demux.detail()));
                dead = true;
                break;
            case StreamDemuxer::Event::Error:
                qWarning("mirror: audio framing error: %s — audio off",
                         qUtf8Printable(demux.errorString()));
                dead = true;
                break;
            case StreamDemuxer::Event::Format:
                break;  // audio carries no FORMAT
        }
    }
    if (recorder) recorder->audioUnavailable();
}

void MirrorSession::onControlData() {
    if (!control_) return;
    deviceMsgs_.feed(control_->readAll());
    while (auto m = deviceMsgs_.next()) {
        if (m->type == DeviceRecord::Clipboard) emit deviceClipboard(m->clipboardText);
        // ClipboardAck: nothing to do yet — the client sends no sequenced sets.
    }
    if (deviceMsgs_.error()) {
        // A framing violation leaves no way to find the next record. Stop reading; the video
        // stream is unaffected.
        disconnect(control_, &QIODevice::readyRead, this, &MirrorSession::onControlData);
        qWarning("mirror: device message framing error — control channel reads stopped");
    }
}

void MirrorSession::sendControl(const QByteArray &msg) {
    if (control_ && socketConnected(control_)) control_->write(msg);
}

void MirrorSession::fail(const QString &why) {
    if (stopping_) return;
    qWarning("mirror: %s", qUtf8Printable(why));
    emit failed(why);
}

void MirrorSession::stop() {
    if (stopping_) return;
    stopping_ = true;
    refreshTimeout_.stop();
    refreshSocket_.abort();
    videoDrain_.stop();
    audioStream_.finishEarlyAudio(nullptr);
    recorder_.finalize();  // the container's moov lands here — every exit path runs stop()
    recording_ = false;
    if (audioPlayer_.playedBytes() || audioPlayer_.droppedBytes())
        qInfo("mirror: audio played %lld bytes, dropped %lld",
              audioPlayer_.playedBytes(), audioPlayer_.droppedBytes());
    audioPlayer_.stop();
    if (video_) video_->close();
    if (audio_) audio_->close();
    if (extVideo_) extVideo_->close();
    // Stop the reader IN its own thread and wait for it: the socket and demuxer live there, and
    // tearing the session down underneath a thread still demuxing into queued signals is the one
    // way this refactor could turn a clean exit into a crash.
    if (readerThread_) {
        if (reader_) QMetaObject::invokeMethod(reader_, "stop", Qt::BlockingQueuedConnection);
        readerThread_->quit();
        readerThread_->wait(2000);
        reader_ = nullptr;  // deleted by the thread's finished() -> deleteLater
    }
    if (control_) control_->close();
    if (tunnelOpen_) {
        // Closing the control socket is what ends an agent session — the agent reaps on
        // disconnect, so there is no server process to stop and no stale session to leave behind.
        runAdb(adbAgentTunnelArgv(QStringLiteral("adb"), opts_.serial, port_, true), nullptr);
    }
    tunnelOpen_ = false;
    tunnelLock_.reset();  // after the removal: the port stays owned until it stops existing
}

// The list-apps exchange on a connected agent socket — through the adb tunnel or a local one:
// hello, request, the ok reply, then one u32-prefixed listing.
static bool listAppsExchange(QIODevice &sock, QByteArray *out,
                             const detail::ListAppsFailure &failed) {
    sock.write(agentHello());
    QByteArray hello;
    while (hello.size() < kAgentHelloSize && sock.waitForReadyRead(3000))
        hello.append(sock.readAll());
    const auto agent = parseAgentHello(hello);
    if (!agent) return failed(QStringLiteral("no RMRA hello from the device"), true);
    if (const QString refusal = agentVersionRefusal(*agent); !refusal.isEmpty())
        return failed(refusal, false);

    sock.write(agentSessionRequest(SessionKind::ListApps, {}));
    QByteArray buf;
    std::optional<SessionReply> sr;
    int consumed = 0;
    for (;;) {
        sr = parseSessionReply(buf, &consumed);
        if (sr) break;
        if (!sock.waitForReadyRead(5000))
            return failed(QStringLiteral("the agent did not answer the list-apps request"), false);
        buf.append(sock.readAll());
    }
    if (sr->status != 0)
        return failed(QStringLiteral("the agent declined list-apps: %1").arg(sr->reason), false);

    // u32 length, then the listing. The blob is bounded only by the app count, but a framing
    // error must not become an unbounded read — 8 MiB is orders of magnitude past any device.
    buf = buf.mid(consumed);
    while (buf.size() < 4 && sock.waitForReadyRead(5000)) buf.append(sock.readAll());
    if (buf.size() < 4)
        return failed(QStringLiteral("the agent sent no app listing"), false);
    const quint32 len = qFromBigEndian<quint32>(
        reinterpret_cast<const uchar *>(buf.constData()));
    if (len > (8u << 20))
        return failed(QStringLiteral("implausible app-listing length %1").arg(len), false);
    while (quint32(buf.size()) < 4 + len && sock.waitForReadyRead(5000))
        buf.append(sock.readAll());
    if (quint32(buf.size()) < 4 + len)
        return failed(QStringLiteral("the app listing was cut short"), false);
    *out = buf.mid(4, int(len));
    return true;
}

bool agentListApps(const QString &serial, QByteArray *out, QString *error, bool *absent) {
    // list-apps over the agent: kind=4, the ok reply, then one u32-prefixed UTF-8 blob
    // (docs/MIRROR_AGENT.md). A free function rather than a MirrorSession mode on purpose —
    // there is no session here: no window, no stream, nothing to supervise, and the bring-up
    // dance is small enough that entangling it with startAgent's lifetime buys nothing.
    const auto canBind = [](quint16 port) {
        QTcpServer probe;  // bind-test first: adb forward happily stacks onto a taken port
        if (!probe.listen(QHostAddress::LocalHost, port)) return false;
        probe.close();
        return true;
    };
    const auto adbRun = [](const QStringList &argv, QString &adbErr) {
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(argv.first(), argv.mid(1));
        const bool ok = p.waitForFinished(15000) && p.exitCode() == 0;
        adbErr = ok ? QString() : QString::fromUtf8(p.readAll()).trimmed();
        return ok;
    };
    const auto exchange = [out](quint16 port, const detail::ListAppsFailure &fail) {
        QTcpSocket sock;
        sock.connectToHost(QHostAddress::LocalHost, port);
        if (!sock.waitForConnected(2000))
            return fail(QStringLiteral("nothing is listening on localabstract:%1")
                            .arg(QString::fromLatin1(kAgentSocketName)), true);
        return listAppsExchange(sock, out, fail);
    };
    return detail::listAppsWithForward(serial, error, absent, canBind, adbRun, exchange);
}

bool detail::listAppsWithForward(
    const QString &serial, QString *error, bool *absent,
    const std::function<bool(quint16)> &canBind,
    const std::function<bool(const QStringList &, QString &)> &adbRun,
    const std::function<bool(quint16, const ListAppsFailure &)> &exchange) {
    if (absent) *absent = false;
    const auto fail = [&](const QString &why, bool notAnAgent) {
        if (absent) *absent = notAnAgent;
        if (error) *error = why;
        return false;
    };

    for (quint16 port = kTunnelPortFirst; port <= kTunnelPortLast; ++port) {
        if (!canBind(port)) continue;
        QString adbErr;
        const auto submit = [&](const QStringList &argv, ForwardDone done) {
            const bool ok = adbRun(argv, adbErr);
            done(ok, adbErr);
        };
        std::unique_ptr<QLockFile> lock;
        bool created = false;
        submitForward(serial, port, lock, submit, [&](bool ok, QString) { created = ok; });
        if (!created) {
            if (adbLostDevice(adbErr))
                return fail(QStringLiteral("device %1 is not reachable over adb — %2")
                                .arg(serial, adbErr), false);
            continue;
        }

        const bool ok = exchange(port, fail);
        adbRun(adbAgentTunnelArgv(QStringLiteral("adb"), serial, port, true), adbErr);
        return ok;  // lock outlives the removal on every exchange outcome
    }
    // Exhausting host ports says nothing about whether the device has an agent.
    return fail(QStringLiteral("no usable tunnel port in %1..%2 for the agent")
                    .arg(kTunnelPortFirst).arg(kTunnelPortLast), false);
}

bool localAgentListApps(const QString &socketPath, QByteArray *out, QString *error) {
    QLocalSocket sock;
    sock.connectToServer(socketPath);
    if (!sock.waitForConnected(2000)) {
        if (error) *error = QStringLiteral("nothing is listening on %1 — is remora-host-agent "
                                           "serving?").arg(socketPath);
        return false;
    }
    return listAppsExchange(sock, out, [error](const QString &why, bool) {
        if (error) *error = why;
        return false;
    });
}

}  // namespace remora::mirror

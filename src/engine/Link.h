#pragma once
#include <QHash>
#include <QObject>
#include <QSslConfiguration>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>
#include <optional>

#include "core/LinkProto.h"

class QHostAddress;
class QIODevice;
class QLocalSocket;
class QLockFile;
class QSslServer;
class QSslSocket;

namespace remora {
class Spawner;
}

// The link service (docs/PHONE_APP.md §2, docs/LINK_PROTOCOL.md): a paired phone's one
// way into this computer. It listens for TLS on every interface, pins both certificates by
// fingerprint, answers pair / sources / connect, and splices a connected connection to the source
// it asked for — the host agent's unix socket, or a Remora instance's in-image agent through an
// adb forward — so protocol v3 runs end to end. The one thing it reads is an Android session
// request, to pin the encoder the profile can run (amendSessionRequest).

namespace remora::link {

// $XDG_DATA_HOME/remora/link: the host's key and certificate, the paired devices, and a pending
// pairing. The directory is the owner's alone (0700); the key is 0600.
QString linkDir();

// The host's identity, made on first use: an ECDSA P-256 key and a self-signed certificate.
// Nothing about it is secret but the key, and nothing about trust rests on a CA — each side pins
// the other's fingerprint.
bool ensureHostIdentity(QString *error);
QString hostFingerprint(QString *error);

// A P-256 key (PKCS#8) and a self-signed certificate for `commonName`, valid for `days`, as PEM.
// Made in process with libcrypto: Qt cannot generate a key, and Windows has no openssl command.
struct Identity {
    QByteArray keyPem;
    QByteArray certPem;
};
std::optional<Identity> makeIdentity(const QString &commonName, int days, QString *error);

// A one-time pairing token, valid for ten minutes and stored only as its hash, and the URI a phone
// scans to use it: every address this computer can be reached on, the port, the fingerprint and
// the token. A second pairing replaces a pending one. `addresses` replaces the ones found (the
// suites run with no network but loopback, so they name 127.0.0.1 themselves).
std::optional<QString> beginPairing(quint16 port, QString *error,
                                    const QStringList &addresses = {});

QList<Device> pairedDevices();
bool forgetDevice(const QString &name);

// The lock can outlive adb's listener after a restart. Check the destination before reusing
// or removing a cached forward.
bool cachedForwardMatches(Spawner &sp, const QString &target, quint16 port);

// What the server needs from the rest of Remora, injected so it stays testable without a
// remorarc or a device: the sources a paired phone may open right now, and a profile's adb target
// with the device answering (empty with *error otherwise).
struct SourceProvider {
    std::function<QList<Source>()> list;
    std::function<QString(const QString &profile, QString *error)> adbTarget;
    QString hostAgentSocket;
    // Starts this computer's agent (Windows: the one beside this program), so one that exited, by
    // a crash or an upgrade, is back for the phone's next request; unset where something else
    // keeps it running.
    std::function<void()> startHostAgent;
    // The codec and encoder a session on `profile` must use when its client asked for `codec`
    // and named no encoder (amendSessionRequest); unset or nullopt leaves the request as it came.
    std::function<std::optional<SessionVideo>(const QString &profile, const QString &codec)>
        sessionVideo;
};

class LinkServer : public QObject {
    Q_OBJECT
public:
    explicit LinkServer(SourceProvider sources, QObject *parent = nullptr);
    ~LinkServer() override;

    // Port 0 picks a free one; port() says which.
    bool listen(quint16 port, QString *error);
    quint16 port() const;

private:
    void onEncrypted(QSslSocket *sock);
    void onRequestData(QSslSocket *sock);
    void handle(QSslSocket *sock, const Request &req, const QByteArray &rest);
    void connectSource(QSslSocket *sock, const QString &sourceId, const QByteArray &rest);
    std::optional<quint16> forwardFor(const QString &target, bool *cached, QString *error);
    void refuse(QSslSocket *sock, const QString &why);

    SourceProvider sources_;
    QSslServer *server_ = nullptr;
    QSslConfiguration tls_;
    QHash<QSslSocket *, QByteArray> pending_;  // connections still sending their request
    // One adb forward per instance target, with the mirror's tunnel lock so its sweep of
    // leaked forwards leaves these alone.
    struct Forward {
        quint16 port = 0;
        std::shared_ptr<QLockFile> lock;
    };
    QHash<QString, Forward> forwards_;
};

// Bytes both ways between two connected devices until either closes, with backpressure: a side
// that is not draining stops the other being read, rather than growing a buffer without bound.
// `aToB`, when given, sees what a sends first: it takes what it can decide on from the front of
// `held` (whole records) and returns the bytes b gets for it.
void splice(QIODevice *a, QIODevice *b, QObject *owner,
            std::function<QByteArray(QByteArray &held)> aToB = {});

// splice() for an Android source, once the phone's first bytes have reached its agent: the hello
// as soon as it is in, since the phone waits for the agent's reply to it, and the role and session
// request once amendSessionRequest can say what they become. `held` is what came with the connect.
// The agent's side passes at once throughout. Bytes that are not a v3 hello, or a request past any
// sane size, pass as they came.
void spliceAmendingRequest(QIODevice *phone, QIODevice *agent, QObject *owner, QByteArray held,
                           VideoChooser choose);

// A pairing link's host part for one of this computer's addresses, or empty for one a phone has
// no route to: loopback, link-local, and IPv6 site-local (fec0::/10, deprecated, and on Windows
// reported with the loopback interface's name as its zone).
QString pairingAddress(const QHostAddress &address, quint16 port);

// Connects `sock` to this computer's agent at `address`, first starting it with `start` when it is
// not answering and there is one (SourceProvider::startHostAgent). False when it does not answer.
bool connectHostAgent(QLocalSocket *sock, const QString &address, const std::function<void()> &start);

}  // namespace remora::link

#include "Link.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QLockFile>
#include <QNetworkInterface>
#include <QProcess>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSslKey>
#include <QSslServer>
#include <QSslSocket>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QtEndian>
#include <utility>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include "core/MirrorProto.h"
#include "engine/Engine.h"
#include "engine/MirrorRegistry.h"

namespace remora::link {

namespace {

constexpr qint64 kPairingLifetimeMs = 10 * 60 * 1000;
constexpr int kRequestTimeoutMs = 10'000;
// The splice's bounds: neither side reads past kSpliceHigh from the OS nor is written past it.
// Small, because what crosses the link is mostly live video, where every buffered byte is delay:
// half a megabyte is half a second of an 8 Mbit/s stream. The agent behind the splice skips
// ahead when its client falls behind, and it only sees that once these buffers are full.
constexpr qint64 kSpliceHigh = 512 << 10, kSpliceLow = 128 << 10, kSpliceChunk = 64 << 10;
constexpr int kPhoneSendBuffer = 256 << 10;

QString keyPath() { return linkDir() + QStringLiteral("/host.key"); }
QString certPath() { return linkDir() + QStringLiteral("/host.crt"); }
QString devicesPath() { return linkDir() + QStringLiteral("/devices.json"); }
QString pairingPath() { return linkDir() + QStringLiteral("/pairing.json"); }

QByteArray readFile(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

bool writeFile(const QString &path, const QByteArray &data, bool privateFile) {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    if (privateFile) f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(data);
    return f.commit();
}

QString sha256Hex(const QByteArray &data) {
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

// Every address a phone on the same network or the same VPN could reach this computer by. Not
// the container plumbing: docker bridges, veth pairs, libvirt and Remora's own macvlan shim
// carry nothing a phone can route to.
QStringList reachableAddresses(quint16 port) {
    static const QStringList skip{QStringLiteral("docker"), QStringLiteral("br-"),
                                  QStringLiteral("veth"),   QStringLiteral("virbr"),
                                  QStringLiteral("remora-shim")};
    QStringList out;
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        const auto flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning) ||
            (flags & QNetworkInterface::IsLoopBack))
            continue;
        if (std::any_of(skip.begin(), skip.end(),
                        [&](const QString &p) { return iface.name().startsWith(p); }))
            continue;
        for (const QNetworkAddressEntry &e : iface.addressEntries())
            if (const QString h = pairingAddress(e.ip(), port); !h.isEmpty()) out << h;
    }
    return out;
}

}  // namespace

QString pairingAddress(const QHostAddress &address, quint16 port) {
    if (address.isLinkLocal() || address.isLoopback() || address.isSiteLocal()) return {};
    if (address.protocol() == QAbstractSocket::IPv4Protocol)
        return QStringLiteral("%1:%2").arg(address.toString()).arg(port);
    if (address.protocol() != QAbstractSocket::IPv6Protocol) return {};
    // A zone means something only for link-local, which is out; any other is noise in a link.
    QHostAddress bare = address;
    bare.setScopeId({});
    return QStringLiteral("[%1]:%2").arg(bare.toString()).arg(port);
}

bool connectHostAgent(QLocalSocket *sock, const QString &address, const std::function<void()> &start) {
    sock->connectToServer(address);
    if (sock->waitForConnected(2000)) return true;
    if (!start) return false;
    start();
    // A missing pipe fails at once rather than waiting, so this asks again until the new agent
    // is listening.
    for (int i = 0; i < 20; ++i) {
        QThread::msleep(250);
        sock->abort();
        sock->connectToServer(address);
        if (sock->waitForConnected(250)) return true;
    }
    return false;
}

namespace {

void closeDevice(QIODevice *d) {
    if (auto *s = qobject_cast<QAbstractSocket *>(d)) s->disconnectFromHost();
    else if (auto *l = qobject_cast<QLocalSocket *>(d)) l->disconnectFromServer();
    else d->close();
}

void limitReadBuffer(QIODevice *d, qint64 size) {
    if (auto *s = qobject_cast<QAbstractSocket *>(d)) s->setReadBufferSize(size);
    else if (auto *l = qobject_cast<QLocalSocket *>(d)) l->setReadBufferSize(size);
}

template <typename F>
void onDisconnected(QIODevice *d, QObject *owner, F f) {
    if (auto *s = qobject_cast<QAbstractSocket *>(d))
        QObject::connect(s, &QAbstractSocket::disconnected, owner, f);
    else if (auto *l = qobject_cast<QLocalSocket *>(d))
        QObject::connect(l, &QLocalSocket::disconnected, owner, f);
}

}  // namespace

QString linkDir() {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
                        QStringLiteral("/remora/link");
    QDir().mkpath(dir);
    QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                   QFileDevice::ExeOwner);
    return dir;
}

namespace {

// What libcrypto queued for its last failure, so the message says why and not only that.
QString cryptoError(const char *step) {
    char why[256] = "no reason given";
    if (const unsigned long e = ERR_get_error()) ERR_error_string_n(e, why, sizeof why);
    ERR_clear_error();
    return QStringLiteral("could not make the link's identity (%1): %2")
        .arg(QLatin1String(step), QLatin1String(why));
}

QByteArray toPem(const std::function<int(BIO *)> &write) {
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!bio || write(bio.get()) != 1) return {};
    char *data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    return QByteArray(data, qsizetype(size));
}

}  // namespace

std::optional<Identity> makeIdentity(const QString &commonName, int days, QString *error) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_EC_gen("P-256"), &EVP_PKEY_free);
    if (!key) {
        *error = cryptoError("key");
        return std::nullopt;
    }
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), &X509_free);
    // 63 random bits: positive in DER, and no two identities share a serial.
    const quint64 serial = QRandomGenerator::system()->generate64() >> 1;
    // X.520 bounds a common name at 64 characters, and libcrypto refuses a longer one: a long host
    // name is cut rather than costing the link its identity.
    const QByteArray cn = commonName.left(64).toUtf8();
    // The name made on its own and set as both subject and issuer, which copy it: OpenSSL 4 hands
    // out a certificate's own name as const.
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), &X509_NAME_free);
    const bool made =
        cert && name && X509_set_version(cert.get(), X509_VERSION_3) == 1 &&
        ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert.get()), serial) == 1 &&
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0) &&
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), long(days) * 86400L) &&
        X509_set_pubkey(cert.get(), key.get()) == 1 &&
        X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_UTF8,
                                   reinterpret_cast<const unsigned char *>(cn.constData()), -1,
                                   -1, 0) == 1 &&
        X509_set_subject_name(cert.get(), name.get()) == 1 &&
        X509_set_issuer_name(cert.get(), name.get()) == 1 &&
        X509_sign(cert.get(), key.get(), EVP_sha256()) > 0;
    if (!made) {
        *error = cryptoError("certificate");
        return std::nullopt;
    }
    Identity id;
    // PKCS#8, unencrypted: what `openssl req -nodes` wrote before this, so an identity made by an
    // older Remora reads the same.
    id.keyPem = toPem([&](BIO *b) {
        return PEM_write_bio_PrivateKey(b, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    });
    id.certPem = toPem([&](BIO *b) { return PEM_write_bio_X509(b, cert.get()); });
    if (id.keyPem.isEmpty() || id.certPem.isEmpty()) {
        *error = cryptoError("PEM");
        return std::nullopt;
    }
    return id;
}

bool ensureHostIdentity(QString *error) {
    if (QFile::exists(keyPath()) && QFile::exists(certPath())) return true;
    const auto id = makeIdentity(
        QStringLiteral("Remora link on %1").arg(QSysInfo::machineHostName()), 3650, error);
    if (!id) return false;
    if (!writeFile(keyPath(), id->keyPem, true) || !writeFile(certPath(), id->certPem, false)) {
        *error = QStringLiteral("could not write the link's identity to %1").arg(linkDir());
        QFile::remove(keyPath());
        QFile::remove(certPath());
        return false;
    }
    return true;
}

QString hostFingerprint(QString *error) {
    const QList<QSslCertificate> certs = QSslCertificate::fromData(readFile(certPath()));
    if (certs.isEmpty()) {
        *error = QStringLiteral("no link certificate at %1").arg(certPath());
        return {};
    }
    return fingerprintOf(certs.first().toDer());
}

std::optional<QString> beginPairing(quint16 port, QString *error, const QStringList &addresses) {
    if (!ensureHostIdentity(error)) return std::nullopt;
    const QString fp = hostFingerprint(error);
    if (fp.isEmpty()) return std::nullopt;
    quint32 raw[4];
    QRandomGenerator::system()->fillRange(raw);
    const QString token = QString::fromLatin1(
        QByteArray(reinterpret_cast<const char *>(raw), sizeof raw).toHex());
    const QJsonObject pending{
        {QStringLiteral("tokenSha256"), sha256Hex(token.toLatin1())},
        {QStringLiteral("expiresMs"),
         double(QDateTime::currentMSecsSinceEpoch() + kPairingLifetimeMs)}};
    if (!writeFile(pairingPath(), QJsonDocument(pending).toJson(QJsonDocument::Compact), true)) {
        *error = QStringLiteral("could not write %1").arg(pairingPath());
        return std::nullopt;
    }
    PairingInfo info;
    info.addresses = addresses.isEmpty() ? reachableAddresses(port) : addresses;
    info.fingerprint = fp;
    info.token = token;
    info.hostName = QSysInfo::machineHostName();
    if (info.addresses.isEmpty()) {
        *error = QStringLiteral("this computer has no network address a phone could reach");
        return std::nullopt;
    }
    return pairingUri(info);
}

QList<Device> pairedDevices() { return parseDevicesJson(readFile(devicesPath())); }

bool forgetDevice(const QString &name) {
    QList<Device> devices = pairedDevices();
    const qsizetype before = devices.size();
    devices.removeIf([&](const Device &d) { return d.name == name; });
    return devices.size() != before && writeFile(devicesPath(), devicesJson(devices), true);
}

// --- splice ------------------------------------------------------------------------------------

void splice(QIODevice *a, QIODevice *b, QObject *owner,
            std::function<QByteArray(QByteArray &held)> aToB) {
    // Bounded on both sides, so a stalled reader stalls its writer instead of filling this
    // process's memory.
    limitReadBuffer(a, kSpliceHigh);
    limitReadBuffer(b, kSpliceHigh);
    auto held = std::make_shared<QByteArray>();
    auto pump = [=](QIODevice *from, QIODevice *to) {
        while (to->bytesToWrite() < kSpliceHigh && from->bytesAvailable() > 0) {
            QByteArray chunk = from->read(std::min(from->bytesAvailable(), kSpliceChunk));
            if (aToB && from == a) {
                *held += chunk;
                chunk = aToB(*held);
            }
            to->write(chunk);
        }
    };
    QObject::connect(a, &QIODevice::readyRead, owner, [=] { pump(a, b); });
    QObject::connect(b, &QIODevice::readyRead, owner, [=] { pump(b, a); });
    QObject::connect(b, &QIODevice::bytesWritten, owner, [=] {
        if (b->bytesToWrite() < kSpliceLow) pump(a, b);
    });
    QObject::connect(a, &QIODevice::bytesWritten, owner, [=] {
        if (a->bytesToWrite() < kSpliceLow) pump(b, a);
    });
    // Whichever side goes, the other follows once what is in flight has been written.
    onDisconnected(a, owner, [=] { closeDevice(b); });
    onDisconnected(b, owner, [=] { closeDevice(a); });
    pump(a, b);
    pump(b, a);
}

void spliceAmendingRequest(QIODevice *phone, QIODevice *agent, QObject *owner, QByteArray held,
                           VideoChooser choose) {
    constexpr qsizetype kMostHeld = 70 << 10;  // a u16-sized request and its header, with room
    struct Head {
        QByteArray held;
        bool helloPassed = false;
        int maxSide = 0;  // the chosen encoder's: later RESIZEs are fitted to it too
        QList<QMetaObject::Connection> connections;
    };
    auto head = std::make_shared<Head>();
    head->held = std::move(held);
    VideoChooser noting = [head, choose](const QString &codec) {
        const auto video = choose ? choose(codec) : std::nullopt;
        if (video) head->maxSide = video->maxSide;
        return video;
    };
    auto finish = [=](const QByteArray &rest) {
        for (const auto &c : std::as_const(head->connections)) QObject::disconnect(c);
        head->connections.clear();
        agent->write(rest);
        if (head->maxSide <= 0) return splice(phone, agent, owner);
        // The control connection's records from here on, a RESIZE fitted like the request.
        // Records past any control record's size are not ours to judge: they pass as they are.
        const int maxSide = head->maxSide;
        splice(phone, agent, owner, [maxSide](QByteArray &pending) {
            QByteArray out;
            while (pending.size() >= 4) {
                const quint32 size = qFromBigEndian<quint32>(pending.constData());
                if (size == 0 || size > mirror::kControlRecordMax) {
                    out += pending;
                    pending.clear();
                    break;
                }
                if (pending.size() < qsizetype(4 + size)) break;
                out += fitResizeRecord(pending.left(4 + size), maxSide);
                pending.remove(0, 4 + size);
            }
            return out;
        });
    };
    auto feed = [=] {
        head->held += phone->readAll();
        if (!head->helloPassed) {
            if (head->held.size() < kHelloSize) {
                if (QByteArray("RMRA").startsWith(head->held.left(4))) return;
                return finish(std::exchange(head->held, {}));
            }
            if (!isV3Hello(head->held.left(kHelloSize)))
                return finish(std::exchange(head->held, {}));
            agent->write(head->held.left(kHelloSize));
            head->held.remove(0, kHelloSize);
            head->helloPassed = true;
        }
        if (head->held.size() > kMostHeld) return finish(std::exchange(head->held, {}));
        if (const auto out = amendSessionRequest(head->held, noting)) {
            head->held.clear();
            finish(*out);
        }
    };
    head->connections << QObject::connect(phone, &QIODevice::readyRead, owner, feed);
    head->connections << QObject::connect(agent, &QIODevice::readyRead, owner,
                                          [=] { phone->write(agent->readAll()); });
    onDisconnected(phone, owner, [=] { closeDevice(agent); });
    onDisconnected(agent, owner, [=] { closeDevice(phone); });
    feed();
}

// --- server ------------------------------------------------------------------------------------

bool cachedForwardMatches(Spawner &sp, const QString &target, quint16 port) {
    const auto list = sp.runTimed(mirror::adbForwardListArgv(QStringLiteral("adb")), 3000);
    return list.rc == 0 && mirror::mirrorForwardPorts(list.out, target).contains(port);
}

LinkServer::LinkServer(SourceProvider sources, QObject *parent)
    : QObject(parent), sources_(std::move(sources)) {}

LinkServer::~LinkServer() {
    RealSpawner sp;
    for (auto it = forwards_.cbegin(); it != forwards_.cend(); ++it) {
        if (!cachedForwardMatches(sp, it.key(), it->port)) continue;
        QProcess p;
        const QStringList argv = mirror::adbAgentTunnelArgv(QStringLiteral("adb"), it.key(),
                                                            it->port, true);
        p.start(argv.first(), argv.mid(1));
        p.waitForFinished(5000);
    }
}

bool LinkServer::listen(quint16 port, QString *error) {
    if (!QSslSocket::supportsSsl()) {
        *error = QStringLiteral("this Qt has no TLS backend");
        return false;
    }
    // Only OpenSSL's TLS uses the link's key. Qt falls back to Windows' Schannel when it cannot
    // load libssl, and Schannel cannot import the key: the listen succeeded and then every phone's
    // handshake failed, with nothing saying why.
    if (QSslSocket::activeBackend() != QLatin1String("openssl")) {
        *error = QStringLiteral("Qt's TLS here is %1, not OpenSSL, and only OpenSSL's can use the "
                                "link's key (is libssl-3 missing beside remora?)")
                     .arg(QSslSocket::activeBackend());
        return false;
    }
    if (!ensureHostIdentity(error)) return false;
    const QList<QSslCertificate> certs = QSslCertificate::fromData(readFile(certPath()));
    const QSslKey key(readFile(keyPath()), QSsl::Ec, QSsl::Pem);
    if (certs.isEmpty() || key.isNull()) {
        *error = QStringLiteral("the link's identity in %1 is unreadable").arg(linkDir());
        return false;
    }
    tls_ = QSslConfiguration::defaultConfiguration();
    tls_.setLocalCertificate(certs.first());
    tls_.setPrivateKey(key);
    tls_.setProtocol(QSsl::TlsV1_3OrLater);
    // Ask for the phone's certificate without judging it by a CA: there is none. Trust is its
    // fingerprint being among the paired devices, checked per request below.
    tls_.setPeerVerifyMode(QSslSocket::QueryPeer);

    server_ = new QSslServer(this);
    server_->setSslConfiguration(tls_);
    connect(server_, &QSslServer::pendingConnectionAvailable, this, [this] {
        while (QTcpSocket *s = server_->nextPendingConnection())
            if (auto *ssl = qobject_cast<QSslSocket *>(s)) onEncrypted(ssl);
    });
    if (!server_->listen(QHostAddress::Any, port)) {
        *error = QStringLiteral("could not listen on port %1: %2").arg(port).arg(server_->errorString());
        return false;
    }
    return true;
}

quint16 LinkServer::port() const { return server_ ? server_->serverPort() : 0; }

void LinkServer::onEncrypted(QSslSocket *sock) {
    sock->setParent(this);
    pending_.insert(sock, {});
    connect(sock, &QSslSocket::readyRead, this, [this, sock] { onRequestData(sock); });
    connect(sock, &QSslSocket::disconnected, this, [this, sock] {
        if (pending_.remove(sock)) sock->deleteLater();
    });
    QTimer::singleShot(kRequestTimeoutMs, sock, [this, sock] {
        if (pending_.contains(sock)) sock->disconnectFromHost();
    });
    if (sock->bytesAvailable()) onRequestData(sock);
}

void LinkServer::onRequestData(QSslSocket *sock) {
    auto it = pending_.find(sock);
    if (it == pending_.end()) return;
    it->append(sock->readAll());
    int consumed = 0;
    QString error;
    const auto req = parseRequest(*it, &consumed, &error);
    if (!req) {
        if (!error.isEmpty()) refuse(sock, error);
        return;
    }
    const QByteArray rest = it->mid(consumed);
    pending_.erase(it);
    disconnect(sock, nullptr, this, nullptr);
    handle(sock, *req, rest);
}

void LinkServer::refuse(QSslSocket *sock, const QString &why) {
    pending_.remove(sock);
    disconnect(sock, nullptr, this, nullptr);
    sock->write(refusedReply(why));
    connect(sock, &QSslSocket::disconnected, sock, &QObject::deleteLater);
    sock->disconnectFromHost();
}

void LinkServer::handle(QSslSocket *sock, const Request &req, const QByteArray &rest) {
    const QSslCertificate peer = sock->peerCertificate();
    const QString fp = peer.isNull() ? QString() : fingerprintOf(peer.toDer());
    if (fp.isEmpty()) return refuse(sock, QStringLiteral("present a certificate: the link pins it"));

    if (req.kind == RequestKind::Pair) {
        const QJsonObject pending = QJsonDocument::fromJson(readFile(pairingPath())).object();
        const bool live = qint64(pending.value(QStringLiteral("expiresMs")).toDouble()) >
                          QDateTime::currentMSecsSinceEpoch();
        if (!live || pending.value(QStringLiteral("tokenSha256")).toString() !=
                         sha256Hex(req.token.toLatin1()))
            return refuse(sock, QStringLiteral("that pairing code is not valid any more — run "
                                               "`remora link pair` again"));
        QFile::remove(pairingPath());  // one use
        QList<Device> devices = pairedDevices();
        devices.removeIf([&](const Device &d) { return d.fingerprint == fp; });
        QString name = req.deviceName.trimmed().isEmpty() ? QStringLiteral("phone")
                                                          : req.deviceName.trimmed();
        const QString base = name;
        for (int n = 2; std::any_of(devices.begin(), devices.end(),
                                    [&](const Device &d) { return d.name == name; });
             ++n)
            name = QStringLiteral("%1 (%2)").arg(base).arg(n);
        devices << Device{name, fp, QDateTime::currentMSecsSinceEpoch()};
        if (!writeFile(devicesPath(), devicesJson(devices), true))
            return refuse(sock, QStringLiteral("could not save the pairing"));
        qInfo("link: paired %s", qUtf8Printable(name));
        sock->write(okReply(name.toUtf8()));
        connect(sock, &QSslSocket::disconnected, sock, &QObject::deleteLater);
        sock->disconnectFromHost();
        return;
    }

    const QList<Device> devices = pairedDevices();
    if (std::none_of(devices.begin(), devices.end(), [&](const Device &d) { return d.fingerprint == fp; }))
        return refuse(sock, QStringLiteral("this phone is not paired with %1 — run `remora link "
                                           "pair` there and scan the code")
                                .arg(QSysInfo::machineHostName()));

    if (req.kind == RequestKind::Sources) {
        sock->write(okReply(sourcesJson(sources_.list())));
        connect(sock, &QSslSocket::disconnected, sock, &QObject::deleteLater);
        sock->disconnectFromHost();
        return;
    }
    connectSource(sock, req.sourceId, rest);
}

void LinkServer::connectSource(QSslSocket *sock, const QString &sourceId, const QByteArray &rest) {
    QIODevice *target = nullptr;
    QString error;
    if (sourceId == kComputerSourceId) {
        auto *local = new QLocalSocket(sock);
        if (!connectHostAgent(local, sources_.hostAgentSocket, sources_.startHostAgent))
            return refuse(sock, QStringLiteral("this computer's apps are not being served — start "
                                               "remora-host-agent"));
        target = local;
    } else if (const auto profile = profileFromSourceId(sourceId)) {
        const QString adb = sources_.adbTarget(*profile, &error);
        if (adb.isEmpty()) return refuse(sock, error);
        auto *tcp = new QTcpSocket(sock);
        // A cached listener can disappear after the check. Rebuild it once before sending data.
        // Windows may report a timeout instead of refusing the loopback connection.
        for (;;) {
            bool cached;
            const auto port = forwardFor(adb, &cached, &error);
            if (!port) return refuse(sock, error);
            tcp->connectToHost(QHostAddress::LocalHost, *port);
            if (tcp->waitForConnected(cached ? 500 : 3000)) break;
            forwards_.remove(adb);
            if (!cached)
                return refuse(sock, QStringLiteral("%1's agent is not answering").arg(*profile));
            tcp->abort();
        }
        tcp->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        target = tcp;
    } else {
        return refuse(sock, QStringLiteral("no source %1").arg(sourceId));
    }
    sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    // A kernel send buffer left to grow on its own holds seconds of video on a slow phone link.
    sock->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, kPhoneSendBuffer);
    sock->write(okReply());
    connect(sock, &QSslSocket::disconnected, sock, &QObject::deleteLater);
    const auto profile = profileFromSourceId(sourceId);
    if (profile && sources_.sessionVideo) {
        // The session request may need the encoder this computer knows the profile can run.
        auto choose = [video = sources_.sessionVideo, p = *profile](const QString &codec) {
            return video(p, codec);
        };
        return spliceAmendingRequest(sock, target, sock, rest, choose);
    }
    if (!rest.isEmpty()) target->write(rest);  // a client may send its hello behind the request
    splice(sock, target, sock);
}

std::optional<quint16> LinkServer::forwardFor(const QString &target, bool *cached, QString *error) {
    *cached = false;
    if (auto it = forwards_.find(target); it != forwards_.end()) {
        RealSpawner sp;
        *cached = cachedForwardMatches(sp, target, it->port);
        if (*cached) return it->port;
        forwards_.erase(it);  // release the lock without touching another profile's listener
    }
    for (quint16 p = mirror::kTunnelPortFirst; p <= mirror::kTunnelPortLast; ++p) {
        auto lock = std::make_shared<QLockFile>(mirrorTunnelLockPath(p));
        lock->setStaleLockTime(0);
        if (!lock->tryLock(0)) continue;  // a live mirror's tunnel
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost, p)) continue;
        probe.close();
        QProcess adb;
        const QStringList argv = mirror::adbAgentTunnelArgv(QStringLiteral("adb"), target, p, false);
        adb.start(argv.first(), argv.mid(1));
        if (!adb.waitForFinished(10'000) || adb.exitCode() != 0) continue;
        forwards_.insert(target, Forward{p, std::move(lock)});
        return p;
    }
    *error = QStringLiteral("no free tunnel port in %1..%2 for %3")
                 .arg(mirror::kTunnelPortFirst)
                 .arg(mirror::kTunnelPortLast)
                 .arg(target);
    return std::nullopt;
}

}  // namespace remora::link

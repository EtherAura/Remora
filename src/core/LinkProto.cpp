#include "LinkProto.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QUrlQuery>
#include <QtEndian>

#include <cmath>

namespace remora::link {

namespace {

void putU16(QByteArray &b, quint16 v) {
    char raw[2];
    qToBigEndian(v, raw);
    b.append(raw, 2);
}
void putU32(QByteArray &b, quint32 v) {
    char raw[4];
    qToBigEndian(v, raw);
    b.append(raw, 4);
}
void putString(QByteArray &b, const QString &s) {
    const QByteArray utf8 = s.toUtf8();
    auto size = utf8.size();
    if (size > 0xFFFF) {
        size = 0xFFFF;
        // If the first omitted byte is a continuation, omit its whole code point.
        while ((quint8(utf8.at(size)) & 0xC0) == 0x80) --size;
    }
    putU16(b, quint16(size));
    b.append(utf8.constData(), size);
}

QByteArray header(RequestKind kind) {
    QByteArray b(kLinkMagic, 4);
    putU16(b, kLinkVersion);
    b.append(char(kind));
    return b;
}

// A u16-prefixed string at *at; false until it is all there.
bool takeString(const QByteArray &buf, int *at, QString *out) {
    if (buf.size() < *at + 2) return false;
    const quint16 len = qFromBigEndian<quint16>(buf.constData() + *at);
    if (buf.size() < *at + 2 + len) return false;
    *out = QString::fromUtf8(buf.constData() + *at + 2, len);
    *at += 2 + len;
    return true;
}

constexpr quint32 kMaxReply = 8u << 20;

}  // namespace

QByteArray pairRequest(const QString &token, const QString &deviceName) {
    QByteArray b = header(RequestKind::Pair);
    putString(b, token);
    putString(b, deviceName);
    return b;
}

QByteArray sourcesRequest() { return header(RequestKind::Sources); }

QByteArray connectRequest(const QString &sourceId) {
    QByteArray b = header(RequestKind::Connect);
    putString(b, sourceId);
    return b;
}

std::optional<Request> parseRequest(const QByteArray &buf, int *consumed, QString *error) {
    if (buf.size() < 7) {
        // Refuse a wrong magic as soon as it shows, rather than wait for seven bytes of it.
        const int n = std::min<int>(int(buf.size()), 4);
        if (buf.left(n) != QByteArray(kLinkMagic, n))
            *error = QStringLiteral("not a link request");
        return std::nullopt;
    }
    if (buf.left(4) != QByteArray(kLinkMagic, 4)) {
        *error = QStringLiteral("not a link request");
        return std::nullopt;
    }
    const quint16 version = qFromBigEndian<quint16>(buf.constData() + 4);
    if (version != kLinkVersion) {
        *error = QStringLiteral("link protocol v%1, and this host speaks v%2").arg(version).arg(kLinkVersion);
        return std::nullopt;
    }
    Request r;
    int at = 7;
    switch (quint8(buf[6])) {
        case quint8(RequestKind::Pair):
            r.kind = RequestKind::Pair;
            if (!takeString(buf, &at, &r.token) || !takeString(buf, &at, &r.deviceName))
                return std::nullopt;
            break;
        case quint8(RequestKind::Sources):
            r.kind = RequestKind::Sources;
            break;
        case quint8(RequestKind::Connect):
            r.kind = RequestKind::Connect;
            if (!takeString(buf, &at, &r.sourceId)) return std::nullopt;
            break;
        default:
            *error = QStringLiteral("unknown link request %1").arg(quint8(buf[6]));
            return std::nullopt;
    }
    *consumed = at;
    return r;
}

QByteArray okReply(const QByteArray &payload) {
    QByteArray b(1, '\0');
    putU32(b, quint32(payload.size()));
    return b + payload;
}

QByteArray refusedReply(const QString &why) {
    const QByteArray utf8 = why.toUtf8();
    QByteArray b(1, '\1');
    putU32(b, quint32(utf8.size()));
    return b + utf8;
}

std::optional<Reply> parseReply(const QByteArray &buf, int *consumed) {
    if (buf.size() < 5) return std::nullopt;
    const quint32 len = qFromBigEndian<quint32>(buf.constData() + 1);
    if (len > kMaxReply || quint32(buf.size()) < 5 + len) return std::nullopt;
    *consumed = 5 + int(len);
    return Reply{buf[0] == '\0', buf.mid(5, int(len))};
}

QByteArray sourcesJson(const QList<Source> &sources) {
    QJsonArray arr;
    for (const Source &s : sources)
        arr << QJsonObject{{QStringLiteral("id"), s.id},
                           {QStringLiteral("name"), s.name},
                           {QStringLiteral("kind"), s.kind}};
    return QJsonDocument(arr).toJson(QJsonDocument::Compact);
}

QList<Source> parseSourcesJson(const QByteArray &json) {
    QList<Source> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(json).array()) {
        const QJsonObject o = v.toObject();
        out << Source{o.value(QStringLiteral("id")).toString(),
                      o.value(QStringLiteral("name")).toString(),
                      o.value(QStringLiteral("kind")).toString()};
    }
    return out;
}

QString androidSourceId(const QString &profile) { return QStringLiteral("android:") + profile; }

std::optional<QString> profileFromSourceId(const QString &id) {
    if (!id.startsWith(QLatin1String("android:")) || id.size() <= 8) return std::nullopt;
    return id.mid(8);
}

QString pairingUri(const PairingInfo &info) {
    QUrlQuery q;
    for (const QString &a : info.addresses) q.addQueryItem(QStringLiteral("h"), a);
    q.addQueryItem(QStringLiteral("fp"), info.fingerprint);
    q.addQueryItem(QStringLiteral("t"), info.token);
    if (!info.hostName.isEmpty()) q.addQueryItem(QStringLiteral("n"), info.hostName);
    return QStringLiteral("%1://pair?%2")
        .arg(QString::fromLatin1(kUriScheme), q.toString(QUrl::FullyEncoded));
}

std::optional<PairingInfo> parsePairingUri(const QString &uri) {
    const QUrl url(uri);
    if (url.scheme() != QLatin1String(kUriScheme) || url.host() != QLatin1String("pair"))
        return std::nullopt;
    const QUrlQuery q(url);
    PairingInfo info;
    info.addresses = q.allQueryItemValues(QStringLiteral("h"), QUrl::FullyDecoded);
    info.fingerprint = q.queryItemValue(QStringLiteral("fp"), QUrl::FullyDecoded);
    info.token = q.queryItemValue(QStringLiteral("t"), QUrl::FullyDecoded);
    info.hostName = q.queryItemValue(QStringLiteral("n"), QUrl::FullyDecoded);
    if (info.addresses.isEmpty() || info.fingerprint.size() != 64 || info.token.isEmpty())
        return std::nullopt;
    return info;
}

QString fingerprintOf(const QByteArray &der) {
    return QString::fromLatin1(QCryptographicHash::hash(der, QCryptographicHash::Sha256).toHex());
}

QByteArray devicesJson(const QList<Device> &devices) {
    QJsonArray arr;
    for (const Device &d : devices)
        arr << QJsonObject{{QStringLiteral("name"), d.name},
                           {QStringLiteral("fingerprint"), d.fingerprint},
                           {QStringLiteral("pairedAtMs"), d.pairedAtMs}};
    return QJsonDocument(arr).toJson(QJsonDocument::Indented);
}

QList<Device> parseDevicesJson(const QByteArray &json) {
    QList<Device> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(json).array()) {
        const QJsonObject o = v.toObject();
        Device d{o.value(QStringLiteral("name")).toString(),
                 o.value(QStringLiteral("fingerprint")).toString(),
                 qint64(o.value(QStringLiteral("pairedAtMs")).toDouble())};
        if (d.fingerprint.size() == 64) out << d;
    }
    return out;
}

bool isV3Hello(const QByteArray &hello) {
    // "RMRA" u16 version u16 flags (docs/MIRROR_AGENT.md).
    return hello.size() >= kHelloSize && hello.startsWith("RMRA") &&
           qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(hello.constData()) + 4) == 3;
}

std::optional<QByteArray> amendSessionRequest(const QByteArray &afterHello,
                                              const VideoChooser &choose) {
    // u8 role; for a control connection u8 kind, u16 optLen, optLen bytes of "key=value\n".
    constexpr quint8 kRoleControl = 0, kKindMirror = 1, kKindNewDisplay = 3;
    if (afterHello.isEmpty()) return std::nullopt;
    const auto *raw = reinterpret_cast<const uchar *>(afterHello.constData());
    if (raw[0] != kRoleControl) return afterHello;
    if (afterHello.size() < 4) return std::nullopt;
    if (raw[1] != kKindMirror && raw[1] != kKindNewDisplay) return afterHello;
    const quint16 optLen = qFromBigEndian<quint16>(raw + 2);
    if (afterHello.size() < 4 + optLen) return std::nullopt;

    QStringList lines =
        QString::fromUtf8(afterHello.mid(4, optLen)).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QString asked = QStringLiteral("h264");  // the agent's default
    QString encoder;  // the agent keeps the last of each option, and reads an empty one as unset
    for (const QString &l : lines) {
        if (l.startsWith(QLatin1String("video_encoder="))) encoder = l.mid(14);
        if (l.startsWith(QLatin1String("video_codec="))) asked = l.mid(12);
    }
    if (!encoder.isEmpty()) return afterHello;  // the client chose
    const auto video = choose ? choose(asked) : std::nullopt;
    if (!video) return afterHello;
    lines.removeIf([](const QString &l) { return l.startsWith(QLatin1String("video_codec=")); });
    lines << QStringLiteral("video_codec=") + video->codec;
    if (!video->encoder.isEmpty()) lines << QStringLiteral("video_encoder=") + video->encoder;
    if (video->maxSide > 0) {
        for (QString &l : lines) {
            if (!l.startsWith(QLatin1String("new_display="))) continue;
            // new_display=WxH[/dpi]: an empty one follows the main display, which is not ours to
            // size.
            const QString v = l.mid(12), dims = v.section(QLatin1Char('/'), 0, 0);
            const int x = int(dims.indexOf(QLatin1Char('x')));
            if (x <= 0) continue;
            const DisplaySize fitted = fitDisplay(
                {dims.left(x).toInt(), dims.mid(x + 1).toInt(),
                 v.contains(QLatin1Char('/')) ? v.section(QLatin1Char('/'), 1).toInt() : 0},
                video->maxSide);
            l = QStringLiteral("new_display=%1x%2").arg(fitted.width).arg(fitted.height);
            if (fitted.dpi > 0) l += QStringLiteral("/%1").arg(fitted.dpi);
        }
    }
    const QByteArray opts = (lines.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    if (opts.size() > 0xffff) return afterHello;
    QByteArray out = afterHello.left(2);
    putU16(out, quint16(opts.size()));
    out += opts;
    out += afterHello.mid(4 + optLen);
    return out;
}

DisplaySize fitDisplay(DisplaySize asked, int maxSide) {
    const int longSide = qMax(asked.width, asked.height);
    if (maxSide <= 0 || longSide <= maxSide) return asked;
    const double f = double(maxSide) / longSide;
    DisplaySize out;
    out.width = qMax(2, int(std::lround(asked.width * f)) & ~1);
    out.height = qMax(2, int(std::lround(asked.height * f)) & ~1);
    out.dpi = asked.dpi > 0 ? qMax(1, int(std::lround(asked.dpi * f))) : 0;
    return out;
}

QByteArray fitResizeRecord(const QByteArray &record, int maxSide) {
    // u32 size (type + body), u8 type 0x08, u16 width, u16 height[, u16 dpi]
    constexpr quint8 kResize = 0x08;
    if (maxSide <= 0 || record.size() < 9 || quint8(record[4]) != kResize) return record;
    const auto *raw = reinterpret_cast<const uchar *>(record.constData());
    const bool hasDpi = record.size() >= 11;
    const DisplaySize asked{qFromBigEndian<quint16>(raw + 5), qFromBigEndian<quint16>(raw + 7),
                            hasDpi ? qFromBigEndian<quint16>(raw + 9) : 0};
    const DisplaySize fitted = fitDisplay(asked, maxSide);
    if (fitted == asked) return record;
    QByteArray out = record.left(5);
    putU16(out, quint16(fitted.width));
    putU16(out, quint16(fitted.height));
    if (hasDpi) putU16(out, quint16(fitted.dpi));
    out += record.mid(hasDpi ? 11 : 9);
    return out;
}

}  // namespace remora::link

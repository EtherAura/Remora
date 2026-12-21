#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// The link: how a paired phone reaches this computer (docs/PHONE_APP.md §2,
// docs/LINK_PROTOCOL.md). TLS with both certificates pinned by fingerprint; inside it, one short
// request per connection — pair, list the sources, or connect to one — after which a connected
// connection carries protocol v3 to the source's agent, byte for byte but for two amendments to an
// Android session's control connection: the video encoder of its session request, and, when that
// encoder has a largest side, the display fit — a new_display in the request and every later
// RESIZE record asked past that side are scaled down to it (amendSessionRequest, fitDisplay,
// fitResizeRecord). Pure: bytes and strings in and out; sockets and certificates live in the
// engine.

namespace remora::link {

inline constexpr char kLinkMagic[] = "RMLK";
inline constexpr quint16 kLinkVersion = 1;
inline constexpr quint16 kDefaultPort = 27200;
inline constexpr char kUriScheme[] = "remora-link";

enum class RequestKind : quint8 { Pair = 1, Sources = 2, Connect = 3 };

// Client → host: "RMLK" u16 version u8 kind, then the kind's fields, each a u16-prefixed UTF-8
// string — Pair: token, device name; Sources: nothing; Connect: source id.
QByteArray pairRequest(const QString &token, const QString &deviceName);
QByteArray sourcesRequest();
QByteArray connectRequest(const QString &sourceId);

struct Request {
    RequestKind kind = RequestKind::Sources;
    QString token, deviceName;  // Pair
    QString sourceId;           // Connect
};
// nullopt until the whole request is in (then *consumed is its length), or with *error set for a
// request no host serves (wrong magic or version, unknown kind) — the caller closes.
std::optional<Request> parseRequest(const QByteArray &buf, int *consumed, QString *error);

// Host → client: u8 status (0 ok), u32 length, then the payload — the source list for Sources, a
// refusal's UTF-8 reason when the status is not 0, nothing for Pair and Connect. After an ok
// Connect, the connection is the source's.
QByteArray okReply(const QByteArray &payload = {});
QByteArray refusedReply(const QString &why);
struct Reply {
    bool ok = false;
    QByteArray payload;
};
std::optional<Reply> parseReply(const QByteArray &buf, int *consumed);

// A place a phone can open apps from: this computer's own ("computer"), or a Remora instance's
// Android ("android"). The id is what Connect takes.
struct Source {
    QString id, name, kind;
    bool operator==(const Source &) const = default;
};
QByteArray sourcesJson(const QList<Source> &sources);
QList<Source> parseSourcesJson(const QByteArray &json);
inline const QString kComputerSourceId = QStringLiteral("computer");
// "android:<profile>": the profile is the source's identity, so it survives the instance's
// address changing.
QString androidSourceId(const QString &profile);
std::optional<QString> profileFromSourceId(const QString &id);

// The video a session on an Android source must ask for: the codec this computer can encode for
// that profile's app windows and the encoder to pin, as `remora app` puts them in its own argv.
// The image's automatic pick can be an encoder that cannot start (the VAAPI AVC entry the -hwc2
// image ranks first, or any VAAPI one in a guest with no GPU, as on Windows), and the agent ends
// the stream rather than try another, so a phone that named none got no video.
struct SessionVideo {
    QString codec;    // h264, h265 or av1
    QString encoder;  // empty: leave the agent's choice
    // The encoder's largest side, when a client may ask past it (0: none). The agent then makes the
    // stream smaller but keeps the display at the size asked, and the picture is the display cut
    // off rather than scaled (remora-zdpt): so a display asked larger is made this size, its
    // density scaled with it, which keeps the app's layout and cuts nothing.
    int maxSide = 0;
};

// A display's size and density, as new_display and RESIZE carry them (dpi 0: not given).
struct DisplaySize {
    int width = 0, height = 0, dpi = 0;
    bool operator==(const DisplaySize &) const = default;
};
// The display a client asking for `asked` gets when no side may pass `maxSide`: the same shape and
// the same layout (the density scaled by the same factor), sides even. As asked when it fits.
DisplaySize fitDisplay(DisplaySize asked, int maxSide);
// One control record (u32 size, u8 type, body) as it must reach the agent: a RESIZE fitted to
// `maxSide`, anything else as it came.
QByteArray fitResizeRecord(const QByteArray &record, int maxSide);
using VideoChooser = std::function<std::optional<SessionVideo>(const QString &askedCodec)>;

// The phone→agent bytes of a connected Android source pass in two steps. The hello, the 8 bytes a
// v3 client opens with, passes at once: the client waits for the agent's reply before it sends
// more. kHelloSize bytes in, isV3Hello says whether the link can read past it; if not, the rest
// passes untouched too.
inline constexpr qsizetype kHelloSize = 8;
bool isV3Hello(const QByteArray &hello);
// Then the role byte and, on a control connection, the session request. A mirror or new-display
// request that names no video_encoder gets `choose`'s codec and encoder; anything else — another
// role or kind, a request that names its encoder, a chooser with no answer — is returned as it
// came. nullopt while `afterHello` is not yet enough to decide. The result is all of
// `afterHello`, amended or not; after it the stream passes untouched.
std::optional<QByteArray> amendSessionRequest(const QByteArray &afterHello,
                                              const VideoChooser &choose);

// What `remora link pair` shows, as a QR code and as text: every address the host listens on,
// its certificate's SHA-256 fingerprint, a one-time token and the host's name.
//   remora-link://pair?h=192.168.0.10:27200&h=[fd00::1]:27200&fp=<hex>&t=<token>&n=<name>
struct PairingInfo {
    QStringList addresses;  // host:port, IPv6 hosts bracketed
    QString fingerprint;    // lowercase hex, 64 characters
    QString token;
    QString hostName;
};
QString pairingUri(const PairingInfo &info);
std::optional<PairingInfo> parsePairingUri(const QString &uri);

// SHA-256 of a DER certificate, as the fingerprint is written everywhere: lowercase hex.
QString fingerprintOf(const QByteArray &der);

// The paired phones: a name the person gave it and its certificate's fingerprint.
struct Device {
    QString name, fingerprint;
    qint64 pairedAtMs = 0;
    bool operator==(const Device &) const = default;
};
QByteArray devicesJson(const QList<Device> &devices);
QList<Device> parseDevicesJson(const QByteArray &json);

}  // namespace remora::link

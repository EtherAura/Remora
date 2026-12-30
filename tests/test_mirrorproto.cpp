#include <QtTest>

#include <QDateTime>
#include <QLockFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThreadPool>
#include <climits>
#include <limits>
#include <optional>
#include <type_traits>

#include "core/MirrorHwDecode.h"
#include "core/MirrorInput.h"
#include "core/MirrorProto.h"
#include "core/SplashFormats.h"
#include "engine/Engine.h"
#include "engine/Link.h"
#include "engine/MirrorRegistry.h"
#include "mirror/AudioPlayer.h"
#include "mirror/Decoder.h"
#include "mirror/MirrorSession.h"
#include "mirror/Recorder.h"
#include "TestPlatform.h"
#include "../vendor/native/remora-video-demand.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

// Byte-exact goldens for the mirror wire protocol (docs/MIRROR_PROTOCOL.md) — a failing golden
// means the wire contract changed, not the test.

using namespace remora::mirror;

static QByteArray hex(const char *s) { return QByteArray::fromHex(s); }

// One 64x32 H.264 frame. The recorder gets the SPS/PPS and IDR separately, the decoder together.
static constexpr char kH264ConfigHex[] =
    "000000016742c00aa611116c0440000003004000000c83c48984600000000168c842044b20";
static constexpr char kH264PictureHex[] = "0000016588821f9314000437efbc500011d2bebaebaf";

// Stereo, 48 kHz, no pre-skip.
static const QByteArray kOpusHead = QByteArray("OpusHead") + hex("0102000080bb0000000000");
static const QByteArray kOpusSilence = hex("f8fffe");

// Keep even the sweep's competing probes away from real mirrors. Restore an unset variable
// as unset, including when a test assertion returns early.
class TunnelRuntime {
public:
    bool init() {
        if (!dir_.isValid() || !qputenv("XDG_RUNTIME_DIR", QFile::encodeName(dir_.path())))
            return false;
#ifdef Q_OS_WIN
        // Windows uses GenericDataLocation instead of XDG_RUNTIME_DIR.
        QStandardPaths::setTestModeEnabled(true);
        return true;
#else
        const QFileInfo lock(remora::mirrorTunnelLockPath(kTunnelPortFirst));
        return lock.absolutePath() == dir_.path();
#endif
    }
    ~TunnelRuntime() {
#ifdef Q_OS_WIN
        QStandardPaths::setTestModeEnabled(testMode_);
#endif
        if (wasSet_) qputenv("XDG_RUNTIME_DIR", previous_);
        else qunsetenv("XDG_RUNTIME_DIR");
    }

private:
    QTemporaryDir dir_{QDir::current().filePath(QStringLiteral("mirror-locks-XXXXXX"))};
    const bool wasSet_ = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
    const QByteArray previous_ = qgetenv("XDG_RUNTIME_DIR");
#ifdef Q_OS_WIN
    const bool testMode_ = QStandardPaths::isTestModeEnabled();
#endif
};

static bool canClaimTunnel(quint16 port) {
    QLockFile competitor(remora::mirrorTunnelLockPath(port));
    competitor.setStaleLockTime(0);
    return competitor.tryLock(0);
}

struct ForwardListSpawner : remora::Spawner {
    remora::ProcResult reply;
    QList<QStringList> calls;
    int timeoutMs = 0;

    remora::ProcResult runTimed(const QStringList &argv, int ms, const remora::LineSink &) override {
        calls << argv;
        timeoutMs = ms;
        return reply;
    }
    remora::ProcResult run(const QStringList &argv, const QMap<QString, QString> &,
                           const remora::LineSink &) override {
        calls << argv;
        return {};
    }
    remora::Detached spawnDetached(const QStringList &argv, const QMap<QString, QString> &) override {
        calls << argv;
        return {};
    }
    bool detachedAlive(const remora::Detached &) override { return false; }
};

using E = StreamDemuxer::Event;

// The happy-path video stream, every record spelled out in hex so the goldens pin the wire, not
// record(): START h265, FORMAT 1920x1080, CONFIG, a key FRAME at 1000 us, a delta FRAME at 2000.
static QByteArray happyVideo() {
    return hex("00000002" "01" "02"
               "0000000a" "02" "00000780" "00000438" "00"
               "00000003" "03" "abcd"
               "0000000c" "04" "00000000000003e8" "01" "eeff"
               "0000000b" "04" "00000000000007d0" "00" "11");
}

// Drain every ready event, pairing packets with their payloads for compact assertions.
struct Drained {
    QList<StreamDemuxer::Event> events;
    QList<MediaPacket> packets;
};
static Drained drain(StreamDemuxer &d) {
    Drained out;
    for (;;) {
        auto e = d.next();
        if (e == StreamDemuxer::Event::NeedMoreData) return out;
        out.events << e;
        if (e == StreamDemuxer::Event::Packet) out.packets << d.takePacket();
        if (e == StreamDemuxer::Event::Unavailable || e == StreamDemuxer::Event::Failed ||
            e == StreamDemuxer::Event::Error)
            return out;
    }
}

// A --hwdec mode's attempts, spelled for comparison: "cuda", "d3d11va" (the default adapter),
// "d3d11va:<index>", "vaapi-probe" (the render-node probe) or "vaapi:<node>".
static QStringList hwPlan(const char *mode, HwDecodePlatform platform) {
    QStringList out;
    for (const HwDecodeAttempt &a : hwDecodeAttempts(QString::fromLatin1(mode), platform)) {
        switch (a.api) {
            case HwDecodeApi::Cuda: out << QStringLiteral("cuda"); break;
            case HwDecodeApi::D3d11va:
                out << (a.node.isEmpty() ? QStringLiteral("d3d11va")
                                         : QStringLiteral("d3d11va:") + a.node);
                break;
            case HwDecodeApi::Vaapi:
                out << (a.node.isEmpty() ? QStringLiteral("vaapi-probe")
                                         : QStringLiteral("vaapi:") + a.node);
                break;
        }
    }
    return out;
}

// A zip built byte by byte, so the reader is pinned to the format rather than to whatever one
// writer happens to emit. `streamed` sets bit 3 and zeroes the LOCAL sizes, as a streaming writer
// does — only the central directory then knows them.
struct ZipFile {
    QByteArray name, data;
    quint16 method = 0;
    quint16 flags = 0;
};
static void put(QByteArray &b, quint32 v, int width) {
    for (int i = 0; i < width; ++i) b.append(char((v >> (8 * i)) & 0xFF));
}
static QByteArray buildZip(const QList<ZipFile> &files, bool streamed = false,
                           const QByteArray &comment = {}) {
    QByteArray out, cd;
    for (const ZipFile &f : files) {
        const quint32 local = quint32(out.size());
        const quint16 flags = f.flags | (streamed ? 0x8 : 0);
        put(out, 0x04034b50, 4);
        put(out, 20, 2);
        put(out, flags, 2);
        put(out, f.method, 2);
        put(out, 0, 4);  // time + date
        put(out, 0, 4);  // crc (unchecked)
        put(out, streamed ? 0 : quint32(f.data.size()), 4);
        put(out, streamed ? 0 : quint32(f.data.size()), 4);
        put(out, quint32(f.name.size()), 2);
        put(out, 4, 2);  // an extra field the directory does not repeat
        out += f.name;
        out += QByteArray(4, '\x7f');
        out += f.data;
        if (streamed) out += QByteArray(16, '\0');  // the data descriptor
        put(cd, 0x02014b50, 4);
        put(cd, 20, 2);
        put(cd, 20, 2);
        put(cd, flags, 2);
        put(cd, f.method, 2);
        put(cd, 0, 4);
        put(cd, 0, 4);
        put(cd, quint32(f.data.size()), 4);
        put(cd, quint32(f.data.size()), 4);
        put(cd, quint32(f.name.size()), 2);
        put(cd, 0, 2);
        put(cd, 0, 2);
        put(cd, 0, 2);
        put(cd, 0, 2);
        put(cd, 0, 4);
        put(cd, local, 4);
        cd += f.name;
    }
    const quint32 cdOffset = quint32(out.size());
    out += cd;
    put(out, 0x06054b50, 4);
    put(out, 0, 4);
    put(out, quint32(files.size()), 2);
    put(out, quint32(files.size()), 2);
    put(out, quint32(cd.size()), 4);
    put(out, cdOffset, 4);
    put(out, quint32(comment.size()), 2);
    out += comment;
    return out;
}

class TestMirrorProto : public QObject {
    Q_OBJECT
public: // some Qt versions' moc names the enum from outside the class
    enum class AudioReply { Waiting, Unavailable, OpusConfig, Opus };
    Q_ENUM(AudioReply)
    enum class AudioCase { Normal, PlayerFailed, Ended, Off, Stopped, Twice, Overflow };
    Q_ENUM(AudioCase)

private slots:
    // Records ---------------------------------------------------------------------------------

    void recordFramingGolden() {
        // u32 size counts the type byte and the body, never itself.
        QCOMPARE(record(0x07, "ab"), hex("00000003" "07" "6162"));
        QCOMPARE(record(0x05), hex("00000001" "05"));
    }

    void recordReaderLimits() {
        RecordReader r(16);
        r.feed(hex("00000003" "07"));
        QVERIFY(!r.next().has_value());  // size known, body short: wait
        r.feed(hex("6162" "00000001" "05"));
        auto a = r.next();
        QCOMPARE(a->type, quint8(0x07));
        QCOMPARE(a->body, QByteArray("ab"));
        auto b = r.next();
        QCOMPARE(b->type, quint8(0x05));
        QVERIFY(b->body.isEmpty());
        QVERIFY(!r.error());

        // A size of 0 has no type byte, and one over the limit is not worth buffering: both leave
        // no way to find the next record, so the reader latches rather than guess.
        RecordReader zero(16);
        zero.feed(hex("00000000" "00000001" "05"));
        QVERIFY(!zero.next().has_value());
        QVERIFY(zero.error());
        QVERIFY(!zero.next().has_value());
        RecordReader big(16);
        big.feed(hex("00000011"));
        QVERIFY(!big.next().has_value());
        QVERIFY(big.error());
        QVERIFY(big.errorString().contains(QStringLiteral("limit")));
    }

    // Control messages ----------------------------------------------------------------------

    void keyGolden() {
        QCOMPARE(keyMessage(0, 66, 1, 0x3000),
                 hex("0000000e" "01" "00" "00000042" "00000001" "00003000"));
    }

    void textGolden() {
        QCOMPARE(textMessage(QStringLiteral("hé")), hex("00000004" "02" "68c3a9"));
    }

    void textTruncationGolden() {
        // The body is cut to 1 MiB - 1 so the record fits the control limit. One ASCII byte then
        // four-byte characters puts the raw cut on the third byte of the last one, which is
        // dropped whole: 1 + 262143 * 4 = 1048573 bytes, size field 0x000ffffe.
        const QByteArray smile("\xf0\x9f\x98\x80");
        const QByteArray straddle =
            textMessage(QStringLiteral("a") + QStringLiteral("\U0001F600").repeated(262144));
        QCOMPARE(straddle.left(5), hex("000ffffe" "02"));
        const QByteArray body = straddle.mid(5);
        QCOMPARE(body.size(), 1048573);
        QCOMPARE(body, QByteArray("a") + smile.repeated(262143));

        // 1048575 bytes fit exactly and go over unchanged: size field 0x00100000, the limit.
        const QByteArray fit = textMessage(QString(1048575, QLatin1Char('a')));
        QCOMPARE(fit.left(5), hex("00100000" "02"));
        QCOMPARE(qFromBigEndian<quint32>(fit.constData()), kControlRecordMax);
        QCOMPARE(fit.size(), 5 + 1048575);
        QCOMPARE(fit.mid(5), QByteArray(1048575, 'a'));
    }

    void pointerGolden() {
        // Fractions and pressure are plain big-endian binary32: 0.5, 0.25, 1.0.
        QCOMPARE(pointerMessage(0, PointerTool::Mouse, 0, {0.5f, 0.25f}, 1.0f, 1, 1),
                 hex("0000001b" "03" "00" "01" "00000000" "3f000000" "3e800000" "3f800000"
                     "00000001" "00000001"));
        QCOMPARE(pointerMessage(1, PointerTool::Finger, 7, {0, 0}, 0, 0, 0).mid(6, 6),
                 hex("00" "00000007" "00"));  // tool 0, pointer id 7, then x
    }

    void scrollGolden() {
        // Notches go over as they are — no fixed point, no scale factor.
        QCOMPARE(scrollMessage({1.0f, 0.0f}, -1.0f, 2.5f, 0),
                 hex("00000015" "04" "3f800000" "00000000" "bf800000" "40200000" "00000000"));
    }

    void simpleMessagesGolden() {
        QCOMPARE(backMessage(1), hex("00000002" "05" "01"));
        QCOMPARE(panelMessage(Panel::Collapse), hex("00000002" "06" "00"));
        QCOMPARE(panelMessage(Panel::Notifications), hex("00000002" "06" "01"));
        QCOMPARE(panelMessage(Panel::QuickSettings), hex("00000002" "06" "02"));
        QCOMPARE(resizeMessage(1920, 1080), hex("00000005" "08" "0780" "0438"));
        QCOMPARE(resizeMessage(1920, 1080, 320), hex("00000007" "08" "0780" "0438" "0140"));
    }

    void resizePortraitRoundTrip() {
        ControlMessageParser p;
        p.feed(resizeMessage(720, 1280));
        const auto m = p.next();
        QVERIFY(m.has_value());
        QCOMPARE(m->type, ControlRecord::Resize);
        QCOMPARE(m->width, quint16(720));
        QCOMPARE(m->height, quint16(1280));
        QVERIFY(!p.error());
    }

    void controlBodyMinimum_data() {
        // The fixed part of each type's body. A wrong entry would let a short record be read
        // past its end, or turn a valid one away.
        QTest::addColumn<int>("type");
        QTest::addColumn<int>("minimum");
        QTest::newRow("key") << int(ControlRecord::Key) << 13;
        QTest::newRow("pointer") << int(ControlRecord::Pointer) << 26;
        QTest::newRow("scroll") << int(ControlRecord::Scroll) << 20;
        QTest::newRow("back") << int(ControlRecord::Back) << 1;
        QTest::newRow("panel") << int(ControlRecord::Panel) << 1;
        QTest::newRow("clipboard") << int(ControlRecord::Clipboard) << 9;
        QTest::newRow("resize") << int(ControlRecord::Resize) << 4;
        QTest::newRow("window") << int(ControlRecord::Window) << 3;
        QTest::newRow("desk") << int(ControlRecord::Desk) << 1;
        QTest::newRow("taskbar") << int(ControlRecord::Taskbar) << 1;
    }

    void controlBodyMinimum() {
        QFETCH(int, type);
        QFETCH(int, minimum);

        // Exactly the minimum parses as that type.
        ControlMessageParser exact;
        exact.feed(record(quint8(type), QByteArray(minimum, '\0')));
        const auto m = exact.next();
        QVERIFY(m.has_value());
        QCOMPARE(int(m->type), type);
        QVERIFY(!exact.error());

        // One byte short latches, and a valid record behind it is never delivered.
        ControlMessageParser shortBody;
        shortBody.feed(record(quint8(type), QByteArray(minimum - 1, '\0')) + backMessage(1));
        QVERIFY(!shortBody.next().has_value());
        QVERIFY(shortBody.error());
        QVERIFY(!shortBody.next().has_value());
        QVERIFY(shortBody.error());
    }

    void controlBodyOptionalParts() {
        // RESIZE with a fifth byte but no whole dpi field: the dpi stays unset.
        ControlMessageParser resize;
        resize.feed(record(quint8(ControlRecord::Resize), hex("0780" "0438" "01")));
        const auto r = resize.next();
        QVERIFY(r.has_value());
        QCOMPARE(r->width, quint16(1920));
        QCOMPARE(r->height, quint16(1080));
        QCOMPARE(r->dpi, quint16(0));
        QVERIFY(!resize.error());

        // TEXT has no fixed part: an empty body is empty text.
        ControlMessageParser text;
        text.feed(record(quint8(ControlRecord::Text), QByteArray()));
        const auto t = text.next();
        QVERIFY(t.has_value());
        QCOMPARE(t->type, ControlRecord::Text);
        QVERIFY(t->text.isEmpty());
        QVERIFY(!text.error());

        // PANEL reads back the panel it names.
        ControlMessageParser panel;
        panel.feed(panelMessage(Panel::QuickSettings));
        const auto pm = panel.next();
        QVERIFY(pm.has_value());
        QCOMPARE(pm->type, ControlRecord::Panel);
        QCOMPARE(pm->panel, Panel::QuickSettings);
        QVERIFY(!panel.error());

        // Any POINTER tool byte other than Mouse reads as Finger, 2 included.
        QByteArray body = pointerMessage(0, PointerTool::Mouse, 0, {0.5f, 0.5f}, 1.0f, 0, 0).mid(5);
        QCOMPARE(body.size(), 26);
        body[1] = char(2);
        ControlMessageParser pointer;
        pointer.feed(record(quint8(ControlRecord::Pointer), body));
        const auto pt = pointer.next();
        QVERIFY(pt.has_value());
        QCOMPARE(pt->type, ControlRecord::Pointer);
        QCOMPARE(pt->tool, PointerTool::Finger);
        QVERIFY(!pointer.error());
    }

    void clipboardGolden() {
        QCOMPARE(clipboardMessage(7, true, QStringLiteral("ab")),
                 hex("0000000c" "07" "0000000000000007" "01" "6162"));
        // Cut to fit the 1 MiB record, never mid-codepoint: one ASCII byte then two-byte
        // characters puts the raw cut inside one, and it must back off to a boundary.
        const QString big = QStringLiteral("a") + QString(600000, QChar(0xe9));
        const QByteArray m = clipboardMessage(0, false, big);
        QVERIFY(quint32(m.size() - 4) <= kControlRecordMax);
        const QByteArray text = m.mid(4 + 1 + 9);
        QCOMPARE(QString::fromUtf8(text).toUtf8(), text);  // round-trips: valid UTF-8
        QVERIFY(text.size() > int(kControlRecordMax) - 16);
    }

    void agentWritersGolden() {
        // The writers an agent uses for a stream it produces itself, and for the device's own
        // control records. A separate reader parses these, so they are pinned here rather than
        // only round-tripped through this codebase's readers.
        QCOMPARE(streamStartRecord(kCodecOpus), hex("00000002" "01" "81"));
        // FORMAT: u32 width, u32 height, u8 flags (bit 0: after a resize).
        QCOMPARE(streamFormatRecord(1080, 2400), hex("0000000a" "02" "00000438" "00000960" "00"));
        QCOMPARE(streamFormatRecord(2400, 1080, true), hex("0000000a" "02" "00000960" "00000438" "01"));
        QCOMPARE(streamConfigRecord(hex("4f707573")), hex("00000005" "03" "4f707573"));
        QCOMPARE(streamFrameRecord(20000, true, hex("aa")),
                 hex("0000000b" "04" "0000000000004e20" "01" "aa"));
        QCOMPARE(streamFrameRecord(1, false, hex("bb")),
                 hex("0000000b" "04" "0000000000000001" "00" "bb"));
        QCOMPARE(streamEndRecord(kEndUnavailable, QStringLiteral("no dev")),
                 hex("00000008" "05" "00" "6e6f20646576"));
        QCOMPARE(streamEndRecord(kEndFailed, QString()), hex("00000002" "05" "01"));
        QCOMPARE(deviceClipboardRecord(QStringLiteral("ab")), hex("00000003" "01" "6162"));
        QCOMPARE(clipboardAckRecord(7), hex("00000009" "02" "0000000000000007"));
    }

    void sessionRefusedTruncationGolden_data() {
        // The reason is cut to 0xFFFF = 65535 bytes, the most its u16 length can say. Each reason
        // is `ascii` one-byte characters and then `tail`, of which `keptTail` survives.
        QTest::addColumn<int>("ascii");
        QTest::addColumn<QString>("tail");
        QTest::addColumn<QByteArray>("keptTail");
        QTest::addColumn<QByteArray>("lengthField");
        // 65535 bytes: nothing to cut.
        QTest::newRow("fits") << 65535 << QString() << QByteArray() << hex("ffff");
        // 65534 + 2 = 65536 bytes: the cut falls between the two bytes of the last character,
        // which goes whole and leaves 65534.
        QTest::newRow("straddles") << 65534 << QStringLiteral("é") << QByteArray() << hex("fffe");
        // 65533 + 2 + 1 = 65536 bytes: the two-byte character ends exactly at the cut and stays,
        // 65533 + 2 = 65535; only the last byte goes.
        QTest::newRow("ends at the cut")
            << 65533 << QStringLiteral("éa") << hex("c3a9") << hex("ffff");
    }

    void sessionRefusedTruncationGolden() {
        QFETCH(int, ascii);
        QFETCH(QString, tail);
        QFETCH(QByteArray, keptTail);
        QFETCH(QByteArray, lengthField);

        // u8 status, u32 0, u16 length: seven bytes, then the reason.
        const QByteArray kept = QByteArray(ascii, 'a') + keptTail;
        const QByteArray reply = sessionRefused(QString(ascii, QLatin1Char('a')) + tail);
        QCOMPARE(reply.left(7), hex("01" "00000000") + lengthField);
        QCOMPARE(reply.size(), 7 + kept.size());
        QCOMPARE(reply.mid(7), kept);

        int consumed = -1;
        const auto r = parseSessionReply(reply, &consumed);
        QVERIFY(r.has_value());
        QCOMPARE(r->status, quint8(1));
        QCOMPARE(r->reason, QString(ascii, QLatin1Char('a')) + QString::fromUtf8(keptTail));
        QCOMPARE(consumed, reply.size());
    }

    void deviceTextTruncationGolden_data() {
        // CLIPBOARD and NOTICE cut their text to 1 MiB - 1 = 1048575 bytes: with the type byte
        // that is the control limit, and the size field, type byte plus body, says so. Each text
        // is `ascii` one-byte characters and then `tail`, of which `keptTail` survives.
        QTest::addColumn<int>("type");
        QTest::addColumn<int>("ascii");
        QTest::addColumn<QString>("tail");
        QTest::addColumn<QByteArray>("keptTail");
        QTest::addColumn<quint32>("size");
        const QString smile = QStringLiteral("\U0001F600");  // four bytes
        for (const auto &[name, kind] : {std::pair{"clipboard", DeviceRecord::Clipboard},
                                         std::pair{"notice", DeviceRecord::Notice}}) {
            const int type = int(kind);
            // 1048575 bytes: nothing to cut, 1 + 1048575 = 1048576.
            QTest::addRow("%s fits", name)
                << type << 1048575 << QString() << QByteArray() << kControlRecordMax;
            // One, two or three bytes of the last character lie before the cut. It goes whole each
            // time, leaving the ASCII alone: the size is 1 + ascii.
            QTest::addRow("%s straddles after 1", name)
                << type << 1048574 << smile << QByteArray() << quint32(1048575);
            QTest::addRow("%s straddles after 2", name)
                << type << 1048573 << smile << QByteArray() << quint32(1048574);
            QTest::addRow("%s straddles after 3", name)
                << type << 1048572 << smile << QByteArray() << quint32(1048573);
            // 1048571 + 4 = 1048575: the character ends exactly at the cut and stays; only the
            // byte after it goes.
            QTest::addRow("%s ends at the cut", name)
                << type << 1048571 << smile + QLatin1Char('a') << hex("f09f9880")
                << kControlRecordMax;
        }
    }

    void deviceTextTruncationGolden() {
        QFETCH(int, type);
        QFETCH(int, ascii);
        QFETCH(QString, tail);
        QFETCH(QByteArray, keptTail);
        QFETCH(quint32, size);

        const bool notice = type == int(DeviceRecord::Notice);
        const QString text = QString(ascii, QLatin1Char('a')) + tail;
        const QByteArray kept = QByteArray(ascii, 'a') + keptTail;
        const QByteArray sent = notice ? deviceNoticeRecord(text) : deviceClipboardRecord(text);
        QCOMPARE(sent.size(), 5 + kept.size());
        QCOMPARE(qFromBigEndian<quint32>(sent.constData()), size);
        QCOMPARE(int(uchar(sent.at(4))), type);
        QCOMPARE(sent.mid(5), kept);

        // The client's parser takes it: at the limit, not over it.
        DeviceMessageParser p;
        p.feed(sent);
        const auto m = p.next();
        QVERIFY(!p.error());
        QVERIFY(m.has_value());
        QCOMPARE(int(m->type), type);
        QCOMPARE(notice ? m->notice : m->clipboardText,
                 QString(ascii, QLatin1Char('a')) + QString::fromUtf8(keptTail));
        QVERIFY(!p.next().has_value());
        QVERIFY(!p.error());
    }

    void framePointMapping() {
        const FramePoint mid = framePoint({960, 540}, {1920, 1080});
        QCOMPARE(mid.x, 0.5f);
        QCOMPARE(mid.y, 0.5f);
        const FramePoint none = framePoint({10, 10}, {0, 0});  // degenerate frame
        QCOMPARE(none.x, 0.0f);
        QCOMPARE(none.y, 0.0f);
        // Either side alone being zero or negative is degenerate too; QSize() is (-1, -1).
        for (const QSize size : {QSize(1920, 0), QSize(0, 1080), QSize(), QSize(-1920, 1080)}) {
            const FramePoint p = framePoint({10, 10}, size);
            QCOMPARE(p.x, 0.0f);
            QCOMPARE(p.y, 0.0f);
        }
    }

    // Media streams ---------------------------------------------------------------------------

    void videoStreamHappyPath() {
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        d.feed(happyVideo());
        const auto [events, packets] = drain(d);
        QCOMPARE(events, (QList<E>{E::Started, E::Format, E::Packet, E::Packet, E::Packet}));
        QCOMPARE(d.codec(), kCodecH265);
        QCOMPARE(d.format().width, quint32(1920));
        QCOMPARE(d.format().height, quint32(1080));
        QVERIFY(!d.format().clientResized);
        QVERIFY(!d.format().canPauseEncoder);
        QVERIFY(packets[0].config);
        QVERIFY(!packets[0].ptsUs.has_value());  // CONFIG carries no timestamp
        QCOMPARE(packets[0].payload, hex("abcd"));
        QCOMPARE(packets[1].ptsUs, std::optional<quint64>(1000));
        QVERIFY(packets[1].keyFrame);
        QCOMPARE(packets[1].payload, hex("eeff"));
        QVERIFY(!packets[2].keyFrame);
        QCOMPARE(packets[2].payload, hex("11"));
    }

    void byteAtATimeFeeding() {
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        QList<E> events;
        for (char c : happyVideo()) {
            d.feed(QByteArray(1, c));
            events << drain(d).events;
        }
        QCOMPARE(events, (QList<E>{E::Started, E::Format, E::Packet, E::Packet, E::Packet}));
    }

    void videoNeedsFormatFirst() {
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        d.feed(hex("00000002" "01" "01" "0000000b" "04" "0000000000000001" "01" "aa"));
        QCOMPARE(drain(d).events, (QList<E>{E::Started, E::Error}));
    }

    void formatCanReappearMidStream() {
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        d.feed(happyVideo());
        drain(d);
        d.feed(hex("0000000a" "02" "00000780" "00000438" "02"));
        QCOMPARE(drain(d).events, (QList<E>{E::Format}));
        QVERIFY(d.format().canPauseEncoder);
        QVERIFY(!d.format().clientResized);
        d.feed(hex("0000000a" "02" "00000438" "00000780" "01"));  // rotated, client-resized
        QCOMPARE(drain(d).events, (QList<E>{E::Format}));
        QCOMPARE(d.format().width, quint32(1080));
        QVERIFY(d.format().clientResized);
        QVERIFY(!d.format().canPauseEncoder);
    }

    void hostVideoDemandIsFramedAndIncremental() {
        QCOMPARE(hostVideoDemand(true), hex("0000000150"));
        QCOMPARE(hostVideoDemand(false), hex("0000000152"));
        remora_video_demand d{};
        for (char byte : hostVideoDemand(true).left(4))
            QCOMPARE(remora_demand_byte(&d, byte), REMORA_DEMAND_NONE);
        QVERIFY(!d.paused);
        QCOMPARE(remora_demand_byte(&d, 0x50), REMORA_DEMAND_PAUSE);
        QVERIFY(d.paused);

        // Ignore commands embedded in an unknown body or in future trailing fields.
        const auto records = hex("00000003915250" "00000003525050") + hostVideoDemand(true)
                             + hostVideoDemand(false);
        QList<remora_demand_event> events;
        for (char byte : records) {
            const auto event = remora_demand_byte(&d, byte);
            if (event != REMORA_DEMAND_NONE) events << event;
        }
        QCOMPARE(events, (QList<remora_demand_event>{REMORA_DEMAND_RESUME, REMORA_DEMAND_PAUSE,
                                                     REMORA_DEMAND_RESUME}));
        QVERIFY(!d.paused);
    }

    void hostVideoDemandRejectsBadLengths() {
        for (const auto &header : {hex("00000000"), hex("02000001")}) {
            remora_video_demand d{};
            for (char byte : header.left(3))
                QCOMPARE(remora_demand_byte(&d, byte), REMORA_DEMAND_NONE);
            QCOMPARE(remora_demand_byte(&d, header.back()), REMORA_DEMAND_ERROR);
            QVERIFY(!d.paused);
        }
    }

    void audioHasNoFormat() {
        StreamDemuxer d(StreamDemuxer::Kind::Audio);
        d.feed(hex("00000002" "01" "81"
                   "00000002" "03" "4f"
                   "0000000b" "04" "0000000000000014" "00" "aa"));
        const auto [events, packets] = drain(d);
        QCOMPARE(events, (QList<E>{E::Started, E::Packet, E::Packet}));
        QCOMPARE(d.codec(), kCodecOpus);
        QVERIFY(packets[0].config);
        QCOMPARE(packets[1].ptsUs, std::optional<quint64>(20));
    }

    void endCarriesItsReason() {
        // In place of START: the agent has no such stream, and says why.
        StreamDemuxer none(StreamDemuxer::Kind::Audio);
        none.feed(hex("0000000b" "05" "00" "6e6f20646576"));  // reason 0, "no dev"
        none.feed(hex("6963"));                                // …split mid-record: "ice"
        QCOMPARE(drain(none).events, (QList<E>{}));
        none.feed(hex("65"));
        QCOMPARE(drain(none).events, (QList<E>{E::Unavailable}));
        QCOMPARE(none.detail(), QStringLiteral("no device"));
        // Mid-stream: a failure ends a stream that was working, with its own words.
        StreamDemuxer late(StreamDemuxer::Kind::Video);
        late.feed(happyVideo() + hex("00000005" "05" "01" "6f6f6d"));
        const auto drained = drain(late);
        QCOMPARE(drained.events.last(), E::Failed);
        QCOMPARE(late.detail(), QStringLiteral("oom"));
        QCOMPARE(late.next(), E::NeedMoreData);  // terminal
        QCOMPARE(videoEndMessage(QString()),
                 QStringLiteral("the agent ended the video stream: no reason given"));
    }

    void unknownStreamRecordsAreSkipped() {
        // A newer agent's additions must not break an older client: the size says where the next
        // record starts, so an unknown type costs nothing but its bytes.
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        d.feed(hex("00000002" "01" "01"
                   "00000003" "7f" "7a7a"
                   "0000000a" "02" "00000010" "00000010" "00"));
        QCOMPARE(drain(d).events, (QList<E>{E::Started, E::Format}));
    }

    void streamRecordsIgnoreTrailingBytesAndFlags() {
        // FORMAT uses bits 0 and 1, FRAME uses bit 0. Extra flags and trailing fields must
        // neither fail the stream nor turn into a resize or a key frame. The FRAME payload
        // starts immediately after its flags.
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        d.feed(hex("00000003" "01" "01" "ff"                                // START h264 + 1
                   "0000000b" "02" "00000780" "00000438" "fe" "aa"          // FORMAT + 1
                   "0000000b" "04" "0000000000000000" "fe" "11"));          // FRAME, flags 0xfe
        const auto [events, packets] = drain(d);
        QCOMPARE(events, (QList<E>{E::Started, E::Format, E::Packet}));
        QCOMPARE(d.codec(), kCodecH264);
        QCOMPARE(d.format().width, quint32(1920));
        QCOMPARE(d.format().height, quint32(1080));
        QVERIFY(!d.format().clientResized);
        QVERIFY(d.format().canPauseEncoder);
        QVERIFY(!packets[0].config);
        QVERIFY(!packets[0].keyFrame);
        QCOMPARE(packets[0].payload, hex("11"));
    }

    void streamFramingViolations() {
        const auto events = [](const QByteArray &bytes) {
            StreamDemuxer d(StreamDemuxer::Kind::Video);
            d.feed(bytes);
            return drain(d).events;
        };
        QCOMPARE(events(hex("00000000")), (QList<E>{E::Error}));             // size 0
        QCOMPARE(events(hex("02000001")), (QList<E>{E::Error}));             // over 32 MiB
        QCOMPARE(events(hex("00000003" "03" "abcd")), (QList<E>{E::Error})); // media before START
        QCOMPARE(events(hex("00000002" "01" "01" "00000002" "01" "01")),
                 (QList<E>{E::Started, E::Error}));                         // a second START
        QCOMPARE(events(hex("00000002" "01" "01" "0000000a" "02" "00000010" "00000010" "00"
                            "00000009" "04" "0000000000000001")),
                 (QList<E>{E::Started, E::Format, E::Error}));              // FRAME with no data
    }

    void streamShortBodies() {
        // A body shorter than its known fields is a framing error, never read past and never
        // taken for a status: an END with no reason byte is an Error, not Unavailable or Failed.
        StreamDemuxer start(StreamDemuxer::Kind::Video);
        start.feed(hex("00000001" "01"));
        QCOMPARE(drain(start).events, (QList<E>{E::Error}));
        QVERIFY(start.errorString().contains(QStringLiteral("START without a codec")));
        QCOMPARE(start.next(), E::Error);  // latched

        StreamDemuxer format(StreamDemuxer::Kind::Video);
        format.feed(hex("00000002" "01" "01"                       // START h264
                        "00000009" "02" "0000001000000010"));      // FORMAT, flags byte missing
        QCOMPARE(drain(format).events, (QList<E>{E::Started, E::Error}));
        QCOMPARE(format.codec(), kCodecH264);
        QVERIFY(format.errorString().contains(QStringLiteral("FORMAT body of 8 bytes")));
        QCOMPARE(format.next(), E::Error);

        StreamDemuxer end(StreamDemuxer::Kind::Video);
        end.feed(hex("00000001" "05"));
        QCOMPARE(drain(end).events, (QList<E>{E::Error}));
        QVERIFY(end.errorString().contains(QStringLiteral("END without a reason")));
        QVERIFY(end.detail().isEmpty());
        QCOMPARE(end.next(), E::Error);
    }

    void streamErrorLatches() {
        // A framing violation leaves no way to find the next record: bytes fed afterwards are
        // never parsed, even a valid START, and the first diagnostic stands.
        StreamDemuxer d(StreamDemuxer::Kind::Video);
        d.feed(hex("00000000"));
        QCOMPARE(d.next(), E::Error);
        d.feed(hex("00000002" "01" "01"));
        QCOMPARE(d.next(), E::Error);
        QCOMPARE(d.next(), E::Error);
        QCOMPARE(d.codec(), quint8(0));
        QVERIFY(d.errorString().contains(QStringLiteral("size 0")));
    }

    void configMerging() {
        PacketMerger m;
        MediaPacket config{std::nullopt, true, false, hex("0102")};
        QVERIFY(!m.merge(std::move(config)).has_value());  // held, not delivered
        MediaPacket frame{Q_UINT64_C(5), false, true, hex("aabb")};
        auto merged = m.merge(std::move(frame));
        QCOMPARE(merged->payload, hex("0102aabb"));  // SPS/PPS prepended
        MediaPacket next{Q_UINT64_C(6), false, false, hex("cc")};
        QCOMPARE(m.merge(std::move(next))->payload, hex("cc"));  // merger cleared
    }

    void hiddenVideoDropsFramesButTracksCodecChanges() {
        PacketMerger merger;
        const MediaPacket key{Q_UINT64_C(20), false, true, hex("ab")};
        const MediaPacket delta{Q_UINT64_C(21), false, false, hex("cd")};
        merger.suspend();
        QVERIFY(!merger.merge(key));
        QVERIFY(!merger.merge({std::nullopt, true, false, hex("0102")}));
        QVERIFY(!merger.merge(delta));
        merger.resume();
        QVERIFY(merger.waitingForKeyFrame());
        QVERIFY(!merger.merge(delta));
        QVERIFY(!merger.merge({std::nullopt, true, false, hex("0304")}));
        QVERIFY(!merger.merge(delta));
        auto packet = merger.merge(key);
        QVERIFY(packet);
        QCOMPARE(packet->payload, hex("0304ab"));
        QVERIFY(packet->keyFrame);
        QCOMPARE(packet->ptsUs, key.ptsUs);
        QVERIFY(!merger.waitingForKeyFrame());
        merger.resume();  // duplicate expose must not force another resync
        QCOMPARE(merger.merge(delta)->payload, delta.payload);

        // A stream with in-band parameter sets has no CONFIG records.
        PacketMerger inBand;
        inBand.suspend();
        inBand.resume();
        QVERIFY(!inBand.merge(delta));
        QCOMPARE(inBand.merge(key)->payload, key.payload);
    }

    void decoderCanRestartWithOnlyOneConfigRecord() {
        PacketMerger merger;
        QString err;
        QVERIFY(!merger.merge({std::nullopt, true, false, hex(kH264ConfigHex)}));
        const MediaPacket idr{Q_UINT64_C(42), false, true, hex(kH264PictureHex)};
        for (int i = 0; i < 3; ++i) {
            Decoder decoder;
            QVERIFY2(decoder.init(kCodecH264, QStringLiteral("off"), &err), qPrintable(err));
            QVERIFY(!decoder.usingCuda());
            const auto packet = merger.merge(idr);
            QVERIFY(packet);
            const auto frames = decoder.decode(packet->payload, &err);
            QVERIFY2(err.isEmpty(), qPrintable(err));
            QCOMPARE(frames.size(), 1);
            QCOMPARE(frames.first().size, QSize(64, 32));
            decoder.releaseSurfaces();
            merger.suspend();
            QVERIFY(!merger.merge(idr));
            merger.resume();
            QVERIFY(!merger.merge({Q_UINT64_C(43), false, false, hex("00")}));
        }
    }

    void configMergingKeepsLatest() {
        // An encoder restart re-sends CONFIG: the newer parameter sets replace the held ones
        PacketMerger m;
        MediaPacket stale{std::nullopt, true, false, hex("0102")};
        QVERIFY(!m.merge(std::move(stale)).has_value());
        MediaPacket fresh{std::nullopt, true, false, hex("0304")};
        QVERIFY(!m.merge(std::move(fresh)).has_value());
        MediaPacket frame{Q_UINT64_C(7), false, true, hex("aa")};
        auto merged = m.merge(std::move(frame));
        QVERIFY(merged.has_value());
        QCOMPARE(merged->payload, hex("0304aa"));  // not appended: no stale 0102
    }

    // Device messages -------------------------------------------------------------------------

    void deviceMessages() {
        DeviceMessageParser p;
        p.feed(hex("00000003" "01" "6869"
                   "00000003" "7e" "0000"  // unknown: skipped
                   "00000009" "02" "0000000000000042"));
        auto clip = p.next();
        QCOMPARE(clip->type, DeviceRecord::Clipboard);
        QCOMPARE(clip->clipboardText, QStringLiteral("hi"));
        auto ack = p.next();
        QCOMPARE(ack->type, DeviceRecord::ClipboardAck);
        QCOMPARE(ack->sequence, Q_UINT64_C(0x42));
        QVERIFY(!p.next().has_value());
        QVERIFY(!p.error());
    }

    void deviceMessagesIncremental() {
        DeviceMessageParser p;
        p.feed(hex("000000"));
        QVERIFY(!p.next().has_value());
        p.feed(hex("03" "01" "68"));
        QVERIFY(!p.next().has_value());  // size known, body short
        p.feed(hex("69"));
        QCOMPARE(p.next()->clipboardText, QStringLiteral("hi"));
    }

    void deviceAckIgnoresTrailingBytes() {
        // A grown ACK body: the sequence is the first 8 bytes, the rest is ignored, and the size
        // prefix still finds the next record.
        DeviceMessageParser p;
        p.feed(hex("0000000a" "02" "0000000000000042" "ff"
                   "00000003" "01" "6869"));
        auto ack = p.next();
        QVERIFY(ack.has_value());
        QCOMPARE(ack->type, DeviceRecord::ClipboardAck);
        QCOMPARE(ack->sequence, Q_UINT64_C(0x42));
        auto clip = p.next();
        QVERIFY(clip.has_value());
        QCOMPARE(clip->type, DeviceRecord::Clipboard);
        QCOMPARE(clip->clipboardText, QStringLiteral("hi"));
        QVERIFY(!p.next().has_value());
        QVERIFY(!p.error());
    }

    void deviceEmptyClipboard() {
        // A cleared device clipboard: the body is all text, so the type byte alone is a complete
        // message with empty text, and it neither consumes nor rejects the record after it.
        DeviceMessageParser p;
        p.feed(hex("00000001" "01"
                   "00000009" "02" "0000000000000005"));
        auto clip = p.next();
        QVERIFY(clip.has_value());
        QCOMPARE(clip->type, DeviceRecord::Clipboard);
        QVERIFY(clip->clipboardText.isEmpty());
        auto ack = p.next();
        QVERIFY(ack.has_value());
        QCOMPARE(ack->type, DeviceRecord::ClipboardAck);
        QCOMPARE(ack->sequence, Q_UINT64_C(5));
        QVERIFY(!p.next().has_value());
        QVERIFY(!p.error());
    }

    void lostRegistrationRejectsLateStart() {
        using State = remora::MirrorSessionState;
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-registry-XXXXXX")));
        QVERIFY(dir.isValid());
        const auto readBack = [&dir] { return remora::readMirrorRegistry(dir.path()); };
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        remora::MirrorEntry self;
        self.pid = QCoreApplication::applicationPid();
        self.serial = QStringLiteral("device");
        self.startedMs = nowMs - 60000;
        self.session = State::Pending;

        {
            remora::MirrorRegistration reg(self, dir.path());
            QVERIFY2(reg.ok(), qPrintable(reg.error()));
            QCOMPARE(readBack().value(0).session, State::Pending);
            reg.setSession(State::Lost);
            QCOMPARE(readBack().value(0).session, State::Lost);

            reg.setSession(State::Live);  // started(true) after controlLost
            const auto entries = readBack();
            QCOMPARE(entries.size(), 1);
            QCOMPARE(entries.first().session, State::Lost);
            QCOMPARE(remora::selfReportedHusks(entries, nowMs, 30000).value(0).pid, self.pid);

            for (State s : {State::Pending, State::Unknown, State::Lost}) {
                reg.setSession(s);
                QCOMPARE(readBack().value(0).session, State::Lost);
            }
        }
        QVERIFY(readBack().isEmpty());
        {
            remora::MirrorRegistration fresh(self, dir.path());
            QVERIFY2(fresh.ok(), qPrintable(fresh.error()));
            fresh.setSession(State::Live);
            QCOMPARE(readBack().value(0).session, State::Live);
            fresh.setSession(State::Lost);
            QCOMPARE(readBack().value(0).session, State::Lost);
        }
        QVERIFY(QDir(dir.path()).entryList(QDir::Files | QDir::Hidden).isEmpty());
        QVERIFY(readBack().isEmpty());
    }

    void mirrorForwardCandidates() {
        QCOMPARE(adbForwardListArgv("adb"), (QStringList{"adb", "forward", "--list"}));
        // The observed leak (bd remora-6f92): agent forwards from crashed sessions. Rows for other
        // serials and non-mirror targets in one listing — only this serial's agent entries are
        // candidates. The 27183 row sits in the tunnel port range under another socket name: it
        // is not a session's, so it must be IGNORED — port range alone is not ownership.
        const QString list = QStringLiteral(
            "192.168.0.78:5556 tcp:27184 localabstract:remora_agent\n"
            "192.168.0.78:5556 tcp:27185 localabstract:remora_agent\n"
            "192.168.0.78:5556 tcp:27183 localabstract:mirror_49271e25\n"
            "192.168.0.78:5556 tcp:9222 localabstract:chrome_devtools_remote\n"
            "emulator-5554 tcp:27186 localabstract:remora_agent\n");
        QCOMPARE(mirrorForwardPorts(list, QStringLiteral("192.168.0.78:5556")),
                 (QList<quint16>{27184, 27185}));
        QCOMPARE(mirrorForwardPorts(list, QStringLiteral("emulator-5554")),
                 (QList<quint16>{27186}));
        QCOMPARE(mirrorForwardPorts(QString(), QStringLiteral("x")), (QList<quint16>{}));
    }

    void linkCachedPortReassigned_data() {
        QTest::addColumn<int>("rc");
        QTest::addColumn<QString>("listing");
        QTest::addColumn<bool>("reuse");

        const QString exact = QStringLiteral("A tcp:27184 localabstract:remora_agent\n");
        const QString replacement = QStringLiteral("B tcp:27184 localabstract:remora_agent\n");
        const QString moved = QStringLiteral("A tcp:27185 localabstract:remora_agent\n");
        QTest::newRow("exact") << 0 << exact << true;
        QTest::newRow("among-others")
            << 0 << moved + QStringLiteral("A\ttcp:27184\tlocalabstract:remora_agent\r\n") << true;
        QTest::newRow("empty") << 0 << QString() << false;
        QTest::newRow("other-serial") << 0 << replacement << false;
        QTest::newRow("other-port") << 0 << moved << false;
        QTest::newRow("reassigned") << 0 << moved + replacement << false;
        QTest::newRow("longer-serial")
            << 0 << QStringLiteral("A2 tcp:27184 localabstract:remora_agent\n") << false;
        QTest::newRow("longer-socket")
            << 0 << QStringLiteral("A tcp:27184 localabstract:remora_agent_2\n") << false;
        QTest::newRow("partial") << 0 << QStringLiteral("A tcp:27184") << false;
        QTest::newRow("split-row")
            << 0 << QStringLiteral("A tcp:27184\nlocalabstract:remora_agent\n") << false;
        QTest::newRow("failed") << 1 << exact << false;
        // RealSpawner keeps stdout on timeout and reports it with rc 124.
        QTest::newRow("timeout") << 124 << exact << false;
    }

    void linkCachedPortReassigned() {
        QFETCH(int, rc);
        QFETCH(QString, listing);
        QFETCH(bool, reuse);
        ForwardListSpawner sp;
        sp.reply = {rc, listing, {}};
        QCOMPARE(remora::link::cachedForwardMatches(sp, QStringLiteral("A"), 27184), reuse);
        QVERIFY(sp.timeoutMs > 0 && sp.timeoutMs <= 5000);
        QCOMPARE(sp.calls, (QList<QStringList>{{"adb", "forward", "--list"}}));
    }

    void forwardClaimBeforePublish_data() {
        QTest::addColumn<quint16>("port");
        QTest::addColumn<bool>("created");
        QTest::addColumn<QString>("message");
        QTest::addColumn<bool>("contended");
        QTest::newRow("success") << kTunnelPortFirst << true << QString() << false;
        QTest::newRow("retry") << kTunnelPortFirst << false << QStringLiteral("busy") << false;
        QTest::newRow("offline") << quint16(kTunnelPortFirst + 1) << false
                                 << QStringLiteral("device offline") << false;
        QTest::newRow("last-port-no-output") << kTunnelPortLast << false << QString() << false;
        QTest::newRow("already-locked") << kTunnelPortLast << true << QString() << true;
    }

    void forwardClaimBeforePublish() {
        QFETCH(quint16, port);
        QFETCH(bool, created);
        QFETCH(QString, message);
        QFETCH(bool, contended);
        TunnelRuntime runtime;
        QVERIFY(runtime.init());
        QLockFile other(remora::mirrorTunnelLockPath(port));
        other.setStaleLockTime(0);
        if (contended) {
            QVERIFY(other.tryLock(0));
            QTest::ignoreMessage(QtWarningMsg,
                                 QRegularExpression(QStringLiteral("^mirror: could not lock ")));
        }

        const QString serial = QStringLiteral("device");
        std::unique_ptr<QLockFile> claim;
        detail::ForwardDone pending;
        const auto submit = [&](const QStringList &argv, detail::ForwardDone done) {
            QCOMPARE(argv, adbAgentTunnelArgv(QStringLiteral("adb"), serial, port, false));
            QVERIFY(!canClaimTunnel(port));  // adb can publish as soon as submission begins
            QVERIFY(!pending);
            pending = std::move(done);
        };
        int completions = 0;
        detail::submitForward(serial, port, claim, submit, [&](bool ok, QString err) {
            ++completions;
            QCOMPARE(ok, created);
            QCOMPARE(err, message);
            // A retry or refusal can happen immediately in this callback.
            QCOMPARE(canClaimTunnel(port), !created);
        });
        QVERIFY(pending);
        QCOMPARE(completions, 0);
        QVERIFY(!canClaimTunnel(port));  // worker still running, or its reply queued
        pending(created, message);
        pending = {};
        QCOMPARE(completions, 1);
        QCOMPARE(canClaimTunnel(port), !created);
        claim.reset();
        if (contended) {
            QVERIFY(!canClaimTunnel(port));  // never released the other owner's lock
            other.unlock();
        }
        QVERIFY(canClaimTunnel(port));
    }

    void sweepHoldsClaimThroughRemove_data() {
        QTest::addColumn<int>("listExit");
        QTest::addColumn<int>("removeExit");
        QTest::addColumn<bool>("locked");
        QTest::addColumn<bool>("destroySession");
        QTest::newRow("success") << 0 << 0 << false << false;
        QTest::newRow("remove-failed") << 0 << 1 << false << false;
        QTest::newRow("already-locked") << 0 << 0 << true << false;
        QTest::newRow("list-failed") << 1 << 0 << false << false;
        QTest::newRow("session-destroyed") << 0 << 0 << false << true;
    }

    void sweepHoldsClaimThroughRemove() {
        SKIP_ON_WINDOWS("uses a shell script as a stand-in for adb");
        QFETCH(int, listExit);
        QFETCH(int, removeExit);
        QFETCH(bool, locked);
        QFETCH(bool, destroySession);
        TunnelRuntime runtime;
        QVERIFY(runtime.init());
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror adb-XXXXXX")));
        QVERIFY(dir.isValid());

        // Outside the range startAgent probes, so its own claim can never mask the sweep's.
        const quint16 port = kTunnelPortLast + 1, next = port + 1;
        QLockFile other(remora::mirrorTunnelLockPath(port));
        other.setStaleLockTime(0);
        if (locked) QVERIFY(other.tryLock(0));
        const QString row = QStringLiteral("device tcp:%1 localabstract:remora_agent\n");
        QString listing = row.arg(port);
        if (destroySession) listing += row.arg(next);
        const QByteArray script = QStringLiteral(R"sh(#!/bin/sh
set -eu
cd "${0%/adb}"
case "$*" in
    'forward --list')
        echo 'device2 tcp:27184 localabstract:remora_agent'
        printf '%s' '%1'
        : > listed
        exit %2 ;;
    '-s device forward --no-rebind '*)
        echo 'device offline' >&2
        exit 1 ;;
    *'--remove '*)
        printf '%s\n' "$*" >> removals
        : > "$5.started"
        i=0
        while [ ! -f "$5.release" ]; do
            [ "$i" -lt 200 ] || exit 2
            sleep 0.05
            i=$((i + 1))
        done
        : > "$5.finished"
        exit %3 ;;
    *) exit 2 ;;
esac
)sh").arg(listing).arg(listExit).arg(removeExit).toUtf8();
        QFile adb(dir.filePath(QStringLiteral("adb")));
        QVERIFY(adb.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(adb.write(script), script.size());
        QVERIFY(adb.flush());
        adb.close();
        QVERIFY(adb.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restore = qScopeGuard([wasSet = qEnvironmentVariableIsSet("PATH"),
                                          path = qgetenv("PATH")] {
            if (wasSet) qputenv("PATH", path);
            else qunsetenv("PATH");
        });
        QVERIFY(qputenv("PATH", QFile::encodeName(dir.path()) + ":/bin:/usr/bin"));
        QCOMPARE(QStandardPaths::findExecutable(QStringLiteral("adb")), adb.fileName());

        const auto marker = [&](quint16 p, const char *name) {
            return dir.filePath(QStringLiteral("tcp:%1.").arg(p) + QLatin1String(name));
        };
        const auto release = [&](quint16 p) {
            return QFile(marker(p, "release")).open(QIODevice::WriteOnly | QIODevice::NewOnly);
        };
        auto *pool = QThreadPool::globalInstance();
        // Even on an assertion failure, destroy the session, unblock adb and drain its workers
        // before restoring PATH or removing either directory.
        const auto drain = qScopeGuard([&, threads = pool->maxThreadCount()] {
            release(port);
            release(next);
            pool->waitForDone();
            pool->setMaxThreadCount(threads);
            QCoreApplication::sendPostedEvents();
        });
        SessionOptions opts;
        opts.serial = QStringLiteral("device");
        auto session = std::make_unique<MirrorSession>(opts);
        QSignalSpy started(session.get(), &MirrorSession::started);
        session->startAsync();

        // Finish the listing and any create before delivering their results. With one worker
        // a second removal must stay queued while the first is blocked.
        QVERIFY(pool->waitForDone(20000));
        QVERIFY(QFile::exists(dir.filePath(QStringLiteral("listed"))));
        pool->setMaxThreadCount(1);
        QCoreApplication::sendPostedEvents();
        QCOMPARE(started.size(), 1);  // bring-up didn't wait for the sweep
        QVERIFY(!started.first().at(0).toBool());  // offline, or no usable local bind
        QFile removals(dir.filePath(QStringLiteral("removals")));
        if (locked || listExit != 0) {
            QVERIFY(release(port));  // don't stall on an unexpected removal
            QVERIFY(pool->waitForDone(20000));
            QCoreApplication::sendPostedEvents();
            QVERIFY(!removals.exists());
            QCOMPARE(canClaimTunnel(port), !locked);
            return;
        }

        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(marker(port, "started")), 10000);
        QVERIFY(!canClaimTunnel(port));
        if (destroySession) {
            session.reset();
            QVERIFY(!canClaimTunnel(port));
            QVERIFY(!QFile::exists(marker(next, "started")));
            QVERIFY(!canClaimTunnel(next));  // still queued
        }
        QVERIFY(release(port));
        if (destroySession) {
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(marker(next, "started")), 10000);
            QVERIFY(canClaimTunnel(port));
            QVERIFY(!canClaimTunnel(next));
            QVERIFY(release(next));
        }
        // No GUI event delivery between the worker finishing and the new claim.
        QVERIFY(pool->waitForDone(20000));
        QVERIFY(canClaimTunnel(port));
        QVERIFY(QFile::exists(marker(port, "finished")));
        if (destroySession) {
            QVERIFY(canClaimTunnel(next));
            QVERIFY(QFile::exists(marker(next, "finished")));
        }
        QVERIFY(removals.open(QIODevice::ReadOnly));
        const auto command = [](quint16 p) {
            return "-s device forward --remove tcp:" + QByteArray::number(p) + '\n';
        };
        QByteArray expected = command(port);
        if (destroySession) expected += command(next);
        QCOMPARE(removals.readAll(), expected);
    }

    void listAppsForwardLifetime_data() {
        QTest::addColumn<QString>("createError");
        QTest::addColumn<QString>("exchangeError");
        QTest::addColumn<bool>("missing");
        QTest::newRow("success") << QString() << QString() << false;
        QTest::newRow("refusal") << QString() << QStringLiteral("declined") << false;
        QTest::newRow("connect-failure") << QString() << QStringLiteral("no listener") << true;
        QTest::newRow("offline") << QStringLiteral("adb: error:\ndevice offline")
                                 << QString() << false;
        QTest::newRow("exhausted") << QStringLiteral("busy") << QString() << false;
    }

    void listAppsForwardLifetime() {
        QFETCH(QString, createError);
        QFETCH(QString, exchangeError);
        QFETCH(bool, missing);
        TunnelRuntime runtime;
        QVERIFY(runtime.init());
        const QString serial = QStringLiteral("s");
        const quint16 first = kTunnelPortFirst + 1, next = first + 1;
        // Skip a busy bind, fail the first create, then try the next port. Only these two bind.
        QList<quint16> probes;
        const auto checkProbe = [](quint16 port) {
            QVERIFY(canClaimTunnel(port));
            if (port > kTunnelPortFirst) QVERIFY(canClaimTunnel(port - 1));
        };
        const auto canBind = [&](quint16 port) {
            probes << port;
            checkProbe(port);
            return port == first || port == next;
        };
        const auto checkCommand = [&](const QStringList &argv, quint16 port, bool remove) {
            QCOMPARE(argv, adbAgentTunnelArgv(QStringLiteral("adb"), serial, port, remove));
            QVERIFY(!canClaimTunnel(port));
        };
        int creates = 0, exchanges = 0, removals = 0;
        const auto adbRun = [&](const QStringList &argv, QString &err) {
            if (argv.contains(QStringLiteral("--remove"))) {
                ++removals;
                checkCommand(argv, next, true);
                return true;
            }
            ++creates;
            checkCommand(argv, creates == 1 ? first : next, false);
            err = creates == 1 ? QStringLiteral("busy") : createError;
            return err.isEmpty();
        };
        const auto checkExchange = [&](quint16 port) {
            QCOMPARE(port, next);
            QCOMPARE(removals, 0);
            QVERIFY(!canClaimTunnel(port));
        };
        const auto exchange = [&](quint16 port, const detail::ListAppsFailure &fail) {
            ++exchanges;
            checkExchange(port);
            return exchangeError.isEmpty() || fail(exchangeError, missing);
        };

        bool absent = true;
        QString error;
        const bool ok = detail::listAppsWithForward(serial, &error, &absent, canBind, adbRun,
                                                   exchange);
        QCOMPARE(ok, createError.isEmpty() && exchangeError.isEmpty());
        QCOMPARE(absent, missing);
        QCOMPARE(creates, 2);
        QCOMPARE(exchanges, createError.isEmpty() ? 1 : 0);
        QCOMPARE(removals, exchanges);
        QVERIFY(canClaimTunnel(first));
        QVERIFY(canClaimTunnel(next));
        const bool exhausted = createError == QStringLiteral("busy");
        const quint16 last = exhausted ? kTunnelPortLast : next;
        QCOMPARE(probes.size(), last - kTunnelPortFirst + 1);
        for (int i = 0; i < probes.size(); ++i) QCOMPARE(probes[i], kTunnelPortFirst + i);
        if (exhausted)
            QCOMPARE(error, QStringLiteral("no usable tunnel port in %1..%2 for the agent")
                                .arg(kTunnelPortFirst).arg(kTunnelPortLast));
        else if (!createError.isEmpty())
            QCOMPARE(error, QStringLiteral("device s is not reachable over adb — %1")
                                .arg(createError));
        else
            QCOMPARE(error, exchangeError);
    }

    // The agent's socket name lives in two languages: the Java agent listens on SOCKET_NAME, the
    // client forwards to (and recognises forwards of) kAgentSocketName. They must be one name.
    void agentSocketNameMatchesAgentSource() {
        const QString path = sourcePath(QStringLiteral("agent/src/com/remora/agent/Main.java"));
        QFile f(path);
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(path + QStringLiteral(" cannot be read")));
        const QString src = QString::fromUtf8(f.readAll());
        static const QRegularExpression decl(QStringLiteral(
            "\\bstatic\\s+final\\s+String\\s+SOCKET_NAME\\s*=\\s*\"([^\"\\\\\\n]*)\"\\s*;"));
        QStringList names;
        for (auto it = decl.globalMatch(src); it.hasNext();) names << it.next().captured(1);
        QVERIFY2(names.size() == 1,
                 qPrintable(QStringLiteral("expected one SOCKET_NAME declaration in %1, found %2")
                                .arg(path)
                                .arg(names.size())));
        QCOMPARE(names.first(), QString::fromLatin1(kAgentSocketName));

        // The forward-list parser is built from the same constant: the exact name is a session's,
        // a longer name that contains it is not.
        const QString name = QString::fromLatin1(kAgentSocketName);
        const QString list = QStringLiteral("s tcp:27190 localabstract:") + name
                             + QStringLiteral("\ns tcp:27191 localabstract:") + name
                             + QStringLiteral("_2\ns tcp:27192 localabstract:x") + name
                             + QLatin1Char('\n');
        QCOMPARE(mirrorForwardPorts(list, QStringLiteral("s")), (QList<quint16>{27190}));
    }

    void agentHelloGolden() {
        QCOMPARE(agentHello(), hex("524d5241" "0003" "0000"));  // "RMRA", v3, flags 0

        const auto ok = parseAgentHello(hex("524d5241" "0003" "0003"));
        QVERIFY(ok.has_value());
        QCOMPARE(ok->version, quint16(3));
        QCOMPARE(ok->capabilities, quint16(3));
        QVERIFY(agentVersionRefusal(*ok).isEmpty());
        // Short reply: keep waiting, do not guess.
        QVERIFY(!parseAgentHello(hex("524d5241" "0003")).has_value());
        // Wrong magic is how the probe recognises something that is not an agent at all.
        QVERIFY(!parseAgentHello(QByteArray(kAgentHelloSize, '\0')).has_value());
    }

    // bd remora-c79i. Another version is an agent that speaks another format: refused, naming the
    // side to update — and never in the "no in-image agent" words, because there is one.
    void agentVersionRefusals() {
        const QString older = agentVersionRefusal({2, 0});
        QVERIFY(older.startsWith(QLatin1String(kAgentVersionRefusalPrefix)));
        QVERIFY(older.contains(QStringLiteral("v2")));
        QVERIFY(older.contains(QStringLiteral("rebuild the image")));
        const QString newer = agentVersionRefusal({4, 0});
        QVERIFY(newer.startsWith(QLatin1String(kAgentVersionRefusalPrefix)));
        QVERIFY(newer.contains(QStringLiteral("update Remora")));
    }

    void agentSessionRequestCutsAtU16() {
        const auto lenOf = [](const QByteArray &r) {
            return (int(uchar(r.at(2))) << 8) | int(uchar(r.at(3)));
        };
        // 100 lines of 1000 bytes each (999 + newline): 100000 bytes, past what a u16 can say.
        QStringList params;
        for (int i = 0; i < 100; ++i)
            params << QStringLiteral("k%1=").arg(i, 3, 10, QLatin1Char('0'))
                          + QString(994, QLatin1Char('x'));
        const QByteArray req = agentSessionRequest(SessionKind::Mirror, params);
        const int len = lenOf(req);
        QCOMPARE(len, req.size() - 4);
        QVERIFY(len <= 0xFFFF);
        QCOMPARE(len, 65 * 1000);  // whole lines only: a 66th would cross the limit
        QVERIFY(req.endsWith('\n'));
        int consumed = -1;
        QString error;
        const auto r = parseConnectionRequest(req, &consumed, &error);
        QVERIFY(r);
        QCOMPARE(consumed, req.size());
        QCOMPARE(r->options.size(), 65);
        // What is kept is the leading run of params, in order and unaltered.
        QCOMPARE(req.mid(4), (params.mid(0, 65).join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8());

        // A line that does not fit stops the block: a short line after it is not appended either,
        // so the agent sees a prefix of what was asked, never a gap in the middle.
        QStringList gap = params.mid(0, 65);
        gap << QStringLiteral("big=") + QString(2000, QLatin1Char('y')) << QStringLiteral("a=b");
        QCOMPARE(agentSessionRequest(SessionKind::Mirror, gap), req);

        // Exactly 0xFFFF bytes fits; one more byte does not, and the block is then empty.
        const QString fits = QStringLiteral("k=") + QString(0xFFFF - 3, QLatin1Char('z'));
        const QByteArray full = agentSessionRequest(SessionKind::Mirror, {fits});
        QCOMPARE(lenOf(full), 0xFFFF);
        QCOMPARE(full.size(), 4 + 0xFFFF);
        const QByteArray over =
            agentSessionRequest(SessionKind::Mirror, {fits + QLatin1Char('z')});
        QCOMPARE(over, hex("00" "01" "0000"));

        // The limit counts UTF-8 bytes, not characters: 'é' is two bytes.
        const QString wide = QStringLiteral("k=") + QString(40000, QChar(0x00e9));
        const QByteArray w = agentSessionRequest(SessionKind::Mirror,
                                                 {QStringLiteral("a=b"), wide});
        QCOMPARE(w, hex("00" "01" "0004" "613d620a"));
        consumed = -1;
        QVERIFY(parseConnectionRequest(w, &consumed, &error));
        QCOMPARE(consumed, w.size());
    }

    // bd remora-f0ez. The reader splits the block on line breaks, so a value carrying one would
    // arrive as an option of its own: the whole param is dropped, and only that param.
    void agentSessionRequestDropsLineBreaks() {
        const QString size = QStringLiteral("max_size=1920");
        const QByteArray clean = agentSessionRequest(SessionKind::Mirror, {size});
        QCOMPARE(clean, hex("00" "01" "000e") + "max_size=1920\n");

        for (const char *br : {"\n", "\r", "\r\n"}) {
            const QString b = QLatin1String(br);
            const QStringList broken{
                QStringLiteral("start_app=x") + b + QStringLiteral("video=false"),  // middle
                QStringLiteral("start_app=x") + b,                                  // end
                b + QStringLiteral("start_app=x"),                                  // start
                b + QStringLiteral("video=false"),
                QStringLiteral("start_app=") + b + b + QStringLiteral("video=false"),
                QStringLiteral("start_app") + b + QStringLiteral("video=false"),  // in the key
                b,
            };
            for (const QString &p : broken) {
                const QByteArray req = agentSessionRequest(SessionKind::Mirror, {p, size});
                int consumed = -1;
                QString error;
                const auto r = parseConnectionRequest(req, &consumed, &error);
                QVERIFY(r);
                QVERIFY(!r->options.contains(QStringLiteral("video")));
                QVERIFY(!r->options.contains(QStringLiteral("start_app")));
                QCOMPARE(r->options.value(QStringLiteral("max_size")), QStringLiteral("1920"));
                QCOMPARE(r->options.size(), 1);
                QCOMPARE(consumed, req.size());
                QCOMPARE(req, clean);
                // Its place in the list makes no difference, and alone it leaves an empty block.
                QCOMPARE(agentSessionRequest(SessionKind::Mirror, {size, p}), clean);
                QCOMPARE(agentSessionRequest(SessionKind::Mirror, {p}), hex("00" "01" "0000"));
            }
        }

        // The way a value gets here from the command line.
        ServerOptions o;
        o.audio = true;
        o.maxSize = 1920;
        o.videoCodec = QStringLiteral("h264\nvideo=false");
        o.videoEncoder = QStringLiteral("e\rvideo=false");
        o.newDisplay = QStringLiteral("800x600\r\nvideo=false");
        o.startApp = QStringLiteral("x\nvideo=false");
        o.extraParams << QStringLiteral("a=b\nvideo=false");
        QCOMPARE(agentSessionRequest(SessionKind::Mirror, agentSessionParams(o)), clean);

        // With the u16 limit: a dropped param never reaches the length check, so one too long for
        // the block does not stop it, and one that would fit takes no room from the next.
        const QString tooLong = QStringLiteral("start_app=") + QString(0x10000, QLatin1Char('x'));
        QCOMPARE(agentSessionRequest(SessionKind::Mirror, {tooLong, size}), hex("00" "01" "0000"));
        QCOMPARE(agentSessionRequest(SessionKind::Mirror,
                                     {tooLong + QStringLiteral("\nvideo=false"), size}),
                 clean);
        const QString fits = QStringLiteral("k=") + QString(0xFFFF - 3, QLatin1Char('z'));
        QCOMPARE(agentSessionRequest(SessionKind::Mirror,
                                     {QStringLiteral("start_app=x\nvideo=false"), fits}),
                 agentSessionRequest(SessionKind::Mirror, {fits}));
    }

    void agentSessionRequestGolden() {
        // role 0 (control), u8 kind, u16 length, then the "key=value\n" block — each line
        // NEWLINE-TERMINATED, so a one-param block ends with 0x0a too.
        QCOMPARE(agentSessionRequest(SessionKind::Mirror, {}), hex("00" "01" "0000"));
        QCOMPARE(agentSessionRequest(SessionKind::ListApps, {QStringLiteral("a=b")}),
                 hex("00" "04" "0004" "613d620a"));
        // role 1 (video), u32 session id. The role byte is what makes these two distinguishable:
        // without it, "attach video" and "kind=mirror" are both a leading 0x01 and one listener
        // cannot serve both.
        QCOMPARE(agentVideoAttach(42), hex("01" "0000002a"));
        QVERIFY(agentSessionRequest(SessionKind::Mirror, {}).at(0)
                != agentVideoAttach(1).at(0));
        // Audio is role 2 — same attach shape, so a session with no video never renumbers it
        // (bd remora-28ix.3.6).
        QCOMPARE(agentAudioAttach(42), hex("02" "0000002a"));
        QVERIFY(agentAudioAttach(1).at(0) != agentVideoAttach(1).at(0));
        QVERIFY(agentAudioAttach(1).at(0) != agentSessionRequest(SessionKind::Mirror, {}).at(0));

        ServerOptions o;
        o.videoCodec = QStringLiteral("h265");
        o.maxSize = 1920;
        o.startApp = QStringLiteral("?settings");
        o.extraParams << QStringLiteral("x=y");
        const QStringList p = agentSessionParams(o);
        // The option spellings Session.java parses, start_app among them: an app launch is part
        // of creating the session, not a control message. Nothing about launching a process —
        // a persistent agent has no scid and no tunnel direction to be told.
        QCOMPARE(p, (QStringList{"audio=false", "video_codec=h265", "max_size=1920",
                                 "start_app=?settings", "x=y"}));
        QVERIFY(!p.filter(QStringLiteral("scid")).size());
        QVERIFY(!p.filter(QStringLiteral("tunnel_forward")).size());
    }

    void agentSessionParamsAllFields() {
        // Every field set: the lines come in the order the agent is asked for them, extraParams
        // last and in their own order.
        ServerOptions o;
        o.audio = false;
        o.videoCompose = true;
        o.videoCodec = QStringLiteral("h265");
        o.videoEncoder = QStringLiteral("c2.remora.hevc.encoder");
        o.videoBitRate = 8000000;
        o.maxSize = 1920;
        o.maxFps = 60.0;
        o.newDisplay = QStringLiteral("1920x1080/160");
        o.startApp = QStringLiteral("+org.example.app");
        o.extraParams << QStringLiteral("x=y") << QStringLiteral("a=b");
        QCOMPARE(agentSessionParams(o),
                 (QStringList{"video=false", "video_compose=true", "audio=false",
                              "video_codec=h265", "video_encoder=c2.remora.hevc.encoder",
                              "video_bit_rate=8000000", "max_size=1920", "max_fps=60",
                              "new_display=1920x1080/160", "start_app=+org.example.app", "x=y",
                              "a=b"}));

        // Audio on drops audio=false and adds no line of its own; compose off drops both of
        // its lines.
        o.audio = true;
        o.videoCompose = false;
        QCOMPARE(agentSessionParams(o),
                 (QStringList{"video_codec=h265", "video_encoder=c2.remora.hevc.encoder",
                              "video_bit_rate=8000000", "max_size=1920", "max_fps=60",
                              "new_display=1920x1080/160", "start_app=+org.example.app", "x=y",
                              "a=b"}));

        // Nothing set: only audio=false (audio is opt-in), no empty key= lines.
        QCOMPARE(agentSessionParams(ServerOptions{}), (QStringList{"audio=false"}));

        // Compose alone, with audio on: exactly the pair.
        ServerOptions c;
        c.audio = true;
        c.videoCompose = true;
        QCOMPARE(agentSessionParams(c), (QStringList{"video=false", "video_compose=true"}));
    }

    // The reader the resolver and the client share (bd remora-kb6c).
    void videoBitRateText() {
        const QList<std::pair<QString, int>> readable{
            {QStringLiteral("8M"), 8000000},        {QStringLiteral(" 8M "), 8000000},
            {QStringLiteral("8m"), 8000000},        {QStringLiteral("8000K"), 8000000},
            {QStringLiteral("800k"), 800000},       {QStringLiteral("2.5M"), 2500000},
            {QStringLiteral("2500000"), 2500000},   {QStringLiteral("30M"), 30000000},
            {QStringLiteral("8M\n"), 8000000},      {QStringLiteral("1"), 1},
            {QStringLiteral("0.001K"), 1},          {QStringLiteral("2147M"), 2147000000},
            {QStringLiteral("2147483647"), 2147483647}};
        for (const auto &[text, rate] : readable) {
            const std::optional<int> read = parseVideoBitRate(text);
            QVERIFY2(read, qPrintable(text));
            QCOMPARE(*read, rate);
        }

        const QStringList unreadable{
            // Not a number with at most one unit.
            QStringLiteral("30Mbps"), QStringLiteral("30 Mbit"), QStringLiteral("2,5M"),
            QStringLiteral("2,500K"), QStringLiteral("fast"), QStringLiteral("30MM"),
            QStringLiteral("30KM"), QStringLiteral("30G"), QStringLiteral("8M\n9M"),
            // Blank, or a unit on its own.
            QString(), QStringLiteral(""), QStringLiteral("  "), QStringLiteral("\t\n"),
            QStringLiteral("M"), QStringLiteral(" k "),
            // Zero, negative, and positive but under one bit per second.
            QStringLiteral("0"), QStringLiteral("0M"), QStringLiteral("-0"), QStringLiteral("-5M"),
            QStringLiteral("0.0001K"), QStringLiteral("0.9"),
            // Not finite.
            QStringLiteral("nan"), QStringLiteral("NaNM"), QStringLiteral("inf"),
            QStringLiteral("-inf"), QStringLiteral("infM"), QStringLiteral("1e400"),
            QStringLiteral("1e308M"),
            // Above the int range.
            QStringLiteral("3000M"), QStringLiteral("2148M"), QStringLiteral("2147483648")};
        for (const QString &text : unreadable)
            QVERIFY2(!parseVideoBitRate(text), qPrintable(text));
    }

    void agentSessionParamsNewDisplay() {
        ServerOptions o;
        o.audio = true;
        // Unset: no new_display line at all (mirror display 0).
        QCOMPARE(agentSessionParams(o), QStringList{});
        // "auto" and empty-but-set both ask for an agent-chosen size: the bare key.
        o.newDisplay = QStringLiteral("auto");
        QCOMPARE(agentSessionParams(o), (QStringList{"new_display="}));
        o.newDisplay = QString();
        QCOMPARE(agentSessionParams(o), (QStringList{"new_display="}));
        // An explicit size passes through whole, with or without the dpi.
        o.newDisplay = QStringLiteral("1920x1080/160");
        QCOMPARE(agentSessionParams(o), (QStringList{"new_display=1920x1080/160"}));
        o.newDisplay = QStringLiteral("1280x720");
        QCOMPARE(agentSessionParams(o), (QStringList{"new_display=1280x720"}));
    }

    void agentSessionParamsMaxFps() {
        // QString::arg(double) decides the form: an integral rate prints without a fraction, a
        // fractional one with it.
        ServerOptions o;
        o.audio = true;
        o.maxFps = 60.0;
        QCOMPARE(agentSessionParams(o), (QStringList{"max_fps=60"}));
        o.maxFps = 59.94;
        QCOMPARE(agentSessionParams(o), (QStringList{"max_fps=59.94"}));
        o.maxFps = 30.0;
        QCOMPARE(agentSessionParams(o), (QStringList{"max_fps=30"}));
    }

    // The agent's reading of a session request, from bytes written by hand: role 0, u8 kind, u16
    // length, then the option lines. Parsing only our own writer's output would let both drift.
    void connectionRequestRefusesKindZero() {
        // Kinds start at 1. The request is whole, so waiting for more would leave it hanging.
        int consumed = -1;
        QString error;
        QVERIFY(!parseConnectionRequest(hex("00" "00" "0000"), &consumed, &error));
        QCOMPARE(error, QStringLiteral("unknown session kind 0"));
    }

    void connectionRequestWaitsForItsHeader() {
        // A header cut anywhere is an incomplete request, not a bad one: an error here would make
        // the agent drop a client whose first bytes arrived split.
        const QByteArray req = hex("00" "01" "0004" "613d620a");
        for (int n = 1; n <= 3; ++n) {
            int consumed = -1;
            QString error;
            const auto r = parseConnectionRequest(req.left(n), &consumed, &error);
            QVERIFY2(!r, qPrintable(QStringLiteral("%1 bytes were accepted").arg(n)));
            QVERIFY2(error.isEmpty(), qPrintable(QStringLiteral("%1 bytes: %2").arg(n).arg(error)));
        }
        // The same request whole is accepted, so what was missing above is only the rest of it.
        int consumed = -1;
        QString error;
        QVERIFY(parseConnectionRequest(req, &consumed, &error));
        QCOMPARE(consumed, 8);
    }

    void connectionRequestSkipsLinesWithoutAKey() {
        // No '=' at all, then nothing before it: neither names an option, and neither stops the
        // line after them from being read.
        int consumed = -1;
        QString error;
        const auto r = parseConnectionRequest(
            hex("00" "01" "0016") + "bare\n=1\nmax_size=1920\n", &consumed, &error);
        QVERIFY(r);
        QCOMPARE(r->options, (QHash<QString, QString>{{"max_size", "1920"}}));
        QCOMPARE(consumed, 26);  // the skipped lines' bytes are still the request's
    }

    void connectionRequestKeepsARepeatedKeysLastValue() {
        int consumed = -1;
        QString error;
        const auto r = parseConnectionRequest(
            hex("00" "01" "001c") + "max_size=1920\nmax_size=1280\n", &consumed, &error);
        QVERIFY(r);
        QCOMPARE(r->options, (QHash<QString, QString>{{"max_size", "1280"}}));
        QCOMPARE(consumed, 32);
    }

    void connectionRequestWithAnEmptyBlock() {
        // Four bytes are a whole request when the length is zero.
        int consumed = -1;
        QString error;
        const auto r = parseConnectionRequest(hex("00" "01" "0000"), &consumed, &error);
        QVERIFY(r);
        QCOMPARE(r->kind, SessionKind::Mirror);
        QVERIFY(r->options.isEmpty());
        QCOMPARE(consumed, 4);

        // What follows is the control stream's, even when it reads like an option line.
        consumed = -1;
        error.clear();
        const auto tail =
            parseConnectionRequest(hex("00" "01" "0000" "613d620a"), &consumed, &error);
        QVERIFY(tail);
        QVERIFY(tail->options.isEmpty());
        QCOMPARE(consumed, 4);
    }

    void autoNewDisplayReachesTheAgentAsAnEmptyValue() {
        // "Any size you like" is the key with nothing after the '=': the agent has to see the key,
        // and must not see the word "auto", which is no size.
        ServerOptions o;
        o.newDisplay = QStringLiteral("auto");
        const QByteArray req = agentSessionRequest(SessionKind::NewDisplay, agentSessionParams(o));
        int consumed = -1;
        QString error;
        const auto r = parseConnectionRequest(req, &consumed, &error);
        QVERIFY(r);
        QCOMPARE(r->kind, SessionKind::NewDisplay);
        QVERIFY(r->options.contains(QStringLiteral("new_display")));
        QCOMPARE(r->options.value(QStringLiteral("new_display")), QString());
        QCOMPARE(consumed, req.size());
    }

    void agentSessionReplyParsing() {
        int consumed = 0;
        const auto ok = parseSessionReply(hex("00" "0000002a"), &consumed);
        QVERIFY(ok.has_value());
        QCOMPARE(ok->status, quint8(0));
        QCOMPARE(ok->sessionId, quint32(42));
        QCOMPARE(consumed, 5);  // success carries no reason: the control stream starts at byte 5

        // A failure's u16-prefixed reason must arrive whole before the reply is complete.
        QVERIFY(!parseSessionReply(hex("01" "00000000" "0002" "6e"), &consumed).has_value());
        const auto bad = parseSessionReply(hex("01" "00000000" "0002" "6e6f"), &consumed);
        QVERIFY(bad.has_value());
        QCOMPARE(bad->status, quint8(1));
        QCOMPARE(bad->reason, QStringLiteral("no"));
        QCOMPARE(consumed, 9);
        QVERIFY(!parseSessionReply(hex("00" "000000"), nullptr).has_value());

        // More follows the reply on the wire (a listing, the control stream): consumed is the
        // reply's own length, never the buffer's.
        consumed = 0;
        const auto okTail = parseSessionReply(hex("00" "0000002a" "00000003"), &consumed);
        QVERIFY(okTail.has_value());
        QCOMPARE(okTail->sessionId, quint32(42));
        QCOMPARE(consumed, 5);
        consumed = 0;
        const auto badTail = parseSessionReply(hex("01" "00000000" "0002" "6e6f" "ff"), &consumed);
        QVERIFY(badTail.has_value());
        QCOMPARE(badTail->reason, QStringLiteral("no"));
        QCOMPARE(consumed, 9);

        // A failure whose u16 reason length has not fully arrived is not a reply yet.
        QVERIFY(!parseSessionReply(hex("01" "00000000"), nullptr).has_value());
        QVERIFY(!parseSessionReply(hex("01" "00000000" "00"), nullptr).has_value());

        // A zero-length reason is a valid prefix: the refusal is complete at byte 7, with or
        // without more on the wire behind it.
        consumed = 0;
        const auto bare = parseSessionReply(hex("01" "00000000" "0000"), &consumed);
        QVERIFY(bare.has_value());
        QCOMPARE(bare->status, quint8(1));
        QVERIFY(bare->reason.isEmpty());
        QCOMPARE(consumed, 7);
        consumed = 0;
        const auto bareTail = parseSessionReply(hex("01" "00000000" "0000" "00000001"), &consumed);
        QVERIFY(bareTail.has_value());
        QCOMPARE(bareTail->status, quint8(1));
        QVERIFY(bareTail->reason.isEmpty());
        QCOMPARE(consumed, 7);
    }

    void agentTunnelArgvGolden() {
        // Forward only — the agent listens, so the client always dials in.
        QCOMPARE(adbAgentTunnelArgv("adb", "127.0.0.1:5555", 27183, false),
                 (QStringList{"adb", "-s", "127.0.0.1:5555", "forward", "--no-rebind",
                              "tcp:27183", "localabstract:remora_agent"}));
        QCOMPARE(adbAgentTunnelArgv("adb", "127.0.0.1:5555", 27183, true),
                 (QStringList{"adb", "-s", "127.0.0.1:5555", "forward", "--remove", "tcp:27183"}));
    }

    void agentTunnelArgvCollision() {
        for (const QString &serial : {QStringLiteral("device1"), QStringLiteral("device10")}) {
            QCOMPARE(adbAgentTunnelArgv("adb", serial, 27199, false),
                     (QStringList{"adb", "-s", serial, "forward", "--no-rebind", "tcp:27199",
                                  "localabstract:remora_agent"}));
            QCOMPARE(adbAgentTunnelArgv("adb", serial, 27199, true),
                     (QStringList{"adb", "-s", serial, "forward", "--remove", "tcp:27199"}));
        }
    }

    void inputKeymap() {
        QCOMPARE(androidKeycode(Qt::Key_A).value(), 29);
        QCOMPARE(androidKeycode(Qt::Key_Z).value(), 54);
        QCOMPARE(androidKeycode(Qt::Key_0).value(), 7);
        QCOMPARE(androidKeycode(Qt::Key_9).value(), 16);
        QCOMPARE(androidKeycode(Qt::Key_F1).value(), 131);
        QCOMPARE(androidKeycode(Qt::Key_F12).value(), 142);
        QCOMPARE(androidKeycode(Qt::Key_Return).value(), 66);
        QCOMPARE(androidKeycode(Qt::Key_Backspace).value(), 67);
        QCOMPARE(androidKeycode(Qt::Key_Escape).value(), 111);
        QCOMPARE(androidKeycode(Qt::Key_Tab).value(), 61);
        QCOMPARE(androidKeycode(Qt::Key_Backtab).value(), 61);
        QCOMPARE(androidKeycode(Qt::Key_Enter).value(), 66);
        QCOMPARE(androidKeycode(Qt::Key_Insert).value(), 124);
        QCOMPARE(androidKeycode(Qt::Key_Delete).value(), 112);
        QCOMPARE(androidKeycode(Qt::Key_Home).value(), 122);
        QCOMPARE(androidKeycode(Qt::Key_End).value(), 123);
        QCOMPARE(androidKeycode(Qt::Key_Left).value(), 21);
        QCOMPARE(androidKeycode(Qt::Key_Up).value(), 19);
        QCOMPARE(androidKeycode(Qt::Key_Right).value(), 22);
        QCOMPARE(androidKeycode(Qt::Key_Down).value(), 20);
        QCOMPARE(androidKeycode(Qt::Key_PageUp).value(), 92);
        QCOMPARE(androidKeycode(Qt::Key_PageDown).value(), 93);
        QCOMPARE(androidKeycode(Qt::Key_Space).value(), 62);
        QVERIFY(!androidKeycode(Qt::Key_CapsLock).has_value());
        QVERIFY(!androidKeycode(Qt::Key_F13).has_value());
    }

    // mouse_bind is a POSITIONAL string: a wrong length or an unknown character silently rebinds
    // or disarms a button, so parsing refuses rather than guessing (bd remora-28ix.3.3).
    void mouseBindParsing() {
        const auto def = defaultMouseBindings();
        QCOMPARE(def.at(kSlotRight, false), BindAction::Back);
        QCOMPARE(def.at(kSlotMiddle, false), BindAction::Home);
        QCOMPARE(def.at(kSlotSide4, false), BindAction::AppSwitch);
        QCOMPARE(def.at(kSlotSide5, false), BindAction::Notifications);
        // The shifted half of the default passes every click through untouched.
        for (int s = kSlotRight; s < kSlotCount; ++s)
            QCOMPARE(def.at(s, true), BindAction::PassThrough);

        // The real profile this landed for: right = Recents and the 4th button = Back, i.e. the
        // default's two swapped.
        const auto swapped = parseMouseBind(QStringLiteral("shbn:++++"));
        QVERIFY(swapped.has_value());
        QCOMPARE(swapped->at(kSlotRight, false), BindAction::AppSwitch);
        QCOMPARE(swapped->at(kSlotSide4, false), BindAction::Back);

        const auto ignoring = parseMouseBind(QStringLiteral("-b-h:n-s-"));
        QVERIFY(ignoring.has_value());
        QCOMPARE(ignoring->at(kSlotRight, false), BindAction::Ignore);
        QCOMPARE(ignoring->at(kSlotMiddle, false), BindAction::Back);
        QCOMPARE(ignoring->at(kSlotRight, true), BindAction::Notifications);

        QVERIFY(!parseMouseBind(QStringLiteral("bhsn")).has_value());        // no shifted half
        QVERIFY(!parseMouseBind(QStringLiteral("bhs:++++")).has_value());    // short vector
        QVERIFY(!parseMouseBind(QStringLiteral("bhsnn:++++")).has_value());  // long vector
        QVERIFY(!parseMouseBind(QStringLiteral("bhsx:++++")).has_value());   // unknown action
        QVERIFY(!parseMouseBind(QStringLiteral("BHSN:++++")).has_value());   // case is not folded
        QVERIFY(!parseMouseBind(QString()).has_value());
    }

    // Each bindable button forwards as its own MotionEvent.BUTTON_*, which is also what tells the
    // device a real mouse from a finger.
    void mouseSlotButtons() {
        QCOMPARE(slotButton(kSlotRight), kButtonSecondary);
        QCOMPARE(slotButton(kSlotMiddle), kButtonTertiary);
        QCOMPARE(slotButton(kSlotSide4), kButtonBack);
        QCOMPARE(slotButton(kSlotSide5), kButtonForward);
    }

    // key_bind spells keys the SDL way. The card and the client share this table precisely so a
    // capturable key is an honoured key (bd remora-28ix.2.6).
    void sdlKeyNames() {
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("Escape")).value(), int(Qt::Key_Escape));
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("escape")).value(), int(Qt::Key_Escape));
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("Esc")).value(), int(Qt::Key_Escape));
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("F12")).value(), int(Qt::Key_F12));
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("a")).value(), int(Qt::Key_A));
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("7")).value(), int(Qt::Key_7));
        QCOMPARE(qtKeyFromSdlName(QStringLiteral("PageDown")).value(), int(Qt::Key_PageDown));
        QVERIFY(!qtKeyFromSdlName(QStringLiteral("NoSuchKey")).has_value());
        QVERIFY(!qtKeyFromSdlName(QStringLiteral("F99")).has_value());
        QVERIFY(!qtKeyFromSdlName(QString()).has_value());

        // Round-trip: the canonical spelling is what gets written back.
        QCOMPARE(sdlKeyName(Qt::Key_Escape), QStringLiteral("Escape"));
        QCOMPARE(sdlKeyName(Qt::Key_Print), QStringLiteral("PrintScreen"));
        QCOMPARE(sdlKeyName(Qt::Key_Menu), QStringLiteral("Application"));
        QCOMPARE(sdlKeyName(Qt::Key_F5), QStringLiteral("F5"));
        QCOMPARE(sdlKeyName(Qt::Key_A), QStringLiteral("A"));
        QVERIFY(sdlKeyName(Qt::Key_Shift).isEmpty());
        for (int k : {int(Qt::Key_Escape), int(Qt::Key_F1), int(Qt::Key_A), int(Qt::Key_0),
                      int(Qt::Key_PageUp), int(Qt::Key_Menu)})
            QCOMPARE(qtKeyFromSdlName(sdlKeyName(k)).value(), k);
    }

    void keyBindParsing() {
        // The live profile's binding: Escape goes Back.
        const auto esc = parseKeyBind(QStringLiteral("Escape:b"));
        QVERIFY(esc.has_value());
        QCOMPARE(esc->value(Qt::Key_Escape), BindAction::Back);

        const auto many = parseKeyBind(QStringLiteral("F1:b,F2:h,F3:s,F4:n"));
        QVERIFY(many.has_value());
        QCOMPARE(many->size(), 4);
        QCOMPARE(many->value(Qt::Key_F3), BindAction::AppSwitch);
        QCOMPARE(many->value(Qt::Key_F4), BindAction::Notifications);

        QVERIFY(parseKeyBind(QString())->isEmpty());  // no bindings is valid, not an error
        QVERIFY(!parseKeyBind(QStringLiteral("Escape")).has_value());     // no action
        QVERIFY(!parseKeyBind(QStringLiteral("Escape:")).has_value());    // empty action
        QVERIFY(!parseKeyBind(QStringLiteral("Nope:b")).has_value());     // unknown key
        QVERIFY(!parseKeyBind(QStringLiteral("Escape:x")).has_value());   // unknown action
        // '+'/'-' describe what to do with a CLICK; they cannot mean anything for a key.
        QVERIFY(!parseKeyBind(QStringLiteral("Escape:+")).has_value());
        QVERIFY(!parseKeyBind(QStringLiteral("Escape:-")).has_value());
    }

    void shortcutModParsing() {
        // Unset = lalt,lsuper (Alt or Super), which is what the built-in Alt+D/Alt+F already used.
        const auto def = parseShortcutMod(QString());
        QVERIFY(def.has_value());
        QVERIFY(def->contains(Qt::AltModifier));
        QVERIFY(def->contains(Qt::MetaModifier));

        const auto combo = parseShortcutMod(QStringLiteral("lctrl+lalt"));
        QVERIFY(combo.has_value());
        QCOMPARE(combo->size(), 1);
        QCOMPARE(combo->first(), Qt::ControlModifier | Qt::AltModifier);

        const auto alts = parseShortcutMod(QStringLiteral("lctrl,lsuper"));
        QCOMPARE(alts->size(), 2);

        // Qt cannot tell left from right, so the two sides collapse to one alternative rather
        // than arming a duplicate.
        QCOMPARE(parseShortcutMod(QStringLiteral("lalt,ralt"))->size(), 1);

        QVERIFY(!parseShortcutMod(QStringLiteral("shift")).has_value());  // never a shortcut mod
        QVERIFY(!parseShortcutMod(QStringLiteral("lmeta")).has_value());  // super is lsuper

        const auto empty = parseShortcutMod(QStringLiteral(""));
        QVERIFY(empty.has_value());
        QCOMPARE(*empty, (QList<Qt::KeyboardModifiers>{Qt::AltModifier, Qt::MetaModifier}));
        const auto blank = parseShortcutMod(QStringLiteral(" \t\n"));
        QVERIFY(blank.has_value());
        QCOMPARE(*blank, *empty);

        const auto spaced = parseShortcutMod(QStringLiteral(" LCTRL + RALT , RSUPER "));
        QVERIFY(spaced.has_value());
        QCOMPARE(*spaced, (QList<Qt::KeyboardModifiers>{
            Qt::ControlModifier | Qt::AltModifier, Qt::MetaModifier}));

        for (const QString &invalid : {
                 QStringLiteral(","), QStringLiteral("+"), QStringLiteral(",+,"),
                 QStringLiteral(",lalt"), QStringLiteral("lalt,"),
                 QStringLiteral("+lalt"), QStringLiteral("lalt+"),
                 QStringLiteral("lctrl++lalt"), QStringLiteral("lctrl,,lsuper"),
                 QStringLiteral("lalt, ,lsuper"), QStringLiteral("lctrl+ +lalt"),
                 QStringLiteral("lal\nt"), QStringLiteral("laltitude")}) {
            QVERIFY2(!parseShortcutMod(invalid).has_value(), qPrintable(invalid));
        }
    }

    void chordActions() {
        QCOMPARE(chordAction(Qt::Key_B).value(), BindAction::Back);
        QCOMPARE(chordAction(Qt::Key_H).value(), BindAction::Home);
        QCOMPARE(chordAction(Qt::Key_S).value(), BindAction::AppSwitch);
        QCOMPARE(chordAction(Qt::Key_N).value(), BindAction::Notifications);
        QVERIFY(!chordAction(Qt::Key_D).has_value());  // Alt+D is the client's own chord
        QVERIFY(!chordAction(Qt::Key_F).has_value());
    }

    void inputMetaState() {
        QCOMPARE(androidMetaState(Qt::NoModifier), 0);
        QCOMPARE(androidMetaState(Qt::ShiftModifier), 0x41);
        QCOMPARE(androidMetaState(Qt::ControlModifier), 0x3000);
        QCOMPARE(androidMetaState(Qt::ShiftModifier | Qt::AltModifier), 0x41 | 0x12);
        QCOMPARE(androidMetaState(Qt::MetaModifier), 0x30000);
        QCOMPARE(androidMetaState(Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier |
                                  Qt::MetaModifier),
                 0x33053);
        QCOMPARE(androidMetaState(Qt::KeypadModifier), 0);
        QCOMPARE(androidMetaState(Qt::GroupSwitchModifier), 0);
        QCOMPARE(androidMetaState(Qt::ShiftModifier | Qt::KeypadModifier), 0x41);
        QCOMPARE(androidMetaState(Qt::ControlModifier | Qt::GroupSwitchModifier), 0x3000);
    }

    void coordinateMapping() {
        // Stretched fit: both axes scale independently; results clamp inside the frame.
        QCOMPARE(mapToVideo({0, 0}, {800, 600}, {1920, 1080}), QPoint(0, 0));
        QCOMPARE(mapToVideo({400, 300}, {800, 600}, {1920, 1080}), QPoint(960, 540));
        QCOMPARE(mapToVideo({800, 600}, {800, 600}, {1920, 1080}), QPoint(1919, 1079));
        QCOMPARE(mapToVideo({-5, -5}, {800, 600}, {1920, 1080}), QPoint(0, 0));
        QCOMPARE(mapToVideo({10, 10}, {0, 0}, {1920, 1080}), QPoint(0, 0));  // degenerate widget

        constexpr int max = std::numeric_limits<int>::max();
        constexpr int min = std::numeric_limits<int>::min();
        QCOMPARE(mapToVideo({max, min}, {2, 2}, {1920, 1080}), QPoint(1919, 0));
        QCOMPARE(mapToVideo({min, max}, {2, 2}, {1920, 1080}), QPoint(0, 1079));
        QCOMPARE(mapToVideo({min + 1, min + 1}, {2, 2}, {1920, 1080}), QPoint(0, 0));
    }


    // bd remora-7oih.2 — the splash reads bootanimation.zip itself instead of forking unzip. An
    // entry's bytes are where its LOCAL header says, sizes come from the directory (a streamed
    // entry's local sizes are zero), a trailing comment does not hide the end record, and a
    // compressed entry is reported by method rather than handed out as if it were the data.
    void zipIndexReadsStoredEntries() {
        const QByteArray zip = buildZip(
            {{"desc.txt", "1080 360 60\nc 1 0 part0\n"},
             {"part0/", ""},
             {"part0/00000.png", QByteArray("\x89PNG\0\xff", 6)},
             {"part1/big.png", QByteArray(70000, 'x'), 8}},
            /*streamed=*/true, "a comment after the end record");
        const ZipIndex idx = indexZip(zip);
        QVERIFY2(idx.error.isEmpty(), qPrintable(idx.error));
        QCOMPARE(idx.entries.size(), 4);
        const auto bytes = [&](const ZipEntry &e) { return zip.mid(e.offset, e.size); };
        QCOMPARE(idx.entries[0].name, QStringLiteral("desc.txt"));
        QCOMPARE(bytes(idx.entries[0]), QByteArray("1080 360 60\nc 1 0 part0\n"));
        QCOMPARE(idx.entries[1].name, QStringLiteral("part0/"));
        QCOMPARE(bytes(idx.entries[2]), QByteArray("\x89PNG\0\xff", 6));
        QCOMPARE(idx.entries[2].method, quint16(0));
        QCOMPARE(idx.entries[3].method, quint16(8));
        QCOMPARE(idx.entries[3].size, qint64(70000));
        // an encrypted entry is never "stored", whatever method it claims
        QCOMPARE(indexZip(buildZip({{"x", "y", 0, 0x1}})).entries.value(0).method, quint16(0xFFFF));
    }

    void zipIndexChecksEndRecordCommentLength() {
        const QByteArray desc = "1080 360 60\nc 1 0 part0\n";
        const QByteArray emptyEnd = buildZip({});
        QCOMPARE(emptyEnd.size(), 22);
        const ZipIndex empty = indexZip(emptyEnd);
        QVERIFY2(empty.error.isEmpty(), qPrintable(empty.error));
        QVERIFY(empty.entries.isEmpty());
        QByteArray overlongEnd = emptyEnd;
        overlongEnd[20] = '\x01';  // Claims one comment byte beyond the archive.
        QByteArray outOfRangeEnd = emptyEnd;
        outOfRangeEnd[8] = outOfRangeEnd[10] = '\x01';
        outOfRangeEnd[12] = '\x2e';  // One fixed central directory header.
        outOfRangeEnd[19] = '\x01';  // Directory offset beyond the archive.
        QByteArray wrongDirectoryEnd = outOfRangeEnd;
        wrongDirectoryEnd[19] = '\0';  // Points to the local header instead.

        for (const QByteArray &comment : {QByteArray("ordinary comment"), emptyEnd, outOfRangeEnd,
                                          wrongDirectoryEnd, overlongEnd, overlongEnd + "\nextra",
                                          QByteArray(0xFFFF, 'x')}) {
            QByteArray zip = buildZip({{"desc.txt", desc}, {"part0/00000.png", "png"}},
                                      false, comment);
            const ZipIndex idx = indexZip(zip);
            QVERIFY2(idx.error.isEmpty(), qPrintable(idx.error));
            QCOMPARE(idx.entries.size(), 2);
            const ZipEntry &entry = idx.entries[0];
            QCOMPARE(entry.name, QStringLiteral("desc.txt"));
            QCOMPARE(entry.method, quint16(0));
            QCOMPARE(zip.mid(entry.offset, entry.size), desc);
            QCOMPARE(idx.entries[1].name, QStringLiteral("part0/00000.png"));
            QCOMPARE(zip.mid(idx.entries[1].offset, idx.entries[1].size), QByteArray("png"));

            zip.insert(zip.size() - 22 - comment.size(), "gap");
            const ZipIndex withGap = indexZip(zip);
            QVERIFY2(withGap.error.isEmpty(), qPrintable(withGap.error));
            QCOMPARE(withGap.entries.size(), idx.entries.size());
            for (qsizetype i = 0; i < idx.entries.size(); ++i) {
                QCOMPARE(withGap.entries[i].name, idx.entries[i].name);
                QCOMPARE(withGap.entries[i].offset, idx.entries[i].offset);
                QCOMPARE(withGap.entries[i].size, idx.entries[i].size);
                QCOMPARE(withGap.entries[i].method, idx.entries[i].method);
            }
        }

        QByteArray truncated = buildZip({{"desc.txt", desc}}, false, "ordinary comment");
        truncated.chop(1);
        const ZipIndex idx = indexZip(truncated);
        QVERIFY(!idx.error.isEmpty());
        QVERIFY(idx.entries.isEmpty());
    }

    // A truncated pull or a stray file must fail as an error, not read past the end.
    void zipIndexRefusesDamage() {
        const QByteArray zip = buildZip({{"desc.txt", "1080 360 60\n"}, {"a.png", "png"}});
        QVERIFY(!indexZip(QByteArray()).error.isEmpty());
        QVERIFY(!indexZip(QByteArray("PK not really a zip")).error.isEmpty());
        for (int cut : {1, 10, 23, int(zip.size() / 2)})
            QVERIFY2(!indexZip(zip.left(zip.size() - cut)).error.isEmpty(), qPrintable(QString::number(cut)));
        QByteArray badLocal = zip;
        badLocal[0] = 'X';  // the first local header's signature
        QVERIFY(!indexZip(badLocal).error.isEmpty());
        QVERIFY(indexZip(badLocal).entries.isEmpty());
    }

    void zipIndexBoundsEntriesByDirectorySize_data() {
        QTest::addColumn<bool>("twoEntries");
        QTest::addColumn<int>("lastEntryBytes");

        QTest::newRow("first-header") << false << 45;
        QTest::newRow("first-name") << false << 47;
        QTest::newRow("second-header") << true << 45;
        QTest::newRow("second-name") << true << 47;
    }

    void zipIndexBoundsEntriesByDirectorySize() {
        QFETCH(bool, twoEntries);
        QFETCH(int, lastEntryBytes);

        QList<ZipFile> files = {{"desc.txt", "1080 360 60\n"}};
        if (twoEntries) files.append(ZipFile{"a.png", "png"});
        QByteArray zip = buildZip(files);
        constexpr int headerSize = 46;
        const int precedingBytes = twoEntries ? headerSize + int(files.first().name.size()) : 0;
        QByteArray declaredSize;
        put(declaredSize, precedingBytes + lastEntryBytes, 4);
        zip.replace(zip.size() - 22 + 12, 4, declaredSize);

        const ZipIndex idx = indexZip(zip);
        QVERIFY(!idx.error.isEmpty());
        QVERIFY(idx.entries.isEmpty());
    }

    void zipEntryNamesStayInside() {
        for (const char *ok : {"desc.txt", "part0/", "part0/00001.png", "a..b/c"})
            QVERIFY2(zipEntryNameIsSafe(QString::fromLatin1(ok)), ok);
        for (const char *bad : {"", "/etc/passwd", "../x", "part0/../../x", "..", "a\\b",
                                "C:/x", "a.png:stream"})
            QVERIFY2(!zipEntryNameIsSafe(QString::fromLatin1(bad)), bad);
    }

    void bootAnimSearchPathOrder() {
        // The first path present wins.
        const QStringList expected{
            QStringLiteral("/product/media/bootanimation.zip"),
            QStringLiteral("/oem/media/bootanimation.zip"),
            QStringLiteral("/system/media/bootanimation.zip"),
            QStringLiteral("/system/product/media/bootanimation.zip"),
            QStringLiteral("/data/local/bootanimation.zip"),
        };
        QCOMPARE(bootAnimSearchPaths(), expected);
    }

    void bootAnimDescParsing() {
        const auto d = parseBootAnimDesc(QStringLiteral(
            "3760 1992 30\n"
            "c 1 0 part0\n"
            "p 0 15 part1\n"
            "# vendor extension line, ignored\n"
            "f 2 0 part2 extra tokens\n"));
        QVERIFY(d.valid());
        QCOMPARE(d.width, 3760);
        QCOMPARE(d.fps, 30.0);
        QCOMPARE(d.parts.size(), 3);
        QCOMPARE(d.parts[0].type, QChar('c'));
        QCOMPARE(d.parts[1].count, 0);   // 0 = loop forever
        QCOMPARE(d.parts[1].pause, 15);
        QCOMPARE(d.parts[1].dir, QStringLiteral("part1"));
        QVERIFY(!parseBootAnimDesc(QStringLiteral("garbage")).valid());
    }

    void bootAnimDescInvalidPart_data() {
        QTest::addColumn<QString>("part");
        QTest::newRow("nonnumeric-count") << QStringLiteral("p invalid 0 damaged\n");
        QTest::newRow("overflowing-count") << QStringLiteral("p 2147483648 0 damaged\n");
        QTest::newRow("negative-count") << QStringLiteral("p -1 0 damaged\n");
        QTest::newRow("nonnumeric-pause") << QStringLiteral("p 1 invalid damaged\n");
        QTest::newRow("overflowing-pause") << QStringLiteral("p 1 2147483648 damaged\n");
        QTest::newRow("negative-pause") << QStringLiteral("p 1 -1 damaged\n");
        QTest::newRow("short-part") << QStringLiteral("p 1 0\n");
        QTest::newRow("missing-count") << QStringLiteral("p  0 damaged\n");
        QTest::newRow("missing-pause") << QStringLiteral("p 1  damaged\n");
        QTest::newRow("count-suffix") << QStringLiteral("p 1extra 0 damaged\n");
        QTest::newRow("pause-suffix") << QStringLiteral("p 1 0extra damaged\n");
        QTest::newRow("split-count") << QStringLiteral("p 1\n2 0 damaged\n");
        QTest::newRow("split-pause") << QStringLiteral("p 1 0\n2 damaged\n");
    }

    void bootAnimDescInvalidPart() {
        QFETCH(QString, part);
        const QString header = QStringLiteral("1080 360 60\n");
        const auto invalid = parseBootAnimDesc(header + part);
        QVERIFY(!invalid.valid());
        QVERIFY(invalid.parts.isEmpty());

        const auto mixed = parseBootAnimDesc(header + QStringLiteral("p 0 0 loop\n") + part
                                            + QStringLiteral("f 2 3 ending #ffffff 10 20\n"));
        QVERIFY(mixed.valid());
        QCOMPARE(mixed.parts.size(), 2);
        QCOMPARE(mixed.parts[0].dir, QStringLiteral("loop"));
        QCOMPARE(mixed.parts[0].count, 0);
        QCOMPARE(mixed.parts[0].pause, 0);
        QCOMPARE(bootAnimPartStep(mixed.parts[0], 1, false, false), PartStep::Repeat);
        QCOMPARE(bootAnimPartStep(mixed.parts[0], 1, false, true), PartStep::Advance);
        QCOMPARE(mixed.parts[1].type, QChar('f'));
        QCOMPARE(mixed.parts[1].dir, QStringLiteral("ending"));
        QCOMPARE(mixed.parts[1].count, 2);
        QCOMPARE(mixed.parts[1].pause, 3);
    }

    void bootAnimDescTabSeparators() {
        const auto d = parseBootAnimDesc(QStringLiteral(
            "1080\t360\t60\r\n"
            "c \t1\t 2 intro\r\n"
            " \t\r\n"
            "p\t0  15\t\tloop\n"
            "c\t3 0\n"
            "orphan\r\n"
            "c\t2 \t5 ending-long\r\n"));
        QVERIFY(d.valid());
        QCOMPARE(d.width, 1080);
        QCOMPARE(d.height, 360);
        QCOMPARE(d.fps, 60.0);
        QCOMPARE(d.parts.size(), 3);
        QCOMPARE(d.parts[0].count, 1);
        QCOMPARE(d.parts[0].pause, 2);
        QCOMPARE(d.parts[0].dir, QStringLiteral("intro"));
        QCOMPARE(d.parts[1].count, 0);
        QCOMPARE(d.parts[1].pause, 15);
        QCOMPARE(d.parts[1].dir, QStringLiteral("loop"));
        QCOMPARE(d.parts[2].count, 2);
        QCOMPARE(d.parts[2].pause, 5);
        QCOMPARE(d.parts[2].dir, QStringLiteral("ending-long"));
    }

    // The bug this pins: the A17 animation is "c 1 0 part0 / c 0 0 part1 / c 1 0 part2" and its
    // ENDING (part2) never played, because a count=0 part loops forever and nothing ever told
    // playback that boot had finished — so part1 was terminal in practice.
    void bootAnimPartAdvance() {
        const auto once = parseBootAnimDesc(QStringLiteral(
            "1080 360 60\n" "c 1 0 part0\n" "c 0 0 part1\n" "c 1 0 part2\n"));
        QCOMPARE(once.parts.size(), 3);

        // Still booting: the intro yields after its single playthrough...
        QCOMPARE(bootAnimPartStep(once.parts[0], 1, false, false), PartStep::Advance);
        // ...and the loop part does not, however many times it runs.
        QCOMPARE(bootAnimPartStep(once.parts[1], 1, false, false), PartStep::Repeat);
        QCOMPARE(bootAnimPartStep(once.parts[1], 99, false, false), PartStep::Repeat);

        // Boot finished: the loop yields at the end of its CURRENT playthrough, so the ending
        // is reachable at last.
        QCOMPARE(bootAnimPartStep(once.parts[1], 1, false, true), PartStep::Advance);
        // The ending plays once and then holds — repeating it would read as an endless loop.
        QCOMPARE(bootAnimPartStep(once.parts[2], 1, true, true), PartStep::Finished);
        // A last part reached while still booting holds instead: a tail part is usually the loop.
        QCOMPARE(bootAnimPartStep(once.parts[2], 1, true, false), PartStep::Repeat);
        // A multi-play part is not cut short before its count, even once finishing.
        BootAnimPart thrice;
        thrice.count = 3;
        QCOMPARE(bootAnimPartStep(thrice, 2, false, true), PartStep::Repeat);
        QCOMPARE(bootAnimPartStep(thrice, 3, false, true), PartStep::Advance);
    }

    void splashStatusMarkers() {
        // Order carries meaning: BOOTING clears earlier ATTACH/ABORT; later markers stand.
        auto s = parseSplashStatus(QStringLiteral(
            "Deploying container...\nREMORA_ABORT\nREMORA_BOOTING\nWaiting for boot...\n"));
        QVERIFY(s.booting);
        QVERIFY(!s.abort);
        QVERIFY(!s.attach);
        QCOMPARE(s.text, QStringLiteral("Waiting for boot..."));
        s = parseSplashStatus(QStringLiteral("REMORA_BOOTING\nREMORA_ATTACH\n"));
        QVERIFY(s.attach);
        s = parseSplashStatus(QString());
        QVERIFY(!s.booting && !s.attach && !s.abort && s.text.isEmpty());
    }

    void splashStatusMatchesWholeMarkers() {
        auto s = parseSplashStatus(QStringLiteral(
            "REMORA_ATTACH\nREMORA_ABORT\n   REMORA_BOOTING  \nWaiting for boot...\n"));
        QVERIFY(s.booting);
        QVERIFY(!s.attach);
        QVERIFY(!s.abort);
        QCOMPARE(s.text, QStringLiteral("Waiting for boot..."));

        s = parseSplashStatus(QStringLiteral("REMORA_ATTACH_PENDING\n"));
        QVERIFY(!s.attach);
        QCOMPARE(s.text, QStringLiteral("REMORA_ATTACH_PENDING"));

        const auto progress = QStringLiteral("Waiting for boot...\n\n \t \n");
        s = parseSplashStatus(progress);
        QVERIFY(!s.abort);
        QCOMPARE(s.text, QStringLiteral("Waiting for boot..."));

        s = parseSplashStatus(progress + QStringLiteral("REMORA_ABORT\n"));
        QVERIFY(s.abort);
        QCOMPARE(s.text, QStringLiteral("Waiting for boot..."));
    }

    // Hardware decode selection (bd remora-7oih.4) ---------------------------------------------
    //
    // Which decode APIs each --hwdec mode reaches, per platform. Order is the contract: the decoder
    // keeps the first device that opens.

    void hwDecodeOffIsSoftwareEverywhere() {
        for (const char *m : {"", "off", "OFF", "0"}) {
            QVERIFY2(!hwDecodeRequested(QString::fromLatin1(m)), m);
            QVERIFY(hwPlan(m, HwDecodePlatform::Linux).isEmpty());
            QVERIFY(hwPlan(m, HwDecodePlatform::Windows).isEmpty());
        }
    }

    void hwDecodeAutoPerPlatform() {
        // CUDA first on both (zero-copy on Windows, the cross-GPU lesson on Linux), then the
        // platform's own API.
        for (const char *m : {"auto", "AUTO", "1"}) {
            QCOMPARE(hwPlan(m, HwDecodePlatform::Linux),
                     (QStringList{QStringLiteral("cuda"), QStringLiteral("vaapi-probe")}));
            QCOMPARE(hwPlan(m, HwDecodePlatform::Windows),
                     (QStringList{QStringLiteral("cuda"), QStringLiteral("d3d11va"),
                                  QStringLiteral("d3d11va:1"), QStringLiteral("d3d11va:2"),
                                  QStringLiteral("d3d11va:3")}));
        }
    }

    void hwDecodeApisStayOnTheirPlatform() {
        // Windows never reaches VAAPI or a /dev/dri node, and Linux never asks for D3D11VA.
        for (const char *m : {"auto", "1", "cuda", "nvdec", "d3d11va", "vaapi",
                              "/dev/dri/renderD128", "dxva2"}) {
            for (const HwDecodeAttempt &a : hwDecodeAttempts(QString::fromLatin1(m),
                                                             HwDecodePlatform::Windows))
                QVERIFY2(a.api != HwDecodeApi::Vaapi, m);
            for (const HwDecodeAttempt &a : hwDecodeAttempts(QString::fromLatin1(m),
                                                             HwDecodePlatform::Linux))
                QVERIFY2(a.api != HwDecodeApi::D3d11va, m);
        }
    }

    void hwDecodeExplicitModes() {
        const QStringList cuda{QStringLiteral("cuda")};
        for (const char *m : {"cuda", "nvdec", "NVDEC"}) {
            QCOMPARE(hwPlan(m, HwDecodePlatform::Linux), cuda);
            QCOMPARE(hwPlan(m, HwDecodePlatform::Windows), cuda);
        }
        // The default adapter, then the others: the one that decodes is not always the default
        // (a display-only adapter was, on the Windows test VM).
        QCOMPARE(hwPlan("d3d11va", HwDecodePlatform::Windows),
                 (QStringList{QStringLiteral("d3d11va"), QStringLiteral("d3d11va:1"),
                              QStringLiteral("d3d11va:2"), QStringLiteral("d3d11va:3")}));
        QCOMPARE(hwPlan("vaapi", HwDecodePlatform::Linux),
                 QStringList{QStringLiteral("vaapi-probe")});
        for (const char *m : {"Vaapi", "VAAPI"}) {
            const QString mode = QString::fromLatin1(m);
            QVERIFY2(hwDecodeRequested(mode), m);
            const auto attempts = hwDecodeAttempts(mode, HwDecodePlatform::Linux);
            QVERIFY2(attempts.size() == 1, m);
            QVERIFY2(attempts.first().api == HwDecodeApi::Vaapi, m);
            QVERIFY2(attempts.first().node.isEmpty(), m);
            QVERIFY2(hwDecodeAttempts(mode, HwDecodePlatform::Windows).isEmpty(), m);
        }
        const QString explicitNode = QStringLiteral("/dev/dri/VAAPI-node");
        const auto attempts = hwDecodeAttempts(explicitNode, HwDecodePlatform::Linux);
        QCOMPARE(attempts.size(), 1);
        QCOMPARE(attempts.first().api, HwDecodeApi::Vaapi);
        QCOMPARE(attempts.first().node, explicitNode);
        // The node keeps its case: lowercased, renderD129 is a path that does not exist.
        QCOMPARE(hwPlan("/dev/dri/renderD129", HwDecodePlatform::Linux),
                 QStringList{QStringLiteral("vaapi:/dev/dri/renderD129")});
        // Requested, but nothing on the platform serves it: the decoder warns and decodes in
        // software rather than taking the name for something else.
        for (const char *m : {"d3d11va", "D3D11VA"}) {
            QVERIFY(hwDecodeRequested(QString::fromLatin1(m)));
            QVERIFY(hwPlan(m, HwDecodePlatform::Linux).isEmpty());
        }
        for (const char *m : {"vaapi", "/dev/dri/renderD128", "dxva2"}) {
            QVERIFY(hwDecodeRequested(QString::fromLatin1(m)));
            QVERIFY2(hwPlan(m, HwDecodePlatform::Windows).isEmpty(), m);
        }
    }

    void hwDecodeHostPlatform() {
#ifdef Q_OS_WIN
        QCOMPARE(kHostHwDecodePlatform, HwDecodePlatform::Windows);
#else
        QCOMPARE(kHostHwDecodePlatform, HwDecodePlatform::Linux);
#endif
    }

    void hwDecodeNeverSelectsVulkan() {
        // The device plan takes no codec, so H.265 reaches the same plan as every other stream:
        // Decoder::init allows HEVC through videoDecoderFor, and setupHw (from init or
        // warmHardware) opens only what hwDecodeAttempts lists. Neither automatic selection nor
        // an explicit request may yield an API outside the platform's own set; a new API in a
        // plan fails here, because each attempt is checked against an allowlist, not a spelling.
        static_assert(std::is_same_v<decltype(&hwDecodeAttempts),
                                     QList<HwDecodeAttempt> (*)(const QString &, HwDecodePlatform)>);
        QCOMPARE(videoDecoderFor(kCodecH265), std::optional<VideoDecoder>(VideoDecoder::H265));
        const auto allowed = [](HwDecodeApi api, HwDecodePlatform platform) {
            if (api == HwDecodeApi::Cuda) return true;
            return platform == HwDecodePlatform::Windows ? api == HwDecodeApi::D3d11va
                                                         : api == HwDecodeApi::Vaapi;
        };
        for (const HwDecodePlatform platform : {HwDecodePlatform::Linux, HwDecodePlatform::Windows})
            for (const char *m : {"auto", "AUTO", "1", "cuda", "nvdec", "d3d11va", "vaapi",
                                  "vulkan", "Vulkan", "VULKAN", "vulkan:0", "vk", "hevc"})
                for (const HwDecodeAttempt &a : hwDecodeAttempts(QString::fromLatin1(m), platform))
                    QVERIFY2(allowed(a.api, platform), m);

        // auto, in API values: CUDA, then the platform's own API.
        const auto apis = [](const char *mode, HwDecodePlatform platform) {
            QList<HwDecodeApi> out;
            for (const HwDecodeAttempt &a : hwDecodeAttempts(QString::fromLatin1(mode), platform))
                out << a.api;
            return out;
        };
        QCOMPARE(apis("auto", HwDecodePlatform::Linux),
                 (QList<HwDecodeApi>{HwDecodeApi::Cuda, HwDecodeApi::Vaapi}));
        QCOMPARE(apis("auto", HwDecodePlatform::Windows),
                 (QList<HwDecodeApi>{HwDecodeApi::Cuda, HwDecodeApi::D3d11va, HwDecodeApi::D3d11va,
                                     HwDecodeApi::D3d11va, HwDecodeApi::D3d11va}));

        // An explicit "vulkan" is requested, but no plan opens a Vulkan device: on Linux the name
        // is taken, as given, for a VAAPI render node (which does not exist, so the decoder warns
        // and decodes in software); on Windows nothing serves it.
        for (const char *m : {"vulkan", "Vulkan", "VULKAN"}) {
            QVERIFY(hwDecodeRequested(QString::fromLatin1(m)));
            const QList<HwDecodeAttempt> onLinux = hwDecodeAttempts(QString::fromLatin1(m),
                                                                    HwDecodePlatform::Linux);
            QCOMPARE(onLinux.size(), qsizetype(1));
            QCOMPARE(onLinux.front().api, HwDecodeApi::Vaapi);
            QCOMPARE(onLinux.front().node, QString::fromLatin1(m));
            QVERIFY2(hwDecodeAttempts(QString::fromLatin1(m), HwDecodePlatform::Windows).isEmpty(), m);
        }
    }

    // Video decoder selection: the START codec id, as the demuxer reports it, through the same
    // allowlist Decoder::init consults before any decoder lookup. The wire has no MJPEG id, so the
    // refusals are ids the protocol does not define for video.

    void videoDecoderAllowlistRefusesUnknownCodecs() {
        for (const quint8 id : {quint8(0x00), quint8(0x04), quint8(0x7f), quint8(0xff), kCodecOpus,
                                kCodecAac, kCodecFlac, kCodecRawAudio}) {
            StreamDemuxer d(StreamDemuxer::Kind::Video);
            d.feed(record(quint8(StreamRecord::Start), QByteArray(1, char(id))));
            QCOMPARE(d.next(), E::Started);
            QCOMPARE(d.codec(), id);
            QVERIFY2(!videoDecoderFor(d.codec()).has_value(), qPrintable(QString::number(id, 16)));
        }
        const auto supported = [](const char *startHex) {
            StreamDemuxer d(StreamDemuxer::Kind::Video);
            d.feed(hex(startHex));
            if (d.next() != E::Started) return std::optional<VideoDecoder>();
            return videoDecoderFor(d.codec());
        };
        QCOMPARE(supported("00000002" "01" "01"), std::optional(VideoDecoder::H264));
        QCOMPARE(supported("00000002" "01" "02"), std::optional(VideoDecoder::H265));
        QCOMPARE(supported("00000002" "01" "03"), std::optional(VideoDecoder::Av1));
    }

    // Decoder::init itself, with its decoder lookup replaced by a spy that records each call and
    // finds nothing, so no real decoder is ever allocated or opened. An id outside the allowlist
    // is refused before any lookup, with hw decode requested; an allowed id does reach the
    // lookup, which shows the spy is the one init() calls.
    void decoderInitRefusesUnknownCodecBeforeLookup() {
        static QList<int> lookups;
        const auto spy = [](int codecId) -> const AVCodec * {
            lookups.append(codecId);
            return nullptr;
        };
        const std::pair<quint8, AVCodecID> allowed[] = {
            {quint8(0x01), AV_CODEC_ID_H264}, {quint8(0x02), AV_CODEC_ID_HEVC}, {quint8(0x03), AV_CODEC_ID_AV1}};
        for (int wire = 0; wire <= 0xff; ++wire) {
            const auto id = quint8(wire);
            if (id == 0x01 || id == 0x02 || id == 0x03) continue;
            lookups.clear();
            Decoder dec;
            dec.setCodecLookup(spy);
            QString error;
            QVERIFY2(!dec.init(id, QStringLiteral("auto"), &error), qPrintable(QString::number(id, 16)));
            QVERIFY2(lookups.isEmpty(), qPrintable(QString::number(id, 16)));
            QCOMPARE(error, QStringLiteral("unsupported video codec 0x%1").arg(id, 2, 16, QLatin1Char('0')));
        }
        // Wire bytes 0x01 and 0x02 select H.264 and HEVC even though the corresponding
        // integer AVCodecID values name MPEG-1 and MPEG-2. Check the actual lookup argument.
        for (const auto &[id, avId] : allowed) {
            lookups.clear();
            Decoder dec;
            dec.setCodecLookup(spy);
            QString error;
            QVERIFY(!dec.init(id, QStringLiteral("auto"), &error));
            QCOMPARE(lookups, QList<int>{int(avId)});
            QCOMPARE(error, QStringLiteral("no decoder for codec 0x%1").arg(id, 2, 16, QLatin1Char('0')));
        }
    }

    void audioDecoderSelectionAllowlist() {
        static QList<int> lookups;
        static const AVCodec decoder{};
        const auto spy = [](int codecId) -> const AVCodec * {
            lookups.append(codecId);
            return &decoder;
        };
        for (int wire = 0; wire <= 0xff; ++wire) {
            const auto id = quint8(wire);
            lookups.clear();
            QString error;
            const auto selected = AudioPlayer::selectDecoder(id, &error, spy);
            switch (wire) {
                case 0x81:
                case 0x82:
                case 0x83: {
                    const int expected[] = {AV_CODEC_ID_OPUS, AV_CODEC_ID_AAC, AV_CODEC_ID_FLAC};
                    QCOMPARE(lookups, QList<int>{expected[wire - 0x81]});
                    QVERIFY(selected.has_value());
                    QCOMPARE(*selected, &decoder);
                    QVERIFY(error.isEmpty());
                    break;
                }
                case 0x84:
                    QVERIFY(lookups.isEmpty());
                    QVERIFY(selected.has_value());
                    QVERIFY(*selected == nullptr);
                    QVERIFY(error.isEmpty());
                    break;
                default:
                    QVERIFY2(lookups.isEmpty(), qPrintable(QString::number(id, 16)));
                    QVERIFY(!selected.has_value());
                    QCOMPARE(error, QStringLiteral("unknown audio codec 0x%1").arg(id, 2, 16, QLatin1Char('0')));
                    break;
            }
        }
        const auto missing = [](int) -> const AVCodec * { return nullptr; };
        for (const quint8 id : {kCodecOpus, kCodecAac, kCodecFlac}) {
            QString error;
            QVERIFY(!AudioPlayer::selectDecoder(id, &error, missing).has_value());
            QCOMPARE(error, QStringLiteral("no decoder for audio codec ?"));
        }
    }

    // Decoder, for real and in software, on one frame of H.264 and one of HEVC: the left half
    // black, the right half white (made with libx264 and hevc_nvenc, their SEI removed). The
    // checks are on the pixels, so a libavcodec that opens the stream and hands back a wrong or
    // blank frame fails as well. This is what tells an FFmpeg the code was not written against —
    // a distribution's newer one, or the one the Windows package bundles — from one it was.
    void decoderDecodesH264AndHevcInSoftware() {
        struct Stream {
            quint8 codec;
            QByteArray hex;
            int width, height;
        };
        const Stream streams[] = {
            {kCodecH264, QByteArray(kH264ConfigHex) + kH264PictureHex, 64, 32},
            {kCodecH265,
             "0000000140010c01ffff01600000030090000003000003005a9702400000000142010101600000030090"
             "000003000003005aa018204165974a4211917f430101000003000100000300196005de510003d0900003"
             "d09010000000014401c0adf033240000012601afe0e50abffda1879698b63ffc20966ad6af35f98a20",
             192, 64},
        };
        for (const Stream &s : streams) {
            const QByteArray name = s.codec == kCodecH264 ? "h264" : "hevc";
            Decoder dec;
            QString error;
            QVERIFY2(dec.init(s.codec, QStringLiteral("off"), &error), qPrintable(error));
            const QList<VideoFrame> frames = dec.decode(QByteArray::fromHex(s.hex), &error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QVERIFY2(frames.size() == 1, name.constData());
            const AVFrame *f = frames.front().av.get();
            QVERIFY2(f, name.constData());
            QCOMPARE(frames.front().size, QSize(s.width, s.height));
            QCOMPARE(f->width, s.width);
            QCOMPARE(f->height, s.height);
            QCOMPARE(f->format, int(AV_PIX_FMT_YUV420P));
            // Limited-range luma: black is 16 and white 235, and an exact decode leaves no
            // ringing at the edge between them.
            int leftMax = 0, rightMin = 255;
            for (int y = 0; y < f->height; ++y) {
                const uint8_t *row = f->data[0] + qsizetype(y) * f->linesize[0];
                for (int x = 0; x < f->width; ++x) {
                    if (x < f->width / 2) leftMax = std::max(leftMax, int(row[x]));
                    else rightMin = std::min(rightMin, int(row[x]));
                }
            }
            QVERIFY2(leftMax <= 20, qPrintable(QStringLiteral("%1: left half up to %2")
                                                   .arg(QLatin1String(name)).arg(leftMax)));
            QVERIFY2(rightMin >= 230, qPrintable(QStringLiteral("%1: right half down to %2")
                                                     .arg(QLatin1String(name)).arg(rightMin)));
        }
    }

    void recorderFinalizesHeldVideo_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<int>("held");
        QTest::addColumn<AudioReply>("audio");
        QTest::addColumn<bool>("anotherPicture");
        const QByteArray config = hex(kH264ConfigHex);
        QTest::newRow("unresolved") << config << 2 << AudioReply::Waiting << false;
        QTest::newRow("audioUnavailable") << config << 1 << AudioReply::Unavailable << false;
        QTest::newRow("opus-config-only") << config << 1 << AudioReply::OpusConfig << false;
        QTest::newRow("opus") << config << 2 << AudioReply::Opus << false;
        QTest::newRow("already-written") << config << 1 << AudioReply::Opus << true;
        QTest::newRow("empty") << QByteArray() << 0 << AudioReply::Waiting << false;
        QTest::newRow("config-only") << config << 0 << AudioReply::Waiting << false;
        QTest::newRow("audio-without-picture") << config << 0 << AudioReply::Opus << false;
    }

    void recorderFinalizesHeldVideo() {
        QFETCH(QByteArray, config);
        QFETCH(int, held);
        QFETCH(AudioReply, audio);
        QFETCH(bool, anotherPicture);
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("short.mkv"));
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(path, kCodecH264, true, &error), qPrintable(error));
        if (!config.isEmpty()) {
            recorder.setSize({64, 32});
            QVERIFY(recorder.push({std::nullopt, true, false, config}, &error));
        }
        MediaPacket picture{1020000, false, true, hex(kH264PictureHex)};
        for (int i = 0; i < held; ++i) {
            QVERIFY2(recorder.push(picture, &error), qPrintable(error));
            *picture.ptsUs += 40000;
        }

        // The sound arrives later but starts 20 ms earlier.
        const bool opus = audio == AudioReply::OpusConfig || audio == AudioReply::Opus;
        if (audio == AudioReply::Unavailable) recorder.audioUnavailable();
        if (opus) {
            recorder.setAudioCodec(kCodecOpus);
            QVERIFY(recorder.pushAudio({std::nullopt, true, false, kOpusHead}, &error));
            if (audio == AudioReply::Opus)
                QVERIFY(recorder.pushAudio({1000000, false, false, kOpusSilence}, &error));
        }
        if (anotherPicture) QVERIFY2(recorder.push(picture, &error), qPrintable(error));
        recorder.finalize();
        recorder.finalize();
        if (!held && !anotherPicture) {
            QVERIFY(QFileInfo(path).isFile());
            QCOMPARE(QFileInfo(path).size(), 0);
            return;
        }

        QList<QByteArray> expectedAudio;
        if (audio == AudioReply::Opus) expectedAudio << kOpusSilence;
        checkRecording(path, held + int(anotherPicture), opus, expectedAudio);
    }

private:
    static void checkRecording(const QString &path, int expectedVideos, bool opus,
                               const QList<QByteArray> &expectedAudio) {
        AVFormatContext *input = nullptr;
        QCOMPARE(avformat_open_input(&input, path.toLocal8Bit().constData(), nullptr, nullptr), 0);
        const auto close = qScopeGuard([&] { avformat_close_input(&input); });
        QCOMPARE(input->nb_streams, opus ? 2U : 1U);
        QCOMPARE(input->streams[0]->codecpar->codec_id, AV_CODEC_ID_H264);
        QCOMPARE(input->streams[0]->codecpar->width, 64);
        QCOMPARE(input->streams[0]->codecpar->height, 32);
        if (opus) {
            const auto *par = input->streams[1]->codecpar;
            QCOMPARE(par->codec_id, AV_CODEC_ID_OPUS);
            QCOMPARE(QByteArray(reinterpret_cast<const char *>(par->extradata), par->extradata_size),
                     kOpusHead);
        }

        // Matroska can replace the single NAL's three-byte start code with a four-byte length.
        const QByteArray picture = hex(kH264PictureHex);
        QByteArray avcc(4, '\0');
        qToBigEndian(quint32(picture.size() - 3), avcc.data());
        avcc += picture.mid(3);
        AVPacket *pkt = av_packet_alloc();
        QVERIFY(pkt);
        const auto freePacket = qScopeGuard([&] { av_packet_free(&pkt); });
        int videos = 0, audios = 0, rc;
        while ((rc = av_read_frame(input, pkt)) == 0) {
            const QByteArray data(reinterpret_cast<const char *>(pkt->data), pkt->size);
            const auto *stream = input->streams[pkt->stream_index];
            const qint64 ms = av_rescale_q(pkt->pts, stream->time_base, {1, 1000});
            if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                QVERIFY(data == picture || data == avcc);
                QCOMPARE(ms, videos * 40 + (expectedAudio.isEmpty() ? 0 : 20));
                ++videos;
            } else {
                QCOMPARE(stream->codecpar->codec_type, AVMEDIA_TYPE_AUDIO);
                QVERIFY(audios < expectedAudio.size());
                QCOMPARE(data, expectedAudio[audios]);
                QCOMPARE(ms, audios * 20);
                ++audios;
            }
            av_packet_unref(pkt);
        }
        QCOMPARE(rc, AVERROR_EOF);
        QCOMPARE(videos, expectedVideos);
        QCOMPARE(audios, expectedAudio.size());
    }

private slots:
    void recordingAudioBeforeVideoStart_data() {
        QTest::addColumn<AudioCase>("mode");
        QTest::addColumn<QByteArray>("before");
        QTest::addColumn<QByteArray>("after");
        QTest::addColumn<QList<QByteArray>>("played");
        QTest::addColumn<QList<QByteArray>>("saved");

        const QByteArray start = streamStartRecord(kCodecOpus), config = streamConfigRecord(kOpusHead);
        const QByteArray second = hex("fcfffe"), last = hex("f8fffd");
        const QByteArray frames = streamFrameRecord(1000000, false, kOpusSilence)
                                  + streamFrameRecord(1020000, false, second);
        const QByteArray early = start + config + frames;
        const QByteArray live = streamFrameRecord(1040000, false, last);
        const QList<QByteArray> all{kOpusHead, kOpusSilence, second, last};
        const QList<QByteArray> audio{kOpusSilence, second, last}, none;
        QTest::newRow("audio-first") << AudioCase::Normal << early << live << all << audio;
        QTest::newRow("player-failed") << AudioCase::PlayerFailed << early << live << none << audio;
        QTest::newRow("audio-ended") << AudioCase::Ended
            << early + streamEndRecord(kEndFailed, QStringLiteral("input lost\nretry failed"))
            << QByteArray() << all.mid(0, 3) << audio.mid(0, 2);
        QTest::newRow("codec-only") << AudioCase::Normal << start << config + frames + live
                                    << all << audio;
        QTest::newRow("video-first") << AudioCase::Normal << QByteArray() << early + live
                                     << all << audio;
        QTest::newRow("recording-off") << AudioCase::Off << early << live << all << none;
        QTest::newRow("stopped") << AudioCase::Stopped << early << live << all << none;
        QTest::newRow("second-hand-off") << AudioCase::Twice << early << live << all << audio.mid(0, 2);
        QTest::newRow("partial-config") << AudioCase::Normal << start + config.chopped(1)
                                        << config.right(1) + frames + live << all << audio;

        QByteArray burst = start + config;
        QList<QByteArray> heard{kOpusHead}, kept;
        for (int i = -2; i < 256; ++i) {
            const QByteArray data = kOpusSilence + QByteArray::number(i);
            burst += streamFrameRecord(1000000 + i * 20000, false, data);
            heard << data;
            if (i >= 0) kept << data;
        }
        QTest::newRow("packet-bound") << AudioCase::Overflow << burst << QByteArray() << heard << kept;

        // The two small frames fit alongside the large one until the header counts too.
        const QByteArray large(1024 * 1024 - kOpusHead.size(), 'x');
        const QByteArray prefix = streamFrameRecord(980000, false, large);
        QTest::newRow("byte-bound") << AudioCase::Overflow << start + config + prefix + frames << live
            << QList<QByteArray>{kOpusHead, large, kOpusSilence, second, last} << audio;
        QTest::newRow("config-grows") << AudioCase::Overflow
            << start + streamConfigRecord({}) + prefix + frames + config << live
            << QList<QByteArray>{QByteArray(), large, kOpusSilence, second, kOpusHead, last} << audio;
        const QByteArray full(1024 * 1024, 'x');
        QTest::newRow("replace-full-configuration") << AudioCase::Normal
            << start + streamConfigRecord(full) + config + frames << live
            << QList<QByteArray>{full, kOpusHead, kOpusSilence, second, last} << audio;
        const QByteArray oversized(1024 * 1024 + 1, 'x');
        QTest::newRow("oversized-configuration") << AudioCase::Overflow
            << early + streamConfigRecord(oversized) << live
            << QList<QByteArray>{kOpusHead, kOpusSilence, second, oversized, last} << audio;
        QTest::newRow("oversized-frame") << AudioCase::Overflow
            << early + streamFrameRecord(1030000, false, oversized) << live
            << QList<QByteArray>{kOpusHead, kOpusSilence, second, oversized, last} << audio;
    }

    void recordingAudioBeforeVideoStart() {
        QFETCH(AudioCase, mode);
        QFETCH(QByteArray, before);
        QFETCH(QByteArray, after);
        QFETCH(QList<QByteArray>, played);
        QFETCH(QList<QByteArray>, saved);
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        if (mode == AudioCase::PlayerFailed)
            QTest::ignoreMessage(QtWarningMsg, "mirror: audio playback disabled: no output");
        if (mode == AudioCase::Ended)
            QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral(" — audio off$")));
        if (mode == AudioCase::Overflow)
            QTest::ignoreMessage(QtWarningMsg, "mirror: early audio buffer full — dropping audio from recording");

        detail::AudioStream stream;
        QList<quint8> starts;
        QList<QByteArray> received;
        const bool requested = mode != AudioCase::Off;
        const auto feed = [&](const QByteArray &bytes, Recorder *recorder) {
            stream.demux.feed(bytes);
            stream.drain(requested, recorder, [&](quint8 codec, QString *error) {
                starts << codec;
                if (mode == AudioCase::PlayerFailed) *error = QStringLiteral("no output");
                return mode != AudioCase::PlayerFailed;
            }, [&](const MediaPacket &pkt) { received << pkt.payload; });
        };
        feed(before, nullptr);
        QCOMPARE(stream.dead, mode == AudioCase::Ended);
        if (!requested && stream.early) {
            QVERIFY(!stream.early->config);
            QVERIFY(stream.early->packets.isEmpty());
            QCOMPARE(stream.early->bytes, 0);
        }
        if (mode == AudioCase::Stopped) {
            stream.finishEarlyAudio(nullptr);
            QVERIFY(!stream.early);
        }

        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("early.mkv"));
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(path, kCodecH264, requested && !stream.dead, &error), qPrintable(error));
        if (requested) {
            stream.finishEarlyAudio(&recorder);
            QVERIFY(!stream.early);
        }
        recorder.setSize({64, 32});
        QVERIFY(recorder.push({std::nullopt, true, false, hex(kH264ConfigHex)}, &error));
        const MediaPacket picture{1020000, false, true, hex(kH264PictureHex)};
        if (before.isEmpty()) QVERIFY2(recorder.push(picture, &error), qPrintable(error));
        if (mode == AudioCase::Stopped || mode == AudioCase::Twice) {
            // Even if the recorder disappears, later packets must never start a second backlog.
            feed(after, nullptr);
            QVERIFY(!stream.early);
            stream.finishEarlyAudio(&recorder);
        } else if (!after.isEmpty()) {
            feed(after, requested ? &recorder : nullptr);
        }
        if (!before.isEmpty()) QVERIFY2(recorder.push(picture, &error), qPrintable(error));
        QCOMPARE(starts, QList<quint8>{kCodecOpus});
        QCOMPARE(received, played);
        recorder.finalize();
        checkRecording(path, 1, !saved.isEmpty(), saved);
    }

    void recordingAudioReplayWriteError() {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        detail::AudioStream stream;
        QList<QByteArray> played;
        const auto feed = [&](const QByteArray &bytes, Recorder *recorder) {
            stream.demux.feed(bytes);
            stream.drain(true, recorder, [](quint8, QString *) { return true; },
                         [&](const MediaPacket &pkt) { played << pkt.payload; });
        };
        const QByteArray lost = hex("f8fffd"), later = hex("fcfffe");
        feed(streamStartRecord(kCodecOpus) + streamConfigRecord(kOpusHead)
             + streamFrameRecord(1010000, false, lost), nullptr);

        // Prime the header so pushAudio has to write during replay instead of queuing the packet.
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("replay.mkv"));
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(path, kCodecH264, true, &error), qPrintable(error));
        recorder.setSize({64, 32});
        recorder.setAudioCodec(kCodecOpus);
        QVERIFY(recorder.pushAudio({std::nullopt, true, false, kOpusHead}, &error));
        QVERIFY(recorder.pushAudio({1000000, false, false, kOpusSilence}, &error));
        QVERIFY(recorder.push({std::nullopt, true, false, hex(kH264ConfigHex)}, &error));
        QVERIFY2(recorder.push({1020000, false, true, hex(kH264PictureHex)}, &error), qPrintable(error));
        QTest::ignoreMessage(QtWarningMsg, "mirror: record packet allocation failed — audio write skipped");
        {
            const auto restore = qScopeGuard([] { av_max_alloc(INT_MAX); });
            av_max_alloc(1);
            stream.finishEarlyAudio(&recorder);
        }
        QVERIFY(!stream.early);
        QVERIFY(!stream.dead);
        feed(streamFrameRecord(1020000, false, later), &recorder);
        QCOMPARE(played, (QList<QByteArray>{kOpusHead, lost, later}));
        QVERIFY2(recorder.push({1060000, false, true, hex(kH264PictureHex)}, &error), qPrintable(error));
        recorder.finalize();
        checkRecording(path, 2, true, {kOpusSilence, later});
    }

    void recordingSurvivesPlayerInitFailure_data() {
        QTest::addColumn<bool>("recordRequested");
        QTest::addColumn<bool>("earlyStart");
        QTest::addColumn<QByteArray>("terminal");
        QTest::newRow("buffered-and-later") << true << false << QByteArray();
        QTest::newRow("start-before-recorder") << true << true << QByteArray();
        QTest::newRow("no-recording") << false << false << QByteArray();
        QTest::newRow("unavailable") << true << false << streamEndRecord(kEndUnavailable, {});
        QTest::newRow("failed") << true << false
                                << streamEndRecord(kEndFailed, QStringLiteral("input lost\nretry failed"));
        QTest::newRow("framing-error") << true << false << hex("00000000");
    }

    void recordingSurvivesPlayerInitFailure() {
        QFETCH(bool, recordRequested);
        QFETCH(bool, earlyStart);
        QFETCH(QByteArray, terminal);
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        detail::AudioStream stream;
        QList<quint8> starts;
        const auto startPlayer = [&](quint8 codec, QString *error) {
            starts << codec;
            *error = QStringLiteral("no audio output device");
            return false;
        };
        const auto feed = [&](const QByteArray &bytes, Recorder *recorder) {
            stream.demux.feed(bytes);
            stream.drain(recordRequested, recorder, startPlayer,
                         [](const MediaPacket &) { QFAIL("packet sent to a failed player"); });
        };
        const QByteArray start = streamStartRecord(kCodecOpus);
        const QByteArray first = streamConfigRecord(kOpusHead)
                                 + streamFrameRecord(1000000, false, kOpusSilence);
        if (!recordRequested) {
            QTest::ignoreMessage(QtWarningMsg, "mirror: audio disabled: no audio output device");
            feed(start + first, nullptr);
            QVERIFY(stream.dead);
            QCOMPARE(starts, QList<quint8>{kCodecOpus});
            QCOMPARE(stream.demux.next(), E::Packet);  // stopped at START
            return;
        }
        if (terminal.isEmpty())
            QTest::ignoreMessage(QtWarningMsg, "mirror: audio playback disabled: no audio output device");
        if (earlyStart) {
            feed(start.chopped(1), nullptr);
            QVERIFY(starts.isEmpty());
            QVERIFY(!stream.dead);
            feed(start.right(1), nullptr);
            QVERIFY(!stream.dead);
            QVERIFY(stream.codecSeen);
        }

        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("audio.mkv"));
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(path, kCodecH264, !stream.dead, &error), qPrintable(error));
        if (stream.codecSeen) recorder.setAudioCodec(stream.demux.codec());
        recorder.setSize({64, 32});
        QVERIFY(recorder.push({std::nullopt, true, false, hex(kH264ConfigHex)}, &error));
        const MediaPacket picture{1020000, false, true, hex(kH264PictureHex)};
        if (!terminal.isEmpty()) {
            QVERIFY(recorder.push(picture, &error));
            QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral(" — audio off$")));
            feed(terminal, &recorder);
            QVERIFY(stream.dead);
            QVERIFY(starts.isEmpty());
            QVERIFY(recorder.push({1060000, false, true, picture.payload}, &error));
            // The second picture must have fixed the header at 64x32. If still waiting
            // for audio, finalize() would write it with this later size instead.
            recorder.setSize({32, 64});
            recorder.finalize();
            checkRecording(path, 2, false, {});
            return;
        }

        feed(earlyStart ? first : start + first, &recorder);
        QVERIFY(!stream.dead);
        QCOMPARE(stream.demux.next(), E::NeedMoreData);
        QVERIFY2(recorder.push(picture, &error), qPrintable(error));
        const QByteArray second = hex("fcfffe");
        feed(streamFrameRecord(1020000, false, second), &recorder);
        QVERIFY(!stream.dead);
        QCOMPARE(starts, QList<quint8>{kCodecOpus});
        recorder.finalize();
        checkRecording(path, 1, true, {kOpusSilence, second});
    }

    void audioWriteFailureKeepsPlayback() {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("playback.mkv"));
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(path, kCodecH264, true, &error), qPrintable(error));
        recorder.setSize({64, 32});
        QVERIFY(recorder.push({std::nullopt, true, false, hex(kH264ConfigHex)}, &error));

        detail::AudioStream stream;
        QList<QByteArray> played;
        const auto submit = [&](const MediaPacket &pkt) {
            played << pkt.payload;
            // At first playback the recorder must already have the earlier audio timestamp.
            if (played.size() == 2)
                QVERIFY(recorder.push({1020000, false, true, hex(kH264PictureHex)}, &error));
        };
        const auto feed = [&](const QByteArray &bytes) {
            stream.demux.feed(bytes);
            stream.drain(true, &recorder, [](quint8, QString *) { return true; }, submit);
        };
        feed(streamStartRecord(kCodecOpus) + streamConfigRecord(kOpusHead)
             + streamFrameRecord(1000000, false, kOpusSilence));
        QTest::ignoreMessage(QtWarningMsg, "mirror: record packet allocation failed — audio write skipped");
        {
            const auto restore = qScopeGuard([] { av_max_alloc(INT_MAX); });
            av_max_alloc(1);
            feed(streamFrameRecord(1020000, false, hex("fcfffe")));
        }
        QVERIFY(!stream.dead);
        QCOMPARE(played, (QList<QByteArray>{kOpusHead, kOpusSilence, hex("fcfffe")}));
        recorder.finalize();
        checkRecording(path, 1, true, {kOpusSilence});
    }

    void recorderFinalizationErrors_data() {
        QTest::addColumn<bool>("badHeader");
        QTest::addColumn<bool>("failInPush");
        QTest::newRow("failed-in-push") << true << true;
        QTest::newRow("late-header") << true << false;
        QTest::newRow("late-flush") << false << false;
    }

    void recorderFinalizationErrors() {
        QFETCH(bool, badHeader);
        QFETCH(bool, failInPush);
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("failure.mkv"));
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(path, kCodecH264, true, &error), qPrintable(error));
        recorder.setSize({badHeader ? 0 : 64, 32});  // reject the header after adding the stream
        QVERIFY(recorder.push({std::nullopt, true, false, hex(kH264ConfigHex)}, &error));
        const MediaPacket picture{1040000, false, true, hex(kH264PictureHex)};
        QVERIFY(recorder.push(picture, &error));
        if (failInPush) {
            // An unsupported audio codec makes each header attempt observable, even if its
            // caller ignores the error. Expect exactly one such warning, from push().
            recorder.setAudioCodec(0xff);
            QTest::ignoreMessage(QtWarningMsg, QRegularExpression(
                QStringLiteral("^mirror: container .* cannot carry audio codec ")));
            QVERIFY(!recorder.push(picture, &error));
            QCOMPARE(error, QStringLiteral("container header write failed"));
        } else if (badHeader) {
            QTest::ignoreMessage(QtWarningMsg,
                                 "mirror: could not finish recording: container header write failed");
        } else {
            // Backwards DTS: the muxer rejects the second held packet during the flush.
            QVERIFY(recorder.push({1000000, false, true, picture.payload}, &error));
            QTest::ignoreMessage(QtWarningMsg, QRegularExpression(
                QStringLiteral("^mirror: could not finish recording: record write failed ")));
        }
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        recorder.finalize();
        recorder.finalize();
        QVERIFY(QFile::remove(path));
    }

    void recorderFinalizationAllocationErrors_data() {
        QTest::addColumn<int>("limit");
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QByteArray>("picture");
        QTest::addColumn<QByteArray>("audioConfig");
        QTest::addColumn<QByteArray>("allocation");
        const QByteArray config = hex(kH264ConfigHex), picture = hex(kH264PictureHex);
        const int cap = 1024 * 1024;
        const QByteArray large(cap + 1, '\0');
        QTest::newRow("stream") << 1 << config << picture << QByteArray() << QByteArray("video stream");
        QTest::newRow("video-config") << cap << large << picture << QByteArray() << QByteArray("video config");
        QTest::newRow("audio-config") << cap << config << picture << large << QByteArray("audio config");
        QTest::newRow("packet") << cap << config << large << QByteArray() << QByteArray("record packet");
    }

    void recorderFinalizationAllocationErrors() {
        QFETCH(int, limit);
        QFETCH(QByteArray, config);
        QFETCH(QByteArray, picture);
        QFETCH(QByteArray, audioConfig);
        QFETCH(QByteArray, allocation);
        QTemporaryDir dir(QDir::current().filePath(QStringLiteral("mirror-record-XXXXXX")));
        QVERIFY(dir.isValid());
        Recorder recorder;
        QString error;
        QVERIFY2(recorder.open(dir.filePath(QStringLiteral("failure.mkv")), kCodecH264, true, &error),
                 qPrintable(error));
        recorder.setSize({64, 32});
        QVERIFY(recorder.push({std::nullopt, true, false, config}, &error));
        QVERIFY(recorder.push({1000000, false, true, picture}, &error));
        if (!audioConfig.isEmpty()) {
            recorder.setAudioCodec(kCodecOpus);
            QVERIFY(recorder.pushAudio({std::nullopt, true, false, audioConfig}, &error));
        }
        const QByteArray warning = "mirror: could not finish recording: " + allocation + " allocation failed";
        QTest::ignoreMessage(QtWarningMsg, warning.constData());
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^mirror:")));
        // Limit just the stream or the oversized payload, then restore FFmpeg's process-wide default.
        {
            const auto restore = qScopeGuard([] { av_max_alloc(INT_MAX); });
            av_max_alloc(limit);
            recorder.finalize();
        }
        recorder.finalize();
    }

    // VideoFrame::toImage through its scaler seam, on frames that carry metadata only (no planes):
    // the stub records each call and creates nothing, so no real scaler runs. A width or height of
    // zero or below is refused before a scaling context is asked for; a valid size does reach the
    // stub, with the frame's own size and format, which shows the stub is the one toImage() calls.
    void toImageRefusesNonPositiveSizeBeforeScaler() {
        struct Call {
            int srcW, srcH, srcFormat, dstW, dstH, dstFormat;
        };
        QList<Call> calls;
        const VideoFrame::ScalerFactory stub = [&calls](int sw, int sh, int sf, int dw, int dh,
                                                        int df) -> SwsContext * {
            calls.append({sw, sh, sf, dw, dh, df});
            return nullptr;
        };
        const auto frameOf = [](int width, int height) {
            VideoFrame vf;
            vf.av = std::shared_ptr<AVFrame>(av_frame_alloc(), [](AVFrame *p) { av_frame_free(&p); });
            vf.av->width = width;
            vf.av->height = height;
            vf.av->format = AV_PIX_FMT_NV12;
            vf.size = QSize(width, height);
            return vf;
        };
        const std::pair<int, int> refused[] = {{0, 1080},  {1920, 0},    {0, 0},
                                               {-1, 1080}, {1920, -1},   {-1, -1},
                                               {INT_MIN, 1080}, {1920, INT_MIN}};
        for (const auto &[w, h] : refused) {
            calls.clear();
            const VideoFrame vf = frameOf(w, h);
            QVERIFY(vf.av);
            QVERIFY2(vf.toImage(stub).isNull(), qPrintable(QStringLiteral("%1x%2").arg(w).arg(h)));
            QVERIFY2(calls.isEmpty(), qPrintable(QStringLiteral("%1x%2").arg(w).arg(h)));
        }
        // A null frame asks for nothing either.
        calls.clear();
        QVERIFY(VideoFrame().toImage(stub).isNull());
        QVERIFY(calls.isEmpty());
        // Positive controls: valid sizes, including the smallest, reach the stub exactly once.
        for (const auto &[w, h] : {std::pair{1920, 1080}, std::pair{1, 1}, std::pair{1932, 1}}) {
            calls.clear();
            const VideoFrame vf = frameOf(w, h);
            QVERIFY(vf.toImage(stub).isNull());  // the stub made no context
            QCOMPARE(calls.size(), 1);
            QCOMPARE(calls[0].srcW, w);
            QCOMPARE(calls[0].srcH, h);
            QCOMPARE(calls[0].srcFormat, int(AV_PIX_FMT_NV12));
            QCOMPARE(calls[0].dstW, w);
            QCOMPARE(calls[0].dstH, h);
            QCOMPARE(calls[0].dstFormat, int(AV_PIX_FMT_BGRA));
        }
    }

    void deviceFramingErrorLatches() {
        DeviceMessageParser p;
        p.feed(hex("00000000"));  // size 0: no type, no way to find the next record
        QVERIFY(!p.next().has_value());
        QVERIFY(p.error());
        p.feed(hex("00000003" "01" "6869"));  // a valid message after the poison
        QVERIFY(!p.next().has_value());       // stays latched
        // A known type whose body is too short for its fields is a violation too.
        DeviceMessageParser shortAck;
        shortAck.feed(hex("00000003" "02" "0000"));
        QVERIFY(!shortAck.next().has_value());
        QVERIFY(shortAck.error());
        // The parser reads with the control cap: one byte over 1 MiB is a framing error at once,
        // while exactly 1 MiB is accepted and waits for its body.
        DeviceMessageParser overCap;
        overCap.feed(hex("00100001"));
        QVERIFY(!overCap.next().has_value());
        QVERIFY(overCap.error());
        DeviceMessageParser atCap;
        atCap.feed(hex("00100000" "01"));
        QVERIFY(!atCap.next().has_value());
        QVERIFY(!atCap.error());
    }

    void deviceShortAckLatches() {
        // A 7-byte ACK body is one short of its u64 sequence: the parser's own latch, not the
        // record reader's, and the valid clipboard record queued behind it is never delivered.
        DeviceMessageParser p;
        p.feed(hex("00000008" "02" "00000000000000" "00000003" "01" "6869"));
        QVERIFY(!p.next().has_value());
        QVERIFY(p.error());
        p.feed(hex("00000003" "01" "6869"));  // a valid message after the poison
        QVERIFY(!p.next().has_value());       // stays latched
        QVERIFY(p.error());
    }
};

QTEST_GUILESS_MAIN(TestMirrorProto)
#include "test_mirrorproto.moc"

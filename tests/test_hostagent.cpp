// The host agent's pure parts (docs/PHONE_APP.md): the desk layout it keeps while it adds
// a phone's virtual output, the app list it serves, and its side of protocol v3 — pinned against
// the client's own encoders, so the two halves cannot drift apart.
#include <QtTest>

#include <cmath>
#include <limits>
#include <memory>

#include "core/CapturePath.h"
#include "core/DesktopEntries.h"
#include "core/GpuMemory.h"
#include "core/HostInput.h"
#include "core/LaunchUnit.h"
#include "core/MirrorProto.h"
#include "core/OutputLayout.h"
#include "core/SessionStreams.h"
#include "hostagent/win/AppIds.h"
#include "hostagent/win/Modes.h"
#include "hostagent/win/Scancodes.h"
#ifdef REMORA_TEST_XKB
#include "hostagent/DeskKeymap.h"
#endif
#ifdef REMORA_TEST_DESK_LAYOUT
#include "hostagent/DeskLayout.h"
#endif
#ifdef REMORA_TEST_SESSION_AUDIO
#include <QLocalSocket>

#include "hostagent/SessionAudio.h"
#endif
#ifdef REMORA_TEST_APP_CATALOG
#include <QIcon>
#include <QImage>

#include "hostagent/AppCatalog.h"
#endif

using namespace remora;

namespace {

// kscreen-doctor -j, trimmed to the fields the planner reads, in the shape Plasma 6.8 prints:
// a 4K monitor at scale 2 above-left of an unscaled HDR one that is primary, plus (optionally) a
// virtual output as KWin placed it — overlapping, and with a priority above the second monitor.
// The virtual output's entry has no "enabled" key, which is how kscreen reports one.
QByteArray kscreen(bool withVirtual, int virtX = 1920, int virtPriority = 2, int secondPriority = 3,
                   double virtScale = 1.0) {
    QByteArray json = R"({"outputs":[
      {"name":"DP-1","enabled":true,"connected":true,"pos":{"x":0,"y":0},"scale":2,
       "priority":)" + QByteArray::number(withVirtual ? secondPriority : 2) + R"(,"rotation":1,
       "currentModeId":"1","modes":[{"id":"1","size":{"width":3840,"height":2160}},
                                     {"id":"2","size":{"width":1920,"height":1080}}]},
      {"name":"HDMI-A-1","enabled":true,"connected":true,"pos":{"x":474,"y":1011},"scale":1,
       "priority":1,"rotation":1,"hdr":true,"currentModeId":"32",
       "modes":[{"id":"32","size":{"width":3840,"height":2160}}]},
      {"name":"HDMI-A-2","enabled":false,"connected":false,"pos":{"x":0,"y":0},"scale":1,
       "priority":0,"rotation":1,"currentModeId":"","modes":[]})";
    if (withVirtual) {
        json += R"(,
      {"name":"Virtual-remora-1","connected":true,"pos":{"x":)" + QByteArray::number(virtX) +
                R"(,"y":0},"scale":)" + QByteArray::number(virtScale) + R"(,"priority":)" +
                QByteArray::number(virtPriority) + R"(,"rotation":1,"currentModeId":"0",
       "modes":[{"id":"0","size":{"width":1080,"height":2400}}]})";
    }
    return json + "]}";
}

#ifdef REMORA_TEST_DESK_LAYOUT
// The desk without an output of ours, its primary monitor moved to the corner.
QByteArray movedDesk() {
    return kscreen(false).replace(R"("pos":{"x":474,"y":1011})", R"("pos":{"x":0,"y":0})");
}
const QString kMoveBack = QStringLiteral("output.HDMI-A-1.position.474,1011");

// A stand-in kscreen-doctor: -j prints the layout file, any other call is an apply. Each call is
// logged as one line, looks (-j) and applies apart.
// It is the only program on PATH while a case runs (hence the shell built-ins), so a real
// kscreen-doctor is never found, not even where a case takes the stand-in away.
class StandInKScreen {
public:
    static constexpr auto kPrintLayout =
        R"(while IFS= read -r l || [ -n "$l" ]; do printf '%s\n' "$l"; done < "$dir/layout.json")";
    // An apply that takes: what listsOnceApplied() was given is listed from then on.
    static constexpr auto kTakeLayout =
        R"(while IFS= read -r l || [ -n "$l" ]; do printf '%s\n' "$l"; done)"
        R"( < "$dir/next.json" > "$dir/layout.json")";

    // Shell for what -j does, and for what an apply does, each once it is logged.
    bool install(const QByteArray &onQuery = kPrintLayout, const QByteArray &onApply = "exit 0") {
        const QByteArray script = "#!/bin/sh\ndir=${0%/*}\nif [ \"$1\" = -j ]; then\n"
                                  "printf '%s\\n' \"$*\" >> \"$dir/looks\"\n" + onQuery +
                                  "\nexit 0\nfi\nprintf '%s\\n' \"$*\" >> \"$dir/applied\"\n" +
                                  onApply + "\n";
        if (!dir_.isValid() || !write(program(), script) ||
            !QFile::setPermissions(program(), QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                                  QFileDevice::ExeOwner))
            return false;
        qputenv("PATH", dir_.path().toLocal8Bit());
        return QStandardPaths::findExecutable(QStringLiteral("kscreen-doctor")) == program();
    }
    bool remove() {
        return QFile::remove(program()) &&
               QStandardPaths::findExecutable(QStringLiteral("kscreen-doctor")).isEmpty();
    }
    bool lists(const QByteArray &json) { return write(dir_.filePath(QStringLiteral("layout.json")), json); }
    bool listsOnceApplied(const QByteArray &json) {
        return write(dir_.filePath(QStringLiteral("next.json")), json);
    }
    // Every apply so far, oldest first.
    QStringList applied() const { return logged(QStringLiteral("applied")); }
    // How often the layout was asked for so far.
    qsizetype looks() const { return logged(QStringLiteral("looks")).size(); }

private:
    QString program() const { return dir_.filePath(QStringLiteral("kscreen-doctor")); }
    QStringList logged(const QString &name) const {
        QFile f(dir_.filePath(name));
        if (!f.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    }
    static bool write(const QString &path, const QByteArray &data) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size() && f.flush();
    }
    QTemporaryDir dir_;
};

// The desk's side of a phone session: snapshotted without an output of ours, then repaired with
// Virtual-remora-1 listed, already where the repair wants it.
bool openSession(StandInKScreen &kscreenDoctor, hostagent::DeskLayout &desk) {
    QString error;
    if (!kscreenDoctor.lists(kscreen(false)) || !desk.snapshot(&error)) return false;
    if (!kscreenDoctor.lists(kscreen(true, 4314, 3, 2, 2.625))) return false;
    QSignalSpy settled(&desk, &hostagent::DeskLayout::settled);
    desk.repair({{QStringLiteral("Virtual-remora-1"), 2.625}});
    return (!settled.isEmpty() || settled.wait()) && settled.first().first().toBool() &&
           desk.hasSnapshot() && kscreenDoctor.applied().isEmpty();
}
#endif

#if defined(REMORA_TEST_SESSION_AUDIO) || defined(REMORA_TEST_APP_CATALOG)
// Puts an environment variable back when the scope ends; one that was unset is unset again.
auto restoresVariable(const char *name) {
    return qScopeGuard([name, wasSet = qEnvironmentVariableIsSet(name), value = qgetenv(name)] {
        if (wasSet)
            qputenv(name, value);
        else
            qunsetenv(name);
    });
}
#endif

#ifdef REMORA_TEST_SESSION_AUDIO
// A stand-in pactl that announces a new stream, number 41, for each line written to its
// `subscribe`: in English in the C locale, translated in any other. As with the kscreen-doctor
// above it is the only program on PATH, so a real sound server is never asked for anything.
// Every call is logged as one line, whatever comes of it.
class StandInPactl {
public:
    // Shell for what load-module does, once it is logged.
    bool install(const QByteArray &onLoad = "echo 7001") {
        const QByteArray script = R"(#!/bin/sh
dir=${0%/*}
printf '%s\n' "$*" >> "$dir/calls"
case "$*" in
load-module\ *) )" + onLoad + R"( ;;
'-f json list sink-inputs')
    while IFS= read -r l || [ -n "$l" ]; do printf '%s\n' "$l"; done < "$dir/streams.json" ;;
move-sink-input\ *)
    printf '%s\n' "$*" >> "$dir/moves"
    if [ -e "$dir/refuse-moves" ]; then exit 1; fi ;;
unload-module\ *) ;;
subscribe)
    printf '%s\n' "$PULSE_SERVER" >> "$dir/servers"
    while read -r l; do
        if [ "$LC_ALL" = C ]; then
            echo "Event 'new' on sink-input #41"
        else
            echo "Ereignis 'neu' auf Sink-Eingabe #41"
        fi
    done ;;
*) exit 1 ;;
esac
)";
        if (!dir_.isValid() || !write(program(), script) ||
            !QFile::setPermissions(program(), QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                                  QFileDevice::ExeOwner))
            return false;
        qputenv("PATH", dir_.path().toLocal8Bit());
        return QStandardPaths::findExecutable(QStringLiteral("pactl")) == program();
    }
    // Before any call this leaves an empty directory, still the only one on PATH.
    bool remove() {
        return QFile::remove(program()) &&
               QStandardPaths::findExecutable(QStringLiteral("pactl")).isEmpty();
    }
    // Puts a parec beside it. Without one there is none on PATH.
    bool addParec(const QByteArray &script, bool executable = true) {
        const QString path = dir_.filePath(QStringLiteral("parec"));
        QFileDevice::Permissions mode = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
        if (executable) mode |= QFileDevice::ExeOwner;
        return write(path, script) && QFile::setPermissions(path, mode);
    }
    // What `list sink-inputs` prints from now on.
    bool lists(const QByteArray &json) {
        return write(dir_.filePath(QStringLiteral("streams.json")), json);
    }
    // Whether moves fail from now on. They are logged either way.
    bool refusesMoves(bool refuse) {
        const QString marker = dir_.filePath(QStringLiteral("refuse-moves"));
        return refuse ? write(marker, "") : QFile::remove(marker);
    }
    // Every move tried so far, oldest first.
    QStringList moves() const { return logged(QStringLiteral("moves")); }
    // The server each `subscribe` was pointed at.
    QStringList servers() const { return logged(QStringLiteral("servers")); }
    // The arguments of every call so far, oldest first. Empty lines count: one is what an argument
    // that ends in a newline leaves behind.
    QStringList calls() const {
        QFile f(dir_.filePath(QStringLiteral("calls")));
        if (!f.open(QIODevice::ReadOnly)) return {};
        QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
        lines.removeLast();  // what follows the last line's end
        return lines;
    }
    // The same without `subscribe`, which runs beside the others and logs in its own time.
    QStringList callsButSubscribe() const {
        QStringList lines = calls();
        lines.removeAll(QStringLiteral("subscribe"));
        return lines;
    }

private:
    QString program() const { return dir_.filePath(QStringLiteral("pactl")); }
    QStringList logged(const QString &name) const {
        QFile f(dir_.filePath(name));
        if (!f.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    }
    static bool write(const QString &path, const QByteArray &data) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size() && f.flush();
    }
    QTemporaryDir dir_;
};

// A client that keeps what it is sent.
class CollectingClient : public QLocalSocket {
public:
    CollectingClient() { setOpenMode(QIODevice::WriteOnly | QIODevice::Unbuffered); }
    QByteArray sent() const { return sent_; }
    // What the next calls of bytesToWrite() return, one value each. After them, and without any,
    // it is the socket's own answer.
    void reportsUnsent(const QList<qint64> &values) {
        unsent_ = values;
        asked_ = 0;
    }
    // How often bytesToWrite() was called since.
    qsizetype timesAsked() const { return asked_; }
    qint64 bytesToWrite() const override {
        return unsent_.value(asked_++, QLocalSocket::bytesToWrite());
    }

protected:
    qint64 writeData(const char *data, qint64 size) override {
        sent_.append(data, size);
        return size;
    }

private:
    QByteArray sent_;
    QList<qint64> unsent_;
    mutable qsizetype asked_ = 0;
};

// The call that loads the sink of this process's session 7.
QString loadOfSession7() {
    return QStringLiteral("load-module module-null-sink sink_name=remora-phone-%1-7 "
                          "sink_properties=device.description=Remora-phone-7")
        .arg(QCoreApplication::applicationPid());
}

// A stream of process `pid`, as `list sink-inputs` prints it; headed for `target` if one is given.
QByteArray streamOf(qint64 pid, int index, const QString &target = {}) {
    QByteArray json = R"({"index":)" + QByteArray::number(index) +
                      R"(,"properties":{"application.process.id":")" + QByteArray::number(pid);
    if (!target.isEmpty()) json += R"(","target.object":")" + target.toUtf8();
    return json + R"("}})";
}

// A child of this process whose name reads like the end of the name in /proc/<pid>/stat and the
// fields after it, with 1 for the parent. It waits on its standard input until this object goes.
class OddlyNamedChild {
public:
    ~OddlyNamedChild() {
        process_.kill();
        process_.waitForFinished();
    }
    bool start() {
        const QByteArray script = "#!/bin/sh\necho up\nread -r l\n";
        QFile program(dir_.filePath(QStringLiteral("x) S 1 (y")));
        if (!dir_.isValid() || !program.open(QIODevice::WriteOnly) ||
            program.write(script) != script.size() ||
            !program.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                    QFileDevice::ExeOwner))
            return false;
        program.close();
        process_.start(program.fileName(), QStringList());
        // Its first output, not its start: a process counts as started a moment before it has its
        // new name.
        if (!process_.waitForReadyRead()) return false;
        QFile stat(QStringLiteral("/proc/%1/stat").arg(pid()));
        return stat.open(QIODevice::ReadOnly) && stat.readAll().contains(" (x) S 1 (y) ");
    }
    qint64 pid() const { return process_.processId(); }

private:
    QTemporaryDir dir_;
    QProcess process_;
};

// 20 ms of 48 kHz stereo s16.
constexpr qsizetype kPcmFrame = 3840;

// A parec that prints what it is fed.
constexpr auto kEchoingParec = "#!/bin/sh\nexec /bin/cat\n";

// Noise, the same on every call: no two frames of it are alike.
QByteArray noise(qsizetype size) {
    QByteArray pcm(size, '\0');
    quint32 state = 7;
    for (char &byte : pcm) {
        state = state * 1103515245u + 12345u;
        byte = char(state >> 16);
    }
    return pcm;
}

// Sends `client` the sound of a session whose parec, the one above, is fed `pcm` in pieces of
// `sizes` and then the rest. Returns once parec has ended and the session has read all it printed.
bool playsTo(CollectingClient *client, const QByteArray &pcm, const QList<qsizetype> &sizes,
             QString *error) {
    qint64 fed = 0, delivered = 0;  // before the session, whose processes may count to its end
    hostagent::SessionAudio audio(7, 128000);
    if (!audio.openSink(error) || !audio.attach(client, error)) return false;
    QProcess *parec = nullptr;
    const auto processes = audio.findChildren<QProcess *>();
    for (QProcess *process : processes)
        if (process->program() == QStringLiteral("parec")) parec = process;
    if (!parec) {
        *error = QStringLiteral("the session has no parec");
        return false;
    }
    // This signal comes just before the one the session reads on, so what is there to read now is
    // what the session is about to take.
    QObject::connect(parec, &QProcess::channelReadyRead, parec,
                     [&delivered, parec] { delivered += parec->bytesAvailable(); });

    QList<QByteArray> pieces;
    qsizetype cut = 0;
    for (const qsizetype size : sizes) {
        pieces << pcm.mid(cut, size);
        cut += size;
    }
    pieces << pcm.mid(cut);
    for (const QByteArray &piece : std::as_const(pieces)) {
        fed += parec->write(piece);
        // The next piece waits until this one is through, so the pipe never joins the two.
        while (delivered < fed) {
            if (parec->waitForReadyRead()) continue;
            *error = QStringLiteral("parec printed %1 of %2 bytes").arg(delivered).arg(fed);
            return false;
        }
    }
    parec->closeWriteChannel();
    const bool ended = parec->waitForFinished() && parec->exitStatus() == QProcess::NormalExit &&
                       parec->exitCode() == 0;
    *error = QStringLiteral("parec printed %1 of %2 bytes and %3")
                 .arg(delivered)
                 .arg(pcm.size())
                 .arg(ended ? QStringLiteral("ended") : QStringLiteral("did not end well"));
    return ended && delivered == pcm.size();
}

// The time of each frame in an audio stream. Nothing unless the stream is START, CONFIG and then
// only frames, each with a time and with sound.
std::optional<QList<quint64>> frameTimes(const QByteArray &stream) {
    using Event = mirror::StreamDemuxer::Event;
    mirror::StreamDemuxer demux(mirror::StreamDemuxer::Kind::Audio);
    demux.feed(stream);
    if (demux.next() != Event::Started || demux.next() != Event::Packet ||
        !demux.takePacket().config)
        return std::nullopt;
    QList<quint64> times;
    Event event = demux.next();
    for (; event == Event::Packet; event = demux.next()) {
        const mirror::MediaPacket frame = demux.takePacket();
        if (frame.config || !frame.ptsUs || frame.payload.isEmpty()) return std::nullopt;
        times << *frame.ptsUs;
    }
    if (event != Event::NeedMoreData) return std::nullopt;
    return times;
}
#endif

}  // namespace

class TestHostAgent : public QObject {
    Q_OBJECT
#ifdef REMORA_TEST_APP_CATALOG
public:
    // Runs before the application is made. Pixmaps need a QGuiApplication: this one opens no
    // display, which a desk's platform theme may do on its own, and no scale or DPI set for the
    // desk changes the size of what a case draws.
    static void initMain() {
        qputenv("QT_QPA_PLATFORM", "offscreen");
        for (const char *name : {"QT_QPA_PLATFORMTHEME", "QT_SCALE_FACTOR",
                                 "QT_SCREEN_SCALE_FACTORS", "QT_FONT_DPI", "QT_USE_PHYSICAL_DPI"})
            qunsetenv(name);
    }

#endif
private slots:
    // The phone's screen on Windows: the preset mode closest in shape, then in size; both
    // orientations; Windows' scale steps from Android's density.
    void windowsModes() {
        using namespace remora::hostagent::win;
        const QList<QSize> modes = presetModes();
        QVERIFY(modes.size() <= kMostVddModes && modes.size() >= 40);
        for (const QSize m : modes) QVERIFY(m.width() % 8 == 0 && m.height() % 8 == 0);
        // A Pixel at Full, portrait and landscape: 20:9-ish at 2400.
        QCOMPARE(pickMode(modes, QSize(1080, 2404)), QSize(1080, 2400));
        QCOMPARE(pickMode(modes, QSize(2404, 1080)), QSize(2400, 1080));
        // The phone app's Balanced and Light sizes keep their long side.
        QCOMPARE(pickMode(modes, QSize(862, 1920)).height(), 1920);
        QCOMPARE(pickMode(modes, QSize(574, 1280)).height(), 1280);
        // A shape between presets takes the closer one, and the shape before the size.
        const QSize odd = pickMode(modes, QSize(1000, 2000));  // 2:1
        QCOMPARE(double(odd.width()) / odd.height(), 0.5);
        QVERIFY(pickMode({}, QSize(1080, 2400)).isEmpty());
        QCOMPARE(windowsScalePercent(160), 100);
        QCOMPARE(windowsScalePercent(390), 250);  // 244%
        QCOMPARE(windowsScalePercent(420), 250);  // 262%
        QCOMPARE(windowsScalePercent(560), 350);
        QCOMPARE(windowsScalePercent(1200), 500);
        const QByteArray xml = vddSettingsXml(modes, 1);
        QCOMPARE(xml.count("<resolution>"), qsizetype(modes.size()));
        QVERIFY(xml.contains("<count>1</count>"));
    }

    // The phone's keys on Windows: evdev codes as the PC scancodes SendInput takes.
    void windowsScancodes() {
        using namespace remora::hostagent::win;
        QCOMPARE(scancodeFor(1), (Scancode{0x01, false}));    // KEY_ESC
        QCOMPARE(scancodeFor(30), (Scancode{0x1e, false}));   // KEY_A
        QCOMPARE(scancodeFor(28), (Scancode{0x1c, false}));   // KEY_ENTER
        QCOMPARE(scancodeFor(88), (Scancode{0x58, false}));   // KEY_F12
        QCOMPARE(scancodeFor(103), (Scancode{0x48, true}));   // KEY_UP
        QCOMPARE(scancodeFor(111), (Scancode{0x53, true}));   // KEY_DELETE
        QCOMPARE(scancodeFor(125), (Scancode{0x5b, true}));   // KEY_LEFTMETA
        QVERIFY(!scancodeFor(0));
        QVERIFY(!scancodeFor(240));                           // KEY_UNKNOWN
    }

    // A Windows app's parsing name survives a list-apps line, which splits on a double space.
    void windowsAppIds() {
        using namespace remora::hostagent::win;
        for (const QString &name :
             {QStringLiteral("Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"),
              QStringLiteral("{6D809377-6AF0-444B-8957-A3773F02200E}\\Remora\\remora-gui.exe"),
              QStringLiteral("C:\\Program Files\\Two  Spaces\\a b.exe"),
              QStringLiteral("100% %20 literal%"), QStringLiteral("%2"), QStringLiteral("")}) {
            const QString id = appIdFromParsingName(name);
            QVERIFY2(!id.contains(QLatin1Char(' ')), qPrintable(id));
            QCOMPARE(parsingNameFromAppId(id), name);
        }
    }

    void parsesKScreen() {
        const auto outs = outputs::parseKScreenJson(kscreen(true));
        QCOMPARE(outs.size(), 4);
        QCOMPARE(outs[0].name, QStringLiteral("DP-1"));
        QCOMPARE(outs[0].pixelSize, QSize(3840, 2160));
        QCOMPARE(outs[0].logicalSize(), QSize(1920, 1080));
        QVERIFY(!outs[0].hdr);
        QVERIFY(outs[1].hdr);
        QVERIFY(!outs[2].enabled);
        // No "enabled" key: connected stands in.
        QVERIFY(outs[3].enabled);
        QCOMPARE(outs[3].priority, 2);
        QVERIFY(outputs::parseKScreenJson("not json").isEmpty());
    }

    void logicalSizeRotatesAndRoundsUp() {
        outputs::OutputState s;
        s.pixelSize = {1080, 2400};
        s.scale = 2.625;
        QCOMPARE(s.logicalSize(), QSize(412, 915));  // 411.43 × 914.29, rounded up
        s.rotation = 8;
        QCOMPARE(s.logicalSize(), QSize(915, 412));
    }

    // The measured case: KWin moved nothing this time but handed the virtual output priority 2,
    // pushing the second monitor to 3 — a panel would follow it onto the phone's screen.
    void repairsPrioritiesAndParksTheVirtualOutput() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        const auto now = outputs::parseKScreenJson(kscreen(true));
        const QStringList args =
            outputs::repairArgs(before, now, {{QStringLiteral("Virtual-remora-1"), 2.625}});
        // Right of the bounding box (HDMI-A-1 ends at 474 + 3840), top-aligned with the desk.
        QCOMPARE(args, (QStringList{
            QStringLiteral("output.DP-1.priority.2"),
            QStringLiteral("output.Virtual-remora-1.position.4314,0"),
            QStringLiteral("output.Virtual-remora-1.priority.3"),
            QStringLiteral("output.Virtual-remora-1.scale.2.625"),
        }));
    }

    void movedMonitorsGoBack() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        QByteArray moved = kscreen(true);
        moved.replace(R"("pos":{"x":474,"y":1011})", R"("pos":{"x":0,"y":0})");
        const QStringList args = outputs::repairArgs(before, outputs::parseKScreenJson(moved),
                                                     {{QStringLiteral("Virtual-remora-1"), 1.0}});
        QVERIFY(args.contains(QStringLiteral("output.HDMI-A-1.position.474,1011")));
    }

    // KWin saved the corrected layout last time and applied it again: nothing to do.
    void settledLayoutIsANoOp() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        const auto now = outputs::parseKScreenJson(kscreen(true, 4314, 3, 2, 2.625));
        QVERIFY(outputs::repairArgs(before, now, {{QStringLiteral("Virtual-remora-1"), 2.625}})
                    .isEmpty());
    }

    // A scale off KWin's 120ths grid (a reduced session size: 320 dpi scaled to 109) is asked for
    // as the step KWin will store, and the stored step counts as settled.
    void fractionalScaleUsesKWinSteps() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        const auto unscaled = outputs::parseKScreenJson(kscreen(true, 4314, 3, 2, 1.0));
        QCOMPARE(outputs::repairArgs(before, unscaled, {{QStringLiteral("Virtual-remora-1"), 0.68125}}),
                 QStringList{QStringLiteral("output.Virtual-remora-1.scale.0.683333")});
        const auto stored = outputs::parseKScreenJson(kscreen(true, 4314, 3, 2, 82 / 120.0));
        QVERIFY(outputs::repairArgs(before, stored, {{QStringLiteral("Virtual-remora-1"), 0.68125}})
                    .isEmpty());
    }

    // Two phones: the second parks after the first, one priority lower.
    void scaleFitsTheAppsMinimum() {
        // Elisa (minimum 612x459) on a Pixel 10 Pro XL at its own 480 dpi, scale 3: 448x997
        // logical upright, 997x448 sideways, and KWin kept her on the desk.
        const QSize elisa(612, 459);
        const double upright = outputs::fitScale({1344, 2992}, elisa);
        const double sideways = outputs::fitScale({2992, 1344}, elisa);
        QCOMPARE(upright, 263 / 120.0);  // 1344 / 612 = 2.196, down to a step
        QCOMPARE(sideways, 351 / 120.0);  // 1344 / 459 = 2.928
        QVERIFY(1344 / upright >= 612 && 1344 / sideways >= 459);
        // Nothing to fit, or no output: no limit.
        QVERIFY(std::isinf(outputs::fitScale({1344, 2992}, {})));
        QVERIFY(std::isinf(outputs::fitScale({}, elisa)));
        // A desktop-sized minimum is not followed below half scale.
        QCOMPARE(outputs::fitScale({1344, 2992}, {3000, 2000}), 0.5);
    }

    // A phone held sideways with its keyboard open, at a reduced session size, asks for 720x148.
    void smallViewsGrowToWhatTheComputerCanShow_data() {
        QTest::addColumn<QSize>("asked");
        QTest::addColumn<int>("askedDpi");
        QTest::addColumn<QSize>("used");  // invalid: nothing
        QTest::addColumn<int>("usedDpi");
        constexpr int huge = std::numeric_limits<int>::max();
        const QSize nothing;
        QTest::newRow("sideways") << QSize(720, 148) << 129 << QSize(972, 200) << 174;
        QTest::newRow("upright") << QSize(148, 720) << 129 << QSize(200, 972) << 174;
        QTest::newRow("no density") << QSize(720, 148) << 0 << QSize(972, 200) << 0;
        QTest::newRow("both sides small") << QSize(150, 150) << 100 << QSize(200, 200) << 133;
        QTest::newRow("one pixel short") << QSize(199, 200) << 160 << QSize(200, 200) << 161;
        QTest::newRow("grows to the limit") << QSize(4096, 100) << 160 << QSize(8192, 200) << 320;
        QTest::newRow("huge density") << QSize(720, 148) << huge << QSize(972, 200) << huge;
        QTest::newRow("a phone") << QSize(1080, 2400) << 420 << QSize(1080, 2400) << 420;
        QTest::newRow("smallest") << QSize(200, 200) << 160 << QSize(200, 200) << 160;
        QTest::newRow("largest") << QSize(8192, 8192) << 0 << QSize(8192, 8192) << 0;
        QTest::newRow("odd sides") << QSize(1081, 2401) << 420 << QSize(1081, 2401) << 420;
        QTest::newRow("grows past the limit") << QSize(8192, 100) << 160 << nothing << 0;
        QTest::newRow("just past the limit") << QSize(4097, 100) << 160 << nothing << 0;
        QTest::newRow("too wide") << QSize(9000, 1000) << 160 << nothing << 0;
        QTest::newRow("too tall") << QSize(1000, 8193) << 160 << nothing << 0;
        QTest::newRow("huge") << QSize(huge, 148) << 129 << nothing << 0;
        QTest::newRow("no width") << QSize(0, 500) << 160 << nothing << 0;
        QTest::newRow("no height") << QSize(500, 0) << 160 << nothing << 0;
        QTest::newRow("negative") << QSize(-720, 148) << 160 << nothing << 0;
    }

    void smallViewsGrowToWhatTheComputerCanShow() {
        QFETCH(QSize, asked);
        QFETCH(int, askedDpi);
        QFETCH(QSize, used);
        QFETCH(int, usedDpi);
        const auto view = outputs::outputForView(asked, askedDpi);
        QCOMPARE(view.has_value(), used.isValid());
        if (!view) return;
        QCOMPARE(view->pixels, used);
        QCOMPARE(view->dpi, usedDpi);
    }

    // No short side may round to 199, and then to 198 once even.
    void grownViewsAreExactlyTheSmallestSide() {
        for (int side = 1; side < 200; ++side) {
            const auto sideways = outputs::outputForView({side * 3, side}, 0);
            const auto upright = outputs::outputForView({side, side * 3}, 0);
            QVERIFY(sideways && upright);
            QCOMPARE(sideways->pixels, QSize(600, 200));
            QCOMPARE(upright->pixels, QSize(200, 600));
        }
    }

    void secondVirtualOutputStacks() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        QByteArray two = kscreen(true, 4314, 3, 2, 2.625);
        two.chop(2);  // "]}"
        two += R"(,{"name":"Virtual-remora-2","connected":true,"pos":{"x":0,"y":0},"scale":1,
                  "priority":4,"rotation":1,"currentModeId":"0",
                  "modes":[{"id":"0","size":{"width":1200,"height":2000}}]}]})";
        const QStringList args = outputs::repairArgs(
            before, outputs::parseKScreenJson(two),
            {{QStringLiteral("Virtual-remora-1"), 2.625}, {QStringLiteral("Virtual-remora-2"), 2}});
        QCOMPARE(args, (QStringList{QStringLiteral("output.Virtual-remora-2.position.4726,0"),
                                    QStringLiteral("output.Virtual-remora-2.scale.2")}));
    }

    // A phone that does not extend the desk stands a gap away from everything, after the ones
    // that do, so the desk's pointer cannot reach it and no extension is cut off behind it.
    void apartOutputStandsOffTheDesk() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        QByteArray two = kscreen(true, 4314, 3, 2, 2.625);
        two.chop(2);  // "]}"
        two += R"(,{"name":"Virtual-remora-2","connected":true,"pos":{"x":0,"y":0},"scale":1,
                  "priority":4,"rotation":1,"currentModeId":"0",
                  "modes":[{"id":"0","size":{"width":1200,"height":2000}}]}]})";
        const QStringList args = outputs::repairArgs(
            before, outputs::parseKScreenJson(two),
            {{QStringLiteral("Virtual-remora-1"), 2.625, true}, {QStringLiteral("Virtual-remora-2"), 2}});
        // remora-2 extends the desk at its edge (4314), 600 logical wide; remora-1 is kApartGap on.
        QCOMPARE(args, (QStringList{QStringLiteral("output.Virtual-remora-2.position.4314,0"),
                                    QStringLiteral("output.Virtual-remora-2.priority.3"),
                                    QStringLiteral("output.Virtual-remora-2.scale.2"),
                                    QStringLiteral("output.Virtual-remora-1.position.%1,0")
                                        .arg(4314 + 600 + outputs::kApartGap),
                                    QStringLiteral("output.Virtual-remora-1.priority.4")}));
    }

    // A mirrored desk: the second monitor shows the first's picture. Its stored position and
    // priority are not what is on screen, and setting them would end the mirroring — so the repair
    // never names it, and it does not widen the desk the virtual output is parked beside.
    void mirroredOutputIsLeftAlone() {
        auto mirrored = [](QByteArray json) {
            json.replace(R"("name":"HDMI-A-1","enabled":true,"connected":true,)",
                         R"("name":"HDMI-A-1","enabled":true,"connected":true,"replicationSource":7,)");
            return json;
        };
        const auto before = outputs::parseKScreenJson(mirrored(kscreen(false)));
        QCOMPARE(before[1].replicationSource, 7);
        // The virtual output where the old repair put it: right of the mirror's stored geometry.
        QByteArray moved = mirrored(kscreen(true, 4314, 3, 2, 1.0));
        moved.replace(R"("pos":{"x":474,"y":1011})", R"("pos":{"x":0,"y":0})");
        const QStringList args = outputs::repairArgs(before, outputs::parseKScreenJson(moved),
                                                     {{QStringLiteral("Virtual-remora-1"), 1.0}});
        for (const QString &a : args) QVERIFY2(!a.contains(QStringLiteral("HDMI-A-1")), qPrintable(a));
        // Parked right of DP-1 alone (1920 logical wide), not of the mirror's stored geometry.
        QVERIFY(args.contains(QStringLiteral("output.Virtual-remora-1.position.1920,0")));
    }

    // Not listed yet (KWin announces the output a moment after the stream): skipped, not guessed.
    void unlistedVirtualOutputIsSkipped() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        QVERIFY(outputs::repairArgs(before, before, {{QStringLiteral("Virtual-remora-1"), 2}})
                    .isEmpty());
    }

    // The restore path: when the last phone session ends, or the agent stops, the desk is put back
    // as snapshotted with no outputs of ours. A monitor KWin moved and one whose priority it changed
    // go back; the virtual output KWin still lists is never named; a desk as snapshotted is a no-op.
    void restoreWithNoOutputsOfOurs() {
        const auto before = outputs::parseKScreenJson(kscreen(false));
        // KWin handed the virtual output priority 2 (DP-1 pushed to 3) and moved HDMI-A-1.
        QByteArray moved = kscreen(true);
        moved.replace(R"("pos":{"x":474,"y":1011})", R"("pos":{"x":0,"y":0})");
        const auto now = outputs::parseKScreenJson(moved);
        QCOMPARE(now.size(), 4);
        QCOMPARE(now[3].name, QStringLiteral("Virtual-remora-1"));
        const QStringList args = outputs::repairArgs(before, now, {});
        QCOMPARE(args, (QStringList{QStringLiteral("output.DP-1.priority.2"),
                                    QStringLiteral("output.HDMI-A-1.position.474,1011")}));
        for (const QString &a : args)
            QVERIFY2(!a.contains(QStringLiteral("Virtual-remora")), qPrintable(a));
        // The virtual output listed at a position and priority that clash with nothing of the desk:
        // still never named, and the monitors as snapshotted ask for nothing.
        const auto parked = outputs::parseKScreenJson(kscreen(true, 4314, 3, 2, 2.625));
        QVERIFY(outputs::repairArgs(before, parked, {}).isEmpty());
        // The desk exactly as snapshotted.
        QVERIFY(outputs::repairArgs(before, before, {}).isEmpty());
        QCOMPARE(outputs::repairArgs(before, outputs::parseKScreenJson(kscreen(false)), {}),
                 QStringList{});
    }

#ifdef REMORA_TEST_DESK_LAYOUT
    // KWin lists the new output a moment after the session asks for it: nothing is applied or
    // reported until then, and settled only comes from a look that shows the repair took. The
    // session places its input by that look.
    void repairWaitsForTheOutputAndAppliesOnce() {
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        const QString ours = QStringLiteral("Virtual-remora-1");
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install(StandInKScreen::kPrintLayout, StandInKScreen::kTakeLayout));
        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        hostagent::DeskLayout desk;
        QString error;
        QVERIFY2(desk.snapshot(&error), qPrintable(error));
        QCOMPARE(desk.primaryOutput(), QStringLiteral("HDMI-A-1"));
        QVERIFY(!desk.geometryOf(ours));

        QSignalSpy settled(&desk, &hostagent::DeskLayout::settled);
        // An apply this early, even one with no arguments, has no layout to take and fails.
        desk.repair({{ours, 2.625}});
        QCOMPARE(settled.count(), 0);
        QCOMPARE(kscreenDoctor.applied(), QStringList{});

        QVERIFY(kscreenDoctor.listsOnceApplied(kscreen(true, 4314, 3, 2, 2.625)));
        QVERIFY(kscreenDoctor.lists(kscreen(true)));
        settled.wait();
        QCOMPARE(settled.count(), 1);
        QCOMPARE(settled.first(), (QVariantList{true, QString()}));
        QCOMPARE(kscreenDoctor.applied(),
                 QStringList{QStringLiteral("output.DP-1.priority.2 "
                                            "output.Virtual-remora-1.position.4314,0 "
                                            "output.Virtual-remora-1.priority.3 "
                                            "output.Virtual-remora-1.scale.2.625")});
        QCOMPARE(desk.geometryOf(ours).value_or(QRect()), QRect(4314, 0, 412, 915));
    }

    // KWin put the output where it was last time: settled before repair returns, nothing applied.
    void repairOfASettledDeskAppliesNothing() {
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        hostagent::DeskLayout desk;
        QString error;
        QVERIFY2(desk.snapshot(&error), qPrintable(error));

        QVERIFY(kscreenDoctor.lists(kscreen(true, 4314, 3, 2, 2.625)));
        QSignalSpy settled(&desk, &hostagent::DeskLayout::settled);
        desk.repair({{QStringLiteral("Virtual-remora-1"), 2.625}});
        QCOMPARE(settled.count(), 1);
        QCOMPARE(settled.first(), (QVariantList{true, QString()}));
        QCOMPARE(kscreenDoctor.applied(), QStringList{});
    }

    // The phone changes its scale, or a second phone arrives, before KWin has taken the layout
    // asked for: the newer layout is applied at once, not held back as a repeat of the older one,
    // and the two repairs report once, for the newer.
    void laterRepairSupersedesOneInProgress() {
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        const QString ours = QStringLiteral("Virtual-remora-1");
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        hostagent::DeskLayout desk;
        QString error;
        QVERIFY2(desk.snapshot(&error), qPrintable(error));

        QVERIFY(kscreenDoctor.lists(kscreen(true)));
        QSignalSpy settled(&desk, &hostagent::DeskLayout::settled);
        // No event loop between the two, so no look of the poll timer's can apply anything.
        desk.repair({{ours, 2.625}});
        desk.repair({{ours, 2}});
        const QStringList applied{QStringLiteral("output.DP-1.priority.2 "
                                                 "output.Virtual-remora-1.position.4314,0 "
                                                 "output.Virtual-remora-1.priority.3 "
                                                 "output.Virtual-remora-1.scale.2.625"),
                                  QStringLiteral("output.DP-1.priority.2 "
                                                 "output.Virtual-remora-1.position.4314,0 "
                                                 "output.Virtual-remora-1.priority.3 "
                                                 "output.Virtual-remora-1.scale.2")};
        QCOMPARE(kscreenDoctor.applied(), applied);
        QCOMPARE(settled.count(), 0);

        QVERIFY(kscreenDoctor.lists(kscreen(true, 4314, 3, 2, 2.0)));
        QVERIFY(settled.wait());
        // The superseded repair sends no report of its own after that one.
        QVERIFY(!settled.wait(300));
        QCOMPARE(settled.count(), 1);
        QCOMPARE(settled.first(), (QVariantList{true, QString()}));
        QCOMPARE(kscreenDoctor.applied(), applied);
        QCOMPARE(desk.geometryOf(ours).value_or(QRect()), QRect(4314, 0, 540, 1200));
    }

    // The session ends with the desk in place, the user moves a monitor, and the agent stops: the
    // monitor stays where the user put it.
    void restoreForgetsADeskThatIsBack() {
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        hostagent::DeskLayout desk;
        QVERIFY(openSession(kscreenDoctor, desk));

        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList{});
        const bool kept = desk.hasSnapshot();

        QVERIFY(kscreenDoctor.lists(movedDesk()));
        desk.restore();
        QCOMPARE(kscreenDoctor.applied().join(QLatin1Char('\n')), QString());  // names the call
        QVERIFY(!kept);
    }

    // The agent stops with two sessions open: the first one's restore runs with the second's output
    // still listed, and the second's still has the snapshot to put the desk back from.
    void restoreKeepsTheSnapshotWhileOursIsListed() {
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        hostagent::DeskLayout desk;
        QVERIFY(openSession(kscreenDoctor, desk));
        // Virtual-remora-2 is gone by the time restore looks; Virtual-remora-1 is not.
        desk.repair({{QStringLiteral("Virtual-remora-1"), 2.625},
                     {QStringLiteral("Virtual-remora-2"), 2}});
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList{});
        QVERIFY(desk.hasSnapshot());

        // Kept as well when there was something to put back, and that worked.
        QVERIFY(kscreenDoctor.lists(kscreen(true, 4314, 3, 2, 2.625)
                                        .replace(R"("pos":{"x":474,"y":1011})",
                                                 R"("pos":{"x":0,"y":0})")));
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList{kMoveBack});
        QVERIFY(desk.hasSnapshot());

        QVERIFY(kscreenDoctor.lists(movedDesk()));
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), (QStringList{kMoveBack, kMoveBack}));
        QVERIFY(!desk.hasSnapshot());
    }

    void restoreKeepsTheSnapshotWhenItFails_data() {
        QTest::addColumn<QByteArray>("onQuery");
        QTest::addColumn<QByteArray>("onApply");
        QTest::addColumn<bool>("installed");
        QTest::addColumn<int>("tried");  // applies the failing restore gets as far as
        const QByteArray print = StandInKScreen::kPrintLayout, ok = "exit 0";
        QTest::newRow("apply-exits-1") << print << QByteArray("exit 1") << true << 1;
        QTest::newRow("apply-killed") << print << QByteArray("kill -KILL $$") << true << 1;
        QTest::newRow("query-exits-1") << print + "\nexit 1" << ok << true << 0;
        QTest::newRow("query-killed") << print + "\nkill -KILL $$" << ok << true << 0;
        QTest::newRow("query-prints-nothing") << QByteArray("exit 0") << ok << true << 0;
        QTest::newRow("query-cut-short")
            << QByteArray(R"(printf '{"outputs":[{"name":"DP-1",')") << ok << true << 0;
        QTest::newRow("query-lists-no-outputs")
            << QByteArray(R"(printf '{"outputs":[]}')") << ok << true << 0;
        QTest::newRow("not-installed") << print << ok << false << 0;
    }

    // Without an answer, or with the apply refused, the desk is not back: the next call tries again.
    void restoreKeepsTheSnapshotWhenItFails() {
        QFETCH(QByteArray, onQuery);
        QFETCH(QByteArray, onApply);
        QFETCH(bool, installed);
        QFETCH(int, tried);
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        hostagent::DeskLayout desk;
        QVERIFY(openSession(kscreenDoctor, desk));

        QVERIFY(kscreenDoctor.lists(movedDesk()));
        QVERIFY(installed ? kscreenDoctor.install(onQuery, onApply) : kscreenDoctor.remove());
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList(tried, kMoveBack));
        QVERIFY(desk.hasSnapshot());

        QVERIFY(kscreenDoctor.install());
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList(tried + 1, kMoveBack));
        QVERIFY(!desk.hasSnapshot());
    }

    void restorePutsAMovedMonitorBackOnce_data() {
        QTest::addColumn<QByteArray>("listed");
        QTest::newRow("no-virtual-output") << movedDesk();
        // Not ours, though its name starts with the name of one that is.
        QTest::newRow("longer-name")
            << kscreen(true, 4314, 3, 2, 2.625)
                   .replace(R"("pos":{"x":474,"y":1011})", R"("pos":{"x":0,"y":0})")
                   .replace("Virtual-remora-1", "Virtual-remora-10");
    }

    void restorePutsAMovedMonitorBackOnce() {
        QFETCH(QByteArray, listed);
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        hostagent::DeskLayout desk;
        QVERIFY(openSession(kscreenDoctor, desk));

        QVERIFY(kscreenDoctor.lists(listed));
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList{kMoveBack});
        QVERIFY(!desk.hasSnapshot());
        // The stand-in still lists the monitor as moved, so a snapshot left over would show here.
        desk.restore();
        QCOMPARE(kscreenDoctor.applied(), QStringList{kMoveBack});
    }

    void snapshotSaysWhyItFailed_data() {
        QTest::addColumn<QByteArray>("onQuery");
        QTest::addColumn<bool>("installed");
        QTest::addColumn<QString>("reason");
        const QByteArray print = StandInKScreen::kPrintLayout;
        QTest::newRow("killed") << QByteArray("kill -KILL $$") << true
                                << QStringLiteral("it crashed");
        QTest::newRow("killed-after-a-message")
            << QByteArray("echo 'no backend' >&2\nkill -KILL $$") << true
            << QStringLiteral("it crashed");
        QTest::newRow("exits-3") << QByteArray("exit 3") << true << QStringLiteral("exit code 3");
        QTest::newRow("exits-3-with-a-blank-message")
            << QByteArray("echo ' ' >&2\nexit 3") << true << QStringLiteral("exit code 3");
        QTest::newRow("exits-3-with-a-message") << QByteArray("echo 'no backend' >&2\nexit 3")
                                                << true << QStringLiteral("no backend");
        QTest::newRow("exits-3-with-a-layout")
            << print + "\nexit 3" << true << QStringLiteral("exit code 3");
        QTest::newRow("prints-nothing")
            << QByteArray("exit 0") << true << QStringLiteral("it printed nothing");
        QTest::newRow("not-installed") << print << false << QStringLiteral("not installed");
    }

    // The phone shows this text when its session is refused, so it always carries a reason.
    void snapshotSaysWhyItFailed() {
        QFETCH(QByteArray, onQuery);
        QFETCH(bool, installed);
        QFETCH(QString, reason);
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install(onQuery));
        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        QVERIFY(installed || kscreenDoctor.remove());
        hostagent::DeskLayout desk;
        QString error;
        QVERIFY(!desk.snapshot(&error));
        QCOMPARE(error, QStringLiteral("kscreen-doctor -j failed: ") + reason);
    }

    void repairSaysWhyTheApplyFailed_data() {
        QTest::addColumn<QByteArray>("onQuery");
        QTest::addColumn<QByteArray>("onApply");
        QTest::addColumn<QString>("reason");
        const QByteArray print = StandInKScreen::kPrintLayout;
        QTest::newRow("exits-3") << print << QByteArray("exit 3") << QStringLiteral("exit code 3");
        QTest::newRow("exits-3-with-a-message") << print << QByteArray("echo 'no backend' >&2\nexit 3")
                                                << QStringLiteral("no backend");
        QTest::newRow("killed") << print << QByteArray("kill -KILL $$")
                                << QStringLiteral("it crashed");
        // Answers -j, and cannot be started again after that.
        QTest::newRow("not-installed")
            << print + "\nprintf '#!%s/none\\n' \"$dir\" > \"$0\"; exit 0" << QByteArray("exit 0")
            << QStringLiteral("not installed");
    }

    void repairSaysWhyTheApplyFailed() {
        QFETCH(QByteArray, onQuery);
        QFETCH(QByteArray, onApply);
        QFETCH(QString, reason);
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        hostagent::DeskLayout desk;
        QString error;
        QVERIFY2(desk.snapshot(&error), qPrintable(error));

        QVERIFY(kscreenDoctor.install(onQuery, onApply));
        QVERIFY(kscreenDoctor.lists(kscreen(true)));
        QSignalSpy settled(&desk, &hostagent::DeskLayout::settled);
        desk.repair({{QStringLiteral("Virtual-remora-1"), 2.625}});
        QCOMPARE(settled.count(), 1);
        QCOMPARE(settled.first(),
                 (QVariantList{false, QStringLiteral("kscreen-doctor output.DP-1.priority.2 "
                                                     "output.Virtual-remora-1.position.4314,0 "
                                                     "output.Virtual-remora-1.priority.3 "
                                                     "output.Virtual-remora-1.scale.2.625 "
                                                     "failed: ") + reason}));
        // The failure ended the polling: no second report follows.
        QVERIFY(!settled.wait(300));
    }

    void repairGivesUpAndSaysWhy_data() {
        QTest::addColumn<QByteArray>("listed");
        QTest::addColumn<QStringList>("applied");
        QTest::addColumn<QString>("detail");
        const QString args = QStringLiteral("output.DP-1.priority.2 "
                                            "output.Virtual-remora-1.position.4314,0 "
                                            "output.Virtual-remora-1.priority.3 "
                                            "output.Virtual-remora-1.scale.2.625");
        QTest::newRow("never-listed") << kscreen(false) << QStringList{}
                                      << QStringLiteral("KWin never listed the virtual output");
        // Applied on the first look, then again on every fifth.
        QTest::newRow("never-taken") << kscreen(true) << QStringList(5, args)
                                     << QStringLiteral("KWin did not take the layout: ") + args;
    }

    // The desk never comes to look as asked: twenty tries, then one report on the look after them,
    // and nothing more. Its text is all there is to explain a misplaced screen.
    void repairGivesUpAndSaysWhy() {
        QFETCH(QByteArray, listed);
        QFETCH(QStringList, applied);
        QFETCH(QString, detail);
        const auto restorePath = qScopeGuard([path = qgetenv("PATH")] { qputenv("PATH", path); });
        StandInKScreen kscreenDoctor;
        QVERIFY(kscreenDoctor.install());
        QVERIFY(kscreenDoctor.lists(kscreen(false)));
        hostagent::DeskLayout desk(nullptr, 1);
        QString error;
        QVERIFY2(desk.snapshot(&error), qPrintable(error));
        const qsizetype snapshotLooks = kscreenDoctor.looks();
        QCOMPARE(snapshotLooks, 1);

        QVERIFY(kscreenDoctor.lists(listed));
        QSignalSpy settled(&desk, &hostagent::DeskLayout::settled);
        desk.repair({{QStringLiteral("Virtual-remora-1"), 2.625}});
        QVERIFY(settled.wait(30000));
        QCOMPARE(settled.count(), 1);
        QCOMPARE(settled.first(), (QVariantList{false, detail}));
        QCOMPARE(kscreenDoctor.looks() - snapshotLooks, 21);
        QCOMPARE(kscreenDoctor.applied(), applied);

        // Still polling, it would look again within this time.
        QTest::qWait(50);
        QCOMPARE(settled.count(), 1);
        QCOMPARE(kscreenDoctor.looks() - snapshotLooks, 21);
        QCOMPARE(kscreenDoctor.applied(), applied);
    }
#endif

#ifdef REMORA_TEST_APP_CATALOG
    void takesTheFirstIconThemeNamed_data() {
        // The user's kdeglobals, then the later directories' in order; a null one is not there.
        QTest::addColumn<QByteArrayList>("files");
        QTest::addColumn<QString>("theme");
        const QByteArray none, noIcons = "[General]\nColorScheme=BreezeDark\n",
                               empty = "[Icons]\nTheme=\n", oxygen = "[Icons]\nTheme=oxygen\n",
                               dark = "[Icons]\nTheme=breeze-dark\n";
        const QString breeze = QStringLiteral("breeze"), breezeDark = QStringLiteral("breeze-dark");
        QTest::newRow("user-names-none") << QByteArrayList{noIcons, dark} << breezeDark;
        QTest::newRow("both-name-one") << QByteArrayList{oxygen, dark} << QStringLiteral("oxygen");
        QTest::newRow("user-names-an-empty-one") << QByteArrayList{empty, dark} << breezeDark;
        QTest::newRow("no-files") << QByteArrayList{} << breeze;
        QTest::newRow("no-file-names-one") << QByteArrayList{empty, noIcons} << breeze;
        QTest::newRow("only-the-third-names-one")
            << QByteArrayList{none, noIcons, dark} << breezeDark;
    }

    // Plasma keeps the icon theme of a global theme in a later kdeglobals than the user's own.
    void takesTheFirstIconThemeNamed() {
        QFETCH(QByteArrayList, files);
        QFETCH(QString, theme);
        const auto restoreHome = restoresVariable("XDG_CONFIG_HOME");
        const auto restoreDirs = restoresVariable("XDG_CONFIG_DIRS");
        const auto restoreIcons = qScopeGuard(
            [name = QIcon::themeName(), fallback = QIcon::fallbackThemeName(),
             paths = QIcon::themeSearchPaths(), fallbackPaths = QIcon::fallbackSearchPaths()] {
                QIcon::setThemeSearchPaths(paths);
                QIcon::setFallbackSearchPaths(fallbackPaths);
                QIcon::setThemeName(name);
                QIcon::setFallbackThemeName(fallback);
            });
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QStringList dirs;
        for (int i = 0; i < 3; ++i) {
            dirs << root.filePath(QString::number(i));
            QVERIFY(QDir().mkpath(dirs.last()));
            const QByteArray content = files.value(i);
            if (content.isNull()) continue;
            QFile f(dirs.last() + QStringLiteral("/kdeglobals"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(content), content.size());
        }
        qputenv("XDG_CONFIG_HOME", dirs.takeFirst().toLocal8Bit());
        qputenv("XDG_CONFIG_DIRS", dirs.join(QLatin1Char(':')).toLocal8Bit());

        // Not the name an earlier row left behind.
        QIcon::setThemeName(QStringLiteral("left-over"));
        QCOMPARE(QIcon::themeName(), QStringLiteral("left-over"));
        hostagent::useDeskIconTheme();
        QCOMPARE(QIcon::themeName(), theme);
    }

    void listsAnAppOnlyWhenItsTryExecIsAProgram_data() {
        // A null TryExec is left out of the entry; a path starts in the case's own directory.
        QTest::addColumn<QString>("tryExec");
        QTest::addColumn<bool>("listed");
        QTest::newRow("no-try-exec") << QString() << true;
        QTest::newRow("empty-try-exec") << QStringLiteral("") << true;
        QTest::newRow("program-on-path") << QStringLiteral("program") << true;
        QTest::newRow("path-to-a-program") << QStringLiteral("/bin/program") << true;
        QTest::newRow("path-to-a-link-to-a-program") << QStringLiteral("/program-link") << true;
        QTest::newRow("name-found-nowhere") << QStringLiteral("program-2") << false;
        QTest::newRow("plain-file-on-path") << QStringLiteral("plain") << false;
        QTest::newRow("path-to-a-link-to-a-folder") << QStringLiteral("/folder-link") << false;
        QTest::newRow("program-only-in-working-directory") << QStringLiteral("script") << false;
        QTest::newRow("path-to-a-plain-file") << QStringLiteral("/bin/plain") << false;
        QTest::newRow("path-to-a-folder") << QStringLiteral("/work/folder") << false;
        QTest::newRow("folder-in-working-directory") << QStringLiteral("folder") << false;
        QTest::newRow("plain-file-in-working-directory") << QStringLiteral("notes") << false;
    }

    // The agent runs in the home directory, where anything may have the name of a missing program.
    void listsAnAppOnlyWhenItsTryExecIsAProgram() {
        QFETCH(QString, tryExec);
        QFETCH(bool, listed);
        const auto restoreHome = restoresVariable("XDG_DATA_HOME");
        const auto restoreDirs = restoresVariable("XDG_DATA_DIRS");
        const auto restorePath = restoresVariable("PATH");
        QTemporaryDir root;
        QVERIFY(root.isValid());
        // After the directory, so that it is left before it is removed.
        const auto restoreWorkingDirectory =
            qScopeGuard([dir = QDir::currentPath()] { QDir::setCurrent(dir); });

        const auto write = [&root](const QString &name, const QByteArray &content,
                                   QFileDevice::Permissions more = {}) {
            QFile f(root.filePath(name));
            return f.open(QIODevice::WriteOnly) && f.write(content) == content.size() &&
                   f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | more);
        };
        for (const char *dir : {"bin", "work/folder", "data/applications"})
            QVERIFY(QDir(root.path()).mkpath(QLatin1String(dir)));
        QVERIFY(write(QStringLiteral("bin/program"), "#!/bin/sh\n", QFileDevice::ExeOwner));
        QVERIFY(write(QStringLiteral("bin/plain"), "#!/bin/sh\n"));
        QVERIFY(write(QStringLiteral("work/script"), "#!/bin/sh\n", QFileDevice::ExeOwner));
        QVERIFY(write(QStringLiteral("work/notes"), "#!/bin/sh\n"));
        QVERIFY(QFile::link(root.filePath(QStringLiteral("bin/program")),
                            root.filePath(QStringLiteral("program-link"))));
        QVERIFY(QFile::link(root.filePath(QStringLiteral("work/folder")),
                            root.filePath(QStringLiteral("folder-link"))));

        QByteArray entry = "[Desktop Entry]\nType=Application\nName=An App\nExec=program\n";
        if (tryExec.startsWith(QLatin1Char('/'))) tryExec.prepend(root.path());
        if (!tryExec.isNull()) entry += "TryExec=" + tryExec.toUtf8() + "\n";
        QVERIFY(write(QStringLiteral("data/applications/an-app.desktop"), entry));

        qputenv("XDG_DATA_HOME", root.filePath(QStringLiteral("data")).toLocal8Bit());
        // Not empty: that would stand for the system's own directories.
        qputenv("XDG_DATA_DIRS", root.filePath(QStringLiteral("no-data")).toLocal8Bit());
        qputenv("PATH", root.filePath(QStringLiteral("bin")).toLocal8Bit());
        QVERIFY(QDir::setCurrent(root.filePath(QStringLiteral("work"))));

        QStringList ids;
        for (const auto &app : hostagent::installedApps()) ids << app.id;
        QCOMPARE(ids, listed ? QStringList{QStringLiteral("an-app")} : QStringList{});
    }

    // The first file for an id decides, so a user's edited or hidden copy of a system app takes
    // effect only while the user's directory is read first.
    void readsTheUsersAppsBeforeTheSystemsInOrder() {
        const auto restoreHome = restoresVariable("XDG_DATA_HOME");
        const auto restoreDirs = restoresVariable("XDG_DATA_DIRS");
        QTemporaryDir root;
        QVERIFY(root.isValid());
        // Sorted either way, these are not in the order of precedence.
        const QString user = QStringLiteral("user"), first = QStringLiteral("system-first"),
                      last = QStringLiteral("system-last");

        // An app has its directory's name, so a failure says which copy was taken.
        const auto install = [&root](const QString &data, const QString &id,
                                     const QByteArray &more = {}) {
            const QString dir = root.filePath(data + QStringLiteral("/applications"));
            const QByteArray entry = "[Desktop Entry]\nType=Application\nExec=program\nName=" +
                                     data.toUtf8() + "\n" + more;
            QFile f(dir + QLatin1Char('/') + id + QStringLiteral(".desktop"));
            return QDir().mkpath(dir) && f.open(QIODevice::WriteOnly) &&
                   f.write(entry) == entry.size();
        };
        const QString everywhere = QStringLiteral("everywhere"), system = QStringLiteral("system"),
                      hidden = QStringLiteral("hidden"), onlyLast = QStringLiteral("only-last");
        for (const QString &data : {user, first, last}) QVERIFY(install(data, everywhere));
        for (const QString &data : {first, last}) QVERIFY(install(data, system));
        QVERIFY(install(user, hidden, "Hidden=true\n"));
        for (const QString &data : {first, last}) QVERIFY(install(data, hidden));
        QVERIFY(install(last, onlyLast));

        qputenv("XDG_DATA_HOME", root.filePath(user).toLocal8Bit());
        qputenv("XDG_DATA_DIRS",
                (root.filePath(first) + QLatin1Char(':') + root.filePath(last)).toLocal8Bit());

        QStringList apps;
        for (const auto &app : hostagent::installedApps())
            apps << app.id + QStringLiteral(" from ") + app.name;
        apps.sort();  // the order of the list is not what is checked here
        // One string: of two lists that differ in length, a failure would print only the lengths.
        const QString listed = apps.join(QStringLiteral(", "));
        const QString expected = QStringLiteral(
            "everywhere from user, only-last from system-last, system from system-first");
        QCOMPARE(listed, expected);

        QVERIFY(!hostagent::findApp(hidden));
        const auto found = hostagent::findApp(onlyLast);
        QVERIFY(found);
        QCOMPARE(found->id, onlyLast);
        QCOMPARE(found->name, last);
    }

    // The phone sends an app's id back to launch it. The id is the way to the file from the
    // applications directory, through a linked directory too; a link back to a parent directory
    // must not list the same app again under a longer id.
    void namesAppsInSubdirectoriesAndBehindLinksOnce() {
        const auto restoreHome = restoresVariable("XDG_DATA_HOME");
        const auto restoreDirs = restoresVariable("XDG_DATA_DIRS");
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString apps = root.filePath(QStringLiteral("data/applications/")),
                      outside = root.filePath(QStringLiteral("outside")),
                      missing = root.filePath(QStringLiteral("missing.desktop"));

        const auto install = [](const QString &file) {
            const QByteArray entry = "[Desktop Entry]\nType=Application\nName=An App\nExec=program\n";
            QFile f(file);
            return f.open(QIODevice::WriteOnly) && f.write(entry) == entry.size();
        };
        for (const QString &dir : {apps + QStringLiteral("kde"),
                                   apps + QStringLiteral("dir.desktop"), outside}) {
            QVERIFY(QDir().mkpath(dir));
            QVERIFY(QFileInfo(dir).isDir());
        }
        QVERIFY(install(apps + QStringLiteral("top.desktop")));
        QVERIFY(install(apps + QStringLiteral("kde/foo.desktop")));
        QVERIFY(install(outside + QStringLiteral("/e.desktop")));

        // Each link is there and leads where it should.
        const auto link = [](const QString &target, const QString &name, const QString &leadsTo) {
            return QFile::link(target, name) && QFileInfo(name).isSymLink() &&
                   QFileInfo(name).isDir() &&
                   QFileInfo(name).canonicalFilePath() == QFileInfo(leadsTo).canonicalFilePath();
        };
        QVERIFY(link(outside, apps + QStringLiteral("vendor"), outside));
        QVERIFY(link(QStringLiteral(".."), apps + QStringLiteral("kde/up"), apps));
        QVERIFY(link(apps, apps + QStringLiteral("self"), apps));
        const QString dangling = apps + QStringLiteral("dangling.desktop");
        QVERIFY(QFile::link(missing, dangling));
        QVERIFY(QFileInfo(dangling).isSymLink());
        QVERIFY(!QFileInfo::exists(dangling));

        qputenv("XDG_DATA_HOME", root.filePath(QStringLiteral("data")).toLocal8Bit());
        // Not empty: that would stand for the system's own directories.
        qputenv("XDG_DATA_DIRS", root.filePath(QStringLiteral("no-data")).toLocal8Bit());

        QStringList ids;
        for (const auto &app : hostagent::installedApps()) ids << app.id;
        ids.sort();  // the order of the list is not what is checked here
        // One string: of two lists that differ in length, a failure would print only the lengths.
        const QString listed = ids.join(QStringLiteral(", "));
        QCOMPARE(listed, QStringLiteral("kde-foo, top, vendor-e"));
    }

    // An icon larger than asked for is scaled down in its own shape; a smaller one stays as it is.
    void scalesAnAppsIconDownButNotUp() {
        const auto restoreHome = restoresVariable("XDG_DATA_HOME");
        const auto restoreDirs = restoresVariable("XDG_DATA_DIRS");
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString apps = root.filePath(QStringLiteral("data/applications/"));
        QVERIFY(QDir().mkpath(apps));

        struct Icon {
            QString id;
            QSize drawn, served;
        };
        const QList<Icon> icons = {{QStringLiteral("small"), QSize(48, 48), QSize(48, 48)},
                                   {QStringLiteral("wide"), QSize(256, 128), QSize(192, 96)},
                                   {QStringLiteral("large"), QSize(512, 512), QSize(192, 192)}};
        for (const Icon &icon : icons) {
            const QString file = root.filePath(icon.id + QStringLiteral(".png"));
            QImage image(icon.drawn, QImage::Format_ARGB32);
            image.fill(Qt::red);
            QVERIFY(image.save(file, "PNG"));
            const QByteArray entry =
                "[Desktop Entry]\nType=Application\nName=An App\nExec=program\nIcon=" +
                file.toUtf8() + "\n";
            QFile f(apps + icon.id + QStringLiteral(".desktop"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(entry), entry.size());
        }

        qputenv("XDG_DATA_HOME", root.filePath(QStringLiteral("data")).toLocal8Bit());
        // Not empty: that would stand for the system's own directories.
        qputenv("XDG_DATA_DIRS", root.filePath(QStringLiteral("no-data")).toLocal8Bit());

        for (const Icon &icon : icons) {
            QString error;
            const QByteArray png = hostagent::appIconPng(icon.id, 192, &error);
            QCOMPARE(error, QString());
            QVERIFY(png.startsWith("\x89PNG\r\n\x1a\n"));
            QImage served;
            QVERIFY(served.loadFromData(png, "PNG"));
            QCOMPARE(served.size(), icon.served);
        }
    }
#endif

#ifdef REMORA_TEST_SESSION_AUDIO
    // A stream that starts later, in a process the session did not launch, is only learnt of from
    // pactl's events, and pactl prints those in the desk's language.
    void movesALaterStreamOnADeskNotInEnglish() {
        const auto restorePath = restoresVariable("PATH");
        const auto restoreLocale = restoresVariable("LC_ALL");
        const auto restoreServer = restoresVariable("PULSE_SERVER");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        QVERIFY(pactl.lists("[]"));
        qputenv("LC_ALL", "de_DE.UTF-8");
        qputenv("PULSE_SERVER", "unix:/stand-in");

        hostagent::SessionAudio audio(1, 128000);
        QString error;
        QVERIFY2(audio.openSink(&error), qPrintable(error));
        const int pid = int(QCoreApplication::applicationPid());
        audio.setProcesses({pid});
        QCOMPARE(pactl.moves(), QStringList{});

        QVERIFY(pactl.lists(R"([{"index":41,"properties":{"application.process.id":")" +
                            QByteArray::number(pid) + R"("}}])"));
        const auto processes = audio.findChildren<QProcess *>();
        QCOMPARE(processes.size(), 1);
        // The agent's own environment reaches it too: without it, it would ask another server.
        QTRY_COMPARE(pactl.servers(), QStringList{QStringLiteral("unix:/stand-in")});
        QCOMPARE(processes.first()->write("\n"), qint64(1));
        QTRY_COMPARE(pactl.moves(),
                     QStringList{QStringLiteral("move-sink-input 41 ") + audio.sinkName()});
    }

    // A browser plays from a child of the process that owns its window, so a child's stream is
    // taken. A parent's is the desk's own, and one headed for the sink already needs no move.
    void movesTheStreamsOfSessionProcessesAndTheirChildren() {
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        OddlyNamedChild child;
        QVERIFY(child.start());
        const int self = int(QCoreApplication::applicationPid());

        hostagent::SessionAudio audio(1, 128000);
        QString error;
        QVERIFY2(audio.openSink(&error), qPrintable(error));
        QVERIFY(pactl.lists("[" + streamOf(self, 43) + "]"));
        audio.setProcesses({int(child.pid())});
        QCOMPARE(pactl.moves(), QStringList{});

        QVERIFY(pactl.lists("[" + streamOf(child.pid(), 41) + "," +
                            streamOf(child.pid(), 42, audio.sinkName()) + "]"));
        audio.setProcesses({self});
        QCOMPARE(pactl.moves(),
                 QStringList{QStringLiteral("move-sink-input 41 ") + audio.sinkName()});
    }

    // A stream is moved once, so one that is sent back to the desk afterwards stays there. A move
    // that failed does not count: the next pass tries again.
    void movesAStreamOnceAndRetriesAFailedMove() {
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        const int self = int(QCoreApplication::applicationPid());
        QVERIFY(pactl.lists("[" + streamOf(self, 41) + "]"));

        hostagent::SessionAudio audio(1, 128000);
        QString error;
        QVERIFY2(audio.openSink(&error), qPrintable(error));
        const QString move = QStringLiteral("move-sink-input 41 ") + audio.sinkName();
        QVERIFY(pactl.refusesMoves(true));
        audio.setProcesses({self});
        QCOMPARE(pactl.moves(), QStringList{move});
        audio.setProcesses({self});
        QCOMPARE(pactl.moves(), QStringList(2, move));

        QVERIFY(pactl.refusesMoves(false));
        audio.setProcesses({self});
        QCOMPARE(pactl.moves(), QStringList(3, move));
        audio.setProcesses({self});
        audio.setProcesses({self});
        QCOMPARE(pactl.moves(), QStringList(3, move));
    }

    // The sink goes with the session: left loaded, it would stay on the desk and keep the app's
    // sound.
    void unloadsItsSinkWhenTheSessionEnds() {
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());

        auto audio = std::make_unique<hostagent::SessionAudio>(7, 128000);
        QString error;
        QVERIFY2(audio->openSink(&error), qPrintable(error));
        const auto processes = audio->findChildren<QProcess *>();
        QCOMPARE(processes.size(), 1);
        QTRY_COMPARE(processes.first()->state(), QProcess::Running);
        QCOMPARE(processes.first()->arguments(), QStringList{QStringLiteral("subscribe")});
        QCOMPARE(pactl.callsButSubscribe(), QStringList{loadOfSession7()});

        audio.reset();
        QCOMPARE(pactl.callsButSubscribe(),
                 (QStringList{loadOfSession7(), QStringLiteral("unload-module 7001")}));
    }

    void leavesNothingWhenTheSinkDoesNotLoad_data() {
        QTest::addColumn<QByteArray>("onLoad");
        QTest::addColumn<bool>("installed");
        QTest::newRow("refused") << QByteArray("exit 1") << true;
        QTest::newRow("refused-after-an-index") << QByteArray("echo 7001; exit 1") << true;
        QTest::newRow("no-pactl") << QByteArray("exit 1") << false;
    }

    // Without a sink there is nothing to listen for, to move a stream to or to unload; an index
    // printed by a load that failed may be another module's.
    void leavesNothingWhenTheSinkDoesNotLoad() {
        QFETCH(QByteArray, onLoad);
        QFETCH(bool, installed);
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install(onLoad));
        if (!installed) QVERIFY(pactl.remove());

        auto audio = std::make_unique<hostagent::SessionAudio>(7, 128000);
        QString error;
        QVERIFY(!audio->openSink(&error));
        QVERIFY(!error.isEmpty());
        // Asked of the object and not only of the log below, which a `subscribe` that was just
        // started may not have reached yet.
        QCOMPARE(audio->findChildren<QProcess *>().size(), 0);

        audio->setProcesses({int(QCoreApplication::applicationPid())});
        audio.reset();
        QCOMPARE(pactl.calls(), installed ? QStringList{loadOfSession7()} : QStringList{});
    }

    void attachesOnlyWhenParecStarts_data() {
        QTest::addColumn<QByteArray>("parec");
        QTest::addColumn<bool>("executable");
        QTest::addColumn<bool>("starts");
        const QByteArray waits = "#!/bin/sh\nread -r l\n";
        QTest::newRow("no-parec") << QByteArray() << false << false;
        QTest::newRow("not-executable") << waits << false << false;
        // Found on PATH, and it cannot be started all the same.
        QTest::newRow("no-interpreter") << QByteArray("#!/nonexistent/sh\n") << true << false;
        QTest::newRow("waits") << waits << true << true;
    }

    // START promises the client sound, so it is sent nothing until there is a parec to take the
    // sound from the sink. Without one the caller can still say so, and the sink goes with the
    // object, as it does after a session with sound.
    void attachesOnlyWhenParecStarts() {
        QFETCH(QByteArray, parec);
        QFETCH(bool, executable);
        QFETCH(bool, starts);
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        if (!parec.isEmpty()) QVERIFY(pactl.addParec(parec, executable));
        QCOMPARE(QStandardPaths::findExecutable(QStringLiteral("parec")).isEmpty(), !executable);

        CollectingClient client;
        auto audio = std::make_unique<hostagent::SessionAudio>(7, 128000);
        QString error;
        QVERIFY2(audio->openSink(&error), qPrintable(error));
        const auto processes = audio->findChildren<QProcess *>();
        QCOMPARE(processes.size(), 1);
        QTRY_COMPARE(processes.first()->state(), QProcess::Running);
        QCOMPARE(audio->attach(&client, &error), starts);
        QCOMPARE(audio->attached(), starts);
        if (starts) {
            mirror::StreamDemuxer demux(mirror::StreamDemuxer::Kind::Audio);
            demux.feed(client.sent());
            QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Started);
            QCOMPARE(demux.codec(), mirror::kCodecOpus);
            QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Packet);
            const mirror::MediaPacket config = demux.takePacket();
            QVERIFY(config.config);
            QVERIFY(config.payload.startsWith("OpusHead"));
            QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::NeedMoreData);
        } else {
            QVERIFY2(error.contains(QStringLiteral("parec")), qPrintable(error));
            QCOMPARE(client.sent(), QByteArray());
        }

        audio.reset();
        QCOMPARE(pactl.callsButSubscribe(),
                 (QStringList{loadOfSession7(), QStringLiteral("unload-module 7001")}));
    }

    // Sound that is there as soon as parec runs is not lost: the client gets it after START and
    // CONFIG, and its time is the stream's first.
    void sendsTheFirstSoundParecDelivers() {
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        // One frame: 20 ms of 48 kHz stereo s16 is 3840 bytes.
        QVERIFY(pactl.addParec("#!/bin/sh\nprintf '%03840d' 0\nread -r l\n"));

        CollectingClient client;
        hostagent::SessionAudio audio(7, 128000);
        QString error;
        QVERIFY2(audio.openSink(&error), qPrintable(error));
        QVERIFY2(audio.attach(&client, &error), qPrintable(error));
        const qsizetype head = client.sent().size();
        QTRY_VERIFY(client.sent().size() > head);

        mirror::StreamDemuxer demux(mirror::StreamDemuxer::Kind::Audio);
        demux.feed(client.sent());
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Started);
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Packet);
        QVERIFY(demux.takePacket().config);
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Packet);
        const mirror::MediaPacket sound = demux.takePacket();
        QVERIFY(!sound.config);
        QVERIFY(!sound.payload.isEmpty());
        QCOMPARE(sound.ptsUs, std::optional<quint64>(0));
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::NeedMoreData);
    }

    // parec's output comes in pieces of any size, and what is left of one belongs to the frame the
    // next completes: the client is sent the same bytes however the sound was cut. What is left
    // at the end is no frame.
    void framesTheSameSoundHoweverItIsCut() {
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        QVERIFY(pactl.addParec(kEchoingParec));
        const QByteArray pcm = noise(4 * kPcmFrame + 1001);

        QString error;
        CollectingClient whole;
        QVERIFY2(playsTo(&whole, pcm, QList<qsizetype>(4, kPcmFrame), &error), qPrintable(error));
        CollectingClient cut;
        QVERIFY2(playsTo(&cut, pcm, {1, 1001, 3839, 4096}, &error), qPrintable(error));

        const auto times = frameTimes(whole.sent());
        QVERIFY(times);
        QCOMPARE(*times, (QList<quint64>{0, 20000, 40000, 60000}));
        QCOMPARE(cut.sent(), whole.sent());
    }

    // A client with more than 32 KiB unsent gets no new frames. Their time passes all the same, or
    // everything after a stall would play early.
    void dropsFramesButNotTheirTimeWhenTheClientStalls() {
        const auto restorePath = restoresVariable("PATH");
        StandInPactl pactl;
        QVERIFY(pactl.install());
        QVERIFY(pactl.addParec(kEchoingParec));

        CollectingClient client;
        client.reportsUnsent({0, 32768, 32769, 32769, 0});
        QString error;
        QVERIFY2(playsTo(&client, noise(5 * kPcmFrame), {}, &error), qPrintable(error));

        // Once for each frame, so each value above was that frame's.
        QCOMPARE(client.timesAsked(), qsizetype(5));
        const auto times = frameTimes(client.sent());
        QVERIFY(times);
        QCOMPARE(*times, (QList<quint64>{0, 20000, 80000}));
    }
#endif

    // --- video memory --------------------------------------------------------------------------

    void readsVram() {
        const auto nv = gpumem::parseNvidiaSmi(QStringLiteral("5817, 8192\n"));
        QVERIFY(nv);
        QCOMPARE(nv->freeMiB(), qint64(2375));
        QVERIFY(!gpumem::parseNvidiaSmi(QStringLiteral("[N/A], 8192")));
        QVERIFY(!gpumem::parseNvidiaSmi(QString()));
        const auto amd = gpumem::fromAmdgpuBytes(QStringLiteral("1073741824\n"),
                                                 QStringLiteral("17163091968\n"));
        QVERIFY(amd);
        QCOMPARE(amd->usedMiB, qint64(1024));
        QCOMPARE(amd->totalMiB, qint64(16368));
        QCOMPARE(gpumem::nvidiaBusId(QStringLiteral("0000:01:00.0")),
                 QStringLiteral("00000000:01:00.0"));
    }

    // The measured case: an 8 GB card at 6.9 GB used, where a monitor was left without scanout
    // memory, refuses a phone session; the same card at its everyday 5.8 GB does not.
    void refusesWhenTheDeskWouldStarve() {
        const qint64 need = gpumem::sessionNeedMiB({1080, 2400}, 1331);
        // 220 + 166 for the encoder (2.592 megapixels), 70 for seven frames of the output.
        QCOMPARE(need, qint64(220 + 166 + 70 + 1331));
        const QString no = gpumem::vramRefusal({6901, 8192}, need);
        QVERIFY(no.contains(QStringLiteral("1291 MiB")));
        QVERIFY(gpumem::vramRefusal({5817, 8192}, need).isEmpty());
    }

    void admitsAtExactlyTheNeededFreeMemory() {
        constexpr qint64 totalMiB = 8192;
        constexpr qint64 needMiB = 1500;
        QVERIFY(gpumem::vramRefusal({totalMiB - needMiB, totalMiB}, needMiB).isEmpty());

        const QString refusal = gpumem::vramRefusal({totalMiB - needMiB + 1, totalMiB}, needMiB);
        QVERIFY(!refusal.isEmpty());
        QVERIFY(refusal.contains(QStringLiteral("1499 MiB")));
        QVERIFY(refusal.contains(QStringLiteral("8192 MiB")));
        QVERIFY(refusal.contains(QStringLiteral("needs about 1500 —")));
    }

    // What sessions took, measured on the GPU as a whole (the encoder, KWin's buffers and the
    // app's own), stays inside the budget, and the 3760x1992 encoder alone (687 MiB) too.
    void budgetsASessionAsMeasured() {
        QVERIFY(gpumem::sessionNeedMiB({1280, 678}, 0) >= 290);
        QVERIFY(gpumem::sessionNeedMiB({1920, 1016}, 0) >= 346);
        QVERIFY(gpumem::sessionNeedMiB({2992, 1344}, 0) >= 558);
        QVERIFY(gpumem::sessionNeedMiB({3760, 1992}, 0) >= 687);
        // ...and not the old flat 640 for the encoder alone at a phone's size.
        QVERIFY(gpumem::sessionNeedMiB({1280, 678}, 0) < 400);
    }

    // Twice the lit monitors' screen buffers, an HDR one's at eight bytes a pixel; never under
    // 256 MiB. Two 4K monitors, one HDR: 3 x (33 + 66) MB, twice.
    void reservesForTheLitMonitors() {
        QCOMPARE(gpumem::monitorReserveMiB(outputs::parseKScreenJson(kscreen(false))), qint64(570));
        outputs::OutputState one;
        one.enabled = true;
        one.pixelSize = {1920, 1080};
        QCOMPARE(gpumem::monitorReserveMiB({one}), qint64(256));
        QCOMPARE(gpumem::monitorReserveMiB({}), qint64(256));
    }

    // --- the app list --------------------------------------------------------------------------

    void desktopFileIds() {
        QCOMPARE(desktop::desktopFileId(QStringLiteral("org.kde.dolphin.desktop")),
                 QStringLiteral("org.kde.dolphin"));
        QCOMPARE(desktop::desktopFileId(QStringLiteral("kde4/konsole.desktop")),
                 QStringLiteral("kde4-konsole"));
    }

    void parsesAnEntry() {
        const QString text = QStringLiteral(
            "# comment\n[Desktop Entry]\nType=Application\nName=Files\nName[de]=Dateien\n"
            "Name[sr@latin]=Datoteke\nIcon=system-file-manager\nExec=dolphin %u\n"
            "[Desktop Action new]\nName=New Window\nExec=dolphin --new-window\n");
        const auto e = desktop::parseDesktopEntry(QStringLiteral("org.kde.dolphin"), text,
                                                  {QStringLiteral("KDE")}, QStringLiteral("en_US"));
        QVERIFY(e);
        QCOMPARE(e->name, QStringLiteral("Files"));  // the action's Name does not leak in
        QCOMPARE(e->icon, QStringLiteral("system-file-manager"));
        QCOMPARE(desktop::parseDesktopEntry(QStringLiteral("x"), text, {}, QStringLiteral("de_DE.UTF-8"))
                     ->name,
                 QStringLiteral("Dateien"));
        QCOMPARE(desktop::parseDesktopEntry(QStringLiteral("x"), text, {}, QStringLiteral("sr_RS@latin"))
                     ->name,
                 QStringLiteral("Datoteke"));
    }

    void dropsWhatALauncherHides() {
        const QString base = QStringLiteral("[Desktop Entry]\nType=Application\nName=X\nExec=x\n");
        const QStringList kde{QStringLiteral("KDE")};
        const QString en = QStringLiteral("en");
        QVERIFY(desktop::parseDesktopEntry(QStringLiteral("x"), base, kde, en));
        QVERIFY(!desktop::parseDesktopEntry(QStringLiteral("x"), base + "NoDisplay=true\n", kde, en));
        QVERIFY(!desktop::parseDesktopEntry(QStringLiteral("x"), base + "Hidden=true\n", kde, en));
        QVERIFY(!desktop::parseDesktopEntry(QStringLiteral("x"), base + "OnlyShowIn=GNOME;\n", kde, en));
        QVERIFY(desktop::parseDesktopEntry(QStringLiteral("x"), base + "OnlyShowIn=GNOME;KDE;\n", kde, en));
        QVERIFY(!desktop::parseDesktopEntry(QStringLiteral("x"), base + "NotShowIn=KDE;\n", kde, en));
        QString link = base;
        link.replace(QStringLiteral("Type=Application"), QStringLiteral("Type=Link"));
        QVERIFY(!desktop::parseDesktopEntry(QStringLiteral("x"), link, kde, en));
        QString noExec = base;
        noExec.remove(QStringLiteral("Exec=x\n"));
        QVERIFY(!desktop::parseDesktopEntry(QStringLiteral("x"), noExec, kde, en));
        QVERIFY(desktop::parseDesktopEntry(QStringLiteral("x"), noExec + "DBusActivatable=true\n",
                                           kde, en));
    }

    // The first file for an id decides — a user's Hidden copy masks the system entry — and
    // Remora's own Android launchers never appear.
    void collectsInPrecedenceOrder() {
        const QString app = QStringLiteral("[Desktop Entry]\nType=Application\nExec=a\nName=%1\n");
        const QList<QPair<QString, QString>> files{
            {QStringLiteral("org.kde.kate"), app.arg(QStringLiteral("Kate (user copy)"))},
            {QStringLiteral("htop"), app.arg(QStringLiteral("htop")) + "Hidden=true\n"},
            {QStringLiteral("remora-android-17-org.lineageos.jelly"), app.arg(QStringLiteral("Browser"))},
            {QStringLiteral("org.kde.kate"), app.arg(QStringLiteral("Kate"))},
            {QStringLiteral("htop"), app.arg(QStringLiteral("htop"))},
            {QStringLiteral("firefox"), app.arg(QStringLiteral("firefox"))},
        };
        const auto apps = desktop::collectApps(files, {QStringLiteral("KDE")}, QStringLiteral("en"));
        QCOMPARE(apps.size(), 2);
        QCOMPARE(apps[0].id, QStringLiteral("firefox"));  // case-insensitive name order
        QCOMPARE(apps[1].name, QStringLiteral("Kate (user copy)"));
        QCOMPARE(desktop::listAppsBlob(apps),
                 QByteArray(" - firefox  firefox\n - Kate (user copy)  org.kde.kate\n"));
    }

    void listsEscapedDesktopNameOnOneLine() {
        const QString text = QStringLiteral(
            "[Desktop Entry]\nType=Application\nExec=example\nName=Caf\u00e9\\nMenu\n");
        const auto entry = desktop::parseDesktopEntry(QStringLiteral("org.example.twoline"), text,
                                                       {}, QStringLiteral("en"));
        QVERIFY(entry);
        QCOMPARE(entry->name, QStringLiteral("Caf\u00e9\nMenu"));
        QCOMPARE(desktop::listAppsBlob({*entry}),
                 QByteArray(" - Caf\xc3\xa9 Menu  org.example.twoline\n"));
    }

    // --- protocol v3, the agent's side ---------------------------------------------------------

    void hellos() {
        const auto client = mirror::parseClientHello(mirror::agentHello());
        QVERIFY(client);
        QCOMPARE(client->version, mirror::kAgentProtoVersion);
        const auto reply = mirror::parseAgentHello(mirror::agentHelloReply(0x0001));
        QVERIFY(reply);
        QCOMPARE(reply->capabilities, quint16(1));
        QVERIFY(mirror::agentVersionRefusal(*reply).isEmpty());
        QVERIFY(!mirror::parseClientHello("GET / HTTP/1.1\r\n"));
    }

    void sessionRequests() {
        const QByteArray req = mirror::agentSessionRequest(
            mirror::SessionKind::NewDisplay,
            {QStringLiteral("new_display=1080x2400/420"), QStringLiteral("start_app=org.kde.kate"),
             QStringLiteral("close_on_app_exit=true")});
        int consumed = 0;
        QString error;
        // Incremental: nothing until the whole option block is in.
        QVERIFY(!mirror::parseConnectionRequest(req.left(req.size() - 1), &consumed, &error));
        QVERIFY(error.isEmpty());
        const auto r = mirror::parseConnectionRequest(req + "trailing", &consumed, &error);
        QVERIFY(r);
        QCOMPARE(consumed, req.size());
        QCOMPARE(r->role, mirror::ConnRole::Control);
        QCOMPARE(r->kind, mirror::SessionKind::NewDisplay);
        QCOMPARE(r->options.value(QStringLiteral("new_display")), QStringLiteral("1080x2400/420"));
        QCOMPARE(r->options.value(QStringLiteral("start_app")), QStringLiteral("org.kde.kate"));

        const auto v = mirror::parseConnectionRequest(mirror::agentVideoAttach(7), &consumed, &error);
        QVERIFY(v);
        QCOMPARE(v->role, mirror::ConnRole::Video);
        QCOMPARE(v->sessionId, quint32(7));
        QCOMPARE(mirror::parseConnectionRequest(mirror::agentAudioAttach(9), &consumed, &error)->role,
                 mirror::ConnRole::Audio);

        QVERIFY(!mirror::parseConnectionRequest(QByteArray("\x05", 1), &consumed, &error));
        QVERIFY(error.contains(QStringLiteral("role")));
        error.clear();
        const auto icon = mirror::parseConnectionRequest(
            mirror::agentSessionRequest(mirror::SessionKind::AppIcon,
                                        {QStringLiteral("app=org.kde.kcalc"), QStringLiteral("size=96")}),
            &consumed, &error);
        QVERIFY(icon);
        QCOMPARE(icon->kind, mirror::SessionKind::AppIcon);
        QCOMPARE(icon->options.value(QStringLiteral("size")), QStringLiteral("96"));

        QVERIFY(!mirror::parseConnectionRequest(QByteArray("\x00\x09\x00\x00", 4), &consumed, &error));
        QVERIFY(error.contains(QStringLiteral("kind")));
    }

    void sessionReplies() {
        int consumed = 0;
        const auto ok = mirror::parseSessionReply(mirror::sessionAccepted(42), &consumed);
        QVERIFY(ok);
        QCOMPARE(ok->status, quint8(0));
        QCOMPARE(ok->sessionId, quint32(42));
        const auto no = mirror::parseSessionReply(
            mirror::sessionRefused(QStringLiteral("no app org.kde.nothing")), &consumed);
        QVERIFY(no);
        QVERIFY(no->status != 0);
        QCOMPARE(no->reason, QStringLiteral("no app org.kde.nothing"));

        const QByteArray apps = mirror::listAppsReply(" - Kate  org.kde.kate\n");
        QCOMPARE(apps.left(5), mirror::sessionAccepted(0));
        QCOMPARE(qFromBigEndian<quint32>(apps.constData() + 5), quint32(22));
        QCOMPARE(apps.mid(9), QByteArray(" - Kate  org.kde.kate\n"));
    }

    // The device messages, read back by the client's own parser.
    void deviceMessages() {
        mirror::DeviceMessageParser p;
        p.feed(mirror::deviceClipboardRecord(QStringLiteral("from the desk")));
        p.feed(mirror::clipboardAckRecord(7));
        auto m = p.next();
        QCOMPARE(m->type, mirror::DeviceRecord::Clipboard);
        QCOMPARE(m->clipboardText, QStringLiteral("from the desk"));
        m = p.next();
        QCOMPARE(m->type, mirror::DeviceRecord::ClipboardAck);
        QCOMPARE(m->sequence, quint64(7));
        QVERIFY(!p.error());
    }

    // An audio stream as the host agent writes one, read by the client's demuxer.
    void audioStreamRoundTrips() {
        mirror::StreamDemuxer demux(mirror::StreamDemuxer::Kind::Audio);
        demux.feed(mirror::streamStartRecord(mirror::kCodecOpus));
        demux.feed(mirror::streamConfigRecord("OpusHead-ish"));
        demux.feed(mirror::streamFrameRecord(20000, false, "packet"));
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Started);
        QCOMPARE(demux.codec(), mirror::kCodecOpus);
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Packet);
        auto p = demux.takePacket();
        QVERIFY(p.config);
        QCOMPARE(p.payload, QByteArray("OpusHead-ish"));
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Packet);
        p = demux.takePacket();
        QVERIFY(!p.config);
        QCOMPARE(p.ptsUs, std::optional<quint64>(20000));
        QCOMPARE(p.payload, QByteArray("packet"));
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::NeedMoreData);
    }

    // An END in place of START is the client's "Failed" with the agent's own words.
    void streamEndReachesTheClient() {
        mirror::StreamDemuxer demux(mirror::StreamDemuxer::Kind::Video);
        demux.feed(mirror::streamEndRecord(mirror::kEndFailed, QStringLiteral("no encoder")));
        QCOMPARE(demux.next(), mirror::StreamDemuxer::Event::Failed);
        QCOMPARE(demux.detail(), QStringLiteral("no encoder"));
    }

    void controlMessagesRoundTrip() {
        mirror::ControlMessageParser p;
        p.feed(mirror::pointerMessage(0, mirror::PointerTool::Mouse, 3, {0.25f, 0.75f}, 1.0f, 1, 1));
        p.feed(mirror::keyMessage(1, 66, 2, 0x1000));
        p.feed(mirror::scrollMessage({0.5f, 0.5f}, 0.0f, -1.0f, 0));
        p.feed(mirror::record(0x7F, "a type from the future"));  // skipped
        p.feed(mirror::textMessage(QStringLiteral("héllo")));
        p.feed(mirror::clipboardMessage(5, true, QStringLiteral("copied")));
        p.feed(mirror::resizeMessage(1080, 2400));
        p.feed(mirror::resizeMessage(1280, 678, 109));
        p.feed(mirror::backMessage(0));

        auto m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Pointer);
        QCOMPARE(m->tool, mirror::PointerTool::Mouse);
        QCOMPARE(m->pointerId, quint32(3));
        QCOMPARE(m->at.x, 0.25f);
        QCOMPARE(m->at.y, 0.75f);
        QCOMPARE(m->buttons, 1);
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Key);
        QCOMPARE(m->keycode, 66);
        QCOMPARE(m->repeat, quint32(2));
        QCOMPARE(m->metaState, 0x1000);
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Scroll);
        QCOMPARE(m->vScroll, -1.0f);
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Text);
        QCOMPARE(m->text, QStringLiteral("héllo"));
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Clipboard);
        QCOMPARE(m->sequence, quint64(5));
        QVERIFY(m->paste);
        QCOMPARE(m->text, QStringLiteral("copied"));
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Resize);
        QCOMPARE(m->width, quint16(1080));
        QCOMPARE(m->height, quint16(2400));
        QCOMPARE(m->dpi, quint16(0));  // the density follows the long side
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Resize);
        QCOMPARE(m->width, quint16(1280));
        QCOMPARE(m->dpi, quint16(109));
        QCOMPARE(p.next()->type, mirror::ControlRecord::Back);
        QVERIFY(!p.next());
        QVERIFY(!p.error());
    }

    void shortControlBodyIsAFramingError() {
        mirror::ControlMessageParser p;
        p.feed(mirror::record(quint8(mirror::ControlRecord::Pointer), QByteArray(10, '\0')));
        QVERIFY(!p.next());
        QVERIFY(p.error());
    }

    // --- input ---------------------------------------------------------------------------------

    void keysMapToEvdev() {
        QCOMPARE(hostinput::evdevKey(29), std::optional<quint32>(30));   // A → KEY_A
        QCOMPARE(hostinput::evdevKey(54), std::optional<quint32>(44));   // Z → KEY_Z
        QCOMPARE(hostinput::evdevKey(7), std::optional<quint32>(11));    // 0 → KEY_0
        QCOMPARE(hostinput::evdevKey(8), std::optional<quint32>(2));     // 1 → KEY_1
        QCOMPARE(hostinput::evdevKey(66), std::optional<quint32>(28));   // ENTER
        QCOMPARE(hostinput::evdevKey(113), std::optional<quint32>(29));  // CTRL_LEFT
        QCOMPARE(hostinput::evdevKey(142), std::optional<quint32>(88));  // F12
        QVERIFY(!hostinput::evdevKey(3));  // HOME: the phone's, not the app's
    }

    // The phone's window size and whether its screen extends the desk, and a NOTICE back for what
    // the phone's user must be told.
    void windowAndDeskRoundTrip() {
        QCOMPARE(mirror::windowMessage(75, 100), QByteArray::fromHex("00000004094b6400"));
        mirror::ControlMessageParser p;
        p.feed(mirror::windowMessage(75, 100));
        p.feed(mirror::windowMessage(100, 60, true));
        p.feed(mirror::deskMessage(false));
        p.feed(mirror::deskMessage(true));
        auto m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Window);
        QCOMPARE(m->windowWidth, quint8(75));
        QCOMPARE(m->windowHeight, quint8(100));
        QVERIFY(!m->windowDesktop);
        m = p.next();
        QCOMPARE(m->windowWidth, quint8(100));
        QCOMPARE(m->windowHeight, quint8(60));
        QVERIFY(m->windowDesktop);
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Desk);
        QVERIFY(!m->extendDesk);
        m = p.next();
        QVERIFY(m->extendDesk);
        QVERIFY(!p.error());
        // The system's taskbar on the session's screen, shown or hidden.
        QCOMPARE(mirror::taskbarMessage(true), QByteArray::fromHex("000000020b01"));
        p.feed(mirror::taskbarMessage(true));
        p.feed(mirror::taskbarMessage(false));
        m = p.next();
        QCOMPARE(m->type, mirror::ControlRecord::Taskbar);
        QVERIFY(m->taskbarShown);
        m = p.next();
        QVERIFY(!m->taskbarShown);
        QVERIFY(!p.error());
        mirror::DeviceMessageParser d;
        d.feed(mirror::deviceNoticeRecord(QStringLiteral("Tap the app first.")));
        const auto n = d.next();
        QCOMPARE(n->type, mirror::DeviceRecord::Notice);
        QCOMPARE(n->notice, QStringLiteral("Tap the app first."));
    }

    void textBecomesKeysyms() {
        QCOMPARE(hostinput::keysymFor(U'a'), std::optional<quint32>(0x61));
        QCOMPARE(hostinput::keysymFor(U'é'), std::optional<quint32>(0xe9));
        QCOMPARE(hostinput::keysymFor(U'€'), std::optional<quint32>(0x010020ac));
        QCOMPARE(hostinput::keysymFor(U'\n'), std::optional<quint32>(0xff0d));
        QVERIFY(!hostinput::keysymFor(U'\x01'));
        hostinput::Translator t;
        mirror::ControlMessage m;
        m.type = mirror::ControlRecord::Text;
        m.text = QStringLiteral("hi");
        const auto ops = t.translate(m);
        QCOMPARE(ops.size(), 4);
        QCOMPARE(ops[0], (hostinput::InputOp{hostinput::InputOp::Keysym, {}, 0x68, true}));
        QCOMPARE(ops[1], (hostinput::InputOp{hostinput::InputOp::Keysym, {}, 0x68, false}));
    }

    // Keys reach only the session's window: while another has focus they wait, in order, and a
    // touch passes (it focuses the app by itself).
    void keysWaitForTheSessionsWindow() {
        using hostinput::InputOp;
        using Ops = QList<InputOp>;
        hostinput::KeyGate g;
        const InputOp touch{InputOp::TouchDown, {10, 10}, 0};
        const InputOp aDown{InputOp::Key, {}, 30, true}, aUp{InputOp::Key, {}, 30, false};
        const InputOp sym{InputOp::Keysym, {}, 0x35, true};
        QCOMPARE(g.pass({touch, aDown, aUp, sym}), Ops{touch});
        QVERIFY(g.holding());
        QCOMPARE(g.focusChanged(true), (Ops{aDown, aUp, sym}));
        QVERIFY(!g.holding());
        QCOMPARE(g.pass({aDown, aUp}), (Ops{aDown, aUp}));
        // Focus lost: nothing typed, and nothing typed later when it never comes back.
        QCOMPARE(g.focusChanged(false), Ops{});
        QCOMPARE(g.pass({aDown, aUp}), Ops{});
        QCOMPARE(g.expire(), Ops{});
        QVERIFY(!g.holding());
        QCOMPARE(g.focusChanged(true), Ops{});
    }

    // A key pressed into the session's window is released wherever focus went, so it cannot stay
    // down in the seat — unless a held key is ahead of it: a modifier's release must not overtake
    // the key it modifies. If focus never returns, only that release comes back.
    void keyGateReleasesWhatItPressed() {
        using hostinput::InputOp;
        using Ops = QList<InputOp>;
        const InputOp ctrlDown{InputOp::Key, {}, 29, true}, ctrlUp{InputOp::Key, {}, 29, false};
        const InputOp vDown{InputOp::Key, {}, 47, true}, vUp{InputOp::Key, {}, 47, false};
        hostinput::KeyGate g;
        g.focusChanged(true);
        QCOMPARE(g.pass({ctrlDown}), Ops{ctrlDown});
        g.focusChanged(false);
        QCOMPARE(g.pass({ctrlUp}), Ops{ctrlUp});
        QCOMPARE(g.focusChanged(true), Ops{});
        QCOMPARE(g.pass({ctrlDown}), Ops{ctrlDown});
        g.focusChanged(false);
        QCOMPARE(g.pass({vDown, vUp, ctrlUp}), Ops{});
        QCOMPARE(g.focusChanged(true), (Ops{vDown, vUp, ctrlUp}));
        QCOMPARE(g.pass({ctrlDown}), Ops{ctrlDown});
        g.focusChanged(false);
        QCOMPARE(g.pass({vDown, vUp, ctrlUp}), Ops{});
        QCOMPARE(g.expire(), Ops{ctrlUp});
    }

#ifdef REMORA_TEST_XKB
    // Typed text: the real modifier keys held around a keysym, for the key and level KWin picks.
    // Shift is evdev 42 and AltGr 100 on these layouts; a keysym the layout lacks needs nothing
    // (KWin types it on a spare key).
    void keysymsNeedTheirModifierKeys() {
        using Keys = QList<quint32>;
        hostagent::DeskKeymap us;
        if (!us.loadNames("us")) QSKIP("no xkeyboard-config data to compile a keymap from");
        QCOMPARE(us.modifierKeysFor('p'), Keys{});
        QCOMPARE(us.modifierKeysFor('P'), Keys{42});
        QCOMPARE(us.modifierKeysFor('*'), Keys{42});
        QCOMPARE(us.modifierKeysFor('_'), Keys{42});
        QCOMPARE(us.modifierKeysFor('7'), Keys{});
        QCOMPARE(us.modifierKeysFor(0x20ac), Keys{});  // EuroSign: not on us
        hostagent::DeskKeymap de;
        QVERIFY(de.loadNames("de"));
        QCOMPARE(de.modifierKeysFor('@'), Keys{100});      // AltGr+Q
        QCOMPARE(de.modifierKeysFor(0x20ac), Keys{100});   // AltGr+E
        QCOMPARE(de.modifierKeysFor(0xd6), Keys{42});      // Odiaeresis
        QCOMPARE(de.modifierKeysFor('y'), Keys{});
        hostagent::DeskKeymap eu;  // EurKEY: the accented letters on AltGr, their capitals on both
        QVERIFY(eu.loadNames("eu"));
        QCOMPARE(eu.modifierKeysFor(0xe4), Keys{100});      // adiaeresis
        QCOMPARE(eu.modifierKeysFor(0xc4), (Keys{42, 100}));  // Adiaeresis
        QCOMPARE(eu.modifierKeysFor('A'), Keys{42});
        // Text spells the Euro sign as Unicode; a layout that has it lists the named EuroSign.
        constexpr quint32 euroUnicode = 0x010020ac, euroNamed = 0x20ac;
        QCOMPARE(eu.spelledOn(euroUnicode), euroNamed);
        QCOMPARE(eu.modifierKeysFor(euroNamed), Keys{100});  // AltGr+5
        QCOMPARE(de.spelledOn(euroUnicode), euroNamed);
        constexpr quint32 zheUnicode = 0x01000436;  // Cyrillic zhe: not on us, left for KWin's spare key
        QCOMPARE(us.spelledOn(zheUnicode), zheUnicode);
        QCOMPARE(us.spelledOn('a'), quint32('a'));
    }
#endif

    // The desktop mirror's mouse: left as DOWN/UP, the rest as BUTTON_PRESS/RELEASE, hover as
    // HOVER_MOVE with no buttons — placed on the output at its position on the desk.
    void mouseDrivesThePointer() {
        hostinput::Translator t;
        t.setOutput(QRectF(4314, 0, 412, 915));
        mirror::ControlMessage m;
        m.type = mirror::ControlRecord::Pointer;
        m.tool = mirror::PointerTool::Mouse;
        m.at = {0.5f, 0.0f};
        m.action = 0;  // DOWN
        m.actionButton = 1;
        m.buttons = 1;
        auto ops = t.translate(m);
        QCOMPARE(ops.size(), 2);
        QCOMPARE(ops[0].kind, hostinput::InputOp::PointerMotion);
        QCOMPARE(ops[0].at, QPointF(4314 + 206, 0));
        QCOMPARE(ops[1], (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x110, true}));
        m.action = 2;  // MOVE, still held: no button change
        QCOMPARE(t.translate(m).size(), 1);
        m.action = 11;  // BUTTON_PRESS secondary
        m.actionButton = 2;
        m.buttons = 3;
        ops = t.translate(m);
        QCOMPARE(ops.last(), (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x111, true}));
        m.action = 7;  // HOVER_MOVE with nothing held: both go up, in order
        m.actionButton = 0;
        m.buttons = 0;
        ops = t.translate(m);
        QCOMPARE(ops.size(), 3);
        QCOMPARE(ops[1], (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x110, false}));
        QCOMPARE(ops[2], (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x111, false}));
    }

    void mouseButtonsReleaseWhenSessionEndsMidDrag() {
        hostinput::Translator t;
        t.setOutput(QRectF(0, 0, 100, 200));
        mirror::ControlMessage m;
        m.type = mirror::ControlRecord::Pointer;
        m.tool = mirror::PointerTool::Mouse;
        m.at = {0.5f, 0.5f};
        m.action = 11;  // BUTTON_PRESS secondary
        m.actionButton = 2;
        m.buttons = 2;
        auto ops = t.translate(m);
        QCOMPARE(ops.size(), 2);
        QCOMPARE(ops.last(), (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x111, true}));

        m.action = 0;  // DOWN primary, secondary still held
        m.actionButton = 1;
        m.buttons = 3;
        ops = t.translate(m);
        QCOMPARE(ops.size(), 2);
        QCOMPARE(ops.last(), (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x110, true}));
        QVERIFY(t.buttonsHeld());

        ops = t.releaseAll();
        QCOMPARE(ops.size(), 2);
        QCOMPARE(ops[0], (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x110, false}));
        QCOMPARE(ops[1], (hostinput::InputOp{hostinput::InputOp::PointerButton, {}, 0x111, false}));
        QVERIFY(!t.buttonsHeld());
        QVERIFY(t.releaseAll().isEmpty());
    }

    void fingersAreTouches() {
        hostinput::Translator t;
        t.setOutput(QRectF(0, 0, 100, 200));
        mirror::ControlMessage m;
        m.type = mirror::ControlRecord::Pointer;
        m.tool = mirror::PointerTool::Finger;
        m.pointerId = 4;
        m.at = {0.1f, 0.5f};
        m.action = 0;
        auto ops = t.translate(m);
        QCOMPARE(ops.size(), 2);
        QCOMPARE(ops[0].kind, hostinput::InputOp::TouchDown);
        QCOMPARE(ops[0].code, quint32(4));
        QCOMPARE(ops[1].kind, hostinput::InputOp::TouchFrame);
        // A session ending mid-touch lifts the finger and any key still down.
        mirror::ControlMessage key;
        key.type = mirror::ControlRecord::Key;
        key.keycode = 59;  // SHIFT_LEFT
        t.translate(key);
        ops = t.releaseAll();
        QCOMPARE(ops.size(), 3);
        QCOMPARE(ops[0].kind, hostinput::InputOp::TouchUp);
        QCOMPARE(ops[2], (hostinput::InputOp{hostinput::InputOp::Key, {}, 42, false}));
        QVERIFY(t.releaseAll().isEmpty());
        m.action = 2;  // a move for a finger that is no longer down
        QVERIFY(t.translate(m).isEmpty());
    }

    void cancelReleasesAllTouchesInIdOrder() {
        hostinput::Translator t;
        t.setOutput(QRectF(0, 0, 100, 200));
        mirror::ControlMessage m;
        m.type = mirror::ControlRecord::Pointer;
        m.tool = mirror::PointerTool::Finger;
        m.at = {0.1f, 0.5f};
        m.action = 0;  // DOWN
        m.pointerId = 9;
        t.translate(m);
        m.pointerId = 3;
        t.translate(m);

        m.action = 3;  // CANCEL
        const auto ops = t.translate(m);
        QCOMPARE(ops.size(), 3);
        QCOMPARE(ops[0].kind, hostinput::InputOp::TouchUp);
        QCOMPARE(ops[0].code, quint32(3));
        QCOMPARE(ops[1].kind, hostinput::InputOp::TouchUp);
        QCOMPARE(ops[1].code, quint32(9));
        QCOMPARE(ops[2].kind, hostinput::InputOp::TouchFrame);
        QCOMPARE(ops[2].code, quint32(0));

        for (const quint32 id : {3u, 9u}) {
            m.pointerId = id;
            m.action = 2;  // MOVE
            QVERIFY(t.translate(m).isEmpty());
            m.action = 1;  // UP
            QVERIFY(t.translate(m).isEmpty());
        }
        QVERIFY(t.releaseAll().isEmpty());
    }

    void wheelScrollsUnderThePointer() {
        hostinput::Translator t;
        t.setOutput(QRectF(0, 0, 100, 100));
        mirror::ControlMessage m;
        m.type = mirror::ControlRecord::Scroll;
        m.at = {0.5f, 0.5f};
        m.vScroll = 1.0f;  // one notch up
        const auto ops = t.translate(m);
        QCOMPARE(ops.size(), 2);
        QCOMPARE(ops[1].value, -15.0);
        QVERIFY(!ops[1].horizontal);

        // Sideways, Android and Wayland agree: a notch right is positive in both.
        m.vScroll = 0;
        m.hScroll = 1.0f;
        const auto right = t.translate(m);
        QCOMPARE(right.size(), 2);
        QVERIFY(right[1].horizontal);
        QCOMPARE(right[1].value, 15.0);
    }

    // Session audio claims a stream for the phone by the process behind it. pactl's JSON as it
    // was read with VLC 4 playing: a PulseAudio stream names its process; VLC's
    // native PipeWire stream names none, and was left on the desk's speakers, so its process comes
    // from the client it names, the server's pipewire.sec.pid first. A sink input's `client` is a
    // string where a client's `index` is a number.
    void sessionStreamsFindTheProcessThroughTheClient() {
        const QByteArray clients = R"([
            {"index": 176529, "driver": "PipeWire", "properties": {"pipewire.sec.pid": "369298",
                "application.process.id": "369298", "application.name": "VLC media player"}},
            {"index": 185, "driver": "PipeWire", "properties": {"application.process.id": "15552"}},
            {"index": 33, "driver": "PipeWire", "properties": {"application.name": "nameless"}},
            {"index": 40, "driver": "PipeWire", "properties": {"pipewire.sec.pid": "4242",
                "application.process.id": "1"}}
        ])";
        const QHash<qint64, int> pids = sessionaudio::clientProcesses(clients);
        QCOMPARE(pids.value(176529), 369298);
        QCOMPARE(pids.value(185), 15552);
        QVERIFY(!pids.contains(33));
        QCOMPARE(pids.value(40), 4242);  // the server's word over the client's own claim
        QVERIFY(sessionaudio::clientProcesses("not json").isEmpty());

        const auto input = [](const char *json) { return QJsonDocument::fromJson(json).object(); };
        // A PulseAudio stream: its own process, whatever its client says.
        QCOMPARE(sessionaudio::streamProcess(
                     input(R"({"index": 167227, "client": "185", "properties": {
                         "application.process.id": "15552", "application.name": "Floorp"}})"),
                     pids),
                 15552);
        // VLC 4's native PipeWire stream: none of its own, its client's.
        const QJsonObject vlc = input(R"j({"index": 176686, "client": "176529", "properties": {
            "application.name": "VLC media player (LibVLC 4.0.0-dev)", "node.name": "VLC"}})j");
        QCOMPARE(sessionaudio::streamProcess(vlc, pids), 369298);
        // Before the clients are asked, nothing to go on.
        QCOMPARE(sessionaudio::streamProcess(vlc, {}), 0);
        // A client that names no process, a client that is gone, no client at all.
        for (const char *json : {R"({"index": 1, "client": "33", "properties": {}})",
                                 R"({"index": 2, "client": "999", "properties": {}})",
                                 R"({"index": 3, "properties": {}})"})
            QVERIFY2(sessionaudio::streamProcess(input(json), pids) == 0, json);
    }

    void sessionStreamsResolveNumericAndStringZero() {
        for (const QByteArray &index : {QByteArray("0"), QByteArray(R"("0")")}) {
            const auto pids = sessionaudio::clientProcesses(
                R"([{"index":)" + index + R"(,"properties":{"application.process.id":"42"}}])");
            QVERIFY(pids.contains(0));
            QCOMPARE(sessionaudio::streamProcess(QJsonObject{{QStringLiteral("client"), 0}}, pids),
                     42);
            QCOMPARE(sessionaudio::streamProcess(
                         QJsonObject{{QStringLiteral("client"), QStringLiteral("0")}}, pids),
                     42);
            const auto direct = QJsonDocument::fromJson(
                R"({"client":0,"properties":{"application.process.id":"84"}})").object();
            QCOMPARE(sessionaudio::streamProcess(direct, pids), 84);
        }
    }

    void sessionStreamsRejectMalformedClientIds_data() {
        QTest::addColumn<QByteArray>("field");
        QTest::newRow("missing") << QByteArray();
        QTest::newRow("null") << QByteArray("null,");
        QTest::newRow("empty") << QByteArray(R"("",)");
        QTest::newRow("false") << QByteArray("false,");
        QTest::newRow("true") << QByteArray("true,");
        QTest::newRow("fractional-number") << QByteArray("1.5,");
        QTest::newRow("fractional-string") << QByteArray(R"("1.5",)");
        QTest::newRow("nonnumeric") << QByteArray(R"("abc",)");
        QTest::newRow("numeric-prefix") << QByteArray(R"("12abc",)");
        QTest::newRow("newline") << QByteArray(R"("0\n",)");
        QTest::newRow("object") << QByteArray("{},");
        QTest::newRow("array") << QByteArray("[],");
        QTest::newRow("overflow-number") << QByteArray("9223372036854775808,");
        QTest::newRow("overflow-string") << QByteArray(R"("9223372036854775808",)");
    }

    void sessionStreamsRejectMalformedClientIds() {
        QFETCH(QByteArray, field);
        const QByteArray index = field.isEmpty() ? QByteArray() : R"("index":)" + field;
        const auto pids = sessionaudio::clientProcesses(
            R"([{"index":0,"properties":{"application.process.id":"42"}},{)" + index +
            R"("properties":{"application.process.id":"99"}}])");
        QCOMPARE(pids.size(), 1);
        QCOMPARE(pids.value(0), 42);

        const QByteArray client = field.isEmpty() ? QByteArray() : R"("client":)" + field;
        const auto unmatched = QJsonDocument::fromJson(
            "{" + client + R"("properties":{}})").object();
        const QHash<qint64, int> candidates{{0, 42}, {1, 43}, {2, 44}, {12, 45}};
        QCOMPARE(sessionaudio::streamProcess(unmatched, candidates), 0);
        const auto direct = QJsonDocument::fromJson(
            "{" + client + R"("properties":{"application.process.id":"84"}})").object();
        QCOMPARE(sessionaudio::streamProcess(direct, candidates), 84);
    }

    void sessionStreamsClientPids_data() {
        QTest::addColumn<QByteArray>("value");
        QTest::addColumn<int>("expected");
        QTest::newRow("missing") << QByteArray() << 0;
        QTest::newRow("true") << QByteArray("true") << 0;
        QTest::newRow("false") << QByteArray("false") << 0;
        QTest::newRow("null") << QByteArray("null") << 0;
        QTest::newRow("empty") << QByteArray(R"("")") << 0;
        QTest::newRow("nonnumeric") << QByteArray(R"("abc")") << 0;
        QTest::newRow("numeric-prefix") << QByteArray(R"("42abc")") << 0;
        QTest::newRow("fractional-string") << QByteArray(R"("1.5")") << 0;
        QTest::newRow("fractional-number") << QByteArray("1.5") << 0;
        QTest::newRow("trailing-newline") << QByteArray(R"("42\n")") << 0;
        QTest::newRow("embedded-newline") << QByteArray(R"("4\n2")") << 0;
        QTest::newRow("zero") << QByteArray("0") << 0;
        QTest::newRow("negative") << QByteArray("-5") << 0;
        QTest::newRow("overflow-string") << QByteArray(R"("4294967338")") << 0;
        QTest::newRow("overflow-number") << QByteArray("4294967338") << 0;
        QTest::newRow("overflow-int64") << QByteArray(R"("9223372036854775808")") << 0;
        QTest::newRow("object") << QByteArray("{}") << 0;
        QTest::newRow("array") << QByteArray("[]") << 0;
        QTest::newRow("max-string") << QByteArray(R"("2147483647")") << 2147483647;
        QTest::newRow("max-number") << QByteArray("2147483647") << 2147483647;
    }

    void sessionStreamsClientPids() {
        QFETCH(QByteArray, value);
        QFETCH(int, expected);
        const QByteArray server = value.isEmpty() ? QByteArray() : R"("pipewire.sec.pid":)" + value;
        const QByteArray client = R"([{"index":0,"properties":{)";
        const QByteArray application = R"("application.process.id":"77")";
        const QByteArray separator = server.isEmpty() ? QByteArray() : QByteArray(",");
        const auto withApplication = sessionaudio::clientProcesses(
            client + server + separator + application + "}}]");
        QCOMPARE(withApplication.value(0), expected ? expected : 77);
        const auto withoutApplication = sessionaudio::clientProcesses(client + server + "}}]");
        QCOMPARE(withoutApplication.contains(0), expected != 0);
        QCOMPARE(withoutApplication.value(0), expected);
    }

    void sessionStreamsDirectPids_data() { sessionStreamsClientPids_data(); }

    void sessionStreamsDirectPids() {
        QFETCH(QByteArray, value);
        QFETCH(int, expected);
        const QByteArray direct = value.isEmpty()
            ? QByteArray() : R"("application.process.id":)" + value;
        const auto input = QJsonDocument::fromJson(
            R"({"client":0,"properties":{)" + direct + "}}").object();
        QVERIFY(!input.isEmpty());
        const QHash<qint64, int> clients{{0, 77}};
        QCOMPARE(sessionaudio::streamProcess(input, clients), expected ? expected : 77);
        QCOMPARE(sessionaudio::streamProcess(input, {}), expected);
    }

    // pactl writes ids as numbers or strings, either side: a sink input's client as a number, a
    // client's index as a string, and a server pid of "0" or junk that leaves the client's own word.
    void sessionStreamsReadIdsAsNumbersOrStrings() {
        const QByteArray clients = R"([
            {"index": 176529, "properties": {"pipewire.sec.pid": "369298"}},
            {"index": "77", "properties": {"pipewire.sec.pid": "7700"}},
            {"index": 501, "properties": {"pipewire.sec.pid": "0", "application.process.id": "500"}},
            {"index": "502", "properties": {"pipewire.sec.pid": "x", "application.process.id": "500"}}
        ])";
        const QHash<qint64, int> pids = sessionaudio::clientProcesses(clients);
        QCOMPARE(pids.size(), 4);
        QVERIFY(pids.contains(77));
        QCOMPARE(pids.value(77), 7700);
        QCOMPARE(pids.value(501), 500);
        QCOMPARE(pids.value(502), 500);

        const auto input = [](const char *json) { return QJsonDocument::fromJson(json).object(); };
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": 176529, "properties": {}})"), pids),
                 369298);
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": 77, "properties": {}})"), pids),
                 7700);
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": "77", "properties": {}})"), pids),
                 7700);
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": "501", "properties": {}})"), pids),
                 500);
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": 502, "properties": {}})"), pids),
                 500);
        // A longer id that contains a known one is a different client.
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": 1765290, "properties": {}})"), pids),
                 0);
        QCOMPARE(sessionaudio::streamProcess(input(R"({"client": "770", "properties": {}})"), pids),
                 0);
    }

    // Which way a session's frames come out of KWin (remora-7h0s). NVIDIA's layout as KWin offered
    // it on the desk; Intel's and AMD's for the GPUs where nothing was seen wrong.
    void capturePathAvoidsNvidiaDmaBufOnSmallOutputs() {
        using capture::sharedMemoryCapture;
        const QList<quint64> nvidia{0x0300000000606010ull, 0x0300000000606014ull};
        const QList<quint64> intel{0x0100000000000002ull};
        const QList<quint64> amd{0x0200000000000001ull};
        // The flickering sizes: the phone app's Light size, either way round.
        QVERIFY(sharedMemoryCapture(QSize(576, 1280), nvidia));
        QVERIFY(sharedMemoryCapture(QSize(1280, 574), nvidia));
        // Up to the bound, not past it: clean measured from 1600.
        QVERIFY(sharedMemoryCapture(QSize(720, 1599), nvidia));
        QVERIFY(!sharedMemoryCapture(QSize(720, 1600), nvidia));
        QVERIFY(!sharedMemoryCapture(QSize(1344, 2992), nvidia));
        // Linear offered beside NVIDIA's layouts: still NVIDIA drawing it.
        QVERIFY(sharedMemoryCapture(QSize(576, 1280), QList<quint64>{0, 0x0300000000606014ull}));
        // Other GPUs, and nothing to go on, stay on DMA-BUF.
        QVERIFY(!sharedMemoryCapture(QSize(576, 1280), intel));
        QVERIFY(!sharedMemoryCapture(QSize(576, 1280), amd));
        QVERIFY(!sharedMemoryCapture(QSize(576, 1280), QList<quint64>{0x0200000000000003ull}));
        QVERIFY(!sharedMemoryCapture(QSize(576, 1280), {}));
        QVERIFY(!sharedMemoryCapture(QSize(576, 1280), QList<quint64>{0}));
        QVERIFY(!sharedMemoryCapture(QSize(), nvidia));
    }

    // Which desktop file a window's process was launched from, by the unit KIO started it in. The
    // unit names as read on the desk: Proton's Wine Notepad, whose window's class
    // (steam_proton) maps to no desktop file, so it stayed on the desk; Dolphin's; a scope with
    // its pid for the random part; a launcher's name before the id.
    void launchUnitNamesTheDesktopFile() {
        const auto app = [](const char *cgroup) { return launchunit::launchedApp(cgroup); };
        const QByteArray slice = "0::/user.slice/user-1000.slice/user@1000.service/app.slice/";
        QCOMPARE(app(slice + "app-wine\\x2dnotepad@dff3397540094d9ab4343e3e40960c81.service\n"),
                 QStringLiteral("wine-notepad"));
        QCOMPARE(app(slice + "app-org.kde.dolphin@9649b84b6e89497289c73ebdf7bab60c.service"),
                 QStringLiteral("org.kde.dolphin"));
        QCOMPARE(app(slice + "app-org.chromium.Chromium-16798.scope"),
                 QStringLiteral("org.chromium.Chromium"));
        QCOMPARE(app(slice + "app-flatpak-org.mozilla.firefox-12345.scope"),
                 QStringLiteral("org.mozilla.firefox"));
        // cgroup v1 lines before the v2 one are not the unit.
        QCOMPARE(app("12:cpuset:/\n0::/user.slice/app.slice/app-org.kde.kclock@1a2b.service\n"),
                 QStringLiteral("org.kde.kclock"));
        // A non-ASCII id is escaped byte by byte: the two bytes of one e-acute become one character.
        const QString cafe = app(slice + "app-caf\\xc3\\xa9@1a2b.service\n");
        QCOMPARE(cafe, QString::fromUtf8("caf\xc3\xa9"));
        QCOMPARE(cafe.size(), 4);
        // An escape cut short at the end of the id, or one whose digits are not hex, stays literal.
        QCOMPARE(app(slice + "app-foo\\x2@1a2b.service\n"), QStringLiteral("foo\\x2"));
        QCOMPARE(app(slice + "app-foo\\xzz@1a2b.service\n"), QStringLiteral("foo\\xzz"));
        // An escaped dash in a scope's id is not the dash before the random part.
        QCOMPARE(app(slice + "app-wine\\x2dnotepad-1234.scope\n"), QStringLiteral("wine-notepad"));
        // No app unit: the root (a process started outside systemd), a service of the desk's,
        // the agent's own transient unit, a unit name cut short.
        for (const char *none : {"0::/", "0::/user.slice/user@1000.service/session.slice/"
                                         "plasma-plasmashell.service",
                                 "0::/user.slice/user@1000.service/app.slice/"
                                 "remora-host-agent-serve.service",
                                 "0::/user.slice/app.slice/app-.scope", "", "garbage"})
            QVERIFY2(app(none).isEmpty(), none);
    }
};

QTEST_MAIN(TestHostAgent)
#include "test_hostagent.moc"

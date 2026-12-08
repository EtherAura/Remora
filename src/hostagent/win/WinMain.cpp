// remora-host-agent.exe — serves this Windows PC's own apps to a paired phone over the mirror
// protocol (docs/PHONE_APP.md §3), the counterpart of the Linux remora-host-agent. It runs in the
// signed-in user's desktop session: `remora link serve` starts it beside itself.
//
//   remora-host-agent serve            listen on this user's pipe (core/HostAgentAddress.h)
//   remora-host-agent apps             print what list-apps answers
//   remora-host-agent icon <id> <png>  write one app's icon
//   remora-host-agent launch <id>      start one app, and print its process id
//   remora-host-agent displays         every display, its state and modes
//   remora-host-agent attach <W>x<H> <dpi> | detach   a virtual monitor, by hand
//   remora-host-agent vdd-settings <dir>  write the Virtual Display Driver's settings there
//   remora-host-agent encoders <W>x<H> which video encoders work here, at that size
//
// A Windows-subsystem program, so starting it opens no console. What it logs goes to stderr when
// that is a pipe or a file, and to %LOCALAPPDATA%\remora\host-agent.log always.

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QStandardPaths>
#include <QTextStream>

#include <cstdarg>

#define NOMINMAX
#include <windows.h>
#include <objbase.h>

extern "C" {
#include <libavutil/log.h>
}

#include "Modes.h"
#include "WinAudio.h"
#include "WinAgent.h"
#include "WinApps.h"
#include "WinMonitor.h"
#include "WinStream.h"
#include "core/HostAgentAddress.h"

using namespace remora;
using namespace remora::hostagent::win;

namespace {

QFile *logFile = nullptr;

void logMessage(QtMsgType type, const QMessageLogContext &, const QString &msg) {
    static const char *const kinds[] = {"debug", "warning", "critical", "fatal", "info"};
    const QByteArray line = QStringLiteral("%1 %2: %3\n")
                                .arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
                                     QLatin1String(kinds[qBound(0, int(type), 4)]), msg)
                                .toUtf8();
    if (logFile) {
        logFile->write(line);
        logFile->flush();
    }
    if (HANDLE err = GetStdHandle(STD_ERROR_HANDLE); err && err != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(err, line.constData(), DWORD(line.size()), &written, nullptr);
    }
}

// FFmpeg's own warnings, such as why an encoder refused a frame, go where ours do.
void logFfmpeg(void *avcl, int level, const char *fmt, va_list vl) {
    if (level > AV_LOG_WARNING) return;
    static int printPrefix = 1;
    char line[1024];
    av_log_format_line2(avcl, level, fmt, vl, line, sizeof line, &printPrefix);
    const QString text = QString::fromUtf8(line).trimmed();
    if (!text.isEmpty()) qWarning("ffmpeg: %s", qUtf8Printable(text));
}

void openLog() {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
                        QStringLiteral("/remora");
    QDir().mkpath(dir);
    logFile = new QFile(dir + QStringLiteral("/host-agent.log"));
    // One run's worth: the previous run's log is kept beside it, once.
    if (logFile->exists() && logFile->size() > 0) {
        QFile::remove(logFile->fileName() + QStringLiteral(".1"));
        QFile::rename(logFile->fileName(), logFile->fileName() + QStringLiteral(".1"));
    }
    if (!logFile->open(QIODevice::WriteOnly | QIODevice::Text)) {
        delete logFile;
        logFile = nullptr;
    }
}

}  // namespace

int main(int argc, char **argv) {
    // Desktop pixels everywhere, on every monitor: where windows go, where a touch lands and what
    // capture reads are all in them, and a phone's monitor has a scale of its own.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("remora-host-agent"));
    // The shell's Apps folder and its icons are COM objects of the single-threaded kind.
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
    const QStringList args = app.arguments().mid(1);
    const QString cmd = args.value(0, QStringLiteral("serve"));
    QTextStream out(stdout);

    if (cmd == QLatin1String("apps")) {
        out << desktop::listAppsBlob(installedApps());
        return 0;
    }
    if (cmd == QLatin1String("icon") && args.size() == 3) {
        QString error;
        const QByteArray png = appIconPng(args[1], 192, &error);
        QFile f(args[2]);
        if (png.isEmpty() || !f.open(QIODevice::WriteOnly)) {
            QTextStream(stderr) << "remora-host-agent: " << (png.isEmpty() ? error : f.errorString()) << "\n";
            return 1;
        }
        f.write(png);
        return 0;
    }
    if (cmd == QLatin1String("launch") && args.size() == 2) {
        QString error;
        const auto pid = launchApp(args[1], &error);
        if (!pid) {
            QTextStream(stderr) << "remora-host-agent: " << error << "\n";
            return 1;
        }
        out << "started " << args[1] << " (pid " << *pid << ")\n";
        return 0;
    }
    if (cmd == QLatin1String("displays")) {
        for (const DisplayInfo &d : displays()) {
            out << d.device << "  " << d.adapter << (d.virtualMonitor ? "  [virtual]" : "")
                << (d.attached ? QStringLiteral("  attached %1,%2 %3x%4")
                                     .arg(d.bounds.x()).arg(d.bounds.y())
                                     .arg(d.bounds.width()).arg(d.bounds.height())
                               : QStringLiteral("  detached"))
                << "  " << d.modes.size() << " modes\n";
        }
        return 0;
    }
    if (cmd == QLatin1String("attach") && args.size() == 3) {
        const QStringList wh = args[1].split(QLatin1Char('x'));
        WinMonitor m;
        QString error;
        if (wh.size() != 2 || !m.attach(QSize(wh[0].toInt(), wh[1].toInt()), args[2].toInt(), &error)) {
            QTextStream(stderr) << "remora-host-agent: " << error << "\n";
            return 1;
        }
        const QRect b = m.bounds();
        out << "attached " << m.device() << " at " << m.mode().width() << "x" << m.mode().height()
            << ", " << m.scalePercent() << "%, at " << b.x() << "," << b.y() << "\n";
        out.flush();
        m = WinMonitor();  // kept attached: `detach` takes it down
        return 0;
    }
    if (cmd == QLatin1String("detach")) {
        QString error;
        const int n = detachVirtualMonitors(&error);
        if (n < 0) {
            QTextStream(stderr) << "remora-host-agent: " << error << "\n";
            return 1;
        }
        out << "detached " << n << " virtual monitor(s)\n";
        return 0;
    }
    if (cmd == QLatin1String("audio-levels") && args.size() == 3) {
        // One process tree's sound, as a session would send it: Opus frames a second and the
        // loudest sample, for checking the capture by hand.
        WinAudio audio(args[1].toUInt(), 128'000);
        int frames = 0, seconds = args[2].toInt();
        QString why;
        QObject::connect(&audio, &WinAudio::records, [&](const QByteArray &r) {
            if (r.size() > 4 && quint8(r[4]) == 0x04) ++frames;
        });
        QObject::connect(&audio, &WinAudio::unavailable, [&](const QString &w) { why = w; });
        audio.start();
        for (int s = 0; s < seconds && why.isEmpty(); ++s) {
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 1000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            out << "second " << s + 1 << ": " << frames << " Opus frames, peak " << audio.takePeak() << "\n";
            out.flush();
            frames = 0;
        }
        if (!why.isEmpty()) {
            QTextStream(stderr) << "remora-host-agent: " << why << "\n";
            return 1;
        }
        return 0;
    }
    if (cmd == QLatin1String("vdd-settings") && args.size() == 2) {
        QDir().mkpath(args[1]);
        QFile f(args[1] + QStringLiteral("/vdd_settings.xml"));
        if (!f.open(QIODevice::WriteOnly) || f.write(vddSettingsXml(presetModes(), 1)) < 0) {
            QTextStream(stderr) << "remora-host-agent: " << f.errorString() << "\n";
            return 1;
        }
        out << "wrote " << f.fileName() << " (" << presetModes().size() << " modes)\n";
        return 0;
    }
    if (cmd == QLatin1String("encoders") && args.size() == 2) {
        // Every encoder a session could use, in the order it tries them, given frames of a
        // phone's size: what a session on this PC would stream with.
        const QStringList wh = args[1].split(QLatin1Char('x'));
        const QSize size(wh.value(0).toInt(), wh.value(1).toInt());
        if (size.width() < 2 || size.height() < 2) {
            QTextStream(stderr) << "remora-host-agent: give a size, such as 1080x2400\n";
            return 2;
        }
        qInstallMessageHandler(logMessage);
        av_log_set_callback(logFfmpeg);
        for (const QString &name : encoderCandidates(QStringLiteral("h265"))) {
            const QString why = checkEncoder(name, size);
            out << name << ": " << (why.isEmpty() ? QStringLiteral("works") : why) << "\n";
            out.flush();
        }
        return 0;
    }
    if (cmd != QLatin1String("serve")) {
        QTextStream(stderr) << "usage: remora-host-agent serve | apps | icon <id> <out.png> | "
                               "launch <id> | displays | attach <W>x<H> <dpi> | detach | "
                               "vdd-settings <dir> | encoders <W>x<H>\n";
        return 2;
    }

    openLog();
    qInstallMessageHandler(logMessage);
    av_log_set_callback(logFfmpeg);
    WinAgent agent;
    QString error;
    if (!agent.start(hostAgentAddress(), &error)) {
        qCritical("%s", qUtf8Printable(error));
        return 1;
    }
    qInfo("serving this PC's apps on \\\\.\\pipe\\%s", qUtf8Printable(hostAgentAddress()));
    return app.exec();
}

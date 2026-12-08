#include "WinSession.h"

#include <QDateTime>

#include <algorithm>
#include <QLocalSocket>
#include <QThread>
#include <QTimer>

#include "WinApps.h"
#include "WinAudio.h"
#include "WinClipboard.h"
#include "WinStream.h"

namespace remora::hostagent::win {

using namespace remora::mirror;

namespace {

// A client that never attaches its video must not hold a monitor for long.
constexpr int kFirstVideoMs = 15'000;
// How long a launch may take to show its window (a cold Store app is slow), and how often the
// desk's windows are looked at for new ones of the app's.
constexpr qint64 kLaunchWindowMs = 30'000;
constexpr int kWindowPollMs = 250;
// A client this far behind is given a fresh start at the present picture instead of a backlog.
constexpr qint64 kBehindBytes = 2 << 20;

}  // namespace

std::optional<WinSessionParams> WinSessionParams::fromOptions(const QHash<QString, QString> &o,
                                                              QString *error) {
    WinSessionParams p;
    const QString nd = o.value(QStringLiteral("new_display"));
    if (!nd.isEmpty() && nd != QLatin1String("auto")) {
        const QString dims = nd.section(QLatin1Char('/'), 0, 0);
        const int x = int(dims.indexOf(QLatin1Char('x'), 0, Qt::CaseInsensitive));
        const int w = x > 0 ? dims.left(x).toInt() : 0, h = x > 0 ? dims.mid(x + 1).toInt() : 0;
        if (w < 200 || h < 200 || w > 8192 || h > 8192) {
            *error = QStringLiteral("new_display=%1 is not a size this computer can show (200 to "
                                    "8192 pixels a side)")
                         .arg(nd);
            return std::nullopt;
        }
        p.pixels = {w, h};
        const int dpi = nd.contains(QLatin1Char('/')) ? nd.section(QLatin1Char('/'), 1).toInt() : 0;
        if (dpi > 0) p.dpi = dpi;
    }
    p.codec = o.value(QStringLiteral("video_codec"), QStringLiteral("h264"));
    if (p.codec != QLatin1String("h264") && p.codec != QLatin1String("h265")) {
        *error = QStringLiteral("video_codec=%1 is not offered for this computer's apps; ask for "
                                "h264 or h265")
                     .arg(p.codec);
        return std::nullopt;
    }
    if (o.contains(QStringLiteral("video_bit_rate")))
        p.bitRate = o.value(QStringLiteral("video_bit_rate")).toInt();
    if (o.contains(QStringLiteral("max_fps")))
        p.maxFps = qBound(1, int(o.value(QStringLiteral("max_fps")).toDouble()), 120);
    p.startApp = o.value(QStringLiteral("start_app"));
    if (p.startApp.startsWith(QLatin1Char('+'))) p.startApp.remove(0, 1);
    p.closeOnAppExit = o.value(QStringLiteral("close_on_app_exit")) == QLatin1String("true");
    p.taskbar = o.value(QStringLiteral("taskbar")) == QLatin1String("true");
    return p;
}

WinSession::WinSession(quint32 id, const WinSessionParams &params, WinClipboard *clipboard,
                       QObject *parent)
    : QObject(parent), id_(id), params_(params), clipboard_(clipboard) {}

WinSession::~WinSession() {
    if (!ended_) teardown();
}

bool WinSession::start(QString *error) {
    qInfo("host agent: session %u asked for %s on a %dx%d screen at %d dpi, in %s", id_,
          params_.startApp.isEmpty() ? "no app" : qUtf8Printable(params_.startApp),
          params_.pixels.width(), params_.pixels.height(), params_.dpi, qUtf8Printable(params_.codec));
    if (!params_.startApp.isEmpty() && !findApp(params_.startApp)) {
        *error = QStringLiteral("no app %1 on this computer").arg(params_.startApp);
        return false;
    }
    if (!monitor_.attach(params_.pixels, params_.dpi, error)) return false;
    const QRect bounds = monitor_.bounds();
    translator_.setOutput(QRectF(bounds));
    qInfo("host agent: session %u on %s, %dx%d at %d%%", id_, qUtf8Printable(monitor_.device()),
          monitor_.mode().width(), monitor_.mode().height(), monitor_.scalePercent());

    thread_ = new QThread(this);
    stream_ = new WinStream({monitor_.device(), params_.codec, params_.bitRate, params_.maxFps});
    stream_->moveToThread(thread_);
    connect(thread_, &QThread::finished, stream_, &QObject::deleteLater);
    connect(stream_, &WinStream::records, this, &WinSession::onRecords);
    connect(stream_, &WinStream::failed, this, [this](const QString &why) { end(why); });
    thread_->start();
    QMetaObject::invokeMethod(stream_, &WinStream::start, Qt::QueuedConnection);

    taskbarTimer_ = new QTimer(this);
    taskbarTimer_->setInterval(400);
    connect(taskbarTimer_, &QTimer::timeout, this, &WinSession::keepTaskbar);
    taskbarTimer_->start();
    keepTaskbar();

    if (!params_.startApp.isEmpty()) {
        before_ = appWindows();
        launchedAt_ = QDateTime::currentMSecsSinceEpoch();
        // The app's windows an earlier session parked, still minimized at the desk: taken back
        // rather than starting the app again, which for an app that opens a window a start
        // (Calculator) would leave one more running after every session, and the app comes back
        // as it was left.
        for (const Hwnd w : std::as_const(adopted_)) {
            if (!windowAlive(w) || !windowMinimized(w)) continue;
            ours_.insert(w);
            if (const quint32 pid = windowAppProcess(w)) pids_.insert(pid);
        }
        if (ours_.isEmpty()) {
            QString why;
            const auto pid = launchApp(params_.startApp, &why);
            if (!pid) {
                *error = why;
                return false;
            }
            if (*pid) pids_.insert(*pid);
            launchedPid_ = *pid;
        } else {
            // Placed again once Windows has laid the new monitor out, as after a resize: placed
            // at once, a window is placed by the layout before it.
            auto placeAll = [this] {
                if (ended_) return;
                for (const Hwnd w : std::as_const(ours_)) place(w);
            };
            placeAll();
            QTimer::singleShot(500, this, placeAll);
            QTimer::singleShot(1500, this, placeAll);
            activate(*ours_.cbegin());
            if (!pids_.isEmpty()) launchedPid_ = *pids_.cbegin();
            qInfo("host agent: session %u: took back %lld window(s) parked on the desk", id_,
                  qint64(ours_.size()));
        }
        windowTimer_ = new QTimer(this);
        windowTimer_->setInterval(kWindowPollMs);
        connect(windowTimer_, &QTimer::timeout, this, &WinSession::followWindows);
        windowTimer_->start();
        followWindows();
    }
    return true;
}

// The app's windows onto the session's monitor: any new window while the launch settles (a
// single-instance app answers from a process it already had, so the window's process is not the
// one launched), then only new windows of the processes already placed, so a window opened at the
// desk stays at the desk.
void WinSession::followWindows() {
    const QSet<Hwnd> now = appWindows();
    const bool launching = QDateTime::currentMSecsSinceEpoch() - launchedAt_ < kLaunchWindowMs;
    for (const Hwnd w : now) {
        if (ours_.contains(w) || before_.contains(w)) continue;
        const quint32 pid = windowAppProcess(w);
        if (!(launching && ours_.isEmpty()) && !pids_.contains(pid)) continue;
        ours_.insert(w);
        if (pid) pids_.insert(pid);
        place(w);
        activate(w);
        qInfo("host agent: session %u: placed \"%s\" (pid %u)", id_, qUtf8Printable(windowTitle(w)), pid);
    }
    QSet<Hwnd> gone;
    for (const Hwnd w : std::as_const(ours_))
        if (!windowAlive(w)) gone.insert(w);
    ours_.subtract(gone);
    if (params_.closeOnAppExit && !gone.isEmpty() && ours_.isEmpty())
        end(QStringLiteral("the app closed"));
}

void WinSession::place(Hwnd w) {
    if (params_.taskbar) placeOn(w, monitor_.bounds());
    else placeOver(w, monitor_.bounds());
}

void WinSession::setTaskbar(bool shown) {
    if (shown == params_.taskbar) return;
    params_.taskbar = shown;
    keepTaskbar();
    for (const Hwnd w : std::as_const(ours_)) place(w);
}

void WinSession::keepTaskbar() {
    if (ended_ || !monitor_.attached()) return;
    const Hwnd bar = monitorTaskbar(monitor_.bounds());
    if (params_.taskbar) {
        if (bar && !windowShown(bar)) showWindow(bar, true);
        return;
    }
    if (bar && windowShown(bar)) showWindow(bar, false);
    for (const Hwnd w : std::as_const(ours_))
        if (windowMaximized(w)) placeOver(w, monitor_.bounds());
}

void WinSession::takeControl(QLocalSocket *control, const QByteArray &pending) {
    control_ = control;
    control->setParent(this);
    connect(control, &QLocalSocket::readyRead, this, &WinSession::onControlData);
    connect(control, &QLocalSocket::disconnected, this,
            [this] { end(QStringLiteral("the client closed the session")); });
    QTimer::singleShot(kFirstVideoMs, this, [this] {
        if (!video_) end(QStringLiteral("no video connection came"));
    });
    if (!pending.isEmpty()) {
        parser_.feed(pending);
        onControlData();
    }
}

void WinSession::onControlData() {
    if (control_) parser_.feed(control_->readAll());
    while (const auto m = parser_.next()) {
        if (m->type == ControlRecord::Resize) {
            resize(QSize(m->width, m->height), m->dpi);
            continue;
        }
        if (m->type == ControlRecord::Taskbar) {
            setTaskbar(m->taskbarShown);
            continue;
        }
        if (m->type == ControlRecord::Clipboard) {
            clipboard_->set(m->text);
            // paste: the in-image agent pastes into the focused field; here that is Ctrl+V into
            // the focused window, once the desk's clipboard holds the text.
            if (m->paste) {
                using Op = hostinput::InputOp;
                constexpr quint32 kCtrl = 29, kV = 47;
                inject({Op{Op::Key, {}, kCtrl, true}, Op{Op::Key, {}, kV, true},
                        Op{Op::Key, {}, kV, false}, Op{Op::Key, {}, kCtrl, false}});
            }
            if (m->sequence && control_) control_->write(clipboardAckRecord(m->sequence));
            continue;
        }
        inject(translator_.translate(*m));
    }
    if (parser_.error()) end(QStringLiteral("the client sent a malformed control record"));
}

void WinSession::inject(const QList<hostinput::InputOp> &ops) {
    if (ops.isEmpty()) return;
    // Keys go only to the session's own app. They type into whatever window has focus, and the
    // phone shares the desk's one keyboard: the agent never takes focus from the desk, where it
    // would take it from the person working there, so keys that arrive while another window has it
    // are dropped and the phone is told. A tap on the app focuses it, as at the desk.
    using Op = hostinput::InputOp;
    const bool keys = std::any_of(ops.begin(), ops.end(), [](const Op &o) {
        return o.kind == Op::Key || o.kind == Op::Keysym;
    });
    const bool releasesOnly = std::all_of(ops.begin(), ops.end(), [](const Op &o) {
        return (o.kind != Op::Key && o.kind != Op::Keysym) || !o.pressed;
    });
    if (keys && !releasesOnly && !pids_.contains(windowAppProcess(foregroundWindow()))) {
        QList<Op> rest;
        for (const Op &o : ops)
            if (o.kind != Op::Key && o.kind != Op::Keysym) rest << o;
        if (!rest.isEmpty()) input_.inject(rest);
        if (control_ && (!keysNoticed_.isValid() || keysNoticed_.elapsed() > 5000)) {
            control_->write(deviceNoticeRecord(QStringLiteral(
                "Not typed: another window on the computer has the keyboard. Tap the app first.")));
            keysNoticed_.start();
        }
        return;
    }
    input_.inject(ops);
}

void WinSession::resize(QSize pixels, int dpi) {
    QString error;
    if (!monitor_.change(pixels, dpi > 0 ? dpi : params_.dpi, &error)) {
        qWarning("host agent: session %u: %s", id_, qUtf8Printable(error));
        return;
    }
    if (dpi > 0) params_.dpi = dpi;
    // Windows lays the desk out again in its own time after a mode change: a window placed at once
    // was placed by the old size (seen: a rotated monitor kept its app portrait-wide). So the
    // windows are placed again once it has settled, twice, as the shell settles in two steps.
    auto replace = [this] {
        if (ended_) return;
        translator_.setOutput(QRectF(monitor_.bounds()));
        keepTaskbar();
        for (const Hwnd w : std::as_const(ours_)) place(w);
    };
    replace();
    QTimer::singleShot(500, this, replace);
    QTimer::singleShot(1500, this, replace);
    // The stream sees the new size when the capture is lost and taken again.
}

void WinSession::attachVideo(QLocalSocket *video) {
    if (video_) video_->deleteLater();
    video_ = video;
    video->setParent(this);
    skipping_ = false;
    connect(video, &QLocalSocket::bytesWritten, this, [this, video] {
        if (video == video_ && skipping_ && video->bytesToWrite() < kBehindBytes / 4) {
            skipping_ = false;
            awaitingStart_ = true;
            QMetaObject::invokeMethod(stream_, &WinStream::restartStream, Qt::QueuedConnection);
        }
    });
    // Every video connection opens at the present picture: START, FORMAT, CONFIG, a keyframe.
    awaitingStart_ = true;
    if (stream_) QMetaObject::invokeMethod(stream_, &WinStream::restartStream, Qt::QueuedConnection);
}

void WinSession::sendDeskClipboard(const QString &text) {
    if (control_ && control_->state() == QLocalSocket::ConnectedState)
        control_->write(deviceClipboardRecord(text));
}

void WinSession::attachAudio(QLocalSocket *audio) {
    stopAudio();
    audioSock_ = audio;
    audio->setParent(this);
    connect(audio, &QLocalSocket::disconnected, this, [this, audio] {
        if (audio == audioSock_) stopAudio();
    });
    startAudio(0);
}

// The app's sound comes from its process tree: the one the launch reported, else the first window
// placed. A launch that answers from a process it already had shows its window a moment later,
// so the audio waits for it, briefly.
void WinSession::startAudio(int attempt) {
    if (!audioSock_ || ended_) return;
    quint32 pid = launchedPid_;
    if (!pid) {
        for (const Hwnd w : std::as_const(ours_)) {
            pid = windowAppProcess(w);
            break;
        }
    }
    if (!pid) {
        if (attempt < 40) {
            QTimer::singleShot(250, this, [this, attempt] { startAudio(attempt + 1); });
            return;
        }
        audioSock_->write(streamEndRecord(kEndUnavailable, QStringLiteral("the app has no window yet")));
        audioSock_->flush();
        audioSock_->disconnectFromServer();
        return;
    }
    audioThread_ = new QThread(this);
    audio_ = new WinAudio(pid, 128'000);
    audio_->moveToThread(audioThread_);
    connect(audioThread_, &QThread::finished, audio_, &QObject::deleteLater);
    connect(audio_, &WinAudio::records, this, [this](const QByteArray &bytes) {
        if (audioSock_) audioSock_->write(bytes);
    });
    connect(audio_, &WinAudio::unavailable, this, [this] {
        if (audioSock_) {
            audioSock_->flush();
            audioSock_->disconnectFromServer();
        }
    });
    audioThread_->start();
    QMetaObject::invokeMethod(audio_, &WinAudio::start, Qt::QueuedConnection);
}

void WinSession::stopAudio() {
    if (audio_) {
        QMetaObject::invokeMethod(audio_, &WinAudio::stop, Qt::BlockingQueuedConnection);
        audio_ = nullptr;
    }
    if (audioThread_) {
        audioThread_->quit();
        audioThread_->wait(3000);
        audioThread_->deleteLater();
        audioThread_ = nullptr;
    }
}

void WinSession::onRecords(const QByteArray &bytes) {
    if (!video_ || skipping_) return;
    // A stream opens with START, or END in its place: records the capture thread had in flight
    // when this connection came belong to no stream of its own.
    if (awaitingStart_) {
        const quint8 type = bytes.size() < 5 ? 0 : quint8(bytes[4]);
        if (type != quint8(StreamRecord::Start) && type != quint8(StreamRecord::End)) return;
        awaitingStart_ = false;
    }
    if (video_->bytesToWrite() > kBehindBytes) {
        // Behind: drop until it drains, then begin again at a keyframe (attachVideo's handler).
        skipping_ = true;
        return;
    }
    video_->write(bytes);
}

void WinSession::end(const QString &why) {
    if (ended_) return;
    teardown();
    emit ended(id_, why);
}

void WinSession::teardown() {
    ended_ = true;
    inject(translator_.releaseAll());
    if (windowTimer_) windowTimer_->stop();
    if (taskbarTimer_) taskbarTimer_->stop();
    stopAudio();
    if (audioSock_) audioSock_->disconnectFromServer();
    if (stream_) {
        QMetaObject::invokeMethod(stream_, &WinStream::stop, Qt::BlockingQueuedConnection);
        stream_ = nullptr;
    }
    if (thread_) {
        thread_->quit();
        thread_->wait(5000);
    }
    if (video_) video_->disconnectFromServer();
    if (control_) control_->disconnectFromServer();
    // The app's windows go back to the desk, minimized, where the next session of the same app
    // takes them back from. Left on the monitor, Windows would move them onto the desk's main
    // monitor as it is detached, and back onto the phone's screen whenever a monitor came there
    // again. The taskbar goes with the monitor.
    for (const Hwnd w : std::as_const(ours_)) {
        if (!windowAlive(w)) continue;
        parkOnDesk(w);
        parked_ << w;
    }
    monitor_.detach();
}

}  // namespace remora::hostagent::win

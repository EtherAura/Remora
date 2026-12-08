#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QSize>
#include <QString>

#include "WinMonitor.h"
#include "WinWindows.h"
#include "core/HostInput.h"
#include "core/MirrorProto.h"

class QLocalSocket;
class QThread;
class QTimer;

// One Windows app on one virtual monitor, served as an agent session (bd remora-cwgw): the
// monitor attached at the phone's shape and scale, the app launched and its windows moved onto
// it, the monitor captured and encoded (WinStream), and the phone's input replayed into it. Lives
// exactly as long as its control connection, as the Linux agent's sessions do.

namespace remora::hostagent::win {

class WinAudio;
class WinClipboard;
class WinStream;

struct WinSessionParams {
    QSize pixels{1080, 2400};
    int dpi = 420;
    QString codec = QStringLiteral("h264");
    int bitRate = 8'000'000;
    int maxFps = 60;
    QString startApp;  // an Apps-folder id; empty shows the bare monitor
    bool closeOnAppExit = false;
    bool taskbar = false;  // taskbar=true: the monitor keeps Explorer's taskbar

    // nullopt with *error for options this agent cannot serve.
    static std::optional<WinSessionParams> fromOptions(const QHash<QString, QString> &options,
                                                       QString *error);
};

class WinSession : public QObject {
    Q_OBJECT
public:
    WinSession(quint32 id, const WinSessionParams &params, WinClipboard *clipboard,
               QObject *parent = nullptr);
    ~WinSession() override;

    quint32 id() const { return id_; }
    QString app() const { return params_.startApp; }
    // Before start(): the app's windows an earlier session parked on the desk. Any still minimized
    // there is taken back instead of starting the app again.
    void adopt(const QList<Hwnd> &parked) { adopted_ = parked; }
    // After the session: the windows it parked on the desk, minimized.
    QList<Hwnd> parked() const { return parked_; }
    // Attaches the monitor and launches the app; false with *error, the session never live.
    bool start(QString *error);
    void takeControl(QLocalSocket *control, const QByteArray &pending);
    void attachVideo(QLocalSocket *video);
    // The audio connection: the app's own sound (WinAudio), or END (unavailable) when there is
    // none to give.
    void attachAudio(QLocalSocket *audio);
    // The desk's clipboard changed: tell the client, as the in-image agent does.
    void sendDeskClipboard(const QString &text);
    void end(const QString &why);

signals:
    void ended(quint32 id, const QString &why);

private:
    void onControlData();
    void onRecords(const QByteArray &bytes);
    void followWindows();
    // The app's window over the monitor: maximized above the taskbar, or over the whole screen
    // where the taskbar is hidden.
    void place(Hwnd w);
    void setTaskbar(bool shown);
    // Explorer shows a hidden taskbar again when the desk changes, and a window maximized where it
    // is hidden stops short of its room: both put right again.
    void keepTaskbar();
    void resize(QSize pixels, int dpi);
    void inject(const QList<hostinput::InputOp> &ops);
    void teardown();  // everything end() undoes, without telling anyone
    void startAudio(int attempt);
    void stopAudio();

    quint32 id_;
    WinSessionParams params_;
    WinClipboard *clipboard_;
    WinMonitor monitor_;
    WinInput input_;
    hostinput::Translator translator_;
    mirror::ControlMessageParser parser_;
    QPointer<QLocalSocket> control_, video_;
    QThread *thread_ = nullptr;
    WinStream *stream_ = nullptr;
    QThread *audioThread_ = nullptr;
    WinAudio *audio_ = nullptr;
    QPointer<QLocalSocket> audioSock_;
    quint32 launchedPid_ = 0;  // the process the launch reported: a Store app's own, not its frame's
    QTimer *windowTimer_ = nullptr, *taskbarTimer_ = nullptr;
    QSet<Hwnd> before_, ours_;
    QList<Hwnd> adopted_, parked_;
    QSet<quint32> pids_;
    qint64 launchedAt_ = 0;
    bool skipping_ = false, ended_ = false, awaitingStart_ = true;
    QElapsedTimer keysNoticed_;  // since the phone was last told its keys were not typed
};

}  // namespace remora::hostagent::win

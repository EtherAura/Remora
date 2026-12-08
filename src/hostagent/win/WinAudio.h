#pragma once
#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QString>

#include <atomic>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct IAudioClient;
struct IAudioCaptureClient;
class QTimer;

// One session's sound on Windows (bd remora-cwgw.6): the app's own audio, and its child
// processes', by WASAPI process loopback (Windows 10 2004 and later), encoded as Opus at 48 kHz
// stereo, out as the records an audio connection carries (MIRROR_PROTOCOL.md §2: START, CONFIG
// with the Opus ID header, FRAME). The counterpart of the Linux agent's SessionAudio, except that
// the sound also stays on the PC's own speakers: Windows offers no way to move one app's sound
// that is not also the app's own volume. Lives on a thread of its own.

namespace remora::hostagent::win {

class WinAudio : public QObject {
    Q_OBJECT
public:
    WinAudio(quint32 pid, int bitRate);
    ~WinAudio() override;

    // The loudest sample captured since the last call, of 32767: `audio-levels` reads it.
    int takePeak();

public slots:
    void start();
    void stop();

signals:
    void records(const QByteArray &bytes);
    // No sound for this session; an END record (unavailable) went out before it.
    void unavailable(const QString &why);

private:
    void tick();
    void encode(const qint16 *samples, int frames);
    void fail(const QString &why);

    quint32 pid_;
    int bitRate_;
    QTimer *timer_ = nullptr;
    IAudioClient *client_ = nullptr;
    IAudioCaptureClient *capture_ = nullptr;
    AVCodecContext *enc_ = nullptr;
    AVFrame *frame_ = nullptr;
    AVPacket *pkt_ = nullptr;
    QByteArray pending_;  // s16 stereo samples not yet a whole Opus frame
    QElapsedTimer clock_;
    qint64 samplesOut_ = 0;
    std::atomic<int> peak_{0};
    bool stopped_ = false;
};

}  // namespace remora::hostagent::win

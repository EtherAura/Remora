#pragma once
#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QSet>
#include <QSize>
#include <QString>
#include <QStringList>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IDXGIOutputDuplication;
class QTimer;

// One session's video on Windows (bd remora-cwgw.4): the session's monitor captured by DXGI
// desktop duplication, converted to NV12 and encoded by FFmpeg, out as the stream records a video
// connection carries (MIRROR_PROTOCOL.md §2: START, FORMAT, CONFIG, FRAME, END). The encoder is
// the first of encoderCandidates() that takes a frame, and START, which names the codec, waits
// for it. Lives on a thread of its own: everything here blocks.

namespace remora::hostagent::win {

// The encoders a session of this codec ("h264", "h265") tries, best first: the GPU's own (NVENC,
// Quick Sync, AMF), then Media Foundation's, which every Windows has. An H.265 session goes on to
// H.264's, which every client decodes, when no H.265 encoder takes a frame.
QStringList encoderCandidates(const QString &codec);

// Opens the named encoder as a session does and gives it frames of this size: what came of it,
// beginning "works" when it encodes them. What `remora-host-agent encoders` prints.
QString checkEncoder(const QString &name, QSize size);

class WinStream : public QObject {
    Q_OBJECT
public:
    struct Params {
        QString device;   // the monitor, "\\.\DISPLAY14"
        QString codec;    // h264 or h265
        int bitRate = 8'000'000;
        int maxFps = 60;
    };
    explicit WinStream(const Params &params);
    ~WinStream() override;

    // The encoder in use, once the first frame is out ("h264_mf").
    QString encoderName() const { return encoderName_; }

public slots:
    void start();
    void stop();
    // The next frame is a keyframe, behind a fresh FORMAT and CONFIG: a client (re)attached.
    void restartStream();

signals:
    void records(const QByteArray &bytes);
    // The stream cannot go on; an END record went out before it.
    void failed(const QString &why);

private:
    void tick();
    bool openCapture(QString *error);
    void closeCapture();
    bool openEncoder(QSize size, QString *error);
    void closeEncoder();
    // The last picture captured, or with `repeat` the frame last encoded again.
    void encode(bool repeat);
    void fail(const QString &why);

    Params p_;
    QTimer *timer_ = nullptr;
    ID3D11Device *device_ = nullptr;
    ID3D11DeviceContext *context_ = nullptr;
    IDXGIOutputDuplication *dupl_ = nullptr;
    ID3D11Texture2D *staging_ = nullptr;
    QSize size_;
    AVCodecContext *enc_ = nullptr;
    AVFrame *frame_ = nullptr;
    AVPacket *pkt_ = nullptr;
    SwsContext *sws_ = nullptr;
    QString encoderName_;
    bool hevc_ = false;            // what the open encoder makes
    quint8 sentCodec_ = 0;         // the codec this connection's START named; 0 before it
    QSet<QString> refused_;        // encoders that opened and then refused a frame
    qint64 changePts_ = -1;        // the last new frame in, which the client may not have yet
    qint64 outPts_ = -1;           // the last packet out
    int catchUp_ = 0;              // frames repeated since, to bring it out
    QByteArray last_;          // the last frame captured, BGRA
    int lastStride_ = 0;
    bool unsent_ = false;      // last_ is newer than what the encoder has
    bool converted_ = false;   // frame_ holds a picture, for repeats
    QElapsedTimer clock_, sinceEncode_;
    bool started_ = false, needFormat_ = true, needConfig_ = true, forceKey_ = true;
    bool stopped_ = false;
};

}  // namespace remora::hostagent::win

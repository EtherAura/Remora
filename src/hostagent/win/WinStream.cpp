#include "WinStream.h"

#include <QTimer>

#include <cstring>
#include <thread>

#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include "core/MirrorProto.h"

namespace remora::hostagent::win {

using namespace remora::mirror;

namespace {

template <typename T>
void release(T *&p) {
    if (p) p->Release();
    p = nullptr;
}

// A frame repeats after this long without a change, so a client that attaches to a still screen,
// or lost a frame, still gets the picture.
constexpr qint64 kRepeatMs = 1000;

// The most frames repeated at the frame rate to bring a change out of an encoder that holds frames
// back, should packets stop coming out at all.
constexpr int kMostCatchUpFrames = 60;

// The NAL units of an Annex-B packet that configure the decoder: SPS and PPS for H.264, and the
// VPS too for H.265. Sent as CONFIG, which the client prepends to the next FRAME.
QByteArray parameterSets(const QByteArray &annexB, bool hevc) {
    QByteArray out;
    const char *d = annexB.constData();
    const qsizetype n = annexB.size();
    qsizetype i = 0;
    auto startCode = [&](qsizetype at) {
        return at + 3 <= n && d[at] == 0 && d[at + 1] == 0 && d[at + 2] == 1;
    };
    while (i < n) {
        if (!startCode(i)) {
            ++i;
            continue;
        }
        const qsizetype nal = i + 3;
        qsizetype end = nal;
        while (end < n && !startCode(end)) ++end;
        qsizetype stop = end;
        if (stop < n && stop > nal && d[stop - 1] == 0) --stop;  // a 4-byte start code's zero
        if (nal < n) {
            const int type = hevc ? (uchar(d[nal]) >> 1) & 0x3f : uchar(d[nal]) & 0x1f;
            const bool config = hevc ? (type >= 32 && type <= 34) : (type == 7 || type == 8);
            if (config) out += QByteArray("\x00\x00\x00\x01", 4) + annexB.mid(nal, stop - nal);
        }
        i = end;
    }
    return out;
}

QString avError(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(err, buf, sizeof buf);
    return QString::fromLocal8Bit(buf);
}

// One encoder, opened as a session uses it; nullptr when FFmpeg lacks it or it will not open.
AVCodecContext *openNamed(const QString &name, QSize size, int fps, int bitRate) {
    const AVCodec *codec = avcodec_find_encoder_by_name(qPrintable(name));
    if (!codec) return nullptr;
    AVCodecContext *c = avcodec_alloc_context3(codec);
    c->width = size.width() & ~1;
    c->height = size.height() & ~1;
    c->pix_fmt = AV_PIX_FMT_NV12;
    c->time_base = {1, 1'000'000};
    c->framerate = {fps, 1};
    c->bit_rate = bitRate;
    c->gop_size = fps * 2;
    c->max_b_frames = 0;
    c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (name.endsWith(QLatin1String("_nvenc"))) {
        av_opt_set(c->priv_data, "preset", "p1", 0);
        av_opt_set(c->priv_data, "tune", "ull", 0);
        av_opt_set(c->priv_data, "zerolatency", "1", 0);
    } else if (name.endsWith(QLatin1String("_amf"))) {
        av_opt_set(c->priv_data, "usage", "ultralowlatency", 0);
    } else if (name.endsWith(QLatin1String("_mf"))) {
        av_opt_set(c->priv_data, "scenario", "display_remoting", 0);
        av_opt_set(c->priv_data, "rate_control", "cbr", 0);
    }
    if (avcodec_open2(c, codec, nullptr) == 0) return c;
    avcodec_free_context(&c);
    return nullptr;
}

}  // namespace

QStringList encoderCandidates(const QString &codec) {
    const QStringList h264{QStringLiteral("h264_nvenc"), QStringLiteral("h264_qsv"),
                           QStringLiteral("h264_amf"), QStringLiteral("h264_mf")};
    if (codec != QLatin1String("h265")) return h264;
    return QStringList{QStringLiteral("hevc_nvenc"), QStringLiteral("hevc_qsv"),
                       QStringLiteral("hevc_amf"), QStringLiteral("hevc_mf")} + h264;
}

QString checkEncoder(const QString &name, QSize size) {
    QString result;
    // On a thread of its own, as a session's encoder is: Media Foundation's want a COM apartment
    // of the multithreaded kind, and the caller's may be the other.
    std::thread([&] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (!avcodec_find_encoder_by_name(qPrintable(name))) {
            result = QStringLiteral("not in this build");
        } else if (AVCodecContext *c = openNamed(name, size, 60, 8'000'000); !c) {
            result = QStringLiteral("would not open");
        } else {
            AVFrame *frame = av_frame_alloc();
            frame->format = AV_PIX_FMT_NV12;
            frame->width = c->width;
            frame->height = c->height;
            av_frame_get_buffer(frame, 32);
            memset(frame->data[0], 0x80, size_t(frame->linesize[0]) * frame->height);
            memset(frame->data[1], 0x80, size_t(frame->linesize[1]) * (frame->height / 2));
            AVPacket *pkt = av_packet_alloc();
            // As a session feeds it: a frame, then every packet that is ready. How many frames go
            // in before the first comes out is how far behind the picture an encoder runs.
            int packets = 0, err = 0, firstAfter = 0;
            QElapsedTimer took;
            took.start();
            for (int i = 0; i < 10 && err >= 0; ++i) {
                frame->pts = i * 1'000'000 / 60;
                err = avcodec_send_frame(c, frame);
                while (err >= 0 && avcodec_receive_packet(c, pkt) == 0) {
                    if (!packets++) firstAfter = i + 1;
                    av_packet_unref(pkt);
                }
            }
            result = err < 0 ? QStringLiteral("refused a frame (%1)").arg(avError(err))
                   : !packets ? QStringLiteral("took 10 frames and gave no packet")
                              : QStringLiteral("works: %1 packets from 10 frames, the first after "
                                               "%2, %3 ms a frame")
                                    .arg(packets).arg(firstAfter).arg(took.elapsed() / 10);
            av_packet_free(&pkt);
            av_frame_free(&frame);
            avcodec_free_context(&c);
        }
        CoUninitialize();
    }).join();
    return result;
}

WinStream::WinStream(const Params &params) : p_(params) {}

WinStream::~WinStream() {
    closeEncoder();
    closeCapture();
}

void WinStream::start() {
    // Media Foundation's encoders are COM objects, and this is their thread.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    clock_.start();
    sinceEncode_.start();
    QString error;
    if (!openCapture(&error)) return fail(error);
    timer_ = new QTimer(this);
    timer_->setInterval(0);
    connect(timer_, &QTimer::timeout, this, &WinStream::tick);
    timer_->start();
}

void WinStream::stop() {
    stopped_ = true;
    if (timer_) timer_->stop();
    closeEncoder();
    closeCapture();
}

void WinStream::restartStream() {
    needFormat_ = needConfig_ = forceKey_ = true;
    sentCodec_ = 0;  // this connection has had no START
    // The picture now, not at the next change: a client that attaches to a still screen
    // otherwise waits for the repeat.
    encode(false);
}

bool WinStream::openCapture(QString *error) {
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) {
        *error = QStringLiteral("DXGI is not available");
        return false;
    }
    const std::wstring want = p_.device.toStdWString();
    IDXGIAdapter1 *adapter = nullptr;
    IDXGIOutput1 *output = nullptr;
    for (UINT a = 0; !output && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput *o = nullptr;
        for (UINT i = 0; !output && adapter->EnumOutputs(i, &o) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_OUTPUT_DESC desc{};
            o->GetDesc(&desc);
            if (want == desc.DeviceName) {
                o->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void **>(&output));
                const RECT r = desc.DesktopCoordinates;
                size_ = QSize(r.right - r.left, r.bottom - r.top);
            }
            o->Release();
        }
        if (!output) release(adapter);
    }
    factory->Release();
    if (!output) {
        *error = QStringLiteral("no capturable output is %1").arg(p_.device);
        return false;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2,
                                   D3D11_SDK_VERSION, &device_, nullptr, &context_);
    adapter->Release();
    if (SUCCEEDED(hr)) hr = output->DuplicateOutput(device_, &dupl_);
    output->Release();
    if (FAILED(hr)) {
        *error = hr == E_ACCESSDENIED
                     ? QStringLiteral("Windows would not let the desk be captured: is it locked, "
                                      "or showing an administrator prompt?")
                     : QStringLiteral("could not capture %1 (0x%2)")
                           .arg(p_.device)
                           .arg(quint32(hr), 8, 16, QLatin1Char('0'));
        closeCapture();
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = UINT(size_.width());
    desc.Height = UINT(size_.height());
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &staging_))) {
        *error = QStringLiteral("could not make a %1x%2 staging texture")
                     .arg(size_.width()).arg(size_.height());
        closeCapture();
        return false;
    }
    needFormat_ = needConfig_ = forceKey_ = true;
    // A picture of the old size is no picture of this one.
    last_.clear();
    unsent_ = false;
    return true;
}

void WinStream::closeCapture() {
    release(staging_);
    release(dupl_);
    release(context_);
    release(device_);
}

bool WinStream::openEncoder(QSize size, QString *error) {
    closeEncoder();
    const int fps = qBound(1, p_.maxFps, 120);
    QStringList tried;
    for (const QString &name : encoderCandidates(p_.codec)) {
        if (!avcodec_find_encoder_by_name(qPrintable(name))) continue;
        if (!refused_.contains(name) && (enc_ = openNamed(name, size, fps, p_.bitRate))) {
            encoderName_ = name;
            hevc_ = name.startsWith(QLatin1String("hevc"));
            break;
        }
        tried << name;
    }
    if (!enc_) {
        *error = QStringLiteral("no video encoder works on this PC (tried %1)")
                     .arg(tried.isEmpty() ? QStringLiteral("none found") : tried.join(QStringLiteral(", ")));
        return false;
    }
    converted_ = false;
    frame_ = av_frame_alloc();
    frame_->format = AV_PIX_FMT_NV12;
    frame_->width = enc_->width;
    frame_->height = enc_->height;
    av_frame_get_buffer(frame_, 32);
    pkt_ = av_packet_alloc();
    sws_ = sws_getContext(size.width(), size.height(), AV_PIX_FMT_BGRA, enc_->width, enc_->height,
                          AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr, nullptr, nullptr);
    qInfo("host agent: encoding %dx%d with %s", enc_->width, enc_->height, qUtf8Printable(encoderName_));
    return true;
}

void WinStream::closeEncoder() {
    if (sws_) sws_freeContext(sws_);
    sws_ = nullptr;
    av_packet_free(&pkt_);
    av_frame_free(&frame_);
    avcodec_free_context(&enc_);
}

void WinStream::tick() {
    if (stopped_ || !dupl_) return;
    const qint64 frameMs = 1000 / qBound(1, p_.maxFps, 120);
    // An encoder can hold frames back (Media Foundation's software H.264 keeps eight, whatever its
    // low-latency setting), and then a change comes out only as later frames push it: the frame
    // goes in again, at once, until one after the change is out, since a client's decoder also
    // shows a frame only once the next one arrives.
    const bool behind = converted_ && changePts_ >= 0 && outPts_ <= changePts_ &&
                        catchUp_ < kMostCatchUpFrames;
    const qint64 wait = behind ? 0 : unsent_ ? qMax<qint64>(0, frameMs - sinceEncode_.elapsed()) : frameMs;
    DXGI_OUTDUPL_FRAME_INFO info{};
    IDXGIResource *resource = nullptr;
    HRESULT hr = dupl_->AcquireNextFrame(UINT(wait), &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (unsent_ && sinceEncode_.elapsed() >= frameMs) {
            encode(false);
        } else if (behind) {
            ++catchUp_;
            encode(true);
        } else if (converted_ && sinceEncode_.elapsed() >= kRepeatMs) {
            encode(true);
        }
        return;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        // The mode changed (a reflow) or the desk switched (a prompt, the lock screen): take the
        // output again, at whatever size it is now.
        closeCapture();
        QString error;
        if (!openCapture(&error)) {
            QTimer::singleShot(500, this, [this] {
                QString why;
                if (!stopped_ && !dupl_ && !openCapture(&why)) qWarning("host agent: %s", qUtf8Printable(why));
            });
        }
        return;
    }
    if (FAILED(hr)) return fail(QStringLiteral("capture failed (0x%1)").arg(quint32(hr), 8, 16, QLatin1Char('0')));
    // Only a pointer move: nothing new to show.
    if (info.LastPresentTime.QuadPart != 0 || last_.isEmpty()) {
        ID3D11Texture2D *tex = nullptr;
        resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex));
        if (tex) {
            context_->CopyResource(staging_, tex);
            tex->Release();
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(context_->Map(staging_, 0, D3D11_MAP_READ, 0, &map))) {
                lastStride_ = int(map.RowPitch);
                last_ = QByteArray(static_cast<const char *>(map.pData),
                                   qsizetype(map.RowPitch) * size_.height());
                context_->Unmap(staging_, 0);
                unsent_ = true;
            }
        }
    }
    resource->Release();
    dupl_->ReleaseFrame();
    // At most the frame rate: a picture that comes sooner waits its turn rather than being dropped,
    // so the last one of a burst, the screen as it stays, always goes out.
    if (unsent_ && sinceEncode_.elapsed() >= frameMs) encode(false);
}

void WinStream::encode(bool repeat) {
    if (stopped_ || last_.isEmpty()) return;
    const QSize even(size_.width() & ~1, size_.height() & ~1);
    for (;;) {
        if (!enc_ || QSize(enc_->width, enc_->height) != even) {
            QString error;
            if (!openEncoder(size_, &error)) return fail(error);
            needFormat_ = true;
            changePts_ = outPts_ = -1;
        }
        if (needFormat_) needConfig_ = forceKey_ = true;
        if (av_frame_make_writable(frame_) < 0) return;
        // A repeat is the frame as it was converted: only a new picture is converted again.
        const bool convert = !repeat || !converted_;
        if (convert) {
            const uint8_t *src[] = {reinterpret_cast<const uint8_t *>(last_.constData())};
            const int srcStride[] = {lastStride_};
            sws_scale(sws_, src, srcStride, 0, size_.height(), frame_->data, frame_->linesize);
            converted_ = true;
            unsent_ = false;
        }
        frame_->pts = clock_.nsecsElapsed() / 1000;
        if (forceKey_) {
            frame_->pict_type = AV_PICTURE_TYPE_I;
            frame_->flags |= AV_FRAME_FLAG_KEY;
        } else {
            frame_->pict_type = AV_PICTURE_TYPE_NONE;
            frame_->flags &= ~AV_FRAME_FLAG_KEY;
        }
        const bool change = convert || forceKey_;  // a keyframe is new to the client too
        const int err = avcodec_send_frame(enc_, frame_);
        if (err >= 0) {
            if (change) {
                changePts_ = frame_->pts;
                catchUp_ = 0;
            }
            break;
        }
        // An encoder can open and then refuse every frame, as Media Foundation's H.265 does in a
        // virtual machine: the next one, for the rest of the session.
        qWarning("host agent: %s refused a frame (%s)", qUtf8Printable(encoderName_),
                 qUtf8Printable(avError(err)));
        refused_ << encoderName_;
        closeEncoder();
    }
    forceKey_ = false;
    sinceEncode_.restart();
    // START names the codec, so it waits for an encoder that took a frame, and comes again if a
    // later fallback changes the codec.
    const quint8 codec = hevc_ ? kCodecH265 : kCodecH264;
    if (sentCodec_ != codec) {
        emit records(streamStartRecord(codec));
        sentCodec_ = codec;
    }
    if (needFormat_) {
        emit records(streamFormatRecord(quint32(enc_->width), quint32(enc_->height), started_));
        started_ = true;
        needFormat_ = false;
    }
    while (avcodec_receive_packet(enc_, pkt_) == 0) {
        const QByteArray data(reinterpret_cast<const char *>(pkt_->data), pkt_->size);
        const bool key = pkt_->flags & AV_PKT_FLAG_KEY;
        outPts_ = qMax<qint64>(outPts_, pkt_->pts);
        if (key && needConfig_) {
            const QByteArray config = parameterSets(data, hevc_);
            if (!config.isEmpty()) {
                emit records(streamConfigRecord(config));
                needConfig_ = false;
            }
        }
        // A client waits for its CONFIG: nothing before the first keyframe goes out.
        if (!needConfig_) emit records(streamFrameRecord(quint64(qMax<int64_t>(0, pkt_->pts)), key, data));
        av_packet_unref(pkt_);
    }
}

void WinStream::fail(const QString &why) {
    if (stopped_) return;
    stopped_ = true;
    if (timer_) timer_->stop();
    emit records(streamEndRecord(kEndFailed, why));
    emit failed(why);
}

}  // namespace remora::hostagent::win

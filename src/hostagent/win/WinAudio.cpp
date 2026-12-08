#include "WinAudio.h"

#include <QTimer>

#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

#include "core/MirrorProto.h"

namespace remora::hostagent::win {

using namespace remora::mirror;

namespace {

// audioclientactivationparams.h, which the toolchain does not carry (Windows 10 2004's SDK).
enum ActivationType { kActivationDefault = 0, kActivationProcessLoopback = 1 };
enum LoopbackMode { kIncludeTargetProcessTree = 0, kExcludeTargetProcessTree = 1 };
struct ProcessLoopbackParams {
    DWORD targetProcessId;
    LoopbackMode loopbackMode;
};
struct ActivationParams {
    ActivationType activationType;
    ProcessLoopbackParams processLoopbackParams;
};
constexpr wchar_t kProcessLoopbackDevice[] = L"VAD\\Process_Loopback";

constexpr int kRate = 48000, kChannels = 2, kFrameSamples = 960;  // Opus's 20 ms

// The completion handler ActivateAudioInterfaceAsync calls on a thread of its own: agile, as it
// must be, and it only signals the waiting thread.
class Activation : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~Activation() { CloseHandle(done); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
        else if (iid == __uuidof(IAgileObject))
            *out = static_cast<IAgileObject *>(this);
        else
            return (*out = nullptr), E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }  // owned by the caller's stack
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *) override {
        SetEvent(done);
        return S_OK;
    }

private:
    ULONG refs_ = 1;
};

QString hr(HRESULT r) { return QStringLiteral("0x%1").arg(quint32(r), 8, 16, QLatin1Char('0')); }

}  // namespace

WinAudio::WinAudio(quint32 pid, int bitRate) : pid_(pid), bitRate_(bitRate) {}

WinAudio::~WinAudio() { stop(); }

void WinAudio::start() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ActivationParams params{kActivationProcessLoopback, {pid_, kIncludeTargetProcessTree}};
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof params;
    pv.blob.pBlobData = reinterpret_cast<BYTE *>(&params);
    Activation handler;
    IActivateAudioInterfaceAsyncOperation *op = nullptr;
    HRESULT r = ActivateAudioInterfaceAsync(kProcessLoopbackDevice, __uuidof(IAudioClient), &pv,
                                            &handler, &op);
    if (FAILED(r))
        return fail(QStringLiteral("Windows would not capture one app's sound (%1): it needs "
                                   "Windows 10 2004 or later").arg(hr(r)));
    WaitForSingleObject(handler.done, 5000);
    HRESULT activated = E_FAIL;
    IUnknown *unknown = nullptr;
    op->GetActivateResult(&activated, &unknown);
    op->Release();
    if (FAILED(activated) || !unknown)
        return fail(QStringLiteral("could not capture the app's sound (%1)").arg(hr(activated)));
    unknown->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void **>(&client_));
    unknown->Release();
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = kChannels;
    format.nSamplesPerSec = kRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    r = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                            200'000 /* 20 ms */, 0, &format, nullptr);
    if (SUCCEEDED(r))
        r = client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(&capture_));
    if (FAILED(r)) return fail(QStringLiteral("could not open the app's sound (%1)").arg(hr(r)));

    const AVCodec *codec = avcodec_find_encoder_by_name("libopus");
    if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_OPUS);
    enc_ = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!enc_) return fail(QStringLiteral("no Opus encoder"));
    enc_->sample_rate = kRate;
    av_channel_layout_default(&enc_->ch_layout, kChannels);
    enc_->sample_fmt = AV_SAMPLE_FMT_S16;
    enc_->bit_rate = bitRate_;
    enc_->time_base = {1, kRate};
    if (avcodec_open2(enc_, codec, nullptr) < 0) return fail(QStringLiteral("the Opus encoder would not open"));
    frame_ = av_frame_alloc();
    frame_->format = AV_SAMPLE_FMT_S16;
    frame_->nb_samples = kFrameSamples;
    av_channel_layout_copy(&frame_->ch_layout, &enc_->ch_layout);
    av_frame_get_buffer(frame_, 0);
    pkt_ = av_packet_alloc();

    emit records(streamStartRecord(kCodecOpus));
    // The Opus ID header ("OpusHead"), which libopus gives as its extradata.
    emit records(streamConfigRecord(QByteArray(reinterpret_cast<const char *>(enc_->extradata),
                                               enc_->extradata_size)));
    client_->Start();
    clock_.start();
    timer_ = new QTimer(this);
    timer_->setInterval(10);
    connect(timer_, &QTimer::timeout, this, &WinAudio::tick);
    timer_->start();
}

void WinAudio::stop() {
    if (stopped_) return;
    stopped_ = true;
    if (timer_) timer_->stop();
    if (client_) client_->Stop();
    if (capture_) capture_->Release();
    if (client_) client_->Release();
    capture_ = nullptr;
    client_ = nullptr;
    av_packet_free(&pkt_);
    av_frame_free(&frame_);
    avcodec_free_context(&enc_);
}

void WinAudio::tick() {
    if (stopped_ || !capture_) return;
    UINT32 packet = 0;
    while (SUCCEEDED(capture_->GetNextPacketSize(&packet)) && packet > 0) {
        BYTE *data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) return;
        const int bytes = int(frames) * kChannels * 2;
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
            pending_.append(QByteArray(bytes, '\0'));
        else
            pending_.append(reinterpret_cast<const char *>(data), bytes);
        capture_->ReleaseBuffer(frames);
    }
    const int frameBytes = kFrameSamples * kChannels * 2;
    while (pending_.size() >= frameBytes) {
        encode(reinterpret_cast<const qint16 *>(pending_.constData()), kFrameSamples);
        pending_.remove(0, frameBytes);
    }
}

int WinAudio::takePeak() { return peak_.exchange(0); }

void WinAudio::encode(const qint16 *samples, int frames) {
    int peak = 0;
    for (int i = 0; i < frames * kChannels; ++i) peak = qMax(peak, std::abs(int(samples[i])));
    if (peak > peak_) peak_ = peak;
    if (av_frame_make_writable(frame_) < 0) return;
    memcpy(frame_->data[0], samples, size_t(frames) * kChannels * 2);
    frame_->pts = samplesOut_;
    samplesOut_ += frames;
    if (avcodec_send_frame(enc_, frame_) < 0) return;
    while (avcodec_receive_packet(enc_, pkt_) == 0) {
        const quint64 ptsUs = quint64(qMax<int64_t>(0, pkt_->pts)) * 1'000'000 / kRate;
        emit records(streamFrameRecord(ptsUs, false,
                                       QByteArray(reinterpret_cast<const char *>(pkt_->data), pkt_->size)));
        av_packet_unref(pkt_);
    }
}

void WinAudio::fail(const QString &why) {
    qWarning("host agent: %s", qUtf8Printable(why));
    emit records(streamEndRecord(kEndUnavailable, why));
    emit unavailable(why);
    stop();
}

}  // namespace remora::hostagent::win

#pragma once
#include <QImage>
#include <QList>
#include <QSize>
#include <QString>
#include <functional>
#include <memory>
#include <optional>

struct AVBufferRef;
struct AVCodec;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

namespace remora::mirror {

// A decoded frame, still in the decoder's own pixel format, reference-counted so passing it
// around copies nothing. Convert to QImage only where an actual image is needed (--shot).
struct VideoFrame {
    std::shared_ptr<AVFrame> av;
    QSize size;
    bool isNull() const { return !av; }
    // Software conversion to RGB — the old per-frame path, now used only on demand. A frame with
    // a zero or negative width or height converts to an empty image.
    QImage toImage() const;
    // How toImage() creates its scaling context: (srcW, srcH, srcFormat, dstW, dstH, dstFormat),
    // formats as AVPixelFormat widened. A seam for the offline tests, which observe whether a
    // context was asked for at all; toImage() uses sws_getContext.
    using ScalerFactory = std::function<SwsContext *(int, int, int, int, int, int)>;
    QImage toImage(const ScalerFactory &makeScaler) const;
};

// libavcodec wrapper: merged media-packet payloads in, RGB frames out. Hardware decode follows
// --hwdec, which the resolver turns on by default; "auto" tries CUDA/NVDEC before VAAPI on Linux
// and before D3D11VA on Windows — the reasons, and which modes reach which API per platform, are
// core/MirrorHwDecode's.
class Decoder {
public:
    Decoder() = default;
    Decoder(const Decoder &) = delete;
    Decoder &operator=(const Decoder &) = delete;
    ~Decoder();

    // hwdec: "" / "off" / "0" = software; "auto" / "1" = CUDA, then the VAAPI probe on Linux or
    // D3D11VA on Windows; "cuda" / "nvdec"; "d3d11va" (Windows, default adapter); "vaapi"
    // (Linux render-node probe, nvidia/nouveau nodes rejected); anything else = an explicit
    // /dev/dri node for VAAPI (Linux). Hw setup failure — no device, or one the stream's codec,
    // profile or size cannot use — falls back to software with a warning; a mid-stream download
    // failure is reported per frame.
    bool init(quint8 codecId, const QString &hwdec, QString *error);
    // How init() looks a decoder up by AVCodecID (widened); unset means avcodec_find_decoder.
    // A seam for the offline tests, which observe whether a lookup was attempted at all.
    using CodecLookup = const AVCodec *(*)(int codecId);
    void setCodecLookup(CodecLookup lookup) { codecLookup_ = lookup; }
    // Build the hw device context now rather than at the first packet. Optional and idempotent:
    // init() does it itself if this was never called.
    void warmHardware(const QString &hwdec);
    // Drop the codec and its surface pool, retaining the device and its GL registrations.
    // The next init() must be followed by an independently decodable frame.
    void releaseSurfaces();
    bool usingCuda() const;
    // Zero-copy hand-off (bd remora-28ix.2.3): keep decoded CUDA frames on the GPU instead of
    // downloading them — the render window copies them device-to-device into its textures. The
    // window arms this once its GL context proves willing, and disarms it if interop fails
    // mid-stream. Honored only for CUDA.
    void setKeepHwFrames(bool keep) { keepHwFrames_ = keep; }
    // Enabled by a Wayland renderer that can import VA-API NV12 DMA-BUFs.
    void setKeepVaapiFrames(bool keep) { keepVaapiFrames_ = keep; }
    // The decoder device's CUcontext for GL interop registration; null unless hw decode is CUDA.
    void *cudaContext() const;
    // One demuxed payload (config already merged for h264/h265) → zero or more frames.
    //
    // Frames come out as the decoder produced them (NV12 in practice) and are NOT converted here.
    // Converting cost 7.4 ms/frame of CPU colour conversion plus a 3.0 ms 30 MiB copy at
    // 3760x1992, measured — and then the result was uploaded to the GPU anyway, at 4 bytes/pixel
    // instead of 1.5. The renderer takes the YUV planes and converts on the GPU, so this just
    // hands over a reference (bd remora-28ix.2.1).
    QList<VideoFrame> decode(const QByteArray &payload, QString *error);

private:
    void setupHw(const QString &hwdec);
    bool tryHwDevice(int deviceType, const QByteArray &node);  // AVHWDeviceType, widened

    AVCodecContext *ctx_ = nullptr;
    AVFrame *frame_ = nullptr;
    AVFrame *swFrame_ = nullptr;  // hw-surface download target
    AVPacket *pkt_ = nullptr;
    AVBufferRef *hwDevice_ = nullptr;
    int hwPixFmt_ = -1;  // AVPixelFormat the get_format callback selects
    bool keepVaapiFrames_ = false;
    bool keepHwFrames_ = false;  // zero-copy: skip the download, hand out the CUDA frame
    CodecLookup codecLookup_ = nullptr;
};

}  // namespace remora::mirror

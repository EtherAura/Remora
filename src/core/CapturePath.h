#pragma once
#include <QList>
#include <QSize>

// How a phone session's frames leave KWin (docs/PHONE_APP.md §3): as DMA-BUFs the encoder imports
// on the GPU that drew them, or through shared memory, which KWin reads back and the encoder
// copies. Pure: the output's size and the layouts KWin offers in.
//
// Measured on NVIDIA (KWin 6.8.3, driver 620.73; remora-7h0s): a small virtual output
// comes through DMA-BUF with one of KWin's three buffers solid black every time it comes round,
// a black frame in every three, flicker on the phone. 574x1280 and 576x1280 at every density
// tried; the phone app's Light size (long side 1280) is that case. Clean from 720x1600 up
// (1344x2992 at 420 and 480 dpi, 1340x2992), and shared memory clean at every size. The cause
// looks like KWin's: nothing it drew reaches that buffer, not even the damage it redraws every
// frame, and the buffer is black from its first use.

namespace remora::capture {

// The DRM format modifier vendor of NVIDIA's own layouts (drm_fourcc.h).
inline constexpr quint64 kModVendorNvidia = 0x03;

// Below this long side (pixels), an NVIDIA-drawn output goes through shared memory: black
// measured at 1280, clean from 1600, nothing between measured.
inline constexpr int kSharedMemoryBelowLongSide = 1600;

// True when the session's frames should come through shared memory: an output smaller than the
// bound, drawn by NVIDIA (any layout KWin offers is NVIDIA's). Elsewhere, and on any other GPU,
// DMA-BUF.
bool sharedMemoryCapture(QSize pixels, const QList<quint64> &offeredModifiers);

}  // namespace remora::capture

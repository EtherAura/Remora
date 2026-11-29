#include "CapturePath.h"

#include <algorithm>

namespace remora::capture {

bool sharedMemoryCapture(QSize pixels, const QList<quint64> &offeredModifiers) {
    if (pixels.isEmpty() || std::max(pixels.width(), pixels.height()) >= kSharedMemoryBelowLongSide)
        return false;
    return std::any_of(offeredModifiers.cbegin(), offeredModifiers.cend(),
                       [](quint64 m) { return (m >> 56) == kModVendorNvidia; });
}

}  // namespace remora::capture

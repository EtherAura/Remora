#pragma once

#include <QString>

namespace remora {

// The channel followed by the signed public image catalog and the Windows starter profile.
inline constexpr int kPublicImageAndroidVersion = 17;
inline const QString kPublicImageTag = QStringLiteral("remora24:x86_64-public");

}  // namespace remora

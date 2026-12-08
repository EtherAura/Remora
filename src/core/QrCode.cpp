#include "core/QrCode.h"

#include <vector>

#include "third_party/qrcodegen/qrcodegen.hpp"

namespace remora::qr {

QList<QList<bool>> encode(const QByteArray &text) {
    const std::vector<std::uint8_t> bytes(text.cbegin(), text.cend());
    try {
        // Byte mode and no boost: encodeText would raise the level whenever a code has room, and
        // the level is the one the protocol states.
        const qrcodegen::QrCode code = qrcodegen::QrCode::encodeSegments(
            {qrcodegen::QrSegment::makeBytes(bytes)}, qrcodegen::QrCode::Ecc::MEDIUM, 1, 40, -1,
            false);
        QList<QList<bool>> rows(code.getSize());
        for (int y = 0; y < code.getSize(); ++y) {
            rows[y].resize(code.getSize());
            for (int x = 0; x < code.getSize(); ++x) rows[y][x] = code.getModule(x, y);
        }
        return rows;
    } catch (const qrcodegen::data_too_long &) {
        return {};
    }
}

QString terminalArt(const QList<QList<bool>> &modules, int margin) {
    const int n = int(modules.size()), side = n + 2 * margin;
    auto light = [&](int x, int y) {
        x -= margin;
        y -= margin;
        return !(x >= 0 && y >= 0 && x < n && y < n && modules[y][x]);
    };
    QString art;
    for (int y = 0; y < side; y += 2) {
        art += QStringLiteral("\x1b[40;37m");
        for (int x = 0; x < side; ++x) {
            const bool top = light(x, y), bottom = y + 1 < side && light(x, y + 1);
            art += top ? (bottom ? QChar(0x2588) : QChar(0x2580))
                       : (bottom ? QChar(0x2584) : QChar(u' '));
        }
        art += QStringLiteral("\x1b[0m\n");
    }
    return art;
}

}  // namespace remora::qr

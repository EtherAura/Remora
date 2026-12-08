#pragma once
#include <QByteArray>
#include <QList>
#include <QString>

// The pairing link as a QR code (docs/LINK_PROTOCOL.md), for `remora link pair` and the Phone
// page. Drawn here, with Project Nayuki's encoder (src/third_party/qrcodegen), rather than by the
// qrencode command, which a Windows PC does not have. Error correction at level M, exactly: a
// phone held at an angle to a screen misreads modules, and M survives twice as many as L for one
// size step (phone/test measures it).

namespace remora::qr {

// The code's modules row by row, true for dark, with no quiet zone. Empty when `text` does not
// fit in a version 40 code.
QList<QList<bool>> encode(const QByteArray &text);

// For a terminal: two rows of modules a line as half blocks inside a quiet zone of `margin`
// modules, white on black forced with ANSI colours (as qrencode's ansiutf8 does), so a terminal
// with a light background does not show the code inverted.
QString terminalArt(const QList<QList<bool>> &modules, int margin);

}  // namespace remora::qr

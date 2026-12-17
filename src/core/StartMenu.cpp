#include "core/StartMenu.h"

#include <QRegularExpression>
#include <QtEndian>
#include <limits>

namespace remora {

QVector<ListedApp> parseListApps(const QString &raw) {
    static const QRegularExpression kEntry(QStringLiteral("^\\s*[-*]\\s+(.*\\S)\\s+(\\S+)\\s*$"));
    QVector<ListedApp> out;
    for (const QString &line : raw.split(QLatin1Char('\n'))) {
        const QRegularExpressionMatch m = kEntry.match(line);
        if (!m.hasMatch()) continue;
        ListedApp a{m.captured(2), m.captured(1).trimmed()};
        // The script's own filter: a package has a dot, and an entry has a name.
        if (a.pkg.contains(QLatin1Char('.')) && !a.name.isEmpty()) out << a;
    }
    return out;
}

QString windowsQuoteArg(const QString &arg) {
    static const QRegularExpression kNeedsQuotes(QStringLiteral("[\\s\"]"));
    if (!arg.isEmpty() && !arg.contains(kNeedsQuotes)) return arg;
    QString out(QLatin1Char('"'));
    int slashes = 0;
    for (const QChar c : arg) {
        if (c == QLatin1Char('\\')) {
            ++slashes;
            continue;
        }
        // Backslashes before a quote are doubled, and the quote escaped; any others are literal.
        out += QString(c == QLatin1Char('"') ? slashes * 2 + 1 : slashes, QLatin1Char('\\'));
        out += c;
        slashes = 0;
    }
    // Before the closing quote, so that it still closes.
    out += QString(slashes * 2, QLatin1Char('\\'));
    out += QLatin1Char('"');
    return out;
}

QString windowsArgs(const QStringList &args) {
    QStringList quoted;
    for (const QString &a : args) quoted << windowsQuoteArg(a);
    return quoted.join(QLatin1Char(' '));
}

QString windowsFileName(const QString &name) {
    constexpr int kMaxNameLength = 100;
    const auto stripInvalidSuffix = [](QString &text) {
        while (!text.isEmpty()) {
            const QChar last = text.back();
            // The UTF-16 limit can expose punctuation or cut a surrogate pair.
            if (last != QLatin1Char('.') && last != QLatin1Char(' ') && !last.isHighSurrogate())
                break;
            text.chop(1);
        }
    };
    QString s;
    for (const QChar c : name)
        s += (c.unicode() < 0x20 || QStringLiteral("<>:\"/\\|?*").contains(c)) ? QLatin1Char('_')
                                                                                : c;
    s = s.trimmed();
    stripInvalidSuffix(s);
    if (s.size() > kMaxNameLength) {
        s = s.left(kMaxNameLength).trimmed();
        stripInvalidSuffix(s);
    }
    // A device name is reserved with any extension, so "NUL.lnk" opens the device, not a file.
    static const QRegularExpression kDevice(
        QStringLiteral("^(CON|PRN|AUX|NUL|(?:COM|LPT)[1-9\u00B9\u00B2\u00B3])(\\..*)?$"),
        QRegularExpression::CaseInsensitiveOption);
    if (s.isEmpty()) return QStringLiteral("_");
    const QRegularExpressionMatch device = kDevice.match(s);
    if (device.hasMatch()) {
        s.insert(device.capturedLength(1), QLatin1Char('_'));
        if (s.size() > kMaxNameLength) {
            s.truncate(kMaxNameLength);
            stripInvalidSuffix(s);
        }
    }
    return s;
}

QByteArray icoFromPng(const QByteArray &png) {
    static const QByteArray kSignature("\x89PNG\r\n\x1a\n", 8);
    constexpr qsizetype kChunkFraming = 12;  // length, type and CRC
    constexpr qsizetype kIcoHeader = 6 + 16;
    if (!png.startsWith(kSignature)) return {};

    qsizetype offset = kSignature.size();
    bool sawIdat = false;
    for (;;) {
        const qsizetype remaining = png.size() - offset;
        if (remaining < kChunkFraming) return {};
        const char *chunk = png.constData() + offset;
        const quint32 length = qFromBigEndian<quint32>(chunk);
        if (length > quint64(remaining - kChunkFraming)) return {};
        const QByteArrayView type(chunk + 4, 4);
        if (offset == kSignature.size() && (type != "IHDR" || length != 13)) return {};

        offset += kChunkFraming + qsizetype(length);
        if (type == "IDAT") sawIdat = true;
        if (type == "IEND") {
            if (length != 0 || !sawIdat || offset != png.size()) return {};
            break;
        }
    }

    if (quint64(offset) > std::numeric_limits<quint32>::max() ||
        offset > std::numeric_limits<qsizetype>::max() - kIcoHeader)
        return {};
    // Width and height are the first two fields of the validated IHDR.
    const quint32 w = qFromBigEndian<quint32>(png.constData() + 16);
    const quint32 h = qFromBigEndian<quint32>(png.constData() + 20);
    if (w == 0 || h == 0 || w > 256 || h > 256) return {};
    QByteArray ico(kIcoHeader, '\0');
    char *d = ico.data();
    qToLittleEndian<quint16>(1, d + 2);  // type: icon
    qToLittleEndian<quint16>(1, d + 4);  // one image
    d[6] = char(w == 256 ? 0 : w);       // 0 means 256
    d[7] = char(h == 256 ? 0 : h);
    qToLittleEndian<quint16>(1, d + 10);   // colour planes
    qToLittleEndian<quint16>(32, d + 12);  // bits per pixel
    qToLittleEndian<quint32>(quint32(offset), d + 14);
    qToLittleEndian<quint32>(kIcoHeader, d + 18);  // where the image starts
    return ico + png;
}

}  // namespace remora

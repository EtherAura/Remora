#pragma once
#include <QByteArray>
#include <QList>
#include <QSize>
#include <QString>

#include <algorithm>
#include <cmath>

// The phone's screen on Windows (bd remora-cwgw.2): the Virtual Display Driver cannot make a
// monitor of an arbitrary size at runtime, only switch it among the modes its settings list. So
// the installer lists a dense set of phone and tablet shapes, and a session takes the mode closest
// to the phone's own: the same shape first, then the nearest size. Pure, so the suites check it on
// every platform; the Windows display calls are in WinMonitor.

namespace remora::hostagent::win {

// The driver takes at most 48 modes: with 56 or more it presents no monitor at all (measured on
// 26.12.3). So, both orientations of: the phone app's Light (1280) and Balanced (1920) long sides
// and its Full size on 1080p- (2400) and 1440p-class (3120) phones; short-to-long ratios of 21:9 to
// 16:9 phones and 16:10 tablets. Sides are multiples of 8, as video encoders want them.
inline constexpr int kMostVddModes = 48;
inline QList<QSize> presetModes() {
    static const int longSides[] = {1280, 1920, 2400, 3120};
    static const double ratios[] = {9.0 / 21, 9.0 / 20, 9.0 / 19.5, 9.0 / 18, 9.0 / 16, 10.0 / 16};
    QList<QSize> modes;
    for (const int l : longSides) {
        for (const double r : ratios) {
            const int s = int(std::lround(l * r / 8.0)) * 8;
            modes << QSize(s, l) << QSize(l, s);
        }
    }
    return modes;
}

// The mode for a phone that asked for `wanted` pixels: the closest shape, and among modes of that
// shape (within 1%) the one nearest in size. Invalid when there are no modes.
inline QSize pickMode(const QList<QSize> &modes, QSize wanted) {
    if (modes.isEmpty() || wanted.isEmpty()) return {};
    const double aspect = double(wanted.width()) / wanted.height();
    auto shapeError = [&](QSize m) {
        return std::abs(std::log(double(m.width()) / m.height() / aspect));
    };
    double best = shapeError(modes.first());
    for (const QSize m : modes) best = std::min(best, shapeError(m));
    QList<QSize> shaped;
    for (const QSize m : modes)
        if (shapeError(m) <= best + 0.01) shaped << m;
    const double area = double(wanted.width()) * wanted.height();
    auto sizeError = [&](QSize m) { return std::abs(std::log(double(m.width()) * m.height() / area)); };
    return *std::min_element(shaped.begin(), shaped.end(),
                             [&](QSize a, QSize b) { return sizeError(a) < sizeError(b); });
}

// Windows' display scale for a phone's density. The phone states its density as Android does,
// 160 dpi being 100%, and Windows offers a monitor only these steps: the nearest, so a Windows
// app on the phone is about as large as an Android app there.
inline const QList<int> &windowsScaleSteps() {
    static const QList<int> steps{100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500};
    return steps;
}
inline int windowsScalePercent(int dpi) {
    const double want = dpi * 100.0 / 160.0;
    int best = 100;
    for (const int s : windowsScaleSteps())
        if (std::abs(s - want) < std::abs(best - want)) best = s;
    return best;
}

// The Virtual Display Driver's settings, as Remora installs them: `monitors` monitors, the
// preset modes at 60 Hz, and nothing else switched on.
inline QByteArray vddSettingsXml(const QList<QSize> &modes, int monitors) {
    QByteArray xml =
        "<?xml version='1.0' encoding='utf-8'?>\n"
        "<!-- Written by Remora (remora-host-agent vdd-settings): the phone's screen on this PC.\n"
        "     Remora attaches a monitor for a phone session and detaches it afterwards. -->\n"
        "<vdd_settings>\n"
        "    <monitors>\n        <count>" + QByteArray::number(monitors) + "</count>\n    </monitors>\n"
        "    <gpu>\n        <friendlyname>default</friendlyname>\n    </gpu>\n"
        "    <global>\n        <g_refresh_rate>60</g_refresh_rate>\n    </global>\n"
        "    <resolutions>\n";
    for (const QSize m : modes)
        xml += "        <resolution><width>" + QByteArray::number(m.width()) + "</width><height>" +
               QByteArray::number(m.height()) + "</height><refresh_rate>60</refresh_rate></resolution>\n";
    xml += "    </resolutions>\n"
           "    <logging>\n        <SendLogsThroughPipe>false</SendLogsThroughPipe>\n"
           "        <logging>false</logging>\n        <debuglogging>false</debuglogging>\n"
           "    </logging>\n"
           "    <colour>\n        <SDR10bit>false</SDR10bit>\n        <HDRPlus>false</HDRPlus>\n"
           "        <ColourFormat>RGB</ColourFormat>\n    </colour>\n"
           "    <cursor>\n        <HardwareCursor>false</HardwareCursor>\n    </cursor>\n"
           "</vdd_settings>\n";
    return xml;
}

}  // namespace remora::hostagent::win

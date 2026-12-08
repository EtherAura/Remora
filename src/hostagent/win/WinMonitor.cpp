#include "WinMonitor.h"

#include <vector>

#define NOMINMAX
#include <windows.h>

#include "Modes.h"

namespace remora::hostagent::win {

namespace {

QString changeError(LONG r) {
    switch (r) {
        case DISP_CHANGE_BADMODE: return QStringLiteral("the mode is not one the monitor offers");
        case DISP_CHANGE_BADPARAM: return QStringLiteral("Windows rejected the settings");
        case DISP_CHANGE_FAILED: return QStringLiteral("the display driver failed the change");
        case DISP_CHANGE_NOTUPDATED: return QStringLiteral("Windows could not save the settings");
        case DISP_CHANGE_RESTART: return QStringLiteral("Windows wants a restart for it");
        default: return QStringLiteral("error %1").arg(r);
    }
}

// The change for one device, staged, then applied to the whole desk in one go: Windows lays out
// every monitor again on each apply, so staging first keeps it to a single re-layout.
bool stage(const QString &device, QSize mode, QPoint at, QString *error) {
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
    dm.dmPosition = {at.x(), at.y()};
    dm.dmPelsWidth = DWORD(mode.width());   // 0×0 detaches the monitor from the desk
    dm.dmPelsHeight = DWORD(mode.height());
    const std::wstring dev = device.toStdWString();
    const LONG r = ChangeDisplaySettingsExW(dev.c_str(), &dm, nullptr,
                                            CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) {
        *error = QStringLiteral("could not change %1: %2").arg(device, changeError(r));
        return false;
    }
    return true;
}

bool applyStaged(QString *error) {
    const LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) {
        *error = QStringLiteral("could not apply the display change: %1").arg(changeError(r));
        return false;
    }
    return true;
}

// The desk: what every attached monitor but the driver's covers.
QRect deskBounds() {
    QRect desk;
    for (const DisplayInfo &d : displays())
        if (d.attached && !d.virtualMonitor) desk = desk.united(d.bounds);
    return desk;
}

// Undocumented, but what Settings > Display uses and long relied on: a source's DPI scale as
// steps relative to the monitor's recommended one.
constexpr int kGetDpiScale = -3, kSetDpiScale = -4;
struct DpiScaleGet {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    INT32 minRel, curRel, maxRel;
};
struct DpiScaleSet {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    INT32 rel;
};

bool findSource(const QString &device, LUID *adapter, UINT32 *source) {
    UINT32 paths = 0, modes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes) != ERROR_SUCCESS)
        return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> p(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> m(modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, p.data(), &modes, m.data(), nullptr) !=
        ERROR_SUCCESS)
        return false;
    for (UINT32 i = 0; i < paths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        name.header.size = sizeof name;
        name.header.adapterId = p[i].sourceInfo.adapterId;
        name.header.id = p[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) continue;
        if (QString::fromWCharArray(name.viewGdiDeviceName) == device) {
            *adapter = p[i].sourceInfo.adapterId;
            *source = p[i].sourceInfo.id;
            return true;
        }
    }
    return false;
}

}  // namespace

QList<DisplayInfo> displays() {
    QList<DisplayInfo> out;
    for (DWORD i = 0;; ++i) {
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof dd;
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) continue;
        DisplayInfo d;
        d.device = QString::fromWCharArray(dd.DeviceName);
        d.adapter = QString::fromWCharArray(dd.DeviceString);
        d.virtualMonitor =
            d.adapter.contains(QLatin1String("Virtual Display Driver"), Qt::CaseInsensitive) ||
            QString::fromWCharArray(dd.DeviceID).contains(QLatin1String("MttVDD"), Qt::CaseInsensitive);
        d.attached = dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP;
        DEVMODEW dm{};
        dm.dmSize = sizeof dm;
        if (d.attached && EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm))
            d.bounds = QRect(dm.dmPosition.x, dm.dmPosition.y, int(dm.dmPelsWidth),
                             int(dm.dmPelsHeight));
        for (DWORD n = 0; EnumDisplaySettingsW(dd.DeviceName, n, &dm); ++n) {
            const QSize s(int(dm.dmPelsWidth), int(dm.dmPelsHeight));
            if (!d.modes.contains(s)) d.modes << s;
        }
        out << d;
    }
    return out;
}

int detachVirtualMonitors(QString *error) {
    int staged = 0;
    for (const DisplayInfo &d : displays()) {
        if (!d.virtualMonitor || !d.attached) continue;
        if (!stage(d.device, QSize(0, 0), QPoint(0, 0), error)) return -1;
        ++staged;
    }
    if (staged && !applyStaged(error)) return -1;
    return staged;
}

int setMonitorScale(const QString &device, int percent, QString *error) {
    LUID adapter{};
    UINT32 source = 0;
    if (!findSource(device, &adapter, &source)) {
        *error = QStringLiteral("%1 is not an active display").arg(device);
        return 0;
    }
    DpiScaleGet get{};
    get.header.type = DISPLAYCONFIG_DEVICE_INFO_TYPE(kGetDpiScale);
    get.header.size = sizeof get;
    get.header.adapterId = adapter;
    get.header.id = source;
    if (DisplayConfigGetDeviceInfo(&get.header) != ERROR_SUCCESS) {
        *error = QStringLiteral("Windows would not say %1's scale").arg(device);
        return 0;
    }
    // The steps are relative to the recommended scale, which sits -minRel steps above 100%.
    const QList<int> &steps = windowsScaleSteps();
    const int recommended = -get.minRel;
    const int wanted = int(steps.indexOf(percent));
    if (wanted < 0) {
        *error = QStringLiteral("%1% is not a Windows display scale").arg(percent);
        return 0;
    }
    DpiScaleSet set{};
    set.header.type = DISPLAYCONFIG_DEVICE_INFO_TYPE(kSetDpiScale);
    set.header.size = sizeof set;
    set.header.adapterId = adapter;
    set.header.id = source;
    set.rel = qBound(get.minRel, wanted - recommended, get.maxRel);
    if (DisplayConfigSetDeviceInfo(&set.header) != ERROR_SUCCESS) {
        *error = QStringLiteral("Windows would not set %1's scale to %2%").arg(device).arg(percent);
        return 0;
    }
    // Windows allows a small screen only so much: what it took, not what was asked.
    return steps.value(qBound(0, recommended + set.rel, int(steps.size()) - 1));
}

WinMonitor::~WinMonitor() { detach(); }

bool WinMonitor::apply(const QString &device, QSize mode, QPoint at, QString *error) {
    return stage(device, mode, at, error) && applyStaged(error);
}

bool WinMonitor::attach(QSize pixels, int dpi, QString *error) {
    if (attached()) return change(pixels, dpi, error);
    const DisplayInfo *free = nullptr;
    const QList<DisplayInfo> all = displays();
    for (const DisplayInfo &d : all)
        if (d.virtualMonitor && !d.attached) {
            free = &d;
            break;
        }
    if (!free) {
        *error = QStringLiteral("no virtual monitor is free: is the Virtual Display Driver "
                                "installed, and is another phone using its monitors?");
        return false;
    }
    // A detached monitor lists no modes, so the one to attach at comes from the presets the
    // installer gave the driver.
    const QSize mode = pickMode(free->modes.isEmpty() ? presetModes() : free->modes, pixels);
    if (!mode.isValid()) {
        *error = QStringLiteral("the virtual monitor offers no modes");
        return false;
    }
    const QRect desk = deskBounds();
    if (!apply(free->device, mode, QPoint(desk.right() + 1, desk.top()), error)) return false;
    device_ = free->device;
    mode_ = mode;
    wantScale_ = windowsScalePercent(dpi);
    QString why;
    scale_ = setMonitorScale(device_, wantScale_, &why);
    if (!scale_) {
        qWarning("host agent: %s", qUtf8Printable(why));
        scale_ = 100;
    }
    return true;
}

bool WinMonitor::change(QSize pixels, int dpi, QString *error) {
    if (!attached()) return attach(pixels, dpi, error);
    for (const DisplayInfo &d : displays()) {
        if (d.device != device_) continue;
        const QSize mode = pickMode(d.modes, pixels);
        if (mode != mode_) {
            if (!apply(device_, mode, d.bounds.topLeft(), error)) return false;
            mode_ = mode;
        }
        const int want = windowsScalePercent(dpi);
        if (want != wantScale_) {
            if (const int got = setMonitorScale(device_, want, error)) {
                scale_ = got;
                wantScale_ = want;
            }
        }
        return true;
    }
    *error = QStringLiteral("%1 is gone").arg(device_);
    return false;
}

void WinMonitor::detach() {
    if (!attached()) return;
    QString error;
    if (!apply(device_, QSize(0, 0), QPoint(0, 0), &error))
        qWarning("host agent: %s", qUtf8Printable(error));
    device_.clear();
    mode_ = {};
}

QRect WinMonitor::bounds() const {
    for (const DisplayInfo &d : displays())
        if (d.device == device_) return d.bounds;
    return {};
}

}  // namespace remora::hostagent::win

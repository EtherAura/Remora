#pragma once
#include <QList>
#include <QRect>
#include <QSize>
#include <QString>

// A phone session's screen on Windows (bd remora-cwgw.2): one of the Virtual Display Driver's
// monitors, the counterpart of KWin's virtual output on Linux. Windows keeps the driver's monitors
// in its desktop like any other, so Remora keeps them detached while no phone uses them (a monitor
// nobody sees would otherwise swallow windows and the pointer), and a session attaches one at the
// preset mode closest to the phone's shape, to the right of the desk, at the phone's scale.

namespace remora::hostagent::win {

struct DisplayInfo {
    QString device;        // GDI name, "\\.\DISPLAY2"
    QString adapter;       // the adapter's description, "Virtual Display Driver"
    bool virtualMonitor = false;  // one of the driver's
    bool attached = false;
    QRect bounds;          // in desktop pixels, when attached
    QList<QSize> modes;    // what it can be switched to
};

// Every display device Windows knows, attached or not.
QList<DisplayInfo> displays();

// Detaches every one of the driver's monitors that is attached: at the agent's start and end, and
// after the driver's install, so none lingers in the desk. Returns how many it detached.
int detachVirtualMonitors(QString *error);

class WinMonitor {
public:
    ~WinMonitor();

    // Attaches a detached virtual monitor at the mode closest to `pixels`, beside the desk, at the
    // Windows scale for `dpi` (Modes.h). False with *error when the driver has no free monitor or
    // Windows refused the change.
    bool attach(QSize pixels, int dpi, QString *error);
    // Switches the attached monitor to another mode or scale (a reflow: rotation, the phone's
    // session size or scale).
    bool change(QSize pixels, int dpi, QString *error);
    void detach();

    bool attached() const { return !device_.isEmpty(); }
    QString device() const { return device_; }
    QSize mode() const { return mode_; }
    // The scale Windows applied, which for a small screen can be less than the phone's.
    int scalePercent() const { return scale_; }
    // Where the monitor is in the desktop, in pixels: what capture and input address.
    QRect bounds() const;

private:
    bool apply(const QString &device, QSize mode, QPoint at, QString *error);

    QString device_;
    QSize mode_;
    int scale_ = 100;      // what Windows applied
    int wantScale_ = 0;    // what the phone's dpi asked for
};

// Sets a monitor's Windows display scale, in percent of its recommended 100%, through the display
// configuration's DPI scale (what Settings > Display sets). The scale Windows applied, which it
// caps by the screen's size; 0 with *error when it would not.
int setMonitorScale(const QString &device, int percent, QString *error);

}  // namespace remora::hostagent::win

#pragma once
#include <QList>
#include <QRect>
#include <QSet>
#include <QString>

#include "Scancodes.h"
#include "core/HostInput.h"

// The Windows desk's windows and input for a phone session (bd remora-cwgw.3, .5): which
// top-level windows are an app's, moving them onto the session's monitor, and the phone's touches,
// pointer and keys replayed into the desk. The counterpart of the Linux agent's WindowPlacer and
// KWin fake input.

namespace remora::hostagent::win {

using Hwnd = quintptr;

// The top-level windows a person would call an app's: shown, not cloaked (a suspended Store app),
// not a tool window, and not the shell's own (taskbar, desktop).
QSet<Hwnd> appWindows();
quint32 windowProcess(Hwnd w);
// The process of the app whose window it is. A Store app's frame is drawn by ApplicationFrameHost,
// one process for every Store app's frame, so its app is the process of the content inside; 0
// while that is not there yet.
quint32 windowAppProcess(Hwnd w);
bool windowAlive(Hwnd w);
QString windowTitle(Hwnd w);
// Restores the window, moves it onto `monitor` (desktop pixels) and maximizes it there.
void placeOn(Hwnd w, QRect monitor);
// Restores the window and sizes it so what shows of it covers `monitor` exactly, its invisible
// resize borders outside: the whole screen, where a maximized window stops at the work area and
// leaves the room a hidden taskbar keeps.
void placeOver(Hwnd w, QRect monitor);
// Minimizes the window with its place to come back to on the desk's main monitor, so it is the
// desk's again: Windows puts a window back on a monitor it was on when that monitor returns.
void parkOnDesk(Hwnd w);
bool windowMinimized(Hwnd w);
bool windowMaximized(Hwnd w);
// The taskbar Explorer keeps on a monitor other than the main one; 0 when it keeps none there.
Hwnd monitorTaskbar(QRect monitor);
bool windowShown(Hwnd w);
void showWindow(Hwnd w, bool shown);
// The window with keyboard focus at the desk.
Hwnd foregroundWindow();
void activate(Hwnd w);

// The phone's input, as the shared translator (core/HostInput) turns it into operations:
// touches through Windows' touch injection, the pointer and wheel through SendInput, keys as
// scancodes, and typed text as Unicode. Coordinates are desktop pixels.
class WinInput {
public:
    ~WinInput();
    void inject(const QList<hostinput::InputOp> &ops);

private:
    struct Contact {
        quint32 id;
        QPointF at;
        int phase;  // 0 down, 1 move, 2 up
    };
    void flushTouches();

    bool touchReady_ = false;
    QList<Contact> pending_;
    QHash<quint32, QPointF> down_;  // contacts in contact, for the moves of those not reported
};

}  // namespace remora::hostagent::win

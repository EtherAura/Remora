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
bool windowAlive(Hwnd w);
QString windowTitle(Hwnd w);
// Restores the window, moves it onto `monitor` (desktop pixels) and maximizes it there.
void placeOn(Hwnd w, QRect monitor);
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

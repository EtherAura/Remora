#include "WinWindows.h"

#include <QHash>
#include <cmath>

#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>

#include <vector>

namespace remora::hostagent::win {

namespace {

HWND h(Hwnd w) { return reinterpret_cast<HWND>(w); }

QString className(HWND w) {
    wchar_t buf[128] = {};
    GetClassNameW(w, buf, 128);
    return QString::fromWCharArray(buf);
}

bool cloaked(HWND w) {
    DWORD c = 0;
    return SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &c, sizeof c)) && c != 0;
}

BOOL CALLBACK collect(HWND w, LPARAM out) {
    if (!IsWindowVisible(w) || cloaked(w)) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return TRUE;
    if (GetWindow(w, GW_OWNER) && !(ex & WS_EX_APPWINDOW)) return TRUE;
    static const QStringList shell{QStringLiteral("Progman"), QStringLiteral("WorkerW"),
                                   QStringLiteral("Shell_TrayWnd"),
                                   QStringLiteral("Shell_SecondaryTrayWnd")};
    if (shell.contains(className(w))) return TRUE;
    if (GetWindowTextLengthW(w) == 0) return TRUE;
    reinterpret_cast<QSet<Hwnd> *>(out)->insert(reinterpret_cast<Hwnd>(w));
    return TRUE;
}

// Desktop pixels to SendInput's absolute coordinates: 0..65535 across the whole virtual desktop.
LONG absolute(double v, int origin, int extent) {
    return LONG(std::lround((v - origin) * 65535.0 / qMax(1, extent - 1)));
}

void sendMouse(DWORD flags, LONG dx = 0, LONG dy = 0, DWORD data = 0) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    SendInput(1, &in, sizeof in);
}

void sendScancode(Scancode sc, bool pressed) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = sc.code;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (sc.extended ? KEYEVENTF_EXTENDEDKEY : 0) |
                    (pressed ? 0 : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof in);
}

// A character typed as itself, whatever the desk's keyboard layout: Unicode input, one or two
// UTF-16 units.
void sendText(char32_t c, bool pressed) {
    const QString s = QString::fromUcs4(&c, 1);
    for (const QChar unit : s) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wScan = unit.unicode();
        in.ki.dwFlags = KEYEVENTF_UNICODE | (pressed ? 0 : KEYEVENTF_KEYUP);
        SendInput(1, &in, sizeof in);
    }
}

}  // namespace

QSet<Hwnd> appWindows() {
    QSet<Hwnd> out;
    EnumWindows(collect, reinterpret_cast<LPARAM>(&out));
    return out;
}

quint32 windowProcess(Hwnd w) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h(w), &pid);
    return pid;
}

quint32 windowAppProcess(Hwnd w) {
    if (className(h(w)) != QLatin1String("ApplicationFrameWindow")) return windowProcess(w);
    const quint32 host = windowProcess(w);
    for (HWND c = nullptr; (c = FindWindowExW(h(w), c, L"Windows.UI.Core.CoreWindow", nullptr));) {
        DWORD pid = 0;
        GetWindowThreadProcessId(c, &pid);
        if (pid && pid != host) return pid;
    }
    return 0;
}

bool windowAlive(Hwnd w) { return IsWindow(h(w)) && IsWindowVisible(h(w)) && !cloaked(h(w)); }

QString windowTitle(Hwnd w) {
    wchar_t buf[256] = {};
    GetWindowTextW(h(w), buf, 256);
    return QString::fromWCharArray(buf);
}

void placeOn(Hwnd w, QRect monitor) {
    HWND hw = h(w);
    // Restored first: a maximized window keeps its old monitor's rectangle, and moving it would
    // only move that.
    ShowWindow(hw, SW_RESTORE);
    const int width = qMin(monitor.width(), qMax(200, monitor.width() * 9 / 10));
    const int height = qMin(monitor.height(), qMax(200, monitor.height() * 9 / 10));
    SetWindowPos(hw, HWND_TOP, monitor.x() + (monitor.width() - width) / 2,
                 monitor.y() + (monitor.height() - height) / 2, width, height,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ShowWindow(hw, SW_MAXIMIZE);
}

void placeOver(Hwnd w, QRect monitor) {
    HWND hw = h(w);
    if (IsZoomed(hw) || IsIconic(hw)) ShowWindow(hw, SW_RESTORE);
    // The invisible borders: the window's rectangle less the frame DWM draws.
    RECT r{}, f{};
    GetWindowRect(hw, &r);
    if (FAILED(DwmGetWindowAttribute(hw, DWMWA_EXTENDED_FRAME_BOUNDS, &f, sizeof f))) f = r;
    const int left = f.left - r.left, top = f.top - r.top;
    const int right = r.right - f.right, bottom = r.bottom - f.bottom;
    SetWindowPos(hw, HWND_TOP, monitor.x() - left, monitor.y() - top,
                 monitor.width() + left + right, monitor.height() + top + bottom,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

void parkOnDesk(Hwnd w) {
    HWND hw = h(w);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const RECT work = mi.rcWork;
    WINDOWPLACEMENT p{sizeof p};
    GetWindowPlacement(hw, &p);
    // Two thirds of the main monitor's work area, centred: where it shows when restored there.
    const LONG width = (work.right - work.left) * 2 / 3, height = (work.bottom - work.top) * 2 / 3;
    // A placement's rectangle is in workspace coordinates, the work area's origin at 0,0.
    const LONG x = (work.right - work.left - width) / 2, y = (work.bottom - work.top - height) / 2;
    p.rcNormalPosition = RECT{x, y, x + width, y + height};
    p.flags = 0;
    p.showCmd = SW_SHOWMINNOACTIVE;
    SetWindowPlacement(hw, &p);
}

bool windowMinimized(Hwnd w) { return IsIconic(h(w)); }

bool windowMaximized(Hwnd w) { return IsZoomed(h(w)); }

Hwnd monitorTaskbar(QRect monitor) {
    const RECT r{monitor.left(), monitor.top(), monitor.right() + 1, monitor.bottom() + 1};
    const HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
    for (HWND bar = nullptr; mon && (bar = FindWindowExW(nullptr, bar, L"Shell_SecondaryTrayWnd", nullptr));)
        if (MonitorFromWindow(bar, MONITOR_DEFAULTTONULL) == mon) return reinterpret_cast<Hwnd>(bar);
    return 0;
}

bool windowShown(Hwnd w) { return IsWindowVisible(h(w)); }

void showWindow(Hwnd w, bool shown) { ShowWindow(h(w), shown ? SW_SHOWNA : SW_HIDE); }

Hwnd foregroundWindow() { return reinterpret_cast<Hwnd>(GetForegroundWindow()); }

void activate(Hwnd w) { SetForegroundWindow(h(w)); }

WinInput::~WinInput() = default;

void WinInput::inject(const QList<hostinput::InputOp> &ops) {
    using Op = hostinput::InputOp;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    for (const Op &op : ops) {
        switch (op.kind) {
            case Op::PointerMotion:
                sendMouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                          absolute(op.at.x(), vx, vw), absolute(op.at.y(), vy, vh));
                break;
            case Op::PointerButton: {
                // BTN_LEFT, BTN_RIGHT, BTN_MIDDLE
                DWORD flags = 0;
                if (op.code == 0x110) flags = op.pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                if (op.code == 0x111) flags = op.pressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
                if (op.code == 0x112) flags = op.pressed ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
                if (flags) sendMouse(flags);
                break;
            }
            case Op::PointerAxis:
                // 15 axis units a notch, positive down or right; Windows: 120 a notch, positive
                // up (wheel) or right (horizontal wheel).
                if (op.horizontal)
                    sendMouse(MOUSEEVENTF_HWHEEL, 0, 0, DWORD(LONG(std::lround(op.value * 8))));
                else
                    sendMouse(MOUSEEVENTF_WHEEL, 0, 0, DWORD(LONG(std::lround(-op.value * 8))));
                break;
            case Op::TouchDown:
                pending_ << Contact{op.code, op.at, 0};
                break;
            case Op::TouchMotion:
                pending_ << Contact{op.code, op.at, 1};
                break;
            case Op::TouchUp:
                pending_ << Contact{op.code, down_.value(op.code), 2};
                break;
            case Op::TouchFrame:
                flushTouches();
                break;
            case Op::Key:
                if (const auto sc = scancodeFor(op.code)) sendScancode(*sc, op.pressed);
                break;
            case Op::Keysym: {
                // Function keysyms (BackSpace, Tab, Return, Escape, Delete) as their keys; the
                // rest as the character: Latin-1 is itself, other Unicode is 0x01000000 + it.
                static const QHash<quint32, quint32> functionKeys{
                    {0xff08, 14}, {0xff09, 15}, {0xff0d, 28}, {0xff1b, 1}, {0xffff, 111}};
                if (const auto it = functionKeys.constFind(op.code); it != functionKeys.constEnd()) {
                    if (const auto sc = scancodeFor(*it)) sendScancode(*sc, op.pressed);
                } else {
                    const char32_t c = op.code >= 0x01000000 ? char32_t(op.code - 0x01000000)
                                                              : char32_t(op.code);
                    sendText(c, op.pressed);
                }
                break;
            }
        }
    }
    if (!pending_.isEmpty()) flushTouches();
}

void WinInput::flushTouches() {
    if (pending_.isEmpty()) return;
    if (!touchReady_) touchReady_ = InitializeTouchInjection(10, TOUCH_FEEDBACK_NONE);
    // Every contact still down is reported in each injection, moved or not: Windows takes a
    // contact missing from a frame for lifted.
    QHash<quint32, int> phase;
    QHash<quint32, QPointF> at = down_;
    for (const Contact &c : std::as_const(pending_)) {
        phase[c.id] = c.phase == 1 && phase.value(c.id, -1) == 0 ? 0 : c.phase;
        at[c.id] = c.at;
    }
    pending_.clear();
    std::vector<POINTER_TOUCH_INFO> contacts;
    for (auto it = at.cbegin(); it != at.cend(); ++it) {
        const int ph = phase.value(it.key(), 1);
        POINTER_TOUCH_INFO t{};
        t.pointerInfo.pointerType = PT_TOUCH;
        t.pointerInfo.pointerId = it.key();
        t.pointerInfo.ptPixelLocation = {LONG(std::lround(it->x())), LONG(std::lround(it->y()))};
        t.pointerInfo.pointerFlags =
            ph == 0   ? POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT
            : ph == 1 ? POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT
                      : POINTER_FLAG_UP;
        t.touchFlags = TOUCH_FLAG_NONE;
        t.touchMask = TOUCH_MASK_CONTACTAREA;
        const LONG x = t.pointerInfo.ptPixelLocation.x, y = t.pointerInfo.ptPixelLocation.y;
        t.rcContact = {x - 2, y - 2, x + 2, y + 2};
        contacts.push_back(t);
        if (ph == 2) down_.remove(it.key());
        else down_[it.key()] = *it;
    }
    if (!contacts.empty() && touchReady_)
        InjectTouchInput(UINT32(contacts.size()), contacts.data());
}

}  // namespace remora::hostagent::win

#pragma once
#include <QtGlobal>
#include <optional>

// The PC scancode Windows takes for a Linux evdev key code (what core/HostInput hands on), and
// whether it is an extended (E0) one. The base keys' evdev codes are their set-1 scancodes; the
// navigation block, right-hand modifiers and Windows keys are extended. Pure, so the suites check
// it on every platform.

namespace remora::hostagent::win {

struct Scancode {
    quint16 code;
    bool extended;
    bool operator==(const Scancode &) const = default;
};

inline std::optional<Scancode> scancodeFor(quint32 evdevKey) {
    switch (evdevKey) {
        case 96: return Scancode{0x1c, true};   // KEY_KPENTER
        case 97: return Scancode{0x1d, true};   // KEY_RIGHTCTRL
        case 98: return Scancode{0x35, true};   // KEY_KPSLASH
        case 100: return Scancode{0x38, true};  // KEY_RIGHTALT
        case 102: return Scancode{0x47, true};  // KEY_HOME
        case 103: return Scancode{0x48, true};  // KEY_UP
        case 104: return Scancode{0x49, true};  // KEY_PAGEUP
        case 105: return Scancode{0x4b, true};  // KEY_LEFT
        case 106: return Scancode{0x4d, true};  // KEY_RIGHT
        case 107: return Scancode{0x4f, true};  // KEY_END
        case 108: return Scancode{0x50, true};  // KEY_DOWN
        case 109: return Scancode{0x51, true};  // KEY_PAGEDOWN
        case 110: return Scancode{0x52, true};  // KEY_INSERT
        case 111: return Scancode{0x53, true};  // KEY_DELETE
        case 125: return Scancode{0x5b, true};  // KEY_LEFTMETA
        case 126: return Scancode{0x5c, true};  // KEY_RIGHTMETA
        case 127: return Scancode{0x5d, true};  // KEY_COMPOSE (the menu key)
        default: break;
    }
    // KEY_ESC (1) through KEY_KPDOT (83), the ISO key (86) and F11/F12 (87, 88): the scancode
    // is the code.
    if ((evdevKey >= 1 && evdevKey <= 83) || (evdevKey >= 86 && evdevKey <= 88))
        return Scancode{quint16(evdevKey), false};
    return std::nullopt;
}

}  // namespace remora::hostagent::win

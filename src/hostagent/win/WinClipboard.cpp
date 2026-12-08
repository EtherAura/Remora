#include "WinClipboard.h"

#define NOMINMAX
#include <windows.h>

namespace remora::hostagent::win {

namespace {
constexpr wchar_t kClass[] = L"RemoraHostAgentClipboard";

QString readText(HWND owner) {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(owner)) return {};
    QString text;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto *p = static_cast<const wchar_t *>(GlobalLock(h))) {
            text = QString::fromWCharArray(p);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return text;
}
}  // namespace

WinClipboard::WinClipboard(QObject *parent) : QObject(parent) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = reinterpret_cast<WNDPROC>(&WinClipboard::windowProc);
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, kClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!w) return;
    SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    AddClipboardFormatListener(w);
    hwnd_ = w;
}

WinClipboard::~WinClipboard() {
    if (!hwnd_) return;
    RemoveClipboardFormatListener(static_cast<HWND>(hwnd_));
    DestroyWindow(static_cast<HWND>(hwnd_));
}

void WinClipboard::set(const QString &text) {
    if (!hwnd_ || !OpenClipboard(static_cast<HWND>(hwnd_))) return;
    EmptyClipboard();
    const std::wstring w = text.toStdWString();
    const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void *p = GlobalLock(mem)) {
            memcpy(p, w.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
    ours_ = text;
}

void WinClipboard::onUpdate() {
    const QString text = readText(static_cast<HWND>(hwnd_));
    if (text.isEmpty() || text == ours_) return;
    ours_.clear();
    emit changed(text);
}

qintptr __stdcall WinClipboard::windowProc(void *hwnd, unsigned msg, quintptr wp, qintptr lp) {
    if (msg == WM_CLIPBOARDUPDATE) {
        auto *self = reinterpret_cast<WinClipboard *>(GetWindowLongPtrW(static_cast<HWND>(hwnd), GWLP_USERDATA));
        if (self) self->onUpdate();
        return 0;
    }
    return DefWindowProcW(static_cast<HWND>(hwnd), msg, WPARAM(wp), LPARAM(lp));
}

}  // namespace remora::hostagent::win

#include "WinApps.h"

#include <QBuffer>
#include <QImage>

#include <algorithm>
#include <string>

#define NOMINMAX
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <shobjidl.h>

#include "AppIds.h"

namespace remora::hostagent::win {

namespace {

// Releases a COM interface when it goes out of scope.
template <typename T>
struct Com {
    T *p = nullptr;
    ~Com() {
        if (p) p->Release();
    }
    T **out() { return &p; }
    T *operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

QString takeString(PWSTR s) {
    const QString out = s ? QString::fromWCharArray(s) : QString();
    CoTaskMemFree(s);
    return out;
}

QString hresultText(HRESULT hr) {
    return QStringLiteral("0x%1").arg(quint32(hr), 8, 16, QLatin1Char('0'));
}

// What the Start menu files under "All apps" without being an app to open on a phone.
bool isApp(const QString &name, const QString &parsing) {
    static const QStringList notApps{QStringLiteral(".url"),  QStringLiteral(".chm"),
                                     QStringLiteral(".txt"),  QStringLiteral(".pdf"),
                                     QStringLiteral(".htm"),  QStringLiteral(".html"),
                                     QStringLiteral(".rtf"),  QStringLiteral(".ini")};
    if (parsing.startsWith(QLatin1String("http"), Qt::CaseInsensitive)) return false;
    for (const QString &ext : notApps)
        if (parsing.endsWith(ext, Qt::CaseInsensitive)) return false;
    return !name.startsWith(QLatin1String("Uninstall"), Qt::CaseInsensitive);
}

std::wstring appsFolderPath(const QString &id) {
    return (QStringLiteral("shell:AppsFolder\\") + parsingNameFromAppId(id)).toStdWString();
}

}  // namespace

QList<desktop::DesktopEntry> installedApps() {
    QList<desktop::DesktopEntry> apps;
    Com<IShellItem> folder;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr,
                                    IID_PPV_ARGS(folder.out()))))
        return apps;
    Com<IEnumShellItems> items;
    if (FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(items.out()))))
        return apps;
    for (;;) {
        Com<IShellItem> item;
        if (items->Next(1, item.out(), nullptr) != S_OK) break;
        PWSTR name = nullptr, parsing = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) ||
            FAILED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &parsing))) {
            CoTaskMemFree(name);
            CoTaskMemFree(parsing);
            continue;
        }
        desktop::DesktopEntry e;
        e.name = takeString(name);
        const QString parsingName = takeString(parsing);
        if (e.name.isEmpty() || parsingName.isEmpty() || !isApp(e.name, parsingName)) continue;
        e.id = appIdFromParsingName(parsingName);
        apps << e;
    }
    std::sort(apps.begin(), apps.end(), [](const auto &a, const auto &b) {
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    return apps;
}

std::optional<desktop::DesktopEntry> findApp(const QString &id) {
    for (const desktop::DesktopEntry &e : installedApps())
        if (e.id == id) return e;
    return std::nullopt;
}

QByteArray appIconPng(const QString &id, int size, QString *error) {
    if (!findApp(id)) {
        *error = QStringLiteral("no app %1 on this computer").arg(id);
        return {};
    }
    Com<IShellItemImageFactory> factory;
    HRESULT hr = SHCreateItemFromParsingName(appsFolderPath(id).c_str(), nullptr,
                                             IID_PPV_ARGS(factory.out()));
    HBITMAP bitmap = nullptr;
    if (SUCCEEDED(hr))
        hr = factory->GetImage({size, size}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &bitmap);
    if (FAILED(hr) || !bitmap) {
        *error = QStringLiteral("%1 has no icon to draw (%2)").arg(id, hresultText(hr));
        return {};
    }
    // The image factory hands back a 32-bit premultiplied BGRA DIB section; read it as one.
    BITMAP info{};
    GetObject(bitmap, sizeof info, &info);
    QImage img(info.bmWidth, info.bmHeight, QImage::Format_ARGB32_Premultiplied);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = info.bmWidth;
    bi.bmiHeader.biHeight = -info.bmHeight;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(nullptr);
    const int rows = GetDIBits(dc, bitmap, 0, UINT(info.bmHeight), img.bits(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    DeleteObject(bitmap);
    if (rows != info.bmHeight) {
        *error = QStringLiteral("could not read %1's icon").arg(id);
        return {};
    }
    if (img.width() != size || img.height() != size)
        img = img.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return png;
}

std::optional<quint32> launchApp(const QString &id, QString *error) {
    const QString parsing = parsingNameFromAppId(id);
    // A Store app's parsing name is its application user model id ("Family!App"): activating it
    // by that id is what tells us its process.
    if (parsing.contains(QLatin1Char('!')) && !parsing.contains(QLatin1Char('\\'))) {
        Com<IApplicationActivationManager> activation;
        HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr,
                                      CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(activation.out()));
        DWORD pid = 0;
        if (SUCCEEDED(hr))
            hr = activation->ActivateApplication(reinterpret_cast<LPCWSTR>(parsing.utf16()),
                                                 nullptr, AO_NONE, &pid);
        if (SUCCEEDED(hr)) return quint32(pid);
        *error = QStringLiteral("Windows would not start %1 (%2)").arg(id, hresultText(hr));
        return std::nullopt;
    }
    const std::wstring path = appsFolderPath(id);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        *error = QStringLiteral("Windows would not start %1 (error %2)").arg(id).arg(GetLastError());
        return std::nullopt;
    }
    quint32 pid = 0;
    if (sei.hProcess) {
        pid = GetProcessId(sei.hProcess);
        CloseHandle(sei.hProcess);
    }
    return pid;
}

}  // namespace remora::hostagent::win

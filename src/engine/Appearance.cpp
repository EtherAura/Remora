#include "engine/Appearance.h"

#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QUrl>

#ifdef Q_OS_WIN
#include <QWinEventNotifier>
#include <windows.h>
#include <dwmapi.h>
#include <shobjidl.h>
#else
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>
#endif

#include "engine/Engine.h"

namespace remora {
namespace {

const QString kProvider = QStringLiteral("content://org.remora.appearance");

QString rgb(const QColor &color) {
    return color.isValid() ? color.name().mid(1) : QString();
}

#ifdef Q_OS_WIN
class WindowsWallpaperEvents : public QObject {
public:
    explicit WindowsWallpaperEvents(AppearanceEvents *events)
        : QObject(events) {
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0, KEY_NOTIFY, &key_)
            != ERROR_SUCCESS) return;
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_ || !arm()) return;
        notifier_.setHandle(event_);
        notifier_.setEnabled(true);
        connect(&notifier_, &QWinEventNotifier::activated, events, [this, events] {
            if (!arm()) notifier_.setEnabled(false);
            emit events->wallpaperChanged();
        });
    }

    ~WindowsWallpaperEvents() override {
        notifier_.setEnabled(false);
        if (key_) RegCloseKey(key_);
        if (event_) CloseHandle(event_);
    }

private:
    bool arm() const {
        return RegNotifyChangeKeyValue(key_, FALSE, REG_NOTIFY_CHANGE_LAST_SET, event_, TRUE)
               == ERROR_SUCCESS;
    }

    HKEY key_ = nullptr;
    HANDLE event_ = nullptr;
    QWinEventNotifier notifier_;
};

QString windowsWallpaper(QString &background) {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IDesktopWallpaper *desktop = nullptr;
    QString image;
    if ((SUCCEEDED(initialized) || initialized == RPC_E_CHANGED_MODE)
        && SUCCEEDED(CoCreateInstance(__uuidof(DesktopWallpaper), nullptr, CLSCTX_ALL,
                                      __uuidof(IDesktopWallpaper),
                                      reinterpret_cast<void **>(&desktop)))) {
        UINT monitors = 0;
        desktop->GetMonitorDevicePathCount(&monitors);
        for (UINT index = 0; index < monitors; ++index) {
            LPWSTR monitor = nullptr;
            if (FAILED(desktop->GetMonitorDevicePathAt(index, &monitor))) continue;
            RECT bounds{};
            const bool primary = desktop->GetMonitorRECT(monitor, &bounds) == S_OK
                                 && bounds.left == 0 && bounds.top == 0;
            if (primary) {
                LPWSTR path = nullptr;
                if (SUCCEEDED(desktop->GetWallpaper(monitor, &path)) && path)
                    image = QString::fromWCharArray(path);
                CoTaskMemFree(path);
            }
            CoTaskMemFree(monitor);
            if (primary) break;
        }
        COLORREF color = 0;
        if (image.isEmpty() && SUCCEEDED(desktop->GetBackgroundColor(&color)))
            background = rgb(QColor(GetRValue(color), GetGValue(color), GetBValue(color)));
        desktop->Release();
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return image;
}
#else
QDBusMessage plasmaCall(const QString &method, const QVariantList &arguments = {}) {
    QDBusMessage message = QDBusMessage::createMethodCall("org.kde.plasmashell", "/PlasmaShell",
                                                          "org.kde.PlasmaShell", method);
    message.setArguments(arguments);
    return QDBusConnection::sessionBus().call(message, QDBus::Block, 1000);
}

QString plasmaImage(const QString &location) {
    const QUrl url(location);
    const QString path = url.isLocalFile() ? url.toLocalFile()
                        : url.scheme().isEmpty() ? location : QString();
    QFileInfo file(path);
    if (!file.isAbsolute()) return {};
    if (file.isFile()) return file.absoluteFilePath();
    // Plasma wallpaper packages keep the same artwork at several resolutions.
    const QDir images(QDir(path).filePath(QStringLiteral("contents/images")));
    const QStringList entries = images.entryList(QDir::Files | QDir::Readable, QDir::Size);
    for (const QString &entry : entries) {
        const QString candidate = images.filePath(entry);
        if (QImageReader(candidate).canRead()) return candidate;
    }
    return {};
}

QString potdImage(const QString &provider) {
    static const QRegularExpression identifier(QStringLiteral("^[a-zA-Z0-9_-]+$"));
    if (!identifier.match(provider).hasMatch()) return {};
    const QDir cache(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation)
                     + QStringLiteral("/plasma_engine_potd"));
    const QString privateCache = cache.filePath(provider);
    if (QFileInfo(privateCache).isFile()) return privateCache;
    // Providers such as Bing cache resolution variants under provider:width:height.
    for (const QFileInfo &entry : cache.entryInfoList({provider + QStringLiteral(":*")},
                                                      QDir::Files | QDir::Readable, QDir::Time)) {
        if (QImageReader(entry.absoluteFilePath()).canRead()) return entry.absoluteFilePath();
    }
    // Watch this directory while Plasma fetches the first image for a newly selected provider.
    return privateCache;
}

QString kdeConfigColor(const QSettings &settings, const char *key) {
    const QStringList components = settings.value(QLatin1String(key)).toStringList();
    if (components.size() < 3) return {};
    bool redOk = false, greenOk = false, blueOk = false;
    const int red = components[0].toInt(&redOk);
    const int green = components[1].toInt(&greenOk);
    const int blue = components[2].toInt(&blueOk);
    return redOk && greenOk && blueOk ? rgb(QColor(red, green, blue)) : QString();
}
#endif

QString field(const ProcResult &reply, const QString &key) {
    if (reply.rc != 0 || !reply.out.startsWith(QLatin1String("Result: Bundle["))) return {};
    const QRegularExpression pattern(QStringLiteral("(?:[{,] ?)") + key + QStringLiteral("=([^,}]*)"));
    return pattern.match(reply.out).captured(1);
}

ProcResult sendWallpaper(const QString &target, const QStringList &command, const QByteArray &data) {
    QTemporaryFile input;
    if (!input.open() || input.write(data) != data.size() || !input.flush()) return {-1, {}, {}};
    const QString path = input.fileName();
    input.close();
    QProcess adb;
    adb.setStandardInputFile(path);
    adb.start(QStringLiteral("adb"), QStringList{"-s", target, "shell", "-T"} + command);
    if (!adb.waitForFinished(15000) || adb.exitStatus() != QProcess::NormalExit) return {-1, {}, {}};
    return {adb.exitCode(), QString::fromUtf8(adb.readAllStandardOutput()),
            QString::fromUtf8(adb.readAllStandardError())};
}

bool appearanceMatches(const ProcResult &reply, const QString &digest, const QString &accent) {
    return field(reply, QStringLiteral("status")) == QLatin1String("ready")
           && (digest.isEmpty() || digest == field(reply, QStringLiteral("wallpaper")))
           && (accent.isEmpty()
               || accent.compare(field(reply, QStringLiteral("accent")), Qt::CaseInsensitive) == 0);
}

QString appearanceResult(const ProcResult &reply, const QString &digest, const QString &accent) {
    const QString status = field(reply, QStringLiteral("status"));
    if (status == QLatin1String("disabled"))
        return QStringLiteral("Turn on Follow desktop wallpaper and accent in Remora Appearance.");
    if (!appearanceMatches(reply, digest, accent)) {
        return QStringLiteral("Android could not apply the wallpaper or accent.");
    }
    return {};
}

const char kAppearanceShell[] = "org.remora.appearance.AppearanceShell";

ProcResult applyTogether(Spawner &sp, const QString &target, const AppearanceWallpaper &wallpaper,
                         const QString &accent) {
    // Package Manager supplies the installed APK path, which changes on replacement.
    const QString command = QStringLiteral(
        "apk=$(cmd package path org.remora.appearance | head -n 1); "
        "apk=${apk#package:}; "
        "[ -r \"$apk\" ] && [ -r /system/framework/content.jar ] || exit 127; "
        "CLASSPATH=\"/system/framework/content.jar:$apk\" exec app_process /system/bin %1 %2 %3")
        .arg(QLatin1String(kAppearanceShell), wallpaper.digest.isEmpty() ? QStringLiteral("-") : wallpaper.digest,
             accent.isEmpty() ? QStringLiteral("-") : accent);
    if (wallpaper.digest.isEmpty()) return sp.runTimed({"adb", "-s", target, "shell", "-n", command}, 15000);
    return sendWallpaper(target, {command}, wallpaper.jpeg);
}

}  // namespace

AppearanceEvents::AppearanceEvents(QObject *parent) : QObject(parent) {
#ifdef Q_OS_WIN
    new WindowsWallpaperEvents(this);
#else
    auto bus = QDBusConnection::sessionBus();
    bus.connect(QStringLiteral("org.kde.ActivityManager"), QStringLiteral("/ActivityManager/Activities"),
                QStringLiteral("org.kde.ActivityManager.Activities"), QStringLiteral("CurrentActivityChanged"),
                this, SLOT(activityChanged(QString)));
    bus.connect(QStringLiteral("org.kde.plasmashell"), QStringLiteral("/PlasmaShell"),
                QStringLiteral("org.kde.PlasmaShell"), QStringLiteral("wallpaperChanged"),
                this, SLOT(plasmaWallpaperChanged(uint)));
    bus.connect(QStringLiteral("org.kde.plasmashell"), QStringLiteral("/PlasmaShell"),
                QStringLiteral("org.kde.PlasmaShell"), QStringLiteral("colorChanged"),
                this, SLOT(plasmaColorChanged(QString)));
#endif
}

void AppearanceEvents::activityChanged(const QString &) {
    emit wallpaperChanged();
}

void AppearanceEvents::plasmaWallpaperChanged(uint screen) {
    if (screen == 0) emit wallpaperChanged();
}

void AppearanceEvents::plasmaColorChanged(const QString &) {
    emit wallpaperAccentChanged();
}

QString bundledAppearanceApk() {
    const QFileInfo apk(QDir(QCoreApplication::applicationDirPath())
                            .filePath(QStringLiteral(REMORA_APPEARANCE_RELATIVE_APK)));
    return apk.isFile() && apk.isReadable() ? apk.absoluteFilePath() : QString();
}

HostAppearance readHostAppearance() {
    HostAppearance result;
#ifdef Q_OS_WIN
    result.wallpaperPath = windowsWallpaper(result.wallpaperColor);
    if (result.wallpaperPath.isEmpty() && result.wallpaperColor.isEmpty()) {
        wchar_t path[MAX_PATH]{};
        if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0))
            result.wallpaperPath = QString::fromWCharArray(path);
    }
    DWORD color = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&color, &opaque)))
        result.accent = rgb(QColor::fromRgb(color));
#else
    // Plasma screen 0 is its primary output. The method reads the active Activity's containment.
    const QDBusReply<QVariantMap> wallpaper(plasmaCall(QStringLiteral("wallpaper"), {uint(0)}));
    if (!wallpaper.isValid()) return result;
    const QVariantMap settings = wallpaper.value();
    const QString plugin = settings.value(QStringLiteral("wallpaperPlugin")).toString();
    if (plugin == QLatin1String("org.kde.potd")) {
        result.wallpaperPath = potdImage(settings.value(QStringLiteral("Provider")).toString());
    } else if (plugin == QLatin1String("org.kde.image")
               || plugin == QLatin1String("org.kde.slideshow")) {
        result.wallpaperPath = plasmaImage(settings.value(QStringLiteral("Image")).toString());
    } else if (plugin == QLatin1String("org.kde.color")) {
        const QVariant color = settings.value(QStringLiteral("Color"));
        if (color.canConvert<QDBusArgument>()) {
            const auto wire = color.value<QDBusArgument>();
            if (wire.currentSignature() == QLatin1String("(u)")) {
                uint argb = 0;
                wire.beginStructure();
                wire >> argb;
                wire.endStructure();
                result.wallpaperColor = rgb(QColor::fromRgb(argb));
            }
        }
    }

    const QDir config(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation));
    QSettings globals(config.filePath(QStringLiteral("kdeglobals")), QSettings::IniFormat);
    // QSettings maps the literal INI [General] group to the root of its key namespace.
    result.accentFromWallpaper = globals.value(QStringLiteral("accentColorFromWallpaper")).toBool();
    if (result.accentFromWallpaper) {
        const QDBusReply<uint> color(plasmaCall(QStringLiteral("color")));
        if (color.isValid() && qAlpha(color.value()) > 0)
            result.accent = rgb(QColor::fromRgb(color.value()));
    } else {
        result.accent = kdeConfigColor(globals, "AccentColor");
        if (result.accent.isEmpty())
            result.accent = kdeConfigColor(globals, "Colors:Selection/BackgroundNormal");
    }
#endif
    return result;
}

AppearanceWallpaper encodeAppearanceWallpaper(const HostAppearance &appearance) {
    QImage image;
    if (!appearance.wallpaperPath.isEmpty()) {
        QImageReader reader(appearance.wallpaperPath);
        reader.setAutoTransform(true);
        const int limit = 3840;
        QSize size = reader.size();
        if (size.width() > limit || size.height() > limit)
            reader.setScaledSize(size.scaled(limit, limit, Qt::KeepAspectRatio));
        image = reader.read();
    } else if (!appearance.wallpaperColor.isEmpty()) {
        image = QImage(64, 64, QImage::Format_RGB32);
        image.fill(QColor(QStringLiteral("#") + appearance.wallpaperColor));
    }
    if (image.isNull()) return {};
    QByteArray encoded;
    QBuffer buffer(&encoded);
    buffer.open(QIODevice::WriteOnly);
    if (!image.save(&buffer, "JPEG", 91)) return {};
    return {encoded, QString::fromLatin1(QCryptographicHash::hash(encoded, QCryptographicHash::Sha256)
                                            .toHex())};
}

QString syncAppearance(Spawner &sp, const QString &target, const AppearanceWallpaper &wallpaper,
                       QString &accent, AppearanceTransfer &transfer,
                       const std::function<QString()> &refreshWallpaperAccent) {
    const QStringList call{"adb", "-s", target, "shell", "-n", "content", "call", "--uri", kProvider,
                           "--method"};
    const auto readStatus = [&] { return sp.runTimed(call + QStringList{"status"}, 3500); };
    ProcResult state;
    if (transfer != AppearanceTransfer::SingleProcess) state = readStatus();
    if (transfer == AppearanceTransfer::Detect) {
        if (field(state, QStringLiteral("transfer")) == QLatin1String("single_process"))
            transfer = AppearanceTransfer::SingleProcess;
        else if (field(state, QStringLiteral("status")) == QLatin1String("ready"))
            transfer = AppearanceTransfer::SeparateCalls;
    }
    if (transfer == AppearanceTransfer::SingleProcess) {
        if (appearanceMatches(state, wallpaper.digest, accent)) return {};
        if (field(state, QStringLiteral("status")) == QLatin1String("disabled"))
            return appearanceResult(state, wallpaper.digest, accent);
        const ProcResult result = applyTogether(sp, target, wallpaper, accent);
        if (result.rc != 127) {
            const QString error = appearanceResult(result, wallpaper.digest, accent);
            if (!error.isEmpty()) transfer = AppearanceTransfer::Detect;
            return error;
        }
        // This Android build lacks the shell runtime needed by the installed companion.
        transfer = AppearanceTransfer::SeparateCalls;
        if (state.out.isEmpty()) state = readStatus();
    }

    const QString status = field(state, QStringLiteral("status"));
    if (status.isEmpty() || state.stderrTail.contains(QLatin1String("Exception")))
        return QStringLiteral("Remora Appearance is unavailable on the device.");
    if (status == QLatin1String("disabled"))
        return QStringLiteral("Turn on Follow desktop wallpaper and accent in Remora Appearance.");
    if (status != QLatin1String("ready"))
        return QStringLiteral("Android could not read its current appearance.");

    const bool newWallpaper = !wallpaper.digest.isEmpty()
                              && wallpaper.digest != field(state, QStringLiteral("wallpaper"));
    if (newWallpaper) {
        const ProcResult upload = sendWallpaper(target, {"content", "write", "--uri",
            kProvider + QStringLiteral("/wallpaper")}, wallpaper.jpeg);
        if (upload.rc != 0 || !upload.stderrTail.isEmpty())
            return QStringLiteral("Could not send the wallpaper to Android.");
        // Plasma often finishes deriving the new accent while the wallpaper is in transit.
        // Sample it before applying so the guest can update both in a single call.
        const QString latest = refreshWallpaperAccent();
        if (!latest.isEmpty()) accent = latest;
    }

    const bool newAccent = !accent.isEmpty()
                           && accent.compare(field(state, QStringLiteral("accent")), Qt::CaseInsensitive) != 0;
    if (!newWallpaper && !newAccent) return {};
    QStringList apply = call + QStringList{"apply"};
    if (newWallpaper) apply << "--extra" << QStringLiteral("wallpaper:s:") + wallpaper.digest;
    if (newAccent) apply << "--extra" << QStringLiteral("accent:s:") + accent;
    return appearanceResult(sp.runTimed(apply, 15000), newWallpaper ? wallpaper.digest : QString(),
                            newAccent ? accent : QString());
}

QString appearanceLockPath(const QString &profile) {
    const QString key = QString::fromLatin1(
        QCryptographicHash::hash(profile.toUtf8(), QCryptographicHash::Sha256).toHex());
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    QDir().mkpath(dir);
    return QDir(dir).filePath(QStringLiteral("appearance-") + key + QStringLiteral(".lock"));
}

QString appearanceWakePath(const QString &profile) {
    return appearanceLockPath(profile) + QStringLiteral(".wake");
}

void startAppearanceWatcher(Spawner &sp, const QString &profile) {
    if (profile.isEmpty()) return;
    {
        QLockFile probe(appearanceLockPath(profile));
        probe.setStaleLockTime(0);
        if (!probe.tryLock()) {
            // Connect can retry an update that arrived while the device was asleep.
            QFile wake(appearanceWakePath(profile));
            if (wake.open(QIODevice::WriteOnly)) wake.write("1");
            return;
        }
    }
    sp.spawnDetached({QCoreApplication::applicationFilePath(), QStringLiteral("appearance"),
                      QStringLiteral("watch"), profile, QStringLiteral("--managed")});
}

}  // namespace remora

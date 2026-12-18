#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>

#include <functional>

namespace remora {

class Spawner;

inline constexpr auto kAppearancePackage = "org.remora.appearance";
QString bundledAppearanceApk();

class AppearanceEvents : public QObject {
    Q_OBJECT

public:
    explicit AppearanceEvents(QObject *parent = nullptr);

signals:
    void wallpaperChanged();
    void wallpaperAccentChanged();

private slots:
    void activityChanged(const QString &);
    void plasmaWallpaperChanged(uint screen);
    void plasmaColorChanged(const QString &);
};

struct HostAppearance {
    QString wallpaperPath;
    QString wallpaperColor;
    QString accent;
    bool accentFromWallpaper = false;
};

struct AppearanceWallpaper {
    QByteArray jpeg;
    QString digest;
};

enum class AppearanceTransfer { Detect, SingleProcess, SeparateCalls };

HostAppearance readHostAppearance();
AppearanceWallpaper encodeAppearanceWallpaper(const HostAppearance &appearance);
QString syncAppearance(Spawner &sp, const QString &target, const AppearanceWallpaper &wallpaper,
                       QString &accent, AppearanceTransfer &transfer,
                       const std::function<QString()> &refreshWallpaperAccent);
void startAppearanceWatcher(Spawner &sp, const QString &profile);
QString appearanceLockPath(const QString &profile);
QString appearanceWakePath(const QString &profile);

}  // namespace remora

#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <optional>

#include "core/DesktopEntries.h"

// This Windows PC's launchable apps, as the Start menu's "All apps" shows them: the shell's Apps
// folder (FOLDERID_AppsFolder), which holds desktop programs and Store apps alike. The Windows
// counterpart of the Linux agent's AppCatalog. An app's id is its item's parsing name (AppIds.h).
// The calling thread must have COM initialised as a single-threaded apartment.

namespace remora::hostagent::win {

// Read fresh on every call: apps come and go, and a listing is cheap. Documentation, web links
// and uninstallers the Start menu also files under "All apps" are left out.
QList<desktop::DesktopEntry> installedApps();
std::optional<desktop::DesktopEntry> findApp(const QString &id);

// The app's icon as a size×size PNG, as the Start menu draws it. Empty with *error otherwise.
QByteArray appIconPng(const QString &id, int size, QString *error);

// Starts the app. The process id when Windows reports one (a desktop program by its path, or a
// Store app by its application user model id), 0 when it does not, nullopt with *error on failure.
std::optional<quint32> launchApp(const QString &id, QString *error);

}  // namespace remora::hostagent::win

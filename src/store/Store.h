#pragma once
#include <QString>
#include <QStringList>

#include <functional>

#include "core/Config.h"

namespace remora {

// remorarc — an INI store (~/.config/remorarc), one [Instance-<name>] group per instance plus a
// [Defaults] group. Layered read: dataclass defaults < [Defaults] < [Instance-<name>].
QString defaultRemorarcPath();
QStringList listInstances(const QString &path);
// The phone link can also reach the Windows starter before its first save. Only offer it
// when its own container is running. Saved profiles still go through the usual adb check.
QStringList linkInstances(const QString &path,
                          const std::function<bool(const QString &container)> &guestRunning);
QString activeInstance(const QString &path, const QString &fallback = QStringLiteral("default"));
void setActiveInstance(const QString &path, const QString &name);
RemoraConfig loadInstance(const QString &path, const QString &name);
RemoraConfig newProfileConfig(int androidVersion);
void saveInstance(const QString &path, const QString &name, const RemoraConfig &cfg);
// Remove the profile's section and return false if the removal could not be saved.
bool deleteInstance(const QString &path, const QString &name);

struct ProfileRenameResult {
    bool ok = false;
    QString error;
};
// Run menu cleanup only after checking both names, while the old profile still resolves.
ProfileRenameResult renameProfile(const QString &path, const QString &oldName,
                                  const QString &newName,
                                  const std::function<void(const QString &)> &beforeRename);

// Watch one name across polls. A failed read or a vanished profile leaves the timer unset.
// Only the implicit "default" can inherit without a section, until we see it saved.
class AutoSleepProfile {
public:
    AutoSleepProfile(const QString &path, const QString &name, bool explicitlyNamed);
    RemoraConfig reload();

private:
    QString path_, name_;
    bool requireSaved_;
};

// A user-configured image source — there are no built-ins any more (bd remora-2ylt): the
// upstream catalogs are retired, and self-built images need no source entry because the library
// always lists the build host's archives and docker images unconditionally.
struct ImageSource {
    QString name;
    bool enabled = true;
    QStringList tags;  // pinned tags (optional when a location is set)
    // Where this source's images LIVE (custom sources; empty = the source is just a tag list).
    // Three shapes, told apart by inspection: "http(s)://…" is a published-image mirror serving
    // <url>/index.txt — one image per line, '<docker-tag> [<archive-file> [<bytes>]]', '#'
    // comments (the contract bd remora-2ylt froze so the mirror can be built against it);
    // "user@host:/dir" is an ssh host directory of docker-save archives; a bare "/dir" is the
    // same directory locally. The image library lists every enabled location's images and marks
    // each LOCAL or NEEDS FETCH.
    QString location;
};
QList<ImageSource> loadImageSources(const QString &path);
void saveImageSources(const QString &path, const QList<ImageSource> &sources);

// A deployment = a profile summoned on a specific docker host (the Run page orchestrates these).
// Persisted as [Deployment-<name>]; multiple deployments may reuse one profile on different hosts.
struct Deployment {
    QString name;
    QString profile;  // the [Instance-<profile>] it deploys
    QString host;     // docker/deploy host override (blank = the profile's own ssh_host)
    QString image;    // image tag override (blank = the profile's resolved image)
};
QList<Deployment> loadDeployments(const QString &path);
void saveDeployments(const QString &path, const QList<Deployment> &deployments);

// The systemd --user units `remora service` generates for a profile: remora-<n>,
// remora-updater-<n> and remora-autosleep-<n>, where <n> is the profile name with everything
// outside [A-Za-z0-9_.-] replaced by '-'. Removal works from these names alone, so it can still
// clean up a profile whose section is already gone.
QString serviceUnitInstance(const QString &profile);
QStringList serviceUnitNames(const QString &profile);
// Why `service <name> --remove` must not act on `name`, or empty when it may — the profile need
// not exist. Refused: a name with no usable unit name, one too long for a unit file, and one whose
// units would include a unit of a DIFFERENT existing profile (escaping and the unit families can
// collide: "a b" and "a-b" share units, and profile "updater-x" is x's watcher).
QString serviceRemovalRefusal(const QString &name, const QStringList &knownProfiles);

// The systemctl call behind installation and removal, injected so the store suite runs both
// against a fake manager.
struct UnitCommandResult {
    int rc = 0;
    QString out;
    QString err;
};
using UnitCommandRunner = std::function<UnitCommandResult(const QStringList &argv)>;
struct UnitRemovalResult {
    bool ok = true;
    QStringList removed;  // paths deleted
    QStringList errors;   // one line per unit that was kept, plus a failed reload
    bool noServiceManager = false;  // there was no systemctl to ask; see kNoServiceManagerRc
};
// The runner's rc for "systemctl could not be started at all" — RealSpawner's, and the shell's,
// code for a missing program. systemctl itself never exits with it.
inline constexpr int kNoServiceManagerRc = 127;
// Stop + disable each of the profile's units, then delete its file and its <unit>.d drop-in
// directory from unitDir, then daemon-reload. A unit whose disable fails is deleted only when the
// manager explicitly reports it not-found and inactive (stopping a running orphan first); a
// missing local file proves nothing about what is loaded. Anything uncertain keeps that unit's
// files and fails. Symlinks are unlinked, never followed.
//
// No systemctl at all (Windows, or a Linux without systemd) is not uncertain: nothing can have
// loaded these units, so there is nothing to disable or reload, and their files — if a unit was
// ever written — are only files. They are deleted and the removal succeeds; before, every call
// failed, the unit state read "unknown" and Delete profile could never delete (bd remora-7oih.2).
UnitRemovalResult removeServiceUnits(const QString &unitDir, const QString &profile,
                                     const UnitCommandRunner &run);

struct UnitInstallResult {
    bool ok = false;        // every unit was written, loaded and enabled
    QString refusal;        // set when nothing was attempted, because of the profile's name
    QStringList installed;  // unit names whose file was written AND whose enable succeeded
    QStringList errors;     // one line per unit or step that failed
};
// Write the profile's three units into unitDir, daemon-reload once, then enable each. `program` is
// the absolute path the units run. Refused before anything is touched: a name removal would refuse
// too, that is one too long for a unit file, or one that shares a unit name with a DIFFERENT
// profile in knownProfiles. A unit that could not be written in full is not enabled, and the others
// still are. Without a successful reload nothing is enabled, since systemd has not read the files.
UnitInstallResult installServiceUnits(const QString &unitDir, const QString &profile,
                                      const QStringList &knownProfiles, const QString &program,
                                      const UnitCommandRunner &run);

struct ProfileDeletionResult {
    bool deleted = false;  // true only after the section removal was saved
    QString error;  // empty on success, otherwise includes any paths already removed
    UnitRemovalResult units;  // records cleanup even if saving the settings failed
};
// The workspace checks the same refusal as `service --remove` against every saved profile.
// Only after unit cleanup (including reload) succeeds does it run beforeSectionDelete for
// the app-menu folder, then try to remove the section. A failed write leaves cleanup in effect.
ProfileDeletionResult deleteProfileAndServices(
    const QString &path, const QString &unitDir, const QString &profile,
    const UnitCommandRunner &run, const std::function<void(const QString &)> &beforeSectionDelete);

struct ProfileServicesRenameResult {
    bool renamed = false;  // true only after the new name was saved
    QString error;  // empty on success, otherwise includes any paths already removed
    UnitRemovalResult units;  // units.removed lists the service files that went, if there were any
};
// The units run `remora up "<old name>"` and the like, so a rename has to take them away. When the
// old name has a unit file or drop-in directory, everything renameProfile and `service --remove`
// would refuse is checked first, then the units go while the old section still exists, and only
// after the reload succeeded does renameProfile run, with beforeRename. No units are installed for
// the new name. Without such a file this is renameProfile alone, and the manager is never asked.
ProfileServicesRenameResult renameProfileAndServices(
    const QString &path, const QString &unitDir, const QString &oldName, const QString &newName,
    const UnitCommandRunner &run, const std::function<void(const QString &)> &beforeRename);

}  // namespace remora

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <utility>

#include "TestPlatform.h"
#include "core/PublicImage.h"
#include "store/Store.h"

using namespace remora;

// Whether `path` resolves strictly inside `root`, compared component by component. Every symlink
// is followed, the leaf included: an existing leaf is canonicalized whole, and only a leaf that
// does not exist at all (not even as a dangling link) is placed under its canonicalized parent.
// Anything that cannot be resolved (a dangling link, a missing ancestor, a missing root) is
// reported outside, never judged by its spelling.
static bool within(const QString &path, const QString &root) {
    const QString canonicalRoot = QFileInfo(root).canonicalFilePath();
    if (canonicalRoot.isEmpty())
        return false;
    const QFileInfo leaf(path);
    QString resolved;
    if (leaf.exists() || leaf.isSymLink()) {
        resolved = leaf.canonicalFilePath();
    } else {
        const QString name = leaf.fileName();
        const QString parent = QFileInfo(leaf.absolutePath()).canonicalFilePath();
        if (parent.isEmpty() || name.isEmpty() || name == QStringLiteral(".") ||
            name == QStringLiteral(".."))
            return false;
        resolved = parent + QLatin1Char('/') + name;
    }
    if (resolved.isEmpty())
        return false;
    const QStringList r = canonicalRoot.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const QStringList p = resolved.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    return p.size() > r.size() && std::equal(r.cbegin(), r.cend(), p.cbegin());
}

// The store's one hard contract beyond round-tripping: a save must never destroy keys the
// writing binary's model does not know. Old binaries save routinely — the GUI writes settings
// on exit, and a GUI left running across an install keeps its pre-install model — so every
// config key ever added is one stale save away from silent deletion (bd remora-9hvy: an old
// GUI, exiting so its replacement could start, wiped a freshly hand-added audio= on its way
// out). These tests play the "newer binary" by planting keys no current model writes.
class TestStore : public QObject {
    Q_OBJECT

    QString rc(const QTemporaryDir &dir) const { return dir.filePath(QStringLiteral("remorarc")); }
    QString renameDirTemplate_;

    // Where the default remorarc must resolve for the suite to run. On Linux, the HOME and XDG_*
    // ctest sets, inside the build tree. Windows asks the known-folder API, which no environment
    // variable redirects, so there it is QStandardPaths' test mode: a qttest folder of its own
    // beside the real per-user data, made here so the guard can resolve it. Empty when test mode
    // did not take, which the guard reads as outside.
    static QString isolatedRoot() {
#ifdef Q_OS_WIN
        QStandardPaths::setTestModeEnabled(true);
        const QString root =
            QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
        if (!root.endsWith(QLatin1String("/qttest"))) return QString();
        const QString path = defaultRemorarcPath();
        if (path.startsWith(root + QLatin1Char('/')))
            QDir().mkpath(QFileInfo(path).absolutePath());
        return root;
#else
        return QStringLiteral(REMORA_TEST_HOME);
#endif
    }

private slots:
    void phoneLinkIncludesOnlyARunningWindowsStarterBeforeFirstSave() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString starter = QStringLiteral("default");
        QStringList probes;
        bool running = false;
        const auto discover = [&] {
            return linkInstances(path, [&](const QString &container) {
                probes << container;
                return running;
            });
        };
        {
            const ScopedLocalDockerIsGuest guest(false);
            QVERIFY(discover().isEmpty());
            QVERIFY(probes.isEmpty());
        }
        const ScopedLocalDockerIsGuest guest(true);
        QVERIFY(discover().isEmpty());
        running = true;
        QCOMPARE(discover(), QStringList{starter});
        running = false;
        QVERIFY(discover().isEmpty());
        QCOMPARE(probes, QStringList(3, QStringLiteral("remora-default-android-17")));
        QVERIFY(listInstances(path).isEmpty());
        QVERIFY(!QFileInfo::exists(path));

        // Even a settings-only file ends the first-run special case. A running starter
        // must never be added to the user's saved list or replace an explicit default.
        probes.clear();
        running = true;
        setActiveInstance(path, starter);
        QVERIFY(discover().isEmpty());
        saveInstance(path, QStringLiteral("Work"), newProfileConfig(17));
        QCOMPARE(discover(), QStringList{QStringLiteral("Work")});
        saveInstance(path, starter, newProfileConfig(16));
        QCOMPARE(discover(), listInstances(path));
        QCOMPARE(loadInstance(path, starter).image.androidVersion, std::optional<int>(16));
        QVERIFY(probes.isEmpty());
    }

    void firstWindowsProfileUsesThePublicImage() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            const ScopedLocalDockerIsGuest guest(false);
            QVERIFY(!loadInstance(path, QStringLiteral("default")).image.imageTag);
            QVERIFY(!newProfileConfig(kPublicImageAndroidVersion).image.imageTag);
        }
        const ScopedLocalDockerIsGuest guest(true);
        const RemoraConfig fresh = loadInstance(path, QStringLiteral("default"));
        QCOMPARE(fresh.image.androidVersion, std::optional<int>(kPublicImageAndroidVersion));
        QCOMPARE(fresh.image.imageTag, std::optional<QString>(kPublicImageTag));
        QCOMPARE(fresh.backend.containerName, std::optional<QString>("remora-default-android-17"));
        QCOMPARE(fresh.backend.dataDir, std::optional<QString>("~/.remora-default-android-17"));
        QVERIFY(!QFileInfo::exists(path));  // a CLI config read does not write settings
        QCOMPARE(newProfileConfig(kPublicImageAndroidVersion).image.imageTag, fresh.image.imageTag);
        QVERIFY(!newProfileConfig(16).image.imageTag);

        RemoraConfig saved = newProfileConfig(16);
        saved.image.imageTag = QStringLiteral("private:android16");
        saved.backend.dataDir = QStringLiteral("~/existing-data");
        saveInstance(path, QStringLiteral("default"), saved);
        const RemoraConfig loaded = loadInstance(path, QStringLiteral("default"));
        QCOMPARE(loaded.image.androidVersion, saved.image.androidVersion);
        QCOMPARE(loaded.image.imageTag, saved.image.imageTag);
        QCOMPARE(loaded.backend.dataDir, saved.backend.dataDir);

        saved.image.imageTag.reset();
        saved.image.androidVersion.reset();
        saveInstance(path, QStringLiteral("default"), saved);
        const RemoraConfig implicit = loadInstance(path, QStringLiteral("default"));
        QVERIFY(!implicit.image.imageTag);
        QVERIFY(!implicit.image.androidVersion);
        QCOMPARE(implicit.backend.dataDir, saved.backend.dataDir);
    }

    // Outside the guest branch, every reader on a missing remorarc answers empty (or its
    // fallback) and leaves nothing behind: reading is never what brings the file into being.
    void readersOnAMissingRemorarcReturnEmptyAndWriteNothing() {
        const ScopedLocalDockerIsGuest guest(false);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        QVERIFY(!QFileInfo::exists(path));
        const auto dirIsEmpty = [&dir] {
            return QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System |
                                              QDir::NoDotAndDotDot)
                .isEmpty();
        };

        const RemoraConfig c = loadInstance(path, QStringLiteral("My Profile"));
        QCOMPARE(c.backend.containerName, std::optional<QString>("remora-my-profile"));
        QVERIFY(!c.image.imageTag);
        QVERIFY(!c.image.androidVersion);
        QVERIFY(!c.backend.backend);
        QVERIFY(!c.gpu.mode);
        QVERIFY(!c.display.width);
        QVERIFY(!c.display.height);
        QVERIFY(!c.backend.dataDir);
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(dirIsEmpty());

        QVERIFY(listInstances(path).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(dirIsEmpty());

        QCOMPARE(activeInstance(path), QStringLiteral("default"));
        QVERIFY(!QFileInfo::exists(path));
        QCOMPARE(activeInstance(path, QStringLiteral("other")), QStringLiteral("other"));
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(dirIsEmpty());

        QVERIFY(loadDeployments(path).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(dirIsEmpty());

        QVERIFY(loadImageSources(path).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(dirIsEmpty());
    }

    // Every case below writes to a QTemporaryDir, but the store's default path is the user's real
    // remorarc. The suite refuses to run at all unless the default path really resolves inside an
    // isolated root (isolatedRoot), so a later case that reaches the default path can only ever
    // touch that, and a passing suite proves the isolation.
    void initTestCase() {
        const QString root = isolatedRoot();
        const QString path = defaultRemorarcPath();
        if (!within(path, root))
            QFAIL(qPrintable(QStringLiteral("default remorarc %1 is not inside the isolated root "
                                            "%2; run the suite through ctest")
                                 .arg(path, root)));

        const bool testMode = QStandardPaths::isTestModeEnabled();
        QStandardPaths::setTestModeEnabled(true);
        const QString config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
        QStandardPaths::setTestModeEnabled(testMode);
        QVERIFY(config.contains(QLatin1String("qttest")));
        QVERIFY(QDir().mkpath(config));
        renameDirTemplate_ = config + QStringLiteral("/rename-XXXXXX");
        QVERIFY(within(renameDirTemplate_, root));
    }

    // The guard above is only as good as within(): a symlinked leaf, a sibling whose name merely
    // starts with the root's, or a link that resolves nowhere must all count as outside.
    void withinFollowsLinksAndComparesComponents() {
        SKIP_ON_WINDOWS("QFile::link makes a .lnk shortcut on Windows, not a symbolic link");
        QTemporaryDir base;
        QVERIFY(base.isValid());
        const QDir b(base.path());
        QVERIFY(b.mkpath(QStringLiteral("home/.config")));
        QVERIFY(b.mkpath(QStringLiteral("homex/.config")));
        QVERIFY(b.mkpath(QStringLiteral("outside")));
        const QString root = b.filePath(QStringLiteral("home"));
        const QString cfg = b.filePath(QStringLiteral("home/.config"));
        const QString outsideFile = b.filePath(QStringLiteral("outside/remorarc"));
        for (const QString &f : {outsideFile, cfg + QStringLiteral("/real")}) {
            QFile file(f);
            QVERIFY(file.open(QIODevice::WriteOnly));
        }

        // Inside: a file not yet created, an existing one, and a link that stays in the root.
        QVERIFY(within(cfg + QStringLiteral("/remorarc"), root));
        QVERIFY(within(cfg + QStringLiteral("/real"), root));
        QVERIFY(QFile::link(cfg + QStringLiteral("/real"), cfg + QStringLiteral("/inner")));
        QVERIFY(within(cfg + QStringLiteral("/inner"), root));

        // An existing leaf link whose target is outside, though its parent is inside.
        QVERIFY(QFile::link(outsideFile, cfg + QStringLiteral("/leaf")));
        QVERIFY(!within(cfg + QStringLiteral("/leaf"), root));
        // A sibling that shares the root's spelling as a string prefix.
        QVERIFY(!within(b.filePath(QStringLiteral("homex/.config/remorarc")), root));
        // Dangling links, whether the missing target would be outside or inside.
        QVERIFY(QFile::link(b.filePath(QStringLiteral("outside/none")),
                            cfg + QStringLiteral("/dangling-out")));
        QVERIFY(!within(cfg + QStringLiteral("/dangling-out"), root));
        QVERIFY(QFile::link(cfg + QStringLiteral("/none"), cfg + QStringLiteral("/dangling-in")));
        QVERIFY(!within(cfg + QStringLiteral("/dangling-in"), root));
        // An ancestor link leading out, a missing ancestor, a missing root, the root itself.
        QVERIFY(QFile::link(b.filePath(QStringLiteral("outside")), cfg + QStringLiteral("/dir")));
        QVERIFY(!within(cfg + QStringLiteral("/dir/remorarc"), root));
        QVERIFY(!within(root + QStringLiteral("/missing/remorarc"), root));
        QVERIFY(!within(cfg + QStringLiteral("/remorarc"), b.filePath(QStringLiteral("gone"))));
        QVERIFY(!within(root, root));
    }

    void saveInstancePreservesUnknownKeys() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            s.setValue("width", 1920);
            s.setValue("from_the_future", QStringLiteral("keep me"));
            s.endGroup();
            s.sync();
        }
        RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.display.width, std::optional<int>(1920));
        c.mirror.audio = true;
        saveInstance(path, QStringLiteral("x"), c);

        QSettings s(path, QSettings::IniFormat);
        s.beginGroup(QStringLiteral("Instance-x"));
        QCOMPARE(s.value("from_the_future").toString(), QStringLiteral("keep me"));
        QCOMPARE(s.value("width").toInt(), 1920);
        QCOMPARE(s.value("audio").toBool(), true);
    }

    // Device names carry spaces ("Keychron K8 Pro Keyboard"), so shared_inputs joins on newline —
    // the one character an evdev name cannot hold (bd remora-4ei.36). The round trip must return
    // the exact list, and an emptied list must remove the key, or unticking every device would
    // resurrect the shares on the next load.
    void sharedInputsRoundTripByNewline() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        RemoraConfig c;
        c.input.sharedInputs = QStringList{QStringLiteral("Keychron K8 Pro Keyboard"),
                                           QStringLiteral("Logitech USB Receiver Mouse")};
        saveInstance(path, QStringLiteral("x"), c);
        QCOMPARE(loadInstance(path, QStringLiteral("x")).input.sharedInputs, c.input.sharedInputs);

        c.input.sharedInputs.clear();
        saveInstance(path, QStringLiteral("x"), c);
        QSettings s(path, QSettings::IniFormat);
        s.beginGroup(QStringLiteral("Instance-x"));
        QVERIFY(!s.contains(QStringLiteral("shared_inputs")));
    }

    void emptySharedInputsOverrideSurvivesSave() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        const QStringList devices{QStringLiteral("Desk USB Keyboard"),
                                  QStringLiteral("Desk USB Keyboard Pro")};
        const QString defaults = devices.join(QLatin1Char('\n'));
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/shared_inputs", defaults);
            s.setValue("Instance-x/shared_inputs", QStringLiteral(""));
            s.setValue("Instance-x/width", 800);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig c = loadInstance(path, name);
        QCOMPARE(c.display.width, std::optional<int>(800));
        QVERIFY(c.input.sharedInputs.isEmpty());
        for (const int width : {1280, 1920}) {
            c.display.width = width;
            saveInstance(path, name, c);

            QSettings saved(path, QSettings::IniFormat);
            QCOMPARE(saved.value("Instance-x/width").toInt(), width);
            QVERIFY(saved.contains("Instance-x/shared_inputs"));
            QCOMPARE(saved.value("Instance-x/shared_inputs").toString(), QStringLiteral(""));
            QCOMPARE(saved.value("Defaults/shared_inputs").toString(), defaults);
            QCOMPARE(saved.status(), QSettings::NoError);
            c = loadInstance(path, name);
            QCOMPARE(c.display.width, std::optional<int>(width));
            QVERIFY(c.input.sharedInputs.isEmpty());
        }

        // Removing the profile key opts back into the shared devices.
        {
            QSettings s(path, QSettings::IniFormat);
            s.remove("Instance-x/shared_inputs");
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QVERIFY(!s.contains("Instance-x/shared_inputs"));
        }
        QCOMPARE(loadInstance(path, name).input.sharedInputs, devices);
    }

    void clearingSharedInputsOverDefaults_data() {
        QTest::addColumn<QString>("defaults");
        QTest::addColumn<bool>("needsOverride");
        QTest::newRow("device") << QStringLiteral("Desk USB Mouse") << true;
        QTest::newRow("empty") << QStringLiteral("") << false;
        QTest::newRow("blank-lines") << QStringLiteral("\n\n") << false;
    }

    void clearingSharedInputsOverDefaults() {
        QFETCH(QString, defaults);
        QFETCH(bool, needsOverride);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/shared_inputs", defaults);
            s.setValue("Instance-x/shared_inputs", QStringLiteral("Desk USB Keyboard"));
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        RemoraConfig c = loadInstance(path, name);
        QCOMPARE(c.input.sharedInputs, QStringList{QStringLiteral("Desk USB Keyboard")});
        c.input.sharedInputs.clear();
        saveInstance(path, name, c);

        QSettings saved(path, QSettings::IniFormat);
        QCOMPARE(saved.contains("Instance-x/shared_inputs"), needsOverride);
        QVERIFY(saved.contains("Defaults/shared_inputs"));
        QCOMPARE(saved.value("Defaults/shared_inputs").toString(), defaults);
        QCOMPARE(saved.status(), QSettings::NoError);
        QVERIFY(loadInstance(path, name).input.sharedInputs.isEmpty());
    }

    // A value written before the newline join is space-joined, and its name boundaries cannot be
    // recovered from the string. It must load as one entry for the UI to reconcile: re-splitting on
    // spaces would bring back the bogus per-word rows the newline join was introduced to remove.
    void legacySpaceJoinedSharedInputsLoadAsOneEntry() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        const QString legacy =
            QStringLiteral("Keychron K8 Pro Keyboard Logitech USB Receiver Mouse");
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            s.setValue("shared_inputs", legacy);
            s.endGroup();
            s.sync();
        }
        QCOMPARE(loadInstance(path, QStringLiteral("x")).input.sharedInputs, QStringList{legacy});
    }

    void saveInstanceStillDeletesKnownUnsetKeys() {
        // "Unset optional deletes the key" is load-bearing — an fps the user cleared must fall
        // back to the resolver default, not linger — and must keep working without the group
        // remove that used to provide it.
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            s.setValue("fps", 60);
            s.setValue("features", QStringLiteral("gapps"));
            s.setValue("gpu_mode", QStringLiteral("host"));
            s.setValue("camera_devices", QStringLiteral("/dev/video0"));
            s.endGroup();
            s.sync();
        }
        RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        c.display.fps.reset();
        c.image.features.clear();
        c.gpu.mode.reset();
        c.input.cameraDevices.reset();
        saveInstance(path, QStringLiteral("x"), c);

        QSettings s(path, QSettings::IniFormat);
        s.beginGroup(QStringLiteral("Instance-x"));
        QVERIFY(!s.contains("fps"));
        QVERIFY(!s.contains("features"));
        QVERIFY(!s.contains("gpu_mode"));
        QVERIFY(!s.contains("camera_devices"));
    }

    // A load-modify-save that changes one display value must keep the display keys that were set
    // and must not write the ones that were not: an unset dpi, max_fps, timezone or use_memfd has
    // to stay absent so the resolver's default still applies on the next load.
    void resaveOneDisplayValueKeepsSetSiblingsAndLeavesUnsetAbsent() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            s.setValue("width", 1280);
            s.setValue("height", 720);
            s.setValue("fps", 60);
            s.endGroup();
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            // No [Defaults] layer, so nothing but Instance-x can supply a display value.
            QCOMPARE(s.childGroups(), QStringList{QStringLiteral("Instance-x")});
        }

        RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.display.width, std::optional<int>(1280));
        QCOMPARE(c.display.height, std::optional<int>(720));
        QCOMPARE(c.display.fps, std::optional<int>(60));
        QVERIFY(!c.display.dpi.has_value());
        QVERIFY(!c.display.maxFps.has_value());
        QVERIFY(!c.display.timezone.has_value());
        QVERIFY(!c.display.useMemfd.has_value());

        c.display.fps = 30;
        saveInstance(path, QStringLiteral("x"), c);

        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.status(), QSettings::NoError);
            QVERIFY(!s.childGroups().contains(QStringLiteral("Defaults")));
            s.beginGroup(QStringLiteral("Instance-x"));
            QVERIFY(s.contains("width"));
            QVERIFY(s.contains("height"));
            QVERIFY(s.contains("fps"));
            QCOMPARE(s.value("width").toInt(), 1280);
            QCOMPARE(s.value("height").toInt(), 720);
            QCOMPARE(s.value("fps").toInt(), 30);
            QVERIFY(!s.contains("dpi"));
            QVERIFY(!s.contains("max_fps"));
            QVERIFY(!s.contains("timezone"));
            QVERIFY(!s.contains("use_memfd"));
        }

        const RemoraConfig reloaded = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(reloaded.display.width, std::optional<int>(1280));
        QCOMPARE(reloaded.display.height, std::optional<int>(720));
        QCOMPARE(reloaded.display.fps, std::optional<int>(30));
        QVERIFY(reloaded.display.dpi == std::nullopt);
        QVERIFY(reloaded.display.maxFps == std::nullopt);
        QVERIFY(reloaded.display.timezone == std::nullopt);
        QVERIFY(reloaded.display.useMemfd == std::nullopt);
    }

    // An engaged-but-empty camera list means "cameras off", unset means auto-detect, so the
    // empty list must persist as a present, empty camera_devices= rather than a removed key —
    // the remove-on-empty list writer would silently turn "off" back into "auto".
    void explicitlyEmptyCameraDevicesRoundTrip() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        RemoraConfig c;
        c.input.cameraDevices = QStringList{};
        saveInstance(path, QStringLiteral("x"), c);

        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            QVERIFY(s.contains(QStringLiteral("camera_devices")));
            QVERIFY(s.value(QStringLiteral("camera_devices")).toString().isEmpty());
        }

        const RemoraConfig loaded = loadInstance(path, QStringLiteral("x"));
        QVERIFY(loaded.input.cameraDevices.has_value());
        QVERIFY(loaded.input.cameraDevices->isEmpty());
    }

    void clearingEmptyCameraOverrideRestoresInheritance() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString profile = QStringLiteral("x");
        const QString defaultsKey = QStringLiteral("Defaults/camera_devices");
        const QString profileKey = QStringLiteral("Instance-x/camera_devices");
        const QString sharedCameras = QStringLiteral("camera-a camera-b");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(defaultsKey, sharedCameras);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig c;
        c.input.cameraDevices = QStringList{};
        saveInstance(path, profile, c);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QVERIFY(s.contains(profileKey));
            QVERIFY(s.value(profileKey).toString().isEmpty());
        }
        RemoraConfig loaded = loadInstance(path, profile);
        QVERIFY(loaded.input.cameraDevices.has_value());
        QVERIFY(loaded.input.cameraDevices->isEmpty());

        loaded.input.cameraDevices.reset();
        saveInstance(path, profile, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QVERIFY(!s.contains(profileKey));
            QCOMPARE(s.value(defaultsKey).toString(), sharedCameras);
        }
        const RemoraConfig inherited = loadInstance(path, profile);
        const QStringList expected{QStringLiteral("camera-a"), QStringLiteral("camera-b")};
        QVERIFY(inherited.input.cameraDevices.has_value());
        QCOMPARE(*inherited.input.cameraDevices, expected);
    }

    void explicitlyEmptySshHostRoundTrip() {
        const ScopedLocalDockerIsGuest guest(false);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString profile = QStringLiteral("x");
        const QString defaultsKey = QStringLiteral("Defaults/ssh_host");
        const QString profileKey = QStringLiteral("Instance-x/ssh_host");
        const QString sharedHost = QStringLiteral("shared-ssh-host-value");
        {
            QFile fixture(path);
            QVERIFY(fixture.open(QIODevice::WriteOnly));
            const QByteArray ini = "[Defaults]\nssh_host=" + sharedHost.toUtf8()
                                   + "\n[Instance-x]\nssh_host=\n";
            QCOMPARE(fixture.write(ini), qint64(ini.size()));
            QVERIFY(fixture.flush());
        }

        RemoraConfig loaded = loadInstance(path, profile);
        QVERIFY(loaded.backend.sshHost.has_value());
        QVERIFY(loaded.backend.sshHost->isEmpty());
        QCOMPARE(inferBackend(loaded), Backend::Bare);

        saveInstance(path, profile, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QVERIFY(s.contains(profileKey));
            QVERIFY(s.value(profileKey).toString().isEmpty());
        }
        loaded = loadInstance(path, profile);
        QVERIFY(loaded.backend.sshHost.has_value());
        QVERIFY(loaded.backend.sshHost->isEmpty());

        loaded.backend.sshHost.reset();
        saveInstance(path, profile, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QVERIFY(!s.contains(profileKey));
            QCOMPARE(s.value(defaultsKey).toString(), sharedHost);
        }
        const RemoraConfig inherited = loadInstance(path, profile);
        QVERIFY(inherited.backend.sshHost.has_value());
        QCOMPARE(*inherited.backend.sshHost, sharedHost);
        QCOMPARE(inferBackend(inherited), Backend::Remote);
    }

    // bd remora-6laf.8 — the Google Play option and the terms version it was accepted under
    // persist; the overlay a deploy materialized never does, since it belongs to one base and a
    // saved copy would pin the profile to that base for good.
    void googlePlayRoundTripsAndTheOverlayNeverPersists() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        RemoraConfig c;
        c.image.googlePlay = true;
        c.image.playTerms = QStringLiteral("litegapps-a17-20261001-v1");
        c.image.playOverlay = QStringLiteral("remora-local:play-08c62ac56c4d-07db5d1f5dc7");
        saveInstance(path, QStringLiteral("x"), c);
        const RemoraConfig loaded = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(loaded.image.googlePlay, std::optional<bool>(true));
        QCOMPARE(loaded.image.playTerms, std::optional<QString>(*c.image.playTerms));
        QVERIFY(!loaded.image.playOverlay.has_value());
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            for (const QString &k : s.allKeys())
                QVERIFY(!s.value(k).toString().contains(QStringLiteral("remora-local")));
        }
        // off removes both keys, so turning it back on asks for the terms again
        c.image.googlePlay.reset();
        c.image.playTerms.reset();
        saveInstance(path, QStringLiteral("x"), c);
        QSettings s(path, QSettings::IniFormat);
        s.beginGroup(QStringLiteral("Instance-x"));
        QVERIFY(!s.contains(QStringLiteral("google_play")));
        QVERIFY(!s.contains(QStringLiteral("play_terms")));
    }

    // bd remora-6laf.10 — addons= persists as a list; the layer a deploy built never does, for the
    // same reason the Play overlay does not.
    void addonsRoundTripAndTheLayerNeverPersists() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        RemoraConfig c;
        c.image.addons = QStringList{"arm_translate", "magisk_root"};
        c.image.addonOverlay = QStringLiteral("remora-local:addons-08c62ac56c4d-07db5d1f5dc7");
        saveInstance(path, QStringLiteral("x"), c);
        const RemoraConfig loaded = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(loaded.image.addons, c.image.addons);
        QVERIFY(!loaded.image.addonOverlay.has_value());
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            for (const QString &k : s.allKeys())
                QVERIFY(!s.value(k).toString().contains(QStringLiteral("remora-local")));
        }
        c.image.addons.clear();
        saveInstance(path, QStringLiteral("x"), c);
        QSettings s(path, QSettings::IniFormat);
        s.beginGroup(QStringLiteral("Instance-x"));
        QVERIFY(!s.contains(QStringLiteral("addons")));
    }

    // bd remora-z84a — data_sync_dir= is read and written like data_base_dir=: an absent key
    // stays unset (the resolver owns the default), a set one survives, unset deletes the key, and
    // [Defaults] carries it to a profile that does not say otherwise.
    void dataSyncDirRoundTripsAndAbsentStaysUnset() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        RemoraConfig c;
        c.backend.dataDir = QStringLiteral("/tmp/remora-a");
        saveInstance(path, QStringLiteral("x"), c);
        RemoraConfig l = loadInstance(path, QStringLiteral("x"));
        QVERIFY(!l.backend.dataSyncDir.has_value());
        QCOMPARE(l.backend.dataDir, c.backend.dataDir);

        c.backend.dataSyncDir = QStringLiteral("/srv/durable a,b");
        saveInstance(path, QStringLiteral("x"), c);
        l = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(l.backend.dataSyncDir, c.backend.dataSyncDir);

        c.backend.dataSyncDir.reset();
        saveInstance(path, QStringLiteral("x"), c);
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            QVERIFY(!s.contains(QStringLiteral("data_sync_dir")));
        }
        QVERIFY(!loadInstance(path, QStringLiteral("x")).backend.dataSyncDir.has_value());

        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(QStringLiteral("Defaults/data_sync_dir"), QStringLiteral("/srv/shared"));
        }
        QCOMPARE(loadInstance(path, QStringLiteral("x")).backend.dataSyncDir,
                 std::optional<QString>(QStringLiteral("/srv/shared")));
    }

    // saveInstance and loadInstance each name every key by hand, in two independent lists, so a
    // typo or a missing line in either one drops that setting on the next GUI save. Every
    // persisted field gets its own distinct non-default value, so a dropped key comes back unset
    // and two swapped keys come back crossed. container_name is left out on purpose: the loader
    // derives it when unset, which its own test covers. The non-persisted overlay and loader
    // markers are left at their defaults.
    void everyPersistedKeyRoundTrips() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        RemoraConfig c;

        c.backend.backend = Backend::Remote;
        c.backend.sshHost = QStringLiteral("ssh-host-value");
        c.backend.dataDir = QStringLiteral("/srv/data-dir");
        c.backend.dataBaseDir = QStringLiteral("/srv/data-base-dir");
        c.backend.dataSyncDir = QStringLiteral("/srv/data-sync-dir");
        c.backend.hostAdbPort = 1001;
        c.backend.adbBindAddress = QStringLiteral("10.0.0.2");
        c.backend.guestAccel = QStringLiteral("tcg");
        c.backend.guestMemoryMb = 1002;
        c.backend.guestCpus = 1003;

        c.display.width = 1004;
        c.display.height = 1005;
        c.display.dpi = 1006;
        c.display.fps = 1007;
        c.display.maxFps = 1008;
        c.display.useMemfd = false;
        c.display.timezone = QStringLiteral("Etc/GMT-3");

        c.gpu.mode = GpuMode::Host;
        c.gpu.gpuNode = QStringLiteral("/dev/dri/renderD201");
        c.gpu.gpuDriver = QStringLiteral("gpu-driver-value");
        c.gpu.gralloc = QStringLiteral("gralloc-value");
        c.gpu.hwcomposer = QStringLiteral("hwcomposer-value");
        c.gpu.vulkan = QStringLiteral("vulkan-value");
        c.gpu.vaDriver = QStringLiteral("va-driver-value");
        c.gpu.venus = false;
        c.gpu.venusSocketDir = QStringLiteral("/srv/venus-socket-dir");
        c.gpu.venusLibDir = QStringLiteral("/srv/venus-lib-dir");
        c.gpu.venusServerPath = QStringLiteral("/srv/venus-server");

        c.image.imageTag = QStringLiteral("image-tag-value");
        c.image.features = QStringList{QStringLiteral("feature_a"), QStringLiteral("feature_b")};
        c.image.androidVersion = 1009;
        c.image.buildHost = QStringLiteral("build-host-value");
        c.image.sourceHost = QStringLiteral("source-host-value");
        c.image.buildDir = QStringLiteral("/srv/build-dir");
        c.image.sourceTree = QStringLiteral("/srv/source-tree");
        c.image.sourceKind = QStringLiteral("source-kind-value");
        c.image.sourcePinned = true;
        c.image.buildNice = 1010;
        c.image.buildJobs = 1011;
        c.image.buildMemGiB = 1012;
        c.image.soongMemGiB = 1013;
        c.image.sourceRepo = QStringLiteral("source-repo-value");
        c.image.sourceRef = QStringLiteral("source-ref-value");
        c.image.builtCommit = QStringLiteral("built-commit-value");
        c.image.builtRecipe = QStringLiteral("built-recipe-value");
        c.image.sourcePatches =
            QStringList{QStringLiteral("minigbm_rendernode"), QStringLiteral("soong_gomemlimit")};
        c.image.archVariant = QStringLiteral("arch-variant-value");
        c.image.googlePlay = true;
        c.image.playTerms = QStringLiteral("play-terms-value");
        c.image.addons = QStringList{QStringLiteral("addon_a"), QStringLiteral("addon_b")};
        c.image.outputDir = QStringLiteral("/srv/output-dir");

        c.network.networkMode = QStringLiteral("network-mode-value");
        c.network.dockerNetwork = QStringLiteral("docker-network-value");
        c.network.macvlanIp = QStringLiteral("10.0.1.1");
        c.network.macvlanParent = QStringLiteral("macvlan-parent-value");
        c.network.macvlanSubnet = QStringLiteral("10.0.2.0/24");
        c.network.macvlanGateway = QStringLiteral("10.0.3.1");
        c.network.macvlanRange = QStringLiteral("10.0.4.0/28");
        c.network.macvlanHostRoute = false;
        c.network.macvlanShimIp = QStringLiteral("10.0.5.1");
        c.network.dns = QStringList{QStringLiteral("10.0.6.1"), QStringLiteral("10.0.6.2")};
        c.network.proxyType = QStringLiteral("proxy-type-value");
        c.network.proxyHost = QStringLiteral("proxy-host-value");
        c.network.proxyPort = 1014;

        c.input.mouseBind = QStringLiteral("mouse-bind-value");
        c.input.shortcutMod = QStringLiteral("lctrl,ralt");
        c.input.keyBind = QStringLiteral("F7:b,F8:h");
        c.input.kbdIdentity = QStringLiteral("kbd-identity-value");
        c.input.cameraDevices =
            QStringList{QStringLiteral("/dev/video7"), QStringLiteral("/dev/video8")};
        c.input.sharedInputs = QStringList{QStringLiteral("Example Desk Keyboard"),
                                           QStringLiteral("Example Wireless Mouse")};
        c.input.cpufreqTopology = false;

        c.mirror.videoBitRate = QStringLiteral("video-bit-rate-value");
        c.mirror.videoCodec = QStringLiteral("video-codec-value");
        c.mirror.hostEncode = true;
        c.mirror.hostDecode = true;
        c.mirror.hostEncodeMaxSize = 1015;
        c.mirror.hwDecode = false;
        c.mirror.audio = true;
        c.mirror.maxSize = 1016;
        c.mirror.windowWidth = 1017;
        c.mirror.windowHeight = 1018;
        c.mirror.windowX = 1019;
        c.mirror.windowY = 1020;
        c.mirror.pipWidth = 1021;
        c.mirror.pipHeight = 1022;
        c.mirror.windowFullscreen = true;
        c.mirror.fullscreenSeparateDisplay = true;
        c.mirror.fullscreenDisplay = QStringLiteral("fullscreen-display-value");
        c.mirror.fullscreenApp = QStringLiteral("fullscreen-app-value");
        c.mirror.freeformDisplay = QStringLiteral("freeform-display-value");
        c.mirror.desktopNewWindow = true;
        c.mirror.extra = QStringList{QStringLiteral("--extra-a"), QStringLiteral("--extra-b")};

        c.integration.desktopMenu = false;
        c.integration.appearanceSync = true;
        c.integration.appModes =
            QStringList{QStringLiteral("app.a=desktop"), QStringLiteral("app.b=freeform")};
        c.integration.autoUpdateApps = true;
        c.integration.autoUpdateHours = 1023;
        c.integration.armApps = QStringList{QStringLiteral("arm.a"), QStringLiteral("arm.b")};
        c.integration.armGuard = false;
        c.integration.sharedFolders =
            QStringList{QStringLiteral("/srv/share-a:a"), QStringLiteral("/srv/share-b:b")};
        c.integration.companionApps =
            QStringList{QStringLiteral("/srv/companion-a"), QStringLiteral("/srv/companion-b")};

        c.advanced.useOverlayfs = false;
        c.advanced.useCodec2 = false;
        c.advanced.autoSleepMinutes = 1024;
        c.advanced.roOverrides =
            QStringList{QStringLiteral("ro.a=1"), QStringLiteral("ro.b=2")};
        c.advanced.rootHiding = QStringLiteral("root-hiding-value");
        c.advanced.playSpoof = true;
        c.advanced.denylistPackages =
            QStringList{QStringLiteral("deny.a"), QStringLiteral("deny.b")};

        saveInstance(path, QStringLiteral("x"), c);
        const RemoraConfig l = loadInstance(path, QStringLiteral("x"));

        QCOMPARE(l.backend.backend, c.backend.backend);
        QCOMPARE(l.backend.sshHost, c.backend.sshHost);
        QCOMPARE(l.backend.dataDir, c.backend.dataDir);
        QCOMPARE(l.backend.dataBaseDir, c.backend.dataBaseDir);
        QCOMPARE(l.backend.dataSyncDir, c.backend.dataSyncDir);
        QCOMPARE(l.backend.hostAdbPort, c.backend.hostAdbPort);
        QCOMPARE(l.backend.adbBindAddress, c.backend.adbBindAddress);
        QCOMPARE(l.backend.guestAccel, c.backend.guestAccel);
        QCOMPARE(l.backend.guestMemoryMb, c.backend.guestMemoryMb);
        QCOMPARE(l.backend.guestCpus, c.backend.guestCpus);

        QCOMPARE(l.display.width, c.display.width);
        QCOMPARE(l.display.height, c.display.height);
        QCOMPARE(l.display.dpi, c.display.dpi);
        QCOMPARE(l.display.fps, c.display.fps);
        QCOMPARE(l.display.maxFps, c.display.maxFps);
        QCOMPARE(l.display.useMemfd, c.display.useMemfd);
        QCOMPARE(l.display.timezone, c.display.timezone);

        QCOMPARE(l.gpu.mode, c.gpu.mode);
        QCOMPARE(l.gpu.gpuNode, c.gpu.gpuNode);
        QCOMPARE(l.gpu.gpuDriver, c.gpu.gpuDriver);
        QCOMPARE(l.gpu.gralloc, c.gpu.gralloc);
        QCOMPARE(l.gpu.hwcomposer, c.gpu.hwcomposer);
        QCOMPARE(l.gpu.vulkan, c.gpu.vulkan);
        QCOMPARE(l.gpu.vaDriver, c.gpu.vaDriver);
        QCOMPARE(l.gpu.venus, c.gpu.venus);
        QCOMPARE(l.gpu.venusSocketDir, c.gpu.venusSocketDir);
        QCOMPARE(l.gpu.venusLibDir, c.gpu.venusLibDir);
        QCOMPARE(l.gpu.venusServerPath, c.gpu.venusServerPath);

        QCOMPARE(l.image.imageTag, c.image.imageTag);
        QCOMPARE(l.image.features, c.image.features);
        QCOMPARE(l.image.androidVersion, c.image.androidVersion);
        QCOMPARE(l.image.buildHost, c.image.buildHost);
        QCOMPARE(l.image.sourceHost, c.image.sourceHost);
        QCOMPARE(l.image.buildDir, c.image.buildDir);
        QCOMPARE(l.image.sourceTree, c.image.sourceTree);
        QCOMPARE(l.image.sourceKind, c.image.sourceKind);
        QCOMPARE(l.image.sourcePinned, c.image.sourcePinned);
        QCOMPARE(l.image.buildNice, c.image.buildNice);
        QCOMPARE(l.image.buildJobs, c.image.buildJobs);
        QCOMPARE(l.image.buildMemGiB, c.image.buildMemGiB);
        QCOMPARE(l.image.soongMemGiB, c.image.soongMemGiB);
        QCOMPARE(l.image.sourceRepo, c.image.sourceRepo);
        QCOMPARE(l.image.sourceRef, c.image.sourceRef);
        QCOMPARE(l.image.builtCommit, c.image.builtCommit);
        QCOMPARE(l.image.builtRecipe, c.image.builtRecipe);
        QCOMPARE(l.image.sourcePatches, c.image.sourcePatches);
        QCOMPARE(l.image.archVariant, c.image.archVariant);
        QCOMPARE(l.image.googlePlay, c.image.googlePlay);
        QCOMPARE(l.image.playTerms, c.image.playTerms);
        QCOMPARE(l.image.addons, c.image.addons);
        QCOMPARE(l.image.outputDir, c.image.outputDir);

        QCOMPARE(l.network.networkMode, c.network.networkMode);
        QCOMPARE(l.network.dockerNetwork, c.network.dockerNetwork);
        QCOMPARE(l.network.macvlanIp, c.network.macvlanIp);
        QCOMPARE(l.network.macvlanParent, c.network.macvlanParent);
        QCOMPARE(l.network.macvlanSubnet, c.network.macvlanSubnet);
        QCOMPARE(l.network.macvlanGateway, c.network.macvlanGateway);
        QCOMPARE(l.network.macvlanRange, c.network.macvlanRange);
        QCOMPARE(l.network.macvlanHostRoute, c.network.macvlanHostRoute);
        QCOMPARE(l.network.macvlanShimIp, c.network.macvlanShimIp);
        QCOMPARE(l.network.dns, c.network.dns);
        QCOMPARE(l.network.proxyType, c.network.proxyType);
        QCOMPARE(l.network.proxyHost, c.network.proxyHost);
        QCOMPARE(l.network.proxyPort, c.network.proxyPort);

        QCOMPARE(l.input.mouseBind, c.input.mouseBind);
        QCOMPARE(l.input.shortcutMod, c.input.shortcutMod);
        QCOMPARE(l.input.keyBind, c.input.keyBind);
        QCOMPARE(l.input.kbdIdentity, c.input.kbdIdentity);
        QCOMPARE(l.input.cameraDevices, c.input.cameraDevices);
        QCOMPARE(l.input.sharedInputs, c.input.sharedInputs);
        QCOMPARE(l.input.cpufreqTopology, c.input.cpufreqTopology);

        QCOMPARE(l.mirror.videoBitRate, c.mirror.videoBitRate);
        QCOMPARE(l.mirror.videoCodec, c.mirror.videoCodec);
        QCOMPARE(l.mirror.hostEncode, c.mirror.hostEncode);
        QCOMPARE(l.mirror.hostDecode, c.mirror.hostDecode);
        QCOMPARE(l.mirror.hostEncodeMaxSize, c.mirror.hostEncodeMaxSize);
        QCOMPARE(l.mirror.hwDecode, c.mirror.hwDecode);
        QCOMPARE(l.mirror.audio, c.mirror.audio);
        QCOMPARE(l.mirror.maxSize, c.mirror.maxSize);
        QCOMPARE(l.mirror.windowWidth, c.mirror.windowWidth);
        QCOMPARE(l.mirror.windowHeight, c.mirror.windowHeight);
        QCOMPARE(l.mirror.windowX, c.mirror.windowX);
        QCOMPARE(l.mirror.windowY, c.mirror.windowY);
        QCOMPARE(l.mirror.pipWidth, c.mirror.pipWidth);
        QCOMPARE(l.mirror.pipHeight, c.mirror.pipHeight);
        QCOMPARE(l.mirror.windowFullscreen, c.mirror.windowFullscreen);
        QCOMPARE(l.mirror.fullscreenSeparateDisplay, c.mirror.fullscreenSeparateDisplay);
        QCOMPARE(l.mirror.fullscreenDisplay, c.mirror.fullscreenDisplay);
        QCOMPARE(l.mirror.fullscreenApp, c.mirror.fullscreenApp);
        QCOMPARE(l.mirror.freeformDisplay, c.mirror.freeformDisplay);
        QCOMPARE(l.mirror.desktopNewWindow, c.mirror.desktopNewWindow);
        QCOMPARE(l.mirror.extra, c.mirror.extra);

        QCOMPARE(l.integration.desktopMenu, c.integration.desktopMenu);
        QCOMPARE(l.integration.appearanceSync, c.integration.appearanceSync);
        QCOMPARE(l.integration.appModes, c.integration.appModes);
        QCOMPARE(l.integration.autoUpdateApps, c.integration.autoUpdateApps);
        QCOMPARE(l.integration.autoUpdateHours, c.integration.autoUpdateHours);
        QCOMPARE(l.integration.armApps, c.integration.armApps);
        QCOMPARE(l.integration.armGuard, c.integration.armGuard);
        QCOMPARE(l.integration.sharedFolders, c.integration.sharedFolders);
        QCOMPARE(l.integration.companionApps, c.integration.companionApps);

        QCOMPARE(l.advanced.useOverlayfs, c.advanced.useOverlayfs);
        QCOMPARE(l.advanced.useCodec2, c.advanced.useCodec2);
        QCOMPARE(l.advanced.autoSleepMinutes, c.advanced.autoSleepMinutes);
        QCOMPARE(l.advanced.roOverrides, c.advanced.roOverrides);
        QCOMPARE(l.advanced.rootHiding, c.advanced.rootHiding);
        QCOMPARE(l.advanced.playSpoof, c.advanced.playSpoof);
        QCOMPARE(l.advanced.denylistPackages, c.advanced.denylistPackages);
    }

    void explicitWindowedMirrorOverridesFullscreenDefaultAndClearingInherits() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString profile = QStringLiteral("detached-mirror");
        const QString defaultKey = QStringLiteral("Defaults/window_fullscreen");
        const QString profileKey = QStringLiteral("Instance-detached-mirror/window_fullscreen");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(defaultKey, true);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig config;
        config.mirror.windowFullscreen = false;
        saveInstance(path, profile, config);
        {
            const QSettings s(path, QSettings::IniFormat);
            QVERIFY(s.contains(profileKey));
            QCOMPARE(s.value(profileKey).toBool(), false);
            QCOMPARE(s.status(), QSettings::NoError);
        }
        RemoraConfig reloaded = loadInstance(path, profile);
        QCOMPARE(reloaded.mirror.windowFullscreen, std::optional<bool>(false));

        reloaded.mirror.windowFullscreen.reset();
        saveInstance(path, profile, reloaded);
        {
            const QSettings s(path, QSettings::IniFormat);
            QVERIFY(!s.contains(profileKey));
            QVERIFY(s.contains(defaultKey));
            QCOMPARE(s.value(defaultKey).toBool(), true);
            QCOMPARE(s.status(), QSettings::NoError);
        }
        QCOMPARE(loadInstance(path, profile).mirror.windowFullscreen, std::optional<bool>(true));
    }

    void loadsLayeredIntegerSettings_data() {
        QTest::addColumn<QByteArray>("value");
        QTest::addColumn<bool>("hasDefaults");
        QTest::addColumn<bool>("valid");
        QTest::addColumn<int>("expectedValue");
        for (bool hasDefaults : {false, true}) {
            const char *layer = hasDefaults ? "with-defaults" : "without-defaults";
            QTest::addRow("missing-%s", layer) << QByteArray() << hasDefaults << false << 0;
            QTest::addRow("blank-%s", layer) << QByteArray("") << hasDefaults << false << 0;
            QTest::addRow("trailing-text-%s", layer) << QByteArray("12px") << hasDefaults << false << 0;
            QTest::addRow("overflow-%s", layer) << QByteArray("99999999999") << hasDefaults << false << 0;
            QTest::addRow("embedded-newline-%s", layer) << QByteArray("12\\n34") << hasDefaults << false << 0;
        }
        QTest::newRow("explicit-zero") << QByteArray("0") << true << true << 0;
        QTest::newRow("negative-coordinate") << QByteArray("-40") << true << true << -40;
    }

    void loadsLayeredIntegerSettings() {
        QFETCH(QByteArray, value);
        QFETCH(bool, hasDefaults);
        QFETCH(bool, valid);
        QFETCH(int, expectedValue);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString profile = QStringLiteral("mirror");
        QByteArray ini = "[Defaults]\n";
        if (hasDefaults)
            ini += "window_x=120\nwidth=1280\n";
        ini += "[Instance-mirror]\n";
        if (!value.isNull()) {
            const QByteArray width = valid ? QByteArray("1440") : value;
            ini += "window_x=" + value + "\nwidth=" + width + '\n';
        }
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(file.write(ini), ini.size());
        QVERIFY(file.flush());
        file.close();

        const RemoraConfig loaded = loadInstance(path, profile);
        std::optional<int> expectedX;
        std::optional<int> expectedWidth;
        if (hasDefaults) {
            expectedX = 120;
            expectedWidth = 1280;
        }
        if (valid) {
            expectedX = expectedValue;
            expectedWidth = 1440;
        }
        QCOMPARE(loaded.mirror.windowX, expectedX);
        QCOMPARE(loaded.display.width, expectedWidth);

        if (valid) {
            const QString savedProfile = QStringLiteral("saved");
            saveInstance(path, savedProfile, loaded);
            const RemoraConfig reloaded = loadInstance(path, savedProfile);
            QCOMPARE(reloaded.mirror.windowX, expectedX);
            QCOMPARE(reloaded.display.width, expectedWidth);
        }
    }

    void loadsLayeredBooleanSettings_data() {
        QTest::addColumn<QByteArray>("defaults");
        QTest::addColumn<QByteArray>("instance");
        QTest::addColumn<bool>("expectedSet");
        QTest::addColumn<bool>("expectedValue");

        for (const QByteArray &defaults : {QByteArray("true"), QByteArray("false"), QByteArray()}) {
            const bool hasDefault = !defaults.isNull();
            const char *layer = hasDefault ? defaults.constData() : "no-default";
            const bool inherited = defaults == "true";
            QTest::addRow("missing-%s", layer) << defaults << QByteArray() << hasDefault << inherited;
            for (const auto &invalid : {
                     std::pair{"blank", ""},
                     std::pair{"misspelled", "flase"},
                     std::pair{"longer", "truely"},
                     std::pair{"embedded-newline", "tr\\nue"},
                     std::pair{"list", "true,false"},
                     std::pair{"longer-number", "01"},
                 }) {
                QTest::addRow("%s-%s", invalid.first, layer)
                    << defaults << QByteArray(invalid.second) << hasDefault << inherited;
            }
            for (const QByteArray &yes : {QByteArray("true"), QByteArray("TRUE"), QByteArray("1"),
                                          QByteArray("\"  TrUe  \"")}) {
                QTest::addRow("explicit-%s-%s", yes.constData(), layer) << defaults << yes << true << true;
            }
            for (const QByteArray &no : {QByteArray("false"), QByteArray("False"), QByteArray("0")}) {
                QTest::addRow("explicit-%s-%s", no.constData(), layer) << defaults << no << true << false;
            }
        }
        QTest::newRow("invalid-default-only") << QByteArray("flase") << QByteArray() << false << false;
    }

    void loadsLayeredBooleanSettings() {
        QFETCH(QByteArray, defaults);
        QFETCH(QByteArray, instance);
        QFETCH(bool, expectedSet);
        QFETCH(bool, expectedValue);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        QByteArray ini = "[Defaults]\n";
        if (!defaults.isNull())
            ini += "audio=" + defaults + '\n';
        ini += "[Instance-x]\n";
        if (!instance.isNull())
            ini += "audio=" + instance + '\n';
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(file.write(ini), ini.size());
        QVERIFY(file.flush());
        file.close();

        const auto expected = expectedSet ? std::optional<bool>(expectedValue) : std::nullopt;
        QCOMPARE(loadInstance(path, QStringLiteral("x")).mirror.audio, expected);
    }

    void roundTripsSignedMirrorWindowCoordinates_data() {
        QTest::addColumn<int>("windowX");
        QTest::addColumn<int>("windowY");
        QTest::newRow("above-primary") << 0 << -240;
        QTest::newRow("left-of-primary") << -640 << 0;
    }

    void roundTripsSignedMirrorWindowCoordinates() {
        QFETCH(int, windowX);
        QFETCH(int, windowY);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString profile = QStringLiteral("mirror");

        RemoraConfig config;
        config.mirror.windowX = windowX;
        config.mirror.windowY = windowY;
        saveInstance(path, profile, config);

        QSettings settings(path, QSettings::IniFormat);
        const QString xKey = QStringLiteral("Instance-mirror/window_x");
        const QString yKey = QStringLiteral("Instance-mirror/window_y");
        QVERIFY(settings.contains(xKey));
        QVERIFY(settings.contains(yKey));
        QCOMPARE(settings.value(xKey).toString(), QString::number(windowX));
        QCOMPARE(settings.value(yKey).toString(), QString::number(windowY));

        const RemoraConfig reloaded = loadInstance(path, profile);
        QCOMPARE(reloaded.mirror.windowX, std::optional<int>(windowX));
        QCOMPARE(reloaded.mirror.windowY, std::optional<int>(windowY));

        const RemoraConfig empty = loadInstance(path, QStringLiteral("empty"));
        QVERIFY(!empty.mirror.windowX.has_value());
        QVERIFY(!empty.mirror.windowY.has_value());
    }

    void saveInstanceTouchesOnlyItsOwnGroup() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-other/width", 800);
            s.setValue("Defaults/fps", 60);
            s.sync();
        }
        saveInstance(path, QStringLiteral("x"), loadInstance(path, QStringLiteral("x")));

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Instance-other/width").toInt(), 800);
        QCOMPARE(s.value("Defaults/fps").toInt(), 60);
    }

    void resavingDisplayPreservesOtherSavedInstance() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-a/width", 1600);
            s.setValue("Instance-a/height", 900);
            s.setValue("Instance-a/fps", 50);
            s.setValue("Instance-b/width", 1366);
            s.setValue("Instance-b/height", 768);
            s.setValue("Instance-b/fps", 75);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig a = loadInstance(path, QStringLiteral("a"));
        QCOMPARE(a.display.width, std::optional<int>(1600));
        QCOMPARE(a.display.height, std::optional<int>(900));
        QCOMPARE(a.display.fps, std::optional<int>(50));

        const RemoraConfig b = loadInstance(path, QStringLiteral("b"));
        QCOMPARE(b.display.width, std::optional<int>(1366));
        QCOMPARE(b.display.height, std::optional<int>(768));
        QCOMPARE(b.display.fps, std::optional<int>(75));

        a.display.fps = 40;
        saveInstance(path, QStringLiteral("a"), a);

        const RemoraConfig reloadedB = loadInstance(path, QStringLiteral("b"));
        QCOMPARE(reloadedB.display.width, std::optional<int>(1366));
        QCOMPARE(reloadedB.display.height, std::optional<int>(768));
        QCOMPARE(reloadedB.display.fps, std::optional<int>(75));

        const RemoraConfig reloadedA = loadInstance(path, QStringLiteral("a"));
        QCOMPARE(reloadedA.display.width, std::optional<int>(1600));
        QCOMPARE(reloadedA.display.height, std::optional<int>(900));
        QCOMPARE(reloadedA.display.fps, std::optional<int>(40));
    }

    void editingAudioPreservesOtherSavedInstance() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-a/audio", true);
            s.setValue("Instance-b/audio", true);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig c = loadInstance(path, QStringLiteral("a"));
        QCOMPARE(c.mirror.audio, std::optional<bool>(true));
        c.mirror.audio = false;
        saveInstance(path, QStringLiteral("a"), c);

        QCOMPARE(loadInstance(path, QStringLiteral("a")).mirror.audio, std::optional<bool>(false));
        QCOMPARE(loadInstance(path, QStringLiteral("b")).mirror.audio, std::optional<bool>(true));
        QSettings s(path, QSettings::IniFormat);
        QVERIFY(s.contains(QStringLiteral("Instance-b/audio")));
        QCOMPARE(s.value("Instance-b/audio").toBool(), true);
    }

    // The profile-copy paths (app, transfer-apps, the GUI's transfer worker) load a destination
    // profile, change only its app modes and save it back, so a pinned container_name that is
    // neither the [Defaults] value nor the derived remora-<slug> must be written back exactly.
    // The second fixture holds no raw pin at all, so only saveInstance itself can put it there.
    void pinnedContainerNameSurvivesLoadModifySave() {
        const QString name = QStringLiteral("Android 17");
        const QString group = QStringLiteral("Instance-Android 17/");
        const QString pinned = QStringLiteral("remora-legacy");
        const QStringList modes{QStringLiteral("app.a=desktop")};

        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/container_name", QStringLiteral("remora-shared"));
            s.setValue(group + QStringLiteral("container_name"), pinned);
            s.sync();
        }
        RemoraConfig c = loadInstance(path, name);
        QCOMPARE(c.backend.containerName, std::optional<QString>(pinned));
        c.integration.appModes = modes;
        saveInstance(path, name, c);
        const RemoraConfig reloaded = loadInstance(path, name);
        QCOMPARE(reloaded.backend.containerName, std::optional<QString>(pinned));
        QCOMPARE(reloaded.integration.appModes, modes);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value(group + QStringLiteral("container_name")).toString(), pinned);
            QCOMPARE(s.value("Defaults/container_name").toString(), QStringLiteral("remora-shared"));
        }

        QTemporaryDir fresh;
        const QString freshPath = rc(fresh);
        {
            QSettings s(freshPath, QSettings::IniFormat);
            s.setValue("Defaults/container_name", QStringLiteral("remora-shared"));
            s.setValue(group + QStringLiteral("width"), 1280);
            s.sync();
        }
        {
            QSettings s(freshPath, QSettings::IniFormat);
            QVERIFY(!s.contains(group + QStringLiteral("container_name")));
        }
        saveInstance(freshPath, name, c);
        {
            QSettings s(freshPath, QSettings::IniFormat);
            QCOMPARE(s.value(group + QStringLiteral("container_name")).toString(), pinned);
        }
        const RemoraConfig freshReloaded = loadInstance(freshPath, name);
        QCOMPARE(freshReloaded.backend.containerName, std::optional<QString>(pinned));
        QCOMPARE(freshReloaded.integration.appModes, modes);
    }

    // loadInstance reads [Defaults] then [Instance-<name>]: an instance scalar overrides the
    // default, a key only [Defaults] sets fills in, and the retired-vm marker is sticky — a
    // profile that says vm in either place stays a vm profile, so preflight still refuses it when
    // the instance layer names a live backend.
    void loadInstanceLayersDefaultsUnderInstance() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/fps", 60);
            s.setValue("Defaults/dns", QStringLiteral("1.1.1.1 9.9.9.9"));
            s.setValue("Defaults/backend", QStringLiteral("vm"));
            s.setValue("Instance-x/fps", 30);
            s.setValue("Instance-x/backend", QStringLiteral("remote"));
            s.sync();
        }
        const RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.display.fps, std::optional<int>(30));
        QCOMPARE(c.network.dns,
                 (QStringList{QStringLiteral("1.1.1.1"), QStringLiteral("9.9.9.9")}));
        QCOMPARE(c.backend.backend, std::optional<Backend>(Backend::Remote));
        QVERIFY(c.backend.retiredVmBackend);
    }

    void autoSleepReloadRequiresSavedProfile() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString phone = QStringLiteral("Phone"), other = QStringLiteral("Phone 2");
        const QByteArray inherited =
            "[Defaults]\nauto_sleep_minutes=1\n[Instance-Phone]\nwidth=720\n";
        const QByteArray disabled = inherited + "auto_sleep_minutes=0\n";
        write(path, disabled);
        AutoSleepProfile watch(path, phone, true);
        const auto minutes = [&] { return watch.reload().advanced.autoSleepMinutes; };
        QCOMPARE(minutes(), std::optional<int>(0));
        QCOMPARE(read(path), disabled);
        for (const QString &missing : {QString(), QStringLiteral("phone"), QStringLiteral("Phone/"),
                                       QStringLiteral("Phone\n2")}) {
            AutoSleepProfile active(path, missing, false);
            QVERIFY(!active.reload().advanced.autoSleepMinutes);
        }

        const auto renamed = renameProfile(path, phone, other, {});
        QVERIFY2(renamed.ok, qPrintable(renamed.error));
        QCOMPARE(listInstances(path), QStringList{other});
        QVERIFY(!minutes());
        // An ordinary load still derives the very container that the rename preserved.
        const auto absent = loadInstance(path, phone);
        QCOMPARE(absent.advanced.autoSleepMinutes, std::optional<int>(1));
        QCOMPARE(absent.backend.containerName, std::optional<QString>("remora-phone"));
        const auto moved = AutoSleepProfile(path, other, true).reload();
        QCOMPARE(moved.backend.containerName, absent.backend.containerName);
        QCOMPARE(moved.advanced.autoSleepMinutes, std::optional<int>(0));

        RemoraConfig restored;
        restored.display.width = 720;
        saveInstance(path, phone, restored);
        QCOMPARE(minutes(), std::optional<int>(1));
        restored.advanced.autoSleepMinutes = 0;
        saveInstance(path, phone, restored);
        QCOMPARE(minutes(), std::optional<int>(0));
        QVERIFY(deleteInstance(path, phone));
        QCOMPARE(listInstances(path), QStringList{other});
        QVERIFY(!minutes());
        QCOMPARE(loadInstance(path, phone).advanced.autoSleepMinutes, std::optional<int>(1));

        QVERIFY(QFile::remove(path));
        QVERIFY(!minutes());
        QVERIFY(listInstances(path).isEmpty());
        QVERIFY(!minutes());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(QDir().mkdir(path));
        QVERIFY(!minutes());
        QVERIFY(QDir().rmdir(path));
        write(path, "");
        QVERIFY(!minutes());
        write(path, "[Instance-Phone]\nauto_sleep_minutes=\n");
        QVERIFY(!minutes());
        write(path, "[Instance-Phone]\nauto_sleep_minutes=1\\n2\n");
        QVERIFY(!minutes());

        // A bad key may only be parsed on access. The next poll and a poll after
        // another reader has populated QSettings' cache must still reject the file.
        const QByteArray badKey = inherited + "missing equals sign\n";
        write(path, badKey);
        QVERIFY(!minutes());
        QVERIFY(!minutes());
        QVERIFY(listInstances(path).contains(phone));
        QVERIFY(!minutes());
        QCOMPARE(read(path), badKey);
        const QByteArray badHeader = inherited + "[broken\n";
        write(path, badHeader);
        QVERIFY(listInstances(path).contains(phone));
        QVERIFY(!minutes());
        QVERIFY(!minutes());
        QCOMPARE(read(path), badHeader);

        write(path, inherited);
        QCOMPARE(minutes(), std::optional<int>(1));
        QCOMPARE(read(path), inherited);

#ifdef Q_OS_UNIX
        const QString link = dir.filePath(QStringLiteral("settings-link"));
        QVERIFY(QFile::link(path, link));
        AutoSleepProfile linked(link, phone, true);
        QCOMPARE(linked.reload().advanced.autoSleepMinutes, std::optional<int>(1));
        {
            // No room for a private snapshot: TMPDIR points to a file, not a directory.
            const auto tmp = qgetenv("TMPDIR");
            const auto restore = qScopeGuard([&] {
                if (tmp.isNull()) qunsetenv("TMPDIR");
                else qputenv("TMPDIR", tmp);
            });
            QVERIFY(qputenv("TMPDIR", QFile::encodeName(link)));
            QVERIFY(!minutes());
            QCOMPARE(read(path), inherited);
        }
        QCOMPARE(minutes(), std::optional<int>(1));
        QVERIFY(QFile::remove(path));
        QVERIFY(!linked.reload().advanced.autoSleepMinutes);
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(QDir().mkdir(path));
        QVERIFY(!linked.reload().advanced.autoSleepMinutes);
        QVERIFY(QFileInfo(link).isSymLink());
        QVERIFY(QDir().rmdir(path));
#endif
    }

    void autoSleepOnlyAllowsAnImplicitDefaultUntilFirstSave() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const ScopedLocalDockerIsGuest guest(true);
        const QString path = rc(dir);
        const QString name = activeInstance(path);
        QCOMPARE(name, QStringLiteral("default"));
        AutoSleepProfile implicit(path, name, false);
        const auto starter = implicit.reload();
        QVERIFY(!starter.advanced.autoSleepMinutes);
        QCOMPARE(starter.backend.containerName, loadInstance(path, name).backend.containerName);
        QVERIFY(!QFileInfo::exists(path));

        write(path, "[Defaults]\nauto_sleep_minutes=1\n[Instance-default 2]\nwidth=720\n");
        QCOMPARE(implicit.reload().advanced.autoSleepMinutes, std::optional<int>(1));
        QVERIFY(!AutoSleepProfile(path, name, true).reload().advanced.autoSleepMinutes);
        AutoSleepProfile active(path, QStringLiteral("Phone"), false);
        QVERIFY(!active.reload().advanced.autoSleepMinutes);

        RemoraConfig saved;
        saved.advanced.autoSleepMinutes = 0;
        saveInstance(path, name, saved);
        QCOMPARE(implicit.reload().advanced.autoSleepMinutes, std::optional<int>(0));
        AutoSleepProfile beforeFirstPoll(path, name, false);
        QVERIFY(deleteInstance(path, name));
        QVERIFY(!implicit.reload().advanced.autoSleepMinutes);
        QVERIFY(!beforeFirstPoll.reload().advanced.autoSleepMinutes);
        QCOMPARE(loadInstance(path, name).advanced.autoSleepMinutes, std::optional<int>(1));
    }

    // Pins today's behaviour, not a wish: the loader hands the raw backend= value to
    // backendFromString, which trims it and then matches "remote" case-sensitively. A padded
    // " remote " is therefore remote, but a blank, capitalised or misspelt value loads as an
    // EXPLICIT bare. Because the key is explicit, inferBackend never looks at ssh_host, and such a
    // profile deploys locally even though it names a remote host. The retired-vm check trims too,
    // so " vm " is still flagged. The last group is the contrast: with no backend key at all, the
    // same ssh_host infers remote.
    void loadInstancePinsOddBackendSpellings() {
        const ScopedLocalDockerIsGuest daemon(false);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("[Instance-a]\nbackend=\nssh_host=me@nas\n"
                    "[Instance-b]\nbackend=\" remote \"\nssh_host=me@nas\n"
                    "[Instance-c]\nbackend=Remote\nssh_host=me@nas\n"
                    "[Instance-d]\nbackend=remotee\nssh_host=me@nas\n"
                    "[Instance-e]\nbackend=\" vm \"\nssh_host=me@nas\n"
                    "[Instance-f]\nssh_host=me@nas\n");
        }
        {
            // The raw values really reach the loader in these forms: QSettings keeps a quoted
            // value's padding and an empty value is still a present key.
            QSettings s(path, QSettings::IniFormat);
            QVERIFY(s.contains("Instance-a/backend"));
            QCOMPARE(s.value("Instance-a/backend").toString(), QString());
            QCOMPARE(s.value("Instance-b/backend").toString(), QStringLiteral(" remote "));
            QCOMPARE(s.value("Instance-c/backend").toString(), QStringLiteral("Remote"));
            QCOMPARE(s.value("Instance-d/backend").toString(), QStringLiteral("remotee"));
            QCOMPARE(s.value("Instance-e/backend").toString(), QStringLiteral(" vm "));
            QVERIFY(!s.contains("Instance-f/backend"));
        }
        for (const char *name : {"a", "c", "d"}) {
            const RemoraConfig c = loadInstance(path, QString::fromLatin1(name));
            QVERIFY2(c.backend.backend == std::optional<Backend>(Backend::Bare), name);
            QVERIFY2(!c.backend.retiredVmBackend, name);
            QVERIFY2(c.backend.sshHost == std::optional<QString>(QStringLiteral("me@nas")), name);
            QVERIFY2(inferBackend(c) == Backend::Bare, name);
        }
        const RemoraConfig padded = loadInstance(path, QStringLiteral("b"));
        QCOMPARE(padded.backend.backend, std::optional<Backend>(Backend::Remote));
        QVERIFY(!padded.backend.retiredVmBackend);
        QCOMPARE(inferBackend(padded), Backend::Remote);

        const RemoraConfig vm = loadInstance(path, QStringLiteral("e"));
        QCOMPARE(vm.backend.backend, std::optional<Backend>(Backend::Bare));
        QVERIFY(vm.backend.retiredVmBackend);
        QCOMPARE(inferBackend(vm), Backend::Bare);

        const RemoraConfig inferred = loadInstance(path, QStringLiteral("f"));
        QVERIFY(!inferred.backend.backend.has_value());
        QVERIFY(!inferred.backend.retiredVmBackend);
        QCOMPARE(inferred.backend.sshHost, std::optional<QString>(QStringLiteral("me@nas")));
        QCOMPARE(inferBackend(inferred), Backend::Remote);
    }

    // backend=vm loads as the local backend plus the retired marker. A load-modify-save that
    // touches some other field (an app mode, the GUI's save on exit) must leave the raw vm value
    // in place, or the next up would deploy the profile locally instead of being refused at
    // preflight. A backend the user really changed (remote) is still written, and drops the marker.
    // With a local docker daemon, where vm loads as bare and remote is a real change; a Windows
    // client loads vm as remote, its own guest, which the case below covers.
    void retiredVmBackendSurvivesLoadModifySave() {
        const ScopedLocalDockerIsGuest daemon(false);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        const QStringList modes{QStringLiteral("app.a=desktop")};
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-x/backend", QStringLiteral("vm"));
            s.sync();
        }
        RemoraConfig c = loadInstance(path, name);
        QVERIFY(c.backend.retiredVmBackend);
        c.integration.appModes = modes;
        saveInstance(path, name, c);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Instance-x/backend").toString(), QStringLiteral("vm"));
        }
        RemoraConfig reloaded = loadInstance(path, name);
        QVERIFY(reloaded.backend.retiredVmBackend);
        QCOMPARE(reloaded.integration.appModes, modes);

        reloaded.backend.backend = Backend::Remote;
        saveInstance(path, name, reloaded);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Instance-x/backend").toString(), QStringLiteral("remote"));
        }
        const RemoraConfig switched = loadInstance(path, name);
        QCOMPARE(switched.backend.backend, std::optional<Backend>(Backend::Remote));
        QVERIFY(!switched.backend.retiredVmBackend);
    }

    // The keep rests on the key saveInstance is about to overwrite, not on the in-memory marker
    // alone: a config still flagged from an earlier load, saved over a group whose backend is no
    // longer vm (or is absent), writes its backend as usual.
    void retiredVmMarkerAloneDoesNotKeepANonVmBackend() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        RemoraConfig c;
        c.backend.backend = backendFromString(QStringLiteral("vm"));
        c.backend.retiredVmBackend = true;
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-x/backend", QStringLiteral("remote"));
            s.setValue("Instance-y/width", 1280);
            s.sync();
        }
        saveInstance(path, QStringLiteral("x"), c);
        saveInstance(path, QStringLiteral("y"), c);
        QSettings s(path, QSettings::IniFormat);
        const QString local = backendToString(*c.backend.backend);
        QCOMPARE(s.value("Instance-x/backend").toString(), local);
        QCOMPARE(s.value("Instance-y/backend").toString(), local);
    }

    // The vm value is kept as the file spells it, quoted padding included, on a client whose local
    // docker is a daemon (vm loads as bare) and on one whose local docker is its own guest (vm
    // loads as remote). A vm that only [Defaults] says is not in the profile's section to keep:
    // the local backend is written there, and the marker still comes back from [Defaults].
    void retiredVmBackendKeepsItsSpellingOnEitherLocalDocker() {
        for (const bool guest : {false, true}) {
            const ScopedLocalDockerIsGuest localDocker(guest);
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString path = rc(dir);
            const QString padded = QStringLiteral(" vm ");
            const QStringList modes{QStringLiteral("app.a=desktop")};
            {
                QSettings s(path, QSettings::IniFormat);
                s.setValue("Instance-x/backend", padded);
                s.setValue("Defaults/backend", QStringLiteral("vm"));
                s.setValue("Instance-y/width", 1280);
                s.sync();
            }
            for (const QString &name : {QStringLiteral("x"), QStringLiteral("y")}) {
                RemoraConfig c = loadInstance(path, name);
                QVERIFY(c.backend.retiredVmBackend);
                c.integration.appModes = modes;
                saveInstance(path, name, c);
                const RemoraConfig reloaded = loadInstance(path, name);
                QVERIFY(reloaded.backend.retiredVmBackend);
                QCOMPARE(reloaded.backend.backend, c.backend.backend);
                QCOMPARE(reloaded.integration.appModes, modes);
            }
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Instance-x/backend").toString(), padded);
            QCOMPARE(s.value("Instance-y/backend").toString(),
                     backendToString(backendFromString(QStringLiteral("vm"))));
            QCOMPARE(s.value("Defaults/backend").toString(), QStringLiteral("vm"));
        }
    }

    void resaveKeepsRetiredBackend_data() {
        QTest::addColumn<QString>("instanceBackend");
        QTest::addColumn<QString>("defaultBackend");
        QTest::addColumn<bool>("reset");
        QTest::addColumn<bool>("retired");

        const QString vm = QStringLiteral("vm"), padded = QStringLiteral(" vm ");
        const QString remote = QStringLiteral("remote");
        for (const bool reset : {false, true}) {
            const char *edit = reset ? "reset" : "loaded";
            QTest::addRow("vm-%s", edit) << vm << QString() << reset << true;
            QTest::addRow("padded-%s", edit) << padded << QString() << reset << true;
            QTest::addRow("remote-over-vm-%s", edit) << remote << vm << reset << true;
        }
        QTest::newRow("padded-override-reset")
            << QStringLiteral(" remote ") << padded << true << true;
        QTest::newRow("inherited-reset") << QString() << vm << true << true;
        // Clearing an ordinary backend must still remove the instance key.
        QTest::newRow("live") << remote << QString() << true << false;
        QTest::newRow("missing") << QString() << QString() << true << false;
        QTest::newRow("blank") << QStringLiteral("") << QString() << true << false;
        QTest::newRow("uppercase") << QStringLiteral("VM ") << QString() << true << false;
        QTest::newRow("longer") << QStringLiteral("vm-extra") << QString() << true << false;
        QTest::newRow("newline") << QStringLiteral("vm\nremote") << QString() << true << false;
    }

    void resaveKeepsRetiredBackend() {
        QFETCH(QString, instanceBackend);
        QFETCH(QString, defaultBackend);
        QFETCH(bool, reset);
        QFETCH(bool, retired);

        const QString name = QStringLiteral("x");
        const QString key = QStringLiteral("Instance-x/backend");
        const QString defaultsKey = QStringLiteral("Defaults/backend");
        const QStringList modes{QStringLiteral("app.a=desktop")};
        for (const bool guest : {false, true}) {
            const ScopedLocalDockerIsGuest localDocker(guest);
            QTemporaryDir dir(renameDirTemplate_);
            QVERIFY(dir.isValid());
            const QString path = rc(dir);
            {
                QSettings s(path, QSettings::IniFormat);
                if (!defaultBackend.isNull()) s.setValue(defaultsKey, defaultBackend);
                if (!instanceBackend.isNull()) s.setValue(key, instanceBackend);
                s.setValue("Instance-x/app_modes", QStringLiteral("app.a=freeform"));
                s.sync();
                QCOMPARE(s.status(), QSettings::NoError);
            }

            RemoraConfig c = loadInstance(path, name);
            QCOMPARE(c.backend.retiredVmBackend, retired);
            QCOMPARE(c.backend.backend.has_value(),
                     !instanceBackend.isNull() || !defaultBackend.isNull());
            QCOMPARE(c.integration.appModes, QStringList{QStringLiteral("app.a=freeform")});
            const auto loadedBackend = c.backend.backend;
            if (reset) c.backend.backend.reset();  // The workspace clears this on save.
            c.integration.appModes = modes;
            saveInstance(path, name, c);
            const RemoraConfig reloaded = loadInstance(path, name);
            QCOMPARE(reloaded.integration.appModes, modes);
            QCOMPARE(reloaded.backend.retiredVmBackend, retired);
            QSettings saved(path, QSettings::IniFormat);
            QCOMPARE(saved.contains(defaultsKey), !defaultBackend.isNull());
            QCOMPARE(saved.value(defaultsKey).toString(), defaultBackend);
            if (!retired) {
                QVERIFY(!saved.contains(key));
                QVERIFY(!reloaded.backend.backend);
                continue;
            }
            QCOMPARE(saved.contains(key), !instanceBackend.isNull());
            QCOMPARE(saved.value(key).toString(), instanceBackend);
            QCOMPARE(reloaded.backend.backend, loadedBackend);
            if (instanceBackend.trimmed() == QStringLiteral("remote"))
                QCOMPARE(reloaded.backend.backend, std::optional<Backend>(Backend::Remote));

            // The marker alone must never put vm in a new file.
            const QString fresh = dir.filePath(QStringLiteral("fresh"));
            QVERIFY(!QFileInfo::exists(fresh));
            saveInstance(fresh, name, c);
            QSettings written(fresh, QSettings::IniFormat);
            QVERIFY(!written.contains(defaultsKey));
            QCOMPARE(written.contains(key), c.backend.backend.has_value());
            if (c.backend.backend)
                QCOMPARE(written.value(key).toString(), backendToString(*c.backend.backend));
            const RemoraConfig copy = loadInstance(fresh, name);
            QCOMPARE(copy.integration.appModes, modes);
            QVERIFY(!copy.backend.retiredVmBackend);
            QCOMPARE(copy.backend.backend, c.backend.backend);
        }
    }

    // Each display size key layers on its own: a profile that overrides one of width, height and
    // dpi keeps the other two from [Defaults]. A loader that reset the display per group, or read
    // the trio as one unit, would drop the sizes the user already set.
    void loadInstanceOneDisplaySizeOverridesAndSiblingsInherit() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/width", 1280);
            s.setValue("Defaults/height", 720);
            s.setValue("Defaults/dpi", 240);
            s.setValue("Instance-x/width", 1920);
            s.setValue("Instance-y/dpi", 320);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        const RemoraConfig x = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(x.display.width, std::optional<int>(1920));
        QCOMPARE(x.display.height, std::optional<int>(720));
        QCOMPARE(x.display.dpi, std::optional<int>(240));

        const RemoraConfig y = loadInstance(path, QStringLiteral("y"));
        QCOMPARE(y.display.width, std::optional<int>(1280));
        QCOMPARE(y.display.height, std::optional<int>(720));
        QCOMPARE(y.display.dpi, std::optional<int>(320));
    }

    // The save side of the same layering: clearing one size of an instance that overrides all
    // three must remove that key alone, so it inherits [Defaults] again while the other two keep
    // their instance values. Removing the wrong key, or the trio together, would pass a load-only
    // test. Presence is checked apart from the value, so an empty or zero key cannot pass for an
    // absent one.
    void clearingOneDisplaySizeOnSaveInheritsDefaultsAndKeepsSiblings() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/width", 1280);
            s.setValue("Defaults/height", 720);
            s.setValue("Defaults/dpi", 240);
            s.setValue("Instance-x/width", 1920);
            s.setValue("Instance-x/height", 1080);
            s.setValue("Instance-x/dpi", 320);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.display.width, std::optional<int>(1920));
        QCOMPARE(c.display.height, std::optional<int>(1080));
        QCOMPARE(c.display.dpi, std::optional<int>(320));

        c.display.height.reset();
        saveInstance(path, QStringLiteral("x"), c);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.status(), QSettings::NoError);
            s.beginGroup(QStringLiteral("Instance-x"));
            QVERIFY(!s.contains(QStringLiteral("height")));
            QVERIFY(!s.childKeys().contains(QStringLiteral("height")));
            QVERIFY(s.contains(QStringLiteral("width")));
            QCOMPARE(s.value("width").toString(), QStringLiteral("1920"));
            QVERIFY(s.contains(QStringLiteral("dpi")));
            QCOMPARE(s.value("dpi").toString(), QStringLiteral("320"));
            s.endGroup();
            s.beginGroup(QStringLiteral("Defaults"));
            QVERIFY(s.contains(QStringLiteral("height")));
            QCOMPARE(s.value("height").toString(), QStringLiteral("720"));
            QCOMPARE(s.value("width").toString(), QStringLiteral("1280"));
            QCOMPARE(s.value("dpi").toString(), QStringLiteral("240"));
        }
        const RemoraConfig reloaded = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(reloaded.display.width, std::optional<int>(1920));
        QCOMPARE(reloaded.display.height, std::optional<int>(720));
        QCOMPARE(reloaded.display.dpi, std::optional<int>(320));
    }

    void clearingDisplayDpiOnSaveRemovesOverride() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        RemoraConfig c;
        c.display.width = 1280;
        c.display.dpi = 240;
        saveInstance(path, name, c);

        c = loadInstance(path, name);
        QCOMPARE(c.display.dpi, std::optional<int>(240));
        c.display.dpi.reset();
        saveInstance(path, name, c);

        QSettings s(path, QSettings::IniFormat);
        QVERIFY(!s.contains(QStringLiteral("Instance-x/dpi")));
        QCOMPARE(s.value(QStringLiteral("Instance-x/width")).toInt(), 1280);
        QCOMPARE(s.status(), QSettings::NoError);
        QVERIFY(loadInstance(path, name).display.dpi == std::nullopt);
    }

    // The resolver turns an unset audio into false, so an explicit false is only distinguishable
    // when [Defaults] turns audio on. Saving false must persist it in the instance group, where it
    // overrides the default; clearing it must remove the key so the default shows through again.
    // Presence is checked apart from the value, so a dropped key cannot pass for a stored false.
    void explicitAudioFalseOverridesDefaultsAndClearingInherits() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Defaults/audio", true);
            s.setValue("Instance-x/width", 1024);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.display.width, std::optional<int>(1024));
        QCOMPARE(c.mirror.audio, std::optional<bool>(true));

        c.mirror.audio = false;
        saveInstance(path, QStringLiteral("x"), c);
        {
            QSettings s(path, QSettings::IniFormat);
            s.beginGroup(QStringLiteral("Instance-x"));
            QVERIFY(s.contains(QStringLiteral("audio")));
            QCOMPARE(s.value("audio").toBool(), false);
        }
        QCOMPARE(loadInstance(path, QStringLiteral("x")).mirror.audio, std::optional<bool>(false));

        c.mirror.audio.reset();
        saveInstance(path, QStringLiteral("x"), c);
        {
            QSettings s(path, QSettings::IniFormat);
            QVERIFY(!s.contains(QStringLiteral("Instance-x/audio")));
            QVERIFY(s.contains(QStringLiteral("Defaults/audio")));
            QCOMPARE(s.value("Defaults/audio").toBool(), true);
        }
        QCOMPARE(loadInstance(path, QStringLiteral("x")).mirror.audio, std::optional<bool>(true));

        // With no [Defaults] audio at all, an instance that never set it stays unset for the
        // resolver to default.
        QTemporaryDir bare;
        QVERIFY(bare.isValid());
        const QString barePath = rc(bare);
        {
            QSettings s(barePath, QSettings::IniFormat);
            s.setValue("Instance-y/width", 800);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        const RemoraConfig y = loadInstance(barePath, QStringLiteral("y"));
        QCOMPARE(y.display.width, std::optional<int>(800));
        QCOMPARE(y.mirror.audio, std::optional<bool>());
    }

    void clearingShortcutModifierOverrideInheritsDefault() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        const QString sharedKey = QStringLiteral("Defaults/shortcut_mod");
        const QString instanceKey = QStringLiteral("Instance-x/shortcut_mod");
        const QString widthKey = QStringLiteral("Instance-x/width");
        const QString sharedModifier = QStringLiteral("lalt");
        const QString instanceModifier = QStringLiteral("lctrl");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(sharedKey, sharedModifier);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig c;
        c.input.shortcutMod = instanceModifier;
        c.display.width = 1024;
        saveInstance(path, name, c);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(instanceKey).toString(), instanceModifier);
            QCOMPARE(s.value(widthKey).toInt(), 1024);
        }

        RemoraConfig reloaded = loadInstance(path, name);
        QCOMPARE(reloaded.input.shortcutMod, std::optional<QString>(instanceModifier));
        reloaded.input.shortcutMod.reset();
        // A changed sibling key confirms that the second save reached the profile.
        reloaded.display.width = 1280;
        saveInstance(path, name, reloaded);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(widthKey).toInt(), 1280);
            QVERIFY(!s.contains(instanceKey));
            QCOMPARE(s.value(sharedKey).toString(), sharedModifier);
        }
        QCOMPARE(loadInstance(path, name).input.shortcutMod,
                 std::optional<QString>(sharedModifier));
    }

    void loadInstanceWithoutShortcutModifiersLeavesOptionalUnset() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(QStringLiteral("Instance-x/width"), 1024);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        const RemoraConfig loaded = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(loaded.display.width, std::optional<int>(1024));
        QVERIFY(!loaded.input.shortcutMod.has_value());
    }

    // The loader trims adb_bind and gpu_mode, so a padded value reads cleanly. QSettings quotes a
    // padded value on write and keeps the padding on read, which the first block checks: without
    // it the store's trim would have nothing to do. gpuModeFromString trims too, so a padded valid
    // mode alone cannot tell whether the store trimmed; a padded unrecognised one, kept aside for
    // preflight to quote back, can.
    void loadInstanceTrimsAdbBindAndGpuMode() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-x/adb_bind", QStringLiteral(" 127.0.0.1 "));
            s.setValue("Instance-x/gpu_mode", QStringLiteral(" host "));
            s.setValue("Instance-y/gpu_mode", QStringLiteral(" hots "));
            s.sync();
        }
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Instance-x/adb_bind").toString(), QStringLiteral(" 127.0.0.1 "));
            QCOMPARE(s.value("Instance-x/gpu_mode").toString(), QStringLiteral(" host "));
            QCOMPARE(s.value("Instance-y/gpu_mode").toString(), QStringLiteral(" hots "));
        }
        const RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.backend.adbBindAddress, std::optional<QString>(QStringLiteral("127.0.0.1")));
        QCOMPARE(c.gpu.mode, std::optional<GpuMode>(GpuMode::Host));
        QVERIFY(!c.gpu.unrecognisedMode.has_value());

        const RemoraConfig y = loadInstance(path, QStringLiteral("y"));
        QVERIFY(!y.gpu.mode.has_value());
        QCOMPARE(y.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("hots")));
    }

    void unquotedCommaGpuModeIsInvalid_data() {
        QTest::addColumn<QByteArray>("defaultsMode");
        QTest::addColumn<QByteArray>("instanceMode");
        QTest::addColumn<std::optional<GpuMode>>("expectedMode");
        QTest::addColumn<std::optional<QString>>("expectedDiagnostic");

        const QByteArray comma("host,guest");
        const std::optional<QString> invalid = QStringLiteral("host,guest");
        const std::optional<QString> noDiagnostic;
        const std::optional<GpuMode> noMode, host = GpuMode::Host, guest = GpuMode::Guest;
        QTest::newRow("instance-only") << QByteArray() << comma << noMode << invalid;
        QTest::newRow("instance-over-host") << QByteArray("host") << comma << host << invalid;
        QTest::newRow("valid-override") << comma << QByteArray("guest") << guest << noDiagnostic;
        QTest::newRow("blank-over-host") << QByteArray("host") << QByteArray("") << host << noDiagnostic;
        QTest::newRow("blank-over-invalid") << comma << QByteArray("") << noMode << invalid;
        QTest::newRow("inherited") << comma << QByteArray() << noMode << invalid;
        QTest::newRow("space-after-comma")
            << QByteArray("host, guest") << QByteArray() << noMode << invalid;
        QTest::newRow("empty-last-item")
            << QByteArray() << QByteArray("host,") << noMode
            << std::optional<QString>(QStringLiteral("host,"));
        QTest::newRow("embedded-newline")
            << QByteArray() << QByteArray("host,guest\\nextra") << noMode
            << std::optional<QString>(QStringLiteral("host,guest\nextra"));
    }

    void unquotedCommaGpuModeIsInvalid() {
        QFETCH(QByteArray, defaultsMode);
        QFETCH(QByteArray, instanceMode);
        QFETCH(std::optional<GpuMode>, expectedMode);
        QFETCH(std::optional<QString>, expectedDiagnostic);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        const QString defaultsKey = QStringLiteral("Defaults/gpu_mode");
        const QString modeKey = QStringLiteral("Instance-x/gpu_mode");
        // setValue would quote the comma. A null byte array omits the key, an empty one writes it.
        QByteArray ini;
        if (!defaultsMode.isNull()) ini += "[Defaults]\ngpu_mode=" + defaultsMode + '\n';
        ini += "[Instance-x]\nwidth=1024\n";
        if (!instanceMode.isNull()) ini += "gpu_mode=" + instanceMode + '\n';
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(file.write(ini), ini.size());
        QVERIFY(file.flush());
        file.close();

        QVariant defaults, instance;
        {
            const QSettings s(path, QSettings::IniFormat);
            defaults = s.value(defaultsKey);
            instance = s.value(modeKey);
            if (defaultsMode.contains(','))
                QCOMPARE(defaults.typeId(), QMetaType::QStringList);
            if (instanceMode.contains(','))
                QCOMPARE(instance.typeId(), QMetaType::QStringList);
            QCOMPARE(s.contains(modeKey), !instanceMode.isNull());
            if (instanceMode.isEmpty()) QVERIFY(instance.toString().isEmpty());
            QCOMPARE(s.status(), QSettings::NoError);
        }

        RemoraConfig loaded = loadInstance(path, name);
        QCOMPARE(loaded.gpu.unrecognisedMode, expectedDiagnostic);
        QCOMPARE(loaded.gpu.mode, expectedMode);
        QCOMPARE(loaded.display.width, std::optional<int>(1024));
        loaded.display.width = 1280;
        saveInstance(path, name, loaded);
        {
            const QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value(defaultsKey), defaults);
            if (expectedDiagnostic) {
                QCOMPARE(s.contains(modeKey), !instanceMode.isNull());
                QCOMPARE(s.value(modeKey), instance);
            }
            QCOMPARE(s.status(), QSettings::NoError);
        }
        const RemoraConfig reloaded = loadInstance(path, name);
        QCOMPARE(reloaded.display.width, std::optional<int>(1280));
        QCOMPARE(reloaded.gpu.unrecognisedMode, expectedDiagnostic);
        QCOMPARE(reloaded.gpu.mode, expectedMode);
    }

    void resaveInstanceGpuMode_data() {
        QTest::addColumn<QString>("defaultsMode");
        QTest::addColumn<QString>("instanceMode");
        QTest::addColumn<bool>("instanceModeValid");

        QTest::newRow("malformed-without-default")
            << QString() << QStringLiteral("hots") << false;
        QTest::newRow("malformed-with-valid-default")
            << QStringLiteral("host") << QStringLiteral("host-extra") << false;
        QTest::newRow("malformed-with-newline")
            << QStringLiteral("host") << QStringLiteral("host\nguest") << false;
        QTest::newRow("valid-with-malformed-default")
            << QStringLiteral("hots") << QStringLiteral("host") << true;
    }

    void resaveInstanceGpuMode() {
        QFETCH(QString, defaultsMode);
        QFETCH(QString, instanceMode);
        QFETCH(bool, instanceModeValid);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        const QString defaultsKey = QStringLiteral("Defaults/gpu_mode");
        const QString modeKey = QStringLiteral("Instance-x/gpu_mode");
        const QString widthKey = QStringLiteral("Instance-x/width");
        {
            QSettings s(path, QSettings::IniFormat);
            if (!defaultsMode.isNull()) s.setValue(defaultsKey, defaultsMode);
            s.setValue(modeKey, instanceMode);
            s.setValue(widthKey, 1024);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }

        const auto expectedMode = instanceModeValid || defaultsMode == QStringLiteral("host")
            ? std::optional<GpuMode>(GpuMode::Host) : std::nullopt;
        const auto expectedUnrecognised = instanceModeValid
            ? std::nullopt : std::optional<QString>(instanceMode);
        RemoraConfig loaded = loadInstance(path, name);
        QCOMPARE(loaded.gpu.mode, expectedMode);
        QCOMPARE(loaded.gpu.unrecognisedMode, expectedUnrecognised);
        QCOMPARE(loaded.display.width, std::optional<int>(1024));

        loaded.display.width = 1280;
        saveInstance(path, name, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(widthKey).toInt(), 1280);
            QVERIFY(s.contains(modeKey));
            QCOMPARE(s.value(modeKey).toString(), instanceMode);
            QCOMPARE(s.contains(defaultsKey), !defaultsMode.isNull());
            QCOMPARE(s.value(defaultsKey).toString(), defaultsMode);
        }

        RemoraConfig reloaded = loadInstance(path, name);
        QCOMPARE(reloaded.gpu.mode, expectedMode);
        QCOMPARE(reloaded.gpu.unrecognisedMode, expectedUnrecognised);
        if (instanceModeValid) return;

        reloaded.gpu.mode = GpuMode::Guest;
        reloaded.gpu.unrecognisedMode.reset();
        saveInstance(path, name, reloaded);
        {
            QSettings s(path, QSettings::IniFormat);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(modeKey).toString(), QStringLiteral("guest"));
        }
        const RemoraConfig corrected = loadInstance(path, name);
        QCOMPARE(corrected.gpu.mode, std::optional<GpuMode>(GpuMode::Guest));
        QVERIFY(!corrected.gpu.unrecognisedMode.has_value());
    }

    // A typo that lives only in [Defaults] is refused for every profile that inherits it, but
    // saving one profile must not copy it into that profile's section: [Instance-x] keeps the
    // gpu_mode it had, missing or blank, and fixing [Defaults] later fixes the profile too.
    void resaveDefaultsOnlyUnrecognisedGpuMode_data() {
        QTest::addColumn<QString>("defaultsMode");
        QTest::addColumn<bool>("instanceBlank");
        QTest::addColumn<QString>("expectedUnrecognised");

        QTest::newRow("no-instance-key") << QStringLiteral("auto") << false << QStringLiteral("auto");
        QTest::newRow("blank-instance-key") << QStringLiteral("auto") << true << QStringLiteral("auto");
        QTest::newRow("padded-default") << QStringLiteral(" hots ") << false << QStringLiteral("hots");
    }

    void resaveDefaultsOnlyUnrecognisedGpuMode() {
        QFETCH(QString, defaultsMode);
        QFETCH(bool, instanceBlank);
        QFETCH(QString, expectedUnrecognised);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("x");
        const QString defaultsKey = QStringLiteral("Defaults/gpu_mode");
        const QString modeKey = QStringLiteral("Instance-x/gpu_mode");
        const QString widthKey = QStringLiteral("Instance-x/width");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(defaultsKey, defaultsMode);
            if (instanceBlank) s.setValue(modeKey, QString());
            s.setValue(widthKey, 1024);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value(defaultsKey).toString(), defaultsMode);
            QCOMPARE(s.contains(modeKey), instanceBlank);
            QVERIFY(s.value(modeKey).toString().isEmpty());
        }

        RemoraConfig loaded = loadInstance(path, name);
        QVERIFY(!loaded.gpu.mode.has_value());
        QCOMPARE(loaded.gpu.unrecognisedMode, std::optional<QString>(expectedUnrecognised));
        QCOMPARE(loaded.display.width, std::optional<int>(1024));

        loaded.display.width = 1280;
        saveInstance(path, name, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(widthKey).toInt(), 1280);
            QCOMPARE(s.contains(modeKey), instanceBlank);
            QVERIFY(s.value(modeKey).toString().isEmpty());
            QCOMPARE(s.value(defaultsKey).toString(), defaultsMode);
        }

        RemoraConfig reloaded = loadInstance(path, name);
        QVERIFY(!reloaded.gpu.mode.has_value());
        QCOMPARE(reloaded.gpu.unrecognisedMode, std::optional<QString>(expectedUnrecognised));
        QCOMPARE(reloaded.display.width, std::optional<int>(1280));

        // Picking a mode for this profile writes it to the profile, which then overrides the
        // [Defaults] typo, and leaves [Defaults] alone.
        reloaded.gpu.mode = GpuMode::Host;
        reloaded.gpu.unrecognisedMode.reset();
        saveInstance(path, name, reloaded);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(modeKey).toString(), QStringLiteral("host"));
            QCOMPARE(s.value(defaultsKey).toString(), defaultsMode);
        }
        const RemoraConfig corrected = loadInstance(path, name);
        QCOMPARE(corrected.gpu.mode, std::optional<GpuMode>(GpuMode::Host));
        QVERIFY(!corrected.gpu.unrecognisedMode.has_value());
    }

    // The loader trims an unrecognised gpu_mode before keeping it aside, so writing that back would
    // drop the padding the user wrote. The key stays as written, and the reload still refuses it.
    // The raw value is checked first, or the comparison after the save proves nothing.
    void resavePaddedUnrecognisedGpuModeKeepsTheRawValue() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString name = QStringLiteral("y");
        const QString modeKey = QStringLiteral("Instance-y/gpu_mode");
        const QString widthKey = QStringLiteral("Instance-y/width");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(modeKey, QStringLiteral(" hots "));
            s.setValue(widthKey, 1024);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value(modeKey).toString(), QStringLiteral(" hots "));
        }

        RemoraConfig loaded = loadInstance(path, name);
        QVERIFY(!loaded.gpu.mode.has_value());
        QCOMPARE(loaded.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("hots")));

        loaded.display.width = 1280;
        saveInstance(path, name, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value(widthKey).toInt(), 1280);
            QCOMPARE(s.value(modeKey).toString(), QStringLiteral(" hots "));
            QVERIFY(!s.contains(QStringLiteral("Defaults/gpu_mode")));
        }

        const RemoraConfig reloaded = loadInstance(path, name);
        QVERIFY(!reloaded.gpu.mode.has_value());
        QCOMPARE(reloaded.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("hots")));
        QCOMPARE(reloaded.display.width, std::optional<int>(1280));
    }

    // Renaming a profile loads it and saves it under a section with no gpu_mode, from which the
    // file cannot reproduce the diagnostic. The typo is written there, so the renamed profile is
    // still refused instead of deploying as whatever [Defaults] names.
    void renamedProfileKeepsUnrecognisedGpuMode_data() {
        QTest::addColumn<QString>("defaultsMode");
        QTest::newRow("valid-default") << QStringLiteral("host");
        QTest::newRow("no-default") << QString();
        QTest::newRow("other-unrecognised-default") << QStringLiteral("auto");
    }

    void renamedProfileKeepsUnrecognisedGpuMode() {
        QFETCH(QString, defaultsMode);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            if (!defaultsMode.isNull()) s.setValue("Defaults/gpu_mode", defaultsMode);
            s.setValue("Instance-old/gpu_mode", QStringLiteral(" hots "));
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        const RemoraConfig loaded = loadInstance(path, QStringLiteral("old"));
        QCOMPARE(loaded.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("hots")));

        saveInstance(path, QStringLiteral("new"), loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.status(), QSettings::NoError);
            QCOMPARE(s.value("Instance-new/gpu_mode").toString(), QStringLiteral("hots"));
            QCOMPARE(s.value("Instance-old/gpu_mode").toString(), QStringLiteral(" hots "));
            QCOMPARE(s.contains("Defaults/gpu_mode"), !defaultsMode.isNull());
        }
        const RemoraConfig renamed = loadInstance(path, QStringLiteral("new"));
        const auto expectedMode = defaultsMode == QStringLiteral("host")
            ? std::optional<GpuMode>(GpuMode::Host) : std::nullopt;
        QCOMPARE(renamed.gpu.mode, expectedMode);
        QCOMPARE(renamed.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("hots")));
    }

    // A blank gpu_mode is no value: it neither sets a mode nor clears an unrecognised one, so a
    // blank [Instance-x] key leaves whatever [Defaults] said, valid or not. The match is exact, so
    // a capitalised "Host" is kept aside for preflight to refuse rather than read as host. Each
    // [Defaults] needs its own file; the blank keys are checked on disk first, or the case below
    // would prove nothing about a key that is present and empty.
    void blankGpuModeDoesNotResetDefaultsAndCapitalisedIsUnrecognised() {
        QTemporaryDir hostDir, autoDir, bareDir;
        QVERIFY(hostDir.isValid());
        QVERIFY(autoDir.isValid());
        QVERIFY(bareDir.isValid());
        const QString hostPath = rc(hostDir);
        const QString autoPath = rc(autoDir);
        const QString barePath = rc(bareDir);
        {
            QSettings s(hostPath, QSettings::IniFormat);
            s.setValue("Defaults/gpu_mode", QStringLiteral("host"));
            s.setValue("Instance-x/gpu_mode", QString());
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        {
            QSettings s(autoPath, QSettings::IniFormat);
            s.setValue("Defaults/gpu_mode", QStringLiteral("auto"));
            s.setValue("Instance-y/gpu_mode", QString());
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        {
            QSettings s(barePath, QSettings::IniFormat);
            s.setValue("Instance-z/gpu_mode", QStringLiteral("Host"));
            s.setValue("Instance-w/gpu_mode", QString());
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        {
            QSettings h(hostPath, QSettings::IniFormat);
            QVERIFY(h.contains("Instance-x/gpu_mode"));
            QVERIFY(h.value("Instance-x/gpu_mode").toString().isEmpty());
            QSettings a(autoPath, QSettings::IniFormat);
            QVERIFY(a.contains("Instance-y/gpu_mode"));
            QVERIFY(a.value("Instance-y/gpu_mode").toString().isEmpty());
            QSettings b(barePath, QSettings::IniFormat);
            QVERIFY(!b.contains("Defaults/gpu_mode"));
            QVERIFY(b.contains("Instance-w/gpu_mode"));
            QVERIFY(b.value("Instance-w/gpu_mode").toString().isEmpty());
            QCOMPARE(b.value("Instance-z/gpu_mode").toString(), QStringLiteral("Host"));
        }

        const RemoraConfig x = loadInstance(hostPath, QStringLiteral("x"));
        QCOMPARE(x.gpu.mode, std::optional<GpuMode>(GpuMode::Host));
        QVERIFY(!x.gpu.unrecognisedMode.has_value());

        const RemoraConfig y = loadInstance(autoPath, QStringLiteral("y"));
        QVERIFY(!y.gpu.mode.has_value());
        QCOMPARE(y.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("auto")));

        const RemoraConfig z = loadInstance(barePath, QStringLiteral("z"));
        QVERIFY(!z.gpu.mode.has_value());
        QCOMPARE(z.gpu.unrecognisedMode, std::optional<QString>(QStringLiteral("Host")));

        const RemoraConfig w = loadInstance(barePath, QStringLiteral("w"));
        QVERIFY(!w.gpu.mode.has_value());
        QVERIFY(!w.gpu.unrecognisedMode.has_value());
    }

    // A quoted, padded backend=" remote " keeps its padding through QSettings (checked first, or
    // the case below proves nothing) and must still load as remote, not fall back to local docker.
    void loadInstanceReadsPaddedRemoteBackend() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-x/backend", QStringLiteral(" remote "));
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Instance-x/backend").toString(), QStringLiteral(" remote "));
        }
        const RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.backend.backend, std::optional<Backend>(Backend::Remote));
        QVERIFY(!c.backend.retiredVmBackend);
    }

    // shortcut_mod is comma-separated alternatives, and a comma is QSettings' INI list separator:
    // a hand-written unquoted value arrives as a QStringList, whose toString() is empty — the
    // setting silently became the client default. The store must not drop what the user wrote.
    void loadInstanceJoinsHandWrittenCommaShortcutMod() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("[Instance-x]\nshortcut_mod=lctrl,lalt\n");
        }
        QCOMPARE(loadInstance(path, QStringLiteral("x")).input.shortcutMod,
                 std::optional<QString>(QStringLiteral("lctrl,lalt")));
    }

    // bd remora-82c.5 — source_patches is a pin, so the loader maps a retired key onto the entry
    // that absorbed it; the profile keeps the capability, in order, and the next save writes the
    // canonical spelling back.
    void loadInstanceCanonicalisesPinnedSourcePatches() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-x/source_patches",
                       QStringLiteral("minigbm_rendernode statusbar_clock_hide soong_gomemlimit"));
            s.sync();
        }
        const QStringList canonical{QStringLiteral("minigbm_rendernode"),
                                    QStringLiteral("statusbar_hide_list"),
                                    QStringLiteral("soong_gomemlimit")};
        const RemoraConfig c = loadInstance(path, QStringLiteral("x"));
        QCOMPARE(c.image.sourcePatches, canonical);

        saveInstance(path, QStringLiteral("x"), c);
        QSettings s(path, QSettings::IniFormat);
        s.beginGroup(QStringLiteral("Instance-x"));
        QCOMPARE(s.value("source_patches").toString(),
                 QStringLiteral("minigbm_rendernode statusbar_hide_list soong_gomemlimit"));
        QCOMPARE(loadInstance(path, QStringLiteral("x")).image.sourcePatches, canonical);
    }

    void saveImageSourcesPreservesUnknownKeysAndDeletes() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Source-mirror/enabled", true);
            s.setValue("Source-mirror/location", QStringLiteral("https://img.example"));
            s.setValue("Source-mirror/auth_token_2027", QStringLiteral("keep me"));
            s.setValue("Source-doomed/enabled", true);
            s.setValue("Source-doomed/tags", QStringLiteral("a:1"));
            // A retired built-in's leftover: enabled only, describes nothing — load drops it,
            // and the save after that load must still clean its group up (bd remora-2ylt).
            s.setValue("Source-Self-built/enabled", false);
            s.sync();
        }
        QList<ImageSource> sources = loadImageSources(path);
        QCOMPARE(sources.size(), 2);
        for (int i = 0; i < sources.size(); ++i)
            if (sources[i].name == QLatin1String("doomed")) sources.removeAt(i--);
        saveImageSources(path, sources);

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Source-mirror/auth_token_2027").toString(), QStringLiteral("keep me"));
        QCOMPARE(s.value("Source-mirror/location").toString(), QStringLiteral("https://img.example"));
        QVERIFY(!s.childGroups().contains(QStringLiteral("Source-doomed")));
        QVERIFY(!s.childGroups().contains(QStringLiteral("Source-Self-built")));
    }

    void saveEmptyImageSourcesClearsSourcesOnly() {
        // Removing the last source saves an empty list: every Source- group must go, and nothing
        // else in the file may, including a group that only looks like one ([Sources-x]).
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-p/width", 1080);
            s.setValue("Defaults/fps", 60);
            s.setValue("Deployment-d/profile", QStringLiteral("p"));
            s.setValue("Remora/active_instance", QStringLiteral("p"));
            s.setValue("Sources-x/k", QStringLiteral("v"));
            s.setValue("Source-one/enabled", true);
            s.setValue("Source-one/tags", QStringLiteral("a:1"));
            s.setValue("Source-two/enabled", false);
            s.setValue("Source-two/location", QStringLiteral("https://two.example"));
            s.sync();
        }
        QCOMPARE(loadImageSources(path).size(), 2);

        saveImageSources(path, {});

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Instance-p/width").toInt(), 1080);
        QCOMPARE(s.value("Defaults/fps").toInt(), 60);
        QCOMPARE(s.value("Deployment-d/profile").toString(), QStringLiteral("p"));
        QCOMPARE(s.value("Remora/active_instance").toString(), QStringLiteral("p"));
        QCOMPARE(s.value("Sources-x/k").toString(), QStringLiteral("v"));
        const QStringList groups = s.childGroups();
        for (const QString &g : groups)
            QVERIFY2(!g.startsWith(QLatin1String("Source-")), qPrintable(g));
        QVERIFY(groups.contains(QStringLiteral("Sources-x")));
        QVERIFY(loadImageSources(path).isEmpty());
    }

    void imageSourcesRoundTripFields() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        ImageSource a;
        a.name = QStringLiteral("a");
        a.enabled = false;
        a.tags = {QStringLiteral("x:1"), QStringLiteral("y:2")};
        a.location = QStringLiteral("https://img.example");
        ImageSource b;
        b.name = QStringLiteral("b");
        b.enabled = true;
        b.tags = {QStringLiteral("z:3")};
        saveImageSources(path, {a, b});
        {
            QSettings s(path, QSettings::IniFormat);
            QVERIFY(s.contains(QStringLiteral("Source-a/location")));
            QVERIFY(!s.contains(QStringLiteral("Source-b/location")));
            // Hand-planted, as an older or hand-edited remorarc would have them: no enabled key.
            s.setValue("Source-c/tags", QStringLiteral("t:1"));
            s.setValue("Source-d/location", QStringLiteral("  https://pad.example  "));
            s.sync();
        }

        QHash<QString, ImageSource> byName;
        for (const ImageSource &src : loadImageSources(path)) byName.insert(src.name, src);
        QCOMPARE(byName.size(), 4);
        QVERIFY(byName.contains(QStringLiteral("a")));
        QCOMPARE(byName[QStringLiteral("a")].enabled, false);
        QCOMPARE(byName[QStringLiteral("a")].tags, a.tags);
        QCOMPARE(byName[QStringLiteral("a")].location, a.location);
        QVERIFY(byName.contains(QStringLiteral("b")));
        QCOMPARE(byName[QStringLiteral("b")].enabled, true);
        QCOMPARE(byName[QStringLiteral("b")].tags, b.tags);
        QVERIFY(byName[QStringLiteral("b")].location.isEmpty());
        QVERIFY(byName.contains(QStringLiteral("c")));
        QCOMPARE(byName[QStringLiteral("c")].enabled, true);
        QCOMPARE(byName[QStringLiteral("c")].tags, QStringList{QStringLiteral("t:1")});
        QVERIFY(byName.contains(QStringLiteral("d")));
        QCOMPARE(byName[QStringLiteral("d")].enabled, true);
        QCOMPARE(byName[QStringLiteral("d")].location, QStringLiteral("https://pad.example"));
    }

    void imageSourcesHandEditedTagSpacingNormalises() {
        // A hand-edited tags= with leading, trailing and doubled spaces must load without blank
        // tags (they would show up as empty pinned tags) and resave single-spaced.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString spaced = QStringLiteral("  x:1   y:2 ");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Source-t/tags", spaced);
            s.sync();
        }
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Source-t/tags").toString(), spaced);
        }

        const QList<ImageSource> loaded = loadImageSources(path);
        QCOMPARE(loaded.size(), 1);
        QCOMPARE(loaded[0].name, QStringLiteral("t"));
        QCOMPARE(loaded[0].tags, (QStringList{QStringLiteral("x:1"), QStringLiteral("y:2")}));

        saveImageSources(path, loaded);

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Source-t/tags").toString(), QStringLiteral("x:1 y:2"));
    }

    void imageSourcesEditOneKeepsNamesDistinct() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        ImageSource alpha;
        alpha.name = QStringLiteral("alpha");
        alpha.enabled = true;
        alpha.tags = {QStringLiteral("x:1")};
        ImageSource beta;
        beta.name = QStringLiteral("beta");
        beta.enabled = true;
        beta.tags = {QStringLiteral("y:2")};
        beta.location = QStringLiteral("https://beta.example");
        saveImageSources(path, {alpha, beta});

        // Edit one of two existing sources and save the loaded list back over them.
        QList<ImageSource> loaded = loadImageSources(path);
        auto it = std::find_if(loaded.begin(), loaded.end(), [](const ImageSource &src) {
            return src.name == QLatin1String("alpha");
        });
        QVERIFY(it != loaded.end());
        it->tags = {QStringLiteral("x:9")};
        saveImageSources(path, loaded);

        const QList<ImageSource> reloaded = loadImageSources(path);
        QCOMPARE(reloaded.size(), 2);
        QHash<QString, ImageSource> byName;
        for (const ImageSource &src : reloaded) byName.insert(src.name, src);
        QCOMPARE(byName.size(), 2);
        QVERIFY(byName.contains(QStringLiteral("alpha")));
        QVERIFY(byName.contains(QStringLiteral("beta")));
        QCOMPARE(byName[QStringLiteral("alpha")].tags, QStringList{QStringLiteral("x:9")});
        QCOMPARE(byName[QStringLiteral("beta")].tags, QStringList{QStringLiteral("y:2")});
        QCOMPARE(byName[QStringLiteral("beta")].location, QStringLiteral("https://beta.example"));
        QCOMPARE(byName[QStringLiteral("beta")].enabled, true);

        QSettings s(path, QSettings::IniFormat);
        QStringList groups = s.childGroups();
        std::sort(groups.begin(), groups.end());
        QCOMPARE(groups, (QStringList{QStringLiteral("Source-alpha"), QStringLiteral("Source-beta")}));
    }

    void imageSourcesClearedLocationIsRemovedOnResave() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        ImageSource inert;
        inert.name = QStringLiteral("inert");
        inert.enabled = true;
        inert.tags = {QStringLiteral("t:1")};
        inert.location = QStringLiteral("https://inert.example");
        saveImageSources(path, {inert});
        {
            QSettings s(path, QSettings::IniFormat);
            QVERIFY(s.contains(QStringLiteral("Source-inert/location")));
        }

        // Clear the location in the loaded list and save it back over the same file: the old key
        // must go, or the next load would bring the cleared location back.
        QList<ImageSource> loaded = loadImageSources(path);
        auto it = std::find_if(loaded.begin(), loaded.end(), [](const ImageSource &src) {
            return src.name == QLatin1String("inert");
        });
        QVERIFY(it != loaded.end());
        it->location.clear();
        saveImageSources(path, loaded);

        const QList<ImageSource> reloaded = loadImageSources(path);
        QCOMPARE(reloaded.size(), 1);
        QCOMPARE(reloaded.first().name, QStringLiteral("inert"));
        QCOMPARE(reloaded.first().tags, QStringList{QStringLiteral("t:1")});
        QCOMPARE(reloaded.first().enabled, true);
        QVERIFY(reloaded.first().location.isEmpty());

        QSettings s(path, QSettings::IniFormat);
        QVERIFY(!s.contains(QStringLiteral("Source-inert/location")));
        QCOMPARE(s.childGroups(), QStringList{QStringLiteral("Source-inert")});
    }

    void imageSourcesLocationOnlySurvivesSaveAndReload() {
        // A mirror is a location and no tags, and save writes it with tags= empty. Load must keep
        // it as a source that describes something, through a save of the loaded list as well.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString location = QStringLiteral("https://m.example");
        ImageSource mirror;
        mirror.name = QStringLiteral("mirror");
        mirror.enabled = false;
        mirror.location = location;
        QVERIFY(mirror.tags.isEmpty());
        saveImageSources(path, {mirror});
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.childGroups(), QStringList{QStringLiteral("Source-mirror")});
            QVERIFY(s.contains(QStringLiteral("Source-mirror/tags")));
            QVERIFY(s.value("Source-mirror/tags").toString().isEmpty());
            QCOMPARE(s.value("Source-mirror/location").toString(), location);
        }

        const QList<ImageSource> loaded = loadImageSources(path);
        QCOMPARE(loaded.size(), 1);
        QCOMPARE(loaded.first().name, QStringLiteral("mirror"));
        QVERIFY(loaded.first().tags.isEmpty());
        QCOMPARE(loaded.first().location, location);
        QCOMPARE(loaded.first().enabled, false);

        saveImageSources(path, loaded);
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.childGroups(), QStringList{QStringLiteral("Source-mirror")});
            QVERIFY(s.value("Source-mirror/tags").toString().isEmpty());
            QCOMPARE(s.value("Source-mirror/location").toString(), location);
        }

        const QList<ImageSource> reloaded = loadImageSources(path);
        QCOMPARE(reloaded.size(), 1);
        QCOMPARE(reloaded.first().name, QStringLiteral("mirror"));
        QVERIFY(reloaded.first().tags.isEmpty());
        QCOMPARE(reloaded.first().location, location);
        QCOMPARE(reloaded.first().enabled, false);
    }

    void imageSourceNamesRoundTripAndRemoveExactMatch() {
        // Names are typed freely and the INI backend escapes group names: a space, non-ASCII, '%',
        // '=' and ';' must come back unchanged, and removing "a" must not touch its prefix "ab".
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QHash<QString, QString> tagOf{
            {QStringLiteral("my mirror"), QStringLiteral("t:space")},
            {QString::fromUtf8("caf\xc3\xa9"), QStringLiteral("t:accent")},
            {QStringLiteral("50%"), QStringLiteral("t:percent")},
            {QStringLiteral("k=v;x"), QStringLiteral("t:separators")},
            {QStringLiteral("a"), QStringLiteral("t:short")},
            {QStringLiteral("ab"), QStringLiteral("t:prefixed")},
        };
        QList<ImageSource> sources;
        for (auto it = tagOf.cbegin(); it != tagOf.cend(); ++it) {
            ImageSource src;
            src.name = it.key();
            src.enabled = true;
            src.tags = {it.value()};
            sources << src;
        }
        saveImageSources(path, sources);

        QList<ImageSource> loaded = loadImageSources(path);
        QCOMPARE(loaded.size(), 6);
        QHash<QString, QStringList> loadedTags;
        for (const ImageSource &src : loaded) loadedTags.insert(src.name, src.tags);
        QCOMPARE(loadedTags.size(), 6);
        for (auto it = tagOf.cbegin(); it != tagOf.cend(); ++it) {
            QVERIFY2(loadedTags.contains(it.key()), qPrintable(it.key()));
            QCOMPARE(loadedTags[it.key()], QStringList{it.value()});
        }

        // Remove only "a" and save the rest back over the same file.
        const qsizetype removed = loaded.removeIf([](const ImageSource &src) {
            return src.name == QLatin1String("a");
        });
        QCOMPARE(removed, qsizetype(1));
        saveImageSources(path, loaded);

        QHash<QString, QStringList> reloadedTags;
        const QList<ImageSource> reloaded = loadImageSources(path);
        QCOMPARE(reloaded.size(), 5);
        for (const ImageSource &src : reloaded) {
            QVERIFY(src.enabled);
            reloadedTags.insert(src.name, src.tags);
        }
        QCOMPARE(reloadedTags.size(), 5);
        QVERIFY(!reloadedTags.contains(QStringLiteral("a")));
        for (auto it = tagOf.cbegin(); it != tagOf.cend(); ++it) {
            if (it.key() == QLatin1String("a")) continue;
            QVERIFY2(reloadedTags.contains(it.key()), qPrintable(it.key()));
            QCOMPARE(reloadedTags[it.key()], QStringList{it.value()});
        }

        QSettings s(path, QSettings::IniFormat);
        const QStringList groups = s.childGroups();
        QVERIFY(!groups.contains(QStringLiteral("Source-a")));
        QVERIFY(groups.contains(QStringLiteral("Source-ab")));
        QCOMPARE(groups.size(), 5);
    }

    void saveDeploymentsPreservesUnknownKeysAndDeletes() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Deployment-a/profile", QStringLiteral("p"));
            s.setValue("Deployment-a/pinned_gpu_2027", QStringLiteral("keep me"));
            s.setValue("Deployment-b/profile", QStringLiteral("q"));
            s.sync();
        }
        QList<Deployment> deps = loadDeployments(path);
        QCOMPARE(deps.size(), 2);
        for (int i = 0; i < deps.size(); ++i)
            if (deps[i].name == QLatin1String("b")) deps.removeAt(i--);
        saveDeployments(path, deps);

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Deployment-a/pinned_gpu_2027").toString(), QStringLiteral("keep me"));
        QCOMPARE(s.value("Deployment-a/profile").toString(), QStringLiteral("p"));
        QVERIFY(!s.childGroups().contains(QStringLiteral("Deployment-b")));
    }

    // An explicit save — even of nothing — marks the list initialised, so a user who deleted
    // every runner is not re-seeded. Host and image are optional: a blank one is removed from the
    // file, not written as an empty value that a reader could mistake for an override.
    void saveDeploymentsFlagsEmptySaveAndRoundTripsHostImage() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        saveDeployments(path, {});
        {
            QSettings s(path, QSettings::IniFormat);
            QCOMPARE(s.value("Remora/deployments_initialized").toBool(), true);
        }
        QVERIFY(loadDeployments(path).isEmpty());

        Deployment d;
        d.name = QStringLiteral("a");
        d.profile = QStringLiteral("p");
        d.host = QStringLiteral("h");
        d.image = QStringLiteral("i");
        saveDeployments(path, {d});
        QList<Deployment> deps = loadDeployments(path);
        QCOMPARE(deps.size(), 1);
        QCOMPARE(deps[0].name, QStringLiteral("a"));
        QCOMPARE(deps[0].profile, QStringLiteral("p"));
        QCOMPARE(deps[0].host, QStringLiteral("h"));
        QCOMPARE(deps[0].image, QStringLiteral("i"));

        d.host.clear();
        d.image.clear();
        saveDeployments(path, {d});
        QSettings s(path, QSettings::IniFormat);
        QVERIFY(!s.contains(QStringLiteral("Deployment-a/host")));
        QVERIFY(!s.contains(QStringLiteral("Deployment-a/image")));
        QCOMPARE(s.value("Deployment-a/profile").toString(), QStringLiteral("p"));
        s.beginGroup(QStringLiteral("Deployment-a"));
        QCOMPARE(s.childKeys(), QStringList{QStringLiteral("profile")});
        s.endGroup();
        QCOMPARE(s.value("Remora/deployments_initialized").toBool(), true);
    }

    void deploymentNamesRoundTripAndRemoveExactMatch() {
        // Run-dialog names are typed freely and the INI backend escapes group names: a space,
        // non-ASCII, '%', '=' and ';' must come back unchanged, with their own profile, host and
        // image, and removing "a" must not touch its prefix "ab".
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        struct Fields { QString profile, host, image; };
        const QHash<QString, Fields> fieldsOf{
            {QStringLiteral("my runner"),
             {QStringLiteral("p-space"), QStringLiteral("h-space"), QStringLiteral("i-space")}},
            {QString::fromUtf8("caf\xc3\xa9"),
             {QStringLiteral("p-accent"), QStringLiteral("h-accent"), QStringLiteral("i-accent")}},
            {QStringLiteral("50%"),
             {QStringLiteral("p-percent"), QStringLiteral("h-percent"), QStringLiteral("i-percent")}},
            {QStringLiteral("k=v;x"),
             {QStringLiteral("p-separators"), QStringLiteral("h-separators"),
              QStringLiteral("i-separators")}},
            {QStringLiteral("a"),
             {QStringLiteral("p-short"), QStringLiteral("h-short"), QStringLiteral("i-short")}},
            {QStringLiteral("ab"),
             {QStringLiteral("p-prefixed"), QStringLiteral("h-prefixed"), QStringLiteral("i-prefixed")}},
        };
        QList<Deployment> deps;
        for (auto it = fieldsOf.cbegin(); it != fieldsOf.cend(); ++it) {
            Deployment d;
            d.name = it.key();
            d.profile = it.value().profile;
            d.host = it.value().host;
            d.image = it.value().image;
            deps << d;
        }
        saveDeployments(path, deps);

        const auto checkLoaded = [&](const QList<Deployment> &got, const QString &skip) {
            QHash<QString, Deployment> byName;
            for (const Deployment &d : got) byName.insert(d.name, d);
            QCOMPARE(byName.size(), got.size());
            for (auto it = fieldsOf.cbegin(); it != fieldsOf.cend(); ++it) {
                if (it.key() == skip) {
                    QVERIFY2(!byName.contains(it.key()), qPrintable(it.key()));
                    continue;
                }
                QVERIFY2(byName.contains(it.key()), qPrintable(it.key()));
                const Deployment &d = byName[it.key()];
                QCOMPARE(d.name, it.key());
                QCOMPARE(d.profile, it.value().profile);
                QCOMPARE(d.host, it.value().host);
                QCOMPARE(d.image, it.value().image);
            }
        };

        QList<Deployment> loaded = loadDeployments(path);
        QCOMPARE(loaded.size(), 6);
        checkLoaded(loaded, QString());
        if (QTest::currentTestFailed()) return;

        // Remove only "a" and save the rest back over the same file.
        const qsizetype removed = loaded.removeIf([](const Deployment &d) {
            return d.name == QLatin1String("a");
        });
        QCOMPARE(removed, qsizetype(1));
        saveDeployments(path, loaded);

        const QList<Deployment> reloaded = loadDeployments(path);
        QCOMPARE(reloaded.size(), 5);
        checkLoaded(reloaded, QStringLiteral("a"));
        if (QTest::currentTestFailed()) return;

        // The file holds the Remora group (the initialised flag) and one group per kept runner.
        QSettings s(path, QSettings::IniFormat);
        QStringList groups = s.childGroups();
        QVERIFY(!groups.contains(QStringLiteral("Deployment-a")));
        QVERIFY(groups.contains(QStringLiteral("Deployment-ab")));
        QCOMPARE(groups.size(), 6);
        QStringList expected{QStringLiteral("Remora")};
        for (auto it = fieldsOf.cbegin(); it != fieldsOf.cend(); ++it)
            if (it.key() != QLatin1String("a")) expected << QStringLiteral("Deployment-") + it.key();
        groups.sort();
        expected.sort();
        QCOMPARE(groups, expected);
    }

    // The Run table is seeded from listInstances, so every other section sharing the file must
    // stay out of it: a filter regression would offer Defaults or a deployment as a profile.
    void listInstancesReturnsOnlyProfilesSorted() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-b/width", 800);
            s.setValue("Remora/active_instance", QStringLiteral("b"));
            s.setValue("Source-s/enabled", true);
            s.setValue("Instance-a/width", 1024);
            s.setValue("Deployment-d/profile", QStringLiteral("a"));
            s.setValue("Defaults/fps", 60);
            s.sync();
        }
        QCOMPARE(listInstances(path), (QStringList{QStringLiteral("a"), QStringLiteral("b")}));
    }

    void listInstancesSortsNumberedNamesLexicographically() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-studio2/width", 800);
            s.setValue("Instance-studio10/width", 1024);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        QCOMPARE(listInstances(path),
                 (QStringList{QStringLiteral("studio10"), QStringLiteral("studio2")}));
    }

    // A first-run or profile-less file must give an empty Run list: the deployment dialog refuses
    // an empty list and the first-profile fallback takes value(0), so a phantom entry (another
    // section, or the dangling active_instance name) would be offered and could not be loaded.
    void listInstancesIsEmptyWithoutProfiles() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        QCOMPARE(listInstances(path), QStringList{});
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Remora/active_instance", QStringLiteral("b"));
            s.setValue("Defaults/fps", 60);
            s.setValue("Deployment-d/profile", QStringLiteral("a"));
            s.setValue("Source-s/enabled", true);
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        QVERIFY(QFileInfo::exists(path));
        QCOMPARE(listInstances(path), QStringList{});
    }

    // The Run table and every command that takes a profile name use the listed name as typed: a
    // spaced, mixed-case name must come back verbatim (not lower-cased, not in an escaped section
    // form) and load only its own values, not a neighbour's.
    void spacedMixedCaseProfileNameRoundTripsVerbatim() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        RemoraConfig tablet;
        tablet.display.width = 1280;
        saveInstance(path, QStringLiteral("My Tablet"), tablet);
        RemoraConfig phone;
        phone.display.width = 720;
        saveInstance(path, QStringLiteral("Phone"), phone);

        QCOMPARE(listInstances(path),
                 (QStringList{QStringLiteral("My Tablet"), QStringLiteral("Phone")}));
        QCOMPARE(loadInstance(path, QStringLiteral("My Tablet")).display.width,
                 std::optional<int>(1280));
        QCOMPARE(loadInstance(path, QStringLiteral("Phone")).display.width,
                 std::optional<int>(720));

        setActiveInstance(path, QStringLiteral("My Tablet"));
        QCOMPARE(activeInstance(path), QStringLiteral("My Tablet"));
    }

    void activeInstanceFallsBackWhenUnset() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        QCOMPARE(activeInstance(path), QStringLiteral("default"));
        QCOMPARE(activeInstance(path, QStringLiteral("other")), QStringLiteral("other"));

        // A top-level key lands in QSettings' reserved [General] section; it is not the setting.
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("active_instance", QStringLiteral("c"));
            s.sync();
        }
        QCOMPARE(activeInstance(path), QStringLiteral("default"));
    }

    // The selection lives in [Remora], not [General]: QSettings reserves [General] for top-level
    // keys, so a hand-written [General] group would never be read back.
    void setActiveInstanceRoundTripsThroughRemoraGroup() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        setActiveInstance(path, QStringLiteral("b"));
        QCOMPARE(activeInstance(path), QStringLiteral("b"));

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Remora/active_instance").toString(), QStringLiteral("b"));
        QVERIFY(!s.contains(QStringLiteral("active_instance")));
        QCOMPARE(s.childGroups(), QStringList{QStringLiteral("Remora")});
    }

    // Switching profiles rewrites the one selection key and leaves the saved profiles alone.
    void setActiveInstanceSwitchesBetweenSavedProfiles() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-a/width", 1024);
            s.setValue("Instance-a/fps", 30);
            s.setValue("Instance-b/width", 800);
            s.setValue("Instance-b/fps", 60);
            s.sync();
        }
        setActiveInstance(path, QStringLiteral("a"));
        QCOMPARE(activeInstance(path), QStringLiteral("a"));
        setActiveInstance(path, QStringLiteral("b"));

        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(activeInstance(path), QStringLiteral("b"));
        QCOMPARE(s.value("Remora/active_instance").toString(), QStringLiteral("b"));
        QCOMPARE(s.value("Instance-a/width").toInt(), 1024);
        QCOMPARE(s.value("Instance-a/fps").toInt(), 30);
        QCOMPARE(s.value("Instance-b/width").toInt(), 800);
        QCOMPARE(s.value("Instance-b/fps").toInt(), 60);
        QStringList groups = s.childGroups();
        groups.sort();
        QCOMPARE(groups, (QStringList{QStringLiteral("Instance-a"), QStringLiteral("Instance-b"),
                                      QStringLiteral("Remora")}));
        QVERIFY(!s.contains(QStringLiteral("active_instance")));
    }

    void renameRefusesExistingProfile() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString a = QStringLiteral("a"), b = QStringLiteral("b"), bb = QStringLiteral("bb");
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-a/width", 720);
            s.setValue("Instance-a/container_name", QStringLiteral("pinned"));
            s.setValue("Instance-a/future/option", QStringLiteral("one\ntwo"));
            s.setValue("Instance-b/width", 1024);
            s.setValue("Instance-b/from_the_future", QStringLiteral("keep me"));
            s.setValue("Defaults/fps", 60);
            s.setValue("Remora/active_instance", a);
            s.setValue("Remora/other", QStringLiteral("untouched"));
            s.sync();
            QCOMPARE(s.status(), QSettings::NoError);
        }
        const QByteArray before = read(path);
        QVERIFY(!before.isEmpty());
        QStringList calls;
        const auto removeMenu = [&](const QString &name) {
            calls << name;
            QCOMPARE(read(path), before);
            QCOMPARE(listInstances(path), (QStringList{a, b}));
        };
        const ProfileRenameResult refused = renameProfile(path, a, b, removeMenu);
        QVERIFY(!refused.ok);
        QVERIFY2(refused.error.contains(QStringLiteral("'b' already exists")),
                 qPrintable(refused.error));
        QVERIFY(calls.isEmpty());
        QCOMPARE(read(path), before);
        QCOMPARE(activeInstance(path), a);

        const ProfileRenameResult renamed = renameProfile(path, a, bb, removeMenu);
        QVERIFY2(renamed.ok, qPrintable(renamed.error));
        QVERIFY(renamed.error.isEmpty());
        QCOMPARE(calls, QStringList{a});
        QCOMPARE(listInstances(path), (QStringList{b, bb}));
        QCOMPARE(activeInstance(path), bb);
        QVERIFY(read(path).contains("[Instance-bb]"));
        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Instance-bb/width").toInt(), 720);
        QCOMPARE(s.value("Instance-bb/container_name").toString(), QStringLiteral("pinned"));
        QCOMPARE(s.value("Instance-bb/future/option").toString(), QStringLiteral("one\ntwo"));
        QVERIFY(!s.contains("Instance-bb/fps"));
        QCOMPARE(s.value("Defaults/fps").toInt(), 60);
        QCOMPARE(s.value("Remora/other").toString(), QStringLiteral("untouched"));
        s.beginGroup(QStringLiteral("Instance-b"));
        QCOMPARE(s.allKeys(),
                 (QStringList{QStringLiteral("from_the_future"), QStringLiteral("width")}));
        QCOMPARE(s.value("width").toInt(), 1024);
        QCOMPARE(s.value("from_the_future").toString(), QStringLiteral("keep me"));
    }

    void renameRefusesInvalidNames_data() {
        QTest::addColumn<QString>("source");
        QTest::addColumn<QString>("destination");
        QTest::newRow("missing source") << QStringLiteral("aa") << QStringLiteral("new");
        QTest::newRow("empty source") << QString() << QStringLiteral("new");
        QTest::newRow("same name") << QStringLiteral("a") << QStringLiteral("a");
        QTest::newRow("empty destination") << QStringLiteral("a") << QString();
        QTest::newRow("blank destination") << QStringLiteral("a") << QStringLiteral("  ");
        QTest::newRow("trailing separator") << QStringLiteral("a") << QStringLiteral("b/");
        QTest::newRow("nested group") << QStringLiteral("a") << QStringLiteral("a/new");
        QTest::newRow("unknown keys only") << QStringLiteral("a") << QStringLiteral("b");
    }

    void renameRefusesInvalidNames() {
        QFETCH(QString, source);
        QFETCH(QString, destination);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QByteArray before = "[Instance-a]\nwidth=720\n\n[Instance-b]\nfuture_key=\n";
        write(path, before);
        expectRenameRefused(path, source, destination);
        QCOMPARE(read(path), before);
    }

    void renameRespectsIniCaseSensitivity() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QByteArray before = "[Instance-a]\nwidth=720\n[Instance-b]\nwidth=800\n";
        write(path, before);
        const bool alias = QSettings(path, QSettings::IniFormat).contains("Instance-B/width");
        bool called = false;
        const auto result = renameProfile(path, QStringLiteral("a"), QStringLiteral("B"),
                                          [&](const QString &) { called = true; });
        QCOMPARE(result.ok, !alias);
        QCOMPARE(called, !alias);
        if (alias) {
            QVERIFY(!result.error.isEmpty());
            QCOMPARE(read(path), before);
        } else {
            QCOMPARE(loadInstance(path, QStringLiteral("B")).display.width, std::optional<int>(720));
            QCOMPARE(loadInstance(path, QStringLiteral("b")).display.width, std::optional<int>(800));
        }
    }

    void renameRefusesUnavailableStore_data() {
        QTest::addColumn<bool>("directory");
        QTest::addColumn<QByteArray>("contents");
        QTest::newRow("missing") << false << QByteArray();
        QTest::newRow("empty") << false << QByteArray("");
        QTest::newRow("malformed") << false << QByteArray("[Instance-a]\nwidth=720\n[broken\n");
        QTest::newRow("directory") << true << QByteArray();
    }

    void renameRefusesUnavailableStore() {
        QFETCH(bool, directory);
        QFETCH(QByteArray, contents);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        if (directory) {
            QVERIFY(QDir().mkdir(path));
        } else if (!contents.isNull()) {
            write(path, contents);
        }
        expectRenameRefused(path, QStringLiteral("a"), QStringLiteral("b"));
        if (directory) {
            QVERIFY(QFileInfo(path).isDir());
        } else {
            QCOMPARE(QFileInfo::exists(path), !contents.isNull());
            QCOMPARE(read(path), contents);
        }
    }

    void renameRefusesSettingsLinkInSharedDirectory() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QByteArray before = "[Instance-a]\nwidth=720\n";
        write(path, before);
        const QString shared = dir.filePath(QStringLiteral("shared"));
        QVERIFY(QDir().mkdir(shared));
        QVERIFY(QFile::setPermissions(shared, QFileInfo(shared).permissions() | QFile::WriteGroup));
        const QString link = shared + QStringLiteral("/settings.lnk");
        QVERIFY(QFile::link(path, link));
        expectRenameRefused(link, QStringLiteral("a"), QStringLiteral("b"));
        QCOMPARE(read(path), before);
    }

    void renameInactiveProfileKeepsSelectionAndContainer() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        write(path, "[Instance-a]\nwidth=720\n[Instance-b]\nwidth=800\n[Remora]\nactive_instance=b\n");
        const QString oldName = QStringLiteral("a"), newName = QStringLiteral("My Tablet");
        const auto container = loadInstance(path, oldName).backend.containerName;
        const auto result = renameProfile(path, oldName, newName, {});
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(activeInstance(path), QStringLiteral("b"));
        QCOMPARE(loadInstance(path, newName).backend.containerName, container);
        QCOMPARE(loadInstance(path, newName).display.width, std::optional<int>(720));
    }

    void renameMovesImplicitDefaultSelection() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        write(path, "[Instance-default]\nwidth=720\n[Defaults]\ncontainer_name=inherited\n");
        const auto result = renameProfile(path, QStringLiteral("default"), QStringLiteral("new"), {});
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(activeInstance(path), QStringLiteral("new"));
        QSettings s(path, QSettings::IniFormat);
        QVERIFY(!s.contains("Instance-new/container_name"));
        QCOMPARE(s.value("Defaults/container_name").toString(), QStringLiteral("inherited"));
    }

    void renameReportsFailedWrite() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString backup = dir.filePath(QStringLiteral("original"));
        const QByteArray before = "[Instance-a]\nwidth=720\n";
        write(path, before);
        // Make the destination unwritable after validation, even for a privileged test process.
        const auto result = renameProfile(path, QStringLiteral("a"), QStringLiteral("b"),
                                          [&](const QString &) {
            QVERIFY(QFile::rename(path, backup));
            QVERIFY(QDir().mkdir(path));
        });
        QVERIFY(!result.ok);
        QVERIFY(!result.error.isEmpty());
        QCOMPARE(read(backup), before);
        QVERIFY(QFileInfo(path).isDir());
    }

    void deleteInstanceRemovesOnlyItsOwnGroup() {
        QTemporaryDir dir;
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-a/width", 1024);
            s.setValue("Instance-a/fps", 30);
            s.setValue("Instance-b/width", 800);
            s.setValue("Instance-b/from_the_future", QStringLiteral("keep me"));
            s.setValue("Defaults/fps", 60);
            s.sync();
        }
        QVERIFY(deleteInstance(path, QStringLiteral("a")));

        QCOMPARE(listInstances(path), QStringList{QStringLiteral("b")});
        QSettings s(path, QSettings::IniFormat);
        QVERIFY(!s.childGroups().contains(QStringLiteral("Instance-a")));
        QVERIFY(!s.contains(QStringLiteral("Instance-a/width")));
        QCOMPARE(s.value("Instance-b/width").toInt(), 800);
        QCOMPARE(s.value("Instance-b/from_the_future").toString(), QStringLiteral("keep me"));
        QCOMPARE(s.value("Defaults/fps").toInt(), 60);
        s.beginGroup(QStringLiteral("Instance-b"));
        QCOMPARE(s.childKeys().size(), 2);
        s.endGroup();
        s.beginGroup(QStringLiteral("Defaults"));
        QCOMPARE(s.childKeys(), QStringList{QStringLiteral("fps")});
    }

    void deleteInstanceReportsFailedSync() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        // The file itself fits, but QSettings cannot append ".lock" to a 255-byte filename.
        const QString path = dir.filePath(QString(255, QLatin1Char('s')));
        const QByteArray before = "[Instance-p]\nwidth=720\n";
        write(path, before);
        QCOMPARE(listInstances(path), QStringList{QStringLiteral("p")});
        QVERIFY(!deleteInstance(path, QStringLiteral("p")));
        QCOMPARE(read(path), before);
    }

    // ─── service --remove: the unit-removal adapter against a fake manager ───

    // bd remora-7oih.2 — no systemctl at all: a Windows client, or a Linux without systemd. Every
    // call used to fail, the state read "unknown", and the unit was kept — so Delete profile could
    // never delete a profile there. Nothing can have loaded a unit without a manager: ask once,
    // delete whatever unit files exist, skip the reload, and succeed.
    void removeWithNoServiceManagerDeletesTheFiles() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-p.service"), "[Unit]\n");
        write(unitDir + QStringLiteral("/remora-updater-p.service.d/override.conf"), "o\n");
        write(unitDir + QStringLiteral("/remora-other.service"), "keep\n");
        FakeManager m;
        m.noManager = true;
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("p"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join(QLatin1Char('\n'))));
        QVERIFY(r.noServiceManager);
        QCOMPARE(m.calls.size(), 1);  // the first disable said it all
        QVERIFY(!m.ran(QStringLiteral("daemon-reload"), {}));
        QVERIFY(!QFileInfo::exists(unitDir + QStringLiteral("/remora-p.service")));
        QVERIFY(!QFileInfo::exists(unitDir + QStringLiteral("/remora-updater-p.service.d")));
        QCOMPARE(read(unitDir + QStringLiteral("/remora-other.service")), QByteArray("keep\n"));
        QCOMPARE(r.removed.size(), 2);
        // and on a machine that never had a unit, nothing is created where none was
        QTemporaryDir empty;
        const QString none = empty.filePath(QStringLiteral("systemd/user"));
        QVERIFY(removeServiceUnits(none, QStringLiteral("p"), m.runner()).ok);
        QVERIFY(!QFileInfo::exists(none));
    }

    // …which is what makes the workspace's Delete profile work there.
    void deleteProfileWithNoServiceManager() {
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        seedProfiles(path, unitDir);
        FakeManager m;
        m.noManager = true;
        int hooks = 0;
        const ProfileDeletionResult r = deleteProfileAndServices(
            path, unitDir, QStringLiteral("p"), m.runner(), [&](const QString &) { ++hooks; });
        QVERIFY2(r.deleted, qPrintable(r.error));
        QCOMPARE(hooks, 1);
        QCOMPARE(listInstances(path), QStringList{QStringLiteral("other")});
        expectUnrelatedIntact(path, unitDir);
    }

    // The named regression: the .service file is gone, its drop-in remains, and the manager still
    // has the unit loaded and running. Its disable and stop fail; a successful reload must not
    // turn that into success, and the drop-in must survive untouched.
    void removeKeepsDropInOfRunningOrphanThatCannotStop() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-gone.service.d/override.conf"),
              "[Service]\nEnvironment=X=1\n");
        FakeManager m;
        m.units[QStringLiteral("remora-gone.service")] = {QStringLiteral("not-found"),
                                                          QStringLiteral("active"), 1, 1};
        m.units[QStringLiteral("remora-gone.service")].stopErr =
            QStringLiteral("Failed to stop remora-gone.service: Access denied");
        m.restAbsent();
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY(!r.ok);
        QCOMPARE(read(unitDir + QStringLiteral("/remora-gone.service.d/override.conf")),
                 QByteArray("[Service]\nEnvironment=X=1\n"));
        QCOMPARE(r.errors.size(), 1);
        QVERIFY(r.errors[0].startsWith(QStringLiteral("remora-gone.service: ")));
        QVERIFY(r.errors[0].contains(QStringLiteral("Access denied")));
        QVERIFY(r.errors[0].contains(QStringLiteral("ActiveState=active")));
        QVERIFY(m.ran(QStringLiteral("daemon-reload"), {}));
        QVERIFY(m.ran(QStringLiteral("stop"), QStringLiteral("remora-gone.service")));
    }

    // Same missing file, but the manager has the unit LOADED (its file lives elsewhere, or the
    // reload has not happened): disable fails, and nothing about the local tree excuses it.
    void removeKeepsDropInOfLoadedOrphan() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-gone.service.d/override.conf"), "keep\n");
        FakeManager m;
        m.restAbsent();
        m.units[QStringLiteral("remora-gone.service")] = {QStringLiteral("loaded"),
                                                          QStringLiteral("active"), 1, 0};
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY(!r.ok);
        QCOMPARE(read(unitDir + QStringLiteral("/remora-gone.service.d/override.conf")),
                 QByteArray("keep\n"));
        QVERIFY(r.errors.join('\n').contains(QStringLiteral("LoadState=loaded")));
        // stop is only the route for a not-found unit; a loaded one that will not disable fails.
        QVERIFY(!m.ran(QStringLiteral("stop"), QStringLiteral("remora-gone.service")));
    }

    // No local file and a manager that cannot answer — no bus, permission, garbage, half an
    // answer. None of them is "already absent".
    void removeNeverMisreportsUnknownStateAsAbsent_data() {
        QTest::addColumn<int>("queryRc");
        QTest::addColumn<QString>("queryOut");
        QTest::newRow("no bus") << 1 << QString();
        QTest::newRow("permission") << 4 << QString();
        QTest::newRow("malformed") << 0 << QStringLiteral("garbage\n");
        QTest::newRow("half") << 0 << QStringLiteral("LoadState=not-found\n");
        QTest::newRow("empty value") << 0 << QStringLiteral("LoadState=\nActiveState=inactive\n");
        QTest::newRow("unknown state") << 0
                                       << QStringLiteral("LoadState=bad-setting\nActiveState=inactive\n");
    }
    void removeNeverMisreportsUnknownStateAsAbsent() {
        QFETCH(int, queryRc);
        QFETCH(QString, queryOut);
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-gone.service.d/override.conf"), "keep\n");
        FakeManager m;
        m.restAbsent();
        FakeManager::Unit &u = m.units[QStringLiteral("remora-gone.service")];
        u = {QStringLiteral("not-found"), QStringLiteral("inactive"), 1, 0};
        u.queryRc = queryRc;
        u.queryOut = queryOut;
        u.overrideQuery = true;
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY(!r.ok);
        QVERIFY(QFileInfo::exists(unitDir + QStringLiteral("/remora-gone.service.d/override.conf")));
        QVERIFY(r.errors.join('\n').contains(QStringLiteral("remora-gone.service")));
        QVERIFY(!r.removed.contains(unitDir + QStringLiteral("/remora-gone.service.d")));
    }

    // Explicit not-found + inactive is the one answer that makes a failed disable harmless: stale
    // drop-ins go, and running the cleanup again succeeds again.
    void removeConfirmedAbsentIsRepeatable() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-gone.service.d/override.conf"), "stale\n");
        write(unitDir + QStringLiteral("/remora-updater-gone.service.d/a.conf"), "stale\n");
        FakeManager m;
        m.restAbsent();
        UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QVERIFY(!QFileInfo::exists(unitDir + QStringLiteral("/remora-gone.service.d")));
        QVERIFY(!QFileInfo::exists(unitDir + QStringLiteral("/remora-updater-gone.service.d")));
        r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QVERIFY(r.removed.isEmpty());
    }

    // A not-found unit still running is stopped, then removed once the manager confirms it.
    void removeStopsRunningOrphanThenDeletes() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-gone.service.d/override.conf"), "x\n");
        FakeManager m;
        m.restAbsent();
        m.units[QStringLiteral("remora-gone.service")] = {QStringLiteral("not-found"),
                                                          QStringLiteral("active"), 1, 0};
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QVERIFY(!QFileInfo::exists(unitDir + QStringLiteral("/remora-gone.service.d")));
        QVERIFY(m.ran(QStringLiteral("stop"), QStringLiteral("remora-gone.service")));
    }

    void removeKeepsInstalledUnitWhoseDisableFails() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-p.service"), "[Unit]\n");
        FakeManager m;
        m.allPresent(QStringLiteral("p"));
        m.units[QStringLiteral("remora-p.service")].disableRc = 1;
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("p"), m.runner());
        QVERIFY(!r.ok);
        QCOMPARE(read(unitDir + QStringLiteral("/remora-p.service")), QByteArray("[Unit]\n"));
    }

    void removeFailsWhenReloadFails() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        write(unitDir + QStringLiteral("/remora-p.service"), "[Unit]\n");
        FakeManager m;
        m.allPresent(QStringLiteral("p"));
        m.reloadRc = 1;
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("p"), m.runner());
        QVERIFY(!r.ok);
        QVERIFY(r.errors.join('\n').contains(QStringLiteral("daemon-reload failed")));
    }

    // A normal cleanup — profile present or already gone, the adapter is the same: all three units
    // and their exact drop-in directories go, each only after its disable ran, and nothing else.
    void removeDeletesExactlyTheProfilesUnits() {
        QTemporaryDir dir;
        const QString unitDir = dir.path();
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-other/width", 800);
            s.sync();
        }
        for (const QString &u : serviceUnitNames(QStringLiteral("p"))) {
            write(unitDir + '/' + u, "[Unit]\n");
            write(unitDir + '/' + u + QStringLiteral(".d/override.conf"), "o\n");
        }
        for (const QString &u : serviceUnitNames(QStringLiteral("other")))
            write(unitDir + '/' + u, "[Unit]\n");
        write(unitDir + QStringLiteral("/remora-p.service.wants/keep"), "k\n");
        write(unitDir + QStringLiteral("/remora-pp.service"), "k\n");
        write(unitDir + QStringLiteral("/unrelated.service"), "k\n");
        FakeManager m;
        m.unitDir = unitDir;
        m.allPresent(QStringLiteral("p"));
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("p"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QCOMPARE(r.removed.size(), 6);
        for (const QString &u : serviceUnitNames(QStringLiteral("p"))) {
            QVERIFY(!QFileInfo::exists(unitDir + '/' + u));
            QVERIFY(!QFileInfo::exists(unitDir + '/' + u + QStringLiteral(".d")));
            QVERIFY2(m.fileExistedAtDisable.value(u), qPrintable(u));
        }
        for (const QString &u : serviceUnitNames(QStringLiteral("other")))
            QVERIFY(QFileInfo::exists(unitDir + '/' + u));
        QVERIFY(QFileInfo::exists(unitDir + QStringLiteral("/remora-p.service.wants/keep")));
        QVERIFY(QFileInfo::exists(unitDir + QStringLiteral("/remora-pp.service")));
        QVERIFY(QFileInfo::exists(unitDir + QStringLiteral("/unrelated.service")));
        QCOMPARE(listInstances(path), QStringList{QStringLiteral("other")});
        QCOMPARE(m.calls.last(), (QStringList{"systemctl", "--user", "daemon-reload"}));
    }

    // A drop-in directory that is a link, and links inside a real one, are unlinked; what they
    // point at is untouched.
    void removeUnlinksSymlinksWithoutFollowing() {
        SKIP_ON_WINDOWS("QFile::link makes a .lnk shortcut on Windows, not a symbolic link");
        QTemporaryDir dir, outside;
        const QString unitDir = dir.path();
        write(outside.path() + QStringLiteral("/target-dir/precious"), "p\n");
        write(outside.path() + QStringLiteral("/precious-file"), "p\n");
        QVERIFY(QFile::link(outside.path() + QStringLiteral("/target-dir"),
                            unitDir + QStringLiteral("/remora-gone.service.d")));
        QVERIFY(QDir().mkpath(unitDir + QStringLiteral("/remora-updater-gone.service.d")));
        QVERIFY(QFile::link(outside.path() + QStringLiteral("/target-dir"),
                            unitDir + QStringLiteral("/remora-updater-gone.service.d/dirlink")));
        QVERIFY(QFile::link(outside.path() + QStringLiteral("/precious-file"),
                            unitDir + QStringLiteral("/remora-updater-gone.service.d/a.conf")));
        QVERIFY(QFile::link(outside.path() + QStringLiteral("/missing"),
                            unitDir + QStringLiteral("/remora-autosleep-gone.service")));
        FakeManager m;
        m.restAbsent();
        const UnitRemovalResult r = removeServiceUnits(unitDir, QStringLiteral("gone"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QVERIFY(QDir(unitDir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System)
                    .isEmpty());
        QCOMPARE(read(outside.path() + QStringLiteral("/target-dir/precious")), QByteArray("p\n"));
        QCOMPARE(read(outside.path() + QStringLiteral("/precious-file")), QByteArray("p\n"));
    }

    // The decision cmdService takes before requireInstance would have refused a missing profile.
    void serviceRemovalRefusalDecision() {
        // an absent profile, with or without any configuration at all
        QVERIFY(serviceRemovalRefusal(QStringLiteral("gone"), {}).isEmpty());
        QVERIFY(serviceRemovalRefusal(QStringLiteral("gone"), {QStringLiteral("other")}).isEmpty());
        QVERIFY(serviceRemovalRefusal(QStringLiteral("p"), {QStringLiteral("p")}).isEmpty());
        QVERIFY(!serviceRemovalRefusal(QString(), {}).isEmpty());
        QVERIFY(!serviceRemovalRefusal(QString(300, QLatin1Char('a')), {}).isEmpty());
        // escaping collision: "a b" and "a-b" share every unit
        QVERIFY(!serviceRemovalRefusal(QStringLiteral("a b"), {QStringLiteral("a-b")}).isEmpty());
        // family collisions, both directions
        QVERIFY(!serviceRemovalRefusal(QStringLiteral("updater-x"), {QStringLiteral("x")}).isEmpty());
        QVERIFY(!serviceRemovalRefusal(QStringLiteral("x"), {QStringLiteral("autosleep-x")})
                     .isEmpty());
        // unsafe spellings become plain unit names: no separator, glob or leading option
        for (const QString &n : {QStringLiteral("../../etc"), QStringLiteral("a/b"),
                                 QStringLiteral("*"), QStringLiteral("--now"),
                                 QStringLiteral("x\ny")}) {
            for (const QString &u : serviceUnitNames(n)) {
                QVERIFY2(!u.contains('/') && !u.contains('*') && !u.contains('\n'), qPrintable(u));
                QVERIFY(u.startsWith(QStringLiteral("remora-")));
            }
        }
        QCOMPARE(serviceUnitNames(QStringLiteral("my phone")),
                 (QStringList{"remora-my-phone.service", "remora-updater-my-phone.service",
                              "remora-autosleep-my-phone.service"}));
    }

    // A traversal-shaped name stays inside the unit directory.
    void removeTraversalNameStaysInUnitDir() {
        QTemporaryDir root;
        const QString unitDir = root.path() + QStringLiteral("/a/b");
        QVERIFY(QDir().mkpath(unitDir));
        write(root.path() + QStringLiteral("/a/etc.service"), "k\n");
        write(root.path() + QStringLiteral("/etc.service.d/k"), "k\n");
        FakeManager m;
        m.restAbsent();
        const UnitRemovalResult r =
            removeServiceUnits(unitDir, QStringLiteral("../../etc"), m.runner());
        QVERIFY(r.ok);
        QVERIFY(r.removed.isEmpty());
        QVERIFY(QFileInfo::exists(root.path() + QStringLiteral("/a/etc.service")));
        QVERIFY(QFileInfo::exists(root.path() + QStringLiteral("/etc.service.d/k")));
    }

    // ─── service: installing the three units, against the same fake manager ───

    void installWritesTheThreeUnits() {
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("systemd/user"));  // not there yet
        const QString p = QStringLiteral("p");
        FakeManager m;
        m.allPresent(p);
        // saved itself, beside a profile that shares nothing with it
        const UnitInstallResult r = installServiceUnits(
            unitDir, p, {QStringLiteral("other"), p}, QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QVERIFY(r.refusal.isEmpty());
        QVERIFY(r.errors.isEmpty());
        QCOMPARE(r.installed, serviceUnitNames(p));
        QCOMPARE(m.calls,
                 (QList<QStringList>{
                     {"systemctl", "--user", "daemon-reload"},
                     {"systemctl", "--user", "enable", "remora-p.service"},
                     {"systemctl", "--user", "enable", "remora-updater-p.service"},
                     {"systemctl", "--user", "enable", "remora-autosleep-p.service"}}));
        QCOMPARE(QDir(unitDir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).size(),
                 3);
        QCOMPARE(QString::fromUtf8(read(unitDir + QStringLiteral("/remora-p.service"))),
                 QStringLiteral(
                     "# Generated by `remora service` — bring the 'p' device up at login.\n"
                     "[Unit]\n"
                     "Description=Remora Android device — p\n"
                     "After=graphical-session.target\n"
                     "PartOf=graphical-session.target\n"
                     "\n"
                     "[Service]\n"
                     "Type=oneshot\n"
                     "RemainAfterExit=yes\n"
                     "Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin\n"
                     "# up = attach-or-deploy with the one-window boot splash; a sleeping device\n"
                     "# wakes in ~1s. The mirror detaches and outlives this oneshot.\n"
                     "ExecStart=\"/usr/bin/remora\" up \"p\"\n"
                     "# logout/stop: freeze the device in place — zero CPU, session preserved\n"
                     "ExecStop=\"/usr/bin/remora\" sleep \"p\"\n"
                     "TimeoutStartSec=600\n"
                     "\n"
                     "[Install]\n"
                     "WantedBy=graphical-session.target\n"));
        QCOMPARE(QString::fromUtf8(read(unitDir + QStringLiteral("/remora-updater-p.service"))),
                 QStringLiteral(
                     "# Generated by `remora service` — host half of the in-Android updater.\n"
                     "[Unit]\n"
                     "Description=Remora update watcher — p\n"
                     "After=graphical-session.target\n"
                     "PartOf=graphical-session.target\n"
                     "# Give up after 3 failures in 10 minutes. RestartSec=30 is wider than the\n"
                     "# DEFAULT start limit's 10s window, so without this the rate limiter never\n"
                     "# trips and a profile the watcher cannot serve restarts every 30s forever\n"
                     "# rather than failing where someone would see it (bd remora-veo).\n"
                     "StartLimitIntervalSec=600\n"
                     "StartLimitBurst=3\n"
                     "\n"
                     "[Service]\n"
                     "Type=simple\n"
                     "Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin\n"
                     "ExecStart=\"/usr/bin/remora\" update-watch \"p\"\n"
                     "Restart=on-failure\n"
                     "RestartSec=30\n"
                     "\n"
                     "[Install]\n"
                     "WantedBy=graphical-session.target\n"));
        QCOMPARE(QString::fromUtf8(read(unitDir + QStringLiteral("/remora-autosleep-p.service"))),
                 QStringLiteral(
                     "# Generated by `remora service` — auto-sleep idle watcher.\n"
                     "[Unit]\n"
                     "Description=Remora auto-sleep watcher — p\n"
                     "After=graphical-session.target\n"
                     "PartOf=graphical-session.target\n"
                     "\n"
                     "[Service]\n"
                     "Type=simple\n"
                     "Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin\n"
                     "ExecStart=\"/usr/bin/remora\" auto-sleep \"p\"\n"
                     "Restart=on-failure\n"
                     "RestartSec=30\n"
                     "\n"
                     "[Install]\n"
                     "WantedBy=graphical-session.target\n"));
    }

    // `word` is the name as an ExecStart=/ExecStop= argument, `description` as Description= shows
    // it, `exe` the program path as the first word of a command line.
    void installEscapesNamesAndPaths_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("program");
        QTest::addColumn<QString>("word");
        QTest::addColumn<QString>("description");
        QTest::addColumn<QString>("exe");
        const QString bin = QStringLiteral("/usr/bin/remora");
        const QString quotedBin = QStringLiteral("\"/usr/bin/remora\"");
        const auto name = [&](const char *tag, const QString &n, const QString &word,
                              const QString &description) {
            QTest::newRow(tag) << n << bin << word << description << quotedBin;
        };
        name("percent", QStringLiteral("50%h"), QStringLiteral("\"50%%h\""),
             QStringLiteral("50%%h"));
        name("dollar", QStringLiteral("$HOME"), QStringLiteral("\"$$HOME\""),
             QStringLiteral("$HOME"));
        name("dollar brace", QStringLiteral("a${HOME}"), QStringLiteral("\"a$${HOME}\""),
             QStringLiteral("a${HOME}"));
        name("double quote", QStringLiteral("a\"b"), QStringLiteral("\"a\\\"b\""),
             QStringLiteral("a\"b"));
        name("inner backslash", QStringLiteral("a\\b"), QStringLiteral("\"a\\\\b\""),
             QStringLiteral("a\\b"));
        name("trailing backslash", QStringLiteral("a\\"), QStringLiteral("\"a\\\\\""),
             QStringLiteral("\"a\\\""));
        name("two trailing backslashes", QStringLiteral("a\\\\"), QStringLiteral("\"a\\\\\\\\\""),
             QStringLiteral("\"a\\\\\""));
        name("backslash then space", QStringLiteral("a\\ "), QStringLiteral("\"a\\\\ \""),
             QStringLiteral("\"a\\ \""));
        name("backslash then quote", QStringLiteral("a\\\""), QStringLiteral("\"a\\\\\\\"\""),
             QStringLiteral("a\\\""));
        name("line breaks", QStringLiteral("a\nb\rc"), QStringLiteral("\"a\\nb\\rc\""),
             QStringLiteral("a b c"));
        name("format markers", QStringLiteral("%1 %2 %3 %4"), QStringLiteral("\"%%1 %%2 %%3 %%4\""),
             QStringLiteral("%%1 %%2 %%3 %%4"));
        name("space, semicolon and apostrophe", QStringLiteral("my ; bob's"),
             QStringLiteral("\"my ; bob's\""), QStringLiteral("my ; bob's"));
        const QString p = QStringLiteral("p"), quotedP = QStringLiteral("\"p\"");
        QTest::newRow("program with a space")
            << p << QStringLiteral("/opt/my apps/remora") << quotedP << p
            << QStringLiteral("\"/opt/my apps/remora\"");
        QTest::newRow("program with a space, percent and dollar")
            << p << QStringLiteral("/opt/my apps/50%/$HOME/remora") << quotedP << p
            << QStringLiteral("\"/opt/my apps/50%%/$HOME/remora\"");
        QTest::newRow("program with a quote and a backslash")
            << p << QStringLiteral("/opt/a\"b\\c/remora") << quotedP << p
            << QStringLiteral("\"/opt/a\\\"b\\\\c/remora\"");
    }
    void installEscapesNamesAndPaths() {
        QFETCH(QString, name);
        QFETCH(QString, program);
        QFETCH(QString, word);
        QFETCH(QString, description);
        QFETCH(QString, exe);
        QTemporaryDir dir;
        FakeManager m;
        m.allPresent(name);
        const UnitInstallResult r =
            installServiceUnits(dir.path(), name, {name}, program, m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        const QStringList units = serviceUnitNames(name);
        QCOMPARE(r.installed, units);
        const auto lines = [&](int i) {
            return QString::fromUtf8(read(dir.path() + '/' + units[i])).split(QLatin1Char('\n'));
        };
        const auto keyed = [&](int i) {
            return lines(i).filter(QRegularExpression(QStringLiteral("^(Description|Exec\\w+)=")));
        };
        QCOMPARE(keyed(0), (QStringList{QStringLiteral("Description=Remora Android device — ") + description,
                                        QStringLiteral("ExecStart=") + exe + QStringLiteral(" up ") + word,
                                        QStringLiteral("ExecStop=") + exe + QStringLiteral(" sleep ") + word}));
        QCOMPARE(keyed(1),
                 (QStringList{QStringLiteral("Description=Remora update watcher — ") + description,
                              QStringLiteral("ExecStart=") + exe + QStringLiteral(" update-watch ") + word}));
        QCOMPARE(keyed(2),
                 (QStringList{QStringLiteral("Description=Remora auto-sleep watcher — ") + description,
                              QStringLiteral("ExecStart=") + exe + QStringLiteral(" auto-sleep ") + word}));
        // Nothing in the name adds a line, and no line is joined to the next one.
        const QList<int> lineCounts{20, 22, 16};  // as in installWritesTheThreeUnits, plus the end
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(lines(i).size(), lineCounts[i]);
            for (const QString &line : lines(i))
                QVERIFY2(!line.trimmed().endsWith(QLatin1Char('\\')), qPrintable(line));
        }
    }

    void installRefusesBeforeTouchingAnything_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QStringList>("saved");
        QTest::addColumn<QString>("refusal");
        QTest::newRow("escapes to the same name")
            << QStringLiteral("a b") << QStringList{"a b", "a-b"}
            << QStringLiteral("'a b' and profile 'a-b' would share the unit remora-a-b.service "
                              "— nothing was installed");
        QTest::newRow("is the other's update watcher")
            << QStringLiteral("updater-x") << QStringList{"updater-x", "x"}
            << QStringLiteral("'updater-x' and profile 'x' would share the unit "
                              "remora-updater-x.service — nothing was installed");
        QTest::newRow("has the other as its auto-sleep watcher")
            << QStringLiteral("x") << QStringList{"autosleep-x", "x"}
            << QStringLiteral("'x' and profile 'autosleep-x' would share the unit "
                              "remora-autosleep-x.service — nothing was installed");
        const QString tooLong(229, QLatin1Char('a'));
        QTest::newRow("too long") << tooLong << QStringList{tooLong}
                                  << QStringLiteral("'%1' is too long to name a unit").arg(tooLong);
        QTest::newRow("empty") << QString() << QStringList{}
                               << QStringLiteral("a profile name is required");
    }
    void installRefusesBeforeTouchingAnything() {
        QFETCH(QString, name);
        QFETCH(QStringList, saved);
        QFETCH(QString, refusal);
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        FakeManager m;
        UnitInstallResult r = installServiceUnits(unitDir, name, saved,
                                                  QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY(!r.ok);
        QCOMPARE(r.refusal, refusal);
        QVERIFY(r.installed.isEmpty());
        QVERIFY(m.calls.isEmpty());
        QVERIFY(!QFileInfo::exists(unitDir));
        // and the other profile's units, where they exist, keep their text
        const QString other = unitDir + QStringLiteral("/remora-a-b.service");
        write(other, "[Unit]\n");
        r = installServiceUnits(unitDir, name, saved, QStringLiteral("/usr/bin/remora"), m.runner());
        QCOMPARE(r.refusal, refusal);
        QVERIFY(m.calls.isEmpty());
        QCOMPARE(QDir(unitDir).entryList(QDir::Files), QStringList{"remora-a-b.service"});
        QCOMPARE(read(other), QByteArray("[Unit]\n"));
    }

    // The longest name that is not refused can really be written, all three files of it.
    void installTakesTheLongestName() {
        QTemporaryDir dir;
        const QString name(228, QLatin1Char('a'));
        FakeManager m;
        m.allPresent(name);
        const UnitInstallResult r = installServiceUnits(
            dir.path(), name, {name}, QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QCOMPARE(r.installed, serviceUnitNames(name));
    }

    // Each unit in turn cannot be written, because a directory has its name, or cannot be enabled.
    void installReportsAFailedUnit_data() {
        QTest::addColumn<int>("bad");
        QTest::addColumn<bool>("writeFails");
        const QStringList units = serviceUnitNames(QStringLiteral("p"));
        for (int i = 0; i < units.size(); ++i) {
            QTest::addRow("write %s", qPrintable(units[i])) << i << true;
            QTest::addRow("enable %s", qPrintable(units[i])) << i << false;
        }
    }
    void installReportsAFailedUnit() {
        QFETCH(int, bad);
        QFETCH(bool, writeFails);
        QTemporaryDir dir;
        const QString p = QStringLiteral("p");
        const QStringList units = serviceUnitNames(p);
        const QString unit = units[bad], path = dir.path() + '/' + unit;
        FakeManager m;
        m.allPresent(p);
        if (writeFails)
            QVERIFY(QDir().mkpath(path));
        else
            m.units[unit].enableRc = 1;
        const UnitInstallResult r = installServiceUnits(
            dir.path(), p, {p}, QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY(!r.ok);
        QVERIFY(r.refusal.isEmpty());
        QStringList others = units;
        others.removeAt(bad);
        QCOMPARE(r.installed, others);
        QCOMPARE(r.errors.size(), 1);
        if (writeFails)
            QVERIFY2(r.errors[0].startsWith(
                         QStringLiteral("%1: could not write %2 (").arg(unit, path)),
                     qPrintable(r.errors[0]));
        else
            QCOMPARE(r.errors[0], QStringLiteral("%1: enable failed (Failed to enable unit: "
                                                 "%1 refused)").arg(unit));
        // One reload, then the others are still enabled; an unwritten unit is never asked for.
        QCOMPARE(m.calls.size(), writeFails ? 3 : 4);
        QCOMPARE(m.calls[0], (QStringList{"systemctl", "--user", "daemon-reload"}));
        QCOMPARE(m.ran(QStringLiteral("enable"), unit), !writeFails);
        for (const QString &u : others) QVERIFY2(m.ran(QStringLiteral("enable"), u), qPrintable(u));
    }

    // A file that opens but cannot take the text, as on a full disk: the error comes only when the
    // buffered text is flushed.
    void installReportsAFullDisk() {
        SKIP_UNLESS_LINUX("needs /dev/full, reached through a symbolic link");
        QVERIFY(QFileInfo::exists(QStringLiteral("/dev/full")));
        QTemporaryDir dir;
        const QString p = QStringLiteral("p");
        QVERIFY(QFile::link(QStringLiteral("/dev/full"),
                            dir.path() + QStringLiteral("/remora-updater-p.service")));
        FakeManager m;
        m.allPresent(p);
        const UnitInstallResult r = installServiceUnits(
            dir.path(), p, {p}, QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY(!r.ok);
        QCOMPARE(r.installed,
                 (QStringList{"remora-p.service", "remora-autosleep-p.service"}));
        QCOMPARE(r.errors.size(), 1);
        QVERIFY2(r.errors[0].startsWith(QStringLiteral("remora-updater-p.service: could not write ")),
                 qPrintable(r.errors[0]));
        QVERIFY(!m.ran(QStringLiteral("enable"), QStringLiteral("remora-updater-p.service")));
    }

    void installReportsAFailedReload() {
        QTemporaryDir dir;
        const QString p = QStringLiteral("p");
        FakeManager m;
        m.allPresent(p);
        m.reloadRc = 1;
        const UnitInstallResult r = installServiceUnits(
            dir.path(), p, {p}, QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY(!r.ok);
        QVERIFY(r.installed.isEmpty());
        QCOMPARE(r.errors, QStringList{QStringLiteral(
                               "daemon-reload failed (reload refused) — no unit was enabled")});
        QCOMPARE(m.calls, (QList<QStringList>{{"systemctl", "--user", "daemon-reload"}}));
    }

    void installWithNoServiceManagerAsksOnce() {
        QTemporaryDir dir;
        const QString p = QStringLiteral("p");
        FakeManager m;
        m.noManager = true;
        const UnitInstallResult r = installServiceUnits(
            dir.path(), p, {p}, QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY(!r.ok);
        QVERIFY(r.installed.isEmpty());
        QCOMPARE(r.errors, QStringList{QStringLiteral(
                               "systemctl could not be started — no unit was enabled")});
        QCOMPARE(m.calls.size(), 1);
    }

    // A file where the unit directory belongs: nothing can be written, so nothing is asked.
    void installReportsAnUnusableUnitDirectory() {
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("user"));
        write(unitDir, "a file\n");
        FakeManager m;
        const UnitInstallResult r =
            installServiceUnits(unitDir, QStringLiteral("p"), {QStringLiteral("p")},
                                QStringLiteral("/usr/bin/remora"), m.runner());
        QVERIFY(!r.ok);
        QVERIFY(r.installed.isEmpty());
        QCOMPARE(r.errors, QStringList{QStringLiteral("could not create the directory ") + unitDir});
        QVERIFY(m.calls.isEmpty());
        QCOMPARE(read(unitDir), QByteArray("a file\n"));
    }

    // What installation writes, removal takes away again.
    void installThenRemove() {
        QTemporaryDir dir;
        const QString name = QStringLiteral("my $phone\\");
        FakeManager m;
        m.allPresent(name);
        QVERIFY(installServiceUnits(dir.path(), name, {name}, QStringLiteral("/usr/bin/remora"),
                                    m.runner()).ok);
        const UnitRemovalResult r = removeServiceUnits(dir.path(), name, m.runner());
        QVERIFY2(r.ok, qPrintable(r.errors.join('\n')));
        QCOMPARE(r.removed.size(), 3);
        QVERIFY(QDir(dir.path()).isEmpty());
    }

    // ─── workspace Delete profile: deleteProfileAndServices, the coordinator onDeleteProfile runs ───
    // The app-menu step is the GUI's callback (removeAppMenuFolder); here it only records when it
    // ran, so what is proven is its ordering, not the menu files themselves.

    // The named regression: every disable and the reload run while the section still exists, the
    // callback runs after the reload, and then exactly that section goes.
    void deleteProfileRemovesServicesBeforeSection() {
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        seedProfiles(path, unitDir);
        FakeManager m;
        m.unitDir = unitDir;
        m.allPresent(QStringLiteral("p"));
        bool sectionThroughout = true;
        const UnitCommandRunner inner = m.runner();
        const UnitCommandRunner run = [&](const QStringList &v) {
            if (!listInstances(path).contains(QStringLiteral("p"))) sectionThroughout = false;
            return inner(v);
        };
        QStringList hookRan;
        bool hookSawSection = false, hookAfterReload = false;
        const ProfileDeletionResult r = deleteProfileAndServices(
            path, unitDir, QStringLiteral("p"), run, [&](const QString &profile) {
                hookRan << profile;
                hookSawSection = listInstances(path).contains(QStringLiteral("p"));
                hookAfterReload =
                    m.calls.last() == QStringList{"systemctl", "--user", "daemon-reload"};
            });
        QVERIFY2(r.deleted, qPrintable(r.error));
        QVERIFY(r.error.isEmpty());
        QVERIFY(sectionThroughout);
        QCOMPARE(hookRan, QStringList{QStringLiteral("p")});
        QVERIFY(hookSawSection);
        QVERIFY(hookAfterReload);
        for (const QString &u : serviceUnitNames(QStringLiteral("p"))) {
            QVERIFY2(m.ran(QStringLiteral("disable"), u), qPrintable(u));
            QVERIFY2(m.fileExistedAtDisable.value(u), qPrintable(u));
            QVERIFY(!QFileInfo::exists(unitDir + '/' + u));
            QVERIFY(!QFileInfo::exists(unitDir + '/' + u + QStringLiteral(".d")));
        }
        QCOMPARE(r.units.removed.size(), 6);
        QCOMPARE(listInstances(path), QStringList{QStringLiteral("other")});
        expectUnrelatedIntact(path, unitDir);
    }

    // A profile that never installed a service: every unit is confirmed not-found and inactive.
    void deleteProfileWithoutServicesSucceeds() {
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        seedProfiles(path, unitDir);
        for (const QString &u : serviceUnitNames(QStringLiteral("p"))) {
            QVERIFY(QFile::remove(unitDir + '/' + u));
            QVERIFY(QDir(unitDir + '/' + u + QStringLiteral(".d")).removeRecursively());
        }
        FakeManager m;
        m.absent(QStringLiteral("p"));
        int hooks = 0;
        const ProfileDeletionResult r = deleteProfileAndServices(
            path, unitDir, QStringLiteral("p"), m.runner(), [&](const QString &) { ++hooks; });
        QVERIFY2(r.deleted, qPrintable(r.error));
        QCOMPARE(hooks, 1);
        QVERIFY(r.units.removed.isEmpty());
        QCOMPARE(listInstances(path), QStringList{QStringLiteral("other")});
        expectUnrelatedIntact(path, unitDir);
    }

    void deleteProfileReportsSettingsFailure_data() {
        QTest::addColumn<bool>("withUnits");
        QTest::newRow("units and drop-ins removed") << true;
        QTest::newRow("no units to remove") << false;
    }
    void deleteProfileReportsSettingsFailure() {
        QFETCH(bool, withUnits);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString backup = dir.filePath(QStringLiteral("original"));
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString profile = QStringLiteral("p");
        seedProfiles(path, unitDir);
        const QByteArray before = read(path);
        QVERIFY(!before.isEmpty());

        FakeManager m;
        m.allPresent(profile);
        QStringList expected;
        if (withUnits) {
            for (const QString &unit : serviceUnitNames(profile)) {
                const QString file = unitDir + '/' + unit;
                expected << file << file + QStringLiteral(".d");
            }
            QCOMPARE(expected.size(), 6);
        } else {
            QVERIFY(removeServiceUnits(unitDir, profile, m.runner()).ok);
            m.absent(profile);
            m.calls.clear();
        }

        const ProfileDeletionResult r = deleteProfileAndServices(
            path, unitDir, profile, m.runner(), [&](const QString &name) {
                QCOMPARE(name, profile);
                QVERIFY(m.ran(QStringLiteral("daemon-reload"), {}));
                for (const QString &file : expected) QVERIFY(!QFileInfo::exists(file));
                QVERIFY(QFile::rename(path, backup));
                QVERIFY(QDir().mkdir(path));
            });
        QVERIFY(QFileInfo(path).isDir());
        QVERIFY(!r.deleted);
        QVERIFY(r.units.ok);
        QCOMPARE(r.units.removed, expected);
        QString error = QStringLiteral("Could not remove the settings for profile 'p'.");
        if (withUnits)
            error += QStringLiteral("\nAlready removed (not restored):\n") + expected.join('\n');
        QCOMPARE(r.error, error);
        QCOMPARE(read(backup), before);
        QCOMPARE(QSettings(backup, QSettings::IniFormat).value("Instance-p/width").toInt(), 720);
        expectUnrelatedIntact(backup, unitDir);

        QVERIFY(QDir().rmdir(path));
        QVERIFY(QFile::rename(backup, path));
        m.absent(profile);
        const auto retry = deleteProfileAndServices(
            path, unitDir, profile, m.runner(), [&](const QString &) {
                QCOMPARE(read(path), before);
            });
        QVERIFY2(retry.deleted, qPrintable(retry.error));
        QVERIFY(retry.error.isEmpty());
        QVERIFY(retry.units.removed.isEmpty());
        // Read the saved bytes at a fresh path, outside QSettings' cache for the failed write.
        const QString saved = dir.filePath(QStringLiteral("saved"));
        QVERIFY(QFile::copy(path, saved));
        QCOMPARE(listInstances(saved), QStringList{QStringLiteral("other")});
        expectUnrelatedIntact(saved, unitDir);
    }

    // Any cleanup failure keeps the profile, skips the menu step and explains itself.
    void deleteProfileKeepsSectionWhenCleanupFails_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("loaded unit disable fails") << 0;
        QTest::newRow("running orphan stop fails") << 1;
        QTest::newRow("manager unreachable") << 2;
        QTest::newRow("daemon-reload fails") << 3;
    }
    void deleteProfileKeepsSectionWhenCleanupFails() {
        QFETCH(int, kind);
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        seedProfiles(path, unitDir);
        FakeManager m;
        m.allPresent(QStringLiteral("p"));
        const QString main = QStringLiteral("remora-p.service");
        const QString updater = QStringLiteral("remora-updater-p.service");
        QString expect;
        if (kind == 0) {
            m.units[main].disableRc = 1;
            expect = QStringLiteral("LoadState=loaded");
        } else if (kind == 1) {
            m.units[updater] = {QStringLiteral("not-found"), QStringLiteral("active"), 1, 1};
            m.units[updater].stopErr = QStringLiteral("Failed to stop: Access denied");
            expect = QStringLiteral("Access denied");
        } else if (kind == 2) {
            m.units[main].disableRc = 1;
            m.units[main].overrideQuery = true;
            m.units[main].queryRc = 1;
            expect = QStringLiteral("manager state unknown");
        } else {
            m.reloadRc = 1;
            expect = QStringLiteral("daemon-reload failed");
        }
        int hooks = 0;
        const ProfileDeletionResult r = deleteProfileAndServices(
            path, unitDir, QStringLiteral("p"), m.runner(), [&](const QString &) { ++hooks; });
        QVERIFY(!r.deleted);
        QCOMPARE(hooks, 0);
        QVERIFY(r.error.contains(QStringLiteral("'p' was kept")));
        QVERIFY2(r.error.contains(expect), qPrintable(r.error));
        QVERIFY(m.ran(QStringLiteral("daemon-reload"), {}));
        QCOMPARE(listInstances(path), (QStringList{QStringLiteral("other"), QStringLiteral("p")}));
        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Instance-p/width").toInt(), 720);
        // units removed before the failure stay removed, and the message does not hide it
        if (!r.units.removed.isEmpty())
            QVERIFY(r.error.contains(QStringLiteral("Already removed (not restored)")));
        if (kind == 3) QCOMPARE(r.units.removed.size(), 6);
        if (kind == 0 || kind == 2)
            QCOMPARE(read(unitDir + '/' + main), QByteArray("[Unit]\n"));
        if (kind == 1)
            QCOMPARE(read(unitDir + '/' + updater + QStringLiteral(".d/override.conf")),
                     QByteArray("o\n"));
        expectUnrelatedIntact(path, unitDir);
    }

    // The CLI's collision refusal applies to the workspace too, before any side effect.
    void deleteProfileRefusesSharedUnits_data() {
        QTest::addColumn<QString>("victim");
        QTest::addColumn<QString>("owner");
        QTest::newRow("escaping") << QStringLiteral("a b") << QStringLiteral("a-b");
        QTest::newRow("family") << QStringLiteral("updater-x") << QStringLiteral("x");
    }
    void deleteProfileRefusesSharedUnits() {
        QFETCH(QString, victim);
        QFETCH(QString, owner);
        QTemporaryDir dir;
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(QStringLiteral("Instance-%1/width").arg(victim), 1);
            s.setValue(QStringLiteral("Instance-%1/width").arg(owner), 2);
            s.sync();
        }
        for (const QString &u : serviceUnitNames(victim) + serviceUnitNames(owner))
            write(unitDir + '/' + u, "[Unit]\n");
        FakeManager m;
        m.allPresent(victim);
        m.allPresent(owner);
        int hooks = 0;
        const ProfileDeletionResult r = deleteProfileAndServices(
            path, unitDir, victim, m.runner(), [&](const QString &) { ++hooks; });
        QVERIFY(!r.deleted);
        QCOMPARE(hooks, 0);
        QVERIFY(m.calls.isEmpty());
        QVERIFY2(r.error.contains(QStringLiteral("belongs to profile '%1'").arg(owner)),
                 qPrintable(r.error));
        QVERIFY(listInstances(path).contains(victim));
        QVERIFY(listInstances(path).contains(owner));
        for (const QString &u : serviceUnitNames(victim) + serviceUnitNames(owner))
            QVERIFY(QFileInfo::exists(unitDir + '/' + u));
    }

    // ─── workspace Rename profile: renameProfileAndServices, the coordinator onRenameProfile runs ───

    // The named regression: the units of the old name used to stay behind. Every disable and the
    // reload run while the old section exists, then the callback, then the rename.
    void renameProfileRemovesServicesBeforeSection() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString p = QStringLiteral("p"), q = QStringLiteral("q");
        const QStringList before{QStringLiteral("other"), p};
        seedProfiles(path, unitDir);
        const QStringList files = serviceFiles(unitDir, p);
        QCOMPARE(files.size(), 6);
        for (const QString &f : files) QVERIFY2(QFileInfo::exists(f), qPrintable(f));
        FakeManager m;
        m.unitDir = unitDir;
        m.allPresent(p);
        bool sectionThroughout = true;
        const UnitCommandRunner inner = m.runner();
        const UnitCommandRunner run = [&](const QStringList &v) {
            if (listInstances(path) != before) sectionThroughout = false;
            return inner(v);
        };
        QStringList hookRan;
        bool hookSawSection = false, hookAfterReload = false, hookSawFiles = false;
        const ProfileServicesRenameResult r = renameProfileAndServices(
            path, unitDir, p, q, run, [&](const QString &profile) {
                hookRan << profile;
                hookSawSection = listInstances(path) == before;
                hookAfterReload = !m.calls.isEmpty() &&
                    m.calls.last() == QStringList{"systemctl", "--user", "daemon-reload"};
                for (const QString &f : files) hookSawFiles |= QFileInfo::exists(f);
            });
        for (const QString &f : files) QVERIFY2(!QFileInfo::exists(f), qPrintable(f));
        QVERIFY2(r.renamed, qPrintable(r.error));
        QVERIFY(r.error.isEmpty());
        QCOMPARE(r.units.removed, files);
        QVERIFY(!r.units.noServiceManager);
        QVERIFY(sectionThroughout);
        for (const QString &u : serviceUnitNames(p)) {
            QVERIFY2(m.ran(QStringLiteral("disable"), u), qPrintable(u));
            QVERIFY2(m.fileExistedAtDisable.value(u), qPrintable(u));
        }
        QCOMPARE(m.calls.size(), 4);  // three units and the reload, nothing for the new name
        QCOMPARE(hookRan, QStringList{p});
        QVERIFY(hookSawSection);
        QVERIFY(hookAfterReload);
        QVERIFY(!hookSawFiles);
        QCOMPARE(listInstances(path), (QStringList{QStringLiteral("other"), q}));
        QCOMPARE(loadInstance(path, q).display.width, std::optional<int>(720));
        for (const QString &f : serviceFiles(unitDir, q)) QVERIFY(!QFileInfo::exists(f));
        expectUnrelatedIntact(path, unitDir);
    }

    // Everything renameProfile refuses up front is refused in the same words before a unit is
    // touched.
    void renameProfileRefusalKeepsServices_data() {
        QTest::addColumn<QByteArray>("settings");  // null: no settings file
        QTest::addColumn<QString>("newName");
        QTest::addColumn<QString>("error");
        const QByteArray saved = "[Instance-p]\nwidth=720\n[Instance-other]\nwidth=800\n";
        const QString q = QStringLiteral("q");
        const QString invalid = QStringLiteral("Enter a non-empty profile name without '/'.");
        const QString used = QStringLiteral("Profile '%1' already exists.");
        const QString unknown = QStringLiteral("Profile 'p' does not exist.");
        QTest::newRow("empty name") << saved << QString() << invalid;
        QTest::newRow("blank name") << saved << QStringLiteral("  ") << invalid;
        QTest::newRow("name with a separator") << saved << QStringLiteral("q/r") << invalid;
        QTest::newRow("another profile's name")
            << saved << QStringLiteral("other") << used.arg(QStringLiteral("other"));
        QTest::newRow("own name") << saved << QStringLiteral("p") << used.arg(QStringLiteral("p"));
        QTest::newRow("leftover group") << saved + "[Instance-left]\nfuture_key=\n"
                                        << QStringLiteral("left")
                                        << used.arg(QStringLiteral("left"));
        QTest::newRow("unknown old name")
            << QByteArray("[Instance-other]\nwidth=800\n") << q << unknown;
        QTest::newRow("only a longer old name")
            << QByteArray("[Instance-pp]\nwidth=800\n") << q << unknown;
        QTest::newRow("malformed settings")
            << saved + "[broken\n" << q << QStringLiteral("Could not read the saved profiles.");
        QTest::newRow("empty settings") << QByteArray("") << q << unknown;
        QTest::newRow("missing settings")
            << QByteArray() << q << QStringLiteral("Could not find the profile settings file.");
    }
    void renameProfileRefusalKeepsServices() {
        QFETCH(QByteArray, settings);
        QFETCH(QString, newName);
        QFETCH(QString, error);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        if (!settings.isNull()) write(path, settings);
        expectServicesRenameRefused(dir, path, newName, error);
        QCOMPARE(QFileInfo::exists(path), !settings.isNull());
        QCOMPARE(read(path), settings);
    }

    void renameProfileRefusesUnusableSettingsBeforeServices_data() {
        QTest::addColumn<int>("kind");
        QTest::addColumn<QString>("error");
        QTest::newRow("directory") << 0
                                   << QStringLiteral("Could not find the profile settings file.");
        QTest::newRow("link in a shared directory")
            << 1 << QStringLiteral("Cannot rename profiles through a settings link in a shared "
                                   "directory.");
        QTest::newRow("read-only file") << 2
                                        << QStringLiteral("Could not write the saved profiles.");
        QTest::newRow("unreadable file") << 3
                                         << QStringLiteral("Could not read the saved profiles.");
    }
    void renameProfileRefusesUnusableSettingsBeforeServices() {
        QFETCH(int, kind);
        QFETCH(QString, error);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QByteArray saved = "[Instance-p]\nwidth=720\n";
        const QString file = rc(dir);
        QString path = file;
        if (kind == 0) {
            QVERIFY(QDir().mkdir(path));
        } else {
            write(file, saved);
        }
        if (kind == 1) {
            const QString shared = dir.filePath(QStringLiteral("shared"));
            QVERIFY(QDir().mkdir(shared));
            QVERIFY(QFile::setPermissions(shared,
                                          QFileInfo(shared).permissions() | QFile::WriteGroup));
            path = shared + QStringLiteral("/settings.lnk");
            QVERIFY(QFile::link(file, path));
        } else if (kind == 2) {
            QVERIFY(QFile::setPermissions(file, QFile::ReadOwner));
            if (QFile f(file); f.open(QIODevice::ReadWrite))
                QSKIP("a privileged process can write a read-only file");
        } else if (kind == 3) {
            QVERIFY(QFile::setPermissions(file, QFile::Permissions()));
            if (QFile f(file); f.open(QIODevice::ReadOnly))
                QSKIP("this process can read a file without any permission");
        }
        expectServicesRenameRefused(dir, path, QStringLiteral("q"), error);
        if (kind == 0) return;
        QVERIFY(QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner));
        QCOMPARE(read(file), saved);
    }

    // Any cleanup failure keeps the old name, skips the menu step, names the unit or the step and
    // lists what already went. Once the cause is gone, the same rename works.
    void renameProfileKeepsNameWhenCleanupFails_data() {
        QTest::addColumn<QString>("unit");
        QTest::addColumn<int>("kind");
        const QString login = QStringLiteral("remora-p.service");
        const QString updater = QStringLiteral("remora-updater-p.service");
        QTest::newRow("login unit disable fails") << login << 0;
        QTest::newRow("watcher disable fails") << updater << 0;
        QTest::newRow("running orphan stop fails") << updater << 1;
        QTest::newRow("manager unreachable") << login << 2;
        QTest::newRow("half an answer") << login << 3;
        QTest::newRow("daemon-reload fails") << QString() << 4;
    }
    void renameProfileKeepsNameWhenCleanupFails() {
        QFETCH(QString, unit);
        QFETCH(int, kind);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString p = QStringLiteral("p"), q = QStringLiteral("q");
        seedProfiles(path, unitDir);
        const QByteArray before = read(path);
        FakeManager m;
        m.allPresent(p);
        QString expect = unit;
        if (kind == 0) {
            m.units[unit].disableRc = 1;
        } else if (kind == 1) {
            m.units[unit] = {QStringLiteral("not-found"), QStringLiteral("active"), 1, 1};
            m.units[unit].stopErr = QStringLiteral("Failed to stop: Access denied");
        } else if (kind == 2 || kind == 3) {
            m.units[unit].disableRc = 1;
            m.units[unit].overrideQuery = true;
            m.units[unit].queryRc = kind == 2 ? 1 : 0;
            m.units[unit].queryOut = QStringLiteral("LoadState=not-found\n");
        } else {
            m.reloadRc = 1;
            expect = QStringLiteral("daemon-reload failed");
        }
        QStringList kept, gone;
        for (const QString &f : serviceFiles(unitDir, p))
            (!unit.isEmpty() && f.startsWith(unitDir + '/' + unit) ? kept : gone) << f;
        QCOMPARE(kept.size(), unit.isEmpty() ? 0 : 2);

        int hooks = 0;
        const auto hook = [&](const QString &) { ++hooks; };
        const ProfileServicesRenameResult r =
            renameProfileAndServices(path, unitDir, p, q, m.runner(), hook);
        QVERIFY(!r.renamed);
        QCOMPARE(hooks, 0);
        QCOMPARE(read(path), before);
        QVERIFY2(r.error.startsWith(QStringLiteral("Profile 'p' was not renamed")),
                 qPrintable(r.error));
        QVERIFY2(r.error.contains(expect), qPrintable(r.error));
        QCOMPARE(r.units.removed, gone);
        QVERIFY2(r.error.endsWith(QStringLiteral("\nAlready removed (not restored):\n") +
                                  gone.join('\n')), qPrintable(r.error));
        for (const QString &f : kept) QVERIFY2(QFileInfo::exists(f), qPrintable(f));
        for (const QString &f : gone) QVERIFY2(!QFileInfo::exists(f), qPrintable(f));
        expectUnrelatedIntact(path, unitDir);

        m.absent(p);
        m.reloadRc = 0;
        m.calls.clear();
        const auto retry = renameProfileAndServices(path, unitDir, p, q, m.runner(), hook);
        QVERIFY2(retry.renamed, qPrintable(retry.error));
        QCOMPARE(retry.units.removed, kept);
        QCOMPARE(m.calls.isEmpty(), kept.isEmpty());
        QCOMPARE(hooks, 1);
        QCOMPARE(listInstances(path), (QStringList{QStringLiteral("other"), q}));
    }

    // The manager let go of the units but their files cannot be deleted.
    void renameProfileKeepsNameWhenFilesCannotGo() {
        SKIP_ON_WINDOWS("a read-only directory does not protect its files on Windows");
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString p = QStringLiteral("p");
        seedProfiles(path, unitDir);
        const QByteArray before = read(path);
        const auto usual = QFileInfo(unitDir).permissions();
        QVERIFY(QFile::setPermissions(unitDir, QFile::ReadOwner | QFile::ExeOwner));
        const auto restore = qScopeGuard([&] { QFile::setPermissions(unitDir, usual); });
        if (QFileInfo(unitDir).isWritable())
            QSKIP("a privileged process can write in a read-only directory");
        FakeManager m;
        m.allPresent(p);
        int hooks = 0;
        const auto r = renameProfileAndServices(path, unitDir, p, QStringLiteral("q"), m.runner(),
                                                [&](const QString &) { ++hooks; });
        QVERIFY(!r.renamed);
        QCOMPARE(hooks, 0);
        QCOMPARE(read(path), before);
        for (const QString &u : serviceUnitNames(p)) {
            QVERIFY2(r.error.contains(QStringLiteral("could not delete %1/%2").arg(unitDir, u)),
                     qPrintable(r.error));
            QVERIFY(QFileInfo::exists(unitDir + '/' + u));
        }
    }

    // Without a unit file of the old name the manager is never asked; a longer name's units and
    // another profile's are not the old name's.
    void renameProfileWithoutServicesAsksNoManager_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("only other units") << 0;
        QTest::newRow("no unit directory") << 1;
        QTest::newRow("a file where the unit directory belongs") << 2;
    }
    void renameProfileWithoutServicesAsksNoManager() {
        QFETCH(int, kind);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString units = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString p = QStringLiteral("p"), q = QStringLiteral("q");
        seedProfiles(path, units);
        for (const QString &u : serviceUnitNames(p)) {
            QVERIFY(QFile::remove(units + '/' + u));
            QVERIFY(QDir(units + '/' + u + QStringLiteral(".d")).removeRecursively());
        }
        const QString unitDir = kind == 0 ? units : dir.filePath(QStringLiteral("elsewhere"));
        if (kind == 2) write(unitDir, "x\n");
        FakeManager m;
        QStringList hookRan;
        const auto r = renameProfileAndServices(path, unitDir, p, q, m.runner(),
                                                [&](const QString &name) { hookRan << name; });
        QVERIFY2(r.renamed, qPrintable(r.error));
        QVERIFY(r.error.isEmpty());
        QVERIFY(m.calls.isEmpty());
        QVERIFY(r.units.removed.isEmpty());
        QCOMPARE(hookRan, QStringList{p});
        QCOMPARE(listInstances(path), (QStringList{QStringLiteral("other"), q}));
        QCOMPARE(QFileInfo::exists(unitDir), kind != 1);
        expectUnrelatedIntact(path, units);

        const auto refused = renameProfileAndServices(path, unitDir, q, QStringLiteral("other"),
                                                      m.runner(), {});
        QVERIFY(!refused.renamed);
        QCOMPARE(refused.error, QStringLiteral("Profile 'other' already exists."));
        QVERIFY(m.calls.isEmpty());
    }

    // One leftover is enough, whatever it is: it is found, and unlinked without being followed.
    void renameProfileFindsAnyServiceFile_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<int>("kind");
        QTest::newRow("unit only") << QStringLiteral("remora-updater-p.service") << 0;
        QTest::newRow("drop-in directory only") << QStringLiteral("remora-autosleep-p.service.d") << 1;
        QTest::newRow("directory where a unit belongs") << QStringLiteral("remora-p.service") << 1;
        QTest::newRow("file where a drop-in belongs") << QStringLiteral("remora-p.service.d") << 0;
        QTest::newRow("linked drop-in directory") << QStringLiteral("remora-updater-p.service.d") << 2;
        QTest::newRow("broken unit link") << QStringLiteral("remora-p.service") << 3;
        QTest::newRow("broken drop-in link") << QStringLiteral("remora-autosleep-p.service.d") << 3;
    }
    void renameProfileFindsAnyServiceFile() {
        QFETCH(QString, name);
        QFETCH(int, kind);
        if (kind >= 2)
            SKIP_ON_WINDOWS("QFile::link makes a .lnk shortcut on Windows, not a symbolic link");
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString target = dir.filePath(QStringLiteral("target"));
        const QString entry = unitDir + '/' + name;
        const QString p = QStringLiteral("p"), q = QStringLiteral("q");
        write(path, "[Instance-p]\nwidth=720\n");
        write(target + QStringLiteral("/precious"), "p\n");
        QVERIFY(QDir().mkpath(unitDir));
        if (kind == 0) write(entry, "[Unit]\n");
        if (kind == 1) write(entry + QStringLiteral("/override.conf"), "o\n");
        if (kind == 2) QVERIFY(QFile::link(target, entry));
        if (kind == 3) QVERIFY(QFile::link(dir.filePath(QStringLiteral("missing")), entry));
        FakeManager m;
        m.absent(p);
        const auto r = renameProfileAndServices(path, unitDir, p, q, m.runner(), {});
        QVERIFY2(r.renamed, qPrintable(r.error));
        QCOMPARE(r.units.removed, QStringList{entry});
        QVERIFY(m.ran(QStringLiteral("daemon-reload"), {}));
        QVERIFY(QDir(unitDir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System)
                    .isEmpty());
        QCOMPARE(read(target + QStringLiteral("/precious")), QByteArray("p\n"));
        QCOMPARE(listInstances(path), QStringList{q});
    }

    void renameProfileRefusesSharedUnits_data() {
        QTest::addColumn<QString>("source");
        QTest::addColumn<QString>("owner");
        QTest::newRow("escaping") << QStringLiteral("a b") << QStringLiteral("a-b");
        QTest::newRow("escaping, other way round") << QStringLiteral("a-b") << QStringLiteral("a b");
        QTest::newRow("family") << QStringLiteral("updater-x") << QStringLiteral("x");
    }
    void renameProfileRefusesSharedUnits() {
        QFETCH(QString, source);
        QFETCH(QString, owner);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(QStringLiteral("Instance-%1/width").arg(source), 1);
            s.setValue(QStringLiteral("Instance-%1/width").arg(owner), 2);
            s.sync();
        }
        const QByteArray before = read(path);
        const QStringList units = serviceUnitNames(source) + serviceUnitNames(owner);
        for (const QString &u : units) write(unitDir + '/' + u, "[Unit]\n");
        FakeManager m;
        m.allPresent(source);
        m.allPresent(owner);
        int hooks = 0;
        const auto r = renameProfileAndServices(path, unitDir, source, QStringLiteral("q"),
                                                m.runner(), [&](const QString &) { ++hooks; });
        QVERIFY(!r.renamed);
        QCOMPARE(hooks, 0);
        QVERIFY(m.calls.isEmpty());
        QVERIFY(r.units.removed.isEmpty());
        QVERIFY2(r.error.startsWith(QStringLiteral("Profile '%1' was not renamed: ").arg(source)),
                 qPrintable(r.error));
        QVERIFY2(r.error.contains(QStringLiteral("belongs to profile '%1'").arg(owner)),
                 qPrintable(r.error));
        QCOMPARE(read(path), before);
        for (const QString &u : units) QCOMPARE(read(unitDir + '/' + u), QByteArray("[Unit]\n"));
    }

    // Names as people write them: the units carry the escaped name, the messages the real one.
    void renameProfileHandlesUnusualNames_data() {
        QTest::addColumn<QString>("source");
        QTest::addColumn<QString>("destination");
        QTest::newRow("space") << QStringLiteral("my phone") << QStringLiteral("my tablet");
        QTest::newRow("same unit names") << QStringLiteral("a b") << QStringLiteral("a-b");
        QTest::newRow("newline") << QStringLiteral("x\ny") << QStringLiteral("x");
        QTest::newRow("placeholder") << QStringLiteral("%1 %2") << QStringLiteral("%2");
        QTest::newRow("dots") << QStringLiteral("..") << QStringLiteral("two");
        QTest::newRow("longest unit name") << QString(228, QLatin1Char('n')) << QStringLiteral("n");
    }
    void renameProfileHandlesUnusualNames() {
        QFETCH(QString, source);
        QFETCH(QString, destination);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue(QStringLiteral("Instance-") + source + QStringLiteral("/width"), 720);
            s.sync();
        }
        const QStringList files = serviceFiles(unitDir, source);
        for (const QString &u : serviceUnitNames(source)) {
            write(unitDir + '/' + u, "[Unit]\n");
            write(unitDir + '/' + u + QStringLiteral(".d/override.conf"), "o\n");
        }
        FakeManager m;
        m.allPresent(source);
        m.reloadRc = 1;
        const auto failed = renameProfileAndServices(path, unitDir, source, destination,
                                                     m.runner(), {});
        QVERIFY(!failed.renamed);
        QCOMPARE(failed.error, QStringLiteral("Profile '") + source +
                                   QStringLiteral("' was not renamed because removing its services "
                                                  "failed:\ndaemon-reload failed (reload refused)\n"
                                                  "Already removed (not restored):\n") +
                                   files.join('\n'));
        QCOMPARE(listInstances(path), QStringList{source});

        for (const QString &u : serviceUnitNames(source)) {
            write(unitDir + '/' + u, "[Unit]\n");
            write(unitDir + '/' + u + QStringLiteral(".d/override.conf"), "o\n");
        }
        m.reloadRc = 0;
        const auto r = renameProfileAndServices(path, unitDir, source, destination, m.runner(), {});
        QVERIFY2(r.renamed, qPrintable(r.error));
        QCOMPARE(r.units.removed, files);
        for (const QString &f : files) QVERIFY(!QFileInfo::exists(f));
        QCOMPARE(listInstances(path), QStringList{destination});
        QCOMPARE(loadInstance(path, destination).display.width, std::optional<int>(720));
    }

    // A name whose login unit fits but whose watcher drop-in cannot exist is refused, as
    // `service --remove` refuses it; one too long for any unit has none and is simply renamed.
    void renameProfileWithTooLongNames() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString tooLong(240, QLatin1Char('n')), noUnit(300, QLatin1Char('m'));
        write(path, "[Instance-" + tooLong.toUtf8() + "]\nwidth=1\n[Instance-" + noUnit.toUtf8() +
                        "]\nwidth=2\n");
        const QByteArray before = read(path);
        const QString unit = unitDir + '/' + serviceUnitNames(tooLong).first();
        write(unit, "[Unit]\n");
        FakeManager m;
        const auto refused = renameProfileAndServices(path, unitDir, tooLong, QStringLiteral("q"),
                                                      m.runner(), {});
        QVERIFY(!refused.renamed);
        QVERIFY2(refused.error.contains(QStringLiteral("too long to name a unit")),
                 qPrintable(refused.error));
        QCOMPARE(read(path), before);
        QCOMPARE(read(unit), QByteArray("[Unit]\n"));
        const auto renamed = renameProfileAndServices(path, unitDir, noUnit, QStringLiteral("q"),
                                                      m.runner(), {});
        QVERIFY2(renamed.renamed, qPrintable(renamed.error));
        QVERIFY(m.calls.isEmpty());
        QCOMPARE(listInstances(path), (QStringList{tooLong, QStringLiteral("q")}));
    }

    // Saving fails after the units went: the write itself, or another program that took the new
    // name while they were being stopped.
    void renameProfileReportsSettingsFailure_data() {
        QTest::addColumn<bool>("nameTaken");
        QTest::newRow("cannot save") << false;
        QTest::newRow("new name taken meanwhile") << true;
    }
    void renameProfileReportsSettingsFailure() {
        QFETCH(bool, nameTaken);
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString path = rc(dir);
        const QString backup = dir.filePath(QStringLiteral("original"));
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString p = QStringLiteral("p"), q = QStringLiteral("q");
        seedProfiles(path, unitDir);
        const QByteArray before = read(path);
        const QByteArray taken = before + "\n[Instance-q]\nwidth=1\n";
        const QStringList files = serviceFiles(unitDir, p);
        FakeManager m;
        m.allPresent(p);
        const UnitCommandRunner inner = m.runner();
        const UnitCommandRunner run = [&](const QStringList &v) {
            if (nameTaken && v.contains(QStringLiteral("daemon-reload"))) write(path, taken);
            return inner(v);
        };
        int hooks = 0;
        const auto r = renameProfileAndServices(path, unitDir, p, q, run, [&](const QString &) {
            ++hooks;
            QVERIFY(QFile::rename(path, backup));
            QVERIFY(QDir().mkdir(path));
        });
        QVERIFY(!r.renamed);
        QVERIFY(r.units.ok);
        QCOMPARE(hooks, nameTaken ? 0 : 1);
        QCOMPARE(r.units.removed, files);
        QCOMPARE(r.error, (nameTaken ? QStringLiteral("Profile 'q' already exists.")
                                     : QStringLiteral("Could not save the renamed profile 'q'.")) +
                              QStringLiteral("\nAlready removed (not restored):\n") +
                              files.join('\n'));
        QCOMPARE(read(nameTaken ? path : backup), nameTaken ? taken : before);
        expectUnrelatedIntact(nameTaken ? path : backup, unitDir);
    }

    // No systemctl at all: the files are only files. They go, and the result says that nothing was
    // there to stop, so the workspace does not speak of a device put to sleep.
    void renameProfileWithNoServiceManager() {
        QTemporaryDir dir(renameDirTemplate_);
        QVERIFY(dir.isValid());
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        const QString path = rc(dir);
        const QString p = QStringLiteral("p"), q = QStringLiteral("q");
        seedProfiles(path, unitDir);
        const QStringList files = serviceFiles(unitDir, p);
        FakeManager m;
        m.noManager = true;
        const auto r = renameProfileAndServices(path, unitDir, p, q, m.runner(), {});
        QVERIFY2(r.renamed, qPrintable(r.error));
        QVERIFY(r.units.noServiceManager);
        QCOMPARE(m.calls.size(), 1);
        QCOMPARE(r.units.removed, files);
        QCOMPARE(listInstances(path), (QStringList{QStringLiteral("other"), q}));
        expectUnrelatedIntact(path, unitDir);
    }

private:
    // The six paths `remora service` and `systemctl edit` can leave for a profile, in the order
    // removal takes them.
    static QStringList serviceFiles(const QString &unitDir, const QString &profile) {
        QStringList out;
        for (const QString &u : serviceUnitNames(profile))
            out << unitDir + '/' + u << unitDir + '/' + u + QStringLiteral(".d");
        return out;
    }

    // Renaming p, which has all its unit files, is refused in renameProfile's words, with no
    // manager call, no menu step and every unit file intact. renameProfile is not asked for the
    // words here: QSettings reports a malformed file only the first time a process reads it.
    static void expectServicesRenameRefused(const QTemporaryDir &dir, const QString &path,
                                            const QString &newName, const QString &error) {
        const QString p = QStringLiteral("p");
        const QString unitDir = dir.filePath(QStringLiteral("units"));
        for (const QString &u : serviceUnitNames(p)) {
            write(unitDir + '/' + u, "[Unit]\n");
            write(unitDir + '/' + u + QStringLiteral(".d/override.conf"), "o\n");
        }
        FakeManager m;
        m.allPresent(p);
        int hooks = 0;
        const ProfileServicesRenameResult r = renameProfileAndServices(
            path, unitDir, p, newName, m.runner(), [&](const QString &) { ++hooks; });
        QVERIFY(!r.renamed);
        QCOMPARE(r.error, error);
        QCOMPARE(hooks, 0);
        QVERIFY(m.calls.isEmpty());
        QVERIFY(r.units.removed.isEmpty());
        for (const QString &u : serviceUnitNames(p)) {
            QCOMPARE(read(unitDir + '/' + u), QByteArray("[Unit]\n"));
            QCOMPARE(read(unitDir + '/' + u + QStringLiteral(".d/override.conf")), QByteArray("o\n"));
        }
    }

    static void expectRenameRefused(const QString &path, const QString &source,
                                    const QString &destination) {
        bool called = false;
        const auto result = renameProfile(path, source, destination,
                                          [&](const QString &) { called = true; });
        QVERIFY(!result.ok);
        QVERIFY(!result.error.isEmpty());
        QVERIFY(!called);
    }

    // Profiles p (to delete) and other, [Defaults], p's three units each with a drop-in, other's
    // units, and lookalikes that must survive.
    static void seedProfiles(const QString &path, const QString &unitDir) {
        {
            QSettings s(path, QSettings::IniFormat);
            s.setValue("Instance-p/width", 720);
            s.setValue("Instance-other/width", 800);
            s.setValue("Defaults/fps", 60);
            s.sync();
        }
        for (const QString &u : serviceUnitNames(QStringLiteral("p"))) {
            write(unitDir + '/' + u, "[Unit]\n");
            write(unitDir + '/' + u + QStringLiteral(".d/override.conf"), "o\n");
        }
        for (const QString &u : serviceUnitNames(QStringLiteral("other"))) {
            write(unitDir + '/' + u, "[Unit]\n");
            write(unitDir + '/' + u + QStringLiteral(".d/override.conf"), "o\n");
        }
        write(unitDir + QStringLiteral("/remora-pp.service"), "k\n");
        write(unitDir + QStringLiteral("/unrelated.service"), "k\n");
    }
    static void expectUnrelatedIntact(const QString &path, const QString &unitDir) {
        QSettings s(path, QSettings::IniFormat);
        QCOMPARE(s.value("Instance-other/width").toInt(), 800);
        QCOMPARE(s.value("Defaults/fps").toInt(), 60);
        for (const QString &u : serviceUnitNames(QStringLiteral("other"))) {
            QCOMPARE(read(unitDir + '/' + u), QByteArray("[Unit]\n"));
            QCOMPARE(read(unitDir + '/' + u + QStringLiteral(".d/override.conf")), QByteArray("o\n"));
        }
        QVERIFY(QFileInfo::exists(unitDir + QStringLiteral("/remora-pp.service")));
        QVERIFY(QFileInfo::exists(unitDir + QStringLiteral("/unrelated.service")));
    }

    static void write(const QString &p, const QByteArray &data) {
        QVERIFY(QDir().mkpath(QFileInfo(p).absolutePath()));
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(data);
    }
    static QByteArray read(const QString &p) {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    // A systemd --user manager modelled per unit, independently of any file on disk: what it has
    // loaded, whether it runs, and how disable / stop / show answer.
    struct FakeManager {
        struct Unit {
            QString load, active;
            int disableRc = 0, stopRc = 0;
            QString stopErr;
            bool overrideQuery = false;
            int queryRc = 0;
            QString queryOut;
            int enableRc = 0;
        };
        QMap<QString, Unit> units;
        int reloadRc = 0;
        QString unitDir;  // when set, disable records whether the unit's file was still there
        QList<QStringList> calls;
        QMap<QString, bool> fileExistedAtDisable;

        // Every unit of the test's absent profiles not modelled yet: explicitly not-found and
        // inactive, with disable failing the way it does for a unit that has no file.
        void restAbsent() {
            QStringList all = serviceUnitNames(QStringLiteral("gone"));
            all += serviceUnitNames(QStringLiteral("../../etc"));
            for (const QString &u : all)
                if (!units.contains(u))
                    units[u] = {QStringLiteral("not-found"), QStringLiteral("inactive"), 1, 0};
        }
        void absent(const QString &profile) {
            for (const QString &u : serviceUnitNames(profile))
                units[u] = {QStringLiteral("not-found"), QStringLiteral("inactive"), 1, 0};
        }
        void allPresent(const QString &profile) {
            for (const QString &u : serviceUnitNames(profile))
                units[u] = {QStringLiteral("loaded"), QStringLiteral("active"), 0, 0};
        }
        bool ran(const QString &verb, const QString &unit) const {
            for (const QStringList &c : calls)
                if (c.size() > 2 && c[2] == verb && (unit.isEmpty() || c.last() == unit)) return true;
            return false;
        }
        // No systemctl on this machine at all: every call is the spawner's could-not-start.
        bool noManager = false;
        UnitCommandRunner runner() {
            return [this](const QStringList &v) -> UnitCommandResult {
                calls << v;
                if (noManager)
                    return {kNoServiceManagerRc, {}, QStringLiteral("failed to start systemctl")};
                if (v.size() < 3 || v[0] != QLatin1String("systemctl") ||
                    v[1] != QLatin1String("--user"))
                    return {99, {}, QStringLiteral("unexpected argv")};
                const QString verb = v[2];
                if (verb == QLatin1String("daemon-reload"))
                    return {reloadRc, {}, reloadRc ? QStringLiteral("reload refused") : QString()};
                const QString unit = v.last();
                if (!units.contains(unit)) return {99, {}, QStringLiteral("unmodelled unit")};
                Unit &u = units[unit];
                if (verb == QLatin1String("enable")) {
                    if (u.enableRc != 0)
                        return {u.enableRc, {},
                                QStringLiteral("a warning\nFailed to enable unit: %1 refused\n")
                                    .arg(unit)};
                    return {0, {}, QStringLiteral("Created symlink for %1\n").arg(unit)};
                }
                if (verb == QLatin1String("disable")) {
                    if (!unitDir.isEmpty())
                        fileExistedAtDisable[unit] = QFileInfo::exists(unitDir + '/' + unit);
                    if (u.disableRc != 0)
                        return {u.disableRc, {},
                                QStringLiteral("Failed to disable unit: Unit file %1 does not "
                                               "exist.").arg(unit)};
                    u.active = QStringLiteral("inactive");
                    return {};
                }
                if (verb == QLatin1String("stop")) {
                    if (u.stopRc != 0) return {u.stopRc, {}, u.stopErr};
                    u.active = QStringLiteral("inactive");
                    return {};
                }
                if (verb == QLatin1String("show")) {
                    if (u.overrideQuery)
                        return {u.queryRc, u.queryOut,
                                u.queryRc ? QStringLiteral("Failed to connect to bus") : QString()};
                    return {0, QStringLiteral("LoadState=%1\nActiveState=%2\n").arg(u.load, u.active),
                            {}};
                }
                return {99, {}, QStringLiteral("unexpected verb")};
            };
        }
    };
};

QTEST_MAIN(TestStore)
#include "test_store.moc"

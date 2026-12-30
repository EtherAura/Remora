#include "core/ManagedHost.h"
#include "core/PublicImage.h"
#include "core/Resolver.h"  // profileSlug — the container name derives from the profile's own name
#include "core/SourcePatches.h"
#include "store/Store.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>

namespace remora {

QString defaultRemorarcPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/remorarc";
}

static QStringList splitList(const QString &s) {
    return s.split(QLatin1Char(' '), Qt::SkipEmptyParts);
}

static std::optional<bool> parseBool(const QVariant &value) {
    const QString text = value.toString().trimmed();
    if (text == QLatin1String("1") || text.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0)
        return true;
    if (text == QLatin1String("0") || text.compare(QLatin1String("false"), Qt::CaseInsensitive) == 0)
        return false;
    return std::nullopt;
}

// Input device names contain spaces ("Keychron K8 Pro Keyboard"), so the space-separated form the
// token lists above use cannot carry them: every multi-word name split back into one bogus entry
// per word, and the picker then showed those fragments as stale "not connected" rows. A newline is
// the one character an evdev name cannot hold — /proc/bus/input/devices prints one name per line —
// and QSettings escapes it as \n, so the value still occupies a single line in remorarc.
// A legacy space-joined value is deliberately NOT re-split here: the boundaries are unrecoverable
// from the string alone. It comes back as one entry, which the UI reconciles against the devices
// the host actually reports (see splitJoinedNames in MainWindow.cpp).
static QStringList splitNames(const QString &s) {
    return s.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

// QSettings reads unquoted commas in INI values as a QStringList, whose toString() is empty.
// Rejoin the parts for shortcut_mod and key_bind, and keep an invalid gpu_mode whole for preflight.
static QString commaJoined(const QVariant &v) {
    return v.userType() == QMetaType::QStringList ? v.toStringList().join(QLatin1Char(','))
                                                  : v.toString();
}

static QStringList listInstances(const QSettings &s) {
    QStringList out;
    for (const QString &g : s.childGroups())
        if (g.startsWith(QLatin1String("Instance-"))) out << g.mid(9);
    out.sort();
    return out;
}

QStringList listInstances(const QString &path) {
    return listInstances(QSettings(path, QSettings::IniFormat));
}

QString activeInstance(const QString &path, const QString &fallback) {
    QSettings s(path, QSettings::IniFormat);
    // NB: NOT "General/" — QSettings reserves the [General] section (escaped to [%General]), so a
    // literal [General] group written by hand or another tool is never read back. Use [Remora].
    return s.value(QStringLiteral("Remora/active_instance"), fallback).toString();
}

void setActiveInstance(const QString &path, const QString &name) {
    QSettings s(path, QSettings::IniFormat);
    s.setValue(QStringLiteral("Remora/active_instance"), name);
    s.sync();
}

RemoraConfig newProfileConfig(int androidVersion) {
    RemoraConfig cfg;
    cfg.image.androidVersion = androidVersion;
    if (localDockerIsGuest() && androidVersion == kPublicImageAndroidVersion)
        cfg.image.imageTag = kPublicImageTag;
    return cfg;
}

static bool freshGuestStore(const QString &path) {
    // The first Windows launch needs a deployable image. Saved configurations can have Android
    // data even when their image and Android version are implicit, so only seed a fresh store.
    return localDockerIsGuest() && !QFileInfo::exists(path);
}

static auto guestStarterIdentity() {
    // A reinstall can keep the guest disk after losing remorarc. Keep the starter separate
    // from the old Android 16 default container and its ~/remora-data directory.
    return allocateInstanceIdentity(QStringLiteral("default-android-17"), QStringLiteral("~"), {});
}

QStringList linkInstances(const QString &path,
                          const std::function<bool(const QString &container)> &guestRunning) {
    if (!freshGuestStore(path)) return listInstances(path);
    if (!guestRunning(guestStarterIdentity().containerName)) return {};
    return {QStringLiteral("default")};
}

static QString derivedContainerName(const QString &name) {
    return QStringLiteral("remora-%1").arg(profileSlug(name));
}

static RemoraConfig readInstance(QSettings &s, const QString &name) {
    RemoraConfig c;
    if (name == QLatin1String("default") && freshGuestStore(s.fileName())) {
        c = newProfileConfig(kPublicImageAndroidVersion);
        const auto identity = guestStarterIdentity();
        c.backend.containerName = identity.containerName;
        c.backend.dataDir = identity.dataDir;
    }
    const auto readGroup = [&](const QString &group) {
        s.beginGroup(group);
        const auto has = [&](const char *k) { return s.contains(k); };
        const auto readInt = [&](const char *key, std::optional<int> &field) {
            // Parse INI text at int width so values outside that range are rejected.
            bool ok = false;
            const int value = s.value(key).toString().toInt(&ok);
            if (ok)
                field = value;
        };
        const auto readBool = [&](const char *key, std::optional<bool> &field) {
            if (const auto value = parseBool(s.value(key)))
                field = *value;
        };
        if (has("backend")) {
            const QString raw = s.value("backend").toString();
            c.backend.backend = backendFromString(raw);
            // Sticky across the layered read: [Defaults] then [Instance-x], and a profile that says
            // vm in either place is a vm profile.
            c.backend.retiredVmBackend = c.backend.retiredVmBackend || isRetiredVmBackend(raw);
        }
        if (has("ssh_host")) c.backend.sshHost = s.value("ssh_host").toString();
        if (has("container_name")) c.backend.containerName = s.value("container_name").toString();
        if (has("data_dir")) c.backend.dataDir = s.value("data_dir").toString();
        if (has("data_base_dir")) c.backend.dataBaseDir = s.value("data_base_dir").toString();
        if (has("data_sync_dir")) c.backend.dataSyncDir = s.value("data_sync_dir").toString();
        readInt("host_adb_port", c.backend.hostAdbPort);
        if (has("adb_bind")) c.backend.adbBindAddress = s.value("adb_bind").toString().trimmed();
        if (has("guest_accel")) c.backend.guestAccel = s.value("guest_accel").toString().trimmed();
        readInt("guest_memory_mb", c.backend.guestMemoryMb);
        readInt("guest_cpus", c.backend.guestCpus);
        readInt("width", c.display.width);
        readInt("height", c.display.height);
        readInt("dpi", c.display.dpi);
        readInt("fps", c.display.fps);
        readInt("max_fps", c.display.maxFps);
        readBool("use_memfd", c.display.useMemfd);
        if (has("timezone")) c.display.timezone = s.value("timezone").toString();
        // animator_scale / window_animation_scale / transition_animation_scale are RETIRED keys:
        // Remora no longer pins the animation durations, so Developer options owns them. An old
        // profile's values are read by nobody and rewritten by nobody.
        if (has("gpu_mode")) {
            // Unrecognised is kept aside for preflight to refuse, never defaulted. A later layer
            // that names a valid mode clears it: [Instance-x] overrides [Defaults] as usual.
            const QString raw = commaJoined(s.value("gpu_mode")).trimmed();
            if (const auto m = gpuModeFromString(raw)) {
                c.gpu.mode = *m;
                c.gpu.unrecognisedMode.reset();
            } else if (!raw.isEmpty()) {
                c.gpu.unrecognisedMode = raw;
            }
        }
        if (has("gpu_node")) c.gpu.gpuNode = s.value("gpu_node").toString();
        if (has("gpu_driver")) c.gpu.gpuDriver = s.value("gpu_driver").toString();
        if (has("gralloc")) c.gpu.gralloc = s.value("gralloc").toString();
        if (has("hwcomposer")) c.gpu.hwcomposer = s.value("hwcomposer").toString();
        if (has("vulkan")) c.gpu.vulkan = s.value("vulkan").toString();
        if (has("va_driver")) c.gpu.vaDriver = s.value("va_driver").toString();
        if (has("camera_devices"))
            c.input.cameraDevices = splitList(s.value("camera_devices").toString());
        readBool("cpufreq_topology", c.input.cpufreqTopology);
        readBool("venus", c.gpu.venus);
        if (has("venus_socket_dir")) c.gpu.venusSocketDir = s.value("venus_socket_dir").toString();
        if (has("venus_lib_dir")) c.gpu.venusLibDir = s.value("venus_lib_dir").toString();
        if (has("venus_server")) c.gpu.venusServerPath = s.value("venus_server").toString();
        if (has("image_tag")) c.image.imageTag = s.value("image_tag").toString();
        if (has("features")) c.image.features = splitList(s.value("features").toString());
        readInt("android_version", c.image.androidVersion);
        if (has("build_host")) c.image.buildHost = s.value("build_host").toString();
        if (has("source_host")) c.image.sourceHost = s.value("source_host").toString();
        if (has("build_dir")) c.image.buildDir = s.value("build_dir").toString();
        if (has("source_tree")) c.image.sourceTree = s.value("source_tree").toString();
        if (has("source_kind")) c.image.sourceKind = s.value("source_kind").toString();
        readBool("source_pinned", c.image.sourcePinned);
        readInt("build_nice", c.image.buildNice);
        readInt("build_jobs", c.image.buildJobs);
        readInt("build_mem_gib", c.image.buildMemGiB);
        readInt("soong_mem_gib", c.image.soongMemGiB);
        if (has("source_repo")) c.image.sourceRepo = s.value("source_repo").toString();
        if (has("source_ref")) c.image.sourceRef = s.value("source_ref").toString();
        if (has("built_commit")) c.image.builtCommit = s.value("built_commit").toString();
        if (has("built_recipe")) c.image.builtRecipe = s.value("built_recipe").toString();
        // Through the retirement map on the way in: source_patches is a PIN, so a key that has
        // been absorbed into another entry would otherwise silently drop that capability from
        // every profile saved before the consolidation (bd remora-82c.5).
        if (has("source_patches"))
            c.image.sourcePatches =
                canonicalPatchKeys(splitList(s.value("source_patches").toString()));
        if (has("arch_variant")) c.image.archVariant = s.value("arch_variant").toString();
        readBool("google_play", c.image.googlePlay);
        if (has("play_terms")) c.image.playTerms = s.value("play_terms").toString();
        if (has("addons")) c.image.addons = splitList(s.value("addons").toString());
        if (has("output_dir")) c.image.outputDir = s.value("output_dir").toString();
        if (has("network_mode")) c.network.networkMode = s.value("network_mode").toString();
        if (has("docker_network")) c.network.dockerNetwork = s.value("docker_network").toString();
        if (has("macvlan_ip")) c.network.macvlanIp = s.value("macvlan_ip").toString();
        if (has("macvlan_parent")) c.network.macvlanParent = s.value("macvlan_parent").toString();
        if (has("macvlan_subnet")) c.network.macvlanSubnet = s.value("macvlan_subnet").toString();
        if (has("macvlan_gateway"))
            c.network.macvlanGateway = s.value("macvlan_gateway").toString();
        if (has("macvlan_range")) c.network.macvlanRange = s.value("macvlan_range").toString();
        readBool("macvlan_host_route", c.network.macvlanHostRoute);
        if (has("macvlan_shim_ip")) c.network.macvlanShimIp = s.value("macvlan_shim_ip").toString();
        if (has("dns")) c.network.dns = splitList(s.value("dns").toString());
        if (has("proxy_type")) c.network.proxyType = s.value("proxy_type").toString();
        if (has("proxy_host")) c.network.proxyHost = s.value("proxy_host").toString();
        readInt("proxy_port", c.network.proxyPort);
        // THE PRE-CUTOVER LEGACY-KEY READ-FALLBACKS ARE GONE (bd remora-28ix.4 step 4).
        // They loaded a legacy key when the new one was absent, and save() rewrote the profile to
        // the new spelling — so any profile written since the rename already carries the new names
        // and loses nothing. A profile old enough to have only the legacy key falls back to the
        // RESOLVER default for that field, which is the same behaviour as a profile that never set
        // it: nothing silently changes meaning, the setting simply reverts.
        // keyboard_mode / mouse_mode are RETIRED keys — sdk-style input is the only kind.
        if (has("mouse_bind")) c.input.mouseBind = s.value("mouse_bind").toString();
        if (has("shortcut_mod")) c.input.shortcutMod = commaJoined(s.value("shortcut_mod"));
        if (has("key_bind")) c.input.keyBind = commaJoined(s.value("key_bind"));
        readInt("pip_width", c.mirror.pipWidth);
        readInt("pip_height", c.mirror.pipHeight);
        if (has("kbd_identity")) c.input.kbdIdentity = s.value("kbd_identity").toString();
        if (has("shared_inputs")) c.input.sharedInputs = splitNames(s.value("shared_inputs").toString());
        if (has("video_bit_rate")) c.mirror.videoBitRate = s.value("video_bit_rate").toString();
        readBool("audio", c.mirror.audio);
        if (has("video_codec")) c.mirror.videoCodec = s.value("video_codec").toString();
        readBool("hw_decode", c.mirror.hwDecode);
        readBool("host_encode", c.mirror.hostEncode);
        readBool("host_decode", c.mirror.hostDecode);
        // mirror_server_path is RETIRED (bd remora-28ix.5): the v1 jar path is deleted; the
        // device half is the agent the image bakes. Old values are read by nobody and rewritten
        // by nobody.
        readInt("host_encode_max_size", c.mirror.hostEncodeMaxSize);
        readInt("max_size", c.mirror.maxSize);
        // audio_codec / audio_buffer are RETIRED keys — the mirror plays opus and nothing ever
        // emitted either. audio_gain is a RETIRED key — the quiet capture it compensated for is
        // fixed.
        readBool("fullscreen_separate_display", c.mirror.fullscreenSeparateDisplay);
        if (has("fullscreen_display")) c.mirror.fullscreenDisplay = s.value("fullscreen_display").toString();
        if (has("fullscreen_app")) c.mirror.fullscreenApp = s.value("fullscreen_app").toString();
        readBool("desktop_new_window", c.mirror.desktopNewWindow);
        readBool("desktop_menu", c.integration.desktopMenu);
        readBool("appearance_sync", c.integration.appearanceSync);
        if (has("app_modes")) c.integration.appModes = splitList(s.value("app_modes").toString());
        readBool("auto_update_apps", c.integration.autoUpdateApps);
        readInt("auto_update_hours", c.integration.autoUpdateHours);
        if (has("arm_apps")) c.integration.armApps = splitList(s.value("arm_apps").toString());
        readBool("arm_guard", c.integration.armGuard);
        if (has("shared_folders"))
            c.integration.sharedFolders = splitList(s.value("shared_folders").toString());
        if (has("companion_apps"))
            c.integration.companionApps = splitList(s.value("companion_apps").toString());
        if (has("freeform_display")) c.mirror.freeformDisplay = s.value("freeform_display").toString();
        readInt("window_width", c.mirror.windowWidth);
        readInt("window_height", c.mirror.windowHeight);
        readInt("window_x", c.mirror.windowX);
        readInt("window_y", c.mirror.windowY);
        // window_borderless is a RETIRED key — the desktop owns the mirror's frame now.
        readBool("window_fullscreen", c.mirror.windowFullscreen);
        if (has("mirror_extra")) c.mirror.extra = splitList(s.value("mirror_extra").toString());
        readBool("use_overlayfs", c.advanced.useOverlayfs);
        // multi_audio_focus is a RETIRED key — independent audio is unconditional now.
        readBool("use_codec2", c.advanced.useCodec2);
        readInt("auto_sleep_minutes", c.advanced.autoSleepMinutes);
        if (has("ro_overrides")) c.advanced.roOverrides = splitList(s.value("ro_overrides").toString());
        if (has("root_hiding")) c.advanced.rootHiding = s.value("root_hiding").toString();
        readBool("play_spoof", c.advanced.playSpoof);
        if (has("denylist_packages"))
            c.advanced.denylistPackages = splitList(s.value("denylist_packages").toString());
        s.endGroup();
    };
    readGroup(QStringLiteral("Defaults"));
    readGroup(QStringLiteral("Instance-") + name);
    // A profile that pins no container_name gets one DERIVED FROM ITS OWN NAME, the same
    // remora-<slug> allocateInstanceIdentity() hands a newly created profile. Done here rather
    // than in the resolver because the resolver never sees the profile name and so cannot tell two
    // profiles apart — its per-backend fallbacks are the generic "remora-bm"/"remora-remote",
    // which name no profile at all and collide the moment there is a second one.
    //
    // Deliberately does NOT override an existing pin. The container name is what Remora uses to
    // find a RUNNING instance, and several of its paths are derived from it and fixed at container
    // creation (the venus socket dir is bind-mounted from ~/.cache/remora/venus-<name>), so
    // changing the name of a live instance out from under it desyncs those until the next
    // recreate. An explicit name therefore stays exactly as written, and a rename is a deliberate
    // edit plus a `remora up`.
    // remora-<slug> since the identity rename (bd remora-28ix.4). For a hand-written section that
    // never pinned a name and already runs a pre-rename container, provision's
    // adoptLegacyContainer carries that container across the flip.
    if (!c.backend.containerName.has_value())
        c.backend.containerName = derivedContainerName(name);
    return c;
}

RemoraConfig loadInstance(const QString &path, const QString &name) {
    QSettings s(path, QSettings::IniFormat);
    return readInstance(s, name);
}

// A saved default could disappear during the wait for the very first tick.
AutoSleepProfile::AutoSleepProfile(const QString &path, const QString &name, bool explicitlyNamed)
    : path_(path), name_(name),
      requireSaved_(explicitlyNamed || name != QLatin1String("default") ||
                    listInstances(path).contains(name)) {}

RemoraConfig AutoSleepProfile::reload() {
    const QFileInfo file(path_);
    if (file.exists() && !file.isFile()) return {};
    if (!file.exists() && requireSaved_) return {};

    // QSettings caches parsed keys by path, but not the format error. Give each poll
    // a fresh, private snapshot so even an unchanged broken INI fails every time.
    QTemporaryDir dir;
    if (!dir.isValid()) return {};
    const QString snapshot = dir.filePath(QStringLiteral("snapshot.ini"));
    // Leave the snapshot absent too for the implicit first-run starter.
    if (file.exists() && !QFile::copy(path_, snapshot)) return {};

    QSettings s(snapshot, QSettings::IniFormat);
    if (listInstances(s).contains(name_))
        requireSaved_ = true;
    else if (requireSaved_)
        return {};

    RemoraConfig cfg = readInstance(s, name_);
    if (s.status() != QSettings::NoError) return {};  // INI sections are parsed lazily
    return cfg;
}

void saveInstance(const QString &path, const QString &name, const RemoraConfig &c) {
    QSettings s(path, QSettings::IniFormat);
    // No group remove — write or remove KNOWN keys one by one, and only those. The old
    // remove-then-rewrite destroyed every key the WRITING binary's model lacked, and a stale
    // model is routine: the GUI saves on exit, and a GUI left running across an install keeps
    // pre-install code however new the binary on disk is. It cost a real failure — an old GUI,
    // exiting so its replacement could start, wiped the freshly hand-added audio= on its way out
    // (bd remora-9hvy). The price is that keys RETIRED from the model linger in remorarc
    // instead of evaporating on the next save; loaders already ignore what they don't read.
    // An unset optional normally deletes a known key. The retired backend is an exception below.
    // Read the defaults as the loader reads them, before the instance group opens.
    const QString defaultsGpuMode =
        commaJoined(s.value(QStringLiteral("Defaults/gpu_mode"))).trimmed();
    const bool hasDefaultSharedInputs =
        !splitNames(s.value(QStringLiteral("Defaults/shared_inputs")).toString()).isEmpty();
    const bool retiredVmDefault =
        c.backend.retiredVmBackend &&
        isRetiredVmBackend(s.value(QStringLiteral("Defaults/backend")).toString());
    s.beginGroup(QStringLiteral("Instance-") + name);
    const auto wStr = [&](const char *k, const std::optional<QString> &v) {
        if (v) s.setValue(k, *v);
        else s.remove(k);
    };
    const auto wInt = [&](const char *k, const std::optional<int> &v) {
        if (v) s.setValue(k, *v);
        else s.remove(k);
    };
    const auto wBool = [&](const char *k, const std::optional<bool> &v) {
        if (v) s.setValue(k, *v);
        else s.remove(k);
    };
    const auto wList = [&](const char *k, const QStringList &v) {
        if (!v.isEmpty()) s.setValue(k, v.join(QLatin1Char(' ')));
        else s.remove(k);
    };
    // vm loads as the local backend plus a refusal flag. Writing that backend or removing the
    // key would allow deployment. Keep vm until a different backend is chosen. The workspace
    // clears the optional on unrelated edits, even for a remote override of a vm default.
    const QString rawBackend = s.value("backend").toString();
    const bool keepRetiredVm =
        c.backend.retiredVmBackend && isRetiredVmBackend(rawBackend) &&
        (!c.backend.backend || *c.backend.backend == backendFromString(rawBackend));
    const bool keepRemoteOverride = retiredVmDefault && !c.backend.backend &&
                                    rawBackend.trimmed() == backendToString(Backend::Remote);
    if (!keepRetiredVm && !keepRemoteOverride) {
        if (c.backend.backend) s.setValue("backend", backendToString(*c.backend.backend));
        else s.remove("backend");
    }
    wStr("ssh_host", c.backend.sshHost);
    wStr("container_name", c.backend.containerName);
    wStr("data_dir", c.backend.dataDir);
    wStr("data_base_dir", c.backend.dataBaseDir);
    wStr("data_sync_dir", c.backend.dataSyncDir);
    wInt("host_adb_port", c.backend.hostAdbPort);
    wStr("adb_bind", c.backend.adbBindAddress);
    wStr("guest_accel", c.backend.guestAccel);
    wInt("guest_memory_mb", c.backend.guestMemoryMb);
    wInt("guest_cpus", c.backend.guestCpus);
    wInt("width", c.display.width);
    wInt("height", c.display.height);
    wInt("dpi", c.display.dpi);
    wInt("fps", c.display.fps);
    wInt("max_fps", c.display.maxFps);
    wBool("use_memfd", c.display.useMemfd);
    wStr("timezone", c.display.timezone);
    // While an unrecognised mode is held for preflight to refuse, gpu_mode is left exactly as the
    // file has it, neither written nor removed, wherever the file already yields that diagnostic:
    // a typo in this section keeps its padding (the loader kept it trimmed), and one that
    // lives only in [Defaults] is not copied in. Only a diagnostic the file cannot reproduce, as
    // when a renamed profile is saved under a section with no gpu_mode, is written out, so that
    // section is still refused rather than deploying an inherited mode. An explicit correction
    // clears the diagnostic, and the selected valid mode is saved instead.
    if (c.gpu.unrecognisedMode) {
        if (!s.contains("gpu_mode") && defaultsGpuMode != *c.gpu.unrecognisedMode)
            s.setValue("gpu_mode", *c.gpu.unrecognisedMode);
    } else if (c.gpu.mode) {
        s.setValue("gpu_mode", gpuModeToString(*c.gpu.mode));
    } else {
        s.remove("gpu_mode");
    }
    wStr("gpu_node", c.gpu.gpuNode);
    wStr("gpu_driver", c.gpu.gpuDriver);
    wStr("gralloc", c.gpu.gralloc);
    wStr("hwcomposer", c.gpu.hwcomposer);
    wStr("vulkan", c.gpu.vulkan);
    wStr("va_driver", c.gpu.vaDriver);
    // Not wList: an EXPLICITLY EMPTY list means "cameras off" and must persist as an empty value,
    // where wList's remove-on-empty would silently turn "off" back into "auto" (bd remora-4ei.9).
    if (c.input.cameraDevices.has_value())
        s.setValue("camera_devices", c.input.cameraDevices->join(QLatin1Char(' ')));
    else
        s.remove("camera_devices");
    wBool("cpufreq_topology", c.input.cpufreqTopology);
    wBool("venus", c.gpu.venus);
    wStr("venus_socket_dir", c.gpu.venusSocketDir);
    wStr("venus_lib_dir", c.gpu.venusLibDir);
    wStr("venus_server", c.gpu.venusServerPath);
    wStr("image_tag", c.image.imageTag);
    wList("features", c.image.features);
    wInt("android_version", c.image.androidVersion);
    wStr("build_host", c.image.buildHost);
    wStr("source_host", c.image.sourceHost);
    wStr("build_dir", c.image.buildDir);
    wStr("source_tree", c.image.sourceTree);
    wStr("source_kind", c.image.sourceKind);
    wBool("source_pinned", c.image.sourcePinned);
    wInt("build_nice", c.image.buildNice);
    wInt("build_jobs", c.image.buildJobs);
    wInt("build_mem_gib", c.image.buildMemGiB);
    wInt("soong_mem_gib", c.image.soongMemGiB);
    wStr("source_repo", c.image.sourceRepo);
    wStr("source_ref", c.image.sourceRef);
    wStr("built_commit", c.image.builtCommit);
    wStr("built_recipe", c.image.builtRecipe);
    wList("source_patches", c.image.sourcePatches);
    wStr("arch_variant", c.image.archVariant);
    wBool("google_play", c.image.googlePlay);
    wStr("play_terms", c.image.playTerms);
    wList("addons", c.image.addons);
    wStr("output_dir", c.image.outputDir);
    wStr("network_mode", c.network.networkMode);
    wStr("docker_network", c.network.dockerNetwork);
    wStr("macvlan_ip", c.network.macvlanIp);
    wStr("macvlan_parent", c.network.macvlanParent);
    wStr("macvlan_subnet", c.network.macvlanSubnet);
    wStr("macvlan_gateway", c.network.macvlanGateway);
    wStr("macvlan_range", c.network.macvlanRange);
    wBool("macvlan_host_route", c.network.macvlanHostRoute);
    wStr("macvlan_shim_ip", c.network.macvlanShimIp);
    wList("dns", c.network.dns);
    wStr("proxy_type", c.network.proxyType);
    wStr("proxy_host", c.network.proxyHost);
    wInt("proxy_port", c.network.proxyPort);
    wInt("pip_width", c.mirror.pipWidth);
    wInt("pip_height", c.mirror.pipHeight);
    wStr("kbd_identity", c.input.kbdIdentity);
    // Device names contain spaces. Keep an empty value when removing the key would
    // re-enable devices inherited from [Defaults].
    if (!c.input.sharedInputs.isEmpty() || hasDefaultSharedInputs)
        s.setValue("shared_inputs", c.input.sharedInputs.join(QLatin1Char('\n')));
    else
        s.remove("shared_inputs");
    wStr("mouse_bind", c.input.mouseBind);
    wStr("shortcut_mod", c.input.shortcutMod);
    wStr("key_bind", c.input.keyBind);
    wStr("video_bit_rate", c.mirror.videoBitRate);
    wBool("audio", c.mirror.audio);
    wStr("video_codec", c.mirror.videoCodec);
    wBool("hw_decode", c.mirror.hwDecode);
    wBool("host_encode", c.mirror.hostEncode);
    wBool("host_decode", c.mirror.hostDecode);
    wInt("host_encode_max_size", c.mirror.hostEncodeMaxSize);
    wInt("max_size", c.mirror.maxSize);
    wBool("fullscreen_separate_display", c.mirror.fullscreenSeparateDisplay);
    wStr("fullscreen_display", c.mirror.fullscreenDisplay);
    wStr("fullscreen_app", c.mirror.fullscreenApp);
    wBool("desktop_new_window", c.mirror.desktopNewWindow);
    wBool("desktop_menu", c.integration.desktopMenu);
    wBool("appearance_sync", c.integration.appearanceSync);
    wList("app_modes", c.integration.appModes);
    wBool("auto_update_apps", c.integration.autoUpdateApps);
    wInt("auto_update_hours", c.integration.autoUpdateHours);
    wList("arm_apps", c.integration.armApps);
    wBool("arm_guard", c.integration.armGuard);
    wList("shared_folders", c.integration.sharedFolders);
    wList("companion_apps", c.integration.companionApps);
    wStr("freeform_display", c.mirror.freeformDisplay);
    wInt("window_width", c.mirror.windowWidth);
    wInt("window_height", c.mirror.windowHeight);
    wInt("window_x", c.mirror.windowX);
    wInt("window_y", c.mirror.windowY);
    wBool("window_fullscreen", c.mirror.windowFullscreen);
    wList("mirror_extra", c.mirror.extra);
    wBool("use_overlayfs", c.advanced.useOverlayfs);
    wInt("auto_sleep_minutes", c.advanced.autoSleepMinutes);
    wBool("use_codec2", c.advanced.useCodec2);
    wList("ro_overrides", c.advanced.roOverrides);
    wStr("root_hiding", c.advanced.rootHiding);
    wBool("play_spoof", c.advanced.playSpoof);
    wList("denylist_packages", c.advanced.denylistPackages);
    s.endGroup();
    s.sync();
}


QList<Deployment> loadDeployments(const QString &path) {
    QSettings s(path, QSettings::IniFormat);
    QList<Deployment> out;
    for (const QString &g : s.childGroups()) {
        if (!g.startsWith(QLatin1String("Deployment-"))) continue;
        s.beginGroup(g);
        Deployment d;
        d.name = g.mid(11);
        d.profile = s.value(QStringLiteral("profile")).toString();
        d.host = s.value(QStringLiteral("host")).toString();
        d.image = s.value(QStringLiteral("image")).toString();
        s.endGroup();
        out << d;
    }
    return out;
}

// Removes every `prefix`-group whose name (the part after the prefix, compared exactly) is not in
// keptNames. Kept groups are left alone so the caller can write its known keys into them one by
// one: a whole-group rewrite would drop keys a newer binary added.
static void removeGoneGroups(QSettings &s, QLatin1String prefix, const QStringList &keptNames) {
    for (const QString &g : s.childGroups()) {
        if (!g.startsWith(prefix)) continue;
        if (!keptNames.contains(g.mid(prefix.size()), Qt::CaseSensitive)) s.remove(g);
    }
}

void saveDeployments(const QString &path, const QList<Deployment> &deployments) {
    QSettings s(path, QSettings::IniFormat);
    // an explicitly saved list — even an empty one — must never be re-seeded
    s.setValue(QStringLiteral("Remora/deployments_initialized"), true);
    // Remove only groups whose deployment is GONE; rewriting kept groups whole would destroy
    // keys a newer binary added to them (bd remora-9hvy, same idiom as saveInstance).
    QStringList keptNames;
    for (const Deployment &d : deployments) keptNames << d.name;
    removeGoneGroups(s, QLatin1String("Deployment-"), keptNames);
    for (const Deployment &d : deployments) {
        s.beginGroup(QStringLiteral("Deployment-") + d.name);
        s.setValue(QStringLiteral("profile"), d.profile);
        if (!d.host.isEmpty()) s.setValue(QStringLiteral("host"), d.host);
        else s.remove(QStringLiteral("host"));
        if (!d.image.isEmpty()) s.setValue(QStringLiteral("image"), d.image);
        else s.remove(QStringLiteral("image"));
        s.endGroup();
    }
    s.sync();
}

bool deleteInstance(const QString &path, const QString &name) {
    // Reading a directory can leave QSettings with an empty cache even after the original
    // file is moved back unchanged. A retry would then have no keys to remove.
    if (QFileInfo(path).isDir()) return false;
    QSettings s(path, QSettings::IniFormat);
    s.remove(QStringLiteral("Instance-") + name);
    s.sync();
    return s.status() == QSettings::NoError;
}

static QStringList groupKeys(QSettings &s, const QString &group) {
    s.beginGroup(group);
    const QStringList keys = s.allKeys();
    s.endGroup();
    return keys;
}

// Why a rename must be refused, or empty when it may go ahead. It only reads, so
// renameProfileAndServices can ask before it touches a unit.
static QString renameRefusal(const QString &path, const QString &oldName, const QString &newName) {
    const QFileInfo file(path);
    const auto sharedWrite = QFile::WriteGroup | QFile::WriteOther;
    if (file.isSymLink() && (QFileInfo(file.absolutePath()).permissions() & sharedWrite))
        return QStringLiteral("Cannot rename profiles through a settings link "
                              "in a shared directory.");
    if (!file.isFile()) return QStringLiteral("Could not find the profile settings file.");

    QSettings s(path, QSettings::IniFormat);
    const QStringList saved = listInstances(s);
    if (s.status() != QSettings::NoError)
        return QStringLiteral("Could not read the saved profiles.");
    if (!saved.contains(oldName))
        return QStringLiteral("Profile '%1' does not exist.").arg(oldName);
    // QSettings treats '/' as a group separator, so even "b/" would write into profile "b".
    if (newName.trimmed().isEmpty() || newName.contains(QLatin1Char('/')))
        return QStringLiteral("Enter a non-empty profile name without '/'.");
    // On Windows a differently cased name can still address the same INI group.
    if (saved.contains(newName) || !groupKeys(s, QStringLiteral("Instance-") + newName).isEmpty())
        return QStringLiteral("Profile '%1' already exists.").arg(newName);
    if (!s.isWritable()) return QStringLiteral("Could not write the saved profiles.");
    return {};
}

ProfileRenameResult renameProfile(const QString &path, const QString &oldName,
                                  const QString &newName,
                                  const std::function<void(const QString &)> &beforeRename) {
    const QString refusal = renameRefusal(path, oldName, newName);
    if (!refusal.isEmpty()) return {false, refusal};

    QSettings s(path, QSettings::IniFormat);
    const QString oldGroup = QStringLiteral("Instance-") + oldName;
    const QString oldPrefix = oldGroup + QLatin1Char('/');
    const QString newPrefix = QStringLiteral("Instance-") + newName + QLatin1Char('/');
    const QStringList keys = groupKeys(s, oldGroup);
    // A hand-written profile may have no pin. Keep it attached to the same running container.
    const bool pinContainer = !s.contains(oldPrefix + QStringLiteral("container_name")) &&
                              !s.contains("Defaults/container_name");
    const bool active = activeInstance(path) == oldName;

    if (beforeRename) beforeRename(oldName);
    // Move the stored keys directly. A load/save round trip would discard unknown keys and
    // copy inherited defaults into the renamed profile.
    for (const QString &key : keys)
        s.setValue(newPrefix + key, s.value(oldPrefix + key));
    if (pinContainer)
        s.setValue(newPrefix + QStringLiteral("container_name"), derivedContainerName(oldName));
    s.remove(oldGroup);
    if (active) s.setValue(QStringLiteral("Remora/active_instance"), newName);
    s.sync();
    if (s.status() != QSettings::NoError)
        return {false, QStringLiteral("Could not save the renamed profile '%1'.").arg(newName)};
    return {true, {}};
}

QList<ImageSource> loadImageSources(const QString &path) {
    QSettings s(path, QSettings::IniFormat);
    QList<ImageSource> out;
    for (const QString &g : s.childGroups()) {
        if (!g.startsWith(QLatin1String("Source-"))) continue;
        const QString name = g.mid(7);
        s.beginGroup(g);
        ImageSource src;
        src.name = name;
        src.enabled = s.value("enabled", true).toBool();
        src.tags = splitList(s.value("tags").toString());
        src.location = s.value("location").toString().trimmed();
        s.endGroup();
        // A record with neither tags nor a location describes nothing. Real ones exist: the
        // retired built-ins (the upstream catalog, the erstt pair, Self-built — bd remora-2ylt)
        // persisted an enabled flag under their names, and those records would resurface here as
        // empty custom sources forever, since save rewrites what load returns. Dropped instead —
        // deleting a source stays possible, resurrecting one does not.
        if (src.tags.isEmpty() && src.location.isEmpty()) continue;
        out << src;
    }
    return out;
}

void saveImageSources(const QString &path, const QList<ImageSource> &sources) {
    QSettings s(path, QSettings::IniFormat);
    // Remove only groups whose source is GONE (deleting stays possible); kept groups get their
    // known keys written individually, so keys a newer binary added survive an older one's save
    // (bd remora-9hvy — location= was one save away from exactly that).
    QStringList keptNames;
    for (const ImageSource &src : sources) keptNames << src.name;
    removeGoneGroups(s, QLatin1String("Source-"), keptNames);
    for (const ImageSource &src : sources) {
        s.beginGroup(QStringLiteral("Source-") + src.name);
        s.setValue("enabled", src.enabled);
        s.setValue("tags", src.tags.join(QLatin1Char(' ')));
        if (src.location.isEmpty())
            s.remove("location");
        else
            s.setValue("location", src.location);
        s.endGroup();
    }
    s.sync();
}

QString serviceUnitInstance(const QString &profile) {
    QString n = profile;
    n.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")), QStringLiteral("-"));
    return n;
}

QStringList serviceUnitNames(const QString &profile) {
    const QString n = serviceUnitInstance(profile);
    return {QStringLiteral("remora-%1.service").arg(n),
            QStringLiteral("remora-updater-%1.service").arg(n),
            QStringLiteral("remora-autosleep-%1.service").arg(n)};
}

// Why no unit can be named after `name` at all, or empty.
static QString unitNameRefusal(const QString &name) {
    if (name.isEmpty()) return QStringLiteral("a profile name is required");
    // The longest name removal touches is the watcher's drop-in directory; a file name is 255 bytes.
    if (QStringLiteral("remora-autosleep-%1.service.d").arg(serviceUnitInstance(name)).size() > 255)
        return QStringLiteral("'%1' is too long to name a unit").arg(name);
    return {};
}

// The first unit of `name` that a different known profile has too, and that profile.
struct SharedUnit {
    QString unit, profile;
};
static SharedUnit sharedUnit(const QString &name, const QStringList &knownProfiles) {
    const QStringList mine = serviceUnitNames(name);
    for (const QString &other : knownProfiles) {
        if (other == name) continue;
        for (const QString &u : serviceUnitNames(other))
            if (mine.contains(u)) return {u, other};
    }
    return {};
}

QString serviceRemovalRefusal(const QString &name, const QStringList &knownProfiles) {
    const QString unusable = unitNameRefusal(name);
    if (!unusable.isEmpty()) return unusable;
    const SharedUnit shared = sharedUnit(name, knownProfiles);
    if (shared.unit.isEmpty()) return {};
    return QStringLiteral("the units of '%1' include %2, which belongs to profile '%3' "
                          "— nothing was removed")
        .arg(name, shared.unit, shared.profile);
}

namespace {

// One double-quoted word of an ExecStart= or ExecStop= line. systemd undoes C escapes inside the
// quotes and then expands % specifiers.
QString unitWord(QString s) {
    s.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));  // first: the lines below add backslashes
    s.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    s.replace(QLatin1Char('\n'), QStringLiteral("\\n"));
    s.replace(QLatin1Char('\r'), QStringLiteral("\\r"));
    s.replace(QLatin1Char('%'), QStringLiteral("%%"));
    return QLatin1Char('"') + s + QLatin1Char('"');
}

// The texts of serviceUnitNames(profile), in the same order.
QStringList serviceUnitTexts(const QString &profile, const QString &program) {
    // systemd expands variables in the arguments, but not in the program path.
    const QString exe = unitWord(program);
    QString arg = unitWord(profile);
    arg.replace(QLatin1Char('$'), QStringLiteral("$$"));
    // A comment is not interpreted, but a line break would end it.
    QString plain = profile;
    plain.replace(QLatin1Char('\n'), QLatin1Char(' ')).replace(QLatin1Char('\r'), QLatin1Char(' '));
    // Description= expands % and nothing else, so a backslash or quote stands for itself. A
    // backslash that ends the line would join the next line to it: quote such a name, so that the
    // line ends in the quote. systemd may drop trailing blanks before it looks, hence trimmed().
    QString desc = plain;
    desc.replace(QLatin1Char('%'), QStringLiteral("%%"));
    if (desc.trimmed().endsWith(QLatin1Char('\\')))
        desc = QLatin1Char('"') + desc + QLatin1Char('"');
    // PATH: systemd user units don't include ~/.local/bin by default. The unit's own commands run
    // by absolute path (and so does the mirror, which is this binary), but the host tools a
    // deploy shells out to are found through PATH, and a user-local install of them lives there.
    const QString up =
        QStringLiteral(
            "# Generated by `remora service` — bring the '%4' device up at login.\n"
            "[Unit]\n"
            "Description=Remora Android device — %1\n"
            "After=graphical-session.target\n"
            "PartOf=graphical-session.target\n"
            "\n"
            "[Service]\n"
            "Type=oneshot\n"
            "RemainAfterExit=yes\n"
            "Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin\n"
            "# up = attach-or-deploy with the one-window boot splash; a sleeping device\n"
            "# wakes in ~1s. The mirror detaches and outlives this oneshot.\n"
            "ExecStart=%2 up %3\n"
            "# logout/stop: freeze the device in place — zero CPU, session preserved\n"
            "ExecStop=%2 sleep %3\n"
            "TimeoutStartSec=600\n"
            "\n"
            "[Install]\n"
            "WantedBy=graphical-session.target\n")
            .arg(desc, exe, arg, plain);
    // Companion long-running watcher: serves the in-Android updater (Settings -> System ->
    // Remora Updater) — when the user taps Apply on the device, this recreates the container
    // onto the new image. Its own unit: the main unit is a oneshot and must not block on a loop.
    const QString updater =
        QStringLiteral(
            "# Generated by `remora service` — host half of the in-Android updater.\n"
            "[Unit]\n"
            "Description=Remora update watcher — %1\n"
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
            "ExecStart=%2 update-watch %3\n"
            "Restart=on-failure\n"
            "RestartSec=30\n"
            "\n"
            "[Install]\n"
            "WantedBy=graphical-session.target\n")
            .arg(desc, exe, arg);
    // Idle watcher: freezes the device after auto_sleep_minutes with no mirror client attached.
    // Installed unconditionally and cheap when the knob is unset — it re-reads the config every
    // tick, so the GUI toggle takes effect without touching systemd again.
    const QString autoSleep =
        QStringLiteral(
            "# Generated by `remora service` — auto-sleep idle watcher.\n"
            "[Unit]\n"
            "Description=Remora auto-sleep watcher — %1\n"
            "After=graphical-session.target\n"
            "PartOf=graphical-session.target\n"
            "\n"
            "[Service]\n"
            "Type=simple\n"
            "Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin\n"
            "ExecStart=%2 auto-sleep %3\n"
            "Restart=on-failure\n"
            "RestartSec=30\n"
            "\n"
            "[Install]\n"
            "WantedBy=graphical-session.target\n")
            .arg(desc, exe, arg);
    return {up, updater, autoSleep};
}

// Write a unit file in full. Buffered data can still fail at flush or close, so both count.
bool writeUnit(const QString &path, const QByteArray &text, QString &err) {
    QFile f(path);
    bool ok = f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(text) == text.size() &&
              f.flush();
    QString why = f.errorString();
    f.close();
    if (ok && f.error() != QFileDevice::NoError) {
        ok = false;
        why = f.errorString();
    }
    if (!ok) err = QStringLiteral("could not write %1 (%2)").arg(path, why);
    return ok;
}

// The last non-empty line of a systemctl message, bounded, for a one-line diagnostic.
QString lastLine(const QString &s) {
    const QStringList lines = s.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QString l = lines.isEmpty() ? QString() : lines.last().trimmed();
    if (l.size() > 200) l = l.left(200) + QStringLiteral("…");
    return l.isEmpty() ? QStringLiteral("no message") : l;
}

struct UnitState {
    bool known = false;  // the query ran and answered both properties
    QString load, active;
    bool absent() const {
        return known && load == QLatin1String("not-found") && active == QLatin1String("inactive");
    }
    QString describe() const {
        return known ? QStringLiteral("manager reports LoadState=%1 ActiveState=%2").arg(load, active)
                     : QStringLiteral("manager state unknown");
    }
};

UnitState queryUnit(const UnitCommandRunner &run, const QString &unit) {
    const UnitCommandResult r = run({QStringLiteral("systemctl"), QStringLiteral("--user"),
                                     QStringLiteral("show"), QStringLiteral("--property=LoadState"),
                                     QStringLiteral("--property=ActiveState"), unit});
    UnitState st;
    if (r.rc != 0) return st;
    bool haveLoad = false, haveActive = false;
    for (const QString &line : r.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QString t = line.trimmed();
        if (t.startsWith(QLatin1String("LoadState="))) {
            st.load = t.mid(10);
            haveLoad = true;
        } else if (t.startsWith(QLatin1String("ActiveState="))) {
            st.active = t.mid(12);
            haveActive = true;
        }
    }
    st.known = haveLoad && haveActive && !st.load.isEmpty() && !st.active.isEmpty();
    return st;
}

// Delete path without following any symlink: a link (to a file or a directory, broken or not) is
// unlinked, a real directory is emptied the same way and removed.
bool unlinkTree(const QString &path, QString &err) {
    const QFileInfo fi(path);
    if (!fi.isSymLink() && !fi.exists()) return true;
    if (fi.isSymLink() || !fi.isDir()) {
        if (QFile::remove(path)) return true;
        err = QStringLiteral("could not delete %1").arg(path);
        return false;
    }
    const QFileInfoList entries = QDir(path).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const QFileInfo &e : entries)
        if (!unlinkTree(e.absoluteFilePath(), err)) return false;
    if (QDir().rmdir(path)) return true;
    err = QStringLiteral("could not delete %1").arg(path);
    return false;
}

// What removal deletes for one unit: its file and its drop-in directory.
QStringList unitPaths(const QString &unitDir, const QString &unit) {
    const QString file = unitDir + QLatin1Char('/') + unit;
    return {file, file + QStringLiteral(".d")};
}

// A symlink counts even when it is broken.
bool entryExists(const QString &path) {
    const QFileInfo fi(path);
    return fi.isSymLink() || fi.exists();
}

bool hasServiceFiles(const QString &unitDir, const QString &profile) {
    for (const QString &unit : serviceUnitNames(profile))
        for (const QString &p : unitPaths(unitDir, unit))
            if (entryExists(p)) return true;
    return false;
}

// The end of an error that comes after some units already went; empty when none did.
QString alreadyRemovedNote(const UnitRemovalResult &units) {
    if (units.removed.isEmpty()) return {};
    return QStringLiteral("\nAlready removed (not restored):\n%1")
        .arg(units.removed.join(QLatin1Char('\n')));
}

}  // namespace

UnitRemovalResult removeServiceUnits(const QString &unitDir, const QString &profile,
                                     const UnitCommandRunner &run) {
    UnitRemovalResult res;
    const QString sc = QStringLiteral("systemctl"), user = QStringLiteral("--user");
    for (const QString &unit : serviceUnitNames(profile)) {
        const UnitCommandResult dis =
            res.noServiceManager
                ? UnitCommandResult{kNoServiceManagerRc, {}, {}}
                : run({sc, user, QStringLiteral("disable"), QStringLiteral("--now"), unit});
        if (dis.rc == kNoServiceManagerRc) {
            res.noServiceManager = true;  // asked once; the files below still go
        } else if (dis.rc != 0) {
            // disable fails for a unit with no file on disk, which is also how a running orphan
            // looks. Only the manager's explicit not-found + inactive makes that harmless.
            UnitState st = queryUnit(run, unit);
            QString why = QStringLiteral("disable failed (%1)").arg(lastLine(dis.err));
            if (st.known && st.load == QLatin1String("not-found") && !st.absent()) {
                const UnitCommandResult stop = run({sc, user, QStringLiteral("stop"), unit});
                if (stop.rc == 0)
                    st = queryUnit(run, unit);
                else
                    why += QStringLiteral(", stop failed (%1)").arg(lastLine(stop.err));
            }
            if (!st.absent()) {
                res.ok = false;
                res.errors << QStringLiteral("%1: %2; %3 — its files were kept")
                                  .arg(unit, why, st.describe());
                continue;
            }
        }
        for (const QString &p : unitPaths(unitDir, unit)) {
            const bool present = entryExists(p);
            QString err;
            if (!unlinkTree(p, err)) {
                res.ok = false;
                res.errors << QStringLiteral("%1: %2").arg(unit, err);
            } else if (present) {
                res.removed << p;
            }
        }
    }
    if (res.noServiceManager) return res;
    const UnitCommandResult reload = run({sc, user, QStringLiteral("daemon-reload")});
    if (reload.rc != 0) {
        res.ok = false;
        res.errors << QStringLiteral("daemon-reload failed (%1)").arg(lastLine(reload.err));
    }
    return res;
}

UnitInstallResult installServiceUnits(const QString &unitDir, const QString &profile,
                                      const QStringList &knownProfiles, const QString &program,
                                      const UnitCommandRunner &run) {
    UnitInstallResult res;
    res.refusal = unitNameRefusal(profile);
    if (!res.refusal.isEmpty()) return res;
    const SharedUnit shared = sharedUnit(profile, knownProfiles);
    if (!shared.unit.isEmpty()) {
        res.refusal = QStringLiteral("'%1' and profile '%2' would share the unit %3 "
                                     "— nothing was installed")
                          .arg(profile, shared.profile, shared.unit);
        return res;
    }
    if (!QDir().mkpath(unitDir)) {
        res.errors << QStringLiteral("could not create the directory %1").arg(unitDir);
        return res;
    }
    const QStringList units = serviceUnitNames(profile);
    const QStringList texts = serviceUnitTexts(profile, program);
    QStringList written;
    for (qsizetype i = 0; i < units.size(); ++i) {
        QString err;
        if (writeUnit(unitDir + QLatin1Char('/') + units[i], texts[i].toUtf8(), err))
            written << units[i];
        else
            res.errors << QStringLiteral("%1: %2").arg(units[i], err);
    }
    if (written.isEmpty()) return res;
    const QString sc = QStringLiteral("systemctl"), user = QStringLiteral("--user");
    const UnitCommandResult reload = run({sc, user, QStringLiteral("daemon-reload")});
    if (reload.rc == kNoServiceManagerRc) {
        res.errors << QStringLiteral("systemctl could not be started — no unit was enabled");
        return res;
    }
    if (reload.rc != 0) {
        res.errors << QStringLiteral("daemon-reload failed (%1) — no unit was enabled")
                          .arg(lastLine(reload.err));
        return res;
    }
    for (const QString &unit : written) {
        const UnitCommandResult en = run({sc, user, QStringLiteral("enable"), unit});
        if (en.rc == 0)
            res.installed << unit;
        else
            res.errors << QStringLiteral("%1: enable failed (%2)").arg(unit, lastLine(en.err));
    }
    res.ok = res.errors.isEmpty();
    return res;
}

ProfileDeletionResult deleteProfileAndServices(
    const QString &path, const QString &unitDir, const QString &profile,
    const UnitCommandRunner &run, const std::function<void(const QString &)> &beforeSectionDelete) {
    ProfileDeletionResult res;
    const QString refusal = serviceRemovalRefusal(profile, listInstances(path));
    if (!refusal.isEmpty()) {
        res.error = QStringLiteral("Profile '%1' was kept: %2").arg(profile, refusal);
        return res;
    }
    res.units = removeServiceUnits(unitDir, profile, run);
    if (!res.units.ok) {
        res.error = QStringLiteral("Profile '%1' was kept because its services were not all "
                                   "removed:\n%2")
                        .arg(profile, res.units.errors.join(QLatin1Char('\n')));
    } else {
        if (beforeSectionDelete) beforeSectionDelete(profile);
        res.deleted = deleteInstance(path, profile);
        if (!res.deleted)
            res.error = QStringLiteral("Could not remove the settings for profile '%1'.")
                            .arg(profile);
    }
    if (!res.deleted) res.error += alreadyRemovedNote(res.units);
    return res;
}

ProfileServicesRenameResult renameProfileAndServices(
    const QString &path, const QString &unitDir, const QString &oldName, const QString &newName,
    const UnitCommandRunner &run, const std::function<void(const QString &)> &beforeRename) {
    ProfileServicesRenameResult res;
    if (hasServiceFiles(unitDir, oldName)) {
        res.error = renameRefusal(path, oldName, newName);
        if (!res.error.isEmpty()) return res;
        const QString refusal = serviceRemovalRefusal(oldName, listInstances(path));
        if (!refusal.isEmpty()) {
            res.error = QStringLiteral("Profile '%1' was not renamed: %2").arg(oldName, refusal);
            return res;
        }
        res.units = removeServiceUnits(unitDir, oldName, run);
    }
    if (!res.units.ok) {
        res.error = QStringLiteral("Profile '%1' was not renamed because removing its services "
                                   "failed:\n%2")
                        .arg(oldName, res.units.errors.join(QLatin1Char('\n')));
    } else {
        const ProfileRenameResult renamed = renameProfile(path, oldName, newName, beforeRename);
        res.renamed = renamed.ok;
        res.error = renamed.error;
    }
    if (!res.renamed) res.error += alreadyRemovedNote(res.units);
    return res;
}

}  // namespace remora

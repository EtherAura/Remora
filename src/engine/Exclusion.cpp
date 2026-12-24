#include "engine/Engine.h"

#include "core/Parsers.h"

namespace remora {

namespace {

constexpr const char *kRemotePs = "docker ps --format '{{.Names}}'";
constexpr int kRemoteInspectRetries = 1;
constexpr int kRemoteProbeTimeoutMs = 10000;

// One record per running container: name, host ports, bind sources. Two calls rather than one
// because `docker ps` alone cannot report bind SOURCES, and those are what a /data collision is.
// Tab-separated fields, '|'-separated list items — a bind is "src:dst:opts" and a path may
// contain spaces, so neither of those can be the separator.
constexpr const char *kInspectFormat =
    "{{.Name}}\t"
    "{{range $p, $b := .HostConfig.PortBindings}}{{range $b}}{{.HostPort}}|{{end}}{{end}}\t"
    "{{range .HostConfig.Binds}}{{.}}|{{end}}\t"
    "{{range .HostConfig.Devices}}{{.PathOnHost}}|{{end}}";

QVector<ContainerFacts> inspectAll(Spawner &sp, const QSet<QString> &names, const QString &guest) {
    if (names.isEmpty()) return {};
    QStringList sorted(names.begin(), names.end());
    sorted.sort();  // deterministic order so a conflict message is stable across runs
    if (guest.isEmpty()) {
        QStringList argv{"docker", "inspect", "--format", QString::fromUtf8(kInspectFormat)};
        argv += sorted;
        return parseDockerInspectFacts(sp.run(argv).out);
    }
    const auto inspectArgv = [&guest](const QStringList &batch) {
        const QString cmd = QStringLiteral("docker inspect --format '%1' %2")
                                .arg(QString::fromUtf8(kInspectFormat), batch.join(QLatin1Char(' ')));
        return Spawner::sshArgv(guest, cmd);
    };
    auto r = sp.run(inspectArgv(sorted));
    // One container disappearing after ps can fail the whole batch. Discard partial output
    // and inspect only the names still running in a fresh listing.
    for (int retry = 0; r.rc != 0 && retry < kRemoteInspectRetries; ++retry) {
        const auto ps = sp.runTimed(Spawner::sshArgv(guest, kRemotePs), kRemoteProbeTimeoutMs);
        if (ps.rc != 0) return {};
        sorted = parseDockerPsNames(ps.out).values();
        if (sorted.isEmpty()) return {};
        sorted.sort();
        r = sp.runTimed(inspectArgv(sorted), kRemoteProbeTimeoutMs);
    }
    return r.rc == 0 ? parseDockerInspectFacts(r.out) : QVector<ContainerFacts>{};
}

std::optional<QString> probeGuestHome(Spawner &sp, const QString &guest) {
    const QString cmd = QStringLiteral("printf '%s\\n' \"${HOME:?}\"");
    const auto r = sp.runTimed(Spawner::sshArgv(guest, cmd), kRemoteProbeTimeoutMs);
    // Require the complete printf record. Trimming could hide an extra line or change a path.
    if (r.rc != 0 || !r.out.startsWith(QLatin1Char('/')) || !r.out.endsWith(QLatin1Char('\n')))
        return std::nullopt;
    const QString home = r.out.chopped(1);
    if (home.contains(QLatin1Char('\n')) || home.contains(QLatin1Char('\r')) ||
        home.contains(QChar::Null))
        return std::nullopt;
    return home;
}

QString pathForComparison(const QString &path) {
    if (!path.startsWith(QLatin1Char('/'))) return path;
    QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    // Keep ".." because the preceding component may be a symlink with a different parent.
    parts.removeAll(QStringLiteral("."));
    return QLatin1Char('/') + parts.join(QLatin1Char('/'));
}

}  // namespace

ClusterState ExclusionService::probe(const ResolvedConfig &rc) {
    ClusterState st;
    // Only inspect containers on the host that will run this profile.
    if (rc.backend == Backend::Bare) {
        st.local = inspectAll(
            sp_, parseDockerPsNames(sp_.run({"docker", "ps", "--format", "{{.Names}}"}).out),
            QString());
        return st;
    }
    auto r = sp_.run(Spawner::sshArgv(guest_, kRemotePs));
    if (r.rc != 0) return st;
    st.guest = inspectAll(sp_, parseDockerPsNames(r.out), guest_);
    if (!st.guest->isEmpty() && dataDirUsesHome(rc.dataDir))
        st.guestHome = probeGuestHome(sp_, guest_);
    return st;
}

void ExclusionService::stop(Backend backend, const QString &containerName, const QString &target) {
    if (containerName.isEmpty()) return;
    if (backend == Backend::Bare)
        sp_.run({"docker", "rm", "-f", containerName});
    else
        sp_.run(Spawner::sshArgv(guest_, "docker rm -f " + containerName));
    // Always local, whatever the backend: the mirror clients run on THIS machine even when the
    // container is remote, and the encoder only ever exists where the venus stack does — bare,
    // so its half of the reap is asked for there alone (bd remora-7oih.3).
    // Without this the session outlived its container (bd remora-e5x.19.1).
    reapSessionOrphans(sp_, containerName, target, {}, backend);
}

std::optional<Conflict> conflictFor(const ClusterState &s, Backend backend,
                                    const ResolvedConfig &rc) {
    // bare arbitrates against local docker; remote against the ssh host's. An unreachable host
    // yields no facts at all, and we claim no conflict rather than guessing at one — the deploy
    // then fails on its own terms (ssh/docker unreachable), which is the honest error.
    if (backend != Backend::Bare && !s.guest) return std::nullopt;
    const QVector<ContainerFacts> &running = (backend == Backend::Bare) ? s.local : *s.guest;

    // Pass 1 — our own container. It collides with itself on every resource, so it must be
    // recognised before any resource check or `up` would prompt to take over from itself.
    //
    // "Ours" USED TO INCLUDE THE PRE-RENAME TWIN and no longer does (bd remora-28ix.4 step 4).
    // A profile whose container_name had just moved to remora-<x> was still looking at the
    // container it had always owned, and without the twin match the rename read as a FOREIGN
    // holder of the data dir: `up` refused, and refused BEFORE provision, so the adoption rename
    // was never reached — the user's own instance became un-deployable by a rename meant to be
    // transparent. That window closed with the adoption shim itself: nothing renames such a
    // container any more, so auto-consenting to it would recreate over a container this profile
    // has no live claim to. A pre-rename leftover is now a foreign holder in fact as well as in
    // name, and the explicit takeover prompt is the correct answer rather than a regression.
    // (This removal was first made alongside the shim's and LOST in an unrelated revert; the
    // tail-sweep that found the stray twin-name constructor is what caught it.)
    for (const ContainerFacts &c : running)
        if (c.name == rc.containerName)
            return Conflict{c.name, QStringLiteral("the same container name"), true};

    // Pass 2 — a genuinely different container holding a resource we need. Only two matter, and
    // both are fatal rather than cosmetic: docker refuses the port bind, and two Android instances
    // writing one /data is corruption. dataBaseDir is deliberately NOT checked — under
    // use_overlayfs it is the shared lowerdir that every profile on the host is meant to share.
    const QString port = QString::number(rc.hostAdbPort);
    // Docker sees the source after the remote shell expands ~. Keep the profile's spelling too.
    const QString dataDir = pathForComparison(rc.dataDir);
    std::optional<QString> expandedDataDir;
    if (backend == Backend::Remote && s.guestHome && dataDirUsesHome(rc.dataDir))
        expandedDataDir = pathForComparison(*s.guestHome + rc.dataDir.mid(1));

    // Device nodes this profile claims EXCLUSIVELY. GPU render nodes are deliberately absent:
    // they are genuinely multi-client and every instance is meant to share one. Cameras are not —
    // V4L2 capture is single-opener, so the second instance's camera simply fails to open. That is
    // the recorded policy for bd remora-4u4.6: an explicitly passed host device is exclusive unless
    // it is a GPU node.
    const QStringList exclusive = rc.cameraDevices;

    for (const ContainerFacts &c : running) {
        if (rc.networkMode != QLatin1String("macvlan") && c.hostPorts.contains(port))
            return Conflict{c.name, QStringLiteral("the host adb port %1").arg(port), false};
        for (const QString &source : c.bindSources) {
            if (dataDir.isEmpty() || source.isEmpty()) continue;
            const QString bind = pathForComparison(source);
            if (bind == dataDir || (expandedDataDir && bind == *expandedDataDir))
                return Conflict{c.name, QStringLiteral("the data dir %1").arg(rc.dataDir), false};
        }
        for (const QString &dev : exclusive)
            if (c.devices.contains(dev))
                return Conflict{c.name, QStringLiteral("the device %1").arg(dev), false};
    }
    return std::nullopt;
}

}  // namespace remora

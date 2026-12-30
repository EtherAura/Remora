#include "engine/Engine.h"
#include "engine/GuestVm.h"
#include "core/Gating.h"
#include "core/ManagedHost.h"
#include "core/Resolver.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTextStream>

#include "core/Builders.h"
#include "engine/PlayInstall.h"
#include "engine/Addons.h"
#include "engine/SourceBuild.h"  // shellQuote

namespace remora {

namespace {

// Mirrors chain progress into the splash status file so the boot-splash window — which opens the
// moment the deploy starts — always shows what is happening: each step's human title while it
// runs, and the failure text if one fails. Forwards everything to the real sink untouched.
class StatusSink : public LogSink {
public:
    StatusSink(LogSink &inner, QString statusPath, QHash<QString, QString> titles)
        : inner_(inner), statusPath_(std::move(statusPath)), titles_(std::move(titles)) {}
    void line(const QString &step, const QString &stream, const QString &text) override {
        inner_.line(step, stream, text);
    }
    void state(const QString &step, StepState st, const QString &detail,
               const QString &stderrTail) override {
        if (st == StepState::Running)
            appendStatusLine(statusPath_, titles_.value(step, step) + QStringLiteral("..."));
        else if (st == StepState::Failed)
            appendStatusLine(statusPath_,
                             QStringLiteral("failed: %1").arg(detail.isEmpty() ? step : detail));
        inner_.state(step, st, detail, stderrTail);
    }

private:
    LogSink &inner_;
    QString statusPath_;
    QHash<QString, QString> titles_;
};

// Wayland clients cannot position their own windows — the compositor places them by its own
// policy (KWin's put this splash at 484,275, not centered). And when the user configured a
// window size, they mean the WHOLE visible window: under server-side decorations the client
// cannot even measure the frame, so only the compositor can size it exactly. Best-effort: a
// detached one-shot helper loads a transient KWin script that sets the splash window's FRAME to
// the configured size (when set) and centers it within its screen's placement area (retrying a
// few seconds so it lands after the mirror's own client-size enforcement settles — the adopting
// screen then keeps this geometry). Silently a no-op on non-KDE hosts (no qdbus6/KWin).
//
// Not on Windows at all, where there is no KWin, no qdbus6 and no shell to run the loop — and where
// a client CAN place its own window, so the splash centres itself (MirrorWindow::showSplash). Not
// even the script file is written there (bd remora-7oih.2).
void centerSplashWindow(Spawner &sp, const RunContext &ctx) {
    if (ctx.windowTitle.isEmpty() || sp.localOs() == LocalOs::Windows) return;
    const QString jsPath = ctx.statusPath + QStringLiteral(".center.js");
    QFile js(jsPath);
    if (!js.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    QString title = ctx.windowTitle;
    title.replace(QLatin1Char('\\'), QLatin1String("\\\\"))
        .replace(QLatin1Char('"'), QLatin1String("\\\""));
    const bool haveSize = ctx.rc.windowWidth && ctx.rc.windowHeight;
    // Act only while the geometry is WRONG: every frameGeometry write triggers a compositor
    // configure (visible jitter when repeated), and once the size is right the helper must be a
    // true no-op — both to keep the window rock-still and to leave a user who moves it alone.
    // With a configured size, size correctness is the trigger (a later manual move is respected);
    // without one there is nothing to size, so an off-center position is the trigger instead.
    js.write(QStringLiteral(
                 "var t=\"%1\";var l=workspace.windowList();"
                 "for(var i=0;i<l.length;i++){var w=l[i];"
                 "if(w.caption.indexOf(t)===0){"
                 "var g=w.frameGeometry;"
                 "var W=%2>0?%2:g.width;"
                 "var H=%3>0?%3:g.height;"
                 "var a=workspace.clientArea(KWin.PlacementArea,w);"
                 "var cx=a.x+Math.round((a.width-W)/2);"
                 "var cy=a.y+Math.round((a.height-H)/2);"
                 "var sizeOff=g.width!==W||g.height!==H;"
                 "var posOff=Math.abs(g.x-cx)>1||Math.abs(g.y-cy)>1;"
                 "if(sizeOff||(%2===0&&posOff)){"
                 "w.frameGeometry={x:cx,y:cy,width:W,height:H};}}}")
                 .arg(title)
                 .arg(haveSize ? *ctx.rc.windowWidth : 0)
                 .arg(haveSize ? *ctx.rc.windowHeight : 0)
                 .toUtf8());
    js.close();
    // Tight cadence: the splash window maps within ~0.5-1s of the spawn, and every tick before
    // the geometry lands is a visible black window at the compositor's placement — apply
    // immediately and re-apply every 250ms so the correction hits within a frame or two of the
    // map (it is idempotent once the geometry matches), with a short slow tail for a late map.
    const QString loop = QStringLiteral(
        "command -v qdbus6 >/dev/null 2>&1 || exit 0; "
        "for i in $(seq 1 22); do "
        "N=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript '%1' "
        "remora-center 2>/dev/null) || exit 0; "
        "qdbus6 org.kde.KWin /Scripting/Script$N org.kde.kwin.Script.run >/dev/null 2>&1; "
        "qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript remora-center "
        ">/dev/null 2>&1; "
        "if [ $i -lt 16 ]; then sleep 0.25; else sleep 1; fi; "
        "done; rm -f '%1'")
                             .arg(jsPath);
    sp.spawnDetached({QStringLiteral("sh"), QStringLiteral("-c"), loop}, {});
}

// Launch the one-window boot splash: the mirror itself, opened immediately with the
// --boot-animation flags, so the user sees a window (status → boot animation → live mirror) from
// the second they click instead of wondering what is happening. Deploy-only, and only for pinned
// targets — an auto-IP target isn't known until connect, and the splash needs the serial from t0.
// Stale mirrors AND stale guest-side servers are reaped BEFORE the splash exists — this is the
// last moment when everything matching is by definition stale. doConnect skips both reaps once a
// splash exists, because by then the only thing they can match is that splash (bd remora-eoy.10).
void startSplash(Spawner &sp, RunContext &ctx) {
    if (ctx.fullscreenDisplay || ctx.rc.target.isEmpty() || ctx.splashArgv.isEmpty()) return;
    stopMirrorClients(sp, instanceMirrorPids(sp, ctx.rc.target, ctx.windowTitle));
    // The guest-side reap that stood here went with killStaleServer (bd remora-28ix.4
    // step 4): the agent is one long-running init service rather than a server spawned per
    // session, so there is no stale guest process left to reap and no VF encoder context to leak.
    // The host-side reap above stays — that one is about OUR window, not the device's. It waits
    // for the stale window to go (and kills one that will not) rather than signalling and moving
    // on as the pkill did: a stuck predecessor that ignored the TERM used to survive beside the
    // splash, and once the splash is adopted nothing reaps the predecessors any more.
    QDir().mkpath(QFileInfo(ctx.statusPath).dir().path());
    QFile f(ctx.statusPath);  // fresh run, fresh status — stale markers must not replay
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write("starting...\n");
    QStringList argv = ctx.splashArgv;
    // When the KWin helper will manage the geometry (frame-exact sizing incl. decorations, which
    // the client cannot compute), the splash must not run its own client-size enforcement: two
    // authorities racing over the window (client target = frame + decorations vs helper target =
    // frame) made the final size NONDETERMINISTIC — observed settling on either, run to run.
    const bool helperSizes =
        ctx.rc.windowWidth && ctx.rc.windowHeight && sp.localOs() != LocalOs::Windows
        && !QStandardPaths::findExecutable(QStringLiteral("qdbus6")).isEmpty();
    if (helperSizes) argv << QStringLiteral("--boot-animation-external-geometry");
    ctx.splash = std::make_shared<Detached>(
        sp.spawnDetached(argv, mirrorSpawnEnv(ctx, ctx.rc.target, ctx.mirrorArgv)));
    centerSplashWindow(sp, ctx);
}

// Step titles keyed by step name, for StatusSink's Running lines.
QHash<QString, QString> stepTitles(const QVector<Step> &steps) {
    QHash<QString, QString> titles;
    for (const Step &s : steps) titles.insert(s.name, s.title);
    return titles;
}

}  // namespace

// Only an ordinary inspect failure can confirm absence. A timeout or a broken SSH
// connection can leave both a plausible diagnostic and part of the reply behind.
bool dockerReportsMissing(const ProcResult &st, QLatin1String kind, const QString &name) {
    if (st.rc != 1 || name.isEmpty()) return false;
    static const QRegularExpression missing(
        QStringLiteral(R"(^(?:docker: )?(?:Error(?: response from daemon)?: )?)"
                       R"(No such (object|container|image)(?:: (.+))?$)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto m = missing.match(st.stderrTail.trimmed().section(QLatin1Char('\n'), -1).trimmed());
    if (!m.hasMatch()) return false;
    const QString reported = m.captured(1).toLower();
    if (reported != kind && reported != QLatin1String("object")) return false;
    const QString target = m.captured(2);
    if (target.isEmpty() || target == name) return true;
    // Docker may spell out the default tag for an untagged image.
    return kind == QLatin1String("image") &&
           !name.section(QLatin1Char('/'), -1).contains(QLatin1Char(':')) &&
           target == name + QStringLiteral(":latest");
}

namespace {

enum class SmartInspect { Inconclusive, Down, RunningSameImage, RunningStaleImage };

SmartInspect classifySmartInspect(const ProcResult &st, const ResolvedConfig &rc) {
    const QString out = st.out.trimmed();
    if (out.isEmpty())
        return dockerReportsMissing(st, QLatin1String("container"), rc.containerName)
                   ? SmartInspect::Down
                   : SmartInspect::Inconclusive;

    // Each range prints one line per value, so empty ranges put labels right next
    // to one another. Only nets always starts a new line. The second inspect must
    // supply its own complete ID on the following line, even when both IDs agree.
    static const QRegularExpression record(QStringLiteral(
        R"(\A(true|false) (sha256:[0-9a-f]{64}) c2=(?:[^\n]*\n)*?)"
        R"(binds=(?:[^\n]*\n)*?devs=(?:[^\n]*\n)+?nets=[^\r\n]*)"
        R"((?:\r?\n(sha256:[0-9a-f]{64}))?\z)"));
    const auto m = record.match(out);
    if (!m.hasMatch()) return SmartInspect::Inconclusive;
    const QString tagId = m.captured(3);
    if (tagId.isEmpty()) {
        // The shell only looks up the tag after a successful container inspect.
        if (!dockerReportsMissing(st, QLatin1String("image"), rc.imageTag))
            return SmartInspect::Inconclusive;
    } else if (st.rc != 0) {
        return SmartInspect::Inconclusive;
    }
    if (m.captured(1) == QLatin1String("false")) return SmartInspect::Down;
    return tagId == m.captured(2) ? SmartInspect::RunningSameImage
                                  : SmartInspect::RunningStaleImage;
}

}  // namespace

// Remora's own Linux guest (bd remora-7oih.5) has to be up before anything asks its docker a
// question — the exclusion probe, smartRun's container inspection, a reconnect's adb — so every
// entry that targets it starts it first, as a step of its own so the wait is visible. The context
// is made again afterwards: a first start may have had to move the guest's ports, and the adb
// target is derived from them.
//
// A guest that is already up is no step at all: smartRun starts it and then runs connectRun, which
// asks again, and "guest running" twice in one step list read as two starts.
static bool guestUp(Spawner &sp, const RunContext &ctx, LogSink &sink) {
    if (GuestVm(sp).isReady()) return true;
    const QVector<Step> steps{{QStringLiteral("guest"), QStringLiteral("Start Remora's Linux guest"),
                               [&sp, &ctx](LogSink &s) {
                                   const LineSink log = [&s](const QString &stream,
                                                             const QString &text) {
                                       s.line(QStringLiteral("guest"), stream, text);
                                   };
                                   return GuestVm(sp).ensureRunning(ctx.rc, log);
                               }}};
    return runChain(steps, sink);
}

// A refusal the deployer's preflight would give as well, reported in its name but ahead of the
// guest start, the overlay builds and the takeover of another container, which all precede it.
static bool failPreflight(LogSink &sink, const QString &refusal) {
    sink.state(QStringLiteral("preflight"), StepState::Failed, refusal);
    return false;
}

// Whether docker says, in so many words, that this profile's container is running. Asks and
// starts nothing, so a guest that is down or a host that does not answer is a plain no.
static bool containerConfirmedRunning(Spawner &sp, const RunContext &ctx) {
    const QString format = QStringLiteral("{{.State.Running}}");
    const QString &name = ctx.rc.containerName;
    ProcResult st;
    if (ctx.backend == Backend::Bare)
        st = sp.run({"docker", "inspect", "-f", format, name}, {}, {});
    else if (!ctx.guest.isEmpty())
        st = sp.run(Spawner::sshArgv(ctx.guest, QStringLiteral("docker inspect -f '%1' ").arg(format) +
                                                    shellQuote(name)),
                    {}, {});
    else
        return false;
    return st.rc == 0 && st.out.trimmed() == QLatin1String("true");
}

bool connectRun(Backend backend, const RemoraConfig &cfg, LogSink &sink, Spawner &sp,
                const std::optional<HostCapabilities> &caps, const QString &windowTitle,
                const ConflictFn &onConflict, bool fullscreenDisplay) {
    if (const QString proxy = proxyTypeRefusal(cfg.network.proxyType); !proxy.isEmpty())
        return failPreflight(sink, proxy);
    backend = effectiveBackend(backend);
    RunContext ctx = makeContext(cfg, backend, caps, windowTitle, fullscreenDisplay);
    const bool managed = managedHost(ctx.guest).has_value();
    if (managed && !guestUp(sp, ctx, sink)) return false;
    // A pin the registry does not know answers through the registered image under it, which only
    // the docker host can name — and the mirror argv's encoder pin is one of the answers
    // (bd remora-3czv). Once the host is up, and the context made again if it changed anything.
    if (learnImageRoot(sp, ctx.rc) || managed)
        ctx = makeContext(cfg, backend, caps, windowTitle, fullscreenDisplay);
    ExclusionService excl(sp, ctx.guest);
    const ClusterState state = excl.probe(ctx.rc);
    if (const auto conflict = conflictFor(state, backend, ctx.rc)) {
        const bool consent = onConflict ? onConflict(*conflict) : false;
        if (!consent) return false;
        // OUR OWN container is replaced by provision, once preflight, the image and the host
        // prerequisites have all passed. Removed here, before any of them ran, a failure in one
        // left the device down with nothing to replace it — found when the in-Android updater's
        // redeploy failed its host prerequisites and took a working device with it. A foreign
        // holder still goes now: it holds a resource the chain's own steps may need. Stop the
        // actual HOLDER, not a hardcoded name — with per-profile containers the two are only the
        // same for the historical default profile (bd remora-4u4.1).
        if (conflict->sameName) ctx.replaceOwn = true;
        else excl.stop(backend, conflict->holder);
    }
    // A fresh Android 17 profile took over 12 minutes to report boot completion under nested
    // WHPX on Amd-host-a. Include SSH time in that guest's budget and leave time for the
    // boot to finish on a busy Windows VM.
    const auto guest = managedHost(ctx.guest);
    constexpr int kWhpxBootTimeoutMs = 20 * 60 * 1000;
    const int guestBoot = ctx.rc.guestAccel == QLatin1String("tcg") ? 1800 : 300;
    auto dep = guest ? makeDeployer(backend, sp, guestBoot, 1000,
                                   guest->accelerator == QLatin1String("whpx") ? kWhpxBootTimeoutMs : 0)
                     : makeDeployer(backend, sp);
    startSplash(sp, ctx);  // after conflict consent — a declined takeover must not flash a window
    const QVector<Step> steps = dep->steps(ctx);
    StatusSink ssink(sink, ctx.splash ? ctx.statusPath : QString(), stepTitles(steps));
    const bool ok = runChain(steps, ssink);
    // A failed chain leaves the splash showing "failed: …" (status phase) or animating (a failure
    // after the boot marker) forever — close it. The marker covers the status phase; the kill
    // covers the animation phase, where the file is no longer read. On success the splash has
    // already become the mirror and neither can touch it (doConnect adopted its pid).
    if (!ok && ctx.splash) {
        appendStatusLine(ctx.statusPath, QStringLiteral("REMORA_ABORT"));
        if (sp.detachedAlive(*ctx.splash)) stopMirrorClients(sp, {ctx.splash->pid});
    }
    return ok;
}

bool reconnectRun(Backend backend, const RemoraConfig &cfg, LogSink &sink, Spawner &sp,
                  const std::optional<HostCapabilities> &caps, const QString &windowTitle,
                  bool fullscreenDisplay) {
    backend = effectiveBackend(backend);
    RunContext ctx = makeContext(cfg, backend, caps, windowTitle, fullscreenDisplay);
    const bool managed = managedHost(ctx.guest).has_value();
    if (managed && !guestUp(sp, ctx, sink)) return false;
    if (learnImageRoot(sp, ctx.rc) || managed)
        ctx = makeContext(cfg, backend, caps, windowTitle, fullscreenDisplay);
    // First, because the two steps after it run `docker exec`, which docker refuses in a paused
    // container. Left to connect, the wake came too late for them: a sleeping device lost its
    // replug watcher and was reported without its keyboard (remora-hqtm).
    QVector<Step> steps{{"wake", "Wake the device if it is asleep",
                         [&sp, ctx](LogSink &s) { return wakeDevice(sp, ctx, s); }},
                        // Before the mirror, not after: the helper is what makes Android report a
                        // hardware keyboard, and a reconnect is exactly the case where the container
                        // is up but its helper is not (it died, or the container predates the
                        // feature). Idempotent, so the usual warm reconnect pays one `pidof` for it
                        // and moves on.
                        {"phantom-kbd", "Phantom keyboard (hide the on-screen IME)",
                         [&sp, ctx](LogSink &s) { return phantomKeyboard(sp, ctx, s); }},
                        // A reconnect is exactly when a share was just ticked in the GUI: the
                        // container is up, so no deploy chain will ever run for it. Also the
                        // wake-from-pause path — a paused container failed the watcher's docker
                        // execs, so the watcher may have exited and needs restarting (found by
                        // the first real `up` over a running container, bd remora-4ei.36).
                        {"shared-inputs", "Share host input devices",
                         [&sp, ctx](LogSink &s) { return shareInputDevices(sp, ctx, s); }},
                        {"connect", "Connect + launch mirror",
                         [&sp, ctx](LogSink &s) { return doConnect(sp, ctx, s); }}};
    return runChain(steps, sink);
}

// Restart the running Android container (fresh boot) and SEE it boot: the one-window boot splash
// launches first (status text), the restart step appends REMORA_BOOTING so the splash plays the
// device's bootanimation.zip host-side — the SR-IOV VF can't render it on-device — and once the
// screen composites the same window becomes the mirror (doConnect adopts the splash).
bool watchBootRun(Backend backend, const RemoraConfig &cfg, LogSink &sink, Spawner &sp,
                  const std::optional<HostCapabilities> &caps, const QString &windowTitle) {
    backend = effectiveBackend(backend);
    RunContext ctx = makeContext(cfg, backend, caps, windowTitle);
    const bool managed = managedHost(ctx.guest).has_value();
    if (managed && !guestUp(sp, ctx, sink)) return false;
    if (learnImageRoot(sp, ctx.rc) || managed) ctx = makeContext(cfg, backend, caps, windowTitle);
    startSplash(sp, ctx);
    const auto restart = [&sp, ctx, backend](LogSink &s) -> StepResult {
        const LineSink log = [&s](const QString &stream, const QString &text) {
            s.line(QStringLiteral("restart"), stream, text);
        };
        const QString c = ctx.rc.containerName;
        const ProcResult r =
            backend == Backend::Bare
                ? sp.run({"docker", "restart", "-t", "3", c}, {}, log)
                : sp.run(Spawner::sshArgv(ctx.guest,
                                          QStringLiteral("docker restart -t 3 %1").arg(c)),
                         {}, log);
        if (r.out.trimmed() != c && r.rc != 0)
            return StepResult::fail(
                QStringLiteral("could not restart container %1 — is it deployed? (run Connect/Up "
                               "first)").arg(c),
                r.stderrTail);
        if (ctx.splash) appendStatusLine(ctx.statusPath, QStringLiteral("REMORA_BOOTING"));
        return StepResult::good(QStringLiteral("restarted %1 — booting").arg(c));
    };
    QVector<Step> steps{
        {"restart", "Restart device (fresh boot)", restart},
        {"connect", "Attach mirror during boot", [&sp, ctx](LogSink &s) {
             // watch-boot restarts the device and adopts the boot-anim splash exactly like a deploy,
             // so it needs the same two safeguards a deploy passes: bootStableMs (survive a fresh
             // first-boot reboot) and mirrorHoldMs (relaunch a plain mirror if the adopted splash
             // drops at the hand-off — the "watch the boot, mirror closes, reconnect holds" crash).
             return doConnect(sp, ctx, s, /*retries=*/30, /*retryDelayMs=*/2000,
                              /*livenessDelayMs=*/1000, /*mirrorRetries=*/8, /*bootWaitMs=*/240000,
                              /*waitLit=*/true, /*bootStableMs=*/15000,
                              /*mirrorHoldMs=*/12000);
         }},
        // AFTER connect, not straight after the restart: the restart killed the helper, but for the
        // first seconds of a container's life /system is not mounted, so there is no `sh` to run the
        // idempotency check with and (on remote) no `chmod` to stage the binary — the same trap that
        // moved netfix behind boot-wait. doConnect already waits for boot and for the screen to
        // composite, so by here Android is up. EventHub watches /dev/input with inotify, so a
        // keyboard that appears now is picked up just the same as one that was there all along.
        {"phantom-kbd", "Phantom keyboard (hide the on-screen IME)",
         [&sp, ctx](LogSink &s) { return phantomKeyboard(sp, ctx, s); }},
        // The restart rebuilt the container's /dev tmpfs, taking every exposed node with it, and
        // the watcher may have died while the container was unresponsive (two failed polls is its
        // exit condition) — re-expose and respawn, same as a deploy.
        {"shared-inputs", "Share host input devices",
         [&sp, ctx](LogSink &s) { return shareInputDevices(sp, ctx, s); }}};
    StatusSink ssink(sink, ctx.splash ? ctx.statusPath : QString(), stepTitles(steps));
    const bool ok = runChain(steps, ssink);
    if (!ok && ctx.splash) {
        appendStatusLine(ctx.statusPath, QStringLiteral("REMORA_ABORT"));
        if (sp.detachedAlive(*ctx.splash)) stopMirrorClients(sp, {ctx.splash->pid});
    }
    return ok;
}

bool sleepRun(Backend backend, const RemoraConfig &cfg, LogSink &sink, Spawner &sp,
              const std::optional<HostCapabilities> &caps, const QString &windowTitle) {
    // A stopped guest has nothing to freeze, so sleeping never starts one.
    backend = effectiveBackend(backend);
    RunContext ctx = makeContext(cfg, backend, caps, windowTitle);
    const auto freeze = [&sp, ctx, backend](LogSink &s) -> StepResult {
        const LineSink log = [&s](const QString &stream, const QString &text) {
            s.line(QStringLiteral("sleep"), stream, text);
        };
        const QString c = ctx.rc.containerName;
        const auto guestRun = [&](const QString &cmd, const QStringList &local) {
            return backend == Backend::Bare ? sp.run(local, {}, log)
                                            : sp.run(Spawner::sshArgv(ctx.guest, cmd), {}, log);
        };
        const ProcResult st = guestRun(
            QStringLiteral("docker inspect -f '{{.State.Running}} {{.State.Paused}}' %1").arg(c),
            {"docker", "inspect", "-f", "{{.State.Running}} {{.State.Paused}}", c});
        // A failed inspect can still print a plausible state. Require one complete record
        // before reporting it or closing the mirror.
        static const QRegularExpression reply(
            QStringLiteral(R"(\A(true|false) (true|false)(?:\r?\n)?\z)"));
        const auto state = reply.match(st.out);
        if (st.rc != 0 || !state.hasMatch())
            return StepResult::fail(
                QStringLiteral("Could not read the device's state (docker inspect failed)."),
                st.stderrTail);
        if (state.captured(2) == QLatin1String("true"))
            return StepResult::good(QStringLiteral("%1 is already asleep").arg(c));
        if (state.captured(1) == QLatin1String("false"))
            return StepResult::fail(
                QStringLiteral("container %1 is not running — nothing to freeze").arg(c),
                st.stderrTail);
        // A failed address lookup leaves no safe window to close, but we can still pause.
        constexpr int kTargetTimeoutMs = 10000;
        const QString target = resolveAdbTarget(sp, ctx, nullptr, {}, kTargetTimeoutMs);
        // Close the LOCAL end of the mirror session before freezing the container, so the window
        // is not left sitting on a dead frame. The guest end needs nothing: the agent is an init
        // service that pauses and resumes with the container, not a per-session server that would
        // leak the VF encoder context if frozen (killStaleServer, removed).
        stopMirrorClients(sp, instanceMirrorPids(sp, target, ctx.windowTitle));
        const ProcResult p = guestRun(QStringLiteral("docker pause %1").arg(c),
                                      {"docker", "pause", c});
        if (p.rc != 0)
            return StepResult::fail(QStringLiteral("docker pause %1 failed").arg(c),
                                    p.stderrTail);
        return StepResult::good(
            QStringLiteral("%1 frozen — zero CPU, session preserved; Connect wakes it in ~1s")
                .arg(c));
    };
    QVector<Step> steps{{"sleep", "Freeze device (docker pause)", freeze}};
    return runChain(steps, sink);
}

bool smartRun(Backend backend, const RemoraConfig &profile, LogSink &sink, Spawner &sp,
              const std::optional<HostCapabilities> &caps, const QString &windowTitle,
              const ConflictFn &onConflict, bool fullscreenDisplay) {
    backend = effectiveBackend(backend);
    if (const QString proxy = proxyTypeRefusal(profile.network.proxyType); !proxy.isEmpty()) {
        // The proxy is fixed when the container is created, so an edit made since cannot change a
        // running device, and one more window on it is still fine. Anything else could deploy.
        const RunContext w = makeContext(profile, backend, caps, windowTitle, fullscreenDisplay);
        if (w.extraWindow() && containerConfirmedRunning(sp, w))
            return reconnectRun(backend, profile, sink, sp, caps, windowTitle, fullscreenDisplay);
        return failPreflight(sink, proxy);
    }
    if (const RunContext g = makeContext(profile, backend, caps, windowTitle, fullscreenDisplay);
        managedHost(g.guest) && !guestUp(sp, g, sink))
        return false;
    // Before the layers below, which ask what the image already carries (bd remora-3czv).
    learnImageRoot(sp, resolve(profile, backend, caps));
    // GOOGLE PLAY FIRST (bd remora-6laf.8). Everything below asks whether the running container is
    // the image this profile needs, and with Play on that is the overlay for the CURRENT base —
    // which exists only once this has found or built it. Its own visible step, because the first
    // run after a base update builds for half a minute before anything else happens. A failure
    // stops here: going on without the overlay would recreate the device on the base, without Play.
    RemoraConfig cfg = profile;
    if (cfg.image.googlePlay.value_or(false)) {
        const QVector<Step> play{{"play-overlay", "Google Play overlay", [&](LogSink &s) {
            return ensurePlayOverlay(sp, cfg, backend,
                                     [&s](const QString &stream, const QString &text) {
                                         s.line(QStringLiteral("play-overlay"), stream, text);
                                     });
        }}};
        if (!runChain(play, sink)) return false;
    }
    // ADD-ONS SECOND (bd remora-6laf.10), over whatever the Play step left the profile resolving
    // to, for the same reason Play goes first: what follows compares the running container with
    // the image the profile needs, and that is the add-on layer once it exists. A failure stops
    // here too, or the device would be recreated without root or the ARM bridge it had.
    if (!cfg.image.addons.isEmpty()) {
        const QVector<Step> addons{{"addon-overlay", "Add-on layer", [&](LogSink &s) {
            return ensureAddonOverlay(sp, cfg, backend,
                                      [&s](const QString &stream, const QString &text) {
                                          s.line(QStringLiteral("addon-overlay"), stream, text);
                                      });
        }}};
        if (!runChain(addons, sink)) return false;
    }
    RunContext ctx = makeContext(cfg, backend, caps, windowTitle, fullscreenDisplay);
    const auto deploy = [&] {
        // A stale device can replace its own container at provision. A different holder
        // still needs the caller's consent.
        const ConflictFn recreateOwn = [&](const Conflict &c) {
            if (c.sameName) return true;
            return onConflict ? onConflict(c) : false;
        };
        return connectRun(backend, cfg, sink, sp, caps, windowTitle, recreateOwn, fullscreenDisplay);
    };
    // Let ensure-image explain how to build the image before a shell sees the placeholder.
    if (isPlaceholderImageTag(ctx.rc.imageTag)) return deploy();

    // Reconnect (fast path) only when the running container matches what this profile needs:
    //   (1) created from the image the tag currently points to (a rebuild/retag must recreate), and
    //   (2) booted with the codec2 pipeline when the profile wants it. the c2 boot arg is baked at
    //       `docker run` — a container missing it has NO working HEVC/opus encoder, so the mirrory's
    //       encoders die NAME_NOT_FOUND on every attempt. Reconnecting can't fix that; only a
    //       recreate (the deploy chain's bringup) can. Otherwise fall through to the full deploy.
    const QString probe = QStringLiteral("docker inspect -f '{{.State.Running}} {{.Image}} "
                                         "c2={{range .Args}}{{println .}}{{end}}"
                                         "binds={{range .HostConfig.Binds}}{{println .}}{{end}}"
                                         "devs={{range .HostConfig.Devices}}{{println .PathOnHost}}"
                                         "{{end}}\nnets=%3' %1 "
                                         "&& docker image inspect -f '{{.Id}}' %2")
                              .arg(ctx.rc.containerName, ctx.rc.imageTag,
                                   QString::fromUtf8(kNetworkInspectFormat));
    const ProcResult st =
        backend == Backend::Bare
            ? sp.run({"sh", "-c", probe}, {}, {})
            : sp.run(Spawner::sshArgv(ctx.guest, probe), {}, {});
    const SmartInspect state = classifySmartInspect(st, ctx.rc);
    if (state == SmartInspect::Inconclusive) {
        sink.state(QStringLiteral("preflight"), StepState::Failed,
                   QStringLiteral("Could not read the device's state. Nothing was changed."),
                   st.stderrTail);
        return false;
    }
    if (state == SmartInspect::Down) return deploy();
    // Opening another window must never replace the running device under existing
    // windows. Leave a stale or missing tag and any configuration drift for the next up.
    if (ctx.extraWindow())
        return reconnectRun(backend, cfg, sink, sp, caps, windowTitle, fullscreenDisplay);
    if (state == SmartInspect::RunningStaleImage) return deploy();
    const QString &out = st.out;
    // The RESOLVED boot-arg set against the container's own .Args, as ONE comparison
    // (bd remora-wlun). The per-arg checks this replaces — c2, geometry, fps, gpu_mode/node —
    // lagged the resolver by construction: gralloc became a boot arg and its drift reconnected
    // onto a stale container the same week, and every future arg (va_driver, remora_hwc, …)
    // would have reopened the hole. foldBootArgs folds ONE namespace now (step 4 dropped the
    // pre-flip tolerance, deliberately: a container still carrying the old spellings predates
    // the cutover and SHOULD be recreated rather than adopted). BOTH directions on purpose — an arg the
    // profile DROPPED is as stale as one it changed, because androidboot.* lands in
    // first-write-wins ro. props that keep the old value until a recreate (the exact shape
    // this bead was filed over: gralloc un-set, container still on the old HAL).
    const QStringList wantList = foldBootArgs(buildBootArgs(ctx.rc));
    auto want = QSet<QString>(wantList.cbegin(), wantList.cend());
    // Slice by FIRST occurrence and run to the end, not section(): the args block itself contains
    // "use_remora_c2=1", so splitting on every "c2=" truncates the block mid-line — and the fold
    // below drops every non-androidboot line, so the binds/devs/nets sections that follow simply
    // fall out regardless of their order.
    const int argsStart = int(out.indexOf(QLatin1String("c2=")));
    QStringList haveTrimmed;
    if (argsStart >= 0)
        for (const QString &l :
             out.mid(argsStart + 3).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
            haveTrimmed << l.trimmed();
    const QStringList haveList = foldBootArgs(haveTrimmed);
    auto have = QSet<QString>(haveList.cbegin(), haveList.cend());
    // RETIRED keys leave the container side: an arg the current builder cannot produce in ANY
    // configuration is outside the contract this compares, and flagging it would recreate a
    // healthy instance to change nothing the builder controls. Found on the first live diff:
    // the daily container still carried an androidboot.hardware= arg (retired with the identity
    // rename — the image sets ro.hardware itself), and strict-both-ways would
    // have rebooted the user's session on the first post-upgrade `up`. Every key here should
    // eventually age out as pre-retirement containers get recreated for real reasons.
    have.removeIf([](const QString &kv) { return kv.startsWith(QLatin1String("hardware=")); });
    // A NEWLY ADDED key gets the mirror-image tolerance, in ONE direction only (bd remora-xqt1).
    // A container predating remora_vulkan is running on a pre-removal IMAGE, whose build.prop
    // still carries the native_vulkan pin and is therefore already supplying ro.hardware.vulkan —
    // so its absence here is not a disagreement about anything live, and recreating on it would
    // reboot a healthy session to change nothing, the trade this function already refuses for
    // retired keys. The arg starts mattering only on an image built without the pin, and that is
    // a NEW image, which staleImage recreates on its own — so the case where this tolerance would
    // hide a real problem cannot be reached. A container carrying a DIFFERENT value still drifts.
    // Ages out as pre-removal images leave; retire it with the rest of the step-4 set.
    bool haveVulkanKey = false;
    for (const QString &kv : haveList)
        if (kv.startsWith(QLatin1String("vulkan="))) {
            haveVulkanKey = true;
            break;
        }
    if (!haveVulkanKey)
        want.removeIf([](const QString &kv) { return kv.startsWith(QLatin1String("vulkan=")); });
    // Without a live capability probe (an app/desktop window opens without one) the resolver
    // legitimately cannot derive the node-dependent args — gpu_node, and the gralloc/va_driver
    // that follow the selected driver — so those keys leave BOTH sides rather than force a
    // recreate the popup path could never justify. `up` always probes, so the full set applies
    // exactly where a recreate can actually happen.
    if (!caps.has_value()) {
        const auto capDerived = [](const QString &kv) {
            return kv.startsWith(QLatin1String("gpu_node=")) ||
                   kv.startsWith(QLatin1String("gralloc=")) ||
                   kv.startsWith(QLatin1String("va_driver=")) ||
                   // vulkan follows the probed driver too (and the venus decision, which needs
                   // the NVIDIA node) — without a probe host mode cannot name it either.
                   kv.startsWith(QLatin1String("vulkan="));
        };
        want.removeIf(capDerived);
        have.removeIf(capDerived);
    }
    const bool argsOk = want == have;
    // Check both directions. An added bind must be present, and keeping an un-shared folder
    // mounted is a privacy leak. A removed system app would keep its Settings tile and
    // WRITE_SECURE_SETTINGS privileges until the container is recreated.
    const bool bindsOk = [&] {
        QStringList expected;
        for (const QString &f : ctx.rc.sharedFolders)
            expected << (ctx.rc.useOverlayfs ? stagedShareBind(f) : sharedFolderBind(f));
        for (const QString &a : ctx.rc.companionApps)
            expected << companionAppBind(a, ctx.rc.rezmodsDir.value_or(QString()));

        const QLatin1String shareDir = ctx.rc.useOverlayfs ? QLatin1String("/remora/share/")
                                                           : QLatin1String("/data/media/0/");
        const QLatin1String appDir("/system/system_ext/app/");
        // Labels start a line and share it with the first value. With no binds the probe
        // prints binds=devs=, while either label inside a path is just part of the path.
        const QLatin1String header("binds=");
        bool inBinds = false;
        for (QStringView line : QStringView(out).mid(argsStart + 3).tokenize(QLatin1Char('\n'))) {
            if (!inBinds) {
                if (!line.startsWith(header)) continue;
                line = line.sliced(header.size());
                inBinds = true;
            }
            if (line.startsWith(QLatin1String("devs="))) return expected.isEmpty();
            const QString bind = line.toString();
            const QString dest = bind.section(QLatin1Char(':'), 1, 1);
            if (!dest.startsWith(shareDir) && !dest.startsWith(appDir)) continue;
            if (!expected.removeOne(bind)) return false;  // order is immaterial, duplicates count
        }
        return false;
    }();
    // DEVICES are docker-run flags baked like everything above, and the camera is the one that
    // DRIFTS: /dev/video* appears and vanishes with a replug, the resolver probes it live, and a
    // container created while the camera was absent carries only the GPU nodes — so the fast path
    // reported healthy while the new nodes never reached Android, and the manual `docker rm` this
    // path exists to remove was back (bd remora-usn0). Judged by the shared rule (both
    // directions, like the shares). We know the container is running, so an empty section
    // here is a genuinely device-less container.
    const bool devsOk = !containerDevicesStale(out.section(QLatin1String("devs="), 1)
                                                   .section(QLatin1String("nets="), 0, 0)
                                                   .simplified()
                                                   .split(QLatin1Char(' '), Qt::SkipEmptyParts),
                                               ctx.rc);
    // NETWORKING is baked at docker run like everything above, and it is the one whose warm-
    // reconnect no-op is invisible from inside Android: a profile switched to macvlan reconnects
    // onto the bridged container it already had, the deploy reports success, and the only symptom
    // is an adb target that never answers — while `plan` and `check` both describe the macvlan
    // deployment that was never created (bd remora-400).
    const bool netOk = !containerNetworkStale(
        out.section(QLatin1String("nets="), 1).section(QLatin1Char('\n'), 0, 0), ctx.rc);
    // The updater channel is a docker-run bind like the shares: a container created without it
    // keeps an in-Android updater that can neither see an update nor ask for one.
    const bool updaterOk = !containerLacksUpdaterBind(out, ctx.rc);
    if (argsOk && bindsOk && devsOk && netOk && updaterOk)
        return reconnectRun(backend, cfg, sink, sp, caps, windowTitle, fullscreenDisplay);
    return deploy();
}

void ConsoleSink::state(const QString &step, StepState st, const QString &detail,
                        const QString &stderrTail) {
    QString glyph;
    if (st == StepState::Ok)
        glyph = QStringLiteral("✓");
    else if (st == StepState::Failed)
        glyph = QStringLiteral("✗");
    else if (st == StepState::Skipped)
        glyph = QStringLiteral("·");
    else
        return;  // skip pending/running for a clean one-line-per-step log

    QTextStream out(stdout);
    out << "  " << glyph << " " << step;
    if (!detail.isEmpty()) out << " — " << detail;
    out << "\n";
    out.flush();
    if (st == StepState::Failed && !stderrTail.isEmpty()) {
        QTextStream err(stderr);
        for (const QString &l : stderrTail.split(QLatin1Char('\n')))
            err << "      | " << l << "\n";
    }
}

}  // namespace remora

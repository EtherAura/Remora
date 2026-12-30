#include "engine/GuestVm.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>

#include "core/Guest.h"
#include "core/ManagedHost.h"

#ifdef Q_OS_WIN
#include <windows.h>

#include <string>
#endif

namespace remora {

namespace {

// Loopback ports, chosen once at provisioning and kept: a profile's adb target is derived from
// them, so moving them would strand every target already resolved. Shifted together in steps of
// 100 when the defaults are taken.
constexpr int kDefaultQmpPort = 47021;
constexpr int kDefaultSshPort = 47022;
constexpr int kDefaultAdbFirst = 47555;
constexpr int kAdbCount = 20;
constexpr int kGuestProbeTimeoutMs = 8000;
// ssh-keygen and qemu-img create finish in well under a second; past this one is hung, and the
// start names the provision step instead of waiting on it for ever.
constexpr int kGuestProvisionTimeoutMs = 60000;
constexpr int kGuestProvisionTimeoutS = kGuestProvisionTimeoutMs / 1000;
// How long a start waits for another start of the same guest: that one may run four provisioning
// commands, each up to its own limit, and the fifth share is for everything else it does.
constexpr int kGuestStartLockTimeoutMs = 5 * kGuestProvisionTimeoutMs;
// A lock file that still names no process after this long was left by a crash or a power cut.
constexpr int kGuestBlankLockMs = 5000;
const QString kUser = QStringLiteral("remora");

bool videoPrototype() { return qEnvironmentVariableIntValue("REMORA_GUEST_VIDEO_PROTOTYPE") == 1; }

struct State {
    // Keep the prototype's forwarded ports beyond the normal guest's allocation range.
    explicit State(int offset = videoPrototype() ? 3000 : 0)
        : qmpPort(kDefaultQmpPort + offset), sshPort(kDefaultSshPort + offset),
          adbLocalFirst(kDefaultAdbFirst + offset) {}
    qint64 pid = 0;
    int qmpPort;
    int sshPort;
    int adbLocalFirst;
    int adbCount = kAdbCount;
    QString accel;
    QString imageSha;  // system.qcow2's, from the manifest the overlay was made against
    // The imageSha that WHPX's own interrupt controller did not boot here and QEMU's did. A start
    // of that image goes straight to QEMU's; another image, or a system reset, tries again.
    QString qemuIrqchipFor;
    QString imageDir;
    QString qemuLog;
};

QString path(const QString &name) { return GuestVm::stateDir() + QLatin1Char('/') + name; }

State readState() {
    State s;
    QFile f(path(QStringLiteral("state.json")));
    if (!f.open(QIODevice::ReadOnly)) return s;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    s.pid = o.value(QStringLiteral("pid")).toInteger();
    s.qmpPort = o.value(QStringLiteral("qmpPort")).toInt(s.qmpPort);
    s.sshPort = o.value(QStringLiteral("sshPort")).toInt(s.sshPort);
    s.adbLocalFirst = o.value(QStringLiteral("adbLocalFirst")).toInt(s.adbLocalFirst);
    s.adbCount = o.value(QStringLiteral("adbCount")).toInt(kAdbCount);
    s.accel = o.value(QStringLiteral("accel")).toString();
    s.imageSha = o.value(QStringLiteral("imageSha")).toString();
    s.qemuIrqchipFor = o.value(QStringLiteral("qemuIrqchipFor")).toString();
    s.imageDir = o.value(QStringLiteral("imageDir")).toString();
    s.qemuLog = o.value(QStringLiteral("qemuLog")).toString();
    return s;
}

bool writeState(const State &s) {
    QJsonObject o;
    o.insert(QStringLiteral("pid"), s.pid);
    o.insert(QStringLiteral("qmpPort"), s.qmpPort);
    o.insert(QStringLiteral("sshPort"), s.sshPort);
    o.insert(QStringLiteral("adbLocalFirst"), s.adbLocalFirst);
    o.insert(QStringLiteral("adbCount"), s.adbCount);
    o.insert(QStringLiteral("accel"), s.accel);
    o.insert(QStringLiteral("imageSha"), s.imageSha);
    if (!s.qemuIrqchipFor.isEmpty())
        o.insert(QStringLiteral("qemuIrqchipFor"), s.qemuIrqchipFor);
    o.insert(QStringLiteral("imageDir"), s.imageDir);
    o.insert(QStringLiteral("qemuLog"), s.qemuLog);
    QSaveFile f(path(QStringLiteral("state.json")));
    const QByteArray json = QJsonDocument(o).toJson();
    return f.open(QIODevice::WriteOnly) && f.write(json) == json.size() && f.commit();
}

void registerEndpoint(const State &s) {
    ManagedHost h;
    h.alias = guestAlias();
    h.user = kUser;
    h.sshPort = s.sshPort;
    h.identityFile = QDir::toNativeSeparators(path(QStringLiteral("client")));
    h.knownHostsFile = QDir::toNativeSeparators(path(QStringLiteral("known_hosts")));
    h.adbLocalFirst = s.adbLocalFirst;
    h.adbCount = s.adbCount;
    h.accelerator = s.accel;
    registerManagedHost(h);
}

ProcResult probeGuestDocker(Spawner &sp, int timeoutMs) {
    return sp.runTimed(Spawner::sshArgv(guestAlias(), QStringLiteral("docker info >/dev/null")),
                       timeoutMs);
}

// One QMP exchange: greeting, capabilities, then `cmd` if requested. A reply establishes
// that the guest's monitor is responding without relying on a saved PID.
bool qmp(int port, const char *cmd, int timeoutMs = 2000) {
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, quint16(port));
    if (!s.waitForConnected(timeoutMs) || !s.waitForReadyRead(timeoutMs)) return false;
    s.readAll();
    s.write("{\"execute\":\"qmp_capabilities\"}\n");
    if (!s.waitForReadyRead(timeoutMs)) return false;
    s.readAll();
    if (videoPrototype()) {
        // A listener on a prototype port can belong to a different VM.
        s.write("{\"execute\":\"query-name\"}\n");
        if (!s.canReadLine() && !s.waitForReadyRead(timeoutMs)) return false;
        const QJsonObject reply = QJsonDocument::fromJson(s.readLine()).object();
        if (reply.value(QStringLiteral("return")).toObject().value(QStringLiteral("name")).toString()
            != QLatin1String("remora-guest-video")) return false;
    }
    if (cmd) {
        s.write(cmd);
        s.waitForBytesWritten(timeoutMs);
        s.waitForReadyRead(timeoutMs);
    }
    return true;
}

bool portFree(int port) {
    QTcpServer srv;
    return srv.listen(QHostAddress::LocalHost, quint16(port));
}

bool blockFree(const State &s) {
    if (!portFree(s.qmpPort) || !portFree(s.sshPort)) return false;
    for (int i = 0; i < s.adbCount; ++i)
        if (!portFree(s.adbLocalFirst + i)) return false;
    return true;
}

QString manifestLine(const QString &dir, const QString &file) {
    QFile f(dir + QStringLiteral("/manifest.txt"));
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
    if (file.isEmpty()) return lines.value(0).trimmed();
    for (const QString &l : lines)
        if (l.endsWith(QStringLiteral("  ") + file)) return l.section(QLatin1Char(' '), 0, 0);
    return {};
}

// The first of the shipped image's files that is not there, empty when all are. A file, not
// merely a name: a directory where the kernel should be is no image either.
QString missingGuestFile(const QString &img) {
    for (const char *f : {"vmlinuz", "system.qcow2", "cmdline", "manifest.txt"})
        if (!QFileInfo(img + QLatin1Char('/') + QLatin1String(f)).isFile()) return QLatin1String(f);
    return {};
}

// What QEMU prints when it cannot use the accelerator it was given.
bool whpxUnavailable(const QString &qemuOutput) {
    return qemuOutput.contains(QLatin1String("No accelerator found")) ||
           qemuOutput.contains(QLatin1String("failed to initialize whpx"));
}

// The hypervisor itself is missing, which no choice of interrupt controller changes. QEMU reports
// ENOSPC for it.
bool whpxAbsent(const QString &qemuOutput) {
    return qemuOutput.contains(QLatin1String("No accelerator found")) ||
           qemuOutput.contains(QLatin1String("No space left on device"));
}

void say(const LineSink &log, const QString &text) {
    if (log) log(QStringLiteral("stdout"), text);
}

// The steps of a guest start, by the names `remora guest start` prints and a failure names. They
// are what a user quotes back from a machine nobody else can see, so keep them stable.
const QString kStepOpenSsh = QStringLiteral("OpenSSH Client present");
const QString kStepPlatform = QStringLiteral("Hypervisor Platform on");
const QString kStepCpuVirt = QStringLiteral("CPU virtualization on");
const QString kStepFiles = QStringLiteral("guest files present");
const QString kStepProvision = QStringLiteral("guest disks and keys ready");
const QString kStepQemu = QStringLiteral("QEMU started");
const QString kStepSsh = QStringLiteral("SSH reachable");
const QString kStepDocker = QStringLiteral("Docker reachable");

void stepDone(const LineSink &log, const QString &step, const QString &note = {}) {
    say(log, note.isEmpty() ? QStringLiteral("guest start: %1: ok").arg(step)
                            : QStringLiteral("guest start: %1: ok (%2)").arg(step, note));
}

// A step that only asks something of this PC. Off is the caller's to fail, so it says nothing.
void stepAsked(const LineSink &log, const QString &step, HostFact fact) {
    if (fact == HostFact::On) stepDone(log, step);
    if (fact == HostFact::Unknown)
        say(log, QStringLiteral("guest start: %1: could not be checked, going on").arg(step));
}

// The last start's failure, kept beside state.json so a status asked later (the Runners tab, a
// second process) can name it after the start's own output is gone. One line each: the reason is
// shown in a tooltip, and the start's full output stays in its log.
const QString kFailureFile = QStringLiteral("last-start-failure.json");

QString firstLine(const QString &text) {
    return text.trimmed().section(QLatin1Char('\n'), 0, 0).trimmed();
}

struct StartFailure {
    QString step;
    QString reason;
    QString accel;  // what that start ran or would have run on; empty in an earlier version's record
};

void recordStartFailure(const StartFailure &failure) {
    if (!QDir().mkpath(GuestVm::stateDir())) return;
    const QString out = path(kFailureFile);
    // QSaveFile writes through a symlink to its target: a link here goes, and is never followed.
    if (QFileInfo(out).isSymLink() && !QFile::remove(out)) return;
    QJsonObject o;
    o.insert(QStringLiteral("step"), failure.step);
    o.insert(QStringLiteral("reason"), firstLine(failure.reason));
    o.insert(QStringLiteral("accel"), failure.accel);
    QSaveFile f(out);
    const QByteArray json = QJsonDocument(o).toJson();
    if (f.open(QIODevice::WriteOnly) && f.write(json) == json.size()) f.commit();
}

void clearStartFailure() {
    const QString out = path(kFailureFile);
    if (QFileInfo::exists(out) || QFileInfo(out).isSymLink()) QFile::remove(out);
}

// All empty when there is no record, or none that names a step.
StartFailure readStartFailure() {
    const QString in = path(kFailureFile);
    if (!QFileInfo(in).isFile() || QFileInfo(in).isSymLink()) return {};
    QFile f(in);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QJsonObject o = QJsonDocument::fromJson(f.read(64 * 1024)).object();
    const QString step = firstLine(o.value(QStringLiteral("step")).toString());
    if (step.isEmpty()) return {};
    return {step, firstLine(o.value(QStringLiteral("reason")).toString()),
            firstLine(o.value(QStringLiteral("accel")).toString())};
}

// Whether a readiness probe got as far as a shell in the guest: ssh's own failures are 255, a
// deadline is 124, and an ssh that could not be run at all is the spawner's 127. Anything else is
// the remote command's exit, so SSH answered and it is Docker that did not.
bool sshAnswered(const ProcResult &p) {
    if (p.rc == 0) return true;
    if (p.rc < 0 || p.rc == 124 || p.rc == 255) return false;
    return !(p.rc == 127 && p.stderrTail.startsWith(QLatin1String("failed to start")));
}

// Removes what a failed ssh-keygen or qemu-img create left at `out`, which the next start would
// take as made. Only for a path this start found missing. A link found missing points somewhere
// out of reach, such as a drive that is not mounted: the link is the user's and stays, and only a
// file that is now where it points goes.
void removeHalfMade(const QString &out) {
    const QFileInfo made(out);
    if (!made.isSymLink()) QFile::remove(out);
    else if (made.exists()) QFile::remove(made.canonicalFilePath());
}

// One start at a time prepares and launches the guest of a state directory. Whoever holds this lock
// is the only start that makes or removes the keys and disks there, writes known_hosts and
// state.json, or runs QEMU on them; the others wait, then look again at what it left. It is one
// QLockFile's, not a process's, so two worker threads of the window exclude each other as the
// window and the command line do. A system reset takes it as a start does.
//
// Empty once `lock` is held, else why it is not: the reason a failed start or reset gives. The
// caller has set its stale time to 0.
QString takeStartLock(QLockFile &lock, int limitMs, Spawner &sp, const LineSink &log) {
    const QString file = lock.fileName();
    const QString cannotMake =
        QStringLiteral("cannot make the lock file %1").arg(QDir::toNativeSeparators(file));
    QDeadlineTimer limit(limitMs, Qt::PreciseTimer);
    bool said = false;
    for (int absent = 0;;) {
        // Neither is a start's lock, and QLockFile would take it for one that is held for ever.
        const QFileInfo at(file);
        if (at.isSymLink() || (at.exists() && !at.isFile()))
            return cannotMake + QStringLiteral(": a folder or a link is in its place");
        if (lock.tryLock(0)) return {};
        if (lock.error() != QLockFile::LockFailedError) return cannotMake;
        qint64 pid = 0;
        QString host, app;
        if (!lock.getLockInfo(&pid, &host, &app)) {
            // With no process to ask about, age is all there is. A start writes its process as it
            // takes the lock, and the system's own lock on the file still guards one that has not.
            lock.setStaleLockTime(kGuestBlankLockMs);
            const bool taken = lock.tryLock(0);
            lock.setStaleLockTime(0);
            if (taken) return {};
        }
        // Windows calls a folder it may not write to a held lock too, but then no file is there.
        absent = QFileInfo::exists(file) ? 0 : absent + 1;
        if (absent == 8) return cannotMake;
        if (limit.hasExpired())
            return QStringLiteral("another start of Remora's Linux guest is still running") +
                   (pid > 0 ? QStringLiteral(" (process %1)").arg(pid) : QString());
        if (!said)
            say(log, QStringLiteral("another start of Remora's Linux guest is under way: waiting "
                                    "for it"));
        said = true;
        sp.waitMs(250);
    }
}

// Whether the QEMU in state.json, whose monitor did not answer, is one that a start launched just
// now: a start lets go of the lock once its QEMU is alive, and the monitor can take longer. An
// older pid is not asked about, because it can be any process's by now.
bool stillOpening(Spawner &sp, const State &s) {
    const QDateTime written = QFileInfo(path(QStringLiteral("state.json"))).lastModified();
    return s.pid > 0 && written.isValid() &&
           qAbs(written.msecsTo(QDateTime::currentDateTimeUtc())) < 60000 &&
           sp.detachedAlive({s.pid, s.qemuLog});
}

QString qemuImg() {
    const QString env = qEnvironmentVariable("REMORA_GUEST_QEMU_IMG");
    if (!env.isEmpty()) return env;
#ifdef Q_OS_WIN
    if (qEnvironmentVariableIsEmpty("REMORA_GUEST_QEMU"))
        return QCoreApplication::applicationDirPath() + QStringLiteral("/qemu/qemu-img.exe");
#endif
    return QStringLiteral("qemu-img");
}

QString firmwareDir() {
#ifdef Q_OS_WIN
    if (qEnvironmentVariableIsEmpty("REMORA_GUEST_QEMU"))
        return QCoreApplication::applicationDirPath() + QStringLiteral("/qemu/share");
#endif
    return {};
}

// With virtualization known to be on, naming the firmware would only send the user to the wrong
// place.
QString whpxMissing(HostFact cpu) {
    QString why = QStringLiteral(
        "Remora runs Android in a small Linux virtual machine of its own, and Windows lets it use "
        "the processor's virtualization only through the Windows Hypervisor Platform, which is not "
        "available. Turn it on in Settings > System > Optional features > More Windows features > "
        "Windows Hypervisor Platform (or, as administrator: dism /online /enable-feature "
        "/featurename:HypervisorPlatform /all), then restart Windows. ");
    if (cpu != HostFact::On)
        why += QStringLiteral("If it is already on, virtualization (Intel VT-x or AMD-V) is turned "
                              "off in the PC's firmware settings. ");
    return why + QStringLiteral(
                     "guest_accel=tcg runs the guest without it, for testing only: Android boots "
                     "and its apps can be listed, but the mirror cannot show the screen.");
}

const QString kCpuVirtOff = QStringLiteral(
    "Remora runs Android in a small Linux virtual machine of its own, and the processor's "
    "virtualization, which that needs, is turned off in this PC's firmware. Turn on Intel VT-x or "
    "AMD-V (often called SVM) in the PC's firmware (BIOS/UEFI) settings, then start Remora again.");

#ifdef Q_OS_WIN
// A Windows restart ends the session with the guest running, and QEMU, which has no window, is
// simply terminated: a power cut to the guest, whose last seconds of writes are lost and whose
// disks need journal recovery at the next boot (seen: Windows was down 8 s after the
// restart began). The watcher is what stops the guest properly first. One per guest, held by
// name; a stop waits on the same name, so whoever stopped the guest (an installer about to
// replace remora-gui.exe) finds the watcher gone too.
std::wstring watchMutexName(int qmpPort) {
    return L"Local\\RemoraGuestWatch-" + std::to_wstring(qmpPort);
}

void awaitWatcher(int qmpPort) {
    HANDLE m = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, watchMutexName(qmpPort).c_str());
    if (!m) return;
    const DWORD r = WaitForSingleObject(m, 5000);
    if (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED) ReleaseMutex(m);
    CloseHandle(m);
}

// remora-gui.exe, beside this program: it has no console, and Windows ends a console program at
// once, whatever it asked for. This program when there is none (a dev tree).
QString watcherProgram() {
    const QString gui = QCoreApplication::applicationDirPath() + QStringLiteral("/remora-gui.exe");
    return QFileInfo::exists(gui) ? gui : QCoreApplication::applicationFilePath();
}

struct Watch {
    GuestVm *vm;
    const LineSink *log;
};
Watch *g_watch = nullptr;

LRESULT CALLBACK watchProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_QUERYENDSESSION) return TRUE;
    if (msg == WM_ENDSESSION) {
        // Only once the end is certain: a restart the user cancels must not cost them the guest.
        if (wp && g_watch) {
            say(*g_watch->log, QStringLiteral("Windows is ending the session: powering the "
                                              "guest down first"));
            say(*g_watch->log, g_watch->vm->stop(*g_watch->log).detail);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
#endif

}  // namespace

QString GuestVm::stateDir() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
           (videoPrototype() ? QStringLiteral("/remora/guest-video-prototype")
                             : QStringLiteral("/remora/guest"));
}

QString GuestVm::imageDir() {
    const QString env = qEnvironmentVariable("REMORA_GUEST_IMAGE_DIR");
    if (!env.isEmpty()) return env;
    return QCoreApplication::applicationDirPath() + QStringLiteral("/guest");
}

QString GuestVm::qemuProgram() {
    const QString env = qEnvironmentVariable("REMORA_GUEST_QEMU");
    if (!env.isEmpty()) return env;
#ifdef Q_OS_WIN
    return QCoreApplication::applicationDirPath() + QStringLiteral("/qemu/qemu-system-x86_64.exe");
#else
    return QStringLiteral("qemu-system-x86_64");
#endif
}

void GuestVm::registerFromState() {
    if (!localDockerIsGuest() && !QFileInfo::exists(path(QStringLiteral("state.json")))) return;
    registerEndpoint(readState());
}

GuestVm::Status GuestVm::status() const {
    Status st;
    const QString img = imageDir();
    st.shipped = QFileInfo::exists(img + QStringLiteral("/system.qcow2"));
    st.image = manifestLine(img, {});
    st.provisioned = QFileInfo::exists(path(QStringLiteral("data.qcow2"))) &&
                     QFileInfo::exists(path(QStringLiteral("client")));
    const State s = readState();
    st.running = qmp(s.qmpPort, nullptr, 1000);
    st.pid = st.running ? s.pid : 0;
    st.sshPort = s.sshPort;
    st.accel = s.accel;
    const StartFailure failure = readStartFailure();
    st.failedStep = failure.step;
    st.failureReason = failure.reason;
    return st;
}

bool GuestVm::isReady() {
    const State s = readState();
    if (!qmp(s.qmpPort, nullptr, 1000)) return false;
    registerEndpoint(s);
    return probeGuestDocker(sp_, kGuestProbeTimeoutMs).rc == 0;
}

StepResult GuestVm::ensureRunning(const ResolvedConfig &rc, const LineSink &log) {
    // A failure records itself where it is made (failedAt); a start that gets through forgets
    // the last one.
    const StepResult r = ensureRunning(rc, log, Retry{});
    if (r.ok) clearStartFailure();
    return r;
}

GuestChip guestRunnerChip(bool running, const QString &failedStep, const QString &failureReason,
                          const QString &dockerError, const QString &stateDir) {
    if (running) {
        if (dockerError.isEmpty()) return {};
        return {QStringLiteral("? guest unavailable"), QStringLiteral("unknown"),
                QStringLiteral("Remora's Linux guest is running, but Docker in it did not "
                               "answer: %1").arg(dockerError)};
    }
    if (failedStep.isEmpty())
        return {QStringLiteral("○ guest stopped"), QStringLiteral("down"),
                QStringLiteral("Connect starts Remora's Linux guest. If it fails to start, open "
                               "the Log pane for details.")};
    const QString dir = QDir::toNativeSeparators(stateDir);
    const QString sep(QDir::separator());
    QString tip = QStringLiteral("Remora's Linux guest did not start: step \"%1\" failed")
                      .arg(failedStep);
    if (!failureReason.isEmpty()) tip += QStringLiteral(": ") + failureReason;
    tip += QStringLiteral("\n\nLinux console log: %1%2console.log\n"
                          "`remora guest diagnose` writes a report for a bug to %1%2diagnose.txt\n"
                          "Connect tries the start again.")
               .arg(dir, sep);
    return {QStringLiteral("✕ guest start failed: %1").arg(failedStep), QStringLiteral("down"),
            tip};
}

QString guestStatusText(const GuestVm::Status &st, const QString &imageDir, const QString &stateDir) {
    const QString dir = QDir::toNativeSeparators(stateDir);
    QString text =
        QStringLiteral("guest:   ") +
        (st.running ? QStringLiteral("running (%1, pid %2, ssh on 127.0.0.1:%3)")
                          .arg(st.accel)
                          .arg(st.pid)
                          .arg(st.sshPort)
                    : QStringLiteral("stopped")) +
        QStringLiteral("\nimage:   ") +
        (st.shipped ? st.image
                    : QStringLiteral("not installed (expected in %1)")
                          .arg(QDir::toNativeSeparators(imageDir))) +
        QStringLiteral("\nstate:   ") + dir +
        (st.provisioned ? QString() : QStringLiteral(" (nothing provisioned yet)")) +
        QLatin1Char('\n');
    // A guest that runs now is not explained by an old failure. The record is one line each, but
    // it is read from a file: a stray line break must not break the layout.
    const QString step = st.failedStep.simplified();
    if (st.running || step.isEmpty()) return text;
    const QString reason = st.failureReason.simplified();
    const QString sep(QDir::separator());
    text += QStringLiteral("last start failed: ") + step +
            (reason.isEmpty() ? QString() : QStringLiteral(": ") + reason) + QLatin1Char('\n');
    text += QStringLiteral("         Linux console log: %1%2console.log\n"
                           "         `remora guest diagnose` writes a report for a bug to "
                           "%1%2diagnose.txt\n")
                .arg(dir, sep);
    return text;
}

StepResult GuestVm::ensureRunning(const ResolvedConfig &rc, const LineSink &log, Retry retry) {
    State s = readState();
    bool running = qmp(s.qmpPort, nullptr, 1000);
    // Another start can have launched it, and written what it is, between those two lines.
    if (running) s = readState();
    // Known before the first step, because any of them can fail and state.json only learns it once
    // QEMU was spawned. A guest that runs already keeps its own, whatever is asked for now.
    QString accel = running ? s.accel : rc.guestAccel;
    if (!running && (accel.isEmpty() || accel == QLatin1String("auto")))
        accel = sp_.localOs() == LocalOs::Windows ? QStringLiteral("whpx") : QStringLiteral("kvm");
    const auto failedAt = [&accel](const QString &step, const QString &why,
                                   const QString &tail = {}) {
        recordStartFailure({step, why, accel});
        return StepResult::fail(
            QStringLiteral("guest start failed at step \"%1\": %2").arg(step, why), tail);
    };
    if (sp_.localOs() == LocalOs::Windows) {
        if (sp_.findExecutable(QStringLiteral("ssh")).isEmpty())
            return failedAt(kStepOpenSsh, QStringLiteral(
                "Remora needs the OpenSSH Client to connect to its Linux guest. Install OpenSSH "
                "Client in Windows Settings > Optional features, then reopen Remora."));
        stepDone(log, kStepOpenSsh);
    }
    const QString img = imageDir();
    const int lockLimitMs = startLockMs_ > 0 ? startLockMs_ : kGuestStartLockTimeoutMs;
    QLockFile startLock(path(QStringLiteral("start.lock")));  // makes nothing until it is taken
    startLock.setStaleLockTime(0);  // stale = the holder's process is gone, never mere age
    if (!running) {
        // Asked before anything is made: QEMU would only say it later, and in its own words.
        if (sp_.localOs() == LocalOs::Windows && accel == QLatin1String("whpx")) {
            const VirtualizationState v = sp_.virtualization();
            // With both off the firmware is the one to name: the Windows feature does nothing
            // until that is changed.
            if (v.platform == HostFact::Off && v.cpu != HostFact::Off)
                return failedAt(kStepPlatform, whpxMissing(v.cpu));
            stepAsked(log, kStepPlatform, v.platform);
            if (v.cpu == HostFact::Off) return failedAt(kStepCpuVirt, kCpuVirtOff);
            stepAsked(log, kStepCpuVirt, v.cpu);
        }
        if (videoPrototype() &&
            (!manifestLine(img, {}).endsWith(QLatin1String("-remora-video")) ||
             qEnvironmentVariableIsEmpty("REMORA_GUEST_QEMU"))) {
            return failedAt(kStepFiles, QStringLiteral("The video prototype needs REMORA_GUEST_QEMU "
                "and REMORA_GUEST_IMAGE_DIR set to an image from guest/build.sh --video-prototype"));
        }
        if (const QString missing = missingGuestFile(img); !missing.isEmpty())
            return failedAt(kStepFiles,
                QStringLiteral("Remora's Linux guest is not installed: %1 has no %2. "
                               "Reinstall Remora.")
                    .arg(QDir::toNativeSeparators(img), missing));
        stepDone(log, kStepFiles, QDir::toNativeSeparators(img));
        if (!QDir().mkpath(stateDir()))
            return failedAt(kStepProvision, QStringLiteral("cannot create %1").arg(stateDir()));

        if (const QString why = takeStartLock(startLock, lockLimitMs, sp_, log); !why.isEmpty())
            return failedAt(kStepProvision, why);
        // What was read before the lock may be another start's past: from here on only this counts.
        const qint64 pidBefore = s.pid;
        s = readState();
        running = qmp(s.qmpPort, nullptr, 1000);
        if (!running && s.pid != retry.endedPid) {
            // A pid that is new since is another start's QEMU for certain, and the wait below
            // knows a slow one from a dead one. The same pid may only look like one, so it has to
            // answer.
            if (s.pid != pidBefore) running = stillOpening(sp_, s);
            for (int waited = 0; !running && waited < 10000 && stillOpening(sp_, s); waited += 500) {
                sp_.waitMs(500);
                running = qmp(s.qmpPort, nullptr, 1000);
            }
        }
        if (running) {
            accel = s.accel;
            startLock.unlock();
        }
    }
    Detached qemuProcess{s.pid, s.qemuLog};
    // Set by the start below, and only for WHPX's own interrupt controller: how long that guest
    // has to answer SSH before QEMU's is tried instead.
    QDeadlineTimer hypervisorIrqchip(QDeadlineTimer::Forever);
    bool onHypervisorIrqchip = false;
    if (running) {
        registerEndpoint(s);
        retry.qemuIrqchip = false;  // whoever started it knows, and remembers, what it runs on
        stepDone(log, kStepQemu, QStringLiteral("already running, pid %1").arg(s.pid));
    } else {
        // Keys: the client's, and the host key the guest is HANDED (see guest/rootfs/etc/init.d/
        // remora-guest), which is what lets known_hosts pin it before the first connection.
        for (const auto &[file, comment] : {std::pair{QStringLiteral("client"),
                                                      QStringLiteral("remora-client")},
                                            std::pair{QStringLiteral("ssh_host_ed25519_key"),
                                                      QStringLiteral("remora-guest")}}) {
            if (QFileInfo::exists(path(file))) continue;
            const ProcResult r = sp_.runTimed({QStringLiteral("ssh-keygen"), QStringLiteral("-q"),
                                               QStringLiteral("-t"), QStringLiteral("ed25519"),
                                               QStringLiteral("-N"), QString(), QStringLiteral("-C"),
                                               comment, QStringLiteral("-f"),
                                               QDir::toNativeSeparators(path(file))},
                                              kGuestProvisionTimeoutMs, log);
            if (r.rc != 0) {
                removeHalfMade(path(file));
                removeHalfMade(path(file) + QStringLiteral(".pub"));
            }
            if (r.rc == 124)
                return failedAt(kStepProvision,
                                QStringLiteral("ssh-keygen did not finish making %1 within %2 s")
                                    .arg(file)
                                    .arg(kGuestProvisionTimeoutS),
                                r.stderrTail);
            if (r.rc != 0)
                return failedAt(kStepProvision,
                                QStringLiteral("ssh-keygen could not make %1").arg(file),
                                r.stderrTail);
        }

        // Ports: kept from the last start when they are still free, else the next free block.
        if (!blockFree(s)) {
            State t = s;
            const State defaults;
            bool found = false;
            for (int i = 1; i <= 20 && !found; ++i) {
                t.qmpPort = defaults.qmpPort + 100 * i;
                t.sshPort = defaults.sshPort + 100 * i;
                t.adbLocalFirst = defaults.adbLocalFirst + 100 * i;
                found = blockFree(t);
            }
            if (!found)
                return failedAt(kStepProvision, QStringLiteral(
                    "no free block of loopback ports for the guest (tried %1 upward)")
                                            .arg(defaults.qmpPort));
            s = t;
        }
        {
            QFile pub(path(QStringLiteral("ssh_host_ed25519_key.pub")));
            QFile kh(path(QStringLiteral("known_hosts")));
            if (!pub.open(QIODevice::ReadOnly) ||
                !kh.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return failedAt(kStepProvision,
                                QStringLiteral("cannot write the guest's known_hosts"));
            const QStringList key =
                QString::fromUtf8(pub.readAll()).trimmed().split(QLatin1Char(' '));
            kh.write(QStringLiteral("[127.0.0.1]:%1 %2 %3\n")
                         .arg(s.sshPort)
                         .arg(key.value(0), key.value(1))
                         .toUtf8());
        }

        // Disks. The overlay is rebuilt whenever the shipped image changed (an update) or moved
        // (its backing path is absolute); the data disk never is.
        const QString sysImg = QDir(img).absoluteFilePath(QStringLiteral("system.qcow2"));
        const QString sha = manifestLine(img, QStringLiteral("system.qcow2"));
        const QString overlay = path(QStringLiteral("system-overlay.qcow2"));
        if (!QFileInfo::exists(overlay) || s.imageSha != sha || s.imageDir != img) {
            QFile::remove(overlay);
            const ProcResult r = sp_.runTimed({qemuImg(), QStringLiteral("create"), QStringLiteral("-q"),
                                               QStringLiteral("-f"), QStringLiteral("qcow2"),
                                               QStringLiteral("-b"), QDir::toNativeSeparators(sysImg),
                                               QStringLiteral("-F"), QStringLiteral("qcow2"),
                                               QDir::toNativeSeparators(overlay)},
                                              kGuestProvisionTimeoutMs, log);
            if (r.rc != 0) removeHalfMade(overlay);
            if (r.rc == 124)
                return failedAt(kStepProvision,
                                QStringLiteral("qemu-img did not finish creating the system "
                                               "overlay within %1 s")
                                    .arg(kGuestProvisionTimeoutS),
                                r.stderrTail);
            if (r.rc != 0)
                return failedAt(kStepProvision,
                                QStringLiteral("qemu-img could not create the system overlay"),
                                r.stderrTail);
            if (s.imageSha.isEmpty()) say(log, QStringLiteral("guest system: %1").arg(manifestLine(img, {})));
            else say(log, QStringLiteral("guest system updated: %1").arg(manifestLine(img, {})));
            s.imageSha = sha;
            s.imageDir = img;
        }
        const QString data = path(QStringLiteral("data.qcow2"));
        if (!QFileInfo::exists(data)) {
            // Sparse: it takes what the guest writes, up to this.
            const ProcResult r = sp_.runTimed({qemuImg(), QStringLiteral("create"), QStringLiteral("-q"),
                                               QStringLiteral("-f"), QStringLiteral("qcow2"),
                                               QDir::toNativeSeparators(data), QStringLiteral("256G")},
                                              kGuestProvisionTimeoutMs, log);
            // It did not exist before this run, so nothing the guest wrote is lost.
            if (r.rc != 0) removeHalfMade(data);
            if (r.rc == 124)
                return failedAt(kStepProvision,
                                QStringLiteral("qemu-img did not finish creating the data disk "
                                               "within %1 s")
                                    .arg(kGuestProvisionTimeoutS),
                                r.stderrTail);
            if (r.rc != 0)
                return failedAt(kStepProvision,
                                QStringLiteral("qemu-img could not create the data disk"),
                                r.stderrTail);
        }

        QFile cmdline(img + QStringLiteral("/cmdline"));
        if (!cmdline.open(QIODevice::ReadOnly))
            return failedAt(kStepFiles,
                            QStringLiteral("cannot read the guest's kernel command line"));
        stepDone(log, kStepProvision);

        GuestLaunch g;
        g.qemu = qemuProgram();
        g.firmwareDir = firmwareDir();
        g.accel = accel;
        g.disableXsave = retry.disableXsave;
        if (!s.qemuIrqchipFor.isEmpty() && s.qemuIrqchipFor == s.imageSha) retry.qemuIrqchip = true;
        g.qemuIrqchip = retry.qemuIrqchip;
        QMap<QString, QString> qemuEnv;
        if (videoPrototype()) {
#ifdef Q_OS_WIN
            g.videoDisplay = QStringLiteral("sdl,gl=on");
            g.firmwareDir = QFileInfo(g.qemu).absoluteDir().filePath(QStringLiteral("share"));
            qemuEnv.insert(QStringLiteral("WINQ_VAAPI"), QStringLiteral("1"));
#else
            g.videoDisplay = QStringLiteral("egl-headless");
#endif
        }
        g.memoryMb = rc.guestMemoryMb;
        // Half the machine, from 2 to 8: Android's first boot compiles every app, and it is
        // the machine's other half that the user is sitting at.
        g.cpus = rc.guestCpus > 0 ? rc.guestCpus : qBound(2, QThread::idealThreadCount() / 2, 8);
        g.kernel = QDir::toNativeSeparators(img + QStringLiteral("/vmlinuz"));
        if (QFileInfo::exists(img + QStringLiteral("/initramfs")))
            g.initrd = QDir::toNativeSeparators(img + QStringLiteral("/initramfs"));
        g.cmdline = QString::fromUtf8(cmdline.readAll()).trimmed();
        g.systemDisk = QDir::toNativeSeparators(overlay);
        g.dataDisk = QDir::toNativeSeparators(data);
        g.sshPort = s.sshPort;
        g.adbLocalFirst = s.adbLocalFirst;
        g.adbCount = s.adbCount;
        g.qmpPort = s.qmpPort;
        g.authorizedKey = QDir::toNativeSeparators(path(QStringLiteral("client.pub")));
        g.hostKey = QDir::toNativeSeparators(path(QStringLiteral("ssh_host_ed25519_key")));
        g.consoleLog = QDir::toNativeSeparators(path(QStringLiteral("console.log")));

        onHypervisorIrqchip =
            accel == QLatin1String("whpx") && !retry.qemuIrqchip && g.videoDisplay.isEmpty();
        say(log, QStringLiteral("starting Remora's Linux guest (%1, %2 MB, %3 CPUs)")
                     .arg(accel == QLatin1String("whpx") && retry.qemuIrqchip
                              ? QStringLiteral("whpx with QEMU's interrupt controller")
                              : accel)
                     .arg(g.memoryMb)
                     .arg(g.cpus));
        qemuProcess = sp_.spawnDetached(buildGuestQemuArgv(g), qemuEnv);
        if (qemuProcess.pid <= 0)
            return failedAt(kStepQemu, QStringLiteral("could not start %1").arg(g.qemu));
        s.pid = qemuProcess.pid;
        s.accel = accel;
        s.qemuLog = qemuProcess.log;
        if (!writeState(s))
            say(log, QStringLiteral("could not save the Linux guest state in %1").arg(stateDir()));
        registerEndpoint(s);

        // A missing accelerator fails within a second or two, before the guest exists at all;
        // catch it by name so the user reads what to turn on rather than QEMU's own words.
        sp_.waitMs(3000);
        if (!sp_.detachedAlive(qemuProcess)) {
            const QString why = sp_.readTail(qemuProcess.log, 6).trimmed();
            // Its own interrupt controller is one more thing WHPX can refuse to set up.
            if (onHypervisorIrqchip && !whpxAbsent(why)) {
                say(log, QStringLiteral("QEMU could not start with the Windows hypervisor's "
                                        "interrupt controller. Retrying with QEMU's."));
                retry.qemuIrqchip = true;
                retry.endedPid = qemuProcess.pid;
                startLock.unlock();  // the retry takes its own
                return ensureRunning(rc, log, retry);
            }
            if (whpxUnavailable(why))
                return failedAt(kStepQemu, whpxMissing(HostFact::Unknown), why);
            if (why.contains(QLatin1String("failed to initialize kvm")))
                return failedAt(kStepQemu,
                                QStringLiteral("QEMU cannot use KVM here (/dev/kvm missing or not "
                                               "yours)"),
                                why);
            return failedAt(kStepQemu,
                            QStringLiteral("the guest's QEMU exited at once (pid %1)")
                                .arg(qemuProcess.pid),
                            why);
        }
        startLock.unlock();
        stepDone(log, kStepQemu, QStringLiteral("pid %1").arg(qemuProcess.pid));
#ifdef Q_OS_WIN
        sp_.spawnDetached({watcherProgram(), QStringLiteral("guest"), QStringLiteral("watch")});
#endif
    }

    say(log, QStringLiteral("checking SSH and Docker in Remora's Linux guest"));
    ProcResult probe;
    const auto bootLogs = [&] {
        QStringList logs;
        if (probe.rc == 124)
            logs.append(QStringLiteral("The SSH and Docker readiness check timed out."));
        if (!probe.stderrTail.isEmpty())
            logs.append(QStringLiteral("SSH/Docker: %1").arg(probe.stderrTail));
        else if (probe.rc != 124)
            logs.append(QStringLiteral("The SSH and Docker readiness check returned exit code %1.")
                            .arg(probe.rc));
        if (!qemuProcess.log.isEmpty()) {
            const QString qemuLog = sp_.readTail(qemuProcess.log, 8).trimmed();
            if (!qemuLog.isEmpty()) logs.append(QStringLiteral("QEMU:\n%1").arg(qemuLog));
        }
        const QString console = sp_.readTail(path(QStringLiteral("console.log")), 12).trimmed();
        if (!console.isEmpty()) logs.append(QStringLiteral("Linux console:\n%1").arg(console));
        return logs.join(QLatin1Char('\n'));
    };
    // Boot to ssh is ~10 s on a hypervisor; TCG is an order of magnitude slower.
    const int budgetMs = startBudgetMs_ > 0 ? startBudgetMs_
                                            : (s.accel == QLatin1String("tcg") ? 900 : 180) * 1000;
    QDeadlineTimer deadline(budgetMs, Qt::PreciseTimer);
    // Half the budget: boot to SSH is a small part of it, and a guest given up on too early
    // runs on the slow interrupt controller for as long as this image is installed.
    if (onHypervisorIrqchip) hypervisorIrqchip.setRemainingTime(budgetMs / 2, Qt::PreciseTimer);
    // The step a failure names: SSH until a probe has once reached a shell in the guest, Docker
    // after that.
    bool sshReached = false;
    const auto waiting = [&sshReached] { return sshReached ? kStepDocker : kStepSsh; };
    // Stops the guest waited for and starts it again as `retry` says. Another start waiting for the
    // same guest can have done both already: its new guest is then joined, not stopped.
    const auto startAgain = [&](int graceMs) {
        if (const QString why = takeStartLock(startLock, lockLimitMs, sp_, log); !why.isEmpty())
            return failedAt(kStepProvision, why);
        if (readState().pid == s.pid || sp_.detachedAlive(qemuProcess)) {
            const StepResult stopped = stop({}, graceMs);
            if (!stopped.ok) return failedAt(waiting(), stopped.detail, stopped.stderrTail);
            retry.endedPid = s.pid;
        }
        startLock.unlock();  // the retry takes its own
        return ensureRunning(rc, log, retry);
    };
    while (!deadline.hasExpired()) {
        const int timeoutMs = qBound(1, int(deadline.remainingTime()), kGuestProbeTimeoutMs);
        probe = probeGuestDocker(sp_, timeoutMs);
        if (!sshReached && sshAnswered(probe)) {
            sshReached = true;
            stepDone(log, kStepSsh, QStringLiteral("127.0.0.1:%1").arg(s.sshPort));
        }
        if (probe.rc == 0) {
            stepDone(log, kStepDocker);
            // state.json is written under the lock here too, and only while it is this guest's.
            if (retry.qemuIrqchip && s.qemuIrqchipFor != s.imageSha && startLock.tryLock(5000)) {
                if (State now = readState(); now.pid == s.pid) {
                    now.qemuIrqchipFor = s.imageSha;
                    writeState(now);
                }
                startLock.unlock();
            }
            return StepResult::good(QStringLiteral("guest running (%1)").arg(s.accel));
        }
        if (s.accel == QLatin1String("whpx") &&
            guestXsaveInitPanicked(sp_.readTail(path(QStringLiteral("console.log")), 120))) {
            if (retry.disableXsave)
                return failedAt(waiting(),
                                QStringLiteral("the Linux guest still panicked during CPU "
                                               "initialization with XSAVE disabled"),
                                bootLogs());
            say(log, QStringLiteral("The Linux guest panicked during XSAVE initialization. "
                                    "Retrying WHPX with XSAVE disabled."));
            // This panic occurs before the guest mounts its disks or starts the ACPI service.
            retry.disableXsave = true;
            return startAgain(1000);
        }
        // A live QEMU can take longer to open or answer its monitor during startup.
        const bool gone = !sp_.detachedAlive(qemuProcess) && !qmp(s.qmpPort, nullptr, 1000);
        if (onHypervisorIrqchip && !sshReached && (gone || hypervisorIrqchip.hasExpired())) {
            say(log, QStringLiteral("The Linux guest did not start with the Windows hypervisor's "
                                    "interrupt controller. Retrying with QEMU's."));
            // A guest that is only slow may have its disks mounted: give it time to power down.
            retry.qemuIrqchip = true;
            return startAgain(5000);
        }
        if (gone)
            return failedAt(waiting(), QStringLiteral("the guest stopped while booting"),
                            bootLogs());
        sp_.waitMs(qMin(2000, int(deadline.remainingTime())));
    }
    return failedAt(waiting(),
                    QStringLiteral("SSH and Docker did not become ready in the Linux guest "
                                   "within %1 s").arg(budgetMs / 1000),
                    bootLogs());
}

StepResult GuestVm::stop(const LineSink &log, int graceMs) {
    const State s = readState();
    if (!qmp(s.qmpPort, nullptr, 1000)) return StepResult::good(QStringLiteral("guest not running"));
    // A shutdown stops every container first, and under TCG that alone outlasts a minute: the
    // quit below is a power cut, so give an emulated guest the time a clean one needs.
    if (s.accel == QLatin1String("tcg")) graceMs = qMax(graceMs, 240000);
    say(log, QStringLiteral("powering the guest down"));
    qmp(s.qmpPort, "{\"execute\":\"system_powerdown\"}\n");
    const auto stopped = [&s](const QString &detail) {
#ifdef Q_OS_WIN
        awaitWatcher(s.qmpPort);
#endif
        return StepResult::good(detail);
    };
    for (int waited = 0; waited < graceMs; waited += 1000) {
        sp_.waitMs(1000);
        if (!qmp(s.qmpPort, nullptr, 500)) return stopped(QStringLiteral("guest stopped"));
    }
    qmp(s.qmpPort, "{\"execute\":\"quit\"}\n");
    for (int waited = 0; waited < 10000; waited += 1000) {
        sp_.waitMs(1000);
        if (!qmp(s.qmpPort, nullptr, 500))
            return stopped(QStringLiteral("guest stopped (it did not power down within %1 s, so "
                                          "QEMU was told to quit)")
                               .arg(graceMs / 1000));
    }
    return StepResult::fail(QStringLiteral("the guest's QEMU (pid %1) would not stop").arg(s.pid));
}

int GuestVm::watchSessionEnd(const LineSink &log) {
#ifdef Q_OS_WIN
    const State s = readState();
    if (!qmp(s.qmpPort, nullptr, 1000)) return 0;
    HANDLE mutex = CreateMutexW(nullptr, TRUE, watchMutexName(s.qmpPort).c_str());
    if (!mutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }
    HANDLE qemu = OpenProcess(SYNCHRONIZE, FALSE, DWORD(s.pid));
    if (!qemu) {
        say(log, QStringLiteral("guest watch: cannot open the guest's QEMU (pid %1)").arg(s.pid));
        return 1;
    }
    // Windows ends processes from the highest level down, and QEMU has the default 0x280: this
    // one is asked first, while the guest still runs, and QEMU is not ended until it answers.
    SetProcessShutdownParameters(0x3FF, 0);
    WNDCLASSW wc{};
    wc.lpfnWndProc = watchProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RemoraGuestWatch";
    RegisterClassW(&wc);
    // Hidden but top-level: a message-only window is never told the session is ending.
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Remora guest", WS_OVERLAPPEDWINDOW, 0, 0,
                                0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    // Registered up front: Windows ends a process with no visible window five seconds into a
    // shutdown unless it has said why it needs longer, and then shows this until it is done.
    // Only for a shutdown begun in this session: one begun from another (`shutdown /r` over
    // ssh) ended this process after five seconds all the same (seen).
    ShutdownBlockReasonCreate(hwnd, L"Stopping Android, so that nothing it is saving is lost");
    Watch w{this, &log};
    g_watch = &w;
    for (bool quit = false; !quit;) {
        const DWORD r = MsgWaitForMultipleObjects(1, &qemu, FALSE, INFINITE, QS_ALLINPUT);
        if (r != WAIT_OBJECT_0 + 1) break;  // QEMU is gone (or the wait failed)
        MSG m;
        while (!quit && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            quit = m.message == WM_QUIT;
            DispatchMessageW(&m);
        }
    }
    g_watch = nullptr;
    ShutdownBlockReasonDestroy(hwnd);
    DestroyWindow(hwnd);
    CloseHandle(qemu);
    // The mutex is left to this process's exit, which is what a stop waiting on it waits for.
    return 0;
#else
    Q_UNUSED(log);
    return 0;
#endif
}

StepResult GuestVm::resetSystem(const LineSink &log) {
    const auto notReset = [](const QString &why) {
        return StepResult::fail(QStringLiteral("guest system not reset: %1").arg(why));
    };
    const bool nothingYet = !QFileInfo::exists(stateDir());
    if (!QDir().mkpath(stateDir()))
        return notReset(QStringLiteral("cannot create %1").arg(stateDir()));
    // Held to the end, so no start makes or launches anything between the stop and the new
    // state.json. stop() takes no lock: a start calls it with this one held.
    QLockFile startLock(path(QStringLiteral("start.lock")));
    startLock.setStaleLockTime(0);  // as in ensureRunning
    const int lockLimitMs = startLockMs_ > 0 ? startLockMs_ : kGuestStartLockTimeoutMs;
    if (const QString why = takeStartLock(startLock, lockLimitMs, sp_, log); !why.isEmpty())
        return notReset(why);

    const QString overlay = path(QStringLiteral("system-overlay.qcow2"));
    State s = readState();
    bool running = qmp(s.qmpPort, nullptr, 1000);
    // stop() would take a QEMU whose monitor is not open yet for a stopped guest. Without an overlay
    // no start has launched one, whatever pid the last reset left in a state.json it just wrote.
    if (!running && QFileInfo::exists(overlay) && stillOpening(sp_, s)) {
        // Only the process is asked about from here: state.json can grow too old during the wait.
        bool alive = true;
        for (int waited = 0; !running && alive && waited < 10000; waited += 500) {
            sp_.waitMs(500);
            running = qmp(s.qmpPort, nullptr, 1000);
            alive = running || sp_.detachedAlive({s.pid, s.qemuLog});
        }
        if (!running && alive)
            return notReset(QStringLiteral("the guest's QEMU (pid %1) is running but does not "
                                           "answer, so it cannot be stopped")
                                .arg(s.pid));
    }
    if (const StepResult st = stop(log); !st.ok) return st;
    // Windows keeps a file that QEMU still has open, and QEMU closes its monitor before its disks.
    for (int waited = 0; !QFile::remove(overlay) && QFileInfo::exists(overlay); waited += 500) {
        if (waited >= 10000)
            return notReset(QStringLiteral("cannot remove %1").arg(QDir::toNativeSeparators(overlay)));
        sp_.waitMs(500);
    }
    s.imageSha.clear();
    s.qemuIrqchipFor.clear();
    // Where there was nothing, no state.json is made: it would pass for a provisioned guest's.
    const bool haveState = !nothingYet || QFileInfo::exists(path(QStringLiteral("state.json")));
    if (haveState && !writeState(s))
        return StepResult::fail(QStringLiteral("the guest's system disk was removed, but its state "
                                               "could not be saved in %1")
                                    .arg(QDir::toNativeSeparators(stateDir())));
    return StepResult::good(QStringLiteral("guest system reset; the next start boots the shipped "
                                           "image, and the data disk is kept"));
}

StepResult GuestVm::writeDiagnostics() {
    const auto native = [](const QString &p) { return QDir::toNativeSeparators(p); };
    const QString img = imageDir();
    const State s = readState();
    const Status st = status();
    // The start the report is about is the last one that failed, if that is on record: it may have
    // stopped before its accelerator reached state.json, which then has the start before it.
    const StartFailure failure = readStartFailure();
    const QString lastAccel = failure.accel.isEmpty() ? s.accel : failure.accel;
    QStringList t;
    const QString version = QCoreApplication::applicationVersion();
    t << QStringLiteral("Remora guest diagnostics")
      << QStringLiteral("Remora: %1").arg(version.isEmpty() ? QStringLiteral("unknown") : version)
      << QStringLiteral("System: %1, kernel %2, %3")
             .arg(QSysInfo::prettyProductName(), QSysInfo::kernelVersion(),
                  QSysInfo::currentCpuArchitecture())
      << QStringLiteral("Guest image directory: %1").arg(native(img))
      << QStringLiteral("Guest state directory: %1").arg(native(stateDir()))
      << QString()
      << QStringLiteral("Checks a guest start makes, asked without starting or stopping it:");
    const auto check = [&t](const QString &step, const QString &result) {
        t << QStringLiteral("%1: %2").arg(step, result);
    };

    if (sp_.localOs() == LocalOs::Windows) {
        const QString ssh = sp_.findExecutable(QStringLiteral("ssh"));
        check(kStepOpenSsh, ssh.isEmpty() ? QStringLiteral("FAILED: no ssh on PATH")
                                          : QStringLiteral("ok (%1)").arg(native(ssh)));
        // A start that stopped at one of these two checks needed them, whatever state.json says: an
        // earlier version's record has no accelerator to tell.
        const bool notNeeded = lastAccel == QLatin1String("tcg") && failure.step != kStepPlatform &&
                               failure.step != kStepCpuVirt;
        const QString offSays =
            notNeeded ? QStringLiteral("off, but the last start used guest_accel=tcg, which does "
                                       "not need it. ")
                      : QStringLiteral("FAILED: ");
        const auto asked = [&offSays](HostFact fact, const QString &off) {
            return fact == HostFact::On    ? QStringLiteral("ok")
                   : fact == HostFact::Off ? offSays + off
                                           : QStringLiteral("could not be checked");
        };
        const VirtualizationState v = sp_.virtualization();
        check(kStepPlatform, asked(v.platform, whpxMissing(v.cpu)));
        check(kStepCpuVirt, asked(v.cpu, kCpuVirtOff));
    } else {
        for (const QString &step : {kStepOpenSsh, kStepPlatform, kStepCpuVirt})
            check(step, QStringLiteral("not checked (only Windows needs it)"));
    }
    const QString missing = missingGuestFile(img);
    check(kStepFiles, missing.isEmpty()
                          ? QStringLiteral("ok (%1)").arg(native(img))
                          : QStringLiteral("FAILED: %1 has no %2").arg(native(img), missing));
    const QString qemu = qemuProgram();
    const QString qemuFound = QFileInfo(qemu).isAbsolute()
                                  ? (QFileInfo(qemu).isFile() ? qemu : QString())
                                  : sp_.findExecutable(qemu);
    check(QStringLiteral("QEMU program present"),
          qemuFound.isEmpty() ? QStringLiteral("FAILED: %1 not found").arg(native(qemu))
                              : QStringLiteral("ok (%1)").arg(native(qemuFound)));
    check(kStepProvision, st.provisioned ? QStringLiteral("yes")
                                         : QStringLiteral("no (nothing provisioned yet)"));
    check(QStringLiteral("guest running"),
          st.running ? QStringLiteral("yes (QEMU pid %1)").arg(st.pid)
                     : QStringLiteral("no (QEMU's control port 127.0.0.1:%1 does not answer)")
                           .arg(s.qmpPort));
    if (st.running) {
        registerEndpoint(s);
        const ProcResult p = probeGuestDocker(sp_, kGuestProbeTimeoutMs);
        const QString why = p.stderrTail.trimmed().isEmpty()
                                ? QStringLiteral("exit code %1").arg(p.rc)
                                : p.stderrTail.trimmed();
        check(kStepSsh, sshAnswered(p) ? QStringLiteral("ok") : QStringLiteral("FAILED: ") + why);
        check(kStepDocker, p.rc == 0 ? QStringLiteral("ok")
                           : sshAnswered(p) ? QStringLiteral("FAILED: ") + why
                                            : QStringLiteral("not checked (no SSH)"));
    } else {
        check(kStepSsh, QStringLiteral("not checked (guest not running)"));
        check(kStepDocker, QStringLiteral("not checked (guest not running)"));
    }
    const bool haveQemuLog = !s.qemuLog.isEmpty() && QFileInfo(s.qemuLog).isFile();
    const QString qemuTail = haveQemuLog ? sp_.readTail(s.qemuLog, 40) : QString();
    QString accel = lastAccel.isEmpty() ? QStringLiteral("none recorded (never started)")
                                        : QStringLiteral("%1 (last start)").arg(lastAccel);
    // QEMU's output is from the start in state.json, and says nothing of another accelerator.
    if (lastAccel == s.accel &&
        (whpxUnavailable(qemuTail) || qemuTail.contains(QLatin1String("failed to initialize kvm"))))
        accel += QStringLiteral("; QEMU's output says it could not use the accelerator");
    check(QStringLiteral("accelerator"), accel);
    check(QStringLiteral("image"), st.shipped ? st.image : QStringLiteral("not installed"));
    check(QStringLiteral("image provisioned from"),
          s.imageSha.isEmpty() ? QStringLiteral("none")
                               : QStringLiteral("%1 (shipped now: %2)")
                                     .arg(s.imageSha, manifestLine(img, QStringLiteral("system.qcow2"))));
    check(QStringLiteral("ports"),
          QStringLiteral("QMP 127.0.0.1:%1, SSH 127.0.0.1:%2, adb 127.0.0.1:%3-%4")
              .arg(s.qmpPort)
              .arg(s.sshPort)
              .arg(s.adbLocalFirst)
              .arg(s.adbLocalFirst + s.adbCount - 1));

    const auto section = [&t, &native](const QString &title, const QString &file, bool present,
                                       const QString &tail, int lines) {
        t << QString();
        if (!present) {
            t << QStringLiteral("%1: not present").arg(title);
            return;
        }
        t << QStringLiteral("%1 (%2, last %3 lines):").arg(title, native(file)).arg(lines);
        t << (tail.trimmed().isEmpty() ? QStringLiteral("(empty)") : tail.trimmed());
    };
    section(QStringLiteral("QEMU output"), s.qemuLog, haveQemuLog, qemuTail, 40);
    const QString console = path(QStringLiteral("console.log"));
    const bool haveConsole = QFileInfo(console).isFile();
    section(QStringLiteral("Linux console"), console, haveConsole,
            haveConsole ? sp_.readTail(console, 80) : QString(), 80);

    if (!QDir().mkpath(stateDir()))
        return StepResult::fail(QStringLiteral("cannot create %1").arg(native(stateDir())));
    const QString out = path(QStringLiteral("diagnose.txt"));
    // QSaveFile writes through a symlink to its target: a link here goes, and is never followed.
    if (QFileInfo(out).isSymLink() && !QFile::remove(out))
        return StepResult::fail(QStringLiteral("cannot replace the link %1").arg(native(out)));
    QSaveFile f(out);
    const QByteArray body = (t.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    if (!f.open(QIODevice::WriteOnly) || f.write(body) != body.size() || !f.commit())
        return StepResult::fail(
            QStringLiteral("cannot write %1: %2").arg(native(out), f.errorString()));
    return StepResult::good(native(out));
}

}  // namespace remora

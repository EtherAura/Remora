#pragma once
#include <QString>

#include "engine/Engine.h"

namespace remora {

// Remora's own Linux guest (bd remora-7oih.5). Windows has no Linux kernel, and Android needs one,
// so Remora for Windows runs a small Alpine guest (guest/build.sh) under QEMU on the Windows
// Hypervisor Platform, out of sight, and deploys into it exactly as it deploys to any docker host
// over ssh: the guest is registered as a ManagedHost under guestAlias(), and everything else
// reaches it through that. This is not the removed vm backend — there is no guest of the user's
// to manage, only Remora's own, and no deploy path knows it is a VM.
//
// Files: the shipped image (vmlinuz, system.qcow2, cmdline, manifest.txt) beside the
// executable in guest/, QEMU in qemu/; per-user state under the generic data dir in
// remora/guest: the two disks, the keys, known_hosts, the console log, state.json (ports, the
// running QEMU's pid, the image it was provisioned from) and, while a start prepares and launches
// the guest or a reset throws its system away, start.lock, which keeps every other start and reset
// out of all of them.
//
// REMORA_GUEST_IMAGE_DIR and REMORA_GUEST_QEMU point a development build elsewhere: the image
// guest/build.sh produced, and a qemu-system-x86_64 (or a wrapper around one).
class GuestVm {
public:
    // startBudgetMs bounds the wait for SSH and Docker after a start; 0 is the accelerator's own
    // (3 minutes on a hypervisor, 15 under TCG). Real time, not waitMs: a probe that hangs spends
    // it too. startLockMs bounds the wait for another start of the same guest, in real time as well;
    // 0 is what that start can honestly take (5 minutes).
    explicit GuestVm(Spawner &sp, int startBudgetMs = 0, int startLockMs = 0)
        : sp_(sp), startBudgetMs_(startBudgetMs), startLockMs_(startLockMs) {}

    static QString stateDir();
    static QString imageDir();
    static QString qemuProgram();

    // Register the guest's endpoint from state.json, or from the default ports when there is none
    // yet — at startup, before anything resolves a profile, so the guest's name already resolves
    // to its forwarded adb ports. Where this machine's docker is the guest it always registers;
    // elsewhere only once a guest has been provisioned.
    static void registerFromState();

    struct Status {
        bool shipped = false;      // an image is installed to start from
        bool provisioned = false;  // disks and keys exist
        bool running = false;      // QEMU answers on its control port
        qint64 pid = 0;
        int sshPort = 0;
        QString accel;
        QString image;             // "Alpine …, kernel …" from the manifest
        // The last start's failure, as ensureRunning recorded it (last-start-failure.json in
        // stateDir()): the step's name and its one-line reason. Empty when the last start
        // succeeded or none has failed.
        QString failedStep;
        QString failureReason;
    };
    Status status() const;

    // Quick check for a guest that already answers both QMP and Docker, without starting it.
    bool isReady();

    // Provision if needed, start if stopped, and wait until ssh and docker answer. Idempotent:
    // a running guest costs one control-port probe and one ssh round trip. Of two starts at once,
    // in one process or two, the second waits for the first and joins the guest it brought up.
    StepResult ensureRunning(const ResolvedConfig &rc, const LineSink &log);
    // Graceful power-down over QMP (the guest's acpid shuts down docker and its disks), QEMU's
    // own quit after graceMs, and nothing worse.
    StepResult stop(const LineSink &log, int graceMs = 60000);
    // `remora guest watch`, Windows only: stay beside the running guest until its QEMU exits, and
    // power the guest down when Windows ends the session. ensureRunning starts it; a second one
    // for the same guest leaves at once.
    int watchSessionEnd(const LineSink &log);
    // Throw away the system overlay so the next start boots the shipped image fresh. The data
    // disk — every image, container and Android /data — is untouched. It waits for a start under way,
    // as a second start does, and stops the guest first; when either fails, nothing is changed.
    StepResult resetSystem(const LineSink &log);
    // `remora guest diagnose`: one plain-text file, diagnose.txt in stateDir(), with what a bug
    // report about a failed start needs — Remora's version, the OS and its build, each check a
    // start makes that can be asked without starting the guest, and the tails of QEMU's output and
    // the Linux console. Never starts or stops the guest, and never reads a key. On success the
    // detail is the file's path; it is rewritten whole on each run.
    StepResult writeDiagnostics();

private:
    // What an earlier attempt of the same start found it has to give up.
    struct Retry {
        bool disableXsave = false;  // the kernel panicked in XSAVE setup
        bool qemuIrqchip = false;   // WHPX's own interrupt controller did not boot the guest
        qint64 endedPid = 0;        // that attempt's QEMU, known to be gone
    };
    StepResult ensureRunning(const ResolvedConfig &rc, const LineSink &log, Retry retry);
    Spawner &sp_;
    int startBudgetMs_;
    int startLockMs_;
};

// What a guest row's chip on the Runners tab says, from the guest's state alone. Pure: no probe,
// no file read. `running` is Status::running, `failedStep`/`failureReason` its last failure,
// `dockerError` the first line of a Docker that did not answer in a running guest, and
// `stateDir` where the logs are (GuestVm::stateDir()). An empty text means the guest runs and
// its Docker answered, so the container's own state is the row's.
struct GuestChip {
    QString text;
    QString state;  // the pill's style: "down" or "unknown"
    QString tooltip;
};
GuestChip guestRunnerChip(bool running, const QString &failedStep, const QString &failureReason,
                          const QString &dockerError, const QString &stateDir);

// What `remora guest status` prints, from the guest's state alone: the guest, image and state
// lines, newline-terminated, and for a stopped guest whose last start failed, that step, its reason
// and where the logs are. Pure, as guestRunnerChip. `imageDir`/`stateDir` are GuestVm's.
QString guestStatusText(const GuestVm::Status &st, const QString &imageDir, const QString &stateDir);

}  // namespace remora

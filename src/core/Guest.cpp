#include "core/Guest.h"

#include <QStringView>

#include "core/ManagedHost.h"

namespace remora {

// QEMU splits option values on ',' and reads ",," as a literal comma, so a path containing one
// would otherwise end the option early.
static QString qemuPath(const QString &p) {
    QString s = p;
    s.replace(QLatin1Char(','), QLatin1String(",,"));
    return s;
}

QStringList buildGuestQemuArgv(const GuestLaunch &g) {
    const bool video = !g.videoDisplay.isEmpty();
    const bool winqWhpx = video && g.accel == QLatin1String("whpx");
    QStringList a{g.qemu, QStringLiteral("-name"),
                  video ? QStringLiteral("remora-guest-video") : QStringLiteral("remora-guest")};
    // WHPX's own interrupt controller keeps timers and wakes between CPUs inside the hypervisor.
    // QEMU's takes each one out to QEMU: on the WHPX test fixture a wake on another CPU cost
    // 400 us, timers ran 1-2 ms late, and a phone session at its native size held 35 frames a
    // second where this one holds 60. QEMU's remains for a guest the hypervisor's does not boot.
    // TCG uses one thread per vCPU.
    const bool qemuIrqchip = g.accel == QLatin1String("whpx") && !winqWhpx && g.qemuIrqchip;
    if (qemuIrqchip)
        a << QStringLiteral("-accel") << QStringLiteral("whpx,kernel-irqchip=off");
    else if (g.accel == QLatin1String("tcg"))
        a << QStringLiteral("-accel") << QStringLiteral("tcg,thread=multi");
    else
        a << QStringLiteral("-accel") << g.accel;
    // KVM and WINQ provide CPU passthrough. Android needs at least x86-64-v2 (SSE4.2, POPCNT).
    // With its own interrupt controller WHPX offers the guest nested virtualization too, and
    // SeaBIOS then writes the VMX control register that Hyper-V has already locked: the guest
    // resets before Linux starts. The guest runs containers, so it is given neither VMX nor SVM.
    const QString cpu = winqWhpx || g.accel == QLatin1String("kvm") ? QStringLiteral("host")
                        : g.accel == QLatin1String("whpx") && !qemuIrqchip
                              ? QStringLiteral("max,vmx=off,svm=off")
                              : QStringLiteral("max");
    a << QStringLiteral("-machine") << QStringLiteral("q35")
      << QStringLiteral("-cpu") << cpu
      << QStringLiteral("-smp") << QString::number(g.cpus)
      << QStringLiteral("-m") << QString::number(g.memoryMb)
      // Nothing QEMU would add on its own: no VGA (its BIOS is not shipped), no default serial
      // or monitor, no floppy. Everything the guest has is listed below.
      << QStringLiteral("-nodefaults") << QStringLiteral("-no-user-config")
      << QStringLiteral("-display") << (video ? g.videoDisplay : QStringLiteral("none"));
    if (video) {
        a << QStringLiteral("-device")
          << QStringLiteral("virtio-gpu-gl-pci,blob=on,hostmem=4G,venus=on,romfile=");
    }
    if (!g.firmwareDir.isEmpty()) a << QStringLiteral("-L") << g.firmwareDir;
    a << QStringLiteral("-kernel") << g.kernel;
    // Remora's guest kernel boots without one; an image that ships an initramfs gets it passed.
    if (!g.initrd.isEmpty()) a << QStringLiteral("-initrd") << g.initrd;
    QString cmdline = g.cmdline;
    // Under nested WHPX on AMD, WINQ advertises XSAVEC with a zero-sized compacted state area.
    // Mask XSAVEC in Linux; WINQ's WHPX CPUID passthrough leaves -cpu feature masks ineffective.
    if (g.accel == QLatin1String("whpx") && g.disableXsave)
        cmdline += QStringLiteral(" clearcpuid=xsave");
    else if (winqWhpx)
        cmdline += QStringLiteral(" clearcpuid=xsavec");
    a << QStringLiteral("-append") << cmdline;
    a << QStringLiteral("-drive")
      << QStringLiteral("file=%1,if=virtio,format=qcow2").arg(qemuPath(g.systemDisk))
      << QStringLiteral("-drive")
      << QStringLiteral("file=%1,if=virtio,format=qcow2,discard=unmap,detect-zeroes=unmap")
             .arg(qemuPath(g.dataDisk));
    // Loopback only: these ports are a root-equivalent door into the guest (docker) and into
    // every Android in it (adb), and nothing beyond this machine has any business there.
    QString net = QStringLiteral("user,id=n0,hostfwd=tcp:127.0.0.1:%1-:22").arg(g.sshPort);
    for (int i = 0; i < g.adbCount; ++i)
        net += QStringLiteral(",hostfwd=tcp:127.0.0.1:%1-:%2")
                   .arg(g.adbLocalFirst + i)
                   .arg(kManagedAdbFirst + i);
    a << QStringLiteral("-netdev") << net
      // romfile=: no iPXE option ROM to load (or ship) for a guest that never netboots.
      << QStringLiteral("-device") << QStringLiteral("virtio-net-pci,netdev=n0,romfile=")
      << QStringLiteral("-device") << QStringLiteral("virtio-rng-pci")
      << QStringLiteral("-fw_cfg")
      << QStringLiteral("name=opt/remora/authorized_key,file=%1").arg(qemuPath(g.authorizedKey))
      << QStringLiteral("-fw_cfg")
      << QStringLiteral("name=opt/remora/host_key,file=%1").arg(qemuPath(g.hostKey))
      << QStringLiteral("-serial") << QStringLiteral("file:") + g.consoleLog
      << QStringLiteral("-monitor") << QStringLiteral("none")
      << QStringLiteral("-qmp")
      << QStringLiteral("tcp:127.0.0.1:%1,server=on,wait=off").arg(g.qmpPort);
    return a;
}

bool guestXsaveInitPanicked(const QString &console) {
    const QLatin1String marker("Kernel panic - not syncing:");
    const qsizetype panic = console.lastIndexOf(marker);
    if (panic < 0) return false;
    const QStringView beforePanic = QStringView(console).left(panic);
    const QStringView trace = beforePanic.sliced(beforePanic.lastIndexOf(marker) + 1);
    return trace.contains(QLatin1String("fpstate_reset+")) &&
           trace.contains(QLatin1String("fpu__init_system_xstate+"));
}

}  // namespace remora

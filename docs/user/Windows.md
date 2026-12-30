# Windows

This page explains how Remora runs on Windows: where Android actually runs, what the PC needs,
the guest Remora manages for you, and what differs from Linux.

> **Status: preview.** Every release carries a Windows installer. It has been tested in virtual
> machines, not yet on a range of PCs, so expect rough edges, and please
> [report](https://github.com/EtherAura/Remora/issues/new/choose) what you find. The published
> installer was run on a clean Windows 10 virtual machine and a clean Windows 11 one, both without a
> GPU and on one host; in each, Remora started its Linux guest, downloaded the ready-made Android 17
> image, booted it, opened Android's Settings and connected the mirror window.

## Where Android runs

Android needs a Linux kernel (binder, memfd, cgroups), and Windows does not have one. So Remora
for Windows runs its own small Linux system, the **guest**, and puts Android in it. You never set
it up or log in to it: Remora starts it the first time a profile needs it, deploys into it, and
leaves it running for the next connect, the way docker keeps running on Linux.

No Linux machine, WSL or virtual machine software of your own is needed. The guest is an Alpine
Linux system with a kernel built by Remora, run by the copy of QEMU that ships with Remora, on the
Windows Hypervisor Platform.

To the rest of Remora the guest is just a docker host: a profile whose target is **this PC** (an
empty `ssh_host`) deploys into the guest exactly as a [remote](Deploy-Targets.md) profile deploys
to any docker host over ssh. A profile with `ssh_host=user@host` still deploys to that host.

## What the PC needs

| | |
|---|---|
| Windows | 64-bit Windows 10 or 11 |
| Windows Hypervisor Platform | turned on (below) |
| CPU virtualization | Intel VT-x or AMD-V, enabled in the PC's firmware settings |
| OpenSSH Client | installed from Windows **Optional features** so Remora can reach its guest |
| Memory | the guest takes 6 GB while it runs (`guest_memory_mb`) |
| Disk | the guest's data disk grows with what you store, up to 256 GB |

To turn on the Windows Hypervisor Platform: **Settings → System → Optional features → More Windows
features → Windows Hypervisor Platform**, then restart Windows. As an administrator you can
instead run:

```bat
dism /online /enable-feature /featurename:HypervisorPlatform /all
```

If it is missing, the first connect stops with a message saying so, before anything else happens.

## Installing

Download `Remora-<version>-windows-x64-setup.exe` from the
[latest release](https://github.com/EtherAura/Remora/releases/latest) and run it. The installer is
not code-signed, so Windows SmartScreen stops it the first time with "Windows protected your PC":
choose **More info**, then **Run anyway**. To check the download first, compare its SHA-256 with
the `.sha256` file beside it in the release (`certutil -hashfile <file> SHA256`), or verify where
it was built with `gh attestation verify <file> --repo EtherAura/Remora`.

The installer puts Remora under Program Files, adds **Remora** to the Start menu,
and turns on the Windows Hypervisor Platform if it is off, in which case it asks you to restart
Windows. Uninstalling, from **Settings → Apps**, stops the guest, removes the program and the
profiles' Start-menu folders, and keeps `%LOCALAPPDATA%\remora`: the guest's data disk there holds
your Android images and data, and is yours to delete.

## The two programs

`remora-gui.exe` opens the workspace; it is what a shortcut should start, and it never shows a
console window. `remora.exe` is the same program for a terminal: every command on
[CLI Reference](CLI-Reference.md) works there.

## The guest

Leave the runner's **Host** field blank to use this PC. In **Runners**, click **Connect** (▶) to
start the guest and launch Android once the profile's image is available. If Connect fails, the
error dialog and the **Log** pane show where it stopped.

On the Runners tab, a row that uses this PC shows the guest's state while Android is not up:

- **guest unavailable**: the guest is running, but Docker in it did not answer over SSH. The
  tooltip holds Docker's error.
- **guest start failed: *step***: the guest is stopped and its last start failed at that step.
  The tooltip holds the reason and where the Linux console log is. **Connect** tries again.
- **guest stopped**: the guest is stopped and its last start did not fail.

`remora.exe guest start` prints a line for each step of the start as it passes it, in this order,
with other messages between them:

```text
guest start: OpenSSH Client present: ok
guest start: Hypervisor Platform on: ok
guest start: CPU virtualization on: ok
guest start: guest files present: ok (...)
guest start: guest disks and keys ready: ok
guest start: QEMU started: ok (pid ...)
guest start: SSH reachable: ok (127.0.0.1:...)
guest start: Docker reachable: ok
guest running (whpx)
```

With `guest_accel=tcg` the Hypervisor Platform and CPU virtualization steps are skipped. If the
guest is already running, those two and the files and disks steps are skipped, and the QEMU line
says `already running`. A start that fails stops at the failed step and exits with a non-zero
code. Its last message names the step and the reason, for example:

```text
guest start failed at step "SSH reachable": SSH and Docker did not become ready in the Linux guest within 180 s
```

When SSH or Docker did not answer, the latest SSH or Docker error follows, then the end of QEMU's
output and of the Linux console.

A start does not wait forever. Remora gives SSH and Docker 180 seconds to answer after the guest
starts, or 15 minutes with `guest_accel=tcg`. Each command that makes the guest's keys and disks
gets 60 seconds. When a limit passes, the start fails at the step it was on: **SSH reachable** or
**Docker reachable** for the first, **guest disks and keys ready** for the second.

A second start waits for one that is under way, and gives up after five minutes with the reason
"another start of Remora's Linux guest is still running". `remora.exe guest reset-system` waits in
the same way, and changes nothing if it gives up.

When a start fails and you report it, run `remora.exe guest diagnose` and attach the file it
writes. It writes `diagnose.txt` in `%LOCALAPPDATA%\remora\guest` and prints its path. The file
lists the Remora version, the Windows version and build, and each check a guest start makes. It
also holds the end of QEMU's output and of the Linux console. The command never starts or stops
the guest, and the file holds no keys. The file can contain folder paths with your Windows account
name, so look through it and replace what should not be public before you attach it.
If Linux panics during early XSAVE initialization, Remora retries WHPX once with XSAVE disabled.
AVX is unavailable in that guest boot.

Remora starts the guest on the Windows hypervisor's own interrupt controller, which keeps timers
and wake-ups between CPUs fast enough for a 60 Hz phone session. If the guest does not answer SSH
on it within 90 seconds, or QEMU cannot set it up, Remora says so, starts the guest once more on
QEMU's interrupt controller, and uses that one for later starts of the same guest system. Android
runs on it, but phone sessions are slower. `remora.exe guest reset-system` makes the next start
try the hypervisor's controller again, and so does a Remora update that brings a new guest system.

On a fresh install, open **Runners** and click **Connect** for the default profile. Remora starts
the guest, downloads and verifies the official Android 17 image, and launches Android. The first
connection can take several minutes. Later connections reuse the guest's installed image.

If you prefer to download the image in advance, run these from the Remora install directory in
PowerShell:

```powershell
.\remora.exe guest start
.\remora.exe images fetch --tag remora24:x86_64-public
```

New Windows profiles default to Android 17 and `remora24:x86_64-public`. Saved profiles keep their
Android version and image choice. For Android 16 or another image, load the image that profile
needs into the guest before connecting.

```sh
remora guest status           # running or stopped, its image, where its files are
remora guest start            # start it now (connect and up do this themselves)
remora guest stop             # power it down; Android inside stops with it
remora guest reset-system     # boot a fresh system disk next time; your data is kept
remora guest diagnose         # write diagnose.txt for a bug report and print its path
```

The guest keeps two disks in `%LOCALAPPDATA%\remora\guest`. The **system disk** is a thin layer
over the image that ships with Remora; an update replaces it. The **data disk** holds everything
that is yours: Android images, containers and each profile's `/data`. An update never touches it.

The guest keeps running when Remora exits, as docker does. When Windows shuts down, restarts or
signs you out, a small hidden helper Remora leaves beside the guest powers it down first, Android
included. If that takes more than a few seconds, Windows shows "Stopping Android, so that nothing
it is saving is lost" while it waits. Choosing to restart anyway cuts the guest off as a power cut
would: Android loses whatever it had not yet saved. So does a shutdown started from outside your
session, such as `shutdown /r` over ssh, which Windows does not hold for anyone; run
`remora guest stop` first.

It is reachable only from this PC. Its ssh and adb ports are forwarded on `127.0.0.1` alone, with
a key Remora generated and a host key Remora pinned before the first connection.

### Docker unreachable

Runners shows **docker unreachable** for a row on another host. For a row that uses this PC, it
shows **guest unavailable** or **guest start failed: *step*** instead, by whether the guest runs.

- **guest unavailable** means the guest is running but Docker in it did not answer over SSH.
- **guest start failed: *step*** means the guest is not running: its last start stopped at
  that step.

To find out more, run these in PowerShell from the Remora install directory:

```powershell
.\remora.exe guest status
.\remora.exe guest start
```

`guest status` says whether the guest is running and, when it is stopped after a failed start,
which step failed, with its reason and where the logs are. `guest start` starts it if needed and names the
step that fails, with its reason. If it still fails, run `.\remora.exe guest diagnose` and attach
the `diagnose.txt` it writes to your bug report, after looking through it as described under
[The guest](#the-guest).

### Settings

Set these in `[Defaults]`: there is one guest, shared by every profile.

| key | default | |
|---|---|---|
| `guest_memory_mb` | `6144` | memory the guest holds while it runs |
| `guest_cpus` | half this PC's threads, 2 to 8 | |
| `guest_accel` | `auto` (the Windows Hypervisor Platform) | `tcg` runs without it, for testing only: Android boots and the Start-menu folder is written, but the mirror cannot show the screen |

### Cold boot in a nested Windows VM

On WHPX, Remora gives Android up to 20 minutes to report boot completion after container
startup. The wait ends as soon as Android is ready or the container exits.

For the Amd-host-a WINQ smoke test, expose nested AMD-V to Windows and enable WHPX. Give the
Windows VM eight vCPUs and 12 GiB of RAM. Set `guest_cpus=4` in Remora's `[Defaults]` and use its
6 GiB guest memory setting. The disposable Docker runner allows up to 10 CPUs for the VM and
QEMU's other threads, with a 28 GiB memory limit for the VM, RAM-backed disk and image staging.

Launch the smoke test from the Windows desktop session. For a scheduled test, use
`New-ScheduledTaskSettingsSet -Priority 4 -ExecutionTimeLimit (New-TimeSpan -Minutes 28)`.
Priority 4 starts Remora and QEMU at Normal priority. The time limit covers guest startup,
Android's first boot, mirror setup, verification and shutdown.
[Windows Task Scheduler priority settings](https://learn.microsoft.com/en-us/windows/win32/taskschd/tasksettings-priority)

Time image transfer and import separately from Android startup. With fresh Android data, ART
does first-boot verification and compilation before Android becomes ready. Confirm boot with
two `getprop sys.boot_completed` reads through the packaged ADB endpoint, 15 seconds apart.
[Android ART Service configuration](https://source.android.com/docs/core/runtime/configure/art-service)

### Warm restart with RX 580 passthrough on Amd-host-a

The host's generic PCI bus reset let Windows restart, but the Radeon driver reported
Code 43 on the new desktop. Amd-host-a's passthrough profile loads a signed `vendor-reset`
module and selects `device_specific` for the RX 580 before VFIO opens it. The host journal
records the Polaris 10 reset at the Windows guest's reset event. [Upstream supported devices](https://github.com/gnif/vendor-reset/tree/cbb4dd50926337e0f9fe1dd1e8a74aa5cb3448a7#supported-devices)

The nested Windows profile uses `HV=N` with `+svm` to keep WHPX available. The November 20
smoke test used the published Remora 2026.11.6 preview. Windows kept a healthy RX 580
through an in-session restart, and Android 17 booted again under WHPX and read back
data written before the restart. After Windows shut down, both devices reattached to their
Linux drivers. The kernel rejected the old `bus` setting, so recovery restarted the login
screen and refreshed the kernel's available reset methods after unloading the module.
The installed profile uses that same reset-method cleanup. [Linux PCI reset-method documentation](https://www.kernel.org/doc/html/latest/admin-guide/abi-testing.html)

A repeat using the installed launchers kept the RX 580 and HDMI audio healthy across
the Windows restart. After shutdown, the profile returned both devices to Linux and
unloaded the module automatically. The test started the packaged shutdown watcher in
the Windows session. After restart, Remora reported `the guest stopped while booting`
and the test ended before checking Android data recovery.

A diagnostic repeat with the same 10 GiB Windows configuration completed Android boot
and recovered the data marker after restart. The earlier error only showed that the
QEMU monitor missed a startup probe, which could also happen with QEMU still running.

Amd-host-a's reset module is installed under `/usr/local/lib/remora/rx580-reset/`, keyed by
kernel release. When changing the kernel, build and sign a matching module before using
the RX 580 passthrough profile.

During guest startup, Remora waits for SSH and Docker while the QEMU process is alive,
even if its monitor is temporarily unavailable, up to the time limit described under
[The guest](#the-guest). If startup fails, the error names the failed step and includes
the available QEMU output and Linux console log.

A WINQ preview installer rebuilt from the published preview source with this startup
fix completed the Amd-host-a warm-restart smoke test. The installed launcher used the
host CPU with XSAVEC masked before and after the restart. Android 17 booted under WHPX
and read back the marker saved before Windows restarted.

### Installer smoke test on Amd-host-b

The same WINQ preview installer completed a fresh installation in a disposable
12 GiB Windows VM on Amd-host-b. The installed shutdown watcher started automatically
and shut down the Linux guest during a normal Windows restart. Android 17 booted
under WHPX before and after the restart and read back its saved data marker.

This test ran without PCI passthrough. The RX 550 and HDMI audio stayed attached
to Linux throughout the run. An earlier attempt lost host connectivity during GPU
handoff, before the installer ran. That handoff is tracked in `remora-1978.6.1`.

### Reserving Amd-host-b's RX 550 for passthrough at boot

The November 20 outage began during the second native-to-VFIO transition, eight
seconds after the prior VM's handback. The last kernel message was the entry to
amdgpu hardware teardown. VFIO had yet to finish binding the GPU and no new VM
was running. The logs establish the trigger and leave the subsequent host or
network lockup unresolved.

The handoff supervisor now holds its shared lock through seven minutes of
healthy peer observations after returning the RX 550 to Linux. If the health
check fails or the supervisor is interrupted, the next requested handoff is
inhibited pending investigation.

`tools/amd-host-b-vfio/build-reserved-boot.sh` builds a separate, Secure
Boot-signed systemd-boot entry for this host. The installed entry,
**Gentoo Linux (Amd-host-b RX 550 reserved for VFIO)**, reserves `1002:699f` and
`1002:aae0` in the initramfs and loads `radeon` early for the HD 8490.
Connect the host monitor to the HD 8490's DisplayPort or DVI before selecting
it. Its early driver must bring up the encrypted disk unlock screen.
The regular Gentoo entry remains the default and also provides the rollback
path. The alternate entry must be rebuilt against the current kernel when
updating it.

Use the reserved profile for the physical test so Windows can start and stop
while both RX 550 functions stay with `vfio-pci`. Before opening the VFIO group,
run `tools/amd-host-b-vfio/check-reserved-boot.sh` and configure the RX 550's signed
`vendor-reset` module for `device_specific` reset. A successful alternate boot tests
early binding. A Windows restart and shutdown still need a physical check.

For a test with the monitor still on the RX 550's HDMI, use the separate
**Amd-host-b RX 550 test after disk unlock** entry. It was built with
`--after-unlock` and installed as a non-default option.
It keeps the firmware framebuffer for the existing LUKS passphrase prompt
and starts Linux in `multi-user.target`. After SSH is available, run
`check-reserved-boot.sh --bind-after-unlock` as root. The command checks that
both RX 550 functions are unbound and then loads VFIO, which takes over the
card and clears the Linux console on HDMI. Linux can be managed over SSH
through the test. Select the regular Gentoo entry to return to the desktop.
The signed image displayed the prompt and unlocked a disposable LUKS disk in
an isolated UEFI VM. The physical test waits for host maintenance to finish.

## The phone app

A paired phone can open this PC's own apps, and the Android apps of every profile that is running
on it ([Installation](Installation.md#the-phone-app) has the app). In the workspace's **Phone** page:

1. **Start** lets phones in, until you sign out of Windows. The first time, Windows asks "Do you want
   to allow public and private networks to access this app?" for Remora. Choose **Allow**, or no
   phone on your network can connect. Windows asks again for `remora.exe` if you start the link from
   a terminal with `remora link serve` instead.
2. **New code** shows a QR code. Scan it with the phone app; it works once, for ten minutes.

### This PC's apps

The phone lists the apps the Start menu's **All apps** lists, desktop programs and Store apps
alike. An app you open from the phone gets a screen of the phone's shape: a monitor beside your
desktop, which Remora's installer adds as the **Virtual Display Driver** (open source, signed by
SignPath Foundation) and keeps detached while no phone uses it. The app's window moves onto it,
filling it, at a display scale close to the phone's, and its sound plays on the phone. When you
end the session the app's window is minimized on your desktop, and opening the app from the phone
again takes that window back rather than starting another.

- **The taskbar.** Windows' taskbar is hidden on the phone's screen. Turn on *Taskbar* in the
  phone's session panel to see it there, with the app above it.
- **One desk.** The phone shares your keyboard and focus: a key typed on the phone goes to the
  window that has focus, and the phone's pointer mode moves the PC's own pointer. A locked PC shows
  nothing until it is unlocked.
- **The sound stays on the PC too.** Windows has no way to move one app's sound off its speakers
  that is not the app's own volume. If Windows cannot capture the app's sound, the phone says so and
  the session goes on without it.
- **Shapes, not sizes.** The driver can only switch among the screen sizes it lists, so the phone
  gets the closest of 48 phone and tablet shapes. Windows also limits a small screen's scale (a
  1080-pixel-wide phone gets at most 175%), so a Windows app may look smaller than an Android one.
- **A driver already there.** If you installed the Virtual Display Driver yourself, Remora uses it
  as you set it up and leaves it installed when Remora is uninstalled.
- **The picture's encoder.** The GPU's own encoder (NVIDIA, Intel or AMD) where the PC has one,
  else Windows' own. A phone that asks for H.265 gets H.264 when no H.265 encoder here works, as
  in most virtual machines.
- **When a phone's app closes at once**, the reason is in `%LOCALAPPDATA%\remora\host-agent.log`,
  along with which encoders were tried.

The phone's Android apps are encoded in software, like the mirror's video, so they are slower than
on a Linux PC with a GPU.

## What differs from Linux

- **Rendering and video are software.** The guest has no GPU, so Android renders with
  SwiftShader and encodes the mirror's video on the CPU. Expect it to be slower than on a Linux
  PC with a GPU. [GPU Acceleration](GPU-Acceleration.md) does not apply.
- **The app-menu folder is in the Start menu.** Each profile gets a Start-menu folder of its
  apps, as it gets an application-menu folder on Linux
  ([Android Apps on the Desktop](Android-Apps-on-the-Desktop.md)).
- **Linux-desktop integration is not available**: `remora service`, auto-sleep and the KWin
  window placement.
- **Building images from source** needs a Linux build host (`source_host`). Fetching the
  ready-made image, `remora play-install` and add-on layers work, and run inside the guest.

#pragma once
#include <QString>
#include <optional>

namespace remora {

// Where the container runs: this machine's docker, or someone else's over ssh. That is the whole
// distinction — a KVM guest, a NAS or a rented box are all BARE-with-an-ssh-hop, which is what
// REMOTE is. A third "vm" backend used to drive libvirt as well (bd remora-d5v); Remora does not
// start VMs any more, because a guest is just another docker host once it is running.
enum class Backend { Bare, Remote };
enum class GpuMode { Host, Guest };

QString backendToString(Backend b);
// Exactly "remote" (after trimming) is Remote; anything else, blank or another capitalisation
// included, is the local backend, effectiveBackend(Bare), which is Remote when the local docker is
// Remora's own guest. An absent backend= key never reaches this (inferBackend reads ssh_host
// instead), so a present blank or unrecognised value is an explicit local that overrides ssh_host.
Backend backendFromString(const QString &s);

// True for the one retired spelling. A profile that still says backend=vm must not be reinterpreted
// as remote behind the user's back — vm resolved gpu_mode=host, no overlayfs, macvlan and container
// adb 5555, and remote defaults to the opposite of all four, so "close enough" would silently change
// the deployment. Preflight refuses and says what to edit (bd remora-d5v).
bool isRetiredVmBackend(const QString &s);
// The refusal itself — what to edit instead — worded once for preflight and the CLI's --backend.
QString retiredVmBackendMessage();
// backend=bare requires a Linux kernel on the client.
QString bareNeedsLinuxMessage();

// The OS Remora ITSELF runs on — the client, never the docker host, which is Linux everywhere. A
// Windows client has none of the local tools a Linux one shells out to (sh, coreutils, docker,
// systemd, an XDG desktop), so the code that forks on it asks Spawner::localOs() rather than
// testing Q_OS_WIN in place: a fake spawner can then say "Windows", and the Windows arm runs in
// the Linux test suite instead of only on a machine nobody tests on (bd remora-7oih.2).
enum class LocalOs { Unix, Windows, FreeBSD };
#ifdef Q_OS_WIN
inline constexpr LocalOs kLocalOs = LocalOs::Windows;
#elif defined(Q_OS_FREEBSD)
inline constexpr LocalOs kLocalOs = LocalOs::FreeBSD;
#else
inline constexpr LocalOs kLocalOs = LocalOs::Unix;
#endif
// A Linux-desktop feature (the XDG app menu, systemd --user units) asked for on Windows: one line
// naming what it is and that this client has no such thing, for the CLI and the GUI alike.
QString linuxDesktopOnlyMessage(const QString &feature);

QString gpuModeToString(GpuMode m);
// host | guest, and nothing else: an unrecognised spelling is nullopt, NOT a default. "auto" used
// to parse into a third mode that nothing handled, so gpu_mode=auto ran as guest (SwiftShader)
// without a word. The loader keeps the raw value so preflight can refuse it by name.
std::optional<GpuMode> gpuModeFromString(const QString &s);
// The refusal — the valid values and what each means — worded once for preflight.
QString unrecognisedGpuModeMessage(const QString &value);

// Why a proxy_type= cannot be deployed; empty when it can. Absent, "static" and "none" pass, matched
// exactly because the device matches them exactly: any other value, a blank one included, boots with
// no proxy and no word about it. "pac" is refused too: the config carries no PAC URL to go with it.
QString proxyTypeRefusal(const std::optional<QString> &value);

}  // namespace remora

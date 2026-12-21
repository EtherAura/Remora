#pragma once
#include <QString>
#include <QStringList>
#include <QVector>

#include "core/Backend.h"
#include "core/Caps.h"

namespace remora {

struct PrereqResult {
    QString key, label;
    bool ok = false;
    QString remedy;
    QString severity;  // required | gpu | optional | info
};

// Per-target prereqs evaluated against a capability probe. gpuHost adds the host-GPU rows;
// macvlan adds the host-LAN row the macvlan network is built from (bd remora-400); sharedInputs
// adds the python3 row remora-input-share.py runs on (bd remora-4ei.36) — each asked of the
// RESOLVED config rather than the backend, because the mode is a per-profile choice everywhere.
// needsAshmem adds the ashmem module row on bare — releaseNeedsAshmem() of the profile's release.
// bareOnlyRequested is the resolved profile's list of the same name: on remote each entry is a
// required failure, because preflight refuses it (bd remora-7oih.3). roOverrides is the resolved
// profile's ro_overrides: on every target a malformed entry adds one required, failing
// "ro_overrides" row whose remedy is roOverridesRefusal(), because preflight refuses it too.
QVector<PrereqResult> checkReadiness(Backend target, const HostCapabilities &caps,
                                     bool gpuHost = false, bool macvlan = false,
                                     bool sharedInputs = false, bool needsAshmem = true,
                                     const QStringList &bareOnlyRequested = {},
                                     const QStringList &roOverrides = {});

// Does an image of this Android release need the host's ashmem module (bd remora-oky7)? Android 17
// does not: with every /dev/ashmem* removed before init it boots, renders WebView, decodes AVC and
// HEVC in hardware and mirrors, on guest, Intel and NVIDIA/Venus alike — libcutils falls back to
// memfd. Android 16 does not survive it: system_server crash-loops on "Failed to create ashmem".
// Each result was measured against an identical control with the module loaded. Older releases
// are treated like 16, so a profile that never says which release it is still asks for the module.
bool releaseNeedsAshmem(int androidVersion);

// Read the image store out of a `docker info --format '{{json .}}'` reply. Driver must be a
// non-empty run of printable ASCII with no whitespace. A classic graph driver has DriverStatus
// absent, null, or an array of two-string pairs with no key exactly equal to "driver-type".
// This includes an empty array and keys such as "Pool driver-type". The containerd store has
// a well-formed array with exactly one "driver-type" pair whose value is exactly
// "io.containerd.snapshotter.v1". Anything else is Unknown, including a bad Driver, malformed
// status or entries, repeated or conflicting "driver-type" pairs, and any other "driver-type" value.
DockerImageStore parseDockerImageStore(const QString &dockerInfoJson);

// One report row as `remora check` and doctor's readiness section print it, without the newline:
// "[  ok   ] <label>", or "[MISSING] <label>  → <remedy>". A passing row never shows its remedy.
QString formatPrereqRow(const PrereqResult &r);

bool isReady(const QVector<PrereqResult> &results);   // every REQUIRED prereq satisfied
QVector<PrereqResult> blockers(const QVector<PrereqResult> &results);

// --- CPU arch-variant vs the host that has to execute it (bd remora-bm7.11) --------------------
//
// A TARGET_ARCH_VARIANT build emits instructions the baseline does not, and an image carrying them
// does not "run slower" on a CPU that lacks them — it SIGILLs, with no message naming why. That is
// a live hazard rather than a theoretical one: this project's two AMD hosts are Zen 1 (EPYC 7551P,
// Ryzen 7 2700X) and measurably lack every Alder Lake addition, while an image built here is
// tuned for one. Delivering an image between machines is a `docker save | ssh docker load`, which
// has no step where anything would notice.
//
// THE VARIANT MUST COME FROM THE BUILD, NOT FROM THE IMAGE TAG. The tag is not trustworthy for
// this: before the fix the arch-variant sed rewrote a BoardConfig the A17 product does
// not build, so every image tagged -alderlake in that window was compiled at BASELINE. A
// tag-derived check would refuse those on a Zen host and be WRONG — the "three false refusals,
// zero catches" outcome bd remora-4ei.19 already retired one preflight for.
//
// Returns the /proc/cpuinfo flag names a variant's codegen can actually emit. UNKNOWN VARIANTS
// RETURN EMPTY, deliberately: a name this table has not been taught is not a reason to refuse a
// deploy, exactly as an unmapped DRM driver emits no Vulkan ICD rather than a plausible wrong one.
QStringList archVariantRequiredFlags(const QString &variant);

// The subset of archVariantRequiredFlags(variant) that `flagsLine` — one raw "flags : ..." line
// from /proc/cpuinfo — does NOT contain. An empty result means no mismatch was found. It also
// covers unknown requirements and missing CPU flags, including a label with an empty body.
QStringList missingArchVariantFlags(const QString &variant, const QString &flagsLine);

// The deploy refusal for that mismatch, or empty when there is nothing to refuse — the same
// empty-means-proceed contract as dataShapeRefusal(), and for the same reason: one definition, so
// what the CLI prints and what the chain refuses with cannot drift.
//
// EVERY FORM OF NOT-KNOWING PASSES. A missing stamp, a variant without known requirements or
// an unreadable or empty flags line lets deployment proceed with compatibility still unchecked.
//
// `where` names the machine that would have executed it, for the message only ("this host", or the
// ssh target).
QString archVariantRefusal(const QString &variant, const QString &flagsLine,
                           const QString &imageTag, const QString &where);

struct ArchVariantDiagnostic {
    QString report;           // Full CPU tuning line for plan and check, including any refusal.
    QString preflightDetail;  // Short assessment or the exact deploy refusal.
    bool refused = false;
};

ArchVariantDiagnostic archVariantDiagnostic(const QString &variant, const QString &flagsLine,
                                             const QString &imageTag, const QString &where);

}  // namespace remora

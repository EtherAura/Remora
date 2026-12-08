#!/usr/bin/env bash
# The WHPX half of the Windows smoke test (bd remora-26w7.3): a disposable Windows VM with nested
# virtualization on a KVM host, so the Windows Hypervisor Platform is real, running
# tools/windows-installer-smoke.ps1 on one installer under WHPX, Android included.
#
# tools/windows-whpx-fixture.sh --host amd-host-a --base /path/on/host/storage \
#       --installer Remora-X-windows-x64-setup.exe --out whpx-results [-- harness args...]
#
# --host local runs the VM on this machine instead of over ssh.
#
# --base is a dockur-style Windows install on the KVM host (data.img, windows.rom, windows.vars)
# with OpenSSH serving the key given by --key for --user. It is never written: the VM boots a qcow2
# overlay in a fresh directory under --scratch, and the overlay, its container and that directory
# are removed whatever happens. The host needs /dev/kvm with nested virtualization, docker, and an
# image carrying qemu-system-x86_64 (--qemu-image).
#
# XSAVES is masked on the outer CPU by default, which is the configuration in which issue #7's
# guest kernel panicked under WHPX: the receipt records whether Remora's XSAVE fallback ran.
# --keep-xsaves boots the CPU as the host has it.
#
# A base image whose Windows Hypervisor Platform is off would test only Remora's "turn it on"
# message (the installer turns the feature on, but it needs a restart): so it is turned on and
# Windows restarted before the harness runs. --as-is leaves the machine exactly as the base has it.
#
# The harness runs in ONE ssh session (a Windows job object ends the guest's QEMU with the session
# that started it), and its exit code is this script's. The receipt and logs land in --out.
set -euo pipefail

host=; base=; installer=; out="whpx-results"; key=$HOME/.ssh/kartend_win; user=kartend; port=2244
scratch=/mnt/Ark/Games; qemu_image=; mask_xsaves=1; enable_whpx=1; cpus=8; mem=12G; known_hosts=; boot_wait=900
harness_args=(-Accel whpx -Android -NegativeControls)
die() { echo "windows-whpx-fixture: $*" >&2; exit 2; }
while [ $# -gt 0 ]; do
    case "$1" in
        --host) host=$2; shift 2 ;;
        --base) base=$2; shift 2 ;;
        --installer) installer=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --key) key=$2; shift 2 ;;
        --user) user=$2; shift 2 ;;
        --port) port=$2; shift 2 ;;
        --scratch) scratch=$2; shift 2 ;;
        --qemu-image) qemu_image=$2; shift 2 ;;
        --known-hosts) known_hosts=$2; shift 2 ;;
        --keep-xsaves) mask_xsaves=0; shift ;;
        --as-is) enable_whpx=0; shift ;;
        --) shift; harness_args=("$@"); break ;;
        *) die "unknown argument $1" ;;
    esac
done
[ -n "$host" ] && [ -n "$base" ] && [ -n "$installer" ] || die "--host, --base and --installer are required"
[ -f "$installer" ] || die "no installer at $installer"
here=$(cd "$(dirname "$0")" && pwd)
harness=$here/windows-installer-smoke.ps1
[ -f "$harness" ] || die "no $harness"
mkdir -p "$out"
# The overlay is a new machine with the base's host key, so the first contact is recorded rather
# than trusted blindly ever after: a known_hosts of the caller's, or one this run starts.
[ -n "$known_hosts" ] || known_hosts=$out/known_hosts

say() { echo "windows-whpx-fixture: $*"; }
# A bash script on the KVM host, read from stdin, with its arguments: here, or over ssh. The
# arguments are paths, names and numbers, which every shell takes as they are.
on_host() {
    if [ "$host" = local ]; then bash -s -- "$@"; else ssh -o BatchMode=yes "$host" bash -s -- "$@"; fi
}

# 1. A disposable overlay of the base, booted with nested virtualization.
read -r stage name < <(on_host "$base" "$scratch" "$port" "$qemu_image" "$mask_xsaves" \
    "$cpus" "$mem" <<'REMOTE'
set -euo pipefail
base=$1; scratch=$2; port=$3; image=$4; mask=$5; cpus=$6; mem=$7
for f in data.img windows.rom windows.vars; do [ -f "$base/$f" ] || { echo "no $base/$f" >&2; exit 1; }; done
[ -e /dev/kvm ] || { echo "no /dev/kvm on $(hostname)" >&2; exit 1; }
if ss -H -ltn "sport = :$port" | grep -q .; then echo "port $port is in use on $(hostname)" >&2; exit 1; fi
if [ -z "$image" ]; then
    image=$(docker images --format '{{.Repository}}:{{.Tag}}' | while read -r i; do
        docker run --rm --entrypoint sh "$i" -c 'command -v qemu-system-x86_64' >/dev/null 2>&1 && { echo "$i"; break; }
    done)
    [ -n "$image" ] || { echo "no local image has qemu-system-x86_64; pass --qemu-image" >&2; exit 1; }
fi
if grep -qw svm /proc/cpuinfo; then nest=+svm; else nest=+vmx; fi
cpu="host,kvm=on,l3-cache=on,+hypervisor,migratable=no,$nest,+invtsc"
[ "$mask" = 1 ] && cpu="$cpu,-xsaves"
stage=$(mktemp -d "$scratch/.remora-whpx-fixture.XXXXXX")
name=remora-whpx-fixture-${stage##*.}
cp -f "$base/windows.vars" "$stage/windows.vars"
qemu-img create -q -f qcow2 -F raw -b "$base/data.img" "$stage/overlay.qcow2"
docker run -d --rm --name "$name" --network host --device=/dev/kvm \
    --user "$(id -u):$(id -g)" --group-add "$(stat -c %g /dev/kvm)" \
    -v "$base:$base:ro" -v "$stage:$stage" --entrypoint qemu-system-x86_64 "$image" \
    -name remora-whpx-fixture -nodefaults \
    -machine type=q35,smm=off,graphics=off,vmport=off,dump-guest-core=off,accel=kvm \
    -cpu "$cpu" -smp "$cpus,sockets=1,cores=$cpus,threads=1" -m "$mem" \
    -display none -device virtio-vga \
    -netdev "user,id=network,hostfwd=tcp:127.0.0.1:$port-:22" \
    -device virtio-net-pci,netdev=network,romfile= \
    -drive "file=$stage/overlay.qcow2,if=none,id=data,format=qcow2,cache=none" \
    -device virtio-scsi-pci,id=scsi,bus=pcie.0,addr=0xa \
    -device scsi-hd,drive=data,bus=scsi.0,channel=0,scsi-id=0,lun=0,bootindex=3 \
    -drive "if=pflash,unit=0,format=raw,readonly=on,file=$base/windows.rom" \
    -drive "if=pflash,unit=1,format=raw,file=$stage/windows.vars" \
    -serial "file:$stage/windows-serial.log" >/dev/null
echo "$stage $name"
REMOTE
)
[ -n "${stage:-}" ] || die "the fixture did not start"
say "booting $name ($stage) on $host"
cleanup() {
    on_host "$name" "$stage" <<'REMOTE' || true
docker stop -t 60 "$1" >/dev/null 2>&1 || true
rm -rf "$2"
REMOTE
    say "removed $name and its overlay"
}
trap cleanup EXIT

# ssh says -p for the port, scp -P.
opts=(-i "$key" -o BatchMode=yes -o ServerAliveInterval=30
      -o UserKnownHostsFile="$known_hosts" -o StrictHostKeyChecking=accept-new)
[ "$host" = local ] || opts=(-J "$host" "${opts[@]}")
winssh() { ssh "${opts[@]}" -p "$port" "$user@127.0.0.1" "$@"; }
winscp() { scp "${opts[@]}" -P "$port" "$@"; }

# 2. Windows answering ssh, with the Windows Hypervisor Platform on.
wait_for_windows() {
    local deadline=$((SECONDS + boot_wait))
    until winssh ver >/dev/null 2>&1; do
        [ $SECONDS -lt $deadline ] || die "Windows did not answer ssh within $boot_wait s"
        sleep 10
    done
}
wait_for_windows
say "Windows is up: $(winssh ver | tr -d '\r' | awk '/Version/ && !n { print; n = 1 }')"
if [ "$enable_whpx" = 1 ]; then
    whpx=$(winssh 'powershell -NoProfile -Command "(Get-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform).State"' |
        tr -d '\r' | tail -1)
    if [ "$whpx" != Enabled ]; then
        say "the Windows Hypervisor Platform is ${whpx:-unknown}: turning it on and restarting Windows"
        # 3010 is DISM's "done, restart required".
        winssh 'dism.exe /online /enable-feature /featurename:HypervisorPlatform /all /norestart' >/dev/null || true
        winssh 'shutdown /r /t 5' >/dev/null || true
        sleep 60
        wait_for_windows
        whpx=$(winssh 'powershell -NoProfile -Command "(Get-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform).State"' |
            tr -d '\r' | tail -1)
        [ "$whpx" = Enabled ] || die "the Windows Hypervisor Platform is still ${whpx:-unknown} after a restart"
        say "the Windows Hypervisor Platform is on"
    fi
fi

# 3. The installer and the harness, then the harness under WHPX in one session.
winssh 'if exist C:\whpx-smoke rmdir /s /q C:\whpx-smoke & mkdir C:\whpx-smoke' >/dev/null
winscp "$installer" "$harness" "$user@127.0.0.1:C:/whpx-smoke/" >/dev/null
inst=$(basename "$installer")
rc=0
winssh "powershell -NoProfile -ExecutionPolicy Bypass -File C:\\whpx-smoke\\windows-installer-smoke.ps1 \
    -Installer C:\\whpx-smoke\\$inst -Out C:\\whpx-smoke\\results ${harness_args[*]}" || rc=$?

# 4. The receipt and logs, whatever the outcome.
winscp -r "$user@127.0.0.1:C:/whpx-smoke/results/." "$out/" >/dev/null || say "could not copy the results back"
say "harness exit $rc; receipt in $out/receipt.json"
exit "$rc"

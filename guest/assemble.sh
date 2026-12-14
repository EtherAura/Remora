#!/bin/sh
# Runs INSIDE the pinned Alpine container that guest/build.sh starts. /guest is this directory,
# read-only; /out receives the result. See guest/build.sh for what the guest is and why.
set -eu

ALPINE=v3.24
MIRROR=https://dl-cdn.alpinelinux.org/alpine
R=/rootfs
# Remora's kernel: kernel.org's release, configured by guest/kernel/config.
KERNEL=6.18.63
KERNEL_SHA256=81764a545072d160748beff4d9de2e7d95aa9f16e8261110288f067a2cc61d71

# What the guest is for, package by package (the kernel is not one: it is built below):
#   docker, docker-openrc
#   openssh-server, openssh-sftp-server, openssh-client-common
#                        the remote backend's transport. Current Windows scp uses SFTP; older
#                        clients invoke /usr/bin/scp in the guest for the legacy protocol.
#   bash coreutils procps-ng iproute2 findutils grep sed gawk util-linux tar gzip xz
#                        the GNU userland Remora's remote snippets are written against (`ps -C`,
#                        `stat -c`, `date -d`, `xargs -r`…), which busybox only partly provides
#   python3 openssl      the image catalog and Play installer helpers run on the docker host;
#                        the catalog checks the image signature with `openssl pkeyutl`
#   sqlite               the Reddit sign-in transplant edits account databases on the host side
#   curl ca-certificates image and payload downloads made on the host
#   e2fsprogs            formats the data disk on first boot
PKGS="alpine-base kmod e2fsprogs \
      docker docker-openrc openssh-server openssh-sftp-server openssh-client-common \
      bash coreutils procps-ng iproute2 findutils grep sed gawk util-linux tar gzip xz \
      python3 openssl sqlite curl ca-certificates"

apk add --no-cache e2fsprogs e2fsprogs-extra qemu-img curl build-base linux-headers >/dev/null

VARIANT=
if [ "${VIDEO_PROTOTYPE:-0}" = 1 ]; then
    VARIANT=-video
    PKGS="$PKGS ffmpeg libva-utils libdrm libstdc++ libgcc expat libelf zlib zstd-libs"
    MESA_KEY=$(sha256sum /guest/video-mesa.sh | cut -c1-16)
    MESA_OUT="/cache/video-mesa-$MESA_KEY"
    if [ ! -s "$MESA_OUT/virtio_gpu_drv_video.so" ] || [ ! -s "$MESA_OUT/license.rst" ]; then
        sh /guest/video-mesa.sh "$MESA_OUT"
    fi
fi

# The kernel, built once per version and configuration and cached across builds (~5 min cold).
# Binder and binderfs, DMA-BUF heaps, and every driver from power-on to / built in; the rest as
# Alpine configures it. See guest/kernel/remora.fragment for what differs and why.
KKEY="$KERNEL-$(sha256sum /guest/kernel/config | cut -c1-16)$VARIANT"
KOUT="/cache/kernel-$KKEY"
if [ ! -f "$KOUT/vmlinuz" ]; then
    apk add --no-cache bc bison flex perl openssl openssl-dev elfutils-dev \
        diffutils findutils xz ncurses-dev gmp-dev mpc1-dev mpfr-dev gawk >/dev/null
    TAR="/cache/linux-$KERNEL.tar.xz"
    if ! echo "$KERNEL_SHA256  $TAR" | sha256sum -c -s 2>/dev/null; then
        curl -fL -o "$TAR" "https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$KERNEL.tar.xz"
        echo "$KERNEL_SHA256  $TAR" | sha256sum -c -s || { echo "kernel source checksum" >&2; exit 1; }
    fi
    # The tree is in the cache too while its kernel is being built, so a failure late in a build
    # costs a rebuild of what changed rather than the whole kernel. Keep the experimental
    # configuration in its own tree.
    TREE="/cache/tree-$KERNEL$VARIANT"
    [ -d "$TREE" ] || { mkdir -p "$TREE.new" && tar -xf "$TAR" -C "$TREE.new" --strip-components=1 &&
                        mv "$TREE.new" "$TREE"; }
    rm -rf "$KOUT.new"
    mkdir -p "$KOUT.new"
    cd "$TREE"
    cp /guest/kernel/config .config
    if [ "$VARIANT" = -video ]; then
        apk add --no-cache bash >/dev/null
        scripts/config --set-str LOCALVERSION -remora-video --enable DRM --enable DRM_VIRTIO_GPU
    fi
    make -s olddefconfig
    if [ "$VARIANT" = -video ]; then
        for option in DRM DRM_VIRTIO_GPU; do
            grep -qx "CONFIG_$option=y" .config || { echo "assemble: CONFIG_$option did not take" >&2; exit 1; }
        done
    elif ! cmp -s .config /guest/kernel/config; then
        echo "guest/kernel/config is not complete for $KERNEL: rerun guest/kernel/derive-config.sh" >&2
        exit 1
    fi
    make -s -j"$(nproc)" bzImage modules
    make -s INSTALL_MOD_PATH="$KOUT.new" INSTALL_MOD_STRIP=1 modules_install
    cp arch/x86/boot/bzImage "$KOUT.new/vmlinuz"
    cd /
    mv "$KOUT.new" "$KOUT"
    # A built kernel is never built again, so its tree (about 12 GB) goes. It is worth keeping
    # only while the configuration is still being changed: REMORA_GUEST_KEEP_TREE=1 keeps it.
    [ "${KEEP_TREE:-0}" = 1 ] || rm -rf "$TREE"
    # The cache is in the home of whoever ran guest/build.sh: what stays there is theirs, not root's.
    chown -R "${OWNER:-0:0}" "$KOUT" "$TAR"
    [ ! -d "$TREE" ] || chown -R "${OWNER:-0:0}" "$TREE"
fi

mkdir -p "$R/etc/apk"
printf '%s/%s/main\n%s/%s/community\n' "$MIRROR" "$ALPINE" "$MIRROR" "$ALPINE" >"$R/etc/apk/repositories"
cp -r /etc/apk/keys "$R/etc/apk/"
# Package scripts run chrooted into $R (adding the sshd and docker users and groups).
apk add --root "$R" --initdb --no-cache $PKGS >/dev/null 2>"/tmp/apk.err" || {
    cat /tmp/apk.err >&2
    exit 1
}
[ -x "$R/usr/bin/scp" ] || { echo "assemble: legacy SCP requires /usr/bin/scp in the guest" >&2; exit 1; }

# -r, not -a: the files here belong to whoever checked out the repo, often uid 1000, which is
# the guest's remora account. In the guest they must be root's.
cp -r /guest/rootfs/. "$R/"
chmod 755 "$R/etc/init.d/remora-guest" "$R/usr/sbin/remora-run"
if [ "$VARIANT" = -video ]; then
    # Alpine 3.24 builds Mesa without virgl. Include the prototype's own VA driver.
    install -D -m 644 "$MESA_OUT/virtio_gpu_drv_video.so" "$R/usr/lib/dri/virtio_gpu_drv_video.so"
    install -D -m 644 "$MESA_OUT/license.rst" "$R/usr/share/licenses/remora-video-mesa/license.rst"
    install -D -m 755 /guest/video-probe.sh "$R/usr/local/bin/remora-video-probe"
fi

# Alpine's own sysctl hardening, shadowed by a same-named copy in /etc with two values changed:
#   kernel.unprivileged_bpf_disabled 1 -> 0: Android's netbpfload writes 0 at boot, a 1 is
#     permanent until reboot so the write fails, and netbpfload is critical, so Android reboots
# (and its shutdown sends sysrq to the whole guest; see /etc/inittab). Seen.
#   kernel.panic 120 -> 10: reboot soon after a panic, as cmdline's panic=10 asks.
mkdir -p "$R/etc/sysctl.d"
{
    echo "# Remora: Alpine's /usr/lib/sysctl.d/00-alpine.conf with unprivileged bpf allowed (Android"
    echo "# needs it) and a 10 s panic reboot. Same name, so it replaces that file. See guest/assemble.sh."
    sed -e 's/^kernel.unprivileged_bpf_disabled = 1$/kernel.unprivileged_bpf_disabled = 0/' \
        -e 's/^kernel.panic = 120$/kernel.panic = 10/' "$R/usr/lib/sysctl.d/00-alpine.conf"
} >"$R/etc/sysctl.d/00-alpine.conf"
grep -qx 'kernel.unprivileged_bpf_disabled = 0' "$R/etc/sysctl.d/00-alpine.conf" &&
    grep -qx 'kernel.panic = 10' "$R/etc/sysctl.d/00-alpine.conf" || {
    echo "assemble: Alpine's sysctl defaults changed shape; revisit the override" >&2
    exit 1
}

# One account, in the docker group: the remote backend needs no root on its docker host.
# '*' rather than adduser's '!': OpenSSH without PAM refuses key logins to a '!' (locked) account.
chroot "$R" adduser -D -u 1000 -s /bin/bash remora
chroot "$R" addgroup remora docker
if [ "$VARIANT" = -video ]; then
    chroot "$R" addgroup remora video
fi
sed -i 's/^remora:!/remora:*/' "$R/etc/shadow"

for s in devfs dmesg mdev hwdrivers; do chroot "$R" rc-update add "$s" sysinit >/dev/null; done
for s in modules hwclock hostname bootmisc sysctl localmount cgroups remora-guest; do
    chroot "$R" rc-update add "$s" boot >/dev/null
done
# sshd, dockerd and acpid are NOT OpenRC services here: init runs them (see /etc/inittab).
chroot "$R" rc-update add networking default >/dev/null
for s in mount-ro killprocs savecache; do chroot "$R" rc-update add "$s" shutdown >/dev/null; done

mkdir -p "$R/lib/modules"
cp -a "$KOUT/lib/modules/." "$R/lib/modules/"
KVER=$(ls "$R/lib/modules")
cp "$KOUT/vmlinuz" /out/vmlinuz
rm -f /out/initramfs
rm -rf "$R/var/cache/apk/"*

# ext4 with a third free for logs and the odd apk add while debugging. User data never lands
# here: it goes to the data disk.
USED_MB=$(du -sm "$R" | cut -f1)
SIZE_MB=$(( USED_MB * 4 / 3 + 256 ))
rm -f /tmp/system.img
mkfs.ext4 -q -L remora-system -d "$R" -E root_owner=0:0 /tmp/system.img "${SIZE_MB}M"
# Converted beside the old disk and renamed over it: a guest still booted on the previous build
# holds it as a backing file, and qemu-img will not write an image another QEMU has locked.
qemu-img convert -c -O qcow2 /tmp/system.img /out/system.qcow2.new
mv /out/system.qcow2.new /out/system.qcow2

# panic=10: a sysrq 'c' from a container (see /etc/inittab) panics the kernel; reboot, not hang.
# psi=1: the configuration builds pressure stall information in but off, and Android's lmkd exits
# without it, every 5 s, for as long as Android runs.
echo "root=/dev/vda rootfstype=ext4 rw console=ttyS0 quiet panic=10 psi=1" \
    >/out/cmdline
{
    echo "Alpine $(cat "$R/etc/alpine-release"), kernel $KVER"
    echo
    echo "sha256:"
    (cd /out && sha256sum vmlinuz system.qcow2 cmdline)
    echo
    echo "packages:"
    apk info --root "$R" -v 2>/dev/null | sort
    if [ "$VARIANT" = -video ]; then
        echo
        echo "Mesa virgl VA driver:"
        (cd "$R" && sha256sum usr/lib/dri/virtio_gpu_drv_video.so)
    fi
} >/out/manifest.txt
# The WHPX recovery boot can disable AVX. Use Alpine's static libc and baseline x86-64 so
# these helpers can run even if the host system's static libc was built for a newer CPU.
mkdir -p /out/helpers
for helper in fwd uinput-kbd; do
    cc -march=x86-64 -static -O2 "/native/$helper.c" -o "/out/helpers/$helper.new"
    mv -f "/out/helpers/$helper.new" "/out/helpers/$helper"
done

# The container runs as root; the files belong to whoever ran guest/build.sh.
chmod 644 /out/vmlinuz /out/system.qcow2 /out/cmdline /out/manifest.txt
chown "${OWNER:-0:0}" /out/vmlinuz /out/system.qcow2 /out/cmdline /out/manifest.txt \
    /out/helpers /out/helpers/fwd /out/helpers/uinput-kbd

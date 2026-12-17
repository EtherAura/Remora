#!/usr/bin/env bash
# Fetch the pinned Windows SDK the cross-build links against (bd remora-7oih):
#
#   tools/windows-sdk.sh                       # into ${REMORA_WINDOWS_SDK:-~/.cache/remora-windows-sdk}
#   cmake -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release \
#       -DCMAKE_TOOLCHAIN_FILE=cmake/windows-llvm-mingw.cmake
#   cmake --build build-win
#   tools/windows-wine.sh build-win/remora.exe --version
#
# What it holds, and why each pin is the one it is:
#   qt/             Qt 6.11.3, the official llvm-mingw build (qtbase, qtsvg, qtmultimedia). Plus
#                   Qt's Mesa opengl32sw.dll, which Qt falls back to where Windows' own OpenGL is
#                   only 1.1, as on any machine (or VM) without a GPU driver.
#   host-qt/        Qt 6.11.3 for Linux, qtbase and the ICU its rcc links: moc, rcc and uic run on the
#                   build machine and
#                   must match the target Qt's version exactly, which no distribution's Qt promises
#                   (Ubuntu 24.04 ships 6.4). Always this one, so every machine builds alike.
#   llvm-mingw/     the Linux-hosted llvm-mingw release Qt 6.11.3 itself was built with, so the
#                   program and Qt share one libc++.
#   ffmpeg/         The LGPL shared build of FFmpeg 9.1 for win64, which carries the fixes for
#                   the D3D11VA HEVC overflow, the NVDEC use-after-free and the VA-API leak that
#                   8.1 has none of (CVE-2026-125239/125265/125252, bd remora-z8xp),
#                   plus nv-codec-headers for the CUDA interop's dynamic loader.
#   platform-tools/ adb for Windows, which the mirror drives exactly as it drives adb on Linux.
#   qemu/           QEMU for Windows (Stefan Weil's build, the one qemu.org links), trimmed to
#                   qemu-system-x86_64 and qemu-img, the DLLs their import tables name, and the
#                   firmware a direct kernel boot reads. It runs the Linux guest Android lives in
#                   (bd remora-7oih.5). GPLv2: its COPYING travels with it, and the source is the
#                   tagged QEMU release this build names.
#   openssl/        OpenSSL 3.5 (the LTS line), built here from the release tarball with this
#                   llvm-mingw: the phone link makes its identity with libcrypto, and Qt's TLS
#                   loads libssl-3-x64.dll and libcrypto-3-x64.dll by those names. Without them Qt
#                   falls back to Schannel, which cannot load the link's key, so no phone could
#                   connect. Its config directory is under Program Files: a cross-build otherwise
#                   bakes in /usr/local/ssl, which Windows reads as C:\usr\local\ssl, a folder any
#                   user can create and plant an openssl.cnf in.
#   vdd/            the Virtual Display Driver 26.12.3 (VirtualDrivers, MIT, IddCx), whose monitors
#                   are the phone's screens for this PC's own apps (bd remora-cwgw): the signed
#                   driver-only package, signpath.cer (the catalog's signer, which the installer
#                   trusts as a publisher only while it installs the driver: a silent install
#                   otherwise fails 0xE0000242), and Nefarius' nefconc (MIT), which creates the
#                   root-enumerated device the driver binds to. Their licences travel with them.
#
# Check each archive against its pinned SHA-256 before unpacking. For FFmpeg, choose a
# month-end win64 LGPL shared build from github.com/FFmpeg-Builds/FFmpeg-Builds/releases.
# Daily builds expire quickly. Update the URL and checksum together and test with an empty
# REMORA_WINDOWS_SDK as described in docs/FFMPEG8_COMPATIBILITY.md.
set -euo pipefail

OPENSSL_ARCHIVE="openssl.tar.gz https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz 809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03"
openssl_receipt() (
    CDPATH='' cd -- "$1" || exit 1
    local dll hashes pattern dlls=(libssl-3-x64.dll libcrypto-3-x64.dll)
    for dll in "${dlls[@]}"; do
        if [[ ! -f "$dll" || ! -s "$dll" || ! -r "$dll" || -L "$dll" ]]; then
            echo "windows-sdk: missing, empty or unreadable OpenSSL DLL: $dll" >&2
            exit 1
        fi
    done
    hashes=$(sha256sum "${dlls[@]}") || exit 1
    pattern='^[0-9a-f]{64}  libssl-3-x64\.dll'$'\n''[0-9a-f]{64}  libcrypto-3-x64\.dll$'
    if [[ ! "$hashes" =~ $pattern ]]; then
        echo "windows-sdk: incomplete OpenSSL DLL checksums" >&2
        exit 1
    fi
    printf '%s\n%s\n' "$OPENSSL_ARCHIVE" "$hashes"
)
if [[ "${1:-}" == --openssl-receipt ]]; then
    openssl_receipt "${2:?missing DLL directory}"
    exit
fi

SDK="${REMORA_WINDOWS_SDK:-$HOME/.cache/remora-windows-sdk}"
DL="$SDK/dl"

QT_REPO=https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_6113/qt6_6113_llvm_mingw
QT_VER=6.11.3-0-202610220312
QT_SUFFIX=-Windows-Windows_11_24H2-Clang-Windows-Windows_11_24H2-X86_64.7z

# name  url  sha256
ARCHIVES=(
    "qtbase.7z $QT_REPO/qt.qt6.6113.win64_llvm_mingw/${QT_VER}qtbase$QT_SUFFIX f6b4e75f397623ef4e8dfd99693da683d714d6794c8217836c95dff34da30200"
    "qtsvg.7z $QT_REPO/qt.qt6.6113.win64_llvm_mingw/${QT_VER}qtsvg$QT_SUFFIX cb90784087c27c8f0531c11aeb0f579228f484b9c7810aea580a0baea9433b72"
    "qtmultimedia.7z $QT_REPO/qt.qt6.6113.addons.qtmultimedia.win64_llvm_mingw/${QT_VER}qtmultimedia$QT_SUFFIX 0da0a97dccfd23cfab734e7b7762678f79c87e503bce93c7af56685d0c836663"
    "host-qtbase.7z https://download.qt.io/online/qtsdkrepository/linux_x64/desktop/qt6_6113/qt6_6113/qt.qt6.6113.linux_gcc_64/${QT_VER}qtbase-Linux-RHEL_9_6-GCC-Linux-RHEL_9_6-X86_64.7z ce282da4d8a83dc216ed96b715202872d655177189c16205dc5fab09b41a9f09"
    "host-icu.7z https://download.qt.io/online/qtsdkrepository/linux_x64/desktop/qt6_6113/qt6_6113/qt.qt6.6113.linux_gcc_64/${QT_VER}icu-linux-Rhel8.6-x86_64.7z 16f1e8f409bd9f0b248e36d10deab498d0c1b33d25e0a515a076b1f6b5a1ab28"
    "opengl32sw.7z $QT_REPO/qt.qt6.6113.win64_llvm_mingw/${QT_VER}opengl32sw-64-mesa_11_2_2-signed_sha256.7z dc4bbd49a23aab35df9aa2e706e6cc97fbb6b4e018db66bd72e6f5400c5297c8"
    "llvm-mingw.tar.xz https://github.com/mstorsjo/llvm-mingw/releases/download/20231128/llvm-mingw-20231128-ucrt-ubuntu-20.04-x86_64.tar.xz 0f21ff3be90311092fe32e0e30878ef3ae9d9437b8d9ac25ef279e0d84e9bb8e"
    "ffmpeg.zip https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/autobuild-2026-11-30-12-45/ffmpeg-n9.1-7-gb19b76de55-win64-lgpl-shared-9.1.zip 6a8af335105d39a89a4314b03d913e5e2d37a54301ba3c88e9d4a02b04fdced7"
    "nv-codec-headers.tar.gz https://github.com/FFmpeg/nv-codec-headers/releases/download/n13.0.19.0/nv-codec-headers-13.0.19.0.tar.gz 13da39edb3a40ed9713ae390ca89faa2f1202c9dda869ef306a8d4383e242bee"
    "qemu-setup.exe https://qemu.weilnetz.de/w64/2026/qemu-w64-setup-20260811.exe f98a8aeb5f7faea9765b6dee28316c266cd179d80354a2fed8e50176f9a2e59f"
    "platform-tools.zip https://dl.google.com/android/repository/platform-tools_r37.0.1-win.zip 45f4d63113e895ebde0c90f194099a4676b6ac653bd28d54314a9e022bbc1a99"
    "$OPENSSL_ARCHIVE"
    "vdd.zip https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip 9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066"
    "vdd-LICENSE https://raw.githubusercontent.com/VirtualDrivers/Virtual-Display-Driver/26.12.3/LICENSE c2285c867ddc9b88f43b4f8fa2c77a9eec66207166c1217b37353a2ccd62ac03"
    "nefcon.zip https://github.com/nefarius/nefcon/releases/download/v1.21.1/nefcon_v1.21.1.zip 28292f4b1417484db6ad23c47ffc18ea99d3de3bdb3bbbe60c8ed11703a3780a"
    "nefcon-LICENSE https://raw.githubusercontent.com/nefarius/nefcon/v1.21.1/LICENSE 6e07dc26b416c292d55516d33f0e6fbd4567c250c65d11095b85199d98fb8e23"
)

for tool in curl sha256sum 7z bsdtar tar perl make openssl; do
    command -v "$tool" >/dev/null || { echo "windows-sdk: needs $tool" >&2; exit 1; }
done

# The pins, hashed: a stamp that matches means this exact SDK is already unpacked.
STAMP=$(printf '%s\n' "${ARCHIVES[@]}" | sha256sum | cut -c1-16)
if [[ -f "$SDK/.stamp" && "$(cat "$SDK/.stamp")" == "$STAMP" &&
      -f "$SDK/openssl/dll-receipt" && -r "$SDK/openssl/dll-receipt" &&
      ! -L "$SDK/openssl/dll-receipt" ]] &&
   openssl_receipt "$SDK/openssl/bin" | cmp -s -- - "$SDK/openssl/dll-receipt"; then
    echo "windows-sdk: up to date at $SDK"
    exit 0
fi

mkdir -p "$DL"
for entry in "${ARCHIVES[@]}"; do
    read -r name url sum <<<"$entry"
    if [[ ! -f "$DL/$name" ]] || ! echo "$sum  $DL/$name" | sha256sum -c --quiet - 2>/dev/null; then
        echo "windows-sdk: fetching $name"
        curl -fL --retry 3 -o "$DL/$name.part" "$url"
        mv "$DL/$name.part" "$DL/$name"
    fi
    echo "$sum  $DL/$name" | sha256sum -c --quiet - || {
        echo "windows-sdk: $name does not match its pinned checksum — refusing to unpack it" >&2
        exit 1
    }
done

# Unpack into a fresh directory and swap it in, so an interrupted run never leaves a half SDK
# that the stamp would later vouch for.
NEW="$SDK/.new"
rm -rf "$NEW"
mkdir -p "$NEW/qt"
for m in qtbase qtsvg qtmultimedia; do 7z x -y -o"$NEW/qt" "$DL/$m.7z" >/dev/null; done
7z x -y -o"$NEW/qt/bin" "$DL/opengl32sw.7z" >/dev/null
# bsdtar, not 7z: the archive's library symlinks point at other symlinks, which 7-Zip refuses as
# "dangerous" and then fails the whole extraction over.
mkdir -p "$NEW/host-qt"
bsdtar -xf "$DL/host-qtbase.7z" -C "$NEW/host-qt"
bsdtar -xf "$DL/host-icu.7z" -C "$NEW/host-qt/lib"
tar -xf "$DL/llvm-mingw.tar.xz" -C "$NEW"
mv "$NEW"/llvm-mingw-* "$NEW/llvm-mingw"
7z x -y -o"$NEW" "$DL/ffmpeg.zip" >/dev/null
mv "$NEW"/ffmpeg-* "$NEW/ffmpeg"
tar -xzf "$DL/nv-codec-headers.tar.gz" -C "$NEW"
cp -r "$NEW"/nv-codec-headers-*/include/ffnvcodec "$NEW/ffmpeg/include/"
rm -rf "$NEW"/nv-codec-headers-*
7z x -y -o"$NEW" "$DL/platform-tools.zip" >/dev/null

# QEMU's installer holds every target and a GTK UI; Remora needs one target, headless. Keep the
# two programs and walk their import tables for the DLLs, as tools/windows-stage.sh does.
7z x -y -o"$NEW/qemu-all" "$DL/qemu-setup.exe" >/dev/null
mkdir -p "$NEW/qemu/share"
cp "$NEW/qemu-all"/{qemu-system-x86_64.exe,qemu-img.exe,COPYING,COPYING.LIB} "$NEW/qemu/"
cp "$NEW/qemu-all/share"/{bios-256k.bin,linuxboot_dma.bin,kvmvapic.bin} "$NEW/qemu/share/"
queue=("$NEW/qemu/qemu-system-x86_64.exe" "$NEW/qemu/qemu-img.exe")
while ((${#queue[@]})); do
    f="${queue[0]}"
    queue=("${queue[@]:1}")
    while read -r dll; do
        if [[ -f "$NEW/qemu-all/$dll" && ! -e "$NEW/qemu/$dll" ]]; then
            cp "$NEW/qemu-all/$dll" "$NEW/qemu/"
            queue+=("$NEW/qemu/$dll")
        fi
    done < <("$NEW/llvm-mingw/bin/llvm-objdump" -p "$f" | sed -n 's/^ *DLL Name: //p')
done
rm -rf "$NEW/qemu-all"

# OpenSSL: the two DLLs, their import libraries and the headers, nothing else. No modules or
# engines, so nothing is ever loaded from a directory at run time. OpenSSL's Configure takes a
# "C:/..." openssldir for a relative one on a Linux build machine, so it is named relative to the
# prefix: C:/Program Files/OpenSSL/ssl, which only an administrator can write.
mkdir -p "$NEW/openssl-src"
tar -xzf "$DL/openssl.tar.gz" -C "$NEW/openssl-src" --strip-components=1
(
    cd "$NEW/openssl-src"
    export PATH="$NEW/llvm-mingw/bin:$PATH"
    ./Configure mingw64 --cross-compile-prefix=x86_64-w64-mingw32- CC=clang \
        "--prefix=C:/Program Files/OpenSSL" --openssldir=ssl --libdir=lib \
        shared no-module no-legacy no-engine no-docs no-tests no-apps >/dev/null
    make -j"$(nproc)" build_libs >/dev/null
)
grep -q '^OPENSSLDIR=C:/Program Files/OpenSSL/ssl$' "$NEW/openssl-src/Makefile" || {
    echo "windows-sdk: OpenSSL's config directory is not the one under Program Files" >&2
    exit 1
}
mkdir -p "$NEW/openssl/bin" "$NEW/openssl/lib" "$NEW/openssl/include"
cp "$NEW/openssl-src"/{libcrypto-3-x64.dll,libssl-3-x64.dll} "$NEW/openssl/bin/"
cp "$NEW/openssl-src"/{libcrypto.dll.a,libssl.dll.a} "$NEW/openssl/lib/"
cp -r "$NEW/openssl-src/include/openssl" "$NEW/openssl/include/"
cp "$NEW/openssl-src/LICENSE.txt" "$NEW/openssl/"
(
    set -o noclobber
    openssl_receipt "$NEW/openssl/bin" > "$NEW/openssl/dll-receipt"
)
rm -rf "$NEW/openssl-src"

# The Virtual Display Driver: its INF, catalog and DLL, the catalog's signing certificate, and
# nefconc for the device node.
mkdir -p "$NEW/vdd/driver" "$NEW/vdd-x"
7z x -y -o"$NEW/vdd-x" "$DL/vdd.zip" >/dev/null
cp "$NEW/vdd-x"/{MttVDD.inf,MttVDD.cat,MttVDD.dll} "$NEW/vdd/driver/"
rm -rf "$NEW/vdd-x"
openssl pkcs7 -inform DER -in "$NEW/vdd/driver/MttVDD.cat" -print_certs |
    awk '/^subject=.*CN *= *SignPath Foundation/ { p = 1 } p { print } p && /END CERTIFICATE/ { exit }' |
    openssl x509 -outform DER -out "$NEW/vdd/signpath.cer"
openssl x509 -inform DER -in "$NEW/vdd/signpath.cer" -noout -subject | grep -q 'SignPath Foundation' || {
    echo "windows-sdk: the driver's catalog is not signed by SignPath Foundation" >&2
    exit 1
}
mkdir -p "$NEW/nefcon-x"
7z x -y -o"$NEW/nefcon-x" "$DL/nefcon.zip" >/dev/null
cp "$NEW/nefcon-x/x64/nefconc.exe" "$NEW/vdd/"
rm -rf "$NEW/nefcon-x"
cp "$DL/vdd-LICENSE" "$NEW/vdd/VirtualDisplayDriver-LICENSE.txt"
cp "$DL/nefcon-LICENSE" "$NEW/vdd/nefcon-LICENSE.txt"

for d in qt host-qt llvm-mingw ffmpeg platform-tools qemu openssl vdd; do
    rm -rf "${SDK:?}/$d"
    mv "$NEW/$d" "$SDK/$d"
done
rmdir "$NEW"
echo "$STAMP" >"$SDK/.stamp"
echo "windows-sdk: ready at $SDK"

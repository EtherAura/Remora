#!/usr/bin/env bash
# The agent needs the x86_64 encoder, including NASM, before Soong sees the modules.
# Keep the exact source archive alongside the static library for package-release.py.
set -euo pipefail
tree=$(realpath "$1")
out=$(realpath -m "$2")
here=$(dirname "$(realpath "$0")")
read -r _ archive < "$here/x264.sha256"
revision=${archive#x264-}
revision=${revision%.tar.bz2}
bin=$(find "$tree/prebuilts/clang/host/linux-x86" -maxdepth 1 -name 'clang-r*' |
    sort -V | tail -1)/bin
libc="$tree/bionic/libc"
for tool in nasm make "$bin/clang" "$bin/llvm-ar" "$bin/llvm-ranlib"; do
    command -v "$tool" >/dev/null || { echo "Remora CPU encoder needs $tool" >&2; exit 1; }
done

mkdir -p "$out"
work=$(mktemp -d "$out/.build.XXXXXX")
trap 'rm -rf "$work"' EXIT
if [[ -n ${REMORA_X264_ARCHIVE:-} ]]; then
    cp -f "$REMORA_X264_ARCHIVE" "$work/$archive"
else
    cache=${XDG_CACHE_HOME:-$HOME/.cache}/remora
    mkdir -p "$cache"
    if [[ ! -f $cache/$archive ]]; then
        curl -fLsS --retry 3 "https://code.videolan.org/videolan/x264/-/archive/$revision/$archive" \
            -o "$work/$archive"
    else
        cp -f "$cache/$archive" "$work/$archive"
    fi
fi
cd "$work"
sha256sum -c "$here/x264.sha256"
if [[ -z ${REMORA_X264_ARCHIVE:-} && ! -f $cache/$archive ]]; then
    cp -f "$archive" "$cache/$archive"
fi
tar -xjf "$archive" --strip-components=1
# Only configure probes use the host linker. Compile all library objects for Bionic,
# even on a fresh tree where Soong has not generated an NDK sysroot yet.
unset CFLAGS CPPFLAGS CXXFLAGS LDFLAGS
export CC="$bin/clang" AR="$bin/llvm-ar" RANLIB="$bin/llvm-ranlib" AS=nasm
./configure --host=x86_64-linux-android --enable-pic --enable-static --disable-cli \
    --disable-opencl --disable-avs --disable-swscale --disable-lavf --disable-ffms \
    --disable-gpac --disable-lsmash --bit-depth=8 --chroma-format=420
make -j"${REMORA_X264_JOBS:-4}" CC="$CC --target=x86_64-linux-android31 -nostdlibinc \
    -isystem $libc/include -isystem $libc/kernel/uapi -isystem $libc/kernel/uapi/asm-x86 \
    -isystem $libc/kernel/android/uapi" libx264.a
cp -f "$archive" COPYING x264.h x264_config.h libx264.a "$out/"

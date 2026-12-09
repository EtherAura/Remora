#!/bin/bash
# The phone app's tests that need no phone (bd remora-6a1k.4): its QR decoder, which uses no
# Android classes, on this computer's JVM against the codes qrencode draws and the one Remora
# draws itself (tests/fixtures/link-qr.txt).
#
# Before them, on every machine, the manifest must declare the local network permission.
#
# Usage: phone/test/run.sh [<scratch dir>]   (default phone/out/test)
#        phone/test/run.sh --check-manifest <manifest>   (that check alone)
# Exit 77, which ctest reports as skipped, without a JDK or qrencode.
set -euo pipefail
SELF="$(cd "$(dirname "$0")" && pwd)"

# From Android 17 an app without ACCESS_LOCAL_NETWORK has its local network traffic dropped
# silently, and the link service is on the local network. Comments are cut out first, so a
# commented-out declaration does not count.
check_manifest() {
    local manifest="$1" text rest
    [[ -f "$manifest" ]] || { echo "FAIL: no manifest at $manifest" >&2; return 1; }
    text="$(<"$manifest")"
    while [[ "$text" == *'<!--'* ]]; do
        rest="${text#*<!--}"
        if [[ "$rest" == *'-->'* ]]; then
            text="${text%%<!--*}${rest#*-->}"
        else
            text="${text%%<!--*}"
        fi
    done
    local re='<uses-permission[[:space:]][^>]*android:name="android\.permission\.ACCESS_LOCAL_NETWORK"'
    if [[ ! "$text" =~ $re ]]; then
        echo "FAIL: $manifest does not declare the uses-permission" \
            "android.permission.ACCESS_LOCAL_NETWORK (Android 17 drops the app's local network" \
            "traffic without it)" >&2
        return 1
    fi
    echo "ok: the manifest declares android.permission.ACCESS_LOCAL_NETWORK"
}

if [[ "${1:-}" == --check-manifest ]]; then
    check_manifest "${2:?usage: $0 --check-manifest <manifest>}"
    exit
fi
check_manifest "$SELF/../AndroidManifest.xml"

OUT="${1:-$SELF/../out/test}"
for tool in javac java qrencode; do
    command -v "$tool" >/dev/null || { echo "skipped: no $tool" >&2; exit 77; }
done
rm -rf "$OUT" && mkdir -p "$OUT"
javac -encoding UTF-8 -nowarn -d "$OUT" \
    "$SELF/../src/io/github/etheraura/remora/phone/QrDecoder.java" "$SELF/QrDecoderTest.java"
exec java -Djava.awt.headless=true -cp "$OUT" io.github.etheraura.remora.phone.QrDecoderTest \
    "$SELF/../../tests/fixtures/link-qr.txt"

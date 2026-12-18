#!/bin/bash
# Build the optional companion APK using the same SDK tools as phone/build.sh.
set -euo pipefail
project="$(cd "$(dirname "$0")" && pwd)"
sdk="${1:-${REMORA_SOURCE_TREE:-${ANDROID_HOME:?usage: appearance/build.sh <Android tree or SDK>}}}"
api=36
if [ -d "$sdk/prebuilts/sdk" ]; then
    bin="$sdk/prebuilts/sdk/tools/linux/bin"
    platform="$sdk/prebuilts/sdk/$api/public/android.jar"
    d8="$sdk/prebuilts/r8/r8.jar"
    signer="$sdk/prebuilts/sdk/tools/linux/lib/apksigner.jar"
else
    bin="$sdk/build-tools/${REMORA_BUILD_TOOLS:-36.0.0}"
    platform="$sdk/platforms/android-$api/android.jar"
    d8="$bin/lib/d8.jar"
    signer="$bin/lib/apksigner.jar"
fi
for input in "$bin/aapt2" "$bin/zipalign" "$platform" "$d8" "$signer"; do
    [ -f "$input" ] || { echo "Missing $input" >&2; exit 1; }
done

version="$(cat "$project/../VERSION")"
code="$(awk -F. '{ printf "%d%02d%02d00", $1, $2, $3 }' <<<"$version")"
out="$project/out"
mkdir -p "$out"
build="$(mktemp -d "$out/build.XXXXXX")"
trap 'rm -rf "$build"' EXIT
mkdir -p "$build/gen" "$build/classes"
"$bin/aapt2" compile --dir "$project/res" -o "$build/resources.zip"
"$bin/aapt2" link -o "$build/base.apk" -I "$platform" --manifest "$project/AndroidManifest.xml" \
    --java "$build/gen" --min-sdk-version 34 --target-sdk-version "$api" \
    --version-code "$code" --version-name "$version" "$build/resources.zip"
mapfile -d '' sources < <(find "$project/src" "$build/gen" -name '*.java' -print0)
javac -source 17 -target 17 -encoding UTF-8 -cp "$platform" -d "$build/classes" "${sources[@]}"
mapfile -d '' classes < <(find "$build/classes" -name '*.class' -print0)
java -cp "$d8" com.android.tools.r8.D8 --min-api 34 --lib "$platform" --output "$build" "${classes[@]}"
(cd "$build" && zip -q base.apk classes.dex)
"$bin/zipalign" -f -p 4 "$build/base.apk" "$build/aligned.apk"

if [ "${REMORA_APPEARANCE_UNSIGNED:-0}" = 1 ]; then
    apk="$out/remora-appearance-unsigned.apk"
    mv -f "$build/aligned.apk" "$apk"
else
    apk="$out/remora-appearance.apk"
    keystore="$HOME/.android/debug.keystore"
    if [ ! -f "$keystore" ]; then
        mkdir -p "$(dirname "$keystore")"
        keytool -genkeypair -keystore "$keystore" -storepass android -keypass android \
            -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
            -dname "CN=Android Debug,O=Android,C=US"
    fi
    java -jar "$signer" sign --ks "$keystore" --ks-pass pass:android --key-pass pass:android \
        --out "$apk" "$build/aligned.apk"
fi
echo "Built $apk ($version)"

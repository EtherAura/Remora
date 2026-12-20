#!/bin/bash
# Exercise the real runner's version check even on hosts without a usable JDK.
set -euo pipefail
cmake=$1
agent=$2
scratch=$(mktemp -d "$PWD/watchdog-banner.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT

# Pass both launchers by absolute path so delegation still uses the host's PATH.
cat >"$scratch/java" <<'EOF'
#!/bin/sh
tool=${0##*/}
if [ "$#" -eq 1 ] && [ "$1" = -version ]; then
    if [ "$tool" = "$PROBE_TOOL" ]; then
        mkdir "${0%/*}/probed" || exit 1
        printf '%s\n' "$PROBE_OUTPUT"
        exit "$PROBE_STATUS"
    fi
    if [ "$tool" = java ]; then
        echo 'openjdk version "21.0.6"' >&2
    else
        echo 'javac 21.0.6'
    fi
    exit 0
fi
mkdir "${0%/*}/compile-attempted" || exit 1
exec "$tool" "$@"
EOF
chmod +x "$scratch/java"
cp -f "$scratch/java" "$scratch/javac"

check_probe() {
    local tool=$1 output=$2 status=$3 result=0 log diagnostic expected
    log=$(PROBE_TOOL="$tool" PROBE_OUTPUT="$output" PROBE_STATUS="$status" \
        "$cmake" "-DAGENT_DIR=$agent" "-DTEST_CLASSES=$scratch/classes" \
        "-DJAVA=$scratch/java" "-DJAVAC=$scratch/javac" -P "$agent/test/run.cmake" 2>&1) || result=$?
    if [[ ! -d $scratch/probed || -e $scratch/compile-attempted ]]; then
        echo "Expected only a version probe for $tool ($output), got: $log" >&2
        exit 1
    fi
    rmdir "$scratch/probed"
    if [[ ${4:-} == unavailable ]]; then
        if [[ $result != 0 || "$log" != REMORA_AGENT_WATCHDOG_JDK_UNAVAILABLE ]]; then
            echo "Expected an unavailable JDK for $tool, got: $log" >&2
            exit 1
        fi
        return
    fi
    expected="No version reported by $scratch/$tool"
    if (( status )); then
        expected="Version probe failed for $scratch/$tool ($status)"
    fi
    # CMake wraps diagnostics and collapses spaces in paths.
    diagnostic=$(printf '%s' "$log" | tr -s '[:space:]' ' ')
    expected=$(printf '%s: %s' "$expected" "$output" | tr -s '[:space:]' ' ')
    if [[ $result == 0 || "$diagnostic " != *"$expected "* ]]; then
        echo "Expected a $tool version probe failure ($output), got: $log" >&2
        exit 1
    fi
}

check_probe javac 'javac 21.0.6 garbage' 0
check_probe java 'openjdk version "21.0.6" garbage' 0
check_probe javac 'javac 0' 0
check_probe java 'openjdk version "21-+"' 0
missing="Error: could not open '/jdk/lib/jvm.cfg'"
check_probe java "$missing" 1 unavailable
check_probe javac "$missing" 1 unavailable
check_probe java $'NOTE: Picked up JDK_JAVA_OPTIONS: -Xmx512m\n'"$missing" 1 unavailable
check_probe java "$missing"$'\nError: invalid argument' 1
check_probe javac $'Error: invalid argument\n'"$missing" 1

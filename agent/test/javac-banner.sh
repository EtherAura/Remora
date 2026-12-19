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
if [ "$#" -eq 1 ] && [ "$1" = -version ]; then
    echo 'openjdk version "21.0.6"' >&2
    exit 0
fi
exec java "$@"
EOF
cat >"$scratch/javac" <<'EOF'
#!/bin/sh
if [ "$#" -eq 1 ] && [ "$1" = -version ]; then
    mkdir -p "${0%/*}/probed" || exit 1
    echo 'javac 21.0.6 garbage'
    exit 0
fi
mkdir "${0%/*}/compile-attempted" || exit 1
exec javac "$@"
EOF
chmod +x "$scratch/java" "$scratch/javac"

if log=$("$cmake" "-DAGENT_DIR=$agent" "-DTEST_CLASSES=$scratch/classes" \
        "-DJAVA=$scratch/java" "-DJAVAC=$scratch/javac" -P "$agent/test/run.cmake" 2>&1); then
    echo "Runner accepted or skipped the malformed javac banner: $log" >&2
    exit 1
fi
if [[ -e $scratch/compile-attempted ]]; then
    echo "Runner attempted compilation after the malformed javac banner: $log" >&2
    exit 1
fi
# CMake wraps diagnostics at different columns depending on the build path.
diagnostic=$(printf '%s' "$log" | tr -s '[:space:]' ' ')
if [[ ! -d $scratch/probed || "$diagnostic " != *"No version reported by "*"/javac: javac 21.0.6 garbage "* ]]; then
    echo "Expected a javac version probe failure, got: $log" >&2
    exit 1
fi

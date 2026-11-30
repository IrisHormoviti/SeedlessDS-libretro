#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

usage() {
    cat <<'EOF'
Usage: scripts/experiment-wireless.sh <preset|mask> [--trace] [--build] [--logs]

Presets (bitmask):
  baseline     0   Exact melonDS radio timing + WEP FCS + TCP Direct LAN (default)
  adaptive_4ms 4   + 4 ms adaptive host/client overlap
  adaptive_8ms 8   + up to 8 ms adaptive host/client overlap

Direct LAN RLE compression is always on and is not part of the mask.

Flags:
  --trace    Enable bit 5 (32) deep radio register & transition telemetry
  --build    Run ./scripts/verify-wireless.sh and rebuild Release cores
  --logs     Pull and summarize live metrics from Tablet & ClamOS instead of launching
EOF
}

if [[ $# -lt 1 ]]; then
    usage
    exit 1
fi

PRESET="$1"
shift

case "$PRESET" in
    baseline)     MASK=0 ;;
    adaptive_4ms) MASK=4 ;;
    adaptive_8ms) MASK=8 ;;
    -h|--help) usage; exit 0 ;;
    *)
        if [[ "$PRESET" =~ ^(0x[0-9a-fA-F]+|[0-9]+)$ ]]; then
            MASK=$((PRESET))
        else
            echo "Unknown preset/mask: $PRESET" >&2
            usage
            exit 1
        fi
        ;;
esac

DO_BUILD=0
DO_LOGS=0
for arg in "$@"; do
    case "$arg" in
        --trace) MASK=$((MASK | 32)) ;;
        --build) DO_BUILD=1 ;;
        --logs)  DO_LOGS=1 ;;
        *) echo "Unknown flag: $arg" >&2; usage; exit 1 ;;
    esac
done

ADB_SERIAL=$(adb devices | awk 'NR>1 && $2=="device" {print $1; exit}')

# shellcheck source=scripts/clamos-host.sh
. "$ROOT/scripts/clamos-host.sh"
clamos_resolve_host
export CLAMOS_HOST CLAMOS_WIRELESS_HOST

if [[ -z "$ADB_SERIAL" ]]; then
    echo "No online ADB device found" >&2
    exit 1
fi

if [[ "$DO_LOGS" == 1 ]]; then
    exec ./scripts/verify-wireless.sh --logs
fi

echo "=== Setting wireless experiment mask: $MASK ($PRESET) ==="
adb -s "$ADB_SERIAL" shell "echo $MASK > /storage/emulated/0/RetroArch/system/seedless_wifi_exp.txt"
sshpass -p "${CLAMOS_PASSWORD:-clam}" ssh -o StrictHostKeyChecking=no -o ConnectTimeout=5 \
    root@"$CLAMOS_HOST" \
    "mkdir -p /home/.config/clam-libretro/system && echo $MASK > /home/.config/clam-libretro/system/seedless_wifi_exp.txt"

if [[ "$DO_BUILD" == 1 ]]; then
    ./scripts/verify-wireless.sh
    cmake --build build-device -j"$(nproc)"
    cmake --build build-android -j"$(nproc)"
fi

adb -s "$ADB_SERIAL" shell "input keyevent KEYCODE_WAKEUP && wm dismiss-keyguard" >/dev/null 2>&1 || true
LOCAL_WIRELESS_DIRECT=1 ANDROID_SERIAL="$ADB_SERIAL" \
    ANDROID_BUILD_DIR="$PWD/build-android" CLAMOS_PASSWORD="${CLAMOS_PASSWORD:-clam}" \
    ./scripts/deploy-local-wireless.sh

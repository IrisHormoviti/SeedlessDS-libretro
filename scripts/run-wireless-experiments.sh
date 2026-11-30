#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

MODES=("baseline" "adaptive_4ms" "adaptive_8ms")
START_INDEX=0
BASE_LOG_DIR=""
ROM_CHOICE="${ROM:-3on3}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --from)
            shift
            val="${1:-}"
            if [[ "$val" =~ ^[0-9]+$ ]]; then
                START_INDEX=$((val - 1))
            else
                for idx in "${!MODES[@]}"; do
                    if [[ "${MODES[$idx]}" == "$val" ]]; then
                        START_INDEX=$idx
                        break
                    fi
                done
            fi
            shift
            ;;
        --log-dir)
            shift
            BASE_LOG_DIR="${1:-}"
            shift
            ;;
        --rom)
            shift
            ROM_CHOICE="${1:-}"
            shift
            ;;
        *)
            echo "Unknown argument: $1" >&2
            echo "Usage: $0 [--from <1-4|mode>] [--log-dir <dir>] [--rom <3on3|mkds|nsmb|meteos>]" >&2
            exit 1
            ;;
    esac
done

case "$ROM_CHOICE" in
    3on3|hoops)
        SELECTED_ROM="Mario Hoops 3 on 3 (USA).nds"
        ;;
    mkds|kart)
        SELECTED_ROM="Mario Kart DS (USA) (En,Fr,De,Es,It).nds"
        ;;
    nsmb)
        SELECTED_ROM="New Super Mario Bros. (USA).nds"
        ;;
    meteos)
        SELECTED_ROM="Meteos (USA).nds"
        ;;
    *)
        echo "Unknown ROM: $ROM_CHOICE (expected 3on3, mkds, nsmb, or meteos)" >&2
        exit 1
        ;;
esac

export ANDROID_ROM="/storage/emulated/0/roms/nds/$SELECTED_ROM"
export CLAMOS_ROM="/home/$SELECTED_ROM"

if [[ -z "$BASE_LOG_DIR" ]]; then
    if (( START_INDEX > 0 )) && ls -d "$ROOT/logs/wireless-experiments/"* >/dev/null 2>&1; then
        BASE_LOG_DIR=$(ls -dt "$ROOT/logs/wireless-experiments/"* | head -n 1)
    else
        RUN_TS=$(date +"%Y%m%d_%H%M%S")
        BASE_LOG_DIR="$ROOT/logs/wireless-experiments/$RUN_TS"
    fi
fi
mkdir -p "$BASE_LOG_DIR"

# shellcheck source=scripts/clamos-host.sh
. "$ROOT/scripts/clamos-host.sh"
clamos_resolve_host
CLAMOS_USER=${CLAMOS_USER:-root}
CLAMOS_PASSWORD=${CLAMOS_PASSWORD:-clam}
export CLAMOS_HOST CLAMOS_WIRELESS_HOST CLAMOS_USER CLAMOS_PASSWORD

echo "========================================"
echo "Wireless Experiment Runner (with --trace)"
echo "Logs will be saved to: $BASE_LOG_DIR"
echo "Modes: ${MODES[*]}"
echo "========================================"
echo

for ((i = START_INDEX; i < ${#MODES[@]}; i++)); do
    mode="${MODES[$i]}"
    out_dir="$BASE_LOG_DIR/$mode"
    mkdir -p "$out_dir"

    echo "----------------------------------------"
    echo "[$((i + 1))/${#MODES[@]}] Starting: ./scripts/experiment-wireless.sh $mode --trace"
    echo "----------------------------------------"

    "$ROOT/scripts/experiment-wireless.sh" "$mode" --trace

    echo
    echo ">>> Test '$mode --trace' is running."
    read -n 1 -s -r -p "Press any key when done testing to fetch logs and continue..."
    echo
    echo "Fetching logs for '$mode'..."

    "$ROOT/scripts/experiment-wireless.sh" 0 --logs > "$out_dir/experiment_logs.txt" 2>&1 || true
    adb pull /storage/emulated/0/RetroArch/logs/retroarch.log "$out_dir/android_retroarch.log" >/dev/null 2>&1 || true
    sshpass -p "$CLAMOS_PASSWORD" scp -o StrictHostKeyChecking=accept-new \
        "${CLAMOS_USER}@${CLAMOS_HOST}:/tmp/clam-app-manager/last-launch-output" \
        "$out_dir/clamos_last_launch_output.log" >/dev/null 2>&1 || true

    echo "Saved logs to: $out_dir"
    ls -lh "$out_dir"
    echo
done

echo "========================================"
echo "All ${#MODES[@]} experiments completed!"
echo "Logs saved under: $BASE_LOG_DIR"
echo "========================================"
read -n 1 -s -r -p "Press any key to close..."
echo

#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
DEPLOY_SCRIPT="$ROOT/scripts/deploy-local-wireless.sh"

ROMS=(
    "Mario Hoops 3 on 3|Mario Hoops 3 on 3 (USA).nds"
    "Mario Kart DS|Mario Kart DS (USA) (En,Fr,De,Es,It).nds"
    "New Super Mario Bros.|New Super Mario Bros. (USA).nds"
    "Meteos|Meteos (USA).nds"
)

ANDROID_BUILD_DIR=${ANDROID_BUILD_DIR:-"$ROOT/build-android"}
if [[ ! -d "$ANDROID_BUILD_DIR" && -d "$ROOT/build-android-current" ]]; then
    ANDROID_BUILD_DIR="$ROOT/build-android-current"
fi
ANDROID_BUILD_CORE=${ANDROID_BUILD_CORE:-build}
CLAMOS_BUILD_CORE=${CLAMOS_BUILD_CORE:-build}
CLAMOS_BUILD_FRONTEND=${CLAMOS_BUILD_FRONTEND:-skip}

usage() {
    cat <<'EOF'
Usage: launch-local-wireless.sh [options] [rom]

Launch deployed SeedlessDS builds on ClamOS and Android tablet.

ClamOS is reached over the USB debug link when the cable is in its USB-C data
port, so control keeps working while its radio is off or hosting the local
wireless access point. Set CLAMOS_HOST to name another address.

ROM shortcuts:
  3on3, hoops    Mario Hoops 3 on 3 (USA).nds
  mkds, kart     Mario Kart DS (USA) (En,Fr,De,Es,It).nds
  nsmb           New Super Mario Bros. (USA).nds
  meteos         Meteos (USA).nds

Options:
  --build        Build both cores and force a ClamOS frontend rebuild
  -h, --help     Show this help
EOF
}

SELECTED_ROM=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --build)
            ANDROID_BUILD_CORE=build
            CLAMOS_BUILD_CORE=build
            CLAMOS_BUILD_FRONTEND=force
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        3on3|hoops|1)
            SELECTED_ROM="Mario Hoops 3 on 3 (USA).nds"
            shift
            ;;
        mkds|kart|2)
            SELECTED_ROM="Mario Kart DS (USA) (En,Fr,De,Es,It).nds"
            shift
            ;;
        nsmb|3)
            SELECTED_ROM="New Super Mario Bros. (USA).nds"
            shift
            ;;
        meteos|4)
            SELECTED_ROM="Meteos (USA).nds"
            shift
            ;;
        *)
            echo "Unknown argument: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

if [[ -z "$SELECTED_ROM" ]]; then
    echo "Select a ROM to launch on ClamOS + Tablet:"
    for i in "${!ROMS[@]}"; do
        label=${ROMS[$i]%%|*}
        printf "  %d) %s\n" "$((i + 1))" "$label"
    done
    read -rp "Choice [1-${#ROMS[@]}]: " choice
    if [[ ! "$choice" =~ ^[0-9]+$ ]] || (( choice < 1 || choice > ${#ROMS[@]} )); then
        echo "Invalid choice: $choice" >&2
        exit 1
    fi
    SELECTED_ROM=${ROMS[$((choice - 1))]#*|}
fi

export ANDROID_BUILD_DIR
export ANDROID_BUILD_CORE
export CLAMOS_BUILD_CORE
export CLAMOS_BUILD_FRONTEND
export ANDROID_ROM="/storage/emulated/0/roms/nds/$SELECTED_ROM"
export CLAMOS_ROM="/home/$SELECTED_ROM"

echo "Launching: $SELECTED_ROM"
exec "$DEPLOY_SCRIPT"

#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Build and deploy SeedlessDS to ClamOS and Android RetroArch, then launch the
same ROM on both. Android RetroArch is started as the host; ClamOS joins it.

Environment overrides:
  CLAMOS_HOST          ClamOS control address; naming it disables USB discovery
                       (default: the USB debug link, else 192.168.31.27)
  CLAMOS_WIRELESS_HOST ClamOS address the tablet sees on Wi-Fi, for the netplay
                       peer check (default: CLAMOS_HOST when named, else
                       192.168.31.27)
  CLAMOS_NO_USB        1 skips the USB debug link and uses the Wi-Fi address
  CLAMOS_USER          SSH user (default root)
  CLAMOS_ROOT          ClamOS source checkout (default ~/Projects/ClamOS)
  CLAMOS_SYSROOT       ClamOS AArch64 sysroot (default: ClamOS trixie sysroot)
  CLAMOS_FRONTEND      built clam-libretro path
  CLAMOS_BUILD_FRONTEND auto|force|skip (default auto: rebuild only if stale)
  ANDROID_BUILD_CORE build|skip (default build; skip uses the existing core artifact)
  CLAMOS_BUILD_DIR     Linux/AArch64 CMake build (default build-device)
  ANDROID_BUILD_DIR    Android/AArch64 CMake build (default build-android-current)
  ANDROID_SERIAL       adb device serial (optional)
  ANDROID_PACKAGE      RetroArch package (default com.retroarch.aarch64)
  ANDROID_FIRMWARE     DS firmware dump in RetroArch's system directory
  CLAMOS_SYSTEM_DIR    ClamOS libretro system directory
  ANDROID_ROM          device ROM path (default /storage/emulated/0/roms/nds/Mario Hoops 3 on 3 (USA).nds)
  CLAMOS_ROM           ClamOS ROM path (default /home/Mario Hoops 3 on 3 (USA).nds)
  TABLET_HOST          host address for the ClamOS client (default 192.168.31.115)
  LOCAL_WIRELESS_DIRECT 1 launches both ROMs without starting netplay and
                       without joining it; the core auto-selects direct LAN
  CLAMOS_PASSWORD      SSH password; if unset, prompt without echo

The script enables RetroArch Network Commands on UDP 55355 in its Android config.
EOF
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    usage
    exit 0
fi

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
CLAMOS_ROOT=${CLAMOS_ROOT:-"${HOME}/Projects/ClamOS"}
CLAMOS_SYSROOT=${CLAMOS_SYSROOT:-"$CLAMOS_ROOT/build/sysroot/trixie-aarch64"}
# shellcheck source=scripts/clamos-host.sh
. "$ROOT/scripts/clamos-host.sh"
clamos_resolve_host
CLAMOS_USER=${CLAMOS_USER:-root}
CLAMOS_BUILD_DIR=${CLAMOS_BUILD_DIR:-"$ROOT/build-device"}
ANDROID_BUILD_DIR=${ANDROID_BUILD_DIR:-"$ROOT/build-android-current"}
ANDROID_BUILD_CORE=${ANDROID_BUILD_CORE:-build}
CLAMOS_FRONTEND=${CLAMOS_FRONTEND:-"$CLAMOS_ROOT/output/clam-rgds-plus/target/usr/bin/clam-libretro"}
CLAMOS_BUILD_FRONTEND=${CLAMOS_BUILD_FRONTEND:-auto}
ANDROID_PACKAGE=${ANDROID_PACKAGE:-com.retroarch.aarch64}
ANDROID_FIRMWARE=${ANDROID_FIRMWARE:-/storage/emulated/0/RetroArch/system/nds_firmware.bin}
CLAMOS_SYSTEM_DIR=${CLAMOS_SYSTEM_DIR:-/home/.config/clam-libretro/system}
ANDROID_ROM=${ANDROID_ROM:-"/storage/emulated/0/roms/nds/Mario Hoops 3 on 3 (USA).nds"}
CLAMOS_ROM=${CLAMOS_ROM:-"/home/Mario Hoops 3 on 3 (USA).nds"}
TABLET_HOST=${TABLET_HOST:-192.168.31.115}
LOCAL_WIRELESS_DIRECT=${LOCAL_WIRELESS_DIRECT:-0}
REMOTE_CORE=/home/.scratch/seedlessds_libretro.so
REMOTE_FRONTEND=/home/.scratch/clam-libretro-netplay
REMOTE_CORE_STAGE=${REMOTE_CORE}.new
REMOTE_FRONTEND_STAGE=${REMOTE_FRONTEND}.new
REMOTE_FIRMWARE_STAGE=/home/.scratch/nds_firmware_modified.bin.new
ANDROID_CORE=/storage/emulated/0/Download/seedlessds_libretro.so
ANDROID_CORE_PRIVATE="/data/user/0/$ANDROID_PACKAGE/files/seedlessds-local-wireless.so"
ANDROID_CORE_PRIVATE_REL=files/seedlessds-local-wireless.so
ANDROID_FIRMWARE_LOCAL="$ANDROID_BUILD_DIR/nds_firmware_from_tablet.bin"

for tool in cmake make adb ssh sshpass scp sha256sum file strings timeout; do
    command -v "$tool" >/dev/null || { echo "Required tool missing: $tool" >&2; exit 1; }
done
[[ -d "$CLAMOS_ROOT/output/clam-rgds-plus" ]] || { echo "ClamOS Buildroot output missing: $CLAMOS_ROOT/output/clam-rgds-plus" >&2; exit 1; }

CLAMOS_PASSWORD=${CLAMOS_PASSWORD:-clam}
export SSHPASS=$CLAMOS_PASSWORD
SSH=(sshpass -e ssh -o StrictHostKeyChecking=accept-new -o ConnectTimeout=6)
SCP=(sshpass -e scp -o StrictHostKeyChecking=accept-new -o ConnectTimeout=6)
REMOTE="${CLAMOS_USER}@${CLAMOS_HOST}"

if [[ -n "${ANDROID_SERIAL:-}" ]]; then
    ADB=(adb -s "$ANDROID_SERIAL")
else
    ADB=(adb)
fi

if [[ -f "$CLAMOS_BUILD_DIR/CMakeCache.txt" ]]; then
    CACHED_CLAMOS_CC=$(sed -n 's/^CMAKE_C_COMPILER:\(FILEPATH\|STRING\)=//p' \
        "$CLAMOS_BUILD_DIR/CMakeCache.txt" | head -1)
    if [[ -n "$CACHED_CLAMOS_CC" && ! -x "$CACHED_CLAMOS_CC" ]]; then
        CROSS_CC=$(command -v aarch64-linux-gnu-gcc || true)
        CROSS_CXX=$(command -v aarch64-linux-gnu-g++ || true)
        CROSS_AR=$(command -v aarch64-linux-gnu-ar || true)
        CROSS_RANLIB=$(command -v aarch64-linux-gnu-ranlib || true)
        if [[ -z "$CROSS_CC" || -z "$CROSS_CXX" || -z "$CROSS_AR" || -z "$CROSS_RANLIB" ]]; then
            echo "Cached ClamOS compiler is missing and the system AArch64 toolchain is incomplete." >&2
            exit 1
        fi
        if [[ ! -e "$CLAMOS_SYSROOT/lib/ld-linux-aarch64.so.1" ||
              ! -e "$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu/libc.so" ]]; then
            echo "ClamOS AArch64 sysroot missing or incomplete: $CLAMOS_SYSROOT" >&2
            exit 1
        fi
        echo "The cached ClamOS compiler is missing; switching this build to the installed AArch64 GNU toolchain."
        cmake -S "$ROOT" -B "$CLAMOS_BUILD_DIR" \
            -DCMAKE_C_COMPILER="$CROSS_CC" \
            -DCMAKE_CXX_COMPILER="$CROSS_CXX" \
            -DCMAKE_ASM_COMPILER="$CROSS_CC" \
            -DCMAKE_AR="$CROSS_AR" \
            -DCMAKE_RANLIB="$CROSS_RANLIB" \
            -DCMAKE_C_COMPILER_AR="$CROSS_AR" \
            -DCMAKE_C_COMPILER_RANLIB="$CROSS_RANLIB" \
            -DCMAKE_CXX_COMPILER_AR="$CROSS_AR" \
            -DCMAKE_CXX_COMPILER_RANLIB="$CROSS_RANLIB" \
            -DCMAKE_SYSROOT="$CLAMOS_SYSROOT" \
            -DCMAKE_C_FLAGS="-I$CLAMOS_SYSROOT/usr/include/aarch64-linux-gnu" \
            -DCMAKE_CXX_FLAGS="-I$CLAMOS_SYSROOT/usr/include/aarch64-linux-gnu" \
            -DCMAKE_EXE_LINKER_FLAGS="-L$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu -L$CLAMOS_SYSROOT/lib/aarch64-linux-gnu -Wl,-rpath-link,$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,$CLAMOS_SYSROOT/lib/aarch64-linux-gnu" \
            -DCMAKE_SHARED_LINKER_FLAGS="-L$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu -L$CLAMOS_SYSROOT/lib/aarch64-linux-gnu -Wl,-rpath-link,$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,$CLAMOS_SYSROOT/lib/aarch64-linux-gnu" \
            -DCMAKE_MODULE_LINKER_FLAGS="-L$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu -L$CLAMOS_SYSROOT/lib/aarch64-linux-gnu -Wl,-rpath-link,$CLAMOS_SYSROOT/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,$CLAMOS_SYSROOT/lib/aarch64-linux-gnu" \
            -DSEEDLESS_RUST_TARGET=aarch64-unknown-linux-gnu \
            -DSEEDLESS_GLES_COMPUTE=OFF
    fi
fi

echo "Building the ClamOS AArch64 core..."
cmake --build "$CLAMOS_BUILD_DIR" --target seedlessds_libretro -j"$(nproc)"
case "$ANDROID_BUILD_CORE" in
    build)
        echo "Building the Android AArch64 core..."
        cmake --build "$ANDROID_BUILD_DIR" --target seedlessds_libretro -j"$(nproc)"
        ;;
    skip)
        echo "Using the existing Android AArch64 core artifact."
        ;;
    *) echo "ANDROID_BUILD_CORE must be build or skip" >&2; exit 1 ;;
esac
FRONTEND_NEEDS_BUILD=0
case "$CLAMOS_BUILD_FRONTEND" in
    force) FRONTEND_NEEDS_BUILD=1 ;;
    skip) ;;
    auto)
        if [[ ! -x "$CLAMOS_FRONTEND" ]] ||
           ! strings "$CLAMOS_FRONTEND" | grep -F 'joined RetroArch netplay as a packet client' >/dev/null ||
           find "$CLAMOS_ROOT/libretro" \
                \( -type d \( -name target -o -name target-buildroot \) -prune \) -o \
                \( -type f -newer "$CLAMOS_FRONTEND" -print -quit \) | grep -q .; then
            FRONTEND_NEEDS_BUILD=1
        fi
        ;;
    *) echo "CLAMOS_BUILD_FRONTEND must be auto, force, or skip" >&2; exit 1 ;;
esac
if (( FRONTEND_NEEDS_BUILD )); then
    echo "Building the ClamOS libretro frontend from its checkout..."
    make -C "$CLAMOS_ROOT/output/clam-rgds-plus" libretro-reconfigure
    make -C "$CLAMOS_ROOT/output/clam-rgds-plus" libretro
else
    echo "Using the current ClamOS libretro frontend build."
fi

CLAMOS_CORE="$CLAMOS_BUILD_DIR/seedlessds_libretro.so"
ANDROID_CORE_LOCAL="$ANDROID_BUILD_DIR/seedlessds_libretro.so"
[[ -f "$CLAMOS_FRONTEND" ]] || { echo "clam-libretro output missing: $CLAMOS_FRONTEND" >&2; exit 1; }
[[ -f "$CLAMOS_CORE" && -f "$ANDROID_CORE_LOCAL" ]] || { echo "Core build output missing" >&2; exit 1; }
file "$CLAMOS_CORE" "$ANDROID_CORE_LOCAL"

echo "Checking ClamOS SSH access..."
"${SSH[@]}" "$REMOTE" "test \"\$(id -u)\" = 0 && test -f '$CLAMOS_ROM'"
echo "Staging core and frontend on ClamOS..."
"${SSH[@]}" "$REMOTE" 'mkdir -p /home/.scratch'
"${SCP[@]}" "$CLAMOS_CORE" "$REMOTE:$REMOTE_CORE_STAGE"
"${SCP[@]}" "$CLAMOS_FRONTEND" "$REMOTE:$REMOTE_FRONTEND_STAGE"
"${SSH[@]}" "$REMOTE" "chmod 755 '$REMOTE_CORE_STAGE' '$REMOTE_FRONTEND_STAGE'"
LOCAL_CORE_HASH=$(sha256sum "$CLAMOS_CORE" | awk '{print $1}')
LOCAL_FRONT_HASH=$(sha256sum "$CLAMOS_FRONTEND" | awk '{print $1}')
REMOTE_HASHES=$("${SSH[@]}" "$REMOTE" "sha256sum '$REMOTE_CORE_STAGE' '$REMOTE_FRONTEND_STAGE'")
grep -Fq "$LOCAL_CORE_HASH" <<<"$REMOTE_HASHES" || { echo "ClamOS core hash mismatch" >&2; exit 1; }
grep -Fq "$LOCAL_FRONT_HASH" <<<"$REMOTE_HASHES" || { echo "ClamOS frontend hash mismatch" >&2; exit 1; }

echo "Waiting for Android tablet..."
"${ADB[@]}" wait-for-device
printf -v ANDROID_FIRMWARE_Q '%q' "$ANDROID_FIRMWARE"
if ! "${ADB[@]}" shell "test -f $ANDROID_FIRMWARE_Q"; then
    echo "Android DS firmware not found: $ANDROID_FIRMWARE" >&2
    exit 1
fi
echo "Reading the tablet's DS RF calibration for the ClamOS HLE..."
"${ADB[@]}" pull "$ANDROID_FIRMWARE" "$ANDROID_FIRMWARE_LOCAL" >/dev/null
[[ $(stat -c '%s' "$ANDROID_FIRMWARE_LOCAL") == 262144 ]] || {
    echo "Android DS firmware has an unexpected size" >&2
    exit 1
}
printf -v ANDROID_ROM_Q '%q' "$ANDROID_ROM"
if ! "${ADB[@]}" shell "test -f $ANDROID_ROM_Q"; then
    echo "Android ROM not found: $ANDROID_ROM" >&2
    exit 1
fi
echo "Copying the Android core directly into RetroArch's private files directory..."
printf -v ANDROID_CORE_PRIVATE_Q '%q' "$ANDROID_CORE_PRIVATE"
printf -v ANDROID_CORE_Q '%q' "$ANDROID_CORE"
printf -v ANDROID_INFO_Q '%q' "/storage/emulated/0/Download/seedlessds_libretro.info"
cat "$ANDROID_CORE_LOCAL" | "${ADB[@]}" shell -T "cat > $ANDROID_CORE_Q"
"${ADB[@]}" shell "chmod 644 $ANDROID_CORE_Q"
if [[ -f "$ROOT/seedlessds_libretro.info" ]]; then
    cat "$ROOT/seedlessds_libretro.info" | "${ADB[@]}" shell -T \
        "cat > $ANDROID_INFO_Q"
    "${ADB[@]}" shell "chmod 644 $ANDROID_INFO_Q"
fi
"${ADB[@]}" shell "run-as $ANDROID_PACKAGE test -d files"
cat "$ANDROID_CORE_LOCAL" | "${ADB[@]}" shell -T \
    "run-as $ANDROID_PACKAGE sh -c 'cat > $ANDROID_CORE_PRIVATE_REL'"
"${ADB[@]}" shell "run-as $ANDROID_PACKAGE chmod 755 $ANDROID_CORE_PRIVATE_REL"
ANDROID_CORE_HASH=$(sha256sum "$ANDROID_CORE_LOCAL" | awk '{print $1}')
ANDROID_DOWNLOAD_HASH=$("${ADB[@]}" shell "sha256sum $ANDROID_CORE_Q" | awk '{print $1}')
ANDROID_PRIVATE_HASH=$("${ADB[@]}" shell "run-as $ANDROID_PACKAGE sha256sum $ANDROID_CORE_PRIVATE_Q" | awk '{print $1}')
[[ "$ANDROID_CORE_HASH" == "$ANDROID_DOWNLOAD_HASH" ]] || {
    echo "Android Downloads core hash mismatch" >&2
    exit 1
}
[[ "$ANDROID_CORE_HASH" == "$ANDROID_PRIVATE_HASH" ]] || {
    echo "Android private core hash mismatch" >&2
    exit 1
}
echo "Android Downloads core SHA-256: $ANDROID_DOWNLOAD_HASH"
echo "Android RetroArch core SHA-256: $ANDROID_PRIVATE_HASH"

COMPONENT="$ANDROID_PACKAGE/com.retroarch.browser.retroactivity.RetroActivityFuture"
ANDROID_CFG="/storage/emulated/0/Android/data/$ANDROID_PACKAGE/files/retroarch.cfg"
printf -v ANDROID_CFG_Q '%q' "$ANDROID_CFG"
echo "Enabling RetroArch Network Commands on the tablet..."
"${ADB[@]}" shell "test -f $ANDROID_CFG_Q" || {
    echo "RetroArch config not found at $ANDROID_CFG; launch RetroArch once to create it, then rerun." >&2
    exit 1
}
"${ADB[@]}" shell "if grep -q '^network_cmd_enable[[:space:]]*=' $ANDROID_CFG_Q; then sed -i 's/^network_cmd_enable[[:space:]]*=.*/network_cmd_enable = \"true\"/' $ANDROID_CFG_Q; else printf '\\nnetwork_cmd_enable = \"true\"\\n' >> $ANDROID_CFG_Q; fi; if grep -q '^network_cmd_port[[:space:]]*=' $ANDROID_CFG_Q; then sed -i 's/^network_cmd_port[[:space:]]*=.*/network_cmd_port = \"55355\"/' $ANDROID_CFG_Q; else printf 'network_cmd_port = \"55355\"\\n' >> $ANDROID_CFG_Q; fi"
echo "Launching the tablet ROM with the private Android core, then asking RetroArch to host..."
"${ADB[@]}" shell am force-stop "$ANDROID_PACKAGE"
"${ADB[@]}" shell "am start -W -n $COMPONENT -e LIBRETRO $ANDROID_CORE_PRIVATE_Q -e ROM $ANDROID_ROM_Q"
sleep 8
if [[ "$LOCAL_WIRELESS_DIRECT" != 1 ]]; then
    # RetroArch's NCI is UDP and can accept a command without returning a reply.
    # Send the documented command and verify the actual TCP listener below.
    if ! timeout 5 "${ADB[@]}" shell "printf NETPLAY_HOST_TOGGLE | toybox nc -u -w 1 -q 1 127.0.0.1 55355"; then
        echo "Could not send RetroArch's NETPLAY_HOST_TOGGLE command. Check that Network Commands are enabled on UDP 55355." >&2
        exit 1
    fi
    for _ in {1..20}; do
        if "${ADB[@]}" shell ss -ltn 2>/dev/null | tr -d '\r' | grep -q ':55435'; then
            break
        fi
        sleep 1
    done
    "${ADB[@]}" shell ss -ltn 2>/dev/null | tr -d '\r' | grep -q ':55435' || {
        echo "RetroArch did not open TCP netplay port 55435 after the host command. Check the NCI config and ensure the ROM is running." >&2
        exit 1
    }
fi

echo "Replacing the ClamOS builds and launching through the system guest wrapper..."
printf -v REMOTE_ROM_Q '%q' "$CLAMOS_ROM"
printf -v TABLET_HOST_Q '%q' "$TABLET_HOST"
NETPLAY_ENV=""
if [[ "$LOCAL_WIRELESS_DIRECT" != 1 ]]; then
    NETPLAY_ENV="CLAM_NETPLAY_HOST=$TABLET_HOST_Q"
fi
"${SCP[@]}" "$ANDROID_FIRMWARE_LOCAL" "$REMOTE:$REMOTE_FIRMWARE_STAGE"
CLAMOS_MOUNTED_HASHES=$("${SSH[@]}" "$REMOTE" "
  set -e
  pkill -x clam-libretro || true
  pkill -x clam-guest || true
  sleep 1
  umount /home/.local/lib/libretro/seedlessds_libretro.so 2>/dev/null || true
  umount /usr/bin/clam-libretro 2>/dev/null || true
  mv -f '$REMOTE_CORE_STAGE' '$REMOTE_CORE'
  mv -f '$REMOTE_FRONTEND_STAGE' '$REMOTE_FRONTEND'
  mkdir -p '$CLAMOS_SYSTEM_DIR/User/system'
  if [ ! -f '$CLAMOS_SYSTEM_DIR/User/system/nds_firmware_modified.bin.before-tablet-calibration' ]; then
    cp '$CLAMOS_SYSTEM_DIR/User/system/nds_firmware_modified.bin' \
      '$CLAMOS_SYSTEM_DIR/User/system/nds_firmware_modified.bin.before-tablet-calibration' 2>/dev/null || true
  fi
  mv -f '$REMOTE_FIRMWARE_STAGE' '$CLAMOS_SYSTEM_DIR/User/system/nds_firmware_modified.bin'
  chmod 755 '$REMOTE_CORE' '$REMOTE_FRONTEND'
  chmod 644 '$CLAMOS_SYSTEM_DIR/User/system/nds_firmware_modified.bin'
  mount --bind '$REMOTE_CORE' /home/.local/lib/libretro/seedlessds_libretro.so
  mount --bind '$REMOTE_FRONTEND' /usr/bin/clam-libretro
  test -x /usr/bin/clam-libretro
  test -x /home/.local/lib/libretro/seedlessds_libretro.so
  sha256sum /home/.local/lib/libretro/seedlessds_libretro.so /usr/bin/clam-libretro
  sha256sum '$CLAMOS_SYSTEM_DIR/User/system/nds_firmware_modified.bin'
  nohup env CLAM_LIBRETRO_DEBUG=1 \\
    XDG_RUNTIME_DIR=/run/clam WAYLAND_DISPLAY=wayland-1 \\
    XDG_CURRENT_DESKTOP=ClamOS HOME=/home \\
    XDG_DATA_HOME=/home/.local/share XDG_CONFIG_HOME=/home/.config \\
    XDG_DATA_DIRS=/home/.local/share/clam-libretro:/usr/local/share:/usr/share \\
    CLAM_DRM_DEVICE=/dev/dri/card0 $NETPLAY_ENV \\
    SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT=0x1209/0x0001 \\
    SDL_GAMECONTROLLERCONFIG_FILE=/etc/clam/gamecontrollerdb.txt \\
    /usr/bin/clam-guest /usr/bin/clam-libretro --core seedlessds $REMOTE_ROM_Q \\
    >/tmp/seedlessds-local-wireless.log 2>&1 </dev/null &
"
)
grep -Fq "$LOCAL_CORE_HASH" <<<"$CLAMOS_MOUNTED_HASHES" || { echo "ClamOS core bind mount hash mismatch" >&2; exit 1; }
grep -Fq "$LOCAL_FRONT_HASH" <<<"$CLAMOS_MOUNTED_HASHES" || { echo "ClamOS frontend bind mount hash mismatch" >&2; exit 1; }
printf '%s\n' "$CLAMOS_MOUNTED_HASHES"

echo "Waiting for ClamOS to join Android RetroArch's TCP netplay session..."
if [[ "$LOCAL_WIRELESS_DIRECT" == 1 ]]; then
    echo "Direct LAN mode: no netplay session. Start a room on one device and join on the other."
else
PEER_ROW=
for _ in {1..30}; do
    PEER_ROW=$("${ADB[@]}" shell ss -tn state established 2>/dev/null | tr -d '\r' |
        awk -v peer="$CLAMOS_WIRELESS_HOST" '$0 ~ peer && $0 ~ /:55435([[:space:]]|$)/ { print; exit }')
    [[ -n "$PEER_ROW" ]] && break
    sleep 1
done
if [[ -n "$PEER_ROW" ]]; then
    echo "ClamOS joined the RetroArch netplay party: $PEER_ROW"
else
    LAUNCH_LOG=$("${SSH[@]}" "$REMOTE" 'cat /tmp/seedlessds-local-wireless.log 2>/dev/null || true')
    printf '%s\n' "$LAUNCH_LOG"
    echo "ClamOS did not establish a TCP netplay session with the tablet. Check the ClamOS log above and verify both devices can reach each other on port 55435." >&2
    exit 1
fi
fi
echo "ClamOS core SHA-256: $LOCAL_CORE_HASH"
echo "Android core SHA-256: $(sha256sum "$ANDROID_CORE_LOCAL" | awk '{print $1}')"

#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

echo "=== 1. Compiling and running Direct LAN, Real Wi-Fi HLE & MP timing unit tests ==="
TEST_BIN=$(mktemp /tmp/test_direct_lan.XXXXXX)
HLE_TEST_BIN=$(mktemp /tmp/test_wifi_hle.XXXXXX)
WM_HLE_TEST_BIN=$(mktemp /tmp/test_wm_hle.XXXXXX)
DLP_TEST_BIN=$(mktemp /tmp/test_dlp_client.XXXXXX)
MP_TEST_BIN=$(mktemp /tmp/test_mp_timing.XXXXXX)
trap 'rm -f "$TEST_BIN" "$HLE_TEST_BIN" "$WM_HLE_TEST_BIN" "$DLP_TEST_BIN" "$MP_TEST_BIN"' EXIT
gcc -Wall -Wextra -O2 -pthread -Ideps -Ilibretro \
    tests/test_direct_lan.c libretro/direct_lan.c -o "$TEST_BIN"
"$TEST_BIN"
gcc -Wall -Wextra -O2 -fno-strict-aliasing -Icore/include -Icore/src -Ideps \
    tests/test_wifi_hle.c core/src/memory/io_common.c -o "$HLE_TEST_BIN"
"$HLE_TEST_BIN"
gcc -Wall -Wextra -O2 -fno-strict-aliasing -Icore/include -Icore/src -Ideps \
    tests/test_wm_hle.c \
    core/src/memory/wm_hle/wm_hle_core.c \
    core/src/memory/wm_hle/wm_hle_mb.c \
    core/src/memory/wm_hle/wm_hle_wbt.c \
    core/src/memory/wm_hle/ext/wm_ext_mkds.c \
    core/src/memory/wm_hle/ext/wm_ext_default.c \
    core/src/memory/dlp_stream.c core/src/ipc.c -o "$WM_HLE_TEST_BIN"
"$WM_HLE_TEST_BIN"
gcc -Wall -Wextra -O2 -fno-strict-aliasing -Icore/include -Icore/src -Ilibretro -Ideps \
    tests/test_dlp_client.c core/src/memory/dlp_client.c core/src/memory/dlp_stream.c libretro/dlp_ui.c core/src/frontend/font_image.c -o "$DLP_TEST_BIN"
"$DLP_TEST_BIN"
gcc -Wall -Wextra -O2 tests/test_mp_timing.c -o "$MP_TEST_BIN"
"$MP_TEST_BIN"

echo "=== 2. Static wireless & build regression checks ==="
grep -Fq "kind > NDS_WIRELESS_TX_ACK" libretro/network.c || {
    echo "FAIL: libretro/network.c receive_melonds_packet must allow NDS_WIRELESS_TX_ACK" >&2
    exit 1
}
echo "PASS: receive_melonds_packet allows NDS_WIRELESS_TX_ACK"

grep -Fq "within_reply_window && single_reply" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c missing within_reply_window guard before wait = 0" >&2
    exit 1
}
echo "PASS: wifi_mp_collect_replies preserves within_reply_window guard"

grep -Fq "if (!wifi_hle_mp_busy())" core/src/core/pacer.c || {
    echo "FAIL: core/src/core/pacer.c missing !wifi_hle_mp_busy() guard on sleep_us" >&2
    exit 1
}
echo "PASS: pacer.c guards sleep_us with !wifi_hle_mp_busy()"

if grep -Fq "client_poll_until = rx_ts + WIFI_MP_REPLY_WINDOW_US" core/src/memory/io_common.c; then
    echo "FAIL: core/src/memory/io_common.c must never speculate on MP_ACK" >&2
    exit 1
fi
grep -Fq "Never speculate on an ACK" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c missing MP_ACK non-speculation rule" >&2
    exit 1
}
echo "PASS: io_common.c does not speculate on MP_ACK"

grep -Fq "if (!wifi_hle_ext.cmd_counter)" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c missing W_TXSlotCmd cmd_counter guard" >&2
    exit 1
}
echo "PASS: io_common.c preserves W_TXSlotCmd cmd_counter guard"

grep -Fq "TCP_NODELAY" libretro/direct_lan.c || {
    echo "FAIL: libretro/direct_lan.c must enable TCP_NODELAY" >&2
    exit 1
}
echo "PASS: direct_lan.c uses TCP_NODELAY"

grep -Fq "static int compression_enabled = 1;" libretro/direct_lan.c || {
    echo "FAIL: libretro/direct_lan.c must compress frames by default" >&2
    exit 1
}
echo "PASS: direct_lan.c compresses frames by default"

if grep -Fq "wifi_build_local_mp_ack" core/src/memory/io_common.c; then
    echo "FAIL: core/src/memory/io_common.c must not synthesize local MP_ACK" >&2
    exit 1
fi
echo "PASS: io_common.c has no local MP_ACK synthesis"

grep -Fq "0x4466u" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c missing WEP FCS (0x22334466)" >&2
    exit 1
}
echo "PASS: io_common.c applies WEP FCS"

grep -Fq "WIFI_REG(bus, 0x0da)" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c must read W_RXLenCrop at 0x0da" >&2
    exit 1
}
echo "PASS: io_common.c uses W_RXLenCrop (0x0da)"

grep -Fq "WIFI_REG(bus, 0x032)" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c must read W_WEPCnt at 0x032" >&2
    exit 1
}
echo "PASS: io_common.c uses W_WEPCnt (0x032)"

grep -Fq "case 0x0f0:" core/src/memory/io_common.c || {
    echo "FAIL: core/src/memory/io_common.c must handle W_USCompare0 at 0x0f0" >&2
    exit 1
}
echo "PASS: io_common.c uses W_USCompare0 (0x0f0)"

EXP_MODES=$(grep -E '^\s+(baseline|adaptive_4ms|adaptive_8ms)\)' scripts/experiment-wireless.sh | sed 's/).*//;s/^[[:space:]]*//' | tr '\n' ' ')
RUN_MODES=$(grep -E '^MODES=\(' scripts/run-wireless-experiments.sh | sed 's/MODES=(//;s/)//;s/"//g')
if [[ "${EXP_MODES% }" != "$RUN_MODES" ]]; then
    echo "FAIL: experiment-wireless.sh ($EXP_MODES) and run-wireless-experiments.sh ($RUN_MODES) modes out of sync" >&2
    exit 1
fi
echo "PASS: experiment-wireless.sh and run-wireless-experiments.sh modes in sync"

for dir in build-device build-android; do
    cache="$dir/CMakeCache.txt"
    if [[ -f "$cache" ]]; then
        grep -Fq "CMAKE_BUILD_TYPE:STRING=Release" "$cache" || {
            echo "FAIL: $cache is not Release" >&2
            exit 1
        }
        echo "PASS: $dir is CMAKE_BUILD_TYPE=Release"
    fi
done

if [[ "${1:-}" == "--logs" ]]; then
    echo "=== 3. Pulling live Android & ClamOS wireless logs ==="
    # shellcheck source=scripts/clamos-host.sh
    . "$ROOT/scripts/clamos-host.sh"
    clamos_resolve_host
    ADB_SERIAL=$(adb devices | awk 'NR>1 && $2=="device" {print $1; exit}')
    if [[ -n "$ADB_SERIAL" ]]; then
        TMP_ANDROID=$(mktemp /tmp/android_wireless.XXXXXX)
        trap 'rm -f "$TEST_BIN" "$TMP_ANDROID"' EXIT
        adb -s "$ADB_SERIAL" pull /storage/emulated/0/RetroArch/logs/retroarch.log "$TMP_ANDROID" >/dev/null
        echo "--- Android (last 3 intervals) ---"
        grep -E "direct LAN:|wifi handshake|netpacket stats|pace stats" "$TMP_ANDROID" | tail -n 12 || true
    else
        echo "WARN: no online ADB device found"
    fi
    echo "--- ClamOS (last 3 intervals) ---"
    sshpass -p "${CLAMOS_PASSWORD:-clam}" ssh -o StrictHostKeyChecking=no -o ConnectTimeout=5 \
        root@"$CLAMOS_HOST" "cat /tmp/clam-app-manager/last-launch-output" | \
        grep -E "direct LAN:|wifi handshake|netpacket stats|pace stats" | tail -n 12 || true
fi

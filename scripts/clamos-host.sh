#!/usr/bin/env bash
# Resolve how the host reaches ClamOS for the local-wireless scripts.
#
# The USB debug link is preferred when the cable is in the device's USB-C data
# port: usb-debug.sh gives the host 10.55.0.2/24 and ClamOS answers on
# 10.55.0.1. That link keeps control (SSH, deploy, log pull) usable while
# wlan0 is off or hosting the local-wireless access point, which is exactly
# when the router address stops answering.
#
# Call clamos_resolve_host after ROOT is set. It sets:
#   CLAMOS_HOST           the address SSH uses (USB when available)
#   CLAMOS_USB            1 when the USB debug link was chosen
#   CLAMOS_WIRELESS_HOST  the address the tablet sees on Wi-Fi, for peer checks
#
# Environment overrides: CLAMOS_HOST names the control link explicitly and
# disables USB discovery, CLAMOS_NO_USB=1 skips only the cable, and the
# CLAM_USB_* variables are the ones usb-debug.sh reads.

# The host-side MAC of the ClamOS USB Ethernet function, as in mtp.conf.
clamos_usb_interface() {
    local path mac
    if [[ -n "${CLAM_USB_IFACE:-}" && -e "/sys/class/net/$CLAM_USB_IFACE" ]]; then
        printf '%s\n' "$CLAM_USB_IFACE"
        return 0
    fi
    mac=$(printf '%s' "${CLAM_USB_HOST_MAC:-02:43:4c:41:4d:02}" | tr 'A-F' 'a-f')
    for path in /sys/class/net/*; do
        [[ -r "$path/address" ]] || continue
        [[ "$(cat "$path/address")" == "$mac" ]] || continue
        printf '%s\n' "${path##*/}"
        return 0
    done
    return 1
}

clamos_resolve_host() {
    local fallback=${CLAMOS_HOST_FALLBACK:-192.168.31.27}
    local explicit=${CLAMOS_HOST:-}

    CLAMOS_USB=0
    if [[ -z "$explicit" && "${CLAMOS_NO_USB:-0}" != 1 ]]; then
        local usb_debug=${CLAMOS_USB_DEBUG:-${CLAMOS_ROOT:-$HOME/Projects/ClamOS}/tools/usb-debug.sh}
        if [[ -x "$usb_debug" ]] && clamos_usb_interface >/dev/null &&
           "$usb_debug" >/dev/null 2>&1; then
            CLAMOS_HOST=${CLAM_USB_DEVICE_ADDR:-10.55.0.1}
            CLAMOS_USB=1
            echo "ClamOS control link: USB $CLAMOS_HOST" >&2
        fi
    fi
    if [[ -z "${CLAMOS_HOST:-}" ]]; then
        CLAMOS_HOST=$fallback
        echo "ClamOS control link: Wi-Fi $CLAMOS_HOST" >&2
    fi

    # The tablet still reaches ClamOS over Wi-Fi; the USB address is only the
    # host's control link and never appears as a peer on the tablet.
    if [[ -z "${CLAMOS_WIRELESS_HOST:-}" ]]; then
        if [[ -n "$explicit" ]]; then
            CLAMOS_WIRELESS_HOST=$explicit
        else
            CLAMOS_WIRELESS_HOST=$fallback
        fi
    fi
}

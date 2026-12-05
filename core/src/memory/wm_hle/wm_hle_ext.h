#ifndef SEEDLESSDS_CORE_WM_HLE_EXT_H
#define SEEDLESSDS_CORE_WM_HLE_EXT_H

#include "memory/wm_hle/wm_hle_internal.h"

/* Per-game extension hooks for non-standard NitroSDK wireless behavior.
 * Any NULL hook falls back to the generic NitroSDK HLE base behavior. */
struct wm_hle_game_ext {
    const char *name;
    int (*match_game)(uint32_t game_code);

    void (*on_reset)(wm_hle_state_t *s);
    void (*on_start_mp)(wm_hle_state_t *s, bus_t *bus);
    void (*on_end_mp)(wm_hle_state_t *s);

    /* Return 1 if the extension handled/consumed the TX/RX packet, 0 for base. */
    int (*on_tx_port_data)(wm_hle_state_t *s, bus_t *bus,
                           uint16_t port, uint16_t dst_bmp,
                           const uint8_t *payload, uint16_t send_data_size,
                           int *out_suppress_wire, int *out_pace_send);
    int (*on_rx_port_data)(wm_hle_state_t *s, bus_t *bus,
                           const pwm_wire_hdr_t *h,
                           const uint8_t *payload, uint16_t data_len);

    void (*on_tick)(wm_hle_state_t *s, bus_t *bus,
                    uint32_t sl, int is_midframe, int is_vblank);
};

extern const wm_hle_game_ext_t wm_ext_mkds;
extern const wm_hle_game_ext_t wm_ext_default;

/* Pre-session / game-registry boundary:
 * Returns 1 if game_code is verified for HLE in WM_HLE_MODE_AUTO, 0 for LLE fallback. */
int wm_hle_is_game_supported_auto(uint32_t game_code);

/* Selects the active extension for the current bus/cartridge. */
const wm_hle_game_ext_t *wm_hle_select_ext(const bus_t *bus);

#endif

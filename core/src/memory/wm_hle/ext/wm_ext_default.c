#include "memory/wm_hle/wm_hle_ext.h"
#include "cart/cart.h"

const wm_hle_game_ext_t wm_ext_default = {
    .name            = "generic",
    .match_game      = NULL,
    .on_reset        = NULL,
    .on_start_mp     = NULL,
    .on_end_mp       = NULL,
    .on_tx_port_data = NULL,
    .on_rx_port_data = NULL,
    .on_tick         = NULL,
};

/* Pre-session / game-registry boundary (WM_HLE_MODE_AUTO).
 * Only verified HLE titles are enabled automatically; others fall back to LLE. */
static const wm_hle_game_ext_t * const k_auto_extensions[] = {
    &wm_ext_mkds,
};

int wm_hle_is_game_supported_auto(uint32_t game_code) {
    for (size_t i = 0; i < sizeof(k_auto_extensions) / sizeof(k_auto_extensions[0]); i++) {
        if (k_auto_extensions[i]->match_game &&
            k_auto_extensions[i]->match_game(game_code)) {
            return 1;
        }
    }
    return 0;
}

const wm_hle_game_ext_t *wm_hle_select_ext(const bus_t *bus) {
    uint32_t code = (bus && bus->cart) ? bus->cart->game_code : 0u;
    for (size_t i = 0; i < sizeof(k_auto_extensions) / sizeof(k_auto_extensions[0]); i++) {
        if (k_auto_extensions[i]->match_game &&
            k_auto_extensions[i]->match_game(code)) {
            return k_auto_extensions[i];
        }
    }
    return &wm_ext_default;
}

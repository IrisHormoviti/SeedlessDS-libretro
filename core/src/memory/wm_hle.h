#ifndef SEEDLESS_MEMORY_WM_HLE_H
#define SEEDLESS_MEMORY_WM_HLE_H

#include <stdint.h>

typedef struct bus bus_t;

enum {
    WM_HLE_MODE_AUTO = 0,
    WM_HLE_MODE_ENABLED = 1,
    WM_HLE_MODE_DISABLED = 2,
};

void wm_hle_set_mode(int mode);
int wm_hle_get_mode(void);
void wm_hle_set_delay_frames(int frames);
int wm_hle_get_delay_frames(void);
int wm_hle_is_active(const bus_t *bus);

void wm_hle_reset(bus_t *bus);
int wm_hle_handle_pxi_send(bus_t *bus, uint32_t word);
void wm_hle_tick(bus_t *bus);

#endif

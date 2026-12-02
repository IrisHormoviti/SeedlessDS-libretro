#ifndef SEEDLESSDS_LIBRETRO_DLP_UI_H
#define SEEDLESSDS_LIBRETRO_DLP_UI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DLP_UI_SCREEN_W 256
#define DLP_UI_SCREEN_H 192

typedef struct dlp_ui_input {
    uint32_t buttons;     /* FE_* bitmask */
    int      touch_down;
    int      touch_x;     /* 0..255 on bottom screen */
    int      touch_y;     /* 0..191 on bottom screen */
    int      power_valid; /* RETRO_ENVIRONMENT_GET_DEVICE_POWER succeeded */
    int      power_percent;
    int      power_charging;
    void   (*quit)(void *user);
    void    *user;
} dlp_ui_input_t;

void dlp_ui_reset(void);
void dlp_ui_update_and_render(const dlp_ui_input_t *in,
                              uint32_t *top_fb,
                              uint32_t *bottom_fb);

#ifdef __cplusplus
}
#endif

#endif

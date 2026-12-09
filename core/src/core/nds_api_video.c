#include <stdint.h>
#include <stddef.h>
#include <string.h>
#if defined(__ARM_NEON) && !defined(__AARCH64EB__) && !defined(__ARMEB__)
#include <arm_neon.h>
#define SEEDLESS_VIDEO_NEON 1
#endif
#include "hires_runtime.h"
#include "blob_symbols.h"
#include "seedlessds/nds.h"
#include "core/nds_state.h"
#include "frontend/frontend.h"
#include "core_internals.h"
#include "mem_access.h"

#define SCREEN_WIDTH 256
#define SCREEN_HEIGHT 192
#define SCREEN_PIXELS (SCREEN_WIDTH * SCREEN_HEIGHT)
#define SCREEN_RGBA_BYTES (SCREEN_PIXELS * 4)
#define SCREEN_RGB16_BYTES (SCREEN_PIXELS * 2)
#define SCREEN_ROW_RGBA 0x400
#define SCREEN_ROW_16 0x800
#define SCREEN_ROW_32 0x1000
#define SCREEN_STEP_16 4
#define SCREEN_STEP_32 8
#define SCREEN_MODE_WIDE 2
#define PIXEL_OPAQUE 0xff000000u
#define HUD_SCALE 16.0
#define HUD_LIMIT 0xffffu
#define HUD_SHIFT 16


static uint32_t from_rgb565(uint32_t s)
{
    return ((s & 0x1fu) << 3) | ((s & 0x7e0u) << 5) | ((s & 0xf800u) << 8) | PIXEL_OPAQUE;
}

static uint32_t from_bgra(uint32_t v)
{
    return (v & 0xff00u) | (v << 16) | ((v >> 16) & 0xffu) | PIXEL_OPAQUE;
}

static void convert_bgra_row(uint8_t *dst, const uint8_t *src,
                             unsigned width, size_t src_step)
{
    unsigned x = 0;
#if defined(SEEDLESS_VIDEO_NEON)
    if (src_step == 4u) {
        for (; x + 4u <= width; x += 4u) {
            uint32x4_t pixels = vld1q_u32((const uint32_t *)(src + (size_t)x * 4u));
            uint32x4_t red = vshlq_n_u32(vandq_u32(pixels, vdupq_n_u32(0xffu)), 16);
            uint32x4_t green = vandq_u32(pixels, vdupq_n_u32(0xff00u));
            uint32x4_t blue = vandq_u32(vshrq_n_u32(pixels, 16), vdupq_n_u32(0xffu));
            uint32x4_t rgba = vorrq_u32(vorrq_u32(red, green),
                                        vorrq_u32(blue, vdupq_n_u32(PIXEL_OPAQUE)));
            vst1q_u32((uint32_t *)(dst + (size_t)x * 4u), rgba);
        }
    } else if (src_step == 8u) {
        for (; x + 4u <= width; x += 4u) {
            uint32x4x2_t pixels = vld2q_u32((const uint32_t *)(src + (size_t)x * 8u));
            uint32x4_t red = vshlq_n_u32(vandq_u32(pixels.val[0], vdupq_n_u32(0xffu)), 16);
            uint32x4_t green = vandq_u32(pixels.val[0], vdupq_n_u32(0xff00u));
            uint32x4_t blue = vandq_u32(vshrq_n_u32(pixels.val[0], 16), vdupq_n_u32(0xffu));
            uint32x4_t rgba = vorrq_u32(vorrq_u32(red, green),
                                        vorrq_u32(blue, vdupq_n_u32(PIXEL_OPAQUE)));
            vst1q_u32((uint32_t *)(dst + (size_t)x * 4u), rgba);
        }
    }
#endif
    for (; x < width; x++)
        wr32(dst + (size_t)x * 4u,
             from_bgra(rd32(src + (size_t)x * src_step)));
}

static int screens_are_16bit(const frontend_t *g)
{
    return (g->config_bits & FRONTEND_CONFIG_SCREENSHOT_SWAP_RB) != 0;
}

static int screens_are_wide(const frontend_t *g)
{
    return ((g->config_bits >> FRONTEND_CONFIG_SCREEN_MODE_SHIFT) & SCREEN_MODE_WIDE) != 0;
}

void nds_screen_buffers(nds_t *nds, const void **top, const void **bottom)
{
    (void)nds;
    *top = video_out_screen_buffer(0);
    *bottom = video_out_screen_buffer(1);
}

int nds_screens_rgba(nds_t *nds, void *top, void *bottom)
{
    frontend_t *g = FRONTEND;
    const uint8_t *s0;
    const uint8_t *s1;
    uint8_t *d0 = top;
    uint8_t *d1 = bottom;
    uint32_t x;
    uint32_t y;
    uint32_t i;

    (void)nds;

    s0 = video_out_screen_buffer(0);
    s1 = video_out_screen_buffer(1);

    if (screens_are_16bit(g)) {
        if (screens_are_wide(g)) {
            for (y = 0; y < SCREEN_HEIGHT; y++) {
                const uint8_t *a = s0 + (size_t)y * SCREEN_ROW_16;
                const uint8_t *b = s1 + (size_t)y * SCREEN_ROW_16;
                uint8_t *p = d0 + (size_t)y * SCREEN_ROW_RGBA;
                uint8_t *q = d1 + (size_t)y * SCREEN_ROW_RGBA;

                for (x = 0; x < SCREEN_WIDTH; x++) {
                    wr32(p + (size_t)x * 4, from_rgb565(rd16(a + (size_t)x * SCREEN_STEP_16)));
                    wr32(q + (size_t)x * 4, from_rgb565(rd16(b + (size_t)x * SCREEN_STEP_16)));
                }
            }
        } else {
            for (i = 0; i < SCREEN_PIXELS; i++) {
                wr32(d0 + (size_t)i * 4, from_rgb565(rd16(s0 + (size_t)i * 2)));
                wr32(d1 + (size_t)i * 4, from_rgb565(rd16(s1 + (size_t)i * 2)));
            }
        }
        return 1;
    }

    if (s0 == NULL || s1 == NULL)
        return 0;

    if (screens_are_wide(g)) {
        for (y = 0; y < SCREEN_HEIGHT; y++) {
            const uint8_t *a = s0 + (size_t)y * SCREEN_ROW_32;
            const uint8_t *b = s1 + (size_t)y * SCREEN_ROW_32;
            uint8_t *p = d0 + (size_t)y * SCREEN_ROW_RGBA;
            uint8_t *q = d1 + (size_t)y * SCREEN_ROW_RGBA;

            convert_bgra_row(p, a, SCREEN_WIDTH, SCREEN_STEP_32);
            convert_bgra_row(q, b, SCREEN_WIDTH, SCREEN_STEP_32);
        }
    } else {
        for (y = 0; y < SCREEN_HEIGHT; y++) {
            size_t row = (size_t)y * SCREEN_WIDTH * 4u;
            convert_bgra_row(d0 + row, s0 + row, SCREEN_WIDTH, 4u);
            convert_bgra_row(d1 + row, s1 + row, SCREEN_WIDTH, 4u);
        }
    }
    return 1;
}

/* Full-resolution copy for frontends that present the un-reduced page. The
 * engine composes into a scale² page; `nds_screens_rgba` reads it as if it
 * were 1×, so a caller that wants the extra detail must ask for it and must
 * also have set the internal resolution (native pages) up front. */
int nds_screens_rgba_scale(nds_t *nds, void *top, void *bottom, unsigned scale)
{
    frontend_t *g = FRONTEND;
    const uint8_t *s0;
    const uint8_t *s1;
    uint8_t *d0 = top;
    uint8_t *d1 = bottom;
    unsigned width;
    unsigned height;
    size_t row;
    unsigned y;

    if (scale <= 1u)
        return nds_screens_rgba(nds, top, bottom);
    if (screens_are_16bit(g))
        return 0;

    s0 = video_out_screen_buffer(0);
    s1 = video_out_screen_buffer(1);
    if (s0 == NULL || s1 == NULL)
        return 0;

    width = SCREEN_WIDTH * scale;
    height = SCREEN_HEIGHT * scale;
    row = (size_t)width * 4u;

    for (y = 0; y < height; y++) {
        const uint8_t *a = s0 + (size_t)y * row;
        const uint8_t *b = s1 + (size_t)y * row;
        uint8_t *p = d0 + (size_t)y * row;
        uint8_t *q = d1 + (size_t)y * row;

        convert_bgra_row(p, a, width, 4u);
        convert_bgra_row(q, b, width, 4u);
    }
    return 1;
}

/* Convert directly into a frontend-owned stacked image. Keep pitch in bytes:
 * software framebuffers may have alignment padding at the end of each row. */
int nds_screens_rgba_pitched(nds_t *nds, void *frame, size_t pitch)
{
    frontend_t *g = FRONTEND;
    const uint8_t *screens[2];
    uint8_t *out = frame;
    uint32_t x, y;

    (void)nds;
    if (!frame || pitch < (size_t)SCREEN_WIDTH * 4u)
        return 0;
    screens[0] = video_out_screen_buffer(0);
    screens[1] = video_out_screen_buffer(1);
    if (!screens[0] || !screens[1])
        return 0;

    if (screens_are_16bit(g)) {
        const size_t src_pitch = screens_are_wide(g) ? SCREEN_ROW_16 : SCREEN_WIDTH * 2u;
        const size_t src_step = screens_are_wide(g) ? SCREEN_STEP_16 : 2u;
        for (unsigned s = 0; s < 2; s++) {
            for (y = 0; y < SCREEN_HEIGHT; y++) {
                const uint8_t *src = screens[s] + (size_t)y * src_pitch;
                uint8_t *dst = out + ((size_t)s * SCREEN_HEIGHT + y) * pitch;
                for (x = 0; x < SCREEN_WIDTH; x++)
                    wr32(dst + (size_t)x * 4u,
                         from_rgb565(rd16(src + (size_t)x * src_step)));
            }
        }
        return 1;
    }

    {
        const size_t src_pitch = screens_are_wide(g) ? SCREEN_ROW_32 : SCREEN_WIDTH * 4u;
        const size_t src_step = screens_are_wide(g) ? SCREEN_STEP_32 : 4u;
        for (unsigned s = 0; s < 2; s++) {
            for (y = 0; y < SCREEN_HEIGHT; y++) {
                const uint8_t *src = screens[s] + (size_t)y * src_pitch;
                uint8_t *dst = out + ((size_t)s * SCREEN_HEIGHT + y) * pitch;
                convert_bgra_row(dst, src, SCREEN_WIDTH, src_step);
            }
        }
    }
    return 1;
}

/* The high-resolution renderer stores a contiguous 32-bit image for each
 * engine. This variant preserves that fast path while honoring frontend pitch. */
int nds_screens_rgba_scale_pitched(nds_t *nds, void *frame, size_t pitch,
                                   unsigned scale)
{
    frontend_t *g = FRONTEND;
    const uint8_t *screens[2];
    uint8_t *out = frame;
    unsigned width, height, y;
    size_t row;

    if (scale <= 1u)
        return nds_screens_rgba_pitched(nds, frame, pitch);
    if (screens_are_16bit(g) || !frame)
        return 0;
    width = SCREEN_WIDTH * scale;
    height = SCREEN_HEIGHT * scale;
    row = (size_t)width * 4u;
    if (pitch < row)
        return 0;
    screens[0] = video_out_screen_buffer(0);
    screens[1] = video_out_screen_buffer(1);
    if (!screens[0] || !screens[1])
        return 0;

    for (unsigned s = 0; s < 2; s++) {
        for (y = 0; y < height; y++) {
            const uint8_t *src = screens[s] + (size_t)y * row;
            uint8_t *dst = out + ((size_t)s * height + y) * pitch;
            convert_bgra_row(dst, src, width, 4u);
        }
    }
    return 1;
}

nds_frame_size_t nds_frame_size(nds_t *nds)
{
    nds_frame_size_t size;

    (void)nds;
    recon_native_read();
    size.scale = recon_native ? recon_scale_output() : 1u;
    size.width = SCREEN_WIDTH * size.scale;
    size.height = SCREEN_HEIGHT * size.scale;
    return size;
}

void nds_set_internal_resolution(nds_t *nds, unsigned scale)
{
    (void)nds;
    if (scale < 1u)
        scale = 1u;
    if (scale > 8u)
        scale = 8u;
    recon_set_scale(scale, scale > 1u);
}

int nds_screenshot(nds_t *nds, void *rgba, size_t size)
{
    frontend_t *g = FRONTEND;
    const uint8_t *s0;
    const uint8_t *s1;
    uint8_t *out = rgba;
    size_t i;

    (void)nds;

    if (size < (size_t)SCREEN_RGBA_BYTES * 2)
        return 0;

    s0 = video_out_screen_buffer(0);
    s1 = video_out_screen_buffer(1);

    if (screens_are_16bit(g)) {
        for (i = 0; i < SCREEN_RGB16_BYTES; i += 2) {
            wr32(out + i * 2, from_rgb565(rd16(s0 + i)));
            wr32(out + i * 2 + SCREEN_RGBA_BYTES, from_rgb565(rd16(s1 + i)));
        }
        return 1;
    }

    if (s0 == NULL || s1 == NULL)
        return 0;

    for (i = 0; i < SCREEN_RGBA_BYTES; i += 4) {
        wr32(out + i, from_bgra(rd32(s0 + i)));
        wr32(out + i + SCREEN_RGBA_BYTES, from_bgra(rd32(s1 + i)));
    }
    return 1;
}

int nds_snapshot_slot(nds_t *nds, int slot, void *top16, void *bottom16)
{
    (void)nds;
    return state_load_slot((unsigned char *)(FRONTEND->machine), (uint32_t)slot,
                                                top16, bottom16, 1);
}

int nds_snapshot_file(nds_t *nds, const char *path, void *top16, void *bottom16)
{
    (void)nds;
    return state_load_file((unsigned char *)(FRONTEND->machine), path,
                                                top16, bottom16, 1);
}

static uint32_t hud_word(float value)
{
    double scaled = (double)value * HUD_SCALE;

    if (scaled != scaled || scaled < 0.0)
        return 0;
    if (scaled >= 4294967296.0)
        return UINT32_MAX;
    return (uint32_t)scaled;
}

uint32_t nds_perf_word(nds_t *nds)
{
    frontend_t *g = FRONTEND;
    const gpu_capture_t *capture;
    uint32_t speed;
    uint32_t composed;

    (void)nds;

    if (g->frame_state != 0)
        return UINT32_MAX;

    capture = &g->machine->output.capture;
    speed = hud_word(capture->hud_fps);
    composed = hud_word(capture->hud_percent);

    if (speed > HUD_LIMIT)
        speed = HUD_LIMIT;
    if (composed > HUD_LIMIT)
        composed = HUD_LIMIT;

    return composed | (speed << HUD_SHIFT);
}

void nds_clear_screens(nds_t *nds, uint32_t texture_top, uint32_t texture_bottom)
{
    (void)nds;
    video_out_gl_clear_screens(texture_top, texture_bottom);
}

void nds_render_frame(nds_t *nds, uint32_t first, uint32_t second, int flag)
{
    (void)nds;
    video_out_upload_screen_textures(first, second, (uint32_t)(flag & 0xff));
}

void nds_draw_screen(nds_t *nds, uint32_t texture, uint32_t index)
{
    (void)nds;
    video_out_gl_draw_screen_rect4(texture, index);
}

void nds_draw_screen_ext(nds_t *nds, uint32_t texture, uint32_t index)
{
    (void)nds;
    video_out_gl_draw_screen_rect2(texture, index);
}

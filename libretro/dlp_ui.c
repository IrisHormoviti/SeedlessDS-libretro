#include "dlp_ui.h"
#include "dlp_assets.h"

#include <stdio.h>
#include <string.h>

#include "memory/dlp_client.h"
#include "frontend/font.h"

/* Button bits matching libretro.c FE_* */
#define UI_BTN_UP     (1u << 0)
#define UI_BTN_DOWN   (1u << 1)
#define UI_BTN_LEFT   (1u << 2)
#define UI_BTN_RIGHT  (1u << 3)
#define UI_BTN_A      (1u << 4)
#define UI_BTN_B      (1u << 5)
#define UI_BTN_X      (1u << 6)
#define UI_BTN_Y      (1u << 7)
#define UI_BTN_START  (1u << 10)
#define UI_BTN_SELECT (1u << 11)

#define UI_W DLP_UI_SCREEN_W
#define UI_H DLP_UI_SCREEN_H

#define COL_WHITE  0x00FFFFFFu
#define COL_BLACK  0x00000000u
#define COL_DIM    0x008C8C8Cu
#define COL_LIGHT  0x00C8C8C8u
#define COL_SELECT 0x00E6E6E6u

/* The DS firmware font in the core is a 6x10 monospaced bitmap. */
#define FONT_W 6
#define FONT_H 10

/* Top screen scene. */
#define DS_Y       84
#define DS_LEFT_X  24
#define DS_RIGHT_X 176
#define DS_LEFT_CX (DS_LEFT_X + 28)
#define DS_RIGHT_CX (DS_RIGHT_X + 28)
#define NAME_Y     (DS_Y + 60)

/* Bottom screen panel and corner badges. */
#define PANEL_X   32
#define PANEL_Y   32
#define PANEL_W   192
#define PANEL_H   128
#define BADGE     32
#define QUIT_X    0
#define QUIT_Y    (PANEL_Y + PANEL_H)
#define SIG_X     (PANEL_X + PANEL_W)
#define SIG_Y     0
#define SLOT_X    40
#define SLOT_Y    41
#define SLOT_W    176
#define SLOT_H    26
#define SLOT_GAP  2
#define SLOTS     4

#define BUBBLE_MAX_W 200
#define BUBBLE_MAX_H 56

static const dlp_image_t *const battery_icons[5] = {
    &dlp_img_battery_0, &dlp_img_battery_1, &dlp_img_battery_2,
    &dlp_img_battery_3, &dlp_img_battery_4,
};

static const dlp_image_t *const signal_icons[4] = {
    &dlp_img_signal_0, &dlp_img_signal_1, &dlp_img_signal_2, &dlp_img_signal_3,
};

/* --------------------------------------------------------------------------
 * Software drawing primitives (XRGB8888, top-left origin)
 * -------------------------------------------------------------------------- */

static void ui_fill_rect_buf(uint32_t *buf, int stride, int bw, int bh,
                             int x, int y, int w, int h, uint32_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > bw) w = bw - x;
    if (y + h > bh) h = bh - y;
    if (w <= 0 || h <= 0)
        return;
    for (int py = y; py < y + h; py++) {
        uint32_t *row = buf + (size_t)py * stride + x;
        for (int px = 0; px < w; px++)
            row[px] = col;
    }
}

static void ui_fill_rect(uint32_t *fb, int x, int y, int w, int h, uint32_t col) {
    ui_fill_rect_buf(fb, UI_W, UI_W, UI_H, x, y, w, h, col);
}

static void ui_rect_outline_buf(uint32_t *buf, int stride, int bw, int bh,
                                int x, int y, int w, int h, uint32_t col,
                                int thick) {
    for (int i = 0; i < thick; i++) {
        ui_fill_rect_buf(buf, stride, bw, bh, x + i, y + i, w - i * 2, 1, col);
        ui_fill_rect_buf(buf, stride, bw, bh, x + i, y + h - 1 - i, w - i * 2, 1, col);
        ui_fill_rect_buf(buf, stride, bw, bh, x + i, y + i, 1, h - i * 2, col);
        ui_fill_rect_buf(buf, stride, bw, bh, x + w - 1 - i, y + i, 1, h - i * 2, col);
    }
}

static void ui_rect_outline(uint32_t *fb, int x, int y, int w, int h,
                            uint32_t col, int thick) {
    ui_rect_outline_buf(fb, UI_W, UI_W, UI_H, x, y, w, h, col, thick);
}

static void ui_dotted_rect(uint32_t *fb, int x, int y, int w, int h, uint32_t col) {
    for (int i = 0; i < w; i += 2) {
        ui_fill_rect(fb, x + i, y, 1, 1, col);
        ui_fill_rect(fb, x + i, y + h - 1, 1, 1, col);
    }
    for (int i = 0; i < h; i += 2) {
        ui_fill_rect(fb, x, y + i, 1, 1, col);
        ui_fill_rect(fb, x + w - 1, y + i, 1, 1, col);
    }
}

static uint32_t ui_blend_pixel(uint32_t dst, uint32_t src, uint32_t alpha) {
    uint32_t sa = (src >> 24) & 0xFFu;
    sa = (sa * alpha) / 255u;
    if (sa == 0)
        return dst;
    uint32_t sr = (src >> 16) & 0xFFu;
    uint32_t sg = (src >> 8) & 0xFFu;
    uint32_t sb = src & 0xFFu;
    if (sa == 255u)
        return (dst & 0xFF000000u) | (sr << 16) | (sg << 8) | sb;
    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >> 8) & 0xFFu;
    uint32_t db = dst & 0xFFu;
    uint32_t inv = 255u - sa;
    uint32_t r = (sr * sa + dr * inv) / 255u;
    uint32_t g = (sg * sa + dg * inv) / 255u;
    uint32_t b = (sb * sa + db * inv) / 255u;
    return (dst & 0xFF000000u) | (r << 16) | (g << 8) | b;
}

static void ui_draw_image(uint32_t *fb, int x, int y, const dlp_image_t *img) {
    if (!img)
        return;
    for (int py = 0; py < img->height; py++) {
        int dy = y + py;
        if (dy < 0 || dy >= UI_H)
            continue;
        for (int px = 0; px < img->width; px++) {
            int dx = x + px;
            if (dx < 0 || dx >= UI_W)
                continue;
            uint32_t argb = img->palette[img->pixels[py * img->width + px]];
            if (argb >> 24)
                fb[dy * UI_W + dx] = ui_blend_pixel(fb[dy * UI_W + dx], argb, 255);
        }
    }
}

static void ui_draw_image_scaled(uint32_t *fb, int x, int y, int w, int h,
                                 const dlp_image_t *img) {
    if (!img || w <= 0 || h <= 0)
        return;
    for (int dy = 0; dy < h; dy++) {
        int sy = dy * img->height / h;
        int fy = y + dy;
        if (fy < 0 || fy >= UI_H)
            continue;
        for (int dx = 0; dx < w; dx++) {
            int sx = dx * img->width / w;
            int fx = x + dx;
            if (fx < 0 || fx >= UI_W)
                continue;
            uint32_t argb = img->palette[img->pixels[sy * img->width + sx]];
            if (argb >> 24)
                fb[fy * UI_W + fx] = ui_blend_pixel(fb[fy * UI_W + fx], argb, 255);
        }
    }
}

static uint32_t bgr555_to_xrgb8888(uint16_t c) {
    uint32_t r = ((uint32_t)(c & 0x1Fu) * 255u) / 31u;
    uint32_t g = ((uint32_t)((c >> 5) & 0x1Fu) * 255u) / 31u;
    uint32_t b = ((uint32_t)((c >> 10) & 0x1Fu) * 255u) / 31u;
    return (r << 16) | (g << 8) | b;
}

static void ui_draw_host_icon(uint32_t *fb, int x, int y, int w, int h,
                              const dlp_host_entry_t *host) {
    if (!host->has_icon) {
        ui_draw_image_scaled(fb, x, y, w, h, &dlp_img_game_placeholder);
        return;
    }
    for (int dy = 0; dy < h; dy++) {
        int sy = dy * 32 / h;
        int fy = y + dy;
        if (fy < 0 || fy >= UI_H)
            continue;
        for (int dx = 0; dx < w; dx++) {
            int sx = dx * 32 / w;
            int fx = x + dx;
            if (fx < 0 || fx >= UI_W)
                continue;
            const uint8_t *tile = host->icon_pixels + (sy / 8 * 4 + sx / 8) * 32;
            uint8_t byte = tile[(sy % 8) * 4 + ((sx % 8) >> 1)];
            uint8_t ci = (sx & 1) ? (byte >> 4) : (byte & 0x0Fu);
            if (ci == 0)
                continue;
            uint32_t col = 0xFF000000u | bgr555_to_xrgb8888(host->icon_palette[ci]);
            fb[fy * UI_W + fx] = ui_blend_pixel(fb[fy * UI_W + fx], col, 255);
        }
    }
}

/* --------------------------------------------------------------------------
 * Firmware font
 * -------------------------------------------------------------------------- */

static int ui_font_pixel(unsigned ch, int px, int py) {
    const video_out_font_image_t *font = &video_out_font_image_data;
    if (ch == '\n' || ch == '\r')
        return 0;
    if (ch != 0xB2u && (ch < 0x20u || ch > 0x7Eu))
        ch = '?';
    uint32_t row = font->glyph_row[ch & 0xFFu] + (uint32_t)py;
    if (row >= FONT_IMAGE_ROWS)
        return 0;
    return (font->rows[row] >> (15 - px)) & 1u;
}

static void ui_put_glyph_ratio(uint32_t *buf, int stride, int bw, int bh,
                               int x, int y, unsigned ch, uint32_t col,
                               int num, int den) {
    if (num < 1)
        num = 1;
    if (den < 1)
        den = 1;
    for (int py = 0; py < FONT_H; py++) {
        int gy0 = y + py * num / den;
        int gy1 = y + (py + 1) * num / den;
        if (gy1 <= gy0)
            gy1 = gy0 + 1;
        for (int px = 0; px < FONT_W; px++) {
            if (!ui_font_pixel(ch, px, py))
                continue;
            int gx0 = x + px * num / den;
            int gx1 = x + (px + 1) * num / den;
            if (gx1 <= gx0)
                gx1 = gx0 + 1;
            for (int yy = gy0; yy < gy1; yy++) {
                if (yy < 0 || yy >= bh)
                    continue;
                for (int xx = gx0; xx < gx1; xx++) {
                    if (xx < 0 || xx >= bw)
                        continue;
                    buf[yy * stride + xx] = col;
                }
            }
        }
    }
}

static void ui_put_glyph(uint32_t *buf, int stride, int bw, int bh,
                         int x, int y, unsigned ch, uint32_t col, int scale) {
    ui_put_glyph_ratio(buf, stride, bw, bh, x, y, ch, col, scale, 1);
}

static void ui_draw_text_buf(uint32_t *buf, int stride, int bw, int bh,
                             int x, int y, const char *s, uint32_t col,
                             int max_chars, int scale) {
    for (int i = 0; s[i] && (max_chars <= 0 || i < max_chars); i++)
        ui_put_glyph(buf, stride, bw, bh, x + i * FONT_W * scale, y,
                     (unsigned char)s[i], col, scale);
}

static void ui_draw_text_ratio_buf(uint32_t *buf, int stride, int bw, int bh,
                                   int x, int y, const char *s, uint32_t col,
                                   int max_chars, int num, int den) {
    int adv = FONT_W * num / den;
    for (int i = 0; s[i] && (max_chars <= 0 || i < max_chars); i++)
        ui_put_glyph_ratio(buf, stride, bw, bh, x + i * adv, y,
                           (unsigned char)s[i], col, num, den);
}

static void ui_draw_text(uint32_t *fb, int x, int y, const char *s,
                         uint32_t col, int max_chars) {
    ui_draw_text_buf(fb, UI_W, UI_W, UI_H, x, y, s, col, max_chars, 1);
}

static void ui_draw_text_scaled(uint32_t *fb, int x, int y, const char *s,
                                uint32_t col, int scale, int max_chars) {
    ui_draw_text_buf(fb, UI_W, UI_W, UI_H, x, y, s, col, max_chars, scale);
}

static void ui_draw_text_ratio(uint32_t *fb, int x, int y, const char *s,
                               uint32_t col, int num, int den, int max_chars) {
    ui_draw_text_ratio_buf(fb, UI_W, UI_W, UI_H, x, y, s, col, max_chars,
                           num, den);
}

static int ui_text_width(const char *s, int scale, int max_chars) {
    int n = 0;
    while (s[n] && (max_chars <= 0 || n < max_chars))
        n++;
    return n * FONT_W * scale;
}

static void ui_draw_text_centered(uint32_t *fb, int cx, int y, const char *s,
                                  uint32_t col, int scale, int max_chars) {
    int w = ui_text_width(s, scale, max_chars);
    ui_draw_text_scaled(fb, cx - w / 2, y, s, col, scale, max_chars);
}

static int ui_draw_wrapped_centered(uint32_t *fb, int y, const char *s,
                                    uint32_t col, int max_chars, int max_lines) {
    int line = 0;
    const char *p = s;
    while (*p && line < max_lines) {
        const char *end = p;
        const char *last_space = NULL;
        int n = 0;
        while (*end && *end != '\n' && n < max_chars) {
            if (*end == ' ')
                last_space = end;
            end++;
            n++;
        }
        if (*end && *end != '\n' && last_space && last_space > p) {
            end = last_space;
            n = (int)(end - p);
        }
        char buf[64];
        if (n > (int)sizeof(buf) - 1)
            n = (int)sizeof(buf) - 1;
        memcpy(buf, p, (size_t)n);
        buf[n] = '\0';
        ui_draw_text_centered(fb, UI_W / 2, y + line * 12, buf, col, 1, 0);
        line++;
        p = end;
        if (*p == '\n' || *p == ' ')
            p++;
    }
    return line;
}

static void utf16_to_ascii(const uint16_t *src, int src_len, char *dst, int dst_cap) {
    int o = 0;
    if (dst_cap <= 0)
        return;
    for (int i = 0; i < src_len && src[i] != 0 && o < dst_cap - 1; i++) {
        uint16_t ch = src[i];
        if (ch >= 0x20 && ch <= 0x7E)
            dst[o++] = (char)ch;
        else if (ch == '\n' || ch == '\r')
            dst[o++] = '\n';
        else
            dst[o++] = '?';
    }
    dst[o] = '\0';
}

/* --------------------------------------------------------------------------
 * Screen decoration
 * -------------------------------------------------------------------------- */

static void ui_apply_scanlines(uint32_t *fb) {
    for (int y = 1; y < UI_H; y += 2) {
        uint32_t *row = fb + y * UI_W;
        for (int x = 0; x < UI_W; x++) {
            uint32_t c = row[x];
            uint32_t r = ((c >> 16) & 0xFFu) * 244u / 256u;
            uint32_t g = ((c >> 8) & 0xFFu) * 244u / 256u;
            uint32_t b = (c & 0xFFu) * 244u / 256u;
            row[x] = (c & 0xFF000000u) | (r << 16) | (g << 8) | b;
        }
    }
}

/* Four-step DS search indicator: a dot followed by three growing bars. */
static void ui_draw_signal_lines(uint32_t *fb, int step, int reverse) {
    static const int heights[4] = {4, 10, 16, 22};
    const int base_y = DS_Y + 28 + heights[3] / 2;
    const int pitch = 9;
    const int width = 4;
    const int group_w = 3 * pitch + width;
    const int x0 = (UI_W - group_w) / 2;
    for (int p = 0; p < 4; p++) {
        int shape = reverse ? 3 - p : p;
        ui_fill_rect(fb, x0 + p * pitch, base_y - heights[shape], width,
                     heights[shape], shape <= step ? COL_BLACK : COL_LIGHT);
    }
}

static int ui_battery_level(const dlp_ui_input_t *in) {
    if (!in->power_valid || in->power_percent < 0)
        return 4;
    int p = in->power_percent;
    if (p <= 5)
        return 0;
    if (p <= 25)
        return 1;
    if (p <= 50)
        return 2;
    if (p <= 75)
        return 3;
    return 4;
}

static void ui_draw_battery(uint32_t *fb, const dlp_ui_input_t *in) {
    int level = ui_battery_level(in);
    ui_draw_image(fb, 226, 6, battery_icons[level]);
    if (in->power_valid && in->power_charging)
        ui_draw_image(fb, 216, 5, &dlp_img_battery_bolt);
}

static int ui_signal_bars(const dlp_status_t *st, int host_n) {
    if (host_n > 0)
        return 3;
    if (st->state == DLP_STATE_ERROR)
        return 0;
    if (st->state == DLP_STATE_CONNECTING || st->state == DLP_STATE_REQUESTING)
        return 2;
    return 1;
}

/* --------------------------------------------------------------------------
 * Speech bubble
 * -------------------------------------------------------------------------- */

static uint32_t bubble_px[BUBBLE_MAX_W * BUBBLE_MAX_H];

static int ui_split_lines(const char *text, const char **lines, int *lens,
                          int max_lines) {
    int n = 0;
    const char *p = text ? text : "";
    while (n < max_lines && *p) {
        const char *nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' '))
            len--;
        lines[n] = p;
        lens[n] = len;
        n++;
        if (!nl)
            break;
        p = nl + 1;
    }
    if (n == 0) {
        lines[0] = "";
        lens[0] = 0;
        n = 1;
    }
    return n;
}

static void ui_render_bubble(const char *text, int *out_w, int *out_h) {
    const char *lines[3];
    int lens[3];
    int n = ui_split_lines(text, lines, lens, 3);
    int max_len = 0;
    for (int i = 0; i < n; i++)
        if (lens[i] > max_len)
            max_len = lens[i];
    if (max_len > 30)
        max_len = 30;

    int w = max_len * FONT_W + 16;
    if (w < 72)
        w = 72;
    if (w > BUBBLE_MAX_W)
        w = BUBBLE_MAX_W;
    int h = n * FONT_H + 14;

    ui_fill_rect_buf(bubble_px, BUBBLE_MAX_W, w, h, 0, 0, w, h, 0x00000000u);
    ui_fill_rect_buf(bubble_px, BUBBLE_MAX_W, w, h, 0, 0, w, h, 0xFF000000u);
    ui_fill_rect_buf(bubble_px, BUBBLE_MAX_W, w, h, 2, 2, w - 4, h - 4, 0xFFFFFFFFu);
    ui_rect_outline_buf(bubble_px, BUBBLE_MAX_W, w, h, 3, 3, w - 6, h - 6,
                        0xFFB0B0B0u, 1);

    int max_chars = (w - 16) / FONT_W;
    for (int i = 0; i < n; i++)
        ui_draw_text_buf(bubble_px, BUBBLE_MAX_W, w, h, 8, 7 + i * FONT_H,
                         lines[i], 0xFF000000u, max_chars, 1);

    *out_w = w;
    *out_h = h;
}

static void ui_draw_tail(uint32_t *fb, int x0, int y0, int x1, int y1,
                         uint32_t alpha) {
    int height = y1 - y0;
    if (height <= 0)
        return;
    for (int y = y0; y <= y1; y++) {
        int t100 = (y - y0) * 100 / height;
        int cx = x0 + (x1 - x0) * t100 / 100;
        int span = (3 * (100 - t100) + 50) / 100;
        if (span < 1)
            span = 1;
        for (int x = cx - span; x <= cx + span; x++)
            if (x >= 0 && x < UI_W && y >= 0 && y < UI_H)
                fb[y * UI_W + x] = ui_blend_pixel(fb[y * UI_W + x],
                                                  0xFF000000u, alpha);
    }
}

static void ui_draw_bubble(uint32_t *fb, const char *text, int side,
                           float t, int dx, int dy) {
    if (!text || !text[0])
        return;
    int w, h;
    ui_render_bubble(text, &w, &h);

    int anchor_x = dx;
    int anchor_y = dy;
    int fx = anchor_x - w / 2;
    if (fx < 4)
        fx = 4;
    if (fx + w > UI_W - 4)
        fx = UI_W - 4 - w;
    int fy = anchor_y - 8 - h;
    if (fy < 28)
        fy = 28;

    float ease = 1.0f - (1.0f - t) * (1.0f - t);
    float s = 0.35f + 0.65f * ease;
    int sw = (int)(w * s);
    int sh = (int)(h * s);
    if (sw < 1)
        sw = 1;
    if (sh < 1)
        sh = 1;
    int sx = anchor_x + (int)((fx - anchor_x) * s);
    int sy = anchor_y + (int)((fy - anchor_y) * s);

    uint32_t alpha = (uint32_t)(ease * 255.0f);
    if (alpha == 0)
        return;

    int base_x = side ? sx + sw * 3 / 4 : sx + sw / 4;
    ui_draw_tail(fb, base_x, sy + sh, anchor_x, anchor_y, alpha);

    for (int py = 0; py < sh; py++) {
        int by = py * h / sh;
        int fy2 = sy + py;
        if (fy2 < 0 || fy2 >= UI_H)
            continue;
        for (int px = 0; px < sw; px++) {
            int bx = px * w / sw;
            int fx2 = sx + px;
            if (fx2 < 0 || fx2 >= UI_W)
                continue;
            uint32_t src = bubble_px[by * BUBBLE_MAX_W + bx];
            if (!(src >> 24))
                continue;
            fb[fy2 * UI_W + fx2] = ui_blend_pixel(fb[fy2 * UI_W + fx2],
                                                  src, alpha);
        }
    }
}

/* --------------------------------------------------------------------------
 * DS Download Play UI state and rendering
 * -------------------------------------------------------------------------- */

static struct {
    uint32_t prev_buttons;
    int      prev_touch;
    int      selected_slot;
    int      scroll_offset;
    unsigned frame;
    int      bubble_side;
    int      bubble_key;
    float    bubble_t;
} ui;

void dlp_ui_reset(void) {
    memset(&ui, 0, sizeof(ui));
    ui.bubble_side = -1;
    ui.bubble_key = -1;
}

static void ui_spinner(uint32_t *fb, int cx, int cy) {
    static const int ox[8] = {-1, 0, 1, 1, 1, 0, -1, -1};
    static const int oy[8] = {-1, -1, -1, 0, 1, 1, 1, 0};
    static const uint32_t shade[4] = {
        COL_BLACK, 0x00303030u, 0x00686868u, 0x00949494u
    };
    int phase = (int)((ui.frame / 4) % 8);

    ui_fill_rect(fb, cx - 2, cy - 2, 4, 4, COL_BLACK);
    for (int i = 0; i < 8; i++) {
        int age = (phase - i + 8) % 8;
        uint32_t col;
        if (age == 0)
            col = shade[0];
        else if (age == 1)
            col = shade[1];
        else if (age == 2)
            col = shade[2];
        else if (age == 3)
            col = shade[3];
        else
            col = COL_LIGHT;
        ui_fill_rect(fb, cx + ox[i] * 8 - 2, cy + oy[i] * 8 - 2,
                     4, 4, col);
    }
}

static void ui_draw_slot(uint32_t *fb, int y, int slot_selected,
                         const dlp_host_entry_t *host) {
    ui_fill_rect(fb, SLOT_X, y, SLOT_W, SLOT_H,
                 slot_selected ? COL_SELECT : COL_WHITE);
    ui_rect_outline(fb, SLOT_X, y, SLOT_W, SLOT_H,
                    slot_selected ? COL_BLACK : COL_LIGHT, slot_selected ? 2 : 1);

    int ix = SLOT_X + 3;
    int iy = y + 2;
    ui_fill_rect(fb, ix, iy, 22, 22, COL_WHITE);
    ui_rect_outline(fb, ix, iy, 22, 22, COL_LIGHT, 1);
    ui_draw_host_icon(fb, ix + 2, iy + 2, 18, 18, host);

    char title[64];
    char player[32];
    utf16_to_ascii(host->game_name, DLP_GAME_NAME_LEN, title, sizeof(title));
    utf16_to_ascii(host->parent_name, DLP_USER_NAME_LEN, player, sizeof(player));
    if (!player[0])
        snprintf(player, sizeof(player), "Host");

    int text_x = SLOT_X + 27;
    int title_chars = (SLOT_W - 52) / FONT_W;
    ui_draw_text(fb, text_x, y + 3, title, COL_BLACK, title_chars);
    ui_draw_text(fb, text_x, y + 14, player, COL_DIM, 16);

    int ux = SLOT_X + SLOT_W - 25;
    int uy = y + 2;
    ui_fill_rect(fb, ux, uy, 22, 22, COL_WHITE);
    ui_rect_outline(fb, ux, uy, 22, 22,
                    slot_selected ? COL_BLACK : COL_LIGHT, 1);
    ui_draw_image(fb, ux + 6, uy + 1, &dlp_img_user);

    char count[8];
    snprintf(count, sizeof(count), "%u/%u",
             host->now_players, host->max_players ? host->max_players : 8);
    int cw = ui_text_width(count, 1, 0);
    ui_draw_text(fb, ux + (22 - cw) / 2, uy + 12, count, COL_BLACK, 0);
}

void dlp_ui_update_and_render(const dlp_ui_input_t *in,
                              uint32_t *top_fb,
                              uint32_t *bottom_fb) {
    dlp_status_t st;
    dlp_client_get_status(&st);

    int host_indices[DLP_MAX_HOSTS];
    int host_n = 0;
    dlp_host_entry_t tmp;
    for (int i = 0; i < DLP_MAX_HOSTS; i++) {
        if (dlp_client_get_host(i, &tmp))
            host_indices[host_n++] = i;
    }

    if (host_n == 0) {
        ui.selected_slot = 0;
        ui.scroll_offset = 0;
    } else if (ui.selected_slot >= host_n) {
        ui.selected_slot = host_n - 1;
    }

    uint32_t pressed = in->buttons & ~ui.prev_buttons;
    int tap = in->touch_down && !ui.prev_touch;
    ui.prev_buttons = in->buttons;
    ui.prev_touch = in->touch_down;

    int busy = (st.state == DLP_STATE_CONNECTING ||
                st.state == DLP_STATE_REQUESTING ||
                st.state == DLP_STATE_DOWNLOADING ||
                st.state == DLP_STATE_BOOT_READY);

    int quit_touch = tap && in->touch_x >= QUIT_X &&
                     in->touch_x < QUIT_X + BADGE &&
                     in->touch_y >= QUIT_Y &&
                     in->touch_y < QUIT_Y + BADGE;

    if ((pressed & UI_BTN_B) || quit_touch) {
        if (in->quit)
            in->quit(in->user);
    } else if (!busy) {
        int slot_tapped = -1;
        if (tap) {
            for (int r = 0; r < SLOTS; r++) {
                int ry = SLOT_Y + r * (SLOT_H + SLOT_GAP);
                if (in->touch_x >= SLOT_X && in->touch_x < SLOT_X + SLOT_W &&
                    in->touch_y >= ry && in->touch_y < ry + SLOT_H) {
                    slot_tapped = ui.scroll_offset + r;
                    break;
                }
            }
        }

        if ((pressed & UI_BTN_DOWN) && host_n > 0) {
            ui.selected_slot = (ui.selected_slot + 1) % host_n;
        } else if ((pressed & UI_BTN_UP) && host_n > 0) {
            ui.selected_slot = (ui.selected_slot + host_n - 1) % host_n;
        }

        if (slot_tapped >= 0 && slot_tapped < host_n) {
            if (ui.selected_slot == slot_tapped)
                dlp_client_join(host_indices[slot_tapped]);
            else
                ui.selected_slot = slot_tapped;
        } else if (tap &&
                   in->touch_x >= PANEL_X && in->touch_x < PANEL_X + PANEL_W &&
                   in->touch_y >= PANEL_Y && in->touch_y < PANEL_Y + PANEL_H &&
                   host_n == 0) {
            dlp_client_start_scan();
        }

        if ((pressed & (UI_BTN_X | UI_BTN_SELECT)) ||
            (host_n == 0 && (pressed & (UI_BTN_A | UI_BTN_START)))) {
            dlp_client_start_scan();
        }
        if ((pressed & (UI_BTN_A | UI_BTN_START)) && host_n > 0)
            dlp_client_join(host_indices[ui.selected_slot]);
    }

    if (ui.selected_slot < ui.scroll_offset)
        ui.scroll_offset = ui.selected_slot;
    if (ui.selected_slot >= ui.scroll_offset + SLOTS)
        ui.scroll_offset = ui.selected_slot - SLOTS + 1;
    if (host_n <= SLOTS)
        ui.scroll_offset = 0;
    else if (ui.scroll_offset > host_n - SLOTS)
        ui.scroll_offset = host_n - SLOTS;

    /* Local profile and the selected host. */
    char local_name[32] = "Player";
    char personal[128] = "";
    {
        uint16_t buf[DLP_MESSAGE_LEN];
        size_t len = 0;
        if (dlp_client_get_local_name(buf, DLP_USER_NAME_LEN, &len))
            utf16_to_ascii(buf, (int)len, local_name, sizeof(local_name));
        len = 0;
        if (dlp_client_get_local_message(buf, DLP_MESSAGE_LEN, &len))
            utf16_to_ascii(buf, (int)len, personal, sizeof(personal));
    }

    dlp_host_entry_t sel;
    int have_sel = host_n > 0 &&
                   dlp_client_get_host(host_indices[ui.selected_slot], &sel);
    char host_name[32] = "";
    char description[160] = "";
    if (have_sel) {
        utf16_to_ascii(sel.parent_name, DLP_USER_NAME_LEN,
                       host_name, sizeof(host_name));
        if (!host_name[0])
            snprintf(host_name, sizeof(host_name), "Host");
        utf16_to_ascii(sel.game_intro, DLP_GAME_INTRO_LEN,
                       description, sizeof(description));
        if (!description[0])
            utf16_to_ascii(sel.game_name, DLP_GAME_NAME_LEN,
                           description, sizeof(description));
    }

    int bubble_side = have_sel ? 1 : 0;
    int bubble_key = have_sel ? host_indices[ui.selected_slot] + 1 : 0;
    if (ui.bubble_side != bubble_side || ui.bubble_key != bubble_key) {
        ui.bubble_side = bubble_side;
        ui.bubble_key = bubble_key;
        ui.bubble_t = 0.0f;
    } else if (ui.bubble_t < 1.0f) {
        ui.bubble_t += 1.0f / 15.0f;
        if (ui.bubble_t > 1.0f)
            ui.bubble_t = 1.0f;
    }
    const char *bubble_text = have_sel ? description : personal;

    int bars = ui_signal_bars(&st, host_n);
    int sig_step = (int)((ui.frame / 24) & 3u);
    int sig_reverse = (st.state == DLP_STATE_DOWNLOADING ||
                       st.state == DLP_STATE_BOOT_READY);

    /* ------------------------------- Top screen ------------------------------- */
    ui_fill_rect(top_fb, 0, 0, UI_W, UI_H, COL_WHITE);
    ui_draw_text_ratio(top_fb, 8, 4, "DS\xB2 Download Play", COL_BLACK, 3, 2, 0);
    ui_draw_battery(top_fb, in);
    ui_draw_signal_lines(top_fb, sig_step, sig_reverse);

    ui_draw_image(top_fb, DS_LEFT_X, DS_Y, &dlp_img_ds_current);
    ui_draw_image(top_fb, DS_RIGHT_X, DS_Y,
                  have_sel ? &dlp_img_ds_host : &dlp_img_ds_empty);

    ui_draw_text_centered(top_fb, DS_LEFT_CX, NAME_Y, local_name,
                          COL_BLACK, 1, 10);
    if (have_sel)
        ui_draw_text_centered(top_fb, DS_RIGHT_CX, NAME_Y, host_name,
                              COL_BLACK, 1, 10);

    ui_draw_bubble(top_fb, bubble_text, bubble_side, ui.bubble_t,
                   bubble_side ? DS_RIGHT_CX : DS_LEFT_CX, DS_Y);
    ui_apply_scanlines(top_fb);

    /* ----------------------------- Bottom screen ----------------------------- */
    ui_fill_rect(bottom_fb, 0, 0, UI_W, UI_H, COL_WHITE);
    ui_fill_rect(bottom_fb, PANEL_X, PANEL_Y, PANEL_W, PANEL_H, COL_WHITE);
    ui_rect_outline(bottom_fb, PANEL_X, PANEL_Y, PANEL_W, PANEL_H, COL_BLACK, 2);
    ui_rect_outline(bottom_fb, PANEL_X + 3, PANEL_Y + 3,
                    PANEL_W - 6, PANEL_H - 6, COL_LIGHT, 1);

    if (busy) {
        if (st.total_blocks > 0) {
            ui_draw_wrapped_centered(bottom_fb, 48, st.status_text,
                                     COL_BLACK, 30, 2);
            int bx = 56, by = 84, bw = 144, bh = 14;
            ui_fill_rect(bottom_fb, bx, by, bw, bh, COL_WHITE);
            ui_rect_outline(bottom_fb, bx, by, bw, bh, COL_BLACK, 2);
            unsigned pct = (unsigned)((st.got_blocks * 100u) /
                                      (st.total_blocks ? st.total_blocks : 1));
            int fw = (int)(((uint32_t)(bw - 6) * st.got_blocks) /
                           (st.total_blocks ? st.total_blocks : 1));
            if (fw > bw - 6)
                fw = bw - 6;
            if (fw > 0)
                ui_fill_rect(bottom_fb, bx + 3, by + 3, fw, bh - 6, COL_BLACK);
            char pbuf[48];
            snprintf(pbuf, sizeof(pbuf), "%u%%  (%u/%u)",
                     pct, st.got_blocks, st.total_blocks);
            ui_draw_text_centered(bottom_fb, UI_W / 2, 106, pbuf,
                                  COL_BLACK, 1, 0);
        } else {
            ui_spinner(bottom_fb, UI_W / 2, 96);
            ui_draw_wrapped_centered(bottom_fb, 124, st.status_text,
                                     COL_BLACK, 30, 2);
        }
    } else if (host_n == 0) {
        if (st.state == DLP_STATE_ERROR) {
            ui_draw_wrapped_centered(bottom_fb, 78, st.status_text,
                                     COL_BLACK, 30, 2);
            ui_draw_text_centered(bottom_fb, UI_W / 2, 110,
                                  "Tap to scan again", COL_DIM, 1, 0);
        } else {
            ui_spinner(bottom_fb, UI_W / 2, 96);
            ui_draw_text_centered(bottom_fb, UI_W / 2, 122,
                                  "Looking for connected", COL_BLACK, 1, 0);
            ui_draw_text_centered(bottom_fb, UI_W / 2, 134,
                                  "download play hosts...", COL_BLACK, 1, 0);
        }
    } else {
        for (int r = 0; r < SLOTS; r++) {
            int slot = ui.scroll_offset + r;
            int ry = SLOT_Y + r * (SLOT_H + SLOT_GAP);
            if (slot < host_n) {
                dlp_host_entry_t h;
                if (dlp_client_get_host(host_indices[slot], &h))
                    ui_draw_slot(bottom_fb, ry, slot == ui.selected_slot, &h);
            } else {
                ui_dotted_rect(bottom_fb, SLOT_X, ry, SLOT_W, SLOT_H, COL_DIM);
            }
        }
    }

    /* Corner badges sit in the screen corners. Their outer edges are the
     * screen edges, and their inner corners meet the games panel corners. */
    ui_fill_rect(bottom_fb, QUIT_X, QUIT_Y, BADGE, BADGE, COL_WHITE);
    ui_rect_outline(bottom_fb, QUIT_X, QUIT_Y, BADGE, BADGE, COL_BLACK, 2);
    ui_draw_image(bottom_fb, QUIT_X + (BADGE - 14) / 2, QUIT_Y + 4,
                  &dlp_img_button_b);
    ui_draw_text_centered(bottom_fb, QUIT_X + BADGE / 2, QUIT_Y + 19,
                          "Quit", COL_BLACK, 1, 0);

    ui_fill_rect(bottom_fb, SIG_X, SIG_Y, BADGE, BADGE, COL_WHITE);
    ui_rect_outline(bottom_fb, SIG_X, SIG_Y, BADGE, BADGE, COL_BLACK, 2);
    ui_draw_image(bottom_fb, SIG_X + (BADGE - 16) / 2, SIG_Y + (BADGE - 16) / 2,
                  signal_icons[bars]);

    ui_apply_scanlines(bottom_fb);
    ui.frame++;
}

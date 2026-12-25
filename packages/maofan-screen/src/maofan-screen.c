/*
 * maofan-screen — Native ultra-lightweight framebuffer display daemon
 * for GL.iNet GL-VB7200BE (1.47" 172x320 RGB565 ST7789P3 + CST353X touch).
 *
 * Zero runtime dependencies beyond libc & libm (~80 KB static binary, <2 MB RSS).
 * Shares MaoFan's live data files (/tmp/maofan-*.json) and kernel sysfs.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif

#include "assets.h"

#define SCR_W 172
#define SCR_H 320
#define HIST_LEN 24
#define NUM_PAGES 4

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Backlight paths on GL-VB7200BE */
#define BL_BRIGHTNESS_PATH "/sys/class/backlight/backlight/brightness"
#define BL_POWER_PATH      "/sys/class/backlight/backlight/bl_power"
#define BL_MAX_PATH        "/sys/class/backlight/backlight/max_brightness"

/* =========================================================================
 * Color & RGB565 Framebuffer Primitives
 * ========================================================================= */

typedef struct {
    uint8_t r, g, b;
} rgb_t;

static inline rgb_t RGB(uint8_t r, uint8_t g, uint8_t b) {
    rgb_t c = { r, g, b };
    return c;
}

static inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline void unpack565(uint16_t p, uint8_t *r, uint8_t *g, uint8_t *b) {
    *r = (uint8_t)(((p >> 11) & 0x1Fu) * 255u / 31u);
    *g = (uint8_t)(((p >> 5) & 0x3Fu) * 255u / 63u);
    *b = (uint8_t)((p & 0x1Fu) * 255u / 31u);
}

static uint16_t g_fb[SCR_W * SCR_H];

static inline void fb_clear(rgb_t c) {
    uint16_t p = pack565(c.r, c.g, c.b);
    for (int i = 0; i < SCR_W * SCR_H; i++) g_fb[i] = p;
}

static inline void blend_px(int x, int y, rgb_t c, uint8_t a) {
    if ((unsigned)x >= SCR_W || (unsigned)y >= SCR_H || a == 0) return;
    int idx = y * SCR_W + x;
    if (a == 255) {
        g_fb[idx] = pack565(c.r, c.g, c.b);
        return;
    }
    uint8_t br, bg, bb;
    unpack565(g_fb[idx], &br, &bg, &bb);
    uint32_t inv = 255u - a;
    uint8_t r = (uint8_t)((c.r * (uint32_t)a + br * inv + 127u) / 255u);
    uint8_t g = (uint8_t)((c.g * (uint32_t)a + bg * inv + 127u) / 255u);
    uint8_t b = (uint8_t)((c.b * (uint32_t)a + bb * inv + 127u) / 255u);
    g_fb[idx] = pack565(r, g, b);
}

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline rgb_t lerp_rgb(rgb_t a, rgb_t b, float t) {
    t = clampf(t, 0.0f, 1.0f);
    return RGB(
        (uint8_t)(a.r + (b.r - a.r) * t + 0.5f),
        (uint8_t)(a.g + (b.g - a.g) * t + 0.5f),
        (uint8_t)(a.b + (b.b - a.b) * t + 0.5f)
    );
}

/* Signed distance to rounded rectangle centered at (cx, cy) with half-extents (hx, hy) */
static inline float sdf_rrect(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = fabsf(px - cx) - (hx - r);
    float qy = fabsf(py - cy) - (hy - r);
    float mx = qx > 0.0f ? qx : 0.0f;
    float my = qy > 0.0f ? qy : 0.0f;
    float outside = sqrtf(mx * mx + my * my);
    float inside = (qx > qy ? qx : qy);
    if (inside > 0.0f) inside = 0.0f;
    return outside + inside - r;
}

static void draw_rrect_grad(int x, int y, int w, int h, float r,
                            rgb_t top_c, rgb_t bot_c,
                            bool has_border, rgb_t border_c, uint8_t border_a) {
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hx = w * 0.5f;
    float hy = h * 0.5f;
    int x0 = x - 1 < 0 ? 0 : x - 1;
    int y0 = y - 1 < 0 ? 0 : y - 1;
    int x1 = x + w + 1 > SCR_W ? SCR_W : x + w + 1;
    int y1 = y + h + 1 > SCR_H ? SCR_H : y + h + 1;

    for (int py = y0; py < y1; py++) {
        float ty = h > 1 ? (float)(py - y) / (float)(h - 1) : 0.0f;
        rgb_t fill_c = lerp_rgb(top_c, bot_c, ty);
        for (int px = x0; px < x1; px++) {
            float d = sdf_rrect(px + 0.5f, py + 0.5f, cx, cy, hx, hy, r);
            if (d < 0.7f) {
                float cov = clampf(0.5f - d, 0.0f, 1.0f);
                blend_px(px, py, fill_c, (uint8_t)(cov * 255.0f + 0.5f));
                if (has_border && d > -1.7f) {
                    /* 1px anti-aliased inner border */
                    float b_in = clampf(d + 1.5f, 0.0f, 1.0f);
                    float b_out = clampf(0.5f - d, 0.0f, 1.0f);
                    float ba = b_in * b_out * (border_a / 255.0f);
                    if (ba > 0.01f) {
                        blend_px(px, py, border_c, (uint8_t)(ba * 255.0f + 0.5f));
                    }
                }
            }
        }
    }
}

static void draw_rrect(int x, int y, int w, int h, float r,
                       rgb_t fill_c, bool has_border, rgb_t border_c) {
    draw_rrect_grad(x, y, w, h, r, fill_c, fill_c, has_border, border_c, 255);
}

/* Rounded card with soft radial glow from top-center (for Page 1 NAT hero & Page 3 cat badge) */
static void draw_rrect_glow(int x, int y, int w, int h, float r,
                            rgb_t base_c, rgb_t glow_c, float glow_strength,
                            float gx, float gy, float gr,
                            rgb_t border_c, uint8_t border_a) {
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hx = w * 0.5f;
    float hy = h * 0.5f;
    int x0 = x - 1 < 0 ? 0 : x - 1;
    int y0 = y - 1 < 0 ? 0 : y - 1;
    int x1 = x + w + 1 > SCR_W ? SCR_W : x + w + 1;
    int y1 = y + h + 1 > SCR_H ? SCR_H : y + h + 1;

    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float d = sdf_rrect(px + 0.5f, py + 0.5f, cx, cy, hx, hy, r);
            if (d < 0.7f) {
                float cov = clampf(0.5f - d, 0.0f, 1.0f);
                float dx = (px + 0.5f) - gx;
                float dy = (py + 0.5f) - gy;
                float dist = sqrtf(dx * dx + dy * dy);
                float g = clampf(1.0f - dist / gr, 0.0f, 1.0f);
                g = g * g * glow_strength;
                rgb_t col = lerp_rgb(base_c, glow_c, g);
                blend_px(px, py, col, (uint8_t)(cov * 255.0f + 0.5f));
                if (d > -1.7f) {
                    float b_in = clampf(d + 1.5f, 0.0f, 1.0f);
                    float b_out = clampf(0.5f - d, 0.0f, 1.0f);
                    float ba = b_in * b_out * (border_a / 255.0f);
                    if (ba > 0.01f) {
                        blend_px(px, py, border_c, (uint8_t)(ba * 255.0f + 0.5f));
                    }
                }
            }
        }
    }
}

static void draw_circle(float cx, float cy, float r, rgb_t c, uint8_t a) {
    int x0 = (int)floorf(cx - r - 1.0f);
    int y0 = (int)floorf(cy - r - 1.0f);
    int x1 = (int)ceilf(cx + r + 1.0f);
    int y1 = (int)ceilf(cy + r + 1.0f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCR_W) x1 = SCR_W;
    if (y1 > SCR_H) y1 = SCR_H;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float dx = (px + 0.5f) - cx;
            float dy = (py + 0.5f) - cy;
            float d = sqrtf(dx * dx + dy * dy) - r;
            if (d < 0.7f) {
                float cov = clampf(0.5f - d, 0.0f, 1.0f);
                blend_px(px, py, c, (uint8_t)(cov * a + 0.5f));
            }
        }
    }
}

static void draw_hline(int x0, int x1, int y, rgb_t c, uint8_t a) {
    if ((unsigned)y >= SCR_H) return;
    if (x0 < 0) x0 = 0;
    if (x1 > SCR_W) x1 = SCR_W;
    for (int x = x0; x < x1; x++) blend_px(x, y, c, a);
}

/* Anti-aliased line segment clipped to an optional rounded rectangle */
static void draw_aa_segment_clipped(float x0, float y0, float x1, float y1,
                                    float half_w, rgb_t c,
                                    float rcx, float rcy, float rhx, float rhy, float rr) {
    int bx0 = (int)floorf((x0 < x1 ? x0 : x1) - half_w - 2.0f);
    int by0 = (int)floorf((y0 < y1 ? y0 : y1) - half_w - 2.0f);
    int bx1 = (int)ceilf((x0 > x1 ? x0 : x1) + half_w + 2.0f);
    int by1 = (int)ceilf((y0 > y1 ? y0 : y1) + half_w + 2.0f);
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > SCR_W) bx1 = SCR_W;
    if (by1 > SCR_H) by1 = SCR_H;

    float vx = x1 - x0;
    float vy = y1 - y0;
    float vlen2 = vx * vx + vy * vy;

    for (int py = by0; py < by1; py++) {
        for (int px = bx0; px < bx1; px++) {
            float fx = px + 0.5f;
            float fy = py + 0.5f;
            float clip_d = sdf_rrect(fx, fy, rcx, rcy, rhx, rhy, rr);
            if (clip_d >= 0.0f) continue;
            float t = vlen2 > 1e-6f ? clampf(((fx - x0) * vx + (fy - y0) * vy) / vlen2, 0.0f, 1.0f) : 0.0f;
            float dx = fx - (x0 + vx * t);
            float dy = fy - (y0 + vy * t);
            float d = sqrtf(dx * dx + dy * dy) - half_w;
            if (d < 0.7f) {
                float cov = clampf(0.5f - d, 0.0f, 1.0f) * clampf(-clip_d, 0.0f, 1.0f);
                blend_px(px, py, c, (uint8_t)(cov * 255.0f + 0.5f));
            }
        }
    }
}

/* Integrated waveform inside bottom of a rounded card */
static void draw_card_waveform(int card_x, int card_y, int card_w, int card_h, float card_r,
                               int wave_top, const float *samples, int n,
                               rgb_t line_c) {
    if (n < 2) return;
    float max_v = 4096.0f; /* 4 KB/s floor so idle stays calm */
    for (int i = 0; i < n; i++) {
        if (samples[i] > max_v) max_v = samples[i];
    }
    max_v *= 1.18f;

    int x_left = card_x + 1;
    int x_right = card_x + card_w - 1;
    int y_bot = card_y + card_h - 1;
    int wave_h = y_bot - wave_top - 4;
    if (wave_h < 8) wave_h = 8;

    float pts_x[HIST_LEN];
    float pts_y[HIST_LEN];
    for (int i = 0; i < n; i++) {
        pts_x[i] = x_left + (float)(x_right - x_left) * (float)i / (float)(n - 1);
        float frac = clampf(samples[i] / max_v, 0.0f, 1.0f);
        /* Slight baseline lift (3px) so zero line is clearly visible inside card */
        pts_y[i] = (float)(y_bot - 4) - frac * (float)(wave_h - 3);
    }

    float rcx = card_x + card_w * 0.5f;
    float rcy = card_y + card_h * 0.5f;
    float rhx = card_w * 0.5f - 1.0f;
    float rhy = card_h * 0.5f - 1.0f;
    float rr = card_r - 1.0f;

    /* Translucent gradient area fill under waveform */
    for (int px = x_left; px < x_right; px++) {
        float u = (float)(px - x_left) / (float)(x_right - x_left) * (float)(n - 1);
        int idx = (int)u;
        if (idx >= n - 1) idx = n - 2;
        float frac = u - (float)idx;
        float sy = pts_y[idx] + (pts_y[idx + 1] - pts_y[idx]) * frac;
        int y_start = (int)floorf(sy);
        if (y_start < wave_top) y_start = wave_top;
        for (int py = y_start; py <= y_bot; py++) {
            float clip_d = sdf_rrect(px + 0.5f, py + 0.5f, rcx, rcy, rhx, rhy, rr);
            if (clip_d >= 0.0f) continue;
            float depth = clampf((float)(py - sy) / (float)(y_bot - sy + 1.0f), 0.0f, 1.0f);
            float alpha = (0.34f * (1.0f - depth * 0.85f)) * clampf(-clip_d, 0.0f, 1.0f);
            if (py == y_start) {
                float sub = clampf((py + 1.0f) - sy, 0.0f, 1.0f);
                alpha *= sub;
            }
            if (alpha > 0.01f) {
                blend_px(px, py, line_c, (uint8_t)(alpha * 255.0f + 0.5f));
            }
        }
    }

    /* Crisp anti-aliased polyline on top */
    for (int i = 0; i < n - 1; i++) {
        draw_aa_segment_clipped(pts_x[i], pts_y[i], pts_x[i + 1], pts_y[i + 1],
                                0.95f, line_c, rcx, rcy, rhx, rhy, rr);
    }
}

/* Open-bottom circular arc gauge (270 deg sweep, start=135 deg -> end=405 deg clockwise) */
static void draw_arc_gauge(float cx, float cy, float radius, float stroke_w,
                           float frac, rgb_t track_c, rgb_t start_c, rgb_t end_c) {
    frac = clampf(frac, 0.0f, 1.0f);
    float half_w = stroke_w * 0.5f;
    float start_deg = 135.0f;
    float total_deg = 270.0f;
    float fill_deg = total_deg * frac;

    float r_outer = radius + half_w + 1.5f;
    int x0 = (int)floorf(cx - r_outer);
    int y0 = (int)floorf(cy - r_outer);
    int x1 = (int)ceilf(cx + r_outer);
    int y1 = (int)ceilf(cy + r_outer);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCR_W) x1 = SCR_W;
    if (y1 > SCR_H) y1 = SCR_H;

    /* Precompute cap endpoints for smooth rounded ends */
    float s_rad = start_deg * (float)(M_PI / 180.0);
    float e_rad = (start_deg + total_deg) * (float)(M_PI / 180.0);
    float f_rad = (start_deg + fill_deg) * (float)(M_PI / 180.0);
    float sx = cx + cosf(s_rad) * radius, sy = cy + sinf(s_rad) * radius;
    float ex = cx + cosf(e_rad) * radius, ey = cy + sinf(e_rad) * radius;
    float fx = cx + cosf(f_rad) * radius, fy = cy + sinf(f_rad) * radius;

    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float dx = (px + 0.5f) - cx;
            float dy = (py + 0.5f) - cy;
            float dist = sqrtf(dx * dx + dy * dy);
            float ang = atan2f(dy, dx) * (float)(180.0 / M_PI);
            if (ang < 0.0f) ang += 360.0f;
            float rel = ang - start_deg;
            if (rel < 0.0f) rel += 360.0f;

            /* Distance to track arc (with rounded caps) */
            float d_track;
            if (rel <= total_deg) {
                d_track = fabsf(dist - radius) - half_w;
            } else {
                float ds = sqrtf((px + 0.5f - sx) * (px + 0.5f - sx) + (py + 0.5f - sy) * (py + 0.5f - sy)) - half_w;
                float de = sqrtf((px + 0.5f - ex) * (px + 0.5f - ex) + (py + 0.5f - ey) * (py + 0.5f - ey)) - half_w;
                d_track = ds < de ? ds : de;
            }
            if (d_track < 0.7f) {
                float cov = clampf(0.5f - d_track, 0.0f, 1.0f);
                blend_px(px, py, track_c, (uint8_t)(cov * 255.0f + 0.5f));
            }

            /* Distance to filled arc (with rounded caps) */
            if (frac > 0.005f) {
                float d_fill;
                float prog = 0.0f;
                if (rel <= fill_deg) {
                    d_fill = fabsf(dist - radius) - half_w;
                    prog = fill_deg > 1.0f ? rel / fill_deg : 0.0f;
                } else {
                    float ds = sqrtf((px + 0.5f - sx) * (px + 0.5f - sx) + (py + 0.5f - sy) * (py + 0.5f - sy)) - half_w;
                    float df = sqrtf((px + 0.5f - fx) * (px + 0.5f - fx) + (py + 0.5f - fy) * (py + 0.5f - fy)) - half_w;
                    if (ds < df) { d_fill = ds; prog = 0.0f; }
                    else { d_fill = df; prog = 1.0f; }
                }
                if (d_fill < 0.7f) {
                    float cov = clampf(0.5f - d_fill, 0.0f, 1.0f);
                    rgb_t col = lerp_rgb(start_c, end_c, prog);
                    blend_px(px, py, col, (uint8_t)(cov * 255.0f + 0.5f));
                }
            }
        }
    }
}

/* =========================================================================
 * 4-bit Anti-Aliased Icon & UTF-8 Text Renderer
 * ========================================================================= */

static void draw_icon(const mf_icon_t *ic, int x, int y, rgb_t c, uint8_t opacity) {
    int total = ic->w * ic->h;
    for (int i = 0; i < total; i++) {
        uint8_t byte = ic->data[i >> 1];
        uint8_t n4 = (i & 1) ? (byte & 0x0Fu) : (byte >> 4);
        if (n4 == 0) continue;
        uint8_t a = (uint8_t)((n4 * 17u * opacity + 127u) / 255u);
        blend_px(x + (i % ic->w), y + (i / ic->w), c, a);
    }
}

static uint32_t utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)(*p);
    if (!*s) return 0;
    uint32_t cp;
    if (s[0] < 0x80) {
        cp = s[0]; *p += 1;
    } else if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        cp = ((s[0] & 0x1Fu) << 6) | (s[1] & 0x3Fu); *p += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((s[0] & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu); *p += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = ((s[0] & 0x07u) << 18) | ((s[1] & 0x3Fu) << 12) | ((s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu); *p += 4;
    } else {
        cp = '?'; *p += 1;
    }
    return cp;
}

static const mf_glyph_t *find_glyph(const mf_font_t *f, uint32_t cp) {
    int lo = 0, hi = (int)f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        uint32_t mcp = f->glyphs[mid].cp;
        if (mcp == cp) return &f->glyphs[mid];
        if (mcp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

static int measure_text(const mf_font_t *f, const char *s) {
    int w = 0;
    while (*s) {
        uint32_t cp = utf8_next(&s);
        const mf_glyph_t *g = find_glyph(f, cp);
        if (g) w += g->adv;
        else w += f->size / 2;
    }
    return w;
}

static void draw_text(const mf_font_t *f, int x, int baseline_y, const char *s, rgb_t c) {
    int cx = x;
    while (*s) {
        uint32_t cp = utf8_next(&s);
        const mf_glyph_t *g = find_glyph(f, cp);
        if (!g) {
            cx += f->size / 2;
            continue;
        }
        if (g->w > 0 && g->h > 0) {
            int gx = cx + g->ox;
            int gy = baseline_y + g->oy;
            const uint8_t *d = f->data + g->off;
            int total = g->w * g->h;
            for (int i = 0; i < total; i++) {
                uint8_t byte = d[i >> 1];
                uint8_t n4 = (i & 1) ? (byte & 0x0Fu) : (byte >> 4);
                if (n4 == 0) continue;
                blend_px(gx + (i % g->w), gy + (i / g->w), c, (uint8_t)(n4 * 17u));
            }
        }
        cx += g->adv;
    }
}

static void draw_text_right(const mf_font_t *f, int right_x, int baseline_y, const char *s, rgb_t c) {
    int w = measure_text(f, s);
    draw_text(f, right_x - w, baseline_y, s, c);
}

static void draw_text_center(const mf_font_t *f, int center_x, int baseline_y, const char *s, rgb_t c) {
    int w = measure_text(f, s);
    draw_text(f, center_x - w / 2, baseline_y, s, c);
}

/* =========================================================================
 * System & MaoFan Data Collector
 * ========================================================================= */

typedef struct {
    /* Traffic */
    bool wan_up;
    char wan_devs[4][24];
    int wan_dev_count;
    uint64_t prev_rx_bytes, prev_tx_bytes;
    double prev_ts;
    bool has_prev_bytes;

    float rx_bps; /* download bytes/sec */
    float tx_bps; /* upload bytes/sec */
    float rx_hist[HIST_LEN];
    float tx_hist[HIST_LEN];
    bool hist_seeded;

    uint64_t today_bytes;

    /* Network / NAT */
    char nat_type[32];     /* full-cone, restricted, port-restricted, symmetric, open, unknown */
    float gw_latency_ms;   /* <0 if unavailable */
    int hw_offload;        /* 0=off, 1=sw, 2=hw */
    int fullcone;          /* 0=off, 1=on */
    char tcp_cc[24];       /* cubic, bbr, reno */

    /* Hardware */
    int cpu_cores;
    int cpu_pct;
    int mem_pct;
    int flash_pct;
    int cpu_temp;          /* -1 if unavailable */
    int wifi_temp;         /* -1 if unavailable */
    int online_clients;

    /* CPU /proc/stat delta */
    uint64_t prev_cpu_total, prev_cpu_idle;
    bool has_prev_cpu;

    /* Timestamps for slower polls */
    time_t last_slow_poll;
} mf_state_t;

static double mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static char *read_file_buf(const char *path, size_t max_bytes, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    char *buf = malloc(max_bytes + 1);
    if (!buf) { close(fd); return NULL; }
    size_t total = 0;
    while (total < max_bytes) {
        ssize_t n = read(fd, buf + total, max_bytes - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    if (out_len) *out_len = total;
    return buf;
}

static bool read_u64_file(const char *path, uint64_t *out) {
    char buf[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    *out = strtoull(buf, NULL, 10);
    return true;
}

static bool write_str_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return false;
    ssize_t len = (ssize_t)strlen(val);
    ssize_t n = write(fd, val, (size_t)len);
    close(fd);
    return n == len;
}

/* Lightweight JSON helpers for flat/known MaoFan fields */
static bool json_get_double(const char *json, const char *key, double *out) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    if (!*p || (*p != '-' && !isdigit((unsigned char)*p))) return false;
    *out = strtod(p, NULL);
    return true;
}

static bool json_get_str(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    if (*p != '"') return false;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

static void push_hist(float *arr, float v) {
    memmove(arr, arr + 1, sizeof(float) * (HIST_LEN - 1));
    arr[HIST_LEN - 1] = v;
}

/* Parse /tmp/maofan-history.json */
static void poll_history_json(mf_state_t *st) {
    size_t len = 0;
    char *buf = read_file_buf("/tmp/maofan-history.json", 131072, &len);
    if (!buf) return;

    double val = 0;
    if (json_get_double(buf, "gateway_latency_ms", &val)) {
        st->gw_latency_ms = (float)val;
    } else {
        st->gw_latency_ms = -1.0f;
    }

    /* Parse up_devices: [ "eth1", ... ] */
    const char *up = strstr(buf, "\"up_devices\"");
    if (up) {
        const char *lb = strchr(up, '[');
        const char *rb = lb ? strchr(lb, ']') : NULL;
        if (lb && rb) {
            st->wan_dev_count = 0;
            const char *p = lb + 1;
            while (p < rb && st->wan_dev_count < 4) {
                const char *q1 = strchr(p, '"');
                if (!q1 || q1 >= rb) break;
                const char *q2 = strchr(q1 + 1, '"');
                if (!q2 || q2 >= rb) break;
                size_t dlen = (size_t)(q2 - q1 - 1);
                if (dlen > 0 && dlen < sizeof(st->wan_devs[0])) {
                    memcpy(st->wan_devs[st->wan_dev_count], q1 + 1, dlen);
                    st->wan_devs[st->wan_dev_count][dlen] = '\0';
                    st->wan_dev_count++;
                }
                p = q2 + 1;
            }
            st->wan_up = (st->wan_dev_count > 0);
        }
    }

    /* Seed initial waveform from wan_samples on first read */
    if (!st->hist_seeded) {
        const char *ws = strstr(buf, "\"wan_samples\"");
        if (ws) {
            const char *p = strchr(ws, '[');
            if (p) {
                p++;
                float tmp_rx[128], tmp_tx[128];
                int cnt = 0;
                while (*p && *p != ']') {
                    while (*p && *p != '[' && *p != ']') p++;
                    if (*p != '[') break;
                    p++;
                    double ts = 0, rx = 0, tx = 0;
                    char *end = NULL;
                    ts = strtod(p, &end); (void)ts;
                    if (end && *end) {
                        while (*end && (*end == ',' || *end == ' ')) end++;
                        rx = strtod(end, &end);
                        while (*end && (*end == ',' || *end == ' ')) end++;
                        tx = strtod(end, &end);
                        if (cnt < 128) {
                            tmp_rx[cnt] = (float)(rx > 0 ? rx : 0);
                            tmp_tx[cnt] = (float)(tx > 0 ? tx : 0);
                            cnt++;
                        }
                    }
                    while (*p && *p != ']') p++;
                    if (*p == ']') p++;
                }
                if (cnt > 0) {
                    int start = cnt > HIST_LEN ? cnt - HIST_LEN : 0;
                    int fill = cnt - start;
                    int offset = HIST_LEN - fill;
                    memset(st->rx_hist, 0, sizeof(st->rx_hist));
                    memset(st->tx_hist, 0, sizeof(st->tx_hist));
                    for (int i = 0; i < fill; i++) {
                        st->rx_hist[offset + i] = tmp_rx[start + i];
                        st->tx_hist[offset + i] = tmp_tx[start + i];
                    }
                    st->rx_bps = st->rx_hist[HIST_LEN - 1];
                    st->tx_bps = st->tx_hist[HIST_LEN - 1];
                    st->hist_seeded = true;
                }
            }
        }
    }

    /* Fallback to wan_latest if sysfs WAN counters unavailable */
    if (!st->has_prev_bytes) {
        const char *wl = strstr(buf, "\"wan_latest\"");
        if (wl) {
            double rx = 0, tx = 0;
            if (json_get_double(wl, "rx", &rx)) st->rx_bps = (float)rx;
            if (json_get_double(wl, "tx", &tx)) st->tx_bps = (float)tx;
        }
    }

    free(buf);
}

/* Real 1-second WAN rate directly from /sys/class/net/<dev>/statistics */
static void poll_wan_rates_1s(mf_state_t *st) {
    if (st->wan_dev_count <= 0) {
        st->rx_bps = 0.0f;
        st->tx_bps = 0.0f;
        push_hist(st->rx_hist, 0.0f);
        push_hist(st->tx_hist, 0.0f);
        st->has_prev_bytes = false;
        return;
    }

    uint64_t sum_rx = 0, sum_tx = 0;
    bool ok = false;
    for (int i = 0; i < st->wan_dev_count; i++) {
        char p_rx[128], p_tx[128];
        uint64_t r = 0, t = 0;
        snprintf(p_rx, sizeof(p_rx), "/sys/class/net/%s/statistics/rx_bytes", st->wan_devs[i]);
        snprintf(p_tx, sizeof(p_tx), "/sys/class/net/%s/statistics/tx_bytes", st->wan_devs[i]);
        if (read_u64_file(p_rx, &r) && read_u64_file(p_tx, &t)) {
            sum_rx += r;
            sum_tx += t;
            ok = true;
        }
    }
    if (!ok) return;

    double now = mono_now();
    if (st->has_prev_bytes && now > st->prev_ts + 0.2) {
        double dt = now - st->prev_ts;
        double drx = (sum_rx >= st->prev_rx_bytes) ? (double)(sum_rx - st->prev_rx_bytes) : 0.0;
        double dtx = (sum_tx >= st->prev_tx_bytes) ? (double)(sum_tx - st->prev_tx_bytes) : 0.0;
        st->rx_bps = (float)(drx / dt);
        st->tx_bps = (float)(dtx / dt);
        push_hist(st->rx_hist, st->rx_bps);
        push_hist(st->tx_hist, st->tx_bps);
    }
    st->prev_rx_bytes = sum_rx;
    st->prev_tx_bytes = sum_tx;
    st->prev_ts = now;
    st->has_prev_bytes = true;
}

/* Parse /tmp/maofan-daily.json for today's total traffic */
static void poll_daily_json(mf_state_t *st) {
    char *buf = read_file_buf("/tmp/maofan-daily.json", 262144, NULL);
    if (!buf) return;

    char today[16] = "";
    if (!json_get_str(buf, "today", today, sizeof(today)) || !today[0]) {
        free(buf);
        return;
    }

    uint64_t total = 0;
    char day_key[24];
    snprintf(day_key, sizeof(day_key), "\"%s\"", today);

    /* Prefer wan_days[today]: [rx, tx] */
    const char *wd = strstr(buf, "\"wan_days\"");
    if (wd) {
        const char *dk = strstr(wd, day_key);
        if (dk) {
            const char *lb = strchr(dk, '[');
            if (lb) {
                char *end = NULL;
                double rx = strtod(lb + 1, &end);
                if (end) {
                    while (*end && (*end == ',' || *end == ' ')) end++;
                    double tx = strtod(end, NULL);
                    if (rx >= 0 && tx >= 0) total = (uint64_t)(rx + tx);
                }
            }
        }
    }

    /* Fallback: sum days[today] per-MAC entries */
    if (total == 0) {
        const char *ds = strstr(buf, "\"days\"");
        const char *dk = ds ? strstr(ds, day_key) : NULL;
        const char *ob = dk ? strchr(dk, '{') : NULL;
        if (ob) {
            const char *p = ob + 1;
            int depth = 1;
            while (*p && depth > 0) {
                if (*p == '{') depth++;
                else if (*p == '}') { depth--; break; }
                else if (*p == '[') {
                    char *end = NULL;
                    double rx = strtod(p + 1, &end);
                    if (end) {
                        while (*end && (*end == ',' || *end == ' ')) end++;
                        double tx = strtod(end, &end);
                        if (rx > 0) total += (uint64_t)rx;
                        if (tx > 0) total += (uint64_t)tx;
                        p = end;
                        continue;
                    }
                }
                p++;
            }
        }
    }

    st->today_bytes = total;
    free(buf);
}

static void poll_nat_json(mf_state_t *st) {
    char *buf = read_file_buf("/tmp/maofan-nat.json", 16384, NULL);
    if (!buf) return;
    if (!json_get_str(buf, "type", st->nat_type, sizeof(st->nat_type))) {
        strcpy(st->nat_type, "unknown");
    }
    free(buf);
}

static void poll_cpu_mem_flash_temp(mf_state_t *st) {
    /* CPU % via /proc/stat */
    FILE *fp = fopen("/proc/stat", "r");
    if (fp) {
        unsigned long long u=0, n=0, s=0, id=0, io=0, irq=0, sirq=0, steal=0;
        if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &u, &n, &s, &id, &io, &irq, &sirq, &steal) >= 4) {
            uint64_t idle = id + io;
            uint64_t total = u + n + s + id + io + irq + sirq + steal;
            if (st->has_prev_cpu && total > st->prev_cpu_total) {
                uint64_t dt = total - st->prev_cpu_total;
                uint64_t di = idle >= st->prev_cpu_idle ? idle - st->prev_cpu_idle : 0;
                int pct = (int)(((dt - di) * 100ULL + dt / 2) / dt);
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                st->cpu_pct = pct;
            }
            st->prev_cpu_total = total;
            st->prev_cpu_idle = idle;
            st->has_prev_cpu = true;
        }
        fclose(fp);
    }

    /* Memory % via /proc/meminfo */
    fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[128];
        uint64_t mem_total = 0, mem_avail = 0, mem_free = 0, buffers = 0, cached = 0;
        while (fgets(line, sizeof(line), fp)) {
            unsigned long long v = 0;
            if (sscanf(line, "MemTotal: %llu kB", &v) == 1) mem_total = v;
            else if (sscanf(line, "MemAvailable: %llu kB", &v) == 1) mem_avail = v;
            else if (sscanf(line, "MemFree: %llu kB", &v) == 1) mem_free = v;
            else if (sscanf(line, "Buffers: %llu kB", &v) == 1) buffers = v;
            else if (sscanf(line, "Cached: %llu kB", &v) == 1) cached = v;
        }
        fclose(fp);
        if (mem_total > 0) {
            if (mem_avail == 0) mem_avail = mem_free + buffers + cached;
            if (mem_avail > mem_total) mem_avail = mem_total;
            st->mem_pct = (int)(((mem_total - mem_avail) * 100ULL + mem_total / 2) / mem_total);
        }
    }

    /* Flash % via statvfs("/overlay") or "/" */
    struct statvfs sv;
    if (statvfs("/overlay", &sv) != 0) {
        if (statvfs("/", &sv) != 0) memset(&sv, 0, sizeof(sv));
    }
    if (sv.f_blocks > 0) {
        uint64_t used = sv.f_blocks - sv.f_bavail;
        st->flash_pct = (int)((used * 100ULL + sv.f_blocks / 2) / sv.f_blocks);
        if (st->flash_pct < 0) st->flash_pct = 0;
        if (st->flash_pct > 100) st->flash_pct = 100;
    }

    /* CPU Temperature */
    uint64_t t_milli = 0;
    if (read_u64_file("/sys/class/thermal/thermal_zone0/temp", &t_milli)) {
        st->cpu_temp = (int)((t_milli + 500) / 1000);
    }
}

static bool config_has_option_1(const char *path, const char *opt) {
    char *buf = read_file_buf(path, 16384, NULL);
    if (!buf) return false;
    bool found = false;
    const char *p = buf;
    size_t olen = strlen(opt);
    while ((p = strstr(p, opt)) != NULL) {
        const char *q = p + olen;
        while (*q == ' ' || *q == '\t' || *q == '\'' || *q == '"') q++;
        if (*q == '1') { found = true; break; }
        p += olen;
    }
    free(buf);
    return found;
}

static int parse_mwctl_temp(const char *iface) {
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "/usr/sbin/mwctl %s stat 2>/dev/null", iface);
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    char line[256];
    int temp = -1;
    while (fgets(line, sizeof(line), fp)) {
        const char *p = strstr(line, "CurrentTemperature");
        if (p) {
            const char *eq = strchr(p, '=');
            if (eq) {
                int v = atoi(eq + 1);
                if (v > 0 && v < 140) temp = v;
            }
        }
    }
    pclose(fp);
    return temp;
}

static void poll_slow_system(mf_state_t *st) {
    /* TCP Congestion Control */
    char *cc = read_file_buf("/proc/sys/net/ipv4/tcp_congestion_control", 64, NULL);
    if (cc) {
        size_t i = 0;
        while (cc[i] && !isspace((unsigned char)cc[i]) && i + 1 < sizeof(st->tcp_cc)) {
            st->tcp_cc[i] = (char)toupper((unsigned char)cc[i]);
            i++;
        }
        st->tcp_cc[i] = '\0';
        free(cc);
    }

    /* Hardware Offload (MTK HNAT / fw4 flow_offloading_hw / sw) */
    if (config_has_option_1("/etc/config/mtkhnat", "option enable") ||
        config_has_option_1("/etc/config/firewall", "flow_offloading_hw")) {
        st->hw_offload = 2;
    } else if (config_has_option_1("/etc/config/firewall", "flow_offloading")) {
        st->hw_offload = 1;
    } else {
        st->hw_offload = 0;
    }

    /* FullCone NAT */
    if (config_has_option_1("/etc/config/fullconenat", "option enable") ||
        config_has_option_1("/etc/config/firewall", "fullcone")) {
        st->fullcone = 1;
    } else {
        st->fullcone = 0;
    }

    /* Online LAN clients via /proc/net/arp (flags 0x2 on br-lan) */
    FILE *fp = fopen("/proc/net/arp", "r");
    if (fp) {
        char line[256];
        int cnt = 0;
        if (fgets(line, sizeof(line), fp)) { /* skip header */
            while (fgets(line, sizeof(line), fp)) {
                char ip[64], hw[16], flags[16], mac[32], mask[16], dev[32];
                if (sscanf(line, "%63s %15s %15s %31s %15s %31s",
                           ip, hw, flags, mac, mask, dev) == 6) {
                    if (strncmp(dev, "br-lan", 6) == 0 && strcmp(flags, "0x2") == 0) {
                        cnt++;
                    }
                }
            }
        }
        fclose(fp);
        st->online_clients = cnt;
    }

    /* Wi-Fi Temperature: prefer fresh /tmp/maofan-wifi-temp.json (<25s), else direct mwctl */
    bool got_wifi = false;
    struct stat sb;
    if (stat("/tmp/maofan-wifi-temp.json", &sb) == 0 && (time(NULL) - sb.st_mtime) <= 25) {
        char *buf = read_file_buf("/tmp/maofan-wifi-temp.json", 4096, NULL);
        if (buf) {
            const char *p = buf;
            int max_t = -1;
            while ((p = strstr(p, "\"temp\"")) != NULL) {
                p += 6;
                while (*p && (*p == ' ' || *p == ':')) p++;
                int v = atoi(p);
                if (v > max_t && v < 140) max_t = v;
            }
            free(buf);
            if (max_t > 0) {
                st->wifi_temp = max_t;
                got_wifi = true;
            }
        }
    }
    if (!got_wifi && access("/usr/sbin/mwctl", X_OK) == 0) {
        int t1 = parse_mwctl_temp("ra0");
        int t2 = parse_mwctl_temp("rai0");
        int mx = t1 > t2 ? t1 : t2;
        if (mx > 0) st->wifi_temp = mx;
    }
}

static void poll_all(mf_state_t *st, bool force_slow) {
    poll_history_json(st);
    poll_wan_rates_1s(st);
    poll_daily_json(st);
    poll_nat_json(st);
    poll_cpu_mem_flash_temp(st);
    time_t now = time(NULL);
    if (force_slow || now - st->last_slow_poll >= 15) {
        poll_slow_system(st);
        st->last_slow_poll = now;
    }
}

/* =========================================================================
 * Formatting Helpers
 * ========================================================================= */

static void format_rate(float bps, char *num_out, size_t nsz, const char **unit_out) {
    if (bps < 0.0f) bps = 0.0f;
    if (bps >= 1024.0f * 1024.0f * 1024.0f) {
        float v = bps / (1024.0f * 1024.0f * 1024.0f);
        snprintf(num_out, nsz, v >= 10.0f ? "%.1f" : "%.2f", v);
        *unit_out = "GB/s";
    } else if (bps >= 1024.0f * 1024.0f) {
        float v = bps / (1024.0f * 1024.0f);
        if (v >= 100.0f) snprintf(num_out, nsz, "%.0f", v);
        else if (v >= 10.0f) snprintf(num_out, nsz, "%.1f", v);
        else snprintf(num_out, nsz, "%.2f", v);
        *unit_out = "MB/s";
    } else if (bps >= 1024.0f) {
        float v = bps / 1024.0f;
        if (v >= 100.0f) snprintf(num_out, nsz, "%.0f", v);
        else if (v >= 10.0f) snprintf(num_out, nsz, "%.1f", v);
        else snprintf(num_out, nsz, "%.1f", v);
        *unit_out = "KB/s";
    } else {
        snprintf(num_out, nsz, "%.0f", bps);
        *unit_out = "B/s";
    }
}

static void format_bytes(uint64_t b, char *out, size_t sz) {
    double v = (double)b;
    if (v >= 1024.0 * 1024.0 * 1024.0 * 1024.0) {
        snprintf(out, sz, "%.2f TB", v / (1024.0 * 1024.0 * 1024.0 * 1024.0));
    } else if (v >= 1024.0 * 1024.0 * 1024.0) {
        double g = v / (1024.0 * 1024.0 * 1024.0);
        snprintf(out, sz, g >= 100.0 ? "%.1f GB" : "%.2f GB", g);
    } else if (v >= 1024.0 * 1024.0) {
        double m = v / (1024.0 * 1024.0);
        snprintf(out, sz, m >= 100.0 ? "%.0f MB" : "%.1f MB", m);
    } else if (v >= 1024.0) {
        snprintf(out, sz, "%.0f KB", v / 1024.0);
    } else {
        snprintf(out, sz, "%llu B", (unsigned long long)b);
    }
}

/* =========================================================================
 * UI Rendering — MaoFan Screen V4.1 (172x320 High-Legibility IPS Tuned)
 * ========================================================================= */

static void draw_header(rgb_t cat_color, const char *title) {
    draw_icon(&icon_cat_sm, 6, 7, cat_color, 255);
    draw_text(&font_15, 26, 21, title, RGB(255, 255, 255));
}

static void draw_page_dots(int active_page) {
    /* 15px active pill + 3x 5px dots, 6px gap -> total 48px, centered at x=86 */
    int x = 62;
    int y = 304;
    for (int i = 0; i < NUM_PAGES; i++) {
        if (i == active_page) {
            draw_rrect(x, y, 15, 5, 2.5f, RGB(255, 255, 255), false, RGB(0, 0, 0));
            x += 21;
        } else {
            draw_rrect(x, y, 5, 5, 2.5f, RGB(90, 106, 130), false, RGB(0, 0, 0));
            x += 11;
        }
    }
}

/* Page 0: 实时流量 (Upload top + Download bottom, symmetrical 162px cards + integrated waves) */
static void render_page_traffic(const mf_state_t *st, const struct tm *tm_now) {
    fb_clear(RGB(0, 0, 0));
    draw_header(RGB(251, 146, 60), "实时流量");

    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", tm_now->tm_hour, tm_now->tm_min);
    draw_text_right(&font_13, 166, 20, hm, RGB(203, 213, 225));

    char num[16];
    const char *unit = "KB/s";

    /* Upload Card (TOP, Sky Blue #38bdf8) */
    draw_rrect_grad(5, 33, 162, 106, 14.0f,
                    RGB(10, 20, 34), RGB(7, 12, 20),
                    true, RGB(56, 189, 248), 96);
    format_rate(st->tx_bps, num, sizeof(num), &unit);
    draw_text(&font_15, 14, 54, "↑ 上传", RGB(56, 189, 248));
    draw_text_right(&font_15, 158, 54, unit, RGB(203, 213, 225));
    draw_text(&font_34, 14, 93, num, RGB(255, 255, 255));
    draw_card_waveform(5, 33, 162, 106, 14.0f, 102, st->tx_hist, HIST_LEN, RGB(56, 189, 248));

    /* Download Card (BOTTOM, MaoFan Orange #fb923c) */
    draw_rrect_grad(5, 146, 162, 106, 14.0f,
                    RGB(25, 16, 10), RGB(14, 10, 8),
                    true, RGB(251, 146, 60), 102);
    format_rate(st->rx_bps, num, sizeof(num), &unit);
    draw_text(&font_15, 14, 167, "↓ 下载", RGB(251, 146, 60));
    draw_text_right(&font_15, 158, 167, unit, RGB(203, 213, 225));
    draw_text(&font_34, 14, 206, num, RGB(255, 255, 255));
    draw_card_waveform(5, 146, 162, 106, 14.0f, 215, st->rx_hist, HIST_LEN, RGB(251, 146, 60));

    /* Today Total Pill */
    draw_rrect(5, 259, 162, 36, 12.0f, RGB(12, 17, 26), true, RGB(40, 52, 72));
    draw_text(&font_15, 14, 283, "今日流量", RGB(203, 213, 225));
    char today_str[24];
    format_bytes(st->today_bytes, today_str, sizeof(today_str));
    draw_text_right(&font_15, 158, 283, today_str, RGB(255, 255, 255));

    draw_page_dots(0);
}

/* Page 1: 上网状态 (NAT Hero + Gateway Latency + 3-Row Engine Card) */
static void render_page_network(const mf_state_t *st) {
    fb_clear(RGB(0, 0, 0));

    rgb_t cat_c = st->wan_up ? RGB(52, 211, 153) : RGB(248, 113, 113);
    draw_header(cat_c, "上网状态");

    const char *st_lbl = st->wan_up ? "在线" : "离线";
    int w_st = measure_text(&font_13, st_lbl);
    draw_circle((float)(166 - w_st - 7), 15.5f, 3.4f, cat_c, 255);
    draw_text_right(&font_13, 166, 20, st_lbl, cat_c);

    /* NAT Hero Card styling */
    const char *nat_big = "未检测";
    const char *nat_sub = "暂未检测";
    rgb_t accent = RGB(148, 163, 184);
    rgb_t base_c = RGB(12, 17, 26);
    rgb_t glow_c = RGB(45, 58, 78);

    if (strcmp(st->nat_type, "full-cone") == 0) {
        nat_big = "NAT 1";
        nat_sub = "全锥形 · 状态极佳";
        accent = RGB(52, 211, 153);
        base_c = RGB(8, 22, 18);
        glow_c = RGB(22, 105, 76);
    } else if (strcmp(st->nat_type, "open") == 0) {
        nat_big = "公网";
        nat_sub = "公网直连 · 极佳";
        accent = RGB(52, 211, 153);
        base_c = RGB(8, 22, 18);
        glow_c = RGB(22, 105, 76);
    } else if (strcmp(st->nat_type, "restricted") == 0) {
        nat_big = "NAT 2";
        nat_sub = "受限锥形 · 可用";
        accent = RGB(56, 189, 248);
        base_c = RGB(8, 18, 30);
        glow_c = RGB(24, 82, 124);
    } else if (strcmp(st->nat_type, "port-restricted") == 0) {
        nat_big = "NAT 3";
        nat_sub = "端口受限 · 受限";
        accent = RGB(251, 191, 36);
        base_c = RGB(24, 18, 8);
        glow_c = RGB(108, 76, 18);
    } else if (strcmp(st->nat_type, "symmetric") == 0) {
        nat_big = "NAT 4";
        nat_sub = "对称类型 · 受限";
        accent = RGB(248, 113, 113);
        base_c = RGB(26, 10, 12);
        glow_c = RGB(114, 34, 38);
    }

    draw_rrect_glow(5, 33, 162, 104, 14.0f,
                    base_c, glow_c, 0.85f,
                    86.0f, 36.0f, 112.0f,
                    accent, 125);

    draw_text_center(&font_13, 86, 55, "NAT 类型", lerp_rgb(accent, RGB(255, 255, 255), 0.40f));
    draw_text_center(&font_36, 86, 96, nat_big, accent);
    draw_text_center(&font_13, 86, 123, nat_sub, RGB(241, 245, 249));

    /* Gateway Latency Card */
    draw_rrect(5, 144, 162, 43, 12.0f, RGB(12, 17, 26), true, RGB(40, 52, 72));
    draw_text(&font_15, 14, 171, "网关延迟", RGB(203, 213, 225));
    if (st->gw_latency_ms >= 0.0f) {
        char lat[20];
        if (st->gw_latency_ms >= 100.0f) snprintf(lat, sizeof(lat), "%.0f ms", st->gw_latency_ms);
        else snprintf(lat, sizeof(lat), "%.1f ms", st->gw_latency_ms);
        rgb_t lc = st->gw_latency_ms < 30.0f ? RGB(52, 211, 153) :
                   (st->gw_latency_ms < 100.0f ? RGB(251, 191, 36) : RGB(248, 113, 113));
        draw_text_right(&font_20, 158, 173, lat, lc);
    } else {
        draw_text_right(&font_20, 158, 173, "-", RGB(148, 163, 184));
    }

    /* 3-Row Engine Card */
    draw_rrect(5, 194, 162, 102, 14.0f, RGB(12, 17, 26), true, RGB(40, 52, 72));
    draw_hline(14, 158, 228, RGB(34, 45, 64), 255);
    draw_hline(14, 158, 262, RGB(34, 45, 64), 255);

    /* Row 1: Hardware Offload */
    rgb_t hw_c = st->hw_offload == 2 ? RGB(52, 211, 153) :
                 (st->hw_offload == 1 ? RGB(56, 189, 248) : RGB(148, 163, 184));
    const char *hw_s = st->hw_offload == 2 ? "开启" : (st->hw_offload == 1 ? "软件" : "关闭");
    draw_circle(17.0f, 211.0f, 3.0f, hw_c, 255);
    draw_text(&font_15, 25, 216, "硬件加速", RGB(241, 245, 249));
    draw_text_right(&font_15, 158, 216, hw_s, hw_c);

    /* Row 2: FullCone */
    rgb_t fc_c = st->fullcone ? RGB(52, 211, 153) : RGB(148, 163, 184);
    draw_circle(17.0f, 245.0f, 3.0f, fc_c, 255);
    draw_text(&font_15, 25, 250, "FullCone", RGB(241, 245, 249));
    draw_text_right(&font_15, 158, 250, st->fullcone ? "开启" : "关闭", fc_c);

    /* Row 3: Congestion Control */
    rgb_t cc_c = RGB(203, 213, 225);
    if (strcmp(st->tcp_cc, "BBR") == 0) cc_c = RGB(52, 211, 153);
    else if (strcmp(st->tcp_cc, "CUBIC") == 0) cc_c = RGB(56, 189, 248);
    draw_circle(17.0f, 279.0f, 3.0f, cc_c, 255);
    draw_text(&font_15, 25, 284, "拥塞算法", RGB(241, 245, 249));
    draw_text_right(&font_15, 158, 284, st->tcp_cc[0] ? st->tcp_cc : "-", cc_c);

    draw_page_dots(1);
}

/* Page 2: 硬件监控 (CPU/Memory/Flash 3 Bars + CPU/Wi-Fi Dual Thermal Rings) */
static void draw_bar_row(int y_base, const char *label, int pct, rgb_t color) {
    char pstr[12];
    snprintf(pstr, sizeof(pstr), "%d%%", pct);
    draw_text(&font_15, 14, y_base, label, RGB(241, 245, 249));
    draw_text_right(&font_20, 158, y_base + 1, pstr, color);

    int bx = 14, by = y_base + 9, bw = 144, bh = 8;
    draw_rrect(bx, by, bw, bh, 4.0f, RGB(28, 38, 56), false, RGB(0, 0, 0));
    int fw = (bw * pct + 50) / 100;
    if (pct > 0 && fw < 10) fw = 10;
    if (fw > bw) fw = bw;
    if (fw > 0) {
        draw_rrect(bx, by, fw, bh, 4.0f, color, false, RGB(0, 0, 0));
    }
}

static void draw_temp_ring(float cx, float cy, int temp, const char *label) {
    rgb_t c_start = RGB(245, 158, 11);
    rgb_t c_end   = RGB(251, 146, 60);
    rgb_t c_txt   = RGB(253, 176, 78);
    float frac = 0.0f;

    if (temp > 0) {
        frac = clampf((float)(temp - 20) / 70.0f, 0.08f, 1.0f);
        if (temp < 48) {
            c_start = RGB(52, 211, 153);
            c_end   = RGB(45, 212, 191);
            c_txt   = RGB(52, 211, 153);
        } else if (temp >= 68) {
            c_start = RGB(251, 146, 60);
            c_end   = RGB(239, 68, 68);
            c_txt   = RGB(248, 113, 113);
        }
    }

    draw_arc_gauge(cx, cy, 29.5f, 6.5f, frac, RGB(34, 45, 64), c_start, c_end);

    if (temp > 0) {
        char tstr[12];
        snprintf(tstr, sizeof(tstr), "%d°", temp);
        draw_text_center(&font_20, (int)cx + 2, (int)cy + 3, tstr, c_txt);
    } else {
        draw_text_center(&font_20, (int)cx, (int)cy + 3, "-", RGB(148, 163, 184));
    }
    draw_text_center(&font_13, (int)cx, (int)cy + 22, label, RGB(203, 213, 225));
}

static void render_page_hardware(const mf_state_t *st) {
    fb_clear(RGB(0, 0, 0));
    draw_header(RGB(251, 146, 60), "硬件监控");

    char cores[16];
    snprintf(cores, sizeof(cores), "%d核", st->cpu_cores > 0 ? st->cpu_cores : 3);
    draw_text_right(&font_13, 166, 20, cores, RGB(203, 213, 225));

    /* Top Card: 3 Resource Bars */
    draw_rrect(5, 34, 162, 132, 14.0f, RGB(12, 17, 26), true, RGB(40, 52, 72));
    draw_bar_row(57,  "CPU",  st->cpu_pct,   RGB(56, 189, 248));
    draw_bar_row(98,  "内存", st->mem_pct,   RGB(52, 211, 153));
    draw_bar_row(139, "闪存", st->flash_pct, RGB(192, 132, 252));

    /* Bottom Card: Dual Circular Thermal Rings */
    draw_rrect(5, 172, 162, 124, 14.0f, RGB(12, 17, 26), true, RGB(40, 52, 72));
    draw_text_center(&font_13, 86, 192, "实时温度", RGB(203, 213, 225));
    draw_temp_ring(46.0f,  245.0f, st->cpu_temp,  "CPU");
    draw_temp_ring(126.0f, 245.0f, st->wifi_temp, "Wi-Fi");

    draw_page_dots(2);
}

/* Page 3: MaoFan 桌搭时钟 & 触控控制 */
static void render_page_desk(const mf_state_t *st, const struct tm *tm_now,
                             int brightness_pct, bool flash_brightness) {
    fb_clear(RGB(0, 0, 0));
    draw_header(RGB(251, 146, 60), "MaoFan");
    draw_text_right(&font_13, 166, 20, "云帆 V7", RGB(203, 213, 225));

    /* Glowing Cat Emblem Box (larger 62x62 centerpiece) */
    draw_rrect_glow(55, 42, 62, 62, 16.0f,
                    RGB(26, 16, 10), RGB(132, 60, 18), 0.78f,
                    86.0f, 73.0f, 46.0f,
                    RGB(251, 146, 60), 155);
    draw_icon(&icon_cat_lg, 66, 51, RGB(251, 146, 60), 255);

    /* Big Clock HH:MM */
    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", tm_now->tm_hour, tm_now->tm_min);
    draw_text_center(&font_46, 86, 160, hm, RGB(255, 255, 255));

    /* Date & Weekday */
    static const char *wk[] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
    char date_str[32];
    snprintf(date_str, sizeof(date_str), "%d月%d日 · %s",
             tm_now->tm_mon + 1, tm_now->tm_mday, wk[tm_now->tm_wday % 7]);
    draw_text_center(&font_15, 86, 186, date_str, RGB(203, 213, 225));

    /* Live Status Pill */
    char pill[40];
    if (st->cpu_temp > 0) {
        snprintf(pill, sizeof(pill), "%d 台在线 · %d°", st->online_clients, st->cpu_temp);
    } else {
        snprintf(pill, sizeof(pill), "%d 台在线", st->online_clients);
    }
    int text_w = measure_text(&font_13, pill);
    int pw = text_w + 32;
    if (pw < 112) pw = 112;
    if (pw > 162) pw = 162;
    int px = 86 - pw / 2;
    draw_rrect(px, 199, pw, 29, 14.5f, RGB(12, 17, 26), true, RGB(44, 58, 82));
    int content_x = 86 - (text_w + 11) / 2;
    draw_circle((float)(content_x + 3), 213.5f, 3.2f, RGB(52, 211, 153), 255);
    draw_text(&font_13, content_x + 11, 218, pill, RGB(241, 245, 249));

    /* Two spacious tactile touch buttons (78x44, crisp 15px font) */
    rgb_t br_border = flash_brightness ? RGB(251, 191, 36) : RGB(48, 64, 92);
    draw_rrect(5, 244, 78, 44, 12.0f, RGB(15, 22, 34), true, br_border);
    if (flash_brightness) {
        char btxt[16];
        snprintf(btxt, sizeof(btxt), "☀ %d%%", brightness_pct);
        draw_text_center(&font_15, 44, 272, btxt, RGB(251, 191, 36));
    } else {
        draw_text_center(&font_15, 44, 272, "☀ 亮度", RGB(241, 245, 249));
    }

    draw_rrect(89, 244, 78, 44, 12.0f, RGB(15, 22, 34), true, RGB(48, 64, 92));
    draw_text_center(&font_15, 128, 272, "☾ 息屏", RGB(241, 245, 249));

    draw_page_dots(3);
}

static void render_page(int page, const mf_state_t *st, const struct tm *tm_now,
                        int brightness_pct, bool flash_brightness) {
    switch (page) {
        case 0: render_page_traffic(st, tm_now); break;
        case 1: render_page_network(st); break;
        case 2: render_page_hardware(st); break;
        default: render_page_desk(st, tm_now, brightness_pct, flash_brightness); break;
    }
}

/* Save current backbuffer as PPM (for visual verification / screenshots) */
static bool save_ppm(const char *path) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    fprintf(fp, "P6\n%d %d\n255\n", SCR_W, SCR_H);
    uint8_t row[SCR_W * 3];
    for (int y = 0; y < SCR_H; y++) {
        for (int x = 0; x < SCR_W; x++) {
            uint8_t r, g, b;
            unpack565(g_fb[y * SCR_W + x], &r, &g, &b);
            row[x * 3 + 0] = r;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = b;
        }
        fwrite(row, 1, sizeof(row), fp);
    }
    fclose(fp);
    return true;
}

static void fill_demo_state(mf_state_t *st) {
    memset(st, 0, sizeof(*st));
    st->wan_up = true;
    st->tx_bps = 8.55f * 1024.0f * 1024.0f;
    st->rx_bps = 60.3f * 1024.0f * 1024.0f;
    static const float tx_s[HIST_LEN] = {
        1.2f, 1.8f, 2.5f, 3.1f, 2.2f, 1.9f, 2.8f, 4.1f, 3.5f, 3.9f, 5.0f, 4.2f,
        5.8f, 6.2f, 5.1f, 6.9f, 7.6f, 6.4f, 8.2f, 7.1f, 8.8f, 8.0f, 8.4f, 8.55f
    };
    static const float rx_s[HIST_LEN] = {
        12.0f, 18.0f, 15.0f, 22.0f, 26.0f, 20.0f, 28.0f, 36.0f, 30.0f, 41.0f, 45.0f, 39.0f,
        51.0f, 48.0f, 55.0f, 52.0f, 61.0f, 58.0f, 63.0f, 56.0f, 59.0f, 62.0f, 58.0f, 60.3f
    };
    for (int i = 0; i < HIST_LEN; i++) {
        st->tx_hist[i] = tx_s[i] * 1024.0f * 1024.0f;
        st->rx_hist[i] = rx_s[i] * 1024.0f * 1024.0f;
    }
    st->today_bytes = (uint64_t)(1.62 * 1024.0 * 1024.0 * 1024.0);
    strcpy(st->nat_type, "full-cone");
    st->gw_latency_ms = 0.6f;
    st->hw_offload = 2;
    st->fullcone = 1;
    strcpy(st->tcp_cc, "CUBIC");
    st->cpu_cores = 3;
    st->cpu_pct = 12;
    st->mem_pct = 46;
    st->flash_pct = 10;
    st->cpu_temp = 54;
    st->wifi_temp = 55;
    st->online_clients = 5;
}

/* =========================================================================
 * Linux Framebuffer, Backlight & Touchscreen Daemon
 * ========================================================================= */

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static int g_bl_max = 120;
static int g_fb_fd = -1;

static void bl_set(int brightness, bool power_on) {
    char buf[16];
    if (brightness < 20) brightness = 20;
    if (brightness > g_bl_max) brightness = g_bl_max;
    if (power_on) {
#ifdef __linux__
        if (g_fb_fd >= 0) {
            ioctl(g_fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);
        }
#endif
        write_str_file("/sys/class/graphics/fb0/blank", "0\n");
        write_str_file(BL_POWER_PATH, "0\n");
        snprintf(buf, sizeof(buf), "%d\n", brightness);
        write_str_file(BL_BRIGHTNESS_PATH, buf);
    } else {
        write_str_file(BL_POWER_PATH, "4\n");
#ifdef __linux__
        if (g_fb_fd >= 0) {
            ioctl(g_fb_fd, FBIOBLANK, FB_BLANK_POWERDOWN);
        }
#endif
    }
}

static void flush_to_fb(uint16_t *fb_map, int rotate_deg) {
    if (rotate_deg == 180) {
        int n = SCR_W * SCR_H;
        for (int i = 0; i < n; i++) {
            fb_map[i] = g_fb[n - 1 - i];
        }
    } else {
        memcpy(fb_map, g_fb, sizeof(g_fb));
    }
}

static void load_openwrt_tz(void) {
    if (getenv("TZ") && getenv("TZ")[0]) {
        tzset();
        return;
    }
    static const char *paths[] = { "/tmp/TZ", "/etc/TZ" };
    for (size_t i = 0; i < 2; i++) {
        char *buf = read_file_buf(paths[i], 64, NULL);
        if (buf) {
            size_t len = strlen(buf);
            while (len > 0 && isspace((unsigned char)buf[len - 1])) buf[--len] = '\0';
            if (len > 0) {
                setenv("TZ", buf, 1);
                tzset();
                free(buf);
                return;
            }
            free(buf);
        }
    }
    tzset();
}

int main(int argc, char **argv) {
    int brightness = 120;
    int sleep_sec = 0;
    int page = 0;
    int rotate_deg = 0;
    bool flip_touch = false;
    const char *dump_demo_dir = NULL;
    const char *dump_live_dir = NULL;

    load_openwrt_tz();

    int opt;
    while ((opt = getopt(argc, argv, "b:s:p:r:fD:L:h")) != -1) {
        switch (opt) {
            case 'b': brightness = atoi(optarg); break;
            case 's': sleep_sec = atoi(optarg); break;
            case 'p': page = atoi(optarg) % NUM_PAGES; if (page < 0) page = 0; break;
            case 'r': rotate_deg = atoi(optarg); break;
            case 'f': flip_touch = true; break;
            case 'D': dump_demo_dir = optarg; break;
            case 'L': dump_live_dir = optarg; break;
            default:
                fprintf(stderr, "Usage: %s [-b brightness] [-s sleep_sec] [-p page] [-r 0|180] [-f] [-D demo_dir] [-L live_dir]\n", argv[0]);
                return 1;
        }
    }

    if (dump_demo_dir) {
        mf_state_t demo;
        fill_demo_state(&demo);
        struct tm tm_demo;
        memset(&tm_demo, 0, sizeof(tm_demo));
        tm_demo.tm_mon = 11; /* Dec */
        tm_demo.tm_mday = 25;
        tm_demo.tm_wday = 5; /* Fri */
        tm_demo.tm_hour = 0;
        tm_demo.tm_min = 40;
        for (int p = 0; p < NUM_PAGES; p++) {
            render_page(p, &demo, &tm_demo, 100, false);
            char outp[256];
            snprintf(outp, sizeof(outp), "%s/page_%d.ppm", dump_demo_dir, p);
            if (!save_ppm(outp)) {
                fprintf(stderr, "Failed to write %s\n", outp);
                return 1;
            }
        }
        return 0;
    }

    if (dump_live_dir) {
        mf_state_t st;
        memset(&st, 0, sizeof(st));
        st.cpu_cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
        if (st.cpu_cores < 1) st.cpu_cores = 1;
        st.gw_latency_ms = -1.0f;
        st.cpu_temp = -1;
        st.wifi_temp = -1;
        strcpy(st.nat_type, "unknown");
        strcpy(st.tcp_cc, "CUBIC");
        poll_all(&st, true);
        usleep(400000);
        poll_all(&st, false);
        time_t tnow = time(NULL);
        struct tm tm_now;
        localtime_r(&tnow, &tm_now);
        for (int p = 0; p < NUM_PAGES; p++) {
            render_page(p, &st, &tm_now, 100, false);
            char outp[256];
            snprintf(outp, sizeof(outp), "%s/live_%d.ppm", dump_live_dir, p);
            if (!save_ppm(outp)) {
                fprintf(stderr, "Failed to write %s\n", outp);
                return 1;
            }
        }
        return 0;
    }

#ifndef __linux__
    fprintf(stderr, "Live framebuffer mode requires Linux. Use -D <dir> on macOS for preview.\n");
    return 1;
#else
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGCHLD, SIG_IGN);

    uint64_t bm = 0;
    if (read_u64_file(BL_MAX_PATH, &bm) && bm >= 10 && bm <= 4096) {
        g_bl_max = (int)bm;
    }

    int fb_fd = open("/dev/fb0", O_RDWR);
    if (fb_fd < 0) {
        perror("open /dev/fb0");
        return 1;
    }
    g_fb_fd = fb_fd;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        perror("ioctl fb0");
        close(fb_fd);
        return 1;
    }
    if (vinfo.xres != SCR_W || vinfo.yres != SCR_H || vinfo.bits_per_pixel != 16) {
        fprintf(stderr, "Unsupported fb0 geometry: %ux%u %ubpp\n",
                vinfo.xres, vinfo.yres, vinfo.bits_per_pixel);
        close(fb_fd);
        return 1;
    }

    uint16_t *fb_map = mmap(NULL, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_map == MAP_FAILED) {
        perror("mmap fb0");
        close(fb_fd);
        return 1;
    }

    int touch_fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (touch_fd < 0) {
        fprintf(stderr, "Warning: cannot open /dev/input/event0 (%s), running display-only\n", strerror(errno));
    }

    /* Brightness presets: 100%, 60%, 25% */
    const int br_levels[3] = { g_bl_max, (g_bl_max * 60) / 100, (g_bl_max * 25) / 100 };
    const int br_pcts[3] = { 100, 60, 25 };
    int br_idx = 0;
    if (brightness <= br_levels[2] + 5) br_idx = 2;
    else if (brightness <= br_levels[1] + 10) br_idx = 1;
    brightness = br_levels[br_idx];

    bool screen_on = true;
    bl_set(brightness, true);

    mf_state_t st;
    memset(&st, 0, sizeof(st));
    st.cpu_cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (st.cpu_cores < 1) st.cpu_cores = 1;
    st.gw_latency_ms = -1.0f;
    st.cpu_temp = -1;
    st.wifi_temp = -1;
    strcpy(st.nat_type, "unknown");
    strcpy(st.tcp_cc, "CUBIC");

    poll_all(&st, true);

    double last_draw = 0.0;
    double last_touch = mono_now();
    double br_flash_until = 0.0;
    bool need_redraw = true;

    /* Touch tracking
     * GL-VB7200BE CST353X hardware calibration (matches gl_screen lv_evdev_set_calibration):
     *   X: 0..171 (normal left->right)
     *   Y: 319..0 (inverted: raw 319 = top, raw 0 = bottom -> screen_y = 319 - raw_y)
     *   cst353x emits ABS_X, ABS_Y, ABS_MT_TRACKING_ID, BTN_TOUCH(1) in that order.
     */
    bool invert_y = !flip_touch;
    bool touching = false;
    int cur_x = 0, cur_y = 0;
    int start_x = 0, start_y = 0;
    bool seen_abs = false;

    while (g_running) {
        double now = mono_now();

        /* Idle auto-sleep */
        if (sleep_sec > 0 && screen_on && (now - last_touch) >= (double)sleep_sec) {
            screen_on = false;
            bl_set(brightness, false);
        }

        /* 1-second data refresh + redraw */
        if (screen_on && (need_redraw || (now - last_draw) >= 1.0)) {
            if ((now - last_draw) >= 0.95) {
                poll_all(&st, false);
            }
            time_t tnow = time(NULL);
            struct tm tm_now;
            localtime_r(&tnow, &tm_now);
            render_page(page, &st, &tm_now, br_pcts[br_idx], now < br_flash_until);
            flush_to_fb(fb_map, rotate_deg);
            last_draw = now;
            need_redraw = false;
        }

        /* Multiplex touch input with 100ms timeout */
        if (touch_fd >= 0) {
            struct pollfd pfd = { .fd = touch_fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, 100);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                struct input_event ev;
                while (read(touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_ABS) {
                        if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X) {
                            cur_x = ev.value;
                            if (cur_x < 0) cur_x = 0;
                            if (cur_x >= SCR_W) cur_x = SCR_W - 1;
                            if (!touching) seen_abs = true;
                            else if (!seen_abs) { start_x = cur_x; }
                        } else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y) {
                            int yv = invert_y ? (SCR_H - 1 - ev.value) : ev.value;
                            if (yv < 0) yv = 0;
                            if (yv >= SCR_H) yv = SCR_H - 1;
                            cur_y = yv;
                            if (!touching) seen_abs = true;
                            else if (!seen_abs) { start_y = cur_y; }
                        }
                    } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                        if (ev.value == 1) {
                            touching = true;
                            start_x = cur_x;
                            start_y = cur_y;
                        } else if (ev.value == 0 && touching) {
                            touching = false;
                            seen_abs = false;
                            last_touch = mono_now();

                            if (!screen_on) {
                                /* First tap while asleep just wakes display cleanly */
                                screen_on = true;
                                bl_set(brightness, true);
                                need_redraw = true;
                                continue;
                            }

                            int dx = cur_x - start_x;
                            int dy = cur_y - start_y;
                            if (abs(dx) >= 28 && abs(dx) > abs(dy)) {
                                if (dx < 0) page = (page + 1) % NUM_PAGES;
                                else page = (page + NUM_PAGES - 1) % NUM_PAGES;
                                need_redraw = true;
                            } else if (abs(dx) < 28 && abs(dy) < 32) {
                                /* Tap: use finger-down coordinate (start_x, start_y) to resist lift-off drift */
                                int tx = start_x;
                                int ty = start_y;
                                if (page == 3) {
                                    if (ty >= 236 && ty <= 298 && tx <= 85) {
                                        /* Brightness cycle */
                                        br_idx = (br_idx + 1) % 3;
                                        brightness = br_levels[br_idx];
                                        bl_set(brightness, true);
                                        br_flash_until = mono_now() + 2.0;
                                        need_redraw = true;
                                    } else if (ty >= 236 && ty <= 298 && tx >= 86) {
                                        /* Sleep screen */
                                        screen_on = false;
                                        bl_set(brightness, false);
                                    } else if (tx >= 122 && ty < 220) {
                                        page = (page + 1) % NUM_PAGES;
                                        need_redraw = true;
                                    } else if (tx <= 50 && ty < 220) {
                                        page = (page + NUM_PAGES - 1) % NUM_PAGES;
                                        need_redraw = true;
                                    }
                                } else {
                                    /* Tap left/right edge on info pages also flips page smoothly */
                                    if (tx >= 118) {
                                        page = (page + 1) % NUM_PAGES;
                                        need_redraw = true;
                                    } else if (tx <= 54) {
                                        page = (page + NUM_PAGES - 1) % NUM_PAGES;
                                        need_redraw = true;
                                    }
                                }
                            }
                        }
                    } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        if (touching && !seen_abs) {
                            seen_abs = true;
                        }
                    }
                }
            }
        } else {
            usleep(100000);
        }
    }

    if (touch_fd >= 0) close(touch_fd);
    munmap(fb_map, finfo.smem_len);
    close(fb_fd);
    return 0;
#endif
}

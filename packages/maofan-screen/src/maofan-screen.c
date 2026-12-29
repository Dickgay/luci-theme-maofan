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

static void draw_vline(int x, int y0, int y1, rgb_t c, uint8_t a) {
    if ((unsigned)x >= SCR_W) return;
    if (y0 < 0) y0 = 0;
    if (y1 > SCR_H) y1 = SCR_H;
    for (int y = y0; y < y1; y++) blend_px(x, y, c, a);
}

static void draw_aa_segment(float x0, float y0, float x1, float y1, float half_w, rgb_t c) {
    int bx0 = (int)floorf((x0 < x1 ? x0 : x1) - half_w - 2.0f);
    int by0 = (int)floorf((y0 < y1 ? y0 : y1) - half_w - 2.0f);
    int bx1 = (int)ceilf((x0 > x1 ? x0 : x1) + half_w + 2.0f);
    int by1 = (int)ceilf((y0 > y1 ? y0 : y1) + half_w + 2.0f);
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > SCR_W) bx1 = SCR_W;
    if (by1 > SCR_H) by1 = SCR_H;
    float vx = x1 - x0, vy = y1 - y0;
    float vlen2 = vx * vx + vy * vy;
    for (int py = by0; py < by1; py++) {
        for (int px = bx0; px < bx1; px++) {
            float fx = px + 0.5f, fy = py + 0.5f;
            float t = vlen2 > 1e-6f ? clampf(((fx - x0) * vx + (fy - y0) * vy) / vlen2, 0.0f, 1.0f) : 0.0f;
            float dx = fx - (x0 + vx * t);
            float dy = fy - (y0 + vy * t);
            float d = sqrtf(dx * dx + dy * dy) - half_w;
            if (d < 0.7f) {
                float cov = clampf(0.5f - d, 0.0f, 1.0f);
                blend_px(px, py, c, (uint8_t)(cov * 255.0f + 0.5f));
            }
        }
    }
}

/* Frameless smooth dual-curve waveform (V5 Page 0: orange RX + sky-blue TX) */
static void draw_dual_waveform(int x_left, int y_top, int w, int h,
                               const float *rx_s, const float *tx_s, int n,
                               rgb_t rx_c, rgb_t tx_c) {
    if (n < 2 || w < 8 || h < 8) return;
    float max_v = 12800.0f; /* 100 Kbps floor so idle stays calm */
    for (int i = 0; i < n; i++) {
        if (rx_s[i] > max_v) max_v = rx_s[i];
        if (tx_s[i] > max_v) max_v = tx_s[i];
    }
    max_v *= 1.15f;

    int x_right = x_left + w - 1;
    int y_bot = y_top + h - 1;
    float rx_x[HIST_LEN], rx_y[HIST_LEN], tx_y[HIST_LEN];
    for (int i = 0; i < n; i++) {
        rx_x[i] = x_left + (float)(x_right - x_left) * (float)i / (float)(n - 1);
        float fr = clampf(rx_s[i] / max_v, 0.0f, 1.0f);
        float ft = clampf(tx_s[i] / max_v, 0.0f, 1.0f);
        rx_y[i] = (float)(y_bot - 4) - fr * (float)(h - 7);
        tx_y[i] = (float)(y_bot - 2) - ft * (float)(h - 7);
    }

    /* Subtle area fills (download first, upload second) */
    for (int layer = 0; layer < 2; layer++) {
        const float *ys = layer == 0 ? rx_y : tx_y;
        rgb_t col = layer == 0 ? rx_c : tx_c;
        float top_alpha = layer == 0 ? 0.22f : 0.16f;
        for (int px = x_left; px <= x_right; px++) {
            float u = (float)(px - x_left) / (float)(x_right - x_left) * (float)(n - 1);
            int idx = (int)u;
            if (idx >= n - 1) idx = n - 2;
            float frac = u - (float)idx;
            float sy = ys[idx] + (ys[idx + 1] - ys[idx]) * frac;
            int y_start = (int)floorf(sy);
            if (y_start < y_top) y_start = y_top;
            for (int py = y_start; py <= y_bot; py++) {
                float depth = clampf((float)(py - sy) / (float)(y_bot - sy + 1.0f), 0.0f, 1.0f);
                float alpha = top_alpha * (1.0f - depth * 0.92f);
                if (py == y_start) alpha *= clampf((py + 1.0f) - sy, 0.0f, 1.0f);
                if (alpha > 0.008f) blend_px(px, py, col, (uint8_t)(alpha * 255.0f + 0.5f));
            }
        }
    }

    /* Crisp anti-aliased curves on top */
    for (int i = 0; i < n - 1; i++) {
        draw_aa_segment(rx_x[i], rx_y[i], rx_x[i + 1], rx_y[i + 1], 1.0f, rx_c);
        draw_aa_segment(rx_x[i], tx_y[i], rx_x[i + 1], tx_y[i + 1], 0.9f, tx_c);
    }
}

/* Open-bottom circular arc gauge (240 deg sweep, start=150 deg -> end=390 deg clockwise)
 * with bright white tip dot pointer */
static void draw_arc_gauge(float cx, float cy, float radius, float stroke_w,
                           float frac, rgb_t track_c, rgb_t start_c, rgb_t end_c) {
    frac = clampf(frac, 0.0f, 1.0f);
    float half_w = stroke_w * 0.5f;
    float start_deg = 150.0f;
    float total_deg = 240.0f;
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

    /* Crisp bright white pointer dot at the tip of the progress arc */
    if (frac > 0.005f) {
        draw_circle(fx, fy, 2.3f, RGB(255, 255, 255), 255);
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
    bool use_wan_sample;

    float rx_bps; /* download bytes/sec */
    float tx_bps; /* upload bytes/sec */
    float rx_hist[HIST_LEN];
    float tx_hist[HIST_LEN];
    bool hist_seeded;

    uint64_t today_bytes;

    /* Network / NAT */
    char nat_type[32];     /* full-cone, restricted, port-restricted, symmetric, open, unknown */
    char wan_mode[24];     /* DHCP 动态 / PPPoE 拨号 / 静态 IP / 无线中继 / 蜂窝网络 / USB 共享 / 未连接 */
    int ipv4_state;        /* 0=none, 1=private/intranet, 2=public */
    bool has_ipv6;         /* true if any non-lo global unicast 2000::/3 IPv6 exists */
    int active_conns;      /* /proc/sys/net/netfilter/nf_conntrack_count */
    float gw_latency_ms;   /* <0 if unavailable */
    int hw_offload;        /* 0=off, 1=sw, 2=hw */
    int fullcone;          /* 0=off, 1=on */
    char tcp_cc[24];       /* cubic, bbr, reno */
    uint64_t uptime_sec;   /* system uptime from /proc/uptime */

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
    st->use_wan_sample = false;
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

    /* PPPoE counters may miss offloaded traffic. Use the same fresh, reconciled
     * sample as LuCI for those links, keeping sysfs baselines warm for fallback. */
    bool pppoe = false;
    for (int i = 0; i < st->wan_dev_count; ++i)
        if (strncmp(st->wan_devs[i], "pppoe-", 6) == 0) pppoe = true;
    const char *wl = strstr(buf, "\"wan_latest\"");
    double updated, interval, stamp, rx, tx;
    double now = (double)time(NULL);
    if (wl && json_get_double(buf, "updated", &updated) &&
        json_get_double(buf, "interval", &interval) && interval >= 1 && interval <= 30 &&
        json_get_double(wl, "time", &stamp) && stamp == updated &&
        now >= stamp && now - stamp <= 2 * interval &&
        json_get_double(wl, "rx", &rx) && rx >= 0 &&
        json_get_double(wl, "tx", &tx) && tx >= 0) {
        st->use_wan_sample = pppoe;
        if (pppoe || !st->has_prev_bytes) {
            st->rx_bps = (float)rx;
            st->tx_bps = (float)tx;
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
        if (!st->use_wan_sample) {
            st->rx_bps = (float)(drx / dt);
            st->tx_bps = (float)(dtx / dt);
        }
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

static bool is_public_ipv4(const char *ip) {
    unsigned int a = 0, b = 0, c = 0, d = 0;
    if (!ip || sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    if (a == 0 || a == 10 || a == 127 || a >= 224) return false;
    if (a == 100 && b >= 64 && b <= 127) return false; /* CGNAT */
    if (a == 169 && b == 254) return false;
    if (a == 172 && b >= 16 && b <= 31) return false;
    if (a == 192 && b == 168) return false;
    if (a == 192 && b == 0 && c == 2) return false;
    if (a == 198 && (b == 18 || b == 19)) return false;
    return true;
}

static void uci_match_net_sec(bool in_iface, const char *cur_sec, const char *cur_proto,
                              const char *cur_dev, const char *dev,
                              char *wan_proto, size_t wp_sz,
                              char *matched_proto, size_t mp_sz,
                              char *matched_sec, size_t ms_sz) {
    if (!in_iface || !cur_sec[0]) return;
    if (strcmp(cur_sec, "wan") == 0 && cur_proto[0]) {
        snprintf(wan_proto, wp_sz, "%s", cur_proto);
    }
    if (dev[0] && cur_dev[0] && strcmp(cur_dev, dev) == 0 && cur_proto[0]) {
        snprintf(matched_proto, mp_sz, "%s", cur_proto);
        snprintf(matched_sec, ms_sz, "%s", cur_sec);
    }
}

static void detect_wan_mode(mf_state_t *st) {
    if (!st->wan_up) {
        strcpy(st->wan_mode, "未连接");
        return;
    }

    char dev[32] = "";
    if (st->wan_dev_count > 0 && st->wan_devs[0][0]) {
        snprintf(dev, sizeof(dev), "%s", st->wan_devs[0]);
    } else {
        /* Fallback: default route interface from /proc/net/route */
        FILE *rfp = fopen("/proc/net/route", "r");
        if (rfp) {
            char line[256];
            if (fgets(line, sizeof(line), rfp)) {
                while (fgets(line, sizeof(line), rfp)) {
                    char iface[32], dest[16];
                    if (sscanf(line, "%31s %15s", iface, dest) == 2 && strcmp(dest, "00000000") == 0) {
                        snprintf(dev, sizeof(dev), "%s", iface);
                        break;
                    }
                }
            }
            fclose(rfp);
        }
    }

    /* Fast device-level classification */
    if (strncmp(dev, "pppoe-", 6) == 0) {
        strcpy(st->wan_mode, "PPPoE 拨号");
        return;
    }
    if (dev[0]) {
        char wpath1[96], wpath2[96];
        snprintf(wpath1, sizeof(wpath1), "/sys/class/net/%s/wireless", dev);
        snprintf(wpath2, sizeof(wpath2), "/sys/class/net/%s/phy80211", dev);
        if (access(wpath1, F_OK) == 0 || access(wpath2, F_OK) == 0 ||
            strncmp(dev, "apcli", 5) == 0 || strncmp(dev, "sta", 3) == 0) {
            strcpy(st->wan_mode, "无线中继");
            return;
        }
        if (strncmp(dev, "wwan", 4) == 0 || strncmp(dev, "rmnet", 5) == 0 ||
            strncmp(dev, "qmi", 3) == 0 || strncmp(dev, "ccmni", 5) == 0 ||
            strncmp(dev, "usb4g", 5) == 0) {
            strcpy(st->wan_mode, "蜂窝网络");
            return;
        }
        if (strncmp(dev, "usb", 3) == 0 || strncmp(dev, "rndis", 5) == 0 ||
            strncmp(dev, "eth_tether", 10) == 0) {
            strcpy(st->wan_mode, "USB 共享");
            return;
        }
    }

    /* Inspect /etc/config/network for proto matching dev (or fallback to 'wan') */
    char matched_proto[24] = "";
    char matched_sec[24] = "";
    char wan_proto[24] = "";
    FILE *fp = fopen("/etc/config/network", "r");
    if (fp) {
        char line[256];
        char cur_sec[24] = "";
        char cur_proto[24] = "";
        char cur_dev[32] = "";
        bool in_iface = false;

        while (fgets(line, sizeof(line), fp)) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            if (strncmp(s, "config ", 7) == 0) {
                uci_match_net_sec(in_iface, cur_sec, cur_proto, cur_dev, dev,
                                  wan_proto, sizeof(wan_proto),
                                  matched_proto, sizeof(matched_proto),
                                  matched_sec, sizeof(matched_sec));
                in_iface = false;
                cur_sec[0] = cur_proto[0] = cur_dev[0] = '\0';
                char typ[24] = "", name[24] = "";
                if (sscanf(s + 7, "%23s %23s", typ, name) >= 2 && strcmp(typ, "interface") == 0) {
                    in_iface = true;
                    char *q = name;
                    if (*q == '\'' || *q == '"') q++;
                    size_t l = strlen(q);
                    while (l > 0 && (q[l - 1] == '\'' || q[l - 1] == '"')) q[--l] = '\0';
                    snprintf(cur_sec, sizeof(cur_sec), "%s", q);
                }
            } else if (in_iface && strncmp(s, "option ", 7) == 0) {
                char key[24] = "", val[32] = "";
                if (sscanf(s + 7, "%23s %31s", key, val) == 2) {
                    char *v = val;
                    if (*v == '\'' || *v == '"') v++;
                    size_t l = strlen(v);
                    while (l > 0 && (v[l - 1] == '\'' || v[l - 1] == '"')) v[--l] = '\0';
                    if (strcmp(key, "proto") == 0) snprintf(cur_proto, sizeof(cur_proto), "%s", v);
                    else if (strcmp(key, "device") == 0 || strcmp(key, "ifname") == 0) snprintf(cur_dev, sizeof(cur_dev), "%s", v);
                }
            }
        }
        uci_match_net_sec(in_iface, cur_sec, cur_proto, cur_dev, dev,
                          wan_proto, sizeof(wan_proto),
                          matched_proto, sizeof(matched_proto),
                          matched_sec, sizeof(matched_sec));
        fclose(fp);
    }

    const char *p = matched_proto[0] ? matched_proto : wan_proto;
    if (strcmp(p, "pppoe") == 0) strcpy(st->wan_mode, "PPPoE 拨号");
    else if (strcmp(p, "static") == 0) strcpy(st->wan_mode, "静态 IP");
    else if (strcmp(p, "qmi") == 0 || strcmp(p, "mbim") == 0 || strcmp(p, "ncm") == 0 ||
             strcmp(p, "wwan") == 0 || strcmp(p, "modemmanager") == 0 || strcmp(p, "3g") == 0 ||
             strcmp(p, "lte") == 0 || strcmp(p, "gobinet") == 0) {
        strcpy(st->wan_mode, "蜂窝网络");
    } else if (strcmp(matched_sec, "tethering") == 0) {
        strcpy(st->wan_mode, "USB 共享");
    } else {
        strcpy(st->wan_mode, "DHCP 动态");
    }
}

static void poll_nat_json(mf_state_t *st) {
    char wan_ip[48] = "";
    char pub_ip[48] = "";
    char *buf = read_file_buf("/tmp/maofan-nat.json", 16384, NULL);
    if (buf) {
        if (!json_get_str(buf, "type", st->nat_type, sizeof(st->nat_type))) {
            strcpy(st->nat_type, "unknown");
        }
        json_get_str(buf, "wan_ip", wan_ip, sizeof(wan_ip));
        json_get_str(buf, "public_ip", pub_ip, sizeof(pub_ip));
        free(buf);
    }

    if (!st->wan_up) {
        st->ipv4_state = 0;
    } else if (wan_ip[0] && is_public_ipv4(wan_ip) && (!pub_ip[0] || strcmp(wan_ip, pub_ip) == 0)) {
        st->ipv4_state = 2; /* public IPv4 */
    } else {
        st->ipv4_state = 1; /* private / CGNAT IPv4 */
    }

    detect_wan_mode(st);

    /* Active conntrack sessions from /proc/sys/net/netfilter/nf_conntrack_count */
    uint64_t ct = 0;
    if (read_u64_file("/proc/sys/net/netfilter/nf_conntrack_count", &ct)) {
        st->active_conns = (int)ct;
    }

    /* Check global unicast IPv6 (2000::/3, scope=00) from /proc/net/if_inet6 */
    st->has_ipv6 = false;
    FILE *fp = fopen("/proc/net/if_inet6", "r");
    if (fp) {
        char line[160];
        while (fgets(line, sizeof(line), fp)) {
            char hex[40], dev[32];
            unsigned int idx = 0, plen = 0, scope = 0, flags = 0;
            if (sscanf(line, "%39s %x %x %x %x %31s", hex, &idx, &plen, &scope, &flags, dev) == 6) {
                if (scope == 0 && strcmp(dev, "lo") != 0 && (hex[0] == '2' || hex[0] == '3')) {
                    st->has_ipv6 = true;
                    break;
                }
            }
        }
        fclose(fp);
    }

    /* System uptime from /proc/uptime */
    fp = fopen("/proc/uptime", "r");
    if (fp) {
        double up = 0.0;
        if (fscanf(fp, "%lf", &up) == 1 && up > 0.0) {
            st->uptime_sec = (uint64_t)up;
        }
        fclose(fp);
    }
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

static void format_rate_bits(float bytes_per_sec, char *num_out, size_t nsz, const char **unit_out) {
    float bits = bytes_per_sec > 0.0f ? bytes_per_sec * 8.0f : 0.0f;
    if (bits >= 1000.0f * 1000.0f * 1000.0f) {
        float v = bits / (1000.0f * 1000.0f * 1000.0f);
        snprintf(num_out, nsz, v >= 10.0f ? "%.1f" : "%.2f", v);
        *unit_out = "Gbps";
    } else if (bits >= 1000.0f * 1000.0f) {
        float v = bits / (1000.0f * 1000.0f);
        if (v >= 100.0f) snprintf(num_out, nsz, "%.0f", v);
        else snprintf(num_out, nsz, "%.1f", v);
        *unit_out = "Mbps";
    } else if (bits >= 1000.0f) {
        float v = bits / 1000.0f;
        if (v >= 100.0f) snprintf(num_out, nsz, "%.0f", v);
        else snprintf(num_out, nsz, "%.1f", v);
        *unit_out = "Kbps";
    } else {
        snprintf(num_out, nsz, "%.0f", bits);
        *unit_out = "bps";
    }
}

static void format_bytes_short(uint64_t b, char *out, size_t sz) {
    double v = (double)b;
    if (v >= 1024.0 * 1024.0 * 1024.0 * 1024.0) {
        snprintf(out, sz, "%.2fT", v / (1024.0 * 1024.0 * 1024.0 * 1024.0));
    } else if (v >= 1024.0 * 1024.0 * 1024.0) {
        double g = v / (1024.0 * 1024.0 * 1024.0);
        snprintf(out, sz, g >= 100.0 ? "%.1fG" : "%.2fG", g);
    } else if (v >= 1024.0 * 1024.0) {
        double m = v / (1024.0 * 1024.0);
        snprintf(out, sz, m >= 100.0 ? "%.0fM" : "%.1fM", m);
    } else if (v >= 1024.0) {
        snprintf(out, sz, "%.0fK", v / 1024.0);
    } else {
        snprintf(out, sz, "%lluB", (unsigned long long)b);
    }
}

/* =========================================================================
 * UI Rendering — MaoFan Screen V6 (172x320 Final Refined MaoFan Dark IPS)
 * ========================================================================= */

static void draw_v6_header(const char *title) {
    draw_text(&font_14, 12, 24, title, RGB(163, 174, 191));
    draw_hline(12, 160, 34, RGB(30, 35, 43), 255);
}

static void draw_page_dots(int active_page) {
    /* 4 centered 4x4px dots, 6px gap -> 10px pitch (centers: 71, 81, 91, 101) */
    float x = 71.0f;
    float y = 308.0f;
    for (int i = 0; i < NUM_PAGES; i++) {
        rgb_t col = (i == active_page) ? RGB(238, 241, 245) : RGB(61, 68, 82);
        draw_circle(x, y, 2.0f, col, 255);
        x += 10.0f;
    }
}

/* Page 0: 实时流量 */
static void draw_rate_block(int y_lbl, int y_val, const char *arrow, const char *label,
                            float bytes_per_sec, rgb_t accent) {
    char num[16];
    const char *unit = "Mbps";
    format_rate_bits(bytes_per_sec, num, sizeof(num), &unit);

    draw_text(&font_13, 12, y_lbl, arrow, accent);
    draw_text(&font_13, 25, y_lbl, label, RGB(139, 149, 165));

    const mf_font_t *vf = &font_38;
    int nw = measure_text(vf, num);
    int uw = measure_text(&font_13, unit);
    if (nw + 5 + uw > 148) {
        vf = &font_30;
        nw = measure_text(vf, num);
    }
    draw_text(vf, 12, y_val, num, accent);
    draw_text(&font_13, 12 + nw + 5, y_val - 1, unit, RGB(124, 134, 150));
}

static void render_page_traffic(const mf_state_t *st, const struct tm *tm_now) {
    (void)tm_now;
    fb_clear(RGB(0, 0, 0));
    draw_v6_header("实时流量");

    /* Download (warm orange #f39c4b) & Upload (MaoFan cyan #3ccae0) */
    draw_rate_block(55,  94, "↓", "下载", st->rx_bps, RGB(243, 156, 75));
    draw_rate_block(120, 159, "↑", "上传", st->tx_bps, RGB(60, 202, 224));

    /* Mid hairline + Dual Waveform with soft translucent area fill */
    draw_hline(12, 160, 175, RGB(30, 35, 43), 255);
    draw_dual_waveform(12, 186, 148, 82, st->rx_hist, st->tx_hist, HIST_LEN,
                       RGB(243, 156, 75), RGB(60, 202, 224));

    /* Footer: Today Total + Online Clients */
    char today_s[24], cli_s[24], bstr[16];
    format_bytes_short(st->today_bytes, bstr, sizeof(bstr));
    snprintf(today_s, sizeof(today_s), "今日 %s", bstr);
    snprintf(cli_s, sizeof(cli_s), "%d 台在线", st->online_clients);
    draw_text(&font_13, 12, 291, today_s, RGB(168, 178, 194));
    draw_text_right(&font_13, 160, 291, cli_s, RGB(168, 178, 194));

    draw_page_dots(0);
}

/* Page 1: 网络状态 */
static void render_page_network(const mf_state_t *st) {
    fb_clear(RGB(0, 0, 0));
    draw_v6_header("网络状态");

    const char *nat_big = "检测中";
    rgb_t accent = RGB(139, 149, 165);

    if (!st->wan_up) {
        nat_big = "离线";
        accent = RGB(255, 107, 114);
    } else if (strcmp(st->nat_type, "full-cone") == 0) {
        nat_big = "NAT1";
        accent = RGB(82, 220, 139);
    } else if (strcmp(st->nat_type, "open") == 0) {
        nat_big = "公网";
        accent = RGB(82, 220, 139);
    } else if (strcmp(st->nat_type, "restricted") == 0) {
        nat_big = "NAT2";
        accent = RGB(60, 202, 224);
    } else if (strcmp(st->nat_type, "port-restricted") == 0) {
        nat_big = "NAT3";
        accent = RGB(245, 205, 100);
    } else if (strcmp(st->nat_type, "symmetric") == 0) {
        nat_big = "NAT4";
        accent = RGB(255, 107, 114);
    }

    /* Centered 40px compact Hero NAT (no space, no trailing dot) */
    draw_text_center(&font_40, 86, 86, nat_big, accent);

    /* Centered WAN Access Mode Pill */
    const char *mode_s = (st->wan_up && st->wan_mode[0]) ? st->wan_mode : "未连接";
    int mw = measure_text(&font_14, mode_s);
    int pill_w = mw + 34; /* 11px padL + 6px dot + 6px gap + mw + 11px padR */
    if (pill_w > 148) pill_w = 148;
    int pill_x = 86 - pill_w / 2;
    int pill_y = 99;
    int pill_h = 28;

    if (st->wan_up) {
        /* rgba(60,202,224,0.14) over black = RGB(8,28,31); 1px border rgba(88,213,232,0.28) */
        draw_rrect_grad(pill_x, pill_y, pill_w, pill_h, 14.0f,
                        RGB(8, 28, 31), RGB(8, 28, 31),
                        true, RGB(88, 213, 232), 72);
        draw_circle((float)(pill_x + 14), (float)(pill_y + 14), 3.0f, RGB(60, 202, 224), 255);
        draw_text(&font_14, pill_x + 23, pill_y + 19, mode_s, RGB(88, 213, 232));
    } else {
        draw_rrect_grad(pill_x, pill_y, pill_w, pill_h, 14.0f,
                        RGB(20, 24, 31), RGB(20, 24, 31),
                        true, RGB(126, 136, 153), 64);
        draw_circle((float)(pill_x + 14), (float)(pill_y + 14), 3.0f, RGB(126, 136, 153), 255);
        draw_text(&font_14, pill_x + 23, pill_y + 19, mode_s, RGB(139, 149, 165));
    }

    /* Middle IP Status Row: ● 内网 v4 | ● 无 v6 */
    const char *v4_lbl = st->ipv4_state == 2 ? "公网 v4" : (st->ipv4_state == 1 ? "内网 v4" : "无 v4");
    rgb_t v4_c = st->ipv4_state == 2 ? RGB(82, 220, 139) :
                 (st->ipv4_state == 1 ? RGB(245, 205, 100) : RGB(126, 136, 153));
    const char *v6_lbl = st->has_ipv6 ? "有 v6" : "无 v6";
    rgb_t v6_c = st->has_ipv6 ? RGB(82, 220, 139) : RGB(126, 136, 153);

    int w_v4 = 10 + measure_text(&font_13, v4_lbl);
    int w_v6 = 10 + measure_text(&font_13, v6_lbl);
    int row_w = w_v4 + 16 + w_v6; /* 8px + 1px + 7px */
    int rx0 = 86 - row_w / 2;

    draw_circle((float)(rx0 + 3), 149.0f, 2.8f, v4_c, 255);
    draw_text(&font_13, rx0 + 10, 153, v4_lbl, v4_c);

    int div_x = rx0 + w_v4 + 8;
    draw_vline(div_x, 143, 155, RGB(43, 49, 61), 255);

    int x_v6 = div_x + 8;
    draw_circle((float)(x_v6 + 3), 149.0f, 2.8f, v6_c, 255);
    draw_text(&font_13, x_v6 + 10, 153, v6_lbl, v6_c);

    draw_hline(12, 160, 167, RGB(27, 32, 40), 255);

    /* Bottom 3 Parameter Rows (no left icons, no right dots, ordered short-to-long) */
    rgb_t lbl_c = RGB(139, 149, 165);
    rgb_t sep_c = RGB(22, 26, 33);

    /* Row 1: 活跃连接 */
    char conn_s[16];
    snprintf(conn_s, sizeof(conn_s), "%d", st->active_conns);
    draw_text(&font_14, 12, 196, "活跃连接", lbl_c);
    draw_text_right(&font_14, 160, 196, conn_s, RGB(238, 241, 245));
    draw_hline(12, 160, 212, sep_c, 255);

    /* Row 2: 拥塞控制 */
    draw_text(&font_14, 12, 236, "拥塞控制", lbl_c);
    draw_text_right(&font_14, 160, 236, st->tcp_cc[0] ? st->tcp_cc : "-", RGB(60, 202, 224));
    draw_hline(12, 160, 252, sep_c, 255);

    /* Row 3: 流量加速 */
    const char *hw_s = st->hw_offload == 2 ? "硬件加速" : (st->hw_offload == 1 ? "软件加速" : "未开启");
    rgb_t hw_c = st->hw_offload > 0 ? RGB(82, 220, 139) : RGB(126, 136, 153);
    draw_text(&font_14, 12, 276, "流量加速", lbl_c);
    draw_text_right(&font_14, 160, 276, hw_s, hw_c);

    draw_page_dots(1);
}

/* Page 2: 硬件状态 (Dual 240° 4-tier Thermal Arcs + 3x20 Whole-Bar Tier Segmented Bars) */
static void draw_v6_temp_ring(float cx, float cy, int temp, const char *label) {
    rgb_t c_start = RGB(60, 202, 224);
    rgb_t c_end   = RGB(82, 220, 139);
    rgb_t c_txt   = RGB(82, 220, 139);
    float frac = 0.0f;

    if (temp > 0) {
        frac = clampf((float)(temp - 10) / 75.0f, 0.08f, 1.0f);
        if (temp < 62) {
            c_start = RGB(60, 202, 224);   /* #3ccae0 */
            c_end   = RGB(82, 220, 139);   /* #52dc8b */
            c_txt   = RGB(82, 220, 139);
        } else if (temp <= 74) {
            c_start = RGB(82, 220, 139);   /* #52dc8b */
            c_end   = RGB(245, 205, 100);  /* #f5cd64 */
            c_txt   = RGB(245, 205, 100);
        } else if (temp <= 84) {
            c_start = RGB(245, 205, 100);  /* #f5cd64 */
            c_end   = RGB(243, 156, 75);   /* #f39c4b */
            c_txt   = RGB(243, 156, 75);
        } else {
            c_start = RGB(243, 156, 75);   /* #f39c4b */
            c_end   = RGB(255, 107, 114);  /* #ff6b72 */
            c_txt   = RGB(255, 107, 114);
        }
    }

    draw_arc_gauge(cx, cy, 26.0f, 5.5f, frac, RGB(34, 40, 51), c_start, c_end);

    if (temp > 0) {
        char tstr[12];
        snprintf(tstr, sizeof(tstr), "%d°", temp);
        draw_text_center(&font_18, (int)cx + 2, (int)cy + 6, tstr, c_txt);
    } else {
        draw_text_center(&font_18, (int)cx, (int)cy + 6, "-", RGB(139, 149, 165));
    }
    draw_text_center(&font_13, (int)cx, (int)cy + 34, label, RGB(139, 149, 165));
}

static void draw_v6_seg_bar(int y_lbl, const char *label, int pct) {
    rgb_t lbl_c = RGB(139, 149, 165);
    rgb_t lit_c = RGB(60, 202, 224);   /* 0-69%: #3ccae0 */
    rgb_t val_c = RGB(238, 241, 245);  /* 0-69%: #eef1f5 */
    if (pct >= 85) {
        lit_c = RGB(255, 107, 114);    /* >=85%: #ff6b72 */
        val_c = RGB(255, 107, 114);
    } else if (pct >= 70) {
        lit_c = RGB(245, 205, 100);    /* 70-84%: #f5cd64 */
        val_c = RGB(245, 205, 100);
    }
    rgb_t dim_c = RGB(31, 37, 48);     /* #1f2530 */

    draw_text(&font_14, 12, y_lbl, label, lbl_c);
    char pstr[12];
    snprintf(pstr, sizeof(pstr), "%d%%", pct);
    draw_text_right(&font_14, 160, y_lbl, pstr, val_c);

    /* 20 crisp rounded micro-blocks across x=12..160 (5px wide, 9px tall) */
    const int total_segs = 20;
    int lit_segs = (pct * total_segs + 50) / 100;
    if (pct > 0 && lit_segs < 1) lit_segs = 1;
    if (lit_segs > total_segs) lit_segs = total_segs;

    int by = y_lbl + 10;
    for (int i = 0; i < total_segs; i++) {
        int sx = 12 + (i * 143 + 9) / 19;
        rgb_t c = (i < lit_segs) ? lit_c : dim_c;
        draw_rrect(sx, by, 5, 9, 1.4f, c, false, c);
    }
}

static void render_page_hardware(const mf_state_t *st) {
    fb_clear(RGB(0, 0, 0));
    draw_v6_header("硬件状态");

    /* Top: Dual 240° Thermal Arcs */
    draw_v6_temp_ring(47.0f,  84.0f, st->cpu_temp,  "CPU");
    draw_v6_temp_ring(125.0f, 84.0f, st->wifi_temp, "Wi-Fi");

    /* Bottom: 3 x 20-Segment Whole-Bar Tier Bars */
    draw_v6_seg_bar(158, "CPU",  st->cpu_pct);
    draw_v6_seg_bar(207, "内存", st->mem_pct);
    draw_v6_seg_bar(256, "存储", st->flash_pct);

    draw_page_dots(2);
}

/* Page 3: 云帆 V7 首页时钟 */
static void render_page_desk(const mf_state_t *st, const struct tm *tm_now,
                             int brightness_pct, bool flash_brightness) {
    fb_clear(RGB(0, 0, 0));

    /* Top-left crisp near-white MaoFan Cat Logo + soft-silver 云帆 V7 */
    draw_icon(&icon_cat_hdr, 12, 10, RGB(238, 241, 245), 255);
    draw_text(&font_14, 34, 24, "云帆 V7", RGB(163, 174, 191));
    draw_hline(12, 160, 34, RGB(30, 35, 43), 255);

    /* Center Massive 68px Stacked Clock (no orange dot) */
    char hh[8], mm[8];
    snprintf(hh, sizeof(hh), "%02d", tm_now->tm_hour);
    snprintf(mm, sizeof(mm), "%02d", tm_now->tm_min);
    draw_text_center(&font_68, 86, 118, hh, RGB(238, 241, 245));
    draw_text_center(&font_68, 86, 178, mm, RGB(199, 209, 223));

    /* Date & Weekday */
    static const char *wk[] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
    char date_str[32];
    snprintf(date_str, sizeof(date_str), "%d月%d日 · %s",
             tm_now->tm_mon + 1, tm_now->tm_mday, wk[tm_now->tm_wday % 7]);
    draw_text_center(&font_14, 86, 209, date_str, RGB(139, 149, 165));

    /* Live Network Status Line */
    const char *st_s = st->wan_up ? "网络正常" : "网络断开";
    rgb_t st_c = st->wan_up ? RGB(82, 220, 139) : RGB(255, 107, 114);
    int sw = measure_text(&font_14, st_s);
    int sx = 86 - (sw + 10) / 2;
    draw_circle((float)(sx + 3), 229.0f, 3.0f, st_c, 255);
    draw_text(&font_14, sx + 10, 234, st_s, st_c);

    /* Bottom Touch Action Bar: ☀ 亮度 | ☾ 息屏 */
    draw_hline(12, 160, 259, RGB(27, 32, 40), 255);
    draw_vline(86, 270, 288, RGB(38, 44, 55), 255);

    rgb_t act_c = RGB(197, 206, 219);
    if (flash_brightness) {
        char btxt[16];
        snprintf(btxt, sizeof(btxt), "%d%%", brightness_pct);
        int bw = measure_text(&font_14, btxt);
        int bx = 46 - (19 + bw) / 2;
        draw_icon(&icon_sun, bx, 271, RGB(245, 205, 100), 255);
        draw_text(&font_14, bx + 19, 284, btxt, RGB(245, 205, 100));
    } else {
        int bw = measure_text(&font_14, "亮度");
        int bx = 46 - (19 + bw) / 2;
        draw_icon(&icon_sun, bx, 271, act_c, 255);
        draw_text(&font_14, bx + 19, 284, "亮度", act_c);
    }

    int slw = measure_text(&font_14, "息屏");
    int slx = 126 - (19 + slw) / 2;
    draw_icon(&icon_moon, slx, 271, act_c, 255);
    draw_text(&font_14, slx + 19, 284, "息屏", act_c);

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
    /* 52.8 Kbps download, 15.0 Kbps upload (matching V6 design mockup) */
    st->rx_bps = 52.8f * 1000.0f / 8.0f;
    st->tx_bps = 15.0f * 1000.0f / 8.0f;
    static const float rx_k[HIST_LEN] = {
        4.2f, 9.5f, 18.0f, 12.0f, 8.4f, 6.2f, 10.5f, 16.0f, 19.2f, 13.0f, 9.8f, 7.5f,
        6.0f, 11.2f, 17.5f, 14.0f, 11.8f, 20.5f, 14.2f, 8.6f, 7.2f, 11.0f, 24.0f, 52.8f
    };
    static const float tx_k[HIST_LEN] = {
        2.1f, 3.0f, 5.2f, 3.8f, 2.5f, 2.2f, 3.1f, 4.0f, 4.8f, 3.5f, 2.9f, 2.4f,
        2.0f, 3.2f, 4.5f, 3.8f, 3.1f, 5.5f, 4.0f, 2.8f, 2.6f, 3.4f, 7.2f, 15.0f
    };
    for (int i = 0; i < HIST_LEN; i++) {
        st->rx_hist[i] = rx_k[i] * 1000.0f / 8.0f;
        st->tx_hist[i] = tx_k[i] * 1000.0f / 8.0f;
    }
    st->today_bytes = (uint64_t)(18.1 * 1024.0 * 1024.0);
    strcpy(st->nat_type, "full-cone");
    strcpy(st->wan_mode, "DHCP 动态");
    st->ipv4_state = 1;
    st->has_ipv6 = false;
    st->active_conns = 60;
    st->hw_offload = 2;
    st->fullcone = 1;
    strcpy(st->tcp_cc, "CUBIC");
    st->cpu_cores = 3;
    st->cpu_pct = 7;
    st->mem_pct = 52;
    st->flash_pct = 17;
    st->cpu_temp = 55;
    st->wifi_temp = 58;
    st->online_clients = 6;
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
        tm_demo.tm_mday = 26;
        tm_demo.tm_wday = 6; /* Sat */
        tm_demo.tm_hour = 1;
        tm_demo.tm_min = 32;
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
    (void)brightness; (void)sleep_sec; (void)page; (void)rotate_deg; (void)flip_touch;
    (void)on_signal; (void)bl_set; (void)flush_to_fb; (void)g_fb_fd; (void)g_bl_max;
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
    } else {
        /* Exclusively grab touchscreen so stray background daemons cannot receive taps */
        ioctl(touch_fd, EVIOCGRAB, 1);
    }

    /* Brightness presets: 100%, 60%, 25% */
    const int br_levels[3] = { g_bl_max, (g_bl_max * 60) / 100, (g_bl_max * 25) / 100 };
    const int br_pcts[3] = { 100, 60, 25 };
    int br_idx = 0;
    if (brightness <= br_levels[2] + 5) br_idx = 2;
    else if (brightness <= br_levels[1] + 10) br_idx = 1;
    brightness = br_levels[br_idx];

    bool screen_on = true;
    bool need_backlight_on = true;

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
            need_backlight_on = false;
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
            if (need_backlight_on) {
                /* Unblank controller + flush fresh frame BEFORE turning backlight on (zero flash) */
                if (g_fb_fd >= 0) ioctl(g_fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);
                write_str_file("/sys/class/graphics/fb0/blank", "0\n");
                flush_to_fb(fb_map, rotate_deg);
                usleep(30000);
                bl_set(brightness, true);
                need_backlight_on = false;
            } else {
                flush_to_fb(fb_map, rotate_deg);
            }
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
                                /* First tap while asleep renders fresh frame before lighting backlight */
                                screen_on = true;
                                need_backlight_on = true;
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
                                    if (ty >= 246 && ty <= 312 && tx <= 85) {
                                        /* Brightness cycle */
                                        br_idx = (br_idx + 1) % 3;
                                        brightness = br_levels[br_idx];
                                        bl_set(brightness, true);
                                        br_flash_until = mono_now() + 2.0;
                                        need_redraw = true;
                                    } else if (ty >= 246 && ty <= 312 && tx >= 86) {
                                        /* Sleep screen */
                                        screen_on = false;
                                        need_backlight_on = false;
                                        bl_set(brightness, false);
                                    } else if (tx >= 122 && ty < 240) {
                                        page = (page + 1) % NUM_PAGES;
                                        need_redraw = true;
                                    } else if (tx <= 50 && ty < 240) {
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

    if (touch_fd >= 0) {
        ioctl(touch_fd, EVIOCGRAB, 0);
        close(touch_fd);
    }
    munmap(fb_map, finfo.smem_len);
    close(fb_fd);
    return 0;
#endif
}

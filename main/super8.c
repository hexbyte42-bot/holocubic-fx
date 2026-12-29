#include "super8.h"
#include "film_overlay_data.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

/* ---------------------------------------------------------------- pixels */

/* Branchless clamp: the six data-dependent branches in the old pack565
 * sit inside every additive pixel op; branchless keeps the pipeline
 * from paying mispredicts on them. */
static inline int clamp255(int v)
{
    v &= -(v >= 0);
    return v + ((255 - v) & ((255 - v) >> 31));
}

static inline uint16_t pack565(int r, int g, int b)
{
    r = clamp255(r);
    g = clamp255(g);
    b = clamp255(b);
    return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

static inline void unpack565(uint16_t p, int *r, int *g, int *b)
{
    *r = (p >> 11) << 3;
    *g = ((p >> 5) & 0x3F) << 2;
    *b = (p & 0x1F) << 3;
}

/* Additive (Screen-ish) combine, clamped. */
static inline void add_px(uint16_t *p, int r, int g, int b)
{
    int R, G, B;
    unpack565(*p, &R, &G, &B);
    *p = pack565(R + r, G + g, B + b);
}

/* Alpha-over with a 0..256 alpha. */
static inline void over_px(uint16_t *p, int r, int g, int b, int a)
{
    int R, G, B;
    unpack565(*p, &R, &G, &B);
    *p = pack565(R + ((r - R) * a >> 8), G + ((g - G) * a >> 8),
                 B + ((b - B) * a >> 8));
}

/* ------------------------------------------------------------- randomness
 * Pure function of the seed: host and device agree, previews reproduce,
 * and nothing needs cross-frame state. */

static uint32_t s8_hash(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca685u;
    x ^= x >> 16;
    return x;
}

static float s8_rnd(uint32_t seed)          /* [0,1) */
{
    return (float)(s8_hash(seed) & 0xfffffu) / 1048576.0f;
}

static float s8_rnd2(uint32_t a, uint32_t b)
{
    return s8_rnd(a * 0x9e3779b1u ^ b * 0x85ebca6bu);
}

/* ------------------------------------------------------- separable blur */

#define S8_MAX_W 480
#define S8_MAX_H 480
#define LEAK_W  ((S8_MAX_W * 18 / 100) / 2 + 4)   /* half-res band width  */
#define LEAK_H  (S8_MAX_H / 2 + 2)
#define BURN_W  ((S8_MAX_W * 24 / 100) / 4 + 2)   /* quarter-res blob     */
#define BURN_H  (S8_MAX_H * 45 / 100 / 4 + 2)

static uint8_t s_leak[LEAK_H][LEAK_W][3];
static uint8_t s_burn[BURN_H][BURN_W][3];
static uint32_t s_leak_frame = 0xFFFFFFFFu;   /* per-frame prep caches */
static uint32_t s_burn_frame = 0xFFFFFFFFu;
static int s_leak_r0, s_leak_r1, s_leak_c0, s_leak_c1;
static int s_burn_r0, s_burn_r1, s_burn_c0, s_burn_c1;
static int s8_add_r, s8_add_g, s8_add_b;   /* scratch for add_upscaled */

static void blur3(uint8_t *buf, int w, int h, int stride, int radius)
{
    /* Two separable box passes approximate the gaussian the spec asks
     * for; at half/quarter resolution the radius is small and this is a
     * few hundred operations per frame. The divisor is replaced by a
     * fixed-point reciprocal: ESP32-S3 has no integer divide
     * instruction, so `acc / n` here was a __divsi3 call per output
     * pixel per channel per pass. */
    const int n = 2 * radius + 1;
    const uint32_t inv = (uint32_t)((1u << 20) / (uint32_t)n) + 1u;
    for (int pass = 0; pass < 2; pass++) {
        for (int c = 0; c < 3; c++) {
            /* horizontal */
            for (int y = 0; y < h; y++) {
                int acc = 0;
                for (int x = -radius; x <= radius; x++) {
                    int xi = x < 0 ? 0 : (x >= w ? w - 1 : x);
                    acc += buf[(y * stride + xi) * 3 + c];
                }
                uint8_t out[S8_MAX_W / 2 + 8];
                for (int x = 0; x < w; x++) {
                    out[x] = (uint8_t)((acc * (int)inv) >> 20);
                    int xadd = x + radius + 1, xsub = x - radius;
                    int va = xadd >= w ? w - 1 : xadd;
                    int vs = xsub < 0 ? 0 : xsub;
                    acc += buf[(y * stride + va) * 3 + c] -
                           buf[(y * stride + vs) * 3 + c];
                }
                for (int x = 0; x < w; x++) buf[(y * stride + x) * 3 + c] = out[x];
            }
            /* vertical */
            for (int x = 0; x < w; x++) {
                int acc = 0;
                for (int y = -radius; y <= radius; y++) {
                    int yi = y < 0 ? 0 : (y >= h ? h - 1 : y);
                    acc += buf[(yi * stride + x) * 3 + c];
                }
                uint8_t out[S8_MAX_H / 2 + 8];
                for (int y = 0; y < h; y++) {
                    out[y] = (uint8_t)((acc * (int)inv) >> 20);
                    int ya = y + radius + 1, ys = y - radius;
                    int va = ya >= h ? h - 1 : ya;
                    int vs = ys < 0 ? 0 : ys;
                    acc += buf[(va * stride + x) * 3 + c] -
                           buf[(vs * stride + x) * 3 + c];
                }
                for (int y = 0; y < h; y++) buf[(y * stride + x) * 3 + c] = out[y];
            }
        }
    }
}

/* Nearest-neighbour integer upscale of an offscreen RGB buffer, added
 * into fb. The leak band is exactly 2x and the burn exactly 4x, so
 * bilinear bought nothing once the low-res blur -- which is what
 * provides the softness -- was in place. sx/sy are log2 of the scale:
 * 1 = 2x, 2 = 4x. */
static void add_nearest(uint16_t *fb, int W, int y0, int y1,
                        const uint8_t *buf, int bw, int bh, int stride,
                        int dx, int dy, int sx, int sy, int gain,
                        float shear, int cy, int capx, int capv,
                        int r0, int r1, int c0, int c1)
{
    const int dh = bh << sy;
    (void)bw;
    const int x0 = c0 << sx, x1 = c1 << sx;
    const int ya = dy + (r0 << sy), yb = dy + (r1 << sy);
    for (int y = ya < 0 ? 0 : ya; y < (yb < dh ? yb : dh); y++) {
        int py = dy + y;
        if (py < y0 || py >= y1) continue;
        const uint8_t *src = &buf[(((y - dy) >> sy) * stride) * 3];
        uint16_t *drow = fb + (size_t)(py - y0) * W;
        /* Per-row horizontal offset: a shear, which is what a small
         * rotation of a tall thin strip looks like, and it costs one
         * multiply per row instead of a per-pixel transform. */
        int dxr = dx + (int)(shear * (float)(py - cy));
        int x = x0;
        const int cap = (dxr < capx) ? capv : 255;
        if ((dxr + x) & 1) {
            int px = dxr + x;
            if (px >= 0 && px < W) {
                const uint8_t *q = src + (x >> sx) * 3;
                add_px(&drow[px], (q[0] > cap ? cap : q[0]) * gain >> 8,
                       (q[1] > cap ? cap : q[1]) * gain >> 8,
                       (q[2] > cap ? cap : q[2]) * gain >> 8);
            }
            x++;
        }
        for (; x + 1 < x1; x += 2) {
            int px = dxr + x;
            if (px < 0 || px + 1 >= W) continue;
            const uint8_t *q0 = src + (x >> sx) * 3;
            const uint8_t *q1 = src + ((x + 1) >> sx) * 3;
            const int c1 = (px + 1 < capx) ? cap : 255;
            uint16_t p0 = drow[px], p1 = drow[px + 1];
            add_px(&p0, (q0[0] > cap ? cap : q0[0]) * gain >> 8,
                   (q0[1] > cap ? cap : q0[1]) * gain >> 8,
                   (q0[2] > cap ? cap : q0[2]) * gain >> 8);
            add_px(&p1, (q1[0] > c1 ? c1 : q1[0]) * gain >> 8,
                   (q1[1] > c1 ? c1 : q1[1]) * gain >> 8,
                   (q1[2] > c1 ? c1 : q1[2]) * gain >> 8);
            *(uint32_t *)&drow[px] = (uint32_t)p0 | ((uint32_t)p1 << 16);
        }
        for (; x < x1; x++) {
            int px = dxr + x;
            if (px < 0 || px >= W) continue;
            const int cp = (px < capx) ? cap : 255;
            const uint8_t *q = src + (x >> sx) * 3;
            add_px(&drow[px], (q[0] > cp ? cp : q[0]) * gain >> 8,
                   (q[1] > cp ? cp : q[1]) * gain >> 8,
                   (q[2] > cp ? cp : q[2]) * gain >> 8);
        }
    }
}

/* ---------------------------------------------------------------- config */

/* Per-layer self-measurement. The clock is injected so this file stays
 * free of ESP-IDF includes; the host harness leaves it NULL and the
 * slots stay zero. */
static uint32_t (*s_now_us)(void);
static uint64_t s_acc[10];
static uint32_t s_acc_n;

void super8_set_clock(uint32_t (*now_us)(void))
{
    s_now_us = now_us;
}

super8_profile_t super8_profile(void)
{
    super8_profile_t p = {0};
    if (s_acc_n) {
        p.base_us = (uint32_t)(s_acc[0] / s_acc_n);
        p.leak_us = (uint32_t)(s_acc[1] / s_acc_n);
        p.burn_us = (uint32_t)(s_acc[2] / s_acc_n);
        p.scratch_us = (uint32_t)(s_acc[3] / s_acc_n);
        p.text_us = (uint32_t)(s_acc[4] / s_acc_n);
        p.stage_us = (uint32_t)(s_acc[5] / s_acc_n);
        p.post_us = (uint32_t)(s_acc[6] / s_acc_n);
        p.olev_us = (uint32_t)(s_acc[7] / s_acc_n);
        p.odust_us = (uint32_t)(s_acc[8] / s_acc_n);
        p.osweep_us = (uint32_t)(s_acc[9] / s_acc_n);
        p.frames = s_acc_n;
    }
    for (int i = 0; i < 6; i++) {
        s_acc[i] = 0;
    }
    s_acc_n = 0;
    return p;
}

static inline uint32_t tick(void)
{
    return s_now_us ? s_now_us() : 0u;
}

#define S8_TICK(slot)                                                          \
    do {                                                                       \
        if (s_now_us) {                                                        \
            uint32_t _now = s_now_us();                                        \
            s_acc[slot] += _now - _t;                                          \
            _t = _now;                                                         \
        }                                                                      \
    } while (0)

void super8_defaults(super8_cfg_t *cfg)
{
    cfg->show_progress_bar = 0;
    cfg->show_subtitle = 1;
    cfg->right_leak = 255;
    cfg->corner_burn = 255;
    cfg->scratch_strength = 255;
    cfg->grain = 110;
    cfg->vinyl_body = 0;
    cfg->strip_tilt = 255;
    cfg->film_strip_dark_ratio = 30;
    cfg->film_strip_x_drift_range = 18;
    cfg->text_emulsion_unevenness = 12;
    cfg->dark_dust_over_text_prob = 20;
    cfg->scratch_over_text_opacity = 38;
}

/* Projector lamp flicker, 0.94..1.04 as 256-based fixed point. The
 * composite is purely additive, so multiplying every writer by the same
 * per-frame scalar is mathematically identical to a post multiply over
 * the finished frame -- and costs no pixel pass at all. */
static int frame_flick(uint32_t frame)
{
    return 256 + (int)(s8_rnd(frame * 2654435761u) * 27.0f) - 13;
}

/* ------------------------------------------- real-footage film overlays */
/* Baked 8mm/leak footage (assets/film-overlay), premultiplied indexed8.
 * The resident leak composites into an 81x81 light buffer and is added
 * UNDER the glyphs at 4x nearest: folded into the base palette loop it
 * would destroy that loop's pair-store trick, and over the glyphs a
 * full-window additive pass costs ~10 ms/frame at the measured
 * ~200 cycles/px. The "leak over text" requirement stays served by the
 * procedural strip flare, which is over the glyphs. Dust and sweep are
 * sparse/transient, so they go over the glyphs as specified. */
static uint32_t s_ovpal[256];          /* palette as 0x00RRGGBB */
static bool s_ovpal_ready;
static uint32_t s_light[OV_LEAK_W * OV_LEAK_W];
static int s_dust_idx = -1, s_sweep_idx = -1;
static int s_dust_win[4], s_sweep_win[4];

static void ov_init(void)
{
    for (int i = 0; i < 256; i++)
        s_ovpal[i] = ((uint32_t)OV_PALETTE[i][0] << 16) |
                     ((uint32_t)OV_PALETTE[i][1] << 8) |
                     (uint32_t)OV_PALETTE[i][2];
    s_ovpal_ready = true;
}

static inline uint32_t ov_sum(uint32_t p)
{
    return ((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255);
}

static void ov_leak_light(int idx, int gain)
{
    const uint8_t *src = OV_LEAK[idx];
    for (int i = 0; i < OV_LEAK_W * OV_LEAK_W; i++) {
        const uint32_t p = s_ovpal[src[i]];
        /* Streaks only: the clip's ambient wash is exactly the
         * full-frame yellow lift that kills hologram black, so it is
         * thresholded away and only the bright leak bodies add. */
        if (ov_sum(p) < 200) { s_light[i] = 0; continue; }
        int r = (int)((p >> 16) & 255) * gain >> 8;
        int g = (int)((p >> 8) & 255) * gain >> 8;
        int b = (int)(p & 255) * gain >> 8;
        s_light[i] = ((uint32_t)(r > 255 ? 255 : r) << 16) |
                     ((uint32_t)(g > 255 ? 255 : g) << 8) |
                     (uint32_t)(b > 255 ? 255 : b);
    }
}

static void layer_ovleak(uint16_t *fb, int W, int y0, int y1)
{
    for (int y = y0; y < y1; y++) {
        const uint32_t *srow = &s_light[(y >> 2) * OV_LEAK_W];
        uint16_t *drow = fb + (size_t)(y - y0) * W;
        int x = 0;
        for (; x + 1 < W; x += 2) {
            const uint32_t v0 = srow[x >> 2], v1 = srow[(x + 1) >> 2];
            if (!(v0 | v1)) continue;
            uint32_t p = *(uint32_t *)&drow[x];
            uint16_t p0 = (uint16_t)p, p1 = (uint16_t)(p >> 16);
            if (v0) add_px(&p0, (v0 >> 16) & 255, (v0 >> 8) & 255, v0 & 255);
            if (v1) add_px(&p1, (v1 >> 16) & 255, (v1 >> 8) & 255, v1 & 255);
            *(uint32_t *)&drow[x] = (uint32_t)p0 | ((uint32_t)p1 << 16);
        }
        for (; x < W; x++) {
            const uint32_t v = srow[x >> 2];
            if (v) add_px(&drow[x], (v >> 16) & 255, (v >> 8) & 255, v & 255);
        }
    }
}

static void ov_window(const uint8_t *idx, int *win)
{
    int r0 = OV_FINE_W, r1 = 0, c0 = OV_FINE_W, c1 = 0;
    for (int y = 0; y < OV_FINE_W; y++)
        for (int x = 0; x < OV_FINE_W; x++)
            if (ov_sum(s_ovpal[idx[y * OV_FINE_W + x]]) >= 12) {
                if (y < r0) r0 = y;
                if (y + 1 > r1) r1 = y + 1;
                if (x < c0) c0 = x;
                if (x + 1 > c1) c1 = x + 1;
            }
    win[0] = r0; win[1] = r1; win[2] = c0; win[3] = c1;
}

/* 2x nearest additive blit of an indexed overlay, zero-skip, optional
 * luminance threshold, and the same x<0.80W alpha cap as the strip. */
static void add_indexed(uint16_t *fb, int W, int y0, int y1,
                        const uint8_t *idx, int gain, const int *win,
                        int capx, int capv, int thresh)
{
    const int r0 = win[0], r1 = win[1], c0 = win[2], c1 = win[3];
    if (r1 <= r0 || c1 <= c0) return;
    const int x0 = c0 << 1, x1 = c1 << 1;
    for (int r = r0; r < r1; r++) {
        const int py0 = r << 1;
        if (py0 + 2 <= y0 || py0 >= y1) continue;
        const uint8_t *srow = &idx[r * OV_FINE_W];
        const int ya = py0 < y0 ? y0 : py0;
        const int yb = py0 + 2 < y1 ? py0 + 2 : y1;
        for (int py = ya; py < yb; py++) {
            uint16_t *drow = fb + (size_t)(py - y0) * W;
            int x = x0;
            for (; x + 1 < x1; x += 2) {
                const uint32_t v0 = s_ovpal[srow[x >> 1]];
                const uint32_t v1 = s_ovpal[srow[(x + 1) >> 1]];
                const int s0 = (int)ov_sum(v0), s1 = (int)ov_sum(v1);
                if (s0 < thresh && s1 < thresh) continue;
                const int px = x;
                const int cp = px < capx ? capv : 255;
                const int cq = px + 1 < capx ? capv : 255;
                uint32_t p = *(uint32_t *)&drow[px];
                uint16_t p0 = (uint16_t)p, p1 = (uint16_t)(p >> 16);
                if (s0 >= thresh) {
                    int rr = (int)((v0 >> 16) & 255) * gain >> 8;
                    int gg = (int)((v0 >> 8) & 255) * gain >> 8;
                    int bb = (int)(v0 & 255) * gain >> 8;
                    add_px(&p0, rr > cp ? cp : rr, gg > cp ? cp : gg,
                           bb > cp ? cp : bb);
                }
                if (s1 >= thresh) {
                    int rr = (int)((v1 >> 16) & 255) * gain >> 8;
                    int gg = (int)((v1 >> 8) & 255) * gain >> 8;
                    int bb = (int)(v1 & 255) * gain >> 8;
                    add_px(&p1, rr > cq ? cq : rr, gg > cq ? cq : gg,
                           bb > cq ? cq : bb);
                }
                *(uint32_t *)&drow[px] = (uint32_t)p0 | ((uint32_t)p1 << 16);
            }
            for (; x < x1; x++) {
                const uint32_t v = s_ovpal[srow[x >> 1]];
                if ((int)ov_sum(v) < thresh) continue;
                const int cp = x < capx ? capv : 255;
                int rr = (int)((v >> 16) & 255) * gain >> 8;
                int gg = (int)((v >> 8) & 255) * gain >> 8;
                int bb = (int)(v & 255) * gain >> 8;
                add_px(&drow[x], rr > cp ? cp : rr, gg > cp ? cp : gg,
                       bb > cp ? cp : bb);
            }
        }
    }
}

/* -------------------------------------------- edge print along the rebate */
/* 5x7 glyphs, invented stock marking ("S8 7219" + running frame number,
 * no real trademark), printed in the strip's exposure-linked colour so
 * it fades in dark-idle and clips at burst peak with everything else. */
static const uint8_t EP_FONT[12][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, /* 2 */
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, /* 3 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* 5 */
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* 9 */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, /* S */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* space */
};
static int ep_glyph(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c == 'S') return 10;
    return 11;
}
static char ep_char(int i)
{
    const int block = i / 11, pos = i % 11;
    if (pos < 7) return "S8 7219"[pos];
    if (pos == 7 || pos == 10) return ' ';
    const int nn = ((block % 100) + 100) % 100;
    return (char)('0' + (pos == 8 ? nn / 10 : nn % 10));
}

/* ------------------------------------------------------- layer 0: base
 * Grain comes from a precomputed 64x64 tile indexed with a per-frame
 * offset, not from a per-pixel hash: 103k hashes a frame was the
 * single most expensive thing the gate did, and a shifted tile is
 * visually indistinguishable at this amplitude. */

static uint8_t s_noise[64 * 64];
static bool s_noise_ready;

static void noise_init(void)
{
    for (int i = 0; i < 64 * 64; i++) {
        s_noise[i] = (uint8_t)(s8_hash((uint32_t)i * 2654435761u) & 7u);
    }
    s_noise_ready = true;
}

static void layer_base(uint16_t *fb, int W, int y0, int y1,
                       const super8_cfg_t *cfg, uint32_t frame, int pure_black)
{
    if (pure_black) {
        memset(fb, 0, (size_t)W * (size_t)(y1 - y0) * 2);
        return;
    }
    if (!s_noise_ready) {
        noise_init();
    }
    const int flick = frame_flick(frame);
    int br = 8 * flick >> 8, bg = 7 * flick >> 8, bb = 6 * flick >> 8;
    int gamp = cfg->grain * 3 / 255;
    /* The base pixel takes only nine values (grain -4..4), so pack them
     * once per frame; the hot loop becomes two table loads and a store. */
    uint32_t pal[9];
    for (int k = 0; k < 9; k++) {
        int n = ((k - 4) * gamp) >> 2;
        pal[k] = pack565(br + n, bg + n, bb + n);
    }
    const int oy = (int)(frame * 7u) & 63;
    const int ox = (int)(frame * 13u) & 63;
    /* 32-bit pair stores: a 16-bit store to PSRAM costs a
     * read-modify-write of the whole word in the cache, which measured
     * at ~150 cycles/pixel on device. Two pixels per store removes it.
     * W is even and every row starts 4-byte aligned, so pairs never
     * straddle a row. */
    for (int y = y0; y < y1; y++) {
        uint32_t *row32 = (uint32_t *)(fb + (size_t)(y - y0) * W);
        const uint8_t *nrow = &s_noise[(((y + oy) & 63) << 6)];
        int x = 0;
        for (; x + 1 < W; x += 2) {
            int k0 = gamp ? (int)nrow[(x + ox) & 63] : 4;
            int k1 = gamp ? (int)nrow[(x + 1 + ox) & 63] : 4;
            row32[x >> 1] = pal[k0] | (pal[k1] << 16);
        }
        if (x < W) {
            int k = gamp ? (int)nrow[(x + ox) & 63] : 4;
            fb[(size_t)(y - y0) * W + x] = (uint16_t)pal[k];
        }
    }
}
/* --------------------------------------------- layer 1: sprocket leak */
/* Intermittent visibility envelope: a slow shaped activity signal --
 * film_strip_dark_ratio of the time dark-idle with only a faint
 * deep-red residue -- plus hashed flare bursts of 0.3-1.0 s. */
static float strip_envelope(double t, const super8_cfg_t *cfg, float *flare)
{
    const float dark = (float)cfg->film_strip_dark_ratio / 100.0f;
    const float act = 0.5f + 0.5f * sinf((float)t * 0.113f +
                                         1.7f * sinf((float)t * 0.041f));
    float env;
    if (act < dark) {
        env = 0.06f * (act / (dark > 0.01f ? dark : 0.01f));
    } else {
        const float n = (act - dark) / (1.0f - dark);
        env = 0.30f + 0.50f * n;
    }
    float fl = 0.0f;
    const int bi = (int)floor(t / 4.0);
    for (int k = -1; k <= 1; k++) {
        const int ix = bi + k;
        const float bs = (float)ix * 4.0f +
                         s8_rnd((uint32_t)ix * 977u + 13u) * 2.5f;
        const float dur = 0.3f + s8_rnd((uint32_t)ix * 977u + 14u) * 0.7f;
        if (t >= (double)bs && t < (double)(bs + dur)) {
            const float s = sinf(3.14159f * (float)((t - bs) / (double)dur));
            if (s > fl) fl = s;
        }
    }
    *flare = fl;
    const float a = env + fl * 0.85f;
    return a > 1.0f ? 1.0f : a;
}

/* Exposure-linked colour temperature: deep red idle, caramel mid,
 * over-exposed warm yellow-white at flare peak. */
static void strip_color(float a, int *r, int *g, int *b)
{
    if (a < 0.45f) {
        const float k = a / 0.45f;
        *r = 0x5A + (int)((float)(0xD9 - 0x5A) * k);
        *g = 0x10 + (int)((float)(0x62 - 0x10) * k);
        *b = 0x08 + (int)((float)(0x14 - 0x08) * k);
    } else {
        const float k = (a - 0.45f) / 0.55f;
        *r = 0xD9 + (int)((float)(0xFF - 0xD9) * k);
        *g = 0x62 + (int)((float)(0xE9 - 0x62) * k);
        *b = 0x14 + (int)((float)(0x99 - 0x14) * k);
    }
}

static void edge_print(uint16_t *fb, int W, int y0, int y1, int dxs,
                       int band, int off2, float shear, int cy,
                       int cr, int cg, int cb, int alpha)
{
    if (alpha <= 4) return;
    const int off = off2 * 2;             /* half-res scroll -> full res */
    for (int y = y0; y < y1; y++) {
        const int u = y + off;
        const int row = u % 13;
        if (row >= 7) continue;
        const uint8_t bits = EP_FONT[ep_glyph(ep_char(u / 13))][row];
        if (!bits) continue;
        const int ex = dxs + (int)(shear * (float)(y - cy)) + band - 8;
        uint16_t *drow = fb + (size_t)(y - y0) * W;
        for (int b = 0; b < 5; b++) {
            if (!((bits >> (4 - b)) & 1)) continue;
            const int px = ex + b;
            if (px < 0 || px >= W) continue;
            over_px(&drow[px], cr, cg, cb, alpha);
        }
    }
}

static void layer_leak(uint16_t *fb, int W, int Ht, int y0, int y1,
                       const super8_cfg_t *cfg, double t, uint32_t frame)
{
    if (cfg->right_leak <= 0) return;
    const int band = (W * 18 / 100 + 1) & ~1;
    const int bw = band / 2;
    const int bh = Ht / 2;
    float flare = 0.0f;
    const float sa = strip_envelope(t, cfg, &flare);
    int cr = 0, cg = 0, cb = 0;
    strip_color(sa, &cr, &cg, &cb);

    /* Horizontal drift inside [0.80W, 0.98W]; a flare burst lunges the
     * bloom further left so it washes over the lyric's right glyphs by
     * Screen addition instead of covering them. */
    const float drift01 = 0.5f + 0.5f * sinf((float)t * 0.083f +
                                1.3f * sinf((float)t * 0.037f));
    /* Strip centre walks [0.98W, 0.98W - range]; a flare burst lunges it
     * further left so the bloom washes over the lyric's right glyphs. */
    const int c = (int)(0.98f * (float)W
                        - drift01 * (float)cfg->film_strip_x_drift_range
                          / 100.0f * (float)W
                        - flare * 0.22f * (float)W);
    const int dxs = c - band / 2;
    const float ang = (0.10f + 0.10f * sinf((float)t * 0.061f + 2.0f))
                      * sinf((float)t * 0.043f + 0.7f);
    const float shear = tanf(ang) * (float)cfg->strip_tilt / 255.0f;
    const float scroll = (float)(t * 46.0) + s8_rnd(frame * 7u + 3u) * 1.5f;

    /* Partial vertical window: a slowly bobbing band of visibility, so
     * the strip is not always a full-height column. */
    const float wc = 0.5f + 0.55f * sinf((float)t * 0.071f +
                                         0.9f * sinf((float)t * 0.029f));
    const float wh = 0.35f + 0.75f * (0.5f + 0.5f *
                                     sinf((float)t * 0.053f + 2.2f));

    uint8_t rowm[LEAK_H];
    const int prep = (frame != s_leak_frame);
    if (prep) s_leak_frame = frame;
    if (!prep) {
        add_nearest(fb, W, y0, y1, &s_leak[0][0][0], bw, bh, LEAK_W,
                    dxs, 0, 1, 1,
                    (int)(sa * (float)cfg->right_leak) * frame_flick(frame) >> 8,
                    shear, Ht / 2, W * 80 / 100, 166,
                    s_leak_r0, s_leak_r1, s_leak_c0, s_leak_c1);
        edge_print(fb, W, y0, y1, dxs, band, (int)scroll, shear, Ht / 2,
                   cr, cg, cb, (int)(sa * 230.0f));
        return;
    }
    for (int y = 0; y < bh; y++) {
        const float fy = ((float)y + 0.5f) / (float)bh;
        float d = (fy - wc) / (wh > 0.05f ? wh : 0.05f);
        d = d < 0 ? -d : d;
        float m = 1.0f - d;
        m = m < 0 ? 0 : (m > 1 ? 1 : m);
        rowm[y] = (uint8_t)(m * m * (3.0f - 2.0f * m) * 256.0f);
        const int rowmi = rowm[y];
        const float dy2 = (float)y - (float)bh / 2;
        const float edge = 1.0f - 0.55f * expf(-dy2 * dy2 /
                                  ((float)bh * (float)bh * 0.10f));
        uint8_t *q = &s_leak[y][0][0];
        for (int x = 0; x < bw; x++) {
            float fall = 1.0f - (float)x / (float)bw;
            fall = fall * fall * fall;      /* tighter: the real-footage
                                             * leak carries ambient now */
            const float hole = 0.60f;
            /* Flare bursts over-expose: the boost drives the band to
             * the #FFE999 clip. The 0.65 guardrail over the lyric zone
             * lives in add_nearest, not here. */
            const float f = fall * hole * edge * 0.85f *
                            (1.0f + 1.6f * flare) * (float)rowmi / 256.0f;
            const int gn = (int)s_noise[((((uint32_t)y * 3u + frame * 7u)
                                          & 63u) << 6)
                                        + (((uint32_t)x * 2u + frame * 13u)
                                           & 63u)] - 4;
            int vr = (int)((float)cr * f) + gn * 5;
            int vg = (int)((float)cg * f) + gn * 5;
            int vb = (int)((float)cb * f) + gn * 5;
            /* grain may push a dark pixel negative; a uint8 cast would
             * wrap that to a blue-white speckle */
            q[0] = (uint8_t)(vr < 0 ? 0 : (vr > 255 ? 255 : vr));
            q[1] = (uint8_t)(vg < 0 ? 0 : (vg > 255 ? 255 : vg));
            q[2] = (uint8_t)(vb < 0 ? 0 : (vb > 255 ? 255 : vb));
            q += 3;
        }
    }
    blur3(&s_leak[0][0][0], bw, bh, LEAK_W, 3);   /* ~6 px at full res */
    /* KS perforation stamped AFTER the blur, or the 5-on/7-off half-res
     * rhythm smears flat: 35mm KS proportions, slot w:h = 1.41 and
     * pitch = 2.40 x slot height (the TODO's 1.70 is pitch/width, the
     * same ratio). Half res: h=5, w=7, pitch=12. */
    for (int y = 0; y < bh; y++) {
        const int yy = (int)((float)y * 2.0f + scroll);
        const int sy2 = ((yy % 12) + 12) % 12;
        if (sy2 >= 5 || !rowm[y]) continue;
        const int rm = rowm[y];
        const int boost = (int)(0.85f * (1.0f + 1.6f * flare) * 256.0f);
        uint8_t *q = &s_leak[y][3][0];
        for (int x = 3; x < 10; x++) {
            int vr = cr * rm >> 8; vr = vr * boost >> 8;
            int vg = cg * rm >> 8; vg = vg * boost >> 8;
            int vb = cb * rm >> 8; vb = vb * boost >> 8;
            if (vr > q[0]) q[0] = (uint8_t)(vr > 255 ? 255 : vr);
            if (vg > q[1]) q[1] = (uint8_t)(vg > 255 ? 255 : vg);
            if (vb > q[2]) q[2] = (uint8_t)(vb > 255 ? 255 : vb);
            q += 3;
        }
    }
    /* Active window: with the partial vertical mask and the fall^2
     * tail, large parts of the offscreen band are exactly zero, and
     * additive compositing of zero is pure waste. Scan once per frame
     * and let add_nearest skip the dead rows and columns. */
    s_leak_r0 = bh; s_leak_r1 = 0; s_leak_c0 = bw; s_leak_c1 = 0;
    for (int y = 0; y < bh; y++) {
        const uint8_t *q = &s_leak[y][0][0];
        for (int x = 0; x < bw; x++) {
            if (q[0] | q[1] | q[2]) {
                if (y < s_leak_r0) s_leak_r0 = y;
                if (y + 1 > s_leak_r1) s_leak_r1 = y + 1;
                if (x < s_leak_c0) s_leak_c0 = x;
                if (x + 1 > s_leak_c1) s_leak_c1 = x + 1;
            }
            q += 3;
        }
    }
    add_nearest(fb, W, y0, y1, &s_leak[0][0][0], bw, bh, LEAK_W,
                dxs, 0, 1, 1,
                (int)(sa * (float)cfg->right_leak) * frame_flick(frame) >> 8,
                shear, Ht / 2, W * 80 / 100, 166,
                s_leak_r0, s_leak_r1, s_leak_c0, s_leak_c1);
    edge_print(fb, W, y0, y1, dxs, band, (int)scroll, shear, Ht / 2,
               cr, cg, cb, (int)(sa * 230.0f));
}



/* -------------------------------------------- layer 2: corner film burn */

static void layer_burn(uint16_t *fb, int W, int Ht, int y0, int y1,
                       const super8_cfg_t *cfg, double t, uint32_t frame)
{
    if (cfg->corner_burn <= 0) return;
    const int bwid = (W * 24 / 100) & ~3;    /* multiple of 4: exactly 4x */
    const int bht = (Ht * 45 / 100) & ~3;
    const int bw = bwid / 4;
    const int bh = bht / 4;
    int prep = (frame != s_burn_frame);
    if (prep) s_burn_frame = frame;
    /* The blob wanders and breathes: height, x offset and alpha all on
     * slow independent sines, alpha in 0.25..0.70. */
    float alpha = 0.475f + 0.225f * sinf((float)t * 0.71f + 0.9f);
    float stretch = 1.0f + 0.22f * sinf((float)t * 0.53f + 2.1f);
    float cx = 0.42f + 0.16f * sinf((float)t * 0.37f);
    const float inv_bw = 1.0f / (float)bw;   /* no per-pixel divide */
    const float inv_bh = 1.0f / (float)bh;
    const float inv_stretch = 1.0f / stretch;
    if (!prep) {
        add_nearest(fb, W, y0, y1, &s_burn[0][0][0], bw, bh, BURN_W,
                    0, Ht - bht, 2, 2,
                    cfg->corner_burn * frame_flick(frame) >> 8, 0.0f, Ht / 2,
                    0, 255, s_burn_r0, s_burn_r1, s_burn_c0, s_burn_c1);
        return;
    }
    for (int y = 0; y < bh; y++) {
        float fy = (float)y * inv_bh;              /* 0 top .. 1 bottom */
        for (int x = 0; x < bw; x++) {
            float fx = (float)x * inv_bw;
            float dx = (fx - cx) * 1.9f;
            float dy = (fy - 0.62f) * inv_stretch;
            float d = sqrtf(dx * dx + dy * dy * 1.35f);
            float e = 1.0f - d * 1.55f;
            if (e < 0.0f) e = 0.0f;
            e = e * e * (3 - 2 * e);
            /* outer dark red-orange #B82E14, core warm gold #E5B84B */
            float k = e * e;
            uint8_t *p = &s_burn[y][x][0];
            p[0] = (uint8_t)((0xB8 + (0xE5 - 0xB8) * k) * e * alpha);
            p[1] = (uint8_t)((0x2E + (0xB8 - 0x2E) * k) * e * alpha);
            p[2] = (uint8_t)((0x14 + (0x4B - 0x14) * k) * e * alpha);
        }
    }
    blur3(&s_burn[0][0][0], bw, bh, BURN_W, 2);   /* ~8 px at full res */
    s_burn_r0 = bh; s_burn_r1 = 0; s_burn_c0 = bw; s_burn_c1 = 0;
    for (int y = 0; y < bh; y++) {
        const uint8_t *q = &s_burn[y][0][0];
        for (int x = 0; x < bw; x++) {
            if (q[0] | q[1] | q[2]) {
                if (y < s_burn_r0) s_burn_r0 = y;
                if (y + 1 > s_burn_r1) s_burn_r1 = y + 1;
                if (x < s_burn_c0) s_burn_c0 = x;
                if (x + 1 > s_burn_c1) s_burn_c1 = x + 1;
            }
            q += 3;
        }
    }
    add_nearest(fb, W, y0, y1, &s_burn[0][0][0], bw, bh, BURN_W,
                0, Ht - bht, 2, 2, cfg->corner_burn * frame_flick(frame) >> 8,
                0.0f, Ht / 2, 0, 255,
                s_burn_r0, s_burn_r1, s_burn_c0, s_burn_c1);
}
/* ----------------------------------------- layer 3: scratches and dust */
/* Unified damage pass, drawn OVER the lyric: bright vertical scratches
 * with tapered ends that cut through strokes, and dark emulsion dust and
 * hairlines that multiply into the white glyphs, so the text reads as
 * sitting inside the film instead of floating on top of it. */
static inline void mul_px(uint16_t *p, int f256)
{
    int r, g, b;
    unpack565(*p, &r, &g, &b);
    *p = pack565(r * f256 >> 8, g * f256 >> 8, b * f256 >> 8);
}

static void layer_scratches(uint16_t *fb, int W, int Ht, int y0, int y1,
                            const super8_cfg_t *cfg, uint32_t frame)
{
    if (cfg->scratch_strength <= 0) return;
    const float p = s8_rnd(frame * 131u + 17u);
    const int n = p < 0.25f ? 1 : (p < 0.35f ? 2 : 0);
    const int opac = cfg->scratch_over_text_opacity;      /* percent */
    for (int i = 0; i < n; i++) {
        const uint32_t s = frame * 31u + (uint32_t)i * 7u;
        const int x = (int)((0.20f + 0.60f * s8_rnd(s + 1u)) * (float)W);
        const int sy = (int)(s8_rnd(s + 2u) * (float)Ht * 0.3f);
        const int len = Ht / 2 + (int)(s8_rnd(s + 3u) * (float)Ht * 0.7f);
        const int core = (int)((float)opac * 2.56f *
                               (0.66f + 0.66f * s8_rnd(s + 4u)))
                         * frame_flick(frame) >> 8;
        for (int y = sy; y < sy + len; y++) {
            if (y < y0 || y >= y1) continue;
            const int k = y - sy;
            int tap = core;
            if (k < 8) tap = tap * k / 8;                 /* tapered ends */
            if (len - 1 - k < 8) tap = tap * (len - 1 - k) / 8;
            if (tap <= 0) continue;
            over_px(&fb[(size_t)(y - y0) * W + x], 214, 206, 190, tap);
        }
    }
    /* Dark emulsion dust: invisible on the black base, it bites small
     * notches out of the white strokes where it lands on them. */
    if (s8_rnd(frame * 149u + 5u) * 100.0f <
        (float)cfg->dark_dust_over_text_prob) {
        const int nd = 1 + (int)(s8_rnd(frame * 151u + 6u) * 3.0f);
        for (int i = 0; i < nd; i++) {
            const uint32_t s = frame * 157u + (uint32_t)i * 19u;
            const int x = (int)((0.15f + 0.70f * s8_rnd(s + 2u)) * (float)W);
            const int y = (int)((0.15f + 0.70f * s8_rnd(s + 3u)) * (float)Ht);
            const int dark = 256 - (int)((0.35f + 0.30f * s8_rnd(s + 4u)) *
                                         256.0f);
            const int sz = 1 + (int)(s8_rnd(s + 5u) * 2.0f);
            for (int dy = 0; dy < sz; dy++)
                for (int dx = 0; dx < sz; dx++) {
                    const int px = x + dx, py = y + dy;
                    if (px < 0 || px >= W || py < y0 || py >= y1) continue;
                    mul_px(&fb[(size_t)(py - y0) * W + px], dark);
                }
        }
        if (s8_rnd(frame * 179u + 7u) < 0.30f) {          /* dark hairline */
            const int x = (int)((0.25f + 0.50f * s8_rnd(frame * 181u + 8u)) *
                                (float)W);
            const int sy = (int)(s8_rnd(frame * 191u + 9u) * (float)Ht * 0.5f);
            const int len = Ht / 6 +
                            (int)(s8_rnd(frame * 193u + 10u) * (float)Ht / 3);
            const int depth = (int)(0.45f * 256.0f);
            for (int y = sy; y < sy + len; y++) {
                if (y < y0 || y >= y1) continue;
                const int k = y - sy;
                int tap = 256;
                if (k < 6) tap = 256 - depth * k / 6;
                if (len - 1 - k < 6) tap = 256 - depth * (len - 1 - k) / 6;
                mul_px(&fb[(size_t)(y - y0) * W + x], tap);
            }
        }
    }
}



/* ------------------------------------------------------------- gate weave
 * The whole text layer shifts by <=1 px every 2-3 frames, so the glyphs
 * read as exposed on film rather than printed on glass. */

static void weave(uint32_t frame, int *dx, int *dy)
{
    uint32_t slot = frame / 3u;      /* a new offset every 3 frames */
    *dx = (int)(s8_rnd(slot * 373u + 11u) * 3.0f) - 1;
    *dy = (int)(s8_rnd(slot * 373u + 12u) * 3.0f) - 1;
}
/* ---------------------------------------------------------- alpha blit */
/* emu > 0 turns on the text-surface film character: a low-frequency
 * uneven-emulsion mask multiplies the alpha down by up to emu percent,
 * and fine grain erodes the stroke brightness by about +-12 percent.
 * Both are gated on alpha, so they never touch the background. */
static void blit_alpha(uint16_t *fb, int W, int y0, int y1, int ox, int oy,
                       int w, int h, const uint8_t *alpha4,
                       int r, int g, int b, int scale256, uint32_t frame,
                       int emu)
{
    const int stride = (w + 1) / 2;
    scale256 = scale256 * frame_flick(frame) >> 8;
    const int dip = emu > 0 ? emu * 256 / 100 : 0;
    const int eox = (int)((frame * 3u) & 31u);
    const int eoy = (int)((frame * 5u) & 31u);
    const int gox = (int)((frame * 13u) & 63u);
    for (int y = 0; y < h; y++) {
        const int py = oy + y;
        if (py < y0 || py >= y1) continue;
        const uint8_t *row = alpha4 + (size_t)y * stride;
        uint16_t *drow = fb + (size_t)(py - y0) * W;
        const uint8_t *erow = &s_noise[(((uint32_t)(py + eoy) & 31u) << 5)];
        const uint8_t *nrow =
            &s_noise[(((uint32_t)(py * 5 + (int)frame) & 63u) << 6)];
        int x = 0;
        if ((ox & 1) == 1) {
            const int nib = (x & 1) ? (row[x >> 1] & 0x0F) : (row[x >> 1] >> 4);
            if (nib) {
                int a = nib * 17 * scale256 >> 8;
                if (dip)
                    a = a * (256 - dip + (erow[(x + eox) & 31] * dip >> 8)) >> 8;
                int rr = r, gg = g, bb = b;
                if (emu) {
                    const int dg = (((int)nrow[(x + gox) & 63] - 4) * r) >> 5;
                    rr += dg; gg += dg; bb += dg;
                }
                over_px(&drow[ox], rr, gg, bb, a);
            }
            x = 1;
        }
        for (; x + 1 < w; x += 2) {
            const int px = ox + x;
            if (px < 0 || px + 1 >= W) continue;
            const int nib0 = (x & 1) ? (row[x >> 1] & 0x0F) : (row[x >> 1] >> 4);
            const int xb = x + 1;
            const int nib1 = (xb & 1) ? (row[xb >> 1] & 0x0F)
                                      : (row[xb >> 1] >> 4);
            uint16_t p0 = drow[px], p1 = drow[px + 1];
            if (nib0) {
                int a = nib0 * 17 * scale256 >> 8;
                if (dip)
                    a = a * (256 - dip + (erow[(x + eox) & 31] * dip >> 8)) >> 8;
                int rr = r, gg = g, bb = b;
                if (emu) {
                    const int dg = (((int)nrow[(x + gox) & 63] - 4) * r) >> 5;
                    rr += dg; gg += dg; bb += dg;
                }
                over_px(&p0, rr, gg, bb, a);
            }
            if (nib1) {
                int a = nib1 * 17 * scale256 >> 8;
                if (dip)
                    a = a * (256 - dip + (erow[(xb + eox) & 31] * dip >> 8)) >> 8;
                int rr = r, gg = g, bb = b;
                if (emu) {
                    const int dg = (((int)nrow[(xb + gox) & 63] - 4) * r) >> 5;
                    rr += dg; gg += dg; bb += dg;
                }
                over_px(&p1, rr, gg, bb, a);
            }
            *(uint32_t *)&drow[px] = (uint32_t)p0 | ((uint32_t)p1 << 16);
        }
        for (; x < w; x++) {
            const int px = ox + x;
            if (px < 0 || px >= W) continue;
            const int nib = (x & 1) ? (row[x >> 1] & 0x0F) : (row[x >> 1] >> 4);
            if (!nib) continue;
            int a = nib * 17 * scale256 >> 8;
            if (dip)
                a = a * (256 - dip + (erow[(x + eox) & 31] * dip >> 8)) >> 8;
            int rr = r, gg = g, bb = b;
            if (emu) {
                const int dg = (((int)nrow[(x + gox) & 63] - 4) * r) >> 5;
                rr += dg; gg += dg; bb += dg;
            }
            over_px(&drow[px], rr, gg, bb, a);
        }
    }
}

/* Text with film-surface character. The deck's baked glow nibbles are
 * the halo shape: one deep-amber pass through the same plane puts warm
 * halation under and around the core (strong light scattering in the
 * emulsion), then the ivory core follows with uneven-emulsion density
 * and fine stroke grain. One extra pass, not four offset passes -- the
 * glow plane already knows where the halo belongs. */
static void blit_text(uint16_t *fb, int W, int y0, int y1, int ox, int oy,
                      int w, int h, const uint8_t *alpha4,
                      int r, int g, int b, int scale256, uint32_t frame,
                      const super8_cfg_t *cfg)
{
    blit_alpha(fb, W, y0, y1, ox, oy, w, h, alpha4,
               214, 110, 36, scale256 * 70 / 256, frame, 0);
    blit_alpha(fb, W, y0, y1, ox, oy, w, h, alpha4, r, g, b, scale256, frame,
               cfg->text_emulsion_unevenness);
}



static const int S8_COLOR[3][3] = {
    {243, 231, 211},   /* warm ivory #F3E7D3: pure white read cold
                        * against the caramel sprocket band on device */
    {255, 176, 64},    /* amber accent, echoes the leak band */
    {255, 183, 178},   /* pink   */
};
#define S8_SUB_R 0xC4
#define S8_SUB_G 0xB9
#define S8_SUB_B 0xA8

/* ------------------------------------------------------- stage A: vinyl */

static void stage_vinyl(uint16_t *fb, int W, int H, int y0, int y1,
                        const super8_cfg_t *cfg, double t)
{
    int cx = W / 2;
    int cy = (int)(H * 0.40f);
    int r = (int)(0.28f * (W < H ? W : H));       /* diameter 0.56*min */
    float rot = (float)t * 3.316f;                /* ~190 deg/s in rad */
    int lr = (int)(r * 0.36f);
    /* The rotating index tick and the static highlight wedge are tested
     * with cross/dot products against unit vectors instead of atan2f
     * per disc pixel: atan2f is software on Xtensa and the disc is
     * ~32k pixels. sqrtf stays -- it is a hardware instruction. */
    const float urx = cosf(rot), ury = sinf(rot);
    const float a0 = -2.35f, a1 = -1.75f;
    const float u0x = cosf(a0), u0y = sinf(a0);
    const float u1x = cosf(a1), u1y = sinf(a1);
    const float am = (a0 + a1) * 0.5f;
    const float umx = cosf(am), umy = sinf(am);
    const float sin_half = sinf((a1 - a0) * 0.5f);
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < y0 || y >= y1) continue;
        uint16_t *dst = fb + (size_t)(y - y0) * W;
        for (int x = cx - r; x <= cx + r; x++) {
            if (x < 0 || x >= W) continue;
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r * r) continue;
            float d = sqrtf((float)d2);
            if (d < lr) {
                /* Label: flat warm disc with a rotating index tick. */
                float cross = urx * (float)dy - ury * (float)dx;
                float dot = urx * (float)dx + ury * (float)dy;
                int tick = dot > 0.0f && fabsf(cross) < d * 0.10f;
                if (d < 4.0f) { dst[x] = pack565(10, 10, 12); continue; }
                dst[x] = tick ? pack565(250, 246, 236)
                              : pack565(196, 116, 26);
            } else {
                int ring = ((int)d % 6) < 2 ? 34 : 22;
                if (cfg->vinyl_body) ring = ((int)d % 6) < 2 ? 118 : 152;
                dst[x] = pack565(ring, ring, ring + 4);
            }
        }
    }
    /* Static diagonal highlight sector over the spinning disc: light on
     * the vinyl, not part of it, so it must not rotate. */
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < y0 || y >= y1) continue;
        for (int x = cx - r; x <= cx + r; x++) {
            if (x < 0 || x >= W) continue;
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r * r || d2 < lr * lr) continue;
            float fdx = (float)dx, fdy = (float)dy;
            if (u0x * fdy - u0y * fdx < 0.0f) continue;   /* before a0 */
            if (u1x * fdy - u1y * fdx > 0.0f) continue;   /* after  a1 */
            float d = sqrtf((float)d2);
            float crossm = umx * fdy - umy * fdx;
            float edge = 1.0f - fabsf(crossm) / (d * sin_half + 1e-6f);
            if (edge < 0.0f) edge = 0.0f;
            float rad = 1.0f - (d - lr) / (float)(r - lr);
            int v = (int)(46.0f * edge * (0.35f + 0.65f * rad));
            add_px(&fb[(size_t)(y - y0) * W + x], v, v, v + 2);
        }
    }
}

/* ------------------------------------------------- stage C: tear + DVD */

static const uint8_t S8_GLYPH[5][5] = {   /* D, V, I, E, O at 3x5 */
    {0b110, 0b101, 0b101, 0b101, 0b110},
    {0b101, 0b101, 0b101, 0b101, 0b010},
    {0b111, 0b010, 0b010, 0b010, 0b111},
    {0b111, 0b100, 0b110, 0b100, 0b111},
    {0b111, 0b101, 0b101, 0b101, 0b111},
};

static void dvd_text(uint16_t *fb, int W, int H, int y0, int y1,
                     int ox, int oy, int scale,
                     const char *s, int r, int g, int b)
{
    (void)H;
    for (; *s; s++) {
        int idx = *s == 'D' ? 0 : *s == 'V' ? 1 : *s == 'I' ? 2
                : *s == 'E' ? 3 : *s == 'O' ? 4 : -1;
        if (idx >= 0) {
            for (int ry = 0; ry < 5; ry++)
                for (int rx = 0; rx < 3; rx++)
                    if (S8_GLYPH[idx][ry] & (4 >> rx))
                        for (int sy = 0; sy < scale; sy++)
                            for (int sx = 0; sx < scale; sx++) {
                                int px = ox + rx * scale + sx;
                                int py = oy + ry * scale + sy;
                                if (px >= 0 && px < W && py >= y0 && py < y1)
                                    fb[(size_t)(py - y0) * W + px] =
                                        pack565(r, g, b);
                            }
        }
        ox += 4 * scale;
    }
}

static void stage_dvd(uint16_t *fb, int W, int H, int y0, int y1, double to,
                      uint32_t frame)
{
    /* Snow base with a soft vignette. Pair stores, and the noise comes
     * from the grain tile rather than a per-pixel hash: this loop is
     * 103k pixels and measured 62 ms with 16-bit stores + hashes. */
    const int noy = (int)(frame * 11u) & 63;
    const int nox = (int)(frame * 17u) & 63;
    for (int y = y0; y < y1; y++) {
        float vy = ((float)y / (float)H - 0.5f) * 2.0f;
        uint32_t *dst32 = (uint32_t *)(fb + (size_t)(y - y0) * W);
        const uint8_t *nrow = &s_noise[(((y + noy) & 63) << 6)];
        for (int x = 0; x + 1 < W; x += 2) {
            float vx = ((float)x / (float)W - 0.5f) * 2.0f;
            float vig = 1.0f - 0.30f * (vx * vx + vy * vy) * 0.5f;
            int g0 = (int)((56.0f + (float)nrow[(x + nox) & 63] * 5.5f) * vig);
            float vx1 = ((float)(x + 1) / (float)W - 0.5f) * 2.0f;
            float vig1 = 1.0f - 0.30f * (vx1 * vx1 + vy * vy) * 0.5f;
            int g1 = (int)((56.0f + (float)nrow[(x + 1 + nox) & 63] * 5.5f) * vig1);
            dst32[x >> 1] = (uint32_t)pack565(g0, g0, g0 + 2) |
                            ((uint32_t)pack565(g1, g1, g1 + 2) << 16);
        }
        if ((W & 1) == 1) {
            int x = W - 1;
            float vx = ((float)x / (float)W - 0.5f) * 2.0f;
            float vig = 1.0f - 0.30f * (vx * vx + vy * vy) * 0.5f;
            int g = (int)((56.0f + (float)nrow[(x + nox) & 63] * 5.5f) * vig);
            fb[(size_t)(y - y0) * W + x] = pack565(g, g, g + 2);
        }
    }
    if (to < 0.4) {
        /* VHS scanline tear: horizontal bands shifted sideways, with a
         * bright separation line where bands meet. */
        uint32_t seed = frame * 911u;
        int y = 0;
        while (y < H) {
            int bh = 6 + (int)(s8_rnd(seed + (uint32_t)y) * 12.0f);
            int off = (int)((s8_rnd(seed + (uint32_t)y + 1u) - 0.5f) * 44.0f);
            for (int ry = y; ry < y + bh && ry < H; ry++) {
                if (ry < y0 || ry >= y1) continue;
                uint16_t *row = fb + (size_t)(ry - y0) * W;
                uint16_t tmp[S8_MAX_W];
                memcpy(tmp, row, (size_t)W * 2);
                for (int x = 0; x < W; x++) {
                    int sx = x - off;
                    if (sx < 0) sx += W;
                    if (sx >= W) sx -= W;
                    row[x] = tmp[sx];
                }
                if (ry == y) row[0] = pack565(230, 230, 232);
            }
            y += bh;
        }
    }
    /* Bouncing logo: triangle waves give constant diagonal speed with
     * exact edge reflection; the colour changes on every bounce. */
    const int LW = 74, LH = 40;
    const float TX = 7.3f, TY = 5.1f;
    float ux = (float)to / TX, uy = (float)to / TY;
    float fxv = ux - floorf(ux), fyv = uy - floorf(uy);
    float tx = (fmodf(floorf(ux), 2.0f) != 0.0f) ? 1.0f - fxv : fxv;
    float ty = (fmodf(floorf(uy), 2.0f) != 0.0f) ? 1.0f - fyv : fyv;
    int px = 6 + (int)(tx * (float)(W - LW - 12));
    int py = 6 + (int)(ty * (float)(H - LH - 12));
    int bounces = (int)floorf(ux) + (int)floorf(uy);
    static const int PAL[4][3] = {
        {0xF2, 0xD0, 0x27}, {0xB8, 0x9C, 0xF5},
        {0xE8, 0x4A, 0x27}, {0x4D, 0xD0, 0xE1},
    };
    const int *c = PAL[((bounces % 4) + 4) % 4];
    /* Dark tinted disc behind, bright lettering on top, so the logo
     * reads against the snow instead of dissolving into it. */
    for (int y = 0; y < LH; y++) {
        int pyy = py + y;
        if (pyy < y0 || pyy >= y1) continue;
        for (int x = 0; x < LW; x++) {
            int dxc = x - LW / 2, dyc = (y - LH / 2) * 2;
            if (dxc * dxc + dyc * dyc > (LW / 2) * (LW / 2)) continue;
            fb[(size_t)(pyy - y0) * W + px + x] =
                pack565(c[0] / 5, c[1] / 5, c[2] / 5);
        }
    }
    dvd_text(fb, W, H, y0, y1, px + 14, py + 7, 3, "DVD", c[0], c[1], c[2]);
    dvd_text(fb, W, H, y0, y1, px + 16, py + 25, 2, "VIDEO", c[0], c[1], c[2]);
}
/* ------------------------------------------------------------- the frame */
void super8_frame_range(uint16_t *fb, int W, int H, int y0, int y1,
                        const super8_cfg_t *cfg, const super8_deck_t *deck,
                        double t, uint32_t frame)
{
    uint32_t _t = tick();
    if (!s_noise_ready) {
        noise_init();      /* stage C never calls layer_base, which used
                            * to be the only initialiser */
    }
    if (!s_ovpal_ready) ov_init();
    const float dur = deck->duration;
    const float outro = (float)SUPER8_OUTRO_SEC;
    const float first_line = deck->count && deck->cards[0].kind == 1
                                 ? deck->cards[0].end : 0.0f;

    if (t >= dur - outro) {
        stage_dvd(fb, W, H, y0, y1, t - (dur - outro), frame);
        S8_TICK(5);
        s_acc_n++;
        return;
    }
    if (t < first_line) {
        layer_base(fb, W, y0, y1, cfg, frame, 1);
        S8_TICK(0);
        stage_vinyl(fb, W, H, y0, y1, cfg, t);
        /* Titles sit just under the record, not at a fixed fraction of
         * H: the title plane is a single row now and the record bottom
         * is the anchor the reference uses. Same geometry as
         * stage_vinyl(). */
        const int vcy = (int)(H * 0.40f);
        const int vr = (int)(0.28f * (W < H ? W : H));
        const int ty = vcy + vr + 6;
        const super8_card_t *in = NULL;
        for (int i = 0; i < deck->count; i++)
            if (deck->cards[i].kind == 1) { in = &deck->cards[i]; break; }
        if (in) {
            int fade = (int)(256.0f * (float)((t - in->start) / 0.15));
            if (fade > 256) fade = 256;
            if (fade < 0) fade = 0;
            const int *col = S8_COLOR[in->color % 3];
            blit_text(fb, W, y0, y1, (W - in->w[0]) / 2, ty,
                      in->w[0], in->h[0], in->alpha[0],
                      col[0], col[1], col[2], fade, frame, cfg);
            if (cfg->show_subtitle && in->sub_alpha)
                blit_text(fb, W, y0, y1,
                          (W - in->sub_w) / 2,
                          ty + in->sub_dy,
                          in->sub_w, in->sub_h, in->sub_alpha,
                          S8_SUB_R, S8_SUB_G, S8_SUB_B, fade, frame, cfg);
        }
        S8_TICK(5);
        s_acc_n++;
        return;
    }

    /* Stage B: the Super 8 gate. Z-order is now physical: base, then the
     * lyric with its film-surface character, then every damage and light
     * layer on top of the glyphs, then the unified post pass. */
    layer_base(fb, W, y0, y1, cfg, frame, 0);
    S8_TICK(0);
    /* Resident real-footage leak, under the glyphs (see the budget note
     * at the overlay section). */
    ov_leak_light((int)((float)t * 12.0f / 5.84f) % OV_LEAK_N,
                  110 * frame_flick(frame) >> 8);
    layer_ovleak(fb, W, y0, y1);
    S8_TICK(7);

    const super8_card_t *cur = NULL;
    for (int i = 0; i < deck->count; i++) {
        if (t >= deck->cards[i].start && t < deck->cards[i].end) {
            cur = &deck->cards[i];
            break;
        }
    }
    if (cur) {
        int dx, dy;
        weave(frame, &dx, &dy);
        const float age = (float)(t - cur->start);
        int fade = (int)(256.0f * (age / 0.13f));       /* 100-150 ms in */
        if (fade > 256) fade = 256;
        /* Asymmetric safe area: the right 18% belongs to the sprocket
         * band, so text centres on 0.43 W. Vertically the block is
         * centred at 0.47 H -- slightly high -- and clamped into a 15%
         * top/bottom safe margin, because the 25 mm cube's bevel throws
         * a rainbow band across the bottom of the glass that a low
         * second row would sit in. */
        const int cx = (int)(W * 0.43f);
        const int safe_top = H * 15 / 100;
        const int safe_bot = H * 85 / 100;
        int anchor = (int)(H * 0.47f) - (int)cur->block_h / 2;
        if (anchor < safe_top) anchor = safe_top;
        if (anchor + (int)cur->block_h > safe_bot)
            anchor = safe_bot - (int)cur->block_h;
        const int *col = S8_COLOR[cur->color % 3];
        for (int i = 0; i < cur->rows; i++) {
            blit_text(fb, W, y0, y1, cx - cur->w[i] / 2 + dx,
                      anchor + cur->dy[i] + dy, cur->w[i], cur->h[i],
                      cur->alpha[i], col[0], col[1], col[2], fade, frame, cfg);
        }
        if (cfg->show_subtitle && cur->sub_alpha)
            blit_text(fb, W, y0, y1, cx - cur->sub_w / 2 + dx,
                      anchor + cur->sub_dy + dy,
                      cur->sub_w, cur->sub_h, cur->sub_alpha,
                      S8_SUB_R, S8_SUB_G, S8_SUB_B, fade, frame, cfg);
    }
    S8_TICK(4);
    layer_leak(fb, W, H, y0, y1, cfg, t, frame);
    S8_TICK(1);
    layer_burn(fb, W, H, y0, y1, cfg, t, frame);
    S8_TICK(2);
    /* Resident real-footage dust, over the glyphs: supplements the
     * procedural dark dust that bites strokes. */
    {
        const int di = (int)((float)t * 8.0f / 10.0f) % OV_DUST_N;
        if (di != s_dust_idx) {
            s_dust_idx = di;
            ov_window(OV_DUST[di], s_dust_win);
        }
        add_indexed(fb, W, y0, y1, OV_DUST[di],
                    204 * frame_flick(frame) >> 8, s_dust_win,
                    W * 80 / 100, 166, 12);
    }
    S8_TICK(8);
    /* Line-entry burn sweep over the glyphs, 10 frames over 1.2 s.
     * Chunk steps within a line arrive every ~0.8 s; sweeping on each
     * would keep the burn resident. It fires when a new line block
     * appears: layout 1 cards are whole lines, layout 2 lines start at
     * rows==1. */
    if (cur && (cur->layout == 1 || cur->rows == 1)) {
        const float age = (float)(t - cur->start);
        if (age >= 0.0f && age < 1.2f) {
            int si = (int)(age / 1.2f * (float)OV_SWEEP_N);
            if (si >= OV_SWEEP_N) si = OV_SWEEP_N - 1;
            if (si != s_sweep_idx) {
                s_sweep_idx = si;
                ov_window(OV_SWEEP[si], s_sweep_win);
            }
            const int g = (int)(217.0f * sinf(3.14159f * age / 1.2f))
                          * frame_flick(frame) >> 8;
            add_indexed(fb, W, y0, y1, OV_SWEEP[si], g, s_sweep_win,
                        W * 80 / 100, 166, 140);
        }
    }
    S8_TICK(9);
    layer_scratches(fb, W, H, y0, y1, cfg, frame);
    S8_TICK(3);
    if (cfg->show_progress_bar) {
        const int pw = (int)(W * 0.36f), px0 = (int)(W * 0.42f) - pw / 2;
        const int py = H - 10;
        if (py >= y0 && py < y1) {
            for (int x = 0; x < pw; x++)
                fb[(size_t)(py - y0) * W + px0 + x] = pack565(52, 34, 16);
            const int done = (int)((float)(t / dur) * (float)pw);
            for (int x = 0; x < done && x < pw; x++)
                fb[(size_t)(py - y0) * W + px0 + x] = pack565(255, 176, 64);
        }
    }
    s_acc_n++;
}

void super8_frame(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                  const super8_deck_t *deck, double t, uint32_t frame)
{
    super8_frame_range(fb, W, H, 0, H, cfg, deck, t, frame);
}

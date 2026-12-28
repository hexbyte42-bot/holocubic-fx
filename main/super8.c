#include "super8.h"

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
                        float shear, int cy)
{
    const int dh = bh << sy;
    const int dw = bw << sx;
    for (int y = 0; y < dh; y++) {
        int py = dy + y;
        if (py < y0 || py >= y1) continue;
        const uint8_t *src = &buf[(((y - dy) >> sy) * stride) * 3];
        uint16_t *drow = fb + (size_t)(py - y0) * W;
        /* Per-row horizontal offset: a shear, which is what a small
         * rotation of a tall thin strip looks like, and it costs one
         * multiply per row instead of a per-pixel transform. */
        int dxr = dx + (int)(shear * (float)(py - cy));
        int x = 0;
        if ((dxr & 1) == 1) {
            if (dxr >= 0 && dxr < W) {
                add_px(&drow[dxr], src[0] * gain >> 8, src[1] * gain >> 8,
                       src[2] * gain >> 8);
            }
            x = 1;
        }
        for (; x + 1 < dw; x += 2) {
            int px = dxr + x;
            if (px < 0 || px + 1 >= W) continue;
            const uint8_t *q0 = src + (x >> sx) * 3;
            const uint8_t *q1 = src + ((x + 1) >> sx) * 3;
            uint16_t p0 = drow[px], p1 = drow[px + 1];
            add_px(&p0, q0[0] * gain >> 8, q0[1] * gain >> 8,
                   q0[2] * gain >> 8);
            add_px(&p1, q1[0] * gain >> 8, q1[1] * gain >> 8,
                   q1[2] * gain >> 8);
            *(uint32_t *)&drow[px] = (uint32_t)p0 | ((uint32_t)p1 << 16);
        }
        for (; x < dw; x++) {
            int px = dxr + x;
            if (px < 0 || px >= W) continue;
            const uint8_t *q = src + (x >> sx) * 3;
            add_px(&drow[px], q[0] * gain >> 8, q[1] * gain >> 8,
                   q[2] * gain >> 8);
        }
    }
}

/* ---------------------------------------------------------------- config */

/* Per-layer self-measurement. The clock is injected so this file stays
 * free of ESP-IDF includes; the host harness leaves it NULL and the
 * slots stay zero. */
static uint32_t (*s_now_us)(void);
static uint64_t s_acc[6];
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
    cfg->strip_wander = 255;
    cfg->strip_tilt = 255;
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
    /* Projector lamp flicker: +-2..4 levels of brightness per frame. */
    int flick = (int)(s8_rnd(frame * 2654435761u) * 5.0f) - 2;
    int br = 8 + flick, bg = 7 + flick, bb = 6 + flick;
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

static uint32_t s_leak_frame = 0xFFFFFFFFu;
static uint32_t s_burn_frame = 0xFFFFFFFFu;

static void layer_leak(uint16_t *fb, int W, int Ht, int y0, int y1,
                       const super8_cfg_t *cfg, double t, uint32_t frame)
{
    if (cfg->right_leak <= 0) return;
    const int band = (W * 18 / 100 + 1) & ~1;   /* even: exactly 2x */
    const int bw = band / 2;
    const int bh = Ht / 2;
    /* The offscreen fill + blur describe the whole band, not one strip;
     * strip rendering calls this once per strip, so prepare it once per
     * frame index and reuse. */
    int prep = (frame != s_leak_frame);
    if (prep) s_leak_frame = frame;
    /* Breathing between deep red, caramel and warm amber: two slow
     * incommensurate sines, period roughly 3-6 s, never quite repeating. */
    float u = 0.5f + 0.5f * sinf((float)t * 1.31f + 1.7f * sinf((float)t * 0.43f));
    float v = 0.5f + 0.5f * sinf((float)t * 0.87f + 2.9f);
    float m = u * 0.65f + v * 0.35f;
    int cr, cg, cb;
    if (m < 0.5f) {          /* #6E180B -> #D96818 */
        float k = m * 2.0f;
        cr = (int)(0x6E + (0xD9 - 0x6E) * k);
        cg = (int)(0x18 + (0x68 - 0x18) * k);
        cb = (int)(0x0B + (0x18 - 0x0B) * k);
    } else {                 /* #D96818 -> #F2A63B */
        float k = (m - 0.5f) * 2.0f;
        cr = (int)(0xD9 + (0xF2 - 0xD9) * k);
        cg = (int)(0x68 + (0xA6 - 0x68) * k);
        cb = (int)(0x18 + (0x3B - 0x18) * k);
    }
    /* Sprocket holes scroll; a per-frame jitter gives the pulled-film
     * micro-stutter instead of a perfectly smooth crawl. */
    float scroll = (float)(t * 46.0) + s8_rnd(frame * 7u + 3u) * 1.5f;
    /* The strip is not pinned to the rim: a slow shaped wander sends it
     * across the frame and over the lyric now and then (u^2.2 keeps it
     * home near the edge most of the time), and a slow lean shears it
     * into a diagonal. Both are additive, so crossing the glyphs reads
     * as film laid over the projection, not as a hole in the text. */
    float wu = 0.5f + 0.5f * sinf((float)t * 0.19f + 1.1f * sinf((float)t * 0.057f));
    float wander = -powf(wu, 1.8f) * (float)W * 0.62f
                   * (float)cfg->strip_wander / 255.0f;
    float ang = (0.10f + 0.10f * sinf((float)t * 0.061f + 2.0f))
                * sinf((float)t * 0.043f + 0.7f);
    float shear = tanf(ang) * (float)cfg->strip_tilt / 255.0f;
    int dxs = (W - band) + (int)wander;
    if (!prep) {
        add_nearest(fb, W, y0, y1, &s_leak[0][0][0], bw, bh, LEAK_W,
                    dxs, 0, 1, 1, cfg->right_leak, shear, Ht / 2);
        return;
    }
    const float period = 17.0f;              /* half-res px between holes */
    const float inv_bw = 1.0f / (float)bw;   /* no per-pixel divide */
    const float hole_ix = 1.0f / (bw * 0.30f);
    const float hole_iy = 1.0f / (period * 0.26f);
    for (int y = 0; y < bh; y++) {
        float fy = (float)y + 0.5f;
        float hy = fmodf(fy + scroll, period);
        for (int x = 0; x < bw; x++) {
            /* Horizontal falloff: brightest at the rim, blurring inward.
             * The ramp reaches full early so the lit part of the band is
             * wider than the smoothstep alone would give. */
            float fx = (float)x * inv_bw;          /* 0 at inner edge */
            float fall = fx * 1.7f;
            if (fall > 1.0f) fall = 1.0f;
            fall = fall * fall * (3 - 2 * fall);
            /* Rounded hole: a dark slot in the middle of the band. Kept
             * at 0.35, not black, so the blur reads it as a soft
             * perforation shadow instead of a cut-out. */
            float hx = (float)(x - bw * 0.55f) * hole_ix;
            float hyy = (hy - period * 0.5f) * hole_iy;
            float hole = (hx * hx + hyy * hyy) < 1.0f ? 0.45f : 1.0f;
            uint8_t *p = &s_leak[y][x][0];
            p[0] = (uint8_t)(cr * fall * hole * 0.55f);
            p[1] = (uint8_t)(cg * fall * hole * 0.55f);
            p[2] = (uint8_t)(cb * fall * hole * 0.55f);
        }
    }
    blur3(&s_leak[0][0][0], bw, bh, LEAK_W, 3);   /* ~6 px at full res */
    add_nearest(fb, W, y0, y1, &s_leak[0][0][0], bw, bh, LEAK_W,
                dxs, 0, 1, 1, cfg->right_leak, shear, Ht / 2);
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
                    0, Ht - bht, 2, 2, cfg->corner_burn, 0.0f, Ht / 2);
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
    add_nearest(fb, W, y0, y1, &s_burn[0][0][0], bw, bh, BURN_W,
                0, Ht - bht, 2, 2, cfg->corner_burn, 0.0f, Ht / 2);
}

/* ----------------------------------------- layer 3: scratches and dust */

static void layer_scratches(uint16_t *fb, int W, int Ht, int y0, int y1,
                            const super8_cfg_t *cfg, uint32_t frame)
{
    if (cfg->scratch_strength <= 0) return;
    float p = s8_rnd(frame * 131u + 17u);
    int n = p < 0.25f ? 1 : (p < 0.35f ? 2 : 0);   /* 25-35% of frames */
    for (int i = 0; i < n; i++) {
        uint32_t s = frame * 977u + (uint32_t)i * 13u;
        /* biased toward mid-frame, as real gate scratches are */
        float fx = 0.18f + 0.64f * s8_rnd(s + 1u);
        int x = (int)(fx * (float)W);
        /* Warm cream at 0.20-0.45 alpha: on device the old 0.25-0.65
         * near-white line read as a hard digital stroke where it
         * crossed a glyph. Drawn before the text layer, so glyphs
         * overwrite it; only the halo lets a little through. */
        int a = (int)((0.20f + 0.25f * s8_rnd(s + 2u)) * 256 *
                      cfg->scratch_strength / 255);
        int sy = s8_rnd(s + 3u) < 0.5f
                     ? 0 : (int)(s8_rnd(s + 4u) * (float)Ht * 0.6f);
        int len = s8_rnd(s + 3u) < 0.5f
                      ? Ht - sy
                      : (int)((float)Ht * (0.25f + 0.5f * s8_rnd(s + 5u)));
        if (sy + len > Ht) len = Ht - sy;
        int g = 206 + (int)(s8_rnd(s + 6u) * 24);   /* warm cream, not white */
        int ya = sy < y0 ? y0 : sy;
        int yb = sy + len > y1 ? y1 : sy + len;
        for (int y = ya; y < yb; y++) {
            over_px(&fb[(size_t)(y - y0) * W + x], g, g - 6, g - 20, a);
        }
    }
    if (s8_rnd(frame * 613u + 5u) < 0.15f) {        /* dust specks */
        int dn = 1 + (int)(s8_rnd(frame * 613u + 6u) * 2.0f);
        for (int i = 0; i < dn; i++) {
            uint32_t s = frame * 251u + (uint32_t)i * 7u;
            int x = (int)(s8_rnd(s) * (float)W);
            int y = (int)(s8_rnd(s + 1u) * (float)Ht);
            int sz = 1 + (int)(s8_rnd(s + 2u) * 2.0f);
            int white = s8_rnd(s + 3u) < 0.5f;
            for (int dy = 0; dy < sz; dy++)
                for (int dx = 0; dx < sz; dx++)
                    if (y + dy >= y0 && y + dy < y1 && x + dx < W)
                        fb[(size_t)(y + dy - y0) * W + x + dx] =
                            white ? pack565(225, 222, 214) : pack565(0, 0, 0);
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

static void blit_alpha(uint16_t *fb, int W, int y0, int y1, int ox, int oy,
                       int w, int h, const uint8_t *alpha4,
                       int r, int g, int b, int scale256)
{
    const int stride = (w + 1) / 2;      /* hoisted: was per row */
    for (int y = 0; y < h; y++) {
        int py = oy + y;
        if (py < y0 || py >= y1) continue;
        const uint8_t *row = alpha4 + (size_t)y * stride;
        uint16_t *dst = fb + (size_t)(py - y0) * W;
        int x = 0;
        if (ox & 1) {                    /* align pair stores to even fb x */
            int nib = row[0] >> 4;
            if (nib && ox >= 0 && ox < W) {
                int a = nib * 17 * scale256 >> 8;
                if (a > 256) a = 256;
                over_px(&dst[ox], r, g, b, a);
            }
            x = 1;
        }
        for (; x + 1 < w; x += 2) {
            int px = ox + x;
            if (px < 0 || px + 1 >= W) {
                continue;
            }
            int n0 = (x & 1) ? (row[x >> 1] & 0x0F) : (row[x >> 1] >> 4);
            int n1 = ((x + 1) & 1) ? (row[(x + 1) >> 1] & 0x0F)
                                   : (row[(x + 1) >> 1] >> 4);
            if (!n0 && !n1) continue;
            uint16_t p0 = dst[px], p1 = dst[px + 1];
            if (n0) {
                int a = n0 * 17 * scale256 >> 8;
                if (a > 256) a = 256;
                over_px(&p0, r, g, b, a);
            }
            if (n1) {
                int a = n1 * 17 * scale256 >> 8;
                if (a > 256) a = 256;
                over_px(&p1, r, g, b, a);
            }
            *(uint32_t *)&dst[px] = (uint32_t)p0 | ((uint32_t)p1 << 16);
        }
        for (; x < w; x++) {
            int px = ox + x;
            if (px < 0 || px >= W) continue;
            int nib = (x & 1) ? (row[x >> 1] & 0x0F) : (row[x >> 1] >> 4);
            if (!nib) continue;
            int a = nib * 17 * scale256 >> 8;
            if (a > 256) a = 256;
            over_px(&dst[px], r, g, b, a);
        }
    }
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
            blit_alpha(fb, W, y0, y1, (W - in->w[0]) / 2, ty,
                       in->w[0], in->h[0], in->alpha[0],
                       col[0], col[1], col[2], fade);
            if (cfg->show_subtitle && in->sub_alpha)
                blit_alpha(fb, W, y0, y1,
                           (W - in->sub_w) / 2,
                           ty + in->sub_dy,
                           in->sub_w, in->sub_h, in->sub_alpha,
                           S8_SUB_R, S8_SUB_G, S8_SUB_B, fade);
        }
        S8_TICK(5);
        s_acc_n++;
        return;
    }

    /* Stage B: the Super 8 gate. */
    layer_base(fb, W, y0, y1, cfg, frame, 0);
    S8_TICK(0);
    layer_leak(fb, W, H, y0, y1, cfg, t, frame);
    S8_TICK(1);
    layer_burn(fb, W, H, y0, y1, cfg, t, frame);
    S8_TICK(2);
    layer_scratches(fb, W, H, y0, y1, cfg, frame);
    S8_TICK(3);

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
        float age = (float)(t - cur->start);
        int fade = (int)(256.0f * (age / 0.13f));       /* 100-150 ms in */
        if (fade > 256) fade = 256;
        /* Asymmetric safe area: the right 18% belongs to the sprocket
         * band, so text centres on 0.43 W. Vertically the block is
         * centred at 0.47 H -- slightly high -- and clamped into a 15%
         * top/bottom safe margin, because the 25 mm cube's bevel throws
         * a rainbow band across the bottom of the glass that a low
         * second row would sit in. */
        int cx = (int)(W * 0.43f);
        int safe_top = H * 15 / 100;
        int safe_bot = H * 85 / 100;
        int anchor = (int)(H * 0.47f) - (int)cur->block_h / 2;
        if (anchor < safe_top) anchor = safe_top;
        if (anchor + (int)cur->block_h > safe_bot)
            anchor = safe_bot - (int)cur->block_h;
        const int *col = S8_COLOR[cur->color % 3];
        for (int i = 0; i < cur->rows; i++) {
            blit_alpha(fb, W, y0, y1, cx - cur->w[i] / 2 + dx,
                       anchor + cur->dy[i] + dy, cur->w[i], cur->h[i],
                       cur->alpha[i], col[0], col[1], col[2], fade);
        }
        if (cfg->show_subtitle && cur->sub_alpha)
            blit_alpha(fb, W, y0, y1, cx - cur->sub_w / 2 + dx,
                       anchor + cur->sub_dy + dy,
                       cur->sub_w, cur->sub_h, cur->sub_alpha,
                       S8_SUB_R, S8_SUB_G, S8_SUB_B, fade);
    }
    S8_TICK(4);
    if (cfg->show_progress_bar) {
        int pw = (int)(W * 0.36f), px0 = (int)(W * 0.42f) - pw / 2;
        int py = H - 10;
        if (py >= y0 && py < y1) {
            for (int x = 0; x < pw; x++)
                fb[(size_t)(py - y0) * W + px0 + x] = pack565(52, 34, 16);
            int done = (int)((float)(t / dur) * (float)pw);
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

#include "super8.h"
#ifdef S8_FOLD_TEST_HOOK
int s_test_fold_off;
#endif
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
    if (v < 0) return 0;
    return v > 255 ? 255 : v;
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
#define LEAK_W  ((S8_MAX_W * 12 / 100) / 2 + 4)   /* half-res band width  */
#define LEAK_H  (S8_MAX_H / 2 + 2)
#define BURN_W  ((S8_MAX_W * 40 / 100) / 4 + 2)   /* quarter-res blob     */
#define BURN_H  (S8_MAX_H * 48 / 100 / 4 + 4)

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

static uint8_t s_noise[64 * 64];
static bool s_noise_ready;

static void noise_init(void)
{
    for (int i = 0; i < 64 * 64; i++) {
        s_noise[i] = (uint8_t)(s8_hash((uint32_t)i * 2654435761u) & 7u);
    }
    s_noise_ready = true;
}

/* Triangular dither (+-1, p = 1/4,1/2,1/4) for the additive light
 * layers: the leak gradients are smooth in float but quantise twice
 * (indexed8 bake, RGB565 pack), and the dark ends showed concentric
 * contour bands. One triangular LSB before quantisation turns the
 * contours into invisible noise. Text stays undithered on purpose. */
static inline int tri_d(int x, int y, uint32_t f)
{
    const int n1 = s_noise[((((int)f * 3 + y) & 63) << 6) +
                           ((x * 3 + (int)f * 7) & 63)];
    const int n2 = s_noise[(((y * 5 + 31) & 63) << 6) +
                           ((x + (int)f * 13) & 63)];
    const int t = n1 + n2;
    return (t >= 10) - (t <= 4);   /* n1+n2 in 0..14: triangular +-1 */
}

/* Nearest-neighbour integer upscale of an offscreen RGB buffer, added
 * into fb. The leak band is exactly 2x and the burn exactly 4x, so
 * bilinear bought nothing once the low-res blur -- which is what
 * provides the softness -- was in place. sx/sy are log2 of the scale:
 * 1 = 2x, 2 = 4x. */
static inline void screen_warm_px(uint16_t *p, int r, int g, int b)
{
    if ((r | g | b) == 0) return;
    int R, G, B;
    unpack565(*p, &R, &G, &B);
    int tint_g = (r * 72) >> 8;
    int tint_b = (r * 128) >> 8;
    if (tint_g > 60) tint_g = 60;
    if (tint_b > 96) tint_b = 96;
    const int nR = R + r - ((R * r) >> 8);
    const int g0 = (G * (256 - tint_g)) >> 8;
    const int b0 = (B * (256 - tint_b)) >> 8;
    const int nG = g0 + g - ((g0 * g) >> 8);
    const int nB = b0 + b - ((b0 * b) >> 8);
    *p = pack565(nR, nG, nB);
}

static void add_nearest(uint16_t *fb, int W, int y0, int y1,
                        const uint8_t *buf, int bw, int bh, int stride,
                        int dx, int dy, int sx, int sy, int gain,
                        float shear, int cy, int capx, int capv,
                        int r0, int r1, int c0, int c1, uint32_t frame,
                        int warm)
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
        int dxr = dx + (int)(shear * (float)(py - cy));
        int x = x0;
        const int cap = (capx >= 0) ? ((dxr < capx) ? capv : 255)
                                    : ((dxr > -capx - 1) ? capv : 255);
        if ((dxr + x) & 1) {
            int px = dxr + x;
            if (px >= 0 && px < W) {
                const uint8_t *q = src + (x >> sx) * 3;
                int r0c = (q[0] > cap ? cap : q[0]) * gain >> 8;
                int g0c = (q[1] > cap ? cap : q[1]) * gain >> 8;
                int b0c = (q[2] > cap ? cap : q[2]) * gain >> 8;
                const int d = (r0c | g0c | b0c) ? tri_d(px, py, frame) : 0;
                if (warm) screen_warm_px(&drow[px], r0c + d, g0c + d, b0c + d);
                else add_px(&drow[px], r0c + d, g0c + d, b0c + d);
            }
            x++;
        }
        for (; x + 1 < x1; x += 2) {
            int px = dxr + x;
            if (px < 0 || px + 1 >= W) continue;
            const uint8_t *q0 = src + (x >> sx) * 3;
            const uint8_t *q1 = src + ((x + 1) >> sx) * 3;
            const int c1c = (capx >= 0) ? ((px + 1 < capx) ? cap : 255)
                                        : ((px + 1 > -capx - 1) ? cap : 255);
            uint16_t p0 = drow[px], p1 = drow[px + 1];
            int ra = (q0[0] > cap ? cap : q0[0]) * gain >> 8;
            int ga = (q0[1] > cap ? cap : q0[1]) * gain >> 8;
            int ba = (q0[2] > cap ? cap : q0[2]) * gain >> 8;
            int rb = (q1[0] > c1c ? c1c : q1[0]) * gain >> 8;
            int gb = (q1[1] > c1c ? c1c : q1[1]) * gain >> 8;
            int bb = (q1[2] > c1c ? c1c : q1[2]) * gain >> 8;
            const int d0 = (ra | ga | ba) ? tri_d(px, py, frame) : 0;
            const int d1 = (rb | gb | bb) ? tri_d(px + 1, py, frame) : 0;
            if (warm) {
                screen_warm_px(&p0, ra + d0, ga + d0, ba + d0);
                screen_warm_px(&p1, rb + d1, gb + d1, bb + d1);
            } else {
                add_px(&p0, ra + d0, ga + d0, ba + d0);
                add_px(&p1, rb + d1, gb + d1, bb + d1);
            }
            *(uint32_t *)&drow[px] = (uint32_t)p0 | ((uint32_t)p1 << 16);
        }
        for (; x < x1; x++) {
            int px = dxr + x;
            if (px < 0 || px >= W) continue;
            const int cp = (capx >= 0) ? ((px < capx) ? cap : 255)
                                       : ((px > -capx - 1) ? cap : 255);
            const uint8_t *q = src + (x >> sx) * 3;
            int rc = (q[0] > cp ? cp : q[0]) * gain >> 8;
            int gc = (q[1] > cp ? cp : q[1]) * gain >> 8;
            int bc = (q[2] > cp ? cp : q[2]) * gain >> 8;
            const int d = (rc | gc | bc) ? tri_d(px, py, frame) : 0;
            if (warm) screen_warm_px(&drow[px], rc + d, gc + d, bc + d);
            else add_px(&drow[px], rc + d, gc + d, bc + d);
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
    for (int i = 0; i < 10; i++) {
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
    cfg->right_leak = 155;
    cfg->corner_burn = 110;
    cfg->scratch_strength = 255;
    cfg->grain = 110;
    cfg->vinyl_body = 0;
    cfg->strip_tilt = 255;
    cfg->film_strip_dark_ratio = 22;
    cfg->film_strip_x_drift_range = 11;
    cfg->text_emulsion_unevenness = 12;
    cfg->dark_dust_over_text_prob = 20;
    cfg->scratch_over_text_opacity = 27;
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
static uint16_t s_ovsum[256];          /* per-entry channel sum */
static bool s_ovpal_ready;
static void *(*s_big_malloc)(size_t);
void super8_set_big_malloc(void *(*fn)(size_t)) { s_big_malloc = fn; }
static uint8_t *s_edgew_ptr;           /* weight table, PSRAM when present */
static uint8_t s_holetile[26][16];     /* rim glow with hole pre-masked */
static uint8_t s_holemask[26][16];     /* hole mask alone (0 in hole) */
static uint8_t s_sweeprows_ok[10];
static uint16_t s_fwlo[OV_W], s_fwhi[OV_W];
static int s_fw_key = -1;
static uint8_t s_pg[3][256][3];        /* per-layer gain-premultiplied pal */
static int s_pg_gain[3] = { -1, -1, -1 };
static int s_lov_idx = -1;

/* Edge-preference weight for the resident leak: 1.0 around the frame
 * rim, down to 0.30 over the central lyric zone, so a big soft blob
 * can never sit behind the words and eat the hologram float. */
static int edge_w(int x, int y, int W, int H)
{
    float dx = ((float)x - 0.43f * (float)W) / (0.36f * (float)W);
    float dy = ((float)y - 0.50f * (float)H) / (0.42f * (float)H);
    dx = dx < 0 ? -dx : dx;
    dy = dy < 0 ? -dy : dy;
    const float r = dx > dy ? dx + 0.5f * dy : dy + 0.5f * dx;
    float e = (r - 0.60f) / 0.50f;
    e = e < 0 ? 0 : (e > 1 ? 1 : e);
    return 150 + (int)(85.0f * e * e * (3.0f - 2.0f * e));   /* 0.59..0.92 */
}

static inline uint32_t ov_sum(uint32_t p)
{
    return ((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255);
}

static void ov_init(void)
{
    for (int i = 0; i < 256; i++) {
        s_ovpal[i] = ((uint32_t)OV_PALETTE[i][0] << 16) |
                     ((uint32_t)OV_PALETTE[i][1] << 8) |
                     (uint32_t)OV_PALETTE[i][2];
        s_ovsum[i] = (uint16_t)ov_sum(s_ovpal[i]);
    }
    if (s_big_malloc && !s_edgew_ptr)
        s_edgew_ptr = s_big_malloc((size_t)OV_W * OV_W);
    /* hole+rim tile: 16 band cols x 26 slot rows, hole masked in; the
     * SDF sqrt runs 416 times at init, never per pixel */
    for (int sy = 0; sy < 26; sy++) {
        const float dyh = (float)sy - 5.5f;
        for (int x = 0; x < 16; x++) {
            const float qx = fabsf((float)x - 7.0f) - 5.5f;
            const float qy = fabsf(dyh) - 3.5f;
            const float ax = qx > 0 ? qx : 0, ay = qy > 0 ? qy : 0;
            const float sdf = sqrtf(ax * ax + ay * ay) +
                              (qx > qy ? qx : qy) - 2.0f;
            const float rim = 1.0f - fabsf(sdf) / 2.5f;
            float hm = sdf / 1.5f + 0.5f;
            hm = hm < 0 ? 0 : (hm > 1 ? 1 : hm);
            const float v = (rim > 0 ? 0.85f * rim : 0.0f) * hm;
            s_holetile[sy][x] = (uint8_t)(v * 255.0f);
            s_holemask[sy][x] = (uint8_t)(hm * 255.0f);
        }
    }
    if (s_edgew_ptr)
        for (int y = 0; y < OV_W; y++)
            for (int x = 0; x < OV_W; x++)
                s_edgew_ptr[y * OV_W + x] = (uint8_t)edge_w(x, y, OV_W, OV_W);
    s_ovpal_ready = true;
}

static const uint8_t (*ov_pal_g(int layer, int gain))[3]
{
    if (s_pg_gain[layer] != gain) {
        s_pg_gain[layer] = gain;
        for (int i = 0; i < 256; i++) {
            const int sum = (int)s_ovsum[i];
            int k = 0;
            if (sum >= 140) k = 256;
            else if (sum > 48) k = (sum - 48) * 256 / 92;
            const int g_eff = (gain * k) >> 8;
            /* No per-channel hard ceiling (flat-topping turns gradients
             * into solid stickers). Composite at 2x for headroom, then
             * soften G and B multiplicatively so hue stays dark red ->
             * caramel -> warm orange without clipping white. */
            int r = (int)(((s_ovpal[i] >> 16) & 255) * (uint32_t)g_eff) >> 7;
            int g = (int)(((s_ovpal[i] >> 8) & 255) * (uint32_t)g_eff) >> 8;
            int bl = (int)((s_ovpal[i] & 255) * (uint32_t)g_eff) >> 8;
            g = (g * 190) >> 8;
            bl = (bl * 110) >> 8;
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (bl > 255) bl = 255;
            s_pg[layer][i][0] = (uint8_t)r;
            s_pg[layer][i][1] = (uint8_t)g;
            s_pg[layer][i][2] = (uint8_t)bl;
        }
    }
    return s_pg[layer];
}



/* ------------------------------------------------------- layer 0: base
 * Grain comes from a precomputed 64x64 tile indexed with a per-frame
 * offset, not from a per-pixel hash: 103k hashes a frame was the
 * single most expensive thing the gate did, and a shifted tile is
 * visually indistinguishable at this amplitude. */

/* ------------------------------------------------------- layer 0: base
 * Grain comes from a precomputed 64x64 tile indexed with a per-frame
 * offset, not from a per-pixel hash: 103k hashes a frame was the
 * single most expensive thing the gate did, and a shifted tile is
 * visually indistinguishable at this amplitude. */




/* Resident leak fold: the base pass already visits every pixel with a
 * pair store, so adding the leak there costs a load and a few ALU ops
 * per live pixel instead of a second full-window RMW pass -- which the
 * device budget does not have. Under the glyphs by design; "leak over
 * text" stays the procedural strip flare. */
static const uint8_t *s_fold_src;
static const uint8_t (*s_fold_pal)[3];
static const uint8_t *s_fold_w;
static int s_fold_fx, s_fold_fy;   /* orientation: the leak blob must not
                                    * sit in the same corner forever */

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
    /* Pure black base (review): 8/7/6 quantised to RGB565 (0,4,0) green. */
    int br = 0, bg = 0, bb = 0;
    (void)flick;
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
        const int sy = s_fold_fy ? (OV_W - 1 - y) : y;
        const uint8_t *frow = s_fold_src ? &s_fold_src[sy * OV_W] : NULL;
        const uint8_t *wrow = s_fold_w ? &s_fold_w[y * OV_W] : NULL;
        const int fxlo = s_fold_fx ? (W - (int)s_fwhi[sy]) : (int)s_fwlo[sy];
        const int fxhi = s_fold_fx ? (W - (int)s_fwlo[sy]) : (int)s_fwhi[sy];
        int x = 0;
        for (; x + 1 < W; x += 2) {
            int k0 = gamp ? (int)nrow[(x + ox) & 63] : 4;
            int k1 = gamp ? (int)nrow[(x + 1 + ox) & 63] : 4;
            uint32_t v = pal[k0] | (pal[k1] << 16);
            if (x < fxlo || x > fxhi) {
                row32[x >> 1] = v;
                continue;
            }
            const int fx0 = s_fold_fx ? (W - 1 - x) : x;
            const int fx1 = s_fold_fx ? (W - 2 - x) : (x + 1);
            if (frow && (frow[fx0] | frow[fx1])) {
                uint16_t p0 = (uint16_t)v, p1 = (uint16_t)(v >> 16);
                if (frow[fx0]) {
                    const uint8_t *t = s_fold_pal[frow[fx0]];
                    if (t[0] | t[1] | t[2]) {
                        const int w = wrow ? (int)wrow[x] : 255;
                        const int d = tri_d(x, y, frame);
                        int r, g, b;
                        unpack565(p0, &r, &g, &b);
                        p0 = pack565(r + (t[0] * w >> 8) + d,
                                     g + (t[1] * w >> 8) + d,
                                     b + (t[2] * w >> 8) + d);
                    }
                }
                if (frow[fx1]) {
                    const uint8_t *t = s_fold_pal[frow[fx1]];
                    if (t[0] | t[1] | t[2]) {
                        const int w = wrow ? (int)wrow[x + 1] : 255;
                        const int d = tri_d(x + 1, y, frame);
                        int r, g, b;
                        unpack565(p1, &r, &g, &b);
                        p1 = pack565(r + (t[0] * w >> 8) + d,
                                     g + (t[1] * w >> 8) + d,
                                     b + (t[2] * w >> 8) + d);
                    }
                }
                v = (uint32_t)p0 | ((uint32_t)p1 << 16);
            }
            row32[x >> 1] = v;
        }
        if (x < W) {
            const int fx0 = s_fold_fx ? (W - 1 - x) : x;
            int k = gamp ? (int)nrow[(x + ox) & 63] : 4;
            uint16_t p0 = (uint16_t)pal[k];
            if (frow && frow[fx0]) {
                const uint8_t *t = s_fold_pal[frow[fx0]];
                if (t[0] | t[1] | t[2]) {
                    const int w = wrow ? (int)wrow[x] : 255;
                    const int d = tri_d(x, y, frame);
                    int r, g, b;
                    unpack565(p0, &r, &g, &b);
                    p0 = pack565(r + (t[0] * w >> 8) + d,
                                 g + (t[1] * w >> 8) + d,
                                 b + (t[2] * w >> 8) + d);
                }
            }
            fb[(size_t)(y - y0) * W + x] = p0;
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
    /* ~20 s breathing period and raised floors: the field video showed
     * the old ~55 s envelope could leave the film absent for >20 s. */
    const float act = 0.5f + 0.5f * sinf((float)t * 0.31f +
                                         1.7f * sinf((float)t * 0.041f));
    /* Dark-idle floor 0.18 (TODO): the film never fully leaves; the
     * medium range blends up from the floor with a smoothstep. */
    float env;
    if (act < dark) {
        env = 0.18f;
    } else {
        float n = (act - dark) / (1.0f - dark);
        n = n * n * (3.0f - 2.0f * n);
        env = 0.18f + (0.55f - 0.18f) * n + 0.35f * n;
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
        /* dark red -> caramel -> warm amber; the peak stops short of
         * yellow-white so highlights never read grey (review) */
        *r = 0xD9 + (int)((float)(0xFF - 0xD9) * k);
        *g = 0x62 + (int)((float)(0xC4 - 0x62) * k);
        *b = 0x14 + (int)((float)(0x60 - 0x14) * k);
    }
}

/* Most recent card that has started at t; when in a gap this is the
 * card just finished, so scroll phase and side persist through gaps
 * instead of snapping back (review P0: side thrash). */
static int last_started_card(const super8_deck_t *deck, double t)
{
    int last = -1;
    for (int i = 0; i < deck->count; i++) {
        if ((double)deck->cards[i].start <= t) {
            if ((double)deck->cards[i].end > t) return i;
            last = i;
        }
    }
    return last;
}

/* Direction variety, stateless: scroll phase integrates a hashed
 * per-card direction (30% of cards run backwards), the hole column
 * mirrors to the left rim for whole stretches, one card in four
 * doubles the shear lean. Review rules: the side flips only at a line
 * start (rows==1, so never the row-2 arrival step), only when a gap
 * precedes that card, with a 25 s cooldown, and only when the envelope
 * is dark at that instant. */
static void strip_motion(const super8_deck_t *deck,
                         const super8_cfg_t *cfg, double t, int ci,
                         float *scroll, int *side)
{
    float phase = 0.0f;
    int side_cur = 0;
    double last_flip = -1000.0;
    for (int i = 0; i <= ci && i < deck->count; i++) {
        const super8_card_t *c = &deck->cards[i];
        float len = (i == ci) ? (float)(t - c->start)
                              : (c->end - c->start);
        if (len < 0) len = 0;
        const int dir = s8_rnd((uint32_t)i * 2654435761u + 91u) < 0.30f
                            ? -1 : 1;
        phase += (float)dir * 46.0f * len;
        const bool gap = i > 0 &&
                         (double)deck->cards[i - 1].end <
                         (double)c->start - 0.01;
        if (i > 0 && gap && c->rows == 1 &&
            (double)c->start - last_flip >= 25.0 &&
            s8_rnd((uint32_t)i * 2269u + 47u) < 0.35f) {
            float fl;
            if (strip_envelope((double)c->start, cfg, &fl) < 0.30f) {
                side_cur ^= 1;
                last_flip = c->start;
            }
        }
    }
    *scroll = phase;
    *side = side_cur;
}

static void layer_leak(uint16_t *fb, int W, int Ht, int y0, int y1,
                       const super8_cfg_t *cfg, double t, uint32_t frame,
                       uint32_t key, float scroll, int side)
{
    if (cfg->right_leak <= 0) return;
    const int band = (W * 12 / 100 + 1) & ~1;
    const int bw = band / 2;
    const int bh = Ht / 2;
    float flare = 0.0f;
    const float sa = strip_envelope(t, cfg, &flare);
    int cr = 0, cg = 0, cb = 0;
    strip_color(sa, &cr, &cg, &cb);

    /* The perforation column is locked to the right rim: hole centres
     * walk [0.90W, 0.97W] with a slow +-2 px wobble and never enter
     * the lyric body. Only the wide soft glow may wash over the right
     * glyphs (still capped at 0.65 alpha there in add_nearest). */
    /* Prism addendum: the outer ~10% of the window is vignette dead
     * zone, so the hole column moves inward to [0.82W, 0.88W]; the
     * lyric layout narrowed (MAX_W 258 -> 244) to keep a film margin
     * so holes still never sit on a glyph. */
    const int xhc = side
        ? (int)(0.15f * (float)W - 2.0f * sinf((float)t * 0.23f))
        : (int)(0.87f * (float)W + 2.0f * sinf((float)t * 0.23f));
    const int hx = side ? 10 : bw - 11;     /* hole centre, half-res col */
    const int dxs = side ? xhc - hx * 2 : xhc - hx * 2;
    const float ang = (0.05f + 0.05f * sinf((float)t * 0.061f + 2.0f))
                      * sinf((float)t * 0.043f + 0.7f);
    float shear = tanf(ang) * (float)cfg->strip_tilt / 255.0f;
    if (side) shear = -shear;
    scroll += s8_rnd(frame * 7u + 3u) * 1.5f;

    /* Smooth Gaussian vertical window: partial visibility fades into
     * pure black at both ends -- no hard cut, ever. */
    float wc = 0.5f + 0.55f * sinf((float)t * 0.071f +
                                   0.9f * sinf((float)t * 0.029f));
    wc = wc < 0.35f ? 0.35f : (wc > 0.65f ? 0.65f : wc);
    const float wh = 0.70f + 0.40f * (0.5f + 0.5f *
                                     sinf((float)t * 0.053f + 2.2f));

    /* 35mm KS perforation at half res: slot h=11, w=15, pitch 26
     * (~0.16 H on screen, 5-6 holes), rounded corners r=2. */
    const float hw = 7.5f, hh = 5.5f, rc = 2.0f;

    uint8_t rowm[LEAK_H];
    const int prep = (key != s_leak_frame);
    if (prep) s_leak_frame = key;
    if (!prep) {
        add_nearest(fb, W, y0, y1, &s_leak[0][0][0], bw, bh, LEAK_W,
                    dxs, 0, 1, 1,
                    (int)(sa * (float)cfg->right_leak) * frame_flick(frame) >> 8,
                    shear, Ht / 2, side ? -(W * 20 / 100) : W * 80 / 100,
                    255, s_leak_r0, s_leak_r1, s_leak_c0, s_leak_c1, frame, 0);
        return;
    }
    for (int y = 0; y < bh; y++) {
        const float fy = ((float)y + 0.5f) / (float)bh;
        const float g = (fy - wc) / (wh > 0.05f ? wh : 0.05f);
        const int wg = (int)(256.0f * expf(-2.0f * g * g));
        rowm[y] = (uint8_t)(wg > 255 ? 255 : wg);
        const int yh = y + (int)(scroll * 0.5f);   /* half-res film pos */
        const int sy2 = ((yh % 26) + 26) % 26;
        const float dyh = (float)sy2 - 5.5f;
        uint8_t *q = &s_leak[y][0][0];
        for (int x = 0; x < bw; x++) {
            /* Rim+hole pattern comes from the init-time tile (the SDF
             * sqrt runs 416 times total, never per pixel); the hole is
             * masked into the tile BEFORE the blur, so cutout edges
             * blur with the layer: no sharp black right angles. */
            /* Defined strip body (TODO late update): a flat amber band
             * with two edges -- bright inner rebate line, outer edge
             * falling off over ~6 px -- and holes punched to black.
             * Previously a fall-to-zero gradient had no boundary to
             * read; a shape needs edges. */
            const int xx = side ? (bw - 1 - x) : x;   /* inner = low xx */
            float body = 0.0f;
            if (xx >= 1 && xx < bw) {
                if (xx < 4) body = 0.75f;                    /* inner line */
                else if (xx < bw - 3) body = 0.46f;          /* fill */
                else body = 0.46f * (float)(bw - xx) / 3.0f; /* outer fall */
            }
            const int tile = (x >= hx - 8 && x < hx + 8)
                           ? (int)s_holetile[sy2][(x - (hx - 8)) & 15] : 0;
            const int hm = (x >= hx - 8 && x < hx + 8)
                         ? (int)s_holemask[sy2][(x - (hx - 8)) & 15] : 255;
            float v = body * (float)hm / 255.0f +
                      (float)tile / 255.0f * 0.75f;
            v *= (0.60f + 0.55f * flare) * (float)rowm[y] / 256.0f;
            if (v > 1.0f) v = 1.0f;     /* never clip to white */
            const int d = v > 0.004f ? tri_d(x, y, frame) : 0;
            int vr = (int)((float)cr * v) + d;
            int vg = (int)((float)cg * v) + d;
            int vb = (int)((float)cb * v) + d;
            q[0] = (uint8_t)(vr < 0 ? 0 : (vr > 255 ? 255 : vr));
            q[1] = (uint8_t)(vg < 0 ? 0 : (vg > 255 ? 255 : vg));
            q[2] = (uint8_t)(vb < 0 ? 0 : (vb > 255 ? 255 : vb));
            q += 3;
        }
    }
    blur3(&s_leak[0][0][0], bw, bh, LEAK_W, 3);   /* sigma ~ W*0.012 */
    /* Active window for the additive pass. */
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
                shear, Ht / 2, side ? -(W * 20 / 100) : W * 80 / 100, 255,
                s_leak_r0, s_leak_r1, s_leak_c0, s_leak_c1, frame, 0);
}

/* -------------------------------------------- layer 2: corner film burn */

static void layer_burn(uint16_t *fb, int W, int Ht, int y0, int y1,
                       const super8_cfg_t *cfg, double t, uint32_t frame)
{
#ifdef S8_FOLD_TEST_HOOK
    extern int s_test_burn_off;
    if (s_test_burn_off) return;
#endif
    if (cfg->corner_burn <= 0) return;
    const float eph = (float)(t * 0.087);
    const uint32_t ep = (uint32_t)floorf(eph);
    const float fr = eph - (float)ep;
    if (s8_rnd(ep * 1103515245u + 9u) < 0.30f) return;
    if (fr <= 0.12f || fr >= 0.56f) return;
    const float u = (fr - 0.12f) / 0.44f;
    const float om = 1.0f - u;
    float env = sqrtf(u) * om * om * 3.49f;
    if (env > 1.0f) env = 1.0f;
    const int gain = (int)(env * (float)cfg->corner_burn) * frame_flick(frame) >> 8;
    if (gain < 4) return;

    const int bwid = (W * 36 / 100) & ~3;
    const int bht  = (Ht * 44 / 100) & ~3;
    const int bw = bwid / 4, bh = bht / 4;
    const int side_l = (s8_rnd(ep * 2654435761u + 31u) < 0.5f) ? 1 : 0;
    const int bdx = side_l ? 0 : (W - bwid);
    const int bdy = Ht * 12 / 100 + (int)(s8_rnd(ep * 2246822519u + 57u) * (float)(Ht * 26 / 100));

    static uint32_t s_burn_ep = 0xFFFFFFFFu;
    if (ep != s_burn_ep) {
        s_burn_ep = ep;
        const float cx = side_l ? 0.42f : 0.58f;
        const float cy = 0.35f + 0.30f * s8_rnd(ep * 73856093u + 19u);
        const float ph = (float)ep * 2.13f;
        const float inv_bw = 1.0f / (float)bw;
        const float inv_bh = 1.0f / (float)bh;
        for (int y = 0; y < bh; y++) {
            const float fy = (float)y * inv_bh;
            for (int x = 0; x < bw; x++) {
                const float fx = (float)x * inv_bw;
                const float dx = (fx - cx) * 1.0f;
                const float dy = (fy - cy) * 1.45f;
                float d = sqrtf(dx * dx + dy * dy);
                d *= 1.0f + 0.32f * sinf(fx * 7.5f + ph) * cosf(fy * 6.0f - ph)
                          + 0.16f * sinf((fx - fy) * 11.0f + ph * 1.7f);
                float e = 1.0f - d * 1.05f;
                if (e < 0.0f) e = 0.0f;
                e = e * e * e;
                /* Forced zero at top/bottom of the buffer and at the
                 * inner (non-rim) edge: no razor-straight cut line where
                 * the sprite meets bdy (review P0). The rim-attached
                 * edge is allowed to touch the screen border. */
                float wy = 4.0f * fy * (1.0f - fy);
                if (wy > 1.0f) wy = 1.0f;
                float wx = side_l ? (1.0f - fx) : fx;
                wx *= 2.5f;
                if (wx > 1.0f) wx = 1.0f;
                e *= wy * wx;
                const float k = e * e;
                uint8_t *p = &s_burn[y][x][0];
                p[0] = (uint8_t)((0xB0 + (0xE5 - 0xB0) * k) * e);
                p[1] = (uint8_t)((0x2A + (0x74 - 0x2A) * k) * e);
                p[2] = (uint8_t)((0x0C + (0x1A - 0x0C) * k) * e);
            }
        }
        blur3(&s_burn[0][0][0], bw, bh, BURN_W, 2);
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
    }
    add_nearest(fb, W, y0, y1, &s_burn[0][0][0], bw, bh, BURN_W,
                bdx, bdy, 2, 2, gain, 0.0f, Ht / 2, 0, 255,
                s_burn_r0, s_burn_r1, s_burn_c0, s_burn_c1, frame, 1);
}

/* Real-footage burn sweep OVER the lyric: irregular cloud light from
 * the Scorch material, ~2.25 s every ~15 s, sin envelope. This is the
 * reference-video spot: not a procedural ellipse. */
static void layer_sweep(uint16_t *fb, int W, int Ht, int y0, int y1,
                        double t, uint32_t frame)
{
    const double cyc = 15.0;
    const double ph = t - (double)(int)(t / cyc) * cyc;
    if (ph > 2.25) return;
    const int idx = (int)(ph / 2.25 * OV_SWEEP_N);
    if (idx < 0 || idx >= OV_SWEEP_N) return;
    const float env = sinf(3.14159f * (float)(ph / 2.25));
    const int gain = (int)(70.0f * env * env) * frame_flick(frame) >> 8;
    if (gain <= 0) return;
    const uint8_t *src = OV_SWEEP[idx];
    /* Per-row x-window computed once per sweep index: the burst skips
     * the empty borders instead of walking all 322 columns per row. */
    static uint16_t rlo[10][322], rhi[10][322];
    static uint8_t rows_ok[10];
    if (!rows_ok[idx]) {
        for (int y = 0; y < OV_W; y++) {
            const uint8_t *sr = src + (size_t)y * OV_W;
            int lo = 322, hi = 0;
            for (int x = 0; x < OV_W; x++) {
                const uint8_t ix = sr[x];
                if (!ix) continue;
                const uint8_t *c = OV_PALETTE[ix];
                if (c[0] + c[1] + c[2] < 180) continue;
                if (x < lo) lo = x;
                if (x + 1 > hi) hi = x + 1;
            }
            rlo[idx][y] = (uint16_t)lo;
            rhi[idx][y] = (uint16_t)hi;
        }
        rows_ok[idx] = 1;
    }
        static uint32_t swt[256][3];
    static int swt_ok;
    if (!swt_ok) {
        swt_ok = 1;
        for (int i = 0; i < 256; i++) {
            const int sum = OV_PALETTE[i][0] + OV_PALETTE[i][1] +
                            OV_PALETTE[i][2];
            const int m = sum >= 180 ? (sum - 180) * 256 / 120 : 0;
            for (int ch = 0; ch < 3; ch++)
                swt[i][ch] = (uint32_t)OV_PALETTE[i][ch] * (uint32_t)m;
        }
    }
    for (int y = y0; y < y1 && y < Ht; y++) {
        const int lo = rlo[idx][y], hi = rhi[idx][y] < W ? rhi[idx][y] : W;
        if (lo >= hi) continue;
        const uint8_t *row = src + (size_t)y * OV_W;
        uint16_t *drow = fb + (size_t)(y - y0) * W;
        for (int x = lo; x < hi; x++) {
            const uint8_t ix = row[x];
            if (!ix || !swt[ix][0]) continue;
            const uint32_t *t = swt[ix];
            int r = (int)((t[0] * (uint32_t)gain) >> 16);
            int g = (int)((t[1] * (uint32_t)gain) >> 16);
            int b = (int)((t[2] * (uint32_t)gain) >> 16);
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            add_px(&drow[x], r, g, b);
        }
    }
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
    /* Field note v8.18.4: the flickering vertical lines (bright
     * scratches and dark hairlines) are gone -- on the prism they read
     * as flicker noise, not as film damage. What stays is the dark
     * emulsion dust: static-per-frame specks that bite notches out of
     * the white strokes, no line elements that pop in and out. */
    if (s8_rnd(frame * 149u + 5u) * 100.0f <
        (float)cfg->dark_dust_over_text_prob) {
        const int nd = 1 + (int)(s8_rnd(frame * 151u + 6u) * 3.0f);
        for (int i = 0; i < nd; i++) {
            const uint32_t s2 = frame * 157u + (uint32_t)i * 19u;
            const int x = (int)((0.15f + 0.70f * s8_rnd(s2 + 2u)) * (float)W);
            const int y = (int)((0.15f + 0.70f * s8_rnd(s2 + 3u)) * (float)Ht);
            const int dark = 256 - (int)((0.35f + 0.30f * s8_rnd(s2 + 4u)) *
                                         256.0f);
            const int sz = 1 + (int)(s8_rnd(s2 + 5u) * 2.0f);
            for (int dy = 0; dy < sz; dy++)
                for (int dx = 0; dx < sz; dx++) {
                    const int px = x + dx, py = y + dy;
                    if (px < 0 || px >= W || py < y0 || py >= y1) continue;
                    mul_px(&fb[(size_t)(py - y0) * W + px], dark);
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
    if (scale256 < 230) emu = 0;    /* no stroke grain while fading in */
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
                    a = a * (256 - dip + (erow[(x + eox) & 31] * 36 * dip >> 8)) >> 8;
                int rr = r, gg = g, bb = b;
                if (emu) {
                    const int dg = (((int)nrow[((x >> 1) + gox) & 63] - 4) * r) >> 6;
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
                    a = a * (256 - dip + (erow[(x + eox) & 31] * 36 * dip >> 8)) >> 8;
                int rr = r, gg = g, bb = b;
                if (emu) {
                    const int dg = (((int)nrow[((x >> 1) + gox) & 63] - 4) * r) >> 6;
                    rr += dg; gg += dg; bb += dg;
                }
                over_px(&p0, rr, gg, bb, a);
            }
            if (nib1) {
                int a = nib1 * 17 * scale256 >> 8;
                if (dip)
                    a = a * (256 - dip + (erow[(xb + eox) & 31] * 36 * dip >> 8)) >> 8;
                int rr = r, gg = g, bb = b;
                if (emu) {
                    const int dg = (((int)nrow[((xb >> 1) + gox) & 63] - 4) * r) >> 6;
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
                a = a * (256 - dip + (erow[(x + eox) & 31] * 36 * dip >> 8)) >> 8;
            int rr = r, gg = g, bb = b;
            if (emu) {
                const int dg = (((int)nrow[((x >> 1) + gox) & 63] - 4) * r) >> 6;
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
/* blend_leak (stage B): fb under the glyphs is black + folded resident
 * leak. Single merged pass: composite halo+core on black, then fog it
 * with the leak already in fb -- out = text*keep + leak, keep driven by
 * the leak's red channel. No leak (R<=8) -> text 100% solid; strong
 * orange leak -> core softened and amber-dyed, i.e. the spot sits OVER
 * the lyric like the reference footage, with no extra full-window pass.
 * Stage A (vinyl) keeps the original two over_px passes. */
static void blit_text(uint16_t *fb, int W, int y0, int y1, int ox, int oy,
                      int w, int h, const uint8_t *alpha4,
                      int r, int g, int b, int scale256, uint32_t frame,
                      const super8_cfg_t *cfg, int blend_leak)
{
    if (!blend_leak) {
        blit_alpha(fb, W, y0, y1, ox, oy, w, h, alpha4,
                   214, 110, 36, scale256 * 70 / 256, frame, 0);
        blit_alpha(fb, W, y0, y1, ox, oy, w, h, alpha4, r, g, b, scale256,
                   frame, cfg->text_emulsion_unevenness);
        return;
    }
    const int stride = (w + 1) / 2;
    const int flick = frame_flick(frame);
    const int core_scale = scale256 * flick >> 8;
    const int halo_scale = (scale256 * 70 / 256) * flick >> 8;
    int emu = cfg->text_emulsion_unevenness;
    const int dip = emu > 0 ? emu * 256 / 100 : 0;
    if (core_scale < 230) emu = 0;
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
        for (int x = 0; x < w; x++) {
            const int px = ox + x;
            if (px < 0 || px >= W) continue;
            const int nib = (x & 1) ? (row[x >> 1] & 0x0F)
                                    : (row[x >> 1] >> 4);
            if (!nib) continue;
            const int ah = nib * 17 * halo_scale >> 8;
            int ac = nib * 17 * core_scale >> 8;
            if (dip)
                ac = ac * (256 - dip +
                           (erow[(x + eox) & 31] * 36 * dip >> 8)) >> 8;
            int rr = r, gg = g, bb = b;
            if (emu) {
                const int dg = (((int)nrow[((x >> 1) + gox) & 63] - 4) *
                                r) >> 6;
                rr += dg; gg += dg; bb += dg;
            }
            /* halo on black, then core over it */
            int tr = 214 * ah >> 8, tg = 110 * ah >> 8, tb = 36 * ah >> 8;
            tr += (rr - tr) * ac >> 8;
            tg += (gg - tg) * ac >> 8;
            tb += (bb - tb) * ac >> 8;
            int R, G, B;
            unpack565(drow[px], &R, &G, &B);
            if (R <= 6) {
                drow[px] = pack565(tr, tg, tb);
            } else {
                int tint_g = (R * 120) >> 8;
                int tint_b = (R * 190) >> 8;
                if (tint_g > 64)  tint_g = 64;
                if (tint_b > 100) tint_b = 100;
                const int nR = tr + R - ((tr * R) >> 8);
                const int g0 = (tg * (256 - tint_g)) >> 8;
                const int b0 = (tb * (256 - tint_b)) >> 8;
                const int nG = g0 + G - ((g0 * G) >> 8);
                const int nB = b0 + B - ((b0 * B) >> 8);
                drow[px] = pack565(nR, nG, nB);
            }
        }
    }
}



static const int S8_COLOR[3][3] = {
    {192, 180, 160},   /* warm ivory, dimmed (review: 243/231/211 ghosted)
                        * against the caramel sprocket band on device */
    {255, 176, 64},    /* amber accent, echoes the leak band */
    {255, 183, 178},   /* pink   */
};
#define S8_SUB_R 0xC4
#define S8_SUB_G 0xB9
#define S8_SUB_B 0xA8

/* ------------------------------------------------------- stage A: vinyl */

static inline uint16_t pa565(int r, int g, int b, int a)
{
    if (a >= 256) return pack565(r, g, b);
    return pack565(r * a >> 8, g * a >> 8, b * a >> 8);
}

static void stage_vinyl(uint16_t *fb, int W, int H, int y0, int y1,
                        const super8_cfg_t *cfg, const super8_deck_t *deck,
                        double t, int alpha)
{
    int cx = W / 2;
    int cy = (int)(H * 0.40f);
    int r = (int)(0.28f * (W < H ? W : H));       /* diameter 0.56*min */
    float rot = (float)t * 3.316f;                /* ~190 deg/s in rad */
    int lr = (int)(r * 0.50f);   /* bigger label: the album cover has to read */
    const uint16_t *cover = deck ? deck->cover : NULL;
    const int cw = cover ? deck->cover_w : 0;
    const int ch = cover ? deck->cover_h : 0;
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
                if (d < 4.0f) { dst[x] = pa565(10, 10, 12, alpha); continue; }
                if (cw) {
                    /* Album cover on the label: inverse-rotate the disc
                     * offset into cover space (nearest sample, the disc
                     * spins with the record). */
                    const float u = (urx * (float)dx + ury * (float)dy) /
                                    (float)lr;
                    const float v = (-ury * (float)dx + urx * (float)dy) /
                                    (float)lr;
                    int cu = (int)((u * 0.5f + 0.5f) * (float)(cw - 1));
                    int cv = (int)((v * 0.5f + 0.5f) * (float)(ch - 1));
                    if (cu < 0) cu = 0;
                    if (cu >= cw) cu = cw - 1;
                    if (cv < 0) cv = 0;
                    if (cv >= ch) cv = ch - 1;
                    const uint16_t cpx = cover[cv * cw + cu];
                    dst[x] = alpha >= 256 ? cpx : pa565(
                        ((cpx >> 11) & 31) << 3, ((cpx >> 5) & 63) << 2,
                        (cpx & 31) << 3, alpha);
                } else {
                    /* Fallback: flat warm disc with a rotating index tick. */
                    float cross = urx * (float)dy - ury * (float)dx;
                    float dot = urx * (float)dx + ury * (float)dy;
                    int tick = dot > 0.0f && fabsf(cross) < d * 0.10f;
                    dst[x] = tick ? pa565(250, 246, 236, alpha)
                                  : pa565(196, 116, 26, alpha);
                }
            } else {
                int ring = ((int)d % 6) < 2 ? 34 : 22;
                if (cfg->vinyl_body) ring = ((int)d % 6) < 2 ? 118 : 152;
                dst[x] = pa565(ring, ring, ring + 4, alpha);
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
            int v = (int)(46.0f * edge * (0.35f + 0.65f * rad)) * alpha >> 8;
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

/* When this row first appeared within its line block. Fades are keyed
 * per row, so an arriving row 2 never re-blacks row 1 (review). */
static float row_birth(const super8_deck_t *deck, int ci, int row)
{
    const super8_card_t *q = &deck->cards[ci];
    float birth = q->start;
    int j = ci;
    while (j > 0) {
        const super8_card_t *p = &deck->cards[j - 1];
        if (p->kind != q->kind || p->layout != q->layout ||
            p->block_h != q->block_h || p->end < q->start - 0.01f)
            break;
        j--;
        q = p;
        if (q->rows > row) birth = q->start;
    }
    return birth;
}

/* True while stage B is visually static: no row fade in progress and
 * no stage transition, so consecutive 8 Hz ticks render pixel-identical
 * frames. The presenter skips those writes entirely -- the panel keeps
 * its GRAM, and a write that changes nothing cannot tear. */
int super8_quiet(const super8_deck_t *deck, double t)
{
    const float dur = deck->duration;
    const float first_line = deck->count && deck->cards[0].kind == 1
                                 ? deck->cards[0].end : 0.0f;
    if (t < first_line) return 0;
    int ci = -1;
    for (int i = 0; i < deck->count; i++)
        if (t >= deck->cards[i].start && t < deck->cards[i].end) {
            ci = i;
            break;
        }
    if (ci < 0) {
        /* Gap: static film -- unless a line's 350 ms death fade runs. */
        const int lci = last_started_card(deck, t);
        if (lci >= 0) {
            const super8_card_t *p = &deck->cards[lci];
            const double age = t - (double)p->end;
            const bool gap_next = (lci + 1 >= deck->count) ||
                                  (t < (double)deck->cards[lci + 1].start);
            if (p->kind == 0 && age >= 0.0 && age < 0.35 && gap_next)
                return 0;
        }
        return 1;
    }
    const super8_card_t *c = &deck->cards[ci];
    if (c->kind == 2) {
        if ((double)t - c->start < 0.8) return 0;
        if ((double)c->end - t < 2.2) return 0;
        return 1;
    }
    for (int i = 0; i < c->rows; i++)
        if (t - row_birth(deck, ci, i) < 0.2) return 0;
    return 1;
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
    (void)dur;
    /* Quasi-static frames (tear mitigation, no TE pin on this board):
     * every stochastic or continuously-moving layer samples an 8 Hz
     * clock, so two of three frames at the 24 fps cap are pixel-
     * identical to their predecessor. The CO5300 scans GRAM out while
     * our strip sweep writes it asynchronously; a tear row is only
     * visible where old and new content differ, so between 8 Hz ticks
     * there is nothing to see. Text fades stay on the continuous
     * clock -- moving content already masks a tear. */
    const uint32_t f8 = (uint32_t)(t * 4.0);   /* 4 Hz tick from media
                                                * time: seek-safe, and
                                                * identical on host and
                                                * device */
    const double t8 = (double)f8 / 4.0;
    (void)frame;
    const float first_line = deck->count && deck->cards[0].kind == 1
                                 ? deck->cards[0].end : 0.0f;

    if (t < first_line) {
        s_fold_src = NULL;
        layer_base(fb, W, y0, y1, cfg, f8, 1);
        S8_TICK(0);
        /* Fade the vinyl in over the first 0.8 s so the loop wrap from
         * the end card's fade-to-black is not a hard cut. */
        const int iv = t < 0.8f ? (int)(256.0f * t / 0.8f) : 256;
        stage_vinyl(fb, W, H, y0, y1, cfg, deck, t, iv);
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
                      col[0], col[1], col[2], fade, frame, cfg, 0);
            if (cfg->show_subtitle && in->sub_alpha)
                blit_text(fb, W, y0, y1,
                          (W - in->sub_w) / 2,
                          ty + in->sub_dy,
                          in->sub_w, in->sub_h, in->sub_alpha,
                          S8_SUB_R, S8_SUB_G, S8_SUB_B, fade, frame, cfg, 0);
        }
        S8_TICK(5);
        s_acc_n++;
        return;
    }

    /* Stage B: the Super 8 gate. Z-order is now physical: base, then the
     * lyric with its film-surface character, then every damage and light
     * layer on top of the glyphs, then the unified post pass. */
    /* Resident real-footage leak, under the glyphs (see the budget note
     * at the overlay section). Rebaked frames are pre-attenuated
     * (coverage cap 0.071), so opacity returns to ~0.8. Setup must run
     * BEFORE layer_base: the fold happens inside the base pass. */
    {
        const float lf_pos = (float)t8 * 12.0f / 5.84f;
        const int li = ((int)lf_pos) % OV_LEAK_N;
        const int loop = ((int)lf_pos) / OV_LEAK_N;
        const float loop_fr = (lf_pos - (float)(loop * OV_LEAK_N)) /
                              (float)OV_LEAK_N;
        s_lov_idx = li;
        const int mean = OV_LEAK_MEAN[li] > 24 ? (int)OV_LEAK_MEAN[li] : 24;
        int og = 145 * 44 / mean;
        if (og > 125) og = 125;
        if (og < 95) og = 95;
        float breath = 0.78f + 0.22f * sinf((float)t8 * 0.37f + 1.1f);
        if (loop_fr < 0.06f) breath *= loop_fr / 0.06f;
        else if (loop_fr > 0.94f) breath *= (1.0f - loop_fr) / 0.06f;
        og = (int)((float)og * breath);   /* og_pre was clamped 95..125 */
#ifdef S8_FOLD_TEST_HOOK
        s_fold_src = (s_test_fold_off || og < 12) ? NULL : OV_LEAK[li];
#else
        s_fold_src = (og >= 12) ? OV_LEAK[li] : NULL;
#endif
        s_fold_pal = ov_pal_g(0, og * frame_flick(f8) >> 8);
        s_fold_w = s_edgew_ptr;
        if (li != s_fw_key) {
            s_fw_key = li;
            for (int y = 0; y < OV_W; y++) {
                const uint8_t *sr = OV_LEAK[li] + (size_t)y * OV_W;
                int lo = OV_W, hi = 0;
                for (int x = 0; x < OV_W; x++) {
                    const uint8_t b = sr[x];
                    if (!b || s_ovsum[b] <= 48) continue;
                    if (x < lo) lo = x;
                    if (x + 1 > hi) hi = x + 1;
                }
                s_fwlo[y] = (uint16_t)lo;
                s_fwhi[y] = (uint16_t)hi;
            }
        }
        const int hs = (int)(s8_rnd((uint32_t)loop * 2654435761u + 77u) *
                             4.0f) & 3;
        s_fold_fx = hs & 1;
        s_fold_fy = (hs >> 1) & 1;
    }
    layer_base(fb, W, y0, y1, cfg, f8, 0);
    s_fold_src = NULL;
    S8_TICK(0);
    S8_TICK(7);

    const super8_card_t *cur = NULL;
    int ci = -1;
    for (int i = 0; i < deck->count; i++) {
        if (t >= deck->cards[i].start && t < deck->cards[i].end) {
            cur = &deck->cards[i];
            ci = i;
            break;
        }
    }
    const int lci = last_started_card(deck, t);
    float mscroll = 0.0f;
    int mside = 0;
    if (lci >= 0)
        strip_motion(deck, cfg, t, lci, &mscroll, &mside);

    /* row_death: a line that ends into a gap fades out over 350 ms
     * (symmetric to row_birth's 200 ms fade in). */
    const super8_card_t *dc = cur;
    int dci = ci;
    float death = 1.0f;
    if (!cur && lci >= 0) {
        const super8_card_t *pc = &deck->cards[lci];
        const float age = (float)(t - pc->end);
        const bool next_gap = (lci + 1 >= deck->count) ||
                              (t < deck->cards[lci + 1].start);
        if (pc->kind == 0 && age >= 0.0f && age < 0.35f && next_gap) {
            dc = pc;
            dci = lci;
            death = 1.0f - age / 0.35f;
        }
    }
    if (dc && dc->kind == 2) {
        /* End title (review P1): back to the vinyl with crossfades and
         * the final 2 s fading to black. */
        float a = 1.0f;
        if ((float)t - dc->start < 0.6f) a = ((float)t - dc->start) / 0.6f;
        if (dc->end - (float)t < 2.0f) a = (dc->end - (float)t) / 2.0f;
        if (a < 0.0f) a = 0.0f;
        if (a > 1.0f) a = 1.0f;
        const int av = (int)(a * 256.0f);
        stage_vinyl(fb, W, H, y0, y1, cfg, deck, t, av);
        const int vcy = (int)(H * 0.40f);
        const int vr = (int)(0.28f * (W < H ? W : H));
        const int ty = vcy + vr + 6;
        const int *col = S8_COLOR[dc->color % 3];
        for (int i = 0; i < dc->rows; i++)
            blit_text(fb, W, y0, y1, (W - dc->w[i]) / 2, ty,
                      dc->w[i], dc->h[i], dc->alpha[i],
                      col[0], col[1], col[2], av, frame, cfg, 0);
        if (cfg->show_subtitle && dc->sub_alpha)
            blit_text(fb, W, y0, y1, (W - dc->sub_w) / 2, ty + dc->sub_dy,
                      dc->sub_w, dc->sub_h, dc->sub_alpha,
                      S8_SUB_R, S8_SUB_G, S8_SUB_B, av, frame, cfg, 0);
    } else if (dc) {
        int dx, dy;
        weave(f8, &dx, &dy);
        /* Asymmetric safe area: the right 18% belongs to the sprocket
         * band, so text centres on 0.43 W. Vertically the block is
         * centred at 0.47 H -- slightly high -- and clamped into a 15%
         * top/bottom safe margin, because the 25 mm cube's bevel throws
         * a rainbow band across the bottom of the glass that a low
         * second row would sit in. */
        /* Text centre mirrors away from whichever rim the strip is
         * parked on, so the hole column never sits on a glyph. */
        const int cx = mside ? (int)(W * 0.60f) : (int)(W * 0.43f);
        const int safe_top = H * 15 / 100;
        const int safe_bot = H * 85 / 100;
        int anchor = (int)(H * 0.47f) - (int)dc->block_h / 2;
        if (anchor < safe_top) anchor = safe_top;
        if (anchor + (int)dc->block_h > safe_bot)
            anchor = safe_bot - (int)dc->block_h;
        const int *col = S8_COLOR[dc->color % 3];
        for (int i = 0; i < dc->rows; i++) {
            const float rage = (float)(t - row_birth(deck, dci, i));
            int fade = (int)(256.0f * (rage / 0.20f) * death);  /* 200 ms in */
            if (fade > 256) fade = 256;
            if (fade < 0) fade = 0;
            blit_text(fb, W, y0, y1, cx - dc->w[i] / 2 + dx,
                      anchor + dc->dy[i] + dy, dc->w[i], dc->h[i],
                      dc->alpha[i], col[0], col[1], col[2], fade, frame, cfg, 1);
        }
        if (cfg->show_subtitle && dc->sub_alpha) {
            const float sage = (float)(t - row_birth(deck, dci, 0));
            int fade = (int)(256.0f * (sage / 0.20f) * death);
            if (fade > 256) fade = 256;
            if (fade < 0) fade = 0;
            blit_text(fb, W, y0, y1, cx - dc->sub_w / 2 + dx,
                      anchor + dc->sub_dy + dy,
                      dc->sub_w, dc->sub_h, dc->sub_alpha,
                      S8_SUB_R, S8_SUB_G, S8_SUB_B, fade, frame, cfg, 1);
        }
    }
    S8_TICK(4);
    {
        /* Prep cache key includes the strip side and shear so a side
         * flip can never reuse the other side's offscreen band. */
        const uint32_t leak_key = f8 * 2u + (uint32_t)mside;
        layer_leak(fb, W, H, y0, y1, cfg, t8, f8, leak_key, mscroll, mside);
    }
    S8_TICK(1);
    layer_burn(fb, W, H, y0, y1, cfg, t8, f8);
    S8_TICK(2);
    S8_TICK(8);
    /* layer_sweep disabled v8.18.27: device photos show unnatural
     * overexposure even at gain 70; resident leak + burn only. */
    S8_TICK(9);
    layer_scratches(fb, W, H, y0, y1, cfg, f8);
    S8_TICK(3);
    if (cfg->show_progress_bar) {
        const int pw = (int)(W * 0.36f), px0 = (int)(W * 0.42f) - pw / 2;
        const int py = H - 10;
        if (py >= y0 && py < y1) {
            for (int x = 0; x < pw; x++)
                fb[(size_t)(py - y0) * W + px0 + x] = pack565(52, 34, 16);
            const int done = (int)((float)(t8 / dur) * (float)pw);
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

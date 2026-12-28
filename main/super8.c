#include "super8.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

/* ---------------------------------------------------------------- pixels */

static inline uint16_t pack565(int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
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
     * few hundred operations per frame. */
    for (int pass = 0; pass < 2; pass++) {
        for (int c = 0; c < 3; c++) {
            /* horizontal */
            for (int y = 0; y < h; y++) {
                int acc = 0;
                for (int x = -radius; x <= radius; x++) {
                    int xi = x < 0 ? 0 : (x >= w ? w - 1 : x);
                    acc += buf[(y * stride + xi) * 3 + c];
                }
                int n = 2 * radius + 1;
                uint8_t out[S8_MAX_W / 2 + 8];
                for (int x = 0; x < w; x++) {
                    out[x] = (uint8_t)(acc / n);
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
                int n = 2 * radius + 1;
                uint8_t out[S8_MAX_H / 2 + 8];
                for (int y = 0; y < h; y++) {
                    out[y] = (uint8_t)(acc / n);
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

/* Bilinear-upscale an offscreen RGB buffer and add it into fb. */
static void add_upscaled(uint16_t *fb, int W, int H, const uint8_t *buf,
                         int bw, int bh, int stride, int dx, int dy,
                         int dw, int dh, int gain)
{
    for (int y = 0; y < dh; y++) {
        int fy = y * (bh - 1) * 256 / (dh > 1 ? dh - 1 : 1);
        int y0 = fy >> 8, yf = fy & 255;
        int y1 = y0 + 1 < bh ? y0 + 1 : bh - 1;
        int py = dy + y;
        if (py < 0 || py >= H) continue;
        for (int x = 0; x < dw; x++) {
            int fx = x * (bw - 1) * 256 / (dw > 1 ? dw - 1 : 1);
            int x0 = fx >> 8, xf = fx & 255;
            int x1 = x0 + 1 < bw ? x0 + 1 : bw - 1;
            int px = dx + x;
            if (px < 0 || px >= W) continue;
            for (int c = 0; c < 3; c++) {
                int a = buf[(y0 * stride + x0) * 3 + c];
                int b = buf[(y0 * stride + x1) * 3 + c];
                int d = buf[(y1 * stride + x0) * 3 + c];
                int e = buf[(y1 * stride + x1) * 3 + c];
                int top = a + ((b - a) * xf >> 8);
                int bot = d + ((e - d) * xf >> 8);
                int v = top + ((bot - top) * yf >> 8);
                v = v * gain >> 8;
                if (c == 0) s8_add_r = v; else if (c == 1) s8_add_g = v; else s8_add_b = v;
            }
            add_px(&fb[py * W + px], s8_add_r, s8_add_g, s8_add_b);
        }
    }
}

/* ---------------------------------------------------------------- config */

void super8_defaults(super8_cfg_t *cfg)
{
    cfg->show_progress_bar = 0;
    cfg->show_subtitle = 1;
    cfg->right_leak = 255;
    cfg->corner_burn = 255;
    cfg->scratch_strength = 255;
    cfg->grain = 110;
    cfg->vinyl_body = 0;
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

static void layer_base(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                       uint32_t frame, int pure_black)
{
    if (pure_black) {
        memset(fb, 0, (size_t)W * H * 2);
        return;
    }
    if (!s_noise_ready) {
        noise_init();
    }
    /* Projector lamp flicker: +-2..4 levels of brightness per frame. */
    int flick = (int)(s8_rnd(frame * 2654435761u) * 5.0f) - 2;
    int br = 8 + flick, bg = 7 + flick, bb = 6 + flick;
    int gamp = cfg->grain * 3 / 255;
    const int oy = (int)(frame * 7u) & 63;
    const int ox = (int)(frame * 13u) & 63;
    for (int y = 0; y < H; y++) {
        uint16_t *row = fb + (size_t)y * W;
        const uint8_t *nrow = &s_noise[(((y + oy) & 63) << 6)];
        for (int x = 0; x < W; x++) {
            int n = gamp ? (int)nrow[(x + ox) & 63] - 4 : 0;
            n = n * gamp / 4;
            row[x] = pack565(br + n, bg + n, bb + n);
        }
    }
}

/* --------------------------------------------- layer 1: sprocket leak */

static void layer_leak(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                       double t, uint32_t frame)
{
    if (cfg->right_leak <= 0) return;
    const int bw = (W * 18 / 100) / 2 + 1;   /* half-res band width */
    const int bh = H / 2 + 1;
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
    const float period = 17.0f;              /* half-res px between holes */
    for (int y = 0; y < bh; y++) {
        float fy = (float)y + 0.5f;
        float hy = fmodf(fy + scroll, period);
        for (int x = 0; x < bw; x++) {
            /* Horizontal falloff: brightest at the rim, blurring inward.
             * The ramp reaches full early so the lit part of the band is
             * wider than the smoothstep alone would give. */
            float fx = (float)x / (float)bw;         /* 0 at inner edge */
            float fall = fx * 1.7f;
            if (fall > 1.0f) fall = 1.0f;
            fall = fall * fall * (3 - 2 * fall);
            /* Rounded hole: a dark slot in the middle of the band. Kept
             * at 0.35, not black, so the blur reads it as a soft
             * perforation shadow instead of a cut-out. */
            float hx = (float)(x - bw * 0.55f) / (bw * 0.30f);
            float hyy = (hy - period * 0.5f) / (period * 0.26f);
            float hole = (hx * hx + hyy * hyy) < 1.0f ? 0.45f : 1.0f;
            uint8_t *p = &s_leak[y][x][0];
            p[0] = (uint8_t)(cr * fall * hole * 0.55f);
            p[1] = (uint8_t)(cg * fall * hole * 0.55f);
            p[2] = (uint8_t)(cb * fall * hole * 0.55f);
        }
    }
    blur3(&s_leak[0][0][0], bw, bh, LEAK_W, 5);
    add_upscaled(fb, W, H, &s_leak[0][0][0], bw, bh, LEAK_W,
                 W - (W * 18 / 100), 0, W * 18 / 100, H, cfg->right_leak);
}

/* -------------------------------------------- layer 2: corner film burn */

static void layer_burn(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                       double t)
{
    if (cfg->corner_burn <= 0) return;
    const int bw = (W * 24 / 100) / 4 + 1;   /* quarter-res */
    const int bh = (H * 45 / 100) / 4 + 1;
    /* The blob wanders and breathes: height, x offset and alpha all on
     * slow independent sines, alpha in 0.25..0.70. */
    float alpha = 0.475f + 0.225f * sinf((float)t * 0.71f + 0.9f);
    float stretch = 1.0f + 0.22f * sinf((float)t * 0.53f + 2.1f);
    float cx = 0.42f + 0.16f * sinf((float)t * 0.37f);
    for (int y = 0; y < bh; y++) {
        float fy = (float)y / (float)bh;             /* 0 top .. 1 bottom */
        for (int x = 0; x < bw; x++) {
            float fx = (float)x / (float)bw;
            float dx = (fx - cx) * 1.9f;
            float dy = (fy - 0.62f) / stretch;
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
    blur3(&s_burn[0][0][0], bw, bh, BURN_W, 3);
    add_upscaled(fb, W, H, &s_burn[0][0][0], bw, bh, BURN_W,
                 0, H - (H * 45 / 100), W * 24 / 100, H * 45 / 100,
                 cfg->corner_burn);
}

/* ----------------------------------------- layer 3: scratches and dust */

static void layer_scratches(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                            uint32_t frame)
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
        int y0 = s8_rnd(s + 3u) < 0.5f ? 0 : (int)(s8_rnd(s + 4u) * H * 0.6f);
        int len = s8_rnd(s + 3u) < 0.5f ? H - y0 : (int)(H * (0.25f + 0.5f * s8_rnd(s + 5u)));
        if (y0 + len > H) len = H - y0;
        int g = 206 + (int)(s8_rnd(s + 6u) * 24);   /* warm cream, not white */
        for (int y = y0; y < y0 + len; y++) {
            over_px(&fb[(size_t)y * W + x], g, g - 6, g - 20, a);
        }
    }
    if (s8_rnd(frame * 613u + 5u) < 0.15f) {        /* dust specks */
        int dn = 1 + (int)(s8_rnd(frame * 613u + 6u) * 2.0f);
        for (int i = 0; i < dn; i++) {
            uint32_t s = frame * 251u + (uint32_t)i * 7u;
            int x = (int)(s8_rnd(s) * (float)W);
            int y = (int)(s8_rnd(s + 1u) * (float)H);
            int sz = 1 + (int)(s8_rnd(s + 2u) * 2.0f);
            int white = s8_rnd(s + 3u) < 0.5f;
            for (int dy = 0; dy < sz; dy++)
                for (int dx = 0; dx < sz; dx++)
                    if (y + dy < H && x + dx < W)
                        fb[(size_t)(y + dy) * W + x + dx] =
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

static void blit_alpha(uint16_t *fb, int W, int H, int ox, int oy,
                       int w, int h, const uint8_t *alpha4,
                       int r, int g, int b, int scale256)
{
    for (int y = 0; y < h; y++) {
        int py = oy + y;
        if (py < 0 || py >= H) continue;
        const uint8_t *row = alpha4 + (size_t)y * ((w + 1) / 2);
        uint16_t *dst = fb + (size_t)py * W;
        for (int x = 0; x < w; x++) {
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

static void stage_vinyl(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                        double t)
{
    int cx = W / 2;
    int cy = (int)(H * 0.40f);
    int r = (int)(0.28f * (W < H ? W : H));       /* diameter 0.56*min */
    float rot = (float)t * 3.316f;                /* ~190 deg/s in rad */
    int lr = (int)(r * 0.36f);
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < 0 || y >= H) continue;
        uint16_t *dst = fb + (size_t)y * W;
        for (int x = cx - r; x <= cx + r; x++) {
            if (x < 0 || x >= W) continue;
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r * r) continue;
            float d = sqrtf((float)d2);
            if (d < lr) {
                /* Label: flat warm disc with a rotating index tick, so
                 * the spin reads without an image asset. */
                float a = atan2f((float)dy, (float)dx) - rot;
                int tick = fabsf(fmodf(a, 6.28318f) - 3.14159f) < 0.10f;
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
    const float a0 = -2.35f, a1 = -1.75f;
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < 0 || y >= H) continue;
        for (int x = cx - r; x <= cx + r; x++) {
            if (x < 0 || x >= W) continue;
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r * r || d2 < lr * lr) continue;
            float a = atan2f((float)dy, (float)dx);
            if (a < a0 || a > a1) continue;
            float edge = 1.0f - fabsf((a - (a0 + a1) / 2) / ((a1 - a0) / 2));
            float rad = 1.0f - (sqrtf((float)d2) - lr) / (float)(r - lr);
            int v = (int)(46.0f * edge * (0.35f + 0.65f * rad));
            add_px(&fb[(size_t)y * W + x], v, v, v + 2);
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

static void dvd_text(uint16_t *fb, int W, int H, int ox, int oy, int scale,
                     const char *s, int r, int g, int b)
{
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
                                if (px >= 0 && px < W && py >= 0 && py < H)
                                    fb[(size_t)py * W + px] = pack565(r, g, b);
                            }
        }
        ox += 4 * scale;
    }
}

static void stage_dvd(uint16_t *fb, int W, int H, double to, uint32_t frame)
{
    /* Snow base with a soft vignette. */
    for (int y = 0; y < H; y++) {
        float vy = ((float)y / (float)H - 0.5f) * 2.0f;
        uint16_t *dst = fb + (size_t)y * W;
        for (int x = 0; x < W; x++) {
            float vx = ((float)x / (float)W - 0.5f) * 2.0f;
            float vig = 1.0f - 0.30f * (vx * vx + vy * vy) * 0.5f;
            int g = (int)((56.0f + s8_rnd2(frame, (uint32_t)y * 4096u + (uint32_t)x)
                           * 44.0f) * vig);
            dst[x] = pack565(g, g, g + 2);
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
                uint16_t *row = fb + (size_t)ry * W;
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
        for (int x = 0; x < LW; x++) {
            int dxc = x - LW / 2, dyc = (y - LH / 2) * 2;
            if (dxc * dxc + dyc * dyc > (LW / 2) * (LW / 2)) continue;
            fb[(size_t)(py + y) * W + px + x] = pack565(c[0] / 5, c[1] / 5, c[2] / 5);
        }
    }
    dvd_text(fb, W, H, px + 14, py + 7, 3, "DVD", c[0], c[1], c[2]);
    dvd_text(fb, W, H, px + 16, py + 25, 2, "VIDEO", c[0], c[1], c[2]);
}

/* ------------------------------------------------------------- the frame */

void super8_frame(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                  const super8_deck_t *deck, double t, uint32_t frame)
{
    const float dur = deck->duration;
    const float outro = (float)SUPER8_OUTRO_SEC;
    const float first_line = deck->count && deck->cards[0].kind == 1
                                 ? deck->cards[0].end : 0.0f;

    if (t >= dur - outro) {
        stage_dvd(fb, W, H, t - (dur - outro), frame);
        return;
    }
    if (t < first_line) {
        layer_base(fb, W, H, cfg, frame, 1);
        stage_vinyl(fb, W, H, cfg, t);
        /* Titles sit just under the record, not at a fixed fraction of
         * H: the title plane is a single row now and the record bottom
         * is the anchor the reference uses. Same geometry as
         * stage_vinyl(). */
        const int vcy = (int)(H * 0.40f);
        const int vr = (int)(0.28f * (W < H ? W : H));
        const int ty = vcy + vr + 6;
        /* Titles under the record, centred on the window. */
        const super8_card_t *in = NULL;
        for (int i = 0; i < deck->count; i++)
            if (deck->cards[i].kind == 1) { in = &deck->cards[i]; break; }
        if (in) {
            int fade = (int)(256.0f * (float)((t - in->start) / 0.15));
            if (fade > 256) fade = 256;
            if (fade < 0) fade = 0;
            const int *col = S8_COLOR[in->color % 3];
            blit_alpha(fb, W, H, (W - in->w[0]) / 2, ty,
                       in->w[0], in->h[0], in->alpha[0],
                       col[0], col[1], col[2], fade);
            if (cfg->show_subtitle && in->sub_alpha)
                blit_alpha(fb, W, H,
                           (W - in->sub_w) / 2,
                           ty + in->sub_dy,
                           in->sub_w, in->sub_h, in->sub_alpha,
                           S8_SUB_R, S8_SUB_G, S8_SUB_B, fade);
        }
        return;
    }

    /* Stage B: the Super 8 gate. */
    layer_base(fb, W, H, cfg, frame, 0);
    layer_leak(fb, W, H, cfg, t, frame);
    layer_burn(fb, W, H, cfg, t);
    layer_scratches(fb, W, H, cfg, frame);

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
            blit_alpha(fb, W, H, cx - cur->w[i] / 2 + dx,
                       anchor + cur->dy[i] + dy, cur->w[i], cur->h[i],
                       cur->alpha[i], col[0], col[1], col[2], fade);
        }
        if (cfg->show_subtitle && cur->sub_alpha)
            blit_alpha(fb, W, H, cx - cur->sub_w / 2 + dx,
                       anchor + cur->sub_dy + dy,
                       cur->sub_w, cur->sub_h, cur->sub_alpha,
                       S8_SUB_R, S8_SUB_G, S8_SUB_B, fade);
    }
    if (cfg->show_progress_bar) {
        int pw = (int)(W * 0.36f), px0 = (int)(W * 0.42f) - pw / 2;
        int py = H - 10;
        for (int x = 0; x < pw; x++)
            fb[(size_t)py * W + px0 + x] = pack565(52, 34, 16);
        int done = (int)((float)(t / dur) * (float)pw);
        for (int x = 0; x < done && x < pw; x++)
            fb[(size_t)py * W + px0 + x] = pack565(255, 176, 64);
    }
}

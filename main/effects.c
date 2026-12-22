/*
 * Procedural hologram effects for the prism window. Everything is
 * generated in code (no assets); each effect is init + draw(t) behind
 * the fx_t interface in fx.h and renders only into the WIN_W x WIN_H
 * framebuffer.
 *
 * Line-art pack (v3): filled effects looked mushy through the beam
 * splitter, so every effect here is thin lines (1-2 px, additive glow,
 * optional fade trails) on pure black -- the floating image stays
 * sharp because most of the glass shows the room behind it.
 */
#include "fx.h"

#include <math.h>
#include <stdlib.h>

#include "esp_heap_caps.h"

int16_t fx_sin_tab[1024];
uint16_t fx_pal_rainbow[256];
uint16_t fx_pal_shade[16][256];
uint32_t fx_rng_state = 0x2F6E2B1Du;

uint16_t fx_hsv565(int h, int s, int v)
{
    h &= 255;
    if (s == 0) {
        return fx_rgb565(v, v, v);
    }
    int region = h / 43;
    int rem = (h - region * 43) * 6;
    int p = (v * (255 - s)) / 255;
    int q = (v * (255 - (s * rem) / 255)) / 255;
    int t = (v * (255 - (s * (255 - rem)) / 255)) / 255;
    switch (region) {
        case 0: return fx_rgb565(v, t, p);
        case 1: return fx_rgb565(q, v, p);
        case 2: return fx_rgb565(p, v, t);
        case 3: return fx_rgb565(p, q, v);
        case 4: return fx_rgb565(t, p, v);
        default: return fx_rgb565(v, p, q);
    }
}

void fx_common_init(void)
{
    for (int i = 0; i < 1024; i++) {
        fx_sin_tab[i] = (int16_t)(sinf((float)i * (6.2831853f / 1024.0f)) * 32767.0f);
    }
    for (int i = 0; i < 256; i++) {
        fx_pal_rainbow[i] = fx_hsv565(i, 255, 255);
    }
    for (int l = 0; l < 16; l++) {
        for (int i = 0; i < 256; i++) {
            fx_pal_shade[l][i] = fx_hsv565(i, 255, l * 17);
        }
    }
}

void fx_fade(uint16_t *fb, int keep)
{
    const int n = WIN_W * WIN_H;
    for (int i = 0; i < n; i++) {
        uint16_t c = fb[i];
        if (c == 0) {
            continue;
        }
        int r = ((c >> 11) * keep) >> 8;
        int g = (((c >> 5) & 0x3F) * keep) >> 8;
        int b = ((c & 0x1F) * keep) >> 8;
        fb[i] = (uint16_t)(r << 11 | g << 5 | b);
    }
}

void fx_disc_add(uint16_t *fb, int cx, int cy, int rad, uint16_t c)
{
    uint16_t half = (uint16_t)(((c >> 11) >> 1) << 11 |
                               (((c >> 5) & 0x3F) >> 1) << 5 |
                               ((c & 0x1F) >> 1));
    int r2 = rad * rad;
    for (int dy = -rad; dy <= rad; dy++) {
        int dxm = (int)sqrtf((float)(r2 - dy * dy));
        for (int dx = -dxm; dx <= dxm; dx++) {
            int d2 = dx * dx + dy * dy;
            fx_px_add(fb, cx + dx, cy + dy, d2 < r2 / 2 ? c : half);
        }
    }
}

void fx_line(uint16_t *fb, int x0, int y0, int x1, int y1, uint16_t c, int thick)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        fx_px_add(fb, x0, y0, c);
        if (thick > 1) {
            fx_px_add(fb, x0 + 1, y0, c);
            fx_px_add(fb, x0, y0 + 1, c);
            fx_px_add(fb, x0 + 1, y0 + 1, c);
        }
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void *fx_psram(size_t bytes)
{
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
}

/* ================= 1. Rainbow particle galaxy ================= */
/* Kept from v1: the dotted spiral arms are already line language. */

#define GALAXY_N 900
static float s_gal_a0[GALAXY_N];
static float s_gal_r[GALAXY_N];
static float s_gal_spd[GALAXY_N];
static uint8_t s_gal_hue[GALAXY_N];

static void galaxy_init(void)
{
    fx_rng_state = 0x1234567u;
    for (int i = 0; i < GALAXY_N; i++) {
        int arm = i % 3;
        float rf = (float)(fx_rand() & 0xFFFF) / 65535.0f;
        float r = 14.0f + rf * rf * 168.0f;
        float jitter = ((float)(fx_rand() & 0xFF) / 255.0f - 0.5f) * 0.35f;
        s_gal_a0[i] = arm * 2.0944f + r * 0.021f + jitter;
        s_gal_r[i] = r;
        s_gal_spd[i] = 30.0f / (r + 20.0f);
        s_gal_hue[i] = (uint8_t)(r * 1.1f + (fx_rand() & 0x1F));
    }
}

static void galaxy_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_fade(fb, 110);
    const int cx = WIN_W / 2, cy = WIN_H / 2;
    int hue_shift = (int)(t * 28.0f);
    for (int i = 0; i < GALAXY_N; i++) {
        float r = s_gal_r[i];
        float ang = s_gal_a0[i] + t * s_gal_spd[i];
        int x = cx + (int)(cosf(ang) * r);
        int y = cy + (int)(sinf(ang) * r * 0.92f);
        int level = 15 - (int)(r / 13.0f);
        if (level < 4) level = 4;
        if (level > 15) level = 15;
        uint16_t c = fx_pal_shade[level][(s_gal_hue[i] + hue_shift) & 255];
        fx_px_add(fb, x, y, c);
        if (r < 74.0f) {
            fx_px_add(fb, x + 1, y, c);
            fx_px_add(fb, x, y + 1, c);
            fx_px_add(fb, x + 1, y + 1, c);
        }
    }
    /* Bright core, gently pulsing. */
    int pulse = (int)(3.0f * sinf(t * 2.0f));
    fx_disc_add(fb, cx, cy, 30 + pulse, fx_rgb565(40, 50, 110));
    fx_disc_add(fb, cx, cy, 19 + pulse, fx_rgb565(110, 130, 200));
    fx_disc_add(fb, cx, cy, 10, fx_rgb565(220, 230, 255));
}

/* ================= 2. Wireframe tunnel ================= */
/* Concentric polygon rings rush from the far end toward the viewer,
 * joined by radial spokes. Side count steps 5 -> 6 -> 7 -> 8. */

#define TUN_RINGS 13
#define TUN_MAX_SIDES 8

static void wiretunnel_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_clear(fb);
    const float cx = WIN_W / 2.0f + 26.0f * sinf(t * 0.37f);
    const float cy = WIN_H / 2.0f + 20.0f * sinf(t * 0.29f + 1.3f);
    const int sides = 5 + (int)(t * 0.34f) % 4;
    const float twist = t * 0.35f;
    float px[TUN_MAX_SIDES], py[TUN_MAX_SIDES];
    float prev_p = 0.0f;
    bool have_prev = false;
    for (int k = 0; k < TUN_RINGS; k++) {
        float p = fmodf(k / (float)TUN_RINGS + t * 0.22f, 1.0f);
        float r = 6.0f + p * p * 250.0f;
        float rot = twist + p * 1.5f;
        int hue = ((int)(t * 24.0f + p * 90.0f)) & 255;
        int bright = 40 + (int)(p * 215.0f);
        uint16_t c = fx_hsv565(hue, 255, bright);
        uint16_t spoke_c = fx_hsv565(hue, 255, bright / 2);
        float vx[TUN_MAX_SIDES], vy[TUN_MAX_SIDES];
        for (int v = 0; v < sides; v++) {
            int idx = (int)((rot + v * (6.2831853f / sides)) * 162.9747f) & 1023;
            vx[v] = cx + (fx_cos(idx) * (int)r >> 15);
            vy[v] = cy + (fx_sin(idx) * (int)r >> 15);
        }
        int thick = p > 0.75f ? 2 : 1;
        /* Spokes only between rings adjacent in depth (skip the
         * wrap-around pair, whose spoke would slash across the scene). */
        bool adjacent = have_prev && fabsf(p - prev_p) < 0.2f;
        for (int v = 0; v < sides; v++) {
            int w = (v + 1) % sides;
            fx_line(fb, (int)vx[v], (int)vy[v], (int)vx[w], (int)vy[w], c, thick);
            if (adjacent) {
                fx_line(fb, (int)px[v], (int)py[v], (int)vx[v], (int)vy[v], spoke_c, 1);
            }
        }
        memcpy(px, vx, sizeof(vx));
        memcpy(py, vy, sizeof(vy));
        prev_p = p;
        have_prev = true;
    }
}

/* ================= 3. Lissajous (oscilloscope) ================= */
/* Three frequency-ratio curves morphing as their phase drifts, with
 * fade trails like a phosphor scope. */

static void lissajous_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_fade(fb, 96);
    const float cx = WIN_W / 2.0f, cy = WIN_H / 2.0f;
    static const struct {
        float a, b, drift;
        int hue0;
    } curves[3] = {
        {3.0f, 2.0f, 0.23f, 0},
        {5.0f, 4.0f, 0.31f, 85},
        {4.0f, 3.0f, 0.41f, 170},
    };
    const int steps = 220;
    for (int ci = 0; ci < 3; ci++) {
        float ph = t * curves[ci].drift * 6.2831853f;
        uint16_t c = fx_pal_shade[13][(curves[ci].hue0 + (int)(t * 16.0f)) & 255];
        int prevx = 0, prevy = 0;
        for (int s = 0; s <= steps; s++) {
            float th = s * (6.2831853f / steps);
            int x = (int)(cx + 158.0f * sinf(curves[ci].a * th + ph));
            int y = (int)(cy + 168.0f * sinf(curves[ci].b * th));
            if (s > 0) {
                fx_line(fb, prevx, prevy, x, y, c, 1);
            }
            prevx = x;
            prevy = y;
        }
    }
}

/* ================= 4. Spirograph ================= */
/* A pen on a rolling circle draws hypotrochoid / epitrochoid curves
 * segment by segment; when the curve closes, the next parameter set
 * takes over (init() advances the preset on every visit). */

typedef struct {
    float R, r, d;
    int revs; /* pen revolutions until the curve closes */
    bool epi; /* false: hypotrochoid, true: epitrochoid */
    int hue;
} spiro_preset_t;

static const spiro_preset_t s_spiro_presets[] = {
    {105.0f, 70.0f, 45.0f, 2, false, 200},
    {120.0f, 45.0f, 62.0f, 3, false, 20},
    {96.0f, 36.0f, 74.0f, 3, false, 120},
    {60.0f, 24.0f, 38.0f, 2, true, 60},
};
#define SPIRO_COUNT (sizeof(s_spiro_presets) / sizeof(s_spiro_presets[0]))
static int s_spiro_idx = -1;

static void spiro_init(void)
{
    s_spiro_idx = (s_spiro_idx + 1) % (int)SPIRO_COUNT;
}

static void spiro_point(const spiro_preset_t *p, float th, float *ox, float *oy)
{
    float k = p->epi ? (p->R + p->r) / p->r : (p->R - p->r) / p->r;
    float base = p->epi ? p->R + p->r : p->R - p->r;
    if (p->epi) {
        *ox = base * cosf(th) - p->d * cosf(k * th);
        *oy = base * sinf(th) - p->d * sinf(k * th);
    } else {
        *ox = base * cosf(th) + p->d * cosf(k * th);
        *oy = base * sinf(th) - p->d * sinf(k * th);
    }
}

static void spirograph_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_clear(fb);
    const spiro_preset_t *p = &s_spiro_presets[s_spiro_idx < 0 ? 0 : s_spiro_idx];
    const float th_end = p->revs * 6.2831853f;
    float th_now = t * 3.4f;
    if (th_now > th_end) {
        th_now = th_end;
    }
    float maxrad = (p->epi ? p->R + p->r : p->R - p->r) + p->d;
    float scale = 168.0f / maxrad;
    float rot = t * 0.06f;
    float ca = cosf(rot), sa = sinf(rot);
    const float cx = WIN_W / 2.0f, cy = WIN_H / 2.0f;
    const float dth = 0.015f;
    int n = (int)(th_now / dth);
    float prevx = 0, prevy = 0;
    for (int i = 0; i <= n; i++) {
        float th = i * dth;
        float ux, uy;
        spiro_point(p, th, &ux, &uy);
        int x = (int)(cx + (ux * ca - uy * sa) * scale);
        int y = (int)(cy + (ux * sa + uy * ca) * scale);
        if (i > 0) {
            int hue = (p->hue + (int)(th / th_end * 40.0f)) & 255;
            fx_line(fb, (int)prevx, (int)prevy, x, y, fx_pal_rainbow[hue], 1);
        }
        prevx = (float)x;
        prevy = (float)y;
    }
    /* Glowing pen head at the drawing tip. */
    if (th_now < th_end) {
        fx_disc_add(fb, (int)prevx, (int)prevy, 3, fx_rgb565(200, 220, 255));
    }
}

/* ================= 5. Wave lines (Joy Division) ================= */
/* Rows of sine lines, amplitude-modulated by a Gaussian ridge in the
 * middle, flowing sideways. Pale cyan monochrome. */

#define WAV_ROWS 14
#define WAV_STEP 4
#define WAV_PTS (WIN_W / WAV_STEP + 1)

static void wavlines_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_clear(fb);
    const float cx = WIN_W / 2.0f;
    float gauss[WAV_PTS];
    for (int i = 0; i < WAV_PTS; i++) {
        float dx = i * WAV_STEP - cx;
        gauss[i] = expf(-(dx * dx) / (2.0f * 95.0f * 95.0f));
    }
    for (int j = 0; j < WAV_ROWS; j++) {
        float base = 26.0f + j * (328.0f / (WAV_ROWS - 1));
        uint16_t c = fx_hsv565(138 + j * 2, 70, 238);
        int prevx = 0, prevy = 0;
        for (int i = 0; i < WAV_PTS; i++) {
            int x = i * WAV_STEP;
            float y = base - 30.0f * gauss[i] * sinf(x * 0.021f - t * 1.7f + j * 0.55f) -
                      10.0f * gauss[i] * sinf(x * 0.043f - t * 2.6f + j * 1.1f);
            if (i > 0) {
                fx_line(fb, prevx, prevy, x, (int)y, c, 1);
            }
            prevx = x;
            prevy = (int)y;
        }
    }
}

/* ================= 6. Kaleidoscope lines ================= */
/* A few wandering segments near the centre, replicated with 10-fold
 * dihedral symmetry (rotate + mirror) into a line mandala. */

#define KALEIDO_SEGMENTS 10
#define KAL_SEGS 3

static void kaleido_lines_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_fade(fb, 165);
    const float cx = WIN_W / 2.0f, cy = WIN_H / 2.0f;
    float sx[KAL_SEGS][4]; /* segment endpoints, relative to centre */
    for (int i = 0; i < KAL_SEGS; i++) {
        float a1 = t * (0.50f + i * 0.23f) + i * 2.1f;
        float a2 = t * (0.34f + i * 0.19f) + i * 1.3f + 0.8f;
        float r1 = 55.0f + 45.0f * sinf(t * 0.40f + i * 1.7f);
        float r2 = 95.0f + 50.0f * sinf(t * 0.30f + i * 2.3f + 1.0f);
        sx[i][0] = cosf(a1) * r1;
        sx[i][1] = sinf(a1) * r1 * 0.9f;
        sx[i][2] = cosf(a2) * r2;
        sx[i][3] = sinf(a2) * r2 * 0.9f;
    }
    for (int i = 0; i < KAL_SEGS; i++) {
        uint16_t c = fx_pal_rainbow[(i * 70 + (int)(t * 22.0f)) & 255];
        for (int k = 0; k < KALEIDO_SEGMENTS; k++) {
            float ang = k * (6.2831853f / KALEIDO_SEGMENTS);
            float ca = cosf(ang), sa = sinf(ang);
            for (int m = 0; m < 2; m++) {
                float sgn = m ? -1.0f : 1.0f; /* m=1: mirror across x axis */
                int x0 = (int)(cx + sx[i][0] * ca - sx[i][1] * sgn * sa);
                int y0 = (int)(cy + sx[i][0] * sa + sx[i][1] * sgn * ca);
                int x1 = (int)(cx + sx[i][2] * ca - sx[i][3] * sgn * sa);
                int y1 = (int)(cy + sx[i][2] * sa + sx[i][3] * sgn * ca);
                fx_line(fb, x0, y0, x1, y1, c, 1);
            }
        }
    }
}

/* ================= 7. Orbit trails ================= */
/* Same elliptical-orbit model as v1's swarm, but particles only lay
 * down line segments between frames over a strong fade -- the frame
 * holds trajectories, not dots. */

#define ORBIT_N 300
static float s_orb_rx[ORBIT_N];
static float s_orb_ry[ORBIT_N];
static float s_orb_w[ORBIT_N];
static float s_orb_ph[ORBIT_N];
static uint8_t s_orb_hue[ORBIT_N];
static int16_t s_orb_px[ORBIT_N];
static int16_t s_orb_py[ORBIT_N];

static void orbitals_init(void)
{
    fx_rng_state = 0x0B17A1u;
    for (int i = 0; i < ORBIT_N; i++) {
        float rf = (float)(fx_rand() & 0xFFFF) / 65535.0f;
        s_orb_rx[i] = 24.0f + rf * 168.0f;
        s_orb_ry[i] = s_orb_rx[i] * (0.55f + (float)(fx_rand() & 0xFF) / 255.0f * 0.45f);
        float dir = (fx_rand() & 1) ? 1.0f : -1.0f;
        s_orb_w[i] = dir * (0.25f + (float)(fx_rand() & 0xFF) / 255.0f * 1.1f) *
                     (120.0f / (s_orb_rx[i] + 40.0f));
        s_orb_ph[i] = (float)(fx_rand() & 0xFFFF) / 65535.0f * 6.2831853f;
        s_orb_hue[i] = (uint8_t)(fx_rand() & 0xFF);
        s_orb_px[i] = -1;
        s_orb_py[i] = -1;
    }
}

static void orbitals_draw(uint16_t *fb, float t, float dt)
{
    fx_fade(fb, 120);
    const int cx = WIN_W / 2, cy = WIN_H / 2;
    int hue_shift = (int)(t * 20.0f);
    for (int i = 0; i < ORBIT_N; i++) {
        s_orb_ph[i] += s_orb_w[i] * dt;
        int idx = (int)(s_orb_ph[i] * 162.9747f) & 1023; /* rad -> LUT index */
        int x = cx + (fx_cos(idx) * (int)s_orb_rx[i] >> 15);
        int y = cy + (fx_sin(idx) * (int)s_orb_ry[i] >> 15);
        if (s_orb_px[i] >= 0) {
            uint16_t c = fx_pal_shade[12][(s_orb_hue[i] + hue_shift) & 255];
            fx_line(fb, s_orb_px[i], s_orb_py[i], x, y, c, 1);
        }
        s_orb_px[i] = (int16_t)x;
        s_orb_py[i] = (int16_t)y;
    }
}

/* ================= 8. Ripple rings ================= */
/* Three drifting sources keep shedding concentric polygon rings;
 * rings fade as they expand, and overlaps brighten additively where
 * the wavefronts cross. */

#define RIP_SRC 3
#define RIP_RINGS 5
#define RIP_SEGS 44

static void ripples_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    fx_clear(fb);
    const float cx = WIN_W / 2.0f, cy = WIN_H / 2.0f;
    static const int hues[RIP_SRC] = {140, 155, 128};
    for (int s = 0; s < RIP_SRC; s++) {
        float sx = cx + 92.0f * sinf(t * 0.21f + s * 2.1f);
        float sy = cy + 68.0f * sinf(t * 0.16f + s * 1.35f);
        for (int m = 0; m < RIP_RINGS; m++) {
            float ph = fmodf(t * 0.16f + s * 0.41f + m * (1.0f / RIP_RINGS), 1.0f);
            float r = 8.0f + ph * 235.0f;
            int bright = (int)((1.0f - ph) * 235.0f) + 20;
            uint16_t c = fx_hsv565(hues[s], 170, bright);
            int prevx = 0, prevy = 0;
            for (int v = 0; v <= RIP_SEGS; v++) {
                int idx = (v * 1024 / RIP_SEGS) & 1023;
                int x = (int)sx + (fx_cos(idx) * (int)r >> 15);
                int y = (int)sy + (fx_sin(idx) * (int)r >> 15);
                if (v > 0) {
                    fx_line(fb, prevx, prevy, x, y, c, 1);
                }
                prevx = x;
                prevy = y;
            }
        }
    }
}

/* ================= 9. Starfield warp ================= */
/* Kept from v1: the streaks are already lines. */

#define STARS_N 260
static float s_star_x[STARS_N];
static float s_star_y[STARS_N];
static float s_star_z[STARS_N];
static int16_t s_star_px[STARS_N];
static int16_t s_star_py[STARS_N];

static void star_respawn(int i, bool near_plane)
{
    s_star_x[i] = ((float)(fx_rand() & 0xFFFF) / 32767.5f) - 1.0f;
    s_star_y[i] = ((float)(fx_rand() & 0xFFFF) / 32767.5f) - 1.0f;
    s_star_z[i] = near_plane ? 0.35f + (float)(fx_rand() & 0xFF) / 400.0f : 1.0f;
    s_star_px[i] = -1;
}

static void starfield_init(void)
{
    fx_rng_state = 0xABCDEF1u;
    for (int i = 0; i < STARS_N; i++) {
        star_respawn(i, true);
        s_star_z[i] = 0.08f + (float)(fx_rand() & 0xFFFF) / 65535.0f * 0.92f;
    }
}

static void starfield_draw(uint16_t *fb, float t, float dt)
{
    (void)t;
    fx_clear(fb);
    const float cx = WIN_W / 2.0f, cy = WIN_H / 2.0f;
    for (int i = 0; i < STARS_N; i++) {
        s_star_z[i] -= dt * 0.42f;
        if (s_star_z[i] < 0.07f) {
            star_respawn(i, false);
            continue;
        }
        float z = s_star_z[i];
        int x = (int)(cx + s_star_x[i] / z * 165.0f);
        int y = (int)(cy + s_star_y[i] / z * 165.0f);
        if ((unsigned)x >= WIN_W || (unsigned)y >= WIN_H) {
            star_respawn(i, false);
            continue;
        }
        int b = (int)((1.0f - z) * 255.0f);
        if (b < 24) b = 24;
        uint16_t c = fx_rgb565(b * 3 / 4, b * 7 / 8, b);
        if (s_star_px[i] >= 0) {
            /* Streak from the previous projected point to this one. */
            for (int k = 0; k <= 3; k++) {
                int lx = s_star_px[i] + (x - s_star_px[i]) * k / 3;
                int ly = s_star_py[i] + (y - s_star_py[i]) * k / 3;
                fx_px(fb, lx, ly, c);
            }
        }
        fx_px(fb, x, y, c);
        if (z < 0.35f) {
            fx_px(fb, x + 1, y, c);
            fx_px(fb, x, y + 1, c);
        }
        s_star_px[i] = (int16_t)x;
        s_star_py[i] = (int16_t)y;
    }
}

/* ================= 10. Metaball contours ================= */
/* Same half-res field as v1, but only the iso-contours are drawn:
 * pixels where the field crosses the threshold against a neighbour.
 * A second, dimmer contour at a lower threshold echoes the first. */

#define META_W (WIN_W / 2)
#define META_H (WIN_H / 2)
#define META_N 6
static float s_met_x[META_N];
static float s_met_y[META_N];
static float s_met_p[META_N]; /* Lissajous phases */
static float *s_met_field;    /* META_W * META_H, PSRAM */

static void metaballs_init(void)
{
    if (!s_met_field) {
        s_met_field = fx_psram(META_W * META_H * sizeof(float));
    }
    fx_rng_state = 0x3E7AB1u;
    for (int i = 0; i < META_N; i++) {
        s_met_p[i] = (float)(fx_rand() & 0xFFFF) / 65535.0f * 6.2831853f;
    }
}

static void metaballs_draw(uint16_t *fb, float t, float dt)
{
    (void)dt;
    if (!s_met_field) {
        return;
    }
    for (int i = 0; i < META_N; i++) {
        float p = s_met_p[i];
        s_met_x[i] = META_W / 2.0f +
                     (META_W / 2.0f - 26.0f) * sinf(t * (0.31f + i * 0.071f) + p);
        s_met_y[i] = META_H / 2.0f +
                     (META_H / 2.0f - 26.0f) * sinf(t * (0.43f + i * 0.057f) + p * 1.7f);
    }
    for (int my = 0; my < META_H; my++) {
        for (int mx = 0; mx < META_W; mx++) {
            float field = 0.0f;
            for (int i = 0; i < META_N; i++) {
                float dx = mx - s_met_x[i];
                float dy = my - s_met_y[i];
                field += 676.0f / (dx * dx + dy * dy + 12.0f);
            }
            s_met_field[my * META_W + mx] = field;
        }
    }
    fx_clear(fb);
    int hue = (int)(t * 8.0f) & 255;
    uint16_t c_main = fx_pal_rainbow[hue];
    uint16_t c_echo = fx_hsv565(hue, 255, 80);
    for (int my = 0; my < META_H; my++) {
        for (int mx = 0; mx < META_W; mx++) {
            float f = s_met_field[my * META_W + mx];
            float fr = mx + 1 < META_W ? s_met_field[my * META_W + mx + 1] : f;
            float fd = my + 1 < META_H ? s_met_field[(my + 1) * META_W + mx] : f;
            bool edge1 = (f >= 1.0f) != (fr >= 1.0f) || (f >= 1.0f) != (fd >= 1.0f);
            bool edge2 = (f >= 0.55f) != (fr >= 0.55f) || (f >= 0.55f) != (fd >= 0.55f);
            uint16_t c = edge1 ? c_main : edge2 ? c_echo : 0;
            if (!c) {
                continue;
            }
            uint16_t *px = &fb[(my * 2) * WIN_W + mx * 2];
            px[0] = c;
            px[1] = c;
            px[WIN_W] = c;
            px[WIN_W + 1] = c;
        }
    }
}

/* ================= registry ================= */

static void fx_noop_init(void) {}

const fx_t FX_LIST[] = {
    {"galaxy", galaxy_init, galaxy_draw},
    {"wiretunnel", fx_noop_init, wiretunnel_draw},
    {"lissajous", fx_noop_init, lissajous_draw},
    {"spirograph", spiro_init, spirograph_draw},
    {"wavlines", fx_noop_init, wavlines_draw},
    {"kaleidoscope", fx_noop_init, kaleido_lines_draw},
    {"orbitals", orbitals_init, orbitals_draw},
    {"ripples", fx_noop_init, ripples_draw},
    {"starfield", starfield_init, starfield_draw},
    {"metaballs", metaballs_init, metaballs_draw},
};
const int FX_COUNT = sizeof(FX_LIST) / sizeof(FX_LIST[0]);

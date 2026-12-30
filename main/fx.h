#pragma once

#include <stdint.h>
#include <string.h>

/*
 * Prism window geometry. The panel is 368x448 at 0.0789 mm/px (a 1.8 in
 * diagonal over 580 px); the beam-splitter cube shows only the square
 * patch of glass it sits on, and the rest of the panel stays pure black.
 *
 * This build fits the 25.4 mm prism: 25.4 / 0.0789 = 322 px, centred
 * both ways. A 30 mm cube is wider than the panel's own 28.7 mm, so it
 * takes the full 368 width and ~380 px of height centred vertically
 * only -- set WIN_W/WIN_H back to 368/380 for that one.
 *
 * pocket/app.tsx carries the same window for the PocketJS renderer. The
 * two must agree, or the same deck lands in a different place depending
 * on which renderer is up.
 */
#define PANEL_W 368
#define PANEL_H 448

#define WIN_W 322
#define WIN_H 322
#define WIN_X0 (((PANEL_W - WIN_W) / 2) & ~1)   /* 22 even: CO5300 CASET */
#define WIN_Y0 (((PANEL_H - WIN_H) / 2) & ~1)   /* 62 even: CO5300 RASET */

#define FX_SECONDS_PER_EFFECT 8

typedef struct {
    const char *name;
    void (*init)(void);
    /* fb is WIN_W * WIN_H RGB565 pixels, row-major. t is seconds since
     * this effect started, dt the frame delta in seconds. */
    void (*draw)(uint16_t *fb, float t, float dt);
} fx_t;

extern const fx_t FX_LIST[];
extern const int FX_COUNT;

/* ---- shared helpers (effects.c) ---- */

/* Sine LUT, 1024 entries scaled by 32767. Index wraps. */
extern int16_t fx_sin_tab[1024];
static inline int fx_sin(int idx) { return fx_sin_tab[idx & 1023]; }
static inline int fx_cos(int idx) { return fx_sin_tab[(idx + 256) & 1023]; }

static inline uint16_t fx_rgb565(int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

/* h, s, v all 0..255. */
uint16_t fx_hsv565(int h, int s, int v);

extern uint16_t fx_pal_rainbow[256]; /* full-sat rainbow, index = hue */
/* Rainbow pre-shaded: fx_pal_shade[level 0..15][hue], 0 = black. */
extern uint16_t fx_pal_shade[16][256];

void fx_common_init(void); /* LUTs and palettes; call once */

static inline void fx_clear(uint16_t *fb)
{
    memset(fb, 0, WIN_W * WIN_H * sizeof(uint16_t));
}

/* Scale every pixel toward black: out = px * keep / 256 (keep 0..255). */
void fx_fade(uint16_t *fb, int keep);

static inline void fx_px(uint16_t *fb, int x, int y, uint16_t c)
{
    if ((unsigned)x < WIN_W && (unsigned)y < WIN_H) {
        fb[y * WIN_W + x] = c;
    }
}

/* Saturating per-channel add, for glows and particle splats. */
static inline void fx_px_add(uint16_t *fb, int x, int y, uint16_t c)
{
    if ((unsigned)x >= WIN_W || (unsigned)y >= WIN_H) {
        return;
    }
    uint16_t *p = &fb[y * WIN_W + x];
    int r = (*p >> 11) + (c >> 11);
    int g = ((*p >> 5) & 0x3F) + ((c >> 5) & 0x3F);
    int b = (*p & 0x1F) + (c & 0x1F);
    if (r > 31) r = 31;
    if (g > 63) g = 63;
    if (b > 31) b = 31;
    *p = (uint16_t)(r << 11 | g << 5 | b);
}

void fx_disc_add(uint16_t *fb, int cx, int cy, int rad, uint16_t c);

/* Bresenham line with additive glow (fx_px_add per step). thick 1
 * plots single pixels; thick 2 plots a 2x2 block per step. The whole
 * effect pack is line art on black -- this is the shared workhorse. */
void fx_line(uint16_t *fb, int x0, int y0, int x1, int y1, uint16_t c, int thick);

/* Small fast PRNG (LCG), shared by the particle effects. */
extern uint32_t fx_rng_state;
static inline uint32_t fx_rand(void)
{
    fx_rng_state = fx_rng_state * 1664525u + 1013904223u;
    return fx_rng_state >> 8;
}

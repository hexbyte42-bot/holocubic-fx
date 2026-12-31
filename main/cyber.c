#include "cyber.h"
#include <math.h>
#include <string.h>

/* Scene rendered on a 161x161 internal-RAM canvas (fast RMW) and blown
 * up 2x with 32-bit pair stores into the caller's DMA strips. */
#define CW 161
#define CH 161
#define MAX_SPK  120
#define N_SHELL  10

typedef struct {
    float x, y, z, vx, vy, vz, age, life;
    uint8_t r, g, b, kind;
} spark_t;

typedef struct {
    int active, state;     /* state: 0 rocket, 1 burst */
    float x, y, z, vx, vy, vz, age, burst_at;
    int hue0, hue1;
    uint8_t kind;          /* 0 peony, 1 willow, 2 ring */
    int n;
    spark_t sp[MAX_SPK];
} shell_t;

static shell_t *s_sh;
static double s_next_launch;
static uint32_t s_rng = 0x9e3779b9u;
#include <stdlib.h>
static uint16_t *s_canvas;
/* Pool allocated only while cyber mode runs; fully freed on exit so the
 * lyric mode's mp3 decoder gets its internal RAM back. */
static char *s_pool;
int cyber_alloc(void)
{
    if (s_pool) return 1;
    const size_t sh_bytes = sizeof(shell_t) * N_SHELL;
    s_pool = malloc(sizeof(uint16_t) * CW * CH + sh_bytes);
    if (!s_pool) return 0;
    s_canvas = (uint16_t *)s_pool;
    s_sh = (shell_t *)(s_pool + sizeof(uint16_t) * CW * CH);
    return 1;
}
void cyber_free(void)
{
    if (s_pool) free(s_pool);
    s_pool = NULL;
    s_canvas = NULL;
    s_sh = NULL;
}

static const uint8_t PAL[][3] = {
    {0, 235, 255},     /* cyan */
    {255, 40, 210},    /* magenta */
    {50, 105, 255},    /* electric blue */
    {165, 65, 255},    /* violet */
    {255, 55, 130},    /* hot pink */
    {110, 255, 75},    /* neon lime */
    {255, 175, 45},    /* amber accent */
};
#define N_PAL 7

static uint32_t rng_u(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}
static float rndf(void) { return (float)(rng_u() & 0xFFFFFF) / 16777216.0f; }

void cyber_reset(double t0)
{
    if (!cyber_alloc()) return;
    memset(s_sh, 0, sizeof(*s_sh) * N_SHELL);
    s_rng = 0x9e3779b9u ^ (uint32_t)(t0 * 1000.0);
    /* seed two shells so the sky is never bare on entry */
    for (int i = 0; i < 2; i++) {
        shell_t *s = &s_sh[i];
        memset(s, 0, sizeof(*s));
        s->active = 1; s->state = 0;
        s->age = 0.0f; s->burst_at = 0.7f + i * 0.25f;
        const float bz = 24.0f + i * 10.0f, by = 6.5f + i * 2.0f;
        const float bx = i ? 6.0f : -5.0f;
        s->x = bx * 0.5f; s->y = -3.2f; s->z = bz * 0.9f;
        s->vx = (bx - s->x) / s->burst_at;
        s->vy = (by - s->y) / s->burst_at;
        s->vz = (bz - s->z) / s->burst_at;
        s->hue0 = i ? 0 : 1; s->hue1 = i ? 3 : 5;
        s->kind = i ? 0 : 2;
    }
    s_next_launch = t0 + 0.7;
}
static float g_rx, g_ry, g_rz;      /* camera right unit vector */
static float g_ux, g_uy, g_uz;      /* camera up unit vector */
static float g_fx, g_fy, g_fz;      /* camera forward unit vector */
static float g_camx, g_camy, g_camz;/* camera position */
static float g_fov, g_cx, g_cy, g_hor;

static void vnorm(float *x, float *y, float *z)
{
    const float l = sqrtf(*x * *x + *y * *y + *z * *z) + 1e-6f;
    *x /= l; *y /= l; *z /= l;
}

static int proj(float x, float y, float z, float *sx, float *sy, float *scale);

static void cam_setup(double t)
{
    /* Orbit camera around a focal point in the sky: camera position moves
     * (true parallax, not just direction rotation), looking at the focus. */
    const float az = 0.42f * sinf((float)t * 0.31f) + 0.12f * sinf((float)t * 0.13f);
    const float el = 0.05f + 0.06f * sinf((float)t * 0.23f);
    const float R = 14.0f;
    /* focus point in world */
    const float fx0 = 0.0f, fy0 = 5.0f, fz0 = 32.0f;
    g_camx = fx0 + R * sinf(az) * cosf(el);
    g_camy = fy0 - R * sinf(el) + 1.5f;
    g_camz = fz0 - R * cosf(az) * cosf(el);
    /* forward = normalize(focus - cam) */
    g_fx = fx0 - g_camx; g_fy = fy0 - g_camy; g_fz = fz0 - g_camz;
    vnorm(&g_fx, &g_fy, &g_fz);
    /* right = normalize(cross(up_world=(0,1,0), forward)) = (-fz, 0, fx)? use cross(fwd, up) convention carefully:
       right = normalize(cross(forward, (0,1,0))) = (fz, 0, -fx) -- verify below */
    /* right = (fx cross (0,1,0))? We want right-handed screen x to the right:
       right = normalize(cross(up_world, fwd)) -> x = up_y*fwd_z - up_z*fwd_y = fwd_z? compute explicitly */
    {
        const float cx = -g_fz * 1.0f, cy = 0.0f, cz = g_fx * 1.0f; /* (-fz,0,fx) */
        (void)cx; (void)cy; (void)cz;
    }
    /* cross(forward, world_up) = (fy*0 - fz*1, fz*0 - fx*0, fx*1 - fy*0) = (-fz, 0, fx); pick +x to right */
    g_rx = -g_fz; g_ry = 0.0f; g_rz = g_fx;
    vnorm(&g_rx, &g_ry, &g_rz);
    /* up = cross(right, forward) */
    g_ux = g_ry * g_fz - g_rz * g_fy;
    g_uy = g_rz * g_fx - g_rx * g_fz;
    g_uz = g_rx * g_fy - g_ry * g_fx;
    vnorm(&g_ux, &g_uy, &g_uz);
    g_fov = (float)CW * 1.25f;
    g_cx = (float)CW * 0.5f;
    g_cy = (float)CH * 0.52f;
    /* horizon row: far ground point along view */
    float sx, sy, sc;
    if (proj(g_camx + g_fx * 500.0f, -3.2f, g_camz + g_fz * 500.0f, &sx, &sy, &sc))
        g_hor = sy;
    else
        g_hor = (float)CH * 0.62f;
}

/* project world point through look-at camera */
static int proj(float x, float y, float z, float *sx, float *sy, float *scale)
{
    const float vx = x - g_camx, vy = y - g_camy, vz = z - g_camz;
    const float xc = vx * g_rx + vy * g_ry + vz * g_rz;
    const float yc = vx * g_ux + vy * g_uy + vz * g_uz;
    const float zc = vx * g_fx + vy * g_fy + vz * g_fz;
    if (zc < 1.0f) return 0;
    const float s = g_fov / zc;
    *sx = g_cx + xc * s;
    *sy = g_cy - yc * s;
    *scale = s;
    return 1;
}

/* Liang-Barsky clip then add plot (fast, never leaves the canvas) */
static inline void pix_add(int x, int y, int r, int g, int b)
{
    if ((unsigned)x >= CW || (unsigned)y >= CH) return;
    uint16_t *p = &s_canvas[(size_t)y * CW + x];
    const uint16_t q = *p;
    int R = ((q >> 11) & 31) * 255 / 31 + r;
    int G = ((q >> 5) & 63) * 255 / 63 + g;
    int B = (q & 31) * 255 / 31 + b;
    if (R > 255) R = 255;
    if (G > 255) G = 255;
    if (B > 255) B = 255;
    *p = (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
}

static void seg_add(float x0, float y0, float x1, float y1, int r, int g, int b)
{
    const float dx = x1 - x0, dy = y1 - y0;
    float u0 = 0.0f, u1 = 1.0f;
    const float p[4] = { -dx, dx, -dy, dy };
    const float q[4] = { x0, CW - 1.0f - x0, y0, CH - 1.0f - y0 };
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0f) { if (q[i] < 0.0f) return; }
        else {
            const float u = q[i] / p[i];
            if (p[i] < 0.0f) { if (u > u1) return; if (u > u0) u0 = u; }
            else { if (u < u0) return; if (u < u1) u1 = u; }
        }
    }
    x0 += u0 * dx; y0 += u0 * dy;
    x1 = x0 + (u1 - u0) * dx; y1 = y0 + (u1 - u0) * dy;
    float ddx = x1 - x0, ddy = y1 - y0;
    int n = (int)(fabsf(ddx) > fabsf(ddy) ? fabsf(ddx) : fabsf(ddy));
    if (n < 1) n = 1;
    const float sx = ddx / n, sy = ddy / n;
    float x = x0, y = y0;
    for (int i = 0; i <= n; i++) {
        pix_add((int)(x + 0.5f), (int)(y + 0.5f), r, g, b);
        x += sx; y += sy;
    }
}

/* soft neon dot: small bloom disc + hot core (keeps hue, never pure white) */
static void glow_dot(float sx, float sy, float scale, int r, int g, int b, float k)
{
    if (sx < -4 || sx > CW + 4 || sy < -4 || sy > CH + 4) return;
    int rad = (int)(scale * 0.045f);
    if (rad < 1) rad = 1;
    if (rad > 5) rad = 5;
    const int hr = (int)(r * k * 0.38f), hg = (int)(g * k * 0.38f),
              hb = (int)(b * k * 0.38f);
    const int x0 = (int)sx, y0 = (int)sy;
    for (int dy = -rad; dy <= rad; dy++)
        for (int dx = -rad; dx <= rad; dx++) {
            if (dx * dx + dy * dy > rad * rad) continue;
            pix_add(x0 + dx, y0 + dy, hr, hg, hb);
        }
    /* core: 1-2 px, saturated neon (R,G,B scaled but capped per channel) */
    const int cr = (int)(r * k * 0.95f), cg = (int)(g * k * 0.95f),
              cb = (int)(b * k * 0.95f);
    pix_add(x0, y0, cr, cg, cb);
    if (rad >= 2) {
        pix_add(x0 + 1, y0, cr >> 1, cg >> 1, cb >> 1);
        pix_add(x0 - 1, y0, cr >> 1, cg >> 1, cb >> 1);
        pix_add(x0, y0 + 1, cr >> 1, cg >> 1, cb >> 1);
        pix_add(x0, y0 - 1, cr >> 1, cg >> 1, cb >> 1);
    }
}

static void launch_shell(float aim_norm)
{
    shell_t *s = NULL;
    for (int i = 0; i < N_SHELL; i++)
        if (!s_sh[i].active) { s = &s_sh[i]; break; }
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->active = 1; s->state = 0; s->age = 0.0f;
    s->burst_at = 0.85f + rndf() * 0.35f;
    float bz = 11.0f + rndf() * 48.0f;  /* wide depth range: near shells big/bright, far small/dim */
    float bx = aim_norm >= 0.0f ? ((aim_norm - 0.5f) * 26.0f) : ((rndf() - 0.5f) * 26.0f);
    float by = 5.5f + rndf() * 5.5f;
    for (int tr = 0; tr < 10; tr++) {
        float sx, sy, sc;
        if (proj(bx, by, bz, &sx, &sy, &sc) && sy > 14.0f && sy < (int)(CH * 0.40f)) break;
        by -= 1.0f;
        if (by < 1.0f) { by = 7.0f; bz += 2.0f; }
    }
    const float sx0 = bx * 0.45f, sy0 = -3.2f, sz0 = bz * 0.9f;
    s->x = sx0; s->y = sy0; s->z = sz0;
    s->vx = (bx - sx0) / s->burst_at;
    s->vy = (by - sy0) / s->burst_at;
    s->vz = (bz - sz0) / s->burst_at;
    s->hue0 = (int)(rng_u() % N_PAL);
    s->hue1 = (s->hue0 + 1 + (int)(rng_u() % (N_PAL - 1))) % N_PAL;
    const uint32_t h = rng_u() % 6;
    s->kind = (uint8_t)(h == 0 ? 2 : (h < 3 ? 1 : 0));   /* 0 peony, 1 willow, 2 ring */
}

static void explode(shell_t *s)
{
    s->state = 1; s->age = 0.0f;
    const int n = MAX_SPK;
    s->n = n;
    /* tilted ring basis: normal n, unit tangents t1 (perp to n) and t2 = n x t1 */
    float nx = rndf() * 2.0f - 1.0f, ny = rndf() * 2.0f - 1.0f, nz = rndf() * 2.0f - 1.0f;
    const float nl = sqrtf(nx*nx + ny*ny + nz*nz) + 1e-5f;
    nx /= nl; ny /= nl; nz /= nl;
    /* t1 = normalize(cross(n, up=(0,1,0))) = (-nz, 0, nx) */
    float t1x = -nz, t1z = nx;
    const float tl = sqrtf(t1x*t1x + t1z*t1z) + 1e-5f;
    t1x /= tl; t1z /= tl;
    /* t2 = cross(n, t1) */
    const float v2x = ny * t1z, v2y = nz * t1x - nx * t1z, v2z = -ny * t1x;

    for (int i = 0; i < n; i++) {
        spark_t *p = &s->sp[i];
        p->age = 0.0f; p->kind = s->kind;
        const int inner = (i % 2 == 1);       /* two-tone concentric shells */
        if (s->kind == 2) {
            const float a = (float)i / (float)n * 6.2831853f;
            const float R = (inner ? 5.4f : 7.8f) * (0.95f + 0.1f * rndf());
            const float ca = cosf(a) * R, sa = sinf(a) * R;
            p->vx = t1x * ca + v2x * sa;
            p->vy = v2y * sa;
            p->vz = t1z * ca + v2z * sa;
            p->life = 2.4f + rndf() * 0.3f;
        } else {
            float ux = rndf()*2-1, uy = rndf()*2-1, uz = rndf()*2-1;
            const float ul = sqrtf(ux*ux + uy*uy + uz*uz) + 1e-5f;
            const float v = (s->kind == 1 ? 4.8f : 7.2f) * (inner ? 0.6f : 1.0f) * (0.88f + 0.24f*rndf());
            p->vx = ux/ul*v; p->vy = uy/ul*v; p->vz = uz/ul*v;
            p->life = (s->kind == 1 ? 2.9f : 2.0f) + rndf() * 0.6f;
        }
        p->x = s->x; p->y = s->y; p->z = s->z;
        const uint8_t *c = PAL[inner ? s->hue1 : s->hue0];
        p->r = c[0]; p->g = c[1]; p->b = c[2];
    }
}

static void draw_background(double t)
{
    /* sky gradient */
    const int hor = (int)g_hor;
    for (int y = 0; y < CH; y++) {
        uint16_t *row = s_canvas + (size_t)y * CW;
        int r, g, b;
        if (y < hor - 10) { r = 2; g = 3; b = 9; }
        else if (y < hor) {
            const int k = y - (hor - 10);
            r = 6 + k * 2; g = 3 + k; b = 14 + k * 3;
        } else { r = 3; g = 4; b = 10; }
        const uint16_t c = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        for (int x = 0; x < CW; x++) row[x] = c;
    }
    /* stars */
    for (int i = 0; i < 60; i++) {
        const float x = ((float)((i * 73) % 97) / 97.0f - 0.5f) * 100.0f;
        const float y = 4.0f + (float)((i * 37) % 45) * 0.5f;
        const float z = 35.0f + (float)(i % 4) * 20.0f;
        float sx, sy, sc;
        if (!proj(x, y, z, &sx, &sy, &sc) || sy >= g_hor - 5) continue;
        const int tw = (int)(35 + 25 * sinf((float)t * 2.2f + i));
        pix_add((int)sx, (int)sy, tw >> 1, tw >> 1, tw);
    }
    /* skyline silhouette with rooftop neon */
    for (int x = 0; x < CW; x++) {
        const int b = ((x * 29) >> 3) % 6;
        const int hgt = 3 + (b * 4) % 10;
        const int top = hor - hgt;
        for (int y = top; y < hor; y++)
            if (y >= 0) s_canvas[(size_t)y * CW + x] = 0x0822;
        if (top >= 0)
            s_canvas[(size_t)top * CW + x] = (x & 2) ? 0xF81F : 0x07FF;
    }
    /* Perspective ground grid computed relative to the camera's forward
     * direction on the ground plane: always in front of the camera under
     * any orbit angle. */
    const float gy = -3.2f;
    /* horizontal forward on ground plane (from camera toward scene) */
    float fhx = g_fx, fhz = g_fz;
    const float fhl = sqrtf(fhx*fhx + fhz*fhz) + 1e-5f;
    fhx /= fhl; fhz /= fhl;
    const float rx = -fhz, rz = fhx;      /* right on ground plane */
    const float zoff = fmodf((float)t * 6.0f, 5.0f);
    /* lateral rays from near camera (d=5) to far (d=70), seg_add clips */
    for (int k = -10; k <= 10; k++) {
        const float off = k * 4.5f;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0, sc;
        proj(g_camx + fhx * 6.0f + rx * off, gy, g_camz + fhz * 6.0f + rz * off, &x0, &y0, &sc);
        proj(g_camx + fhx * 70.0f + rx * off, gy, g_camz + fhz * 70.0f + rz * off, &x1, &y1, &sc);
        seg_add(x0, y0, x1, y1, 4, 22, 34);
    }
    /* scrolling cross lines at camera-relative depths */
    for (int j = 0; j < 18; j++) {
        const float d = 4.0f + j * 5.0f - zoff;
        if (d < 3.0f) continue;
        const float wx = g_camx + fhx * d, wz = g_camz + fhz * d;
        float x0, y0, sc, x1, y1;
        proj(wx + rx * -60.0f, gy, wz + rz * -60.0f, &x0, &y0, &sc);
        proj(wx + rx * 60.0f, gy, wz + rz * 60.0f, &x1, &y1, &sc);
        seg_add(x0, y0, x1, y1, 30, 5, 44);
    }
}

/* ---------------- "Happy New Year" neon sign ---------------- */
typedef struct { char ch; uint8_t row[7]; } glyph5_t;
static const glyph5_t FONT5[] = {
    {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'a', {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F}},
    {'p', {0x00,0x1E,0x11,0x1E,0x10,0x10,0x00}},
    {'y', {0x00,0x11,0x11,0x0F,0x01,0x11,0x0E}},
    {'N', {0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
    {'e', {0x00,0x0E,0x11,0x1F,0x10,0x11,0x0E}},
    {'w', {0x00,0x11,0x11,0x15,0x15,0x1B,0x11}},
    {'r', {0x00,0x16,0x19,0x10,0x10,0x10,0x00}},
    {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
    {' ', {0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
};

static const uint8_t *glyph_row(char c, int r)
{
    for (unsigned i = 0; i < sizeof FONT5 / sizeof FONT5[0]; i++)
        if (FONT5[i].ch == c) return &FONT5[i].row[0];
    return &FONT5[9].row[0];
}

static void draw_neon_line(const char *txt, int top_y, int scale, int r, int g, int b,
                           float k)
{
    int cols = 0;
    for (const char *c = txt; *c; c++) cols += 6;
    cols -= 1;
    const int width = cols * scale;
    const int x0 = (CW - width) / 2;
    /* soft neon halo by offset passes */
    static const int OFF[8][2] = { {1,0},{-1,0},{0,1},{0,-1},{2,0},{-2,0},{0,2},{0,-2} };
    for (int pass = 0; pass < 9; pass++) {
        const int ox = pass ? OFF[pass - 1][0] : 0;
        const int oy = pass ? OFF[pass - 1][1] : 0;
        const float wk = pass ? (pass < 5 ? k * 0.22f : k * 0.10f) : k;
        int ci = 0;
        for (const char *c = txt; *c; c++, ci++) {
            for (int gr = 0; gr < 7; gr++) {
                const uint8_t bits = glyph_row(*c, gr)[gr];
                if (!bits) continue;
                for (int gc = 0; gc < 5; gc++) {
                    if (!((bits >> (4 - gc)) & 1)) continue;
                    const int bx = x0 + (ci * 6 + gc) * scale + ox;
                    const int by = top_y + gr * scale + oy;
                    for (int sy = 0; sy < scale; sy++)
                        for (int sx = 0; sx < scale; sx++)
                            pix_add(bx + sx, by + sy, (int)(r * wk),
                                    (int)(g * wk), (int)(b * wk));
                }
            }
        }
    }
}

/* Choreography (48 s cycle): 0..25 s pure fireworks show; 25..48 s
 * "Happy New Year" neon sign turns on over ~1.2 s with tube flicker and
 * stays while celebratory fireworks continue behind it; last 0.8 s of
 * the cycle fades the sign out for a clean loop. */
static float text_visibility(double t_local, double *phase_t)
{
    const double cyc = fmod(t_local, 48.0);
    if (cyc < 25.0) return 0.0f;
    const double pt = cyc - 25.0;      /* 0..23 s in text phase */
    *phase_t = pt;
    float a = 1.0f;
    if (pt < 1.2) {
        /* neon tube strike: pseudo-random on/off flicker */
        const uint32_t h = (uint32_t)(pt * 45.0);
        uint32_t x = h * 2654435761u; x ^= x >> 15;
        const float on = ((x & 7u) < 3u) ? 0.15f : 1.0f;
        a = on * (0.4f + 0.6f * (float)(pt / 1.2));
    }
    if (pt > 22.2) a *= (float)((23.0 - pt) / 0.8);
    return a;
}

void cyber_draw(uint16_t *unused_fb, double t, double dt, float trigger_x, int trigger)
{
    if (!s_canvas) { if (!cyber_alloc()) return; }
    (void)unused_fb;
    if (dt < 0.004) dt = 0.004;
    if (dt > 0.10) dt = 0.10;
    cam_setup(t);
    draw_background(t);

    double t_text = 0.0;
    const float hny_a = text_visibility(t, &t_text);
    (void)t_text;
    if (t >= s_next_launch) {
        launch_shell(-1.0f);
        if (hny_a == 0.0f && rng_u() % 3 == 0) launch_shell(-1.0f);
        s_next_launch = t + (hny_a > 0.0f ? 0.7 : 0.5) + (double)rndf() * 0.5;
    }
    if (trigger) {
        for (int i = 0; i < 3; i++) launch_shell(trigger_x + (rndf() - 0.5f) * 0.2f);
        s_next_launch = t + 0.9;
    }

    const float drag1 = expf(-1.3f * (float)dt), grav = 2.2f;
    for (int si = 0; si < N_SHELL; si++) {
        shell_t *s = &s_sh[si];
        if (!s->active) continue;
        s->age += (float)dt;
        if (s->state == 0) {
            s->x += s->vx * (float)dt;
            s->y += s->vy * (float)dt;
            s->z += s->vz * (float)dt;
            if (s->age >= s->burst_at) explode(s);
            else {
                const uint8_t *c = PAL[s->hue0];
                for (int k = 0; k < 5; k++) {
                    const float tt = k * 0.03f;
                    float px, py, ps;
                    if (proj(s->x - s->vx * tt, s->y - s->vy * tt, s->z - s->vz * tt, &px, &py, &ps))
                        glow_dot(px, py, ps * 0.7f, c[0], c[1], c[2], 0.75f - k * 0.13f);
                }
            }
            continue;
        }
        /* burst sparks */
        for (int i = 0; i < s->n; i++) {
            spark_t *p = &s->sp[i];
            p->age += (float)dt;
            if (p->age >= p->life) continue;
            p->x += p->vx * (float)dt;
            p->y += p->vy * (float)dt;
            p->z += p->vz * (float)dt;
            p->vx *= drag1; p->vz *= drag1;
            p->vy = p->vy * drag1 - grav * (float)dt;
            const float u = p->age / p->life;
            const float fade = (1.0f - u) * (1.0f - u * 0.4f);
            float sx, sy, sc;
            if (!proj(p->x, p->y, p->z, &sx, &sy, &sc)) continue;
            /* depth cue: near sparks bright/large, far dim (fog) */
            float dk = 30.0f / (p->z > 4.0f ? p->z : 4.0f);
            if (dk > 1.6f) dk = 1.6f;
            if (dk < 0.35f) dk = 0.35f;
            glow_dot(sx, sy, sc, p->r, p->g, p->b, fade * dk);
            if (u < 0.05f)
                pix_add((int)sx, (int)sy, 120, 100, 80);   /* brief hot core tint */
            /* strobe twinkle in the tail of the burn (3D sparkle) */
            const uint32_t tick8 = (uint32_t)(s->age * 24.0f);
            if (u > 0.65f && ((uint32_t)(i * 2654435761u) >> 16) % 6u == (tick8 % 6u)) continue;
            /* curved comet ribbon: 3 back-projected points (drag+gravity) */
            float pts_x[3], pts_y[3];
            int ok = 1;
            const float ts[3] = { 0.0f, 0.05f, 0.11f };
            for (int k = 0; k < 3; k++) {
                const float dtb = ts[k];
                /* back-integrate approximately: pos(t-dt) = pos - v*dt + (0,0.5*g*dt^2,0) */
                const float bx2 = p->x - p->vx * dtb * 0.85f;
                const float by2 = p->y - p->vy * dtb * 0.85f + 1.1f * dtb * dtb;
                const float bz2 = p->z - p->vz * dtb * 0.85f;
                float px, py, psc;
                if (!proj(bx2, by2, bz2, &px, &py, &psc)) { ok = 0; break; }
                pts_x[k] = px; pts_y[k] = py;
            }
            if (ok) {
                for (int k = 0; k < 2; k++) {
                    const float segk = fade * dk * (0.9f - 0.35f * k);
                    seg_add(pts_x[k], pts_y[k], pts_x[k + 1], pts_y[k + 1],
                            (int)(p->r * segk * 0.85f), (int)(p->g * segk * 0.85f),
                            (int)(p->b * segk * 0.85f));
                }
            }
        }
        /* Ground bounce pool: colored light reflected on the floor grid
         * under the burst (perspective-flattened ellipse) */
        if (s->age < 0.9f) {
            const float bk = (1.0f - s->age / 0.9f);
            float gx, gy2, gs;
            if (proj(s->x, -3.2f, s->z, &gx, &gy2, &gs) && gy2 > 0) {
                const uint8_t *c0 = PAL[s->hue0];
                const int rx = (int)(gs * 0.85f), ry = (int)(gs * 0.28f) + 1;
                if (rx < 200) {
                    for (int dy = -ry; dy <= ry; dy++)
                        for (int dx = -rx; dx <= rx; dx++) {
                            const float q = (float)(dx * dx) / (float)(rx * rx + 1) +
                                            (float)(dy * dy) / (float)(ry * ry + 1);
                            if (q > 1.0f) continue;
                            const float w = (1.0f - q) * bk * bk * 0.11f;
                            pix_add((int)gx + dx, (int)gy2 + dy, (int)(c0[0] * w),
                                    (int)(c0[1] * w), (int)(c0[2] * w));
                        }
                }
            }
        }
        /* Brief volumetric burst flash (perspective-sized soft halo) */
        if (s->age < 0.30f) {
            const float fk = (1.0f - s->age / 0.30f);
            float fx, fy, fsc;
            if (proj(s->x, s->y, s->z, &fx, &fy, &fsc)) {
                const uint8_t *c0 = PAL[s->hue0];
                const int rad = (int)(fsc * 0.25f);
                const int r = (int)(c0[0] * fk * 0.20f), g = (int)(c0[1] * fk * 0.20f),
                          b = (int)(c0[2] * fk * 0.20f);
                for (int dy = -rad; dy <= rad; dy++)
                    for (int dx = -rad; dx <= rad; dx++) {
                        const int d2 = dx*dx + dy*dy;
                        if (d2 > rad*rad) continue;
                        const float w = 1.0f - (float)d2 / (float)(rad*rad + 1);
                        pix_add((int)fx + dx, (int)fy + dy, (int)(r*w), (int)(g*w), (int)(b*w));
                    }
            }
        }
        int alive = 0;
        for (int i = 0; i < s->n; i++)
            if (s->sp[i].age < s->sp[i].life) { alive = 1; break; }
        if (!alive) s->active = 0;
    }
    if (hny_a > 0.01f) {
        const float breathe = hny_a * (0.90f + 0.10f * sinf((float)t * 2.6f));
        const int t1 = 14;   /* fixed screen position: rock steady while camera orbits */
        draw_neon_line("Happy", t1, 3, 60, 235, 255, breathe);
        draw_neon_line("New Year", t1 + 27, 3, 255, 70, 210, breathe);
    }
}

/* 2x upscale rows [y, y1e) of the 161x161 scene into caller's strip */
void cyber_blit_strip(uint16_t *strip, int y, int y1e)
{
    if (!s_canvas) return;
    for (int ry = y; ry < y1e; ry++) {
        const uint16_t *srow = s_canvas + (size_t)(ry >> 1) * CW;
        uint16_t *drow = strip + (size_t)(ry - y) * (2 * CW);
        for (int x = 0; x < CW; x++) {
            const uint16_t p = srow[x];
            drow[2 * x] = p;
            drow[2 * x + 1] = p;
        }
    }
}

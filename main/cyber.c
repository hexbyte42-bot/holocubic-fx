#include "cyber.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* 1 = 保留 25..48s 的 Happy New Year 霓虹灯牌；0 = 全程纯烟花 */
#define CYBER_ENABLE_SIGN 1

#define CW 161
#define CH 161
#define MAX_SPK 44      /* 36..44 根干净利落的 3D 射线，避免小屏糊成噪点 */
#define N_SHELL 6       /* 同时活跃 2..3 朵 + 触控齐射余量 */

typedef struct {
    float x, y, z;
    float vx, vy, vz;
    float px, py;       /* 上一帧投影坐标，用于画连续丝滑拖尾 */
    float age, life;
    uint8_t r0, g0, b0; /* 初段饱和主色 */
    uint8_t r1, g1, b1; /* 尾段冷却色 */
    uint8_t has_prev;
    uint8_t inner;      /* 内芯短射线标记 */
} spark_t;

typedef struct {
    int active, state;  /* 0 = 升空火箭, 1 = 绽放 */
    float x, y, z;
    float vx, vy, vz;
    float px, py;
    float rg;           /* 火箭升空重力，使其在爆点附近自然减速至弧顶 */
    float age, burst_at;
    float drag, grav;
    int pal_idx;
    uint8_t kind;       /* 0 = 菊花(主力), 1 = 垂柳, 2 = 3D 倾斜双环 */
    uint8_t has_prev;
    int n;
    spark_t sp[MAX_SPK];
} shell_t;

/* 参考视频风格配色对：初段高饱和色 -> 尾段自然色温漂移 */
typedef struct {
    uint8_t r0, g0, b0;
    uint8_t r1, g1, b1;
} pal_pair_t;

static const pal_pair_t PAL[] = {
    { 65, 245, 255,   35, 215, 145}, /* 冰青 -> 薄荷绿（参考视频招牌色） */
    { 95, 210, 255,   40, 120, 255}, /* 冰蓝 -> 电光蓝 */
    {255, 220, 105,  255, 115,  30}, /* 暖金 -> 琥珀橙 */
    {155, 255, 125,   35, 225, 185}, /* 柠绿 -> 翡翠青 */
    {255, 120, 210,  195,  45, 245}, /* 樱粉 -> 霓虹紫 */
};
#define N_PAL ((int)(sizeof(PAL) / sizeof(PAL[0])))

static char *s_pool;
static shell_t *s_sh;
static uint16_t *s_canvas;
static double s_next_launch;
static uint32_t s_rng = 0x9e3779b9u;
static int s_last_pal = -1;
static int s_low_zone;     /* 1 when sign is up or lighting soon: bloom below sign */

/* 固定 3D 相机参数（镜头不动才能让帧缓冲衰减拖尾保持 razor-sharp 弧线） */
static const float G_FOV = (float)CW * 1.15f;
static const float G_CX  = (float)CW * 0.50f;
static const float G_CY  = (float)CH * 0.52f;

/* Compatibility with main.c wiring (single-pool allocation is enough for
 * persistence rendering: only non-zero pixels are touched). */
void cyber_set_dram_alloc(void *(*fn)(size_t)) { (void)fn; }

int cyber_alloc(void)
{
    if (s_pool) return 1;
    /* shell_t 在前（天然 4 字节对齐），canvas 在后，总计仅 ~66 KB */
    const size_t sh_bytes = (sizeof(shell_t) * N_SHELL + 3u) & ~3u;
    const size_t cv_bytes = sizeof(uint16_t) * CW * CH;
    s_pool = (char *)malloc(sh_bytes + cv_bytes);
    if (!s_pool) return 0;
    s_sh = (shell_t *)(void *)s_pool;
    s_canvas = (uint16_t *)(void *)(s_pool + sh_bytes);
    memset(s_sh, 0, sizeof(shell_t) * N_SHELL);
    memset(s_canvas, 0, cv_bytes);
    return 1;
}

void cyber_free(void)
{
    if (s_pool) free(s_pool);
    s_pool = NULL;
    s_sh = NULL;
    s_canvas = NULL;
}

static uint32_t rng_u(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

static float rndf(void)
{
    return (float)(rng_u() & 0xFFFFFFu) / 16777216.0f;
}

static inline int proj(float x, float y, float z, float *sx, float *sy, float *sc)
{
    if (z < 2.0f) return 0;
    const float s = G_FOV / z;
    *sx = G_CX + x * s;
    *sy = G_CY - y * s;
    *sc = s;
    return 1;
}

/* ---------------- 像素操作（无除法 RGB565） ---------------- */

static inline void pix_add565(int x, int y, int r5, int g6, int b5)
{
    if ((unsigned)x >= CW || (unsigned)y >= CH) return;
    uint16_t *p = &s_canvas[(size_t)y * CW + x];
    const uint16_t q = *p;
    int R = (q >> 11) + r5;        if (R > 31) R = 31;
    int G = ((q >> 5) & 63) + g6;  if (G > 63) G = 63;
    int B = (q & 31) + b5;         if (B > 31) B = 31;
    *p = (uint16_t)((R << 11) | (G << 5) | B);
}


/* 帧缓冲指数衰减：纯黑像素零值跳过，确保所有非零像素严格收敛至 0x0000 */
static void canvas_fade(double dt)
{
    /* 0.0012^(dt)：50fps 时每帧保留 ~87.4%，拖尾丝滑自然且约 0.38s 彻底归黑 */
    int k = (int)(powf(0.045f, (float)dt) * 256.0f);
    if (k < 170) k = 170;
    if (k > 249) k = 249;
    uint16_t *p = s_canvas;
    const int n = CW * CH;
    /* Stochastic rounding: 5/6-bit channels cannot decay smoothly with
     * plain floor(>>8) (a value of 6 dies in ~7 frames regardless of k).
     * Adding a per-pixel pseudo-random 0..255 phase keeps the EXPECTED
     * retention at k/256 down to the last level, so silk trails survive. */
    static uint32_t s_fphase = 0x1234567u;
    s_fphase = s_fphase * 1664525u + 1013904223u;
    uint32_t ph = s_fphase;
    for (int i = 0; i < n; i++) {
        const uint16_t q = p[i];
        if (!q) continue;
        ph = ph * 1664525u + 1013904223u;   /* one LCG step per lit pixel */
        const int d = (int)(ph >> 24);
        const int d2 = (int)((ph >> 16) & 255u);
        const int d3 = (int)((ph >> 8) & 255u);
        const int r = (((q >> 11) & 31) * k + d)  >> 8;
        const int g = (((q >> 5)  & 63) * k + d2) >> 8;
        const int b = (( q        & 31) * k + d3) >> 8;
        p[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}

/* Liang-Barsky 裁剪 + 16.16 定点 DDA 线段绘制 */
static void seg_add565(float x0, float y0, float x1, float y1, int r5, int g6, int b5)
{
    if ((r5 | g6 | b5) == 0) return;
    const float dx = x1 - x0, dy = y1 - y0;
    float u0 = 0.0f, u1 = 1.0f;
    const float p[4] = { -dx, dx, -dy, dy };
    const float q[4] = { x0, CW - 1.0f - x0, y0, CH - 1.0f - y0 };
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0f) {
            if (q[i] < 0.0f) return;
        } else {
            const float u = q[i] / p[i];
            if (p[i] < 0.0f) { if (u > u1) return; if (u > u0) u0 = u; }
            else             { if (u < u0) return; if (u < u1) u1 = u; }
        }
    }
    x0 += u0 * dx; y0 += u0 * dy;
    x1  = x0 + (u1 - u0) * dx;
    y1  = y0 + (u1 - u0) * dy;
    const float ddx = x1 - x0, ddy = y1 - y0;
    const float adx = fabsf(ddx), ady = fabsf(ddy);
    int n = (int)(adx > ady ? adx : ady);
    if (n < 1) {
        pix_add565((int)(x0 + 0.5f), (int)(y0 + 0.5f), r5, g6, b5);
        return;
    }
    if (n > CW + CH) n = CW + CH;
    const int32_t sx = (int32_t)((ddx / (float)n) * 65536.0f);
    const int32_t sy = (int32_t)((ddy / (float)n) * 65536.0f);
    int32_t fx = (int32_t)((x0 + 0.5f) * 65536.0f);
    int32_t fy = (int32_t)((y0 + 0.5f) * 65536.0f);
    for (int i = 0; i <= n; i++) {
        pix_add565(fx >> 16, fy >> 16, r5, g6, b5);
        fx += sx;
        fy += sy;
    }
}

/* 引爆瞬间的亮白核 + 饱和色晕火球（复现参考视频爆发瞬间的张力） */
static void draw_flashball(float sx, float sy, float rad_f,
                           uint8_t cr, uint8_t cg, uint8_t cb, float k)
{
    int rad = (int)rad_f;
    if (rad < 1) rad = 1;
    if (rad > 4) rad = 4;
    const int x0 = (int)(sx + 0.5f), y0 = (int)(sy + 0.5f);
    const float inv_r2 = 1.0f / (float)(rad * rad + 1);
    for (int dy = -rad; dy <= rad; dy++) {
        const int py = y0 + dy;
        if ((unsigned)py >= CH) continue;
        for (int dx = -rad; dx <= rad; dx++) {
            const int px = x0 + dx;
            if ((unsigned)px >= CW) continue;
            const int d2 = dx * dx + dy * dy;
            if (d2 > rad * rad) continue;
            const float w = 1.0f - (float)d2 * inv_r2;
            const float halo = w * w * k;
            const float core = halo * w * w;
            int r = (int)((cr * 0.80f * halo + 120.0f * core));
            int g = (int)((cg * 0.80f * halo + 130.0f * core));
            int b = (int)((cb * 0.80f * halo + 140.0f * core));
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            pix_add565(px, py, r >> 3, g >> 2, b >> 3);
        }
    }
}

/* ---------------- 礼花发射与 3D 球面爆炸 ---------------- */

static int pick_pal(void)
{
    static const int W_TAB[8] = {0, 0, 1, 2, 2, 3, 4, 0};
    int p = W_TAB[rng_u() & 7u];
    if (p == s_last_pal) p = (p + 1 + (int)(rng_u() % (N_PAL - 1))) % N_PAL;
    s_last_pal = p;
    return p;
}

static void launch_shell(float aim_norm)
{
    shell_t *s = NULL;
    for (int i = 0; i < N_SHELL; i++) {
        if (!s_sh[i].active) { s = &s_sh[i]; break; }
    }
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->active = 1;
    s->state = 0;
    s->age = 0.0f;
    s->burst_at = 0.52f + rndf() * 0.28f;

    const uint32_t tier = rng_u() % 100u;
    float bz;
    /* sign phase favours big near/mid blooms so surrounding sky stays rich */
    if (tier < 30u)      bz = 13.5f + rndf() * 2.5f;   /* 近景：大朵铺满半屏 */
    else if (tier < 70u) bz = 20.5f + rndf() * 4.5f;   /* 中景：主力 */
    else                 bz = 31.0f + rndf() * 6.0f;   /* 远景：小而深远 */

    const float ux = aim_norm >= 0.0f
        ? (0.20f + aim_norm * 0.60f)
        : (0.20f + rndf() * 0.60f);
    /* Target burst centre in screen pixels: sign at top spans y=8..116, so
     * from cyc >= 23.5 until it fades, blooms centre at sy ~ 172..208 (full
     * lower-middle sky, clear of text bottom and above prism vignette);
     * pure-fireworks phase keeps the upper-middle sky. */
    /* NOTE: G_CY is in 161x161 CANVAS coords, so target sy_c must be canvas
     * pixels too. Sign spans y=8..116 on the 322 screen (canvas 4..58);
     * blooms centre at canvas y=80..106 => 322 screen y=160..212. */
    const float sy_t = s_low_zone
        ? (80.0f + rndf() * 26.0f)
        : (34.0f + rndf() * 38.0f);
    const float bx = (ux * (float)CW - G_CX) * bz / G_FOV;
    const float by = (G_CY - sy_t) * bz / G_FOV;

    const float sy0 = (float)CH - 6.0f;
    const float y0 = (G_CY - sy0) * bz / G_FOV;
    const float x0 = bx + (rndf() - 0.5f) * 6.5f;
    const float z0 = bz + (rndf() - 0.5f) * 1.5f;

    const float dy = by - y0;
    const float T  = s->burst_at;
    s->x = x0; s->y = y0; s->z = z0;
    s->vx = (bx - x0) / T;
    s->vz = (bz - z0) / T;
    s->vy = 1.6f * dy / T;
    s->rg = 1.2f * dy / (T * T);
    s->pal_idx = pick_pal();

    const uint32_t kh = rng_u() % 10u;
    s->kind = (uint8_t)(kh < 6u ? 0 : (kh < 8u ? 1 : 2));
}

static void explode(shell_t *s)
{
    s->state = 1;
    s->age = 0.0f;
    const pal_pair_t *pal = &PAL[s->pal_idx];

    if (s->kind == 0) {
        s->n = 44; s->drag = 1.45f; s->grav = 5.2f;   /* 菊花：大伞长丝 */
    } else if (s->kind == 1) {
        s->n = 38; s->drag = 1.30f; s->grav = 6.8f;   /* 垂柳：长弧垂落 */
    } else {
        s->n = 42; s->drag = 1.50f; s->grav = 3.8f;   /* 3D 倾斜环 */
    }

    float bsx = 0.0f, bsy = 0.0f, bsc = 1.0f;
    const int has_c = proj(s->x, s->y, s->z, &bsx, &bsy, &bsc);

    float nx = rndf() * 2.0f - 1.0f;
    float ny = rndf() * 2.0f - 1.0f;
    float nz = rndf() * 2.0f - 1.0f;
    const float nl = sqrtf(nx * nx + ny * ny + nz * nz) + 1e-5f;
    nx /= nl; ny /= nl; nz /= nl;
    float t1x, t1y, t1z;
    if (fabsf(ny) > 0.9f) {
        t1x = 1.0f; t1y = 0.0f; t1z = 0.0f;
    } else {
        t1x = -nz; t1y = 0.0f; t1z = nx;
        const float tl = sqrtf(t1x * t1x + t1z * t1z) + 1e-5f;
        t1x /= tl; t1z /= tl;
    }
    const float t2x = ny * t1z - nz * t1y;
    const float t2y = nz * t1x - nx * t1z;
    const float t2z = nx * t1y - ny * t1x;

    const float spin_off = rndf() * 6.2831853f;
    for (int i = 0; i < s->n; i++) {
        spark_t *p = &s->sp[i];
        p->age = 0.0f;
        p->has_prev = (uint8_t)has_c;
        p->px = bsx;
        p->py = bsy;
        p->inner = 0;

        float ux, uy, uz, speed;
        if (s->kind == 2 && i < 28) {
            const float a = spin_off + (float)i * (6.2831853f / 28.0f);
            const float ca = cosf(a), sa = sinf(a);
            ux = t1x * ca + t2x * sa;
            uy = t1y * ca + t2y * sa;
            uz = t1z * ca + t2z * sa;
            speed = 13.2f * (0.94f + 0.12f * rndf());
            p->life = 1.35f + rndf() * 0.25f;
        } else {
            const int m = (s->kind == 2) ? (s->n - 28) : s->n;
            const int idx = (s->kind == 2) ? (i - 28) : i;
            const float fy = 1.0f - (2.0f * ((float)idx + 0.5f) / (float)m);
            const float r_xy = sqrtf(fy * fy < 1.0f ? (1.0f - fy * fy) : 0.0f);
            const float phi = spin_off + (float)idx * 2.3999632f +
                              (rndf() - 0.5f) * 0.22f;
            ux = cosf(phi) * r_xy;
            uy = fy;
            uz = sinf(phi) * r_xy;

            if (s->kind == 2) {
                p->inner = 1;
                speed = 7.2f * (0.85f + 0.30f * rndf());
                p->life = 0.85f + rndf() * 0.25f;
            } else if (s->kind == 1) {
                speed = 11.8f * (0.86f + 0.26f * rndf());
                p->life = 1.70f + rndf() * 0.35f;
            } else {
                p->inner = (uint8_t)((i % 5) == 0);
                speed = (p->inner ? 8.0f : 13.8f) * (0.88f + 0.22f * rndf());
                p->life = (p->inner ? 1.05f : 1.45f) + rndf() * 0.25f;
            }
        }
        p->x = s->x + ux * 0.60f;
        p->y = s->y + uy * 0.60f;
        p->z = s->z + uz * 0.60f;
        p->vx = ux * speed;
        p->vy = uy * speed;
        p->vz = uz * speed;
        p->r0 = pal->r0; p->g0 = pal->g0; p->b0 = pal->b0;
        p->r1 = pal->r1; p->g1 = pal->g1; p->b1 = pal->b1;
    }
}

void cyber_reset(double t0)
{
    if (!cyber_alloc()) return;
    memset(s_sh, 0, sizeof(shell_t) * N_SHELL);
    memset(s_canvas, 0, sizeof(uint16_t) * CW * CH);
    s_rng = 0x9e3779b9u ^ (uint32_t)(t0 * 1000.0);
    s_last_pal = -1;
    launch_shell(0.35f);
    launch_shell(0.68f);
    s_next_launch = t0 + 0.85;
}

#if CYBER_ENABLE_SIGN
#include "cyber_sign_data.h"
static int s_sign_vis;   /* 0..256, updated in cyber_draw for blit_strip */

static float text_visibility(double t_local)
{
    const double cyc = fmod(t_local, 48.0);
    if (cyc < 25.0) return 0.0f;
    const double pt = cyc - 25.0;
    float a = 1.0f;
    if (pt < 1.2) {
        const uint32_t h = (uint32_t)(pt * 45.0);
        uint32_t x = h * 2654435761u; x ^= x >> 15;
        a = (((x & 7u) < 3u) ? 0.15f : 1.0f) * (0.4f + 0.6f * (float)(pt / 1.2));
    }
    if (pt > 22.2) a *= (float)((23.0 - pt) / 0.8);
    return a;
}
#endif

/* ---------------- 主帧渲染 ---------------- */

void cyber_draw(uint16_t *unused_fb, double t, double dt, float trigger_x, int trigger)
{
    if (!s_canvas) { if (!cyber_alloc()) return; }
    (void)unused_fb;
    if (dt < 0.004) dt = 0.004;
    if (dt > 0.08)  dt = 0.08;

    canvas_fade(dt);

    {
        const double cyc = fmod(t, 48.0);
#if CYBER_ENABLE_SIGN
        s_low_zone = (cyc >= 23.5 && cyc < 47.4);
#else
        s_low_zone = 0;
#endif
    }
    {
        int active_cnt = 0, burst_cnt = 0;
        for (int i = 0; i < N_SHELL; i++) {
            if (!s_sh[i].active) continue;
            active_cnt++;
            if (s_sh[i].state == 1) burst_cnt++;
        }
        /* anti-gap: no bloom on screen and fewer than 2 active -> launch soon */
        if (burst_cnt == 0 && active_cnt < 2 && s_next_launch > t + 0.25)
            s_next_launch = t + 0.25;
        if (t >= s_next_launch) {
            const int cap = s_low_zone ? 4 : 3;
            if (active_cnt < cap) {
                launch_shell(-1.0f);
                if (active_cnt == 0 && (rng_u() & 3u) == 0u) launch_shell(-1.0f);
            }
            s_next_launch = t + (s_low_zone ? (0.40 + (double)rndf() * 0.34)
                                            : (0.48 + (double)rndf() * 0.42));
        }
    }
    if (trigger) {
        for (int i = 0; i < 3; i++) {
            float ax = trigger_x + (rndf() - 0.5f) * 0.24f;
            if (ax < 0.0f) ax = 0.0f;
            if (ax > 1.0f) ax = 1.0f;
            launch_shell(ax);
        }
        s_next_launch = t + 1.0;
    }

    for (int si = 0; si < N_SHELL; si++) {
        shell_t *s = &s_sh[si];
        if (!s->active) continue;
        s->age += (float)dt;

        if (s->state == 0) {
            s->x  += (s->vx + sinf(s->age * 24.0f + (float)si) * 0.55f) * (float)dt;
            s->y  += s->vy * (float)dt;
            s->z  += s->vz * (float)dt;
            s->vy -= s->rg * (float)dt;
            float sx, sy, sc;
            if (proj(s->x, s->y, s->z, &sx, &sy, &sc)) {
                if (s->has_prev) {
                    seg_add565(s->px, s->py, sx, sy, 18, 26, 7);   /* warm dim gold */
                }
                pix_add565((int)(sx + 0.5f), (int)(sy + 0.5f), 26, 44, 14);
                s->px = sx; s->py = sy; s->has_prev = 1;
            }
            if (s->age >= s->burst_at) explode(s);
            continue;
        }

        if (s->age < 0.07f) {
            float fx, fy, fsc;
            if (proj(s->x, s->y, s->z, &fx, &fy, &fsc)) {
                const float fk = 1.0f - s->age / 0.07f;
                const pal_pair_t *pal = &PAL[s->pal_idx];
                draw_flashball(fx, fy, fsc * 0.22f, pal->r0, pal->g0, pal->b0, fk * 0.45f);
            }
        }

        const float drag_k = expf(-s->drag * (float)dt);
        const float g_dt   = s->grav * (float)dt;
        int alive = 0;
        for (int i = 0; i < s->n; i++) {
            spark_t *p = &s->sp[i];
            p->age += (float)dt;
            if (p->age >= p->life) continue;
            alive = 1;

            p->x += p->vx * (float)dt;
            p->y += p->vy * (float)dt;
            p->z += p->vz * (float)dt;
            p->vx *= drag_k;
            p->vz *= drag_k;
            p->vy  = p->vy * drag_k - g_dt;

            float sx, sy, sc;
            if (!proj(p->x, p->y, p->z, &sx, &sy, &sc)) {
                p->has_prev = 0;
                continue;
            }

            const float u = p->age / p->life;
            float dk = 25.0f / (p->z > 8.0f ? p->z : 8.0f);
            if (dk > 1.25f) dk = 1.25f;
            if (dk < 0.42f) dk = 0.42f;

            float rise = p->age < 0.07f ? (p->age / 0.07f) : 1.0f;
            float env = (1.0f - u);
            env = env * (0.45f + 0.55f * env) * (0.35f + 0.65f * rise);
            const float k = env * dk;

            const float r = ((float)p->r0 + ((float)p->r1 - (float)p->r0) * u) * k;
            const float g = ((float)p->g0 + ((float)p->g1 - (float)p->g0) * u) * k;
            const float b = ((float)p->b0 + ((float)p->b1 - (float)p->b0) * u) * k;

            if (p->has_prev) {
                seg_add565(p->px, p->py, sx, sy,
                           (int)(r * 0.95f) >> 3,
                           (int)(g * 0.95f) >> 2,
                           (int)(b * 0.95f) >> 3);
            }

            const int ix = (int)(sx + 0.5f), iy = (int)(sy + 0.5f);
            const int twinkle_off = (u > 0.65f) &&
                ((((uint32_t)(i * 2654435761u) >> 18) + (uint32_t)(p->age * 22.0f)) % 3u == 0u);
            if (!twinkle_off) {
                const float wh = (u < 0.50f) ? ((1.0f - u * 2.0f) * dk * 0.85f) : 0.0f;
                int hr = (int)(r + 175.0f * wh); if (hr > 255) hr = 255;
                int hg = (int)(g + 185.0f * wh); if (hg > 255) hg = 255;
                int hb = (int)(b + 195.0f * wh); if (hb > 255) hb = 255;
                pix_add565(ix, iy, hr >> 3, hg >> 2, hb >> 3);
                if (sc > 7.8f && u < 0.55f) {
                    const int sr = (int)(r * 0.35f) >> 3;
                    const int sg = (int)(g * 0.35f) >> 2;
                    const int sb = (int)(b * 0.35f) >> 3;
                    pix_add565(ix + 1, iy, sr, sg, sb);
                    pix_add565(ix - 1, iy, sr, sg, sb);
                    pix_add565(ix, iy + 1, sr, sg, sb);
                    pix_add565(ix, iy - 1, sr, sg, sb);
                }
            }

            p->px = sx;
            p->py = sy;
            p->has_prev = 1;
        }
        if (!alive) s->active = 0;
    }

#if CYBER_ENABLE_SIGN
    const float hny_a = text_visibility(t);
    if (hny_a > 0.01f) {
        const float breathe = hny_a * (0.90f + 0.10f * sinf((float)t * 2.6f));
        int v = (int)(breathe * 256.0f);
        s_sign_vis = v > 256 ? 256 : v;
    } else {
        s_sign_vis = 0;
    }
#endif
}

#if CYBER_ENABLE_SIGN
/* Composite 4-bit alpha neon plane in 565 space (Screen blend so fireworks
 * behind never wash out); be_swap converts for direct QSPI strip. */
static void blit_sign_plane(uint16_t *strip, int y, int y1e,
                            int oy, int w, int h, const uint8_t *alpha4,
                            int r, int g, int b, int vis, int be_swap)
{
    const int ry0 = oy > y ? oy : y;
    const int ry1 = (oy + h) < y1e ? (oy + h) : y1e;
    if (ry0 >= ry1) return;

    const int W = 2 * CW;                    /* 322 */
    const int ox = (W - w) / 2;
    const int stride = (w + 1) >> 1;

    for (int ry = ry0; ry < ry1; ry++) {
        const uint8_t *srow = alpha4 + (size_t)(ry - oy) * stride;
        uint16_t *drow = strip + (size_t)(ry - y) * W;
        for (int x = 0; x < w; x++) {
            const int px = ox + x;
            if ((unsigned)px >= (unsigned)W) continue;
            const int nib = (x & 1) ? (srow[x >> 1] & 0x0F)
                                    : (srow[x >> 1] >> 4);
            if (!nib) continue;

            const int a = (nib * 17 * vis) >> 8;
            const int wh = (nib >= 12) ? (((nib - 11) * 18 * vis) >> 8) : 0;
            int cr = ((r * a) >> 8) + wh; if (cr > 224) cr = 224;
            int cg = ((g * a) >> 8) + wh; if (cg > 224) cg = 224;
            int cb = ((b * a) >> 8) + wh; if (cb > 224) cb = 224;

            const int r5 = cr >> 3, g6 = cg >> 2, b5 = cb >> 3;
            uint16_t q = drow[px];
            if (be_swap) q = (uint16_t)(((q & 0x00ffu) << 8) | (q >> 8));
            int oR, oG, oB;
            if (!q) {
                oR = r5; oG = g6; oB = b5;
            } else {
                const int R = (q >> 11) & 31;
                const int G = (q >> 5)  & 63;
                const int B =  q        & 31;
                oR = R + r5 - ((R * r5) >> 5); if (oR > 31) oR = 31;
                oG = G + g6 - ((G * g6) >> 6); if (oG > 63) oG = 63;
                oB = B + b5 - ((B * b5) >> 5); if (oB > 31) oB = 31;
            }
            uint16_t out = (uint16_t)((oR << 11) | (oG << 5) | oB);
            if (be_swap) out = (uint16_t)(((out & 0x00ffu) << 8) | (out >> 8));
            drow[px] = out;
        }
    }
}
#endif

/* 32-bit 成对 2x 放大至调用方 DMA 条带；cyber_blit_strip_ex 支持直接输出 QSPI 大端字节序 */
void cyber_blit_strip_ex(uint16_t *strip, int y, int y1e, int be_swap)
{
    if (!s_canvas) return;
    for (int ry = y; ry < y1e; ry++) {
        const uint16_t *srow = s_canvas + (size_t)(ry >> 1) * CW;
        uint32_t *d32 = (uint32_t *)(void *)(strip + (size_t)(ry - y) * (2 * CW));
        if (be_swap) {
            for (int x = 0; x < CW; x++) {
                const uint16_t q = srow[x];
                const uint32_t p = (uint32_t)(((q & 0x00ffu) << 8) | (q >> 8));
                d32[x] = p | (p << 16);
            }
        } else {
            for (int x = 0; x < CW; x++) {
                const uint32_t p = srow[x];
                d32[x] = p | (p << 16);
            }
        }
    }
#if CYBER_ENABLE_SIGN
    if (s_sign_vis > 0) {
        /* Native 322x322 baked ChenYuluoyan sign in upper-middle safe zone */
        const int y1 = 8;
        const int y2 = y1 + CYBER_SIGN1_H + 4;   /* sign spans y=8..116 (top third) */
        /* 2027 warm gold; 新年快樂 ice cyan */
        blit_sign_plane(strip, y, y1e, y1, CYBER_SIGN1_W, CYBER_SIGN1_H,
                        CYBER_SIGN1_ALPHA, 255, 192, 72, s_sign_vis, be_swap);
        blit_sign_plane(strip, y, y1e, y2, CYBER_SIGN2_W, CYBER_SIGN2_H,
                        CYBER_SIGN2_ALPHA, 72, 235, 255, s_sign_vis, be_swap);
    }
#endif
}

void cyber_blit_strip(uint16_t *strip, int y, int y1e)
{
    cyber_blit_strip_ex(strip, y, y1e, 0);
}

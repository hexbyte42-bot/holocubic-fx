/* Host preview harness for the Super 8 engine.
 *
 * Compiles main/super8.c unchanged and drives it with the baked deck,
 * writing one PPM per frame. The contact sheet and the preview video
 * are then produced from these by ffmpeg/PIL, so what is verified on
 * the host is exactly the code the firmware runs.
 *
 *   cc -O2 -I main super8_preview.c ../main/super8.c -lm -o super8_preview
 *   ./super8_preview OUT_DIR FPS T_START T_END [W H]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "super8.h"
#include "lyric_data.h"

static super8_card_t cards[LYRIC_CARD_COUNT];

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s OUT FPS T0 T1 [W H]\n", argv[0]);
        return 2;
    }
    const char *out = argv[1];
    double fps = atof(argv[2]);
    double t0 = atof(argv[3]);
    double t1 = atof(argv[4]);
    int W = argc > 6 ? atoi(argv[6]) : 322;
    int H = argc > 6 ? atoi(argv[5]) : 322;

    for (int i = 0; i < LYRIC_CARD_COUNT; i++) {
        cards[i] = (super8_card_t){
            .start = LYRIC_CARDS[i].start,
            .end = LYRIC_CARDS[i].end,
            .kind = LYRIC_CARDS[i].kind,
            .color = LYRIC_CARDS[i].color,
            .layout = LYRIC_CARDS[i].layout,
            .rows = LYRIC_CARDS[i].rows,
            .block_h = LYRIC_CARDS[i].block_h,
            .w = {LYRIC_CARDS[i].w[0], LYRIC_CARDS[i].w[1]},
            .h = {LYRIC_CARDS[i].h[0], LYRIC_CARDS[i].h[1]},
            .dy = {LYRIC_CARDS[i].dy[0], LYRIC_CARDS[i].dy[1]},
            .alpha = {LYRIC_CARDS[i].alpha[0], LYRIC_CARDS[i].alpha[1]},
            .sub_w = LYRIC_CARDS[i].sub_w,
            .sub_h = LYRIC_CARDS[i].sub_h,
            .sub_dy = LYRIC_CARDS[i].sub_dy,
            .sub_alpha = LYRIC_CARDS[i].sub_alpha,
        };
    }
    super8_deck_t deck = { .cards = cards, .count = LYRIC_CARD_COUNT,
                           .duration = LYRIC_DURATION_SEC,
                           .cover = LYRIC_COVER,
                           .cover_w = LYRIC_COVER_W,
                           .cover_h = LYRIC_COVER_H };
    super8_cfg_t cfg;
    super8_defaults(&cfg);

    uint16_t *fb = malloc((size_t)W * H * 2);
    uint8_t *rgb = malloc((size_t)W * H * 3);
    if (!fb || !rgb) return 1;

    long n = 0;
    for (double t = t0; t < t1; t += 1.0 / fps, n++) {
        /* Frame index must track media time the way the device does
         * (vsync counter at the 24 fps cap), or every frame-phased
         * effect -- grain, scratches, dust, flicker -- renders at a
         * different phase than it will on hardware. */
        super8_frame(fb, W, H, &cfg, &deck, t, (uint32_t)(t * 24.0));
        for (int i = 0; i < W * H; i++) {
            int r = (fb[i] >> 11) << 3, g = ((fb[i] >> 5) & 63) << 2,
                b = (fb[i] & 31) << 3;
            rgb[i * 3] = (uint8_t)r;
            rgb[i * 3 + 1] = (uint8_t)g;
            rgb[i * 3 + 2] = (uint8_t)b;
        }
        char path[512];
        snprintf(path, sizeof path, "%s/f%05ld.ppm", out, n);
        FILE *f = fopen(path, "wb");
        if (!f) { perror(path); return 1; }
        fprintf(f, "P6\n%d %d\n255\n", W, H);
        fwrite(rgb, 1, (size_t)W * H * 3, f);
        fclose(f);
    }
    fprintf(stderr, "wrote %ld frames %dx%d @%.0f fps, t=%.2f..%.2f\n",
            n, W, H, fps, t0, t1);
    free(fb);
    free(rgb);
    return 0;
}

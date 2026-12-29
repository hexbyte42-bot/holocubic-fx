/* Super 8 film holographic lyric engine.
 *
 * Three-stage state machine over one song timeline:
 *   A INTRO_VINYL  [0, first line)          black, rotating record, titles
 *   B LYRIC_FILM   [first line, dur-OUTRO)  Super 8 gate: leak, burn,
 *                                           scratches, grain, gate weave,
 *                                           chunked lyric reveal
 *   C OUTRO_DVD    [dur-OUTRO, dur)         0.4 s VHS tear, then snow and
 *                                           a bouncing DVD logo
 *
 * Deliberately free of ESP-IDF includes: the same translation unit is
 * compiled by the firmware and by tools/super8_preview.c on the host, so
 * the contact sheet and preview video come from the code the device
 * runs. Everything is a pure function of (t, frame) -- no cross-frame
 * state -- so host and device agree and previews are reproducible.
 *
 * Frame rate target is 18-24: retro film does not want 60, and the
 * device cannot afford it. The caller paces; this file never sleeps.
 */
#pragma once
#include <stddef.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Seconds of stage C at the end of the timeline. The deck's end-title
 * card ends where this begins; tools/lyric_cards.py mirrors the value. */
#define SUPER8_OUTRO_SEC 4.0

typedef struct {
    int show_progress_bar; /* 0: reference has none; 1 draws it */
    int show_subtitle;     /* 1: English sub-line under the lyric */
    int right_leak;        /* 0..255 sprocket leak band strength */
    int corner_burn;       /* 0..255 lower-left film burn strength */
    int scratch_strength;  /* 0..255 vertical scratches + dust */
    int grain;             /* 0..255 film grain amplitude */
    int vinyl_body;        /* 0 dark #161618 per spec, 1 brushed silver */
    int strip_tilt;        /* 0..255 how far it may lean (shear) */
    int film_strip_dark_ratio;    /* % of time the strip is dark-idle */
    int film_strip_x_drift_range; /* % of W the strip may drift in from
                                   * the rim: [0.80W, 0.98W] at 18 */
    int text_emulsion_unevenness; /* % dip of the uneven-emulsion mask */
    int dark_dust_over_text_prob; /* % chance of dark dust per frame */
    int scratch_over_text_opacity;/* % core alpha of bright scratches */
} super8_cfg_t;

typedef struct {
    float start, end;
    uint8_t kind;             /* 0 lyric chunk, 1 intro, 2 end title */
    uint8_t color;            /* 0 ivory, 1 amber accent, 2 warm pink */
    uint8_t layout;           /* 1 centred single row, 2 two pinned slots */
    uint8_t rows;             /* how many of the layout's rows this step shows */
    uint16_t block_h;         /* full layout height, so a partial step
                               * anchors exactly where the complete one
                               * will: row 0 must not jump when row 1
                               * arrives */
    uint16_t w[2], h[2];
    int16_t dy[2];            /* row slot offsets from the anchor */
    const uint8_t *alpha[2];  /* 4-bit, high nibble first */
    uint16_t sub_w, sub_h;    /* 0 = no sub-line */
    int16_t sub_dy;
    const uint8_t *sub_alpha;
} super8_card_t;

typedef struct {
    const super8_card_t *cards;
    int count;
    float duration;
    /* Album cover (RGB565, square) for the vinyl label; cover_w == 0
     * falls back to the flat label. */
    const uint16_t *cover;
    uint16_t cover_w, cover_h;
} super8_deck_t;

void super8_defaults(super8_cfg_t *cfg);

/* Per-layer cost of the last averaging window, in microseconds. The
 * device log's "37 ms render" is one number for six very different
 * loops (base fill, leak upscale, burn upscale, scratches, text blit,
 * vinyl/DVD); two rounds of reasoning about which one dominates have
 * now been wrong twice, so the engine measures itself instead.
 * super8_set_clock() injects a microsecond source (esp_timer on
 * device); without it the slots stay zero and the cost is one branch
 * per layer. super8_profile() returns window averages and resets. */
typedef struct {
    uint32_t base_us, leak_us, burn_us, scratch_us, text_us, stage_us;
    uint32_t post_us;             /* unified flicker+grain post pass */
    uint32_t olev_us, odust_us, osweep_us;   /* real-footage overlays */
    uint32_t frames;
} super8_profile_t;

void super8_set_clock(uint32_t (*now_us)(void));
/* Optional big-block allocator (PSRAM on device). The baked overlay
 * frames live in flash; streaming them per pixel thrashes the flash
 * cache, so the engine stages the active frame of each layer into a
 * buffer from this allocator. NULL (host) reads flash directly. */
void super8_set_big_malloc(void *(*fn)(size_t));
int super8_quiet(const super8_deck_t *deck, double t);
super8_profile_t super8_profile(void);

/* Render one RGB565 frame of W*H pixels. t is the song position in
 * seconds (wrapped by the caller), frame a monotonically increasing
 * index that seeds the per-frame randomness. */
void super8_frame(uint16_t *fb, int W, int H, const super8_cfg_t *cfg,
                  const super8_deck_t *deck, double t, uint32_t frame);

/* Render only rows [y0, y1) of the same frame into a buffer whose row 0
 * is y0. Lets the caller keep the framebuffer in internal RAM one strip
 * at a time: on ESP32-S3 a PSRAM-resident framebuffer costs ~130 cycles
 * per pixel written, which the profile showed was the whole render
 * budget. super8_frame is this over [0, H). */
void super8_frame_range(uint16_t *fb, int W, int H, int y0, int y1,
                        const super8_cfg_t *cfg, const super8_deck_t *deck,
                        double t, uint32_t frame);

#ifdef __cplusplus
}
#endif

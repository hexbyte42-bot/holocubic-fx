/* Lyric hologram mode: phrase cards in the prism cube.
 *
 * Visual language follows the reference device (Raspduino Uno's
 * ESP32 hologram lyric display): pure black field, warm amber
 * film-strip sprocket borders scrolling on both sides, one large
 * phrase at a time alternating bold sans / serif, slow fade+wipe
 * in, black gap between phrases, vinyl-record title intro and a
 * title end card. On top of that, the ground plane carries
 * twinkling pavement light dots -- the street lights of the song's
 * title image -- brighter on the cards that name them.
 *
 * Text is baked offline (tools/make_lyric_data.py) as 4-bit alpha
 * bitmaps; here each card is tinted and composited with a
 * left-to-right reveal wipe plus a small upward drift, so phrases
 * feel written into the cube rather than cut in.
 */
#include "lyric.h"

#include <math.h>
#include <string.h>

#include "fx.h"
#include "lyric_data.h"

float lyric_duration(void)
{
    return LYRIC_DURATION_SEC;
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Blend src colour over fb pixel with alpha 0..255. */
static void blend_px(uint16_t *fb, int x, int y, int r, int g, int b, int a)
{
    if ((unsigned)x >= WIN_W || (unsigned)y >= WIN_H || a <= 0) {
        return;
    }
    uint16_t *p = &fb[y * WIN_W + x];
    int pr = (*p >> 11) << 3, pg = ((*p >> 5) & 0x3F) << 2, pb = (*p & 0x1F) << 3;
    pr += (r - pr) * a / 255;
    pg += (g - pg) * a / 255;
    pb += (b - pb) * a / 255;
    *p = fx_rgb565(pr, pg, pb);
}

static void fill_rect(uint16_t *fb, int x0, int y0, int w, int h, uint16_t c)
{
    for (int y = y0; y < y0 + h; y++) {
        if ((unsigned)y >= WIN_H) continue;
        uint16_t *row = fb + (size_t)y * WIN_W;
        for (int x = x0; x < x0 + w; x++) {
            if ((unsigned)x < WIN_W) row[x] = c;
        }
    }
}

/* Amber film-strip borders with scrolling sprocket holes. */
static void draw_film_borders(uint16_t *fb, double t)
{
    const uint16_t strip = fx_rgb565(58, 26, 4);
    const uint16_t edge = fx_rgb565(150, 74, 10);
    const int bw = 22;
    fill_rect(fb, 0, 0, bw, WIN_H, strip);
    fill_rect(fb, WIN_W - bw, 0, bw, WIN_H, strip);
    fill_rect(fb, bw - 2, 0, 2, WIN_H, edge);
    fill_rect(fb, WIN_W - bw, 0, 2, WIN_H, edge);

    const int hole_w = 11, hole_h = 16, pitch = 34;
    int off = (int)(t * 16.0) % pitch;
    for (int y = -pitch + off; y < WIN_H; y += pitch) {
        /* sprocket hole: black rounded-ish rect with amber rim */
        fill_rect(fb, 5, y, hole_w, hole_h, fx_rgb565(0, 0, 0));
        fill_rect(fb, WIN_W - 5 - hole_w, y, hole_w, hole_h, fx_rgb565(0, 0, 0));
        fill_rect(fb, 5, y, hole_w, 2, edge);
        fill_rect(fb, WIN_W - 5 - hole_w, y, hole_w, 2, edge);
    }
}

/* Twinkling pavement light dots on a perspective ground plane. */
static void draw_ground_dots(uint16_t *fb, double t, int intensity)
{
    if (intensity <= 0) {
        return;
    }
    uint32_t s = 0x5EED1234u;
    for (int i = 0; i < 90; i++) {
        s = s * 1664525u + 1013904223u;
        int rx = (s >> 8) % 1000;
        s = s * 1664525u + 1013904223u;
        int ry = (s >> 8) % 1000;
        s = s * 1664525u + 1013904223u;
        int phase = (s >> 8) % 1024;
        /* depth 0 (far) .. 1 (near): rows bunch toward the horizon */
        float depth = ry / 1000.0f;
        /* Band and spread are ratios of the window, not absolute pixels:
         * the 368x380 design put the band at 300..352 of 380, which is
         * off the bottom of a 322 px prism window and would drop every
         * dot. Max y = 0.926 * WIN_H, still clear of the progress line
         * at WIN_H - 14. Keep in step with pocket/app.tsx. */
        int y = (int)(WIN_H * 0.789f + depth * depth * (WIN_H * 0.137f));
        int spread = (int)(WIN_W * (0.245f + depth * 0.408f));
        int x = WIN_W / 2 + (rx - 500) * spread / 500;
        int tw = fx_sin(phase + (int)(t * 140.0)) ; /* -32767..32767 */
        int a = 70 + (tw + 32767) * 185 / 65534;
        a = a * intensity / 3;
        /* unified soft bokeh: bright core, faint halo ring */
        int rad = depth > 0.75f ? 2 : 1;
        for (int dy = -rad - 1; dy <= rad + 1; dy++) {
            for (int dx = -rad - 1; dx <= rad + 1; dx++) {
                int d2 = dx * dx + dy * dy;
                if (d2 <= rad * rad + 1) {
                    blend_px(fb, x + dx, y + dy, 255, 196, 96, a);
                } else if (d2 <= (rad + 1) * (rad + 1) + 1) {
                    blend_px(fb, x + dx, y + dy, 255, 196, 96, a / 3);
                }
            }
        }
    }
}

/* Spinning vinyl for the intro card. */
static void draw_vinyl(uint16_t *fb, double t, int cx, int cy, int r)
{
    for (int y = cy - r; y <= cy + r; y++) {
        for (int x = cx - r; x <= cx + r; x++) {
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r * r) continue;
            float d = sqrtf((float)d2);
            if (d < r * 0.34f) {
                /* Flat amber label: the native fallback has no image
                 * asset to put on it, unlike the PocketJS vinyl.png
                 * which carries the album art. */
                blend_px(fb, x, y, 214, 128, 28, 255);
            } else {
                /* Grooves on a brushed-silver body, as on the reference
                 * device: light metal with fine dark rings, plus one
                 * rotating highlight. */
                int ring = ((int)d & 3) == 0 ? 118 : 152;
                float ang = atan2f((float)dy, (float)dx);
                float rot = fmodf((float)t * 2.4f, 6.28318f);
                float da = fabsf(fmodf(ang - rot + 9.42478f, 6.28318f) - 3.14159f);
                int hi = da < 0.35f ? (int)((0.35f - da) * 160.0f) : 0;
                int v = ring + hi;
                blend_px(fb, x, y, v, v, v + 4, 255);
            }
            if (d < 4.0f) {
                blend_px(fb, x, y, 0, 0, 0, 255);
            }
        }
    }
}

static const int CARD_RGB[3][3] = {
    {245, 239, 226}, /* warm ivory #F5EFE2 */
    {255, 176, 64},  /* amber */
    {255, 183, 178}, /* warm pink */
};

static void draw_card(uint16_t *fb, const lyric_card_t *card, float local,
                      float span, double t)
{
    /* Envelope: 0.9 s fade/slide in, hold, 0.9 s fade out into the
     * black gap before the next phrase. */
    float fade_in = clampf(local / 0.9f, 0.0f, 1.0f);
    float fade_out = clampf((span - local) / 0.9f, 0.0f, 1.0f);
    float env = fade_in < fade_out ? fade_in : fade_out;
    if (env <= 0.0f) {
        return;
    }
    /* Reveal wipe sweeps the card width over the first 45% of its
     * span (capped), with a soft 36 px edge. */
    float wipe_span = span * 0.45f;
    if (wipe_span > 3.2f) wipe_span = 3.2f;
    float wipe_x = (local / wipe_span) * (card->w + 36.0f);

    int drift = (int)((1.0f - fade_in) * 14.0f);
    int x0 = (WIN_W - card->w) / 2;
    int y0 = (WIN_H - card->h) / 2 + 2 + drift;
    if (card->kind == 1) {
        /* intro: vinyl above, title below. Both are ratios of WIN_H
         * (112/380 and 212/380 in the 368x380 design) so the pairing
         * survives a prism-window change. */
        draw_vinyl(fb, t, WIN_W / 2, (int)(WIN_H * 0.295f),
                   (int)(WIN_H * 0.221f));
        y0 = (int)(WIN_H * 0.558f) + drift;
    }

    const int *rgb = CARD_RGB[card->color % 3];
    for (int y = 0; y < card->h; y++) {
        const uint8_t *row = card->alpha + (size_t)y * ((card->w + 1) / 2);
        for (int x = 0; x < card->w; x++) {
            uint8_t nib = (x & 1) ? (row[x >> 1] & 0x0F) : (row[x >> 1] >> 4);
            if (!nib) continue;
            float wipe = clampf((wipe_x - x) / 36.0f, 0.0f, 1.0f);
            int a = (int)(nib * 17 * env * wipe);
            blend_px(fb, x0 + x, y0 + y, rgb[0], rgb[1], rgb[2], a);
        }
    }
    /* sub-line: warm grey #9E9384, same wipe/envelope */
    if (card->sub_alpha) {
        for (int y = 0; y < card->sub_h; y++) {
            const uint8_t *row =
                card->sub_alpha + (size_t)y * ((card->sub_w + 1) / 2);
            for (int x = 0; x < card->sub_w; x++) {
                uint8_t nib = (x & 1) ? (row[x >> 1] & 0x0F)
                                      : (row[x >> 1] >> 4);
                if (!nib) continue;
                float wipe = clampf((wipe_x - (x + card->sub_dx)) / 36.0f,
                                    0.0f, 1.0f);
                int a = (int)(nib * 17 * env * wipe * 0.85f);
                blend_px(fb, x0 + card->sub_dx + x, y0 + card->sub_dy + y,
                         158, 147, 132, a);
            }
        }
    }
}

void lyric_draw(uint16_t *fb, double t_sec)
{
    double t = fmod(t_sec, (double)LYRIC_DURATION_SEC);
    if (t < 0) t += LYRIC_DURATION_SEC;

    fx_clear(fb);
    draw_film_borders(fb, t);

    const lyric_card_t *cur = NULL;
    for (int i = 0; i < LYRIC_CARD_COUNT; i++) {
        if (t >= LYRIC_CARDS[i].start && t < LYRIC_CARDS[i].end) {
            cur = &LYRIC_CARDS[i];
            break;
        }
    }
    if (cur) {
        draw_ground_dots(fb, t, cur->sparkle);
        draw_card(fb, cur, (float)(t - cur->start),
                  cur->end - cur->start, t);
    }

    /* Thin amber progress line, bottom centre. Width is a ratio of the
     * window (132/368 in the 368x380 design). */
    const int pw = (int)(WIN_W * 0.359f), px = (WIN_W - pw) / 2,
              py = WIN_H - 14;
    fill_rect(fb, px, py, pw, 3, fx_rgb565(52, 34, 16));
    fill_rect(fb, px, py, (int)(pw * t / LYRIC_DURATION_SEC), 3,
              fx_rgb565(255, 176, 64));
}

/* ---------------- music ----------------
 * Synthesised arrangement (not the original recording) in the
 * song's key and tempo -- E major, 122 BPM -- following the
 * published chord chart: E B C#m B A B E B, one chord per bar,
 * 97 bars = 3:11, so music and phrase cards share one timeline.
 * Fingerstyle arpeggio + soft pad + bass + light beat + bell
 * sparkle on the refrain bars, rendered live on the ES8311 like
 * the Bad Apple chiptune. Host mirror: tools/lyric_music_preview.py.
 */

#include "badapple.h" /* shared speaker volume */
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "mp3_player.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG_M = "lyric-music";

#define LY_SR 22050
#define LY_BLOCK 256
/* Above the PocketJS runner (5) and the display presenter (6), like the
 * MP3 player: an audio task preempted mid-block underruns the I2S DMA. */
#define LY_TASK_PRIO 7
#define LY_BARS 97
#define LY_BAR_SEC (LYRIC_DURATION_SEC / LY_BARS)
#define LY_BEAT_SEC (LY_BAR_SEC / 4.0f)

/* chord ids: 0 E, 1 B, 2 C#m, 3 A, 4 F#m */
static const uint8_t LY_PROG[8] = {0, 1, 2, 1, 3, 1, 0, 1};
static const uint8_t LY_HALF_TAIL[16] = {
    0, 1, 2, 1, 3, 1, 0, 1, 0, 1, 2, 1, 4, 1, 0, 2,
};
static const uint8_t LY_OUTRO[9] = {0, 1, 2, 1, 3, 1, 0, 1, 0};
static const int8_t LY_BASS[5] = {40, 47, 49, 45, 42};
static const int8_t LY_TONES[5][3] = {
    {64, 68, 71}, /* E   */
    {63, 66, 71}, /* B   */
    {61, 64, 68}, /* C#m */
    {61, 64, 69}, /* A   */
    {61, 66, 69}, /* F#m */
};
static const uint8_t LY_ARP[8] = {0, 2, 1, 2, 0, 2, 1, 2};

static int ly_chord_at(int bar)
{
    if (bar < 8) return LY_PROG[bar];
    if (bar >= 88) return LY_OUTRO[bar - 88];
    int within = (bar - 8) % 40;
    if (within < 24) return LY_PROG[within % 8];
    return LY_HALF_TAIL[within - 24];
}

static int ly_section(int bar) /* 0 intro, 1 verse, 2 refrain, 3 outro */
{
    if (bar < 8) return 0;
    if (bar >= 88) return 3;
    return ((bar - 8) % 40) < 24 ? 1 : 2;
}

typedef struct {
    float freq, phase, amp, decay, harm, age, dur;
    int kind; /* 0 tone, 1 kick, 2 noise snap */
    bool active;
} ly_voice_t;

#define LY_VOICES 24
static ly_voice_t s_voices[LY_VOICES];
static uint32_t s_lfsr = 0xACE1u;

static float ly_freq(int midi)
{
    return 440.0f * powf(2.0f, (midi - 69) / 12.0f);
}

static void ly_trigger(int kind, float freq, float amp, float decay,
                       float harm, float dur)
{
    for (int i = 0; i < LY_VOICES; i++) {
        if (!s_voices[i].active) {
            s_voices[i] = (ly_voice_t){
                .freq = freq, .phase = 0.0f, .amp = amp,
                .decay = decay, .harm = harm, .age = 0.0f,
                .dur = dur, .kind = kind, .active = true,
            };
            return;
        }
    }
}

/* Fire every event scheduled on this 8th-note grid point. */
static void ly_schedule(int bar, int eighth)
{
    int chord = ly_chord_at(bar);
    int sec = ly_section(bar);
    const int8_t *tones = LY_TONES[chord];

    /* arpeggio pluck */
    int midi = tones[LY_ARP[eighth]] + (eighth == 4 && sec == 2 ? 12 : 0);
    ly_trigger(0, ly_freq(midi), sec ? 0.20f : 0.16f, 6.5f, 0.35f, 0.55f);

    if (eighth == 0 && (sec == 1 || sec == 2)) {
        for (int i = 0; i < 3; i++) { /* pad triad, slow swell */
            ly_trigger(0, ly_freq(tones[i] - 12), 0.045f, 0.0f, 0.0f,
                       LY_BAR_SEC);
        }
    }
    if (sec == 2 && eighth == 0) { /* bell sparkle */
        ly_trigger(0, ly_freq(tones[2] + 12), 0.10f, 3.5f, 0.0f, 1.4f);
    }
    if (sec != 0 && (eighth == 0 || eighth == 4)) { /* bass 1 / 5 */
        int b = LY_BASS[chord] + (eighth == 4 ? 7 : 0);
        ly_trigger(0, ly_freq(b), 0.30f, 3.2f, 0.4f, LY_BEAT_SEC * 1.8f);
    }
    if (sec == 1 || sec == 2) {
        if (eighth == 0 || eighth == 4) {
            ly_trigger(1, 0.0f, 0.32f, 22.0f, 0.0f, 0.16f); /* kick */
        }
        if (eighth == 2 || eighth == 6) {
            ly_trigger(2, 0.0f, 0.10f, 30.0f, 0.0f, 0.12f); /* snap */
        }
    }
}

static esp_codec_dev_handle_t s_ly_codec;
static volatile bool s_ly_stop;
static volatile bool s_ly_running;
static volatile int64_t s_ly_seek_sample = -1;
static SemaphoreHandle_t s_ly_stopped; /* given by the task as its last act */
static SemaphoreHandle_t s_ly_gate;    /* held until lyric_music_release() */
static bool s_arm_gate;                /* set by start_gated for one call */
#define LY_GATE_TIMEOUT_MS 8000

/* Same shape as mp3_player.c's gate_wait(): hold the first block, not
 * the codec bring-up, bounded and re-checked against s_ly_stop. */
static void ly_gate_wait(void)
{
    if (!s_ly_gate) {
        return;
    }
    ESP_LOGI(TAG_M, "codec armed; holding the first block for the UI clock");
    for (int waited = 0; waited < LY_GATE_TIMEOUT_MS && !s_ly_stop;
         waited += 50) {
        if (xSemaphoreTake(s_ly_gate, pdMS_TO_TICKS(50)) == pdTRUE) {
            ESP_LOGI(TAG_M, "released after %d ms", waited);
            return;
        }
    }
    ESP_LOGW(TAG_M, "gate never released; starting anyway");
}

/* Every exit path of ly_music_task lands here: wake
 * lyric_music_stop(), then drop the running flag and disappear. The
 * give comes first so the joiner never deletes the semaphore while
 * this task still needs it. */
static void ly_music_gone(void)
{
    if (s_ly_stopped) {
        xSemaphoreGive(s_ly_stopped);
    }
    s_ly_running = false;
    vTaskDelete(NULL);
}

static void ly_music_exit(void)
{
    if (s_ly_codec) {
        esp_codec_dev_close(s_ly_codec);
    }
    ESP_LOGI(TAG_M, "music stop");
    ly_music_gone();
}

static void ly_music_task(void *arg)
{
    (void)arg;
    if (!s_ly_codec) {
        s_ly_codec = bsp_audio_codec_speaker_init();
    }
    if (!s_ly_codec) {
        ESP_LOGE(TAG_M, "no codec");
        ly_music_gone();
        return;
    }
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = LY_SR, .channel = 1, .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(s_ly_codec, &fs) != ESP_OK) {
        ESP_LOGE(TAG_M, "codec open failed");
        ly_music_gone();
        return;
    }
    int applied_vol = ba_volume_get();
    esp_codec_dev_set_out_vol(s_ly_codec, applied_vol);
    ly_gate_wait();
    if (s_ly_stop) {
        ly_music_exit();
        return;
    }
    ESP_LOGI(TAG_M, "music start");

    const int64_t total_samples = (int64_t)(LYRIC_DURATION_SEC * LY_SR);
    const double eighth_samples = LY_BEAT_SEC / 2.0 * LY_SR;
    int16_t buf[LY_BLOCK];
    int64_t sample_pos = 0;
    int64_t next_eighth = 0; /* grid index of next event */

    while (!s_ly_stop) {
        if (s_ly_seek_sample >= 0) {
            sample_pos = s_ly_seek_sample % total_samples;
            next_eighth = (int64_t)(sample_pos / eighth_samples);
            memset(s_voices, 0, sizeof(s_voices));
            s_ly_seek_sample = -1;
        }
        if (applied_vol != ba_volume_get()) {
            applied_vol = ba_volume_get();
            esp_codec_dev_set_out_vol(s_ly_codec, applied_vol);
        }
        for (int i = 0; i < LY_BLOCK; i++) {
            if (sample_pos >= total_samples) {
                sample_pos = 0;
                next_eighth = 0;
                memset(s_voices, 0, sizeof(s_voices));
            }
            while (sample_pos >= (int64_t)(next_eighth * eighth_samples)) {
                int bar = (int)(next_eighth / 8) % LY_BARS;
                ly_schedule(bar, (int)(next_eighth % 8));
                next_eighth++;
            }
            float mix = 0.0f;
            for (int v = 0; v < LY_VOICES; v++) {
                ly_voice_t *vc = &s_voices[v];
                if (!vc->active) continue;
                float t = vc->age;
                float env = vc->decay > 0.0f ? expf(-t * vc->decay) : 1.0f;
                if (vc->decay == 0.0f) { /* pad swell in/out */
                    float in = t * 3.0f, out = (vc->dur - t) * 3.0f;
                    env = in < out ? in : out;
                    if (env > 1.0f) env = 1.0f;
                    if (env < 0.0f) env = 0.0f;
                }
                float s = 0.0f;
                if (vc->kind == 0) {
                    vc->phase += vc->freq / LY_SR;
                    if (vc->phase >= 1.0f) vc->phase -= 1.0f;
                    s = sinf(2.0f * (float)M_PI * vc->phase) +
                        vc->harm * sinf(4.0f * (float)M_PI * vc->phase);
                } else if (vc->kind == 1) {
                    vc->phase += (95.0f - 220.0f * t) / LY_SR;
                    if (vc->phase >= 1.0f) vc->phase -= 1.0f;
                    s = sinf(2.0f * (float)M_PI * vc->phase);
                } else {
                    s_lfsr = (s_lfsr >> 1) ^
                             (-(int32_t)(s_lfsr & 1u) & 0xB400u);
                    s = ((s_lfsr & 0xFF) / 127.5f) - 1.0f;
                }
                mix += vc->amp * env * s;
                vc->age += 1.0f / LY_SR;
                if (vc->age >= vc->dur) vc->active = false;
            }
            /* final ring-out fade */
            double pos_s = (double)sample_pos / LY_SR;
            if (pos_s > LYRIC_DURATION_SEC - 2.5) {
                mix *= (float)((LYRIC_DURATION_SEC - pos_s) / 2.5);
            }
            if (mix > 0.95f) mix = 0.95f;
            if (mix < -0.95f) mix = -0.95f;
            buf[i] = (int16_t)(mix * 32767.0f);
            sample_pos++;
        }
        if (esp_codec_dev_write(s_ly_codec, buf, sizeof(buf)) != ESP_OK) {
            break;
        }
    }
    ly_music_exit();
}

void lyric_music_start(double pos_sec)
{
    /* Original recording from the audio partition when it is present
     * *and* fits in PSRAM; the synthesised arrangement below is the
     * fallback. Probing only mp3_player_available() here left lyric
     * mode silent when the 3 MiB preload allocation failed. */
    if (mp3_player_preload()) {
        if (s_arm_gate) {
            mp3_player_start_gated(pos_sec);
        } else {
            mp3_player_start(pos_sec);
        }
        return;
    }
    if (s_ly_running) {
        lyric_music_seek(pos_sec);
        return;
    }
    if (s_arm_gate) {
        if (s_ly_gate) {
            /* Left over from a stop that timed out: already given, so
             * drain it or this start would not actually hold. */
            (void)xSemaphoreTake(s_ly_gate, 0);
        } else {
            s_ly_gate = xSemaphoreCreateBinary();
            if (!s_ly_gate) {
                ESP_LOGW(TAG_M, "no gate semaphore; starting ungated");
            }
        }
    }
    s_ly_stopped = xSemaphoreCreateBinary();
    if (!s_ly_stopped) {
        ESP_LOGE(TAG_M, "no stop semaphore");
        return;
    }
    s_ly_stop = false;
    s_ly_running = true;
    s_ly_seek_sample = (int64_t)(pos_sec * LY_SR);
    if (xTaskCreate(ly_music_task, "lyric_music", 8192, NULL, LY_TASK_PRIO,
                    NULL) != pdPASS) {
        ESP_LOGE(TAG_M, "task create failed");
        s_ly_running = false;
        vSemaphoreDelete(s_ly_stopped);
        s_ly_stopped = NULL;
    }
}

void lyric_music_start_gated(double pos_sec)
{
    s_arm_gate = true;
    lyric_music_start(pos_sec);
    s_arm_gate = false;
}

void lyric_music_release(void)
{
    mp3_player_release();
    if (s_ly_gate) {
        xSemaphoreGive(s_ly_gate);
    }
}

void lyric_music_seek(double pos_sec)
{
    if (mp3_player_running()) {
        mp3_player_seek(pos_sec);
        return;
    }
    if (pos_sec < 0.0) pos_sec = 0.0;
    s_ly_seek_sample = (int64_t)(pos_sec * LY_SR);
}

void lyric_music_stop(void)
{
    /* Both stops join, so the codec is released before the caller opens
     * it for another mode; main.c no longer needs a fixed delay. */
    mp3_player_stop();
    s_ly_stop = true;
    if (!s_ly_stopped) {
        if (s_ly_gate) {
            vSemaphoreDelete(s_ly_gate);
            s_ly_gate = NULL;
        }
        return;
    }
    if (s_ly_running &&
        xSemaphoreTake(s_ly_stopped, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG_M, "stop: task did not exit");
        return;
    }
    vSemaphoreDelete(s_ly_stopped);
    s_ly_stopped = NULL;
    if (s_ly_gate) { /* the task is gone, so nothing waits on it */
        vSemaphoreDelete(s_ly_gate);
        s_ly_gate = NULL;
    }
}

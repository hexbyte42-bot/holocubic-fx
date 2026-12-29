/* Lyric hologram mode: the Super 8 film engine.
 *
 * All picture synthesis lives in main/super8.c -- a three-stage state
 * machine (intro vinyl / Super 8 gate / VHS-then-DVD outro) that is a
 * pure function of (song position, frame index). This file only adapts
 * the baked deck to it and owns the synthesised-music fallback.
 *
 * The deck is chunked: each .lrc line is revealed phrase by phrase,
 * two glyphs at a time, at most four on screen, in large handwriting
 * with a sharp core and a restrained warm halo. Between lines the gate
 * shows pure film -- leak, burn, scratches -- with no glyphs.
 *
 * The PocketJS lyric UI is no longer started for this mode: it measured
 * 1.5 fps on device against this engine's 18-24 fps target, and every
 * effect here is per-frame pixel work a script renderer cannot afford.
 * main/super8.c has no ESP-IDF includes, so tools/super8_preview.c
 * compiles the same translation unit on the host and the contact sheet
 * and preview video come from the code the device runs.
 */
#include "lyric.h"

#include <math.h>
#include <string.h>

#include "esp_timer.h"
#include "fx.h"
#include "lyric_data.h"
#include "super8.h"
#include "esp_heap_caps.h"

float lyric_duration(void)
{
    return LYRIC_DURATION_SEC;
}

static super8_card_t s_cards[LYRIC_CARD_COUNT];
static super8_deck_t s_deck;
static super8_cfg_t s_cfg;
static bool s_deck_ready;

static uint32_t lyric_now_us(void)
{
    return (uint32_t)esp_timer_get_time();
}

static void *ly_psram_malloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void deck_init(void)
{
    if (s_deck_ready) {
        return;
    }
    super8_set_clock(lyric_now_us);
    for (int i = 0; i < LYRIC_CARD_COUNT; i++) {
        s_cards[i] = (super8_card_t){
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
    s_deck = (super8_deck_t){.cards = s_cards,
                             .count = LYRIC_CARD_COUNT,
                             .duration = LYRIC_DURATION_SEC,
                             .cover = LYRIC_COVER,
                             .cover_w = LYRIC_COVER_W,
                             .cover_h = LYRIC_COVER_H};
    super8_defaults(&s_cfg);
    /* Stage the baked overlay frames in PSRAM: per-pixel reads from
     * flash thrash the cache (measured 10 ms/strip on device vs 0.8 ms
     * for the whole frame on host). */
    super8_set_big_malloc(ly_psram_malloc);
    s_deck_ready = true;
}

void lyric_draw_range(uint16_t *buf, int y0, int y1, double t_sec,
                      uint32_t frame)
{
    deck_init();
    double t = fmod(t_sec, (double)LYRIC_DURATION_SEC);
    if (t < 0) {
        t += LYRIC_DURATION_SEC;
    }
    /* `frame` must be the SAME for every strip of one visual frame: the
     * engine keys its per-frame caches (leak/burn offscreen prep) and
     * its per-frame randomness (grain offset, scratches, gate weave)
     * off it. Passing a per-strip counter made the prep run once per
     * strip -- nine times a frame -- and gave each strip of a frame a
     * different grain phase and weave offset. */
    super8_frame_range(buf, WIN_W, WIN_H, y0, y1, &s_cfg, &s_deck, t, frame);
}

bool lyric_quiet(double t_sec)
{
    deck_init();
    double t = fmod(t_sec, (double)LYRIC_DURATION_SEC);
    if (t < 0) t += LYRIC_DURATION_SEC;
    return super8_quiet(&s_deck, t);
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

#include "badapple.h"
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

/* True while some audio task (mp3 or synth) is active: the presenter
 * drops its fps cap from 24 to 20 to keep frame time under the cap while
 * the decoder shares a core with the render loop. */
bool lyric_audio_active(void)
{
    return mp3_player_running() || s_ly_running;
}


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

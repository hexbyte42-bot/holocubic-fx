/* Bad Apple mode: 184x138 @ 30 fps 1-bpp frames (per-frame byte-run
 * RLE, embedded badapple.bin) plus a chiptune rendition of the song
 * synthesised live on the ES8311 speaker output.
 *
 * Frame file layout (little-endian):
 *   char[4] 'BAF6', u16 w, u16 h, u16 fps, u32 nframes,
 *   u32 offsets[nframes] (relative to the blob area), then blobs.
 * Each blob is a flag byte (bit0: frame colour, 0 = cyan A,
 * 1 = amber B, chosen by the encoder with hysteresis over the
 * frame's white fraction; bit1/bit2: a seam block follows,
 * vertical / horizontal), an optional seam block (u8 split
 * position + a suppression mask, MSB first, one bit per row for a
 * vertical seam, per column for a horizontal one), then
 * (count u8, value u8) RLE pairs over the packed frame, stored
 * exactly as thresholded: rendering is pure contours
 * (black/white transitions) in the frame's single colour, with
 * the split seam (if any) never drawn (see ba_draw).
 *
 * The note table (badapple_music.h) comes from the public-domain
 * single-buzzer Bad Apple MIDI; its timeline is pre-scaled from the
 * MIDI's 220.0 s to the video's 219.08 s so picture and music start
 * and end together. The audio task's sample clock is the master
 * during playback; the video runs off the same start instant.
 */
#include "badapple.h"

#include <math.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "badapple_music.h"
#include "fx.h"

static const char *TAG = "badapple";

extern const uint8_t _binary_badapple_bin_start[];
extern const uint8_t _binary_badapple_bin_end[];

/* ---------------- video ---------------- */

#define BA_MAX_PACKED 8192

static uint16_t s_ba_w, s_ba_h, s_ba_fps;
static uint32_t s_ba_nframes;
static const uint32_t *s_ba_offsets;
static const uint8_t *s_ba_blobs;
static uint8_t s_ba_frame[BA_MAX_PACKED];
static bool s_ba_color_b;
static uint8_t s_ba_seam_kind; /* 0 none, 1 vertical, 2 horizontal */
static uint8_t s_ba_seam_pos;
static uint8_t s_ba_seam_mask[23];
static int s_ba_cur = -1;
static bool s_ba_ready;

static void ba_init(void)
{
    if (s_ba_ready) {
        return;
    }
    const uint8_t *d = _binary_badapple_bin_start;
    if (memcmp(d, "BAF6", 4) != 0) {
        ESP_LOGE(TAG, "bad frame data magic");
        return;
    }
    memcpy(&s_ba_w, d + 4, 2);
    memcpy(&s_ba_h, d + 6, 2);
    memcpy(&s_ba_fps, d + 8, 2);
    memcpy(&s_ba_nframes, d + 10, 4);
    s_ba_offsets = (const uint32_t *)(d + 14);
    s_ba_blobs = d + 14 + (size_t)s_ba_nframes * 4;
    if ((size_t)(s_ba_w * s_ba_h / 8) > BA_MAX_PACKED) {
        ESP_LOGE(TAG, "frame too large: %ux%u", s_ba_w, s_ba_h);
        return;
    }
    ESP_LOGI(TAG, "frames: %ux%u @%u fps x %lu (%u KiB)",
             s_ba_w, s_ba_h, s_ba_fps, (unsigned long)s_ba_nframes,
             (unsigned)(_binary_badapple_bin_end - _binary_badapple_bin_start) / 1024);
    s_ba_ready = true;
}

static void ba_decode(int idx)
{
    const uint8_t *blob = s_ba_blobs + s_ba_offsets[idx];
    const uint8_t *end = (idx + 1 < (int)s_ba_nframes)
                             ? s_ba_blobs + s_ba_offsets[idx + 1]
                             : _binary_badapple_bin_end;
    uint8_t flags = *blob++;
    s_ba_color_b = flags & 1;
    s_ba_seam_kind = (flags & 2) ? 1 : (flags & 4) ? 2 : 0;
    if (s_ba_seam_kind) {
        s_ba_seam_pos = *blob++;
        int nbytes = ((s_ba_seam_kind == 1 ? (int)s_ba_h : (int)s_ba_w) + 7) / 8;
        memcpy(s_ba_seam_mask, blob, nbytes);
        blob += nbytes;
    }
    size_t out = 0;
    size_t packed_len = (size_t)s_ba_w * s_ba_h / 8;
    while (blob + 1 < end && out < packed_len) {
        uint8_t count = blob[0];
        uint8_t value = blob[1];
        blob += 2;
        if (out + count > packed_len) {
            count = packed_len - out;
        }
        memset(s_ba_frame + out, value, count);
        out += count;
    }
    s_ba_cur = idx;
}

static int ba_bit(int x, int y)
{
    if ((unsigned)x >= s_ba_w || (unsigned)y >= s_ba_h) {
        return 0;
    }
    return (s_ba_frame[(size_t)y * s_ba_w / 8 + (x >> 3)] >> (7 - (x & 7))) & 1;
}

static int ba_seam_mask_bit(int i)
{
    return (s_ba_seam_mask[i >> 3] >> (7 - (i & 7))) & 1;
}

void ba_draw(uint16_t *fb, double t_sec)
{
    ba_init();
    if (!s_ba_ready) {
        fx_clear(fb);
        return;
    }
    int idx = (int)(t_sec * s_ba_fps) % (int)s_ba_nframes;
    if (idx < 0) {
        idx = 0;
    }
    if (idx != s_ba_cur) {
        ba_decode(idx);
    }
    /* Pure contour rendering for every frame -- no polarity logic
     * anywhere: the stored binary is only ever read for its
     * black/white transitions. The scan runs in x2 panel coordinates
     * (panel pixel (bx,by) samples source pixel (bx/2, by/2)) and
     * lights a pixel when its 4-neighbourhood straddles a transition,
     * so both sides of every boundary are marked and lines come out
     * a uniform 2 panel px wide, centred on the boundary. The scan
     * skips the outermost panel-pixel ring of the video rect, so a
     * region touching the frame edge can never grow a residual frame
     * line.
     * Whole-frame single colour: every lit pixel of a frame takes
     * the frame's colour -- cyan for black-background frames, amber
     * for white-background frames (flagged by the encoder with
     * hysteresis; split frames keep the previous colour). A
     * polarity flip in the PV therefore snaps the entire contour
     * drawing from one pure colour to the other on the beat, which
     * reads far stronger through the prism than any per-pixel
     * colour pairing (adjacent complementary 1 px lines mix to
     * white at this panel's 0.078 mm pitch). Panel brightness is
     * already 100% (main.c), and with >95% of pixels off the prism
     * image stays free of stray glow.
     * Seam removal: in a split-background frame the backdrop's
     * split line would run the full frame as one long straight
     * contour, cutting through any character standing on it. Where
     * the encoder's seam block marks a segment, a pixel lit only
     * by that crossing is left dark -- the whole split line is
     * never drawn, so split frames render as pure figure contours
     * on an undivided black field. */
    const uint16_t col = s_ba_color_b ? fx_rgb565(255, 166, 0)   /* 0xFD20 amber */
                                      : fx_rgb565(0, 255, 255);  /* 0x07FF cyan */
    fx_clear(fb);
    const int bw = (int)s_ba_w * 2;
    const int bh = (int)s_ba_h * 2;
    const int x0 = (WIN_W - bw) / 2;
    const int y0 = (WIN_H - bh) / 2;
    /* The video is 368x276 at 2x and the prism window is narrower than
     * the panel, so x0 is negative and the blit has to be clipped:
     * writing dst[bx] unclipped runs off the end of every row and
     * corrupts the framebuffer. Clipping to the window loses nothing
     * visible -- the cropped columns sat behind the cube's edge anyway,
     * so the picture is exactly what a full-width window showed. */
    int bx_lo = 1, bx_hi = bw - 1;
    int by_lo = 1, by_hi = bh - 1;
    if (x0 < 0) bx_lo = -x0;
    if (x0 + bx_hi > WIN_W) bx_hi = WIN_W - x0;
    if (y0 < 0) by_lo = -y0;
    if (y0 + by_hi > WIN_H) by_hi = WIN_H - y0;
    for (int by = by_lo; by < by_hi; by++) {
        uint16_t *dst = fb + (size_t)(y0 + by) * WIN_W + x0;
        const int sy = by >> 1;
        for (int bx = bx_lo; bx < bx_hi; bx++) {
            const int sx = bx >> 1;
            const int c = ba_bit(sx, sy);
            bool lr = c != ba_bit((bx - 1) >> 1, sy) || c != ba_bit((bx + 1) >> 1, sy);
            bool ud = c != ba_bit(sx, (by - 1) >> 1) || c != ba_bit(sx, (by + 1) >> 1);
            bool on = lr || ud;
            if (on && s_ba_seam_kind == 1 && ba_seam_mask_bit(sy)) {
                const int s = s_ba_seam_pos;
                if ((bx == 2 * s + 1 && c != ba_bit(sx + 1, sy)) ||
                    (bx == 2 * s + 2 && c != ba_bit(sx - 1, sy))) {
                    on = ud; /* lit only by the seam crossing */
                }
            } else if (on && s_ba_seam_kind == 2 && ba_seam_mask_bit(sx)) {
                const int s = s_ba_seam_pos;
                if ((by == 2 * s + 1 && c != ba_bit(sx, sy + 1)) ||
                    (by == 2 * s + 2 && c != ba_bit(sx, sy - 1))) {
                    on = lr; /* lit only by the seam crossing */
                }
            }
            if (on) {
                dst[bx] = col;
            }
        }
    }
}

/* ---------------- music ---------------- */

#define BA_SR 22050
#define BA_BLOCK 256
/* Above the PocketJS runner (5) and the display presenter (6): an audio
 * task preempted mid-block underruns the I2S DMA. */
#define BA_TASK_PRIO 7

static esp_codec_dev_handle_t s_codec;
static TaskHandle_t s_music_task;
static volatile bool s_music_stop;
static volatile bool s_music_running;
static SemaphoreHandle_t s_music_stopped; /* given as the task's last act */
/* Bench-friendly default: loud enough to hear a stutter, quiet enough
 * to sit next to while flashing in a loop. A volume tap in Bad Apple
 * mode overrides this and persists it in NVS, so a board the user has
 * set keeps its own level. */
static volatile int s_ba_volume = 30;

void ba_volume_set(int vol)
{
    /* Hard ceiling 70: a field unit brownout-looped (silent reboot
     * cycle, UART quiet) with NVS volume at 100 on USB power -- the
     * amp draw at full scale drops the rail below the brownout
     * threshold. 70 keeps headroom on USB; battery units see the same
     * ceiling for consistency. */
    if (vol < 0) vol = 0;
    if (vol > 70) vol = 70;
    s_ba_volume = vol;
}

int ba_volume_get(void)
{
    return s_ba_volume;
}

static float ba_note_freq(uint8_t note)
{
    return 440.0f * powf(2.0f, ((int)note - 69) / 12.0f);
}

/* Every exit path lands here: wake ba_music_stop(), then drop the
 * running flag and disappear. The give comes first so the joiner never
 * deletes the semaphore while this task still needs it. */
static void ba_music_gone(void)
{
    if (s_music_stopped) {
        xSemaphoreGive(s_music_stopped);
    }
    s_music_running = false;
    vTaskDelete(NULL);
}

static void ba_music_task_fn(void *arg)
{
    (void)arg;
    if (!s_codec) {
        s_codec = bsp_audio_codec_speaker_init();
    }
    if (!s_codec) {
        ESP_LOGE(TAG, "no codec");
        ba_music_gone();
        return;
    }
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = BA_SR,
        .channel = 1,
        .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(s_codec, &fs) != ESP_OK) {
        ESP_LOGE(TAG, "codec open failed");
        ba_music_gone();
        return;
    }
    int applied_vol = s_ba_volume;
    esp_codec_dev_set_out_vol(s_codec, applied_vol);
    ESP_LOGI(TAG, "music start");

    int16_t buf[BA_BLOCK];
    uint64_t sample_pos = 0;
    int note_idx = 0;
    float lead_phase = 0.0f, sub_phase = 0.0f, kick_phase = 0.0f;
    float cur_freq = 0.0f;
    uint32_t lfsr = 0xACE1u;

    while (!s_music_stop) {
        if (applied_vol != s_ba_volume) {
            applied_vol = s_ba_volume;
            esp_codec_dev_set_out_vol(s_codec, applied_vol);
        }
        for (int i = 0; i < BA_BLOCK; i++) {
            double pos_ms = (double)sample_pos * 1000.0 / BA_SR;
            if (pos_ms >= BA_SONG_MS) {
                sample_pos = 0;
                note_idx = 0;
                pos_ms = 0.0;
            }
            /* Advance past finished notes; find the active one. */
            while (note_idx < BA_NOTES_COUNT &&
                   pos_ms >= (double)BA_NOTES[note_idx].start_ms + BA_NOTES[note_idx].dur_ms) {
                note_idx++;
            }
            float lead = 0.0f, sub = 0.0f;
            if (note_idx < BA_NOTES_COUNT) {
                const ba_note_t *nt = &BA_NOTES[note_idx];
                double in_ms = pos_ms - nt->start_ms;
                if (in_ms >= 0.0 && in_ms < nt->dur_ms) {
                    if (cur_freq == 0.0f) {
                        cur_freq = ba_note_freq(nt->note);
                    }
                    float attack = in_ms < 5.0 ? (float)(in_ms / 5.0) : 1.0f;
                    double remain = nt->dur_ms - in_ms;
                    float release = remain < 25.0 ? (float)(remain / 25.0) : 1.0f;
                    float env = attack * release;
                    lead_phase += cur_freq / BA_SR;
                    if (lead_phase >= 1.0f) lead_phase -= 1.0f;
                    lead = (lead_phase < 0.42f ? 0.55f : -0.55f) * env;
                    sub_phase += (cur_freq * 0.5f) / BA_SR;
                    if (sub_phase >= 1.0f) sub_phase -= 1.0f;
                    sub = sinf(2.0f * (float)M_PI * sub_phase) * 0.38f * env;
                } else {
                    cur_freq = 0.0f;
                }
            }
            /* Kick on the beat, hat on the off-8th: pure tempo grid. */
            float kick = 0.0f, hat = 0.0f;
            double beat_pos = fmod(pos_ms, (double)BA_BEAT_MS);
            if (beat_pos < 100.0) {
                float kf = 105.0f - 55.0f * (float)(beat_pos / 100.0);
                kick_phase += kf / BA_SR;
                if (kick_phase >= 1.0f) kick_phase -= 1.0f;
                float dec = 1.0f - (float)(beat_pos / 100.0);
                kick = sinf(2.0f * (float)M_PI * kick_phase) * 0.45f * dec * dec;
            }
            double eighth_pos = fmod(pos_ms, (double)BA_BEAT_MS / 2.0);
            if (eighth_pos < 28.0) {
                lfsr = (lfsr >> 1) ^ (-(int32_t)(lfsr & 1u) & 0xB400u);
                float noise = ((lfsr & 0xFF) / 127.5f) - 1.0f;
                hat = noise * 0.09f * (1.0f - (float)(eighth_pos / 28.0));
            }
            float mix = (lead + sub + kick + hat) * 0.8f;
            if (mix > 1.0f) mix = 1.0f;
            if (mix < -1.0f) mix = -1.0f;
            buf[i] = (int16_t)(mix * 32767.0f);
            sample_pos++;
        }
        if (esp_codec_dev_write(s_codec, buf, sizeof(buf)) != ESP_OK) {
            break;
        }
    }
    esp_codec_dev_close(s_codec);
    ESP_LOGI(TAG, "music stop");
    ba_music_gone();
}

void ba_music_start(void)
{
    if (s_music_running) {
        return;
    }
    s_music_stopped = xSemaphoreCreateBinary();
    if (!s_music_stopped) {
        ESP_LOGE(TAG, "no stop semaphore");
        return;
    }
    s_music_stop = false;
    s_music_running = true;
    if (xTaskCreate(ba_music_task_fn, "ba_music", 8192, NULL, BA_TASK_PRIO,
                    &s_music_task) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        s_music_running = false;
        vSemaphoreDelete(s_music_stopped);
        s_music_stopped = NULL;
        s_music_task = NULL;
    }
}

void ba_music_stop(void)
{
    s_music_stop = true;
    if (!s_music_stopped) {
        return;
    }
    /* Join, so the codec is closed and released before the caller hands
     * it to the lyric or MP3 player. */
    if (s_music_running &&
        xSemaphoreTake(s_music_stopped, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "stop: task did not exit");
        return;
    }
    vSemaphoreDelete(s_music_stopped);
    s_music_stopped = NULL;
    s_music_task = NULL;
}

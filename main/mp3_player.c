#include "mp3_player.h"

#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "badapple.h" /* ba_volume_get: volume shared across modes */

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

static const char *TAG = "mp3_player";
#define AUDIO_MAGIC "HOLOAU01"
#define AUDIO_HEADER_SIZE 32
#define READ_CHUNK 8192

/* Audio must not lose the race with the PocketJS runner (5) or the
 * display presenter (6): a decode burst that is preempted starves the
 * I2S DMA and the speaker crackles. One step above both, still far
 * below the timer (22) and IPC (24) tasks. */
#define MP3_TASK_PRIO 7
#define MP3_TASK_STACK 16384

typedef struct {
    char magic[8];
    uint32_t mp3_len;
    uint32_t duration_ms;
    uint32_t bitrate_bps;
    uint8_t reserved[12];
} audio_header_t;

static const esp_partition_t *s_part;
static audio_header_t s_header;
static bool s_checked;
static bool s_available;

static esp_codec_dev_handle_t s_codec;
static volatile bool s_stop;
static volatile bool s_running;
static volatile int64_t s_seek_byte = -1;
static uint8_t *s_mp3_buf; /* whole track, preloaded into PSRAM */
static SemaphoreHandle_t s_stopped; /* given by the task as its last act */
static SemaphoreHandle_t s_gate;    /* held until mp3_player_release() */
static uint32_t s_diag_frames;

/* The gate holds the first sample, not the codec: mp3_player_start_gated()
 * brings up the ES8311 and the I2S channel while the caller is still
 * busy (in this firmware, while the PocketJS bundle boots), so that
 * latency does not land between "the UI captured its clock zero" and
 * "the first audible sample". Bounded, and re-checked against s_stop
 * every 50 ms, so a missed release costs at most MP3_GATE_TIMEOUT_MS
 * and a stop during the gate still joins promptly. */
#define MP3_GATE_TIMEOUT_MS 8000

static void gate_wait(void)
{
    if (!s_gate) {
        return;
    }
    ESP_LOGI(TAG, "codec armed; holding the first sample for the UI clock");
    for (int waited = 0; waited < MP3_GATE_TIMEOUT_MS && !s_stop;
         waited += 50) {
        if (xSemaphoreTake(s_gate, pdMS_TO_TICKS(50)) == pdTRUE) {
            ESP_LOGI(TAG, "released after %d ms", waited);
            return;
        }
    }
    ESP_LOGW(TAG, "gate never released; starting anyway");
}

static bool probe(void)
{
    if (s_checked) {
        return s_available;
    }
    s_checked = true;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      ESP_PARTITION_SUBTYPE_ANY, "audio");
    if (!s_part) {
        ESP_LOGW(TAG, "no audio partition");
        return false;
    }
    if (esp_partition_read(s_part, 0, &s_header, sizeof(s_header)) != ESP_OK ||
        memcmp(s_header.magic, AUDIO_MAGIC, 8) != 0 ||
        s_header.mp3_len == 0 ||
        s_header.mp3_len > s_part->size - AUDIO_HEADER_SIZE ||
        s_header.bitrate_bps == 0) {
        ESP_LOGW(TAG, "audio partition empty/invalid; synth fallback");
        return false;
    }
    s_available = true;
    ESP_LOGI(TAG, "audio: %u bytes MP3, %u ms, %u bps",
             (unsigned)s_header.mp3_len, (unsigned)s_header.duration_ms,
             (unsigned)s_header.bitrate_bps);
    return true;
}

bool mp3_player_available(void)
{
    return probe();
}

/* Load the whole track into PSRAM once, up front. Call before the
 * PocketJS UI starts.
 *
 * esp_partition_read() runs a flash operation: the cache is disabled
 * on both cores for the duration, so every read stalls the CPU that
 * issues it and the I2S DMA runs out of samples -- that is the choppy
 * audio, not a corruption. Streaming 8 KiB every ~0.5 s therefore
 * costs an audible glitch per refill; preloading costs one ~100 ms
 * pause at boot and then touches no flash at all.
 *
 * This is *not* the v8.5-v8.10 crash fix. The crash was the package
 * source context pointing into the freed stack of the PocketJS
 * lifecycle task (main/pocket_lyric.c, s_package); preloading actually
 * made it fire sooner, because a 3 MiB PSRAM allocation immediately
 * after pocket_lyric_start() returns is the fastest way to recycle
 * that block. See CRASH-ANALYSIS-v8.11.md. */
bool mp3_player_preload(void)
{
    if (!probe()) {
        return false;
    }
    if (s_mp3_buf) {
        return true;
    }
    s_mp3_buf = heap_caps_malloc(s_header.mp3_len, MALLOC_CAP_SPIRAM);
    if (!s_mp3_buf) {
        ESP_LOGE(TAG, "preload alloc %u failed", (unsigned)s_header.mp3_len);
        s_available = false;
        return false;
    }
    const size_t chunk = 65536;
    for (size_t off = 0; off < s_header.mp3_len; off += chunk) {
        size_t want = s_header.mp3_len - off;
        if (want > chunk) {
            want = chunk;
        }
        if (esp_partition_read(s_part, AUDIO_HEADER_SIZE + off,
                               s_mp3_buf + off, want) != ESP_OK) {
            ESP_LOGE(TAG, "preload read failed at %u", (unsigned)off);
            heap_caps_free(s_mp3_buf);
            s_mp3_buf = NULL;
            s_available = false;
            return false;
        }
    }
    ESP_LOGI(TAG, "preloaded %u bytes into PSRAM",
             (unsigned)s_header.mp3_len);
    return true;
}

bool mp3_player_running(void)
{
    return s_running;
}

static int64_t byte_for_pos(double pos_sec)
{
    if (pos_sec < 0) {
        pos_sec = 0;
    }
    int64_t byte = (int64_t)(pos_sec * (s_header.bitrate_bps / 8.0));
    if (byte >= s_header.mp3_len) {
        byte = 0;
    }
    return byte;
}

static void mp3_task(void *arg)
{
    (void)arg;
    if (!s_codec) {
        s_codec = bsp_audio_codec_speaker_init();
    }
    /* Internal DMA-capable RAM: pcm is handed to the I2S DMA via
     * esp_codec_dev_write. The MP3 bytes come from the PSRAM preload;
     * the decoder state is CPU-only but touched on every IMDCT
     * butterfly, so it belongs in internal RAM as well -- an octal
     * PSRAM read per coefficient lengthened each decode burst enough
     * to underrun the codec. */
    int16_t *pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    mp3dec_t *dec = heap_caps_calloc(1, sizeof(mp3dec_t),
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_codec || !s_mp3_buf || !pcm || !dec) {
        ESP_LOGE(TAG, "alloc/codec failed");
        goto out;
    }
    mp3dec_init(dec);

    int64_t pos = 0;           /* next MP3 byte in the preload */
    bool codec_open = false;
    bool gate_done = false;
    int codec_rate = 0;
    int applied_vol = ba_volume_get();

    while (!s_stop) {
        if (s_seek_byte >= 0) {
            pos = s_seek_byte;
            mp3dec_init(dec);
            s_seek_byte = -1;
        }
        if (pos >= s_header.mp3_len) { /* end of track: loop */
            pos = 0;
            mp3dec_init(dec);
            continue;
        }
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(
            dec, s_mp3_buf + pos, (int)(s_header.mp3_len - pos), pcm, &info);
        if (info.frame_bytes <= 0) {
            /* No sync here (should not happen with CBR); resync. */
            pos++;
            continue;
        }
        pos += info.frame_bytes;
        if (samples <= 0) {
            continue;
        }
        if (!codec_open || codec_rate != info.hz) {
            if (codec_open) {
                esp_codec_dev_close(s_codec);
            }
            esp_codec_dev_sample_info_t fs = {
                .sample_rate = (uint32_t)info.hz,
                .channel = 1,
                .bits_per_sample = 16,
            };
            if (esp_codec_dev_open(s_codec, &fs) != ESP_OK) {
                ESP_LOGE(TAG, "codec open failed @%dHz", info.hz);
                break;
            }
            codec_open = true;
            codec_rate = info.hz;
            applied_vol = ba_volume_get();
            esp_codec_dev_set_out_vol(s_codec, applied_vol);
            ESP_LOGI(TAG, "playing %dHz %dch", info.hz, info.channels);
        }
        if (applied_vol != ba_volume_get()) {
            applied_vol = ba_volume_get();
            esp_codec_dev_set_out_vol(s_codec, applied_vol);
        }
        if (info.channels == 2) { /* downmix to mono in place */
            for (int i = 0; i < samples; i++) {
                pcm[i] = (int16_t)(((int)pcm[2 * i] + pcm[2 * i + 1]) / 2);
            }
        }
        /* ~5 s at 128 kbps, in step with the runner diag. A log line on
         * UART0 costs about a millisecond of blocking time; at one line
         * every 20 frames it was a measurable share of the audio task's
         * budget and a source of underruns. */
        if (++s_diag_frames % 200 == 0) {
            ESP_LOGI(TAG, "diag mp3 frames=%u pos=%lld",
                     (unsigned)s_diag_frames, (long long)pos);
        }
        if (!gate_done) {
            gate_done = true;
            gate_wait();   /* codec is open and at the track's rate now */
            if (s_stop) {
                break;
            }
        }
        if (esp_codec_dev_write(s_codec, pcm,
                                samples * sizeof(int16_t)) != ESP_OK) {
            break;
        }
    }
    if (codec_open) {
        esp_codec_dev_close(s_codec);
    }
out:
    free(pcm);
    free(dec);
    ESP_LOGI(TAG, "stop");
    /* Give before clearing the flag: mp3_player_stop() branches on
     * s_running and must never delete the semaphore while this task
     * still needs it. mp3_player_stop() joins on this, so the codec is
     * closed and the I2S channel released before the caller hands it to
     * another player. */
    if (s_stopped) {
        xSemaphoreGive(s_stopped);
    }
    s_running = false;
    vTaskDelete(NULL);
}

void mp3_player_start(double pos_sec)
{
    if (!mp3_player_preload()) {
        return;
    }
    if (s_running) {
        mp3_player_seek(pos_sec);
        return;
    }
    s_stopped = xSemaphoreCreateBinary();
    if (!s_stopped) {
        ESP_LOGE(TAG, "no stop semaphore");
        return;
    }
    s_stop = false;
    s_running = true;
    s_seek_byte = byte_for_pos(pos_sec);
    s_diag_frames = 0;
    /* Unpinned: pinning to core 1 coincided with periodic Core-1
     * InstrFetchProhibited panics (PC=0) in the field, so the decoder
     * runs on any core again. The render loop loses ~30 ms per frame
     * to it when they share a core; the presenter compensates with a
     * 20 fps cap while audio is playing. */
    if (xTaskCreate(mp3_task, "mp3_player", MP3_TASK_STACK, NULL,
                    MP3_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        s_running = false;
        vSemaphoreDelete(s_stopped);
        s_stopped = NULL;
    }
}

void mp3_player_start_gated(double pos_sec)
{
    if (s_running) {
        mp3_player_seek(pos_sec);
        return;
    }
    if (s_gate) {
        /* Left over from a stop that timed out: it is already given, so
         * drain it or this start would not actually hold. */
        (void)xSemaphoreTake(s_gate, 0);
    } else {
        s_gate = xSemaphoreCreateBinary();
        if (!s_gate) {
            ESP_LOGW(TAG, "no gate semaphore; starting ungated");
        }
    }
    mp3_player_start(pos_sec);
}

void mp3_player_release(void)
{
    if (s_gate) {
        xSemaphoreGive(s_gate);
    }
}

void mp3_player_seek(double pos_sec)
{
    if (probe()) {
        s_seek_byte = byte_for_pos(pos_sec);
    }
}

void mp3_player_stop(void)
{
    s_stop = true;
    if (!s_stopped) {
        /* No task to join; drop a gate left over from a failed start. */
        if (s_gate) {
            vSemaphoreDelete(s_gate);
            s_gate = NULL;
        }
        return;
    }
    /* Join. A stop that only sets a flag leaves two hazards main.c used
     * to paper over with a fixed delay: the dying task still owns the
     * codec when the next player opens it, and s_running is still true
     * for a moment, so a stop/start pair degraded into a seek on a task
     * that was about to exit -- silent lyric mode. */
    if (s_running &&
        xSemaphoreTake(s_stopped, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "stop: task did not exit");
        return;
    }
    vSemaphoreDelete(s_stopped);
    s_stopped = NULL;
    if (s_gate) { /* the task is gone, so nothing waits on it any more */
        vSemaphoreDelete(s_gate);
        s_gate = NULL;
    }
}

#include "mp3_player.h"

#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "badapple.h" /* ba_volume_get: volume shared across modes */

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

static const char *TAG = "mp3_player";
#define AUDIO_MAGIC "HOLOAU01"
#define AUDIO_HEADER_SIZE 32
#define READ_CHUNK 8192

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

/* Load the whole track into PSRAM. Call before the PocketJS UI
 * starts: esp_partition_read disables the flash/PSRAM cache on
 * both cores, and doing that every ~0.5 s during playback --
 * while the runner task executes with a PSRAM stack and the
 * panel DMA streams -- stalls audio (choppy) and corrupts the
 * runner (Cache/MMU fault right after the first refill, ~20
 * decoded frames in, every boot). Preloading once, up front,
 * makes playback touch no flash at all. */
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
     * esp_codec_dev_write. The MP3 bytes come from the PSRAM
     * preload; the decoder state is CPU-only. */
    int16_t *pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    mp3dec_t *dec = heap_caps_calloc(1, sizeof(mp3dec_t), MALLOC_CAP_SPIRAM);
    if (!s_codec || !s_mp3_buf || !pcm || !dec) {
        ESP_LOGE(TAG, "alloc/codec failed");
        goto out;
    }
    mp3dec_init(dec);

    int64_t pos = 0;           /* next MP3 byte in the preload */
    bool codec_open = false;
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
        static uint32_t diag_frames;
        if (++diag_frames % 20 == 0) {
            ESP_LOGI(TAG, "diag mp3 frames=%u pos=%lld",
                     (unsigned)diag_frames, (long long)pos);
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
    s_stop = false;
    s_running = true;
    s_seek_byte = byte_for_pos(pos_sec);
    xTaskCreate(mp3_task, "mp3_player", 16384, NULL, 5, NULL);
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
}

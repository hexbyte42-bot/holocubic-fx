#include "pocket_lyric.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pocket/display_esp_lcd.h"
#include "pocket/guest_idf.h"
#include "pocket/package_source.h"
#include "pocket/runner.h"
#include "pocket_profile.h"
#include "pocket_spec.h"
#include "pocketjs_bundle_lyric.h"

static const char *TAG = "pocket_lyric";

#define PANEL_W 368
#define PANEL_H 448
/* Staged presentation: rows per DMA transfer. Must match the BSP
 * max_transfer_sz in main.c (WIN_W * 40 * 2). */
#define STRIP_ROWS 40

static pocket_runtime *s_runtime;
static pocket_guest_idf *s_guest;
static pocket_display_esp_lcd *s_display;
static pocket_runner_t *s_runner;
static void pocket_lyric_stop_inner(void);
static pocket_lyric_touch_fn s_touch;
static bool s_touch_was;
static volatile bool s_tap_pending;
static volatile int s_tap_x;

/* Frame accounting, written on the runner task and read by the main
 * loop. The v8.7 crash notes could not answer "is the software
 * renderer inside its 33 ms budget?" -- the runner measures exactly
 * that, so keep the numbers instead of guessing. */
static volatile uint32_t s_ticks;
static volatile uint32_t s_tick_errors;
static volatile int32_t s_last_status;

/* The bundle handed to the runtime as its package source.
 *
 * This MUST NOT be a local of pocket_lyric_start_inner(). The runtime
 * keeps the registered context for its whole life -- pocket_runtime.h:
 * "Context storage lasts through runtime destruction"; package_source.h:
 * "the runtime reads it in place, so data stays valid and unchanged
 * until the runtime is destroyed" -- and dereferences it again whenever
 * the texture budget re-decodes an evicted texture and once more in
 * pocket_runtime_destroy().
 *
 * pocket_lyric_start_inner() runs on lifecycle_task, which deletes
 * itself the moment start/stop returns; the idle task then hands its
 * 128 KiB PSRAM stack back to the SPIRAM heap, and the next PSRAM
 * allocation -- the guest heap's next chunk, or the MP3 preload that
 * main.c issues immediately after pocket_lyric_start() -- overwrites
 * it. The runtime then read a recycled stack frame as a
 * pocket_memory_package: a wild .data and .size, i.e. memcpy() from an
 * unmapped cached address. That is the v8.5-v8.10 crash -- "Cache
 * error / MMU entry fault, PC garbage", deterministic across boots,
 * 0.5-1.5 s after the UI came up, heap integrity still OK at the last
 * check, and it appeared exactly when the lifecycle moved off the
 * never-exiting main task onto a task that deletes itself.
 *
 * Static storage: one bundle, one runtime at a time. */
static pocket_memory_package s_package;

/* Runner and lifecycle stacks. Both run the same deep Rust + QuickJS
 * call chains, so both get the same budget. */
#define LIFECYCLE_STACK_BYTES (128 * 1024)
#define RUNNER_STACK_BYTES (128 * 1024)

/* QuickJS's own recursion budget, in bytes below the SP it sees at
 * JS_UpdateStackTop(). It must stay inside the task stack that runs it:
 * js_check_stack_overflow() only throws RangeError once the JS frames
 * exceed stack_limit, so a limit larger than the task stack lets the
 * guest walk off the FreeRTOS stack into the PSRAM heap instead. The
 * old value (256 KiB) was 2.7x the runner's 96 KiB stack. The rest of
 * the stack is the Rust renderer's and the display driver's native
 * frames underneath the JS ones. */
#define GUEST_STACK_LIMIT (96 * 1024)

/* ---- touch input source over the board's CST820 reader ---- */

static uint32_t input_classes(void *context)
{
    (void)context;
    return POCKET_INPUT_CLASS_CONTACT;
}

static int32_t input_poll(void *context, pocket_input_frame_builder *builder)
{
    (void)context;
    int x = 0, y = 0;
    bool down = s_touch && s_touch(&x, &y);
    if (down && !s_touch_was) {
        s_tap_x = x;
        s_tap_pending = true;
    }
    s_touch_was = down;
    pocket_contact contact = {
        .struct_size = sizeof(contact),
        .surface = 0,
        .id = 0,
        .x = (float)x,
        .y = (float)y,
    };
    pocket_input_frame frame = {
        .struct_size = sizeof(frame),
        .contacts = down ? &contact : NULL,
        .contact_count = down ? 1 : 0,
    };
    return builder->append(builder->context, &frame);
}

static const pocket_input_source_v1 INPUT = {
    .struct_size = sizeof(INPUT),
    .classes = input_classes,
    .poll = input_poll,
};

/* OP 38 (debugStats) is one JSON snapshot of the runtime's own counters.
 * The ESP-IDF archive carries an asset block of the shape
 * {"resident":N,"bytes":N,"pending":N,"evictions":N,"rejected":N,
 * "unsupported":N} (engine/core/src/assets.rs), which is the measurement
 * that decides whether a slow frame is texture churn or raster work --
 * the v8.12.1 log could only guess. Hosts without counters omit the op,
 * so probe supports_op first; it neither executes nor invalidates.
 *
 * after_tick is the one place the host may call pocket_runtime_op: it
 * runs on the runner task after pocket_runtime_tick has returned, so the
 * call cannot overlap a tick on the same instance. The result bytes
 * expire at the next call on the runtime, so log them immediately. */
#define STATS_LOG_MAX 224

static void log_runtime_stats(void)
{
    if (!s_runtime ||
        !pocket_runtime_supports_op(s_runtime, POCKET_OP_debugStats)) {
        return;
    }
    pocket_result result = {.struct_size = sizeof(result)};
    if (pocket_runtime_op(s_runtime, POCKET_OP_debugStats, NULL, 0, &result) !=
        POCKET_STATUS_OK) {
        return;
    }
    if (result.tag == POCKET_RESULT_BYTES && result.bytes &&
        result.byte_length) {
        size_t n = result.byte_length;
        bool cut = n > STATS_LOG_MAX;
        if (cut) {
            n = STATS_LOG_MAX;
        }
        ESP_LOGI(TAG, "runtime stats %.*s%s", (int)n,
                 (const char *)result.bytes, cut ? "..." : "");
    }
}

static void diag_after_tick(int32_t status, void *context)
{
    (void)context;
    s_ticks++;
    s_last_status = status;
    if (status != POCKET_STATUS_OK) {
        s_tick_errors++;
    }
    if (s_ticks % 150 == 0) { /* 5 s at the 30 Hz cadence; wall_ms
                               * shows the real frame rate */
        static int64_t last_us;
        int64_t now_us = esp_timer_get_time();
        ESP_LOGI(TAG, "diag ticks=%u errors=%u last_status=%d wall_ms=%lld",
                 (unsigned)s_ticks, (unsigned)s_tick_errors,
                 (int)s_last_status,
                 (long long)(last_us ? (now_us - last_us) / 1000 : 0));
        last_us = now_us;
        log_runtime_stats();
    }
}

static void interrupt_guest(void *context)
{
    pocket_guest_idf_interrupt((pocket_guest_idf *)context);
}

bool pocket_lyric_running(void)
{
    return s_runner != NULL;
}

bool pocket_lyric_take_tap(int *out_x)
{
    if (!s_tap_pending) {
        return false;
    }
    s_tap_pending = false;
    *out_x = s_tap_x;
    return true;
}

void pocket_lyric_diag(pocket_lyric_diag_t *out)
{
    if (!out) {
        return;
    }
    /* Called from the main task only. pocket_lyric_stop() also runs
     * there, so s_runner cannot be torn down underneath this read. */
    out->running = s_runner != NULL;
    out->ticks = s_ticks;
    out->tick_errors = s_tick_errors;
    out->last_status = s_last_status;
    out->frames = 0;
    out->frames_skipped = 0;
    out->frame_errors = 0;
    out->max_frame_us = 0;
    if (s_runner) {
        pocket_runner_stats_t stats = {.struct_size = sizeof(stats)};
        if (pocket_runner_stats(s_runner, &stats) == ESP_OK) {
            out->frames = stats.frames;
            out->frames_skipped = stats.frames_skipped;
            out->frame_errors = stats.frame_errors;
            out->max_frame_us = stats.max_frame_us;
        }
    }
}

static esp_err_t pocket_lyric_start_inner(esp_lcd_panel_handle_t panel,
                             esp_lcd_panel_io_handle_t io,
                             pocket_lyric_touch_fn touch)
{
    if (s_runner) {
        return ESP_OK;
    }
    s_touch = touch;
    s_touch_was = false;
    s_tap_pending = false;
    s_ticks = 0;
    s_tick_errors = 0;
    s_last_status = POCKET_STATUS_OK;

    const pocket_display_esp_lcd_config display_config = {
        .struct_size = sizeof(display_config),
        .panel = panel,
        .io = io,
        .width = PANEL_W,
        .height = PANEL_H,
        /* Staged presentation (v8.12): full-frame render buffers in
         * PSRAM, presenter copies flushed rows into DMA transfer
         * buffers. The direct strip path (v8.11) showed moving
         * coloured noise lines at strip seams on device -- in-place
         * byte-swap of DMA strips interacting with partial-refresh
         * regions is the prime suspect; staged mode never mutates
         * the render buffer and swaps during the copy. */
        .strip_rows = PANEL_H,
        .buffer_count = 2,
        .frame_buffer_budget = (size_t)PANEL_W * PANEL_H * 2 * 2,
        /* CO5300 takes RGB565 big-endian on the wire (see
         * display_flush in main.c). */
        .byte_swap = true,
        .transfer_rows = STRIP_ROWS,
        .buffer_caps = MALLOC_CAP_SPIRAM,
        .presenter_core = 0,
        /* Below the audio tasks (7): a delayed presenter costs display
         * latency, a preempted decode burst costs an audible underrun. */
        .presenter_priority = 6,
    };
    /* Two full frames of PSRAM (368*448*2*2 = 644 KiB) on top of the
     * MP3 preload and the guest heap. Log the headroom: if create()
     * fails on allocation the UI silently drops to the native fallback,
     * and the largest free block is what decides it. */
    ESP_LOGI(TAG, "display: staged %dx%d x%d buf, %d-row transfers; "
                  "free psram=%u largest=%u int=%u",
             PANEL_W, PANEL_H, 2, STRIP_ROWS,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    s_display = pocket_display_esp_lcd_create(&display_config);
    if (!s_display) {
        ESP_LOGE(TAG, "display adapter create failed: free psram=%u "
                      "largest=%u (need %u aligned x2), int=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                 (unsigned)((size_t)PANEL_W * PANEL_H * 2),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return ESP_FAIL;
    }

    pocket_runtime_config config = {
        .struct_size = sizeof(config),
        .host_abi = pocket_profile.host_abi,
        .tick_hz = pocket_profile.tick_hz,
        .heap_limit = 4 * 1024 * 1024,
        .frame_buffer_budget = pocket_display_esp_lcd_buffer_bytes(s_display),
        .profile = pocket_profile.facts,
    };
    memcpy(config.profile_hash, pocket_profile.profile_hash, 32);
    s_runtime = pocket_runtime_create(&config);
    if (!s_runtime) {
        ESP_LOGE(TAG, "runtime create failed");
        goto fail;
    }
    /* Decoded phrase textures: keep about two cards resident. */
    pocket_runtime_set_texture_budget(s_runtime, 512 * 1024);

    const pocket_guest_idf_config guest_config = {
        .heap_limit = 4 * 1024 * 1024,
        .stack_limit = GUEST_STACK_LIMIT,
        .prefer_psram = true,
    };
    s_guest = pocket_guest_idf_create(&guest_config);
    if (!s_guest) {
        ESP_LOGE(TAG, "guest create failed");
        goto fail;
    }

    /* Static, not a local: see s_package above. */
    s_package = (pocket_memory_package){
        .data = pocketjs_bundle_lyric.data,
        .size = pocketjs_bundle_lyric.size,
        .flags = 0,
    };
    int32_t status;
    status = pocket_runtime_set_guest(s_runtime, pocket_guest_idf_vtable(),
                                      s_guest);
    if (status == POCKET_STATUS_OK) {
        status = pocket_runtime_set_package_source(
            s_runtime, pocket_memory_package_vtable(), &s_package);
    }
    if (status == POCKET_STATUS_OK) {
        status = pocket_runtime_add_input_source(s_runtime, &INPUT, NULL);
    }
    if (status == POCKET_STATUS_OK) {
        status = pocket_runtime_add_display(
            s_runtime, pocket_display_esp_lcd_vtable(), s_display,
            POCKET_RENDERER_SOFTWARE);
    }
    if (status == POCKET_STATUS_OK) {
        status = pocket_runtime_boot(s_runtime);
    }
    if (status != POCKET_STATUS_OK) {
        ESP_LOGE(TAG, "boot status=%d: %s", (int)status,
                 pocket_guest_idf_error(s_guest));
        goto fail;
    }

    pocket_runner_config_t runner_config;
    pocket_runner_config_defaults(&runner_config);
    runner_config.task_stack_bytes = RUNNER_STACK_BYTES;
    runner_config.task_stack_caps = MALLOC_CAP_SPIRAM;
    runner_config.task_core = 1;
    runner_config.after_tick = diag_after_tick;
    runner_config.interrupt = interrupt_guest;
    runner_config.user_data = s_guest;
    esp_err_t err = pocket_runner_start(s_runtime, &runner_config, &s_runner);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "runner start: %s", esp_err_to_name(err));
        goto fail;
    }
    ESP_LOGI(TAG, "lyric UI running (PocketJS bundle %u bytes)",
             (unsigned)pocketjs_bundle_lyric.size);
    return ESP_OK;

fail:
    pocket_lyric_stop_inner();
    return ESP_FAIL;
}

static void pocket_lyric_stop_inner(void)
{
    if (s_runner) {
        esp_err_t err = pocket_runner_stop(s_runner);
        if (err != ESP_OK) {
            /* Timeout leaves ownership with us; retry the join. */
            ESP_LOGW(TAG, "runner stop: %s, retrying", esp_err_to_name(err));
            err = pocket_runner_stop(s_runner);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "runner stop failed: %s", esp_err_to_name(err));
            return; /* keep everything live rather than free under it */
        }
        s_runner = NULL;
    }
    if (s_runtime) {
        pocket_runtime_destroy(s_runtime);
        s_runtime = NULL;
    }
    if (s_guest) {
        pocket_guest_idf_destroy(s_guest);
        s_guest = NULL;
    }
    if (s_display) {
        pocket_display_esp_lcd_destroy(s_display);
        s_display = NULL;
    }
}

/* Runtime create/boot/destroy run deep Rust call chains; the IDF
 * main task stack (3584 B default, 32 KiB here) is not the place
 * for them -- v8.4 overflowed it and corrupted the heap inside
 * pocket_runtime_create. Run lifecycle on a dedicated task with a
 * 128 KiB PSRAM stack and block the caller until done.
 *
 * Nothing registered with the runtime may point into this task's
 * stack: the task deletes itself before the runtime is destroyed and
 * the idle task frees the stack back to the SPIRAM heap. Every context
 * handed to pocket_runtime_* is therefore static or heap-owned
 * (s_package, s_display, s_guest, INPUT). */
typedef struct {
    esp_lcd_panel_handle_t panel;
    esp_lcd_panel_io_handle_t io;
    pocket_lyric_touch_fn touch;
    bool start;
    esp_err_t result;
    SemaphoreHandle_t done;
} lifecycle_job_t;

static void lifecycle_task(void *arg)
{
    lifecycle_job_t *job = arg;
    if (job->start) {
        job->result = pocket_lyric_start_inner(job->panel, job->io, job->touch);
    } else {
        pocket_lyric_stop_inner();
        job->result = ESP_OK;
    }
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static esp_err_t lifecycle_run(lifecycle_job_t *job)
{
    job->done = xSemaphoreCreateBinary();
    if (!job->done) {
        return ESP_FAIL;
    }
    BaseType_t ok = xTaskCreateWithCaps(lifecycle_task, "pocket_life",
                                        LIFECYCLE_STACK_BYTES, job, 5, NULL,
                                        MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        vSemaphoreDelete(job->done);
        return ESP_FAIL;
    }
    xSemaphoreTake(job->done, portMAX_DELAY);
    vSemaphoreDelete(job->done);
    return job->result;
}

esp_err_t pocket_lyric_start(esp_lcd_panel_handle_t panel,
                             esp_lcd_panel_io_handle_t io,
                             pocket_lyric_touch_fn touch)
{
    lifecycle_job_t job = {.panel = panel, .io = io, .touch = touch,
                           .start = true};
    return lifecycle_run(&job);
}

void pocket_lyric_stop(void)
{
    lifecycle_job_t job = {.start = false};
    lifecycle_run(&job);
}

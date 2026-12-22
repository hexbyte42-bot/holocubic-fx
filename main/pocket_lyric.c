#include "pocket_lyric.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pocket/display_esp_lcd.h"
#include "pocket/guest_idf.h"
#include "pocket/package_source.h"
#include "pocket/runner.h"
#include "pocket_profile.h"
#include "pocketjs_bundle_lyric.h"

static const char *TAG = "pocket_lyric";

#define PANEL_W 368
#define PANEL_H 448
#define STRIP_ROWS 40 /* matches the BSP max_transfer_sz in main.c */

static pocket_runtime *s_runtime;
static pocket_guest_idf *s_guest;
static pocket_display_esp_lcd *s_display;
static pocket_runner_t *s_runner;
static void pocket_lyric_stop_inner(void);
static pocket_lyric_touch_fn s_touch;
static bool s_touch_was;
static volatile bool s_tap_pending;
static volatile int s_tap_x;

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

static void diag_after_tick(int32_t status, void *context)
{
    (void)context;
    static uint32_t ticks;
    if (++ticks % 5 == 0) {
        ESP_LOGI(TAG, "diag tick=%u status=%d", (unsigned)ticks, (int)status);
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

    const pocket_display_esp_lcd_config display_config = {
        .struct_size = sizeof(display_config),
        .panel = panel,
        .io = io,
        .width = PANEL_W,
        .height = PANEL_H,
        .strip_rows = STRIP_ROWS,
        .buffer_count = 2,
        .frame_buffer_budget = PANEL_W * STRIP_ROWS * 2 * 2,
        /* CO5300 takes RGB565 big-endian on the wire (see
         * display_flush in main.c). */
        .byte_swap = true,
    };
    s_display = pocket_display_esp_lcd_create(&display_config);
    if (!s_display) {
        ESP_LOGE(TAG, "display adapter create failed");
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
        .stack_limit = 256 * 1024,
        .prefer_psram = true,
    };
    s_guest = pocket_guest_idf_create(&guest_config);
    if (!s_guest) {
        ESP_LOGE(TAG, "guest create failed");
        goto fail;
    }

    pocket_memory_package package = {
        .data = pocketjs_bundle_lyric.data,
        .size = pocketjs_bundle_lyric.size,
        .flags = 0,
    };
    int32_t status;
    status = pocket_runtime_set_guest(s_runtime, pocket_guest_idf_vtable(),
                                      s_guest);
    if (status == POCKET_STATUS_OK) {
        status = pocket_runtime_set_package_source(
            s_runtime, pocket_memory_package_vtable(), &package);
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
    runner_config.task_stack_bytes = 96 * 1024;
    runner_config.task_stack_caps = MALLOC_CAP_SPIRAM;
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
 * 128 KiB PSRAM stack and block the caller until done. */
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
                                        128 * 1024, job, 5, NULL,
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

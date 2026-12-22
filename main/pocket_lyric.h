#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"

/* PocketJS lyric UI (pocket/app.tsx, bundle pocket/lyric.pkb).
 *
 * The runtime owns the panel while it runs: start() registers the
 * display adapter on the already-initialised panel/IO and boots the
 * bundle on the runner task; stop() joins that task and destroys
 * runtime, guest and adapter (which unregisters its panel IO
 * callback), so the native modes can draw again. Music stays
 * native (lyric.c); taps reach both sides -- the app seeks its
 * clock, and pocket_lyric_take_tap() hands the same tap to the
 * main loop to seek the music. */

/* Reads the touch controller; true while pressed, panel-space
 * coordinates. Called from the runner task while running. */
typedef bool (*pocket_lyric_touch_fn)(int *out_x, int *out_y);

esp_err_t pocket_lyric_start(esp_lcd_panel_handle_t panel,
                             esp_lcd_panel_io_handle_t io,
                             pocket_lyric_touch_fn touch);
void pocket_lyric_stop(void);
bool pocket_lyric_running(void);

/* Consume one tap (press edge) seen by the input source. */
bool pocket_lyric_take_tap(int *out_x);

/* Frame accounting since start(), read from the main task. max_frame_us
 * is the slowest tick the runner measured: the answer to "is the
 * software renderer inside its 33 ms budget?". */
typedef struct {
    bool running;
    uint32_t ticks;          /* after_tick callbacks */
    uint32_t tick_errors;    /* ticks whose status was not OK */
    int32_t last_status;
    uint32_t frames;         /* frames the runner completed */
    uint32_t frames_skipped; /* cadence slots dropped as lag */
    uint32_t frame_errors;
    uint32_t max_frame_us;
} pocket_lyric_diag_t;

void pocket_lyric_diag(pocket_lyric_diag_t *out);

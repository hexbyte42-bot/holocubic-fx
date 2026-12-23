# v8.12 review + host-side follow-ups (v8.12.1)

Reviewed the two v8.12 changes against the two reported problems. Both
are structurally right; one of them (lyric sync) was still half-fixed,
and the other (noise lines) is unverifiable without a panel. This pass
adds what was missing on the host side. **No PocketJS component and no
bundle was touched** — `pocket/lyric.pkb` is unchanged, so nothing here
needs Bun or a pocketjs checkout.

## 1. 歌词不同步 — v8.12 fixes the drift, not the offset

### Verified: the wall-clock change is real and in the firmware

`pocket/app.tsx` swapped `virtualNow()` for `Date.now()` as the song
clock, with a fallback if `Date.now()` ever reads frozen. The embedded
bundle carries it — checked against `pocket/lyric.pkb` directly:

```
useWall     -> 4 hits   (offset 181725 …)   inside the JS source section
wall0       -> 5 hits
baseClock   -> 3 hits
Date.now    -> 1 hit
baseVirtual -> 0 hits   (gone)
```

Section 3 (`kind=3`, 1440..189111) is the JS source the guest evaluates,
so the new clock is what runs on the device.

The diagnosis is also correct: `virtualNow()` advances one frame slot per
*rendered* frame, so at the measured ~70–150 ms/frame (`after_tick` never
reached 15 ticks in ~1.5 s on v8.7) virtual time runs at roughly a third
of real time and the cards fall progressively behind the music. Wall
clock removes the drift by construction.

`Date.now()` is safe to rely on here: `pocket_guest_idf_create()` uses a
plain `JS_NewContext()`, and neither `components/pocket_guest_quickjs/src/guest.c`
nor `generated/guest.c` touches `Date` — the only clock-related global the
binding installs is `__simHz`. So `Date.now()` reaches quickjs-ng's
`gettimeofday()`, which ESP-IDF's newlib backs with `esp_timer_get_time()`
plus the RTC offset: monotonic since boot at millisecond resolution,
called once per frame (all the reactive getters read the `now()` signal,
not `clock()`).

### What was still wrong: a constant offset

Drift is only half of "不同步". The two clocks did not share a zero:

| clock | zero instant |
| --- | --- |
| cards | the app's first `onFrame`, i.e. during/right after `pocket_runtime_boot()` |
| music | the first sample reaching the ES8311, i.e. after `bsp_audio_codec_speaker_init()` + `esp_codec_dev_open()` + I2S DMA priming |

`main.c` called `pocket_lyric_start()` and *then* `lyric_music_start()`,
so the whole codec bring-up (tens to a couple hundred ms, and variable)
sat between the two zeros. The cards led the vocal by that amount —
constantly, from the first phrase. Wall-clock-vs-virtual-clock made no
difference to it.

### Fix: arm the player before the UI, release it on the first tick

`lyric_music_start_gated()` brings the codec up immediately and then holds
the *first sample*, not the bring-up. `main.c` releases the hold when the
runner reports its first tick — the same tick whose guest frame captured
`wall0` (`onFrame` runs before `after_tick`):

```c
mp3_player_preload();
lyric_music_start_gated(0.0);      /* ES8311 + I2S come up during the boot */
pocket_lyric_start(...);           /* QuickJS evaluates; runner starts */
lyric_start_us = esp_timer_get_time();
music_gated = true;
music_gate_deadline_us = lyric_start_us + 2000000;
...
if (mode == 0 && music_gated) {
    bool release = !pocket_lyric_running() || now > music_gate_deadline_us;
    if (!release) { pocket_lyric_diag_t gd; pocket_lyric_diag(&gd);
                    release = gd.ticks >= 1; }
    if (release) { lyric_music_release(); music_gated = false;
                   lyric_start_us = esp_timer_get_time(); }
}
```

Both lyric entry points (boot and Bad Apple → lyric) arm the same way.
The hold is bounded (`MP3_GATE_TIMEOUT_MS`/`LY_GATE_TIMEOUT_MS` = 3 s),
re-checks `s_stop` every 50 ms so a stop during the gate still joins
promptly, and releases immediately if the PocketJS UI failed to start —
so every degradation path is "music starts late", never "no music".

Residual offset after this: the main loop's 10 ms granularity plus the
I2S DMA depth, i.e. roughly 20–40 ms with the cards leading. That is
inside the usual audio-lead tolerance (~45 ms); the previous 100–250 ms
was not.

A side effect worth keeping: `lyric_start_us` is now stamped at the
release instant, so the native tap-seek arithmetic (`pos = (now -
lyric_start_us)/1e6`) and the app's own `songPos()` agree to within that
same 20–40 ms — before, they disagreed by the codec bring-up time, so a
tap put the cards and the music at slightly different positions.

## 2. 乱线 — v8.12's staged switch is the right structure; hardened, not replaced

The direct (v8.11) path mutated the DMA strip in place:

```c
/* flush(), non-staged */
swap_pixel_bytes(pixels, (size_t)r->height * d->config.width * 2);
esp_lcd_panel_draw_bitmap(..., pixels);
```

With `strip_rows = 40`, `buffer_count = 2` and `descriptor.height = 448`,
a 40-row strip buffer is recycled for a *different* row band every
acquire, while `identity()` reports the same buffer identity (`.buffer =
1`) and the descriptor advertises `POCKET_DISPLAY_FRAME_STORAGE |
POCKET_DISPLAY_PARTIAL_REFRESH` with `refresh_height = 1`. So a row the
runtime did not re-render this frame can still be inside a flushed region
— and gets byte-swapped a second time. RGB565 with its two bytes
exchanged is exactly "random colours", the damage set changes every
frame, and `window_y_alignment = 1` allows a damage region one row tall:
**full-width 1-px lines of garbage at varying rows.** Staged mode removes
the whole class — the render buffer holds a complete frame in PSRAM,
`flush()` never writes to it, and the swap happens during the copy into
the DMA transfer buffer.

Verified the v8.12 staged config against the adapter's `create()`
contract — it is valid:

- `strip_rows == height == 448` (required when `transfer_rows != 0`) ✔
- `transfer_rows = 40 <= height` ✔, `column_alignment = 0` ✔
- `capacity * buffer_count = 368*448*2*2 = 659456 <= frame_buffer_budget` ✔ (exact)
- transfer size `368*40*2 = 29440` == `main.c`'s `max_transfer_sz` ✔
- `b->spans` is `calloc(strip_rows=448)`; `flush()` writes `spans[0..count)`
  and `count <= 448` because regions are validated disjoint, ordered,
  full-width and within `region.height` ✔
- `copy_rows()` collapses to one `copy_swapped()` of `rows*736` bytes for
  full-width spans; both pointers are 4-byte aligned (128-byte-aligned
  transfer buffer, `stride = 736`) ✔
- `present()`'s double transfer buffer awaits `t->target` before reuse ✔

### What I changed around it

- **Priority collision.** v8.12 put the presenter at 6, which is where
  v8.11 had put the audio tasks. Equal-priority tasks only exchange at
  the 1 ms tick, so a presenter memcpy burst (~330 KB of PSRAM reads per
  frame) could sit on the decode task. Audio is now **7**, presenter
  **6**, runner **5**, main **1** — a strict order, with the reasoning
  that a late presenter costs display latency while a preempted decode
  burst costs an audible underrun.
- **The 644 KiB PSRAM ask is now logged, not silent.** Staged mode moves
  the render buffers from 58 880 B of internal DMA RAM to 2 × 329 728 B
  of PSRAM, on top of the 3.0 MB preload and the guest heap. If either
  aligned allocation fails, `create()` returns NULL and the firmware
  quietly drops to the native lyric UI — a big behavioural change with
  only one line to explain it. Free size *and* largest free block are now
  logged before the attempt and again in the failure path.
- **One-shot presenter stack probe.** The presenter is the one new
  resource staged mode adds, and it calls `esp_lcd_panel_draw_bitmap` →
  the CO5300 vendor driver → `tx_param`/`tx_color` → the SPI HAL on the
  adapter's fixed `PRESENTER_STACK_BYTES = 4096` internal stack. An
  overflow there would reproduce the exact symptom staged mode is meant
  to remove. `main.c` logs its high-water mark once, ~3 s in
  (`pocket_lcd stack free=… of 4096`). If that number is small, the fix
  is a local bump of `PRESENTER_STACK_BYTES` in the vendored adapter.
  This is the only `xTaskGetHandle()` left, and it runs once per boot.

### Still open, needs the panel

Staged presentation runs **unsynchronised**: `wait_refresh` is not set,
so `present()` sends rows as fast as the DMA drains without waiting for
the panel's scan. That is a tear risk (a moving boundary between two
frames — *valid* pixels, unlike the random-colour lines reported), and it
is what the adapter's `late`/`unsynced` counters exist for. Adding
`wait_refresh` needs the CO5300's TE signal, which this BSP does not
currently expose through `bsp_display_new()`. Left alone deliberately.

## 3. What to read off the next flash

```
display: staged 368x448 x2 buf, 40-row transfers; free psram=… largest=… int=…
mp3_player: codec armed; holding the first sample for the UI clock
mp3_player: released after N ms          <- want N small, and before the first tick log
holocubic-fx: lyric clock zero, music released
holocubic-fx: pocket_lcd stack free=X of 4096   <- want X comfortably > 1024
pocket_lyric: diag ticks=150 errors=0 last_status=0 wall_ms=M   <- M ~ 5000 at 30 Hz
holocubic-fx: diag … frames=F skip=S ferr=0 max=Tus
```

- `wall_ms` per 150 ticks: ~5000 means the cadence is met; the v8.7
  evidence says expect 10 000–15 000, i.e. the renderer is still 2–3×
  over budget even with render and DMA overlapped.
- `max=Tus` vs 33 333: the frame-budget answer the v8.10 notes listed as
  unmeasured.
- `skip=S`: cadence slots dropped as lag.
- `terr`/`ferr` non-zero, or `last_status != 0`: the runtime is rejecting
  frames — check the 644 KiB PSRAM allocation logged above first.
- Noise lines gone but a *tear* line visible: expected without
  `wait_refresh`; that is the next step, not a regression.
- `pocket_lcd stack free` small: bump `PRESENTER_STACK_BYTES`.

## 4. Files changed in this pass

```
main/main.c          v8.12.1; arm the lyric player before the UI and
                     release it on the runner's first tick; one-shot
                     presenter stack probe
main/lyric.c/.h      lyric_music_start_gated() / lyric_music_release();
                     synth path gated the same way; priority 7
main/mp3_player.c/.h mp3_player_start_gated() / mp3_player_release();
                     bounded gate_wait() that honours stop; priority 7
main/badapple.c/.h   priority 7
main/pocket_lyric.c  staged-mode PSRAM diagnostics (free + largest block,
                     before and on failure); presenter priority comment;
                     STRIP_ROWS comment now says transfer rows
```

`pocket/app.tsx`, `pocket/lyric.pkb`, `pocket/pocket.host.config.ts` and
every `components/` file are unchanged from v8.12.

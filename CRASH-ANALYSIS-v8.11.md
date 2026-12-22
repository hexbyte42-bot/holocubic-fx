# holocubic-fx v8.11 — crash root cause and fix

Follows `CRASH-NOTES-v8.10.md`. Conclusion: the v8.5–v8.10 crash is a
**dangling package-source context** in `main/pocket_lyric.c`. The
flash/cache hypothesis behind v8.10's MP3 preload is not the cause; the
preload actually made the crash fire *sooner*. Everything below is a
source change in `main/` — no vendored component was touched.

## 1. Root cause

`pocket_runtime_set_package_source()` takes a `void *context` that the
runtime keeps for its whole life. The contracts say so twice:

- `components/pocket_runtime/include/pocket_runtime.h`:
  *"Context storage lasts through runtime destruction."*
- `components/pocket_runtime/include/pocket/package_source.h`:
  *"A whole bundle in memory. The runtime reads it in place, so data
  stays valid and unchanged until the runtime is destroyed."*

Every function of `pocket_memory_package_vtable()`
(`components/pocket_runtime/src/package_source.c`) dereferences that
context on each call:

```c
static int32_t length(void *context, size_t *out) {
  pocket_memory_package *source = context;
  ...
  *out = source->size;
}
static int32_t read_range(void *context, size_t offset, uint8_t *out, ...) {
  pocket_memory_package *source = context;
  ...
  memcpy(out, source->data + offset, *size);
}
```

v8.10 registered a **stack local**:

```c
static esp_err_t pocket_lyric_start_inner(...)      /* runs on lifecycle_task */
{
    ...
    pocket_memory_package package = {                /* <-- local */
        .data = pocketjs_bundle_lyric.data,
        .size = pocketjs_bundle_lyric.size,
        .flags = 0,
    };
    ...
    pocket_runtime_set_package_source(s_runtime,
        pocket_memory_package_vtable(), &package);   /* <-- retained */
    ...
}
```

and the task that owns that stack deletes itself immediately:

```c
static void lifecycle_task(void *arg)
{
    ...
    job->result = pocket_lyric_start_inner(...);
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);              /* stack freed by the idle task */
}
```

`lifecycle_task` is created with `xTaskCreateWithCaps(..., 128 * 1024,
..., MALLOC_CAP_SPIRAM)`, so the block the runtime is still pointing at
is **128 KiB of PSRAM that goes straight back into the SPIRAM heap**
while `s_runtime` lives on. From then on `package.data` and
`package.size` are whatever the next owner of that memory wrote.

### Why it fires ~0.5–1.5 s after boot, deterministically

`pocket_lyric_start()` returns and `main.c` immediately does:

```c
mp3_player_preload();               /* heap_caps_malloc(3.0 MB, MALLOC_CAP_SPIRAM) */
...
lyric_music_start(0.0);             /* codec init, decoder state, PCM buffer */
```

and in parallel the QuickJS guest heap (`prefer_psram = true`,
`components/pocket_guest_quickjs/src/guest.c:guest_malloc`) allocates a
new chunk on nearly every frame. A 128 KiB free PSRAM block is exactly
the size class those allocations want, so it is recycled within a
handful of ticks. The allocator sequence is identical on every boot —
hence *"deterministic across boots (near-identical registers)"*.

Once the block is reused, the next time the runtime consults the source
it reads a garbage `.data` and a garbage `.size`:

- `read_range()` does `memcpy(out, <wild pointer> + offset, <wild
  size>)`. If the wild pointer still lands inside the cache-mapped
  window but the length runs off the end of the PSRAM mapping, the
  access hits an unmapped MMU entry → **`Cache error / MMU entry
  fault`, PC garbage** (v8.7, v8.8).
- If the wild size is small, the memcpy instead scribbles over live
  PSRAM heap blocks → **heap-poisoning BREAK/assert with no
  `CORRUPT HEAP` line** (v8.6), and `LoadStoreAlignment` / heap-metadata
  corruption (v8.4/v8.5 family).
- If the recycled bytes happen to be zero, the runtime jumps through a
  NULL-ish function pointer → **`IllegalInstruction`, PC in zeroed
  region, backtrace corrupted** (v8.5).

That covers every distinct panic flavour in the timeline with one
defect, which is why chasing them individually (heap poisoning, buffer
caps, flash timing) kept producing a new symptom instead of a fix.

### Why it only appeared in v8.5

In v8.4 `pocket_lyric_start_inner()` ran on the **IDF main task**. That
task never exits, so `&package` stayed valid forever and this bug was
invisible — v8.4 died earlier, inside `pocket_runtime_create()`, from
the 3584 B default main stack. The v8.5 fix ("runtime lifecycle on a
dedicated 128 KiB PSRAM-stack task") solved the stack overflow and, in
the same move, put the retained context on a stack that is freed while
the runtime is alive. Every version from v8.5 on inherited it.

### Why the mp3 correlation is a red herring

The crash always landed near *"mp3 frames=20 / first refill"*, which
pointed at `esp_partition_read`. It is the wrong signal: starting the
player is simply the event that churns the PSRAM heap right after the
lifecycle stack is freed. Supporting evidence from the notes themselves:

- **v8.8** moved the MP3 PCM and input buffers from PSRAM to internal
  DMA RAM — the flash reads and their sizes were unchanged in shape, yet
  the crash persisted. If the streaming buffer were the trigger, moving
  it would have moved the crash.
- **v8.10**'s preload removes *all* playback-time flash reads and the
  crash was still expected — because a 3 MiB PSRAM allocation issued
  microseconds after `pocket_lyric_start()` returns is the fastest
  possible way to recycle the dead stack block.
- The "Cache error" wording fit the flash hypothesis, but a
  cache-disabled access and an unmapped-MMU-entry access report through
  the same ESP32-S3 `Cache error` exception; only the second matches
  *"PC garbage, registers full of byte-swapped-looking values"* with
  *"heap integrity OK, free PSRAM 6.18 MB"* one check earlier.

## 2. The fix

`main/pocket_lyric.c` — the context is now a file-scope static with the
runtime's lifetime:

```c
/* Static storage: one bundle, one runtime at a time. */
static pocket_memory_package s_package;
...
    s_package = (pocket_memory_package){
        .data = pocketjs_bundle_lyric.data,
        .size = pocketjs_bundle_lyric.size,
        .flags = 0,
    };
    ...
    pocket_runtime_set_package_source(s_runtime,
        pocket_memory_package_vtable(), &s_package);
```

`lifecycle_task`'s comment now states the invariant explicitly: nothing
registered with the runtime may point into its stack. All four contexts
are audited and safe:

| registration | context | storage |
| --- | --- | --- |
| `set_package_source` | `&s_package` | file static (**was a local — the bug**) |
| `set_guest` | `s_guest` | heap, destroyed after `pocket_runtime_destroy` |
| `add_display` | `s_display` | heap, destroyed after `pocket_runtime_destroy` |
| `add_input_source` | `&INPUT`, ctx `NULL` | `static const` |

The other configs passed from that stack (`pocket_runtime_config`,
`pocket_display_esp_lcd_config`, `pocket_guest_idf_config`,
`pocket_runner_config_t`) are all copied by the callee, and
`pocket_input_frame_builder.append` copies too (*"append copies a
driver's contributions before returning"*), so `input_poll`'s locals are
fine.

## 3. Second latent defect fixed with it: the QuickJS stack limit

```c
/* before */                                  /* after */
.stack_limit = 256 * 1024,                    #define GUEST_STACK_LIMIT (96 * 1024)
runner_config.task_stack_bytes = 96 * 1024;   runner_config.task_stack_bytes = 128 * 1024;
```

`JS_SetMaxStackSize()` bounds only the **JS** frames, measured from the
SP at `JS_UpdateStackTop()`. A 256 KiB limit on a task with a 96 KiB
stack means `js_check_stack_overflow()` never throws before the guest
walks off the end of the FreeRTOS stack into the PSRAM heap — the same
failure signature as the bug above, from a different direction. The v8.7
high-water mark (89 K free of 96 K) says it was not the trigger here,
but it was one deep recursion away. The limit is now inside the task
stack, with the remainder left for the Rust renderer and display driver
frames underneath the JS ones.

## 4. Other fixes in this pass

Not the crash, but real and cheap:

- **`mp3_player_stop()` / `lyric_music_stop()` / `ba_music_stop()` now
  join their task** (binary semaphore given as the task's last act,
  before the running flag is cleared so the joiner can never delete the
  semaphore underneath it). Previously a stop only set a flag, so
  `main.c` papered over the codec handover with `vTaskDelay(150)`; both
  delays are gone. A stop/start pair could also degrade into a *seek*
  on a task that was about to exit — silent lyric mode.
- **`lyric_music_start()` now branches on `mp3_player_preload()`, not
  `mp3_player_available()`.** A failed 3 MiB preload used to fall into
  `mp3_player_start()`, which returned without starting anything: no
  MP3 *and* no synth fallback.
- **Audio tasks run at priority 6, one above the runner's 5**
  (`mp3_player`, `lyric_music`, `ba_music`). Equal priority let a
  30 Hz software-render frame preempt a decode burst and underrun the
  I2S DMA — part of the "music audible but choppy" report that was
  blamed entirely on cache-disable stalls.
- **minimp3 decoder state moved from PSRAM to internal RAM.** It is
  touched on every IMDCT butterfly; octal-PSRAM latency there lengthens
  each decode burst.
- **MP3 diag log reduced from every 20 frames (~0.5 s) to every 200
  (~5 s)** and its counter moved out of a function static so it restarts
  with each play session. One blocking UART line per half second was a
  measurable share of the audio task's budget.
- **`main.c`'s 250 ms diag no longer calls `xTaskGetHandle()`** — that
  suspends the scheduler and walks every task list, four times a second,
  inside the runner's frame budget. The diag is now 1 s and reads the
  runner's own counters.

## 5. Measuring the remaining suspect instead of guessing

The notes list *"Software renderer full-screen 368x448 at 30Hz +
QuickJS may simply be heavy: frame time vs 33 ms budget unmeasured on
device"*. It is now measured. `pocket_runner_stats()` already tracks
what was needed; `pocket_lyric_diag()` exposes it:

```
diag free int=… psram=… hwm main=… | ticks=… terr=… status=… frames=… skip=… ferr=… max=…us
```

`max=…us` is the slowest tick since start. Read it against the 33 333 µs
budget; `skip=` counts cadence slots the runner dropped as lag. The v8.7
evidence (`after_tick` never reached 15 ticks in ~1.5 s) says this is
~70–150 ms per frame, i.e. 3–4× over budget — a performance problem, not
a crash, and it should be confirmed on the fixed build before acting.

If it confirms, the next step is the display adapter's **staged
presentation**, which exists for exactly this case
(`components/pocket_display_esp_lcd/include/pocket/display_esp_lcd.h`):
the current config (`strip_rows = 40`, `transfer_rows = 0`) forces
acquire → render → flush → *wait for DMA* per 40-row strip, fully
serialized, out of 58 880 B of internal DMA RAM. Staged mode
(`strip_rows = height = 448`, `transfer_rows = 40`,
`buffer_caps = MALLOC_CAP_SPIRAM`, `frame_buffer_budget` raised to
`368*448*2*2`) renders the whole frame into PSRAM while a presenter task
copies and submits 40-row strips through two internal DMA buffers, so
rendering and DMA overlap. Left out of this pass on purpose: it is a
behaviour change that needs a panel in front of it, and it is not the
crash.

## 6. Suspects from the notes, closed

- **`on_color_trans_done` replacement.** The adapter registers its own
  callback and clears it in `pocket_display_esp_lcd_destroy()`, so a BSP
  callback is not restored after a mode switch. Verified harmless for
  this firmware: `main.c` never uses `bsp_display_lock()` and its native
  `display_flush()`/`panel_clear()` paths need no completion callback —
  `panel_clear()` uses the `esp_lcd_panel_io_tx_param(io, -1, NULL, 0)`
  barrier (added v8.9) before freeing its strip. Not the crash.
- **Flash operations vs. the runner's PSRAM stack.** The runner and
  lifecycle stacks stay in PSRAM. A task with a PSRAM stack is stalled
  correctly by ESP-IDF's flash-op protocol; the restriction is that such
  a task must not *initiate* a flash operation, and neither the runner
  nor the guest does. The remaining flash traffic while the UI runs is
  NVS (`batt_log_save()` every 60 s, `volume_save()` on a change) —
  standard practice with PSRAM-stacked UI tasks, left alone.
- **FPU context.** The ESP-IDF FreeRTOS ports save and restore the FPU
  context lazily per task; minimp3 and QuickJS/Rust coexisting on both
  cores is supported. Not a defect.
- **Heap limits.** `heap_limit` 4 MiB (runtime) + 4 MiB (guest) + 512 KiB
  textures are limits, not reservations. Free PSRAM was 6.18 MB with the
  UI running; the preload takes 3.0 MB, leaving ~3.2 MB — the limits are
  unreachable but harmless, and both allocators fall back to internal
  RAM on failure. Left as-is.

## 7. Files changed

```
main/pocket_lyric.c   s_package static (root cause); guest stack limit;
                      runner stack 128 KiB; tick accounting; diag accessor
main/pocket_lyric.h   pocket_lyric_diag_t / pocket_lyric_diag()
main/mp3_player.c     joining stop; priority 6; decoder state internal;
                      quieter diag; corrected preload rationale
main/mp3_player.h     stop()/preload() contracts
main/lyric.c          joining stop; priority 6; preload-gated MP3 path
main/lyric.h          stop() contract
main/badapple.c       joining stop; priority 6
main/badapple.h       stop() contract
main/main.c           v8.11; runner-stats diag without xTaskGetHandle;
                      codec-handover delays removed
```

## 8. What to check on the bench

1. Boot, stay in lyric mode past the old failure point (~2 s). The
   crash should be gone; if anything still faults, the panic will now
   name a different cause instead of a recycled stack frame.
2. Read the 1 s `diag` line: `max=…us` answers the frame-budget
   question, `terr=`/`ferr=` should stay 0, `status=0`.
3. Listen for the choppy audio. Priority 6 + internal decoder state +
   preload should remove it; if it survives, it is I2S DMA sizing in the
   BSP, not contention.
4. Cycle BOOT through lyric → effects → Bad Apple → lyric a few times.
   This exercises the synchronous stops and `pocket_lyric_stop()`'s
   `pocket_runtime_destroy()`, which also dereferences the package
   source — the second place the old dangling pointer would have bitten.

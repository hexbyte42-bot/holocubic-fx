# Reference: M5Stack StopWatch (pocket-targets) vs holocubic-fx

Pulled pocket-nexus/pocket-targets (depth 1, 2026-12-23). The
m5stack-stopwatch target is the closest proven reference: ESP32-S3,
CO5300 QSPI AMOLED (466x466), CST820 touch -- same panel/touch family
as the Waveshare S3-1.8 (368x448). Its host entry
(targets/m5stack-stopwatch/host/main.c) composes pocket_app with:

| knob | StopWatch (proven) | holocubic-fx v8.12.1 |
| --- | --- | --- |
| display mode | staged, full-frame PSRAM buffers x2 | staged (since v8.12) |
| transfer_rows | 32 | 40 (= BSP max_transfer_sz) |
| byte_swap | true | true |
| wait_refresh | TE-synced (BSP wait_refresh) | none (unsynchronised) |
| presenter_core | 0 | -1 (no affinity), priority 6 |
| column_alignment | 2 | 0 (full-width rows) |
| cadence | 60 Hz | 30 Hz |
| runner task | core 1, 128 KiB PSRAM stack | no affinity, prio 5, **128 KiB** (v8.11) |
| heap limits | runtime 12 MiB, JS 6 MiB, texture 1 MiB, JS stack 96 KiB | 4 MiB / 4 MiB / 512 KiB / **JS stack 96 KiB** (v8.11) |
| icache/dcache | 32 KiB / 64 KiB, 64 B lines | 16 KiB / 32 KiB, 32 B lines (IDF defaults) |
| CPU/PSRAM/opt | 240 MHz, octal 80M, PERF | same |

Takeaways, in likely impact order:

1. Cache sizes: we run IDF defaults (16K icache, 32K dcache, 32B
   lines); the reference doubles both caches and line size. The
   software renderer + QuickJS working set is exactly what this
   helps. Cheapest frame-rate lever, sdkconfig.defaults only:
   CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y
   CONFIG_ESP32S3_DATA_CACHE_64KB=y
   CONFIG_ESP32S3_DATA_CACHE_LINE_64B=y
   (check internal RAM cost against audio/DMA buffers.)

2. Core split: presenter pinned core 0, runner core 1, touch task
   core 0 prio 4. We float everything; presenter memcpy bursts can
   land on the runner's core. Pin presenter 0 / runner 1.

3. TE wait_refresh: reference is TE-synced, which is what removes
   the tear line staged mode otherwise shows. Needs the CO5300 TE
   pin on the Waveshare board + BSP support our bsp_display_new()
   path does not expose. Hardware question first: is TE routed?

4. column_alignment=2: damage windows instead of full-width rows;
   less copy/DMA per frame for small changes (dots, progress).
   Staged-only; our panel width 368 is even. Worth trying after 1-2.

5. Heap/texture budgets are 1.5-3x ours. Ours were guesses; raising
   texture budget to 1 MiB may cut re-decodes of card glyphs.
   PSRAM budget: preload 3.0 MB + staged buffers 0.66 MB leaves
   room, but watch largest-block logging added in v8.12.1.

6. Cadence 60 on a 466x466 panel suggests the renderer can hit
   budget on S3 with the above; our 30 Hz miss is configuration,
   not fundamental.

Sequencing: flash v8.12.1 first (noise lines + sync + wall_ms +
presenter stack). Then v8.13 = cache sizes + core pinning (one
variable class: performance), re-measure wall_ms. TE and
column_alignment after that.

---

# Review against the v8.12.1 source (checked, not assumed)

Every row above was re-read out of this tree. Corrections first, then
what the list misses.

## Stale cells (fixed in the table above)

- **Runner stack is 128 KiB, not 96 KiB.** `RUNNER_STACK_BYTES` was
  raised in v8.11 (`main/pocket_lyric.c:73`). That row is no longer a
  difference.
- **JS stack limit is 96 KiB and matches the reference.**
  `GUEST_STACK_LIMIT` (`main/pocket_lyric.c:83`) — v8.11 lowered it from
  256 KiB precisely because it exceeded the task stack. Not a
  difference either.

So of the twelve knobs, the real gaps are: cache sizes, core affinity,
TE, column_alignment, and the texture budget. Five, not seven.

## Takeaway 5 is not portable — only the texture budget is real

The reference's 12 MiB runtime + 6 MiB JS limits imply a board with
≥16 MB PSRAM. Ours is **8 MB octal**, and the arithmetic after v8.12:

| consumer | bytes |
| --- | --- |
| MP3 preload | ~3.00 MB |
| staged render buffers (2 × 368·448·2) | 0.66 MB |
| native `fb[2]` (2 × 368·380·2) | 0.56 MB |
| runner stack | 0.13 MB |
| runtime + guest + textures (v8.7 measured ≈) | 0.85 MB |
| **total** | **≈5.2 MB of ≈7.7 MB heap** |

≈2.5 MB free. `heap_limit` and `JS_SetMemoryLimit` are caps, not
reservations, and 4+4 MiB already exceeds what physically exists —
raising them to 12/6 changes nothing except hiding a real OOM behind a
bigger number. **Only `pocket_runtime_set_texture_budget` (512 KiB →
1 MiB) is an actual allocation change**, and it fits (≈2.0 MB free
after). The v8.12.1 diag now prints `free psram=` and `largest=` on
every interval plus around the display allocation, so this stops being
an estimate on the next flash.

## Takeaway 6 does not follow from the reference

"Cadence 60 on a 466x466 panel suggests the renderer can hit budget,
so our 30 Hz miss is configuration, not fundamental" compares the wrong
thing. 466x466 is 1.32x our pixel count, but pixel count is not the
cost — **per-frame damage area** is, and the two apps are opposites:

- StopWatch: digits change once a second; almost everything is static,
  so a damage-tracked frame re-renders a few percent of the panel.
- Our `pocket/app.tsx` animates, *every* frame: two scrolling border
  strips (32x380 each), 90 twinkling dots, a **rotating 168x168 vinyl**
  through the whole 15.4 s intro card, a left-to-right wipe whose width
  changes per frame, and a progress bar. That is most of the 368x448
  viewport, continuously.

Cache size and core pinning reduce the cost *per damaged pixel*; they do
not reduce the damaged pixel count. If `wall_ms`/`max=` still miss after
v8.13, the next lever is the app (drop the vinyl rotation, throttle the
dots), which **needs a bundle rebuild** — see below.

## Takeaway 3 is adapter-only, and TE is unproven here

Two precisions:

- The adapter never reports a vsync source to the runtime:
  `DISPLAY` in `components/pocket_display_esp_lcd/src/display.c` sets no
  `.vsync`, and `descriptor()` leaves `.vsync_source` at 0 =
  `POCKET_VSYNC_NONE`. So `wait_refresh` is purely presenter-side row
  pacing; adding it changes nothing the runtime schedules and needs no
  bundle rebuild.
- Nothing in this tree references a TE pin. The BSP is fetched at build
  time (`managed_components/` is gitignored), so "is TE routed on the
  Waveshare S3-1.8 V2?" cannot be answered from the repo — it needs the
  board schematic or `bsp_display_new()`'s source. Correctly listed as a
  hardware question; do not budget engineering time before that answer.

## Takeaway 4 is host-only and legal, but worth less here than there

Verified against `create()`/`flush()`: staged ✔, `368 % 2 == 0` ✔,
`count <= strip_rows` (448, and `spans` is `calloc(448)`) ✔, and with
even window widths `copy_swapped()` keeps its 4-byte fast path on both
pointers ✔. The runtime learns window alignment from `descriptor()` at
boot and `pocket.host.json` carries no alignment facts, so **no bundle
rebuild** — unlike takeaway 6.

But the payoff scales with how narrow the damage is. A stopwatch's is;
ours is 32-px borders, a 168-px vinyl and a card-wide wipe. Expect a
smaller win than the reference sees. Still worth doing after 1-2, just
not as a headline.

## Missing from the list: touch blocks the runner on a shared I2C bus

The table notes the reference runs a **separate touch task on core 0 at
prio 4**, then does not draw the conclusion. Ours polls touch *inside
the runner tick*:

```
pocket_runtime_tick -> input_poll -> touch_pressed (main.c:357)
  -> i2c_master_transmit_receive(s_tp_dev, ..., 50 ms)
  -> tp_keep_awake(false) -> i2c_master_transmit(..., 50 ms)  [no-touch path]
```

Every tick, on a bus shared with the AXP2101 (main task, 5 s cadence,
100 ms timeout), the IO expander, and the ES8311 (audio task at prio 7,
on init and every volume change). `i2c_master` serialises on a bus lock,
so the runner waits behind whichever of those is mid-transaction. The
transfer itself is ~0.16 ms at 400 kHz — negligible — but a **contended
or timed-out read costs up to 50 ms, i.e. 1.5 frames**, and it lands
inside the number `max_frame_us` is measuring.

This interacts with takeaway 2: pinning the runner to core 1 does not
help a task that is blocked on a mutex. Read `max=` from v8.12.1 before
and after pinning; if the tail does not move, the touch path is the
tail. The fix is the reference's — a touch task that caches the last
position and an `input_poll` that only reads the cache.

## Actionability, offline

This machine has Bun but **no `pocketjs` checkout and no
`pocket/node_modules`**, so `tools/build_pocket_bundle.sh` cannot run and
`pocket/lyric.pkb` is frozen. That splits the list:

| item | host-only? | actionable now |
| --- | --- | --- |
| 1 cache sizes | `sdkconfig.defaults` | yes |
| 2 core pinning | `pocket_lyric.c` | yes |
| 3 TE sync | adapter + BSP + **hardware** | blocked on the TE question |
| 4 column_alignment | `pocket_lyric.c` | yes |
| 5 texture budget | `pocket_lyric.c` | yes (limits: no-op, skip) |
| 6 cadence | `pocket.host.config.ts` → profile export → **bundle recompile** | **no** — needs the CLI |

Item 6 is the one that looks cheapest and is not: `tickHz` is baked into
`pocket.host.json` / `pocket_profile.h` by `pocket host export` and the
bundle's rate is admitted against it by `embed_bundle.py:cadence_for()`,
so a 60 Hz cadence means re-exporting the profile *and* rebuilding
`lyric.pkb`.

## One caveat on takeaway 1 the list already flags, with numbers

icache 16→32 KB and dcache 32→64 KB cost **48 KB of internal SRAM**
(512 KB total). Current internal DMA consumers: `s_strip[2]` 58 880 B
(main.c native path) + staged `transfers[2]` 58 880 B + MP3 `pcm` 4 608 B
+ I2S/codec DMA. That should still fit, but it is the same pool the
staged transfer buffers came out of, and `CONFIG_ESP32S3_DATA_CACHE_LINE_64B`
has a Kconfig dependency on the 64 KB data cache size — confirm both
against the installed IDF rather than assuming the symbol names. The
v8.12.1 `free int=` log line is the check; read it before and after.

## Revised sequencing

Unchanged in spirit, tightened:

1. **Flash v8.12.1.** Read `wall_ms`, `max=`, `skip=`, `free psram/largest`,
   `free int`, `pocket_lcd stack free`. Everything below is calibrated by
   those six numbers.
2. **v8.13 = cache sizes + core pinning only** (takeaways 1-2), one
   variable class. Re-measure.
3. **v8.14 = texture budget 1 MiB + column_alignment=2** (4-5), both
   host-only. Re-measure. Skip the heap *limits*.
4. **Touch task** if the `max=` tail survived step 2.
5. **TE** only after the hardware answer; **cadence/app changes** only
   with a pocketjs checkout.


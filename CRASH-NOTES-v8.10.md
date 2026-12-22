# holocubic-fx crash notes (2026-12-22, for external review)

> **RESOLVED in v8.11 — see `CRASH-ANALYSIS-v8.11.md`.** The v8.5-v8.10
> crash is a dangling package-source context in `main/pocket_lyric.c`:
> a `pocket_memory_package` local of `pocket_lyric_start_inner()` was
> registered with `pocket_runtime_set_package_source()` and retained by
> the runtime, while the `lifecycle_task` that owned that stack deleted
> itself and the idle task returned its 128 KiB PSRAM block to the SPIRAM
> heap. The working hypothesis below (flash reads disabling the cache)
> is **not** the cause; the MP3 preload made it fire sooner.

Hardware: Waveshare ESP32-S3-Touch-AMOLED-1.8 V2 (CO5300 QSPI panel
368x448, CST820 touch, ES8311 speaker codec, 8MB octal PSRAM, 16MB flash).
ESP-IDF v6.0.1. Lyric mode UI is a PocketJS app (Solid TSX, 30Hz,
software renderer, strip display adapter 368x40 x2 buffers, byte_swap);
music is minimp3 decoding a 128kbps mono 44.1kHz MP3 from a dedicated
`audio` flash partition (0xC10000), ES8311 output, volume shared.

## Symptom timeline

- v8.4: crash at boot inside pocket_runtime_create (LoadStoreAlignment,
  heap metadata). Cause: runtime create/boot ran on IDF main task
  default 3584B stack. Fixed in v8.5: main stack 32KiB + runtime
  lifecycle on dedicated 128KiB PSRAM-stack task.
- v8.5: runtime boots, MP3 starts playing (music audible but choppy),
  ~0.7s later IllegalInstruction, PC in zeroed region, backtrace
  corrupted. Deterministic across boots (near-identical registers).
- v8.6 (+ heap poisoning comprehensive): BREAK/assert ~1.5s after
  playback start, no CORRUPT HEAP line.
- v8.7 (+ diag logs): heap integrity OK, free PSRAM 6.18MB, stack
  high-water marks healthy (main 31.5K/32K, mp3 14.8K/16K,
  runner 89K/96K). MP3 decoded 20 frames (~0.52s audio) then
  Cache error / MMU entry fault, PC garbage, registers full of
  byte-swapped-looking values (0xcd3fxxxx). Runner after_tick never
  reached 15 ticks.
- v8.8 (MP3 PCM/input buffers moved PSRAM -> internal DMA RAM):
  same crash, now TG1WDT reset ~1s after "mp3 frames=20".
- v8.9: music disabled bisect build (not yet flashed when this
  archive was made).
- v8.10 (current source in this archive, build in progress):
  hypothesis below implemented.

## Working hypothesis (v8.10)

MP3 streaming read the audio partition with esp_partition_read
every ~0.5s (8KiB chunk, refill at half). Flash reads disable the
cache on both cores. The PocketJS runner task runs with a 96KiB
PSRAM stack and PSRAM guest heap while the QSPI panel DMA streams
strip buffers. Crash consistently right after decoded frame ~20,
which is exactly when the first refill read happens (initial 8KiB
read covers ~20 frames; log showed read_pos=12415 = 8192 + first
refill). Cache-disable stalls also explain choppy audio.
Fix: preload the whole 3.0MB track into PSRAM before starting the
UI (mp3_player_preload, called from main before pocket_lyric_start);
playback then touches no flash. Heap poisoning turned back off;
light diag logs kept (tick every 5, mp3 frames every 20, main diag
every 250ms without the expensive integrity scan).

## Other known suspects not yet excluded

- Software renderer full-screen 368x448 at 30Hz + QuickJS may simply
  be heavy: frame time vs 33ms budget unmeasured on device; runner
  priority 5 = mp3 task priority 5, main priority 1.
- Display adapter registers its own on_color_trans_done callback,
  replacing any BSP one; native flush path after mode switch may
  break (untested).
- panel_clear freed its DMA strip right after queueing draw_bitmap;
  barrier added in v8.9.
- Guest heap_limit 4MiB + runtime heap_limit 4MiB (same as upstream
  examples; limits, not preallocations). Texture budget 512KiB.
- FPU context: minimp3 (float), QuickJS/Rust UI (float) on both cores.

## Layout

- main/ firmware (main.c modes/loop, pocket_lyric.c glue,
  mp3_player.c, lyric.c native fallback + synth, badapple.c, fx)
- components/ vendored PocketJS IDF components (see
  components/POCKETJS_VENDOR.md) + prebuilt Rust runtime archive
- pocket/ PocketJS app (app.tsx, cards.ts, assets, fonts, bundle)
- tools/ asset/audio/bundle build scripts
- sdkconfig.defaults, partitions.csv (factory 12MB @0x10000,
  audio 3.94MB @0xC10000)

Excluded from archive: build/, *.bin firmware/audio images
(audio-original.bin contains the user's own recording), previews,
node_modules. Rebuild bundle: tools/build_pocket_bundle.sh
(needs Bun + pocketjs checkout), then idf.py build.

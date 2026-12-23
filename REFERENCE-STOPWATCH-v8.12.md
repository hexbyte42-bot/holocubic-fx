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
| runner task | core 1, 128 KiB PSRAM stack | no affinity, prio 5, 96 KiB |
| heap limits | runtime 12 MiB, JS 6 MiB, texture 1 MiB, JS stack 96 KiB | 4 MiB / 4 MiB / 512 KiB |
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

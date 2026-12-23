# v8.12.1 on-device log (2026-12-23 20:25)

Boot OK, staged display up, MP3 preload OK.
- free psram=4.66 MB largest=4.59 MB int=206895 at display create;
  diag free int=116211 psram=2.46 MB steady. Margins healthy.
- Gate failed its purpose: bundle boot/eval took ~3.8 s
  (codec armed 6917 ms, UI running 10742 ms), gate timeout was 3 s,
  so music started anyway at 9919 ms, ~0.8 s before the lyric clock
  zero. Cards lag music by that much this boot. Fix in v8.13:
  gate timeout 3 s -> 8 s (mp3, synth, main deadline).
- Frame rate is the real problem: ticks=34 after ~22 s of lyric
  mode, skip=617, max frame 751 ms. ~1.5 fps, not 30. terr/ferr=0,
  so frames are slow, not rejected.
- task_wdt IDLE0 starved repeatedly: pocketjs runner and mp3_player
  both landed on CPU0, CPU1 idle. Backtraces decode to QuickJS
  JS_CallInternal recursion (Solid reactive update) on the runner
  and minimp3 L3_imdct on the audio task. Fix in v8.13: runner
  pinned core 1, presenter core 0 (StopWatch reference split),
  plus 32K icache / 64K dcache / 64B lines.
- If v8.13 wall_ms/max still miss by an order of magnitude, the
  cost is app-side JS/damage (90 dots, scrolling borders, rotating
  vinyl, wipe every frame), not host config: reduce per-frame
  animation in pocket/app.tsx (bundle rebuild).
- Noise lines / tear / sync quality: not reported with this log.

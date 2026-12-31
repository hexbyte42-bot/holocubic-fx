# Cyber fireworks mode (replaces Bad Apple, mode 2)

Bad Apple playback is removed from mode 2: entering the mode stops
lyric audio and Bad Apple music and runs silently. Mode cycle via BOOT
short press: lyric -> effects -> cyber fireworks -> lyric.

## Reference-video style renderer (`main/cyber.c`)

Pure C + math.h (host-compilable). Built around **prism optics**: the
AMOLED window must vanish in the beam-splitter prism, so the background
is **pure black** (no sky gradient, ground grid, skyline or floor pools).

- **True framebuffer persistence fade** instead of short polyline
  ribbons: previous canvas decays exponentially (`0.045^dt` with stochastic rounding on 565
  channels, black pixels skipped -- dithered decay prevents 5-bit
  floor-rounding from killing dim trail segments in ~7 frames) and each spark draws only its `(prev -> cur)` segment.
  Curved ballistic trails emerge naturally and stay razor-sharp because
  the 3D perspective camera is **fixed** (yaw/pitch motion would smear
  persistence trails).
- **36-44 crisp Fibonacci-sphere 3D rays per shell** (not 96-120 noisy
  dots): concentric inner/outer shells and 3D tilted double rings with
  core flowers. Perspective differentiates head-on short rays from
  wide lateral rays, leaving a hollow airy centre.
- **Bright white flashball burst (0..0.16 s) -> strong drag braking ->
  gravity parachute droop**: peony (drag 3.2, grav 4.6), willow (drag
  2.9, grav 6.2) and tilted ring (drag 3.0, grav 3.8) each have distinct
  braking/droop rhythms.
- **Colour temperature pairs** (ice cyan -> mint green, ice blue ->
  electric blue, warm gold -> amber, lime -> emerald, sakura pink ->
  neon violet) with hot white pin-tip heads early and discrete twinkling
  embers late; depth brightness `dk` from 3D distance. Parabolic rocket
  rise with thin ascent trail, three discrete depth tiers (near/mid/far).
- **New Year sign** (`CYBER_ENABLE_SIGN` macro, default 1) is now native
  322x322 4-bit alpha baked from ChenYuluoyan (`tools/make_cyber_sign.py`
  -> `main/cyber_sign_data.h`, ~10 KB flash): gold `2027` + ice-cyan
  `新年快樂` at y=8..116 (top third, 8 px margin from edge),
  composited with Screen blend in
  `cyber_blit_strip_ex()` (so no extra RAM and no overexposure).
- 3 detail refinements: 70 ms soft spark rise + 0.60 initial shell offset
  (hollow burst centre, no white cluster); wider-offset swaying warm-gold
  rocket trail; sign avoidance from cyc >= 23.5 with blooms centred below
  the sign (canvas y=80..106 => screen y=160..212) plus anti-gap launch
  boost when no burst is active and up to 4 concurrent shells.
- **Legacy 5x7 sign** (`CYBER_ENABLE_SIGN` macro, default 1):
  25..48 s of each 48 s cycle (tube-strike flicker on for ~1.2 s, fade
  last 0.8 s) drawn with non-accumulating `pix_max565` so it never
  overexposes on the persistence canvas. Set to `0` for pure fireworks.

## Tuning knobs (for prism field feedback)

- Trail length: base in `powf(0.0012f, dt)` inside `canvas_fade()` --
  larger (`0.006f`) = longer/softer trails, smaller (`0.0003f`) = crisper.
- Brightness / anti-glare: `fk * 0.92f` in `draw_flashball` (lower to
  `0.65f`) and `0.85f` in `wh` (lower to `0.55f`).
- Sign on/off: `CYBER_ENABLE_SIGN` at top of `cyber.c`.

## Controls & memory / performance

- Touch top quarter = volume -/+ 10; touch lower 3/4 = 3-shell salvo
  aimed at touch x. (Right vector verified so screen left = aim left.)
- Single pool (`N_SHELL=6`, `MAX_SPK=44`) of ~66 KB allocated on mode
  entry via `malloc` (lands in PSRAM on device) and freed on exit; zero
  internal DRAM used by canvas. `cyber_blit_strip_ex(..., be_swap=1)`
  writes big-endian 32-bit pairs directly so `main.c` needs no extra
  byte-swap pass.
- Device measured: mode 2 **58.6-62.3 fps** (~15-16 ms render+blit+strip
  window), 0 resets; lyric default boot MP3 plays at 19.3-19.4 fps with
  `int` ~116 KB free.

# v8.17 — one physical film medium: Z-order rebuild, intermittent strip, damage on the lyric

Field direction: stop compositing "clean digital text" under a fixed
rim effect. Make every layer act on one physical medium, so the lyric
reads as sitting *inside* the Super 8 gate.

## Z-order (stage B, bottom to top)

0. **Base** `#080706` warm near-black, grain, lamp flicker folded in.
1. **Lyric with film-surface character**, drawn into the frame first:
   - *warm halation*: one deep-amber pass through the deck's baked glow
     nibbles (the glow plane already knows where the halo belongs --
     one pass, not four offset passes);
   - *uneven emulsion density*: a slow 32x32 low-frequency mask
     multiplies the blit alpha down by up to `text_emulsion_unevenness`
     percent (default 12), so strokes of one line transmit light
     differently;
   - *stroke grain*: +-12% brightness noise gated on alpha -- it erodes
     the fill, never the background, never cuts a thin stroke (the dip
     and the grain are both bounded, see guardrails);
   - *gate weave*: the existing +-1 px, 2-3 frame micro-shift.
2. **Sprocket strip + leak**, Screen/Add **over** the glyphs.
3. **Corner burn**, over the glyphs.
4. **Unified damage**: bright tapered scratches (Add) and dark emulsion
   dust + hairlines (Multiply) -- the dark ones are invisible on the
   base and only "bite" where they land on a stroke.
5. Lamp flicker is not a pass: the composite is purely additive, so
   multiplying every writer (base palette, blit scale, leak gain, burn
   gain, scratch alpha) by one per-frame scalar 0.94..1.04 is
   *mathematically identical* to a post multiply over the finished
   frame. A real post pass measured 10.5 ms/frame on device; the
   distributed scalar costs nothing.

## The strip: intermittent, drifting, partial, exposure-linked

- **Visibility envelope** `strip_envelope()`: slow shaped activity
  (`film_strip_dark_ratio`, default 30% of the time dark-idle at
  alpha<0.06, faint deep-red residue only) plus hashed flare bursts of
  0.3-1.0 s every ~4 s (~16% of the time) that push alpha to 1.
- **Colour by exposure**: `#5A1008` idle -> `#D96214` caramel breathing
  -> `#FFE999` clipped over-exposure at burst peak (measured
  (232,240,216) on host).
- **Drift**: centre walks `[0.98W, 0.98W - film_strip_x_drift_range]`
  (default 18% -> [0.80W, 0.98W]); a burst lunges it a further 0.22W
  left so the bloom washes over the lyric's right glyphs by Screen
  addition. The lean/shear from v8.16.8 remains.
- **Partial vertical window**: a slowly bobbing smoothstep band gates
  the offscreen rows, so the strip appears only in the lower half, the
  upper half, or full height, per the window phase.
- **Active-window skip**: after blur, the exact non-zero row/col window
  of the offscreen band is scanned once per frame and `add_nearest`
  skips dead rows/columns entirely (burn 610 -> 220 us/strip on device).

## Guardrails

- Leak over the lyric zone (x < 0.80W) is clamped to 0.65 alpha inside
  `add_nearest` (per-pixel cap), while the strip body beyond 0.80W may
  clip to full over-exposure. A flare tints and lifts glyphs; it
  cannot drown them.
- Emulsion dip <= `text_emulsion_unevenness`% (default 12) and dust
  specks are 1-3 px at 20% of frames: worst-case dark area on any glyph
  stays far below the 15% notch budget.
- All tuning knobs in `super8_cfg_t`: `film_strip_dark_ratio`,
  `film_strip_x_drift_range`, `text_emulsion_unevenness`,
  `dark_dust_over_text_prob`, `scratch_over_text_opacity`, plus the
  older `strip_tilt`, `right_leak`, `corner_burn`, `grain`.

## Harness fixes found on the way

- `tools/super8_preview.c` passed its *output counter* as the frame
  index, so every frame-phased effect (grain, scratches, dust, flicker)
  rendered at a different phase than on hardware, where the frame
  index tracks media time at the 24 fps cap. Now `frame = t*24`.
- Acceptance timestamps are located by a C scanner that includes
  super8.c and drives the real baked deck, diffing dust-on/dust-off
  renders to prove a speck actually lands on a stroke.

## Device numbers (ESP32-S3, mode 0)

| slot (us/strip) | v8.16.8 | v8.17 |
|---|---|---|
| base | 525 | 527 |
| leak | 1928 | 2118 |
| burn | 582 | 224 |
| scratch+dust | 10 | 26 |
| text (halo+emu+grain) | 90-380 | 420-1140 |
| post pass | - | 0 (distributed) |

23.4-23.6 fps at the 24 fps cap, render 30-38 ms + 4.8 ms flush,
`int=109779` steady. Canaries clean, strip-split range parity exact
over 27 cases.

## Acceptance material

- `dist/super8-preview/states4.png`: dark-idle rim / flare over the
  lyric / upper-half window / scratch+dust with a 2x close-up.
- `dist/super8-preview/preview-10s-film.mp4`: 10 s at 20 fps across
  idle -> burst -> idle -> burst-over-text, for rhythm review.
- `dist/super8-preview/keyframes-film.png`, `preview-12s.mp4`.

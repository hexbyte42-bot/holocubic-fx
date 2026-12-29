# v8.18 — real-footage overlays, edge print, KS sprocket proportions

Implements TODO-FILM-OVERLAY-v8.18.md on top of v8.17.

## Baked material

`tools/make_film_overlay.py` premultiplies the 30 in-repo PNGs
(assets/film-overlay, licences permit the baked frames, not the source
clips) by their alpha, downscales by role -- resident leak to 81x81
(soft gate light, 4x nearest upscale), dust and sweep to 161x161
(exact 2x, sharp specks) -- and quantises everything against one
shared 256-colour palette. Output: `main/film_overlay_data.h`
(1.94 MB text, 545 KB of indices), committed like the deck bake
because the IDF build python has no PIL; regenerate with one command.
Dark premultiplied pixels collapse to near-black palette entries,
which the runtime uses as a free zero-skip.

## Where each layer lands, and why

- **Resident leak: under the glyphs.** A full-window additive pass over
  the glyphs costs ~10 ms/frame at the measured ~200 cycles/px of
  additive compositing; the v8.17 budget had ~4 ms of headroom. Under
  the glyphs it is one 4x-nearest add pass (~1 ms/frame). The
  "leak over text" requirement stays served by the procedural strip
  flare, which is over the glyphs and lunges left on bursts.
- **Streaks only.** At the TODO's 0.55 opacity the Mixkit clip's
  ambient wash lifted the whole window to olive -- exactly the
  rejected "Honey loop" look. A luminance threshold (sum >= 200)
  keeps the leak bodies and drops the wash; gain 0.43.
- **Dust: over the glyphs**, zero-skip + per-frame row/col window,
  ~0.6 ms/frame. Supplements the procedural dark dust.
- **Sweep: over the glyphs, per line, not per chunk.** Chunk steps
  arrive every ~0.8 s; sweeping on each would keep the burn resident.
  It fires when a new line block appears (layout 1 cards, or layout 2
  with rows==1), 10 frames over 1.2 s, envelope 0.85*sin(pi*t/1.2),
  luminance-thresholded so only the bright sweep core adds.

## Strip details borrowed from the 10.tools generator

- **Edge print**: a 5x7 glyph column scrolling with the film along the
  strip rebate, invented stock marking "S8 7219" plus a running frame
  number, printed in the strip's exposure-linked colour -- fades in
  dark-idle, clips at burst peak. Legible at 322 px (see 2x close-up).
- **KS perforation proportions**: slot w:h = 1.41, pitch = 2.40 x slot
  height (the TODO's "1.70 x hole height" is pitch/width -- 4.75/2.794
  = 1.70, the same KS ratio). Stamped AFTER the separable blur: at
  half res the 5-on/7-off rhythm smears flat under a radius-3 blur if
  it is part of the fill.

## Procedural leak retune

With the real-footage leak carrying ambient light, the procedural
band's soft fall tightened from fall^2 to fall^3, which also lets the
active-column window skip shrink its 19 ms/frame cost.

## Verification

Host: canaries clean, strip-split range parity exact over 27 cases,
acceptance sheet `dist/super8-preview/states4-v818.png` (leak streaks
on black / line-entry sweep / KS+edge-print with 2x close-up / all
layers) and `preview-10s-v818.mp4` at 20 fps.

Device: firmware built (app 903,856 -> 1,453,584 bytes, partition has
12 MB); flash + fps capture pending -- the board's USB serial ports
went Unknown in Windows mid-session and need a re-plug. Profile slots
olev/odust/osweep are wired into the 2 s log line.

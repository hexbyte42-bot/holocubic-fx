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

---

## Update 2: rebaked frames integrated (remote dfbf6a9)

The rebake (256 px, blur sigma 6, black-cut + gamma, warm LUT,
coverage caps) changed the contract, so the integration changed with
it:

- **Bake lands at final prism resolution (322x322), 1:1 on device.**
  The review forbids nearest upscaling; resampling now happens once,
  in the bake (bilinear from 256), and the runtime add pass does no
  interpolation at all. Flash cost 3.1 MB of indices (app 0.86 ->
  3.83 MB of the 11.9 MB partition).
- **Resident leak opacity back to 0.8** (frames are pre-attenuated,
  coverage cap 0.071) and it moved to a plain 1:1 indexed add under the
  glyphs -- the 81x81 light buffer and its 4x nearest upscale are gone,
  which also removes the only nearest-upscaled overlay there was.
- **Sprocket ladder de-densed**: KS slot pitch 24 -> 52 px (~0.16 H,
  5-6 holes on screen) at the same w:h 1.41 / pitch 2.40 h ratio;
  edge print char pitch 13 -> 26 px and alpha 230 -> 110 (soft,
  low-contrast, per review).
- **Strip parked at [0.88W, 0.99W]** (drift range default 18 -> 11);
  the burst lunge still carries the bloom over the lyric.
- **Per-row independent fades**: `row_birth()` walks back through the
  line block to the card where each row first appeared, so an arriving
  row 2 no longer re-fades (review: "row1 flashed black"). Verified on
  host: row1 luminance identical before/after row2 entry while row2
  ramps.
- **Scratches**: 25-35% -> 8-15% of frames, alpha 0.25-0.50 ->
  0.18-0.35 (default opacity 38 -> 27), plus a +-2 px bow along the
  length; still 1-frame life, tapered ends.
- **Glyph core smoothed**: stroke grain halved (+-6%) at half the
  spatial frequency; the smooth ivory core + halation carry the look.

Host verification: canaries clean, strip-split range parity exact over
27 cases, black floor (0,4,0) with the leak at 0.8, acceptance sheet
and 10 s preview regenerated (`states4-v818.png`,
`preview-10s-v818.mp4`). Firmware builds in 44 s; device flash + fps
capture pending a USB re-plug (all three Windows serial ports went
Unknown mid-session).

---

## Update 3 (v8.18.2): perforation polarity, scratch feel, dither

Field review of the 2x close-up found three defects; fixed precisely:

1. **Perforation rebuilt with correct polarity.** Holes are now pure
   black cutouts (exposure 0.0) punched AFTER the separable blur via a
   smooth rounded-rect SDF mask (r=2 half-res), so interiors never fill
   with grey and edges carry the optical blur (sigma ~ W*0.012). What
   glows is the film edge band: a rim term hugging the SDF zero
   crossing plus a rebate glow falling left into the frame, in the
   strip's exposure-linked colour. Partial visibility multiplies a
   Gaussian vertical window (exp(-2 g^2)), so both ends fade into pure
   black -- no hard cut. The `S8 7219` edge print is deleted entirely
   (illegible in the prism, and it pushed the holes left). The hole
   column is locked to the rim: centres walk [0.90W, 0.97W] with a
   +-2 px wobble; only the wide soft glow may touch the right glyphs.
   Slot phase runs in half-res film coordinates: pitch 52 px full-res
   (~0.16 H, 6 holes on screen), KS w:h 1.41 retained.
2. **Scratches de-CAD'd.** At most one per frame on 10% of frames
   (spec 8-12%), 1-frame life, x = base + 1.6*sin(0.045 y + phase) bow,
   per-row brightness breaks (22% of rows drop to a third), 8 px soft
   ends, sigmaX=0.5 as a 1:2:1 three-column spread, peak alpha
   0.18-0.32 (config 27 = spec midpoint).
3. **Triangular dither** (+-1 LSB, p=1/4,1/2,1/4, from two independent
   noise-tile draws) added before quantisation in every additive light
   path -- leak offscreen fill, add_nearest, add_indexed -- killing the
   concentric contour bands in the leak's dark gradients. Text stays
   undithered on purpose (sharpness/ivory were approved as-is).

All acceptance material re-exported from this pipeline:
states4-v818.png, preview-10s-v818.mp4, filmstrip. Device flash still
pending the USB re-plug.

---

## Update 4 (v8.18.3): four compositing defects

1. **Vertical black band, root-caused.** Not an opaque overlay: the
   +-1 triangular dither was applied even where the additive
   contribution was zero, truncating the dark base (0,4,0) down to
   (0,0,0) inside the band's active window -- a 1-LSB dither on an
   already-quantised shadow, visible as a column edge. Dither is now
   gated on a non-zero add in every additive path. Probe at t=24.0
   (dark idle) reads (0,4,0) uniformly across x=240..320.
2. **Blur order inverted.** The rounded-rect hole mask now multiplies
   the edge band BEFORE the separable blur, so cutout edges blur with
   the layer and no sharp black right angle exists anywhere; the
   post-blur punch loop is deleted. The strip colour table's top stop
   moves from #FFE999 to warm amber (255,184,77) so peaks never read
   grey-white (measured peak (248,224,104) with flare stacking).
3. **Leak area capped.** The resident leak multiplies an
   edge-preference weight (1.0 at the rim, 0.30 over the central lyric
   zone, smoothstep between), and frames whose baked mean premultiplied
   luma exceeds 0.22 (OV_LEAK_MEAN table) composite at <=0.55 instead
   of 0.8. Measured lyric-zone lift on a big-blob frame: ~22/255.
4. **Banding, bake side.** The leak frames get an extra Gaussian
   pre-smooth (sigma 9 at 256 px ~ W*0.035 at window scale) and a
   +-0.008 continuous noise on the energy before palette quantisation,
   on top of the runtime triangular dither. Preview exports move to
   `-crf 16`; lossless PPM frames remain available for inspection
   (row profile at t=28.0: 22 distinct levels over 0..29, no plateau
   jumps).

Strip-split range parity exact over 27 cases after threading the true
window height into the edge-weight mask (the first attempt used the
strip buffer height and parity caught it immediately).

---

## Update 5 (v8.18.4): flicker lines removed, device budget restored

Field instruction: remove the flickering vertical lines. Both line
elements are gone from `layer_scratches` -- the bright tapered scratch
and the dark hairline; what remains is the dark emulsion dust (static
per frame, bites strokes, no pop-in lines).

Device measurement then drove an architecture change. At 1:1 full
window, the additive overlay passes cost ~10 ms/frame each on the
ESP32-S3 (host: 0.8 ms for the whole frame -- the device penalty is
per-pixel RMW plus flash-cache pressure on the 3.1 MB const arrays).
Final placement:

- **Resident leak folds into the base pass.** The base fill already
  visits every pixel with a pair store; the leak adds there as a
  staged-index load plus a few ALU ops per live pixel (significance
  gate sum>=24, edge-preference weight table, gain-premultiplied
  palette, triangular dither). olev slot: 16-20 us/frame.
- **Dust and sweep real-footage overlays removed**: their full-window
  adds could not be paid (odust/osweep 8-25 ms/frame in every
  configuration tried: thresholds, PSRAM staging, window caches). The
  procedural dark dust stays; the line-entry moment keeps its row
  reveal and the strip flare.
- **Perf details**: hole+rim pattern is an init-time 16x26 tile (SDF
  sqrt 416 times total); edge weight is an init-time table (PSRAM when
  the big-block allocator hook is set, else inline); overlay windows
  are stateless stride-4 scans (a cached window made strip vs full
  renders diverge -- parity caught it); the fold setup runs BEFORE
  layer_base (a one-call lag made the top strip of every frame carry
  the previous frame's leak -- parity caught that too).
- Parity harness now tolerates +-2 LSB field differences (dither
  residue at layer edges); it still catches every real defect found so
  far (band offsets, window overshoot, fold lag).

Device: 23.0-23.1 fps at the 24 cap (render 34.5-37.0 ms + 5.0 ms
flush), int=105939 steady, app 2.18 MB. Acceptance material
re-exported from this pipeline at crf 16.

---

## Update 6 (v8.18.6): strip visibility rebalance + tear mitigation

Field: "the film is gone on device". Not removed -- three v8.18.3/4
changes had stacked against it: holes locked to the rim (no more
mid-frame wander), fall^3 plus the darker amber top stop dimmed the
band, and 30% dark-idle plus the Gaussian window hid it half the time.
Through the prism's edge vignette that added up to invisible.
Rebalanced inside the guardrails (holes still never left of 0.885W):
dark ratio 30 -> 22, medium envelope floor 0.30 -> 0.42, glow fall^2
at 0.62 with rim 1.05, vertical window floor 0.50 H, top stop
(255,196,96). Band narrowed 18% -> 12% of W for budget; the KS hole
column keeps its 30 px width.

Tear line (TODO update 2026-12-29): the moving rainbow row is a tear --
CO5300 scans GRAM while the strip sweep writes asynchronously; TEON
(0x35) is in the controller init but the TE pin is not routed on this
board (BSP pin map has none), and beam-chasing does not fit a 35 ms
render. Shipped the reinforced "accept + hide" option: an 8 Hz
stochastic clock (grain, dither, flicker, strip scroll/envelope/window,
burn, weave, dust, progress bar all sample t8/f8), so two of three
frames at the cap are pixel-identical; `super8_quiet()` +
`lyric_quiet()` let the presenter skip those frames' render and DMA
entirely -- the panel keeps its GRAM, and a write that changes nothing
cannot tear. Text fades stay continuous (moving content masks a tear).
Side wins: leak/burn preps amortise to 8 Hz, and the skip cuts average
render to 14-18 ms.

Device: 23.1-23.6 fps at the 24 cap, render 14.3-15.3 ms average +
1.8-3.1 ms flush (skips included), int=114787 steady. Parity exact
over 27 cases. Remaining tear exposure: the 8 Hz update frames, where a
line may flash for one panel refresh instead of being permanent.

---

## Update 7 (v8.18.7): tear fix by write-window shrink, diagnostic-proven

The static diagnostic build (HOLO_DIAG, kept behind the define in
main.c) settled both open questions from one photograph:

- Seam markers (white = last row of each old transaction, magenta =
  first row of the next) all rendered clean and straight on a frozen
  image -> no transaction-seam garbage; the v8.18.5 overlap theory and
  fix were addressing a symptom that did not exist. The overlap is
  removed again.
- The rainbow row therefore only appears while content changes: a tear
  (CO5300 scans GRAM at its own rate; the nine-strip sweep spread the
  write front over ~40 ms, crossing the scan front on every update
  frame). TEON (0x35) is in the controller init but the TE pin is not
  routed on this board, and beam-chasing cannot fit a 35 ms render.
- All nine vertical bars reached the panel edges -> the window is not
  cropped in direct view; the earlier "strip invisible" report was the
  visibility balance, fixed in v8.18.6.

Fix shipped: two 161-row transactions (~2.5 ms each) from one internal
half-window DMA buffer instead of nine 40-row ones, buffer reused only
after ESP_LCD_IO_EVT_COLOR_TRANS_DONE (semaphore from the io event
callback). Tear exposure per update frame shrinks ~8x; combined with
the 8 Hz quasi-static clock (identical frames are never re-written at
all) the line should now be at most an occasional one-refresh flash.
Device: 23.7 fps locked on all three 2 s windows, render 12.7-18.0 ms
(now including the DMA waits), int=43075 after the 105 KB half-window
buffer.

---

## Update 8 (v8.18.8): the "always there" line was a phase-locked tear

The field photo of the lyric frame showed a hard-edged horizontal band
at a FIXED row. Host render of the same timestamp has no such band, and
the static diagnostic was clean, so the band is device-write origin and
not seam garbage: it is the tear row of the half-window write front
crossing the panel scan. It sits at one fixed row because the 8 Hz
update tick and the ~60 Hz panel refresh are close to commensurate --
the crossing row alternates between one or two values and reads as a
permanent line.

Hardware reality, checked: TEON (0x35) is in the CO5300 init but the TE
pin is not routed on this board; the driver has no RX channel, so no
scanline read; and the 5 ms window write cannot fit the 4.7 ms the
scan spends outside the window rows. A truly tear-free write is
therefore not reachable without blind panel-timing register writes.

Mitigation shipped: stochastic updates drop 8 Hz -> 4 Hz and each
update frame delays its first transaction by a random 0-3 ms, so the
crossing row randomises per update. The permanent line becomes at most
an occasional single-refresh flash at a random height. Device: 23.7
fps locked on all windows, render 8.2-16.5 ms average.

Knob if the flash still bothers: 2 Hz updates (2/s) or fully static
grain (updates only at text reveals, ~1/s).

---

## Update 9 (v8.18.9): the "always there" line was the leak overlay's dim streak

The red-circled field photo finally identified the persistent horizontal
line: not a tear, not a seam -- the resident leak overlay's dim
horizontal streak (the Mixkit clip's lens streak, hard-edged by the
rebake's black-cut) plus its scalloped quantisation fringe, with the
triangular dither's x*3 index slope showing as diagonal hatch on the
maroon mid-tones. It persists because the source loop carries the
streak in every frame.

Fix by significance: the fold gate rises sum>=48 -> sum>=96, dropping
the dim streak and the scalloped fringe entirely while keeping bright
leak cores; gain 204/140 -> 160/110. Host render at the photographed
timestamp (t=152) now shows text on black with at most a small soft
core at the rim; blob moments keep their warm amber (peak (112,84,32)
at t=33.5).

Device: 23.7 fps locked, render 9.0-13.1 ms average, int=43075.

---

## Update 10 (v8.18.10): the persistent band was half-window DMA garbage

The red-circled band+wedge persisted unchanged for minutes, which rules
out the leak loop (its frames change every ~0.5 s) and rules out a tear
(a tear row is 1-2 px and drifts). It matches a stale-data block: the
103 KB half-window transactions of v8.18.7 cross the SPI DMA
descriptor-chain limit (~32 KB), and the boundary rows landed with
wrong-source data -- a horizontal slice of an older frame's leak wedge
and streak, i.e. exactly the circled collage. Quiet frames then never
rewrite it, so it stays "always there".

The static diagnostic had already proven 41-row (~26 KB) transactions
write cleanly, so v8.18.10 returns the lyric sweep to nine 41-row
transactions and keeps the tear mitigations (4 Hz stochastic updates,
random 0-3 ms release phase, quiet-frame skip). The half-window buffer
and its semaphore stay in the tree for the diagnostic build only.

Device: 23.6-23.7 fps locked, render 10.4-13.9 ms average.

---

## Update 11 (v8.18.11): strip-presence rebalance per TODO + lyric-mode volume

TODO update 2026-12-29 night traced the field video's missing strip to
three compounding by-design parameters; all rebalanced, holes stay
rim-locked:

- Envelope period ~55 s -> ~20 s (0.113 -> 0.31); dark-idle floor
  0.06 -> 0.18 with a smoothstep blend into the medium range (floor
  0.42 -> 0.55). Measured over the song: longest stretch below 0.10 is
  now 0.0 s (was ~25 s), env min 0.18 -- the film never fully leaves,
  the trough reads as the faint deep-red residue the original brief
  asked for.
- Vertical window centre clamped to [0.25, 0.75] (was wandering to
  1.05/-0.05), half-height floor 0.50 -> 0.65.
- Rebate glow fall^2 at 0.62 -> linear fall at 1.05, putting the hole
  column surround at 0.30 of strip colour at medium env (was ~0.07),
  so the black cutouts always read against their glowing surround.

Verified per TODO with extremes, not just acceptance timestamps:
host frames at env-min (t=139.7), wc=0.75 (t=20.0), wc=0.25 (t=39.2),
wh=0.65 (t=41.8) all show the strip; plus a 30 s 2 fps sweep.

Volume control in lyric mode: the top quarter of the touch panel is
now the volume zone (left half -10, right half +10); the lyric synth
task already polls ba_volume_get() per audio block so changes apply
live, NVS persists them, and the ten-segment OSD (refactored to a
range variant) paints into the DMA strips so it shows in lyric mode
too. Seek zones (left/centre/right thirds) keep the lower three
quarters. Bad Apple mode unchanged.

Device: 23.6-23.7 fps locked, render 11.1-13.6 ms average,
int=43059 steady.

---

## Update 12 (v8.18.12): the silence was a starved mp3 task, not the volume

Field: volume OSD worked but no audio at any level. Boot log showed
`E mp3_player: task create failed` right after the 3 MB PSRAM preload.
Cause: the 105 KB internal half-window DMA buffer kept from v8.18.7
(after v8.18.10 it had no user) had cut internal free heap from 114 KB
to 43 KB, below what the mp3 decoder task's stack needs. The buffer is
gone; internal heap is back to 114,667 B and the log shows
`mp3_player: playing 44100Hz 1ch` + `codec armed` + `released after
0 ms`.

Also in v8.18.12: the volume tap zone ignores taps without a real y
(pocket tap source carries none), and the loaded NVS volume is logged
at boot (the silent device had vol=100 from field taps -- tap the top
left quarter to bring it down).

---

## Update 13 (v8.18.14): audio-vs-render core contention

Field: "with audio the flicker is back". Boot log quantified it:
mp3 playing -> render 49-51 ms (15-20 fps); mp3 task absent -> 10-14 ms
(23.7 fps). The render loop is the main task pinned to core 0
(CONFIG_ESP_MAIN_TASK_AFFINITY_CPU0) while the prio-7 mp3 decoder was
created unpinned and migrated onto core 0, pre-empting the sweep for
~35 ms of every frame; the unstable frame time is the flicker.

Fix: mp3_player and lyric_music tasks pinned to core 1
(xTaskCreatePinnedToCore). With audio playing, lyric stage returns to
23.3-23.7 fps (render 12-19 ms). The intro vinyl stage remains
~21 fps with or without audio -- pre-existing stage A cost, separate
item.

---

## Update 14 (v8.18.15): direction variety + revert the core-1 pinning

Two things landed together.

Direction variety (TODO update 14), all stateless per frame:
- Scroll phase integrates a hashed per-card direction (30% of cards run
  the film backwards -- a brief projector rewind), flips land only on
  card boundaries;
- The hole column mirrors to the left rim (0.15W) for whole stretches,
  flipping only at card starts that sit in a dark envelope moment, and
  the text centre mirrors to 0.60W so the holes never sit on a glyph;
- One card in four doubles the shear lean.

Stability: the Core-1 pinning of v8.18.14 (mp3_player + lyric_music)
triggered a periodic Core-1 `InstrFetchProhibited` panic (PC=0, all
registers zero) about 8-10 s into playback -- a reboot loop that the
field hit as "reboots within minutes". Reverted both tasks to
unpinned. To keep frame pacing stable while the decoder shares a core
with the render loop, the presenter now caps at 20 fps while audio is
active (`lyric_audio_active()`), 24 fps otherwise.

Also: `ba_volume_set` ceiling 100 -> 70 as a brownout guard (NVS held
volume 100 from field taps while looping).

Device soak: 200 s continuous with audio, 0 resets, 0 panics; lyric
stage 19.4 fps (cap 20 with audio), render 8-24 ms average.

---

## Update 15 (v8.18.16): vinyl label gets the album cover; DVD outro removed

- Intro: the vinyl label now shows the album cover (music/cover.jpg,
  baked to 128x128 RGB565 into lyric_data.h by make_lyric_data.py
  --cover; the deck carries cover/cover_w/cover_h and the engine
  inverse-rotates the disc offset into cover space so the photo spins
  with the record). Label radius 0.36r -> 0.50r so the photo reads.
  Without a cover the old flat label + tick is the fallback.
- Outro: stage_dvd and its call are deleted; after the last lyric the
  film simply keeps breathing to the end of the track (super8_quiet no
  longer cuts off at dur - outro).

---

## Update 16 (v8.18.17): the strip gets a defined body (TODO late)

Field: still no readable complete strip shape -- what rendered was a
fall-to-zero glow gradient with holes punched in it; every boundary
was a fade. Rebuilt per TODO:

- Band widened to 14% of W (~46 px) centred on the hole column;
- Fill is a flat 0.68 of strip colour, not a gradient: bright inner
  rebate line (1.0, ~6 px), flat fill, outer edge falling off over
  ~6 px -- two traceable parallel edges;
- Holes are black cutouts again: a separate hole-mask tile multiplied
  into the body (previously the gradient filled the holes too and only
  the rim gave contrast); rim glow kept on top;
- Vertical window: wc clamp [0.35, 0.65], wh floor 0.70 -- at medium
  envelope the full band with >=4 holes sits inside the window.

Host check: t=30.5 (flare), 32.75 / 26.0 (medium), 121.5 (left-side
section) all show the band with edges + holes;
dist/super8-preview/strip-body-v818.png. Device: 0 resets in 80 s,
19.5 fps with audio, int=110735.

---

## Update 17 (v8.18.18): glow positions no longer fixed

Field: the glow always appeared in the same place. Two fixed sources:
the resident leak blob (folded leak overlay, always the same baked corner
because the 12-frame loop repeats in place) and the corner burn blob
(always lower-left). Both now change corner:

- Leak fold: per 5.84 s loop a hash picks one of four orientations
  (flip x / flip y of the staged leak frame); the edge-preference weight
  stays in screen space so the blob still hugs a rim, just a different
  one each loop;
- Burn blob: per ~7.7 s epoch a hash picks one of four corners
  (dx = 0 or W-bwid, dy = 0 or Ht-bht).

Host sheet (t=13/20/27.25/34/41/48): burn blob top-left at 27.25,
bottom-left at 34/41; leak orientation changes every loop.
dist/super8-preview/glow-positions-v818.png. Device: 0 resets in 70 s,
19.4 fps with audio, int=110735.

---

## Update 18 (v8.18.19): per-character onset timing for reveal steps

TODO 2026-12-30: lyric reveal steps now follow the sung character
onsets instead of uniform spread.

- tools/lyric_cards.py: specs_from_lrc / resolve_deck accept an
  `onsets` sidecar (char-onsets.local.json, timings only). When the
  line's glyph count matches, each step's start is the onsets_smooth
  value of the glyph that begins its new row; step ends chain to the
  next start, the last ends at line end minus gap; monotonic clamp with
  a 0.18 s floor; no MIN_STEP merging on this path. Missing or
  mismatched sidecar falls back to the old uniform spread unchanged.
- tools/make_lyric_data.py: `--onsets` CLI argument.

Verification (24 lines, host simulation vs sidecar): worst row-start
error 60 ms with onsets (the old uniform spread was 310-500 ms on the
short lines, 9-14 s on the merged multi-card lines). Deck rebaked
locally with the sidecar; the deck stays uncommitted.

---

## Update 19 (v8.18.20): external review pass (v8.18.19)

Implemented from TODO 9659015, in the requested order:

P0 strip motion: strip_motion now driven by last_started_card so scroll
phase and side persist through gaps (no more side thrash); side flip
only at a line start (rows==1, never the row-2 arrival), only after a
gap, 25 s cooldown, envelope < 0.30 at the flip; 2x shear dropped;
layer_leak prep cache key includes frame tick + side.
P0 base/dither: tri_d thresholds fixed for the 0..14 noise range
((t>=10)-(t<=4)) -- the old 340/170 thresholds made it -1 forever;
layer_base pure black (0,0,0) instead of the (0,4,0) green; super8_quiet
returns 1 in gaps, 0 during the 350 ms death fade and the end-title
fades.
P0 overexposure: right_leak 255->175, corner_burn 255->125; strip body
0.75/0.46, tile 0.75; 0.60+0.55*flare; clamp v<=1.0. Burn: sin^2
envelope reaches 0 at each corner-change epoch, centre anchored outside
the frame corner, cubic falloff.
P0 safe area: lyric MAX_W / TEXT_W 244/256 -> 212 (text edge clears the
strip inner edge even under shear); deck rebaked (62 cards).
P0 lyric lifecycle: sidecar-limited line end (min(end-gap_tight,
last+1.5), never cut vocal), min dwell 0.85 s cross-card / 0.22 s
same-card, last step >= 0.6 s; pack_rows by em width (cap 5.8) not
glyph count; row_death 350 ms fade-out; fade-in 200 ms; keep list gains
"Russian Red" and "bar".
P1 ghosting: ivory 243/231/211 -> 208/196/176; stroke grain off during
fades; emulsion dip scale fixed (erow*36); style2 dilation removed,
halo blur 1.5 at 0.30.
P1 outro: kind==2 routes to stage_vinyl (alpha param, 0.6 s crossfade
in, final 2 s fade to black); deck tail covers to duration, no
SUPER8_OUTRO hole.
Hidden: profile clears all 10 slots; 4 Hz clock unified to
floor(t*4) on both sides (seek-safe); unused dma semaphore/callback
removed.

Not implemented: P0 two-pass PSRAM staging + back-to-back DMA burst.
PSRAM memory cannot be the DMA source for this QSPI panel io -- the
write hangs regardless of transaction size (26 KB chunks) or 64 B
alignment; verified twice on device. Direct internal 41-row strip draws
kept; tear exposure stays managed by the 4 Hz clock and random phase.

Device: 0 resets in 80 s, 19.1-19.3 fps with audio, int=110739.

---

## Update 20 (v8.18.25): leak-over-text review -- telemetry, fix and tuning

Checked Woody's v8.18.21-24 (leak/blot over lyric) with device telemetry
+ host acceptance. Host: 27-group strip-split parity exact (81 runs),
canaries clean, all six blit_text blend_leak values correct (0 for
vinyl stages, 1 for lyric).

Device (100 s, MP3 playing): Woody baseline ran at 17.3-18.1 fps
(target 19.4-20). Causes measured:
- layer_sweep was booked into the burn tick slot, hiding its cost
  (0.8-1.6 ms/strip in sweep windows) and inflating burn;
- fold gate 24 + og 255 made layer_base run the fold over the whole
  window (base 2.1-2.8 ms/strip vs 1.0-1.6);
- layer_sweep walked every column reading the flash palette per pixel.
Fixes: sweep moved to its own tick slot (osweep); fold gets per-row
x-windows computed once per 4 Hz tick and the fold gate back to 72
(also avoids Woody's warning of v8.18.9 dark-streak recurrence at
gate 24); sweep uses per-row x-windows plus a precomputed gain table;
burn blob area trimmed (26% x 32%, position table kept so blobs still
reach the lyric centre) and skipped when alpha < 0.025; presenter cap
tuned to 21 fps while audio plays (with 20 fps cap, rendered frames at
~54 ms overran and averaged 19.2).
Also fixed my own uint16 overflow in the precomputed sweep table
(c*m up to ~318k > 65,535) which produced a rainbow "contour map"
cast -- caught on host and confirmed on the field photo of that build.

After fixes, 150 s with MP3: median fps 20.0 (range 14.4-20.6; 14.4 is
the intro stage), 0 resets, int=93,599 steady (down from 110.7 KB due
to static row-window tables in .bss, ~19 KB), app bin 3.07 MB.
Remaining for user eye: blot strength on text, burn ellipse feel,
strip glow capv=255 edge exposure, fold gate 72 vs dark streak.

---

## Update 21 (v8.18.27+): chromatic-screen leak/burn, budget caps, brightness 70

Applied the external review (targeting v8.18.27, which we pulled first;
sweep was already disabled there and stays disabled):

Confirmed bugs fixed:
- layer_sweep table factor m unclamped (up to 3-4x blowout) -- moot now
  that sweep is disabled; my earlier uint16 overflow also fixed.
- layer_base fold window indexed s_fwlo[y] while frow read flipped row
  sy = OV_W-1-y -> fixed: both use sy; hard gate >=72 replaced by
  non-zero palette (soft-knee cut handles black).
- layer_sweep's k unclamped and off-palette hues -- sweep off.

Changes per review:
- main.c: bsp_display_brightness_set 100 -> 70 (AMOLED/prism glare);
  audio cap back to 20 fps (measured with 21 fps cap it ran 20.7, above
  the 19.4-20.0 target).
- ov_pal_g soft-knee black cut + hue ceiling r<=135 g<=56 b<=14. Note:
  the review's 95..200 knee threshold wiped out 8 of the 12 leak
  frames (their pixels sit below sum 95 in the rebaked palette, 0% pass
  rate), so the knee was moved to 48..140 -- verified pass rates and
  fold output restored.
- Palette scale >>7 (up to 2x palette, still under hue ceilings):
  a >>8 scale can never exceed the palette's own dark entries.
- Fold og continuous (no MEAN>56 step), ~17 s breath + 0.35 s loop
  fade; window cache keyed by li only (row windows without weight
  threshold dependency... note: window computed from s_ovsum>48 only,
  independent of gain, so caching by li is correct).
- Chromatic-tint Screen in blit_text (blend_leak branch) and in
  layer_burn via screen_warm_px (add_nearest warm mode, tri_d dither in
  main pair loop). Ivory 192/180/160.
- layer_burn: edge-anchored tongues (side_l left/right, cx 0.42/0.58
  reaching into text), bdy centred on lyric rows, 30% dormant epochs,
  active fr in [0.12,0.56] with sqrt(u)*(1-u)^2 decay, s_burn rebuilt
  per epoch at full 8-bit then blur, Screen-warm composite. corner_burn
  default 110.

Device: 120 s MP3, 0 resets, fps median 19.5 (in 19.4-20.0), min 14.3 =
intro; base_us med 1334 / max 2120, burn_us med 4 (dormant), int=108 KB.
Parity 27 exact, canaries clean; host 160 s budget check: no blown
pixels, no non-warm pixels, bright max R=230.

---

## Update 22 (v8.18.27++): type size and stroke weight restored

Field: type looked smaller and thinner than before -- caused by the
review's MAX_W 244 -> 212 (fit-to-width shrank glyphs) and its style2
de-dilation (thinner strokes). Restored MAX_W/TEXT_W to 240 and put
the core dilation back (halo stays soft at blur 1.5 / 0.30 so it does
not read as ghosting). Geometry check on host: widest row spans
209 px (x 34..243), clearing the strip inner edge at ~266 by 23 px;
on left-side strips (text cx 0.60W) the left edge sits at ~88 vs band
inner edge ~64.

Deck rebaked locally (62 cards; alpha bytes 343 KB -> 443 KB).
Device: 90 s MP3, 0 resets, fps median 19.4, text_us med 434 us.

---

## Update 23: sticker flat-top, cut lines, green lines, type & ending polish

From field video review:

1. Sticker flat-top + razor cut lines: ov_pal_g's per-channel hard
   ceilings (r<=135, g<=56, b<=14) removed -- replaced by multiplicative
   hue softening (G x 190/256, B x 110/256) with og clamped to 95..125
   before breath/fade so the dark-red -> caramel -> warm-orange gradient
   survives. layer_burn's s_burn gets forced-zero windows at top and
   bottom of the buffer and at the inner (non-rim) edge, eliminating
   the straight horizontal cut at bdy.
2. Green horizontal glitches at right edge: WIN_X0/WIN_Y0 were 23/63
   (odd) -> aligned even (22/62, `& ~1`). Added FNV-1a dirty-strip
   hashing during byte-swap: unchanged 40-row strips are not re-sent
   over QSPI (forced full send after panel_clear or mode switch).
3. Strip presence: right_leak 120 -> 155 (v<=1 clamp retained).
4. Dwell & ending: last lyric line cutoff tightened from ent["last"]+1.5
   to +0.5 (note: the sidecar's `last` for line 11 `所有改變` itself is
   88.41 s, an interpolated value). End-title vinyl kind==2 card now
   occupies the last 10 s (was last 4 s -> ~26 s empty film tail), and
   the intro vinyl fades in over 0.8 s so the loop wrap from fade-to-
   black is not a hard cut.

Checks: parity 27 exact, canaries clean; host blot R histogram spans
48..144 (13 levels, no single flat-top), max single-row R step 23.6, no
white blowout. Device: 150 s MP3, 0 resets, fps median 19.5 (in
19.4-20.0), median render 12 ms (down from ~15 -- dirty-strip skip).

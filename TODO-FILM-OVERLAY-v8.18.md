# TODO v8.18 — real-footage overlays + edge print + standard sprocket proportions

For the local agent. Base: v8.17 (a678822), native Super 8 engine,
23.4-23.6 fps on device. Do not regress the frame budget
(render 30-38 ms + 4.8 ms flush); profile per layer like v8.16.5.

## Selected materials (already baked, in repo)

`assets/film-overlay/` — 128x128 RGBA PNGs, alpha baked from
brightness (black-background clips; normal alpha compositing
approximates Screen). Stretch to the 322x322 prism window.
Source clips are NOT in the repo (licences forbid redistributing
the files; repo is public). Manifest: `assets/film-overlay/manifest.json`.

| Layer | Frames | Source | Licence |
|---|---|---|---|
| `leak-00..11` resident light leak | 12 / 5.84 s loop | Mixkit 48011 "Light Leaks overlay" | Mixkit, personal use |
| `dust-00..07` resident dust | 8 / 10 s loop | Chipscat Super8 free pack, Dust Light | free personal+commercial, no redistribution of files |
| `sweep-00..09` card-entry burn | 10 / 2.25 s | Chipscat SCORCH free, Burn Sweep Left Amber (vertical) | same |

Rejected after compositing test on a lyric card: Honey loop
(full-frame yellow lift kills hologram black), Super8 orange leak
(fights the strip), sprocket flash (whiteout, 640x360), Super8
frame+hole (hole cropped by prism, 4:3 gate eats width), liquid
amber burn (too full). Sprocket strip stays procedural — no free
asset matches the reference video's double orange strip; the
v8.17 wandering strip is closer than any of them.

## Integration

1. Bake frames into a C array at build time (tools/ script, like the
   deck bake): indexed8 or RGB565+alpha8, 128x128. 30 frames
   indexed8 = ~480 KB; check app partition headroom first
   (v8.14-era app left ~9%; re-measure on v8.17).
2. Z-order per v8.17: base -> lyric -> leak -> burn -> damage.
   - leak: resident, cycle 12 frames over ~5.8 s (2 fps step is
     enough; crossfade optional), opacity ~0.55, OVER glyphs —
     overlap with text is intentional (user: more real). Keep the
     x<0.80W alpha clamp guardrail.
   - dust: resident, 8 frames over 10 s, opacity ~0.8. This
     supplements, not replaces, the procedural dark dust that
     bites strokes.
   - sweep: on card entry, 10 frames over 1.2 s, opacity envelope
     0.85*sin(pi*t/1.2). Peak may wash the glyph — acceptable,
     that instant is a card change.
3. Upscale 128->322 with the existing nearest/bilinear path;
   softness is correct for leaks. Watch texture/RAM: decode one
   frame per layer at a time, no full set in PSRAM.
4. Acceptance: super8_preview states + 10 s mp4 like v8.17;
   on-device fps line must stay >=23 at the 24 cap; log render
   split for the three new layers.

## Borrow from 10.tools film-frame generator (details only)

Reference: https://10.tools/video-audio/film-frame-overlay/
(procedural generator; do NOT use its output as an asset — a static
gate overlay would fight the wandering strip). Borrow two details
into the strip drawing in `main/super8.c`:

1. **Edge print**: amber edge markings along the strip rebate —
   frame numbers alternating with short stock text (e.g. "S8 7219"
   style, invent our own, no Kodak trademark), printed in the
   strip's exposure-linked colour so it fades in dark-idle and
   clips at burst peak like the rest of the strip. At 322 px wide
   keep glyphs >=5 px tall or it turns to noise; test in preview
   close-up before committing.
2. **Standard sprocket proportions**: Super 8 perforation is
   ~0.91 x 1.14 mm (tall slot), pitch 4.234 mm, beside frame
   centre; 35mm KS is 2.794 x 1.981 mm at 4.75 mm pitch, both
   edges. Our strip is a stylised double strip — keep the look,
   but set hole aspect/pitch from the 35mm KS ratio
   (w:h = 1.41, pitch = 1.70 x hole height) instead of eyeballing,
   so the rhythm reads as real film. Verify against preview
   close-up; if it reads worse at 322 px, keep current geometry
   and note why in the commit.

## Out of scope

- No PocketJS lyric path changes (v8.14-era overlay bake there is
  superseded; do not revive).
- No source .mp4s in git. Baked frames only.

## Update 2026-12-29: frames rebaked after banding review

External review of the first video-overlay build found banding /
mosaic blocks / olive cast and full-screen wash frames. Root causes
were in MY bake, confirmed by measuring alpha coverage:
leak frames 7-9 had alpha-mean 0.15-0.22 (near full-screen),
sweep peak frames 0.95-0.98, frames were 128x128 (2.5x upscale to
prism), and RGB was normalised by alpha which amplifies dark
chroma noise (the olive cast). Frames rebaked:

- 256x256, bicubic scale, Gaussian blur sigma 6 (leak/sweep only;
  dust stays sharp).
- Black-level cut 0.14 + gamma 1.75 on luma -> energy; dark areas
  return to pure black for prism transparency.
- Colour remapped through warm film LUT (dark red -> caramel ->
  amber -> warm white); no source chroma survives.
- Coverage caps: leak alpha-mean <= 0.12 (now max 0.071),
  sweep <= 0.55. Resident leak opacity can go back up to ~0.8
  since frames are pre-attenuated; tune in preview.
- Upscale on device must be bilinear, never nearest.

Other review points (engine-side, not material): sprocket strip
read as dense ladder over text with sharp "S8 7219" -- if edge
print lands, keep it soft/low-contrast, pitch ~0.16H (5-6 holes),
strip parked x in [0.88W,0.99W] except burst lunge; per-row fade
alpha must be independent (row1 flashed black when row2 entered);
scratches 8-15% of frames, 1-frame life, slight bend, alpha
0.18-0.35; reduce glyph high-frequency noise, keep smooth ivory
core + halation.

## Update 2026-12-29 evening: seam row still visible on v8.18.5

User confirms the rainbow horizontal line is still present on the
latest build (v8.18.5, fb54353), same position left of the title
glyphs. So the 1-row overlap as implemented does not hide it.

Code read (main/main.c strip loop): each strip renders/sends
[y-1, y+40), i.e. it re-sends the PREVIOUS strip's last row.
But the garbage row in the field photo sits at window row 160,
which is the FIRST row of a strip transaction, not the last row
of the previous one. If the CO5300 QSPI artifact corrupts the
first row of each transaction (window-command settle / first DMA
burst), re-sending row 159 does nothing for row 160.

Fix candidates, in order:
1. Forward overlap instead: each strip sends [y, y+41), so the
   next strip's first (garbage) row y+40 is overwritten by...
   no -- that still leaves the next transaction's own first row
   as the final writer. The overwrite must come AFTER the
   corrupting transaction.
2. Trailing repair pass: after all strips, re-send each boundary
   row (160, 200, ...) as its own 1-row transaction, or re-send
   the boundary rows in a second sweep. If a 1-row transaction's
   first row is itself corrupted, send 2 rows [b-1, b+1) so the
   repair's garbage lands on b-1 and b gets clean data... then
   b-1 needs repair too. Test empirically which row of a
   transaction is corrupted: render a solid colour with row
   markers and photograph.
3. Whole-window single transaction from PSRAM framebuffer
   (known fallback, costs the ~130 cyc/px store penalty;
   measure fps before committing).

Diagnostic first: solid-black frame with white 1px lines at
rows 159/160/161 (and 199/200/201) to pin exactly which row
carries garbage, then choose 2 vs 3. Do not ship another blind
overlap variant.

### Correction same evening: the line MOVES

User: the line moves. That kills the fixed-seam theory (and the
overlap-row analysis above): a strip-boundary artifact would sit
at a fixed row. A moving horizontal rainbow segment is a TEAR
line -- the CO5300 scans GRAM out at its own refresh rate while
we write strips asynchronously (no TE sync anywhere in main.c:
no on_color_trans_done wait, no TE GPIO), so the boundary where
the write front crosses the scan front shows a torn/garbage row,
and it drifts because 23 fps writes are not phase-locked to the
panel refresh. It is only visible where old/new content differs
(near glyphs), which is why it appeared beside the title.

Fix options:
1. TE sync: CO5300 TE pin -> GPIO interrupt, start the strip
   sweep in the blanking interval. StopWatch reference does
   wait_refresh. Needs the TE pin routed on this board -- check
   schematic/netlist first; if not routed, option 2.
2. Phase-lock by timing: measure panel refresh period (or set
   it via CO5300 registers) and pace frame starts to it; weaker
   than TE but no hardware dependency.
3. Accept + hide: tear is least visible on dark content; the
   rainbow colour suggests the torn row is not just old/new mix
   but partially-written QSPI data -- a whole-window single
   transaction shrinks the write window and may reduce it, at
   the PSRAM store cost noted earlier.

Diagnostic: log frame start times vs a photodiode/TE if
available; simpler -- sweep frame cap 18/20/24 fps and watch
whether the line's drift speed/direction changes with cap.
If yes, tear confirmed.

## Update 2026-12-29 night: film strip absent in 10 s field video

User video: lyrics only, orange glow only as a thin line at the
rim edge, no perforations visible for 10 s. Code read, three
stacked causes, all by-design parameters compounding:

1. Envelope period is ~55 s (sin(t*0.113) in strip_envelope).
   Measured over the song: env < 0.10 for ~18% of the time with
   the longest dark stretch ~25 s; env below the 0.42 medium
   floor ~30%+. A 10 s clip inside a dark stretch shows almost
   nothing. Flare bursts (every ~4 s, 0.3-1.0 s) are the only
   guaranteed appearances, and at low env they read as the rim
   line in the video.
2. Vertical Gaussian window centre wc = 0.5 +- 0.55 wanders
   off-window (wc up to 1.05 / down to -0.05) with wh as low as
   0.50, so even at medium env the visible band can sit mostly
   outside the frame.
3. Holes are black cutouts; they only read against the glow.
   Glow at the hole column (x=hx=10 of bw=19) is
   0.62*fall^2 = 0.62*0.28 = 0.17 before env/rowm scaling, so
   at env 0.42 the hole surround is ~7% of strip colour --
   invisible on camera and marginal in the prism.

Suggested rebalance (keep holes rim-locked):
- Envelope: period ~20 s (0.113 -> 0.31), dark floor env
  0.06 -> 0.18, medium floor 0.42 -> 0.55. Film should never
  fully leave for >5 s.
- wc clamp to [0.25, 0.75], wh floor 0.65.
- Glow fall^2 -> fall^1.5 or coefficient 0.62 -> 0.85 so the
  hole column surround reaches ~0.30 at medium env.
Verify with a 30 s host preview sampling env/wc extremes, not
just acceptance timestamps, plus field video.

### Addendum: prism crop is a co-cause

Window is 322x322 centred on the 368x448 panel (WIN_X0=23,
WIN_Y0=63). Hole centres walk [0.90W, 0.97W] = window x
290..312, i.e. only 10..32 px from the window edge. The 25.4 mm
prism covers ~322 px nominally, but its edge vignette /
reflection falloff eats roughly the outer 10% -- the hole
column sits inside that dead zone. In direct-view video the
glow (which extends inward, fall^2) shows as the thin rim line
while the holes at the extreme edge are lost; in the prism it
is worse. This stacks with the envelope/window causes above.

Fix direction: move the hole column inward to
[0.82W, 0.88W] (x 264..283, 39..58 px from edge) and accept
glow washing the right glyphs (user already accepted text/leak
overlap), or shrink the lyric layout width to leave a film
margin inside the prism-safe area (~0.86W). Verify in prism,
not just direct view.

## Update 2026-12-29 night: animation repetition -- direction flips

User: the animation feels repetitive; can direction change,
e.g. flipping. Current motion is all one-way: strip scrolls
down at fixed 46 px/s (scroll = t*46), hole column locked
right rim, shear lean oscillates but never inverts sign
regime, leak loop 5.84 s, envelope ~55 s. The eye learns the
loop within one verse.

Cheap direction variety, all parameter-level in layer_leak /
strip_envelope, no new assets:

1. Scroll direction flips at phrase boundaries: scroll phase
   integrated (phase += dir*46*dt) instead of t*46, dir flips
   on card change with ~30% probability or every 2-3 cards.
   Film running backwards briefly reads as projector rewind --
   keep flips at card boundaries so it never fights a reveal.
2. Strip side flip: hole column mirrors to the left rim
   ([0.03W,0.10W] -> after the prism-safe move [0.12W,0.18W])
   for a whole verse/section, flipping during a dark-envelope
   moment or sweep so the jump is masked. add_nearest dxs and
   shear sign mirror; glow fall direction mirrors in the tile
   prep (x -> bw-1-x).
3. Shear lean sign: ang already oscillates; widen amplitude
   occasionally (hashed per card, 1 in 4 cards lean 2x) so the
   strip sometimes visibly slants the other way.
4. Leak/sweep direction: resident leak is folded into base
   (no direction to flip cheaply); the procedural flare can
   occasionally enter from the left when the strip is on the
   left (follows #2 automatically if mirrored together).

Guardrails: flips only at card/section boundaries or during
dark envelope; never flip mid-reveal; lyric text itself never
mirrors (prism already mirrors once). Preview: 30 s covering
at least one scroll flip + one side flip.

## Update 2026-12-29 late: strip has no readable complete shape

User still cannot see the film strip's complete shape, even
after v8.18.13 moved the hole column to 0.87W and v8.18.15
added direction variety. Diagnosis: what renders is a soft
glow gradient (fall^2) with black holes punched in it -- there
is no defined strip body. No two parallel edges, no band of
near-uniform amber for the holes to read against, and the
Gaussian vertical window + envelope mean even that gradient
is usually partial. A shape needs boundaries; currently every
boundary is a fade.

Fix: give the strip a body.
- Band of defined width (~36-40 px full-res) centred on the
  hole column, fill at 0.55-0.75 of strip colour (not a
  gradient to zero), with two edge lines: inner edge brighter
  (rebate line ~1.0), outer edge falling off over ~4 px.
- Holes stay black cutouts but now read against the filled
  band at all envelope levels above dark-idle; hole rim glow
  retained.
- Vertical window: keep Gaussian ends but wh floor higher /
  wc clamp tighter so at least 4 holes are inside the window
  at medium envelope; complete shape = edges + >=4 holes
  visible simultaneously.
- Envelope floor: medium floor already raised in v8.18.11;
  verify on device that band fill at medium env is visible in
  prism, not just direct view. If fill lifts black too much
  for the float, narrow the band rather than dimming it --
  shape first, brightness second.
Acceptance: field photo/video in prism where a viewer can
trace both strip edges and count holes without being told.

## Update 2026-12-29 late: lyric misalignment is deck-side, not files

User confirms the .lrc and the recording are aligned as a pair.
So the on-device misalignment comes from how the deck/playback
consumes them. Code read, three suspects in order:

1. Uniform step spread (tools/lyric_cards.py specs_from_lrc):
   each line's reveal steps are spread evenly,
   step = span/len(steps), span = line duration minus a
   0.5-1.5 s gap. Singing is not uniform -- held notes and
   pauses inside a line make chunk reveals drift early/late
   within the line even when line starts are exact. Long lines
   (8 s) drift most. This matches "some lyrics misaligned"
   rather than a constant offset.
2. Duration source: deck duration resolves from --duration,
   else .lrc [length:] (191 s for the current pair), else
   default. If the audio partition was baked from a different
   cut (earlier original was 187.62 s) than the deck, every
   timestamp scales wrong by ~1.8% -- ~3 s by the outro.
   Verify LYRIC_DURATION_SEC in the baked header equals the
   audio partition header duration; log both at boot.
3. Gate offset: lyric clock resets when the music gate
   releases (main.c:918), but codec/DMA startup latency after
   release is not measured; a constant 100-300 ms audio lag
   would shift everything uniformly. Measure with a click
   track or log first-sample-out time vs gate release.

Fix direction: (a) weight step durations by chunk glyph count
instead of uniform; better, optional per-chunk timing from
local forced alignment of the user's own recording (timestamps
only, deck stays uncommitted). (b) Boot log + assert deck vs
audio duration. (c) Measure gate-to-first-sample once, bake
as LYRIC_AUDIO_LAG_MS compensation.

### Correction: short lines are the trigger

User: the misalignment is caused by short lines. That fits
the deck math precisely:
- gap = min(max(0.5, usable*0.18), 1.5): a 3 s short line
  loses 0.54 s, a 2 s line loses the 0.5 s floor = 25% of its
  span, so its reveals are compressed toward the line start
  and finish early, then hold static until the next line.
- MIN_STEP 0.35 s merging: short lines with several chunks
  get steps dropped (rows==layout filter, then steps[::2]),
  so chunks appear in bigger jumps at uniform times that do
  not match the singing.
- Long lines have span to absorb both effects; short lines
  show them at full strength.

Fix: gap proportional only, no 0.5 s floor for usable < 4 s
(gap = usable*0.12, cap 1.5); MIN_STEP merging only when
span/len < 0.22; weight step durations by chunk glyph count
so short-line chunks land on their syllables. Acceptance:
shortest five lines in the deck, chunk reveal vs vocal onset
within ~150 ms in host preview with audio.

### Correction 2: the row break (断句) is the root

User: it is the line-breaking. Precise mechanism:
pack_rows() greedily packs tokens into rows of <=5 glyphs and
rebalances orphans -- a purely typographic break with no
knowledge of the musical phrase. two_row_steps then reveals
row 1, then row 2 at the uniform step time. When the
typographic break falls mid-phrase (or a short line packs
into rows whose break is not where the singer breathes), row
2 appears at span/2 regardless of when those syllables are
actually sung. Short lines expose it most because one break
is a large fraction of the line.

Fix direction:
- Break preference order: punctuation > keep-phrase boundary
  > jieba token boundary nearest the musical midpoint;
  never break inside a keep phrase (check_chunks.py already
  audits word splits -- extend it to report break position
  vs line midpoint).
- Step timing weighted by row glyph count, not uniform:
  row 2 start = t + span * glyphs(row1)/glyphs(line).
- Optional manual break marker in a sidecar (line index ->
  break after N glyphs) for lines where typography and
  phrasing disagree; user-supplied, deck stays uncommitted.
Acceptance: audit tool lists every line's break + row2 time;
field check the previously misaligned short lines.

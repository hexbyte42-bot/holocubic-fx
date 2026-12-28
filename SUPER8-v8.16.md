# v8.16: the Super 8 film lyric engine

Lyric mode is now `main/super8.c`: a three-stage state machine over the
song timeline, written to the spec in the task brief and verified on the
host before touching a board.

## Why native, and why now

The spec asks for 18–24 fps of per-frame pixel work -- exposure flicker,
grain, a blurred sprocket leak, a breathing film burn, random scratches,
gate weave, a VHS tear and a bouncing logo. The PocketJS lyric UI
measured **1.5 fps** on device (v8.12.1 log: `ticks=34` in ~22 s,
`max frame 751 ms`), and every one of those effects is per-pixel work a
script renderer driving a software rasterizer cannot afford. So mode 0
renders through the native engine; `pocket_lyric_start()` is no longer
called. The linker then garbage-collects the unreferenced PocketJS entry
points and the app image falls from 4.78 MB to **2.47 MB** (factory
partition 80% free). The PocketJS sources stay in the tree for
re-enabling; nothing else uses them.

`main/super8.c` has **no ESP-IDF includes**. `tools/super8_preview.c`
compiles the same translation unit on the host against the baked deck,
so the contact sheet and the preview video are produced by exactly the
code the device runs -- the verification assets are not a re-
implementation.

## The timeline

```
[0, first line)            INTRO_VINYL   black; rotating record, static
                                         highlight wedge, title + plated credit
[first line, dur-4)        LYRIC_FILM    the Super 8 gate
[dur-4, dur)               OUTRO_DVD     0.4 s VHS scanline tear, then
                                         snow + vignette + bouncing logo
```

`SUPER8_OUTRO_SEC` (4.0) lives in `super8.h`; `tools/lyric_cards.py`
mirrors it so the end-title card finishes where the outro begins.

### Stage B layer order, bottom up

0. **Base + flicker + grain.** Warm charcoal `#080706`, ±2..4 levels of
   per-frame lamp flicker, per-pixel grain whose amplitude is
   `cfg->grain`.
1. **Right sprocket leak.** Only `x ∈ [0.82W, W]`. The band colour
   breathes between `#6E180B`, `#D96818` and `#F2A63B` on two
   incommensurate slow sines (3–6 s, never quite repeating); rounded
   perforations scroll with a per-frame ±1.5 px pulled-film jitter. The
   band is rendered at half resolution, box-blurred twice (radius 5,
   ≈10 px at full res -- the spec's `W*0.015..0.025`) and added
   bilinearly, so it reads as an optical leak rather than a vector
   stripe.
2. **Lower-left film burn.** A quarter-res blob, outer `#B82E14` to core
   `#E5B84B`, blurred and added; height, x offset and alpha (0.25–0.70)
   breathe on independent slow sines.
3. **Scratches + dust.** 25–35% of frames draw 1–2 one-pixel vertical
   cream lines at 0.25–0.65 alpha, biased to mid-frame, full or partial
   height; <15% of frames add 1–2 px dust specks. All derived from
   `s8_hash(frame)`, so a frame's scratches are a pure function of its
   index.
4. **Lyric chunks.** See below. Gate weave shifts the whole text layer
   by ±1 px every 3 frames.

Everything is a pure function of `(t, frame)`: no cross-frame state, so
host and device agree and previews reproduce exactly.

### Chunked reveal, four glyphs at a time

`tools/lyric_cards.py` now splits each `.lrc` line into phrases of at
most four glyphs (punctuation rides along, never counts), and each
phrase into cumulative two-glyph steps -- `散步` → `散步聊天`, exactly
the step-wise append the brief describes; a one- or two-glyph phrase is
a single step, which is how an emphasised single character gets its own
screen. Steps are spread over the line minus a **strict pure-film pause**
of 0.5–1.5 s, so between lines only leak, burn and scratches move. Steps
faster than 0.30 s are sampled down evenly so a short dense line reads as
karaoke, not flicker.

Glyph size follows chunk length: one row of ≤2 glyphs at 128 px, two
rows of two at 108 px (canvas 512×256, power-of-two); longer legacy text
falls back to two rows at 76 px. That is the "字大一些" ask: at most four
glyphs on screen, each ~1.5× the old line height. Title cards set one
row at `INTRO_TITLE_SIZE = 30` -- the reference device's title line is
about 6% of the window height, and a 64 px title pushed the artist plate
off the bottom of a 322 px window.

Text centres on `x = 0.42 W`, the asymmetric safe area: the right 18%
belongs to the sprocket band.

## Configurable knobs (`super8_cfg_t`)

`show_progress_bar` (0), `show_subtitle` (1), `right_leak`,
`corner_burn`, `scratch_strength`, `grain`, `vinyl_body`
(0 = dark `#161618` per the brief, 1 = brushed silver per the earlier
reference photo). All 0..255 where scaled, so prism brightness can be
trimmed on device without a rebuild of the logic.

## Verification assets

Produced by `tools/super8_preview.c` + ffmpeg/PIL from the device code:

- `keyframes.png` -- the five required states: intro vinyl, cumulative
  reveal mid-fade, full four-glyph chunk on a frame that also carries a
  scratch (frame index chosen by evaluating the engine's own scratch
  hash), pure-film gap, DVD outro.
- `preview-12s.mp4` -- 240 frames at 20 fps over t = 17..29 s: intro
  hand-off, two lines of step-wise reveal, two pure-film pauses; enough
  to judge leak breathing, scratch frequency and fade smoothness by eye.

Both ship in the flash package next to the binaries.

## Device-side expectations

Per frame the engine touches ~103k base pixels, ~19k leak-upscaled,
~11k burn-upscaled and ~30k glyph nibbles -- single-digit milliseconds
at 240 MHz, against a display flush of ~5 ms for 207 KB of strips.
18–24 fps should hold with headroom; `main.c` already logs
`lyric: %.1f fps` for mode 0, which is the number to check first on
device. The old PocketJS diagnostics (`wall_ms`, runner stats) no longer
apply to this mode.

## Files

```
main/super8.c / super8.h   the engine (IDF-free)
main/lyric.c               deck adapter + music fallback; old draw half gone
main/main.c                mode 0 no longer starts PocketJS; banner v8.16
main/CMakeLists.txt        + super8.c
tools/lyric_cards.py       chunking, big glyph sizes, intro size, sub size
tools/make_lyric_data.py   passes the new sizes through
tools/make_pocket_assets.py  same, for the (now unused) PocketJS deck
tools/super8_preview.c     host harness for the verification assets
```

Not committed, as before: the baked `.lrc` deck (`main/lyric_data.h`,
`pocket/cards.ts`, `pocket/images.json`, `pocket/assets/*.png`) carries
the song's lines and the repository is public. The committed default
deck is additionally stale against the new renderer sizes; re-bake where
the fonts live.

---

# v8.16.1: the five field notes from the prism

On-device feedback after the first Super 8 flash. All five addressed;
each is verified in `keyframes.png` / `preview-12s.mp4` (regenerated).

## 1. Semantic rows instead of fixed 2-char cuts

The old cutter split every 2 glyphs, which broke English words mid-token
(`bar` -> `b` + `ar` across screens), split compounds (介紹, 深水埗), and
left single-glyph orphan screens. Now:

- Tokenise with **jieba** so CJK compounds stay atomic; ASCII words and
  digits are never split. An optional `--keep` sidecar (one phrase per
  line, gitignored with `music/`) forces phrases the segmenter still
  gets wrong.
- Pack tokens into rows of at most 5 glyphs, breaking after punctuation,
  then rebalance so no line ends on a single orphan glyph.
- Row size auto-fits by **em width**, not character count: CJK ~1.0 em,
  latin ~0.55, space ~0.3. Counting characters made a seven-letter
  English word shrink its whole card to 36 px.
- `ROW_BASE = 72` (the ~25% shrink asked for, from 108) capped by the
  fit, against `TEXT_W = 0.82*W - 8` so the sprocket band keeps its
  breathing margin.
- Accents: an `--accents` sidecar tints listed phrases amber
  (`color 1`), the brief's "visual accent" option.

Deck went from 134 cards / 2.07 MB of alpha to **62 cards / 498 KB**.

## 2. Pinned row slots: no more first-row jump

The card format now carries the layout, not just what a step shows:
`layout` (1 centred / 2 pinned slots), `rows` (how many this step
reveals), `dy[]` (row slot offsets) and `block_h` (the **full** layout
height). A two-row card's first step references row 0 only but carries
the same `block_h` and `dy[0]`, and the renderer anchors on
`0.47*H - block_h/2` -- so row 0 is at its top slot from the moment it
appears and does not move when row 1 joins. Verified by rendering both
steps of a pair and diffing row 0's lit-row band: identical.

## 3. Vertical safe area

The block is clamped into `[0.15H, 0.85H]` and centred at `0.47H`
(slightly high), so a low second row can no longer sit in the rainbow
band the cube's bevel throws across the bottom of the glass.

## 4. Scratches under the text, warmer and dimmer

Scratches were already composited before the text layer; what read as a
hard digital stroke was their brightness. Now warm cream
`(206..230, -6, -20)` at **0.20-0.45** alpha instead of near-white at
0.25-0.65. Main text moved from `#F5EFE2` to **`#F3E7D3`** -- pure white
read cold against the caramel band through the prism.

## 5. Accents

See item 1: `--accents` tints keyword phrases amber, echoing the
sprocket band. The "+15% scale" alternative was dropped deliberately:
the fit cap already binds at 4-5 glyph rows, so a scale bump would
overflow the safe width rather than read as emphasis.

## Cost

`super8.c`'s half/quarter-res blur buffers are ~39 KB of internal BSS:
DIRAM remain 212 191 -> 173 331 B. Runtime internal demand dropped more
than that, because PocketJS is no longer started and its 58 880 B of
staged DMA transfer buffers are never allocated. Image 893 776 B --
factory partition 93% free.

---

# v8.16.7: the framebuffer leaves PSRAM

The v8.16.5 profile said base 16.0 / leak 21.8 / burn 8.9 ms. The
pair-store change of v8.16.6 then produced base 13.9 / leak 25.2 /
burn 11.0 -- pure stores improved, read-modify-write layers got
*worse*. That pattern rules out loop micro-optimisation entirely: the
cost is per PSRAM access, ~130 cycles per pixel written, and no
rearrangement of the loop changes it.

So the framebuffer is gone. `super8_frame_range(fb, W, H, y0, y1, ...)`
renders rows [y0, y1) into a buffer whose row 0 is y0, and mode 0 in
main.c renders each 40-row strip straight into the existing internal
DMA strip buffer, byte-swaps it in place and submits it. There is no
window-sized framebuffer in this mode at all: every pixel the engine
writes lands in internal SRAM, and the separate bswap copy pass that
display_flush used to do is folded into the strip loop. Modes 1 and 2
keep the PSRAM double buffer and display_flush unchanged.

Verified two ways on the host before flashing:
- range parity: assembling nine strip renders is **bit-identical** to
  one full-frame render, over 9 timestamps x 3 frames (27 cases),
  including intro, gap, lyric and both outro sub-stages;
- visual parity against the pre-change engine: mean |delta| <= 0.4,
  max 2 luma levels (the leak band's pair-rounding edge, since reverted
  to 16-bit RMW which measured faster for read-modify-write).

Expected on device: base fill 13.9 ms -> ~1-2 ms (internal stores),
leak/burn upscales ~25/11 -> ~4/2 ms (internal RMW), i.e. render
~52 ms -> ~12-15 ms, frame ~25-28 ms -> ~36-40 fps before pacing. That
is above the brief's band, so the next change after this is a **24 fps
cap** in the mode-0 loop, banking the rest as power and PSRAM bandwidth
(the mp3 decode and the QSPI DMA both share that bandwidth).

DIRAM cost of the change is +4 160 B of static (strip loop code); the
two 207 KB PSRAM framebuffers stay allocated because modes 1 and 2 still
use them, but mode 0 no longer touches them.

---

# v8.16.7: 23.6 fps on device, capped at 24

## The measurement loop that got here

Each round: flash, read `render us/frame`, cut the named layer, verify
pixel-parity on the host, re-flash.

| round | fps | render | what the profile named | what changed |
| --- | --- | --- | --- | --- |
| v8.16.1 | 11.4 | 60 ms | (no split yet) | -- |
| v8.16.5 | 19.6 | 37 ms | base 16 / leak 22 / burn 9 | per-layer profile added |
| v8.16.6 | 6.3 | 152 ms | leak 107 / burn 28 | pair stores; **and a bug**: `s_frame++` per *strip*, so the leak/burn offscreen prep ran 9x per frame and every strip got its own grain phase and weave offset |
| v8.16.7a | 18.5 | 48 ms | leak 26 / burn 11 | frame index shared by all strips of a frame; prep cached per frame |
| v8.16.7b | 27 | 30 ms | leak 15 / burn 4.6 | bilinear upscale replaced by exact integer nearest (the band is exactly 2x, the burn exactly 4x; the low-res blur already provides the softness) |
| v8.16.7 | **23.6 capped** | 28 ms | -- | branchless clamp in pack565; base fill table-driven (9 packed values); **24 fps cap** |

The v8.16.6 regression is the cautionary one: the profile slots are
accumulated per `super8_frame_range` call, and strip rendering calls it
nine times per visual frame, so a per-frame cache keyed on the frame
index missed nine times and each strip invented its own grain phase.
The host canary/parity tests (below) are what caught the accompanying
heap overflow before it reached a board.

## Host-side guards now in the routine

- **Heap canaries** around the strip buffer, per layer config and per
  strip: caught `add_nearest` being called with `sx=2` meaning "2x"
  when the parameter is a *shift*, i.e. 4x -- 58 pixels past the end of
  every row.
- **Range parity**: nine assembled strip renders bit-identical to one
  full-frame render, 27 cases.
- **Visual parity**: every optimisation diffed against the previously
  verified render; the final engine is mean 0.000 / max 0 against it.

## Where the remaining 28 ms actually is

The slots (per frame, i.e. x9 strips) now read base 4.9 / leak 15.5 /
burn 5.0 / text 2.4 ms. Leak is still ~740 cycles/pixel for a nearest
upscale with an additive blend, which no loop rearrangement moved; the
calibration slots (since removed) proved memory at 736 MB/s and the CPU
at full clock, so it is not bandwidth or frequency. With the 24 fps cap
holding at 23.6 and ~9 ms banked per frame, chasing it further is not
worth flash cycles: the brief's band is met.

## Also in this round

- Default speaker volume 60 -> 30 (bench-friendly; a Bad Apple mode tap
  still overrides and persists it in NVS).
- `main.c` mode 0 caps at 24 fps: the engine now renders faster than the
  film should run, and the surplus is worth more as power and PSRAM
  bandwidth (mp3 decode and QSPI DMA share that bus) than as frames
  nobody asked for.

---

# v8.16.8: the sprocket strip wanders and leans

Field note: the strip sat pinned to the right edge forever. It is film,
so it should move -- drift across the frame, cross the lyric, lean.

`layer_leak` now composites the band with a per-row horizontal offset:

- **wander**: `-(0.5+0.5*sin(0.19t + 1.1*sin(0.057t)))^1.8 * 0.62*W`, so
  the strip lives near the rim most of the time and sweeps across the
  lyric roughly every 26-40 s (the inner sine makes the period
  incommensurate, so it never repeats on a fixed schedule).
- **tilt**: `shear = tan((0.10+0.10*sin(0.061t+2)) * sin(0.043t+0.7))`,
  up to ~+-12 degrees. A shear is what a small rotation of a tall thin
  strip looks like, and it costs one multiply per row -- a true
  per-pixel rotation would cost the same ~740 cycles/pixel the leak
  already pays, over a much larger footprint.
- Both are additive, so crossing the glyphs reads as film laid over the
  projection rather than a hole in the text; the breathing colour and
  the scrolling perforations are unchanged.

`add_nearest` gained the per-row offset and, with `dx` no longer fixed at
the rim, proper column clipping on every branch (head, pair, tail) --
a wandering band can start off-screen left or run past the right edge.

New knobs: `cfg->strip_wander` and `cfg->strip_tilt` (0..255, default
full), so the prism-brightness tuning pass can dial the sweep back
without touching the code.

Cost on device: leak 1.72 -> 1.89 ms per strip (+0.2 ms/frame); fps
unchanged at the 23.6 cap. Canary, range-parity (27 cases) and the
6-panel contact sheet (which now includes a strip-over-lyric frame) all
pass.

# v8.15: prism window 322×322, laid out instead of scaled

The panel is right; the *displayed region* was not. This fits the 25.4 mm
cube and, in the same change, removes the transform that cost v8.14
751 ms a frame.

## The window

The panel is 368×448. Its pitch, from the 1.8 in diagonal over
`hypot(368,448) = 579.8` px:

```
45.72 mm / 579.8 px = 0.07886 mm/px
25.4 mm / 0.07886   = 322.1 px  ->  322
```

which is exactly the value `fx.h` already documented for this cube. So:

```
WIN_W = WIN_H = 322          (was 368 x 380, the 30 mm case)
WIN_X0 = (368 - 322) / 2 = 23
WIN_Y0 = (448 - 322) / 2 = 63
```

The window covers panel x[23,345) y[63,385); everything outside stays
black. Both renderers carry the same numbers, because the same deck has
to land in the same place whichever one is up.

## Why v8.14's approach was the wrong one

v8.14 fitted the prism by putting `scale: 0.847` on the app's scene
container. That lands in roughly the right place, but `scale` is a real
animatable transform (`framework/compiler/animation.ts` maps it to
`PROP.scaleX/scaleY`), so every image in that subtree stops being an
axis-aligned unit quad and goes through the raster's bilinear triangle
path — `tex_tri_linear` at `engine/raster/src/lib.rs:3990/5388`,
per-pixel barycentric plus four filtered taps — instead of the quad
dispatch at 5545. That is the most expensive sampler in the file, applied
to the whole scene, and it is the leading suspect for the measured
`max frame 751 ms`.

v8.15 lays the scene out in window coordinates instead. Same picture, no
transform. This is lever 1 from `LYRIC-SYNC-v8.14.md` §2, and it was free
to take once the window had to change anyway.

The only transform left is the vinyl's `rotate`, on the intro card only
(15.4 s of 191 s).

## Couplings this had to handle

Changing `WIN_W`/`WIN_H` is not a two-line edit; four things break or go
wrong silently.

**1. `max_transfer_sz` would have broken the PocketJS display.**
`main.c` sized it off `WIN_W`:

```c
.max_transfer_sz = WIN_W * 40 * sizeof(uint16_t)   /* 322*40*2 = 25 760 */
```

but the display adapter always sends **full-panel-width** rows
(`PANEL_W × STRIP_ROWS × 2 = 29 440`). Those two were only equal because
`WIN_W == PANEL_W == 368` before. Now sized off `PANEL_W`, with a comment
saying why. Without this, every staged transfer fails
`esp_lcd_panel_draw_bitmap`'s size check and the UI never appears.

**2. Bad Apple would have overflowed the framebuffer.** `ba_draw` centres
a 368×276 video in the window:

```c
const int x0 = (WIN_W - bw) / 2;        /* (322-368)/2 = -23 */
uint16_t *dst = fb + (y0 + by) * WIN_W + x0;
...
dst[bx] = col;                          /* bx up to 366 */
```

With `x0 = -23` and `bw = 368 > WIN_W`, that writes 23 px before each row
and 45 px past its end — row skew plus a heap overflow past the last row.
The blit is now clipped to the window:

```c
int bx_lo = 1, bx_hi = bw - 1;
if (x0 < 0) bx_lo = -x0;
if (x0 + bx_hi > WIN_W) bx_hi = WIN_W - x0;
```

Verified: `bx ∈ [23,345)`, `by ∈ [1,275)` → framebuffer cols `[0,321)`,
rows `[24,297)`, all inside. And the *visible* result is identical to
before — panel columns 23..344, exactly the set the 25.4 mm prism showed
when the video was 368 wide. The cropped columns were behind the cube's
edge anyway.

**3. The ground dots would have vanished.** `lyric.c` placed them at
`y = 300 + depth² * 52`, absolute pixels tuned for a 380-tall window —
max y 352, off the bottom of a 322 window, so `blend_px`'s bounds check
would silently drop all 90. The band and the spread are now ratios of the
window:

```c
int y = (int)(WIN_H * 0.789f + depth * depth * (WIN_H * 0.137f));
int spread = (int)(WIN_W * (0.245f + depth * 0.408f));
```

For the old 368×380 these evaluate to `300 + depth²*52` and
`90 + depth*150` — identical, so the 30 mm case is unchanged. For 322:
band 254..298, clear of the progress line at 308.

**4. The deck's glyph width overlaps the borders.** `lyric_cards.py` had
`MAX_W = 304`, "usable width inside the film-strip borders" — true for a
368 window (368 − 2×22 = 324, 10 px margin each side), false for 322
(322 − 44 = 278). It is now derived:

```python
PRISM_WIN_W = 322
BORDER_W = 22
MAX_W = PRISM_WIN_W - 2 * BORDER_W - 20   # 258
```

## Both renderers, checked against each other

The app derives its constants with `Math.floor`, not `Math.round`,
because `main/lyric.c` computes them as `(int)(WIN_H * ratio)` and a C
cast truncates. Rounding put the vinyl, the intro card and the progress
line **1 px apart between the two renderers**; the geometry check caught
it. All four now agree:

| constant | native `(int)` | app `Math.floor` |
| --- | --- | --- |
| `VINYL_R` (84/380) | 71 | 71 |
| `VINYL_CY` (112/380) | 94 | 94 |
| `INTRO_Y` (212/380) | 179 | 179 |
| `PROGRESS_W` (132/368) | 115 | 115 |

Placement inside the 322×322 window, verified: vinyl y[23,165) x[90,232);
intro card y[179,307); non-intro card y[99,227); progress x0=103 w=115
y=308; dots 254..298. All inside, none overlapping the 22 px borders.

## Side effects

- Framebuffers shrink from 368×380×2 = 279 680 B to 322×322×2 =
  207 368 B each — **144 624 B of PSRAM returned** across the pair.
- Native flush strips shrink from 29 440 B to 25 760 B each (internal DMA).
- Fewer pixels to rasterise. The native framebuffers go from 368×380 =
  139 840 px to 322×322 = 103 684 px, **−25.9%**. The PocketJS runtime
  still owns a full 368×448 surface — `descriptor.height` is the panel,
  not the window — but the scene rect it damages shrinks by the same
  25.9%, and with it the copy the presenter does per frame. That is on
  top of dropping the filtered sampler, so v8.15 attacks the frame time
  from two directions at once.
- Image size 3 824 896 B, 70% of the factory partition free, DIRAM
  unchanged at 212 191 B remain. Build clean, no warnings from `main/`.

## Stale on purpose: the committed deck

`main/lyric_data.h`, `pocket/cards.ts`, `pocket/images.json` and
`pocket/assets/*.png` are **unchanged** in this commit. They were baked at
`MAX_W = 304` and re-baking them needs the ChenYuluoyan face
(`STYLE_FONTS[2]`, which every `DEFAULT_CARDS` entry uses) — that font is
not on this machine and the dehinted copy is a manual step. So the
committed 14-card deck renders with glyphs up to 304 px wide in a 322
window: centred at x0 = 9, overlapping the 22 px borders by ~13 px a side.
It is bounds-safe (`blend_px` clips every pixel) and legible, just tight.

Re-bake on a machine that has the fonts:

```sh
tools/make_lyric_data.py                       # default deck at MAX_W 258
tools/build_pocket_bundle.sh                   # or with --lrc/--duration
```

`pocket/lyric.pkb` **is** rebuilt here, because it embeds `app.tsx` — but
from the existing committed PNGs and `cards.ts`, so it needs no fonts and
adds no new content. `pocket host export` output is byte-identical after
the `app.version` bump to 8.15.0, confirming the version is not part of
the profile hash.

## What this does and does not settle

It removes the whole-scene filtered-transform path and cuts the rasterised
area by 37%. Whether that lands the frame inside 33 ms is **not** known
until it is flashed — `wall_ms` per 150 ticks and `max=` from the runner
stats answer it, and `runtime stats` says whether textures are churning.

If it still misses, the next levers are §2's 2 and 3 in
`LYRIC-SYNC-v8.14.md`: the assets are all `indexed8`, which has no
`identity` fast path in the raster and rebuilds a 256-entry LUT per draw,
and `opacity` on the card container and all 90 dots forces modulation on
top of that.

## Files changed

```
main/fx.h                 WIN_W/WIN_H 322, centred both ways; pitch derivation
main/main.c               max_transfer_sz off PANEL_W, not WIN_W; banner v8.15
main/badapple.c           ba_draw clipped to the window (was a heap overflow)
main/lyric.c              dot band/spread, vinyl, intro card and progress
                          bar as ratios of WIN_W/WIN_H
pocket/app.tsx            scene laid out in window coordinates; scale removed
pocket/pocket.host.config.ts  app version 8.15.0
pocket/lyric.pkb          rebuilt from the committed deck + new geometry
tools/lyric_cards.py      MAX_W derived from the prism window
```

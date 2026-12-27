# Lyric ↔ music sync: what was actually missing (v8.14.1)

Sync has three independent axes. v8.12–v8.14 fixed one of them, and the
on-device log (`LOG-v8.12.1.md`) shows a second is still open. The third
— the one this pass fixes — had not been touched at all.

| axis | question | status |
| --- | --- | --- |
| **clock** | does the displayed position advance with real time? | fixed v8.12 (wall clock) + v8.12.1 (gate) + v8.13 (8 s timeout) |
| **frame rate** | does the panel update often enough to *show* that position? | **open** — 1.5 fps measured; cause now identified below |
| **content** | do the card timestamps match where the line is actually sung? | **was broken** — fixed here |

## 1. The content axis: the deck was never tied to the music

`tools/lyric_cards.py` says it plainly:

> Default deck: short phrase cards … **timed across the 3:11 studio
> track**, to be played in sync with the song on a phone.

`DEFAULT_CARDS` is 14 cards on an even **15.45 s grid** (0, 15.4, 30.9,
46.4 …). Those timestamps are not derived from the recording in the
`audio` partition; they are a uniform division of `DURATION = 187.6`. So
even with a perfect clock and an instant renderer, the cards cannot
match the vocal — the *deck* is wrong. No clock fix can address that.

The pipeline already had the answer, half-built: `cards_from_lrc()`
parses a real `.lrc` into per-line cards, and `make_lyric_data.py --lrc`
bakes it into the **native** deck (`main/lyric_data.h`). But
`make_pocket_assets.py` hardcoded `DEFAULT_CARDS`, so a timed deck could
never reach `pocket/cards.ts` — and the PocketJS app is the renderer
lyric mode actually uses. The `--lrc` path was dead code for the UI on
screen.

### Fixed

- `lyric_cards.resolve_deck(lrc)` is now the single place a deck is
  chosen, and **both** generators call it, so the native and PocketJS
  decks can no longer disagree about timing:

  ```
  python3 tools/make_lyric_data.py   --lrc song.lrc   # main/lyric_data.h
  python3 tools/make_pocket_assets.py --lrc song.lrc  # pocket/cards.ts + assets
  tools/build_pocket_bundle.sh                        # pocket/lyric.pkb
  ```

- `make_pocket_assets.py` prunes `card-*.png` the new deck does not
  name. An `.lrc` deck is usually a different length than the one baked
  before; orphans would otherwise sit on disk, be swept into the pak by
  the asset scan, and leave `images.json` disagreeing with `cards.ts`.
- `cards.ts` now carries a `// Deck: …` line naming its source, matching
  the comment `make_lyric_data.py` already writes into `lyric_data.h`, so
  a flashed firmware can be traced back to the deck it was baked from.

**No lyrics are fetched — by design, and that is unchanged.**
`lyric_cards.py` still says "no lyrics are fetched by this tool", and
this pass keeps it that way: the `.lrc` is supplied by whoever owns the
recording in the `audio` partition, so the card timestamps and the audio
come from the same source. That is the point — a downloaded `.lrc` is
timed against the *commercial release*, while `audio-original.bin` is a
different recording, so fetching one would reintroduce the offset it is
meant to remove. Verification here used a synthetic placeholder file
(`[00:12.50]PLACEHOLDER LINE ONE`, …), not real lyrics.

Verified end-to-end: timestamps reach `cards.ts` exactly
(`[0.0, 12.5, 28.75, 44.1, 63.0, 151.2, 179.6]`), `images.json` stays in
step, 7 stale PNGs pruned, and `resolve_deck(None)` still returns the
14-card default deck.

### A real bug that fell out: the end title never showed

`cards_from_lrc()` set the last line's `end = DURATION` and then
appended the end-title card at `DURATION - 8`. Both renderers pick the
**first** card whose `[start, end)` contains the position (`CARDS.find`
in `app.tsx`, the loop in `lyric_draw`), so the last line shadowed the
title for the final 8 s:

```
before:  card 5: 151.20 -> 187.60   card 6: 179.60 -> 187.60  <- never shown
after:   card 5: 151.20 -> 179.60   card 6: 179.60 -> 187.60
```

The tail now starts at `min(max(DURATION - 8, last_line_start),
DURATION)`, so a line that begins inside the tail pushes the title later
instead of being cut to zero length. Checked across the default deck, a
normal `.lrc`, a `.lrc` whose only line starts at 3:06, and an `.lrc`
with no timestamps: **no overlapping and no negative-length cards in any
of them**. The default deck was already well-formed — this only ever bit
the `--lrc` path, which is why nobody had seen it.

### Housekeeping

`tools/__pycache__/*.pyc` were **tracked in git**, compiled from
`cpython-312` on the original machine and containing its absolute paths.
Running the tools dirtied them. Untracked and `__pycache__/` + `*.pyc`
added to `.gitignore`.

## 2. The frame-rate axis: 1.5 fps, and why

`LOG-v8.12.1.md`: `ticks=34` after ~22 s, `skip=617`, `max frame 751 ms`,
`terr/ferr=0`. Frames are slow, not rejected — 34 + 617 ≈ 660 ≈ 30 Hz ×
22 s, so the schedule is accounting correctly and the renderer is simply
~20× over budget. **At 751 ms a frame, the card a viewer reads is up to
three quarters of a second stale no matter how correct the clock is.**
This, not the clock, is what makes sync look broken.

The log's conclusion was a guess ("app-side JS/damage … reduce
per-frame animation"). The raster source now in the checkout
(`pocketjs@5b2801e8`, `engine/raster/src/lib.rs`) gives a specific
answer, and it is not JS:

**(a) Every asset is `indexed8`, which has no fast path at all.**
`pocket/images.json` marks all 17 assets `indexed8`. The quad dispatcher
(lib.rs:5545-5560) specialises only:

```rust
Texels::Bgr565(pixels)   if identity => tex_quad_nearest_565_identity(...)
Texels::Rgb565(pixels)   if identity => tex_quad_nearest_565_identity(...)
Texels::Rgba8888(pixels) if identity => tex_quad_nearest_8888_identity(...)
Texels::Indexed(pixels, palette) => {           // <- no `identity` guard
    let mut lut = decode_clut_u32(palette);     // 256 entries, every draw
    if let Some(m) = mod_opt { for e in &mut lut { *e = modulate_color(*e, m); } }
    tex_quad_nearest(target, stride, &quad, FetchIndexedLut(pixels, &lut), None)
}
```

An indexed draw rebuilds a 256-entry u32 LUT **per draw call** and then
samples through `FetchIndexedLut` (byte load + LUT lookup per texel) on
the generic path. It can never reach a `_identity` blit.

**(b) `opacity` disables the fast paths even for formats that have one.**
`identity` is `modulate == 0xffff_ffff` (lib.rs:5508, 3866), and
`engine/core/src/draw.rs` multiplies vertex alpha by opacity down the
subtree (`scale_alpha`, "opacity multiplies vertex alpha down the
subtree"). `app.tsx` sets `opacity: env()` on the card container and a
per-frame computed `opacity` on each of the **90** dots — so those draws
are modulated, and additionally re-modulate all 256 LUT entries.

**(c) v8.14's `scale: 0.847` moved image draws onto the filtered triangle
path.** `scale` is a real animatable transform (`framework/compiler/animation.ts`
maps it to `PROP.scaleX/scaleY`), applied to the container that holds
*every* image. Non-unit scale means the subtree is not an axis-aligned
unit quad, which routes to `tex_tri_linear` (lib.rs:3990, 5388) —
per-pixel barycentric interpolation plus four filtered taps — instead of
`tex_quad_nearest`. That is the most expensive sampler in the file, now
on the whole scene, and it was added by the last commit.

So the cost is per-pixel sampling format, not JS. Ranked levers, all
requiring a bundle rebuild except the first:

1. **Revert the scene-wide `scale: 0.847`.** Fit the 25.4 mm prism with
   geometry instead — `fx.h` already documents the native equivalent
   ("use WIN_W 322 / WIN_H 322 and centre both ways"), i.e. lay the app
   out at 322×322 rather than scaling a 368×380 subtree. Cheapest, and
   it removes the only change that made things worse.
2. **Emit assets in a format that has a fast path.** The film borders
   are fully opaque (`(58,26,4,255)`) → RGB565 → `tex_quad_nearest_565_identity`.
   Cards/vinyl need alpha → RGBA8888 → `tex_quad_nearest_8888_identity`.
   One line each in `make_pocket_assets.py` (`images[name] = {"format": …}`).
   Cost: RGBA8888 is 4× indexed8, so card 0's set goes 164 KB → 655 KB,
   which **exceeds the 512 KiB texture budget** and would start evicting
   — so this needs lever 4 with it.
3. **Drop per-node `opacity`** where the fade can be baked (the 90 dots
   are the bulk; their opacity is a `sin` of `now()`). Restores
   `identity` and the LUT modulation.
4. **Texture budget 512 KiB → 1 MiB** (the StopWatch reference value).
   Not useful today — indexed8 assets total ~164 KB for card 0, so
   nothing evicts — but required by lever 2. The log shows the room:
   `free psram=2.46 MB` steady, `largest=4.59 MB` at display create.

Not attempted here: 1–3 change what the prism shows, and there is no
panel to measure against. Doing all three blind, in one commit, is how
v8.14 got its regression.

## 3. Measurement instead of another guess

`POCKET_OP_debugStats` (op 38, zero args, returns a JSON string —
`contracts/spec/spec.ts:200`) is host-callable, and the archive carries
an asset counter block:

```
{"resident":N,"bytes":N,"pending":N,"evictions":N,"rejected":N,"unsupported":N}
```

`pocket_lyric.c` now reads it from `diag_after_tick`, every 150 ticks
alongside the existing line:

```
pocket_lyric: runtime stats {"resident":…,"bytes":…,"evictions":…}
```

`after_tick` is the one place the host may call `pocket_runtime_op` —
it runs on the runner task after `pocket_runtime_tick` has returned, so
the call cannot overlap a tick on the same instance, and the borrowed
result bytes are logged before the next call can expire them. Guarded by
`pocket_runtime_supports_op()` (documented read-only, does not
invalidate borrowed results), so a host without counters just logs
nothing.

`evictions` rising every interval confirms lever 4 is needed before
lever 2; staying at zero says the frame time is sampling cost, not
texture churn — which is what (a)–(c) predict.

## 4. Build state

`idf.py build` passes with all of the above: 3 823 264 B image, 70% of
the 12 MB factory partition free, DIRAM remain 212 191 B, zero warnings
from `main/` or `components/`. `pocket/lyric.pkb` is **unchanged** — no
app or asset change is in this pass, so nothing needs Bun to flash it.

## 5. Files changed

```
tools/lyric_cards.py        resolve_deck(); cards_from_lrc() tail overlap fixed
tools/make_lyric_data.py    uses resolve_deck()
tools/make_pocket_assets.py --lrc; stale card-*.png pruning; deck label in cards.ts
main/pocket_lyric.c         debugStats readout from after_tick
.gitignore                  __pycache__/, *.pyc  (and the tracked .pyc removed)
```

## 6. To actually get synced lyrics on the panel

1. Make a `.lrc` for **your** recording (the one in the `audio`
   partition), timed against that file.
2. `make_lyric_data.py --lrc` + `make_pocket_assets.py --lrc` +
   `build_pocket_bundle.sh` (needs the art fonts in `~/workspace/fonts-src`
   and Bun + the pocketjs checkout — both now installed here except the
   fonts).
3. Flash, and read `runtime stats` + `wall_ms`/`max=` from the log.
4. Then take lever 1 (revert the scale), re-measure, and only then
   consider 2–4.

Until step 4 lands the frame time, sync will still *look* wrong: the
clock is right and the deck can now be right, but a 751 ms frame cannot
show either.

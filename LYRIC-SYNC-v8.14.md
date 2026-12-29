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
                            duration now resolved, not constant; font paths
                            overridable (HOLO_FONTS_DIR / HOLO_SUB_FONT)
tools/make_lyric_data.py    uses resolve_deck(); --duration; emits the
                            resolved LYRIC_DURATION_SEC
tools/make_pocket_assets.py --lrc; --duration; stale card-*.png pruning;
                            deck label + resolved DURATION in cards.ts
tools/make_audio_partition.py --write-duration: the transcoded MP3's exact
                            length, which is what the deck must time against
tools/build_pocket_bundle.sh forwards its arguments to the asset bake so a
                            timed deck survives a bundle rebuild
main/pocket_lyric.c         debugStats readout from after_tick
.gitignore                  __pycache__/, *.pyc, music/
                            (and the tracked .pyc removed)
```

## 6. `music/`: the real media, and a second content bug

`music/` holds the source material -- the recording, its timed `.lrc`, and
cover art. It was **untracked and not gitignored**, so any `git add -A`
would have committed 6.7 MB of audio and the lyrics with it. Now ignored;
the baked outputs are what belong in the repo.

Measuring the media against the code found a second, larger content bug.
The `.lrc` carries `[length:03:11]` and the container's `mvhd` gives
**191.309 s** -- they agree. But `lyric_cards.py` hardcoded
`DURATION = 187.6` ("user-supplied recording (187.62s); deck scaled from
the 191s grid"), and that constant flows into `LYRIC_DURATION_SEC` in
`main/lyric_data.h` and `DURATION` in `pocket/cards.ts`. **3.708 s wrong.**

That is not cosmetic, and no clock fix can reach it:

- `app.tsx` wraps the song position with `% DURATION` and `lyric_draw`
  with `fmod(t, LYRIC_DURATION_SEC)`, while `mp3_player` loops on the real
  MP3 length. So the cards restart **3.7 s before the song does**, at every
  loop -- the deck and the music diverge on a fixed schedule.
- The end title was placed at `DURATION - 8` = 179.6 s instead of 183.3 s,
  3.7 s early, over the wrong audio.
- `main.c` clamps tap-seek to `lyric_duration() - 0.1`, making the last
  **3.8 s of the track unseekable**.
- The progress bar reached 100% at 187.6 s and wrapped to zero while the
  song kept playing.

The `.lrc` was timed against the commercial release and the deck constant
was scaled to a different recording, so the two had silently come apart.

### Fixed: duration is derived, not assumed

`resolve_deck(lrc, duration)` now returns `(cards, label, duration)` and
resolves the length as: an explicit `--duration`, else the `.lrc`'s own
`[length:]` tag, else the legacy constant. Both generators emit the
resolved value, so the native and PocketJS decks cannot disagree about
length either. `make_audio_partition.py --write-duration` records the
**transcoded MP3's** exact length, which is the authoritative one -- the
player loops on that byte stream, and neither the source container nor a
whole-second `[length:]` tag is the same number:

```sh
tools/make_audio_partition.py music/track.m4a audio.bin --write-duration dur.txt
tools/make_lyric_data.py     --lrc music/track.lrc --duration "$(cat dur.txt)"
tools/build_pocket_bundle.sh --lrc music/track.lrc --duration "$(cat dur.txt)"
```

`build_pocket_bundle.sh` previously called the asset bake with no
arguments, so it silently replaced a timed deck with `DEFAULT_CARDS` on
every rebuild -- the documented path destroyed the fix. It now forwards
its arguments, and takes `PYTHON` / `HOLO_FONTS_DIR` / `HOLO_SUB_FONT`
overrides; the font locations were hardcoded to one machine
(`~/workspace/fonts-src`, `/usr/share/fonts/opentype/noto/`), which is why
the bake could not run anywhere else.

### Verified end to end

With ffmpeg and the OFL deck fonts installed locally:

- `make_audio_partition.py` on the recording: **191.308 s**, 3 062 172 B
  MP3 at 128 051 bps, 74.2% of the 0x3F0000 partition, `HOLOAU01` header
  valid. (The bitrate is not exactly 128 000, which is fine -- `byte_for_pos()`
  seeks off the header's measured `bitrate_bps`.)
- Both decks bake from the `.lrc` at 191.308 s: **26 cards, no overlaps,
  no negative lengths**, kinds 0/1/2 all present, `images.json` in step
  with 26 card PNGs, end title now at 183.308 -> 191.308.
- Bundle rebuilds: pak 32 entries / 1 883 360 B, `.pkb` 2 074 184 B
  (vs 1 273 192 for the 14-card grid).
- `idf.py build` with that bundle: **4 777 248 B image, 62% of the 12 MB
  factory partition free**, DIRAM remain unchanged at 212 191 B.

### Deliberately not committed

The baked outputs of an `.lrc` deck -- `pocket/cards.ts` (lyric text as
JSON), `pocket/assets/card-*.png` and `pocket/lyric.pkb` (the same text as
glyphs and in the pak), and `main/lyric_data.h` -- are the song's lyrics.
This repository is public, so those were verified locally and then
reverted; the tree carries only the pipeline. Bake them on your own
machine with the three commands above. The committed state is still the
14-card default deck at `DURATION = 187.6`, i.e. **the shipped firmware
still has the 3.7 s bug until the deck is re-baked locally.**

## 7. Where sync stands now

| axis | state |
| --- | --- |
| clock | fixed v8.12-v8.13 (wall clock, gate, 8 s timeout) |
| content | pipeline fixed here; **takes effect only after a local re-bake** |
| frame rate | **still open** -- 1.5 fps; causes identified in §2, levers ranked, none applied |

The content axis is now correct-by-construction but not yet in the tree,
and the frame-rate axis is untouched. At 751 ms a frame, a correctly
timed deck still cannot *look* synced -- §2's lever 1 (revert v8.14's
scene-wide `scale: 0.847`, fit the prism with geometry) is the next thing
to do, and it needs a panel to confirm.

## 8. To actually get synced lyrics on the panel

The `.lrc` and the recording are already in `music/`, so this is now a
three-command bake, verified end to end in §6:

```sh
# 1. the audio partition, and the authoritative duration with it
tools/make_audio_partition.py music/<track>.m4a audio.bin \
    --write-duration dur.txt

# 2. both decks from the same .lrc at that duration
DUR="$(cat dur.txt)"
tools/make_lyric_data.py --lrc music/<track>.lrc --duration "$DUR"
PYTHON=<python-with-Pillow> HOLO_FONTS_DIR=<fonts> \
    tools/build_pocket_bundle.sh --lrc music/<track>.lrc --duration "$DUR"

# 3. firmware + audio
idf.py build && idf.py flash
esptool write-flash 0xC10000 audio.bin
```

`HOLO_FONTS_DIR` wants `marker-gothic/fonts/ttf/LXGWMarkerGothic-Regular.ttf`
and `wenkai-tc/fonts/TTF/LXGWWenKaiTC-Medium.ttf` (both OFL, from
lxgw/LxgwMarkerGothic v1.016 and lxgw/LxgwWenkaiTC v1.530); the `.lrc`
deck uses styles 0 and 1 only, so ChenYuluoyan is not needed unless the
default phrase deck is baked. `HOLO_SUB_FONT="path,index"` overrides the
sub-line face, which defaults to a system Noto Sans CJK path.

Then read `runtime stats` + `wall_ms`/`max=` from the log, take lever 1
(revert the scene-wide `scale`), re-measure, and only then consider
levers 2-4.

Until the frame time lands, sync will still *look* wrong: the clock is
right and the deck can now be right, but a 751 ms frame cannot show
either.

---

## v8.18.2 addendum: words never straddle a frame boundary

Field note: the line `剛好我也到bar枱買酒才碰面` packed as
`剛好我也到 / bar枱買` + card `酒才碰面`, splitting the word `買酒`
across two cards. Every row boundary (row 1 reveals before row 2) and
every card boundary (rows pair two per card) is a frame boundary, so a
semantic word must not straddle either.

`tools/check_chunks.py` audits this: it walks the token junctions of
every .lrc line, reports the ones that landed on a row/card boundary,
and flags junctions whose both sides are short CJK tokens -- the
signature of an accidental compound split (jieba's dictionary is
simplified-centric, so traditional compounds like `買酒` arrive as two
single chars and the packer is free to break between them).

The fix is content-side, in the keep list (phrases forced atomic
before jieba): `買酒 說故事 剛生的 外地歷險 當天的 大角咀 所有改變
所有淚腺 能接受 能控制 暗光卡位`. The line now packs as
`剛好我也到 / bar枱` + card `買酒才碰面` -- `買酒` whole on one frame.
Remaining flagged junctions after the fix are legitimate word-word
boundaries (subject|verb, verb|time, left-attached particles); the
audit stays deliberately over-inclusive as a review aid.

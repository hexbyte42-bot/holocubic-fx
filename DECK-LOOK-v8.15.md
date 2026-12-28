# v8.15 deck look: the handwriting face and the reference graphics

Two inputs drove this pass: `fonts/ChenYuluoyan-2.0-Thin.ttf` landed in
the repo, and two photos of the reference device (the holographic cube
player, a different song) showing what the cards are supposed to look
like.

## The font, and why it needed a tool

`ImageFont.truetype()` on the vendor TTF **succeeds**, then the first
draw raises `OSError: too many function definitions`. That is FreeType's
instruction limit on the face's `fpgm`, not a missing glyph -- which is
why it reads like a broken font file. `lyric_cards.py`'s docstring had
already noted the workaround ("the ChenYuluoyan copy has its TrueType
hinting tables stripped") but the dehinted copy lived only on the
original machine.

Now it is a tool:

```sh
python3 tools/dehint_font.py fonts/ChenYuluoyan-2.0-Thin.ttf
# dropped ['fpgm', 'prep', 'cvt '] -> fonts/ChenYuluoyan-2.0-Thin-dehinted.ttf
```

It removes the three hinting-program tables and any per-glyph bytecode,
leaving the outlines untouched. This project rasterises static alpha
planes, so grid-fitting buys nothing and costs a crash. `_font()` now
catches the FreeType error and prints exactly that command, so the next
person hits a one-line instruction instead of a mystery.

`_chenyu()` resolves the face in preference order: `HOLO_CHENYU`, then
the repo's `fonts/ChenYuluoyan*-dehinted.ttf`, then the repo's raw
`fonts/ChenYuluoyan*.ttf`, then the legacy `~/workspace/fonts-src` path.
Both font files are gitignored (`fonts/`), like `music/`: they are ~10 MB
vendor inputs and a derived artifact, and the baked outputs are what
belong in the repo.

## What the references show, and what changed

The two photos are a **style** reference -- they show a different track
-- so the structure was taken from them and the content stays ours
(`music/cover.jpg`, the `.lrc` lines).

**Reference 1 (intro card):** a vinyl whose body reads as brushed metal
-- light silver with fine dark grooves, not the near-black disc this
baked before -- and whose label carries album artwork as a circular
crop. Below it a bold white title line, then the artist credit in a dim
rounded plate with lighter letter-spaced text.

**Reference 2 (phrase card):** large thin handwriting in white with a
soft halo, centred over the film strips. No plate, no colour accents.

Changes, all in the bake tools plus one app node:

- `make_vinyl()` (new, `make_pocket_assets.py`): silver body
  `(170,172,178)` with alternating 118/152 groove rings every 3 px,
  label radius `0.36 * r` filled with a circular LANCZOS crop of
  `--cover` (default `music/cover.jpg`), spindle hole, and a light marker
  on the label rim so the app's rotation reads. Without a cover it falls
  back to the old flat amber label. Verified by eye against reference 1.
- `render_card(..., plate=True)`: draws a dim rounded rectangle behind
  the sub-line at `PLATE_ALPHA = 71` with the text at full alpha, in the
  *same* 4-bit alpha plane. The firmware tint multiplies each by its own
  alpha, so one plane carries plate-plus-text and the plate survives
  4-bit quantisation (71 -> nibble 4 -> 68/255 on device). Verified by
  eye: a dim plate with letter-spaced light text, matching reference 1.
- `app.tsx`: the PocketJS sub-line is live `Text`, not a baked plane, so
  the plate is a `bg-[#3a352c] rounded-[6] px-[10] py-[3]` wrapper with
  `text-[#e9e3d7]` on top -- the same look as the native plate.
- `cards_from_lrc()` styles and colours now follow the references: title
  cards in the bold marker face (style 0), sung lines in the thin
  handwriting face (style 2, which is where the core+halo thickening
  lives), and **white everywhere** (`color 0`). The old deck alternated
  marker/kaiti per line and dropped in amber accents every fifth line;
  neither is in the references.
- `lyric.c draw_vinyl()`: body changed from near-black `(26/10 grey)` to
  the same brushed silver (118/152 rings), so the native fallback matches
  the PocketJS vinyl. Its label stays flat amber -- the native path has
  no image asset to put on it, and baking one into `lyric_data.h` would
  change that format. Noted divergence, deliberate.

Rendered and inspected: the vinyl is a silver grooved disc with the
album photo as its label; a phrase card is white handwriting with the
halo over two rows; the intro title is bold white marker face; the sub
plane shows the dim plate with light text. All four match the reference
structure.

## What is and is not in the commit

Committed: the tool and app changes above, `tools/dehint_font.py`, the
`.gitignore` entries, and `pocket/lyric.pkb` rebuilt **from the committed
default deck** plus the new `app.tsx` -- the bundle embeds the app, so it
has to move with it, and rebuilding it from the already-committed PNGs
and `cards.ts` needs no fonts and adds no content.

Not committed: the re-baked `.lrc` deck (`main/lyric_data.h`,
`pocket/cards.ts`, `pocket/images.json`, `pocket/assets/*.png`) and the
`.lrc`-built bundle. Those carry the song's lines and the repository is
public. They are in the working tree and in the flash package under
`/home/libin/dist/holocubic-fx-v8.15/`.

Also not committed: the committed 14-card default deck is still baked at
`MAX_W = 304` with the old styles/colours/vinyl. Re-baking it needs the
ChenYuluoyan face, which is gitignored, so it stays as-is until someone
runs the bake where the font lives.

## Re-bake recipe

```sh
python3 tools/dehint_font.py fonts/ChenYuluoyan-2.0-Thin.ttf   # once
DUR=$(cat dur.txt)   # from make_audio_partition.py --write-duration
tools/make_lyric_data.py     --lrc music/<track>.lrc --duration "$DUR"
tools/build_pocket_bundle.sh --lrc music/<track>.lrc --duration "$DUR"
```

`HOLO_SUB_FONT` still overrides the sub-line face; the reference's artist
credit is a plain letter-spaced sans, and the repo's Barlow Condensed was
used for this bake because Noto Sans CJK is not on the build machine.

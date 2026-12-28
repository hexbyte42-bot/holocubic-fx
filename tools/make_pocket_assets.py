#!/usr/bin/env python3
"""Generate PocketJS lyric UI assets from the same card deck.

Phrase glyphs stay baked images (ChenYuluoyan, sharp core + faint
halo, warm colours): PocketJS bakes text atlases without stroke
control, and the handwriting face is too thin unthickened at phrase
size. Layout, animation, sub-line text and input live in the
PocketJS app (pocket/app.tsx); this script only renders the glyph
art, the vinyl and the film-border strips, plus pocket/cards.ts
with the deck timing/metrics the app consumes.

Textures must be power-of-two: phrase art is padded to 512x128 with
the glyph centred, vinyl is 256x256, border strips 32x512.

Timing comes from lyric_cards.resolve_deck(), the same call
make_lyric_data.py makes, so `--lrc song.lrc` bakes one timed deck
into *both* lyric renderers. Without it the deck is DEFAULT_CARDS: a
phrase grid spread evenly over the track, which cannot follow a real
vocal. Nothing is downloaded here -- supply the .lrc for your own
recording (the one in the `audio` partition), and the card timestamps
and the audio then share a source. Needs Pillow plus the art fonts
lyric_cards.py points at (~/workspace/fonts-src).
"""
import argparse
import glob
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from PIL import Image, ImageDraw
from lyric_cards import (DURATION, load_list, resolve_deck)

HERE = os.path.dirname(os.path.abspath(__file__))
POCKET = os.path.join(HERE, "..", "pocket")
ASSETS = os.path.join(POCKET, "assets")
COLORS = [(245, 239, 226), (255, 176, 64), (255, 183, 178)]


def tinted(alpha, rgb):
    img = Image.new("RGBA", alpha.size, rgb + (0,))
    img.putalpha(alpha)
    return img


def make_vinyl(size=256, cover=None):
    """The intro card's record, matching the reference device.

    The reference disc reads as brushed metal -- a light silver body
    with fine dark grooves -- not the near-black one this used to bake.
    Its label carries the album artwork as a circular crop; without a
    cover it falls back to the old flat amber label.
    """
    v = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    d = ImageDraw.Draw(v)
    c = size // 2
    d.ellipse([4, 4, size - 4, size - 4], fill=(170, 172, 178, 255))
    # Grooves: alternating light/dark rings from the rim in to the label.
    for r in range(c - 8, int(c * 0.42), -3):
        g = 118 if (r // 3) % 2 else 152
        d.ellipse([c - r, c - r, c + r, c + r], outline=(g, g, g + 5, 255))
    lr = int(c * 0.36)
    if cover and os.path.exists(cover):
        art = Image.open(cover).convert("RGB")
        s = min(art.size)
        art = art.crop(((art.width - s) // 2, (art.height - s) // 2,
                        (art.width + s) // 2, (art.height + s) // 2))
        art = art.resize((2 * lr, 2 * lr), Image.LANCZOS)
        mask = Image.new("L", (2 * lr, 2 * lr), 0)
        ImageDraw.Draw(mask).ellipse([0, 0, 2 * lr, 2 * lr], fill=255)
        v.paste(art, (c - lr, c - lr), mask)
    else:
        d.ellipse([c - lr, c - lr, c + lr, c + lr], fill=(214, 128, 28, 255))
    # Spindle hole, and a marker on the label rim so rotation reads.
    d.ellipse([c - 4, c - 4, c + 4, c + 4], fill=(12, 12, 14, 255))
    d.ellipse([c + lr - 18, c - 5, c + lr - 6, c + 5], fill=(250, 250, 252, 255))
    return v


def prune_stale_cards(keep):
    """Drop card-*.png this deck no longer names.

    An .lrc deck is usually a different length than the one baked
    before. Orphans would stay on disk, be picked up by the pak scan
    and ride along in every bundle, and images.json would disagree
    with cards.ts about what exists.
    """
    removed = 0
    for path in sorted(glob.glob(os.path.join(ASSETS, "card-*.png"))):
        rel = "assets/" + os.path.basename(path)
        if rel not in keep:
            os.remove(path)
            removed += 1
            print(f"  pruned {rel}")
    return removed


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Bake PocketJS lyric assets + pocket/cards.ts.")
    ap.add_argument("--lrc", help="bake full lines from this .lrc file")
    ap.add_argument("--duration", type=float,
                    help="track length in seconds the deck is timed "
                         "against; use the value make_audio_partition.py "
                         "--write-duration reports, since that is the "
                         "stream the player loops on")
    ap.add_argument("--cover",
                    default=os.path.join(HERE, "..", "music", "cover.jpg"),
                    help="album art for the vinyl label; omitted when the "
                         "file is absent and the label falls back to "
                         "flat amber")
    ap.add_argument("--keep", help="phrases that must not be split, "
                                   "one per line")
    ap.add_argument("--accents", help="phrases to tint amber, one per line")
    args = ap.parse_args(argv)
    specs, deck, duration = resolve_deck(
        args.lrc, args.duration,
        keep=load_list(args.keep), accents=load_list(args.accents))
    if duration != DURATION:
        print(f"  duration {duration:.3f}s (module default is {DURATION}s)")

    os.makedirs(ASSETS, exist_ok=True)
    cards_ts = []
    images = {}
    for i, sp in enumerate(specs):
        # Flatten the pinned rows into one image: the PocketJS app has
        # no slot pinning (it is no longer the lyric renderer), so it
        # receives the composed block as a single texture.
        canvas = Image.new("RGBA", (512, 256), (0, 0, 0, 0))
        tint = COLORS[sp["color"]]
        for r, plane in enumerate(sp["planes"]):
            img = tinted(plane, tint)
            canvas.paste(img, ((512 - plane.width) // 2, sp["dy"][r]), img)
        name = f"assets/card-{i:03d}.png"
        canvas.save(os.path.join(POCKET, name))
        images[name] = {"format": "indexed8"}
        cards_ts.append({
            "start": sp["start"], "end": sp["end"], "img": name,
            "sub": sp["sub_text"], "kind": sp["kind"],
            "gw": max(p.width for p in sp["planes"]),
            "gh": sp["block_h"],
        })

    # Vinyl record, 256x256: silver grooved body, album art on the label.
    v = make_vinyl(256, args.cover)
    v.save(os.path.join(ASSETS, "vinyl.png"))
    images["assets/vinyl.png"] = {"format": "indexed8"}

    # Film-border strips, 32x512, sprocket pitch 34. The visible
    # window is 22 px: left strip shows its right 22 px (edge line
    # at the inner side), right strip its left 22 px.
    for side in ("left", "right"):
        img = Image.new("RGBA", (32, 512), (58, 26, 4, 255))
        d = ImageDraw.Draw(img)
        if side == "left":
            d.rectangle([30, 0, 31, 512], fill=(150, 74, 10, 255))
            hole_x = 15
        else:
            d.rectangle([0, 0, 1, 512], fill=(150, 74, 10, 255))
            hole_x = 6
        for y in range(-34, 512, 34):
            d.rectangle([hole_x, y, hole_x + 10, y + 15],
                        fill=(0, 0, 0, 255))
            d.rectangle([hole_x, y, hole_x + 10, y + 1],
                        fill=(150, 74, 10, 255))
        name = f"assets/border-{side}.png"
        img.save(os.path.join(POCKET, name))
        images[name] = {"format": "indexed8"}

    with open(os.path.join(POCKET, "images.json"), "w") as f:
        json.dump(images, f, indent=2)
        f.write("\n")
    prune_stale_cards({c["img"] for c in cards_ts})
    with open(os.path.join(POCKET, "cards.ts"), "w") as f:
        f.write("// Generated by tools/make_pocket_assets.py -- do not edit.\n")
        f.write(f"// Deck: {deck}. Timed against a {duration:.3f}s track.\n")
        f.write(f"export const DURATION = {duration:.3f};\n")
        f.write("export const CARDS = ")
        f.write(json.dumps(cards_ts, ensure_ascii=False, indent=2))
        f.write(";\n")
    print(f"{len(cards_ts)} cards -> {ASSETS} ({deck})")


if __name__ == "__main__":
    main()

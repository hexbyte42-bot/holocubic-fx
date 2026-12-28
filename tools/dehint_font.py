#!/usr/bin/env python3
"""Strip TrueType hinting programs so FreeType will render the face.

ChenYuluoyan ships an `fpgm` whose function count exceeds FreeType's
instruction limit; PIL then raises `OSError: too many function
definitions` on the first draw call (the face itself loads fine, which
makes the failure look like a missing glyph). Dropping the three
hinting-program tables -- `fpgm`, `prep`, `cvt ` -- leaves the outlines
untouched: this project rasterises static alpha planes, so hinted
grid-fitting buys nothing and costs a crash.

Usage: dehint_font.py INPUT [-o OUTPUT]

Default output is INPUT with `-dehinted` before the extension. Needs
fonttools (`pip install fonttools` or `uv pip install`).
"""
import argparse
import array
import os
import sys

HINT_TABLES = ("fpgm", "prep", "cvt ")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("input")
    ap.add_argument("-o", "--output",
                    help="default: INPUT with -dehinted before the suffix")
    args = ap.parse_args()

    out = args.output
    if not out:
        root, ext = os.path.splitext(args.input)
        out = f"{root}-dehinted{ext}"

    from fontTools.ttLib import TTFont
    font = TTFont(args.input)
    dropped = [t for t in HINT_TABLES if t in font]
    for t in dropped:
        del font[t]
    # Per-glyph instruction bytes, if any survive the program tables.
    cleared = 0
    if "glyf" in font:
        for g in font["glyf"].glyphs.values():
            prog = getattr(g, "program", None)
            if prog is not None and getattr(prog, "ByteCode", None):
                prog.ByteCode = array.array("B")
                cleared += 1
    font.save(out)
    print(f"{args.input}: dropped {dropped or 'nothing'}"
          f"{f', cleared {cleared} glyph programs' if cleared else ''}"
          f" -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

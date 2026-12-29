#!/usr/bin/env python3
"""Audit lyric chunking for words split across frames.

Every row boundary inside a card, and every card boundary (rows are
paired two per card), is a frame boundary: the text after it appears
on screen later than the text before it. A semantic word must never
straddle one -- the field example was `買酒` packed as row `bar枱買`
followed by card `酒才碰面`.

This tool walks the token junctions of every .lrc line, reports the
ones that landed on a frame boundary, and flags the junctions where
both sides are short CJK tokens (the signature of an accidental
compound split -- jieba's dictionary is simplified-centric, so
traditional compounds like 買酒 arrive as two single chars). Fix them
by adding the phrase to the --keep list; re-run until clean.

Usage: check_chunks.py LRC [--keep keep.txt]
"""
import argparse
import sys

import lyric_cards as LC

PUNCT = LC.PUNCT


def junctions(text, keep):
    """Yield (left_tok, right_tok, kind) for every token junction that
    lands on a row or card boundary."""
    toks = LC.tokenize(text, keep)
    rows = LC.pack_rows(toks)
    # map rows back to token groups
    groups, ti = [], 0
    for r in rows:
        acc, grp = "", []
        while ti < len(toks) and acc != r:
            acc += toks[ti]
            grp.append(toks[ti])
            ti += 1
        groups.append(grp)
    out = []
    for gi, (a, b) in enumerate(zip(groups, groups[1:])):
        kind = "card" if (gi + 1) % 2 == 0 else "row "
        out.append((a[-1], b[0], kind))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("lrc")
    ap.add_argument("--keep", default=None)
    args = ap.parse_args()
    keep = [l.strip() for l in open(args.keep, encoding="utf-8")] \
        if args.keep else []
    keep = [k for k in keep if k]
    flags = {}
    total = 0
    for t, text in LC.parse_lrc(args.lrc):
        for lt, rt, kind in junctions(text, keep):
            if all(ch in PUNCT for ch in lt) or all(ch in PUNCT for ch in rt):
                continue
            total += 1
            if (not lt.isascii() and not rt.isascii()
                    and len(lt) <= 2 and len(rt) <= 2):
                flags.setdefault(lt + rt, []).append((kind, text))
    print(f"{total} frame boundaries over {len(LC.parse_lrc(args.lrc))} lines")
    if not flags:
        print("no short-CJK junction on any frame boundary: clean")
        return 0
    print("flagged junctions (left|right landed on a frame boundary):")
    for k, v in sorted(flags.items(), key=lambda kv: -len(kv[1])):
        kinds = sorted({x[0] for x in v})
        print(f"  {k}  x{len(v)}  [{','.join(kinds)}]  e.g. {v[0][1]}")
    return 1


if __name__ == "__main__":
    sys.exit(main())

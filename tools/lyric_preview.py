#!/usr/bin/env python3
"""Host preview of the lyric mode, mirroring main/lyric.c layout.

Renders an accelerated GIF (each card ~1.4 s) plus a contact sheet
of stills, so the deck can be checked before flashing.
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from PIL import Image, ImageDraw
from lyric_cards import DEFAULT_CARDS, DURATION, render_card

W, H = 368, 380
COLORS = [(245, 239, 226), (255, 176, 64), (255, 183, 178)]
SUB_RGB = (158, 147, 132)


def frame(t):
    img = Image.new("RGB", (W, H), (0, 0, 0))
    d = ImageDraw.Draw(img, "RGBA")
    # film borders
    for x0 in (0, W - 22):
        d.rectangle([x0, 0, x0 + 21, H], fill=(58, 26, 4))
    d.rectangle([20, 0, 21, H], fill=(150, 74, 10))
    d.rectangle([W - 22, 0, W - 21, H], fill=(150, 74, 10))
    off = int(t * 16) % 34
    for y in range(-34 + off, H, 34):
        for x0 in (5, W - 16):
            d.rectangle([x0, y, x0 + 10, y + 15], fill=(0, 0, 0))
            d.rectangle([x0, y, x0 + 10, y + 1], fill=(150, 74, 10))

    card = next((c for c in DEFAULT_CARDS if c[0] <= t < c[1]), None)
    if card:
        start, end, main, sub, style, color, sparkle, kind = card
        local, span = t - start, end - start
        env = min(1.0, local / 0.9, (span - local) / 0.9)
        # ground dots (same LCG as firmware)
        s = 0x5EED1234
        for _ in range(90):
            vals = []
            for _ in range(3):
                s = (s * 1664525 + 1013904223) & 0xFFFFFFFF
                vals.append((s >> 8) % 1000)
            rx, ry, phase = vals[0], vals[1], vals[2] % 1024
            depth = ry / 1000.0
            y = 300 + int(depth * depth * 52)
            spread = 90 + int(depth * 150)
            x = W // 2 + (rx - 500) * spread // 500
            tw = math.sin((phase + t * 140) / 1024 * 2 * math.pi)
            a = int((70 + (tw + 1) / 2 * 185) * sparkle / 3)
            r = 2 if depth > 0.75 else 1
            d.ellipse([x - r - 1, y - r - 1, x + r + 1, y + r + 1],
                      fill=(255, 196, 96, a // 3))
            d.ellipse([x - r, y - r, x + r, y + r], fill=(255, 196, 96, a))
        # vinyl intro
        if kind == 1:
            cx, cy, r = W // 2, 112, 84
            d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(16, 16, 20))
            for rr in range(r - 4, int(r * 0.36), -5):
                d.ellipse([cx - rr, cy - rr, cx + rr, cy + rr],
                          outline=(38, 38, 44))
            lr = int(r * 0.34)
            d.ellipse([cx - lr, cy - lr, cx + lr, cy + lr],
                      fill=(214, 128, 28))
            d.ellipse([cx - 4, cy - 4, cx + 4, cy + 4], fill=(0, 0, 0))
        # card text with wipe (main plane + warm-grey sub plane)
        alpha, sub_alpha, sub_dx, sub_dy = render_card(main, sub, style)
        wipe_span = min(span * 0.45, 3.2)
        wipe_x = local / wipe_span * (alpha.width + 36)
        x0 = (W - alpha.width) // 2
        y0 = 212 if kind == 1 else (H - alpha.height) // 2 + 2
        for plane, rgb, ox, oy, scale in (
                (alpha, COLORS[color], 0, 0, 1.0),
                (sub_alpha, SUB_RGB, sub_dx, sub_dy, 0.85)):
            if plane is None:
                continue
            plane = plane.copy()
            px = plane.load()
            for yy in range(plane.height):
                for xx in range(plane.width):
                    wipe = max(0.0, min(1.0, (wipe_x - (xx + ox)) / 36))
                    # 4-bit quantisation, as baked for firmware
                    v = int(px[xx, yy] * env * wipe * scale)
                    px[xx, yy] = (v // 17) * 17
            tint = Image.new("RGB", plane.size, rgb)
            img.paste(tint, (x0 + ox, y0 + oy), plane)

    # progress
    pw, px0, py = 132, (W - 132) // 2, H - 14
    d.rectangle([px0, py, px0 + pw, py + 2], fill=(52, 34, 16))
    d.rectangle([px0, py, px0 + int(pw * t / DURATION), py + 2],
                fill=(255, 176, 64))
    return img


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.join(here, "..")
    # accelerated GIF: sample each card at 3 moments
    frames = []
    for start, end, *_ in DEFAULT_CARDS:
        for frac in (0.18, 0.45, 0.8):
            frames.append(frame(start + (end - start) * frac))
    gif = os.path.join(out_dir, "lyric-v70-preview.gif")
    frames[0].save(gif, save_all=True, append_images=frames[1:],
                   duration=450, loop=0)
    # contact sheet: one still per card, 4 per row
    stills = [frame((c[0] + c[1]) / 2) for c in DEFAULT_CARDS]
    cols = 4
    rows = (len(stills) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * W // 2, rows * H // 2), (20, 20, 20))
    for i, s in enumerate(stills):
        sheet.paste(s.resize((W // 2, H // 2)),
                    ((i % cols) * W // 2, (i // cols) * H // 2))
    png = os.path.join(out_dir, "lyric-v70-stills.png")
    sheet.save(png)
    print(gif, png, len(frames), "frames")


if __name__ == "__main__":
    main()

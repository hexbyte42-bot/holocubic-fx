#!/usr/bin/env python3
"""Generate Bad Apple frame data + music note table for holocubic-fx.

Frames: input.mp4 (480x360, 30fps) -> 184x138 1bpp, per-frame byte-run
RLE, with an offset table. Output main/badapple.bin:
  char[4] 'BAF6', u16 w, u16 h, u16 fps, u32 nframes,
  u32 offsets[nframes] (relative to blob area), then blobs.
Each blob is a flag byte (bit0: frame colour, 0 = cyan A, 1 = amber B;
bit1/bit2: a seam descriptor follows, vertical / horizontal),
an optional seam block (u8 position + suppression mask, MSB-first,
one bit per row for a vertical seam, per column for a horizontal
one), then RLE (count u8, value u8) pairs over the packed frame
bytes (count 1..255). Frames are stored exactly as thresholded; the
firmware renders only the binary image's black/white transitions
(pure contours, one colour per frame). The colour flag follows the
frame's white fraction with hysteresis -- < 0.45 picks A, > 0.55
picks B, in between (split-background frames) the previous frame's
colour is kept -- so the PV's black/white strobe flips become
whole-contour colour flips without any flicker at the thresholds.

Seam removal: in a split-background frame the backdrop's split
line runs the full frame as one long straight contour, cutting
through any character standing on it. The descriptor stores the
split's position and a mask of all its segments; the firmware
never draws that line at all, so split frames render as pure
figure contours on an undivided black field.

Music: input.mid (format 0, single track, 138 BPM) -> monophonic note
table with times scaled from the MIDI's 220.0 s to the video's 219.08 s.
Output main/badapple_music.h.
"""
import struct
import subprocess
import sys

import numpy as np

SRC_DIR = "/home/hatch/workspace/bad-apple-src"
W, H, FPS = 184, 138, 30
VIDEO_SEC = 219.08
MIDI_SEC = 220.0
SCALE = VIDEO_SEC / MIDI_SEC

# ---------- frames ----------
cmd = [
    "ffmpeg", "-v", "error", "-i", f"{SRC_DIR}/input.mp4",
    "-vf", f"fps={FPS},scale={W}:{H}:flags=lanczos,format=gray",
    "-f", "rawvideo", "-",
]
frame_bytes = W * H
packed_len = frame_bytes // 8


def seam_descriptor(binimg):
    """Find a full-span straight split seam. Returns (kind, pos,
    mask) -- kind 1: vertical seam between columns pos/pos+1, mask
    one bit per row; kind 2: horizontal seam between rows pos/pos+1,
    mask one bit per column -- or None. The mask marks every
    segment of the seam (backdrop and through-figure alike): the
    whole split line is suppressed, so a split-background frame
    renders as pure figure contours on an undivided black field."""
    tv = binimg[:, :-1] != binimg[:, 1:]
    th = binimg[:-1, :] != binimg[1:, :]

    best = None
    for s in range(W - 1):
        if tv[:, s].sum() >= 0.90 * H:
            if best is None or tv[:, s].sum() > best[2].sum():
                best = (1, s, tv[:, s].copy())
    for s in range(H - 1):
        if th[s, :].sum() >= 0.90 * W:
            if best is None or th[s, :].sum() > best[2].sum():
                best = (2, s, th[s, :].copy())
    return best


proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
frames = []
color_state = 0
color_b_count = 0
seam_frames = 0
seam_segs = 0
while True:
    raw = proc.stdout.read(frame_bytes)
    if len(raw) < frame_bytes:
        break
    binimg = np.frombuffer(raw, dtype=np.uint8).reshape(H, W) >= 128
    packed = np.packbits(binimg).tobytes()
    # frame colour by white fraction, with hysteresis (see docstring)
    white_frac = float(binimg.mean())
    if white_frac < 0.45:
        color_state = 0
    elif white_frac > 0.55:
        color_state = 1
    if color_state:
        color_b_count += 1
    flags = color_state
    seam_block = bytearray()
    desc = seam_descriptor(binimg)
    if desc is not None:
        kind, pos, mask = desc
        flags |= 2 if kind == 1 else 4
        seam_block += bytes([pos])
        seam_block += np.packbits(mask).tobytes()
        seam_frames += 1
        seam_segs += int(mask.sum())
    # byte-run RLE
    blob = bytearray()
    run_val = packed[0]
    run_len = 1
    for b in packed[1:]:
        if b == run_val and run_len < 255:
            run_len += 1
        else:
            blob += bytes((run_len, run_val))
            run_val, run_len = b, 1
    blob += bytes((run_len, run_val))
    frames.append(bytes([flags]) + bytes(seam_block) + bytes(blob))
proc.wait()
n = len(frames)
print(f"frames: {n}, colour A (cyan): {n - color_b_count}, "
      f"colour B (amber): {color_b_count}, "
      f"seam-suppressed frames: {seam_frames} ({seam_segs} segments), "
      f"raw packed {packed_len} B/f, "
      f"RLE avg {sum(len(f) for f in frames)/n:.0f} B/f, "
      f"total {sum(len(f) for f in frames)/1024:.0f} KiB")

offsets = []
pos = 0
for f in frames:
    offsets.append(pos)
    pos += len(f)
out = bytearray()
out += b"BAF6"
out += struct.pack("<HHHI", W, H, FPS, n)
out += struct.pack(f"<{n}I", *offsets)
for f in frames:
    out += f
with open("/home/hatch/workspace/holocubic-fx/main/badapple.bin", "wb") as fh:
    fh.write(out)
print(f"badapple.bin: {len(out)} bytes")

# ---------- music ----------
d = open(f"{SRC_DIR}/input.mid", "rb").read()
assert d[:4] == b"MThd"
fmt, ntrk, div = struct.unpack(">HHH", d[8:14])
pos = 14
assert d[pos:pos + 4] == b"MTrk"
tlen = struct.unpack(">I", d[pos + 4:pos + 8])[0]
p = pos + 8
end = p + tlen

def varlen(p):
    v = 0
    while True:
        b = d[p]
        p += 1
        v = (v << 7) | (b & 0x7F)
        if not (b & 0x80):
            break
    return v, p

tick = 0
tempos = []
open_notes = {}
notes = []
running = None
while p < end:
    dt, p = varlen(p)
    tick += dt
    b = d[p]
    if b & 0x80:
        running = b
        p += 1
    ev = running
    if ev == 0xFF:
        meta = d[p]
        p += 1
        ln, p = varlen(p)
        data = d[p:p + ln]
        p += ln
        if meta == 0x51:
            tempos.append((tick, int.from_bytes(data, "big")))
        running = None
    elif ev in (0xF0, 0xF7):
        ln, p = varlen(p)
        p += ln
        running = None
    else:
        typ = ev & 0xF0
        if typ in (0x90, 0x80):
            note, vel = d[p], d[p + 1]
            p += 2
            if typ == 0x90 and vel > 0:
                open_notes.setdefault(note, []).append((tick, vel))
            else:
                if note in open_notes and open_notes[note]:
                    st, v0 = open_notes[note].pop(0)
                    notes.append((st, tick, note, v0))
        elif typ in (0xC0, 0xD0):
            p += 1
        else:
            p += 2

def to_sec(t):
    sec = 0.0
    last = 0
    cur = 500000
    for tt, tv in tempos:
        if tt >= t:
            break
        sec += (tt - last) * cur / div / 1e6
        last, cur = tt, tv
    sec += (t - last) * cur / div / 1e6
    return sec

evs = sorted((to_sec(a), to_sec(b), n, v) for a, b, n, v in notes)
# dedupe identical (start, note); monophonic truncate
clean = []
seen = set()
for a, b, n, v in evs:
    key = (round(a, 3), n)
    if key in seen:
        continue
    seen.add(key)
    clean.append([a, b, n, v])
for i in range(len(clean) - 1):
    if clean[i][1] > clean[i + 1][0]:
        clean[i][1] = clean[i + 1][0]
clean = [c for c in clean if c[1] - c[0] >= 0.03]
print(f"music notes: {len(clean)}")

beat_ms = tempos[0][1] / 1000.0 * SCALE
with open("/home/hatch/workspace/holocubic-fx/main/badapple_music.h", "w") as fh:
    fh.write("/* Generated by tools/make_badapple.py from the public-domain\n")
    fh.write(" * single-buzzer Bad Apple MIDI (cnlohr/badderapple lineage). */\n")
    fh.write("#pragma once\n#include <stdint.h>\n\n")
    fh.write("typedef struct { uint32_t start_ms; uint16_t dur_ms; uint8_t note; } ba_note_t;\n\n")
    fh.write(f"#define BA_SONG_MS {int(VIDEO_SEC * 1000)}\n")
    fh.write(f"#define BA_BEAT_MS {beat_ms:.2f}f\n")
    fh.write(f"#define BA_NOTES_COUNT {len(clean)}\n\n")
    fh.write("static const ba_note_t BA_NOTES[BA_NOTES_COUNT] = {\n")
    for a, b, n, v in clean:
        fh.write(f"    {{{int(a * SCALE * 1000)}, {int((b - a) * SCALE * 1000)}, {n}}},\n")
    fh.write("};\n")
print("badapple_music.h written")

#!/usr/bin/env python3
"""Host render of the lyric-mode arrangement (mirrors main/lyric.c).

Synthesised arrangement in the song's key/tempo (E major, 122 BPM)
following the published chord chart progression
E - B - C#m - B - A - B - E - B, one chord per bar, 97 bars = 3:11.
Fingerstyle arpeggio + soft bass + light beat + bell sparkle.
This is not the original recording.
"""
import math
import struct
import wave

SR = 22050
BPM = 122.0
BAR = 60.0 / BPM * 4          # seconds per bar
BARS = 97
DURATION = BAR * BARS

# chord id -> (bass midi, [tone0, tone1, tone2])
CHORDS = {
    "E":   (40, [64, 68, 71]),
    "B":   (47, [63, 66, 71]),
    "C#m": (49, [61, 64, 68]),
    "A":   (45, [61, 64, 69]),
    "F#m": (42, [61, 66, 69]),
}
PROG = ["E", "B", "C#m", "B", "A", "B", "E", "B"]
HALF = PROG * 3 + ["E", "B", "C#m", "B", "A", "B", "E", "B",
                   "E", "B", "C#m", "B", "F#m", "B", "E", "C#m"]
OUTRO = ["E", "B", "C#m", "B", "A", "B", "E", "B", "E"]
SEQUENCE = PROG + HALF + HALF + OUTRO
assert len(SEQUENCE) == BARS, len(SEQUENCE)

ARP = [0, 2, 1, 2, 0, 2, 1, 2]   # tone index per 8th note


def freq(midi):
    return 440.0 * 2 ** ((midi - 69) / 12)


def section(bar):
    """0 intro, 1 verse, 2 refrain-ish, 3 outro."""
    if bar < 8:
        return 0
    if bar >= 88:
        return 3
    within = (bar - 8) % 40
    return 1 if within < 24 else 2


def render():
    n = int(DURATION * SR)
    out = [0.0] * n

    def add(start_s, dur_s, fn):
        i0 = int(start_s * SR)
        for i in range(int(dur_s * SR)):
            j = i0 + i
            if 0 <= j < n:
                out[j] += fn(i / SR)

    for bar, name in enumerate(SEQUENCE):
        bass_midi, tones = CHORDS[name]
        t0 = bar * BAR
        sec = section(bar)
        beat = BAR / 4

        # fingerstyle arpeggio, 8ths
        for e in range(8):
            midi = tones[ARP[e]] + (12 if e == 4 and sec == 2 else 0)
            f = freq(midi)
            amp = 0.20 if sec else 0.16
            add(t0 + e * beat / 2, 0.55,
                lambda t, f=f, amp=amp: amp * math.exp(-t * 6.5) *
                (math.sin(2 * math.pi * f * t) +
                 0.35 * math.sin(4 * math.pi * f * t)))
        # pad triad
        if sec in (1, 2):
            for midi in tones:
                f = freq(midi - 12)
                add(t0, BAR,
                    lambda t, f=f: 0.045 * min(1, t * 3) *
                    min(1, (BAR - t) * 3) * math.sin(2 * math.pi * f * t))
        # bass: root on 1, fifth on 3
        if sec != 0:
            for b, midi in ((0, bass_midi), (2, bass_midi + 7)):
                f = freq(midi)
                add(t0 + b * beat, beat * 1.8,
                    lambda t, f=f: 0.30 * math.exp(-t * 3.2) *
                    (math.sin(2 * math.pi * f * t) +
                     0.4 * math.sin(4 * math.pi * f * t)))
        # light beat: kick 1/3, soft noise snap 2/4, shaker 8ths
        if sec in (1, 2):
            for b in (0, 2):
                add(t0 + b * beat, 0.16,
                    lambda t: 0.32 * math.exp(-t * 22) *
                    math.sin(2 * math.pi * (95 - 220 * t) * t))
            lfsr = 0xACE1 + bar
            for b in (1, 3):
                def snap(t, seed=lfsr + b):
                    s = seed
                    # deterministic noise from sample index
                    x = int(t * SR)
                    s ^= (x * 2654435761) & 0xFFFFFFFF
                    s = (s ^ (s >> 13)) & 0xFFFFFFFF
                    return 0.10 * math.exp(-t * 30) * ((s & 0xFF) / 127.5 - 1)
                add(t0 + b * beat, 0.12, snap)
        # bell sparkle on refrain bars
        if sec == 2:
            f = freq(tones[2] + 12)
            add(t0, 1.4,
                lambda t, f=f: 0.10 * math.exp(-t * 3.5) *
                math.sin(2 * math.pi * f * t))
    # final ring-out fade
    for i in range(n):
        t = i / SR
        if t > DURATION - 2.5:
            out[i] *= max(0.0, (DURATION - t) / 2.5)
    peak = max(abs(v) for v in out)
    scale = 0.89 / peak if peak > 0.89 else 1.0
    print(f"bars={BARS} duration={DURATION:.1f}s peak={peak:.3f} scale={scale:.3f}")
    return [max(-1, min(1, v * scale)) for v in out]


if __name__ == "__main__":
    samples = render()
    path = "lyric-music-preview.wav"
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes(b"".join(struct.pack("<h", int(v * 32767))
                                for v in samples))
    print(path)

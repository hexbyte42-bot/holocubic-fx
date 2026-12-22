#!/usr/bin/env python3
"""Pack an audio file into an `audio` partition image.

Usage: make_audio_partition.py INPUT OUT.bin [--bitrate 128k]

Transcodes to CBR mono MP3 (byte-accurate seek on device) and
prepends the 32-byte HOLOAU01 header the firmware expects.
Flash the result alone to swap tracks without touching firmware:
  esptool write-flash 0xC10000 audio.bin
Partition capacity is 0x3F0000 (3.94 MB): at 128 kbps that is
about 4:15 of audio.
"""
import argparse
import json
import struct
import subprocess
import sys
import tempfile
import os

CAPACITY = 0x3F0000 - 32


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("--bitrate", default="128k")
    args = ap.parse_args()

    with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as tmp:
        tmp_path = tmp.name
    try:
        subprocess.run(
            ["ffmpeg", "-y", "-v", "error", "-i", args.input,
             "-vn", "-ac", "1", "-af", "volume=0.71", "-codec:a", "libmp3lame",
             "-b:a", args.bitrate, tmp_path],
            check=True)
        probe = subprocess.run(
            ["ffprobe", "-v", "error", "-show_entries",
             "format=duration,bit_rate", "-of", "json", tmp_path],
            check=True, capture_output=True, text=True)
        fmt = json.loads(probe.stdout)["format"]
        duration_ms = int(float(fmt["duration"]) * 1000)
        bitrate = int(fmt["bit_rate"])
        mp3 = open(tmp_path, "rb").read()
    finally:
        os.unlink(tmp_path)

    if len(mp3) > CAPACITY:
        sys.exit(f"MP3 is {len(mp3)} bytes, partition holds {CAPACITY}; "
                 f"lower --bitrate")
    header = struct.pack("<8sIII12x", b"HOLOAU01", len(mp3),
                         duration_ms, bitrate)
    with open(args.output, "wb") as f:
        f.write(header)
        f.write(mp3)
    print(f"{args.output}: {len(mp3)} bytes MP3, "
          f"{duration_ms / 1000:.1f}s, {bitrate} bps")


if __name__ == "__main__":
    main()

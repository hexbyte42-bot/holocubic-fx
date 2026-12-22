# v8.11 on-device video feedback (2026-12-22 23:35)

User flashed v8.11 (merged sha256 81d5e5e7..., built from 376b458)
and sent a 10.6 s phone video.

Confirmed good:
- No crash for the full 10.6 s (previously died at ~0.7-1.5 s).
  The dangling package-source context fix works.
- Vinyl intro renders, phrase card + sub-label render, film borders
  scroll, ground dots visible. Colours look right (amber on black).
- Original recording audible in the video audio track (RMS rising
  from silence to about -44 dBFS). Whether it still stutters on
  device is asked, not yet answered.

Problems visible:
1. Moving coloured noise line(s): one or two 1-px lines of random
   colours spanning the full panel width, at varying rows frame to
   frame. Looks like a strip-seam row carrying garbage. Current
   config is the adapter's non-staged direct path
   (strip_rows=40, buffer_count=2, byte_swap=true, internal DMA
   buffers, BSP max_transfer_sz = 368*40*2). Suspects: DMA buffer
   reuse race in direct mode, in-place byte-swap interacting with
   partial-refresh regions, or QSPI underflow at strip boundaries.
   Not yet diagnosed; no fix attempted.
2. Orientation: in the video the UI is rotated 90 degrees (film
   borders top/bottom, text vertical). Design is portrait with
   borders left/right. Asked the user whether the filmed orientation
   is the actual prism viewing orientation; if yes the UI needs a
   90-degree rotation, if it is just how the board was held, no
   change needed.

Open questions to user: music smoothness, orientation, touch seek,
BOOT mode cycling.

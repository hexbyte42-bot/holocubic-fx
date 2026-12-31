# Cyber fireworks mode (replaces Bad Apple, mode 2)

Bad Apple playback is removed from mode 2: entering the mode stops
lyric audio (`lyric_music_stop`) and Bad Apple music (`ba_music_stop`)
and runs silently (badapple.c remains compiled for the shared volume
helper). Mode cycle via BOOT short press is unchanged: lyric -> effects
-> cyber fireworks -> lyric.

## What it renders (`main/cyber.c`)

3D perspective neon fireworks, pure C + math.h (host-compilable):

- **Orbit look-at camera (v2)**: camera position orbits around a sky
  focal point (true parallax between near and far shells, not just view
  rotation) plus pitch elevation bob; ground grid is built from
  camera-relative rays intersected with the floor plane so it never
  crosses behind the camera; dynamic horizon row for the skyline.
- **3D depth cues added on top of Woody's pass**: 2-segment curved comet
  ribbons (gravity back-integration) instead of straight ticks, tail
  strobe twinkle, and colored ground bounce-light pools under bursts on
  the floor grid. Happy New Year sign sits at a fixed screen position
  above the horizon.
- **Camera & depth (original)**: yaw sway and small pitch oscillation, perspective
  projection `FOV / z`, depth-scaled glow discs and depth brightness;
  firework shells live in world `(x,y,z)` with 3D velocities, drag and
  gravity.
- **Scene**: perspective ground grid scrolling toward the camera
  (Liang-Barsky-clipped segments), skyline silhouette with neon rooftop
  edge, parallax stars, horizon haze.
- **Shells**: three types -- two-tone concentric sphere (peony),
  long-drooping willow, and tilted 3D ring (projects as a perspective
  ellipse). Per-card independent trajectories, 3D-aligned motion
  streaks, brief burst halo.
- **Choreography (48 s cycle)**:
  - `0..25 s`: pure fireworks show (frequent single/double launches);
  - `25..48 s`: **"Happy New Year"** neon sign turns on over ~1.2 s with
    tube-strike flicker (cyan `Happy` + magenta `New Year`, 5x7 glyphs at
    3x scale with offset glow passes), staying on top of ongoing
    fireworks; last 0.8 s of the cycle fades it out for a clean loop.

## Controls in mode 2

- **Touch top quarter**: volume -/+ 10 (left/right halves), OSD in strips.
- **Touch lower three quarters**: launch a 3-shell salvo aimed at the
  touched x position.

## Performance & memory (device, MP3 off)

- Scene drawn on a 161x161 canvas and 2x-upscaled with 32-bit pair stores
  into DMA strips (41-row transactions, byte-swapped).
- Canvas + particle pool are **malloc'd on entering mode 2 and freed on
  leaving** (`cyber_alloc` / `cyber_free`); default `malloc` placed the
  ~80 KB pool in PSRAM on device, so lyric mode's internal RAM is
  untouched (`int=116,463` in lyric mode, MP3 starts normally).
- Measured on device: mode 2 runs 45-56 fps (render 17-21 ms/frame), 0
  resets. Lyric mode (default boot) stays at 19.3-19.5 fps with MP3.

Host preview sheet: `dist/super8-preview/cyber-hny-preview.png`.

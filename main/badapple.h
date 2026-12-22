#pragma once

#include <stdint.h>

/* Song/video length of the embedded Bad Apple data (seconds). */
#define BA_DURATION_SEC 219.08

/* Render the Bad Apple frame for time t (seconds, loops). The
 * frame is drawn 2x-scaled and centred over a black window. */
void ba_draw(uint16_t *fb, double t_sec);

/* Start/stop the chiptune rendition (lead + sub-bass + beat) on the
 * board's speaker output. Playback loops until stopped. stop() joins
 * the task, so the codec is released when it returns. */
void ba_music_start(void);
void ba_music_stop(void);

/* Speaker volume 0..100 (default 60). Applied live while the music
 * task runs; main persists it in NVS. */
void ba_volume_set(int vol);
int ba_volume_get(void);

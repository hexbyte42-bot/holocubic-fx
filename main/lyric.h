#pragma once

#include <stdint.h>

/* Lyric hologram mode (reference: ESP32 hologram lyric display --
 * large phrase cards floating in the prism cube, warm film-strip
 * borders, black gaps between phrases). Deck is baked by
 * tools/make_lyric_data.py into lyric_data.h; the default deck is
 * phrase cards timed across the 3:11 track, meant to run in sync
 * with the song playing on a phone. Silent on the board speaker. */

/* Render the lyric frame for time t (seconds, loops). */
void lyric_draw(uint16_t *fb, double t_sec);

/* Total deck length in seconds (for seek clamping in main). */
float lyric_duration(void);

/* Synthesised arrangement playback on the board speaker (E major,
 * 122 BPM chord-chart progression, same 3:11 timeline as the
 * cards). Start/seek keep music aligned with the card position;
 * volume is shared with Bad Apple mode. */
void lyric_music_start(double pos_sec);
void lyric_music_seek(double pos_sec);
/* Stops the MP3 player or the synth task and joins it: the codec is
 * closed and released by the time this returns. */
void lyric_music_stop(void);

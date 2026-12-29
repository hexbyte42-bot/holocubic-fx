#pragma once

#include <stdint.h>

/* Lyric hologram mode (reference: ESP32 hologram lyric display --
 * large phrase cards floating in the prism cube, warm film-strip
 * borders, black gaps between phrases). Deck is baked by
 * tools/make_lyric_data.py into lyric_data.h; the default deck is
 * phrase cards timed across the 3:11 track, meant to run in sync
 * with the song playing on a phone. Silent on the board speaker. */

/* Render only rows [y0, y1) of the frame at time t into a buffer whose
 * row 0 is y0, so the caller can keep the framebuffer in internal RAM
 * one DMA strip at a time instead of a PSRAM-resident window. `frame`
 * is the caller's frame counter and must be identical for every strip
 * of one visual frame -- see lyric.c. */
void lyric_draw_range(uint16_t *buf, int y0, int y1, double t_sec,
                      uint32_t frame);

/* True while the lyric sits visually still (no fade in progress): the
 * presenter skips pixel-identical 8 Hz-tick frames entirely. */
bool lyric_quiet(double t_sec);
bool lyric_audio_active(void);

/* Total deck length in seconds (for seek clamping in main). */
float lyric_duration(void);

/* Synthesised arrangement playback on the board speaker (E major,
 * 122 BPM chord-chart progression, same 3:11 timeline as the
 * cards). Start/seek keep music aligned with the card position;
 * volume is shared with Bad Apple mode. */
void lyric_music_start(double pos_sec);

/* As lyric_music_start(), but the codec is brought up immediately and
 * the first audio is held until lyric_music_release(). main.c arms it
 * before the PocketJS bundle boots and releases it on the runner's
 * first tick -- the instant the app captures its own wall-clock zero --
 * so the cards and the vocal start together instead of the cards
 * leading by the codec/I2S bring-up time. Applies to both the MP3 and
 * the synthesised path. The hold is bounded, so a missed release
 * degrades to a late start rather than silence. */
void lyric_music_start_gated(double pos_sec);
void lyric_music_release(void);

void lyric_music_seek(double pos_sec);
/* Stops the MP3 player or the synth task and joins it: the codec is
 * closed and released by the time this returns. */
void lyric_music_stop(void);

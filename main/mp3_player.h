#pragma once

#include <stdbool.h>

/* MP3 playback from the dedicated `audio` flash partition
 * (0xC10000, 3.94 MB -- outside the app partition, so swapping the
 * recording never touches the firmware image).
 *
 * Partition layout, written by tools/make_audio_partition.py:
 *   char magic[8]  "HOLOAU01"
 *   u32  mp3_len
 *   u32  duration_ms
 *   u32  bitrate_bps   (CBR, for byte-accurate seek)
 *   u8   reserved[16]
 *   u8   mp3[mp3_len]  (mono or stereo, any sample rate)
 *
 * Flash just the audio image to swap tracks:
 *   esptool write-flash 0xC10000 audio.bin
 */

/* True when the partition holds a valid audio image. */
bool mp3_player_available(void);
bool mp3_player_running(void);

/* Preload the whole track into PSRAM. Call before starting the
 * UI: playback itself then touches no flash, so no cache-disable
 * stall interrupts a frame and the speaker does not crackle at each
 * refill. Returns false when there is no valid audio image or the
 * allocation/read failed -- callers must fall back, not go silent. */
bool mp3_player_preload(void);

/* Start (or seek, if already running) at pos_sec; loops. */
void mp3_player_start(double pos_sec);

/* As mp3_player_start(), but the codec is brought up immediately and the
 * first sample is held until mp3_player_release(). Use it when a UI
 * captures its own clock zero at an instant the caller can observe, so
 * audio position 0 and that clock's zero are the same instant -- without
 * it the codec/I2S bring-up (tens of ms) sits between them and the lyric
 * cards run ahead of the vocal by a constant offset. The hold is bounded
 * (MP3_GATE_TIMEOUT_MS) and aborts on stop, so a missed release degrades
 * to a late start rather than silence. */
void mp3_player_start_gated(double pos_sec);
void mp3_player_release(void);

void mp3_player_seek(double pos_sec);
/* Stops playback and joins the player task: the codec is closed and
 * released by the time this returns, so another player may open it. */
void mp3_player_stop(void);
bool mp3_player_running(void);

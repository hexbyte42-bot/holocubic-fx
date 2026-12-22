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

/* Preload the whole track into PSRAM. Call before starting the
 * UI: playback itself must not read flash (cache-disable stalls
 * and corrupts concurrent PSRAM-stack work). */
bool mp3_player_preload(void);

/* Start (or seek, if already running) at pos_sec; loops. */
void mp3_player_start(double pos_sec);
void mp3_player_seek(double pos_sec);
void mp3_player_stop(void);
bool mp3_player_running(void);

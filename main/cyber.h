#pragma once
#include <stdint.h>
#include <stddef.h>

/* 3D perspective neon fireworks ("cyber") replacing Bad Apple in mode 2.
 * Pure C + math.h, host-compilable. fb is WIN_W * WIN_H RGB565 pixels. */
void cyber_reset(double t0);
/* Draw frame at local time t (s) and dt since last call. trigger > 0
 * requests a salvo aimed at normalised screen x in [0, 1]. */
void cyber_draw(uint16_t *unused_fb, double t, double dt, float trigger_x, int trigger);
/* Blit 2x-upscaled rows [y, y1e) into a strip of width 322 (=2*161) */
void cyber_blit_strip(uint16_t *strip, int y, int y1e);
/* Same, but pre-swapped to big-endian RGB565 for direct QSPI write */
void cyber_blit_strip_ex(uint16_t *strip, int y, int y1e, int be_swap);
/* Optional internal-RAM allocator hook for the 51.8 KB canvas (set NULL to use malloc). */
void cyber_set_dram_alloc(void *(*fn)(size_t));
int cyber_alloc(void);
void cyber_free(void);

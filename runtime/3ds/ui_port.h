/* What the bottom screen's files (ui.c, ui_draw.c, ui_art.c) need from this port.
 *
 * They came from Nerqs/HMBTN-ReFarmed-3ds (MIT, (c) 2026 Gabriel Bigardi, DarkSpartan), whose
 * port.h is not copied here: this is the few things they use, from OUR runtime and platform
 * layer. The other port's gpu_thread.c does not exist here: platform_3ds.c provides its view
 * hooks (gpu_thread_view / gpu_thread_sync / gpu_thread_shot) with what our Citro3D renderer
 * has, and the disc is read through runtime/cdrom.c (the data pack), not a .cue/.bin on the SD. */
#pragma once
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../psx.h"          /* LOGI/LOGW/LOGE, g_cfg, MEM_* (psx_recomp.h), frame_count */
#include "../gpu.h"          /* gpu_vram */

#define DATA_DIR "sdmc:/3ds/hmbtn/"

/* platform_3ds.c: the view hooks ui.c calls (their gpu_thread.c's counterparts).
 * dark 0-16 dims the top screen (ours: the paused veil, all at once); hold and below have no
 * counterpart: our top screen keeps showing the frame it was given (the game's own menu stays
 * on the top screen; the bottom one shows the pages). */
void gpu_thread_view(int dark, bool hold, bool below);
void gpu_thread_sync(void);                        /* c3d_sync: the presentation thread is idle */
void gpu_thread_shot(int frame);                   /* testing: no top-screen screenshots here */

/* platform_3ds.c: the Circle Pad as edge-triggered D-pad presses, for the paused pages */
u32 platform_circle_nav(void);

/* c3d_renderer.c */
bool c3d_is_title_screen(void);

/* platform_3ds.c */
int platform_3d_scene(void);

/* main.c */
int config_save(const char *section, const char *key, const char *value);

/* cdrom.c (built for the 3DS): 1 once the game's data is open; the painter waits for it */
extern volatile int g_cdrom_ready;

#include "audio_3ds.h"        /* audio_pause (the silence of a pause is no gap) and hash_words */
#define audio_pause() audio_3ds_pause()

/* main.c (3DS): the video settings' in-place restart (sched.c longjmps on it) */
extern volatile int g_3ds_restart;
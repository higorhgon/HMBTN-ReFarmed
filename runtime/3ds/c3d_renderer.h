/* Nintendo 3DS Citro3D hardware PS1 GPU renderer interface (implements vk_renderer.h hooks). */
#pragma once
#include <3ds.h>
#include <citro3d.h>
#include <citro2d.h>
#include <stdint.h>
#include <stdbool.h>
#include "../vk/vk_renderer.h"

/* Lifecycle (called by platform_3ds.c) */
bool c3d_gpu_init(void);
void c3d_gpu_shutdown(void);

/* Present one 3DS frame (Top screen PS1 scene + Bottom screen callback) */
typedef void (*C3D_BottomDrawFn)(C3D_RenderTarget *bottom);
void c3d_present_frame(int wide_3d, int aspect_mode, int smooth_filter, int sync_draw, int paused, C3D_BottomDrawFn bottom_cb);
void c3d_present_frame_ex(int wide_3d, int aspect_mode, int smooth_filter, int sync_draw, int paused,
                          C3D_BottomDrawFn bottom_cb, int in_game, int title_cfg);   /* PERF10 */

/* Top screen display stats & Title Screen dual-screen extension */
int  c3d_last_draw_calls(void);
int  c3d_last_vertices(void);
int  c3d_tex_cache_count(void);
bool c3d_is_title_screen(void);
int  c3d_title_dark(void);                  /* the title's fade on top, 0-255 dark */
bool c3d_title_shown(void);                 /* the title's art is on the bottom this frame (with a frame of it on top) */
bool c3d_card_screen(void);       /* the memory card screens' wallpaper is on the bottom screen */
void c3d_reset_state(void);
void c3d_sync(void);
void c3d_defer(void (*fn)(void));   /* runs fn on the presentation thread after it draws the frame it was given, or at once when there is none */
extern int g_3ds_present_core;   /* hmbtn.ini [3ds] presentcore */

/* Nintendo 3DS bottom screen: in a game it shows the pages of ui.c (Nerqs/HMBTN-ReFarmed-3ds,
 * MIT), drawn here into a Citro3D texture; on the title screen it keeps this port's own picture
 * (c3d_renderer.c draws the game's title art, and the grazing cow and the hen are drawn below).
 * It also holds the port's own 3DS options, the "3DS" page of the gear's settings. */
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>
#include <stdint.h>

void second_screen_3ds_init(void);
void second_screen_3ds_shutdown(void);

/* Render the bottom screen (called inside C2D_SceneBegin on the bottom target, by c3d_renderer.c) */
void second_screen_3ds_draw(C3D_RenderTarget *bottom);

/* The port's own options (the "3DS" page of ui.c's settings; hmbtn.ini through set_option) */
enum {
    SS_OPT_ASPECT, SS_OPT_SMOOTH, SS_OPT_SWAPAB, SS_OPT_TOPCLOCK, SS_OPT_TIPS, SS_OPT_VOLUME, SS_OPT_OVERCLOCK,
    SS_OPT_PGXP, SS_OPT_INTERP, SS_OPT_WIDE, SS_OPT_PORTRAITS, SS_OPT_APPLY, SS_OPT_COUNT
};
int         second_screen_3ds_opt_on(int row);                 /* switch rows: 0 off, 1 on */
const char *second_screen_3ds_opt_step(int row);               /* stepped rows: the value's name */
int         second_screen_3ds_opt_later(int row);              /* 1: the pending video value differs from the running one */
void        second_screen_3ds_opt_tap(int row);                /* toggle, step, or apply and restart */
bool second_screen_3ds_set_option(const char *key, const char *val);   /* hmbtn.ini: aspect3ds, smooth3ds, swapab3ds, topclock3ds, tips3ds, volume3ds */
int  second_screen_3ds_aspect_mode(void);
int  second_screen_3ds_smooth_filter(void);
bool second_screen_3ds_swap_ab(void);

/* The renderer's capture hooks (c3d_renderer.c still captures the game's SELECT map and the menu
 * wallpaper tile; the pages below draw their own map and ground from the disc's art) */
bool second_screen_3ds_has_bg_tile(void);
void second_screen_3ds_set_bg_tile(const uint32_t *rgba, int w, int h);
bool second_screen_3ds_has_world_map(void);
void second_screen_3ds_set_world_map(const uint32_t *rgba, int w, int h);

/* The title screen has no settings menu any more (SELECT goes to the game): always false */
bool second_screen_3ds_title_cfg_open(void);
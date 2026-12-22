/* The program's end (close_3ds.c).  g_3ds_closing is set first: from then on no thread waits for
 * another, nor for the graphics chip (the HOME menu may hold it).  Each part's wait loop ends on it,
 * and each part's *_wake_for_close() signals all of its events once, so a thread asleep in a wait
 * sees it.  A new wait between threads: `while (cond && !g_3ds_closing)`, and its event signalled in
 * the part's *_wake_for_close(). */
#pragma once
#include <stdbool.h>

extern volatile bool g_3ds_closing;
void platform_close(void) __attribute__((noreturn));
void gpuw_wake_for_close(void);         /* gpuw.c */
void sndw_wake_for_close(void);         /* sndw.c */
void c3d_wake_for_close(void);          /* c3d_renderer.c: the presentation thread (and the interpolation it runs) */

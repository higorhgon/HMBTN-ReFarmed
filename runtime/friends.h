/* The town's people (friends.c) and the Harvest Sprites (sprites.c), read by the 3DS bottom
 * screen's AGENDA tab (runtime/3ds/second_screen_3ds.c). The data and its rules are the game's
 * own; these only expose it. */
#pragma once
#include <stdint.h>

/* friends.c: the 32 people of the town, as the friendpage's list (the first five are the
 * bachelorettes, their hearts the love's colour) */
int friends_count(void);                    /* the people's number (32) */
const char *friends_name(int i);            /* the name the game spells it with */
int friends_is_girl(int i);                 /* one of the five bachelorettes */
int friends_hearts(int i);                  /* the hearts of hearts_of (0-10) */
int friends_love_colour(int i);             /* girls: the love's colour 0-6 (0 black ... 6 beyond); others: -1 */
int friends_points(int i);                  /* the points the hearts are counted from */
int friends_talked_today(int i);            /* the +30 bit 0x400 */
int friends_gift_today(int i);              /* the +30 bit 0x200 */

/* sprites.c: the seven Harvest Sprites (records of 0xF8 bytes from 8007A638) */
int sprites_count(void);                    /* the sprites' number (7) */
const char *sprites_name(int i);            /* the name, in record order (0 the Chef) */
int sprites_friendship(int i);              /* +22, clamped 0-255 */
int sprites_days_left(int i);               /* +180 the days left on a contract */
int sprites_job(int i);                     /* +184 & 7 (0 none, 1, 2, 4 the jobs) */
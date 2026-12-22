/* Nintendo 3DS NDSP audio streaming for HMBTN-ReFarmed (44100 Hz stereo PCM16). */
#pragma once
#include <stdint.h>
#include <stddef.h>

void audio_3ds_init(void);
void audio_3ds_push(const int16_t *stereo, int frames);
void audio_3ds_update(void);
void audio_3ds_clear(void);
void audio_3ds_set_volume(float vol);
float audio_3ds_get_volume(void);
void audio_3ds_pause(void);   /* ui.c's audio_pause: the ring buffer tracks no gaps, nothing to do */
void audio_3ds_shutdown(void);
uint32_t hash_words(const void *p, size_t bytes);   /* ui.c: a checksum of a block of words */

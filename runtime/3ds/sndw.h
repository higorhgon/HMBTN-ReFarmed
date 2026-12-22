/* SPU worker (PERF3): the PS1 SPU (runtime/spu.c) on a second core of the New 3DS.
 *
 * The game's core only queues what happens to it, in order: register writes, memory transfers
 * and "run n samples" -- with the disc's audio for them, fetched here in order (our spu_run reads
 * the XA stream twice per output sample: the zero-stuffed even phase and the real one), so the
 * worker gets the same samples, in the same order, as the single-threaded run would. Register
 * reads answer from the last values written, except the ones the SPU changes by itself (the
 * envelopes, the current volumes, SPUCNT, ENDX): the game asks for the 24 voices' envelopes every
 * frame to find free voices, and it gets those of the end of the last frame (always the same
 * ones, however fast the cores are); anything else it changes by itself waits for the worker
 * (sndw_sync), so those reads are exact. The audio the worker renders goes straight to the NDSP
 * ring (platform_audio_push stays a no-op while the worker runs).
 *
 * Ported from the Nerqs/HMBTN-ReFarmed-3ds port's 3ds/snd_thread.c (MIT). */
#ifndef SNDW_H
#define SNDW_H

#include <3ds.h>
#include <stdint.h>

/* hmbtn.ini [3ds] sndthread= (read in platform_set_binding): 1 = the SPU runs on its worker
 * core; 0 (default) = today's behaviour. Off by default: the bench runs muted (Azahar's
 * ndspInit fails), so an audio change cannot be verified here -- see PERF3.md. Old 3DS: no
 * worker either way. */
extern int g_3ds_snd_thread;
extern uint64_t g_3ds_sndw_ticks;      /* the worker's own time (frame report: sndw=) */
extern uint32_t g_3ds_sndw_syncs;      /* reads/waits that made the game's core wait for it */
extern volatile int g_sndw_on;

static inline int sndw_on(void) { return g_sndw_on; }

/* platform_frame: mark the frame's end (the envelopes' snapshot for the reads above) */
void sndw_frame(void);
/* readers of the SPU's state outside the queued path (platform_state_loaded) */
void sndw_drain(void);
void sndw_reset(void);                 /* restart */
void sndw_apply(void);
void sndw_stop(void);

#endif /* SNDW_H */
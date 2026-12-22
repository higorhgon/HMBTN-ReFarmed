/* GPU worker (PERF3): the PS1 GPU (runtime/gpu.c) on a second core of the New 3DS.
 *
 * The game's core only queues what happens to it, in order: GP0/GP1 words -- each GP0 word with
 * the RAM address it came from, for PGXP -- and the emulated VBlank. The worker runs the real
 * gpu_write_gp0 / gpu_write_gp1 / gpu_vblank, so the GPU sees the same stream, in the same order,
 * as when everything runs on one core. The game only waits when it reads the GPU's state back
 * (gpu_read_status / gpu_read_data / gpu_vram: they sync first, so those reads are exact) or at
 * the end of a frame (platform_frame drains the ring before it reads anything or hands the frame
 * over to the presentation thread). The recorder (c3d_renderer.c) is fed from the worker like it
 * is fed from the game's core today; the VRAM the game reads back is complete by then.
 *
 * Ported from the Nerqs/HMBTN-ReFarmed-3ds port's 3ds/gpu_thread.c (MIT), to our recorder
 * architecture (vkr_* / frame_record / c3d_present_frame instead of their gpu_pica). */
#ifndef GPUW_H
#define GPUW_H

#include <3ds.h>
#include <stdint.h>

/* hmbtn.ini [3ds] gputhread= (read in platform_set_binding): 1 = the GPU runs on its
 * worker core; 0 = today's behaviour (the GPU on the game's core). Old 3DS: no worker either way
 * (there is no free core), whatever the ini says. */
extern int g_3ds_gpu_thread;
/* the worker's own time, and the time the game's core spent waiting for it (frame report) */
extern uint64_t g_3ds_gpuw_ticks, g_3ds_gpuw_wait_ticks;
extern uint32_t g_3ds_gpuw_syncs;
/* PERF3 diag: the wait split by who waited -- [1]=frame boundary, [2]=gpu_read_status,
 * [3]=readback, [4]=gpu_vram (g_gpuw_wsrc, per-thread, tags the current drain) */
extern uint64_t g_3ds_gpuw_w[5];
extern __thread int g_gpuw_wsrc;
/* PERF3 diag: worker time with an empty ring (wblk) and the ring backlog (words) the boundary
 * drains found (bl, averaged over gpuwn) -- tells late/bunched commands from a busy/behind worker */
extern uint64_t g_3ds_gpuw_wblk, g_3ds_gpuw_bl;

/* the worker thread is running (dma.c's walk and gpu.c's gpu_vram check it per call) */
extern volatile int g_gpuw_on;
static inline int gpuw_on(void) { return g_gpuw_on; }
void gpuw_smooth_scan(uint32_t addr, uint32_t h, int32_t ofx, int32_t ofy);   /* PERF10 */

/* PERF10 step 2, the frame pipeline (hmbtn.ini [3ds] gpupipe=1, the default, with gputhread=1;
 * gpupipe=0: the boundary waits for the worker as before). The boundary no longer waits for the
 * frame's GPU work: it queues the frame (gpuw_frame), and the worker shows it when it gets there
 * (platform_frame_present) while the game runs the next one. The game waits only for the frame
 * before (gpuw_frames_wait: it reads what the last frame shown left), for VRAM / GPU reads (they
 * drain), and before the app is suspended. */
extern int g_3ds_gpu_pipe;
extern volatile int g_gpuw_scene;      /* the worker's platform_3d_scene (queued as it changes) */
int  gpuw_pipe(void);                  /* the worker runs and the pipeline is on */
int  gpuw_in_worker(void);             /* this thread is the worker */
void gpuw_publish(void);
void gpuw_frames_wait(void);
void gpuw_frame(const uint32_t *v, uint32_t n);
void gpuw_list_begin(void);            /* dma.c: a list is about to be walked */
void gpuw_title(void);                 /* gpu.c: gpu_menu_begin(320) */
/* PERF11: a read of that part of VRAM on the game's core: the VRAM to read it from (the shadow of
 * the image loads, or vram once the commands that write there are done) */
const uint16_t *gpuw_vram_rect(int x, int y, int w, int h, const uint16_t *vram);
void gpuw_stream_reset(void);          /* PERF11: a state was loaded (the GP0 framing starts afresh) */

/* dma.c's list walk: one GP0 word with the RAM address it was read from (the worker sets
 * g_gp0_addr from it, so PGXP sees the same addresses it sees today). Only called when
 * gpuw_on(); falls back to the direct call otherwise. */
void gpuw_push_gp0(uint32_t w, uint32_t addr);
void gpuw_push_packet(const uint8_t *ram, uint32_t a0, uint32_t cnt);   /* PERF15: a DMA list packet at once */

/* platform_frame, at the top: wait until the worker has consumed everything queued so far --
 * the whole frame's GPU work is done, the worker is idle, and everything below it (the display
 * state, the frame records, the recorder's slots, the VRAM) is complete and stable. */
void gpuw_drain(void);
/* readers of the GPU's state outside the frame hand-off (gpu_vram, the ui.c pause loop) */
static inline void gpuw_sync(void) { gpuw_drain(); }

/* restart ("Aplicar e reiniciar"): drain, empty the ring and reset the counters, so no command
 * of the old run reaches the fresh state. apply() then starts or stops the worker to match
 * g_3ds_gpu_thread (the ini may have changed). stop() at shutdown. */
void gpuw_reset(void);
void gpuw_apply(void);
void gpuw_stop(void);

#endif /* GPUW_H */
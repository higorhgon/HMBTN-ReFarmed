/* The PS1 SPU on a second CPU core (PERF3). See sndw.h for the design.
 *
 * The ring: one word per register write (op | off | value); DMA transfers and "run n samples"
 * (with the disc's audio inline after them) are a header word + the words/samples. The worker
 * runs them in order; r_pos/w_pos are monotonic counters (the ring's arithmetic is modular). */
#include "sndw.h"
#include "../psx.h"
#include "../spu.h"
#include "audio_3ds.h"
#include "close_3ds.h"

#include <string.h>

int g_3ds_snd_thread = 0;
uint64_t g_3ds_sndw_ticks;
uint32_t g_3ds_sndw_syncs;
volatile int g_sndw_on = 0;

void     __real_spu_run(int samples, int16_t *out);
void     __real_spu_write16(uint32_t off, uint16_t v);
uint16_t __real_spu_read16(uint32_t off);
void     __real_spu_dma_write(const uint32_t *src, int words);
void     __real_spu_dma_read(uint32_t *dst, int words);
int      __real_cdrom_audio_sample(int16_t *l, int16_t *r);

enum { T_WRITE = 1, T_DMA, T_RUN, T_STOP, T_MARK };
#define RING  32768u                   /* entries; a T_RUN of 4096 samples takes 1 + 8192 */
#define MASK  (RING - 1)
#define CHUNK 4096u

static uint32_t g_ring[RING];
static volatile uint32_t g_w_pos, g_r_pos;
static LightEvent g_wake, g_prog;
static Thread g_thr;
static uint16_t g_regs[0x200];         /* the last values written (what reads answer) */

static uint16_t g_env[4][24];          /* the envelopes at the last marks (one a frame) */
static volatile uint32_t g_mark_done;
static uint32_t g_mark, g_key_on[24];  /* the game's side; key_on: the mark after which */

/* ------------------------------------------------------------------ the worker */

static const uint32_t *cd_data;

/* spu_run's CD reads: the worker takes them from what the game's core fetched for this run */
int __wrap_cdrom_audio_sample(int16_t *l, int16_t *r) {
    if (!g_sndw_on) return __real_cdrom_audio_sample(l, r);
    if (!cd_data) { *l = *r = 0; return 0; }
    uint32_t v = *cd_data++;
    *l = (int16_t)v;
    *r = (int16_t)(v >> 16);
    return 1;
}

static void copy_out(uint32_t *dst, uint32_t pos, uint32_t n) {
    uint32_t at = pos & MASK, first = n < RING - at ? n : RING - at;
    memcpy(dst, g_ring + at, first * 4);
    memcpy(dst + first, g_ring, (n - first) * 4);
}

static void sndw_main(void *arg) {
    (void)arg;
    static uint32_t data[CHUNK * 2];     /* a T_RUN carries 2 CD samples per output sample */
    static int16_t out[CHUNK * 2];
    for (;;) {
        uint32_t r = g_r_pos;
        if (r == g_w_pos) {
            LightEvent_Wait(&g_wake);
            if (g_3ds_closing) return;     /* (the end: it leaves where it sleeps) */
            continue;
        }
        __dmb();
        uint32_t c = g_ring[r & MASK], op = c >> 28, n = c & 0xFFFF;
        uint32_t len = 1;
        uint64_t t0 = svcGetSystemTick();
        switch (op) {
        case T_WRITE:
            __real_spu_write16(c >> 16 & 0xFFF, (uint16_t)c);
            break;
        case T_DMA:
            copy_out(data, r + 1, n);
            __real_spu_dma_write(data, (int)n);
            len += n;
            break;
        case T_RUN: {
            bool cd = (c >> 16) & 1;
            if (cd) {
                copy_out(data, r + 1, n);
                len += n;
            }
            cd_data = cd ? data : NULL;
            __real_spu_run((int)n, out);
            audio_3ds_push(out, (int)n);
            break;
        }
        case T_MARK:
            for (uint32_t i = 0; i < 24; i++) g_env[n & 3][i] = __real_spu_read16(i << 4 | 0xC);
            __dmb();
            g_mark_done++;
            break;
        case T_STOP:
            g_r_pos = r + 1;
            g_3ds_sndw_ticks += svcGetSystemTick() - t0;
            return;
        }
        g_r_pos = r + len;
        g_3ds_sndw_ticks += svcGetSystemTick() - t0;
        LightEvent_Signal(&g_prog);
    }
}

/* ------------------------------------------------------------------ the game's side */

static void reserve(uint32_t n) {
    while (RING - (g_w_pos - g_r_pos) < n && !g_3ds_closing) LightEvent_Wait(&g_prog);
}

static void publish(uint32_t pos) {
    __dmb();
    g_w_pos = pos;
    LightEvent_Signal(&g_wake);
}

static void put(uint32_t c) {
    reserve(1);
    g_ring[g_w_pos & MASK] = c;
    publish(g_w_pos + 1);
}

void sndw_drain(void) {
    if (!g_sndw_on) return;
    publish(g_w_pos);
    while (g_r_pos != g_w_pos && !g_3ds_closing) LightEvent_Wait(&g_prog);
    __dmb();
}

/* what the sound unit changes by itself: reads of it wait for the worker */
static bool own_value(uint32_t off) {
    if (off < 0x180) return (off & 0xF) >= 0xC;
    return off >= 0x200 || off == 0x19C || off == 0x19E || off == 0x1AE || off == 0x1B8 || off == 0x1BA;
}

static inline bool irq_live(void) {    /* the SPU's interrupt is armed: an IRQ raised by the worker must reach the game in order */
    return (g_regs[0x1AA >> 1] & 0x8040) == 0x8040;
}

void __wrap_spu_write16(uint32_t off, uint16_t v) {
    off &= 0x3FF;
    g_regs[off >> 1] = v;
    if (off == 0x188 || off == 0x18A)
        for (int i = 0; i < 16; i++)
            if (v >> i & 1 && (off == 0x188 || i < 8))
                g_key_on[(off == 0x18A ? 16 : 0) + i] = g_mark + 1;
    if (g_sndw_on) {
        put((uint32_t)T_WRITE << 28 | off << 16 | v);
        if (off == 0x1A8 && irq_live()) sndw_drain();   /* the manual FIFO can raise the IRQ */
    } else {
        __real_spu_write16(off, v);
    }
}

uint16_t __wrap_spu_read16(uint32_t off) {
    off &= 0x3FE;
    if (g_sndw_on && !own_value(off)) return g_regs[off >> 1];
    if (g_sndw_on && off < 0x180 && (off & 0xF) == 0xC && g_mark >= 2) {
        uint32_t m = g_mark - 1, i = off >> 4;
        if (g_key_on[i] > m) return 0x7FFF;             /* started since: not free */
        while ((int32_t)(g_mark_done - m) < 0 && !g_3ds_closing) LightEvent_Wait(&g_prog);
        __dmb();
        return g_env[m & 3][i];
    }
    sndw_drain();
    return __real_spu_read16(off);
}

void __wrap_spu_dma_write(const uint32_t *src, int words) {
    if (!g_sndw_on) {
        __real_spu_dma_write(src, words);
        return;
    }
    while (words > 0) {
        uint32_t n = words < (int)CHUNK ? (uint32_t)words : CHUNK;
        reserve(n + 1);
        uint32_t p = g_w_pos, at = (p + 1) & MASK, first = n < RING - at ? n : RING - at;
        g_ring[p & MASK] = (uint32_t)T_DMA << 28 | n;
        memcpy(g_ring + at, src, first * 4);
        memcpy(g_ring, src + first, (n - first) * 4);
        publish(p + 1 + n);
        src += n;
        words -= (int)n;
    }
    if (irq_live()) sndw_drain();                       /* the transfer's IRQ must reach the game in order */
}

void __wrap_spu_dma_read(uint32_t *dst, int words) {
    sndw_drain();
    __real_spu_dma_read(dst, words);
}

void __wrap_spu_run(int samples, int16_t *out) {
    if (!g_sndw_on) {
        __real_spu_run(samples, out);
        return;
    }
    /* the disc's audio for this run, fetched here in order: our spu_run reads it twice per
     * output sample (the zero-stuffed even phase keeps the XA tempo, then the real one) */
    uint32_t total = 2u * (uint32_t)samples;
    reserve(total + 1);
    uint32_t p = g_w_pos, got = 0;
    for (uint32_t i = 0; i < total; i++) {
        int16_t l = 0, r = 0;
        if (!__real_cdrom_audio_sample(&l, &r)) break;
        g_ring[(p + 1 + i) & MASK] = (uint16_t)l | (uint32_t)(uint16_t)r << 16;
        got = i + 1;
    }
    for (uint32_t i = got; i < total; i++) g_ring[(p + 1 + i) & MASK] = 0;
    g_ring[p & MASK] = (uint32_t)T_RUN << 28 | (got ? 1u << 16 : 0) | (uint32_t)samples;
    publish(p + 1 + total);
    if (irq_live()) sndw_drain();                       /* the run's IRQ must reach the game in order */
}

void sndw_frame(void) {
    if (!g_sndw_on) return;
    put((uint32_t)T_MARK << 28 | (++g_mark & 0xFFFF));
}

/* ------------------------------------------------------------------ start / stop / reset */

void sndw_apply(void) {
    bool new_3ds = false;
    APT_CheckNew3DS(&new_3ds);
    if (!g_3ds_snd_thread || !new_3ds) {
        sndw_stop();
        return;
    }
    if (g_thr) return;
    LightEvent_Init(&g_wake, RESET_ONESHOT);
    LightEvent_Init(&g_prog, RESET_ONESHOT);
    /* core 2, priority 0x2E -- the reference port's SPU value; it must be >= 0x18 (24, the
     * kernel's ThreadPrioUserlandMax). The audio ring is deep (8192 frames), so the worker only
     * has to keep up on average. Measured alone (sndthread=1, gputhread=0) this is a clear win;
     * together with the GPU worker the two oversubscribe core 2 at the frame's end (the GPU's
     * late burst meets the SPU's vblank run) and whichever runs starves the other -- see PERF3.md. */
    g_thr = threadCreate(sndw_main, NULL, 32 * 1024, 0x2E, 2, false);
    if (g_thr) {
        g_sndw_on = 1;
        LOGI("sndw: the PS1 SPU runs on a thread of core 2 (sndthread=1)");
    } else {
        LOGW("sndw: no thread on core 2, the SPU stays on the game's core");
    }
}

void sndw_wake_for_close(void) {
    if (!g_thr) return;
    LightEvent_Signal(&g_wake);
    LightEvent_Signal(&g_prog);
}

void sndw_stop(void) {
    if (!g_thr) return;
    if (g_3ds_closing) sndw_wake_for_close();
    else if (g_sndw_on) {
        put((uint32_t)T_STOP << 28);
    }
    threadJoin(g_thr, U64_MAX);
    threadFree(g_thr);
    g_thr = NULL;
    g_sndw_on = 0;
    g_w_pos = g_r_pos = 0;
    cd_data = NULL;
}

/* restart: drain, then the marks and the last-written values start over (the worker's envelope
 * snapshots go stale on their own: reads with mark < 2 sync and read the real SPU) */
void sndw_reset(void) {
    if (!g_thr) return;
    sndw_drain();
    g_mark = 0;
    g_mark_done = 0;
    memset(g_regs, 0, sizeof g_regs);
    memset(g_key_on, 0, sizeof g_key_on);
    g_3ds_sndw_syncs = 0;
}
/* Nintendo 3DS NDSP audio streaming for HMBTN-ReFarmed.
 * The PS1 SPU's samples (22050 Hz stereo PCM16 here) come in through audio_3ds_push, from the
 * game's core (or the SPU worker, sndw.c), into a single-producer / single-consumer ring; the
 * consumer fills 4 NDSP wave buffers of 368 samples (~16.7 ms each).
 * On real 3DS hardware, ndspInit() needs sdmc:/3ds/dspfirm.cdc; if absent, runs muted.
 *
 * PERF14 (the sound keeps going when the frame rate drops):
 * - The samples are made as the emulated PS1 runs. Below 60 fps the PS1 runs slower than the real
 *   clock (its music sequencer too), so fewer samples come in than the DSP plays: the ring ran dry
 *   and the gap was filled with silence -- the dropouts. The consumer now stretches what it has
 *   (WSOLA: overlapped pieces of the input, each placed where it best matches the last one, so the
 *   pitch does not change) when the ring runs low, by as much as it runs low (down to 35% speed: a loading screen),
 *   and plays it a little faster when it overfills. With the ring at its level -- the PS1 at full
 *   speed -- every sample goes out as it came in (pass-through: no change of pitch or tempo).
 *   With nothing coming in at all, the sound fades out over a few ms (no click) and fades back in
 *   when there is enough again.
 * - New 3DS: the consumer is a thread of core 2, woken by the DSP (ndspSetCallback) each time it
 *   frees a buffer, so the buffers are refilled at once, not once per frame of the game. Old 3DS:
 *   platform_frame calls audio_3ds_update as before.
 * - hmbtn.ini [3ds] audiostretch=0: the old behaviour (silence when the ring runs dry).
 *   audiodump=1 (testing): writes what comes in (audio_in.raw) and what goes out (audio_out.raw),
 *   22050 Hz stereo s16, into the game's folder; with no DSP (the emulator), a timer plays the
 *   DSP's part. */
#include "audio_3ds.h"
#include "../psx.h"

#include <3ds.h>
#include <stdio.h>
#include <string.h>

#define AUDIO_RATE      22050
#define NUM_BUFS        4
#define SAMPLES_PER_BUF 368     /* 22050 / 60 */
#define BUF_BYTES       (SAMPLES_PER_BUF * 2 * sizeof(int16_t))
#define RING_FRAMES     8192    /* power of 2 */
#define RING_MASK       (RING_FRAMES - 1)

/* WSOLA, in samples at 22050 Hz */
#define ST_SEG   600            /* a piece: 27 ms */
#define ST_OV    120            /* its cross-fade with the last one: 5.4 ms */
#define ST_HOP   (ST_SEG - ST_OV)   /* the output each piece adds: 480 */
#define ST_SEEK  110            /* the search, either way: 5 ms */
#define ST_NEED  (ST_SEEK + ST_HOP + ST_OV)    /* the input a piece reads past its nominal start */
#define ST_ON    (ST_NEED + SAMPLES_PER_BUF)       /* below this level: stretch... */
#define ST_OFF   (ST_NEED + 2 * SAMPLES_PER_BUF)   /* ...until it is back above this (then pass-through) */
#define ST_START (ST_NEED + 3 * SAMPLES_PER_BUF)   /* the level to (re)start at */
#define ST_HI    (ST_START + 4 * SAMPLES_PER_BUF)  /* above this: play faster, until back below ST_HI2 */
#define ST_HI2   (ST_START + 2 * SAMPLES_PER_BUF)
#define ST_OUTMAX (ST_HOP + SAMPLES_PER_BUF)

int g_3ds_audio_stretch = 1;   /* hmbtn.ini [3ds] audiostretch= */
int g_3ds_audio_dump = 0;      /* hmbtn.ini [3ds] audiodump= (testing) */
uint32_t g_3ds_audio_stretched; /* pieces that were stretched / sped up (frame report: ast=) */
uint32_t g_3ds_audio_starved;
uint32_t g_3ds_audio_in, g_3ds_audio_out;   /* samples in / out (frame report) */   /* buffers that went out with silence in them (frame report: asv=) */

static bool        g_audio_ok = false;
static bool        g_dsp_ok = false;         /* ndspInit worked (else: the dump's timer) */
static int16_t    *g_audio_mem = NULL;
static ndspWaveBuf g_wave_bufs[NUM_BUFS];
static int16_t     g_ring[RING_FRAMES * 2];
static volatile uint32_t g_ring_r = 0;       /* positions (they wrap at 2^32), the consumer's */
static volatile uint32_t g_ring_w = 0;       /* the producer's */
static volatile int g_clear_req = 0;
static float       g_volume = 1.0f;

static Thread      g_thr;
static LightEvent  g_wake;
static volatile bool g_thr_quit;
static LightLock   g_cons_lock;              /* the consumer: its thread, or audio_3ds_update */
static FILE       *g_dump_in, *g_dump_out;

/* the consumer's state */
static struct {
    uint32_t q;               /* the start of the last piece (input position) */
    uint32_t ip;              /* the nominal input position: it advances by the tempo alone, whatever
                               * start the search picks around it (so the stretch does add up) */
    uint32_t frac;            /* its fractional part, 1/65536 */
    int16_t  tail[ST_OV * 2]; /* what followed the last piece in the input (the next cross-fade's start) */
    int16_t  out[ST_OUTMAX * 2];
    int      nout;
    bool     run;             /* false: silent, waiting for ST_START */
    int8_t   mode;            /* 0: pass-through, -1: stretching, +1: speeding up */
} S;

static void apply_volume(void) {
    float mix[12] = {0};
    mix[0] = mix[1] = g_volume;
    ndspChnSetMix(0, mix);
}

static inline const int16_t *ring_at(uint32_t pos) { return &g_ring[(pos & RING_MASK) * 2]; }

static void dsp_callback(void *arg) {
    (void)arg;
    LightEvent_Signal(&g_wake);
}

static void consumer_reset(void) {
    uint32_t w = g_ring_w;
    __dmb();
    S.q = S.ip = w; S.frac = 0; S.nout = 0; S.run = false; S.mode = 0;
    memset(S.tail, 0, sizeof S.tail);
    g_ring_r = w;
}

/* The best start for the next piece near nom: its first ST_OV samples most like S.tail */
static uint32_t seek_best(uint32_t nom) {
    int best_k = 0;
    int64_t best = INT64_MIN;
    int32_t ref[ST_OV];
    int64_t ref_e = 0;
    for (int i = 0; i < ST_OV; i++) {
        ref[i] = (S.tail[i * 2] + S.tail[i * 2 + 1]) >> 1;
        ref_e += (int64_t)ref[i] * ref[i];
    }
    if (ref_e == 0) return nom;               /* (silence: any start is as good) */
    for (int k = -ST_SEEK; k <= ST_SEEK; k++) {
        uint32_t p = nom + (uint32_t)k;
        int64_t c = 0, e = 0;
        for (int i = 0; i < ST_OV; i++) {
            const int16_t *s = ring_at(p + (uint32_t)i);
            int32_t m = (s[0] + s[1]) >> 1;
            c += (int64_t)m * ref[i];
            e += (int64_t)m * m;
        }
        /* the normalised correlation, compared without the square root: c*|c| / e */
        int64_t score = (e > 0 && c > 0) ? (int64_t)(((double)c * (double)c) / (double)e) : (c > 0 ? 0 : -1);
        if (score > best) { best = score; best_k = k; }
    }
    return nom + (uint32_t)best_k;
}

/* Adds one piece's ST_HOP samples to S.out: from q, cross-faded from S.tail (or, fade_out, S.tail
 * fading to silence and silence after it). Where the cross-fade meets the same samples (the
 * pass-through) it gives them back unchanged. */
static void piece(uint32_t q, bool fade_out) {
    int16_t *o = &S.out[S.nout * 2];
    for (int i = 0; i < ST_OV; i++) {
        const int16_t *s = ring_at(q + (uint32_t)i);
        for (int c = 0; c < 2; c++) {
            int32_t a = S.tail[i * 2 + c];
            if (fade_out) o[i * 2 + c] = (int16_t)(a * (ST_OV - i) / (ST_OV + 1));
            else {
                int32_t b = s[c];
                o[i * 2 + c] = (a == b) ? (int16_t)a : (int16_t)((a * (ST_OV - i) + b * (i + 1)) / (ST_OV + 1));
            }
        }
    }
    if (fade_out) {
        memset(o + ST_OV * 2, 0, (size_t)(ST_HOP - ST_OV) * 2 * sizeof(int16_t));
        memset(S.tail, 0, sizeof S.tail);
    } else {
        for (int i = ST_OV; i < ST_HOP; i++) {
            const int16_t *s = ring_at(q + (uint32_t)i);
            o[i * 2] = s[0]; o[i * 2 + 1] = s[1];
        }
        for (int i = 0; i < ST_OV; i++) {
            const int16_t *s = ring_at(q + ST_HOP + (uint32_t)i);
            S.tail[i * 2] = s[0]; S.tail[i * 2 + 1] = s[1];
        }
    }
    S.nout += ST_HOP;
}

/* Makes S.out hold at least n samples (or what there is: silence after a fade) */
static void produce(int n) {
    while (S.nout < n) {
        uint32_t w = g_ring_w;
        __dmb();
        if (!S.run) {
            if (w - S.q < ST_START) break;    /* (silent until there is enough to start with) */
            S.run = true;                     /* fade in: the tail is silence */
        }
        uint32_t next = S.q + ST_HOP;         /* where the input naturally goes on */
        int32_t level = (int32_t)(w - next);
        /* Pass-through while the level stays between ST_ON and ST_HI; out of it, stretch (or
         * speed up) until it is back in the middle. The PS1 at full speed (or nearly: 59.8 fps)
         * keeps it there, with a stretched piece now and then for the last fraction of a %. */
        if (S.mode == 0 && level < ST_ON) S.mode = -1;
        else if (S.mode == 0 && level > ST_HI) S.mode = 1;
        else if (S.mode < 0 && level >= ST_OFF) S.mode = 0;
        else if (S.mode > 0 && level <= ST_HI2) S.mode = 0;
        uint32_t tempo = 65536;
        if (S.mode < 0) {                     /* 0.35 at ST_NEED .. 0.95 near ST_OFF */
            int32_t t = 22938 + (int32_t)(((int64_t)(level - ST_NEED) * (65536 - 22938)) / (ST_OFF - ST_NEED));
            tempo = t < 22938 ? 22938 : t > 62259 ? 62259 : (uint32_t)t;
        } else if (S.mode > 0) {              /* 1.05 .. 1.5 */
            int32_t t = 68813 + (int32_t)(((int64_t)(level - ST_HI) * 32768) / (4 * SAMPLES_PER_BUF));
            tempo = t < 68813 ? 68813 : t > 98304 ? 98304 : (uint32_t)t;
        }
        uint32_t q;
        if (tempo == 65536) {
            if (level < (int32_t)(ST_HOP + ST_OV)) goto starve;
            q = next;                         /* pass-through: the cross-fade meets the same samples */
            S.ip = q; S.frac = 0;
        } else {
            uint32_t adv = (uint32_t)ST_HOP * tempo + S.frac;
            uint32_t nom = S.ip + (adv >> 16);
            S.frac = adv & 0xFFFF;
            S.ip = nom;
            if ((int32_t)(w - nom) < ST_NEED) goto starve;
            q = seek_best(nom);
            g_3ds_audio_stretched++;
        }
        piece(q, false);
        S.q = q;
        __dmb();
        g_ring_r = q;                         /* (the producer may write up to here) */
        continue;
starve:
        piece(S.q, true);                     /* fade the last piece's tail out */
        S.run = false;
        S.q = S.ip = w;                       /* (restart from what comes next) */
        S.frac = 0; S.mode = 0;
        __dmb();
        g_ring_r = w;
    }
}

/* Fills one buffer of the DSP's */
static void fill(int16_t *dst) {
    if (g_clear_req) { g_clear_req = 0; consumer_reset(); }
    int take;
    if (g_3ds_audio_stretch) {
        produce(SAMPLES_PER_BUF);
        take = S.nout < SAMPLES_PER_BUF ? S.nout : SAMPLES_PER_BUF;
        memcpy(dst, S.out, (size_t)take * 2 * sizeof(int16_t));
        S.nout -= take;
        memmove(S.out, S.out + take * 2, (size_t)S.nout * 2 * sizeof(int16_t));
    } else {
        uint32_t w = g_ring_w, r = g_ring_r;
        __dmb();
        uint32_t avail = w - r;
        take = (avail < SAMPLES_PER_BUF) ? (int)avail : SAMPLES_PER_BUF;
        for (int s = 0; s < take; s++) {
            const int16_t *p = ring_at(r + (uint32_t)s);
            dst[s * 2] = p[0]; dst[s * 2 + 1] = p[1];
        }
        __dmb();
        g_ring_r = r + (uint32_t)take;
    }
    if (take < SAMPLES_PER_BUF) {
        memset(dst + take * 2, 0, (size_t)(SAMPLES_PER_BUF - take) * 2 * sizeof(int16_t));
        g_3ds_audio_starved++;
    }
    if (g_dump_out) fwrite(dst, 4, SAMPLES_PER_BUF, g_dump_out);
    g_3ds_audio_out += SAMPLES_PER_BUF;
}

static void refill_done(void) {
    LightLock_Lock(&g_cons_lock);
    for (int i = 0; i < NUM_BUFS; i++) {
        ndspWaveBuf *wb = &g_wave_bufs[i];
        if (wb->status != NDSP_WBUF_DONE) continue;
        int16_t *dst = wb->data_pcm16;
        fill(dst);
        DSP_FlushDataCache(dst, BUF_BYTES);
        wb->nsamples = SAMPLES_PER_BUF;
        ndspChnWaveBufAdd(0, wb);
    }
    LightLock_Unlock(&g_cons_lock);
}

static void cons_main(void *arg) {
    (void)arg;
    if (g_dsp_ok) {
        while (!g_thr_quit) {
            LightEvent_Wait(&g_wake);
            if (g_thr_quit) break;
            refill_done();
        }
    } else {                                  /* audiodump without a DSP: a timer takes its buffers */
        static int16_t scratch[SAMPLES_PER_BUF * 2];
        u64 t = svcGetSystemTick();
        const u64 per = (u64)SYSCLOCK_ARM11 * SAMPLES_PER_BUF / AUDIO_RATE;
        while (!g_thr_quit) {
            t += per;
            s64 d = (s64)(t - svcGetSystemTick());
            if (d > 0) svcSleepThread(d * 1000000000LL / SYSCLOCK_ARM11);
            LightLock_Lock(&g_cons_lock);
            fill(scratch);
            LightLock_Unlock(&g_cons_lock);
        }
    }
}

static void dump_open(void) {
    if (!g_3ds_audio_dump) return;
    g_dump_in = fopen("sdmc:/3ds/hmbtn/audio_in.raw", "wb");
    g_dump_out = fopen("sdmc:/3ds/hmbtn/audio_out.raw", "wb");
    LOGI("audio_3ds: dumping the sound in and out (%s)", g_dump_in && g_dump_out ? "ok" : "failed");
}

static void thread_start(void) {
    bool new3ds = false;
    APT_CheckNew3DS(&new3ds);
    if (!new3ds && g_dsp_ok) return;          /* Old 3DS: audio_3ds_update, once a frame */
    LightEvent_Init(&g_wake, RESET_ONESHOT);
    g_thr_quit = false;
    /* above the GPU worker (0x20) on core 2: short, and the DSP waits for it */
    g_thr = threadCreate(cons_main, NULL, 16 * 1024, 0x1F, new3ds ? 2 : 0, false);
    if (!g_thr) { LOGW("audio_3ds: no thread for the sound; refilled once a frame"); return; }
    if (g_dsp_ok) ndspSetCallback(dsp_callback, NULL);
    LOGI("audio_3ds: the sound is refilled by a thread of core %d (%s)", new3ds ? 2 : 0,
         g_3ds_audio_stretch ? "stretched when the game runs slow" : "silence when it runs dry");
}

void audio_3ds_init(void) {
    if (g_audio_ok) return;
    LightLock_Init(&g_cons_lock);
    g_ring_r = g_ring_w = 0;
    consumer_reset();
    if (R_FAILED(ndspInit())) {
        LOGW("audio_3ds: ndspInit failed (missing dspfirm.cdc?) - running muted");
        if (g_3ds_audio_dump) { dump_open(); g_audio_ok = true; thread_start(); }
        return;
    }
    g_dsp_ok = true;

    g_audio_mem = (int16_t *)linearAlloc(NUM_BUFS * BUF_BYTES);
    if (!g_audio_mem) {
        ndspExit();
        g_dsp_ok = false;
        return;
    }
    memset(g_audio_mem, 0, NUM_BUFS * BUF_BYTES);

    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)AUDIO_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    apply_volume();

    for (int i = 0; i < NUM_BUFS; i++) {
        memset(&g_wave_bufs[i], 0, sizeof(ndspWaveBuf));
        g_wave_bufs[i].data_pcm16 = g_audio_mem + i * SAMPLES_PER_BUF * 2;
        g_wave_bufs[i].nsamples   = SAMPLES_PER_BUF;
        ndspChnWaveBufAdd(0, &g_wave_bufs[i]);
    }
    DSP_FlushDataCache(g_audio_mem, NUM_BUFS * BUF_BYTES);
    dump_open();
    g_audio_ok = true;
    thread_start();
}

void audio_3ds_push(const int16_t *stereo, int frames) {
    if (!g_audio_ok || !stereo || frames <= 0) return;
    if (g_dump_in) fwrite(stereo, 4, (size_t)frames, g_dump_in);
    g_3ds_audio_in += (uint32_t)frames;
    uint32_t w = g_ring_w, r = g_ring_r;
    __dmb();
    uint32_t space = RING_FRAMES - 1 - (w - r);
    if ((uint32_t)frames > space) frames = (int)space;   /* ring full: the newest are dropped */
    for (int i = 0; i < frames; i++) {
        int16_t *d = &g_ring[((w + (uint32_t)i) & RING_MASK) * 2];
        d[0] = stereo[i * 2];
        d[1] = stereo[i * 2 + 1];
    }
    __dmb();
    g_ring_w = w + (uint32_t)frames;
}

void audio_3ds_update(void) {
    if (!g_audio_ok || !g_dsp_ok || g_thr) return;   /* (the thread refills them) */
    refill_done();
}

void audio_3ds_clear(void) {
    if (g_thr || !g_audio_ok) { g_clear_req = 1; return; }
    consumer_reset();
}

void audio_3ds_set_volume(float vol) {
    if (vol < 0.0f) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    g_volume = vol;
    if (g_dsp_ok) apply_volume();
}

float audio_3ds_get_volume(void) {
    return g_volume;
}

void audio_3ds_shutdown(void) {
    if (!g_audio_ok) return;
    if (g_thr) {
        g_thr_quit = true;
        LightEvent_Signal(&g_wake);
        if (g_dsp_ok) ndspSetCallback(NULL, NULL);
        threadJoin(g_thr, U64_MAX);
        threadFree(g_thr);
        g_thr = NULL;
    }
    if (g_dsp_ok) {
        ndspChnReset(0);
        ndspExit();
        g_dsp_ok = false;
    }
    if (g_audio_mem) {
        linearFree(g_audio_mem);
        g_audio_mem = NULL;
    }
    if (g_dump_in) { fclose(g_dump_in); g_dump_in = NULL; }
    if (g_dump_out) { fclose(g_dump_out); g_dump_out = NULL; }
    g_audio_ok = false;
}

/* ui.c's audio_pause after a pause: the other port counted the silence as an audio gap unless it
 * was asked for; this ring buffer tracks no gaps, so there is nothing to do */
void audio_3ds_pause(void) {
}

/* ui.c (theirs, gpu_thread.c): a checksum of a block of words (FNV-1a over 32-bit words) */
uint32_t hash_words(const void *p, size_t bytes) {
    const uint32_t *w = p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < bytes / 4; i++) h = (h ^ w[i]) * 16777619u;
    return h;
}

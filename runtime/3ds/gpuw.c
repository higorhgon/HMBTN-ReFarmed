/* The PS1 GPU on a second CPU core (PERF3). See gpuw.h for the design.
 *
 * The ring: the game's core (the only producer) writes GP0 packets -- a header word (type and
 * count), then the GP0 words, then, in a parallel array at the same ring indexes, the RAM
 * address of each word (PGXP); GP1/VBlank/reset are header+value commands. The worker (the only
 * consumer) runs them in order. r_pos/w_pub are shared (volatile + __dmb); w_pos/w_hdr belong
 * to the producer. reserve() keeps the producer from laps: it publishes what it has and waits
 * for the worker when the ring is full -- which is the game waiting for the GPU it asked for,
 * exactly as when it ran the GPU itself. */
#include "gpuw.h"
#include "../psx.h"
#include "../gpu.h"
#include "close_3ds.h"

#include <string.h>

int g_3ds_gpu_thread = 0;   /* off: on the console it was slower (PERF3, console-sessao6-gputhread.log) */
uint64_t g_3ds_gpuw_ticks, g_3ds_gpuw_wait_ticks;
uint64_t g_3ds_gpuw_wblk;   /* PERF3 diag: worker time with an empty ring (waiting for commands) */
uint64_t g_3ds_gpuw_bl;     /* PERF3 diag: ring backlog (words) summed at the frame-boundary drains */
uint32_t g_3ds_gpuw_syncs;
volatile int g_gpuw_on = 0;

void     __real_gpu_write_gp0(uint32_t v);
void     __real_gpu_write_gp1(uint32_t v);
void     __real_gpu_vblank(void);
void     __real_gpu_dma_write(const uint32_t *src, int words);
uint32_t __real_gpu_read_data(void);
void     __real_gpu_dma_read(uint32_t *dst, int words);
uint32_t __real_gpu_read_status(void);

enum { T_GP0 = 1, T_GP1, T_VBLANK, T_QUIT, T_REC, T_SMOOTH, T_SCENE, T_TITLE, T_FRAME, T_VNOTE };
void gpu_vram_note(void);                  /* gpu.c: what gpu_vram does to the GPU's state (PERF11) */

/* PERF10 step 2 (hmbtn.ini [3ds] gpupipe=, with gputhread=1): the frame boundary queues the frame
 * (T_FRAME) instead of waiting for the worker; the worker shows it (platform_frame_present). */
int g_3ds_gpu_pipe = 1;
static volatile uint32_t g_frames_done;   /* T_FRAMEs the worker finished */
static uint32_t g_frames_queued;          /* ... and queued (the producer's) */
volatile int g_gpuw_scene;                 /* platform_3d_scene as it was when the commands were queued */
static int g_scene_q = -1;
static int sm_last = -1;                   /* the table of the last list queued */
static uint32_t sm_rel[2];                 /* the ring position past which the worker no longer uses it */
static bool sm_held[2];
void c3d_sync(void);                       /* c3d_renderer.c */                 /* ... the last value queued (the producer's) */
int platform_3d_scene_now(void);           /* platform_3ds.c */
void platform_frame_present(const uint32_t *m);
extern int g_3ds_title_ttl;                /* c3d_renderer.c */

/* PERF10 (gpu.c): the game's side of the frame records, and its VBlank count */
extern int g_gpu_rec_dirty;
uint32_t gpu_rec_snap(uint32_t *dst);
void gpu_rec_apply(const uint32_t *src);
void gpu_build_vblank(void);
void gpu_smooth_scan(uint32_t addr, const uint8_t *ram, uint32_t h, int32_t ofx, int32_t ofy);
int gpu_smooth_scan_into(int t, uint32_t addr, const uint8_t *ram, uint32_t h, int32_t ofx, int32_t ofy);
void gpu_smooth_use(int t);
size_t gpu_pgxp_word_size(void);
void gpu_pgxp_copy(uint32_t addr, void *dst);
extern const void *g_gp0_pw;
void gpu_write_gp0_run(const uint32_t *w, const uint32_t *a, const uint8_t *pw, size_t pw_sz, uint32_t n);   /* gpu.c (PERF17) */
#define RING       131072u                 /* entries: a GP0 packet of n words takes 1+n (the addresses are parallel) */
#define MASK       (RING - 1)
#define MAX_PACKET 512u                    /* GP0 words per packet */

static uint32_t g_ring[RING];
static uint32_t g_ring_a[RING];            /* ... the RAM address of each GP0 word (PGXP) */
static uint8_t *g_ring_pw;                 /* PERF10: ... and its PGXP word as queued (gpu_pgxp_copy), RING of them */
static size_t g_pw_sz;
static volatile uint32_t g_r_pos, g_w_pub; /* shared: consumed / published */
static volatile uint32_t g_w_pos;          /* written (and read by the syncers) by the producer */
static uint32_t g_w_hdr;                   /* producer only */
static bool g_w_open;
static Thread g_thr;
static LightEvent g_wake, g_prog;

/* GPUSTAT shadow (the reference port's design): gpu_read_status is answered from here instead of
 * draining, so the game's DrawSync / H-black timer never wait for the worker -- that waiting was
 * the whole regression (w2 in the frame report). It tracks what GP1 sets (display mode, offset,
 * DMA direction, field); the drawing-state bits the game does not poll stay 0, as in the
 * reference. A VRAM read in flight (sh_read, GP0 C0h..DFh) does ask the real GPU. Set on the
 * game's core as the commands are queued -- it runs a hair ahead of the worker, which is fine
 * for reads the game makes after issuing them. */
static uint32_t sh_mode, sh_off = 1, sh_dir, sh_field;
static volatile bool sh_read;

/* PERF11: a VRAM read starts at a GP0 command word C0h..DFh -- only a command's first word: the
 * words after it (vertices, colours, texture coordinates, image data) may have any value, and
 * taking them for a read made the game's next status reads wait for the worker for nothing (w2,
 * ~3.5 ms a frame on the console). So the producer follows the GP0 stream's framing as gpu.c's
 * gp0_in does: commands of gp0_cmd_len words, the data words of an image load (A0h), the further
 * vertices of a polyline until its 5xxx5xxx end. GP1 00h/01h reset it, as they reset gpu.c's. */
static int pm_state;                       /* 0: a command, 1: image data, 2: polyline vertices */
static uint32_t pm_op, pm_cnt, pm_need, pm_c[4], pm_left, pm_plc;

/* PERF11: where the queued commands write VRAM, so a read of a small part of it (outfit.c's
 * palette row, each frame) waits only for the commands that write there, not for the whole ring
 * (w4). Each cell of 64x16 pixels keeps the ring position (64-bit, the producer's count) just past
 * the last queued command that may write in it: image loads (A0h), fills (02h) and copies (80h) by
 * their rectangles, drawing (20h..7Fh, clipped to the drawing area) by the drawing area -- the
 * area's cells take the last drawing command's position when the area moves (E3h/E4h), and a read
 * inside the current area takes it directly. */
static uint64_t vst[32][16];               /* [row of 16][column of 64] */
static uint64_t g_epoch;
static uint32_t g_lastp;
static int32_t da_x0, da_y0, da_x1 = 1023, da_y1 = 511;   /* the drawing area (E3h/E4h) */
static uint64_t da_stamp;                  /* past the last drawing command */
static int32_t a0_x, a0_y, a0_w, a0_h;     /* the image load whose data words are coming */
static int32_t a0_cx, a0_cy;               /* ... and where its next pixel goes */
static uint16_t pm_mset, pm_mcheck;        /* the mask bits (E6h), as gpu.c applies them to loads */

/* PERF11: VRAM as the queued commands will leave it, for the cells only image loads wrote since
 * they were last read back (vok): the loads are applied here as they are queued -- with gpu.c's
 * mask bits and art fixes -- so outfit.c's palette check reads its row without waiting. Cells
 * drawn in (the drawing area), filled or copied to are not kept (vok 0): a read there waits for
 * the worker, then takes the cells from the real VRAM. */
static uint16_t *g_shadow;                 /* 1024x512, as gpu.c's */
static uint8_t vok[32][16];
void gpu_art_fix_buf(uint16_t *v, int32_t x0, int32_t y0, int32_t w, int32_t h);   /* gpu.c */

static uint64_t p64(uint32_t p) {          /* producer positions, in order, made 64-bit */
    if (p < g_lastp) g_epoch++;
    g_lastp = p;
    return g_epoch << 32 | p;
}

static void vrect_cells(int32_t x, int32_t y, int32_t w, int32_t h, int *cx, int *nx, int *cy, int *ny) {
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    *cx = (x & 1023) >> 6; *nx = ((x & 63) + w + 63) >> 6; if (*nx > 16) *nx = 16;
    *cy = (y & 511) >> 4;  *ny = ((y & 15) + h + 15) >> 4; if (*ny > 32) *ny = 32;
}

static void vrect_mark(int32_t x, int32_t y, int32_t w, int32_t h, uint64_t s) {
    int cx, nx, cy, ny;
    vrect_cells(x, y, w, h, &cx, &nx, &cy, &ny);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++) {
            uint64_t *v = &vst[(cy + j) & 31][(cx + i) & 15];
            if (*v < s) *v = s;
        }
}

static void vrect_spoil(int32_t x, int32_t y, int32_t w, int32_t h) {   /* not only image loads */
    int cx, nx, cy, ny;
    vrect_cells(x, y, w, h, &cx, &nx, &cy, &ny);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++) vok[(cy + j) & 31][(cx + i) & 15] = 0;
}

static uint64_t vrect_max(int32_t x, int32_t y, int32_t w, int32_t h) {
    int cx, nx, cy, ny;
    uint64_t m = 0;
    vrect_cells(x, y, w, h, &cx, &nx, &cy, &ny);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++) {
            uint64_t v = vst[(cy + j) & 31][(cx + i) & 15];
            if (v > m) m = v;
        }
    return m;
}

/* the drawing area's cells take its last drawing; an empty area (its corner past the other, as
 * between the two E3h/E4h of a move) had nothing drawn in it */
static void darea_mark(void) {
    if (!da_stamp || da_x1 < da_x0 || da_y1 < da_y0) return;
    vrect_mark(da_x0, da_y0, da_x1 - da_x0 + 1, da_y1 - da_y0 + 1, da_stamp);
    vrect_spoil(da_x0, da_y0, da_x1 - da_x0 + 1, da_y1 - da_y0 + 1);
}

static int darea_hits(int32_t x, int32_t y, int32_t w, int32_t h) {
    if (da_x1 < da_x0 || da_y1 < da_y0) return 0;   /* nothing can be drawn */
    if (da_x1 - da_x0 >= 1023 || da_y1 - da_y0 >= 511) return 1;
    int32_t ax0 = da_x0 & 1023, ay0 = da_y0 & 511;
    int32_t ax1 = ax0 + (da_x1 - da_x0), ay1 = ay0 + (da_y1 - da_y0);
    for (int dx = -1024; dx <= 1024; dx += 1024)          /* (wrapped copies of the read rectangle) */
        for (int dy = -512; dy <= 512; dy += 512) {
            int32_t rx0 = (x & 1023) + dx, ry0 = (y & 511) + dy;
            if (rx0 <= ax1 && rx0 + w - 1 >= ax0 && ry0 <= ay1 && ry0 + h - 1 >= ay0) return 1;
        }
    return 0;
}

static int pm_cmd_len(uint32_t op) {       /* gpu.c's gp0_cmd_len */
    switch (op >> 5) {
    case 0: return op == 0x02 ? 3 : 1;
    case 1: {
        int nv = (op & 0x08) ? 4 : 3;
        int len = 1 + nv * ((op & 0x04) ? 2 : 1);
        if (op & 0x10) len += nv - 1;
        return len;
    }
    case 2: return (op & 0x10) ? 4 : 3;
    case 3: {
        int len = 2;
        if (op & 0x04) len++;
        if (((op >> 3) & 3u) == 0) len++;
        return len;
    }
    case 4: return 4;
    case 5: case 6: return 3;
    default: return 1;
    }
}

static void a0_done(void) {               /* an image load is all in (or cut short) */
    vrect_mark(a0_x, a0_y, a0_w, a0_h, p64(g_w_pos + 1));
    if (g_texpack3d || g_texdump3d || !g_shadow) vrect_spoil(a0_x, a0_y, a0_w, a0_h);   /* (gpu.c restores 3D packs' pixels) */
    else if (g_artfix) gpu_art_fix_buf(g_shadow, a0_x, a0_y, a0_w, a0_h);
}

static inline void a0_pixel(uint16_t v) {
    if (pm_state != 1) return;             /* (the rectangle ended within this word) */
    if (g_shadow) {
        uint16_t *dp = &g_shadow[((uint32_t)(a0_cy & 511) << 10) | (uint32_t)(a0_cx & 1023)];
        if (!(*dp & pm_mcheck)) *dp = (uint16_t)(v | pm_mset);
    }
    if (++a0_cx == a0_x + a0_w) {
        a0_cx = a0_x;
        if (++a0_cy == a0_y + a0_h) {
            pm_state = 0;
            a0_done();
        }
    }
}

static inline void pm_reset(void) {
    if (pm_state == 1) a0_done();          /* an image load cut short */
    pm_state = 0; pm_cnt = 0; pm_plc = 0;
}

/* PERF18: the words inside a command (past its first) only count, and keep the first four: the
 * producer's loops take them here without the call (pm_word stayed out of line, 3.8% of core 0's
 * samples in Azahar) -- the same state as pm_word leaves */
static inline __attribute__((always_inline)) int pm_word_mid(uint32_t w) {
    if (pm_state != 0 || pm_cnt == 0 || pm_cnt + 1 >= pm_need) return 0;
    if (pm_cnt < 4) pm_c[pm_cnt] = w;
    pm_cnt++;
    return 1;
}

static inline void pm_word(uint32_t w) {
    if (pm_state == 1) {                   /* two pixels a word, as gpu.c's vram_write_word */
        a0_pixel((uint16_t)w);
        a0_pixel((uint16_t)(w >> 16));
        return;
    }
    if (pm_state == 2) {
        if (pm_plc == 0 && (w & 0xF000F000u) == 0x50005000u) { pm_state = 0; return; }
        da_stamp = p64(g_w_pos + 1);       /* a further segment of the line is drawn */
        if (++pm_plc >= (((pm_op >> 4) & 1u) ? 2u : 1u)) pm_plc = 0;
        return;
    }
    if (pm_cnt == 0) {
        pm_op = w >> 24;
        pm_need = (uint32_t)pm_cmd_len(pm_op);
        if (w >> 29 == 6) sh_read = true;  /* GP0 C0h..DFh: a VRAM read starts -- status reads
                                            * must ask the real GPU until it is done */
    }
    if (pm_cnt < 4) pm_c[pm_cnt] = w;
    if (++pm_cnt < pm_need) return;
    pm_cnt = 0;
    uint32_t g = pm_op >> 5;
    if (g >= 1 && g <= 3) {                /* drawing: within the drawing area */
        da_stamp = p64(g_w_pos + 1);
        if (g == 2 && (pm_op & 0x08)) {    /* a polyline: its vertices follow */
            pm_state = 2;
            pm_plc = 0;
        }
    } else if (g == 5) {                   /* A0h: w*h pixels follow, two a word */
        uint32_t ww = pm_c[2] & 0x3FFu, hh = (pm_c[2] >> 16) & 0x1FFu;
        if (!ww) ww = 0x400;
        if (!hh) hh = 0x200;
        a0_x = (int32_t)(pm_c[1] & 0x3FFu); a0_y = (int32_t)((pm_c[1] >> 16) & 0x3FFu);
        a0_w = (int32_t)ww; a0_h = (int32_t)hh;
        a0_cx = a0_x; a0_cy = a0_y;
        pm_state = 1;
    } else if (g == 4) {                   /* 80h: a copy, to the rectangle at word 2 */
        uint32_t ww = pm_c[3] & 0x3FFu, hh = (pm_c[3] >> 16) & 0x1FFu;
        if (!ww) ww = 0x400;
        if (!hh) hh = 0x200;
        vrect_mark((int32_t)(pm_c[2] & 0x3FFu), (int32_t)((pm_c[2] >> 16) & 0x3FFu), (int32_t)ww, (int32_t)hh, p64(g_w_pos + 1));
        vrect_spoil((int32_t)(pm_c[2] & 0x3FFu), (int32_t)((pm_c[2] >> 16) & 0x3FFu), (int32_t)ww, (int32_t)hh);
    } else if (pm_op == 0x02) {            /* a fill (16-pixel steps across) */
        int32_t fx = (int32_t)(pm_c[1] & 0x3F0u), fy = (int32_t)((pm_c[1] >> 16) & 0x3FFu);
        int32_t fw = (int32_t)(((pm_c[2] & 0x3FFu) + 0xFu) & ~0xFu), fh = (int32_t)((pm_c[2] >> 16) & 0x1FFu);
        if (fw > 0 && fh > 0) {            /* (gpu.c's cmd_fill: these rows and columns) */
            vrect_mark(fx, fy, fw, fh, p64(g_w_pos + 1));
            vrect_spoil(fx, fy, fw, fh);
        }
    } else if (pm_op == 0xE6) {            /* the mask bits */
        pm_mset = (w & 1u) ? 0x8000u : 0u;
        pm_mcheck = (w & 2u) ? 0x8000u : 0u;
    } else if (pm_op == 0xE3 || pm_op == 0xE4) {   /* the drawing area moves */
        darea_mark();
        if (pm_op == 0xE3) { da_x0 = (int32_t)(w & 0x3FFu); da_y0 = (int32_t)((w >> 10) & 0x3FFu); }
        else { da_x1 = (int32_t)(w & 0x3FFu); da_y1 = (int32_t)((w >> 10) & 0x3FFu); }
    }
}

/* thread-local: the worker reads and writes the VRAM itself (record_rect captures the menu's
 * wallpaper from it) -- it must not wait for itself; the producer (the game's core, the only
 * thread that pushes) is the one that may publish -- a drain from the ui painter (core 2) only
 * waits for what is published, never touches the producer's side of the ring. */
static __thread int g_gpuw_worker;
static __thread int g_gpuw_producer;

static inline uint32_t ld(const volatile uint32_t *p) { uint32_t v = *p; __dmb(); return v; }
static inline void st(volatile uint32_t *p, uint32_t v) { __dmb(); *p = v; }

/* PERF16: the worker wakes only when asleep. LightEvent_Signal enters the kernel whenever the event
 * is clear -- also while the worker is busy, once it has taken a wake -- and the game's core paid
 * that call at most publishes. Now the worker says when it goes to sleep (g_wsleep, set before its
 * last look at g_w_pub; the producer looks at it after publishing, barriers between, so one of the
 * two sees the other), and the producer signals only then. Before sleeping, the worker watches the
 * ring for a short while (hmbtn.ini [3ds] gpuwspin=, loops; 0: off): commands that come in bursts
 * are taken without a sleep and a wake. PERF17: 2000 by default -- on the console (core 2 is free)
 * it took the wait at the frame boundary (w1) from 1.54 to 1.07 ms and gave ~0.9 fps in area 29
 * (logs-perf16/perf16spin-*); in Azahar it costs, since there the cores share the PC's threads.
 * The Old 3DS has no worker, so no spin. */
static volatile uint32_t g_wsleep;
uint32_t g_3ds_gpuw_wakes;                 /* the producer's wakes (diag) */
int g_3ds_gpuw_spin = 2000;

/* ------------------------------------------------------------------ the producer (the game's core) */

/* closes an open GP0 packet (its header goes in at its first slot) and publishes what is written */
static void publish(void) {
    if (g_w_open) {
        g_ring[g_w_hdr & MASK] = T_GP0 << 24 | (g_w_pos - g_w_hdr - 1);
        g_w_open = false;
    }
    if (ld(&g_w_pub) == g_w_pos) return;
    st(&g_w_pub, g_w_pos);
    __dmb();
    if (g_wsleep) {
        g_3ds_gpuw_wakes++;
        LightEvent_Signal(&g_wake);
    }
}

static void reserve(uint32_t n) {
    while (g_w_pos + n - ld(&g_r_pos) > RING) {
        if (g_3ds_closing) return;
        if (ld(&g_w_pub) != g_w_pos) publish();
        LightEvent_WaitTimeout(&g_prog, 1000000);
    }
}

static void scene_check(void);
static void push_cmd(uint32_t type, uint32_t v) {
    if (type == T_GP1 || type == T_VBLANK) scene_check();
    publish();
    reserve(2);
    g_ring[g_w_pos++ & MASK] = type << 24 | 1;
    g_ring[g_w_pos++ & MASK] = v;
    publish();
}

/* PERF10: a command of n words of its own (the frame records' camera / player, the smoothing
 * scan): the open GP0 packet is closed first, so it goes in order with the words around it */
static void push_block(uint32_t type, const uint32_t *v, uint32_t n) {
    publish();
    reserve(n + 1);
    g_ring[g_w_pos++ & MASK] = type << 24 | n;
    for (uint32_t i = 0; i < n; i++) g_ring[g_w_pos++ & MASK] = v[i];
}

static void push_rec(void) {
    uint32_t v[64];
    uint32_t n = gpu_rec_snap(v);
    g_gpu_rec_dirty = 0;
    push_block(T_REC, v, n);
}

/* PERF10: the 3D-scene state the GPU asks for (platform_3d_scene, for the widescreen sprites) is
 * the game's: queued when it changes, so the worker sees it as it was when the words were queued */
static void scene_check(void) {
    int sc = platform_3d_scene_now();
    if (sc != g_scene_q) {
        uint32_t v = (uint32_t)sc;
        g_scene_q = sc;
        push_block(T_SCENE, &v, 1);
    }
}

void gpuw_list_begin(void) { scene_check(); }   /* dma.c: a list is walked (no GTE work within it) */

/* gpu.c's gpu_menu_begin(320): the title screen's tiles go to the bottom screen from here on */
void gpuw_title(void) {
    push_cmd(T_TITLE, 0);
}

/* one GP0 word with its RAM address (the walk's words carry it; direct writes carry ~0) */
static void push_gp0(uint32_t w, uint32_t addr) {
    if (g_gpu_rec_dirty) push_rec();       /* PERF10: the camera / player as they are now, before these words */
    if (!pm_word_mid(w)) pm_word(w);       /* PERF11: a VRAM read starts (sh_read) only at a command */
    if (g_w_open && g_w_pos - g_w_hdr - 1 >= MAX_PACKET) publish();
    if (!g_w_open) {
        reserve(MAX_PACKET + 2);
        g_w_hdr = g_w_pos++;
        g_w_open = true;
    }
    uint32_t at = g_w_pos & MASK;
    g_ring[at] = w;
    g_ring_a[at] = addr;
    gpu_pgxp_copy(addr, g_ring_pw + (size_t)at * g_pw_sz);
    g_w_pos++;
}

void gpuw_push_gp0(uint32_t w, uint32_t addr) {
    if (!g_gpuw_on) {                      /* never started (Old 3DS, gputhread=0): today's path */
        g_gp0_addr = addr;
        __real_gpu_write_gp0(w);
        return;
    }
    push_gp0(w, addr);
    if (g_w_pos - g_w_hdr - 1 >= MAX_PACKET) publish();   /* a full packet goes at once */
}

/* PERF15: a whole packet of the DMA list (dma.c's walk), cnt words from RAM at a0: the same words,
 * framing, ring packets and PGXP copies as cnt gpuw_push_gp0 calls, with the per-word overhead
 * (the calls, the record check, a word's load through memcpy) taken once */
extern uint16_t gpu_pgxp_wmask[256];     /* gpu.c: per GP0 op, the command's words whose PGXP word is read */
void gpu_pgxp_wmask_init(void);
static uint8_t cmd_len_tab[256];         /* PERF19: a drawing command's words (0: a polyline, or no drawing) */
const void *gpu_pgxp_base(void);         /* gpu.c: its PGXP words, PW_SZ bytes each */
#define PW_SZ 24u                          /* gpu.c's sizeof(PgxpWord) (checked against g_pw_sz at the start) */
void gpuw_push_packet(const uint8_t *ram, uint32_t a0, uint32_t cnt) {
    if (!g_gpuw_on) {
        for (uint32_t k = 0; k < cnt; k++) {
            uint32_t a = (a0 + k * 4) & 0x1FFFFCu, w;
            memcpy(&w, ram + a, 4);
            g_gp0_addr = a;
            __real_gpu_write_gp0(w);
        }
        return;
    }
    if (g_pw_sz != PW_SZ) {                /* (a PGXP word of another size: word by word) */
        for (uint32_t k = 0; k < cnt; k++) {
            uint32_t a = (a0 + k * 4) & 0x1FFFFCu, w;
            memcpy(&w, ram + a, 4);
            gpuw_push_gp0(w, a);
        }
        return;
    }
    if (g_gpu_rec_dirty) push_rec();       /* (nothing within the packet sets it again) */
    const uint8_t *pw_base = gpu_pgxp_base();
    const int whole = (a0 & 0x1FFFFCu) + cnt * 4u <= 0x200000u;   /* (it doesn't wrap around RAM's end) */
    for (uint32_t k = 0; k < cnt; ) {
        uint32_t a = (a0 + k * 4) & 0x1FFFFCu, w;
        /* PERF19: a drawing command all in the packet (nearly every one is) goes in one step: its
         * words and addresses, and the PGXP words of its corners only (gpu_pgxp_wmask: nothing
         * reads the others'); the framing and the drawing area's stamp as pm_word leaves them */
        if (whole && pm_state == 0 && pm_cnt == 0) {
            const uint32_t *src = (const uint32_t *)(const void *)(ram + a);
            const uint32_t op = src[0] >> 24, len = cmd_len_tab[op];
            if (len && k + len <= cnt) {
                if (g_w_open && g_w_pos - g_w_hdr - 1 + len > MAX_PACKET) publish();
                if (!g_w_open) {
                    reserve(MAX_PACKET + 2);
                    g_w_hdr = g_w_pos++;
                    g_w_open = true;
                }
                const uint32_t at = g_w_pos & MASK;
                if (at + len <= RING) {
                    uint32_t *const rw = g_ring + at, *const ra = g_ring_a + at;
                    uint32_t i = 0;
                    do {
                        rw[i] = src[i];
                        ra[i] = a + i * 4;
                    } while (++i < len);
                    const uint32_t *ps = (const uint32_t *)(const void *)(pw_base + (size_t)(a >> 2) * PW_SZ);
                    uint32_t *pd = (uint32_t *)(void *)(g_ring_pw + (size_t)at * PW_SZ);
                    for (uint32_t m = gpu_pgxp_wmask[op]; m; m >>= 1, ps += PW_SZ / 4, pd += PW_SZ / 4)
                        if (m & 1u) memcpy(pd, ps, PW_SZ);
                    g_w_pos += len;
                    pm_op = op;
                    pm_need = len;
                    da_stamp = p64(g_w_pos);
                    k += len;
                    if (g_w_pos - g_w_hdr - 1 >= MAX_PACKET) publish();
                    continue;
                }
            }
        }
        memcpy(&w, ram + a, 4);
        if (!pm_word_mid(w)) pm_word(w);
        if (g_w_open && g_w_pos - g_w_hdr - 1 >= MAX_PACKET) publish();
        if (!g_w_open) {
            reserve(MAX_PACKET + 2);
            g_w_hdr = g_w_pos++;
            g_w_open = true;
        }
        uint32_t at = g_w_pos & MASK;
        g_ring[at] = w;
        g_ring_a[at] = a;
        memcpy(g_ring_pw + (size_t)at * PW_SZ, pw_base + (size_t)(a >> 2) * PW_SZ, PW_SZ);   /* (gpu_pgxp_copy) */
        g_w_pos++;
        k++;
        if (g_w_pos - g_w_hdr - 1 >= MAX_PACKET) publish();
    }
}

/* ------------------------------------------------------------------ the worker */

static void gpuw_main(void *arg) {
    (void)arg;
    g_gpuw_worker = 1;
    uint32_t pos = 0;
    for (;;) {
        /* PERF3 diag: how long the worker sits with an empty ring (waiting for the game to
         * publish) -- large means the commands arrive late/bunched; small means it is busy */
        if (pos == ld(&g_w_pub)) {
            u64 t_idle = svcGetSystemTick();
            for (int s = g_3ds_gpuw_spin; s > 0 && pos == ld(&g_w_pub); s--) {}   /* PERF16 */
            while (pos == ld(&g_w_pub)) {
                g_wsleep = 1;
                __dmb();
                if (pos != ld(&g_w_pub)) {
                    g_wsleep = 0;
                    break;
                }
                LightEvent_Wait(&g_wake);
                g_wsleep = 0;
                __dmb();
                if (g_3ds_closing) return;     /* (the end: it leaves where it sleeps) */
            }
            g_3ds_gpuw_wblk += svcGetSystemTick() - t_idle;
        }
        uint32_t hdr = g_ring[pos & MASK], type = hdr >> 24, n = hdr & 0xFFFFFFu;
        uint32_t len = 2;
        u64 t0 = svcGetSystemTick();
        switch (type) {
        case T_GP0: {
            /* PERF17: the packet's words in one call (gpu.c's gp0_in inlined in its loop), in up to
             * two runs where the packet wraps around the ring's end -- the same words, addresses and
             * PGXP words, in order, as a call a word */
            uint32_t at = (pos + 1) & MASK, run = RING - at;
            if (run > n) run = n;
            gpu_write_gp0_run(g_ring + at, g_ring_a + at, g_ring_pw + (size_t)at * g_pw_sz, g_pw_sz, run);
            if (run < n) gpu_write_gp0_run(g_ring, g_ring_a, g_ring_pw, g_pw_sz, n - run);
            len = 1 + n;
            break;
        }
        case T_GP1:
            __real_gpu_write_gp1(g_ring[(pos + 1) & MASK]);
            break;
        case T_VBLANK:
            __real_gpu_vblank();
            break;
        case T_REC: {
            uint32_t v[64];
            for (uint32_t i = 0; i < n && i < 64; i++) v[i] = g_ring[(pos + 1 + i) & MASK];
            gpu_rec_apply(v);
            len = 1 + n;
            break;
        }
        case T_SMOOTH:
            gpu_smooth_use((int)g_ring[(pos + 1) & MASK]);
            break;
        case T_SCENE:
            g_gpuw_scene = (int)g_ring[(pos + 1) & MASK];
            break;
        case T_TITLE:
            g_3ds_title_ttl = 6;
            break;
        case T_VNOTE:
            gpu_vram_note();
            break;
        case T_FRAME: {
            uint32_t v[16];
            for (uint32_t i = 0; i < n && i < 16; i++) v[i] = g_ring[(pos + 1 + i) & MASK];
            platform_frame_present(v);
            len = 1 + n;
            __dmb();
            g_frames_done++;
            break;
        }
        case T_QUIT:
            g_3ds_gpuw_ticks += svcGetSystemTick() - t0;
            return;
        }
        g_3ds_gpuw_ticks += svcGetSystemTick() - t0;
        pos += len;
        st(&g_r_pos, pos);
        LightEvent_Signal(&g_prog);
    }
}

/* ------------------------------------------------------------------ the waiting side */

/* PERF3 diag: attribute each wait to the call that made it (frame report): 1=frame boundary,
 * 2=gpu_read_status (DrawSync/timer), 3=gpu_read_data/gpu_dma_read (readback), 4=gpu_vram.
 * The tag is per-thread (the worker tags its own gpu_vram calls; the game's core and the ui
 * painter tag theirs), so a drain is never attributed to another thread's call. */
uint64_t g_3ds_gpuw_w[5];
__thread int g_gpuw_wsrc;

static void gpuw_wait(void) {
    if (!g_gpuw_on || g_gpuw_worker) return;
    if (ld(&g_r_pos) == g_w_pos) return;
    /* PERF3 diag: the backlog (words) the frame-boundary drain found -- how far behind the worker
     * is when the game hands the frame over (g_w_pos is the producer's, valid on this thread) */
    if (g_gpuw_wsrc == 1) g_3ds_gpuw_bl += g_w_pos - ld(&g_r_pos);
    u64 t0 = svcGetSystemTick();
    g_3ds_gpuw_syncs++;
    while (ld(&g_r_pos) != g_w_pos && !g_3ds_closing) LightEvent_WaitTimeout(&g_prog, 1000000);
    u64 d = svcGetSystemTick() - t0;
    g_3ds_gpuw_wait_ticks += d;
    if (g_gpuw_wsrc >= 0 && g_gpuw_wsrc < 5) g_3ds_gpuw_w[g_gpuw_wsrc] += d;
}

void gpuw_drain(void) {
    if (!g_gpuw_on) return;
    if (g_gpuw_producer) publish();   /* the producer closes its open packet and publishes it */
    gpuw_wait();
}

/* a state was loaded: its GPU takes commands afresh (PERF11's framing, in step with it) */
void gpuw_stream_reset(void) {
    pm_reset();
    uint64_t s = p64(g_w_pos);
    vrect_mark(0, 0, 1024, 512, s);        /* (all of it drained already: harmless) */
    vrect_spoil(0, 0, 1024, 512);          /* the loaded state's VRAM: read back afresh */
    da_x0 = da_y0 = 0; da_x1 = 1023; da_y1 = 511;
}

/* PERF11: a read of VRAM's rectangle (x, y, w, h) on the game's core: gpu_vram's effect on the
 * GPU's state goes in turn (T_VNOTE), and the read waits only until no queued command that may
 * write in the rectangle is left */
static void vrect_wait(uint32_t back);
static int vrect_ok(int32_t x, int32_t y, int32_t w, int32_t h) {
    int cx, nx, cy, ny;
    vrect_cells(x, y, w, h, &cx, &nx, &cy, &ny);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++)
            if (!vok[(cy + j) & 31][(cx + i) & 15]) return 0;
    return 1;
}

static void vrect_take(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t *vram) {   /* read back */
    int cx, nx, cy, ny;
    vrect_cells(x, y, w, h, &cx, &nx, &cy, &ny);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++) {
            int r = (cy + j) & 31, c = (cx + i) & 15;
            if (vok[r][c]) continue;
            if (da_stamp && darea_hits(c * 64, r * 16, 64, 16)) continue;   /* drawn in: not kept */
            for (int k = 0; k < 16; k++)
                memcpy(&g_shadow[(uint32_t)(r * 16 + k) << 10 | (uint32_t)(c * 64)],
                       &vram[(uint32_t)(r * 16 + k) << 10 | (uint32_t)(c * 64)], 64 * 2);
            vok[r][c] = 1;
        }
}

const uint16_t *gpuw_vram_rect(int x, int y, int w, int h, const uint16_t *vram) {
    if (!g_gpuw_on || g_gpuw_worker) return vram;
    push_cmd(T_VNOTE, 0);
    if (g_shadow && !(da_stamp && darea_hits(x, y, w, h)) && vrect_ok(x, y, w, h))
        return g_shadow;                   /* only image loads since: as they will leave it */
    uint64_t need = vrect_max(x, y, w, h);
    if (darea_hits(x, y, w, h) && da_stamp > need) need = da_stamp;
    uint64_t wp = p64(g_w_pos);
    if (need > wp) need = wp;
    if (wp - need < RING) {                 /* (older: nothing of it is still queued) */
        uint32_t back = (uint32_t)(wp - need);   /* how far behind the producer the worker may be */
        if (g_w_pos - ld(&g_r_pos) > back) vrect_wait(back);
    }
    if (!g_shadow) return vram;
    vrect_take(x, y, w, h, vram);
    return vrect_ok(x, y, w, h) ? g_shadow : vram;
}

static void vrect_wait(uint32_t back) {
    publish();
    u64 t0 = svcGetSystemTick();
    g_3ds_gpuw_syncs++;
    while (g_w_pos - ld(&g_r_pos) > back && !g_3ds_closing) LightEvent_WaitTimeout(&g_prog, 1000000);
    u64 d = svcGetSystemTick() - t0;
    g_3ds_gpuw_wait_ticks += d;
    g_3ds_gpuw_w[4] += d;
}

/* ------------------------------------------------------------------ the frame pipeline (PERF10) */

int gpuw_pipe(void) { return g_gpuw_on && g_3ds_gpu_pipe; }
int gpuw_in_worker(void) { return g_gpuw_worker; }

/* the frame boundary, at its top: what the game queued goes out (the worker works on it while the
 * game goes on) */
void gpuw_publish(void) {
    if (g_gpuw_on && g_gpuw_producer) publish();
}

/* waits until the worker has shown every frame queued before (the game reads what the last frame
 * shown left: its draw count, for the black-frame test) -- the worker is at most one frame behind */
void gpuw_frames_wait(void) {
    if (!g_gpuw_on) return;
    if (ld(&g_frames_done) == g_frames_queued) return;
    publish();
    u64 t0 = svcGetSystemTick();
    g_3ds_gpuw_syncs++;
    while (ld(&g_frames_done) != g_frames_queued && !g_3ds_closing) LightEvent_WaitTimeout(&g_prog, 1000000);
    u64 d = svcGetSystemTick() - t0;
    g_3ds_gpuw_wait_ticks += d;
    g_3ds_gpuw_w[1] += d;
}

/* the frame to show, as the game's core decided it (platform_frame): the worker shows it */
void gpuw_frame(const uint32_t *v, uint32_t n) {
    push_block(T_FRAME, v, n);
    g_frames_queued++;
    publish();
}

/* sleep / the HOME menu: nothing may be drawing while the app is suspended (not on the HOME menu's
 * "close": the app is suspended then, the GPU is not ours and a wait for it never ends; it was
 * already drained when the app was suspended) */
static aptHookCookie g_apt_cookie;
static bool g_apt_hooked;
static void apt_hook(APT_HookType h, void *p) {
    (void)p;
    if (h == APTHOOK_ONSUSPEND || h == APTHOOK_ONSLEEP) {
        gpuw_drain();
        c3d_sync();
    }
}

/* ------------------------------------------------------------------ start / stop / reset */

void gpuw_apply(void) {
    bool new_3ds = false;
    APT_CheckNew3DS(&new_3ds);
    if (!g_3ds_gpu_thread || !new_3ds) {   /* the Old 3DS has no free core: today's behaviour */
        gpuw_stop();
        return;
    }
    if (g_thr) return;
    g_gpuw_producer = 1;   /* gpuw_apply runs on the game's core (platform_init / the restart) */
    LightEvent_Init(&g_wake, RESET_ONESHOT);
    LightEvent_Init(&g_prog, RESET_ONESHOT);
    /* core 2 (the New 3DS's free core). The priority must be >= 0x18 (24, the kernel's
     * ThreadPrioUserlandMax -- a userland thread may not run above it, or the creation is
     * rejected; the Old 3DS never gets here -- no free core). It is set above the presentation
     * thread's (rt_main runs at the main thread's priority - 1, ~0x2F): the worker finishes the
     * frame's GPU before the game's boundary drain needs it, instead of trading time slices with
     * rt at an equal priority (which left the game waiting -- w1 in the frame report). */
    if (!g_shadow) g_shadow = malloc(1024 * 512 * 2);   /* PERF11 (no memory: reads wait, as before) */
    memset(vok, 0, sizeof vok);
    g_pw_sz = gpu_pgxp_word_size();
    gpu_pgxp_wmask_init();
    for (uint32_t op = 0x20; op < 0x80; op++)
        cmd_len_tab[op] = (op >> 5) == 2 && (op & 0x08) ? 0 : (uint8_t)pm_cmd_len(op);
    if (!g_ring_pw) g_ring_pw = malloc((size_t)RING * g_pw_sz);
    if (!g_ring_pw) {
        LOGW("gpuw: no memory for the ring's PGXP words, the GPU stays on the game's core");
        return;
    }
    g_thr = threadCreate(gpuw_main, NULL, 128 * 1024, 0x20, 2, false);
    if (g_thr) {
        g_gpu_rec_dirty = 1;               /* PERF10: the worker starts with the game's side as it is */
        g_scene_q = -1;
        g_frames_done = g_frames_queued = 0;
        g_gpuw_on = 1;
        if (!g_apt_hooked) { aptHook(&g_apt_cookie, apt_hook, NULL); g_apt_hooked = true; }
        LOGI("gpuw: the PS1 GPU runs on a thread of core 2 (gputhread=1)");
    } else {
        LOGW("gpuw: no thread on core 2, the GPU stays on the game's core");
    }
}

void gpuw_wake_for_close(void) {
    if (!g_thr) return;
    LightEvent_Signal(&g_wake);
    LightEvent_Signal(&g_prog);
}

void gpuw_stop(void) {
    if (!g_thr) return;
    if (g_3ds_closing) gpuw_wake_for_close();
    else if (g_gpuw_on) {
        gpuw_drain();
        push_cmd(T_QUIT, 0);
    }
    threadJoin(g_thr, U64_MAX);
    threadFree(g_thr);
    g_thr = NULL;
    g_gpuw_on = 0;
    g_w_pos = g_w_pub = g_r_pos = g_w_hdr = 0;
    g_w_open = false;
    g_frames_done = g_frames_queued = 0;
    sm_last = -1; sm_held[0] = sm_held[1] = false;
}

/* restart: no command of the old run may reach the fresh state (gpu_init/spu_init memset it).
 * The positions stay monotonic (the ring's arithmetic is modular); only the open packet and
 * the counters are reset. */
void gpuw_reset(void) {
    if (!g_thr) return;
    gpuw_drain();
    g_w_open = false;
    g_3ds_gpuw_syncs = 0;
    g_scene_q = -1;
    sm_last = -1; sm_held[0] = sm_held[1] = false;
    memset(vok, 0, sizeof vok);            /* PERF11: the fresh VRAM is read back afresh */
    sh_mode = sh_dir = sh_field = 0; sh_off = 1; sh_read = false;   /* the fresh state's display */
    pm_reset();
}

/* ------------------------------------------------------------------ the wraps (--wrap in the Makefile) */

void __wrap_gpu_write_gp0(uint32_t w) {
    if (!g_gpuw_on) {
        __real_gpu_write_gp0(w);
        return;
    }
    /* direct writes (io_write 0x1F801810, marks/friends/sprites uploads, block DMA) carry no
     * RAM address -- the walk's words go through gpuw_push_gp0 from dma.c instead. No publish
     * here: the packet goes out when it is full, or at the next drain/push_cmd. */
    scene_check();
    push_gp0(w, 0xFFFFFFFFu);
}

void __wrap_gpu_write_gp1(uint32_t v) {
    if (!g_gpuw_on) {
        __real_gpu_write_gp1(v);
        return;
    }
    switch ((v >> 24) & 0x3Fu) {           /* keep the GPUSTAT shadow in step with the display */
    case 0x00: sh_mode = sh_dir = sh_field = 0; sh_off = 1; pm_reset(); break;   /* soft reset */
    case 0x01: pm_reset(); break;                                    /* the command buffer reset */
    case 0x03: sh_off = v & 1u; break;                               /* display off */
    case 0x04: sh_dir = v & 3u; break;                               /* DMA direction */
    case 0x08: sh_mode = v & 0xFFu; if (!(sh_mode & 0x20u)) sh_field = 0; break;
    default: break;
    }
    push_cmd(T_GP1, v);
}

void __wrap_gpu_vblank(void) {
    gpu_build_vblank();                    /* PERF10: the game's side counts it as it is queued */
    if (!g_gpuw_on) {
        __real_gpu_vblank();
        return;
    }
    sh_field = (sh_mode & 0x20u) ? (sh_field ^ 1u) : 0u;   /* the field advances with the vblank */
    push_cmd(T_VBLANK, 0);
}

/* a block transfer (dma.c channel 2, not a list): --wrap does not redirect gpu.c's own call
 * from gpu_dma_write to gpu_write_gp0, so this one is wrapped too -- its words go through the
 * ring like the walk's (they carry no RAM address) */
void __wrap_gpu_dma_write(const uint32_t *src, int words) {
    if (!g_gpuw_on) {
        __real_gpu_dma_write(src, words);
        return;
    }
    scene_check();
    for (int i = 0; i < words; i++) push_gp0(src[i], 0xFFFFFFFFu);
    publish();
}

/* GPUSTAT: answered from the shadow, without draining -- the game's DrawSync / H-black timer run
 * at full speed while the worker draws (draining here was the regression: w2 in the frame
 * report). The one exception is a VRAM read in flight (sh_read): that read's status must be the
 * real one, so it syncs and reads the real GPUSTAT until the read is done (bit 27 clear). */
uint32_t __wrap_gpu_read_status(void) {
    if (!g_gpuw_on) return __real_gpu_read_status();
    if (sh_read) {
        g_gpuw_wsrc = 2;
        gpuw_drain();
        g_gpuw_wsrc = 0;
        uint32_t s = __real_gpu_read_status();
        if (!(s & (1u << 27))) sh_read = false;
        return s;
    }
    bool interlaced = (sh_mode & 0x20u) != 0;
    uint32_t s = (1u << 26) | (1u << 28) | (sh_dir << 29) | (sh_off << 23);
    s |= ((sh_mode >> 6) & 1u) << 16 | (sh_mode & 0x3Fu) << 17;
    if (!interlaced || !sh_field) s |= 1u << 13;
    if (sh_dir == 1u || sh_dir == 2u) s |= 1u << 25;
    if (interlaced && sh_field) s |= 1u << 31;
    return s;
}

uint32_t __wrap_gpu_read_data(void) {
    g_gpuw_wsrc = 3;
    gpuw_drain();
    g_gpuw_wsrc = 0;
    return __real_gpu_read_data();
}

void __wrap_gpu_dma_read(uint32_t *dst, int words) {
    g_gpuw_wsrc = 3;
    gpuw_drain();
    g_gpuw_wsrc = 0;
    __real_gpu_dma_read(dst, words);
}

/* PERF10: the smoothing scan of a list (dma.c) reads its packets and the PGXP words, as the walk
 * does, and fills the table its polygons look up: with the worker it runs here, on the game's core
 * as the list is queued (the same moment as without the worker), into one of two tables, and the
 * worker takes that table up at the list (T_SMOOTH). A table is filled again only once the worker
 * has gone past the list that came after it. */
void gpuw_smooth_scan(uint32_t addr, uint32_t h, int32_t ofx, int32_t ofy) {
    if (!g_gpuw_on) {
        gpu_smooth_scan(addr, g_ram, h, ofx, ofy);
        return;
    }
    int t = sm_last == 0 ? 1 : 0;
    if (sm_held[t] && (int32_t)(ld(&g_r_pos) - sm_rel[t]) < 0) {
        publish();
        while ((int32_t)(ld(&g_r_pos) - sm_rel[t]) < 0 && !g_3ds_closing) LightEvent_WaitTimeout(&g_prog, 1000000);
    }
    if (!gpu_smooth_scan_into(t, addr, g_ram, h, ofx, ofy)) {   /* no memory: the one table, in step */
        gpuw_drain();
        gpu_smooth_scan_into(0, addr, g_ram, h, ofx, ofy);
        t = 0;
    }
    if (g_gpu_rec_dirty) push_rec();
    uint32_t v[1] = { (uint32_t)t };
    push_block(T_SMOOTH, v, 1);
    if (sm_last >= 0 && sm_last != t) {
        sm_rel[sm_last] = g_w_pos;         /* the worker leaves it at this list's start */
        sm_held[sm_last] = true;
    }
    sm_last = t;
}

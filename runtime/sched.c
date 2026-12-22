/* Cycle-based event scheduler, interrupt controller, root counters (timers) and video timing.
 *
 * Time is measured in CPU cycles (33.8688 MHz).  Recompiled code adds one cycle per executed
 * instruction and calls events_run() whenever c->cycles reaches c->next_event (checked at
 * function entries and loop back-edges).  NTSC video timing: 263 lines of 3413 GPU clocks,
 * GPU clock = CPU clock * 11/7  ->  ~59.29 Hz frame rate (non-interlaced).
 */
#include "psx.h"
#include "gpu.h"
#include "spu.h"
#ifdef __3DS__
#include <3ds.h>
#include <setjmp.h>
extern jmp_buf g_3ds_restart_jb;
extern volatile int g_3ds_restart;
extern void platform_shutdown(void);
#ifdef __3DS__
#include "3ds/close_3ds.h"
#endif
uint64_t g_3ds_spu_ticks;
#endif

uint32_t g_istat, g_imask;

static uint64_t ev_time[EV_COUNT];
static uint64_t g_frame;

#define GPU_CLK_PER_LINE 3413u
#define LINES_PER_FRAME  263u
#define VBLANK_LINE      243u        /* first line of vertical blanking */

/* cycle at which scanline `line` (absolute, since boot) begins */
static inline uint64_t line_start(uint64_t line) { return (line * GPU_CLK_PER_LINE * 7u + 10u) / 11u; }
/* absolute scanline index at cycle t */
static inline uint64_t line_at(uint64_t t) { return (t * 11u) / (GPU_CLK_PER_LINE * 7u); }

uint64_t frame_count(void) { return g_frame; }
uint32_t sched_line_in_frame(void) { return (uint32_t)(line_at(g_cpu.cycles) % LINES_PER_FRAME); }

/* ------------------------------------------------------------------------- IRQ */
void irq_raise(int n) {
    g_istat |= 1u << n;
    g_cpu.next_event = 0;
}
void irq_write_stat(uint32_t v) {
    if ((g_istat & 0x80) && !(v & 0x80)) LOGT("I_STAT bit7 acked by func %08X (exc=%d)", g_cpu.cur_func, g_in_exception);
    g_istat &= v & 0x7FF;
}
void irq_write_mask(uint32_t v) { g_imask = v & 0x7FF; g_cpu.next_event = 0; }
void irq_check(CPU *c) {
    if (g_in_exception || g_view2_run || g_machine_probe) return;
    if ((g_istat & g_imask) && (c->sr & 1) && (c->sr & 0x400))
        bios_exception_irq(c);
}

/* ------------------------------------------------------------------------- scheduler */
void sched_init(void) {
    for (int i = 0; i < EV_COUNT; i++) ev_time[i] = UINT64_MAX;
    g_frame = 0;
    ev_time[EV_VBLANK] = line_start(VBLANK_LINE);
    g_cpu.next_event = 0;
}
void sched_set(int ev, uint64_t when) {
    ev_time[ev] = when;
    if (when < g_cpu.next_event) g_cpu.next_event = when;
}
void sched_cancel(int ev) { ev_time[ev] = UINT64_MAX; }
uint64_t sched_when(int ev) { return ev_time[ev]; }

void sched_update_next(CPU *c) {
    uint64_t n = UINT64_MAX;
    for (int i = 0; i < EV_COUNT; i++) if (ev_time[i] < n) n = ev_time[i];
    /* keep IRQs that are pending-but-masked by SR from spinning: they are re-checked
       when SR/I_MASK change (those force next_event = 0). */
    c->next_event = n;
}

/* ------------------------------------------------------------------------- SPU audio */
static uint64_t spu_cycle;
static int16_t spu_buf[4096 * 2];
/* the second machine's sound (the farmers apart: its effects, spu.c), mixed into the first's a frame
 * later */
#define MIX 16384
static int16_t mix_ring[MIX * 2];
static unsigned mix_rd, mix_wr;

static void mix_put(const int16_t *s, int n) {
    for (int k = 0; k < n; k++) {
        if (mix_wr - mix_rd >= MIX) mix_rd++;      /* the first fell behind: the oldest goes */
        mix_ring[(mix_wr % MIX) * 2] = s[k * 2];
        mix_ring[(mix_wr % MIX) * 2 + 1] = s[k * 2 + 1];
        mix_wr++;
    }
}

static void mix_into(int16_t *s, int n) {
    for (int k = 0; k < n && mix_rd != mix_wr; k++, mix_rd++)
        for (int c = 0; c < 2; c++) {
            int32_t v = s[k * 2 + c] + mix_ring[(mix_rd % MIX) * 2 + c];
            s[k * 2 + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
}

void spu_catch_up(void) {
    if (g_view2_run) return;        /* no sound from the second view's run (p2view.c) */
    uint64_t now = g_cpu.cycles;
    if (now <= spu_cycle) return;
#ifdef __3DS__
    u64 t0_spu = svcGetSystemTick();
    uint64_t n = (now - spu_cycle) / (CYCLES_PER_SAMPLE * 2u);
#else
    uint64_t n = (now - spu_cycle) / CYCLES_PER_SAMPLE;
#endif
    while (n > 0) {
        int chunk = n > 4096 ? 4096 : (int)n;
        spu_run(chunk, spu_buf);
        if (g_spu_effects_only) {
            mix_put(spu_buf, chunk);    /* the second machine: its effects, into the first's sound */
        } else if (g_machine == g_heard) {
            mix_into(spu_buf, chunk);
            platform_audio_push(spu_buf, chunk);
        }
        n -= (uint64_t)chunk;
#ifdef __3DS__
        spu_cycle += (uint64_t)chunk * (CYCLES_PER_SAMPLE * 2u);
#else
        spu_cycle += (uint64_t)chunk * CYCLES_PER_SAMPLE;
#endif
    }
#ifdef __3DS__
    g_3ds_spu_ticks += (uint64_t)(svcGetSystemTick() - t0_spu);
#endif
}

void spu_irq_callback(void) { irq_raise(IRQ_SPU); }

/* ------------------------------------------------------------------------- state */
/* the second view (p2view.c) runs the farm's frame once more and puts everything back: the
 * events and timers, which reading a timer moves on */
typedef struct {
    uint32_t mode;
    uint32_t target;
    uint32_t count;        /* counter value at `base` */
    uint64_t base;         /* cycle of last sync */
    int fired;             /* one-shot mode: IRQ already delivered */
} Timer;
static Timer tm[3];

size_t sched_state_size(void) { return sizeof ev_time + sizeof tm + 2 * sizeof(uint32_t); }
void sched_save_state(void *dst) {
    uint8_t *o = dst;
    memcpy(o, ev_time, sizeof ev_time);
    memcpy(o + sizeof ev_time, tm, sizeof tm);
    memcpy(o + sizeof ev_time + sizeof tm, &g_istat, 4);
    memcpy(o + sizeof ev_time + sizeof tm + 4, &g_imask, 4);
}
void sched_load_state(const void *src) {
    const uint8_t *i = src;
    memcpy(ev_time, i, sizeof ev_time);
    memcpy(tm, i + sizeof ev_time, sizeof tm);
    memcpy(&g_istat, i + sizeof ev_time + sizeof tm, 4);
    memcpy(&g_imask, i + sizeof ev_time + sizeof tm + 4, 4);
}

/* ------------------------------------------------------------------------- timers */

static int dot_divider(void) {
    uint32_t st = gpu_read_status();
    if (st & (1u << 16)) return 7;                      /* 368 */
    switch ((st >> 17) & 3) {
    case 0: return 10;  /* 256 */
    case 1: return 8;   /* 320 */
    case 2: return 5;   /* 512 */
    default: return 4;  /* 640 */
    }
}

static bool timer_stopped(int i) {
    Timer *t = &tm[i];
    if (!(t->mode & 1)) return false;
    uint32_t sm = (t->mode >> 1) & 3;
    if (i == 2) return sm == 0 || sm == 3;
    return false;   /* T0/T1 sync modes: approximated as free running */
}

/* PERF7: floor(n / d) for the timers' clocks. A timer read (a game polling one) took two 64-bit
 * divisions (a library routine on the ARM11, which has no divide instruction); n only moves on a
 * little between two of a timer's reads, so the quotient is carried on from the last one with its
 * remainder: the same result, mostly with no division at all. */
typedef struct { uint64_t n, q; uint32_t r, d; } DivMemo;
static DivMemo tdiv[3];
static uint64_t div_memo(DivMemo *m, uint64_t n, uint32_t d) {
    if (m->d == d && n >= m->n && n - m->n < 0xF0000000u - (uint64_t)d) {
        uint32_t add = (uint32_t)(n - m->n) + m->r;     /* < 2^32 */
        if (add >= d) {
            uint32_t k = add / d;
            m->q += k;
            add -= k * d;
        }
        m->n = n;
        m->r = add;
        return m->q;
    }
    m->d = d;
    m->n = n;
    m->q = n / d;
    m->r = (uint32_t)(n - m->q * d);
    return m->q;
}

/* number of timer ticks between cycles a and b (a: the timer's base, b at or after it, as
 * timer_sync asks: a first, then b, from the memo) */
static uint64_t timer_ticks(int i, uint64_t a, uint64_t b) {
    uint32_t src = (tm[i].mode >> 8) & 3;
    if (i == 0 && (src & 1)) {
        uint32_t d = (uint32_t)dot_divider() * 7u;
        uint64_t qa = div_memo(&tdiv[0], a * 11u, d);
        return div_memo(&tdiv[0], b * 11u, d) - qa;
    }
    if (i == 1 && (src & 1)) {
        uint64_t qa = div_memo(&tdiv[1], a * 11u, GPU_CLK_PER_LINE * 7u);
        return div_memo(&tdiv[1], b * 11u, GPU_CLK_PER_LINE * 7u) - qa;
    }
    if (i == 2 && (src & 2)) return b / 8u - a / 8u;
    return b - a;
}

/* cycle at which `ticks` more ticks will have elapsed after cycle `from` */
static uint64_t timer_cycle_after(int i, uint64_t from, uint64_t ticks) {
    uint32_t src = (tm[i].mode >> 8) & 3;
    if (i == 0 && (src & 1)) {
        uint64_t d = (uint64_t)dot_divider() * 7u;
        uint64_t k = (from * 11u) / d + ticks;
        return (k * d + 10u) / 11u;
    }
    if (i == 1 && (src & 1)) return line_start(line_at(from) + ticks);
    if (i == 2 && (src & 2)) return (from / 8u + ticks) * 8u;
    return from + ticks;
}

/* the counter of t after `ticks` more ticks, and its reached-target / reached-FFFFh bits */
static void timer_advance(Timer *t, uint64_t ticks) {
    uint64_t cnt = (uint64_t)t->count + ticks;
    uint32_t tgt = t->target & 0xFFFF;
    if (t->mode & 8) {
        /* reset to 0 after reaching target */
        if (t->count <= tgt) {
            if (cnt >= tgt) t->mode |= 0x800;
            if (cnt > tgt) cnt = (cnt - tgt - 1) % ((uint64_t)tgt + 1);
        } else {
            if (cnt > 0xFFFF) {
                t->mode |= 0x1000;
                cnt -= 0x10000;
                if (cnt >= tgt) t->mode |= 0x800;
                if (cnt > tgt) cnt = (cnt - tgt - 1) % ((uint64_t)tgt + 1);
            }
        }
    } else {
        if (t->count < tgt && cnt >= tgt) t->mode |= 0x800;
        if (cnt > 0xFFFF) {
            t->mode |= 0x1000;
            cnt &= 0xFFFF;
            if (cnt >= tgt) t->mode |= 0x800;
        }
    }
    t->count = (uint32_t)cnt;
}

static void timer_sync(int i) {
    Timer *t = &tm[i];
    uint64_t now = g_cpu.cycles;
    if (timer_stopped(i)) { t->base = now; return; }
    uint64_t ticks = timer_ticks(i, t->base, now);
    t->base = now;
    if (!ticks) return;
    timer_advance(t, ticks);
}

static void timer_schedule(int i) {
    Timer *t = &tm[i];
    int ev = EV_TIMER0 + i;
    if (!(t->mode & 0x30) || timer_stopped(i) || ((t->mode & 0x40) == 0 && t->fired)) {
        sched_cancel(ev);
        return;
    }
    uint32_t tgt = t->target & 0xFFFF;
    uint64_t best = UINT64_MAX;
    if (t->mode & 0x10) {
        uint64_t d;
        if (t->count < tgt) d = tgt - t->count;
        else if (t->mode & 8) d = (uint64_t)(0x10000 - t->count) + tgt;   /* wraps via FFFF first */
        else d = (uint64_t)(0x10000 - t->count) + tgt;
        if (t->count == tgt) d = (t->mode & 8) ? (uint64_t)tgt + 1 : 0x10000;
        if (d < best) best = d;
    }
    if (t->mode & 0x20) {
        uint64_t d = 0xFFFFu - t->count;
        if ((t->mode & 8) && t->count <= tgt) d = UINT64_MAX;    /* never reaches FFFF */
        if (d == 0) d = 0x10000;
        if (d < best) best = d;
    }
    if (best == UINT64_MAX) { sched_cancel(ev); return; }
    sched_set(ev, timer_cycle_after(i, g_cpu.cycles, best));
}

static void timer_event(int i) {
    Timer *t = &tm[i];
    /* the event is scheduled exactly at the target / FFFFh crossing */
    timer_sync(i);
    if ((t->mode & 0x40) || !t->fired) {
        t->fired = 1;
        if (t->mode & 0x80) t->mode ^= 0x400;     /* toggle mode */
        irq_raise(IRQ_TMR0 + i);                  /* pulse mode: bit10 reads back as 1 */
    }
    timer_schedule(i);
}

void timers_init(void) {
    memset(tm, 0, sizeof tm);
    for (int i = 0; i < 3; i++) tm[i].mode = 0x400;
}

uint32_t timer_read(uint32_t off) {
    int i = (int)(off >> 4);
    if (i > 2) return 0;
    timer_sync(i);
    switch (off & 0xC) {
    case 0: return tm[i].count & 0xFFFF;
    case 4: { uint32_t m = tm[i].mode; tm[i].mode &= ~0x1800u; return m; }
    case 8: return tm[i].target;
    }
    return 0;
}

void timer_write(uint32_t off, uint32_t v) {
    int i = (int)(off >> 4);
    if (i > 2) return;
    timer_sync(i);
    switch (off & 0xC) {
    case 0: tm[i].count = v & 0xFFFF; break;
    case 4:
        tm[i].mode = (v & 0x3FF) | 0x400;
        tm[i].count = 0;
        tm[i].fired = 0;
        tm[i].base = g_cpu.cycles;
        LOGD("timer%d mode=%04X target=%04X", i, v, tm[i].target);
        break;
    case 8: tm[i].target = v & 0xFFFF; break;
    }
    timer_schedule(i);
}

/* ------------------------------------------------------------------------- video */
static int call_pending;

/* testing hook: run a guest function on a scratch stack, preserving the CPU state */
static void run_call_test(CPU *c) {
    int k = call_pending - 1;
    call_pending = 0;
    CPU save = *c;
    c->r[4] = g_cfg.call_a0[k];
    c->r[29] = (save.r[29] - 0x2000) & ~7u;
    LOGI("calltest: %08X(%X)  SPUCNT=%04X CDVOL=%04X/%04X MAINVOL=%04X/%04X", g_cfg.call_addr[k], g_cfg.call_a0[k],
         spu_read16(0x1AA), spu_read16(0x1B0), spu_read16(0x1B2), spu_read16(0x180), spu_read16(0x182));
    call_guest(c, g_cfg.call_addr[k]);
    uint64_t cyc = c->cycles, ne = c->next_event;
    *c = save;
    c->cycles = cyc;
    c->next_event = ne;
}

void fridge_text_tick(void);   /* fridge.c */

/* HMBTN_CADENCE_LOG: prints every picture the shown buffer changes to (a game frame flip), with
 * the frame (VBlank) count: the frames between two lines are how many VBlank one game frame took.
 * 2 is the game's 30 fps; more means the game's own work passed the frame's VBlank budget and it
 * slowed down (and the interpolation turned off) -- PERF2, runtime/3ds/pesquisa/PERF2.md */
static void cadence_log(void) {
    static int on = -1, last_y = -1;
    if (on < 0) on = getenv("HMBTN_CADENCE_LOG") != NULL;
    if (!on) return;
    GpuDisplay d;
    gpu_get_display(&d);
    if (d.vram_y != last_y) {
        fprintf(stderr, "cadence: f%llu y=%d\n", (unsigned long long)g_frame, d.vram_y);
        last_y = d.vram_y;
    }
}

static void on_vblank(void) {
    g_frame++;
    for (int k = 0; k < 4; k++)
        if (g_cfg.call_frame[k] && g_frame == (uint64_t)g_cfg.call_frame[k]) call_pending = k + 1;
    for (int k = 0; k < 8; k++)
        if (g_cfg.poke_frame[k] && g_frame == (uint64_t)g_cfg.poke_frame[k]) {
            if ((g_cfg.poke_addr[k] & 0x1F800000u) == 0) ram_w32(g_cfg.poke_addr[k], g_cfg.poke_val[k]);   /* RAM: 32-bit */
            else mem_write16_slow(g_cfg.poke_addr[k], g_cfg.poke_val[k]);                                 /* I/O: 16-bit */
        }
    fridge_text_tick();                         /* the big fridge's words in an event (fridge.c) */
    irq_raise(IRQ_VBLANK);
    gpu_vblank();
    cadence_log();
    bios_vblank();
    spu_catch_up();
    if (!machine_vblank()) platform_frame();    /* the second machine: no window, input from the first's */
    uint64_t next_line = (line_at(g_cpu.cycles) / LINES_PER_FRAME + 1) * LINES_PER_FRAME + VBLANK_LINE;
    sched_set(EV_VBLANK, line_start(next_line));
}

/* ------------------------------------------------------------------------- dispatch */
static int in_events;

void events_run(CPU *c) {
    /* Extra rendering and lookups run with the PS1 clock stopped. Keep events
     * pending until normal execution resumes so IRQ handlers can wait on timers. */
    if (g_cycle_scale == 0) return;
    if (g_view2_run) { p2view_events(c); return; }
    if (g_machine_probe) { c->next_event = UINT64_MAX; return; }   /* machine_hold's question */
    in_events++;
    for (;;) {
        uint64_t now = c->cycles;
        int fired = 0;
        for (int i = 0; i < EV_COUNT; i++) {
            if (ev_time[i] <= now) {
                ev_time[i] = UINT64_MAX;
                fired = 1;
                switch (i) {
                case EV_VBLANK: on_vblank(); break;
                case EV_TIMER0: case EV_TIMER1: case EV_TIMER2: timer_event(i - EV_TIMER0); break;
                case EV_CDROM: cdrom_event(); break;
                case EV_CDROM_READ: cdrom_read_event(); break;
                case EV_SIO: sio_event(); break;
                default: break;
                }
            }
        }
        if (!fired) break;
    }
    in_events--;
    if (in_events == 0) {
        /* Like the CPU after RFE: keep taking interrupts while one is pending and enabled
           (an IRQ raised while the previous handler ran must be serviced right away). */
        for (int guard = 0; guard < 16; guard++) {
            if (g_in_exception || !((g_istat & g_imask) && (c->sr & 1) && (c->sr & 0x400))) break;
            bios_exception_irq(c);
        }
    }
    if (call_pending && in_events == 0 && !g_in_exception) run_call_test(c);
    sched_update_next(c);
#ifdef __3DS__
    if (g_3ds_restart && !g_machine) {
        memcard_flush();
        longjmp(g_3ds_restart_jb, 1);
    }
#endif
    if (g_quit && !g_machine) {
        memcard_flush();
#ifdef __3DS__
        platform_close();          /* (3ds/close_3ds.c: with a time limit; it does not come back) */
#else
        exit(0);
#endif
    }
}

void sched_machine(MachineAdd add) {
    add("events", ev_time, sizeof ev_time);
    add("timers", tm, sizeof tm);
    add("istat", &g_istat, sizeof g_istat);
    add("imask", &g_imask, sizeof g_imask);
    add("frame", &g_frame, sizeof g_frame);
    add("spu_cycle", &spu_cycle, sizeof spu_cycle);
    add("call_pending", &call_pending, sizeof call_pending);
    add("in_events", &in_events, sizeof in_events);
}

#if defined(__3DS__) || defined(HM_ACK_TEST)
/* PERF9: the pad's code waits for root counter 2 in loops that only call 80048190 until it returns
 * non-zero: that function reads the counter (at the cycle it is called), the target and the mode,
 * and returns whether the counter has gone `limit` (800B7E10) past `start` (800B7E0C), counting a
 * wrap at the target, in 1/8 when mode bit 9 is clear. Here, at the function's entry from such a
 * loop, the turns that return 0 and end before the next event are run on a copy of the counter (no
 * read has an effect the turn after doesn't redo: the reached bits the read of the mode clears are
 * set and cleared again by the turn that is run), adding their cycles as the code would; the turn
 * left is run by the code itself. The cycles of a turn are the code's: 2 (jal) + the function's
 * path + 2 (the branch), CYC each as compiled. */
void timer2_wait_skip(CPU *c) {
    Timer *t = &tm[2];
    if (c->cycles >= c->next_event || timer_stopped(2)) return;
    const int32_t start = (int32_t)MEM_R32(0x800B7E0Cu), limit = (int32_t)MEM_R32(0x800B7E10u);
    const uint32_t tgt = t->target & 0xFFFF;
    const int fine = (t->mode & 0x200u) != 0;            /* bit 9: the counter isn't divided by 8 */
    const uint32_t c_lt = CYC(9) + (tgt ? CYC(7) : CYC(1));
    const uint32_t c_base = CYC(17) + CYC(11) + (fine ? CYC(13) : CYC(15)) + CYC(3);
    Timer v = *t;
    uint64_t at = t->base, now = c->cycles;
    for (int k = 0; k < 4096; k++) {
        /* the counter as the read at `now` would find it */
        uint64_t ticks = timer_ticks(2, at, now);
        if (ticks) timer_advance(&v, ticks);
        at = now;
        int32_t n = (int32_t)(v.count & 0xFFFF);
        uint32_t cost = c_base;
        if (n < start) { n += tgt ? (int32_t)tgt : 0x10000; cost += c_lt; }
        int32_t d = (int32_t)((uint32_t)n - (uint32_t)start);
        if (!fine) d >>= 3;
        if (!(d < limit)) break;                          /* this turn ends the wait: the code runs it */
        /* the turn's end (the loop's EVCHK) and the next entry (FUNC_ENTER's) before the next event */
        uint64_t next = now + cost + CYC(2) + CYC(2);
        if (next >= c->next_event) break;                 /* the events after it: the code runs it */
        now = next;
    }
    c->cycles = now;
}

/* PERF19: the pad's code waits for a byte's acknowledge (I_STAT bit 7) at 800475F0, watching root
 * counter 2 for the time out: a turn reads the mode, the count, the target and the mode again,
 * works out how far the counter has gone past `start` (r4) and goes on while that is below `limit`
 * (r5) and the bit is clear. Called at the top of a turn: the turns that would all take the same
 * path, with the counter short of its wrap and of the limit, and end before the next event, are
 * counted at once (a turn leaves nothing but r2/r3, the counter brought up to date and the reached
 * bits cleared, which the turn that is run does again). The cycles are the code's, CYC each as
 * compiled. */
void timer2_ack_skip(CPU *c) {
    const Timer *t = &tm[2];
    if (c->cycles >= c->next_event || timer_stopped(2) || (g_istat & 0x80u)) return;
    const int32_t start = (int32_t)c->r[4], limit = (int32_t)c->r[5];
    if (start < 0 || start > 0xFFFF || limit <= 0 || limit > 0xFFFF) return;
    const uint32_t tgt = t->target & 0xFFFF;
    const int fine = (t->mode & 0x200u) != 0;            /* bit 9: the counter isn't divided by 8 */
    Timer v = *t;
    const uint64_t ticks = timer_ticks(2, v.base, c->cycles);
    if (ticks) timer_advance(&v, ticks);
    int32_t n = (int32_t)(v.count & 0xFFFF), room;       /* room: the ticks before anything changes */
    room = ((t->mode & 8) && n <= (int32_t)tgt ? (int32_t)tgt : 0xFFFF) - n;
    uint32_t turn = CYC(15) + CYC(9) + (fine ? CYC(3) : CYC(4)) + CYC(9);
    if (n < start) {
        if (start - n < room) room = start - n;
        n += tgt ? (int32_t)tgt : 0x10000;
        turn += CYC(8) + (tgt ? CYC(7) : CYC(1));
    }
    const int32_t left = (fine ? limit : limit * 8) - (n - start);
    if (left < room) room = left;
    if (room <= 2 || !turn) return;
    /* a tick is a cycle or 8 (timer_ticks); over any span one more tick at most than its length */
    uint64_t span = (uint64_t)(uint32_t)(room - 2) * (((t->mode >> 8) & 2u) ? 8u : 1u);
    const uint64_t event = c->next_event - 1u - c->cycles;
    if (event < span) span = event;
    c->cycles += (uint32_t)span / turn * turn;
}
#endif

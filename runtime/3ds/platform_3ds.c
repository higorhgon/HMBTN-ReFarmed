/* Nintendo 3DS platform layer for HMBTN-ReFarmed.
 * Handles 3DS system init (gfx, New 3DS 804MHz speedup), Citro3D presentation,
 * NDSP audio, HID + Circle Pad + Touch input, and error display.
 *
 * The bottom screen in a game is ui.c's (Nerqs/HMBTN-ReFarmed-3ds, MIT): every frame the pad is
 * read here, ui_frame() takes it with the touch panel, and ui_buttons() gives back what the game
 * gets -- staying in the pause loop (the top screen presented dimmed) while it is paused. The
 * title screen keeps this port's own bottom (c3d_renderer.c + second_screen_3ds.c's animals). */
#include "../psx.h"
#include "../gpu.h"
#include "../gte.h"
#include "../spu.h"
#include "c3d_renderer.h"
#include "audio_3ds.h"
#include "second_screen_3ds.h"
#include "ui.h"
#include "gpuw.h"
#include "sndw.h"
static int s_fprof;            /* PERF5: hmbtn.ini [3ds] fprof (fprof_3ds.c) */
static void padscript_parse(const char *v);
void fprof_start(void);
void fprof_report(void);


#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <string.h>

extern volatile int g_3ds_restart;
extern uint64_t g_3ds_spu_ticks;
extern uint64_t g_3ds_pak_ticks;
extern int g_3ds_pak_chunks;
extern int g_c3d_tex_rebuilds;
extern uint64_t g_c3d_rec_ticks, g_c3d_tex_ticks, g_c3d_wait_ticks, g_c3d_top_ticks, g_c3d_bottom_ticks;
extern uint64_t g_c3d_interp_ticks;
extern uint64_t g_c3d_repwait_ticks;        /* PERF20 */
extern unsigned g_c3d_repfinish;
extern int g_3ds_notear;
extern int g_3ds_pace;
extern unsigned g_c3d_vcopy_n, g_c3d_drop_n, g_c3d_hold_n, g_c3d_rep_n, g_c3d_gap_max, g_c3d_bufwait_n;
extern unsigned g_c3d_tear_n;
extern uint64_t g_c3d_split_ticks, g_c3d_join_ticks;
extern unsigned g_c3d_split_n;
extern int g_3ds_isplit;
extern int g_c3d_recprof;
extern uint64_t g_3ds_gpulist_ticks, g_3ds_edge_ticks;

/* PERF4: the fine breakdown of gpu= (the DMA list walk) and edge=, behind hmbtn.ini [3ds] gpuprof=1
 * (the svcGetSystemTick pairs it adds cost core 0; off by default), and the per-frame checksum of
 * the presented slot behind [3ds] slotchk=1 (c3d_renderer.c). */
extern int g_3ds_gpuprof, g_3ds_slotchk;
extern uint64_t g_3ds_t_exec, g_3ds_t_vk, g_3ds_t_frec;          /* main GPU (ticks) */
extern uint64_t g_3ds_t_exec_w, g_3ds_t_vk_w, g_3ds_t_frec_w;    /* the walk's share (core 0's gpu=) */
extern uint32_t g_3ds_n_exec, g_3ds_n_walk;
extern uint32_t g_3ds_n_poly, g_3ds_n_line, g_3ds_n_rect, g_3ds_n_fill, g_3ds_n_copy, g_3ds_n_xfer, g_3ds_n_env;
extern uint32_t g_3ds_n_poly_e, g_3ds_n_line_e, g_3ds_n_rect_e, g_3ds_n_fill_e, g_3ds_n_copy_e;
extern uint32_t g_3ds_n_vramw, g_3ds_n_vramblk, g_3ds_n_fillpx, g_3ds_n_copypx;
extern uint32_t g_3ds_n_words, g_3ds_n_lists;
extern uint64_t g_3ds_ef_t_hash, g_3ds_ef_t_parts, g_3ds_ef_t_sel, g_3ds_ef_t_draw;
extern uint32_t g_3ds_ef_n, g_3ds_ef_ntodo, g_3ds_ef_wdrawn, g_3ds_ef_ncopies, g_3ds_ef_cdrawn, g_3ds_ef_nhash;
extern uint32_t g_3ds_ef_sel_iter, g_3ds_ef_seen, g_3ds_ef_pc, g_3ds_ef_cpol, g_3ds_ef_coff;
extern uint32_t g_3ds_ef_cfull, g_3ds_ef_vfast, g_3ds_ef_vslow;
extern uint64_t g_3ds_ef_t_planes, g_3ds_ef_t_todo, g_3ds_ef_t_seen, g_3ds_ef_t_rv, g_3ds_ef_t_selloop;

/* 3DS main thread stack: 512 KB (default 32 KB is too small for recompiled PS1 call depth + buffers) */
u32 __stacksize__ = 512 * 1024;

uint16_t g_pad_buttons[2];
bool g_pad_connected[2];

static bool g_plat_inited = false;
static uint32_t g_proj_mark = 0;
static int g_hold_3d = 0;
static uint64_t g_picture_frame = 0;
static bool s_new_3ds = false;
static int g_3ds_syscore = 0;   /* PERF11: hmbtn.ini [3ds] syscore= */

/* FPS measurement */
static u64 g_fps_last_tick = 0;
static int g_fps_frames = 0;

/* PERF4: the profiling switches (hmbtn.ini [3ds] gpuprof / slotchk; see the externs above) */
int g_3ds_gpuprof, g_3ds_slotchk;

/* ------------------------------------------------------------------ 3D scene detection */
void platform_picture_drawn(void) {
    g_picture_frame = frame_count() + 1;
}

static int picture_shown(void) {
    return g_picture_frame && (frame_count() + 1 - g_picture_frame < 4);
}

int platform_3d_scene_now(void) {
    return ((gte_projections() - g_proj_mark >= 32) || g_hold_3d > 0) && !picture_shown();
}

/* PERF10: the GPU asks it as it draws; on the GPU worker, the value queued with its commands */
int platform_3d_scene(void) {
    return gpuw_in_worker() ? g_gpuw_scene : platform_3d_scene_now();
}

/* The widescreen state of the frame. PERF10: in two parts -- the game's (its projections, on the
 * game's core at the frame boundary) and the GPU's (the display, on whichever thread shows the
 * frame); the two run in this order for every frame, shown or not, as before. */
static void display_hold(int *pic, int *hold) {
    uint32_t n = gte_projections();
    if (!g_cfg.ws_w) { *pic = 0; *hold = -1; return; }   /* -1: no widescreen */
    /* the view widens only after a second frame of 3D close to the first: the loading screen's last frame already
     * projects the next room while it still shows the cow and "Now Loading" (they were stretched) */
    static int since3d = 99, wide_hold;      /* (frames since the last one with 3D: the game draws every other one) */
    if (n - g_proj_mark >= 32) {
        g_hold_3d = 10;
        if (since3d <= 3) wide_hold = 10;
        since3d = 0;
    } else {
        if (since3d < 99) since3d++;
        if (g_hold_3d > 0) g_hold_3d--;
        if (wide_hold > 0) wide_hold--;
    }
    g_proj_mark = n;
    *pic = picture_shown();
    *hold = wide_hold;
}

static int display_wide(int pic, int hold) {
    static int was_wide = 0;
    GpuDisplay d;
    int wide = 0;

    if (hold < 0) return 0;
    gpu_get_display(&d);
    if (d.is_24bit || pic) wide = 0;
    else if (gpu_display_menu()) wide = 2;
    else if (hold > 0) wide = 1;
    else if (was_wide == 1) wide = 1;
    was_wide = wide;
    return wide != 0;
}

/* ------------------------------------------------------------------ lifecycle */
int platform_init(void) {
    if (g_plat_inited) return 0;

    gfxInitDefault();
    osSetSpeedupEnable(true);   /* New 3DS: 804 MHz + L2 cache (no-op on Old 3DS) */
    APT_CheckNew3DS(&s_new_3ds);

    if (!c3d_gpu_init()) {
        consoleInit(GFX_BOTTOM, NULL);
        printf("ERRO: Falha ao inicializar Citro3D!\nPressione START para sair.\n");
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        gfxExit();
        return -1;
    }

    /* PERF11: a share of core 1 (the system core) for the app's threads (presentcore=1 puts the
     * presentation there); off by default */
    if (g_3ds_syscore > 0) {
        Result r = APT_SetAppCpuTimeLimit((u32)g_3ds_syscore);
        extern int g_3ds_syscore_on;
        g_3ds_syscore_on = R_SUCCEEDED(r);
        if (g_3ds_syscore_on) LOGI("3ds: core 1 share for the app: %d%%", g_3ds_syscore);
        else LOGW("3ds: core 1 share of %d%% refused (%08lx)", g_3ds_syscore, (unsigned long)r);
    }

    audio_3ds_init();
    second_screen_3ds_init();
    ui_start();                    /* the bottom screen's pages (ui.c): the painter waits for the disc */
    gpuw_apply();                  /* PERF3: the PS1 GPU / SPU on worker cores (hmbtn.ini gputhread/sndthread) */
    sndw_apply();
    g_fps_last_tick = svcGetSystemTick();
    g_plat_inited = true;
    LOGI("3ds: platform initialized (New3DS speedup enabled)");
    return 0;
}

void platform_vulkan(void) {
    /* Citro3D renderer is already bound to top screen */
}

void platform_crt(int mode) { g_cfg.crt = mode; }
int  platform_crt_mode(void) { return g_cfg.crt; }
float *platform_crt_params(int shader) { return g_cfg.crt_param[shader & 1]; }
int *platform_crt_smooth(void) { return &g_cfg.crt_smooth; }
int  platform_can_pause(void) { return 1; }

void platform_shutdown(void) {
    if (!g_plat_inited) return;
    ui_stop();                     /* the painter leaves before the screens go (it reads the disc) */
    second_screen_3ds_shutdown();
    audio_3ds_shutdown();
    gpuw_stop();                   /* the workers record into the slots: they leave before c3d does */
    sndw_stop();
    c3d_gpu_shutdown();
    gfxExit();
    g_plat_inited = false;
}

void platform_error_box(const char *title, const char *msg) {
    if (g_plat_inited) {
        ui_stop();
        second_screen_3ds_shutdown();
        audio_3ds_shutdown();
        gpuw_stop();
        sndw_stop();
        c3d_gpu_shutdown();
        g_plat_inited = false;
    } else {
        gfxInitDefault();
    }
    consoleInit(GFX_BOTTOM, NULL);
    printf("\x1b[31m=== %s ===\x1b[0m\n\n%s\n\n", title ? title : "Erro", msg ? msg : "");
    printf("Pressione START ou B para sair.\n");
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & (KEY_START | KEY_B)) break;
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    gfxExit();
}

extern volatile int g_c3d_botshot;
static int g_botshots[32], g_botshots_n;
#ifdef HMBTN_BUILD_ABAS          /* the bottom screen's test build (make EXTRA_CFLAGS=-DHMBTN_BUILD_ABAS) */
#define HMBTN_BUILD_TAG " (abas)"
#else
#define HMBTN_BUILD_TAG ""
#endif

bool platform_set_binding(const char *key, const char *val) {
    if (!strcmp(key, "presentcore")) {     /* the core frames are shown from (-1: the game's thread) */
        g_3ds_present_core = atoi(val);
        return true;
    }
    if (!strcmp(key, "recprof")) {         /* per-command rec measurement in the frame report (costs core 0) */
        g_c3d_recprof = atoi(val);
        return true;
    }
    if (!strcmp(key, "botshots")) {        /* testing: the bottom screen's framebuffer at these frames */
        int n, a;
        for (; g_botshots_n < 32 && sscanf(val, "%d%n", &a, &n) == 1; val += n + (val[n] == ',')) g_botshots[g_botshots_n++] = a;
        return true;
    }
    if (!strcmp(key, "gpuprof")) {         /* PERF4: the fine gpu=/edge= breakdown (costs core 0) */
        g_3ds_gpuprof = atoi(val);
        return true;
    }
    if (!strcmp(key, "slotchk")) {         /* PERF4: the per-frame checksum of the presented slot */
        g_3ds_slotchk = atoi(val);
        return true;
    }
    if (!strcmp(key, "fprof")) {           /* PERF5 (testing): sampling profile of the game's functions */
        s_fprof = atoi(val);
        return true;
    }
    if (!strcmp(key, "padscript")) {       /* PERF5 (testing): scripted PS1 buttons */
        padscript_parse(val);
        return true;
    }
    if (!strcmp(key, "gtecache")) {        /* PERF16: the GTE's cache of projections (0: off) */
        gte_set_projection_cache(atoi(val));
        return true;
    }
    if (!strcmp(key, "gpuwspin")) {        /* PERF16: how long the GPU worker watches the ring before sleeping (0: off) */
        extern int g_3ds_gpuw_spin;
        g_3ds_gpuw_spin = atoi(val);
        return true;
    }
    if (!strcmp(key, "flushk")) {          /* PERF17: cache flushes for the 3DS GPU by the kernel (0: through GSP) */
        extern int g_3ds_flushk;
        g_3ds_flushk = atoi(val);
        return true;
    }
    if (!strcmp(key, "isplit")) {          /* PERF20: the in-between picture in two halves, one the GPU worker's */
        g_3ds_isplit = atoi(val);
        return true;
    }
    if (!strcmp(key, "pace")) {            /* PERF20b: each frame has its turn on the top screen (0: the newest one) */
        g_3ds_pace = atoi(val);
        return true;
    }
    if (!strcmp(key, "notear")) {          /* PERF20: the top screen's third buffer (0: two, as before) */
        g_3ds_notear = atoi(val);
        return true;
    }
    if (!strcmp(key, "gputhread")) {       /* PERF3: the PS1 GPU on a worker core of core 2 (New 3DS) */
        g_3ds_gpu_thread = atoi(val);
        return true;
    }
    if (!strcmp(key, "syscore")) {         /* PERF11: the share (%) of core 1 the app asks for (0: none) */
        g_3ds_syscore = atoi(val);
        return true;
    }
    if (!strcmp(key, "gpupipe")) {         /* PERF10: with gputhread=1, the worker shows the frames (0: the boundary waits) */
        g_3ds_gpu_pipe = atoi(val);
        return true;
    }
    if (!strcmp(key, "audiostretch")) {    /* PERF14: stretch the sound when the game runs slow (0: silence) */
        extern int g_3ds_audio_stretch;
        g_3ds_audio_stretch = atoi(val);
        return true;
    }
    if (!strcmp(key, "audiodump")) {       /* PERF14 (testing): the sound in and out, to files */
        extern int g_3ds_audio_dump;
        g_3ds_audio_dump = atoi(val);
        return true;
    }
    if (!strcmp(key, "sndthread")) {       /* PERF3: the PS1 SPU on a worker core of core 2 (New 3DS) */
        g_3ds_snd_thread = atoi(val);
        return true;
    }
    if (second_screen_3ds_set_option(key, val)) return true;
    if (ui_script(key, val)) return true;  /* the bottom screen's testing keys (ui.c) */
    return true;    /* accept desktop binding keys in hmbtn.ini without warnings */
}

void platform_first_binding(int pad, int i, char *out, size_t n) {
    (void)pad;
    static const char *const names[8] = { "B", "A", "Y", "X", "L", "R", "ZL", "ZR" };
    snprintf(out, n, "%s", (i >= 4 && i < 12) ? names[i - 4] : "");
}

void platform_audio_push(const int16_t *stereo, int frames) {
    if (sndw_on()) return;   /* the SPU worker pushes its own runs to the NDSP ring */
    audio_3ds_push(stereo, frames);
}

void platform_state_loaded(void) {
    gpuw_drain();            /* no queued command of the old state may run against the new one */
    gpuw_stream_reset();
    sndw_drain();
    audio_3ds_clear();
    c3d_reset_state();
}

int platform_poll_quit(void) {
    gpuw_drain();
    if (c3d_sync(), !aptMainLoop()) {
        g_quit = 1;
        return 1;
    }
    return g_quit != 0;
}

/* ------------------------------------------------------------------ the bottom screen's view
 * ui.c calls the other port's gpu_thread_view / gpu_thread_sync / gpu_thread_shot; ours present
 * frames: dark dims the top screen (the paused veil), 0 shows it as it is. hold and below have
 * no counterpart here: the top screen keeps showing the frame it was given (the game's own menu
 * stays on the top screen while the notebook is open; the bottom one shows the pages). */
static int g_ui_dark = 0;         /* the dim the pages asked for (0: none) */
static int g_last_wide = 0;       /* the last frame's wide state, for the views below */

void gpu_thread_view(int dark, bool hold, bool below) {
    (void)hold; (void)below;
    g_ui_dark = dark > 0 && !below ? dark : 0;
    gpuw_drain();   /* PERF10: the worker has shown what it was given (it shows frames too) */
    if (g_plat_inited)
        c3d_present_frame(g_last_wide, second_screen_3ds_aspect_mode(), second_screen_3ds_smooth_filter(),
                          1, g_ui_dark > 0, second_screen_3ds_draw);
}

void gpu_thread_sync(void) { gpuw_drain(); c3d_sync(); }

void gpu_thread_shot(int frame) { (void)frame; }   /* testing: the other port's top-screen shots */

/* Circle Pad tilt as edge-triggered D-Pad presses, for moving through the bottom screen's menus */
u32 platform_circle_nav(void) {
    static int prev_cx = 0, prev_cy = 0;
    circlePosition cp = {0};
    hidCircleRead(&cp);
    int cx = (cp.dx > 60) ? 1 : (cp.dx < -60) ? -1 : 0;
    int cy = (cp.dy > 60) ? 1 : (cp.dy < -60) ? -1 : 0;
    u32 nav = 0;
    if (cx == 1  && prev_cx != 1)  nav |= KEY_DRIGHT;
    if (cx == -1 && prev_cx != -1) nav |= KEY_DLEFT;
    if (cy == 1  && prev_cy != 1)  nav |= KEY_DUP;
    if (cy == -1 && prev_cy != -1) nav |= KEY_DDOWN;
    prev_cx = cx;
    prev_cy = cy;
    return nav;
}

/* the pad the game gets, from the console's buttons (the other port's read_buttons): the D-pad or
 * the Circle Pad, B = Cross and A = Circle (swappable in the "3DS" settings), ... */
/* PERF5 (testing): hmbtn.ini [3ds] padscript = frame:BUTTON:frames,... -- PS1 buttons held from that
 * frame (counted like the frame report's f), as the desktop's --input; for driving the game to an area
 * in the emulator (with the bottom screen's tour / poke) */
static struct { int at, len; uint16_t pad; } s_padscript[64];
static int s_padscript_n;
static void padscript_parse(const char *v) {
    static const struct { const char *name; uint16_t pad; } names[] = {
        { "UP", PAD_UP }, { "DOWN", PAD_DOWN }, { "LEFT", PAD_LEFT }, { "RIGHT", PAD_RIGHT },
        { "CROSS", PAD_CROSS }, { "CIRCLE", PAD_CIRCLE }, { "SQUARE", PAD_SQUARE }, { "TRIANGLE", PAD_TRIANGLE },
        { "START", PAD_START }, { "SELECT", PAD_SELECT }, { "L1", PAD_L1 }, { "R1", PAD_R1 } };
    char name[16];
    int at, len, n;
    while (s_padscript_n < 64 && sscanf(v, "%d:%15[A-Z0-9]:%d%n", &at, name, &len, &n) == 3) {
        for (size_t i = 0; i < sizeof names / sizeof *names; i++)
            if (!strcmp(name, names[i].name)) {
                s_padscript[s_padscript_n].at = at;
                s_padscript[s_padscript_n].len = len;
                s_padscript[s_padscript_n++].pad = names[i].pad;
            }
        v += n;
        if (*v == ',') v++;
    }
}
static uint16_t padscript_pad(int frame) {
    uint16_t pad = 0;
    for (int i = 0; i < s_padscript_n; i++)
        if (frame >= s_padscript[i].at && frame < s_padscript[i].at + s_padscript[i].len) pad |= s_padscript[i].pad;
    return pad;
}

static uint16_t read_pad(int frame) {
    hidScanInput();
    u32 held = hidKeysHeld();
    platform_circle_nav();      /* keeps its edges fresh while the game runs; the pause loop reads them */

    uint16_t pad = 0;

    /* D-Pad */
    if (held & KEY_DUP)    pad |= PAD_UP;
    if (held & KEY_DDOWN)  pad |= PAD_DOWN;
    if (held & KEY_DLEFT)  pad |= PAD_LEFT;
    if (held & KEY_DRIGHT) pad |= PAD_RIGHT;

    /* Circle Pad -> PS1 D-Pad (with comfortable deadzone) */
    circlePosition cp = {0};
    hidCircleRead(&cp);
    if (cp.dy >  40) pad |= PAD_UP;
    if (cp.dy < -40) pad |= PAD_DOWN;
    if (cp.dx < -40) pad |= PAD_LEFT;
    if (cp.dx >  40) pad |= PAD_RIGHT;

    /* Face buttons (Nintendo B=Confirm/Cross, A=Cancel/Circle by default; swappable in the
     * "3DS" settings; the pages' own buttons are ui.c's) */
    if (second_screen_3ds_swap_ab()) {
        if (held & KEY_A) pad |= PAD_CROSS;
        if (held & KEY_B) pad |= PAD_CIRCLE;
    } else {
        if (held & KEY_B) pad |= PAD_CROSS;
        if (held & KEY_A) pad |= PAD_CIRCLE;
    }
    if (held & KEY_Y) pad |= PAD_SQUARE;
    if (held & KEY_X) pad |= PAD_TRIANGLE;

    /* Shoulders & New 3DS ZL/ZR */
    if (held & KEY_L)  pad |= PAD_L1;
    if (held & KEY_R)  pad |= PAD_R1;
    if (held & KEY_ZL) pad |= PAD_L2;
    if (held & KEY_ZR) pad |= PAD_R2;

    if (held & KEY_START)  pad |= PAD_START;
    if (held & KEY_SELECT) pad |= PAD_SELECT;

    return (uint16_t)(pad | tour_pad(frame) | padscript_pad(frame));
}

static void collect_hd_overlays(void) {
    if (!g_hd_images) {
        vkr_overlay(0, NULL, 0);
        return;
    }
    HdPiece pcs[16];
    int n = gpu_hd_pieces(pcs, 16);
    if (n <= 0) {
        vkr_overlay(0, NULL, 0);
        return;
    }
    VkHdPiece vp[16];
    for (int i = 0; i < n; i++) {
        vp[i].key = pcs[i].img->key;
        vp[i].px  = pcs[i].img->px;
        vp[i].w   = pcs[i].img->w;
        vp[i].h   = pcs[i].img->h;
        vp[i].x0  = pcs[i].x0;
        vp[i].y0  = pcs[i].y0;
        vp[i].x1  = pcs[i].x1;
        vp[i].y1  = pcs[i].y1;
        vp[i].u0  = pcs[i].u0;
        vp[i].v0  = pcs[i].v0;
        vp[i].u1  = pcs[i].u1;
        vp[i].v1  = pcs[i].v1;
        vp[i].c8  = pcs[i].img->c8;
    }
    vkr_overlay(0, vp, n);
}

/* PERF17: the data cache flushes before the 3DS GPU reads memory (textures converted on the GPU
 * worker, vertices on the presentation thread, citro3d's) go straight to the kernel. GSP's
 * FlushDataCache is an IPC request on which GSP does this same call for the asking process
 * (svcFlushProcessDataCache) -- the request and its answer were ~6% of the GPU worker's samples and
 * ~8% of the presentation thread's in Azahar. hmbtn.ini [3ds] flushk=0: through GSP, as before. A
 * flush the kernel refuses (an error) goes through GSP. (Makefile: --wrap) */
int g_3ds_flushk = 1;
static volatile int s_flushk_err;
Result __real_GSPGPU_FlushDataCache(const void *adr, u32 size);
Result __wrap_GSPGPU_FlushDataCache(const void *adr, u32 size) {
    if (g_3ds_flushk) {
        Result r = svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)adr, size);
        if (R_SUCCEEDED(r)) return r;
        s_flushk_err++;                     /* (counted in the texc line: fk=on/refused) */
    }
    return __real_GSPGPU_FlushDataCache(adr, size);
}

/* PERF10: the frame the game's core queued (platform_frame, gpupipe), shown on the GPU worker
 * when it gets there: what platform_frame does after the boundary without the pipeline */
void platform_frame_present(const uint32_t *m) {
    int wide = display_wide((int)m[0], (int32_t)m[1]);
    g_last_wide = wide;
    if (m[2]) return;                       /* turbo: not shown */
    int turbo = (int)m[3];
    if (g_interp && !turbo) {
        int iw = 0, ih = 0;
        gpu_render_interp(NULL, &iw, &ih);
        gpu_interp_prepare();
    }
    collect_hd_overlays();
    c3d_present_frame_ex(wide, (int)m[4], (int)m[5], turbo ? 0 : 1, (int)m[6], second_screen_3ds_draw, (int)m[7], (int)m[8]);
}

void platform_frame(void) {
    u64 t_pf0 = svcGetSystemTick();
    /* PERF3: with the GPU worker, the frame's GPU work runs on it; wait for it here, once, so
     * everything below (the display state, the frame records, prepare_frame's VRAM reads) sees a
     * complete, stable state -- and the worker is idle until the game queues the next frame. */
    /* PERF10 (gpupipe): the boundary only sends out what was queued; the frame is shown by the
     * worker (platform_frame_present) while the game goes on. Suspending waits for it (gpuw.c's
     * APT hook). */
    const bool pipe = gpuw_pipe();
    g_gpuw_wsrc = 1;
    if (pipe) gpuw_publish();
    else gpuw_drain();
    g_gpuw_wsrc = 0;
    sndw_frame();   /* the SPU worker's envelope mark for this frame */
    if (!pipe) c3d_sync();
    if (!aptMainLoop()) {
        g_quit = 1;
        return;
    }

    static u64 t_prev_end = 0;
    static u64 spu_prev = 0, pak_prev = 0;
    static int pak_c_prev = 0;
    u64 cpu_dt = t_prev_end ? (t_pf0 - t_prev_end) : 0;
    u64 spu_dt = g_3ds_spu_ticks - spu_prev;
    u64 pak_dt = g_3ds_pak_ticks - pak_prev;
    int pak_dc = g_3ds_pak_chunks - pak_c_prev;
    spu_prev = g_3ds_spu_ticks;
    pak_prev = g_3ds_pak_ticks;
    pak_c_prev = g_3ds_pak_chunks;
    int tex_reb_before = g_c3d_tex_rebuilds;

    audio_3ds_update();

    /* The bottom screen's pages (ui.c): the pad with the touch panel; ui_buttons blocks in the
     * pause loop, presenting the dimmed top screen, until the player lets go (START or B) */
    int frame = (int)frame_count();
    uint16_t pad = read_pad(frame);
    touchPosition t = {0};
    bool touching = (hidKeysHeld() & KEY_TOUCH) != 0;
    if (touching) hidTouchRead(&t);
    ui_frame(frame, touching, t.px, t.py);
    for (int i = 0; i < g_botshots_n; i++) if (g_botshots[i] == frame) g_c3d_botshot = frame;
    pad = ui_buttons(pad);
    g_pad_buttons[0] = quick_skip(pad);

    int pic, hold;
    display_hold(&pic, &hold);
    int wide = 0;
    if (pipe) gpuw_frames_wait();   /* the last frame shown: its draw count (below) */
    else g_last_wide = wide = display_wide(pic, hold);
    bool black = (c3d_last_draw_calls() == 0);
    bool fast_load = quick_loading(black);
    bool turbo = fast_load || quick_skipping();
    quick_hold_music(fast_load);

    /* During "Now Loading" / black door transitions, skip GPU presentation most frames
     * so loading runs at full CPU speed (matching desktop fastload). */
    static int fast_skip_div = 0;
    bool skip = turbo && (++fast_skip_div & 7) != 0;
    u64 t_in0 = 0, t_in1 = 0;
    if (pipe) {
        uint32_t m[9] = { (uint32_t)pic, (uint32_t)hold, skip, turbo,
                          (uint32_t)second_screen_3ds_aspect_mode(), (uint32_t)second_screen_3ds_smooth_filter(),
                          g_ui_dark > 0, ui_in_game(), second_screen_3ds_title_cfg_open() };
        gpuw_frame(m, 9);
        if (skip) {
            t_prev_end = svcGetSystemTick();
            return;
        }
        goto report;
    }
    if (skip) {
        t_prev_end = svcGetSystemTick();
        return;
    }

    t_in0 = svcGetSystemTick();
    if (g_interp && !turbo) {
        int iw = 0, ih = 0;
        gpu_render_interp(NULL, &iw, &ih);
        gpu_interp_prepare();
    }
    t_in1 = svcGetSystemTick();
    collect_hd_overlays();

    c3d_present_frame(wide,
                      second_screen_3ds_aspect_mode(),
                      second_screen_3ds_smooth_filter(),
                      turbo ? 0 : 1,
                      g_ui_dark > 0 /* the pages dimmed the top screen (the pause) */,
                      second_screen_3ds_draw);
report:;
    u64 t_pf1 = svcGetSystemTick();
    (void)spu_dt; (void)pak_dt; (void)pak_dc; (void)tex_reb_before;

    t_prev_end = t_pf1;

    /* FPS + detailed breakdown (updated every ~0.5s) */
    static u64 pf_acc = 0, cpu_acc = 0, in_acc = 0;
    pf_acc  += (t_pf1 - t_pf0);
    cpu_acc += cpu_dt;
    in_acc  += (t_in1 - t_in0);
    g_fps_frames++;
    u64 now = t_pf1;
    u64 dt = now - g_fps_last_tick;
    if (dt >= (u64)SYSCLOCK_ARM11 / 2) {
        /* the gpuprof counters span the four half-windows between two gpuprof reports; k (below)
         * is per the last half-window only -- their times need their own per-frame scale */
        static int prof_frames = 0;
        if (g_3ds_gpuprof) prof_frames += g_fps_frames;
        float secs = (float)dt / (float)SYSCLOCK_ARM11;
        float fps = (float)g_fps_frames / secs;
        float k = 1000.0f / ((float)g_fps_frames * (float)SYSCLOCK_ARM11);
        /* the "Sistema" page of the gear (ui.c's meter): where the time goes */
        char m[6][48];
        snprintf(m[0], 48, "Velocidade: %.0f%%  (%.1f fps)", fps / 59.29f * 100, fps);
        snprintf(m[1], 48, "Jogo: %.2f ms por quadro", (float)cpu_acc * k);
        snprintf(m[2], 48, "Som: %.2f ms", (float)g_3ds_spu_ticks * k);
        snprintf(m[3], 48, "Apresentação: %.2f ms", (float)(g_c3d_wait_ticks + g_c3d_top_ticks) * k);
        snprintf(m[4], 48, "Desenhos: %d   vértices: %d", c3d_last_draw_calls(), c3d_last_vertices());
        snprintf(m[5], 48, "HMBTN ReFarmed 3DS%s, %s 3DS/2DS", HMBTN_BUILD_TAG, s_new_3ds ? "New" : "Old");
        ui_meter(m);
        static int fps_log_div = 0, tex_reb_div = 0;
        if (++fps_log_div >= 4) {
            fps_log_div = 0;
            /* cpu: the game's run between frames, of it gpu (the PS1 GPU's lists -- with the
             * worker, the walk that queues them, of them rec: turning them into 3DS draws), edge,
             * spu; pf: this hook, of it interp, wait (for the presentation thread, or the 3DS
             * GPU), prep (copying the frame, of it tex: texture uploads); rt: drawing it (on the
             * presentation thread's core when there is one); gpuw: the PS1 GPU on its worker
             * core, gpuww: the game's core waiting for it, sndw: the SPU on its worker core */
            LOGI("3ds: %.1f fps | cpu=%.2fms (gpu=%.2f rec=%.2f edge=%.2f spu=%.2f) pf=%.2fms "
                 "(interp=%.2f wait=%.2f prep=%.2f tex=%.2f) rt=%.2fms rti=%.2f | draws=%d verts=%d tex=%d rebuilt=%d"
                 " gpuw=%.2f gpuww=%.2f gpuwn=%u w1=%.2f w2=%.2f w3=%.2f w4=%.2f sndw=%.2f"
                 " wblk=%.2f bl=%llu rw=%.2f rf=%u tear=%u sp=%u st=%.2f jw=%.2f drop=%u hold=%u rep=%u gap=%u bw=%u vcp=%u",
                 fps, (float)cpu_acc * k, (float)g_3ds_gpulist_ticks * k, (float)g_c3d_rec_ticks * k,
                 (float)g_3ds_edge_ticks * k, (float)g_3ds_spu_ticks * k, (float)pf_acc * k, (float)in_acc * k,
                 (float)g_c3d_wait_ticks * k, (float)g_c3d_top_ticks * k, (float)g_c3d_tex_ticks * k,
                 (float)g_c3d_bottom_ticks * k, (float)g_c3d_interp_ticks * k,
                 c3d_last_draw_calls(), c3d_last_vertices(),
                 c3d_tex_cache_count(), g_c3d_tex_rebuilds - tex_reb_div,
                 (float)g_3ds_gpuw_ticks * k, (float)g_3ds_gpuw_wait_ticks * k, (unsigned)g_3ds_gpuw_syncs,
                 (float)g_3ds_gpuw_w[1] * k, (float)g_3ds_gpuw_w[2] * k, (float)g_3ds_gpuw_w[3] * k,
                 (float)g_3ds_gpuw_w[4] * k, (float)g_3ds_sndw_ticks * k,
                 (float)g_3ds_gpuw_wblk * k,
                 (unsigned long long)(g_3ds_gpuw_syncs ? g_3ds_gpuw_bl / g_3ds_gpuw_syncs : 0),
                 (float)g_c3d_repwait_ticks * k, g_c3d_repfinish, g_c3d_tear_n,
                 g_c3d_split_n, (float)g_c3d_split_ticks * k, (float)g_c3d_join_ticks * k,
                 g_c3d_drop_n, g_c3d_hold_n, g_c3d_rep_n, g_c3d_gap_max, g_c3d_bufwait_n, g_c3d_vcopy_n);
            g_c3d_tear_n = g_c3d_split_n = 0;
            g_c3d_drop_n = g_c3d_hold_n = g_c3d_rep_n = g_c3d_gap_max = g_c3d_bufwait_n = g_c3d_vcopy_n = 0;
            tex_reb_div = g_c3d_tex_rebuilds;
            {
                /* PERF5: the texture cache per 2 s window: misses, dirty re-uploads (part: only the
                 * rows rewritten), slots grown, evictions of a texture the frame still used */
                extern unsigned g_c3d_tex_miss, g_c3d_tex_dirty, g_c3d_tex_part, g_c3d_tex_grow, g_c3d_tex_forced, g_c3d_tex_pieces;
                /* PERF16: the share of projections the GTE gave back from its cache (rtph), the
                 * GPU worker's wakes by the game's core (wk, per frame) */
                extern uint32_t g_3ds_gpuw_wakes;
                static uint32_t rtp_prev, rtph_prev, wk_prev, wk_frames_prev;
                uint32_t rtp_n = gte_projections() - rtp_prev, rtph_n = gte_projection_hits() - rtph_prev;
                uint32_t wk_fr = (uint32_t)frame_count() - wk_frames_prev;
                LOGI("3ds: texc: area=%u slots=%d miss=%u dirty=%u part=%u grow=%u forced=%u pieces=%u lin=%uKB rtph=%u%% wk=%.1f fk=%d/%d",
                     (unsigned)(g_ram[0x71AFE] | g_ram[0x71AFF] << 8), c3d_tex_cache_count(), g_c3d_tex_miss, g_c3d_tex_dirty, g_c3d_tex_part,
                     g_c3d_tex_grow, g_c3d_tex_forced, g_c3d_tex_pieces, (unsigned)(linearSpaceFree() / 1024),
                     rtp_n ? (unsigned)((uint64_t)rtph_n * 100u / rtp_n) : 0u,
                     wk_fr ? (double)(g_3ds_gpuw_wakes - wk_prev) / (double)wk_fr : 0.0,
                     g_3ds_flushk, s_flushk_err);
                rtp_prev += rtp_n; rtph_prev += rtph_n; wk_prev = g_3ds_gpuw_wakes; wk_frames_prev += wk_fr;
                g_c3d_tex_miss = g_c3d_tex_dirty = g_c3d_tex_part = g_c3d_tex_grow = g_c3d_tex_forced = g_c3d_tex_pieces = 0;
                /* PERF14: the sound's pieces stretched (or sped up), buffers that had silence in them */
                extern uint32_t g_3ds_audio_stretched, g_3ds_audio_starved, g_3ds_audio_in, g_3ds_audio_out;
                LOGI("3ds: audio: stretched=%u starved=%u in=%u out=%u", (unsigned)g_3ds_audio_stretched,
                     (unsigned)g_3ds_audio_starved, (unsigned)g_3ds_audio_in, (unsigned)g_3ds_audio_out);
                g_3ds_audio_stretched = g_3ds_audio_starved = g_3ds_audio_in = g_3ds_audio_out = 0;
                if (s_fprof) {
                    static int started;
                    if (!started) { fprof_start(); started = 1; }
                    else fprof_report();
                }
            }
            if (g_3ds_gpuprof) {
                /* PERF4: where gpu= and edge= go, per frame. exec covers everything per command
                 * (cmd_* + vk + frec), vk the recording into the slots (vkr_gp0), frec the frame
                 * records (interpolation); (w=) is the walk's share -- the rest is the
                 * interpolation replay's (core 2, rti), which runs the same code. The pairs of
                 * svcGetSystemTick they add cost core 0 -- calibrate with a gpuprof=0 run.
                 * Counts: per frame (n/todo/ncop are the last frame's). */
                float k2 = prof_frames ? 1000.0f / ((float)prof_frames * (float)SYSCLOCK_ARM11) : 0.0f;
                uint32_t pf = prof_frames ? (uint32_t)prof_frames : 1u;
                LOGI("3ds: gpuprof: exec=%.2f(w=%.2f) vk=%.2f(w=%.2f) frec=%.2f(w=%.2f) n=%u(w=%u)"
                     " poly=%u(e=%u) line=%u rect=%u fill=%u copy=%u xfer=%u env=%u"
                     " vramw=%u blk=%u fillpx=%u copypx=%u words=%u lists=%u",
                     (float)g_3ds_t_exec * k2, (float)g_3ds_t_exec_w * k2,
                     (float)g_3ds_t_vk * k2, (float)g_3ds_t_vk_w * k2,
                     (float)g_3ds_t_frec * k2, (float)g_3ds_t_frec_w * k2,
                     g_3ds_n_exec / pf, g_3ds_n_walk / pf,
                     g_3ds_n_poly / pf, g_3ds_n_poly_e / pf, g_3ds_n_line / pf, g_3ds_n_rect / pf,
                     g_3ds_n_fill / pf, g_3ds_n_copy / pf, g_3ds_n_xfer / pf, g_3ds_n_env / pf,
                     g_3ds_n_vramw / pf, g_3ds_n_vramblk / pf, g_3ds_n_fillpx / pf, g_3ds_n_copypx / pf,
                     g_3ds_n_words / pf, g_3ds_n_lists / pf);
                LOGI("3ds: eprof: hash=%.2f parts=%.2f(sel=%.2f: loop=%.2f) draw=%.2f | n=%u todo=%u ncop=%u"
                     " wp=%u cdraw=%u selit=%u seen=%u pc=%u cpol=%u coff=%u nhash=%u"
                     " cfull=%u vfast=%u vslow=%u planes=%.2f todo=%.2f seen=%.2f rv=%.2f",
                     (float)g_3ds_ef_t_hash * k2, (float)g_3ds_ef_t_parts * k2,
                     (float)g_3ds_ef_t_sel * k2, (float)g_3ds_ef_t_selloop * k2,
                     (float)g_3ds_ef_t_draw * k2,
                     g_3ds_ef_n, g_3ds_ef_ntodo, g_3ds_ef_ncopies,
                     g_3ds_ef_wdrawn / pf, g_3ds_ef_cdrawn / pf, g_3ds_ef_sel_iter / pf,
                     g_3ds_ef_seen / pf, g_3ds_ef_pc / pf, g_3ds_ef_cpol / pf, g_3ds_ef_coff / pf,
                     g_3ds_ef_nhash / pf,
                     g_3ds_ef_cfull / pf, g_3ds_ef_vfast / pf, g_3ds_ef_vslow / pf,
                     (float)g_3ds_ef_t_planes * k2, (float)g_3ds_ef_t_todo * k2,
                     (float)g_3ds_ef_t_seen * k2, (float)g_3ds_ef_t_rv * k2);
                g_3ds_t_exec = g_3ds_t_vk = g_3ds_t_frec = 0;
                g_3ds_t_exec_w = g_3ds_t_vk_w = g_3ds_t_frec_w = 0;
                g_3ds_n_exec = g_3ds_n_walk = 0;
                g_3ds_n_poly = g_3ds_n_line = g_3ds_n_rect = g_3ds_n_fill = g_3ds_n_copy = g_3ds_n_xfer = g_3ds_n_env = 0;
                g_3ds_n_poly_e = g_3ds_n_line_e = g_3ds_n_rect_e = g_3ds_n_fill_e = g_3ds_n_copy_e = 0;
                g_3ds_n_vramw = g_3ds_n_vramblk = g_3ds_n_fillpx = g_3ds_n_copypx = 0;
                g_3ds_n_words = g_3ds_n_lists = 0;
                g_3ds_ef_t_hash = g_3ds_ef_t_parts = g_3ds_ef_t_sel = g_3ds_ef_t_draw = 0;
                g_3ds_ef_n = g_3ds_ef_ntodo = g_3ds_ef_wdrawn = g_3ds_ef_ncopies = g_3ds_ef_cdrawn = g_3ds_ef_nhash = 0;
                g_3ds_ef_sel_iter = g_3ds_ef_seen = g_3ds_ef_pc = g_3ds_ef_cpol = g_3ds_ef_coff = 0;
                g_3ds_ef_cfull = g_3ds_ef_vfast = g_3ds_ef_vslow = 0;
                g_3ds_ef_t_planes = g_3ds_ef_t_todo = g_3ds_ef_t_seen = g_3ds_ef_t_rv = g_3ds_ef_t_selloop = 0;
                prof_frames = 0;
            }
        }
        g_3ds_spu_ticks = 0;
        g_3ds_gpulist_ticks = g_3ds_edge_ticks = 0;
        g_c3d_rec_ticks = g_c3d_tex_ticks = g_c3d_wait_ticks = g_c3d_top_ticks = g_c3d_bottom_ticks = g_c3d_interp_ticks = g_c3d_repwait_ticks = g_c3d_split_ticks = g_c3d_join_ticks = 0;
        g_3ds_gpuw_ticks = g_3ds_gpuw_wait_ticks = g_3ds_sndw_ticks = 0;
        g_3ds_gpuw_syncs = 0;
        g_3ds_gpuw_w[1] = g_3ds_gpuw_w[2] = g_3ds_gpuw_w[3] = g_3ds_gpuw_w[4] = 0;
        g_3ds_gpuw_wblk = g_3ds_gpuw_bl = 0;
        g_fps_frames = 0;
        pf_acc = cpu_acc = in_acc = 0;
        g_fps_last_tick = now;
    }
}

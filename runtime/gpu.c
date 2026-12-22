/*
 * gpu.c - PlayStation GPU (CXD8561, "v2") reimplementation.
 *
 *   - GP0 command FIFO / parameter assembly, polylines, VRAM transfers
 *   - GP1 display control, GPUSTAT, GPUREAD (incl. GP1(10h) info latch)
 *   - exact software rasterizer drawing into the 1024x512 16-bit VRAM
 *
 * Written from the psx-spx GPU documentation. The rasterization rules are
 * the ones of the real hardware:
 *
 *   Polygons: triangles are sorted by Y; edges are walked in 32.32 fixed
 *   point (start fraction = 1 - 2^-21, slopes rounded away from zero), so a
 *   pixel (x,y) is covered when the integer sample point (x,y) lies inside
 *   the triangle with a top-left fill convention (left/top edges inclusive,
 *   right/bottom exclusive).  Colour/UV interpolants are set up from the
 *   vertex deltas with 12 fractional bits (truncating division), stored as
 *   8.24 values starting at the "core" (left-most) vertex plus 0.5, and
 *   evaluated per pixel with wrapping 32-bit arithmetic.  Quads are drawn as
 *   triangles (v0,v1,v2) and (v1,v2,v3).
 *
 *   Lines: DDA in 32.32 fixed point over max(|dx|,|dy|)+1 pixels, both end
 *   points inclusive, colour in 20.12.
 *
 *   Rectangles: no dithering, texture coordinates stepped per pixel (8-bit
 *   wrap, then texture window), optional X/Y flip (GP0(E1h) bits 12/13).
 *
 * All commands complete instantly. All state, including VRAM, lives in one
 * static struct so it can be saved/restored with memcpy.
 */
#include "gpu.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>
#include "workers.h"
#ifdef __3DS__
/* PERF18: newlib's lrintf is a call that rounds through 2^23 by the FPSCR's rounding mode; the
 * VFP's vcvtr rounds by that same mode, and saturates (NaN to 0) as lrintf's own (long) cast does
 * past 2^31: the same integer for every float, in two instructions, inline (the worker's and the
 * interpolation replay's polygons, a few per vertex). */
static inline __attribute__((always_inline)) long hm_lrintf(float x)
{
    float t;
    long r;
    __asm__("vcvtr.s32.f32 %0, %1" : "=t"(t) : "t"(x));
    __asm__("vmov %0, %1" : "=r"(r) : "t"(t));
    return r;
}
#define lrintf hm_lrintf
#endif
#ifdef __3DS__
#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
#include "gpuw.h"   /* the GPU worker (PERF3): gpu_vram syncs with it (only this copy of the file) */
#endif
#endif
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
/* PERF4: the fine breakdown of gpu= (the DMA list walk) and edge=, behind hmbtn.ini [3ds] gpuprof=1
 * (platform_3ds.c). Only this copy of the file counts: the interpolation replay (gpu_replay.c,
 * core 2) is rti, not part of gpu=. The svcGetSystemTick pairs cost core 0 (calibrate against a
 * gpuprof=0 run). g_3ds_ef_active (edgefill.c): 1 while the edge copies are drawn, so their share
 * of the commands is told apart from the game's. */
#include <3ds.h>
extern int g_3ds_gpuprof;
extern int g_3ds_ef_active;
extern int g_3ds_walk_active;   /* dma.c: 1 while a DMA list is walked -- the commands of core 0's gpu= */
uint64_t g_3ds_t_exec, g_3ds_t_vk, g_3ds_t_frec;
/* the walk's share: gpu_render_interp replays the recorded commands on the presentation thread
 * (core 2, rti) through this same copy of the file, so the totals mix the two -- the walk split
 * tells core 0's gpu= from it (the replay never walks a list) */
uint64_t g_3ds_t_exec_w, g_3ds_t_vk_w, g_3ds_t_frec_w;
uint32_t g_3ds_n_exec, g_3ds_n_walk;
uint32_t g_3ds_n_poly, g_3ds_n_line, g_3ds_n_rect, g_3ds_n_fill, g_3ds_n_copy, g_3ds_n_xfer, g_3ds_n_env;
uint32_t g_3ds_n_poly_e, g_3ds_n_line_e, g_3ds_n_rect_e, g_3ds_n_fill_e, g_3ds_n_copy_e;
uint32_t g_3ds_n_vramw, g_3ds_n_vramblk, g_3ds_n_fillpx, g_3ds_n_copypx;
/* count one command of class c (1=polygon 2=line 3=rect 4=fill 5=copy), main or edge */
static inline void gp4_count(int c)
{
    if (!g_3ds_gpuprof)
        return;
    if (g_3ds_ef_active) {
        if (c == 1) g_3ds_n_poly_e++;
        else if (c == 2) g_3ds_n_line_e++;
        else if (c == 3) g_3ds_n_rect_e++;
        else if (c == 4) g_3ds_n_fill_e++;
        else g_3ds_n_copy_e++;
    } else {
        if (c == 1) g_3ds_n_poly++;
        else if (c == 2) g_3ds_n_line++;
        else if (c == 3) g_3ds_n_rect++;
        else if (c == 4) g_3ds_n_fill++;
        else g_3ds_n_copy++;
    }
}
#define GP4_COUNT(c) gp4_count(c)
#define GP4_XFER() do { if (g_3ds_gpuprof) g_3ds_n_xfer++; } while (0)
#define GP4_ENV()  do { if (g_3ds_gpuprof) g_3ds_n_env++; } while (0)
#else
#define GP4_COUNT(c) ((void)0)
#define GP4_XFER() ((void)0)
#define GP4_ENV() ((void)0)
#endif
/* Experiment: parallel-psx (vk/) draws the picture shown (renderer = vulkan); hooks in the GPU,
 * the second view's (gpu_view2.c) and the replay copies that redraw their in-between pictures
 * (gpu_replay.c, gpu_view2_replay1.c: GPU_VK_REPLAY; they don't draw on the CPU then) */
#if defined(HMBTN_VULKAN) && ((!defined(GPU_REPLAY) && !defined(GPU_BAND)) || defined(GPU_VK_REPLAY))
#include "vk/vk_renderer.h"
#define VK_MAIN 1
/* the second view's copies (GPU_VK_SET 4) use renderers of their own: their calls switch to them */
#ifdef GPU_VK_SET
#define VK(call) do { int vk_o_ = vkr_enter(GPU_VK_SET); call; vkr_target(vk_o_); } while (0)
#else
#define GPU_VK_SET 0
#define VK(call) call
#endif
#define CPU_DRAW (!g_vk_cpu_off && !(g_vk && replaying))
#define VK_TAGS (g_vk && g_sprite_tags)     /* the sprite / HUD tags move what Vulkan draws */
#define VK_ON g_vk
#else
#define VK_MAIN 0
#define CPU_DRAW 1
#define VK_TAGS 0
#define VK_ON 0
#endif
#ifdef __SSE2__
#include <emmintrin.h>
#endif

#define VRAM_W 1024
#define VRAM_H 512

/* Emulate the GPU's CLUT cache: the palette is only (re)loaded from VRAM when
 * a textured primitive uses a different CLUT/colour-depth than the previous
 * one, or after GP0(01h)/GP1(00h)/GP1(01h). Set to 0 to always reload. */
#ifndef GPU_EMULATE_CLUT_CACHE
#define GPU_EMULATE_CLUT_CACHE 1
#endif

#define CLUT_TAG_INVALID 0xFFFFFFFFu

enum {
    GP0_STATE_COMMAND = 0,   /* accumulating command words */
    GP0_STATE_VRAM_WRITE,    /* GP0(A0h) data words */
    GP0_STATE_POLYLINE       /* GP0(48h..5Fh) further vertices */
};

typedef struct {
    int32_t x, y;
    int32_t r, g, b;
} LinePt;

typedef struct {
    uint16_t vram[VRAM_W * VRAM_H];

    /* ---- GP0 command assembly ---- */
    uint32_t cmd[16];
    int32_t  cmd_count;
    int32_t  cmd_need;
    int32_t  gp0_state;

    /* polyline continuation */
    uint32_t pl_op;
    uint32_t pl_words[2];
    int32_t  pl_count;
    LinePt   pl_prev;

    /* CPU -> VRAM transfer */
    int32_t  wr_x, wr_y, wr_w, wr_h, wr_cx, wr_cy;
    /* VRAM -> CPU transfer */
    int32_t  rd_active;
    int32_t  rd_x, rd_y, rd_w, rd_h, rd_cx, rd_cy;
    uint32_t read_latch;

    /* ---- GP0(E1h) draw mode ---- */
    uint32_t tp_x;          /* texture page base X in halfwords (0..960) */
    uint32_t tp_y;          /* texture page base Y in lines (0/256) */
    uint32_t abr;           /* semi-transparency mode */
    uint32_t tex_mode;      /* 0=4bpp 1=8bpp 2,3=15bpp */
    uint32_t dither;
    uint32_t dfe;           /* drawing to display area allowed */
    uint32_t tex_disable;
    uint32_t flip_x, flip_y;

    /* ---- GP0(E2h) texture window ---- */
    uint32_t tww, twh, twx, twy;
    uint32_t tw_and_u, tw_or_u, tw_and_v, tw_or_v;

    /* ---- GP0(E3h..E5h) ---- */
    int32_t  clip_x0, clip_y0, clip_x1, clip_y1;
    int32_t  offs_x, offs_y;

    /* ---- GP0(E6h) ---- */
    uint32_t mask_set;      /* 0 or 0x8000 */
    uint32_t mask_check;    /* 0 or 0x8000 */

    /* ---- CLUT cache ---- */
    uint32_t clut_tag;
    uint16_t clut[256];

    /* ---- GP1 ---- */
    uint32_t irq;
    uint32_t display_off;
    uint32_t dma_dir;
    uint32_t disp_x, disp_y;
    uint32_t h_start, h_end;
    uint32_t v_start, v_end;
    uint32_t disp_mode;     /* GP1(08h) bits 0-7 */
    uint32_t tex_disable_allow;

    /* ---- timing ---- */
    uint32_t field;         /* interlace field currently displayed */
    uint32_t line_parity;   /* GPUSTAT.31 for non-interlaced modes */
} GpuState;

static GpuState S;

/* Draw targets. Everything is drawn into the native VRAM (exact: the game reads it back
 * and textures come from it). With upscaling, everything is drawn a second time into an
 * n-times larger copy that is only used for display; polygons are rasterized at the higher
 * resolution, sprites/lines/transfers are block-scaled. Textures always come from native VRAM. */
typedef struct {
    uint16_t *buf;
    uint32_t sh, xm, ym;            /* log2 row stride, coordinate wrap masks */
    int32_t  n;                     /* scale (1 = native VRAM) */
    uint8_t  dcol[4096];            /* dither column for x: (x / n) & 3 */
    uint16_t *tag;                  /* upscaled copy: per pixel, what drew it last (see under) */
    double *qpl;                    /* ... per tag, a 3D polygon's plane of 1/w over native pixels (seams) */
    double dnear;                   /* experiment (HMBTN_DEPTHTEST): depth test, 0 = off (see plot_t) */
    uint16_t *lo;                   /* upscaled copy, true colour: per pixel, the bits below the 15 (tc_store) */
} Target;
/* Depth test layers (as DuckStation's PGXP depth buffer): the game draws back to front, so a solid 3D
 * polygon at least DT_LAYER farther on average than the one before starts a new layer (the next frame,
 * or water drawn over a river bank on purpose): what was drawn before it no longer hides anything.
 * dt_clear: that polygon's tag | 0x10000 (0: none yet). Vulkan: vk_renderer.cpp dt_layer. */
#define DT_LAYER 4096.0f
static uint32_t dt_clear;
static float dt_last_w = 1e30f;
/* The depth test's planes are per triangle: a quad's second triangle (v1 v2 v3) has its own plane at
 * QPL2 + 3 * tag (quads are often bent: one plane for both put the river bank's quads in front of the
 * water drawn over them). dt_tri: the triangle being drawn. */
#define QPL2 (0x4000 * 3)
static int dt_tri;
/* the plane of 1/w over native pixels through (x, y, w) three times; 0: degenerate */
static int plane3(double *pl, double ax, double ay, double aw, double bx, double by, double bw,
                  double cx, double cy, double cw)
{
    const double x1 = bx - ax, y1 = by - ay, x2 = cx - ax, y2 = cy - ay, den = x1 * y2 - x2 * y1;
    double q0, q1, q2;
    if (aw <= 0.0 || bw <= 0.0 || cw <= 0.0 || den == 0.0)
        return 0;
    q0 = 1.0 / aw;
    q1 = 1.0 / bw - q0;
    q2 = 1.0 / cw - q0;
    pl[1] = (q1 * y2 - q2 * y1) / den;
    pl[2] = (x1 * q2 - x2 * q1) / den;
    pl[0] = q0 - pl[1] * ax - pl[2] * ay;
    return 1;
}
static void dt_layer(float avg_w, uint32_t tag)
{
    if (avg_w - dt_last_w >= DT_LAYER)
        dt_clear = 0x10000u | (tag & 0x3FFFu);
    dt_last_w = avg_w;
}
static Target TN = { S.vram, 10, 1023, 511, 1, { 0 } };
static Target TH;                   /* upscaled copy; buf == NULL when off */
/* Cracks: models that meet (a wall on the ground, ground tiles, a fence post on the ground) are
 * often not closed in 3D, and their corners only meet on the console's whole-pixel grid. At their
 * precise positions what was drawn before them shows through. So each pixel of the upscaled copy
 * has a tag: what drew it last (a fill, a 3D polygon or anything else, TAG_*) and when (a sequence
 * number of the commands); see-through pixels leave it. Where a fill (the screen clear) still
 * shows, a 3D polygon is drawn a second time as the console draws it, at its whole-pixel corners
 * and native resolution, each of its pixels only onto those of the n x n it covers (under,
 * plot_under): what the console shows there. They keep their tag, so a later polygon's second
 * drawing goes over them too, as on the console. Where something drawn before shows (the ground
 * through a door frame), seam_pass fills the gap when the picture is shown. */
#define TAG_FILL 0x4000u
#define TAG_3D 0x8000u
#define TAG_KIND(t) ((t) & 0xC000u)
static int under;
static uint16_t cur_tag, tag_seq;      /* the tag of what is being drawn */
/* Where textures and CLUTs are read: this GPU's own, except in a band worker's copy (gpu_band1.c
 * ...), which draws the GPU's polygons with the GPU's native VRAM and each polygon's CLUT. */
static const uint16_t *tex_vram = S.vram;
static const uint16_t *tex_clut = S.clut;
/* A band worker's copy draws the polygons' upscaled rows in stripe band_k of band_nb: stripes of
 * BAND_STRIPE rows taken in turn, so each worker gets about as much of the picture (sky or ground)
 * as the others. band_nb 0: all rows. */
#define BAND_STRIPE 8u
static int band_k, band_nb;

static inline int band_row(int32_t y)
{
    return !band_nb || (int)(((uint32_t)y / BAND_STRIPE) % (uint32_t)band_nb) == band_k;
}

/* PGXP shadow RAM: one entry per RAM word, used while the word still holds the tagged value
 * (w = 0: no precise position; w < 0: sprite tag, below). cmd_addr: RAM address of each word
 * in S.cmd. */
int g_pgxp, g_pgxp_persp;
int g_pgxp_cracks;                  /* close the cracks between models (under, seams); before gpu_set_upscale */
#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
double g_depth_margin;              /* the depth test's margin (0: off), one for every copy of the GPU */
int g_truecolor;                    /* shading in 8 bits a channel in the upscaled copy (tc_store) */
#endif
uint32_t g_gp0_addr = 0xFFFFFFFFu;
#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* The second view (p2view.c): what the GPU is sent goes to its copy (gpu_view2.c) too
 * (g_gpu_route 1), or only there (2: the farm's frame run once more for the second view) */
#define GPU_ROUTED 1
int g_gpu_route;
#define ROUTE(call) do { if (g_gpu_route) { view2_##call; if (g_gpu_route == 2) return; } } while (0)
/* What a frame's build tells the GPU about its lists (PGXP words, sprite tags and anchors, the
 * camera): when the second GPU draws lists its own run built (g_view2_built), the game's build of
 * the same RAM must not overwrite them (its vertices are the first view's: seams) */
int (*g_view2_built)(void);
#define ROUTE_BUILD(call) do { if (g_gpu_route == 2 || (g_gpu_route && !(g_view2_built && g_view2_built()))) \
                                   view2_##call; \
                               if (g_gpu_route == 2) return; } while (0)
#else
#define ROUTE(call) ((void)0)
#define ROUTE_BUILD(call) ((void)0)
#endif
typedef struct { uint32_t value; float x, y, w; int16_t cx, cy; float z; } PgxpWord;   /* z: sprite anchor depth */
static PgxpWord pgxp_mem[0x200000 / 4];
static uint32_t cmd_addr[16];
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* PERF10: with the GPU worker (gpuw.c) the PGXP words of a command are the ones its words had when
 * the game's core queued them (the ring carries them: gpu_pgxp_copy), not pgxp_mem when the worker
 * gets to them, which the game's next build may have changed */
static PgxpWord cmd_pw[16];
const void *g_gp0_pw;                   /* the worker: the PGXP word queued with the next GP0 word */
size_t gpu_pgxp_word_size(void) { return sizeof(PgxpWord); }
void gpu_pgxp_copy(uint32_t addr, void *dst) { memcpy(dst, &pgxp_mem[(addr & 0x1FFFFCu) >> 2], sizeof(PgxpWord)); }
const void *gpu_pgxp_base(void) { return pgxp_mem; }   /* PERF15: gpuw.c copies a packet's words inline */
static inline const PgxpWord *pgw(int k)
{
    return gpuw_on() ? &cmd_pw[k] : &pgxp_mem[(cmd_addr[k] & 0x1FFFFCu) >> 2];
}
#elif defined(__3DS__) && defined(GPU_REPLAY)
/* PERF18: the interpolation replay (gpu_replay_run, the presentation thread) reads a command's
 * PGXP words where the record holds them, as the worker reads cmd_pw, instead of copying each of
 * them into this copy's 12 MB pgxp_mem first and reading it back from there: the words it reads
 * are the command's own vertex words (pgxp_words), the ones it copied, at addresses of their own
 * (the command's words in RAM) -- the same word either way. */
static const PgxpWord *rp_pw;           /* the record's PGXP words of the command being replayed */
static inline const PgxpWord *pgw(int k)
{
    return &rp_pw[k];
}
#else
static inline const PgxpWord *pgw(int k)
{
    return &pgxp_mem[(cmd_addr[k] & 0x1FFFFCu) >> 2];
}
#endif

void gpu_pgxp_store(uint32_t addr, uint32_t value, int ok, float x, float y, float w)
{
    ROUTE_BUILD(gpu_pgxp_store(addr, value, ok, x, y, w));
    uint32_t i = (addr & 0x1FFFFCu) >> 2;
    pgxp_mem[i].value = value;
    pgxp_mem[i].x = x;
    pgxp_mem[i].y = y;
    pgxp_mem[i].w = ok ? w : 0.0f;
}

static int pgxp_lookup(uint32_t addr, uint32_t value, float *x, float *y, float *w)
{
    uint32_t i = (addr & 0x1FFFFCu) >> 2;
    if (addr == 0xFFFFFFFFu || pgxp_mem[i].w <= 0.0f || pgxp_mem[i].value != value)
        return 0;
    *x = pgxp_mem[i].x;
    *y = pgxp_mem[i].y;
    *w = pgxp_mem[i].w;
    return 1;
}

/* the same for word k of the command being run (cmd_addr / pgw) */
static int pgxp_lookup_k(int k, uint32_t value, float *x, float *y, float *w)
{
    const PgxpWord *t = pgw(k);
    if (cmd_addr[k] == 0xFFFFFFFFu || t->w <= 0.0f || t->value != value)
        return 0;
    *x = t->x;
    *y = t->y;
    *w = t->w;
    return 1;
}

#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
static int gp0_cmd_len(uint32_t op);
/* Smooth shading (smoothshading = 1, needs PGXP): some models give each polygon a colour of its own
 * (flat, or its corners' own), and neighbours meet in a hard step: the summit's rock plateau is
 * squares of 7Bh and 66h, flat. Before the GPU walks a list (gpu_smooth_scan, from dma.c), each
 * solid textured 3D polygon of it leaves its colour and its facing (the normal of its corners put
 * back into view space with the GTE's projection) at its corners: where the GTE put a point (PGXP
 * x, y, depth, bit for bit: the same point of the model), in the same texture and CLUT. When it is
 * drawn (sm_poly), each corner gets the average of the polygons there that face within SM_COS of
 * it, and the polygon becomes a gouraud one, so a ground of squares fades from one to the next;
 * the walls of a house, at an angle, keep their steps. So does a corner whose colours (of those)
 * differ by more than SM_SPREAD in a channel: a lighting edge. The in-between pictures redraw the
 * frame's commands as recorded, smoothed already. */
int g_smooth_shading;
#define SM_SIZE 8192                /* corners in a list (a power of 2); past 3/4 full the rest stay as they are */
#define SM_FACES 8                  /* polygons a corner keeps; any more keep their own colour there */
#define SM_SPREAD 32                /* ponytail: one guess for every model (the rock's step is 21); a setting if one needs it */
#define SM_COS 0.707f               /* 45 degrees: the crease angle (a 3D tool's auto smooth), one for every model too */
typedef struct { float n[3]; uint32_t c; } SmFace;
typedef struct { uint32_t k[4], gen; int n; SmFace f[SM_FACES]; } SmCorner;
/* PERF10: a list's table, as gpu_smooth_scan made it: the scan fills sm_b, the polygons read sm_c
 * (the same table; with the GPU worker, the scan runs on the game's core as the list is queued,
 * into one of two tables, and the worker takes it up at the list: gpu_smooth_use) */
typedef struct { SmCorner tab[SM_SIZE]; uint32_t gen, used; float h, ox, oy; } SmTable;
static SmTable sm_t0;                   /* zero (bss); the scan sets h before a polygon reads it */
static SmTable *sm_tabs[2] = { &sm_t0, NULL };
static SmTable *sm_b = &sm_t0, *sm_c = &sm_t0;

/* the corners of a polygon command (w: its words, a: their RAM addresses) that takes part: keys
 * k (x, y, depth, page and CLUT), the word index of each corner's colour (ci) and its position
 * (xi), its normal in view space (nrm; 0 when it has no area) */
static int sm_corners(const SmTable *T, const uint32_t *w, const uint32_t *a, uint32_t k[4][4], int *ci, int *xi,
                      float *nrm)
{
    uint32_t op = w[0] >> 24, mat = 0;
    int gouraud = (op >> 4) & 1, nv = (op & 8) ? 4 : 3, i, idx = 0;
    float v[4][3], e[2][3], len;
    if ((op >> 5) != 1 || (op & 7) != 4)    /* textured, solid, modulated */
        return 0;
    for (i = 0; i < nv; i++) {
        float x, y, d;
        ci[i] = i == 0 || gouraud ? idx++ : 0;
        xi[i] = idx++;
        if (i == 0)
            mat = w[idx] >> 16;             /* CLUT */
        else if (i == 1)
            mat |= (w[idx] >> 16 & 0x1FFu) << 16;     /* page and depth */
        idx++;
        if (!(a == cmd_addr ? pgxp_lookup_k(xi[i], w[xi[i]], &x, &y, &d) : pgxp_lookup(a[xi[i]], w[xi[i]], &x, &y, &d)))
            return 0;
        memcpy(&k[i][0], &x, 4);
        memcpy(&k[i][1], &y, 4);
        memcpy(&k[i][2], &d, 4);
        v[i][0] = (x - T->ox) * d / T->h;   /* ponytail: widescreen's wider x left in; it bends the angles a little */
        v[i][1] = (y - T->oy) * d / T->h;
        v[i][2] = d;
    }
    for (i = 0; i < 3; i++) {
        e[0][i] = v[1][i] - v[0][i];
        e[1][i] = v[2][i] - v[0][i];
    }
    nrm[0] = e[0][1] * e[1][2] - e[0][2] * e[1][1];
    nrm[1] = e[0][2] * e[1][0] - e[0][0] * e[1][2];
    nrm[2] = e[0][0] * e[1][1] - e[0][1] * e[1][0];
    len = sqrtf(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
    for (i = 0; i < 3; i++)
        nrm[i] = len > 0.0f ? nrm[i] / len : 0.0f;
    for (i = 0; i < nv; i++)
        k[i][3] = mat;
    return nv;
}

static SmCorner *sm_find(SmTable *T, const uint32_t *k, int add)
{
    uint32_t h = (k[0] * 0x9E3779B1u) ^ (k[1] * 0x85EBCA77u) ^ (k[2] * 0xC2B2AE3Du) ^ (k[3] * 0x27D4EB2Fu);
    for (h ^= h >> 15;; h++) {
        SmCorner *e = &T->tab[h & (SM_SIZE - 1)];
        if (e->gen != T->gen) {
            if (!add || T->used >= SM_SIZE * 3 / 4)
                return NULL;
            T->used++;
            memcpy(e->k, k, sizeof e->k);
            e->gen = T->gen;
            e->n = 0;
            return e;
        }
        if (!memcmp(e->k, k, sizeof e->k))
            return e;
    }
}

void gpu_smooth_scan(uint32_t addr, const uint8_t *ram, uint32_t h, int32_t ofx, int32_t ofy)
{
    int guard = 0;
    SmTable *T = sm_b;
    if (++T->gen == 0)              /* every entry is stale again */
        memset(T->tab, 0, sizeof T->tab), T->gen = 1;
    T->used = 0;
    T->h = h ? (float)h : 1.0f;
    T->ox = (float)ofx / 65536.0f;
    T->oy = (float)ofy / 65536.0f;
    for (;;) {
        uint32_t hdr, cnt, k = 0;
        memcpy(&hdr, ram + (addr & 0x1FFFFC), 4);
        cnt = hdr >> 24;
        while (k < cnt) {
            uint32_t w[16], a[16], key[4][4], op;
            int len, i, nv, ci[4], xi[4];
            float nrm[3];
            memcpy(&op, ram + ((addr + 4 + k * 4) & 0x1FFFFC), 4);
            op >>= 24;
            len = gp0_cmd_len(op);
            if (k + (uint32_t)len > cnt || ((op >> 5) == 2 && (op & 8)) || (op >> 5) == 5)
                break;      /* a polyline (its own length), a load (its pixels follow) */
            for (i = 0; i < len; i++) {
                a[i] = (addr + 4 + (k + (uint32_t)i) * 4) & 0x1FFFFC;
                memcpy(&w[i], ram + a[i], 4);
            }
            nv = sm_corners(T, w, a, key, ci, xi, nrm);
            for (i = 0; i < nv; i++) {
                SmCorner *e = sm_find(T, key[i], 1);
                if (e && e->n < SM_FACES) {
                    memcpy(e->f[e->n].n, nrm, sizeof nrm);
                    e->f[e->n++].c = w[ci[i]] & 0xFFFFFFu;
                }
            }
            k += (uint32_t)len;
        }
        if (hdr & 0x800000 || ++guard > 0x100000)
            break;
        addr = hdr & 0x1FFFFC;
    }
}

/* p (S.cmd, with cmd_addr) with its corners' averages, as a gouraud polygon: in a buffer of its own,
 * and cmd_addr moved along; or p when nothing changes */
static const uint32_t *sm_poly(const uint32_t *p)
{
    static uint32_t out[12];
    uint32_t key[4][4], col[4], na[12], op = p[0] >> 24;
    int ci[4], xi[4], nv, i, j, ch, changed = 0, o = 0;
    float nrm[3];
    if (!sm_c->used || !(nv = sm_corners(sm_c, p, cmd_addr, key, ci, xi, nrm)))
        return p;
    for (i = 0; i < nv; i++) {
        const SmCorner *e = sm_find(sm_c, key[i], 0);
        uint32_t sum[3] = { 0, 0, 0 }, n = 0, c = 0;
        int lo[3] = { 255, 255, 255 }, hi[3] = { 0, 0, 0 };
        col[i] = p[ci[i]] & 0xFFFFFFu;
        for (j = 0; e && j < e->n; j++) {   /* the polygons there facing the same way */
            const SmFace *f = &e->f[j];
            if (fabsf(nrm[0] * f->n[0] + nrm[1] * f->n[1] + nrm[2] * f->n[2]) < SM_COS)
                continue;
            for (ch = 0; ch < 3; ch++) {
                int v = (int)(f->c >> (8 * ch) & 0xFFu);
                sum[ch] += (uint32_t)v;
                lo[ch] = v < lo[ch] ? v : lo[ch];
                hi[ch] = v > hi[ch] ? v : hi[ch];
            }
            n++;
        }
        if (n < 2 || hi[0] - lo[0] > SM_SPREAD || hi[1] - lo[1] > SM_SPREAD || hi[2] - lo[2] > SM_SPREAD)
            continue;
        for (ch = 0; ch < 3; ch++)
            c |= (sum[ch] + n / 2) / n << (8 * ch);
        changed |= c != col[i];
        col[i] = c;
    }
    if (!changed)
        return p;
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
    PgxpWord npw[12];
    memset(npw, 0, sizeof npw);
#define SM_PW(dst, src) (npw[dst] = cmd_pw[src])
#else
#define SM_PW(dst, src) ((void)0)
#endif
    for (i = 0; i < nv; i++) {      /* colour, position, texture coordinate */
        out[o] = col[i] | (i == 0 ? (op | 0x10u) << 24 : 0);
        if (i == 0) SM_PW(o, 0);
        na[o++] = i == 0 ? cmd_addr[0] : 0xFFFFFFFFu;
        out[o] = p[xi[i]];
        SM_PW(o, xi[i]);
        na[o++] = cmd_addr[xi[i]];
        out[o] = p[xi[i] + 1];
        SM_PW(o, xi[i] + 1);
        na[o++] = cmd_addr[xi[i] + 1];
    }
    memcpy(cmd_addr, na, (size_t)o * sizeof *na);
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
    memcpy(cmd_pw, npw, (size_t)o * sizeof *npw);
#endif
#undef SM_PW
    return out;
}

#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* PERF10 (gpuw.c): the scan into table t (the game's core), the polygons from table t (the worker) */
int gpu_smooth_scan_into(int t, uint32_t addr, const uint8_t *ram, uint32_t h, int32_t ofx, int32_t ofy)
{
    if (!sm_tabs[t]) {
        sm_tabs[t] = calloc(1, sizeof(SmTable));
        if (!sm_tabs[t]) return 0;
        sm_tabs[t]->h = 1.0f;
    }
    sm_b = sm_tabs[t];
    gpu_smooth_scan(addr, ram, h, ofx, ofy);
    return 1;
}
void gpu_smooth_use(int t)
{
    if (sm_tabs[t]) sm_c = sm_tabs[t];
}
#endif
#endif

/* Sprites at projected points: anchors of the current and previous frame (by whole-pixel
 * position) with their sub-pixel offset, depth scale and scale centre (the projected point;
 * differs from x, y for an alias), the anchor selected for the sprite being built, and its
 * shift in the upscaled copy while drawing (target pixels). Sprite tags live in pgxp_mem:
 * x, y = offset, w = -scale, cx, cy = scale centre. */
typedef struct { float dx, dy, s, z; int16_t cx, cy; } SpriteMap;   /* z: the anchor's depth */
static struct { int16_t x, y; SpriteMap m; uint32_t gen; } anchors[1024];
static uint32_t anchor_gen = 1;
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
#define GPUW_SPLIT 1
/* PERF10: with the GPU worker (gpuw.c) the commands run on another core, behind the game's. What
 * the game's code builds (sprite anchors, tags, the camera) is timed by build_gen, the VBlank count
 * as the game's core queues them (gpu_build_vblank, from the VBlank's wrap); anchor_gen is the
 * one the commands are drawn in (gpu_vblank, on the worker). Without the worker both move on
 * together, as the one count they were. */
static uint32_t build_gen = 1;
void gpu_build_vblank(void) { build_gen++; }
#define BGEN build_gen
int g_gpu_rec_dirty;        /* the player's anchor or the camera changed: gpuw.c queues them (gpu_rec_snap) */
#define REC_DIRTY() (g_gpu_rec_dirty = 1)
#else
#define REC_DIRTY() ((void)0)
#define GPUW_SPLIT 0
#define BGEN anchor_gen
#endif
static SpriteMap sprite_map;
/* Depth scaling reference: the camera's distance to the player's level (the depth where the
 * projection centre's ray meets it), measured while the camera follows the player (the player's
 * anchor at the projection centre), smoothed, and kept as it is otherwise: in cutscenes, at the
 * edges of a map, while changing areas, and for the player's shadow below it while it jumps.
 * 0: not measured yet (each anchor's own level is used). */
static float ref_z;
static SpriteMap player_map;        /* the player's anchor (its own level), for what it holds */
static float player_zc;             /* ... the depth of its level, and when it was projected */
static uint32_t player_gen;
static SpriteMap farmer2_map;       /* the same for the second farmer (p2.c), drawn by the player's routine */
static float farmer2_zc;
static uint32_t farmer2_gen;
static int32_t sprite_ox, sprite_oy;
static float line_sq = 1.0f;        /* HUD line in widescreen: squeezed by line_sq about line_c */
static int32_t line_c;
/* Widescreen: a frame draws the world first and the HUD last, so once a HUD-tagged primitive was
 * drawn this frame, untagged rectangles and lines are HUD too (the dialogue arrow and the bag's
 * item slots come from shared sprite routines), except ones covering the whole width (the menus'
 * full-screen dimming). Reset at every VBlank. */
static int hud_after;
int g_sprite_tags, g_sprite_on, g_sprite_depth, g_hud_call, g_held_call, g_item_call, g_menu_tile;
#define HUD_CX INT16_MIN            /* scale centre of HUD tags: the middle of the drawing area */
#define MENU_CX (INT16_MIN + 1)     /* tag of a full-screen menu's background tile */
#define HUD_RIGHT_CX (INT16_MIN + 2)    /* a HUD tag kept at the right edge (the clock) */
#define IS_HUD(cx) ((cx) == HUD_CX || (cx) == HUD_RIGHT_CX)
static const PgxpWord hud_word = { 0, 0.0f, 0.0f, -1.0f, HUD_CX, 0, 0.0f };   /* a HUD tag */
float g_sprite_ws = 1.0f;

static uint32_t anchor_slot(int x, int y)
{
    return ((uint32_t)(x * 73856093) ^ (uint32_t)(y * 19349663)) & 1023u;
}

static void anchor_set(int x, int y, const SpriteMap *m)
{
    uint32_t i = anchor_slot(x, y);
    anchors[i].x = (int16_t)x;
    anchors[i].y = (int16_t)y;
    anchors[i].m = *m;
    anchors[i].gen = BGEN;
}

void gpu_sprite_anchor(int x, int y, float dx, float dy, float s, float z, int player)
{
    ROUTE_BUILD(gpu_sprite_anchor(x, y, dx, dy, s, z, player));
    SpriteMap m = { dx, dy, s, z, (int16_t)x, (int16_t)y };
    if (player == 3) {                  /* the second farmer: only for what it holds */
        if (farmer2_gen != BGEN || z * s < farmer2_zc) {
            farmer2_map = m;
            farmer2_zc = z * s;
            farmer2_gen = BGEN;
        }
    } else if (player) {
        if (player_gen != BGEN || z * s < player_zc) {    /* the player, not its shadow */
            player_map = m;
            player_zc = z * s;
            player_gen = BGEN;
            REC_DIRTY();
        }
        if (player == 2)
            ref_z = ref_z > 0.0f ? ref_z + (z * s - ref_z) * 0.125f : z * s;
    }
    anchor_set(x, y, &m);
}

/* The depth scale is the reference over the anchor's depth: the camera follows the player at a
 * fixed distance, so an object only changes size when its distance does, also when the player
 * climbs above it, and in cutscenes objects scale with the camera like the 3D world. Before the
 * reference is measured, the scale for the anchor's own ground level. */
static void begin_map(const SpriteMap *m)
{
    sprite_map = *m;
    if (ref_z > 0.0f && sprite_map.z > 0.0f) {
        float s = ref_z / sprite_map.z;
        sprite_map.s = s < 0.5f ? 0.5f : s > 2.0f ? 2.0f : s;
    }
}

/* g_above_call: what is being built is drawn above a character, at its anchor raised by up to
 * 50 pixels (balloons, the "Here!" hand, a Harvest Sprite's crop), a point never projected: it
 * takes the nearest anchor straight below. */
#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
int g_above_call;
int g_shadow_call, g_shadow_x, g_shadow_y;
#endif
void gpu_sprite_begin(int x, int y)
{
    ROUTE_BUILD(gpu_sprite_begin(x, y));
    for (int d = 0; d <= (g_above_call ? 64 : 0); d++) {
        uint32_t i = anchor_slot(x, y + d);
        if (anchors[i].gen + 1 >= BGEN && anchors[i].x == x && anchors[i].y == y + d) {
            g_sprite_on = 1;
            begin_map(&anchors[i].m);
            return;
        }
    }
    g_sprite_on = 0;
}

/* What the player holds above its head is drawn at the player's position plus an offset: it is
 * placed, scaled and squeezed with the player's anchor, like the player (on = 0: drop old tags;
 * 2: what the second farmer holds, with its own anchor: with the player's it was squeezed about
 * the player and came out stretched) */
void gpu_held_begin(int on)
{
    ROUTE_BUILD(gpu_held_begin(on));
    if (on == 2) {
        g_sprite_on = farmer2_gen + 1 >= BGEN;
        begin_map(&farmer2_map);
        return;
    }
    g_sprite_on = on && player_gen + 1 >= BGEN;
    begin_map(&player_map);
}

/* Widescreen: full-screen menus (toolbox, Start menu, memory card screens) and the title screen
 * fill the wide picture: their background is repeated at the sides and the rest keeps its 4:3
 * shape in the middle (bg_wide). The game builds a frame while the previous one is shown, so what
 * decides is the picture: the frame (VBlank count) each drawing buffer (top or bottom of VRAM) was
 * last drawn in, and the last one with such a background tile in it. */
static uint32_t buf_drawn[2], buf_menu[2];
static inline int draw_buf(void)
{
    return S.clip_y0 >= 240;
}

static inline int drawing_menu(void)
{
    return buf_menu[draw_buf()] == anchor_gen;
}

int gpu_display_menu(void)
{
    int b = S.disp_y >= 240;
    return buf_menu[b] && buf_menu[b] == buf_drawn[b];
}

void gpu_menu_begin(int period)
{
#ifdef __3DS__
    extern int g_3ds_title_ttl;
#if GPUW_SPLIT
    if (period == 320 && gpuw_on()) gpuw_title();   /* PERF10: read by the recording: in turn, on the worker */
    else
#endif
    if (period == 320) g_3ds_title_ttl = 6;
#endif
    const SpriteMap menu = { 0.0f, 0.0f, 1.0f, 0.0f, MENU_CX, (int16_t)period };   /* cy: the period */
    ROUTE_BUILD(gpu_menu_begin(period));
    g_sprite_on = 1;
    sprite_map = menu;
}

/* on: 1 the HUD (scaled about the middle), 2 the HUD at the right edge (scaled about it) */
void gpu_hud_begin(int on)
{
    static const SpriteMap hud = { 0.0f, 0.0f, 1.0f, 0.0f, HUD_CX, 0 };
    static const SpriteMap right = { 0.0f, 0.0f, 1.0f, 0.0f, HUD_RIGHT_CX, 0 };
    ROUTE_BUILD(gpu_hud_begin(on));
    g_sprite_on = on != 0;
    sprite_map = on == 2 ? right : hud;
}

void gpu_sprite_alias(int ax, int ay, int bx, int by)
{
    ROUTE_BUILD(gpu_sprite_alias(ax, ay, bx, by));
    uint32_t i = anchor_slot(ax, ay);
    if ((ax == bx && ay == by) || anchors[i].gen + 1 < BGEN || anchors[i].x != ax || anchors[i].y != ay)
        return;
    anchor_set(bx, by, &anchors[i].m);
}

void gpu_sprite_tag(uint32_t addr, uint32_t value)
{
    ROUTE_BUILD(gpu_sprite_tag(addr, value));
    uint32_t i = (addr & 0x1FFFFCu) >> 2;
    if (!g_sprite_on) {                     /* built without a known anchor: drop an old sprite tag */
        if (pgxp_mem[i].w < 0.0f)
            pgxp_mem[i].w = 0.0f;
        return;
    }
    pgxp_mem[i].value = value;
    pgxp_mem[i].x = sprite_map.dx;
    pgxp_mem[i].y = sprite_map.dy;
    pgxp_mem[i].w = -sprite_map.s;
    pgxp_mem[i].cx = sprite_map.cx;
    pgxp_mem[i].cy = sprite_map.cy;
    pgxp_mem[i].z = sprite_map.z;
}

/* dither_lut[y&3][x&3][v]: (v + offset) / 8 saturated to 0..31, v = 0..511 */
static uint8_t dither_lut[4][4][512];
static int dither_lut_ready;

static const int dither_matrix[4][4] = {
    { -4,  0, -3,  1 },
    {  2, -2,  3, -1 },
    { -3,  1, -4,  0 },
    {  3, -1,  2, -2 },
};

static void build_dither_lut(void)
{
    int y, x, v;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++)
            for (v = 0; v < 512; v++) {
                int t = v + dither_matrix[y][x];
                if (t < 0) t = 0;
                t >>= 3;
                if (t > 31) t = 31;
                dither_lut[y][x][v] = (uint8_t)t;
            }
    for (x = 0; x < 4096; x++)          /* in every copy: band workers draw natively too (under) */
        TN.dcol[x] = (uint8_t)(x & 3);
    dither_lut_ready = 1;
}

/* LUT row used when dithering is off: offset 0 */
#define NO_DITHER_LUT (dither_lut[2][3])

/* ======================================================================= */
/* Helpers                                                                  */
/* ======================================================================= */

static inline int32_t sext11(uint32_t v)
{
    return (int32_t)((v & 0x7FFu) ^ 0x400u) - 0x400;
}

static inline int32_t fp_int(int64_t v)
{
    return (int32_t)(v >> 32);
}

static void recalc_texwin(void)
{
    S.tw_and_u = ~(S.tww << 3) & 0xFFu;
    S.tw_or_u  = (S.twx & S.tww) << 3;
    S.tw_and_v = ~(S.twh << 3) & 0xFFu;
    S.tw_or_v  = (S.twy & S.twh) << 3;
}

/* Texture page attribute (GP0(E1h) or the polygon "page" field). */
static void set_texpage(uint32_t v, int full_e1)
{
    S.tp_x     = (v & 0xFu) * 64u;
    S.tp_y     = (v & 0x10u) ? 256u : 0u;
    S.abr      = (v >> 5) & 3u;
    S.tex_mode = (v >> 7) & 3u;
    if (S.tex_disable_allow)
        S.tex_disable = (v >> 11) & 1u;
    if (full_e1) {
        S.dither = (v >> 9) & 1u;
        S.dfe    = (v >> 10) & 1u;
        S.flip_x = (v >> 12) & 1u;
        S.flip_y = (v >> 13) & 1u;
    }
}

static void clut_invalidate(void)
{
    S.clut_tag = CLUT_TAG_INVALID;
}

static void clut_update(uint32_t raw_clut)
{
    uint32_t mode = S.tex_mode;
    uint32_t cx, cy, n, i;
    const uint16_t *row;

    if (mode >= 2)
        return;
#if GPU_EMULATE_CLUT_CACHE
    {
        uint32_t tag = (raw_clut & 0x7FFFu) | (mode << 16);
        if (tag == S.clut_tag)
            return;
        S.clut_tag = tag;
    }
#endif
    cx = (raw_clut & 0x3Fu) << 4;
    cy = (raw_clut >> 6) & 0x1FFu;
    n = mode ? 256u : 16u;
    row = &S.vram[cy << 10];
    for (i = 0; i < n; i++)
        S.clut[i] = row[(cx + i) & 1023u];
}

/* Fetch a texel (texture window + page + CLUT applied). 0 = transparent. */
static inline uint32_t tex_fetch(uint32_t u, uint32_t v)
{
    uint32_t tu = (u & S.tw_and_u) | S.tw_or_u;
    uint32_t tv = (v & S.tw_and_v) | S.tw_or_v;
    const uint16_t *row = &tex_vram[((S.tp_y + tv) & 511u) << 10];
    uint32_t w;

    switch (S.tex_mode) {
    case 0:
        w = row[(S.tp_x + (tu >> 2)) & 1023u];
        return tex_clut[(w >> ((tu & 3u) << 2)) & 0xFu];
    case 1:
        w = row[(S.tp_x + (tu >> 1)) & 1023u];
        return tex_clut[(w >> ((tu & 1u) << 3)) & 0xFFu];
    default:
        return row[(S.tp_x + tu) & 1023u];
    }
}

/* Texture packs: the image the upscaled copy of the primitive being drawn reads instead of its texels
 * (NULL: none), stretched over its UV box from rep_u0, rep_v0 (rep_su, rep_sv: image pixels per
 * texel). rep_at: the image pixel at image coordinates x, y (nearest); rep_fetch: at u, v (8.24, a
 * pixel centre's); rep_mix: the texel drawn, the image pixel r with the semi-transparency bit of the
 * texture's texel t there (the game sets it on almost every texel; it blends where the game draws
 * semi-transparent, e.g. shadows). */
static const TexImage *tex_rep;
static float rep_u0, rep_v0, rep_su, rep_sv;
static int rep_scrolled;            /* ... a copy's (up3_copied): Vulkan keeps its pixels to turn them */
static float rep_rot, rep_rb, rep_vh; /* a scrolled texture's (up3_copied): texel row r = v - rep_v0 in its
                                     * band rep_rb .. + rep_vh shows row rep_rb + (r - rep_rb + rep_rot) mod
                                     * rep_vh of the image; rep_rot 0: as it is */
static int rep_3d;                  /* tex_rep is a 3D polygon's (texpack_poly3d): rep3_sample */
static int32_t rep3_box[4];         /* ... the texels its image covers in the page, u0, v0, u1, v1 */

static inline uint32_t rep_mix(uint32_t r, uint32_t t)
{
    return r ? r | (t ? t & 0x8000u : 0x8000u) : 0;
}
/* (where the texel is see-through, colour 0, but the image's pixel isn't: semi-transparent, as almost
 * every texel; a shadow or a cloud drawn bigger than the game's blended with the rest, not black) */
static int rep3_own;                /* tex_rep, a 3D one, has its own alpha (Key3 own) */
/* (a 3D image with its own alpha, rep3_own, on a polygon the game half mixes in (blend 0) or draws
 * opaque: that alpha alone blends it, not the texels' bits; the summit's far hills are see-through
 * only along their old ridge, which showed as squares under a new one. Not where the game adds or
 * subtracts: the clouds' black is what adds nothing) */

/* True colour: the samplers below also give the image pixel's own colour in *c8 (TC8 | 0xBBGGRR,
 * TexImage c8) where the image has it; else they leave *c8 as it is (0: the texel's 5 bits) */
#define TC8 0x1000000u
static inline uint32_t rep_at(const TexImage *r, float fx, float fy, uint32_t *c8)
{
    int32_t x = (int32_t)fx, y = (int32_t)fy;
    x = x < 0 ? 0 : x >= r->w ? r->w - 1 : x;
    y = y < 0 ? 0 : y >= r->h ? r->h - 1 : y;
    if (r->c8)
        *c8 = TC8 | r->c8[y * r->w + x];
    return r->px[y * r->w + x];
}

static inline uint32_t rep_fetch(const TexImage *r, uint32_t u, uint32_t v, uint32_t *c8)
{
    return rep_at(r, ((float)(u >> 8) * (1.0f / 65536.0f) - rep_u0) * rep_su,
                  ((float)(v >> 8) * (1.0f / 65536.0f) - rep_v0) * rep_sv, c8);
}

/* Smooth edges: the pixel x, y (clamped) of the image's mip level l (0: the image) and its alpha in *al
 * (0 or 255 without TexImage a) */
static inline uint32_t rep_pixel_a(const TexImage *r, int32_t x, int32_t y, uint32_t *al, int l, uint32_t *c8)
{
    if (l > 0) {
        const int32_t w = r->mw[l], h = r->mh[l];
        x = x < 0 ? 0 : x >= w ? w - 1 : x;
        y = y < 0 ? 0 : y >= h ? h - 1 : y;
        *al = r->ma[l][y * w + x];
        if (r->m8[l])
            *c8 = TC8 | r->m8[l][y * w + x];
        return r->mc[l][y * w + x];
    }
    x = x < 0 ? 0 : x >= r->w ? r->w - 1 : x;
    y = y < 0 ? 0 : y >= r->h ? r->h - 1 : y;
    if (r->c8)
        *c8 = TC8 | r->c8[y * r->w + x];
    if (r->a) {
        *al = r->a[y * r->w + x];
        return r->pc[y * r->w + x];
    }
    const uint32_t c = r->px[y * r->w + x];
    *al = c ? 255u : 0u;
    return c;
}

/* The image at image coordinates fx, fy as drawn (rep_smooth: the image needs more than rep_at): with
 * g_smooth_sprites filtered (bilinear, weighted by alpha, so see-through pixels don't darken the edge;
 * where a target pixel covers foot image pixels or more across, from the mip level of that size), else
 * its nearest pixel; the colour (0: none) and its alpha in *al */
static TexImage hd_thin;            /* the thinner image of the HD rectangle being drawn */
static inline int rep_smooth(const TexImage *r)
{
    return (r->a || g_smooth_sprites) && r != &hd_thin;     /* (hd_thin: under the HD copy, cut out as before) */
}
static inline uint32_t rep_sample(const TexImage *r, float fx, float fy, float foot, uint32_t *al, uint32_t *c8)
{
    int l = 0;
    if (!g_smooth_sprites)
        return rep_pixel_a(r, (int32_t)fx, (int32_t)fy, al, 0, c8);
    while (l < r->nmip && foot >= 2.0f) {
        foot *= 0.5f;
        fx *= 0.5f;
        fy *= 0.5f;
        l++;
    }
    fx -= 0.5f;
    fy -= 0.5f;
    const float x0f = floorf(fx), y0f = floorf(fy), tx = fx - x0f, ty = fy - y0f;
    const int32_t x0 = (int32_t)x0f, y0 = (int32_t)y0f;
    float a = 0.0f, cr = 0.0f, cg = 0.0f, cb = 0.0f, er = 0.0f, eg = 0.0f, eb = 0.0f;
    for (int k = 0; k < 4; k++) {
        uint32_t ka, e = 0;
        const uint32_t c = rep_pixel_a(r, x0 + (k & 1), y0 + (k >> 1), &ka, l, &e);
        const float wgt = ((k & 1) ? tx : 1.0f - tx) * ((k >> 1) ? ty : 1.0f - ty) * (float)ka;
        a += wgt;
        cr += wgt * (float)(c & 31u);
        cg += wgt * (float)((c >> 5) & 31u);
        cb += wgt * (float)((c >> 10) & 31u);
        if (e) {
            er += wgt * (float)(e & 0xFFu);
            eg += wgt * (float)((e >> 8) & 0xFFu);
            eb += wgt * (float)((e >> 16) & 0xFFu);
        }
    }
    *al = (uint32_t)(a + 0.5f);
    if (*al == 0)
        return 0;
    if (*al > 255)
        *al = 255;
    if (r->c8)
        *c8 = TC8 | (uint32_t)(er / a + 0.5f) | (uint32_t)(eg / a + 0.5f) << 8 | (uint32_t)(eb / a + 0.5f) << 16;
    const uint32_t c = (uint32_t)(cr / a + 0.5f) | (uint32_t)(cg / a + 0.5f) << 5 | (uint32_t)(cb / a + 0.5f) << 10;
    return c ? c : 0x0421u;             /* (0 would be see-through) */
}

/* 3D texture packs: the image r at the polygon's texel coordinates fu, fv (a pixel's, perspective-
 * correct), kept in the polygon's UV range lim (umin, umax, vmin, vmax) and texture window as its
 * texel is; foot: the image pixels a target pixel covers across; its alpha in *al */
static inline uint32_t rep3_sample(const TexImage *r, float fu, float fv, float foot, const int32_t *lim, uint32_t *al,
                                   uint32_t *c8)
{
    int32_t i;
    fu = fminf(fmaxf(fu, (float)lim[0]), (float)lim[1] + 0.999f);
    fv = fminf(fmaxf(fv, (float)lim[2]), (float)lim[3] + 0.999f);
    i = (int32_t)fu;
    fu = (float)(((uint32_t)i & S.tw_and_u) | S.tw_or_u) + (fu - (float)i);
    i = (int32_t)fv;
    fv = (float)(((uint32_t)i & S.tw_and_v) | S.tw_or_v) + (fv - (float)i);
    fu = (fu - rep_u0) * rep_su;
    fv -= rep_v0;
    if (rep_rot != 0.0f && fv >= rep_rb && fv < rep_rb + rep_vh && (fv += rep_rot) >= rep_rb + rep_vh)
        fv -= rep_vh;
    fv *= rep_sv;
    if (rep_smooth(r))
        return rep_sample(r, fu, fv, foot, al, c8);
    return rep_at(r, fu, fv, c8);
}

/* Texture colour modulation: (texel5 * colour8) >> 4, then dither/saturate. */
static inline uint32_t modulate(uint32_t t, uint32_t r, uint32_t g, uint32_t b,
                                const uint8_t *lut)
{
    return (uint32_t)lut[((t & 0x1Fu) * r) >> 4]
         | ((uint32_t)lut[(((t >> 5) & 0x1Fu) * g) >> 4] << 5)
         | ((uint32_t)lut[(((t >> 10) & 0x1Fu) * b) >> 4] << 10);
}

/* True colour (g_truecolor): the upscaled copy keeps a shaded pixel's channels in 8 bits, not the
 * console's 5, so lighting gradients come out smooth instead of in steps (as DuckStation's True Color).
 * Target.lo holds per pixel the 3 bits below each channel's 5 (bits 0-8) and 7 bits worked out from
 * its 15-bit colour (TC_CHECK): whatever else is drawn there later leaves lo as it is, and the check
 * no longer matches (1 in 128 still do: off by less than one 5-bit step). Not dithered. Only the
 * upscaled copy: the native VRAM the game reads is drawn as before. */
#define TC_CHECK(c) (((((c) ^ ((c) >> 7) ^ ((c) >> 14)) & 0x7Fu)) << 9)

static inline uint32_t tc_chan(uint32_t v, uint32_t *lo, int sh)
{
    v = v > 255u ? 255u : v;
    *lo |= (v & 7u) << sh;
    return v >> 3;
}

/* modulate with true colour: the 15-bit colour undithered (as NO_DITHER_LUT), its low bits in *lo */
static inline uint32_t modulate_tc(uint32_t t, uint32_t r, uint32_t g, uint32_t b, uint32_t *lo)
{
    *lo = 0;
    return tc_chan(((t & 0x1Fu) * r) >> 4, lo, 0) | tc_chan((((t >> 5) & 0x1Fu) * g) >> 4, lo, 3) << 5 |
           tc_chan((((t >> 10) & 0x1Fu) * b) >> 4, lo, 6) << 10;
}

/* ... with a texture pack image pixel's own 8 bits (c8: TC8 | 0xBBGGRR) for the texel's 5: an 8-bit
 * channel p is (p * 248 + 127) / 255 in the 5 bits' scale (248: 31, so that it shows as p) */
static inline uint32_t tc_c8(uint32_t p, uint32_t c, uint32_t *lo, int sh)
{
    return tc_chan((((p * 248u + 127u) / 255u) * c) >> 7, lo, sh);
}
static inline uint32_t modulate_c8(uint32_t c8, uint32_t r, uint32_t g, uint32_t b, uint32_t *lo)
{
    *lo = 0;
    return tc_c8(c8 & 0xFFu, r, lo, 0) | tc_c8((c8 >> 8) & 0xFFu, g, lo, 3) << 5 |
           tc_c8((c8 >> 16) & 0xFFu, b, lo, 6) << 10;
}

/* after plot_t drew rgb (opaque) at x, y: its low bits, if it was drawn (not masked or hidden) */
static inline void tc_store(const Target *t, uint32_t x, uint32_t y, uint32_t rgb, uint32_t lo)
{
    const uint32_t i = ((y & t->ym) << t->sh) | (x & t->xm);
    if ((t->buf[i] & 0x7FFFu) == rgb)
        t->lo[i] = (uint16_t)(lo | TC_CHECK(rgb));
}

static inline uint32_t blend_px(uint32_t bk, uint32_t fr, int mode)
{
    int32_t br = (int32_t)(bk & 31u), bg = (int32_t)((bk >> 5) & 31u), bb = (int32_t)((bk >> 10) & 31u);
    int32_t fr_ = (int32_t)(fr & 31u), fg = (int32_t)((fr >> 5) & 31u), fb = (int32_t)((fr >> 10) & 31u);
    int32_t r, g, b;

    switch (mode) {
    case 0: /* B/2 + F/2 */
        r = (br + fr_) >> 1; g = (bg + fg) >> 1; b = (bb + fb) >> 1;
        break;
    case 1: /* B + F */
        r = br + fr_; g = bg + fg; b = bb + fb;
        if (r > 31) r = 31;
        if (g > 31) g = 31;
        if (b > 31) b = 31;
        break;
    case 2: /* B - F */
        r = br - fr_; g = bg - fg; b = bb - fb;
        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        break;
    default: /* B + F/4 */
        r = br + (fr_ >> 2); g = bg + (fg >> 2); b = bb + (fb >> 2);
        if (r > 31) r = 31;
        if (g > 31) g = 31;
        if (b > 31) b = 31;
        break;
    }
    return (uint32_t)r | ((uint32_t)g << 5) | ((uint32_t)b << 10);
}

/* Write one pixel. rgb = 15-bit colour, bit15 = value of bit 15 for the
 * written pixel (texel bit 15, or 0 for untextured), blend = -1 or mode. */
static void plot_under(uint32_t x, uint32_t y, uint32_t rgb);

/* ... with the target's tags tg (NULL: none), the tag tagv to write and under (und) as given: a
 * span reads them once (every store could change a global, so the compiler can't) */
static inline __attribute__((always_inline)) void plot_t(const Target *t, uint32_t x, uint32_t y, uint32_t rgb,
                                                         uint32_t bit15, int blend, uint16_t *tg, uint16_t tagv, int und)
{
    uint32_t i = ((y & t->ym) << t->sh) | (x & t->xm);
    uint16_t *p = &t->buf[i];
    uint32_t bk = *p;
    if (und) {
        plot_under(x, y, rgb | bit15);
        return;
    }
    if (bk & S.mask_check)
        return;
    /* Experiment: depth test, as DuckStation's PGXP depth buffer. A solid 3D polygon's pixel is not
     * drawn where a 3D polygon, or a 2D object at a projected point (a flat plane of 1/w: its anchor's
     * depth), drawn before it in this layer (dt_layer) is more than dnear nearer (1/w larger): the
     * game's order (by average depth) puts the ground over the bamboo shoot, a shutter's edge in front
     * of the clinic wall, now and then. 2D objects and see-through pixels are always drawn (a tree
     * stump is 2D: its roots reach below its anchor, in front of the ground). Planes per triangle. */
    if (t->dnear > 0.0 && tg && TAG_KIND(tagv) == TAG_3D) {
        const uint32_t o = tg[i];
        if (TAG_KIND(o) == TAG_3D && ((o ^ tagv) & 0x3FFFu) &&
            (!dt_clear || ((tagv - o) & 0x3FFFu) < ((tagv - dt_clear) & 0x3FFFu))) {
            const double *po = &t->qpl[3 * (o & 0x3FFFu)], *pn = &t->qpl[(dt_tri ? QPL2 : 0) + 3 * (tagv & 0x3FFFu)];
            const double fx = ((double)x + 0.5) / t->n, fy = ((double)y + 0.5) / t->n;
            const double qn = pn[0] + pn[1] * fx + pn[2] * fy;
            const double qo1 = po[0] + po[1] * fx + po[2] * fy, qo2 = po[QPL2] + po[QPL2 + 1] * fx + po[QPL2 + 2] * fy;
            const int solid3d = (pn[1] != 0.0 || pn[2] != 0.0) && blend < 0;   /* not a 2D object, not see-through */
            if (solid3d && qn > 0.0 && (qo1 < qo2 ? qo1 : qo2) > qn * t->dnear)
                return;
        }
    }
    if (tg && blend < 0)
        tg[i] = tagv;
    if (blend >= 0)
        rgb = blend_px(bk, rgb, blend);
    *p = (uint16_t)(rgb | bit15 | S.mask_set);
}

static inline void plot(const Target *t, uint32_t x, uint32_t y, uint32_t rgb, uint32_t bit15, int blend)
{
    plot_t(t, x, y, rgb, bit15, blend, t->tag, cur_tag, under);
}

/* A texture pack pixel that is partly see-through (alpha al, 1..254: a smooth edge): what plot_t
 * writes there (its blend, the mask and the depth test as usual), mixed with what was there by al.
 * The second drawing (under) takes it like an opaque pixel from alpha 128, as before. */
/* lo >= 0 (true colour, an opaque pixel): rgb's low bits (tc_store), mixed in 8 bits */
static void plot_alpha(const Target *t, uint32_t x, uint32_t y, uint32_t rgb, uint32_t bit15, int blend,
                       uint16_t *tg, uint16_t tagv, int und, uint32_t al, int32_t lo)
{
    const uint32_t i = ((y & t->ym) << t->sh) | (x & t->xm);
    uint16_t *p = &t->buf[i];
    const uint32_t o = *p;
    if (und) {
        if (al >= 128)
            plot_under(x, y, rgb | bit15);
        return;
    }
    plot_t(t, x, y, rgb, bit15, blend, tg, tagv, 0);
    const uint32_t nw = *p, ia = 255u - al;
    if (nw == o)
        return;
    if (lo >= 0 && t->lo && blend < 0) {
        const uint32_t ol = t->lo[i], ov = (ol & 0xFE00u) == TC_CHECK(o & 0x7FFFu) ? ol : 0;
        uint32_t c = 0, l = 0, k;
        for (k = 0; k < 3; k++) {
            const uint32_t nc = ((rgb >> (5 * k)) & 31u) << 3 | (((uint32_t)lo >> (3 * k)) & 7u);
            const uint32_t oc = ((o >> (5 * k)) & 31u) << 3 | ((ov >> (3 * k)) & 7u);
            const uint32_t m = (nc * al + oc * ia + 127u) / 255u;
            c |= (m >> 3) << (5 * k);
            l |= (m & 7u) << (3 * k);
        }
        *p = (uint16_t)(c | (nw & 0x8000u));
        t->lo[i] = (uint16_t)(l | TC_CHECK(c));
        return;
    }
    uint32_t r = ((nw & 31u) * al + (o & 31u) * ia + 127u) / 255u;
    uint32_t g = (((nw >> 5) & 31u) * al + ((o >> 5) & 31u) * ia + 127u) / 255u;
    uint32_t b = (((nw >> 10) & 31u) * al + ((o >> 10) & 31u) * ia + 127u) / 255u;
    *p = (uint16_t)(r | g << 5 | b << 10 | (nw & 0x8000u));
}

/* The second drawing (under) of native row y: in this band if one of its n upscaled rows is (n is
 * less than BAND_STRIPE, so they are in one or two stripes) */
static inline int band_rows(int32_t y)
{
    return band_row(y * TH.n) || band_row(y * TH.n + TH.n - 1);
}

/* ... its native pixel (x, y) onto the marked pixels of its n x n in the upscaled copy (in this
 * band's rows) */
static void plot_under(uint32_t x, uint32_t y, uint32_t rgb)
{
    uint32_t n = (uint32_t)TH.n, hx = (x & 1023u) * n, hy = (y & 511u) * n, i, j;
    uint32_t split = BAND_STRIPE - hy % BAND_STRIPE;    /* rows from here are in the next stripe */
    int b0 = band_row((int32_t)hy), b1 = band_row((int32_t)(hy + n - 1));
    for (j = 0; j < n; j++) {
        uint32_t k = ((hy + j) << TH.sh) + hx;
        if (!(j < split ? b0 : b1))
            continue;
        for (i = 0; i < n; i++)
            if (TAG_KIND(TH.tag[k + i]) == TAG_FILL && !(TH.buf[k + i] & S.mask_check))
                TH.buf[k + i] = (uint16_t)(rgb | S.mask_set);
    }
}

/* Has native pixel (x, y) pixels in its n x n that still show a fill (under)? */
static inline int under_marked(int32_t x, int32_t y)
{
    uint32_t n = (uint32_t)TH.n, hx = ((uint32_t)x & 1023u) * n, hy = ((uint32_t)y & 511u) * n, i, j;
    for (j = 0; j < n; j++) {
        const uint16_t *b = &TH.tag[((hy + j) << TH.sh) + hx];
        for (i = 0; i < n; i++)
            if (TAG_KIND(b[i]) == TAG_FILL)
                return 1;
    }
    return 0;
}

/* Sprites and lines: the native pixel, and the n x n block it covers in the upscaled copy. */
static inline void plot2(uint32_t x, uint32_t y, uint32_t rgb, uint32_t bit15, int blend)
{
    plot(&TN, x, y, rgb, bit15, blend);
    if (TH.buf) {
        uint32_t n = (uint32_t)TH.n, hx = (x & 1023u) * n, hy = (y & 511u) * n, i, j;
        if (line_sq != 1.0f) {              /* HUD line: the pixel's squeezed span */
            int32_t px, x0 = (int32_t)lrintf(((float)line_c + (float)((int32_t)(x & 1023u) - line_c) * line_sq) * (float)n);
            int32_t x1 = (int32_t)lrintf(((float)line_c + (float)((int32_t)(x & 1023u) + 1 - line_c) * line_sq) * (float)n);
            for (j = 0; j < n; j++)
                for (px = x0; px < x1; px++)
                    plot(&TH, (uint32_t)px, hy + j, rgb, bit15, blend);
            return;
        }
        if (sprite_ox | sprite_oy) {        /* sprite at a projected point: shifted, kept in the draw area */
            int32_t sx = (int32_t)hx + sprite_ox, sy = (int32_t)hy + sprite_oy, N = (int32_t)n;
            int32_t cx0 = S.clip_x0 * N, cx1 = S.clip_x1 * N + N - 1, cy0 = S.clip_y0 * N, cy1 = S.clip_y1 * N + N - 1;
            for (j = 0; j < n; j++)
                for (i = 0; i < n; i++) {
                    int32_t px = sx + (int32_t)i, py = sy + (int32_t)j;
                    if (px >= cx0 && px <= cx1 && py >= cy0 && py <= cy1)
                        plot(&TH, (uint32_t)px, (uint32_t)py, rgb, bit15, blend);
                }
            return;
        }
        if (blend < 0 && !S.mask_check) {   /* opaque: plain stores */
            uint16_t v = (uint16_t)(rgb | bit15 | S.mask_set);
            for (j = 0; j < n; j++) {
                uint16_t *p = &TH.buf[((hy + j) << TH.sh) + hx];
                for (i = 0; i < n; i++)
                    p[i] = v;
                for (i = 0; TH.tag && i < n; i++)
                    TH.tag[((hy + j) << TH.sh) + hx + i] = cur_tag;
            }
            return;
        }
        for (j = 0; j < n; j++)
            for (i = 0; i < n; i++)
                plot(&TH, hx + i, hy + j, rgb, bit15, blend);
    }
}

/* Upscaled-copy coordinate of native coordinate v (drawing offset included) of a tagged sprite
 * with scale centre c: shifted by the anchor's offset d and scaled by s about c (unscaled sprites
 * move rigidly, so their pixel art stays crisp). */
static inline int32_t sprite_coord(int32_t v, int32_t c, float d, float s)
{
    if (s == 1.0f)
        return v * TH.n + (int32_t)lrintf(d * (float)TH.n);
    return (int32_t)lrintf(((float)c + d + (float)(v - c) * s) * (float)TH.n);
}

/* The squeeze of the HUD: the world's while the picture is shown wide, a 3D scene or a menu or
 * title screen, asked when the HUD is drawn. When it is built is too early: the game builds the
 * HUD before it projects the 3D scene, so the first frame after a black screen isn't known to be
 * 3D yet. */
int (*g_scene_3d)(void);
static inline float hud_sx(void)
{
    return !g_scene_3d || drawing_menu() || g_scene_3d() ? g_sprite_ws : 1.0f;
}

/* Scale of the sprite tagged t: its depth scale (with depth scaling), and horizontally the
 * widescreen squeeze. */
static inline float sprite_sx(const PgxpWord *t)
{
    if (IS_HUD(t->cx))
        return hud_sx();
    return (g_sprite_depth ? -t->w : 1.0f) * g_sprite_ws;
}

static inline float sprite_sy(const PgxpWord *t)
{
    return g_sprite_depth ? -t->w : 1.0f;
}

/* Horizontal scale centre of the sprite tagged t (drawing offset included): its anchor, or for
 * the HUD the middle of the screen drawn: the drawing offset (the buffer's corner) plus half the
 * display's width. Not the middle of the drawing area: the toolbox narrows that to its help box
 * (30..319) to clip the text, which then came out 5 pixels to the right. */
static inline int32_t sprite_cx(const PgxpWord *t)
{
    static const int16_t disp_w[4] = { 256, 320, 512, 640 };
    if (!IS_HUD(t->cx))
        return t->cx + S.offs_x;
    int32_t w = (S.disp_mode & 0x40u) ? 368 : disp_w[S.disp_mode & 3u];
    return S.offs_x + (t->cx == HUD_RIGHT_CX ? w : w / 2);
}

#if VK_MAIN
/* Vulkan: how the command being run moves (what the upscaled copy would draw it with), handed to
 * vkr_gp0: per copy, scale (sx, sy) about (cx, cy) after the anchor's offset (dx, dy); x, y: the
 * rectangle's corner (a menu tile's repeated copies are drawn at other places) */
static VkXform vk_xf[16];
static int vk_nxf, vk_edge;
static float vk_prec[4][3];         /* PGXP corners x, y, depth (0: none) when vk_has_prec */
static int vk_has_prec;
static int32_t vk_nat[4][2];         /* the console's corners (offset included) for vk_under */
static int vk_under;
static VkRep vk_rep;              /* its texture pack image (vk_has_rep) */
static int vk_has_rep;

static void vk_sprite(const PgxpWord *t, float sx, float sy, int32_t x, int32_t y, int32_t clip0, int32_t clip1)
{
    if (vk_nxf >= 0 && vk_nxf < 16)
        vk_xf[vk_nxf++] = (VkXform){ (float)sprite_cx(t), (float)(t->cy + S.offs_y), t->x, t->y, sx, sy, x, y,
                                     clip0, clip1, g_depth_margin > 0.0 && t->z > 0.0f && !IS_HUD(t->cx) &&
                                     t->cx != MENU_CX ? t->z : 0.0f };
}
#endif

/* ---- Frame interpolation (prototype) ----
 * The game shows each frame for two VBlanks, and the next frame is already drawn (into the other
 * buffer) when the second one comes. For that VBlank the frontend can show an in-between picture:
 * the next frame's drawing commands (recorded per drawing buffer) redrawn into a scratch copy of
 * the upscaled VRAM with the camera half a step back towards the frame on screen.
 * replaying: such a redraw is running; ifm, ifk: the view-space change from the recorded camera to
 * the in-between one (P' = M P + K); ih, iofx, iofy, iws: the projection; ipdx, ipdy: the player's
 * own half step on screen, for sprites at the player's anchor (ipcx, ipcy). */
static int replaying;
static int32_t band_y0 = 0, band_y1 = 1024;    /* a redraw's band of VRAM rows (each worker draws one) */
static float ifm[9], ifk[3], ih, iofx, iofy, iws, ipdx, ipdy;
static int16_t ipcx = INT16_MIN + 2, ipcy;

/* A projected point (GTE screen x, y and view depth z) seen from the in-between camera. */
static void interp_point(float *x, float *y, float *z)
{
    float X = (*x - iofx) / iws * *z / ih, Y = (*y - iofy) * *z / ih, Z = *z;
    float X2 = ifm[0] * X + ifm[1] * Y + ifm[2] * Z + ifk[0];
    float Y2 = ifm[3] * X + ifm[4] * Y + ifm[5] * Z + ifk[1];
    float Z2 = ifm[6] * X + ifm[7] * Y + ifm[8] * Z + ifk[2];
    if (Z2 < 16.0f)
        return;
    *x = iofx + X2 / Z2 * ih * iws;
    *y = iofy + Y2 / Z2 * ih;
    *z = Z2;
}

/* The tag of a sprite at a projected point with its anchor moved for the in-between picture: like
 * the camera, or like the player for the player's anchor (the camera follows the player). */
static const PgxpWord *interp_tag(const PgxpWord *t, PgxpWord *tmp)
{
    float x, y, z;
    if (!replaying || !t || IS_HUD(t->cx) || t->cx == MENU_CX)
        return t;
    *tmp = *t;
    if (t->cx == ipcx && t->cy == ipcy) {
        tmp->x += ipdx;
        tmp->y += ipdy;
    } else if (t->z > 0.0f) {
        x = (float)t->cx + t->x;
        y = (float)t->cy + t->y;
        z = t->z;
        interp_point(&x, &y, &z);
        tmp->x = x - (float)t->cx;
        tmp->y = y - (float)t->cy;
    }
    return tmp;
}

/* CPU->VRAM data: the n x n block for native pixel (x, y), honouring the mask bit. */
static void up_block(uint32_t x, uint32_t y, uint16_t v)
{
    uint32_t n = (uint32_t)TH.n, i, j;
    for (j = 0; j < n; j++) {
        uint32_t k = (((y & 511u) * n + j) << TH.sh) + (x & 1023u) * n;
        for (i = 0; i < n; i++)
            if (!(TH.buf[k + i] & S.mask_check)) {
                TH.buf[k + i] = v;
                if (TH.tag)
                    TH.tag[k + i] = cur_tag;
            }
    }
}

/* Rebuild the upscaled copy from native VRAM (after enabling it or loading a state). */
static void up_refresh(void)
{
    uint32_t n = (uint32_t)TH.n, x, y, i, j;
    for (y = 0; y < 512; y++)
        for (j = 0; j < n; j++) {
            uint16_t *p = &TH.buf[(y * n + j) << TH.sh];
            for (x = 0; x < 1024; x++)
                for (i = 0; i < n; i++)
                    p[x * n + i] = S.vram[(y << 10) | x];
        }
    if (TH.tag)
        memset(TH.tag, 0, ((size_t)1 << (2 * TH.sh - 1)) * sizeof *TH.tag);
    if (TH.lo)
        memset(TH.lo, 0, ((size_t)1 << (2 * TH.sh - 1)) * sizeof *TH.lo);
}

/* 480i with drawing to the displayed field disabled: lines of the field
 * currently being displayed are not drawn. */
static inline int line_skip(int32_t y)
{
    if ((S.disp_mode & 0x24u) != 0x24u || S.dfe)
        return 0;
    return ((uint32_t)y & 1u) == S.field;
}

/* ======================================================================= */
/* Polygons                                                                 */
/* ======================================================================= */

typedef struct {
    int32_t x, y;
    int32_t r, g, b;
    int32_t u, v;
    float w;            /* PGXP view depth, 0 = unknown (upscaled pass only) */
} TriVtx;

/* Perspective-correct texturing (upscaled pass): planes a + b*x + c*y over target pixels of
 * u/w, v/w and 1/w, and the triangle's UV range (the result is clamped to it). */
typedef struct {
    double u[3], v[3], q[3];
    int32_t umin, umax, vmin, vmax;
} Persp;

typedef struct {
    uint32_t r, g, b, u, v;
} Interp;

typedef struct {
    Interp dx, dy;
} InterpDelta;

typedef struct {
    int gouraud;
    int textured;
    int raw;            /* raw texture (no modulation) */
    int dither;         /* dithering applies to this primitive */
    int blend;          /* -1 = opaque, else semi-transparency mode */
    uint32_t flat_r, flat_g, flat_b;
    uint32_t flat_rgb15;
} PolyCtx;

static inline void interp_add(Interp *ig, const Interp *d, uint32_t count)
{
    ig->r += d->r * count;
    ig->g += d->g * count;
    ig->b += d->b * count;
    ig->u += d->u * count;
    ig->v += d->v * count;
}

/* The perspective-correct textured span of draw_span (upscaled pass) for one texture mode, with
 * what stays the same along the span read once: the same arithmetic in the same order, so the
 * same pixels, only faster (the waterfall draws a lot of these). */
static inline __attribute__((always_inline)) void persp_span(const Target *t, const PolyCtx *c, uint32_t y,
                                                             int32_t x, int32_t w, Interp ig, const InterpDelta *d,
                                                             const Persp *pp, const uint8_t (*drow)[512],
                                                             const uint32_t mode, uint16_t *const tg,
                                                             const uint16_t tagv, const int und)
{
    float pu = (float)(pp->u[0] + pp->u[1] * x + pp->u[2] * (int32_t)y);
    float pv = (float)(pp->v[0] + pp->v[1] * x + pp->v[2] * (int32_t)y);
    float pq = (float)(pp->q[0] + pp->q[1] * x + pp->q[2] * (int32_t)y);
    const float du = (float)pp->u[1], dv = (float)pp->v[1], dq = (float)pp->q[1];
    const int32_t umin = pp->umin, umax = pp->umax, vmin = pp->vmin, vmax = pp->vmax;
    const uint32_t and_u = S.tw_and_u, or_u = S.tw_or_u, and_v = S.tw_and_v, or_v = S.tw_or_v;
    const uint32_t tp_x = S.tp_x, tp_y = S.tp_y;
    const uint16_t *const vram = tex_vram, *const clut = tex_clut;
    const TexImage *const rep = tex_rep;    /* a 3D texture pack image (rep3_sample) */
    const int tlo = t->lo && !und;          /* true colour */
    const int32_t lim[4] = { pp->umin, pp->umax, pp->vmin, pp->vmax };
    float fu = 0.0f, fv = 0.0f, fr = 0.0f;
#ifdef __SSE2__
    /* four pixels at a time: the same sums one after the other, then the divisions and
     * conversions of all four at once (the same IEEE results as one by one) */
    int32_t qu[4], qv[4];
    float qf[4], qg[4], qr[4];  /* (rep: the texel coordinates and 1 / q too) */
    int qn = 0;
    const __m128 half = _mm_set1_ps(1.0f / 2048), one = _mm_set1_ps(1.0f);
#endif
    for (; w > 0; w--, x++) {
        int32_t tu, tv;
        uint32_t u, v, tx;
        const uint16_t *row;
#ifdef __SSE2__
        if (!qn && w >= 4) {
            float a[4], b[4], q[4];
            int k;
            for (k = 0; k < 4; k++) {
                a[k] = pu;
                b[k] = pv;
                q[k] = pq;
                pu += du;
                pv += dv;
                pq += dq;
            }
            const __m128 rr = _mm_div_ps(one, _mm_loadu_ps(q));
            const __m128 fa = _mm_mul_ps(_mm_loadu_ps(a), rr), fb = _mm_mul_ps(_mm_loadu_ps(b), rr);
            _mm_storeu_si128((__m128i *)qu, _mm_cvttps_epi32(_mm_add_ps(fa, half)));
            _mm_storeu_si128((__m128i *)qv, _mm_cvttps_epi32(_mm_add_ps(fb, half)));
            if (rep) {
                _mm_storeu_ps(qf, fa);
                _mm_storeu_ps(qg, fb);
                _mm_storeu_ps(qr, rr);
            }
            qn = 4;
        }
        if (qn) {
            tu = qu[4 - qn];
            tv = qv[4 - qn];
            if (rep) {
                fu = qf[4 - qn];
                fv = qg[4 - qn];
                fr = qr[4 - qn];
            }
            qn--;
        } else
#endif
        {
            float r = 1.0f / pq;
            tu = (int32_t)(pu * r + (1.0f / 2048));
            tv = (int32_t)(pv * r + (1.0f / 2048));
            fu = pu * r;
            fv = pv * r;
            fr = r;
            pu += du;
            pv += dv;
            pq += dq;
        }
        tu = tu < umin ? umin : (tu > umax ? umax : tu);
        tv = tv < vmin ? vmin : (tv > vmax ? vmax : tv);
        u = ((uint32_t)tu & and_u) | or_u;
        v = ((uint32_t)tv & and_v) | or_v;
        row = &vram[((tp_y + v) & 511u) << 10];
        if (mode == 0)
            tx = clut[(row[(tp_x + (u >> 2)) & 1023u] >> ((u & 3u) << 2)) & 0xFu];
        else if (mode == 1)
            tx = clut[(row[(tp_x + (u >> 1)) & 1023u] >> ((u & 1u) << 3)) & 0xFFu];
        else
            tx = row[(tp_x + u) & 1023u];
        uint32_t al = 255, c8 = 0;
        if (rep) {      /* the image pixels a target pixel covers: the larger of u's and v's steps */
            const float foot = fmaxf(fmaxf(fabsf(du - fu * dq), fabsf((float)pp->u[2] - fu * (float)pp->q[2])) * rep_su,
                                     fmaxf(fabsf(dv - fv * dq), fabsf((float)pp->v[2] - fv * (float)pp->q[2])) * rep_sv) * fr;
            const uint32_t r = rep3_sample(rep, fu, fv, foot, lim, &al, &c8);
            tx = rep3_own && c->blend <= 0 ? r : rep_mix(r, tx);
        }
        if (tx) {
            uint32_t rgb, lo = 0;
            const int t8 = tlo && (c8 || !c->raw);  /* true colour: its low bits */
            if (c->raw) {
                rgb = t8 ? modulate_c8(c8, 128u, 128u, 128u, &lo) : tx & 0x7FFFu;
            } else if (tlo) {
                const uint32_t r = c->gouraud ? ig.r >> 24 : c->flat_r, g = c->gouraud ? ig.g >> 24 : c->flat_g,
                               b = c->gouraud ? ig.b >> 24 : c->flat_b;
                rgb = c8 ? modulate_c8(c8, r, g, b, &lo) : modulate_tc(tx, r, g, b, &lo);
            } else if (c->gouraud) {
                rgb = modulate(tx, ig.r >> 24, ig.g >> 24, ig.b >> 24,
                               c->dither ? drow[t->dcol[(uint32_t)x & 4095u]] : NO_DITHER_LUT);
            } else {
                rgb = modulate(tx, c->flat_r, c->flat_g, c->flat_b,
                               c->dither ? drow[t->dcol[(uint32_t)x & 4095u]] : NO_DITHER_LUT);
            }
            if (al < 255)
                plot_alpha(t, (uint32_t)x, y, rgb, tx & 0x8000u, (tx & 0x8000u) ? c->blend : -1, tg, tagv, und, al,
                           t8 ? (int32_t)lo : -1);
            else {
                plot_t(t, (uint32_t)x, y, rgb, tx & 0x8000u, (tx & 0x8000u) ? c->blend : -1, tg, tagv, und);
                if (t8 && !((tx & 0x8000u) && c->blend >= 0))
                    tc_store(t, (uint32_t)x, y, rgb, lo);
            }
        }
        ig.r += d->dx.r;
        ig.g += d->dx.g;
        ig.b += d->dx.b;
    }
}

/* draw_span with under as und, a constant: the usual spans have no call in their loops */
static inline __attribute__((always_inline)) void span(const Target *t, const PolyCtx *c, int32_t yi, int32_t x_start,
                                                      int32_t x_bound, Interp ig, const InterpDelta *d,
                                                      const Persp *pp, const int und)
{
    int32_t x, w, x_adj;
    int32_t cx0 = S.clip_x0 * t->n, cx1 = S.clip_x1 * t->n + t->n - 1;
    uint32_t y;
    uint16_t *const tg = t->tag;
    const uint16_t tagv = cur_tag;
    const int tlo = t->lo && !und;          /* true colour */

    if (line_skip(yi / t->n))
        return;

    x_adj = x_start;
    w = x_bound - x_start;
    x = t->n == 1 ? sext11((uint32_t)x_start) : x_start;

    if (x < cx0) {
        int32_t delta = cx0 - x;
        x_adj += delta;
        x += delta;
        w -= delta;
    }
    if (x + w > cx1 + 1)
        w = cx1 + 1 - x;
    if (und) {          /* only native pixels over marked ones: almost none */
        while (w > 0 && !under_marked(x, yi)) {
            x++;
            x_adj++;
            w--;
        }
        while (w > 0 && !under_marked(x + w - 1, yi))
            w--;
    }
    if (w <= 0)
        return;

    interp_add(&ig, &d->dx, (uint32_t)x_adj);
    interp_add(&ig, &d->dy, (uint32_t)yi);

    y = (uint32_t)yi;

    if (c->textured) {
        const uint8_t (*drow)[512] = dither_lut[(y / (uint32_t)t->n) & 3u];
        if (pp) {
            if (S.tex_mode == 0)
                persp_span(t, c, y, x, w, ig, d, pp, drow, 0, tg, tagv, und);
            else if (S.tex_mode == 1)
                persp_span(t, c, y, x, w, ig, d, pp, drow, 1, tg, tagv, und);
            else
                persp_span(t, c, y, x, w, ig, d, pp, drow, 2, tg, tagv, und);
            return;
        }
        const TexImage *const rep = tex_rep;
        const int smooth = rep && rep_smooth(rep);
        /* smooth: the image pixels a target pixel covers across (the larger of its steps along x and y;
         * signed: a mirrored sprite steps back, which unsigned is ~4e9 texels and picks the 1x1 mip) */
        const float foot = !smooth ? 1.0f :
            fmaxf(fmaxf(fabsf((float)(int32_t)d->dx.u), fabsf((float)(int32_t)d->dy.u)) * rep_su,
                  fmaxf(fabsf((float)(int32_t)d->dx.v), fabsf((float)(int32_t)d->dy.v)) * rep_sv) * (1.0f / 16777216.0f);
        const uint32_t hu = (uint32_t)((int32_t)(d->dx.u + d->dy.u) / 2), hv = (uint32_t)((int32_t)(d->dx.v + d->dy.v) / 2);
        for (; w > 0; w--, x++) {
            uint32_t tx = tex_fetch(ig.u >> 24, ig.v >> 24), al = 255, c8 = 0;
            if (smooth)
                tx = rep_mix(rep_sample(rep, ((float)((ig.u + hu) >> 8) * (1.0f / 65536.0f) - rep_u0) * rep_su,
                                        ((float)((ig.v + hv) >> 8) * (1.0f / 65536.0f) - rep_v0) * rep_sv, foot, &al, &c8),
                             tx);
            else if (rep)
                tx = rep_mix(rep_fetch(rep, ig.u + hu, ig.v + hv, &c8), tx);
            if (tx) {
                uint32_t rgb, lo = 0;
                const int t8 = tlo && (c8 || !c->raw);  /* true colour: its low bits */
                if (c->raw) {
                    rgb = t8 ? modulate_c8(c8, 128u, 128u, 128u, &lo) : tx & 0x7FFFu;
                } else if (tlo) {
                    const uint32_t r = c->gouraud ? ig.r >> 24 : c->flat_r, g = c->gouraud ? ig.g >> 24 : c->flat_g,
                                   b = c->gouraud ? ig.b >> 24 : c->flat_b;
                    rgb = c8 ? modulate_c8(c8, r, g, b, &lo) : modulate_tc(tx, r, g, b, &lo);
                } else if (c->gouraud) {
                    rgb = modulate(tx, ig.r >> 24, ig.g >> 24, ig.b >> 24,
                                   c->dither ? drow[t->dcol[(uint32_t)x & 4095u]] : NO_DITHER_LUT);
                } else {
                    rgb = modulate(tx, c->flat_r, c->flat_g, c->flat_b,
                                   c->dither ? drow[t->dcol[(uint32_t)x & 4095u]] : NO_DITHER_LUT);
                }
                if (al < 255)
                    plot_alpha(t, (uint32_t)x, y, rgb, tx & 0x8000u, (tx & 0x8000u) ? c->blend : -1, tg, tagv, und, al,
                               t8 ? (int32_t)lo : -1);
                else {
                    plot_t(t, (uint32_t)x, y, rgb, tx & 0x8000u, (tx & 0x8000u) ? c->blend : -1, tg, tagv, und);
                    if (t8 && !((tx & 0x8000u) && c->blend >= 0))
                        tc_store(t, (uint32_t)x, y, rgb, lo);
                }
            }
            ig.u += d->dx.u;
            ig.v += d->dx.v;
            ig.r += d->dx.r;
            ig.g += d->dx.g;
            ig.b += d->dx.b;
        }
    } else if (c->gouraud) {
        const uint8_t (*drow)[512] = dither_lut[(y / (uint32_t)t->n) & 3u];
        for (; w > 0; w--, x++) {
            uint32_t r = ig.r >> 24, g = ig.g >> 24, b = ig.b >> 24, rgb;
            if (c->dither && !tlo) {
                const uint8_t *l = drow[t->dcol[(uint32_t)x & 4095u]];
                rgb = (uint32_t)l[r] | ((uint32_t)l[g] << 5) | ((uint32_t)l[b] << 10);
            } else {
                rgb = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10);
            }
            plot_t(t, (uint32_t)x, y, rgb, 0, c->blend, tg, tagv, und);
            if (tlo && c->blend < 0)
                tc_store(t, (uint32_t)x, y, rgb, (r & 7u) | (g & 7u) << 3 | (b & 7u) << 6);
            ig.r += d->dx.r;
            ig.g += d->dx.g;
            ig.b += d->dx.b;
        }
    } else if (c->blend < 0 && !S.mask_check && !und && !(t->dnear > 0.0 && TAG_KIND(tagv) == TAG_3D)) {
        uint16_t *p = &t->buf[(y & t->ym) << t->sh];
        uint16_t val = (uint16_t)(c->flat_rgb15 | S.mask_set);
        uint16_t *trow = tg ? &tg[(y & t->ym) << t->sh] : NULL;
        for (; w > 0; w--, x++) {
            p[x] = val;
            if (trow)
                trow[x] = tagv;
        }
    } else {
        for (; w > 0; w--, x++)
            plot_t(t, (uint32_t)x, y, c->flat_rgb15, 0, c->blend, tg, tagv, und);
    }
}

static void draw_span(const Target *t, const PolyCtx *c, int32_t yi, int32_t x_start, int32_t x_bound,
                      Interp ig, const InterpDelta *d, const Persp *pp)
{
    if (under)
        span(t, c, yi, x_start, x_bound, ig, d, pp, 1);
    else
        span(t, c, yi, x_start, x_bound, ig, d, pp, 0);
}

static inline void swap_vtx(TriVtx *a, TriVtx *b)
{
    TriVtx t = *a;
    *a = *b;
    *b = t;
}

static inline int64_t poly_xfp(int32_t x)
{
    return (int64_t)x * 4294967296LL + 4294967296LL - 2048;
}

static inline int64_t poly_xfp_step(int32_t dx, int32_t dy)
{
    int64_t n = (int64_t)dx * 4294967296LL;
    if (n < 0)
        n -= dy - 1;
    else if (n > 0)
        n += dy - 1;
    return n / dy;
}

static inline uint32_t idelta(const Target *t, int32_t num, int32_t den)
{
    if (t->n > 1)   /* upscaled: full precision, truncation would drift over the longer spans */
        return (uint32_t)(((int64_t)num * 16777216) / den);
    return (uint32_t)(((int64_t)num * 4096) / den) << 12;
}

/* Planes of u/w, v/w, 1/w through the three vertices; 0 when a depth is unknown. */
static int persp_setup(Persp *pp, const TriVtx *a, const TriVtx *b, const TriVtx *c)
{
    const double x1 = b->x - a->x, y1 = b->y - a->y, x2 = c->x - a->x, y2 = c->y - a->y;
    const double den = x1 * y2 - x2 * y1;
    const TriVtx *v[3] = { a, b, c };
    double *pl[3] = { pp->u, pp->v, pp->q };
    int k;
    if (a->w <= 0.0f || b->w <= 0.0f || c->w <= 0.0f || den == 0.0)
        return 0;
    for (k = 0; k < 3; k++) {
        double f[3];
        int i;
        for (i = 0; i < 3; i++)
            f[i] = (k == 0 ? v[i]->u : k == 1 ? v[i]->v : 1) / (double)v[i]->w;
        pl[k][1] = ((f[1] - f[0]) * y2 - (f[2] - f[0]) * y1) / den;
        pl[k][2] = (x1 * (f[2] - f[0]) - x2 * (f[1] - f[0])) / den;
        pl[k][0] = f[0] - pl[k][1] * a->x - pl[k][2] * a->y;
    }
    pp->umin = a->u < b->u ? (a->u < c->u ? a->u : c->u) : (b->u < c->u ? b->u : c->u);
    pp->umax = a->u > b->u ? (a->u > c->u ? a->u : c->u) : (b->u > c->u ? b->u : c->u);
    pp->vmin = a->v < b->v ? (a->v < c->v ? a->v : c->v) : (b->v < c->v ? b->v : c->v);
    pp->vmax = a->v > b->v ? (a->v > c->v ? a->v : c->v) : (b->v > c->v ? b->v : c->v);
    return 1;
}

static void draw_triangle(const Target *t, const PolyCtx *c, const TriVtx *a, const TriVtx *b, const TriVtx *cc)
{
    int32_t cy0 = S.clip_y0 * t->n, cy1 = S.clip_y1 * t->n + t->n - 1;
    Persp ps;
    const Persp *pp = (t->n > 1 && c->textured && g_pgxp_persp && (!tex_rep || rep_3d) && persp_setup(&ps, a, b, cc)) ? &ps : NULL;
    TriVtx v[3];
    unsigned cv;
    int core;
    int32_t denom;
    InterpDelta d;
    Interp ig;
    int64_t base_coord, base_step, bound_us, bound_ls;
    int right_facing;
    unsigned vo, vp, i;
    struct {
        int32_t y_coord, y_bound;
        int64_t x_coord[2], x_step[2];
        int dec;
    } tp[2];

    v[0] = *a;
    v[1] = *b;
    v[2] = *cc;

    /* Core vertex (left-most, with the hardware's tie-breaking), tracked as
     * a one-hot mask through the Y sort. */
    if (v[1].x <= v[0].x)
        cv = (v[2].x <= v[1].x) ? 4u : 2u;
    else
        cv = (v[2].x < v[0].x) ? 4u : 1u;

    if (v[2].y < v[1].y) {
        swap_vtx(&v[1], &v[2]);
        cv = ((cv >> 1) & 2u) | ((cv << 1) & 4u) | (cv & 1u);
    }
    if (v[1].y < v[0].y) {
        swap_vtx(&v[0], &v[1]);
        cv = ((cv >> 1) & 1u) | ((cv << 1) & 2u) | (cv & 4u);
    }
    if (v[2].y < v[1].y) {
        swap_vtx(&v[1], &v[2]);
        cv = ((cv >> 1) & 2u) | ((cv << 1) & 4u) | (cv & 1u);
    }
    core = (int)(cv >> 1);

    if (v[0].y == v[2].y)
        return;
    if (v[2].y - v[0].y >= 512 * t->n)
        return;
    if (abs(v[2].x - v[0].x) >= 1024 * t->n || abs(v[2].x - v[1].x) >= 1024 * t->n ||
        abs(v[1].x - v[0].x) >= 1024 * t->n)
        return;

    denom = (v[1].x - v[0].x) * (v[2].y - v[1].y) - (v[2].x - v[1].x) * (v[1].y - v[0].y);
    if (!denom)
        return;

#define CALC_DX(f) ((v[1].f - v[0].f) * (v[2].y - v[1].y) - (v[2].f - v[1].f) * (v[1].y - v[0].y))
#define CALC_DY(f) ((v[1].x - v[0].x) * (v[2].f - v[1].f) - (v[2].x - v[1].x) * (v[1].f - v[0].f))
    memset(&d, 0, sizeof(d));
    if (c->gouraud) {
        d.dx.r = idelta(t, CALC_DX(r), denom);
        d.dx.g = idelta(t, CALC_DX(g), denom);
        d.dx.b = idelta(t, CALC_DX(b), denom);
        d.dy.r = idelta(t, CALC_DY(r), denom);
        d.dy.g = idelta(t, CALC_DY(g), denom);
        d.dy.b = idelta(t, CALC_DY(b), denom);
    }
    if (c->textured) {
        d.dx.u = idelta(t, CALC_DX(u), denom);
        d.dx.v = idelta(t, CALC_DX(v), denom);
        d.dy.u = idelta(t, CALC_DY(u), denom);
        d.dy.v = idelta(t, CALC_DY(v), denom);
    }
#undef CALC_DX
#undef CALC_DY

    /* Interpolants: core vertex value + 0.5, translated back to (0,0). Upscaled, UVs get only
     * 2^-11 (more than the fixed-point drift over a span): the texel is read where coverage is
     * decided, inside the triangle, so it never comes from beyond the polygon's UV range. */
    {
        const TriVtx *cvx = &v[core];
        const uint32_t uv_bias = t->n > 1 ? (1u << 13) : (1u << 23);
        ig.r = ((uint32_t)cvx->r << 24) + (1u << 23);
        ig.g = ((uint32_t)cvx->g << 24) + (1u << 23);
        ig.b = ((uint32_t)cvx->b << 24) + (1u << 23);
        ig.u = ((uint32_t)cvx->u << 24) + uv_bias;
        ig.v = ((uint32_t)cvx->v << 24) + uv_bias;
        interp_add(&ig, &d.dx, (uint32_t)(-cvx->x));
        interp_add(&ig, &d.dy, (uint32_t)(-cvx->y));
    }

    base_coord = poly_xfp(v[0].x);
    base_step = poly_xfp_step(v[2].x - v[0].x, v[2].y - v[0].y);

    if (v[1].y == v[0].y) {
        bound_us = 0;
        right_facing = v[1].x > v[0].x;
    } else {
        bound_us = poly_xfp_step(v[1].x - v[0].x, v[1].y - v[0].y);
        right_facing = bound_us > base_step;
    }
    if (v[2].y == v[1].y)
        bound_ls = 0;
    else
        bound_ls = poly_xfp_step(v[2].x - v[1].x, v[2].y - v[1].y);

    /* The hardware walks away from the core vertex: upper half bottom-up
     * when the core vertex isn't the top one, lower half bottom-up when the
     * core vertex is the bottom one. */
    vo = core ? 1u : 0u;
    vp = (core == 2) ? 3u : 0u;

    tp[vo].y_coord = v[0 ^ vo].y;
    tp[vo].y_bound = v[1 ^ vo].y;
    tp[vo].x_coord[right_facing] = poly_xfp(v[0 ^ vo].x);
    tp[vo].x_step[right_facing] = bound_us;
    tp[vo].x_coord[!right_facing] = base_coord + (int64_t)(v[vo].y - v[0].y) * base_step;
    tp[vo].x_step[!right_facing] = base_step;
    tp[vo].dec = (int)vo;

    tp[vo ^ 1].y_coord = v[1 ^ vp].y;
    tp[vo ^ 1].y_bound = v[2 ^ vp].y;
    tp[vo ^ 1].x_coord[right_facing] = poly_xfp(v[1 ^ vp].x);
    tp[vo ^ 1].x_step[right_facing] = bound_ls;
    tp[vo ^ 1].x_coord[!right_facing] = base_coord + (int64_t)(v[1 ^ vp].y - v[0].y) * base_step;
    tp[vo ^ 1].x_step[!right_facing] = base_step;
    tp[vo ^ 1].dec = (int)vp;

    for (i = 0; i < 2; i++) {
        int32_t yi = tp[i].y_coord;
        int32_t yb = tp[i].y_bound;
        int64_t lc = tp[i].x_coord[0], ls = tp[i].x_step[0];
        int64_t rc = tp[i].x_coord[1], rs = tp[i].x_step[1];

        if (tp[i].dec) {
            while (yi > yb) {
                int32_t y;
                yi--;
                lc -= ls;
                rc -= rs;
                y = t->n == 1 ? sext11((uint32_t)yi) : yi;
                if (y < cy0)
                    break;
                if (y > cy1 || !(under ? band_rows(y) : band_row(y)))
                    continue;
                draw_span(t, c, yi, fp_int(lc), fp_int(rc), ig, &d, pp);
            }
        } else {
            while (yi < yb) {
                int32_t y = t->n == 1 ? sext11((uint32_t)yi) : yi;
                if (y > cy1)
                    break;
                if (y >= cy0 && (under ? band_rows(y) : band_row(y)))
                    draw_span(t, c, yi, fp_int(lc), fp_int(rc), ig, &d, pp);
                yi++;
                lc += ls;
                rc += rs;
            }
        }
    }
}

/* A polygon in the upscaled copy (triangles v0 v1 v2 and, for a quad, v1 v2 v3), then, where it
 * left the background showing, as the console draws it at its corners u (NULL: none; see under). */
static void draw_up(const PolyCtx *c, const TriVtx *v, const TriVtx *u, int quad)
{
    draw_triangle(&TH, c, &v[0], &v[1], &v[2]);
    if (quad) {
        dt_tri = 1;
        draw_triangle(&TH, c, &v[1], &v[2], &v[3]);
        dt_tri = 0;
    }
    if (u) {
        under = 1;
        draw_triangle(&TN, c, &u[0], &u[1], &u[2]);
        if (quad)
            draw_triangle(&TN, c, &u[1], &u[2], &u[3]);
        under = 0;
    }
}

/* Seams (see under): a run of pixels across or down, narrower than a console pixel, drawn before
 * the 3D polygons on both sides of it (two different ones: not a hole in one texture), both of them
 * in front of what shows in it, is a gap between models that meet on the console, showing what is
 * behind them: filled from its two sides. The run ends at the first pixel drawn after all of it.
 * An outline has something drawn before it on one side only; where an edge of the ground runs
 * close by, the ground on the far side is drawn later but lies in the same plane, not in front,
 * and filling it gave the outline spikes. All runs across are filled first, then all runs down,
 * from a copy of the picture as the first pass left it (snap): the picture is the same however the
 * rows are shared out among band workers. Columns x0.. of rows ya..yb - 1 of the upscaled copy
 * buf, tag, with the planes qpl. */
static inline int tag_older(uint32_t a, uint32_t b)     /* a drawn before b */
{
    return ((b - a) & 0x3FFFu) - 1u < 0x1FFFu;
}

#define SEAM_NEARER 1.01            /* in front: 1/w at least this much larger (1% nearer) */

/* The plane of 1/w over native pixels (drawing offset included, whatever the upscale) through 3D
 * polygon v's corners (upscaled by n; the first three, or for a quad the last three if those are in
 * a line), into pl; 0 when a depth is unknown. */
static void seam_plane(double *pl, const TriVtx *v, int quad, int32_t n)
{
    int k;
    pl[0] = pl[1] = pl[2] = 0.0;
    for (k = 0; k <= quad; k++) {
        const TriVtx *a = &v[k], *b = &v[k + 1], *c = &v[k + 2];
        const double ax = (double)a->x / n, ay = (double)a->y / n;
        const double x1 = (double)b->x / n - ax, y1 = (double)b->y / n - ay, x2 = (double)c->x / n - ax, y2 = (double)c->y / n - ay;
        const double den = x1 * y2 - x2 * y1;
        double q0, q1, q2;
        if (a->w <= 0.0f || b->w <= 0.0f || c->w <= 0.0f || den == 0.0)
            continue;
        q0 = 1.0 / a->w;
        q1 = 1.0 / b->w - q0;
        q2 = 1.0 / c->w - q0;
        pl[1] = (q1 * y2 - q2 * y1) / den;
        pl[2] = (x1 * q2 - x2 * q1) / den;
        pl[0] = q0 - pl[1] * ax - pl[2] * ay;
        return;
    }
}

/* Experiment (depth test): a 2D rectangle at a projected point (a field object: the bamboo shoot)
 * stands at its anchor's depth z: tagged like a 3D polygon with a flat plane of 1/z, so 3D drawn
 * after it and behind it leaves it showing, and it is hidden by 3D drawn before it and in front of
 * it. Not the people and sprites built from polygons: their shadows lie on the floor, not at the
 * feet's depth, and showed over a chair seat in front of them. */
static void sprite_depth_tag(const PgxpWord *t)
{
    if (TH.dnear > 0.0 && TH.qpl && t && t->z > 0.0f && !IS_HUD(t->cx) && t->cx != MENU_CX) {
        double *pl = &TH.qpl[3 * (cur_tag & 0x3FFFu)];
        cur_tag = (uint16_t)(TAG_3D | (cur_tag & 0x3FFFu));
        pl[0] = pl[QPL2] = 1.0 / t->z;
        pl[1] = pl[2] = pl[QPL2 + 1] = pl[QPL2 + 2] = 0.0;
    }
}

/* Are the 3D polygons tagged l and r in front of what tag m drew (a fill or a 2D object: far
 * away) at native (x, y)? */
static inline int seam_behind(const double *qpl, uint32_t m, uint32_t l, uint32_t r, double x, double y)
{
    const double *pl = &qpl[3 * (l & 0x3FFFu)], *pr = &qpl[3 * (r & 0x3FFFu)], *pm = &qpl[3 * (m & 0x3FFFu)];
    const double qm = TAG_KIND(m) == TAG_3D ? pm[0] + pm[1] * x + pm[2] * y : 0.0;
    return pl[0] + pl[1] * x + pl[2] * y > qm * SEAM_NEARER && pr[0] + pr[1] * x + pr[2] * y > qm * SEAM_NEARER;
}

#define SEAM_ROW(p, yy) (&(p)[(uint32_t)(((yy) % (512 * TH.n) + 512 * TH.n) % (512 * TH.n)) << TH.sh])

/* ... across, in this band's rows, then copied to snap */
static void seam_across(uint16_t *buf, const uint16_t *tag, const double *qpl, uint16_t *snap, int32_t x0, int32_t w,
                        int32_t ya, int32_t yb)
{
    const int32_t n = TH.n;
    int32_t x, y, k, e;
    for (y = ya; y < yb; y++) {
        uint16_t *row = SEAM_ROW(buf, y);
        const uint16_t *tr = SEAM_ROW(tag, y);
        if (!band_row(y))
            continue;
        for (x = x0 + 1; x < x0 + w - 1; x++) {
            uint32_t l, m, r;
#ifdef __SSE2__
            if (x + 8 <= x0 + w) {      /* 8 pixels each as its left neighbour: nothing starts here */
                int same = _mm_movemask_epi8(_mm_cmpeq_epi16(_mm_loadu_si128((const __m128i *)&tr[x]),
                                                              _mm_loadu_si128((const __m128i *)&tr[x - 1])));
                if (same == 0xFFFF) {
                    x += 7;
                    continue;
                }
                x += __builtin_ctz(~same & 0xFFFF) / 2;
            }
#endif
            l = tr[x - 1];
            m = tr[x];
            if (m == l || TAG_KIND(l) != TAG_3D || !tag_older(m, l))
                continue;
            for (e = x + 1; e < x0 + w && e - x <= n && (tr[e] == m || tag_older(tr[e], m)); e++)
                ;
            if (e >= x0 + w || e - x > n)
                continue;
            r = tr[e];
            if (r != l && TAG_KIND(r) == TAG_3D && seam_behind(qpl, m, l, r, (x + e - 1) * 0.5 / n, (double)y / n))
                for (k = x; k < e; k++)
                    row[k] = k - x < (e - x + 1) / 2 ? row[x - 1] : row[e];
            x = e - 1;
        }
        memcpy(&SEAM_ROW(snap, y)[x0], &row[x0], (size_t)w * sizeof *row);
    }
}

/* ... down, filling this band's rows: each run is decided from where it starts (the rows above
 * one of this band's stripes that a run into it can start in included) */
static void seam_down(uint16_t *buf, const uint16_t *tag, const double *qpl, const uint16_t *snap, int32_t x0, int32_t w,
                      int32_t ya, int32_t yb)
{
    const int32_t n = TH.n;
    int32_t s, se, x, y, k, e;
    for (s = ya; s < yb; s = se) {
        se = band_nb ? (int32_t)(((uint32_t)s / BAND_STRIPE + 1u) * BAND_STRIPE) : yb;
        if (se > yb)
            se = yb;
        if (!band_row(s))
            continue;
        for (y = s - n + 1 > ya + 1 ? s - n + 1 : ya + 1; y < se; y++) {
            const uint16_t *tr = SEAM_ROW(tag, y), *up = SEAM_ROW(tag, y - 1);
            for (x = x0; x < x0 + w; x++) {
                uint32_t m, a, b;
#ifdef __SSE2__
                if (x + 8 <= x0 + w) {  /* 8 pixels each as the one above: nothing starts here */
                    int same = _mm_movemask_epi8(_mm_cmpeq_epi16(_mm_loadu_si128((const __m128i *)&tr[x]),
                                                                  _mm_loadu_si128((const __m128i *)&up[x])));
                    if (same == 0xFFFF) {
                        x += 7;
                        continue;
                    }
                    x += __builtin_ctz(~same & 0xFFFF) / 2;
                }
#endif
                m = tr[x];
                a = up[x];
                if (m == a || TAG_KIND(a) != TAG_3D || !tag_older(m, a))
                    continue;
                for (e = y + 1; e < yb && e - y <= n; e++) {
                    uint32_t t = SEAM_ROW(tag, e)[x];
                    if (t != m && !tag_older(t, m))
                        break;
                }
                if (e >= yb || e - y > n)
                    continue;
                b = SEAM_ROW(tag, e)[x];
                if (b != a && TAG_KIND(b) == TAG_3D && seam_behind(qpl, m, a, b, (double)x / n, (y + e - 1) * 0.5 / n))
                    for (k = y; k < e; k++)
                        if (k >= s && k < se)
                            SEAM_ROW(buf, k)[x] = k - y < (e - y + 1) / 2 ? SEAM_ROW(snap, y - 1)[x] : SEAM_ROW(snap, e)[x];
            }
        }
    }
}

/* ======================================================================= */
/* Upscaled polygons in bands                                               */
/* ======================================================================= */

/* With upscaling, the GPU draws each polygon into the native VRAM itself (the game reads that
 * back, and textures come from it) and queues its upscaled drawing: band workers (threads, each
 * with a copy of this file of its own: gpu_band1.c ...) draw the queue in order, each into its
 * stripes of the picture (band_row). Every upscaled pixel gets the same polygons in the same
 * order as when drawn here, so the picture is the same. The GPU waits for the queue to be drawn
 * before it draws anything else upscaled (sprites, lines, fills, copies, transfers), before the
 * picture is shown, and before it draws natively over a texture a queued polygon reads. An item
 * holds what drawing the polygon reads besides the native VRAM. */
#define BQ 4096                     /* queue size (a power of 2) */
#define BAND_MAX 4                  /* band workers at most */
typedef struct {
    PolyCtx c;
    TriVtx v[4], u[4];              /* u: the console's corners, native (under) */
    int quad, under, persp;
    uint16_t tag;
    uint32_t dclear;                /* dt_clear when it was queued */
    int seam;                       /* 1, 2: not a polygon but seam_across, seam_down of the picture: */
    uint16_t *sbuf, *stag, *ssnap;  /* ... buf, tag, snap, columns sx0 .. + sw, rows sy0 .. + sh, */
    const double *sqpl;             /* ... and the planes */
    int32_t sx0, sy0, sw, sh;
    uint32_t tp_x, tp_y, tex_mode, tw_and_u, tw_or_u, tw_and_v, tw_or_v;
    int32_t clip_x0, clip_y0, clip_x1, clip_y1;
    uint32_t mask_set, mask_check, disp_mode, dfe, field;
    const TexImage *rep;            /* tex_rep, rep_3d, rep_u0 .. rep_sv */
    int rep3;
    float ru0, rv0, rsu, rsv, rrot, rrb, rvh;
    int rown;
    uint16_t clut[256];
} BandItem;

#ifdef GPU_BAND
/* Draws queue items from .. to - 1 (ring[i % BQ]) into stripe k of nb (band_row). th: the GPU's
 * upscaled target (copied when gen changes). */
void GPU_BAND_RUN(const BandItem *ring, uint64_t from, uint64_t to, const Target *th, uint32_t gen,
                  const uint16_t *vram, int k, int nb)
{
    static uint32_t seen;
    if (!dither_lut_ready)
        build_dither_lut();
    if (gen != seen) {
        TH = *th;
        seen = gen;
    }
    tex_vram = vram;
    band_k = k;
    band_nb = nb;
    for (; from < to; from++) {
        const BandItem *it = &ring[from & (BQ - 1)];
        if (it->seam) {
            if (it->seam == 1)
                seam_across(it->sbuf, it->stag, it->sqpl, it->ssnap, it->sx0, it->sw, it->sy0, it->sy0 + it->sh);
            else
                seam_down(it->sbuf, it->stag, it->sqpl, it->ssnap, it->sx0, it->sw, it->sy0, it->sy0 + it->sh);
            continue;
        }
        S.tp_x = it->tp_x;
        S.tp_y = it->tp_y;
        S.tex_mode = it->tex_mode;
        S.tw_and_u = it->tw_and_u;
        S.tw_or_u = it->tw_or_u;
        S.tw_and_v = it->tw_and_v;
        S.tw_or_v = it->tw_or_v;
        S.clip_x0 = it->clip_x0;
        S.clip_y0 = it->clip_y0;
        S.clip_x1 = it->clip_x1;
        S.clip_y1 = it->clip_y1;
        S.mask_set = it->mask_set;
        S.mask_check = it->mask_check;
        S.disp_mode = it->disp_mode;
        S.dfe = it->dfe;
        S.field = it->field;
        tex_clut = it->clut;
        tex_rep = it->rep;
        rep_3d = it->rep3;
        rep_u0 = it->ru0;
        rep_v0 = it->rv0;
        rep_su = it->rsu;
        rep_sv = it->rsv;
        rep_rot = it->rrot;
        rep_rb = it->rrb;
        rep_vh = it->rvh;
        rep3_own = it->rown;
        g_pgxp_persp = it->persp;
        cur_tag = it->tag;
        dt_clear = it->dclear;
        draw_up(&it->c, it->v, it->under ? it->u : NULL, it->quad);
    }
}
#endif

#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
typedef void (*BandRun)(const BandItem *, uint64_t, uint64_t, const Target *, uint32_t, const uint16_t *, int, int);
#ifdef GPU_VIEW2
/* the second view's GPU has band workers of its own (gpu_view2_band1.c ...): the game's draw the
 * game's queue at the same time */
#define band1_run view2_band1_run
#define band2_run view2_band2_run
#define band3_run view2_band3_run
#define band4_run view2_band4_run
#endif
void band1_run(const BandItem *, uint64_t, uint64_t, const Target *, uint32_t, const uint16_t *, int, int);
void band2_run(const BandItem *, uint64_t, uint64_t, const Target *, uint32_t, const uint16_t *, int, int);
void band3_run(const BandItem *, uint64_t, uint64_t, const Target *, uint32_t, const uint16_t *, int, int);
void band4_run(const BandItem *, uint64_t, uint64_t, const Target *, uint32_t, const uint16_t *, int, int);
static const BandRun band_run[BAND_MAX] = { band1_run, band2_run, band3_run, band4_run };
void place_thread(int which, int nbands);       /* cpu_place.c */

#define BQ_WAKE 64                  /* sleeping workers are woken once this many items wait */
static BandItem *bq;
static uint64_t bq_pub;                       /* items queued (the GPU's count) */
static uint64_t bq_woke;                      /* bq_pub when the workers were last woken */
static _Atomic uint64_t bq_head;              /* items queued, for the workers */
static _Atomic uint64_t bq_done[BAND_MAX];    /* items each worker has drawn */
static _Atomic int bq_sleepers, bq_syncing, nbands;
static int band_threads, band_planned;       /* started; to be started (place_thread) */
static uint32_t th_gen = 1;                   /* changes with TH */
/* the native VRAM queued polygons read textures from: a bit per 16x16 tile, rows of 64 */
static uint64_t tex_pend[32];
static int tex_pend_any;

static inline void cpu_relax(void)
{
#ifdef __SSE2__
    _mm_pause();
#endif
}

static uint64_t band_min_done(void)
{
    uint64_t m = bq_pub;
    int k, nb = atomic_load(&nbands);
    for (k = 0; k < nb; k++) {
        uint64_t d = atomic_load(&bq_done[k]);
        if (d < m)
            m = d;
    }
    return m;
}

static int band_worker(void *arg)
{
    int k = (int)(intptr_t)arg, spin;
    uint64_t done = atomic_load(&bq_head);
    /* a performance core of its own, or where the game's thread runs (a worker on a slow core would
     * hold the others up, as every picture waits for all of them) */
    place_thread(1 + INTERP_WORKERS + k, band_planned);
    atomic_store(&bq_done[k], done);
    for (;;) {
        uint64_t head = atomic_load(&bq_head);
        if (head != done) {
            int nb = atomic_load(&nbands);
            if (k < nb)
                band_run[k](bq, done, head, &TH, th_gen, S.vram, k, nb);
            done = head;
            atomic_store(&bq_done[k], done);
            if (atomic_load(&bq_syncing)) {
                wk_lock();
                wk_wake(WK_DONE);
                wk_unlock();
            }
            continue;
        }
        for (spin = 0; spin < 256 && atomic_load_explicit(&bq_head, memory_order_relaxed) == done; spin++)
            cpu_relax();
        if (atomic_load(&bq_head) != done)
            continue;
        wk_lock();
        atomic_fetch_add(&bq_sleepers, 1);
        while (atomic_load(&bq_head) == done)
            wk_wait(WK_WORK);
        atomic_fetch_sub(&bq_sleepers, 1);
        wk_unlock();
    }
    return 0;
}

/* wait until the queue is drawn */
static void band_sync(void)
{
    if (!atomic_load(&nbands))
        return;
    if (band_min_done() < bq_pub) {
        atomic_store(&bq_syncing, 1);
        bq_woke = bq_pub;
        wk_lock();
        wk_wake(WK_WORK);
        while (band_min_done() < bq_pub)
            wk_wait(WK_DONE);
        wk_unlock();
        atomic_store(&bq_syncing, 0);
    }
    if (tex_pend_any) {
        memset(tex_pend, 0, sizeof tex_pend);
        tex_pend_any = 0;
    }
}

/* Before drawing natively over x0..x1, y0..y1 (as given to draw_triangle): wait if a queued
 * polygon reads a texture there. Coordinates beyond +-1024 wrap around: wait to be safe. */
static void band_native_draw(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    uint64_t bits = 0;
    int32_t tx, ty;
    if (!tex_pend_any)
        return;
    if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023) {
        band_sync();
        return;
    }
    x0 = x0 < S.clip_x0 ? S.clip_x0 : x0;
    x1 = x1 > S.clip_x1 ? S.clip_x1 : x1;
    y0 = y0 < S.clip_y0 ? S.clip_y0 : y0;
    y1 = y1 > S.clip_y1 ? S.clip_y1 : y1;
    if (x0 > x1 || y0 > y1)
        return;
    for (tx = x0 >> 4; tx <= x1 >> 4; tx++)
        bits |= 1ull << (tx & 63);
    for (ty = y0 >> 4; ty <= y1 >> 4; ty++)
        if (tex_pend[ty & 31] & bits) {
            band_sync();
            return;
        }
}

static void band_push(const PolyCtx *c, const TriVtx *v, const TriVtx *u, int quad, const TexImage *rep, int rep3)
{
    BandItem *it;
    if (bq_pub - band_min_done() >= BQ)
        band_sync();
    it = &bq[bq_pub & (BQ - 1)];
    it->c = *c;
    memcpy(it->v, v, (quad ? 4 : 3) * sizeof *v);
    if (u)
        memcpy(it->u, u, (quad ? 4 : 3) * sizeof *u);
    it->quad = quad;
    it->under = u != NULL;
    it->tag = cur_tag;
    it->dclear = dt_clear;
    it->seam = 0;
    it->persp = g_pgxp_persp;
    it->tp_x = S.tp_x;
    it->tp_y = S.tp_y;
    it->tex_mode = S.tex_mode;
    it->tw_and_u = S.tw_and_u;
    it->tw_or_u = S.tw_or_u;
    it->tw_and_v = S.tw_and_v;
    it->tw_or_v = S.tw_or_v;
    it->clip_x0 = S.clip_x0;
    it->clip_y0 = S.clip_y0;
    it->clip_x1 = S.clip_x1;
    it->clip_y1 = S.clip_y1;
    it->mask_set = S.mask_set;
    it->mask_check = S.mask_check;
    it->disp_mode = S.disp_mode;
    it->dfe = S.dfe;
    it->field = S.field;
    it->rep = rep;
    it->rep3 = rep3;
    it->ru0 = rep_u0;
    it->rv0 = rep_v0;
    it->rsu = rep_su;
    it->rsv = rep_sv;
    it->rrot = rep_rot;
    it->rrb = rep_rb;
    it->rvh = rep_vh;
    it->rown = rep3_own;
    if (c->textured) {
        /* the texture page it reads: 64, 128 or 256 halfwords wide, 256 lines */
        uint32_t w = S.tex_mode == 0 ? 64u : S.tex_mode == 1 ? 128u : 256u, i;
        uint64_t bits = 0;
        if (S.tex_mode < 2)
            memcpy(it->clut, S.clut, sizeof it->clut);
        for (i = 0; i < w / 16u; i++)
            bits |= 1ull << (((S.tp_x >> 4) + i) & 63u);
        for (i = 0; i < 16u; i++)
            tex_pend[((S.tp_y >> 4) + i) & 31u] |= bits;
        tex_pend_any = 1;
    }
    bq_pub++;
    atomic_store(&bq_head, bq_pub);
    /* waking the workers takes the lock and sends them through the scheduler: woken for every
     * polygon (workers asleep between slowly coming polygons), that cost frames tens of ms */
    if (bq_pub - bq_woke >= BQ_WAKE && atomic_load(&bq_sleepers)) {
        bq_woke = bq_pub;
        wk_lock();
        wk_wake(WK_WORK);
        wk_unlock();
    }
}

/* The band workers' seam_across (kind 1) or seam_down (2) of the picture in buf, tag */
static void band_push_seam(int kind, uint16_t *buf, uint16_t *tag, const double *qpl, uint16_t *snap, int32_t x0,
                           int32_t y0, int32_t w, int32_t h)
{
    BandItem *it;
    if (bq_pub - band_min_done() >= BQ)
        band_sync();
    it = &bq[bq_pub & (BQ - 1)];
    it->seam = kind;
    it->sbuf = buf;
    it->stag = tag;
    it->ssnap = snap;
    it->sqpl = qpl;
    it->sx0 = x0;
    it->sy0 = y0;
    it->sw = w;
    it->sh = h;
    bq_pub++;
    atomic_store(&bq_head, bq_pub);
}

/* n band workers draw the upscaled polygons (0: the GPU draws them itself); after gpu_set_upscale */
void gpu_set_threads(int n)
{
    band_sync();
    if (n > BAND_MAX)
        n = BAND_MAX;
    if (n > 0 && (!TH.buf || (!bq && !(bq = malloc(BQ * sizeof *bq)))))
        n = 0;
    if (n > band_planned)
        band_planned = n;
    while (band_threads < n && wk_thread(band_worker, (void *)(intptr_t)band_threads))
        band_threads++;
    atomic_store(&nbands, n < band_threads ? n : band_threads);
}

int gpu_threads(void)
{
    return atomic_load(&nbands);
}
#define BAND_SYNC() band_sync()
#else
#define BAND_SYNC() ((void)0)
#endif

/* 3D texture packs: the images the game uploaded (GP0 A0h), each a rectangle of VRAM, by which the
 * 3D polygons' textures are found (texpack_poly3d). The game uploads an image a row at a time: a row
 * right below the image uploaded last, as wide, is more of it (as DuckStation's texture replacement
 * does). Writing over an image later (an upload, a fill, a copy, drawing) makes a hole in it, or
 * removes it when it covers it all or it has UP3_HOLES already: a polygon reading a hole is drawn
 * as usual. Kept newest last; an in-between picture's redraw gets a copy (InterpJob). */
#define UP3_N 1024
#define UP3_HOLES 8
typedef struct {
    int32_t x, y, w, h;
    uint64_t fnv;                   /* FNV-1a of w and the halfwords, row by row */
    uint64_t id;                    /* the image's hash (fnv and h): texpack_key3d's u */
    uint32_t serial;                /* new whenever it changes */
    int nhole;
    int16_t hole[UP3_HOLES][4];     /* x0, y0, x1, y1, inclusive */
    uint16_t used4;                 /* the indices its texels use, read as 4-bit ones */
    uint64_t used8[4];              /* ... as 8-bit ones */
    int kind;                       /* UP3_UPLOAD, UP3_JOINED (up3_join), UP3_COPIED (up3_copied) */
    int32_t sx, sy;                 /* where its texels are (a copy's: its source; else x, y) */
    int32_t rot, rb, rh;            /* a copy's: row r of its band rb .. rb + rh - 1 is row rb + (r - rb + rot)
                                     * mod rh at sx, sy (the rest as it is) */
} Up3;
enum { UP3_UPLOAD, UP3_JOINED, UP3_COPIED };
typedef struct {
    int n;
    uint32_t serial, last;          /* last: the serial of the image the last upload made or grew */
    Up3 e[UP3_N];
} Up3Set;
static Up3Set up3;
static int up3_hit;                 /* the image texpack_poly3d found last */

static void up3_remove(int i)
{
    memmove(&up3.e[i], &up3.e[i + 1], (size_t)(up3.n - i - 1) * sizeof *up3.e);
    up3.n--;
}

/* An upload over whole images: those it covers (up3_punch, while up3_keep_on), for up3_restore */
#define UP3_KEEP 64
static Up3 up3_keep[UP3_KEEP];
static int up3_nkeep, up3_keep_on;

/* VRAM x .. x + w - 1, y .. y + h - 1 written */
static void up3_punch(int32_t x, int32_t y, int32_t w, int32_t h)
{
    int32_t x1 = x + w - 1, y1 = y + h - 1;
    int i;
    if (!(g_texpack3d || g_texdump3d))
        return;
    for (i = up3.n - 1; i >= 0; i--) {
        Up3 *e = &up3.e[i];
        int32_t ex1 = e->x + e->w - 1, ey1 = e->y + e->h - 1;
        if (x > ex1 || x1 < e->x || y > ey1 || y1 < e->y)
            continue;
        if ((x <= e->x && x1 >= ex1 && y <= e->y && y1 >= ey1) || e->nhole == UP3_HOLES) {
            if (up3_keep_on && e->kind == UP3_UPLOAD && !e->nhole && up3_nkeep < UP3_KEEP)
                up3_keep[up3_nkeep++] = *e;
            up3_remove(i);
            continue;
        }
        e->hole[e->nhole][0] = (int16_t)(x > e->x ? x : e->x);
        e->hole[e->nhole][1] = (int16_t)(y > e->y ? y : e->y);
        e->hole[e->nhole][2] = (int16_t)(x1 < ex1 ? x1 : ex1);
        e->hole[e->nhole][3] = (int16_t)(y1 < ey1 ? y1 : ey1);
        e->nhole++;
        e->serial = ++up3.serial;
    }
}

/* e's hash and indices, of rows y0 .. h - 1 of its texels (more rows: from y0 on; else from 0) */
static void up3_hash(Up3 *e, int32_t y0)
{
    int32_t i, j;
    if (!y0) {
        e->fnv = (0xCBF29CE484222325ull ^ (uint32_t)e->w) * 0x100000001B3ull;
        e->used4 = 0;
        memset(e->used8, 0, sizeof e->used8);
    }
    for (j = y0; j < e->h; j++) {
        const uint16_t *row = &S.vram[(uint32_t)(e->sy + j) << 10 | (uint32_t)e->sx];
        for (i = 0; i < e->w; i++) {
            uint32_t t = row[i];
            e->fnv = (e->fnv ^ t) * 0x100000001B3ull;
            e->used4 |= (uint16_t)(1u << (t & 15u) | 1u << (t >> 4 & 15u) | 1u << (t >> 8 & 15u) | 1u << (t >> 12));
            e->used8[(t & 255u) >> 6] |= 1ull << (t & 63u);
            e->used8[t >> 14] |= 1ull << (t >> 8 & 63u);
        }
    }
    e->id = (e->fnv ^ (uint32_t)e->h) * 0x100000001B3ull;
}

/* a new image x, y, w x h, its texels at sx, sy (newest; the oldest goes when the list is full) */
static Up3 *up3_new(int32_t x, int32_t y, int32_t w, int32_t h, int32_t sx, int32_t sy, int32_t rot, int kind)
{
    Up3 *e;
    if (up3.n == UP3_N)
        up3_remove(0);
    e = &up3.e[up3.n++];
    memset(e, 0, sizeof *e);
    e->x = x;
    e->y = y;
    e->w = w;
    e->h = h;
    e->sx = sx;
    e->sy = sy;
    e->rot = rot;
    e->rh = h;
    e->kind = kind;
    up3_hash(e, 0);
    e->serial = ++up3.serial;
    return e;
}

/* VRAM x .. x + w - 1, y .. y + h - 1 uploaded (the GPU's VRAM holds it): an image, or more rows of the
 * last one, or a column right of it (the summit's sky and far hills come a column at a time, 1
 * halfword wide). Its key is that of the whole rectangle sent at once. Returns it (NULL: not kept,
 * across VRAM's edge) */
static Up3 *up3_add(int32_t x, int32_t y, int32_t w, int32_t h)
{
    Up3 *e = up3.n ? &up3.e[up3.n - 1] : NULL;
    if (x + w > 1024 || y + h > 512)
        return NULL;
    if (e && e->serial == up3.last && !e->nhole && e->kind == UP3_UPLOAD) {
        if (e->x == x && e->w == w && e->y + e->h == y) {
            e->h += h;
            up3_hash(e, e->h - h);
            e->serial = up3.last = ++up3.serial;
            return e;
        }
        if (w == 1 && e->y == y && e->h == h && e->x + e->w == x) {
            e->w++;
            up3_hash(e, 0);
            e->serial = up3.last = ++up3.serial;
            return e;
        }
    }
    e = up3_new(x, y, w, h, x, y, 0, UP3_UPLOAD);
    up3.last = e->serial;
    return e;
}

/* the upload just done covered whole images (up3_keep): each whose texels came back the same stays,
 * newer than the upload's image, so a polygon inside it keeps its key (the farm's ground page comes
 * as 16 pieces, and after the shipping window as one upload of them all, 64 x 256, whose key also
 * changes from visit to visit) */
static void up3_restore(int32_t x, int32_t y, int32_t w, int32_t h)
{
    int i;
    if (h == 1)                         /* ponytail: a row of an image sent a row at a time: kept ones would
                                         * come after it and stop the next row joining it (up3_add) */
        up3_nkeep = 0;
    for (i = 0; i < up3_nkeep; i++) {
        Up3 t = up3_keep[i];
        if (t.x == x && t.y == y && t.w == w && t.h == h)
            continue;                   /* (the upload's own image again) */
        up3_hash(&t, 0);
        if (t.id != up3_keep[i].id)
            continue;
        if (up3.n == UP3_N)
            up3_remove(0);
        t.serial = ++up3.serial;
        up3.e[up3.n++] = t;
    }
    up3_nkeep = 0;
}

/* No one image holds the texels x0 .. x1, y0 .. y1: the images beside each other there (no holes, up
 * to 8; any written over since left out) that together are a rectangle holding them, as one more image (the river's water is two
 * uploads 8 halfwords wide; the mine's dug soil reads 1 texel of the image beside its own). Only
 * then: a polygon inside one of them keeps that one's key. NULL: none */
static const Up3 *up3_join(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const Up3 *f[8];
    int32_t ux0 = 1024, uy0 = 512, ux1 = -1, uy1 = -1;
    int64_t area = 0;
    int n = 0, i, j;
    for (i = up3.n - 1; i >= 0; i--) {
        const Up3 *e = &up3.e[i];
        if (e->kind != UP3_UPLOAD || e->nhole || x0 > e->x + e->w - 1 || x1 < e->x || y0 > e->y + e->h - 1 ||
            y1 < e->y)
            continue;                       /* (written over since: what's left of it isn't the image) */
        if (n == 8)
            return NULL;
        f[n++] = e;
        ux0 = e->x < ux0 ? e->x : ux0;
        uy0 = e->y < uy0 ? e->y : uy0;
        ux1 = e->x + e->w - 1 > ux1 ? e->x + e->w - 1 : ux1;
        uy1 = e->y + e->h - 1 > uy1 ? e->y + e->h - 1 : uy1;
        area += (int64_t)e->w * e->h;
    }
    if (n < 2 || ux0 > x0 || uy0 > y0 || ux1 < x1 || uy1 < y1 || area != (int64_t)(ux1 - ux0 + 1) * (uy1 - uy0 + 1))
        return NULL;
    for (i = 0; i < n; i++)                 /* the same area: they cover it if none overlap */
        for (j = i + 1; j < n; j++)
            if (f[i]->x <= f[j]->x + f[j]->w - 1 && f[j]->x <= f[i]->x + f[i]->w - 1 &&
                f[i]->y <= f[j]->y + f[j]->h - 1 && f[j]->y <= f[i]->y + f[i]->h - 1)
                return NULL;
    return up3_new(ux0, uy0, ux1 - ux0 + 1, uy1 - uy0 + 1, ux0, uy0, 0, UP3_JOINED);
}

/* VRAM copied dx, dy <- sx, sy, w x h. The game scrolls a texture by copying a strip over it each
 * frame, as two copies (the part that wraps round to the top): the river's water, the clouds. The
 * place copied to is an image of the texels copied from (their key; the rows turned by rot); the
 * second copy of a scroll, beside the first in both places, makes one image with it. When the strip
 * is part of an image whose other texels are at the place copied to as well (the river's water: 31
 * of its 32 rows scroll), the image is that whole one, only the rows copied turned; all but 1 texel in
 * 16 of them will do (the beach's sea: 63 of 64 rows copied from one of its animation frames, the
 * row left over from another). */
static struct { int32_t sx, sy, dx, dy, w, h; uint32_t serial; } up3_copy_last;

static void up3_copied(int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t w, int32_t h)
{
    int32_t Dy = dy, Sy = sy, H = h, rot = 0;
    int i;
    const Up3 *e;
    if (!(g_texpack3d || g_texdump3d) || sx + w > 1024 || sy + h > 512 || dx + w > 1024 || dy + h > 512 ||
        w * h > 65536 || (sx < dx + w && dx < sx + w && sy < dy + h && dy < sy + h))
        return;
    for (i = up3.n - 1; i >= 0 && up3.e[i].serial != up3_copy_last.serial; i--)
        ;
    if (i >= 0 && up3_copy_last.serial && up3_copy_last.sx == sx && up3_copy_last.dx == dx && up3_copy_last.w == w &&
        (up3_copy_last.dy == dy + h || dy == up3_copy_last.dy + up3_copy_last.h) &&
        (up3_copy_last.sy == sy + h || sy == up3_copy_last.sy + up3_copy_last.h)) {
        Dy = dy < up3_copy_last.dy ? dy : up3_copy_last.dy;
        Sy = sy < up3_copy_last.sy ? sy : up3_copy_last.sy;
        H = h + up3_copy_last.h;
        rot = (((sy - Sy) - (dy - Dy)) % H + H) % H;
        if ((((up3_copy_last.sy - Sy) - (up3_copy_last.dy - Dy)) % H + H) % H == rot)
            up3_remove(i);
        else {
            Dy = dy;
            Sy = sy;
            H = h;
            rot = 0;
        }
    }
    for (i = up3.n - 1; i >= 0; i--)          /* the image the strip is part of */
        if (up3.e[i].kind != UP3_COPIED && !up3.e[i].nhole && up3.e[i].x <= sx && sx + w <= up3.e[i].x + up3.e[i].w &&
            up3.e[i].y <= Sy && Sy + H <= up3.e[i].y + up3.e[i].h)
            break;
    e = i >= 0 ? &up3.e[i] : up3_join(sx, Sy, sx + w - 1, Sy + H - 1);
    if (e) {
        const int32_t ex = e->x, ey = e->y, ew = e->w, eh = e->h, ox = sx - ex, oy = Sy - ey, X = dx - ox, Y = Dy - oy;
        const int32_t same = X >= 0 && Y >= 0 && X + ew <= 1024 && Y + eh <= 512 && ew * eh <= 65536 &&
                             !(X < ex + ew && ex < X + ew && Y < ey + eh && ey < Y + eh);
        int32_t j, c, diff = 0;
        for (j = 0; j < eh && same && diff * 16 <= ew * eh; j++)   /* the rest of it there too (the copy's own:
                                                                     * about to be), but for 1 texel in 16 */
            for (c = 0; c < ew; c++)
                diff += !((j >= oy && j < oy + H && c >= ox && c < ox + w) ||
                          S.vram[(uint32_t)(Y + j) << 10 | (uint32_t)(X + c)] == S.vram[(uint32_t)(ey + j) << 10 | (uint32_t)(ex + c)]);
        if (same && diff * 16 <= ew * eh) {
            Up3 *n = up3_new(X, Y, ew, eh, ex, ey, rot, UP3_COPIED);
            n->rb = oy;
            n->rh = H;
            e = n;
        } else
            e = NULL;
    }
    if (!e)
        e = up3_new(dx, Dy, w, H, sx, Sy, rot, UP3_COPIED);
    up3_copy_last.sx = sx;
    up3_copy_last.sy = sy;
    up3_copy_last.dx = dx;
    up3_copy_last.dy = dy;
    up3_copy_last.w = w;
    up3_copy_last.h = h;
    up3_copy_last.serial = H == h ? e->serial : 0;    /* (joined: not again) */
}

static void up3_key_clear(void);

/* none kept (VRAM replaced); with hints (a save state loaded: it has the VRAM, not where the images
 * were uploaded), each place the pack's and the dump's names give an image (texpack_hints3d) that
 * holds one of those images now (the game puts an image in other places at other times) */
static void up3_reset(int hints)
{
    const TexHint *ht;
    int n, i, j;
    up3.n = 0;
    up3.last = 0;
    up3_hit = 0;
    up3_key_clear();
    if (!hints || !(g_texpack3d || g_texdump3d))
        return;
    ht = texpack_hints3d(&n);
    for (i = 0; i < n; i++) {
        Up3 *e;
        for (j = 0; j < up3.n; j++)     /* that place again (another image's name) */
            if (up3.e[j].x == ht[i].x && up3.e[j].y == ht[i].y && up3.e[j].w == ht[i].w && up3.e[j].h == ht[i].h)
                break;
        up3.last = 0;                   /* (not more of the one before) */
        if (j < up3.n || !(e = up3_add(ht[i].x, ht[i].y, ht[i].w, ht[i].h)))
            continue;
        for (j = 0; j < n && ht[j].u != e->id; j++)
            ;
        if (j == n)
            up3.n--;
    }
    up3.last = 0;
}

static void up3_copy(Up3Set *d, const Up3Set *s)
{
    d->n = (g_texpack3d || g_texdump3d) ? s->n : 0;
    d->serial = s->serial;
    d->last = s->last;
    memcpy(d->e, s->e, (size_t)d->n * sizeof *d->e);
}

/* When the VRAM was written, for texpack_box's keys kept: a write count per tile of 64 x 64
 * halfwords (16 across, 8 down). Drawing commands only count once each (vg_area): they write in
 * the drawing area, whose tiles get that count when it moves. vg_all: the whole VRAM replaced. */
static uint64_t vg_gen = 1, vg_all, vg_area;
static uint64_t vg_tile[8][16];

static void vg_mark_at(int32_t x, int32_t y, int32_t w, int32_t h, uint64_t gen)
{
    int32_t tx = (x & 1023) >> 6, ty = (y & 511) >> 6, nx, ny, i, j;
    if (w <= 0 || h <= 0)
        return;
    nx = (((x & 63) + w - 1) >> 6) + 1;
    ny = (((y & 63) + h - 1) >> 6) + 1;
    nx = nx > 16 ? 16 : nx;
    ny = ny > 8 ? 8 : ny;
    for (j = 0; j < ny; j++)
        for (i = 0; i < nx; i++)
            vg_tile[(ty + j) & 7][(tx + i) & 15] = gen;
}

/* VRAM x.. x + w - 1, y.. y + h - 1 (wrapping) written now */
static void vg_mark(int32_t x, int32_t y, int32_t w, int32_t h)
{
    vg_mark_at(x, y, w, h, ++vg_gen);
    up3_punch(x, y, w, h);
}

/* the drawing area is about to move: what the drawing commands wrote is in its tiles */
static void vg_area_flush(void)
{
    if (vg_area) {
        vg_mark_at(S.clip_x0, S.clip_y0, S.clip_x1 - S.clip_x0 + 1, S.clip_y1 - S.clip_y0 + 1, vg_area);
        up3_punch(S.clip_x0, S.clip_y0, S.clip_x1 - S.clip_x0 + 1, S.clip_y1 - S.clip_y0 + 1);
    }
}

/* nothing written in the current texture page since gen */
static int vg_page_clean(uint64_t gen)
{
    int32_t pw = S.tex_mode == 0 ? 64 : S.tex_mode == 1 ? 128 : 256;
    int32_t x0 = (int32_t)S.tp_x, y0 = (int32_t)S.tp_y, i, j;
    if (vg_all > gen)
        return 0;
    for (j = 0; j < 4; j++)
        for (i = 0; i < pw / 64; i++)
            if (vg_tile[((y0 >> 6) + j) & 7][((x0 >> 6) + i) & 15] > gen)
                return 0;
    /* the drawing commands since, if the area overlaps the page (a page across the edge: say so) */
    if (vg_area > gen && (x0 + pw > 1024 || y0 + 256 > 512 ||
                          (S.clip_x0 < x0 + pw && S.clip_x1 >= x0 && S.clip_y0 < y0 + 256 && S.clip_y1 >= y0)))
        return 0;
    return 1;
}

/* Texture packs: the replacement for the w x h texels from u0, v0 (the current texture page and
 * CLUT), found by their key; with g_texdump, they are written out. The key needs every texel read:
 * the menus' background tiles are drawn again each frame, so the keys are kept (by the box, the
 * page and the CLUT's colours) for as long as nothing is written in the page. */
typedef struct {
    uint64_t gen;                   /* vg_gen when the key was made; 0 = free */
    const TexImage *img;
    unsigned pack;                  /* g_texpack_gen then (img: of the pack as it was read) */
    int32_t u, v, w, h;
    uint32_t tp_x, tp_y, mode;
    int glyph;                      /* texpack_glyph's, or -1 */
    uint16_t clut[256];
} BoxKey;
static BoxKey box_keys[64];
static int box_glyph;               /* the last texpack_box's texture: texpack_glyph's, or -1 */

static const TexImage *texpack_box(int32_t u0, int32_t v0, int32_t w, int32_t h)
{
    static uint16_t box[256 * 256];
    int32_t x, y;
    uint64_t key;
    const TexImage *img;
    BoxKey *e = NULL;
    uint32_t ncl = S.tex_mode == 0 ? 16u : S.tex_mode == 1 ? 256u : 0u;
    int g = -1;
    box_glyph = -1;
#ifdef __3DS__
    /* Skip hashing tiny sprites (8x12 font glyphs, cursors, particles) on 3DS ARM11 when
     * button prompts & texture dumping are off (HD portraits are >= 48x48). */
    if (!g_btnstyle && !g_texdump && (w < 32 || h < 32))
        return NULL;
#endif
    if (S.tw_and_u != 0xFFu || S.tw_or_u || S.tw_and_v != 0xFFu || S.tw_or_v || w < 1 || h < 1 || w > 256 || h > 256)
        return NULL;
    /* the GPU's own VRAM and CLUT (not a band worker's), and nothing to dump */
    if (tex_vram == S.vram && tex_clut == S.clut && !g_texdump) {
        uint32_t m = (uint32_t)u0 * 7u + (uint32_t)v0 * 13u + (uint32_t)w * 3u + (uint32_t)h * 5u + (S.tp_x >> 6) +
                     (S.tp_y >> 4) + S.tex_mode;
        e = &box_keys[(m ^ (m >> 6)) & 63u];
        if (e->gen && e->u == u0 && e->v == v0 && e->w == w && e->h == h && e->tp_x == S.tp_x && e->tp_y == S.tp_y &&
            e->mode == S.tex_mode && !memcmp(e->clut, tex_clut, ncl * sizeof *tex_clut) && vg_page_clean(e->gen) &&
            e->pack == __atomic_load_n(&g_texpack_gen, __ATOMIC_ACQUIRE)) {
            box_glyph = e->glyph;
            return e->img;
        }
    }
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            box[y * w + x] = (uint16_t)tex_fetch((uint32_t)(u0 + x), (uint32_t)(v0 + y));
    key = texpack_key(w, h, box);
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
    if (g_texdump)
        texpack_dump(key, w, h, box);
#endif
    img = g_texpack ? texpack_find(key) : NULL;
    /* button prompts: a glyph of the font (4-bit 8x12 or 12x12), by its indices; a pack's own image first */
    if (!img && g_btnstyle && S.tex_mode == 0 && (w == 8 || w == 12) && h == 12) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                uint32_t tu = (uint32_t)(u0 + x);
                box[y * w + x] = (uint16_t)((tex_vram[((S.tp_y + (uint32_t)(v0 + y)) & 511u) << 10 | ((S.tp_x + (tu >> 2)) & 1023u)] >>
                                             ((tu & 3u) << 2)) & 0xFu);
            }
        g = texpack_glyph(w, h, box);
        img = texpack_button(g);
    }
    box_glyph = g;
    if (!e)
        return img;
    e->glyph = g;
    e->gen = vg_gen;
    e->pack = __atomic_load_n(&g_texpack_gen, __ATOMIC_ACQUIRE);
    e->img = img;
    e->u = u0;
    e->v = v0;
    e->w = w;
    e->h = h;
    e->tp_x = S.tp_x;
    e->tp_y = S.tp_y;
    e->mode = S.tex_mode;
    memcpy(e->clut, tex_clut, ncl * sizeof *tex_clut);
    return e->img;
}

/* Button prompts: the letters L / R and 1 / 2 side by side (L1 R1 L2 R2 on the "How to operate" page),
 * drawn as one button: texpack_pair's half for each. The two are separate rectangles, either drawn
 * first: the last 512 8x12 glyph rectangles are kept (where, which), and a letter looks for its other
 * half among them, the newest drawn there. A page drawn again each frame finds both from its second
 * frame on (the first: the second drawn only). k: texpack_glyph's (-1 any other glyph: only kept). */
static struct { int32_t x, y; int k; } glyphs_seen[512];
static uint32_t glyphs_drawn;

static const TexImage *letter_pair(int32_t x, int32_t y, int k)
{
    int letter = k == 8 || k == 9, o = -1;
    int32_t px = letter ? x + 8 : x - 8;
    uint32_t n = glyphs_drawn < 512u ? glyphs_drawn : 512u, i;
    for (i = 1; i <= n && k >= 8; i++) {
        uint32_t j = (glyphs_drawn - i) & 511u;
        if (glyphs_seen[j].x == px && glyphs_seen[j].y == y) {
            o = glyphs_seen[j].k;
            break;
        }
    }
    glyphs_seen[glyphs_drawn & 511u].x = x;
    glyphs_seen[glyphs_drawn & 511u].y = y;
    glyphs_seen[glyphs_drawn & 511u].k = k;
    glyphs_drawn++;
    if (k < 8 || (letter ? o != 10 && o != 11 : o != 8 && o != 9))
        return NULL;
    /* l1 r1 l2 r2: the letter (8 L, 9 R), the digit (10 1, 11 2) */
    return texpack_pair(letter ? (k - 8) + (o - 10) * 2 : (o - 8) + (k - 10) * 2, !letter);
}

/* ... for a 2D sprite quad v built at a projected point (tagged t: people, animals, items, the HUD's
 * quads), or a flat 2D quad (t NULL: the title's flowers and animals, the pointer), by the texels of
 * its UV box (min to max, both included: the image the game drew it from, also when mirrored),
 * stretched over the box for rep_fetch. Not the map's or a menu's background (MENU_CX). */
static const TexImage *texpack_quad(const PgxpWord *t, const TriVtx *v, int nv)
{
    int32_t u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v, i;
    const TexImage *r;
    if (t && t->cx == MENU_CX)
        return NULL;
    for (i = 1; i < nv; i++) {
        u0 = v[i].u < u0 ? v[i].u : u0;
        u1 = v[i].u > u1 ? v[i].u : u1;
        v0 = v[i].v < v0 ? v[i].v : v0;
        v1 = v[i].v > v1 ? v[i].v : v1;
    }
    if (u1 == u0 || v1 == v0 || !(r = texpack_box(u0, v0, u1 - u0 + 1, v1 - v0 + 1)))
        return NULL;
    rep_u0 = (float)u0;
    rep_v0 = (float)v0;
    rep_su = (float)r->w / (float)(u1 - u0);
    rep_sv = (float)r->h / (float)(v1 - v0);
    return r;
}

/* 3D texture packs: the keys made (an image, a CLUT and a texel size), kept while the image and
 * the palette drawn with (S.clut: the console's CLUT cache, not the VRAM) stay as they were */
typedef struct {
    uint32_t serial, clut, mode, used;      /* used: 0 = free */
    uint64_t key;
    uint16_t pal[256];
    const TexImage *own_img;                /* own: own_img (the pack's image for key) has its own alpha */
    int own;
} Key3;
static Key3 key3[64];

static void up3_key_clear(void)
{
    memset(key3, 0, sizeof key3);
}

/* Whether image img (for the texels of e, texel size by mode, k) has alpha of its own, not the game's:
 * pixels neither opaque nor wholly see-through, or what it shows isn't where the texels show (the
 * centre pixel of more than 1 in 1000 texels differs: a ridge painted higher than the game's, 147 of
 * the hills' 16384). A dump, or an image upscaled from one, doesn't (0); the texels' semi-transparency bits then still decide. Only
 * for a texture the game draws mostly solid (see-through texels fewer than half: the hills' are a
 * ridge's edge), not one see-through all over (a shadow, water: painted bigger it still blends). */
static int own_alpha3(const Up3 *e, const TexImage *img, uint32_t mode, uint32_t k)
{
    const int32_t w = e->w << k, h = e->h;
    int32_t x, y, diff = 0, shown = 0, stp = 0;
    for (y = 0; y < h; y++) {
        const uint16_t *row = &S.vram[(uint32_t)(e->sy + y) << 10 | (uint32_t)e->sx];
        const int32_t iy = (int32_t)(((int64_t)y * 2 + 1) * img->h / (h * 2));
        for (x = 0; x < w; x++) {
            const uint32_t t = row[x >> k], ix = (uint32_t)(((int64_t)x * 2 + 1) * img->w / (w * 2));
            const uint32_t c = mode == 0 ? S.clut[t >> ((x & 3) << 2) & 15u] : mode == 1 ? S.clut[t >> ((x & 1) << 3) & 255u] : t;
            diff += !c != !img->px[(uint32_t)iy * (uint32_t)img->w + ix];
            shown += c != 0;
            stp += (c & 0x8000u) != 0;
        }
    }
    return stp * 2 < shown && (img->a || (int64_t)diff * 1000 > (int64_t)w * h);
}

/* ... the image for 3D polygon v (CLUT clut), if its texels are all in one uploaded image (Up3) and
 * the key of that image, its palette and texel size has one (with g_texdump3d, written out once);
 * rep_u0 .. rep_sv map its texels onto the image, rep3_box: the texels of the page it covers. */
static const TexImage *texpack_poly3d(const TriVtx *v, int nv, uint32_t clut)
{
    const uint32_t mode = S.tex_mode, k = mode == 0 ? 2u : mode == 1 ? 1u : 0u;
    int32_t u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v, i, ncl;
    const Up3 *e = NULL;
    const TexImage *img;
    Key3 *c;
    for (i = 1; i < nv; i++) {
        u0 = v[i].u < u0 ? v[i].u : u0;
        u1 = v[i].u > u1 ? v[i].u : u1;
        v0 = v[i].v < v0 ? v[i].v : v0;
        v1 = v[i].v > v1 ? v[i].v : v1;
    }
    if (S.tw_and_u != 0xFFu || S.tw_or_u) {     /* a texture window: the texels it can read */
        u0 = (int32_t)S.tw_or_u;
        u1 = (int32_t)(S.tw_or_u | (~S.tw_and_u & 0xFFu));
    }
    if (S.tw_and_v != 0xFFu || S.tw_or_v) {
        v0 = (int32_t)S.tw_or_v;
        v1 = (int32_t)(S.tw_or_v | (~S.tw_and_v & 0xFFu));
    }
    {
        const int32_t x0 = (int32_t)S.tp_x + (u0 >> k), x1 = (int32_t)S.tp_x + (u1 >> k);
        const int32_t y0 = (int32_t)S.tp_y + v0, y1 = (int32_t)S.tp_y + v1;
        int j, h;
        for (j = -1; j < up3.n && !e; j++) {    /* the one found last, then newest first */
            const Up3 *f = &up3.e[j < 0 ? up3_hit : up3.n - 1 - j];
            if ((j < 0 && up3_hit >= up3.n) || x0 < f->x || x1 > f->x + f->w - 1 || y0 < f->y || y1 > f->y + f->h - 1)
                continue;
            for (h = 0; h < f->nhole; h++)
                if (x0 <= f->hole[h][2] && x1 >= f->hole[h][0] && y0 <= f->hole[h][3] && y1 >= f->hole[h][1])
                    break;
            if (h < f->nhole)
                continue;
            e = f;
            up3_hit = (int)(f - up3.e);
        }
        if (!e && (e = up3_join(x0, y0, x1, y1)) != NULL)
            up3_hit = (int)(e - up3.e);
    }
    if (!e)
        return NULL;
    ncl = mode == 0 ? 16 : mode == 1 ? 256 : 0;
    {
        uint32_t m = e->serial * 7u + clut * 13u + mode;
        c = &key3[(m ^ (m >> 6) ^ (m >> 12)) & 63u];
    }
    if (!(c->used && c->serial == e->serial && c->clut == clut && c->mode == mode &&
          !memcmp(c->pal, S.clut, (size_t)ncl * sizeof *S.clut))) {
        uint32_t pal = 0;
        uint64_t key;
        if (ncl) {          /* FNV-1a of the colours of the indices the image uses */
            pal = 0x811C9DC5u;
            for (i = 0; i < ncl; i++)
                if (ncl == 16 ? e->used4 >> i & 1u : e->used8[i >> 6] >> (i & 63) & 1u)
                    pal = (((pal ^ (uint32_t)i) * 0x01000193u ^ (S.clut[i] & 255u)) * 0x01000193u ^ (uint32_t)(S.clut[i] >> 8)) * 0x01000193u;
        }
        key = texpack_key3d(e->id, pal, mode == 0 ? 4 : mode == 1 ? 8 : 16);
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
        if (g_texdump3d) {      /* the image with this palette */
            const int32_t w = e->w << k, h = e->h;
            uint16_t *px = malloc((size_t)w * (size_t)h * sizeof *px);
            int32_t x, y;
            char name[96];
            for (y = 0; y < h && px; y++) {
                const uint16_t *row = &S.vram[(uint32_t)(e->sy + y) << 10 | (uint32_t)e->sx];
                for (x = 0; x < w; x++) {
                    const uint32_t t = row[x >> k];
                    px[y * w + x] = mode == 0 ? S.clut[t >> ((x & 3) << 2) & 15u] :
                                    mode == 1 ? S.clut[t >> ((x & 1) << 3) & 255u] : (uint16_t)t;
                }
            }
            snprintf(name, sizeof name, "%016llx-%08x-%d-%d-%d-%dx%d", (unsigned long long)e->id, pal,
                     mode == 0 ? 4 : mode == 1 ? 8 : 16, e->sx, e->sy, e->w, e->h);
            if (px)
                texpack_dump3d(key, name, w, h, px);
            free(px);
        }
#endif
        c->serial = e->serial;
        c->clut = clut;
        c->mode = mode;
        c->used = 1;
        c->key = key;
        memcpy(c->pal, S.clut, (size_t)ncl * sizeof *S.clut);
    }
    if (!g_texpack3d || !(img = texpack_find3d(c->key)))
        return NULL;
    if (c->own_img != img) {
        c->own_img = img;
        c->own = own_alpha3(e, img, mode, k);
    }
    rep3_own = c->own;
    rep_u0 = (float)((e->x - (int32_t)S.tp_x) << k);
    rep_v0 = (float)(e->y - (int32_t)S.tp_y);
    rep_su = (float)img->w / (float)(e->w << k);
    rep_sv = (float)img->h / (float)e->h;
    rep_rot = (float)e->rot;
    rep_rb = (float)e->rb;
    rep_vh = (float)e->rh;
    rep_scrolled = e->kind == UP3_COPIED;
    rep3_box[0] = (e->x - (int32_t)S.tp_x) << k;
    rep3_box[1] = e->y - (int32_t)S.tp_y;
    rep3_box[2] = rep3_box[0] + (e->w << k) - 1;
    rep3_box[3] = rep3_box[1] + e->h - 1;
    return img;
}

/* a polygon with every corner's precise position and depth (PGXP): 3D, not a 2D sprite or HUD */
static int poly_3d(const uint32_t *p, const int *xyi, int nv)
{
    float x, y, w;
    int i;
    for (i = 0; i < nv; i++)
        if (!g_pgxp || !pgxp_lookup_k(xyi[i], p[xyi[i]], &x, &y, &w) || w <= 0.0f)
            return 0;
    return 1;
}

/* a 2D polygon: with PGXP, no corner projected by the GTE (without it, 3D can't be told apart) */
static int poly_flat(const uint32_t *p, const int *xyi, int nv)
{
    float x, y, w;
    int i;
    for (i = 0; i < nv; i++)
        if (!g_pgxp || pgxp_lookup_k(xyi[i], p[xyi[i]], &x, &y, &w))
            return 0;
    return 1;
}

/* Widescreen: a full-screen picture with no pattern to repeat (the map screen) is squeezed like the
 * HUD; where one of its quads (v: as drawn, in target pixels; nat: its native corners) reaches the
 * left or right edge of the drawing area, the side of the wide picture beside it is white, like
 * the clouds around the map, in the upscaled copy only. (Its edge texels drawn on out to the side
 * made streaks: the clouds' edge is white and light grey, the sea runs off on the right.) */
static void edge_wide(const PolyCtx *c, const TriVtx *v, const TriVtx *nat)
{
    int32_t lo = nat[0].x, hi = nat[0].x;
    int i, j, side;
    PolyCtx w = *c;
    w.gouraud = w.textured = w.raw = w.dither = 0;
    w.blend = -1;
    /* a white texel modulated by the quad's colour, as the map fades in and out */
    w.flat_r = c->flat_r >= 128 ? 255 : c->flat_r * 2;
    w.flat_g = c->flat_g >= 128 ? 255 : c->flat_g * 2;
    w.flat_b = c->flat_b >= 128 ? 255 : c->flat_b * 2;
    w.flat_rgb15 = (w.flat_r >> 3) | ((w.flat_g >> 3) << 5) | ((w.flat_b >> 3) << 10);
    for (i = 1; i < 4; i++) {
        lo = nat[i].x < lo ? nat[i].x : lo;
        hi = nat[i].x > hi ? nat[i].x : hi;
    }
    for (side = 0; side < 2; side++) {
        const int32_t at = side ? hi : lo;
        TriVtx e[4];
        int ok = side ? hi >= S.clip_x1 + 1 : lo <= S.clip_x0;
        for (i = 0; i < 4 && ok; i++) {
            int k = -1;             /* the corner at this edge in i's row */
            for (j = 0; j < 4; j++)
                if (nat[j].y == nat[i].y && nat[j].x == at)
                    k = j;
            ok = k >= 0 && hi > lo;
            if (!ok)
                break;
            e[i] = v[k];
            if (i == k)
                e[i].x = side ? (S.clip_x1 + 1) * TH.n : S.clip_x0 * TH.n;
        }
        if (!ok)
            continue;
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
        if (atomic_load_explicit(&nbands, memory_order_relaxed)) {
            band_push(&w, e, NULL, 1, NULL, 0);
            continue;
        }
#endif
        draw_up(&w, e, NULL, 1);
    }
}

static void cmd_polygon(const uint32_t *p)
{
    uint32_t op = p[0] >> 24;
    buf_drawn[draw_buf()] = anchor_gen;
    GP4_COUNT(1);
    int gouraud = (op >> 4) & 1;
    int quad = (op >> 3) & 1;
    int tex = (op >> 2) & 1;
    int abe = (op >> 1) & 1;
    int raw = op & 1;
    int nv = quad ? 4 : 3;
    TriVtx v[4];
    PolyCtx c;
    uint32_t clut = 0, tpage = 0;
    int i, idx = 0, xyi[4];

    for (i = 0; i < nv; i++) {
        uint32_t col, xy;
        if (i == 0 || gouraud)
            col = p[idx++];
        else
            col = p[0];
        v[i].r = (int32_t)(col & 0xFFu);
        v[i].g = (int32_t)((col >> 8) & 0xFFu);
        v[i].b = (int32_t)((col >> 16) & 0xFFu);
        v[i].w = 0.0f;
        xyi[i] = idx;
        xy = p[idx++];
        v[i].x = sext11(xy) + S.offs_x;
        v[i].y = sext11(xy >> 16) + S.offs_y;
        if (tex) {
            uint32_t uv = p[idx++];
            v[i].u = (int32_t)(uv & 0xFFu);
            v[i].v = (int32_t)((uv >> 8) & 0xFFu);
            if (i == 0)
                clut = uv >> 16;
            else if (i == 1)
                tpage = uv >> 16;
        } else {
            v[i].u = 0;
            v[i].v = 0;
        }
    }

    if (tex) {
        set_texpage(tpage, 0);
#if defined(__3DS__)
        /* S.clut feeds the CPU rasterizer's texel fetches (off on this port: g_vk_cpu_off) and
         * the texture packs' extractions (texpack_box, texpack_poly3d); with no packs on, nothing
         * here reads it -- the copy of its 16..256 entries per polygon (whenever the CLUT key
         * changes) was for nobody */
        if (g_texpack || g_texdump || g_btnstyle || g_texpack3d || g_texdump3d)
#endif
            clut_update(clut);
    }

    c.gouraud = gouraud;
    c.textured = tex;
    c.raw = tex && raw;
    c.dither = S.dither && (gouraud || (tex && !raw));
    c.blend = abe ? (int)S.abr : -1;
    c.flat_r = (uint32_t)v[0].r;
    c.flat_g = (uint32_t)v[0].g;
    c.flat_b = (uint32_t)v[0].b;
    c.flat_rgb15 = (c.flat_r >> 3) | ((c.flat_g >> 3) << 5) | ((c.flat_b >> 3) << 10);

    /* Fast path: modulation by 808080h without dithering is the identity. */
    if (tex && !raw && !gouraud && !c.dither &&
        c.flat_r == 0x80 && c.flat_g == 0x80 && c.flat_b == 0x80)
        c.raw = 1;

    if (!replaying && CPU_DRAW) {           /* a redraw only needs the upscaled copy */
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
        if (tex_pend_any) {     /* over a texture a queued polygon reads? */
            int32_t x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
            for (i = 1; i < nv; i++) {
                x0 = v[i].x < x0 ? v[i].x : x0;
                x1 = v[i].x > x1 ? v[i].x : x1;
                y0 = v[i].y < y0 ? v[i].y : y0;
                y1 = v[i].y > y1 ? v[i].y : y1;
            }
            band_native_draw(x0, y0, x1, y1);
        }
#endif
        draw_triangle(&TN, &c, &v[0], &v[1], &v[2]);
        if (quad) {
            dt_tri = 1;
            draw_triangle(&TN, &c, &v[1], &v[2], &v[3]);
            dt_tri = 0;
        }
    }
    if (TH.buf || VK_TAGS) {
        const PgxpWord *st = NULL;
        const TexImage *rep = NULL;
        PgxpWord stmp;
        int edge = 0, rep3 = 0;
        if (g_sprite_tags) {    /* a 2D sprite quad built at a projected point: every corner tagged alike */
            const PgxpWord *t0 = pgw(xyi[0]);
            int same = 1;
            for (i = 0; i < nv && same; i++) {
                const PgxpWord *t = pgw(xyi[i]);
                same = cmd_addr[xyi[i]] != 0xFFFFFFFFu && t->w < 0.0f && t->value == p[xyi[i]] && t->x == t0->x &&
                       t->y == t0->y && t->w == t0->w && t->cx == t0->cx && t->cy == t0->cy;
            }
            if (same)
                st = t0;
            if (st && st->cx == MENU_CX) {      /* the map screen's picture: like the HUD, and edge_wide */
                buf_menu[draw_buf()] = anchor_gen;
                hud_after = 1;
                edge = tex && quad;
                st = &hud_word;
            }
            if (st && IS_HUD(st->cx) && hud_sx() != 1.0f)
                hud_after = 1;
            if (!st && hud_after && hud_sx() != 1.0f) {
                /* a flat 2D polygon after the HUD is HUD too (the rucksack's selection box is four
                 * textured quads), unless it covers the whole width (fades) or is projected 3D */
                int32_t x0 = v[0].x, x1 = v[0].x;
                int flat = 1;
                for (i = 0; i < nv && flat; i++) {
                    float fx, fy, fw;
                    flat = !(g_pgxp && pgxp_lookup_k(xyi[i], p[xyi[i]], &fx, &fy, &fw));
                    x0 = v[i].x < x0 ? v[i].x : x0;
                    x1 = v[i].x > x1 ? v[i].x : x1;
                }
                if (flat && !(x0 <= S.clip_x0 && x1 > S.clip_x1))
                    st = &hud_word;
            }
            st = interp_tag(st, &stmp);
            if (st && tex && quad && (g_texpack || g_texdump))
                rep = texpack_quad(st, v, nv);
        }
        if (!st && tex && (g_texpack3d || g_texdump3d) && poly_3d(p, xyi, nv))
            rep3 = (rep = texpack_poly3d(v, nv, clut)) != NULL;
        else if (!st && tex && quad && (g_texpack || g_texdump) && poly_flat(p, xyi, nv))
            rep = texpack_quad(NULL, v, nv);    /* a flat 2D quad (the title's flowers and animals) */
#if VK_MAIN
        if (g_vk) {
            int precise = 0, moved = 0;
            for (i = 0; i < nv; i++) {      /* PGXP: where the GTE projected the corner (moved in a redraw) */
                float *f = vk_prec[i], ox, oy;
                vk_nat[i][0] = v[i].x;      /* and the console's corner (moved as far, rounded) */
                vk_nat[i][1] = v[i].y;
                f[2] = 0.0f;
                if (!g_pgxp || !pgxp_lookup_k(xyi[i], p[xyi[i]], &f[0], &f[1], &f[2]))
                    continue;
                ox = f[0];
                oy = f[1];
                if (replaying) {
                    interp_point(&f[0], &f[1], &f[2]);
                    vk_nat[i][0] += (int32_t)lrintf(f[0] - ox);
                    vk_nat[i][1] += (int32_t)lrintf(f[1] - oy);
                }
                precise = 1;
#if defined(__3DS__)
                /* moved only feeds vk_under (the crack fix's under), and the 3DS renderer ignores
                 * that pointer (vkr_gp0's (void)under): the test is dead on this port -- two
                 * lrintf per vertex, every polygon, on the core that pays for it. (The interp_point
                 * above stays: it moves vk_prec, the positions the replay draws at.) */
#else
                moved |= vk_nat[i][0] * TH.n != (int32_t)lrintf((f[0] + (float)S.offs_x) * (float)TH.n) ||
                         vk_nat[i][1] * TH.n != (int32_t)lrintf((f[1] + (float)S.offs_y) * (float)TH.n);
#endif
            }
            vk_has_prec = g_pgxp;
            /* the crack fix: drawn once more at the console's corners where the screen clear shows */
            vk_under = g_pgxp_cracks && precise && moved && !st && !abe;
            if (st)
                vk_sprite(st, sprite_sx(st), sprite_sy(st), 0, 0, 0, 0);
            if (rep) {
                vk_rep = (VkRep){ rep->key, rep->px, rep->w, rep->h, rep_u0, rep_v0, rep_su, rep_sv, rep->a, rep->pc, rep_smooth(rep),
                                  rep3, { rep3_box[0], rep3_box[1], rep3_box[2], rep3_box[3] }, rep->c8,
                                  rep3 ? rep_rot : 0.0f, rep3 && rep_scrolled ? rep_vh : 0.0f, rep_rb, rep3 && rep3_own };
                vk_has_rep = 1;
            }
            vk_edge = edge;
            return;
        }
#endif
        /* u: the console's corners, for the background a 3D polygon leaves showing (under); in an
         * in-between picture, moved as far as the precise ones, rounded (corners that meet on the
         * console move alike and still meet; rounding each moved position could split them) */
        TriVtx u[4];
        int precise = 0, moved = 0;
        for (i = 0; i < nv; i++) {
            float fx, fy, fw;
            u[i] = v[i];
            if (g_pgxp && pgxp_lookup_k(xyi[i], p[xyi[i]], &fx, &fy, &fw)) {
                if (replaying) {
                    float ox = fx, oy = fy;
                    interp_point(&fx, &fy, &fw);
                    u[i].x += (int32_t)lrintf(fx - ox);
                    u[i].y += (int32_t)lrintf(fy - oy);
                }
                v[i].x = (int32_t)lrintf((fx + (float)S.offs_x) * (float)TH.n);
                v[i].y = (int32_t)lrintf((fy + (float)S.offs_y) * (float)TH.n);
                v[i].w = fw;
                precise = 1;
            } else if (st) {
                v[i].x = sprite_coord(v[i].x, sprite_cx(st), st->x, sprite_sx(st));
                v[i].y = sprite_coord(v[i].y, st->cy + S.offs_y, st->y, sprite_sy(st));
            } else {
                v[i].x *= TH.n;
                v[i].y *= TH.n;
            }
            moved |= u[i].x * TH.n != v[i].x || u[i].y * TH.n != v[i].y;
        }
        if (precise && !st) {
            cur_tag = (uint16_t)(TAG_3D | (cur_tag & 0x3FFFu));
            if (TH.qpl) {
                double *p1 = &TH.qpl[3 * (cur_tag & 0x3FFFu)], *p2 = p1 + QPL2;
                const double n = TH.n;
                seam_plane(p1, v, quad, TH.n);
                if (TH.dnear > 0.0) {
                    plane3(p1, v[0].x / n, v[0].y / n, v[0].w, v[1].x / n, v[1].y / n, v[1].w, v[2].x / n, v[2].y / n, v[2].w);
                    if (!quad || !plane3(p2, v[1].x / n, v[1].y / n, v[1].w, v[2].x / n, v[2].y / n, v[2].w,
                                         v[3].x / n, v[3].y / n, v[3].w))
                        memcpy(p2, p1, 3 * sizeof *p1);
                }
            }
            if (TH.dnear > 0.0 && c.blend < 0) {
                float a = 0.0f;
                for (i = 0; i < nv; i++)
                    a += v[i].w;
                dt_layer(a / (float)nv, cur_tag);
            }
        }
        precise = precise && moved && !st && c.blend < 0 && TH.tag && g_pgxp_cracks;   /* see-through ones would blend twice */
        if (edge)
            edge_wide(&c, v, u);
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
        if (atomic_load_explicit(&nbands, memory_order_relaxed)) {
            band_push(&c, v, precise ? u : NULL, quad, rep, rep3);
            return;
        }
#endif
        tex_rep = rep;
        rep_3d = rep3;
        draw_up(&c, v, precise ? u : NULL, quad);
        tex_rep = NULL;
        rep_3d = 0;
    }
}

/* ======================================================================= */
/* Lines                                                                    */
/* ======================================================================= */

static inline int64_t line_divide(int32_t delta, int32_t dk)
{
    int64_t n = (int64_t)delta * 4294967296LL;
    if (n < 0)
        n -= dk - 1;
    else if (n > 0)
        n += dk - 1;
    return n / dk;
}

static void draw_line(LinePt p0, LinePt p1, int gouraud, int blend)
{
    int32_t adx = abs(p1.x - p0.x);
    int32_t ady = abs(p1.y - p0.y);
    int32_t k = adx > ady ? adx : ady;
    int64_t sx = 0, sy = 0, cx, cy;
    int32_t sr = 0, sg = 0, sb = 0;
    uint32_t cr, cg, cb;
    int32_t i;

    if (adx >= 1024 || ady >= 512 || !CPU_DRAW)
        return;

    if (p0.x > p1.x && k) {
        LinePt t = p0;
        p0 = p1;
        p1 = t;
    }

    if (k) {
        sx = line_divide(p1.x - p0.x, k);
        sy = line_divide(p1.y - p0.y, k);
        if (gouraud) {
            sr = ((p1.r - p0.r) * 4096) / k;
            sg = ((p1.g - p0.g) * 4096) / k;
            sb = ((p1.b - p0.b) * 4096) / k;
        }
    }

    cx = (int64_t)p0.x * 4294967296LL + 2147483648LL - 1024;
    cy = (int64_t)p0.y * 4294967296LL + 2147483648LL;
    if (sy < 0)
        cy -= 1024;
    cr = ((uint32_t)p0.r << 12) | 0x800u;
    cg = ((uint32_t)p0.g << 12) | 0x800u;
    cb = ((uint32_t)p0.b << 12) | 0x800u;

    for (i = 0; i <= k; i++) {
        uint32_t x = (uint32_t)((uint64_t)cx >> 32) & 2047u;
        uint32_t y = (uint32_t)((uint64_t)cy >> 32) & 2047u;

        if (!line_skip((int32_t)y) &&
            (int32_t)x >= S.clip_x0 && (int32_t)x <= S.clip_x1 &&
            (int32_t)y >= S.clip_y0 && (int32_t)y <= S.clip_y1) {
            uint32_t r, g, b, rgb;
            if (gouraud) {
                r = (cr >> 12) & 0xFFu;
                g = (cg >> 12) & 0xFFu;
                b = (cb >> 12) & 0xFFu;
            } else {
                r = (uint32_t)p0.r;
                g = (uint32_t)p0.g;
                b = (uint32_t)p0.b;
            }
            if (S.dither) {
                const uint8_t *l = dither_lut[y & 3u][x & 3u];
                rgb = (uint32_t)l[r] | ((uint32_t)l[g] << 5) | ((uint32_t)l[b] << 10);
            } else {
                rgb = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10);
            }
            plot2(x, y, rgb, 0, blend);
        }

        cx += sx;
        cy += sy;
        cr += (uint32_t)sr;
        cg += (uint32_t)sg;
        cb += (uint32_t)sb;
    }
}

static inline void line_color(LinePt *pt, uint32_t col)
{
    pt->r = (int32_t)(col & 0xFFu);
    pt->g = (int32_t)((col >> 8) & 0xFFu);
    pt->b = (int32_t)((col >> 16) & 0xFFu);
}

static inline void line_xy(LinePt *pt, uint32_t xy)
{
    pt->x = sext11(xy) + S.offs_x;
    pt->y = sext11(xy >> 16) + S.offs_y;
}

static void cmd_line(const uint32_t *p)
{
    uint32_t op = p[0] >> 24;
    buf_drawn[draw_buf()] = anchor_gen;
    GP4_COUNT(2);
    int gouraud = (op >> 4) & 1;
    int poly = (op >> 3) & 1;
    int abe = (op >> 1) & 1;
    LinePt a, b;

    line_color(&a, p[0]);
    line_xy(&a, p[1]);
    if (gouraud) {
        line_color(&b, p[2]);
        line_xy(&b, p[3]);
    } else {
        b.r = a.r;
        b.g = a.g;
        b.b = a.b;
        line_xy(&b, p[2]);
    }

    if ((TH.buf || VK_TAGS) && g_sprite_ws != 1.0f) {   /* a HUD line (window border), or a line after the HUD */
        const PgxpWord *t = cmd_addr[1] != 0xFFFFFFFFu ? pgw(1) : NULL;
        int tagged = t && t->w < 0.0f && t->value == p[1];
        if (tagged && IS_HUD(t->cx) && hud_sx() != 1.0f)
            hud_after = 1;
        if (hud_after && (!tagged || IS_HUD(t->cx))) {
            const PgxpWord *h = tagged && t->cx == HUD_RIGHT_CX ? t : &hud_word;
            line_sq = g_sprite_ws;
            line_c = sprite_cx(h);
#if VK_MAIN
            if (g_vk)
                vk_sprite(h, line_sq, 1.0f, 0, 0, 0, 0);
#endif
        }
    }
    draw_line(a, b, gouraud, abe ? (int)S.abr : -1);
    line_sq = 1.0f;

    if (poly) {
        S.gp0_state = GP0_STATE_POLYLINE;
        S.pl_op = op;
        S.pl_count = 0;
        S.pl_prev = b;
    }
}

static void polyline_word(uint32_t w)
{
    int gouraud = (S.pl_op >> 4) & 1;
    int abe = (S.pl_op >> 1) & 1;
    LinePt b;

#if VK_MAIN
    if (g_vk)
        VK(vkr_polyline(w));
#endif
    if (S.pl_count == 0 && (w & 0xF000F000u) == 0x50005000u) {
        S.gp0_state = GP0_STATE_COMMAND;
        return;
    }
    S.pl_words[S.pl_count++] = w;
    if (S.pl_count < (gouraud ? 2 : 1))
        return;
    S.pl_count = 0;

    if (gouraud) {
        line_color(&b, S.pl_words[0]);
        line_xy(&b, S.pl_words[1]);
    } else {
        b.r = S.pl_prev.r;
        b.g = S.pl_prev.g;
        b.b = S.pl_prev.b;
        line_xy(&b, S.pl_words[0]);
    }
    draw_line(S.pl_prev, b, gouraud, abe ? (int)S.abr : -1);
    S.pl_prev = b;
}

/* ======================================================================= */
/* Rectangles                                                               */
/* ======================================================================= */

static void draw_sprite(int32_t x0, int32_t y0, int32_t w, int32_t h,
                        uint32_t u0, uint32_t v0, uint32_t color,
                        int tex, int raw, int blend)
{
    uint32_t r = color & 0xFFu, g = (color >> 8) & 0xFFu, b = (color >> 16) & 0xFFu;
    uint32_t fill = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10);
    int32_t x_start = x0, x_bound = x0 + w;
    int32_t y_start = y0, y_bound = y0 + h;
    uint8_t u = (uint8_t)u0, v = (uint8_t)v0;
    int u_inc = 1, v_inc = 1;
    int32_t x, y;

    if (!CPU_DRAW)
        return;
    if (tex) {
        if (S.flip_x) {
            u_inc = -1;
            u |= 1;
        }
        if (S.flip_y)
            v_inc = -1;
        /* modulation by 808080h is the identity (sprites are never dithered) */
        if (!raw && color == 0x808080u)
            raw = 1;
    }

    if (x_start < S.clip_x0) {
        if (tex)
            u = (uint8_t)(u + (S.clip_x0 - x_start) * u_inc);
        x_start = S.clip_x0;
    }
    if (y_start < S.clip_y0) {
        if (tex)
            v = (uint8_t)(v + (S.clip_y0 - y_start) * v_inc);
        y_start = S.clip_y0;
    }
    if (x_bound > S.clip_x1 + 1)
        x_bound = S.clip_x1 + 1;
    if (y_bound > S.clip_y1 + 1)
        y_bound = S.clip_y1 + 1;

    if (x_bound <= x_start)
        return;

    for (y = y_start; y < y_bound; y++) {
        if (!line_skip(y)) {
            if (tex) {
                uint8_t ur = u;
                for (x = x_start; x < x_bound; x++) {
                    uint32_t t = tex_fetch(ur, v);
                    if (t) {
                        uint32_t rgb = raw ? (t & 0x7FFFu) : modulate(t, r, g, b, NO_DITHER_LUT);
                        plot2((uint32_t)x, (uint32_t)y, rgb, t & 0x8000u,
                              (t & 0x8000u) ? blend : -1);
                    }
                    ur = (uint8_t)(ur + u_inc);
                }
            } else if (blend < 0 && !S.mask_check && !TH.buf) {
                uint16_t *row = &TN.buf[((uint32_t)y & 511u) << 10];
                uint16_t val = (uint16_t)(fill | S.mask_set);
                for (x = x_start; x < x_bound; x++)
                    row[x] = val;
            } else {
                for (x = x_start; x < x_bound; x++)
                    plot2((uint32_t)x, (uint32_t)y, fill, 0, blend);
            }
        }
        v = (uint8_t)(v + v_inc);
    }
}

/* The upscaled copy of a tagged sprite rectangle scaled by sx, sy (depth, widescreen): the target
 * pixels between its scaled corners (and target columns cx0..cx1 - 1), each taking the texel under
 * its centre (nearest, like the native sprite), or with tex_rep the replacement image's pixel there
 * (also for untagged ones). */
static void draw_sprite_scaled(int32_t x0, int32_t y0, int32_t w, int32_t h, uint32_t u0, uint32_t v0,
                               uint32_t color, int tex, int raw, int blend, const PgxpWord *t,
                               float sx, float sy, int32_t cx0, int32_t cx1)
{
    static int32_t col_tx[4096], col_ix[4096];
    static float col_fx[4096];      /* smooth edges (rep_smooth): the image x of each column */
    const int32_t n = TH.n, cx = sprite_cx(t), cy = t->cy + S.offs_y;
    const float fn = (float)n;
    uint32_t r = color & 0xFFu, g = (color >> 8) & 0xFFu, b = (color >> 16) & 0xFFu;
    uint32_t fill = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10);
    int32_t X0 = sprite_coord(x0, cx, t->x, sx), X1 = sprite_coord(x0 + w, cx, t->x, sx);
    int32_t Y0 = sprite_coord(y0, cy, t->y, sy), Y1 = sprite_coord(y0 + h, cy, t->y, sy);
    uint8_t us = (uint8_t)u0;
    int u_inc = 1, v_inc = 1;
    int32_t px, py;

#if VK_MAIN
    if (g_vk) {
        vk_sprite(t, sx, sy, x0, y0, cx0, cx1);
        return;
    }
#endif
    if (tex) {
        if (S.flip_x) {
            u_inc = -1;
            us |= 1;
        }
        if (S.flip_y)
            v_inc = -1;
        if (!raw && color == 0x808080u)
            raw = 1;
    }
    if (X0 < cx0) X0 = cx0;
    if (Y0 < S.clip_y0 * n) Y0 = S.clip_y0 * n;
    if (X1 > cx1) X1 = cx1;
    if (Y1 > (S.clip_y1 + 1) * n) Y1 = (S.clip_y1 + 1) * n;
    if (X1 - X0 > 4096)
        X1 = X0 + 4096;

    for (px = X0; px < X1; px++) {      /* each column's texel (and replacement pixel), once */
        float fx = (((float)px + 0.5f) / fn - (float)cx - t->x) / sx + (float)(cx - x0);
        int32_t tx = (int32_t)floorf(fx);
        col_tx[px - X0] = tx < 0 ? 0 : tx >= w ? w - 1 : tx;
        if (tex_rep) {
            int32_t ix = (int32_t)(fx * rep_su);
            col_ix[px - X0] = ix < 0 ? 0 : ix >= tex_rep->w ? tex_rep->w - 1 : ix;
            col_fx[px - X0] = fx * rep_su;
        }
    }
    /* the texels of a texel row, fetched and tinted once (each covers about n x n target pixels):
     * bit 31 drawn, bit 30 see-through, low 16 bits the colour */
    static uint32_t row_px[1024];
    int32_t row_v = -1;
    for (py = Y0; py < Y1; py++) {
        float fy = (((float)py + 0.5f) / fn - (float)cy - t->y) / sy + (float)(cy - y0);
        int32_t ty = (int32_t)floorf(fy), iy = tex_rep ? (int32_t)(fy * rep_sv) : 0;
        const int32_t irow = (iy < 0 ? 0 : tex_rep && iy >= tex_rep->h ? tex_rep->h - 1 : iy) * (tex_rep ? tex_rep->w : 0);
        const uint16_t *rrow = tex_rep ? &tex_rep->px[irow] : NULL;
        const uint32_t *rrow8 = tex_rep && tex_rep->c8 && TH.lo && !under ? &tex_rep->c8[irow] : NULL;  /* true colour */
        const int smooth = tex_rep && rep_smooth(tex_rep);     /* smooth edges: rep_sample */
        const float rfy = fy * rep_sv, foot = fmaxf(fabsf(rep_su / (fn * sx)), fabsf(rep_sv / (fn * sy)));
        uint8_t vr;
        if (line_skip(py / n))
            continue;
        ty = ty < 0 ? 0 : ty >= h ? h - 1 : ty;
        vr = (uint8_t)(v0 + (uint32_t)(ty * v_inc));
        if (tex && !rrow) {
            if (vr != row_v) {
                for (int32_t i = 0; i < w; i++) {
                    uint32_t tt = tex_fetch((uint8_t)(us + (uint32_t)(i * u_inc)), vr);
                    row_px[i] = !tt ? 0 : 0x80000000u | (tt & 0x8000u ? 0x40000000u : 0) |
                                          (raw ? (tt & 0x7FFFu) : modulate(tt, r, g, b, NO_DITHER_LUT));
                }
                row_v = vr;
            }
            /* plot_t: the tags and the under flag read once for the row */
            uint16_t *tg = TH.tag, tv = cur_tag;
            const int und = under;
            for (px = X0; px < X1; px++) {
                uint32_t c = row_px[col_tx[px - X0]];
                if (c)
                    plot_t(&TH, (uint32_t)px, (uint32_t)py, c & 0xFFFFu, c & 0x40000000u ? 0x8000u : 0,
                           c & 0x40000000u ? blend : -1, tg, tv, und);
            }
            continue;
        }
        for (px = X0; px < X1; px++) {
            int32_t tx = col_tx[px - X0];
            if (tex) {
                uint32_t tt = tex_fetch((uint8_t)(us + (uint32_t)(tx * u_inc)), vr);
                uint32_t al = 255, c8 = 0, lo = 0, rgb;
                if (smooth)
                    tt = rep_mix(rep_sample(tex_rep, col_fx[px - X0], rfy, foot, &al, &c8), tt);
                else if (rrow) {
                    tt = rep_mix(rrow[col_ix[px - X0]], tt);
                    if (rrow8)
                        c8 = TC8 | rrow8[col_ix[px - X0]];
                }
                if (!rrow8)     /* (smooth: c8 from the image without true colour's copy too) */
                    c8 = 0;
                if (!tt)
                    continue;
                rgb = c8 ? modulate_c8(c8, raw ? 128u : r, raw ? 128u : g, raw ? 128u : b, &lo) :
                      raw ? (tt & 0x7FFFu) : modulate(tt, r, g, b, NO_DITHER_LUT);
                if (al < 255)
                    plot_alpha(&TH, (uint32_t)px, (uint32_t)py, rgb, tt & 0x8000u, (tt & 0x8000u) ? blend : -1, TH.tag,
                               cur_tag, under, al, c8 ? (int32_t)lo : -1);
                else {
                    plot(&TH, (uint32_t)px, (uint32_t)py, rgb, tt & 0x8000u, (tt & 0x8000u) ? blend : -1);
                    if (c8 && !((tt & 0x8000u) && blend >= 0))
                        tc_store(&TH, (uint32_t)px, (uint32_t)py, rgb, lo);
                }
            } else {
                plot(&TH, (uint32_t)px, (uint32_t)py, fill, 0, blend);
            }
        }
    }
}

/* Widescreen: the upscaled copy of a tile of a full-screen 2D background (menus, title screen) that
 * repeats every period native pixels across, squeezed about the middle like the HUD so it keeps its
 * shape, and repeated to fill the wide picture: the drawing area shows it where it is, the period
 * left of the area's left edge shows it one period left, the period before that two periods left,
 * and so on, likewise to the right. Every target pixel takes one of the copies, so see-through
 * tiles aren't blended twice. */
static void bg_wide(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t u, uint32_t v, uint32_t color,
                    int tex, int raw, int blend, int32_t period)
{
    const float s = g_sprite_ws;
    const int32_t n = TH.n, c = sprite_cx(&hud_word), x0 = S.clip_x0, x1 = S.clip_x1 + 1;
    const int32_t K = (int32_t)ceilf((float)(x1 - x0) * 0.5f * (1.0f / s - 1.0f) / (float)period);
    int32_t k;
    for (k = -K; k <= K; k++) {
        /* native span of copy k: the drawing area, or the k-th period beside it */
        int32_t a = k < 0 ? x0 + k * period : k > 0 ? x1 + (k - 1) * period : x0, b = k ? a + period : x1;
        int32_t A = sprite_coord(a, c, 0.0f, s), B = sprite_coord(b, c, 0.0f, s);
        if (x + k * period < b && x + k * period + w > a)
            draw_sprite_scaled(x + k * period, y, w, h, u, v, color, tex, raw, blend, &hud_word, s, 1.0f,
                               A < x0 * n ? x0 * n : A, B > x1 * n ? x1 * n : B);
    }
#if VK_MAIN
    if (g_vk && !vk_nxf)
        vk_nxf = -1;    /* no copy shown: Vulkan draws nothing either */
#endif
}

/* HD images (gpu.h g_hd_images): the scale of the picture shown (the upscaled copy's, or Vulkan's) */
static inline int32_t hd_scale(void)
{
#if VK_MAIN
    if (g_vk)
        return TH.n;
#endif
    return TH.buf ? TH.n : 1;
}
static const PgxpWord hud_untagged = { 0, 0.0f, 0.0f, -1.0f, 0, 0, 0.0f };

#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
/* The HD rectangles drawn into VRAM and still there, and the boxes of what was drawn over each
 * since (native pixels, drawing offset included; x1, y1 excluded). One drawn over whole, or under
 * more boxes than kept, is dropped: it shows as drawn (its upscaled copy) from then on. */
#define HD_MAX 8
#define HD_OCC 48
typedef struct {
    const TexImage *img;
    int32_t x, y, w, h;             /* the rectangle */
    int32_t x0, y0, x1, y1;         /* the part of it in the drawing area */
    float c, d, s, dy;              /* upscaled x of native x: (c + d + (x - c) * s) * n; y: (y + dy) * n */
    int nocc;
    int32_t occ[HD_OCC][4];
} HdRect;
static HdRect hd_rects[HD_MAX];
static int hd_count;

static void hd_cover(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    int i = 0, k;
    while (i < hd_count) {
        HdRect *r = &hd_rects[i];
        int32_t a0 = x0 > r->x0 ? x0 : r->x0, b0 = y0 > r->y0 ? y0 : r->y0;
        int32_t a1 = x1 < r->x1 ? x1 : r->x1, b1 = y1 < r->y1 ? y1 : r->y1;
        int drop = 0, inside = 0;
        if (a0 < a1 && b0 < b1) {
            if (a0 == r->x0 && b0 == r->y0 && a1 == r->x1 && b1 == r->y1)
                drop = 1;
            for (k = 0; k < r->nocc && !inside && !drop; k++)     /* text inside the box it's on */
                inside = a0 >= r->occ[k][0] && b0 >= r->occ[k][1] && a1 <= r->occ[k][2] && b1 <= r->occ[k][3];
            if (!drop && !inside) {
                if (r->nocc == HD_OCC)
                    drop = 1;
                else {
                    r->occ[r->nocc][0] = a0;
                    r->occ[r->nocc][1] = b0;
                    r->occ[r->nocc][2] = a1;
                    r->occ[r->nocc][3] = b1;
                    r->nocc++;
                }
            }
        }
        if (drop) {
            *r = hd_rects[--hd_count];
            continue;
        }
        i++;
    }
}

/* what command p (op) draws over, before it runs */
static void hd_command(const uint32_t *p, uint32_t op)
{
    int32_t x0, y0, x1, y1, clip = 1;
    if (!hd_count)
        return;
    switch (op >> 5) {
    case 0:
        if (op != 0x02)
            return;
        x0 = (int32_t)(p[1] & 0x3F0u);
        y0 = (int32_t)((p[1] >> 16) & 0x3FFu);
        x1 = x0 + (int32_t)(((p[2] & 0x3FFu) + 0xFu) & ~0xFu);
        y1 = y0 + (int32_t)((p[2] >> 16) & 0x1FFu);
        clip = 0;
        break;
    case 1:
    case 2: {       /* polygon: its corners; line: its first segment */
        int line = (op >> 5) == 2, nv = line ? 2 : (op & 0x08) ? 4 : 3, i;
        int st = line ? 1 + ((op >> 4) & 1) : 1 + ((op >> 2) & 1) + ((op >> 4) & 1);
        x0 = y0 = INT32_MAX;
        x1 = y1 = INT32_MIN;
        for (i = 0; i < nv; i++) {
            uint32_t xy = p[1 + i * st];
            int32_t x = sext11(xy) + S.offs_x, y = sext11(xy >> 16) + S.offs_y;
            x0 = x < x0 ? x : x0;
            y0 = y < y0 ? y : y0;
            x1 = x + 1 > x1 ? x + 1 : x1;
            y1 = y + 1 > y1 ? y + 1 : y1;
        }
        break;
    }
    case 3: {
        uint32_t size = (op >> 3) & 3u;
        x0 = sext11((uint32_t)(sext11(p[1]) + S.offs_x));
        y0 = sext11((uint32_t)(sext11(p[1] >> 16) + S.offs_y));
        if (size == 0) {
            uint32_t wh = p[2 + ((op >> 2) & 1)];
            x1 = x0 + (int32_t)(wh & 0x3FFu);
            y1 = y0 + (int32_t)((wh >> 16) & 0x1FFu);
        } else {
            int32_t s = size == 1 ? 1 : size == 2 ? 8 : 16;
            x1 = x0 + s;
            y1 = y0 + s;
        }
        break;
    }
    case 4:
        x0 = (int32_t)(p[2] & 0x3FFu);
        y0 = (int32_t)((p[2] >> 16) & 0x3FFu);
        x1 = x0 + (int32_t)((p[3] & 0x3FFu) ? (p[3] & 0x3FFu) : 0x400u);
        y1 = y0 + (int32_t)(((p[3] >> 16) & 0x1FFu) ? ((p[3] >> 16) & 0x1FFu) : 0x200u);
        clip = 0;
        break;
    case 5:
        x0 = (int32_t)(p[1] & 0x3FFu);
        y0 = (int32_t)((p[1] >> 16) & 0x3FFu);
        x1 = x0 + (int32_t)((p[2] & 0x3FFu) ? (p[2] & 0x3FFu) : 0x400u);
        y1 = y0 + (int32_t)(((p[2] >> 16) & 0x1FFu) ? ((p[2] >> 16) & 0x1FFu) : 0x200u);
        clip = 0;
        break;
    default:
        return;
    }
    if (clip) {
        x0 = x0 > S.clip_x0 ? x0 : S.clip_x0;
        y0 = y0 > S.clip_y0 ? y0 : S.clip_y0;
        x1 = x1 < S.clip_x1 + 1 ? x1 : S.clip_x1 + 1;
        y1 = y1 < S.clip_y1 + 1 ? y1 : S.clip_y1 + 1;
    }
    if (x1 > x0 && y1 > y0)
        hd_cover(x0, y0, x1, y1);
}

static void hd_add(const TexImage *img, int32_t x, int32_t y, int32_t w, int32_t h, const PgxpWord *t, float sx)
{
    HdRect r;
    r.img = img;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    r.x0 = x > S.clip_x0 ? x : S.clip_x0;
    r.y0 = y > S.clip_y0 ? y : S.clip_y0;
    r.x1 = x + w < S.clip_x1 + 1 ? x + w : S.clip_x1 + 1;
    r.y1 = y + h < S.clip_y1 + 1 ? y + h : S.clip_y1 + 1;
    if (r.x1 <= r.x0 || r.y1 <= r.y0)
        return;
    r.c = (float)sprite_cx(t);
    r.d = t->x;
    r.s = sx;
    r.dy = t->y;
    r.nocc = 0;
    if (hd_count == HD_MAX)
        memmove(hd_rects, hd_rects + 1, (HD_MAX - 1) * sizeof *hd_rects);
    hd_rects[hd_count < HD_MAX ? hd_count++ : HD_MAX - 1] = r;
}

static int cmp_i32(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : x > y;
}

/* The HD rectangles in the display area, cut into the pieces nothing was drawn over: the edges of
 * the rectangle and of its boxes make a grid; each row of cells gives its runs of free cells, and
 * a row with the same runs as the one above makes those pieces taller. */
int gpu_hd_pieces(HdPiece *out, int max)
{
    GpuDisplay d;
    int i, cnt = 0;
    const float n = (float)hd_scale();
    gpu_get_display(&d);
    if (!g_hd_images || !d.enabled || d.is_24bit)
        return 0;
    for (i = 0; i < hd_count; i++) {
        const HdRect *r = &hd_rects[i];
        int32_t xs[2 * HD_OCC + 2], ys[2 * HD_OCC + 2];
        int nx = 0, ny = 0, a, b, k, first = cnt, prev = -1, prev_n = 0;
        if (r->x0 < d.vram_x || r->x1 > d.vram_x + d.width || r->y0 < d.vram_y || r->y1 > d.vram_y + d.height)
            continue;
        xs[nx++] = r->x0;
        xs[nx++] = r->x1;
        ys[ny++] = r->y0;
        ys[ny++] = r->y1;
        for (k = 0; k < r->nocc; k++) {
            xs[nx++] = r->occ[k][0];
            xs[nx++] = r->occ[k][2];
            ys[ny++] = r->occ[k][1];
            ys[ny++] = r->occ[k][3];
        }
        qsort(xs, (size_t)nx, sizeof *xs, cmp_i32);
        qsort(ys, (size_t)ny, sizeof *ys, cmp_i32);
        for (b = 0; b + 1 < ny; b++) {
            int32_t cy = ys[b], ey = ys[b + 1];
            int row = cnt, same;
            if (ey == cy)
                continue;
            for (a = 0; a + 1 < nx; a++) {
                int32_t cx = xs[a], ex = xs[a + 1], hidden = 0;
                if (ex == cx)
                    continue;
                for (k = 0; k < r->nocc && !hidden; k++)
                    hidden = cx >= r->occ[k][0] && ex <= r->occ[k][2] && cy >= r->occ[k][1] && ey <= r->occ[k][3];
                if (hidden)
                    continue;
                if (cnt > row && out[cnt - 1].u1 == (float)cx) {     /* goes on from the cell before */
                    out[cnt - 1].u1 = (float)ex;
                    continue;
                }
                if (cnt == max)
                    return first;           /* the ones before are done */
                out[cnt].x0 = (float)cx;    /* native for now: u0..u1 across, y0..y1 down */
                out[cnt].u0 = (float)cx;
                out[cnt].u1 = (float)ex;
                out[cnt].y0 = (float)cy;
                out[cnt].y1 = (float)ey;
                cnt++;
            }
            same = prev >= 0 && cnt - row == prev_n;
            for (k = 0; same && k < prev_n; k++)
                same = out[prev + k].u0 == out[row + k].u0 && out[prev + k].u1 == out[row + k].u1 &&
                       out[prev + k].y1 == (float)cy;
            if (same) {
                for (k = 0; k < prev_n; k++)
                    out[prev + k].y1 = (float)ey;
                cnt = row;
            } else {
                prev = row;
                prev_n = cnt - row;
            }
        }
        for (k = first; k < cnt; k++) {     /* native -> the picture's pixels and the image's */
            HdPiece *q = &out[k];
            float nx0 = q->u0, nx1 = q->u1, ny0 = q->y0, ny1 = q->y1;
            q->img = r->img;
            q->x0 = (r->c + r->d + (nx0 - r->c) * r->s) * n - (float)d.vram_x * n;
            q->x1 = (r->c + r->d + (nx1 - r->c) * r->s) * n - (float)d.vram_x * n;
            q->y0 = (ny0 + r->dy) * n - (float)d.vram_y * n;
            q->y1 = (ny1 + r->dy) * n - (float)d.vram_y * n;
            q->u0 = (nx0 - (float)r->x) * (float)r->img->w / (float)r->w;
            q->u1 = (nx1 - (float)r->x) * (float)r->img->w / (float)r->w;
            q->v0 = (ny0 - (float)r->y) * (float)r->img->h / (float)r->h;
            q->v1 = (ny1 - (float)r->y) * (float)r->img->h / (float)r->h;
        }
    }
    return cnt;
}
#define HD_COMMAND(p, op) hd_command(p, op)
#define HD_ADD(img, x, y, w, h, t, sx) hd_add(img, x, y, w, h, t, sx)
#define HD_CLEAR() (hd_count = 0)
#else
#define HD_COMMAND(p, op) ((void)0)
#define HD_ADD(img, x, y, w, h, t, sx) ((void)0)
#define HD_CLEAR() ((void)0)
#endif

static void cmd_rect(const uint32_t *p)
{
    uint32_t op = p[0] >> 24;
    buf_drawn[draw_buf()] = anchor_gen;
    GP4_COUNT(3);
    int tex = (op >> 2) & 1;
    int abe = (op >> 1) & 1;
    int raw = op & 1;
    uint32_t size = (op >> 3) & 3u;
    uint32_t color = p[0] & 0xFFFFFFu;
    uint32_t xy, u = 0, v = 0;
    int32_t x, y, w, h;
    int idx = 1;

    xy = p[idx++];
    x = sext11(xy);
    y = sext11(xy >> 16);

    if (tex) {
        uint32_t uv = p[idx++];
        u = uv & 0xFFu;
        v = (uv >> 8) & 0xFFu;
#if defined(__3DS__)
        if (g_texpack || g_texdump || g_btnstyle || g_texpack3d || g_texdump3d)   /* see cmd_polygon */
#endif
            clut_update(uv >> 16);
    }

    switch (size) {
    case 0: {
        uint32_t wh = p[idx++];
        w = (int32_t)(wh & 0x3FFu);
        h = (int32_t)((wh >> 16) & 0x1FFu);
        break;
    }
    case 1: w = 1; h = 1; break;
    case 2: w = 8; h = 8; break;
    default: w = 16; h = 16; break;
    }

    x = sext11((uint32_t)(x + S.offs_x));
    y = sext11((uint32_t)(y + S.offs_y));

    const PgxpWord *t = NULL;
    const TexImage *rep = NULL;
    int pair = 0;
    PgxpWord ttmp;
    float sx = 1.0f, sy = 1.0f;
    int32_t period = 0;
#if VK_MAIN && defined(__3DS__)
    extern int g_c3d_menu_rect;     /* 3DS: the rectangle is a menu's wallpaper tile (c3d_renderer.c) */
    g_c3d_menu_rect = 0;
#endif
    if ((TH.buf || VK_TAGS) && g_sprite_tags) {      /* sprite built at a projected point, or HUD */
        t = cmd_addr[1] != 0xFFFFFFFFu ? pgw(1) : NULL;
        if (t && !(t->w < 0.0f && t->value == p[1]))
            t = NULL;
        if (t && t->cx == MENU_CX) {        /* a menu's or the title's background tile: bg_wide */
            buf_menu[draw_buf()] = anchor_gen;
            hud_after = 1;                  /* what is drawn over it keeps its 4:3 shape */
            period = t->cy;
#if VK_MAIN && defined(__3DS__)
            g_c3d_menu_rect = period > 0;
#endif
            t = period > 0 ? NULL : &hud_word;  /* no background to repeat (Natsume logo): like the HUD */
        } else if (t && IS_HUD(t->cx)) {
            if (hud_sx() != 1.0f)
                hud_after = 1;
        } else if (!t && hud_after && !(x <= S.clip_x0 && x + w > S.clip_x1))
            t = &hud_word;
        t = interp_tag(t, &ttmp);
        if (t) {
            sx = sprite_sx(t);
            sy = sprite_sy(t);
            sprite_depth_tag(t);
        }
    }
    /* texture packs: any textured rectangle (field objects, HUD, text, menus), by its texels; not
     * flipped ones (the hardware reads those from another box) */
    if ((TH.buf || VK_TAGS) && tex && (g_texpack || g_texdump || g_btnstyle) && !S.flip_x && !S.flip_y &&
        (rep = texpack_box((int32_t)u, (int32_t)v, w, h)) == NULL && g_btnstyle && w == 8 && h == 12 && S.tex_mode == 0)
        pair = (rep = letter_pair(x, y, box_glyph)) != NULL;
    if (rep) {
        /* an HD image (the HUD's or an untagged rectangle's, unmodulated, with more pixels than
         * the copy shows): drawn thinner here, shown whole over the picture (HdRect); not a letter
         * pair's half (the two HD copies would leave a seam between them) */
        if (g_hd_images && !pair && period == 0 && sy == 1.0f && (!t || IS_HUD(t->cx)) && (raw || color == 0x808080u) &&
            rep->w > w * hd_scale() && rep->h > h * hd_scale()) {
            const float extra = (float)rep->w / (float)(w * hd_scale());
            int rad;

            /* Small rectangles (letters, icons: 16 or less) hardly thinner: their HD copies are seldom
             * shown (only HD_MAX kept, and each letter's box overlaps the one before), so the thinned
             * copy is what shows, thin and jagged. Bigger ones (portraits, shown whole over the text
             * box) by half an upscaled pixel and one more: none of the blocky edge shows around them. */
            if (w <= 16 && h <= 16)
                rad = (extra > 4.0f) ? 1 : 0;
            else
                rad = (int)ceilf(0.5f * extra) + 1;

            HD_ADD(rep, x, y, w, h, t ? t : &hud_untagged, sx);

            if (rad > 0) {
                hd_thin = *rep;
                hd_thin.px = (uint16_t *)texpack_thin(rep, rad);
                hd_thin.a = NULL;
                hd_thin.pc = NULL;
                hd_thin.key ^= 0x5448494E00000000ull;
                rep = &hd_thin;
            }
            /* rad == 0 → keep the full high-res image for the under-layer */
        }
        rep_su = (float)rep->w / (float)w;
        rep_sv = (float)rep->h / (float)h;
#if VK_MAIN
        vk_rep = (VkRep){ rep->key, rep->px, rep->w, rep->h, (float)u, (float)v, rep_su, rep_sv, rep->a, rep->pc, rep_smooth(rep),
                          0, { 0, 0, 0, 0 }, rep->c8 };
        vk_has_rep = 1;
#endif
    }
    if (rep || sx != 1.0f || sy != 1.0f || period > 0) {   /* scaled or replaced: native as usual, then the copy */
        static const PgxpWord untagged = { 0, 0.0f, 0.0f, -1.0f, 0, 0, 0.0f };
        uint16_t *hb = TH.buf;
        TH.buf = NULL;
        draw_sprite(x, y, w, h, u, v, color, tex, tex && raw, abe ? (int)S.abr : -1);
        TH.buf = hb;
        tex_rep = rep;
        if (period > 0)
            bg_wide(x, y, w, h, u, v, color, tex, tex && raw, abe ? (int)S.abr : -1, period);
        else
            draw_sprite_scaled(x, y, w, h, u, v, color, tex, tex && raw, abe ? (int)S.abr : -1, t ? t : &untagged, sx, sy,
                               S.clip_x0 * TH.n, (S.clip_x1 + 1) * TH.n);
        tex_rep = NULL;
        return;
    }
    if (t) {
        sprite_ox = sprite_coord(0, 0, t->x, 1.0f);
        sprite_oy = sprite_coord(0, 0, t->y, 1.0f);
#if VK_MAIN
        if (g_vk)
            vk_sprite(t, 1.0f, 1.0f, x, y, 0, 0);
#endif
    }
    draw_sprite(x, y, w, h, u, v, color, tex, tex && raw, abe ? (int)S.abr : -1);
    sprite_ox = sprite_oy = 0;
}

/* ======================================================================= */
/* VRAM commands                                                            */
/* ======================================================================= */

static void cmd_fill(const uint32_t *p)
{
    uint32_t c = p[0];
    GP4_COUNT(4);
    uint16_t val = (uint16_t)(((c & 0xFFu) >> 3) | ((((c >> 8) & 0xFFu) >> 3) << 5) |
                              ((((c >> 16) & 0xFFu) >> 3) << 10));
    int32_t x0 = (int32_t)(p[1] & 0x3F0u);
    int32_t y0 = (int32_t)((p[1] >> 16) & 0x3FFu);
    int32_t w = (int32_t)(((p[2] & 0x3FFu) + 0xFu) & ~0xFu);
    int32_t h = (int32_t)((p[2] >> 16) & 0x1FFu);
    int32_t x, y;

    vg_mark(x0, y0, w, h);
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
    if (g_3ds_gpuprof) g_3ds_n_fillpx += (uint32_t)w * (uint32_t)h;
#endif
    for (y = 0; y < h; y++) {
        int32_t dy = (y0 + y) & 511;
        uint16_t *row;
        if (line_skip(dy) || dy < band_y0 || dy >= band_y1)
            continue;
        row = &TN.buf[dy << 10];
        if (x0 + w <= 1024 && !((uintptr_t)row & 3)) {   /* PERF13: no wrap (x0, w multiples of 16): two pixels a store */
            typedef uint32_t __attribute__((may_alias)) u32a;
            u32a *r32 = (u32a *)(row + x0);
            const uint32_t v2 = (uint32_t)val | (uint32_t)val << 16;
            for (x = 0; x < w; x += 16, r32 += 8) {
                r32[0] = v2; r32[1] = v2; r32[2] = v2; r32[3] = v2;
                r32[4] = v2; r32[5] = v2; r32[6] = v2; r32[7] = v2;
            }
        } else {
            for (x = 0; x < w; x++)
                row[(x0 + x) & 1023] = val;
        }
        if (TH.buf) {
            int32_t n = TH.n, i, j;
            for (j = 0; j < n; j++) {
                uint16_t *hrow = &TH.buf[(uint32_t)(dy * n + j) << TH.sh];
                uint16_t *trow = TH.tag ? &TH.tag[(uint32_t)(dy * n + j) << TH.sh] : NULL;
                for (x = 0; x < w; x++)
                    for (i = 0; i < n; i++) {
                        hrow[((x0 + x) & 1023) * n + i] = val;
                        if (trow)
                            trow[((x0 + x) & 1023) * n + i] = (uint16_t)(TAG_FILL | cur_tag);
                    }
            }
        }
    }
}

static void cmd_copy(const uint32_t *p)
{
    GP4_COUNT(5);
    int32_t sx = (int32_t)(p[1] & 0x3FFu);
    int32_t sy = (int32_t)((p[1] >> 16) & 0x3FFu);
    int32_t dx = (int32_t)(p[2] & 0x3FFu);
    int32_t dy = (int32_t)((p[2] >> 16) & 0x3FFu);
    int32_t w = (int32_t)(p[3] & 0x3FFu);
    int32_t h = (int32_t)((p[3] >> 16) & 0x1FFu);
    int32_t x, y, i;
    uint16_t tmp[128];

    if (!w)
        w = 0x400;
    if (!h)
        h = 0x200;
    vg_mark(dx, dy, w, h);
    up3_copied(sx, sy, dx, dy, w, h);
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
    if (g_3ds_gpuprof) g_3ds_n_copypx += (uint32_t)w * (uint32_t)h;
#endif

    /* The GPU copies through a small line buffer, in chunks of 128 pixels. */
    for (y = 0; y < h; y++) {
        const uint16_t *srow = &S.vram[((sy + y) & 511) << 10];
        uint16_t *drow = &S.vram[((dy + y) & 511) << 10];
        for (x = 0; x < w; x += 128) {
            int32_t n = w - x < 128 ? w - x : 128;
            for (i = 0; i < n; i++)
                tmp[i] = srow[(sx + x + i) & 1023];
            for (i = 0; i < n; i++) {
                uint16_t *dp = &drow[(dx + x + i) & 1023];
                if (!(*dp & S.mask_check))
                    *dp = (uint16_t)(tmp[i] | S.mask_set);
            }
        }
    }

    /* the upscaled copy: same copy at n x the size, keeping its detail */
    if (TH.buf) {
        int32_t n = TH.n, W = 1024 * n, H = 512 * n, k;
        uint16_t htmp[128 * 4];
        uint16_t ttmp[128 * 4];
        for (y = 0; y < h * n; y++) {
            int32_t ys = sy * n + y, yd = dy * n + y;
            const uint16_t *srow = &TH.buf[(uint32_t)(ys % H) << TH.sh];
            uint16_t *drow = &TH.buf[(uint32_t)(yd % H) << TH.sh];
            const uint16_t *stag = TH.tag ? &TH.tag[(uint32_t)(ys % H) << TH.sh] : NULL;
            uint16_t *dtag = TH.tag ? &TH.tag[(uint32_t)(yd % H) << TH.sh] : NULL;
            for (x = 0; x < w * n; x += 128 * n) {
                k = w * n - x < 128 * n ? w * n - x : 128 * n;
                for (i = 0; i < k; i++) {
                    int32_t xs = sx * n + x + i;
                    htmp[i] = srow[xs >= W ? xs - W : xs];
                    ttmp[i] = stag ? stag[xs >= W ? xs - W : xs] : 0;
                }
                for (i = 0; i < k; i++) {
                    int32_t xd = dx * n + x + i;
                    uint16_t *dp = &drow[xd >= W ? xd - W : xd];
                    if (!(*dp & S.mask_check)) {
                        *dp = (uint16_t)(htmp[i] | S.mask_set);
                        if (dtag)
                            dtag[xd >= W ? xd - W : xd] = ttmp[i];
                    }
                }
            }
        }
    }
}

/* Original art fixes (g_artfix): 16-colour palettes the game's data has broken, found by all their
 * colours where an upload put them (x a multiple of 16), and the entries in clear made transparent */
static const struct {
    uint16_t pal[16], clear;
} art_fixes[] = {
    /* the shipping bin on the ground: blue (6, c822) and navy (3) in its weave's holes, which the
     * carried bin's picture has transparent */
    { { 0x0000, 0x8000, 0x8022, 0x9443, 0x8445, 0x8466, 0xC822, 0x8488, 0x8489, 0x88AA, 0x88CB, 0x88CD, 0x8CED,
        0x8D10, 0x9551, 0xA1B4 },
      1u << 3 | 1u << 6 },
};

#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* PERF11: the same fix on a copy of VRAM (gpuw.c's shadow of the image loads) */
void gpu_art_fix_buf(uint16_t *v, int32_t x0, int32_t y0, int32_t w, int32_t h)
{
    for (int32_t y = y0; y < y0 + h; y++)
        for (int32_t x = (x0 + 15) & ~15; x + 16 <= x0 + w && x + 16 <= 1024; x += 16) {
            uint16_t *p = &v[(uint32_t)(y & 511) << 10 | (uint32_t)x];
            for (size_t k = 0; k < sizeof art_fixes / sizeof *art_fixes; k++) {
                if (memcmp(p, art_fixes[k].pal, sizeof art_fixes[k].pal))
                    continue;
                for (int i = 0; i < 16; i++)
                    if (art_fixes[k].clear >> i & 1)
                        p[i] = 0;
            }
        }
}
#endif

static void art_fix(int32_t x0, int32_t y0, int32_t w, int32_t h)
{
    int32_t x, y, i;
    size_t k;
    for (y = y0; y < y0 + h; y++)
        for (x = (x0 + 15) & ~15; x + 16 <= x0 + w && x + 16 <= 1024; x += 16) {
            uint16_t *p = &S.vram[(uint32_t)(y & 511) << 10 | (uint32_t)x];
            for (k = 0; k < sizeof art_fixes / sizeof *art_fixes; k++) {
                if (memcmp(p, art_fixes[k].pal, sizeof art_fixes[k].pal))
                    continue;
                for (i = 0; i < 16; i++)
                    if (art_fixes[k].clear >> i & 1) {
                        p[i] = 0;
                        if (TH.buf)
                            up_block((uint32_t)(x + i), (uint32_t)(y & 511), 0);
                    }
            }
        }
}

static void vram_write_word(uint32_t w)
{
    int i;
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
    if (g_3ds_gpuprof) g_3ds_n_vramw++;   /* data words (2 pixels each) */
#endif
    for (i = 0; i < 2; i++) {
        uint16_t *dp = &S.vram[((uint32_t)(S.wr_cy & 511) << 10) | (uint32_t)(S.wr_cx & 1023)];
        if (!(*dp & S.mask_check))
            *dp = (uint16_t)((w & 0xFFFFu) | S.mask_set);
        if (TH.buf)
            up_block((uint32_t)S.wr_cx, (uint32_t)S.wr_cy, (uint16_t)((w & 0xFFFFu) | S.mask_set));
        w >>= 16;
        S.wr_cx++;
        if (S.wr_cx == S.wr_x + S.wr_w) {
            S.wr_cx = S.wr_x;
            S.wr_cy++;
            if (S.wr_cy == S.wr_y + S.wr_h) {
                S.gp0_state = GP0_STATE_COMMAND;
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
                if (g_3ds_gpuprof) g_3ds_n_vramblk++;
#endif
                if (g_artfix)
                    art_fix(S.wr_x, S.wr_y, S.wr_w, S.wr_h);
                if (g_texpack3d || g_texdump3d) {
                    up3_add(S.wr_x, S.wr_y, S.wr_w, S.wr_h);
                    up3_restore(S.wr_x, S.wr_y, S.wr_w, S.wr_h);
                }
#if VK_MAIN
                if (g_vk)
                    VK(vkr_upload(S.wr_x, S.wr_y, S.wr_w, S.wr_h, S.vram));
#endif
                break;
            }
        }
    }
}

/* ======================================================================= */
/* GP0                                                                      */
/* ======================================================================= */

static int gp0_cmd_len(uint32_t op)
{
    switch (op >> 5) {
    case 0:
        return op == 0x02 ? 3 : 1;
    case 1: {
        int nv = (op & 0x08) ? 4 : 3;
        int len = 1 + nv * ((op & 0x04) ? 2 : 1);
        if (op & 0x10)
            len += nv - 1;
        return len;
    }
    case 2:
        return (op & 0x10) ? 4 : 3;
    case 3: {
        int len = 2;
        if (op & 0x04)
            len++;
        if (((op >> 3) & 3u) == 0)
            len++;
        return len;
    }
    case 4:
        return 4;
    case 5:
    case 6:
        return 3;
    default:
        return 1;
    }
}

void ja_upload(int32_t *x, int32_t *y, int32_t w, int32_t h);   /* japanese.c */

static void gp0_env(uint32_t w)
{
    switch (w >> 24) {
    case 0xE1:
        set_texpage(w, 1);
        break;
    case 0xE2:
        S.tww = w & 0x1Fu;
        S.twh = (w >> 5) & 0x1Fu;
        S.twx = (w >> 10) & 0x1Fu;
        S.twy = (w >> 15) & 0x1Fu;
        recalc_texwin();
        break;
    case 0xE3:
        vg_area_flush();
        S.clip_x0 = (int32_t)(w & 0x3FFu);
        S.clip_y0 = (int32_t)((w >> 10) & 0x3FFu);
        if (S.clip_y0 < band_y0)
            S.clip_y0 = band_y0;
        break;
    case 0xE4:
        vg_area_flush();
        S.clip_x1 = (int32_t)(w & 0x3FFu);
        S.clip_y1 = (int32_t)((w >> 10) & 0x3FFu);
        if (S.clip_y1 > band_y1 - 1)
            S.clip_y1 = band_y1 - 1;
        break;
    case 0xE5:
        S.offs_x = sext11(w);
        S.offs_y = sext11(w >> 11);
        break;
    case 0xE6:
        S.mask_set = (w & 1u) ? 0x8000u : 0u;
        S.mask_check = (w & 2u) ? 0x8000u : 0u;
        break;
    default:
        break;
    }
}

int g_interp;
static void frame_record(const uint32_t *p, uint32_t op);

static void gp0_execute(const uint32_t *p)
{
#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
    if (g_smooth_shading && !replaying)
        p = sm_poly(p);
#endif
    uint32_t op = p[0] >> 24;
    cur_tag = (uint16_t)(++tag_seq & 0x3FFFu);

    if (op == 0x02 || ((op >> 5) >= 2 && (op >> 5) <= 5))   /* fill, line, rect, copy, transfer */
        BAND_SYNC();
    if ((op >> 5) >= 1 && (op >> 5) <= 3)      /* polygon, line, rect: in the drawing area */
        vg_area = ++vg_gen;
    HD_COMMAND(p, op);

    switch (op >> 5) {
    case 0:
        if (op == 0x01)
            clut_invalidate();
        else if (op == 0x02)
            cmd_fill(p);
        else if (op == 0x1F)
            S.irq = 1;
        break;
    case 1:
        cmd_polygon(p);
        break;
    case 2:
        cmd_line(p);
        break;
    case 3:
        cmd_rect(p);
        break;
    case 4:
        cmd_copy(p);
        break;
    case 5:
        GP4_XFER();
        S.wr_x = (int32_t)(p[1] & 0x3FFu);
        S.wr_y = (int32_t)((p[1] >> 16) & 0x3FFu);
        S.wr_w = (int32_t)(p[2] & 0x3FFu);
        S.wr_h = (int32_t)((p[2] >> 16) & 0x1FFu);
        if (!S.wr_w)
            S.wr_w = 0x400;
        if (!S.wr_h)
            S.wr_h = 0x200;
        ja_upload(&S.wr_x, &S.wr_y, S.wr_w, S.wr_h);   /* build.py --lang ja: images moved off its font */
        S.wr_cx = S.wr_x;
        S.wr_cy = S.wr_y;
        S.gp0_state = GP0_STATE_VRAM_WRITE;
        up3_nkeep = 0;
        up3_keep_on = 1;
        vg_mark(S.wr_x, S.wr_y, S.wr_w, S.wr_h);
        up3_keep_on = 0;
        break;
    case 6:
        GP4_XFER();
        S.rd_x = (int32_t)(p[1] & 0x3FFu);
        S.rd_y = (int32_t)((p[1] >> 16) & 0x3FFu);
        S.rd_w = (int32_t)(p[2] & 0x3FFu);
        S.rd_h = (int32_t)((p[2] >> 16) & 0x1FFu);
        if (!S.rd_w)
            S.rd_w = 0x400;
        if (!S.rd_h)
            S.rd_h = 0x200;
        S.rd_cx = S.rd_x;
        S.rd_cy = S.rd_y;
        S.rd_active = 1;
#if VK_MAIN
        if (g_vk)
            VK(vkr_download(S.rd_x, S.rd_y, S.rd_w, S.rd_h, S.vram));
        vg_mark(S.rd_x, S.rd_y, S.rd_w, S.rd_h);
#endif
        break;
    default:
        GP4_ENV();
        gp0_env(p[0]);
        break;
    }
#if VK_MAIN
    if (g_vk) {     /* after it ran: the moves its tags gave it (vk_xf) */
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
        u64 gp4_t0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
        VK(vkr_gp0(p, vk_xf, vk_nxf, vk_edge, vk_has_rep ? &vk_rep : NULL, vk_has_prec ? vk_prec[0] : NULL,
                   vk_under ? vk_nat[0] : NULL));
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
        if (g_3ds_gpuprof) {
            u64 gp4_dt = svcGetSystemTick() - gp4_t0;
            g_3ds_t_vk += gp4_dt;
            if (g_3ds_walk_active) g_3ds_t_vk_w += gp4_dt;
        }
#endif
        vk_nxf = vk_edge = vk_has_rep = vk_has_prec = vk_under = 0;
    }
#endif
    if (g_interp && !replaying) {
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
        u64 gp4_t0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
        frame_record(p, op);
        if (g_3ds_gpuprof) {
            u64 gp4_dt = svcGetSystemTick() - gp4_t0;
            g_3ds_t_frec += gp4_dt;
            if (g_3ds_walk_active) g_3ds_t_frec_w += gp4_dt;
        }
#else
        frame_record(p, op);
#endif
    }
}

/* Frame records: the drawing commands of the last frame drawn into each buffer (top or bottom of
 * VRAM) with the RAM address and PGXP word of each command word, the GPU state when it began, its
 * camera (world to view: r, t; projection: h, ofx, ofy) and the player's anchor in it. */
#ifdef __3DS__
#include "3ds/close_3ds.h"
#endif
#define FR_WORDS (1 << 18)
#define FR_CUT 512
#define FR_CUTS 48
#define STATE_OFS offsetof(GpuState, cmd)
typedef struct { float r[9], t[3], h, ofx, ofy; uint32_t gen; } Camera;
typedef struct {
    uint32_t gen, last;             /* gens of its first and last command */
    int n, full, player;
    Camera cam;
    float px, py;                   /* the player's anchor on screen */
    int16_t pcx, pcy;
    uint8_t state[sizeof(GpuState) - STATE_OFS];
    uint32_t w[FR_WORDS], a[FR_WORDS];
    PgxpWord pw[FR_WORDS];
    _Atomic int lent;               /* PERF7: the replay reads its words (gpu_interp_prepare) */
#ifdef __3DS__
    /* PERF20: places the replay may start from, one every FR_CUT words or so: cut_n[i] words in, the
     * GPU state there. Only before the frame's first HUD primitive (hud: hud_after was set), so
     * hud_after is 0 there too, as it is at the frame's start. */
    int hud, ncut, cut_n[FR_CUTS];
    uint8_t cut_state[FR_CUTS][sizeof(GpuState) - STATE_OFS];
#endif
} FrameRec;

/* A redraw for the worker thread, which has a GPU of its own (gpu_replay.c compiles this file a
 * second time): copies of the frame's commands and of what drawing them reads (native VRAM for
 * textures, the GPU state at the frame's start), the in-between camera (P' = m P + k), the
 * player's half step, and the target: th, a scratch copy of the upscaled VRAM whose rows y0..y1
 * are first copied from src. */
typedef struct {
    int n;
    uint32_t w[FR_WORDS], a[FR_WORDS];
    PgxpWord pw[FR_WORDS];
    uint8_t state[sizeof(GpuState) - STATE_OFS];
    uint16_t vram[VRAM_W * VRAM_H];
    float m[9], k[3], h, ofx, ofy, ws, pdx, pdy;
    int16_t pcx, pcy;
    int pgxp, persp, depth, scene3d, log;
    Target th;
    const uint16_t *src;
    const uint16_t *src_tag;
    const uint16_t *src_lo;
    uint32_t y0, y1;
    int32_t band[INTERP_WORKERS + 1];   /* worker k draws VRAM rows band[k] .. band[k + 1] */
    Up3Set up3;
    /* PERF7: what the replay reads -- w, a, pw above (a copy), or on the 3DS the frame record's own
     * arrays (lent: no 290 KB copy on the game's core; see frame_record) */
    const uint32_t *wp, *ap;
    const PgxpWord *pwp;
    _Atomic int *lent;
#ifdef __3DS__
    int cut;                        /* PERF20: the second half starts here (0: not split) */
    uint8_t cut_state[sizeof(GpuState) - STATE_OFS];
#endif
} InterpJob;

/* PERF7: the words of a command whose PGXP word anything reads -- its corners' positions: a
 * polygon's, a line's two, a rectangle's (cmd_polygon, cmd_line, cmd_rect look up only those, at
 * the command's own addresses). frame_record keeps the PGXP words of those only, and the replay
 * puts back only those: every PGXP word a redraw reads was put back just before. */
static inline uint32_t pgxp_words(uint32_t op)
{
    switch (op >> 5) {
    case 1: {
        const int gouraud = (op >> 4) & 1, nv = (op & 8) ? 4 : 3, tex = (op >> 2) & 1;
        uint32_t m = 0;
        int i, idx = 0;
        for (i = 0; i < nv; i++) {
            if (i == 0 || gouraud)
                idx++;
            m |= 1u << idx++;
            if (tex)
                idx++;
        }
        return m;
    }
    case 2:
        return (op & 0x10) ? 0x0Au : 0x06u;
    case 3:
        return 0x02u;
    default:
        return 0;
    }
}

#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* PERF19: pgxp_words of each GP0 op: the GPU worker's ring (gpuw.c) and the worker's own copy of a
 * command (gp0_in) carry the PGXP words of those only, 24 bytes each */
uint16_t gpu_pgxp_wmask[256];
void gpu_pgxp_wmask_init(void)
{
    for (uint32_t op = 0; op < 256; op++)
        gpu_pgxp_wmask[op] = (uint16_t)pgxp_words(op);
}
static uint32_t cmd_pwm;                /* the command being assembled: its mask, bit k: its word k */
#endif

#ifdef GPU_REPLAY
static int replay_scene3d;
static int replay_scene(void)
{
    return replay_scene3d;
}

#ifdef __3DS__
/* PERF20: part 0: the whole of it; 1: up to the cut; 2: from the cut on, by the copy that ran part
 * 1; 3: from the cut on, by another copy (the state there: the record's, see FrameRec) */
void GPU_REPLAY_PART(const InterpJob *j, int part)
{
    const int32_t y0 = 0, y1 = 1024;
    const uint8_t *state0 = part == 3 ? j->cut_state : j->state;
    const uint32_t from = part >= 2 ? (uint32_t)j->cut : 0, to = part == 1 ? (uint32_t)j->cut : (uint32_t)j->n;
#else
void GPU_REPLAY_RUN(const InterpJob *j, int32_t y0, int32_t y1)
{
    const uint8_t *state0 = j->state;
    const uint32_t from = 0, to = (uint32_t)j->n;
#endif
    clock_t t0 = clock(), t1 = t0;
    uint32_t y, k;
    int i, len;
#ifdef __3DS__
    if (part == 2)
        goto words;
#endif
    if (!dither_lut_ready)
        build_dither_lut();
    band_y0 = y0;
    band_y1 = y1;
    for (y = j->y0; y < j->y1 && j->th.buf; y++) {
        if (y < (uint32_t)y0 * (uint32_t)j->th.n || y >= (uint32_t)y1 * (uint32_t)j->th.n)
            continue;
        uint32_t row = (y % (512u * (uint32_t)j->th.n)) << j->th.sh;
        memcpy(&j->th.buf[row], &j->src[row], (size_t)1024 * (size_t)j->th.n * sizeof(uint16_t));
        if (j->th.tag)
            memcpy(&j->th.tag[row], &j->src_tag[row], (size_t)1024 * (size_t)j->th.n * sizeof *j->th.tag);
        if (j->th.lo)
            memcpy(&j->th.lo[row], &j->src_lo[row], (size_t)1024 * (size_t)j->th.n * sizeof *j->th.lo);
    }
    t1 = clock();
#ifdef __3DS__
    if (!g_vk_cpu_off)
#endif
        memcpy(S.vram, j->vram, sizeof S.vram);
    vg_all = ++vg_gen;
    up3_copy(&up3, &j->up3);
    memcpy((uint8_t *)&S + STATE_OFS, state0, sizeof j->state);
    if (S.clip_y0 < band_y0)
        S.clip_y0 = band_y0;
    if (S.clip_y1 > band_y1 - 1)
        S.clip_y1 = band_y1 - 1;
    clut_invalidate();
    TH = j->th;
    g_pgxp = j->pgxp;
    g_pgxp_persp = j->persp;
    g_sprite_depth = j->depth;
    g_sprite_tags = 1;
    g_sprite_ws = j->ws;
    replay_scene3d = j->scene3d;
    g_scene_3d = replay_scene;
    memcpy(ifm, j->m, sizeof ifm);
    memcpy(ifk, j->k, sizeof ifk);
    ih = j->h;
    iofx = j->ofx;
    iofy = j->ofy;
    iws = j->ws;
    ipdx = j->pdx;
    ipdy = j->pdy;
    ipcx = j->pcx;
    ipcy = j->pcy;
    hud_after = 0;
    memset(buf_menu, 0, sizeof buf_menu);
#if VK_MAIN
    if (g_vk) {     /* the frame's drawing state at its start, as GP0 words */
        uint32_t e[6] = {
            0xE1000000u | (S.tp_x / 64u) | (S.tp_y ? 0x10u : 0u) | S.abr << 5 | S.tex_mode << 7 | S.dither << 9 |
                S.dfe << 10 | S.flip_x << 12 | S.flip_y << 13,
            0xE2000000u | S.tww | S.twh << 5 | S.twx << 10 | S.twy << 15,
            0xE3000000u | (uint32_t)S.clip_x0 | (uint32_t)S.clip_y0 << 10,
            0xE4000000u | (uint32_t)S.clip_x1 | (uint32_t)S.clip_y1 << 10,
            0xE5000000u | ((uint32_t)S.offs_x & 0x7FFu) | ((uint32_t)S.offs_y & 0x7FFu) << 11,
            0xE6000000u | (S.mask_set ? 1u : 0u) | (S.mask_check ? 2u : 0u),
        };
        for (k = 0; k < 6; k++)
            VK(vkr_gp0(&e[k], NULL, 0, 0, NULL, NULL, NULL));
    }
#endif
#ifdef __3DS__
words:
#endif
    replaying = 1;
    const uint32_t *jw = j->wp, *ja = j->ap;
    const PgxpWord *jpw = j->pwp;
    for (k = from; k < to; k += (uint32_t)len) {
        const uint32_t pm = pgxp_words(jw[k] >> 24);
        len = gp0_cmd_len(jw[k] >> 24);
#ifdef __3DS__
        (void)pm;
        for (i = 0; i < len; i++)           /* PERF18: the PGXP words are read in the record (pgw) */
            cmd_addr[i] = ja[k + i];
        rp_pw = &jpw[k];
#else
        for (i = 0; i < len; i++) {         /* the PGXP words as they were */
            uint32_t a = cmd_addr[i] = ja[k + i];
            if (a != 0xFFFFFFFFu && (pm >> i & 1u))
                pgxp_mem[(a & 0x1FFFFCu) >> 2] = jpw[k + i];
        }
#endif
        gp0_execute(&jw[k]);
    }
    replaying = 0;
    if (j->log)
        fprintf(stderr, "interp: copy %.2f ms ", (double)(t1 - t0) * 1000.0 / CLOCKS_PER_SEC);
    if (j->log)
        fprintf(stderr, "interp: drawn %.2f ms\n", (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC);
}
#endif
#ifdef __3DS__
void gpu_replay_part(const InterpJob *j, int part);     /* gpu_replay.c */
void gpu_replayb_part(const InterpJob *j, int part);    /* gpu_replayb.c: the GPU worker's copy (PERF20) */
#endif
void gpu_replay_run(const InterpJob *j, int32_t y0, int32_t y1);      /* gpu_replay.c */
void gpu_replay_run2(const InterpJob *j, int32_t y0, int32_t y1);     /* gpu_replay2.c */
void gpu_replay_run3(const InterpJob *j, int32_t y0, int32_t y1);     /* gpu_replay3.c */
#ifdef GPU_VIEW2
/* the second view's GPU redraws its in-between pictures with copies of its own (gpu_view2_replay1.c
 * ...): the game's may be drawing the game's at the same time */
void view2_replay_run1(const InterpJob *j, int32_t y0, int32_t y1);
void view2_replay_run2(const InterpJob *j, int32_t y0, int32_t y1);
void view2_replay_run3(const InterpJob *j, int32_t y0, int32_t y1);
#define gpu_replay_run view2_replay_run1
#define gpu_replay_run2 view2_replay_run2
#define gpu_replay_run3 view2_replay_run3
#endif

#ifdef GPU_VIEW2
int view2_follows_player;           /* machine.c: the second machine draws here (the farmers apart) */
#endif
static FrameRec *frec;              /* [2] */
static Camera cam_cur;
#if GPUW_SPLIT
/* PERF10: what frame_record takes from the game's side (the camera, the player's anchor), as it
 * was when the commands were queued: the worker's copy, set from the ring (gpu_rec_apply) */
typedef struct { Camera cam; SpriteMap pmap; uint32_t pgen; } RecSnap;
static RecSnap rec_w;
#define REC_CAM (gpuw_on() ? rec_w.cam : cam_cur)
#define REC_PMAP (gpuw_on() ? rec_w.pmap : player_map)
#define REC_PGEN (gpuw_on() ? rec_w.pgen : player_gen)
uint32_t gpu_rec_snap(uint32_t *dst)
{
    RecSnap r = { cam_cur, player_map, player_gen };
    memcpy(dst, &r, sizeof r);
    return (uint32_t)((sizeof r + 3) / 4);
}
void gpu_rec_apply(const uint32_t *src)
{
    memcpy(&rec_w, src, sizeof rec_w);
}
#else
#define REC_CAM cam_cur
#define REC_PMAP player_map
#define REC_PGEN player_gen
#endif
static InterpJob *job;
static uint16_t *interp_buf;        /* the in-between picture: a scratch copy of the upscaled VRAM */
static uint16_t *interp_tags;       /* and of its tags (Target.tag) */
static uint16_t *interp_lo;         /* and of its true colour (Target.lo) */
static double *interp_qpl;          /* and its planes (Target.qpl) */
static uint32_t job_gen;            /* the next frame the in-between picture is made for */
static int since_flip, last_y = -1, disp_y[2] = { -1, -1 }, ilog;

#ifdef __3DS__
/* The 3DS shows its frames from a thread of its own (c3d_defer): the replay runs there, after the
 * thread has drawn the frame it was given, so these hold what vkr_kick needs until then. */
static int interp_kick_x, interp_kick_y, interp_kick_w, interp_kick_h;

void c3d_defer(void (*fn)(void));   /* 3ds/c3d_renderer.c: runs fn on the presentation thread, or at once when there is none */
void c3d_replay_finish(void);        /* ... and the one handed over before is done */

/* PERF20: the in-between picture in two halves. The presentation thread does it once it has drawn its
 * frame, and the two together went over a VBlank in the heaviest scenes, while the GPU worker did
 * nothing but wait for the picture (vkr_display). So the worker, when it gets there, takes the
 * second half if it has not been begun (c3d_replay_wait; one compare-and-swap decides who does it)
 * and records it apart; the presentation thread puts it after its own. */
void c3d_replay_split(void (*fn)(void));    /* 3ds/c3d_renderer.c: fn: the second half, for who waits */
int c3d_replay_split_take(void);            /* 1: it is the caller's (nobody has begun it) */
void c3d_replay_split_join(void);           /* waits for it and puts it after what the caller recorded */
extern int g_3ds_isplit;                    /* hmbtn.ini [3ds] isplit=0: never in halves */
static void interp_half(void) { gpu_replayb_part(job, 3); }

static void interp_vk_replay(void)
{
    int vk_o = vkr_enter(GPU_VK_SET);
    vkr_target(GPU_VK_SET + 1);
    vkr_upload(0, 0, 1024, 512, job->vram);
    _Atomic int *lent = job->lent;
    if (job->cut) {
        gpu_replay_part(job, 1);
        if (c3d_replay_split_take())        /* nobody has begun the rest: as before */
            gpu_replay_part(job, 2);
        else
            c3d_replay_split_join();        /* the GPU worker has: its half goes after this one */
    } else
        gpu_replay_part(job, 0);
    if (lent)           /* PERF7: the record it read may be written again */
        atomic_fetch_sub_explicit(lent, 1, memory_order_acq_rel);
    vkr_kick(interp_kick_x, interp_kick_y, interp_kick_w, interp_kick_h);
    vkr_target(vk_o);
}
#endif

static void frame_record(const uint32_t *p, uint32_t op)
{
    FrameRec *r;
    int len, k;
    if (!frec || !(op == 0x02 || (op >= 0x20 && op < 0x80) || (op >= 0xE1 && op <= 0xE6)))
        return;
    if ((op >> 5) == 2 && (op & 0x08))          /* polylines go on in polyline_word: not recorded */
        return;
    r = &frec[draw_buf()];
    if (anchor_gen - r->last > 1) {             /* a new frame in this buffer */
        r->gen = anchor_gen;
        r->n = r->full = 0;
#ifdef __3DS__
        r->hud = r->ncut = 0;
#endif
        memcpy(r->state, (uint8_t *)&S + STATE_OFS, sizeof r->state);
        r->cam = REC_CAM;
        if (anchor_gen - REC_CAM.gen > 3)
            r->cam.gen = 0;
#ifdef GPU_VIEW2
        /* the second view follows the second farmer: its half step, not the player's; but the
         * second machine (machine.c), which draws here while the farmers are apart, has farmer 2
         * as its player (with the second farmer's, farmer 2 shook in the in-between pictures) */
        if (view2_follows_player) {
            r->player = player_gen + 3 >= anchor_gen;
            r->pcx = player_map.cx;
            r->pcy = player_map.cy;
            r->px = (float)player_map.cx + player_map.dx;
            r->py = (float)player_map.cy + player_map.dy;
        } else {
            r->player = farmer2_gen + 3 >= anchor_gen;
            r->pcx = farmer2_map.cx;
            r->pcy = farmer2_map.cy;
            r->px = (float)farmer2_map.cx + farmer2_map.dx;
            r->py = (float)farmer2_map.cy + farmer2_map.dy;
        }
#else
        r->player = REC_PGEN + 3 >= anchor_gen;
        r->pcx = REC_PMAP.cx;
        r->pcy = REC_PMAP.cy;
        r->px = (float)REC_PMAP.cx + REC_PMAP.dx;
        r->py = (float)REC_PMAP.cy + REC_PMAP.dy;
#endif
    }
    r->last = anchor_gen;
    len = gp0_cmd_len(op);
    if (r->full || r->n + len > FR_WORDS) {
        r->full = 1;
        return;
    }
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
    /* PERF7: lent to the replay (gpu_interp_prepare), which reads its first job->n words: those
     * are not written over until it is done */
    if (atomic_load_explicit(&r->lent, memory_order_acquire) && r->n < job->n) {
        int spins = 0;      /* (never seen in testing: the replay is done long before) */
        while (atomic_load_explicit(&r->lent, memory_order_acquire) && spins++ < 2000 && !g_3ds_closing)
            svcSleepThread(50000);
    }
#endif
    const uint32_t pm = pgxp_words(op);
    for (k = 0; k < len; k++) {
        uint32_t a = cmd_addr[k];
        r->w[r->n + k] = p[k];
        r->a[r->n + k] = a;
        if (a != 0xFFFFFFFFu && (pm >> k & 1u))
            r->pw[r->n + k] = *pgw(k);
    }
    r->n += len;
#ifdef __3DS__
    r->hud |= hud_after;
    if (!r->hud && r->ncut < FR_CUTS && r->n >= (r->ncut ? r->cut_n[r->ncut - 1] : 0) + FR_CUT) {
        memcpy(r->cut_state[r->ncut], (uint8_t *)&S + STATE_OFS, sizeof r->state);
        r->cut_n[r->ncut++] = r->n;
    }
#endif
}

void gpu_set_camera(const int16_t r[9], int32_t tx, int32_t ty, int32_t tz, uint32_t h, int32_t ofx, int32_t ofy)
{
    ROUTE_BUILD(gpu_set_camera(r, tx, ty, tz, h, ofx, ofy));
    int k;
    for (k = 0; k < 9; k++)
        cam_cur.r[k] = (float)r[k] / 4096.0f;
    cam_cur.t[0] = (float)tx;
    cam_cur.t[1] = (float)ty;
    cam_cur.t[2] = (float)tz;
    cam_cur.h = (float)h;
    cam_cur.ofx = (float)ofx / 65536.0f;
    cam_cur.ofy = (float)ofy / 65536.0f;
    cam_cur.gen = BGEN;
    REC_DIRTY();
}

void gpu_interp_enable(void)
{
    if ((!TH.buf && !VK_ON) || frec)
        return;
    frec = calloc(2, sizeof *frec);
    job = malloc(sizeof *job);
    interp_buf = TH.buf ? malloc(((size_t)1 << (2 * TH.sh - 1)) * sizeof(uint16_t)) : NULL;   /* Vulkan: its own */
    interp_tags = TH.tag ? malloc(((size_t)1 << (2 * TH.sh - 1)) * sizeof *interp_tags) : NULL;
    interp_lo = TH.lo ? malloc(((size_t)1 << (2 * TH.sh - 1)) * sizeof *interp_lo) : NULL;
    g_interp = frec && job && (interp_buf || VK_ON) && (interp_tags || !TH.tag) && (interp_lo || !TH.lo);
    ilog = getenv("HMBTN_INTERP_LOG") != NULL;
    interp_qpl = TH.qpl ? calloc(0x4000 * 6, sizeof *interp_qpl) : NULL;
    g_interp = g_interp && (interp_qpl || !TH.tag);
}

/* inv = m^-1 (3x3, row-major); 0 when singular */
static int inv3(const float *m, float *inv)
{
    float d = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (fabsf(d) < 1e-9f)
        return 0;
    inv[0] = (m[4] * m[8] - m[5] * m[7]) / d;
    inv[1] = (m[2] * m[7] - m[1] * m[8]) / d;
    inv[2] = (m[1] * m[5] - m[2] * m[4]) / d;
    inv[3] = (m[5] * m[6] - m[3] * m[8]) / d;
    inv[4] = (m[0] * m[8] - m[2] * m[6]) / d;
    inv[5] = (m[2] * m[3] - m[0] * m[5]) / d;
    inv[6] = (m[3] * m[7] - m[4] * m[6]) / d;
    inv[7] = (m[1] * m[6] - m[0] * m[7]) / d;
    inv[8] = (m[0] * m[4] - m[1] * m[3]) / d;
    return 1;
}

/* Every shown picture: notes buffer flips, and on the second VBlank of a frame (also on a third
 * and fourth when the game slowed down, rather than stepping back) shows the in-between picture
 * made for it. 0: none, show gpu_render_display. */
int gpu_render_interp(uint32_t *out, int *w, int *h)
{
    GpuDisplay d;
    uint32_t disp_saved;
    uint16_t *hb, *ht, *hl;
    double *hq;
    int b;

    BAND_SYNC();
    if (!frec)
        return 0;
    gpu_get_display(&d);
    since_flip = d.vram_y == last_y ? since_flip + 1 : 1;
    last_y = d.vram_y;
    b = d.vram_y >= 240;
    disp_y[b] = d.vram_y;
    if (!g_interp || since_flip < 2 || since_flip > 4 || !job_gen || job_gen != frec[!b].gen || !d.enabled ||
        d.is_24bit || disp_y[!b] < 0)
        return 0;
    if (ilog && since_flip > 2)
        fprintf(stderr, "interp: held\n");
#if VK_MAIN
    if (g_vk) {     /* drawn by Vulkan's second renderer (gpu_interp_prepare) */
        int vk_o = vkr_enter(GPU_VK_SET);
        vkr_target(GPU_VK_SET + 1);
        vkr_display(out, w, h, d.vram_x, disp_y[!b], d.width, d.height);
        vkr_target(vk_o);
        return 1;
    }
#endif
    hb = TH.buf;
    ht = TH.tag;
    hq = TH.qpl;
    hl = TH.lo;
    TH.buf = interp_buf;
    TH.tag = interp_tags;
    TH.qpl = interp_qpl;
    TH.lo = interp_lo;
    disp_saved = S.disp_y;              /* the next frame's buffer, from the in-between picture */
    S.disp_y = (uint32_t)disp_y[!b];
    gpu_render_display(out, w, h);
    S.disp_y = disp_saved;
    TH.buf = hb;
    TH.tag = ht;
    TH.qpl = hq;
    TH.lo = hl;
    return 1;
}

/* After the first VBlank of a frame is shown: the next frame is drawn already. Sets up its redraw
 * with the camera halfway back to this frame's, for gpu_interp_work (the worker thread) to do
 * while the game goes on. 0: none (a menu, a camera cut, a slowdown...). */
int gpu_interp_prepare(void)
{
    const FrameRec *cur, *prev;
    GpuDisplay d;
    float rm[9], ri[9], tm[3], diff = 0.0f, dt;
    int b, i, j, k;

    BAND_SYNC();

    if (!g_interp || !frec || (!TH.buf && !VK_ON) || since_flip != 1)
        return 0;
    job_gen = 0;
    gpu_get_display(&d);
    b = d.vram_y >= 240;
    cur = &frec[!b];                    /* the next frame */
    prev = &frec[b];                    /* the frame on screen */
    if (ilog)
        fprintf(stderr, "interp: y %d gen %u/%u n %d/%d cam %u/%u t %.0f %.0f %.0f p %.1f %.1f\n", d.vram_y,
                cur->gen, prev->gen, cur->n, prev->n, cur->cam.gen, prev->cam.gen, cur->cam.t[0], cur->cam.t[1],
                cur->cam.t[2], cur->px, cur->py);
    if (!d.enabled || d.is_24bit || disp_y[!b] < 0 || gpu_display_menu() || (buf_menu[!b] && buf_menu[!b] == buf_drawn[!b]))
        return 0;
    if (!cur->n || cur->full || !cur->cam.gen || !prev->cam.gen || cur->gen - prev->gen != 2)
        return 0;
    for (k = 0; k < 9; k++)
        diff += fabsf(cur->cam.r[k] - prev->cam.r[k]);
    dt = fabsf(cur->cam.t[0] - prev->cam.t[0]) + fabsf(cur->cam.t[1] - prev->cam.t[1]) + fabsf(cur->cam.t[2] - prev->cam.t[2]);
    if (diff > 0.1f || dt > 600.0f || cur->cam.h != prev->cam.h || !inv3(cur->cam.r, ri))     /* a camera cut */
        return 0;

#if VK_MAIN && defined(__3DS__)
    c3d_replay_finish();    /* PERF20: two in a row (as the fast forward ends): not over one still to run */
#endif

    /* P' = Rm Rc^-1 (P - Tc) + Tm, with Rm, Tm halfway between the two cameras */
    for (k = 0; k < 9; k++)
        rm[k] = 0.5f * (cur->cam.r[k] + prev->cam.r[k]);
    for (k = 0; k < 3; k++)
        tm[k] = 0.5f * (cur->cam.t[k] + prev->cam.t[k]);
    for (i = 0; i < 3; i++)
        for (j = 0; j < 3; j++)
            job->m[i * 3 + j] = rm[i * 3] * ri[j] + rm[i * 3 + 1] * ri[3 + j] + rm[i * 3 + 2] * ri[6 + j];
    for (i = 0; i < 3; i++)
        job->k[i] = tm[i] - (job->m[i * 3] * cur->cam.t[0] + job->m[i * 3 + 1] * cur->cam.t[1] + job->m[i * 3 + 2] * cur->cam.t[2]);
    job->h = cur->cam.h;
    job->ofx = cur->cam.ofx;
    job->ofy = cur->cam.ofy;
    job->ws = g_sprite_ws;
    job->pcx = INT16_MIN + 2;
    /* the player's own half step; not when "the player" jumped (farmer 2 took the player's place
     * for its menu, and back: its sprite was drawn halfway to the player's) */
    if (cur->player && prev->player && fabsf(prev->px - cur->px) + fabsf(prev->py - cur->py) < 24.0f) {
        job->pcx = cur->pcx;
        job->pcy = cur->pcy;
        job->pdx = 0.5f * (prev->px - cur->px);
        job->pdy = 0.5f * (prev->py - cur->py);
    }
    job->n = cur->n;
#if VK_MAIN && defined(__3DS__)
    if (g_vk) {     /* PERF7: the replay reads the record itself (frame_record waits for it) */
        job->wp = cur->w;
        job->ap = cur->a;
        job->pwp = cur->pw;
        job->lent = (_Atomic int *)&cur->lent;
        atomic_fetch_add_explicit(job->lent, 1, memory_order_acq_rel);
    } else
#endif
    {
        memcpy(job->w, cur->w, (size_t)cur->n * sizeof *job->w);
        memcpy(job->a, cur->a, (size_t)cur->n * sizeof *job->a);
        memcpy(job->pw, cur->pw, (size_t)cur->n * sizeof *job->pw);
        job->wp = job->w;
        job->ap = job->a;
        job->pwp = job->pw;
        job->lent = NULL;
    }
    memcpy(job->state, cur->state, sizeof job->state);
#ifdef __3DS__
    if (!g_vk_cpu_off)
#endif
        memcpy(job->vram, S.vram, sizeof job->vram);
    up3_copy(&job->up3, &up3);
    job->pgxp = g_pgxp;
    job->persp = g_pgxp_persp;
    job->depth = g_sprite_depth;
    job->scene3d = !g_scene_3d || g_scene_3d();
    job->log = ilog;
    job->th = TH;
    job->th.buf = interp_buf;
    job->th.tag = interp_tags;
    job->th.qpl = interp_qpl;
    job->th.lo = interp_lo;
    job->src = TH.buf;
    job->src_tag = TH.tag;
    job->src_lo = TH.lo;
    job->y0 = (uint32_t)disp_y[!b] * (uint32_t)TH.n;
    job->y1 = (uint32_t)(disp_y[!b] + d.height) * (uint32_t)TH.n;
    for (k = 1; k < INTERP_WORKERS; k++)
        job->band[k] = disp_y[!b] + d.height * k / INTERP_WORKERS;
    job->band[0] = 0;
    job->band[INTERP_WORKERS] = 1024;
    job_gen = cur->gen;
#if VK_MAIN
    if (g_vk) {     /* redrawn here into Vulkan's second renderer (the GPU draws it), no workers */
#ifdef __3DS__
        /* the 3DS draws its frames from a thread of its own: the replay runs there (c3d_defer),
         * in parallel with the game, instead of here on the game's thread */
        interp_kick_x = d.vram_x;
        interp_kick_y = disp_y[!b];
        interp_kick_w = d.width;
        interp_kick_h = d.height;
        job->cut = 0;
        if (g_3ds_isplit) {     /* PERF20: the place to split it at, the nearest to the middle */
            int best = -1;
            for (k = 0; k < cur->ncut; k++)
                if (cur->cut_n[k] < cur->n && (best < 0 || abs(2 * cur->cut_n[k] - cur->n) < abs(2 * cur->cut_n[best] - cur->n)))
                    best = k;
            if (best >= 0 && cur->n >= 4 * FR_CUT) {
                job->cut = cur->cut_n[best];
                memcpy(job->cut_state, cur->cut_state[best], sizeof job->cut_state);
                c3d_replay_split(interp_half);
            }
        }
        c3d_defer(interp_vk_replay);
#else
        int vk_o = vkr_enter(GPU_VK_SET);
        vkr_target(GPU_VK_SET + 1);
        vkr_upload(0, 0, 1024, 512, job->vram);
        gpu_replay_run(job, 0, 1024);
        vkr_kick(d.vram_x, disp_y[!b], d.width, d.height);
        vkr_target(vk_o);
#endif
        return 0;
    }
#endif
    return 1;
}

void gpu_interp_work(int part)
{
    static void (*const run[INTERP_WORKERS])(const InterpJob *, int32_t, int32_t) = {
        gpu_replay_run, gpu_replay_run2, gpu_replay_run3
    };
    run[part](job, job->band[part], job->band[part + 1]);
}

void gpu_interp_late(void)
{
    job_gen = 0;
}

/* counts everything that can change the picture shown (gpu_changes) */
static uint32_t changes;

uint32_t gpu_changes(void)
{
    return changes;
}

#ifdef GPU_VIEW2
/* the second view's GPU takes only the VRAM transfers of a list (copies, loads): the game's lists
 * when the second window keeps its picture (dma.c) still load what later pictures draw from */
int g_view2_uploads_only;
#endif

static inline __attribute__((always_inline)) void gp0_in(uint32_t w)
{
#ifdef GPU_ROUTED
    if (g_gpu_route) {
        view2_g_gp0_addr = g_gp0_addr;
        view2_gpu_write_gp0(w);
        if (g_gpu_route == 2)
            return;
    }
#endif
    changes++;
    switch (S.gp0_state) {
    case GP0_STATE_VRAM_WRITE:
        vram_write_word(w);
        return;
    case GP0_STATE_POLYLINE:
#ifdef GPU_VIEW2
        if (g_view2_uploads_only) {     /* the line's words, not drawn */
            if (S.pl_count == 0 && (w & 0xF000F000u) == 0x50005000u)
                S.gp0_state = GP0_STATE_COMMAND;
            else if (++S.pl_count >= (((S.pl_op >> 4) & 1) ? 2 : 1))
                S.pl_count = 0;
            return;
        }
#endif
        polyline_word(w);
        return;
    default:
        break;
    }

    if (S.cmd_count == 0)
        S.cmd_need = gp0_cmd_len(w >> 24);
    cmd_addr[S.cmd_count] = g_gp0_addr;
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
    if (g_gp0_pw) {                         /* PERF10: the worker's words (PERF19: the corners') */
        if (S.cmd_count == 0)
            cmd_pwm = gpu_pgxp_wmask[w >> 24];
        if (cmd_pwm >> S.cmd_count & 1u)
            memcpy(&cmd_pw[S.cmd_count], g_gp0_pw, sizeof(PgxpWord));
    }
#endif
    S.cmd[S.cmd_count++] = w;
    if (S.cmd_count < S.cmd_need)
        return;
    S.cmd_count = 0;
#ifdef GPU_VIEW2
    if (g_view2_uploads_only && (S.cmd[0] >> 29) != 4 && (S.cmd[0] >> 29) != 5) {
        uint32_t op = S.cmd[0] >> 24;
        if ((op >> 5) == 2 && (op & 0x08)) {    /* a polyline: its words follow */
            S.gp0_state = GP0_STATE_POLYLINE;
            S.pl_op = op;
            S.pl_count = 0;
        }
        return;
    }
#endif
#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND)
    u64 gp4_t0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
    gp0_execute(S.cmd);
    if (g_3ds_gpuprof) {
        u64 gp4_dt = svcGetSystemTick() - gp4_t0;
        g_3ds_t_exec += gp4_dt;
        g_3ds_n_exec++;
        if (g_3ds_walk_active) { g_3ds_t_exec_w += gp4_dt; g_3ds_n_walk++; }
    }
#else
    gp0_execute(S.cmd);
#endif
}

void gpu_write_gp0(uint32_t w)
{
    gp0_in(w);
}

#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* PERF8: a packet of the DMA list walk (dma.c), its cnt words from RAM at a0 on: word by word as
 * gpu_write_gp0 takes them, each with its RAM address (PGXP), without the two calls a word */
void gpu_write_gp0_packet(const uint8_t *ram, uint32_t a0, uint32_t cnt)
{
    for (uint32_t k = 0; k < cnt; k++) {
        uint32_t a = (a0 + k * 4) & 0x1FFFFC, w;
        memcpy(&w, ram + a, 4);
        g_gp0_addr = a;
        gp0_in(w);
    }
}

/* PERF17: a packet of the GPU worker's ring (3ds/gpuw.c), n words with their RAM addresses and
 * their PGXP words (pw_sz bytes apart): word by word as gpu_write_gp0 takes them, each with its
 * address and PGXP word set as the worker set them, without a call a word */
void gpu_write_gp0_run(const uint32_t *w, const uint32_t *a, const uint8_t *pw, size_t pw_sz, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) {
        g_gp0_addr = a[k];
        g_gp0_pw = pw + (size_t)k * pw_sz;
        gp0_in(w[k]);
    }
}
#endif

void gpu_dma_write(const uint32_t *src, int words)
{
    int i;
    for (i = 0; i < words; i++)
        gpu_write_gp0(src[i]);
}

uint32_t gpu_read_data(void)
{
#ifdef GPU_ROUTED
    if (g_gpu_route == 2)
        return view2_gpu_read_data();
    if (g_gpu_route)
        view2_gpu_read_data();
#endif
    if (S.rd_active) {
        uint32_t v = 0;
        int i;
        for (i = 0; i < 2; i++) {
            v |= (uint32_t)S.vram[((uint32_t)(S.rd_cy & 511) << 10) | (uint32_t)(S.rd_cx & 1023)]
                 << (16 * i);
            S.rd_cx++;
            if (S.rd_cx == S.rd_x + S.rd_w) {
                if (S.rd_cy + 1 == S.rd_y + S.rd_h) {
                    S.rd_active = 0;
                } else {
                    S.rd_cy++;
                    S.rd_cx = S.rd_x;
                }
            }
        }
        S.read_latch = v;
    }
    return S.read_latch;
}

void gpu_dma_read(uint32_t *dst, int words)
{
    int i;
    for (i = 0; i < words; i++)
        dst[i] = gpu_read_data();
}

/* ======================================================================= */
/* GP1                                                                      */
/* ======================================================================= */

static void reset_command_buffer(void)
{
    S.gp0_state = GP0_STATE_COMMAND;
    S.cmd_count = 0;
    S.cmd_need = 0;
    S.pl_count = 0;
    S.rd_active = 0;
    clut_invalidate();
}

static void soft_reset(void)
{
    reset_command_buffer();
    HD_CLEAR();
    S.irq = 0;
    S.display_off = 1;
    S.dma_dir = 0;
    S.disp_x = 0;
    S.disp_y = 0;
    S.h_start = 0x200;
    S.h_end = 0x200 + 256 * 10;
    S.v_start = 0x10;
    S.v_end = 0x10 + 240;
    S.disp_mode = 0;
    S.field = 0;

    S.tp_x = S.tp_y = 0;
    S.abr = S.tex_mode = 0;
    S.dither = S.dfe = 0;
    S.tex_disable = 0;
    S.flip_x = S.flip_y = 0;
    S.tww = S.twh = S.twx = S.twy = 0;
    recalc_texwin();
    S.clip_x0 = S.clip_y0 = S.clip_x1 = S.clip_y1 = 0;
    S.offs_x = S.offs_y = 0;
    S.mask_set = S.mask_check = 0;
}

void gpu_write_gp1(uint32_t v)
{
    ROUTE(gpu_write_gp1(v));
    changes++;
    uint32_t cmd = (v >> 24) & 0x3Fu;
    if (cmd <= 0x01)            /* resets */
        BAND_SYNC();

    switch (cmd) {
    case 0x00:
        soft_reset();
        break;
    case 0x01:
        reset_command_buffer();
        break;
    case 0x02:
        S.irq = 0;
        break;
    case 0x03:
        S.display_off = v & 1u;
        break;
    case 0x04:
        S.dma_dir = v & 3u;
        break;
    case 0x05:
        S.disp_x = v & 0x3FEu;  /* bit 0 is ignored by the hardware */
        S.disp_y = (v >> 10) & 0x1FFu;
        break;
    case 0x06:
        S.h_start = v & 0xFFFu;
        S.h_end = (v >> 12) & 0xFFFu;
        break;
    case 0x07:
        S.v_start = v & 0x3FFu;
        S.v_end = (v >> 10) & 0x3FFu;
        break;
    case 0x08:
        S.disp_mode = v & 0xFFu;
        if (!(S.disp_mode & 0x20u))
            S.field = 0;
        break;
    case 0x09:
        S.tex_disable_allow = v & 1u;
        break;
    default:
        if (cmd >= 0x10 && cmd <= 0x1F) {
            switch (v & 0xFu) {
            case 0x2:
                S.read_latch = S.tww | (S.twh << 5) | (S.twx << 10) | (S.twy << 15);
                break;
            case 0x3:
                S.read_latch = (uint32_t)S.clip_x0 | ((uint32_t)S.clip_y0 << 10);
                break;
            case 0x4:
                S.read_latch = (uint32_t)S.clip_x1 | ((uint32_t)S.clip_y1 << 10);
                break;
            case 0x5:
                S.read_latch = ((uint32_t)S.offs_x & 0x7FFu) | (((uint32_t)S.offs_y & 0x7FFu) << 11);
                break;
            case 0x7:
                S.read_latch = 2;
                break;
            case 0x8:
                S.read_latch = 0;
                break;
            default:
                break;  /* old latch value remains */
            }
        }
        break;
    }
}

uint32_t gpu_read_status(void)
{
    uint32_t s = 0;
#ifdef GPU_ROUTED
    if (g_gpu_route == 2)
        return view2_gpu_read_status();
#endif
    int interlaced = (S.disp_mode & 0x20u) != 0;

    s |= (S.tp_x / 64u) & 0xFu;
    s |= (S.tp_y >= 256u) ? (1u << 4) : 0u;
    s |= S.abr << 5;
    s |= S.tex_mode << 7;
    s |= S.dither << 9;
    s |= S.dfe << 10;
    if (S.mask_set)
        s |= 1u << 11;
    if (S.mask_check)
        s |= 1u << 12;
    if (!interlaced || !S.field)
        s |= 1u << 13;
    /* bit 14 ("reverse") always 0 */
    s |= S.tex_disable << 15;
    s |= ((S.disp_mode >> 6) & 1u) << 16;
    s |= (S.disp_mode & 3u) << 17;
    s |= (S.disp_mode & 0x3Cu) << 17;     /* bits 2..5 -> 19..22 */
    s |= S.display_off << 23;
    s |= S.irq << 24;
    switch (S.dma_dir) {
    case 1:
    case 2:
        s |= 1u << 25;
        break;
    case 3:
        if (S.rd_active)
            s |= 1u << 25;
        break;
    default:
        break;
    }
    s |= 1u << 26;
    if (S.rd_active)
        s |= 1u << 27;
    s |= 1u << 28;
    s |= S.dma_dir << 29;
    if (interlaced ? S.field : S.line_parity)
        s |= 1u << 31;
    return s;
}

/* ======================================================================= */
/* Timing                                                                   */
/* ======================================================================= */

void gpu_vblank(void)
{
    ROUTE(gpu_vblank());
#if VK_MAIN
    if (g_vk) {
        GpuDisplay d;
        gpu_get_display(&d);
        VK(vkr_vblank(d.enabled && !d.is_24bit, d.vram_x, d.vram_y, d.width, d.height));
    }
#endif
    hud_after = 0;
    anchor_gen++;
    if (S.disp_mode & 0x20u)
        S.field ^= 1u;
    else
        S.field = 0;
}

void gpu_set_line_parity(int odd)
{
    ROUTE(gpu_set_line_parity(odd));
    S.line_parity = odd ? 1u : 0u;
}

/* ======================================================================= */
/* Display                                                                  */
/* ======================================================================= */

void gpu_get_display(GpuDisplay *d)
{
    int div, nominal_w, w, h;
    int pal = (S.disp_mode >> 3) & 1;
    int interlaced = (S.disp_mode >> 5) & 1;
    int is480 = (S.disp_mode & 0x24u) == 0x24u;

    if (S.disp_mode & 0x40u) {
        div = 7;
        nominal_w = 368;
    } else {
        switch (S.disp_mode & 3u) {
        case 0: div = 10; nominal_w = 256; break;
        case 1: div = 8; nominal_w = 320; break;
        case 2: div = 5; nominal_w = 512; break;
        default: div = 4; nominal_w = 640; break;
        }
    }

    w = 0;
    if (S.h_end > S.h_start)
        w = ((int)(S.h_end - S.h_start) / div + 2) & ~3;
    if (w <= 0)
        w = nominal_w;
    if (w > VRAM_W)
        w = VRAM_W;

    if (S.v_end > S.v_start)
        h = (int)(S.v_end - S.v_start);
    else
        h = pal ? 288 : 240;
    if (is480)
        h *= 2;
    if (h > VRAM_H)
        h = VRAM_H;

    d->enabled = !S.display_off;
    d->vram_x = (int)S.disp_x;
    d->vram_y = (int)S.disp_y;
    d->width = w;
    d->height = h;
    d->is_24bit = (S.disp_mode >> 4) & 1;
    d->interlaced = interlaced;
    d->pal = pal;
    d->hres_mode = (int)(((S.disp_mode >> 6) & 1u) | ((S.disp_mode & 3u) << 1));
}

/* 15-bit VRAM colour -> 0xFFRRGGBB (5 bits widened to 8: v << 3 | v >> 2) */
static uint32_t rgb_lut[32768];
/* true colour: a channel's 8 bits (its 5 and the 3 below them) -> 0..255, as rgb_lut's (248: 31) */
static uint8_t tc_lut[256];

static void build_rgb_lut(void)
{
    uint32_t p;
    for (p = 0; p < 32768; p++) {
        uint32_t r = p & 31u, g = (p >> 5) & 31u, b = (p >> 10) & 31u;
        r = (r << 3) | (r >> 2);
        g = (g << 3) | (g >> 2);
        b = (b << 3) | (b >> 2);
        rgb_lut[p] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
    for (p = 0; p < 256; p++)
        tc_lut[p] = (uint8_t)(p >= 248u ? 255u : (p * 255u + 124u) / 248u);
}

static void convert_row(uint32_t *o, const uint16_t *row, const uint16_t *lo, int n)
{
    int x;
    for (x = 0; x < n; x++) {
        const uint32_t c = row[x] & 0x7FFFu, l = lo ? lo[x] : 0;
        if (!lo || (l & 0xFE00u) != TC_CHECK(c))
            o[x] = rgb_lut[c];
        else
            o[x] = 0xFF000000u | (uint32_t)tc_lut[(c & 31u) << 3 | (l & 7u)] << 16 |
                   (uint32_t)tc_lut[((c >> 5) & 31u) << 3 | ((l >> 3) & 7u)] << 8 |
                   tc_lut[((c >> 10) & 31u) << 3 | ((l >> 6) & 7u)];
    }
}


/* Seams of the picture at x0, y0 (w x h upscaled pixels): by the band workers if there are any */
static uint16_t *seam_snap;         /* the size of TH.buf */

static void seam_pass(int32_t x0, int32_t y0, int32_t w, int32_t h)
{
    if (!seam_snap && !(seam_snap = malloc(((size_t)1 << (2 * TH.sh - 1)) * sizeof *seam_snap)))
        return;
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
    if (atomic_load(&nbands)) {
        band_push_seam(1, TH.buf, TH.tag, TH.qpl, seam_snap, x0, y0, w, h);
        band_sync();
        band_push_seam(2, TH.buf, TH.tag, TH.qpl, seam_snap, x0, y0, w, h);
        band_sync();
        return;
    }
#endif
    seam_across(TH.buf, TH.tag, TH.qpl, seam_snap, x0, w, y0, y0 + h);
    seam_down(TH.buf, TH.tag, TH.qpl, seam_snap, x0, w, y0, y0 + h);
}

void gpu_render_display(uint32_t *out, int *w, int *h)
{
    GpuDisplay d;
    int x, y, n;

    BAND_SYNC();
    gpu_get_display(&d);
    n = (TH.buf && !d.is_24bit) ? TH.n : 1;    /* 24-bit (video) is shown at native size */
    *w = d.width * n;
    *h = d.height * n;

    if (!d.enabled) {
        for (y = 0; y < *w * *h; y++)
            out[y] = 0xFF000000u;
        return;
    }
#if VK_MAIN
    if (g_vk && !d.is_24bit) {      /* 24-bit video: from the native VRAM, below */
        VK(vkr_display(out, w, h, d.vram_x, d.vram_y, d.width, d.height));
        return;
    }
#endif

    if (!rgb_lut[0])
        build_rgb_lut();
    if (n > 1) {
        int W = 1024 * n, x0 = d.vram_x * n, n1 = *w < W - x0 ? *w : W - x0;   /* n1: before the wrap */
        if (g_pgxp && TH.tag && g_pgxp_cracks && n1 == *w)
            seam_pass(x0, d.vram_y * n, *w, *h);
        for (y = 0; y < *h; y++) {
            const uint32_t r = (uint32_t)((d.vram_y * n + y) % (512 * n)) << TH.sh;
            const uint16_t *row = &TH.buf[r], *lo = TH.lo ? &TH.lo[r] : NULL;
            uint32_t *o = out + (size_t)y * (size_t)*w;
            convert_row(o, row + x0, lo ? lo + x0 : NULL, n1);
            convert_row(o + n1, row, lo, *w - n1);
        }
        return;
    }

    for (y = 0; y < d.height; y++) {
        const uint16_t *row = &S.vram[(uint32_t)((d.vram_y + y) & 511) << 10];
        uint32_t *o = out + (size_t)y * (size_t)d.width;
        if (d.is_24bit) {
            uint32_t bx = (uint32_t)d.vram_x * 2u;
            for (x = 0; x < d.width; x++, bx += 3) {
                uint32_t c[3];
                int k;
                for (k = 0; k < 3; k++) {
                    uint32_t ba = (bx + (uint32_t)k) & 2047u;
                    c[k] = (row[ba >> 1] >> ((ba & 1u) * 8u)) & 0xFFu;
                }
                o[x] = 0xFF000000u | (c[0] << 16) | (c[1] << 8) | c[2];
            }
        } else {
            for (x = 0; x < d.width; x++)
                o[x] = rgb_lut[row[(d.vram_x + x) & 1023] & 0x7FFFu];
        }
    }
}

static void vram_note(void);
const uint16_t *gpu_vram(void)
{
#ifdef __3DS__
#if !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
    g_gpuw_wsrc = 4;   /* PERF3 diag: this drain is a VRAM read */
    gpuw_sync();   /* the worker may still be writing VRAM: read it once it has drained (the
                    * worker itself never calls this; its copies are guarded out above) */
    g_gpuw_wsrc = 0;
#endif
#endif
    vram_note();
    return S.vram;
}

#if defined(__3DS__) && !defined(GPU_REPLAY) && !defined(GPU_BAND) && !defined(GPU_VIEW2)
/* PERF11: VRAM's rectangle (x, y, w, h) to be read on the game's core (outfit.c's palette row,
 * each frame): with the GPU worker, the read waits only for the queued commands that may write
 * there (gpuw_vram_rect), and gpu_vram_note runs on the worker in turn */
const uint16_t *gpu_vram_rect(int x, int y, int w, int h)
{
    if (!gpuw_on() || gpuw_in_worker())
        return gpu_vram();
    return gpuw_vram_rect(x, y, w, h, S.vram);
}
void gpu_vram_note(void) { vram_note(); }   /* (on the worker, in turn: T_VNOTE) */
#endif

/* what a VRAM read does to the GPU's state (the display area synced, for Vulkan's CPU-off mode) */
static void vram_note(void)
{
#if VK_MAIN
    static uint32_t synced = ~0u;
    if (g_vk_cpu_off && synced != changes) {    /* the display area is read here (display_black): the GPU's */
        GpuDisplay d;
        gpu_get_display(&d);
        VK(vkr_sync(d.vram_x, d.vram_y, d.width, d.height, S.vram));
        vg_mark(d.vram_x, d.vram_y, d.width, d.height);
        synced = changes;
    }
#endif
}

/* ======================================================================= */
/* Init / state                                                             */
/* ======================================================================= */

void gpu_init(void)
{
    BAND_SYNC();
    changes++;
    if (!dither_lut_ready)
        build_dither_lut();
    memset(&S, 0, sizeof(S));
    vg_all = ++vg_gen;
    up3_reset(0);
    S.tex_disable_allow = 0;
    S.read_latch = 0;
    S.line_parity = 0;
    soft_reset();
    if (TH.buf)
        up_refresh();
}

void gpu_set_upscale(int n)
{
    uint32_t sh, x;
    BAND_SYNC();
#if !defined(GPU_REPLAY) && !defined(GPU_BAND)
    atomic_store(&nbands, 0);   /* gpu_set_threads again for the new size */
    th_gen++;
#endif
    changes++;
    HD_CLEAR();
    free(TH.buf);
    free(TH.tag);
    free(TH.qpl);
    free(TH.lo);
    free(seam_snap);
    TH.buf = NULL;
    TH.tag = NULL;
    TH.qpl = NULL;
    TH.lo = NULL;
    seam_snap = NULL;
#if VK_MAIN
    TH.n = g_vk;        /* Vulkan's scale, for the sprites' moves (sprite_coord) */
#endif
    if (n < 2)
        return;
    if (n > 4)
        n = 4;
    sh = n == 2 ? 11u : 12u;   /* power-of-two row stride: 2048 or 4096 halfwords */
    TH.buf = (uint16_t *)calloc((size_t)1 << (2 * sh - 1), sizeof(uint16_t));
    TH.dnear = g_depth_margin > 0.0 ? 1.0 + g_depth_margin : 0.0;
    TH.tag = g_pgxp_cracks || TH.dnear > 0.0 ? (uint16_t *)calloc((size_t)1 << (2 * sh - 1), sizeof(uint16_t)) : NULL;
    TH.qpl = g_pgxp_cracks || TH.dnear > 0.0 ? (double *)calloc(0x4000 * 6, sizeof(double)) : NULL;
    if (!TH.buf || ((g_pgxp_cracks || TH.dnear > 0.0) && (!TH.tag || !TH.qpl))) {
        free(TH.buf);
        free(TH.tag);
        free(TH.qpl);
        TH.buf = NULL;
        TH.tag = NULL;
        TH.qpl = NULL;
        return;
    }
    TH.lo = g_truecolor ? (uint16_t *)calloc((size_t)1 << (2 * sh - 1), sizeof(uint16_t)) : NULL;  /* none: 15 bits */
    TH.sh = sh;
    TH.xm = (1u << sh) - 1u;
    TH.ym = (1u << (sh - 1u)) - 1u;
    TH.n = n;
    for (x = 0; x < 4096; x++)
        TH.dcol[x] = (uint8_t)((x / (uint32_t)n) & 3u);
    up_refresh();
}

int gpu_upscale(void)
{
    return TH.buf ? TH.n : 1;
}

size_t gpu_state_size(void)
{
    return sizeof(S);
}

void gpu_save_state(void *dst)
{
    BAND_SYNC();
    memcpy(dst, &S, sizeof(S));
}

void gpu_load_state(const void *src)
{
    BAND_SYNC();
    changes++;
    if (!dither_lut_ready)
        build_dither_lut();
    memcpy(&S, src, sizeof(S));
    vg_all = ++vg_gen;
    up3_reset(1);
    HD_CLEAR();
    if (TH.buf)
        up_refresh();
}

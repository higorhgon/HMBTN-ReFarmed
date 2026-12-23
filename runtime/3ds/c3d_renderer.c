/* Nintendo 3DS Citro3D Hardware PS1 GPU Renderer for HMBTN-ReFarmed.
 *
 * Implements the vk_renderer.h interface so gpu.c feeds all GP0 commands,
 * PGXP floating-point vertices (prec), widescreen/sprite transforms (VkXform),
 * texture pack / portrait replacements (VkRep), and HD overlays (VkHdPiece)
 * directly to the PICA200 GPU.
 *
 * Key design choices for 3DS hardware:
 *  - Runs with g_vk >= 2 and g_vk_cpu_off = 1: gpu.c skips slow CPU polygon
 *    rasterization while keeping native 1MB VRAM updated for texture/CLUT reads.
 *  - Records PS1 primitives per display buffer (buf 0: y<240, buf 1: y>=240,
 *    buf 2: interp replay target) and executes them on PICA200 inside C3D_FrameBegin.
 *  - Uses a 48-slot LRU cache of 256x256 GPU_RGBA5551 Morton-tiled textures in
 *    linear FCRAM with per-page and per-CLUT-row dirty generation tracking.
 *  - Uses PICA200 hardware TEVSCALE_2 for exact PS1 0..2x color modulation,
 *    hardware alpha test for PS1 0x0000 transparency, hardware blending for all
 *    4 PS1 semi-transparency modes, and PGXP perspective-correct W in psx.v.pica.
 */
#include "c3d_renderer.h"
#include "second_screen_3ds.h"
#include "../psx.h"
#include "../gpu.h"
#include "psx_shbin.h"
#include "close_3ds.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int g_pgxp_persp, g_pgxp_cracks;
extern double g_depth_margin;
extern int g_truecolor;
extern unsigned g_texpack_gen;
extern int g_3ds_slotchk;         /* PERF4: hmbtn.ini [3ds] slotchk -- log the presented slot's checksum every frame */

int g_vk = 0;
int g_vk_cpu_off = 0;

/* ------------------------------------------------------------------ constants */
#define MAX_VERTS       24576   /* per display buffer slot (~672 KB each) */
#define MAX_BATCHES     4096    /* draw calls per buffer slot */
#define TEX_CACHE_SLOTS 64      /* preallocated at init: 64 * 128 KB = 8 MB linear FCRAM */
/* PERF5: the cache grows past the preallocated slots (one 128 KB texture at a time) when a frame
 * needs more textures than it holds -- the town draws 70-100 different texpage+CLUT pairs, and with
 * 64 slots every frame evicted textures it had just resolved (rebuilding 10-17 per frame, and
 * drawing earlier batches with a texture rewritten under them). It stops while linear memory is
 * short (TEX_LINEAR_RESERVE kept free) or at TEX_CACHE_MAX (New 3DS) / TEX_CACHE_MAX_OLD. */
#define TEX_CACHE_MAX     192
#define TEX_CACHE_MAX_OLD 96
#define TEX_LINEAR_RESERVE (6u * 1024u * 1024u)
#define TEX_RECENT_FRAMES 4         /* a slot used this recently is not evicted while the cache can grow */
#define REP_CACHE_SLOTS 24      /* texture pack / HD portrait cache */
#define NUM_SLOTS       3       /* 0: y<240, 1: y>=240, 2: interp target */

/* Vertex format matching psx.v.pica */
typedef struct {
    float x, y, z, w;
    float u, v;
    uint32_t color;             /* 0xAABBGGRR (GPU_UNSIGNED_BYTE x 4) */
} PsxVertex;

typedef struct {
    uint32_t first_vert;
    uint16_t vert_count;
    uint8_t  prim_type;         /* GPU_TRIANGLES */
    uint8_t  textured;          /* 0 = flat/gouraud, 1 = PS1 texpage, 2 = VkRep/HD */
    uint8_t  raw;               /* 1 = no color modulation */
    uint8_t  abe;               /* 1 = semi-transparent */
    uint8_t  abr;               /* 0..3 blend mode */
    uint8_t  tex_mode;          /* 0=4bpp, 1=8bpp, 2=15bpp */
    uint16_t tp_x, tp_y;        /* texpage origin in PS1 VRAM */
    uint16_t clut_x, clut_y;    /* CLUT origin in PS1 VRAM */
    int16_t  clip_x0, clip_y0, clip_x1, clip_y1; /* scissor in buffer-local coords */
    int16_t  rep_slot;          /* textured == 2: a rep handle (rep_handle) while recorded */
    int16_t  tslot;             /* in the copy presented: the texture cache slot (1) or rep cache slot (2) */
} DrawBatch;

typedef struct {
    PsxVertex *verts;
    uint32_t   nverts;
    DrawBatch  batches[MAX_BATCHES];
    float      uvbox[MAX_BATCHES][4];   /* PERF6: each batch's u0, u1, v0, v1, kept as recorded (tex_box_pieces) */
    uint32_t   nbatches;
    uint32_t   clear_color;     /* 0xRRGGBBAA */
    int        base_y;          /* 0 or 240 */
    bool       has_draw;
    bool       dirty_reset;     /* reset on next draw after being presented */
} CmdSlot;

/* GP0 drawing state per target (0 = main, 1 = interp) */
typedef struct {
    unsigned tp_x, tp_y, abr, tex_mode, flip_x, flip_y;
    int offx, offy;
    int e3x, e3y, e4x, e4y;
    int pl_gouraud, pl_abe, pl_count;
    uint32_t pl_words[2];
    float pl_x, pl_y;
    uint32_t pl_col;
    uint8_t mask_set;               /* PERF20b: E6h bit 0: what is written gets the mask bit */
} Gp0State;

/* PS1 Texpage + CLUT cache entry */
typedef struct {
    bool     allocated;
    bool     used;
    uint8_t  tex_mode;
    uint16_t tp_x, tp_y;
    uint16_t clut_x, clut_y;
    uint32_t page_gen;
    uint32_t clut_gen;
    uint32_t last_frame;
    uint64_t valid;             /* PERF5: converted 32x32 pieces, bit py * 8 + px */
    uint16_t clut_raw[256];     /* PERF5: the CLUT's VRAM words it was converted with (16 / 256) */
    C3D_Tex  tex;
} TexCacheEntry;

/* Replacement / HD Portrait texture cache entry */
typedef struct {
    bool     used;
    uint64_t key;
    unsigned gen;
    int      w, h;
    int      tex_w, tex_h;
    uint32_t last_frame;
    C3D_Tex  tex;
} RepCacheEntry;

/* ------------------------------------------------------------------ state */
static bool g_c3d_inited = false;
static C3D_RenderTarget *g_top_target = NULL;
static C3D_RenderTarget *g_bot_target = NULL;
static volatile int t3_held;
static volatile int t3_target;          /* PERF20: the top screen's third buffer (t3_*, below) */
static const void *t3_front;

static DVLB_s *g_dvlb = NULL;
static shaderProgram_s g_prog;
static int g_uloc_proj = -1;
static C3D_AttrInfo g_attr;
static C3D_BufInfo  g_buf;

static CmdSlot  g_slots[NUM_SLOTS];
static CmdSlot  g_half;                 /* PERF20: the in-between picture's second half, when the GPU worker records it (target 2) */
static bool     g_half_clear;           /* ... it began with a clear of the whole buffer */
static Gp0State g_st[3];
static __thread int g_cur_target = 0;   /* 0 = main, 1 = interp; per thread: the game's thread records 0, the presentation thread the replay's 1 */
static int      g_scale = 2;

/* Display info captured at vkr_vblank */
static int g_disp_shown = 0;
static int g_disp_x = 0, g_disp_y = 0, g_disp_w = 320, g_disp_h = 240;
static int g_present_slot = 0;      /* slot to draw on top screen */
static int g_interp_ready = 0;      /* 1 if interp slot 2 has a picture */
static int g_use_interp_slot = 0;

/* work the game's thread hands to the presentation thread (c3d_defer): it runs there after the
 * thread has drawn the frame it was given. NULL when none is pending. */
static void (*g_rt_deferred)(void);
static bool g_rt_on;               /* the presentation thread runs (rt_start) */
static LightEvent g_rt_replay;     /* PERF12: see c3d_replay_wait */

/* VRAM dirty generation tracking */
static uint32_t g_vram_page_gen[16][2];
static uint32_t g_vram_clut_gen[512][16];
static uint32_t g_vram_gen;
static u32 g_present_vblank;
static uint32_t g_frame_seq = 1;

static TexCacheEntry g_tex_cache[TEX_CACHE_MAX];
static int g_tex_nslots = 0;          /* slots in use (allocated textures): 0..g_tex_cap */
static int g_tex_cap = TEX_CACHE_MAX; /* TEX_CACHE_MAX_OLD on the Old 3DS */
/* PERF5 counters (the "texc" line of the frame report): misses, dirty re-uploads (of them, those
 * converting only the tile rows rewritten), slots grown, and evictions of a texture this frame
 * already uses */
unsigned g_c3d_tex_miss, g_c3d_tex_dirty, g_c3d_tex_part, g_c3d_tex_grow, g_c3d_tex_forced, g_c3d_tex_pieces;
static RepCacheEntry g_rep_cache[REP_CACHE_SLOTS];

/* Hash index over the tex cache: chains of used slots per bucket (slot + 1; 0 = empty/end), so a
 * lookup is a short chain walk instead of a scan of all 64 slots. Invariant: a chain holds exactly
 * the used slots of that key; every key change unlinks first (tex_hash_unlink), and every
 * invalidate-all clears the buckets. */
#define TEX_HASH_BUCKETS 128
static int16_t g_tex_bucket[TEX_HASH_BUCKETS];
static int16_t g_tex_next[TEX_CACHE_MAX];

/* HD overlay pieces queued for current frame */
#define MAX_HD_OVERLAY 16
static VkHdPiece g_hd_overlay[MAX_HD_OVERLAY];
static int       g_hd_overlay_n = 0;

/* the frame being shown (see Presentation below) */
typedef struct {
    PsxVertex *verts;               /* linear memory, for the GPU */
    uint32_t   nverts;
    DrawBatch  batches[MAX_BATCHES];
    uint32_t   nbatches;
} PresSlot;

typedef struct {
    int wide_3d, aspect_mode, smooth_filter, sync_draw, paused;
    C3D_BottomDrawFn bottom_cb;
    /* top screen */
    bool top_draw;                  /* a picture to draw (else only the clear) */
    uint32_t clear_color;
    int disp_x, disp_y, disp_w, disp_h, scale;
    /* the title screen's bottom picture */
    bool title_draw;
    /* HD overlay pieces: the quads and their rep cache slots */
    int hd_n;
    PsxVertex hd_q[MAX_HD_OVERLAY * 6];
    int hd_slot[MAX_HD_OVERLAY];
} PresFrame;

static PresSlot  g_pres_top, g_pres_title;
static PresFrame g_pres;

/* Stats */
static int g_stat_draws = 0;
static int g_stat_verts = 0;
int g_c3d_tex_rebuilds = 0;
uint64_t g_c3d_rec_ticks, g_c3d_tex_ticks, g_c3d_wait_ticks, g_c3d_top_ticks, g_c3d_bottom_ticks, g_c3d_interp_ticks;   /* frame report */

/* Dual-screen Title Screen extension (bottom screen grass + flowers + centered PRESS START / menu) */
int             g_3ds_title_ttl = 0;
static CmdSlot  g_title_bot_slot;
static bool     g_title_active  = false;
static uint32_t g_title_bot_seq = 0;
static int      g_title_dark_acc, g_title_dark;   /* the title's fade this frame, 0-255 dark (for the animals on the bottom) */

bool c3d_is_title_screen(void) { return g_title_active; }
bool c3d_title_shown(void);
volatile int g_c3d_top_black;           /* ui.c: the top screen black (the farm view's town map) */

/* The memory card screens (and the game's other full-screen menus) draw a scrolling wallpaper of
 * 24x24 tiles, tagged by g_menu_tile (tools/recomp.py). Outside a game the bottom screen shows the
 * same tiles, where the game puts them on its 320x240 screen, so it scrolls in step with the top. */
bool ui_in_game(void);                  /* ui.c */
/* PERF10: the bottom screen's state prepare_frame reads, as the game's core had it when it queued
 * the frame (c3d_present_frame_ex, from the GPU worker); -1: ask (the game's own core) */
static int g_pres_in_game = -1, g_pres_title_cfg = -1;
static s32 g_main_prio = 0x30;          /* the game's thread's priority (the presentation thread's is one above) */
int             g_c3d_menu_rect = 0;   /* gpu.c: the rectangle being recorded is a menu's wallpaper tile */
static bool     g_card_has[2];          /* the top's display buffer 0/1 holds the wallpaper (since it last started over) */
static int      g_card_n[2];            /* its tiles: a whole screen of them is the wallpaper (a HUD piece is not) */
static bool     g_card_active  = false; /* the frame shown: the top shows the wallpaper, so the bottom does too */
static int      g_card_buf     = -1;    /* the buffer whose tiles g_title_bot_slot holds this frame (-1: none yet) */
bool c3d_card_screen(void) { return g_card_active; }
static void card_route_rect(const PsxVertex v[4], uint8_t tex_kind, uint8_t raw, uint8_t abe, uint8_t abr,
                            uint8_t tex_mode, uint16_t tp_x, uint16_t tp_y,
                            uint16_t clut_x, uint16_t clut_y, int16_t rep_slot, int buf);
static void card_route_cover(const PsxVertex v[4], uint8_t abe, uint8_t abr, int buf);

static void slot_push_tri(CmdSlot *s, const PsxVertex v[3],
                          uint8_t textured, uint8_t raw, uint8_t abe, uint8_t abr,
                          uint8_t tex_mode, uint16_t tp_x, uint16_t tp_y,
                          uint16_t clut_x, uint16_t clut_y,
                          int16_t cx0, int16_t cy0, int16_t cx1, int16_t cy1,
                          int16_t rep_slot);

/* Route the original title artwork by its VRAM palette. Screen coordinates vary as
 * the logo and PRESS START slide in and out, and the credits occupy two quads. */
extern const int g_game_lang;     /* generated/modules.c: 1 = the Portuguese disc */
static bool title_route_quad(const PsxVertex v[4],
                             uint8_t tex_kind, uint8_t raw, uint8_t abe, uint8_t abr,
                             uint8_t tex_mode, uint16_t tp_x, uint16_t tp_y,
                             uint16_t clut_x, uint16_t clut_y, int16_t rep_slot) {
    bool meadow = tex_mode == 1 && clut_x == 320 && (clut_y == 508 || clut_y == 509);
    bool flowers = tex_mode == 0 && clut_y == 496 &&
                   (clut_x == 352 || clut_x == 368 || clut_x == 384);
    bool menu = tex_mode == 0 && clut_y == 497 && (clut_x == 368 || clut_x == 384);
    bool credits = tex_mode == 0 && clut_y == 497 && clut_x == 400;
    if (!meadow && !flowers && !menu && !credits) return false;

    /* Keep a single bottom-screen picture from the main pass. Hide routed quads
     * from the top during interpolation too. */
    if (g_cur_target == 0) {
        if (g_title_bot_seq != g_frame_seq) {
            g_title_bot_seq = g_frame_seq;
            g_title_bot_slot.nverts = 0;
            g_title_bot_slot.nbatches = 0;
            g_title_bot_slot.has_draw = false;
            g_title_dark_acc = 0;
        }

        float dy = 0.0f;
        if (flowers) {
            float y0 = v[0].y, y1 = v[0].y;
            for (int i = 1; i < 4; i++) {
                if (v[i].y < y0) y0 = v[i].y;
                if (v[i].y > y1) y1 = v[i].y;
            }
            dy = 232.0f - y0 - y1;
        } else if (menu) {
            dy = -45.0f;                /* the options (INICIAR 141-165, CONTINUAR 166-190): their block in the middle of the screen */
        }
        /* the credits keep their place on the PS1 screen (dy 0), now on the bottom screen */
        /* The Portuguese translation scrolls PRESSIONE START across the screen as a 160-wide
         * marquee (x 400 -> -240); on the bottom screen it slid past both edges, so hold it in
         * the middle, where the English PRESS START stands. */
        float dx = 0.0f;
        if (menu) {
            float x0 = v[0].x, x1 = v[0].x;
            for (int i = 1; i < 4; i++) {
                if (v[i].x < x0) x0 = v[i].x;
                if (v[i].x > x1) x1 = v[i].x;
            }
            float y0 = v[0].y;
            for (int i = 1; i < 4; i++) if (v[i].y < y0) y0 = v[i].y;
            if (x1 - x0 == 160.0f) { dx = 80.0f - x0; dy = -40.0f; }   /* PRESS START (148-172): in the middle of the screen */
            else {
                /* INICIAR / CONTINUAR (80-wide pictures, the words centred in them) and the hand (24 wide,
                 * bobbing): the words lined up on the left, as a list, and the hand clear of them, a bit
                 * apart (the game puts it where the English words begin, over CONTINUAR here) */
                dx = 4.0f;
                if (clut_x == 384) dx -= 9.0f;
                else if (g_game_lang == 1 && x1 - x0 == 80.0f && y0 < 155.0f) dx -= 11.0f;   /* (INICIAR: 11 in) */
            }
        }

        PsxVertex b[4];
        for (int i = 0; i < 4; i++) {
            b[i] = v[i];
            b[i].x += dx;
            b[i].y += dy;
        }
        PsxVertex t0[3] = { b[0], b[1], b[2] };
        PsxVertex t1[3] = { b[1], b[2], b[3] };
        slot_push_tri(&g_title_bot_slot, t0, tex_kind, raw, abe, abr, tex_mode, tp_x, tp_y,
                      clut_x, clut_y, 0, 0, 640, 240, rep_slot);
        slot_push_tri(&g_title_bot_slot, t1, tex_kind, raw, abe, abr, tex_mode, tp_x, tp_y,
                      clut_x, clut_y, 0, 0, 640, 240, rep_slot);
    }
    return !meadow;
}

static void card_route_rect(const PsxVertex v[4], uint8_t tex_kind, uint8_t raw, uint8_t abe, uint8_t abr,
                            uint8_t tex_mode, uint16_t tp_x, uint16_t tp_y,
                            uint16_t clut_x, uint16_t clut_y, int16_t rep_slot, int buf) {
    if (g_cur_target != 0) return;
    if (g_title_bot_seq != g_frame_seq) {
        g_title_bot_seq = g_frame_seq;
        g_title_bot_slot.nverts = 0;
        g_title_bot_slot.nbatches = 0;
        g_title_bot_slot.has_draw = false;
    }
    if (g_card_buf != buf) {                /* (a frame's tiles go to one buffer; a new one starts over) */
        g_card_buf = buf;
        g_title_bot_slot.nverts = 0;
        g_title_bot_slot.nbatches = 0;
    }
    if (++g_card_n[buf] >= 60) g_card_has[buf] = true;
    PsxVertex t0[3] = { v[0], v[1], v[2] };
    PsxVertex t1[3] = { v[1], v[2], v[3] };
    slot_push_tri(&g_title_bot_slot, t0, tex_kind, raw, abe, abr, tex_mode, tp_x, tp_y, clut_x, clut_y, 0, 0, 640, 240, rep_slot);
    slot_push_tri(&g_title_bot_slot, t1, tex_kind, raw, abe, abr, tex_mode, tp_x, tp_y, clut_x, clut_y, 0, 0, 640, 240, rep_slot);
}

/* What the game draws over the whole wallpaper after it (its fades to and from black, untextured
 * and translucent) goes on the bottom's copy too, so the bottom darkens with the top. */
static void card_route_cover(const PsxVertex v[4], uint8_t abe, uint8_t abr, int buf) {
    if (g_cur_target != 0 || g_title_bot_seq != g_frame_seq) return;
    if (g_3ds_title_ttl <= 0 && (!g_card_has[buf] || g_card_buf != buf)) return;   /* (the title's art: its fades too) */
    if (g_3ds_title_ttl > 0) {                      /* how dark it makes the picture */
        uint32_t c = v[0].color;
        int hi = (int)(c & 255); if ((int)(c >> 8 & 255) > hi) hi = (int)(c >> 8 & 255); if ((int)(c >> 16 & 255) > hi) hi = (int)(c >> 16 & 255);
        int d = !abe ? 255 - hi : abr == 2 ? hi : abr == 0 ? (255 - hi) / 2 : 0;
        g_title_dark_acc = 255 - (255 - g_title_dark_acc) * (255 - d) / 255;
    }
    PsxVertex q[4];
    for (int i = 0; i < 4; i++) {
        q[i] = v[i];
        q[i].x = v[i].x < 160.0f ? -64.0f : 384.0f;   /* (all of the bottom: the 5:3 wallpaper is wider) */
        q[i].y = v[i].y < 120.0f ? 0.0f : 240.0f;
        q[i].w = 1.0f;
    }
    PsxVertex t0[3] = { q[0], q[1], q[2] };
    PsxVertex t1[3] = { q[1], q[2], q[3] };
    slot_push_tri(&g_title_bot_slot, t0, 0, 0, abe, abr, 0, 0, 0, 0, 0, 0, 0, 640, 240, -1);
    slot_push_tri(&g_title_bot_slot, t1, 0, 0, abe, abr, 0, 0, 0, 0, 0, 0, 0, 640, 240, -1);
}

/* A display buffer that starts over no longer holds the wallpaper until its tiles come again */
static inline void card_buf_reset(const CmdSlot *s) {
    if (s == &g_slots[0]) g_card_has[0] = false, g_card_n[0] = 0;
    else if (s == &g_slots[1]) g_card_has[1] = false, g_card_n[1] = 0;
}

/* Morton LUT for 8x8 tile swizzling (x, y in 0..7 -> offset 0..63) */
static uint8_t g_morton_lut[8][8];

static void init_morton_lut(void) {
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            uint8_t m = ((x & 1) << 0) | ((y & 1) << 1) |
                        ((x & 2) << 1) | ((y & 2) << 2) |
                        ((x & 4) << 2) | ((y & 4) << 3);
            g_morton_lut[y][x] = m;
        }
    }
}

/* Write a pixel into a PICA200 Morton-tiled texture (stride = tex_w, power of 2).
 * Note: PICA200 tiled textures have row 0 at the bottom of the texture unless flipped;
 * we store row y directly at tiled row y and sample with v = y / (float)tex_h. */
static inline uint32_t morton_index(int x, int y, int tex_w) {
    int tx = x >> 3;
    int ty = y >> 3;
    int tiles_per_row = tex_w >> 3;
    return (uint32_t)((ty * tiles_per_row + tx) << 6) + g_morton_lut[y & 7][x & 7];
}

static inline uint16_t psx_to_rgba5551(uint16_t p) {
    if (p == 0) return 0;
    uint16_t r = p & 0x1Fu;
    uint16_t g = (p >> 5) & 0x1Fu;
    uint16_t b = (p >> 10) & 0x1Fu;
    return (uint16_t)((r << 11) | (g << 6) | (b << 1) | 1u);
}

static inline uint32_t psx_col_to_abgr(uint32_t c, uint8_t alpha) {
    /* PS1 color word is 0xBBGGRR; GPU_UNSIGNED_BYTE x4 expects R, G, B, A in memory (little-endian: 0xAABBGGRR) */
    return (c & 0x00FFFFFFu) | ((uint32_t)alpha << 24);
}

static inline int32_t sext11(uint32_t v) {
    return (int32_t)((v & 0x7FFu) ^ 0x400u) - 0x400;
}

static inline float moved_coord(float p, int off, float c, float d, float s) {
    return (rintf((c + d + (p + off - c) * s) * g_scale) - (1.0f / 256.0f)) / g_scale - off;
}

static int next_pow2(int v) {
    int p = 8;
    while (p < v && p < 1024) p <<= 1;
    return p;
}

/* ------------------------------------------------------------------ tex cache */
static inline uint32_t tex_hash(uint8_t mode, uint16_t tp_x, uint16_t tp_y, uint16_t clut_x, uint16_t clut_y) {
    uint32_t h = 2166136261u;
    h = (h ^ mode) * 16777619u;
    h = (h ^ tp_x) * 16777619u;
    h = (h ^ tp_y) * 16777619u;
    if (mode < 2) {                    /* 15bpp ignores the CLUT: keep it out of the key, as the scan did */
        h = (h ^ clut_x) * 16777619u;
        h = (h ^ clut_y) * 16777619u;
    }
    return h & (TEX_HASH_BUCKETS - 1);
}

static void tex_hash_unlink(int slot) {
    TexCacheEntry *e = &g_tex_cache[slot];
    int16_t *link = &g_tex_bucket[tex_hash(e->tex_mode, e->tp_x, e->tp_y, e->clut_x, e->clut_y)];
    while (*link) {
        if (*link - 1 == slot) { *link = g_tex_next[slot]; return; }
        link = &g_tex_next[*link - 1];
    }
}

/* PERF5: the 32x32 pieces of a 256x256 texture a batch samples, from its vertices' UVs (texel =
 * u * 256, (1 - v) * 256; one texel of margin for the bilinear filter's neighbour). A triangle's
 * texels lie within its vertices' UV box, so converting only these pieces gives the same picture. */
/* PERF6: a batch's UV box, kept by slot_push_tri as it records (the min/max steps a scan of the
 * batch's vertices would take, in the same order: the same box, NaNs included) */
static inline void uvbox_add(float b[4], const PsxVertex *v) {
    float u = v->u, w = v->v;
    if (u < b[0]) b[0] = u;
    if (u > b[1]) b[1] = u;
    if (w < b[2]) b[2] = w;
    if (w > b[3]) b[3] = w;
}
static inline void uvbox_start(float b[4], const PsxVertex *v) {
    b[0] = b[1] = v->u;
    b[2] = b[3] = v->v;
}

static uint64_t tex_box_pieces(float u0, float u1, float w0, float w1) {
    /* texel rows grow as v falls: rows (1 - w1) .. (1 - w0) */
    float fx0 = u0 * 256.0f - 1.0f, fx1 = u1 * 256.0f + 1.0f;
    float fy0 = (1.0f - w1) * 256.0f - 1.0f, fy1 = (1.0f - w0) * 256.0f + 1.0f;
    if (!(fx0 == fx0) || !(fy0 == fy0) || !(fx1 == fx1) || !(fy1 == fy1)) return ~0ull;   /* NaN: all */
    int x0 = fx0 < 0.0f ? 0 : fx0 > 255.0f ? 255 : (int)fx0;
    int x1 = fx1 < 0.0f ? 0 : fx1 > 255.0f ? 255 : (int)fx1;
    int y0 = fy0 < 0.0f ? 0 : fy0 > 255.0f ? 255 : (int)fy0;
    int y1 = fy1 < 0.0f ? 0 : fy1 > 255.0f ? 255 : (int)fy1;
    x0 >>= 5; x1 >>= 5; y0 >>= 5; y1 >>= 5;
    uint64_t row = 0;
    for (int px = x0; px <= x1; px++) row |= 1ull << px;
    uint64_t m = 0;
    for (int py = y0; py <= y1; py++) m |= row << (py * 8);
    return m;
}

/* PERF5: the CLUT row's VRAM words, for telling a rewrite of the same palette (the CLUT rows are
 * marked by any upload to them: palettes the game sends again, unchanged, every frame) from a new one */
static int clut_same(const TexCacheEntry *e) {
    int n = e->tex_mode == 0 ? 16 : 256;
    const uint16_t *crow = gpu_vram() + ((e->clut_y & 511) << 10);
    if (e->clut_x + n <= 1024) return !memcmp(e->clut_raw, crow + e->clut_x, (size_t)n * 2);
    for (int i = 0; i < n; i++) if (e->clut_raw[i] != crow[(e->clut_x + i) & 1023]) return 0;
    return 1;
}
static void clut_keep(TexCacheEntry *e) {
    if (e->tex_mode >= 2) return;
    int n = e->tex_mode == 0 ? 16 : 256;
    const uint16_t *crow = gpu_vram() + ((e->clut_y & 511) << 10);
    for (int i = 0; i < n; i++) e->clut_raw[i] = crow[(e->clut_x + i) & 1023];
}

/* The Portuguese title's PRESSIONE START (texpage 448,256, its row at v 185-209, the menu's palettes
 * of 497): each S of the translation's picture has a stray white texel at its top left, out of the
 * black outline (the row below the S's top is "0fbfffffb3" where its mirror at the bottom is
 * "00bfffffb3"). The texel is made the outline's black (index 0) as the texture is built, so the
 * letters are drawn as they should be, on the PS1's screen and the 3DS's alike. */
static void tex_fix_title_s(const TexCacheEntry *e, uint16_t *dst, uint16_t black) {
    if (e->tp_x != 448 || e->tp_y != 256 || e->clut_y != 497) return;
    const uint16_t *vram = gpu_vram();
    #define NIB(u, v) ((vram[((e->tp_y + (v)) & 511) * 1024 + ((e->tp_x + ((u) >> 2)) & 1023)] >> (((u) & 3) * 4)) & 15)
    for (int v = 186; v < 208; v++)
        for (int u = 89; u < 255; u++)
            if (NIB(u, v) == 15 && NIB(u - 1, v) == 0 && NIB(u + 1, v) == 11 && NIB(u, v - 1) == 0 && NIB(u, v + 1) == 0)
                dst[((((v >> 3) * 32) + (u >> 3)) << 6) | g_morton_lut[v & 7][u & 7]] = black;
    #undef NIB
}

/* convert the given 32x32 pieces of a texpage (+ CLUT) into the texture */
static void tex_convert(TexCacheEntry *e, uint64_t todo) {
    const uint8_t mode = e->tex_mode;
    const uint16_t tp_x = e->tp_x, tp_y = e->tp_y, clut_x = e->clut_x, clut_y = e->clut_y;
    const uint16_t *vram = gpu_vram();
    uint16_t *dst = (uint16_t *)e->tex.data;
    uint16_t pal[256];
    uint32_t pal2[256];
    if (mode == 0) {
        /* 4bpp: precompute 256-entry pair LUT -> 4x 32-bit writes per 8-pixel tile row */
        const uint16_t *crow = vram + ((clut_y & 511) << 10);
        for (int i = 0; i < 16; i++)
            pal[i] = psx_to_rgba5551(crow[(clut_x + i) & 1023]);
        for (int b = 0; b < 256; b++)
            pal2[b] = (uint32_t)pal[b & 0xF] | ((uint32_t)pal[b >> 4] << 16);
    } else if (mode == 1) {
        const uint16_t *crow = vram + ((clut_y & 511) << 10);
        for (int i = 0; i < 256; i++)
            pal[i] = psx_to_rgba5551(crow[(clut_x + i) & 1023]);
    }
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (int py = 0; py < 8; py++) {
        uint32_t prow = (uint32_t)(todo >> (py * 8)) & 0xFFu;
        if (!prow) continue;
        for (int ty = py * 4; ty < py * 4 + 4; ty++) {
            int y0 = ty << 3;
            uint32_t rlo = 0xFFFFFFFFu, rhi = 0;
            for (int tx = 0; tx < 32; tx++) {
                if (!(prow & (1u << (tx >> 2)))) continue;
                uint32_t toff = (uint32_t)(ty * 32 + tx) << 6;
                if (toff < rlo) rlo = toff;
                rhi = toff + 64;
                if (mode == 0) {
                    uint32_t *tile32 = (uint32_t *)(dst + toff);
                    int sx0 = (tp_x + (tx << 1)) & 1023;
                    int sx1 = (sx0 + 1) & 1023;
                    for (int ly = 0; ly < 8; ly++) {
                        const uint16_t *srow = vram + (((tp_y + y0 + ly) & 511) << 10);
                        uint16_t w0 = srow[sx0];
                        uint16_t w1 = srow[sx1];
                        const uint8_t *ml = g_morton_lut[ly];
                        tile32[ml[0] >> 1] = pal2[w0 & 0xFF];
                        tile32[ml[2] >> 1] = pal2[w0 >> 8];
                        tile32[ml[4] >> 1] = pal2[w1 & 0xFF];
                        tile32[ml[6] >> 1] = pal2[w1 >> 8];
                    }
                } else if (mode == 1) {
                    uint32_t *tile32 = (uint32_t *)(dst + toff);
                    int sx = (tp_x + (tx << 2)) & 1023;
                    for (int ly = 0; ly < 8; ly++) {
                        const uint16_t *srow = vram + (((tp_y + y0 + ly) & 511) << 10);
                        const uint8_t *ml = g_morton_lut[ly];
                        uint16_t w0 = srow[sx];
                        uint16_t w1 = srow[(sx + 1) & 1023];
                        uint16_t w2 = srow[(sx + 2) & 1023];
                        uint16_t w3 = srow[(sx + 3) & 1023];
                        tile32[ml[0] >> 1] = (uint32_t)pal[w0 & 0xFF] | ((uint32_t)pal[w0 >> 8] << 16);
                        tile32[ml[2] >> 1] = (uint32_t)pal[w1 & 0xFF] | ((uint32_t)pal[w1 >> 8] << 16);
                        tile32[ml[4] >> 1] = (uint32_t)pal[w2 & 0xFF] | ((uint32_t)pal[w2 >> 8] << 16);
                        tile32[ml[6] >> 1] = (uint32_t)pal[w3 & 0xFF] | ((uint32_t)pal[w3 >> 8] << 16);
                    }
                } else {
                    /* 15bpp direct */
                    uint16_t *tile = dst + toff;
                    int x0 = tx << 3;
                    for (int ly = 0; ly < 8; ly++) {
                        const uint16_t *srow = vram + (((tp_y + y0 + ly) & 511) << 10);
                        const uint8_t *ml = g_morton_lut[ly];
                        for (int lx = 0; lx < 8; lx++)
                            tile[ml[lx]] = psx_to_rgba5551(srow[(tp_x + x0 + lx) & 1023]);
                    }
                }
            }
            if (rlo < lo) lo = rlo;
            if (rhi > hi) hi = rhi;
        }
    }
    if (mode == 0 && hi > lo) tex_fix_title_s(e, dst, pal[0]);
    if (hi > lo) GSPGPU_FlushDataCache(dst + lo, (hi - lo) * 2u);
}

static int tex_cache_get(uint8_t mode, uint16_t tp_x, uint16_t tp_y, uint16_t clut_x, uint16_t clut_y,
                         uint64_t need) {
    int col = (tp_x >> 6) & 15;
    int row = (tp_y >= 256) ? 1 : 0;
    /* The newest upload across each region changes whenever it is written. */
    uint32_t pgen = 0, cgen = 0;
    int page_cols = 1 << (mode < 2 ? mode : 2);
    for (int i = 0; i < page_cols; i++) {
        uint32_t gen = g_vram_page_gen[(col + i) & 15][row];
        if (gen > pgen) pgen = gen;
    }
    /* The CLUT shares VRAM rows with other palettes and with texture uploads. */
    if (mode < 2) {
        const uint32_t *generations = g_vram_clut_gen[clut_y & 511];
        int end = (clut_x + (mode == 0 ? 15 : 255)) >> 6;
        for (int i = clut_x >> 6; i <= end; i++) {
            uint32_t gen = generations[i & 15];
            if (gen > cgen) cgen = gen;
        }
    }

    int slot = -1;
    for (int i = g_tex_bucket[tex_hash(mode, tp_x, tp_y, clut_x, clut_y)]; i; i = g_tex_next[i - 1]) {
        TexCacheEntry *e = &g_tex_cache[i - 1];
        if (e->used && e->tex_mode == mode && e->tp_x == tp_x && e->tp_y == tp_y &&
            (mode >= 2 || (e->clut_x == clut_x && e->clut_y == clut_y))) {
            slot = i - 1;
            break;
        }
    }
    TexCacheEntry *e;
    if (slot >= 0) {
        e = &g_tex_cache[slot];
        e->last_frame = g_frame_seq;
        if (e->page_gen != pgen || e->clut_gen != cgen) {
            /* Dirty. A new palette: every piece again. Else only the pieces with a VRAM row
             * written since (g_vram_clut_gen: the generation of each row per page column) -- the
             * others are the same in VRAM as when they were converted. */
            g_c3d_tex_dirty++;
            int clut_new = e->clut_gen != cgen && !clut_same(e);
            if (clut_new || e->page_gen == 0 || pgen < e->page_gen) {
                e->valid = 0;
                if (clut_new) clut_keep(e);
            } else if (pgen != e->page_gen) {
                for (int py = 0; py < 8; py++) {
                    if (!((e->valid >> (py * 8)) & 0xFFu)) continue;
                    int dirty = 0;
                    for (int ly = 0; ly < 32 && !dirty; ly++) {
                        const uint32_t *g = g_vram_clut_gen[(tp_y + (py << 5) + ly) & 511];
                        for (int i = 0; i < page_cols; i++)
                            if (g[(col + i) & 15] > e->page_gen) { dirty = 1; break; }
                    }
                    if (dirty) e->valid &= ~(0xFFull << (py * 8));
                }
                g_c3d_tex_part++;
            }
            e->page_gen = pgen;
            e->clut_gen = cgen;
        }
    } else {
        g_c3d_tex_miss++;
        /* the least recently used slot, never one this frame already resolved (an earlier batch
         * of this frame draws with it) */
        int lru = -1;
        uint32_t lru_frame = 0xFFFFFFFFu;
        for (int i = 0; i < g_tex_nslots; i++) {
            if (!g_tex_cache[i].used) {
                lru = i;
                lru_frame = 0;
                break;
            } else if (g_tex_cache[i].last_frame < lru_frame) {
                lru_frame = g_tex_cache[i].last_frame;
                lru = i;
            }
        }
        if ((lru < 0 || (g_tex_cache[lru].used && lru_frame + TEX_RECENT_FRAMES > g_frame_seq)) &&
            g_tex_nslots < g_tex_cap &&
            linearSpaceFree() > TEX_LINEAR_RESERVE + 256 * 256 * 2) {
            /* every slot was used in the last few frames (the scene's working set is bigger than
             * the cache, and the victim would come back right away): grow by one */
            TexCacheEntry *ne = &g_tex_cache[g_tex_nslots];
            memset(ne, 0, sizeof *ne);
            if (C3D_TexInit(&ne->tex, 256, 256, GPU_RGBA5551)) {
                C3D_TexSetFilter(&ne->tex, GPU_NEAREST, GPU_NEAREST);
                C3D_TexSetWrap(&ne->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
                ne->allocated = true;
                lru = g_tex_nslots++;
                lru_frame = 0;
                g_c3d_tex_grow++;
            }
        }
        if (lru < 0) return -1;
        if (lru_frame >= g_frame_seq) g_c3d_tex_forced++;   /* no room: as before, the LRU goes */
        slot = lru;
        e = &g_tex_cache[slot];
        if (!e->allocated) {
            if (!C3D_TexInit(&e->tex, 256, 256, GPU_RGBA5551))
                return -1;
            C3D_TexSetFilter(&e->tex, GPU_NEAREST, GPU_NEAREST);
            C3D_TexSetWrap(&e->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            e->allocated = true;
        }
        if (e->used) tex_hash_unlink(slot);   /* the victim's old key leaves the chain */
        e->used = true;
        e->tex_mode = mode;
        e->tp_x = tp_x;
        e->tp_y = tp_y;
        e->clut_x = clut_x;
        e->clut_y = clut_y;
        e->page_gen = pgen;
        e->clut_gen = cgen;
        e->last_frame = g_frame_seq;
        e->valid = 0;
        clut_keep(e);
        uint32_t b = tex_hash(mode, tp_x, tp_y, clut_x, clut_y);
        g_tex_next[slot] = g_tex_bucket[b];
        g_tex_bucket[b] = (int16_t)(slot + 1);
    }

    uint64_t todo = need & ~e->valid;
    if (todo) {
        u64 t_up = svcGetSystemTick();
        tex_convert(e, todo);
        e->valid |= todo;
        g_c3d_tex_rebuilds++;
        g_c3d_tex_pieces += (unsigned)__builtin_popcountll(todo);
        g_c3d_tex_ticks += svcGetSystemTick() - t_up;
    }
    return slot;
}

/* Replacement / HD portrait texture upload (RGBA8888 for full quality + smooth alpha) */
static int rep_cache_get(uint64_t key, int w, int h, const uint16_t *px, const uint8_t *a,
                         const uint16_t *pc, const uint32_t *c8) {
    if (!px || w <= 0 || h <= 0 || w > 512 || h > 512) return -1;
    int lru = 0;
    uint32_t lru_frame = 0xFFFFFFFFu;
    for (int i = 0; i < REP_CACHE_SLOTS; i++) {
        RepCacheEntry *e = &g_rep_cache[i];
        if (e->used && e->key == key && e->gen == g_texpack_gen && e->w == w && e->h == h) {
            e->last_frame = g_frame_seq;
            return i;
        }
        if (!e->used) {
            lru = i;
            lru_frame = 0;
        } else if (e->last_frame < lru_frame) {
            lru_frame = e->last_frame;
            lru = i;
        }
    }

    RepCacheEntry *e = &g_rep_cache[lru];
    int tw = next_pow2(w);
    int th = next_pow2(h);
    if (e->used) {
        if (e->tex_w != tw || e->tex_h != th) {
            C3D_TexDelete(&e->tex);
            e->used = false;
        }
    }
    if (!e->used) {
        if (!C3D_TexInit(&e->tex, tw, th, GPU_RGBA8))
            return -1;
        C3D_TexSetFilter(&e->tex, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&e->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        e->tex_w = tw;
        e->tex_h = th;
        e->used = true;
    }
    e->key = key;
    e->gen = g_texpack_gen;
    e->w = w;
    e->h = h;
    e->last_frame = g_frame_seq;

    uint32_t *dst = (uint32_t *)e->tex.data;
    memset(dst, 0, (size_t)tw * th * 4);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int idx = y * w + x;
            uint8_t r, g, b, al;
            if (a && pc) {
                al = a[idx];
                if (c8) {
                    uint32_t c = c8[idx];
                    r = c & 0xFF; g = (c >> 8) & 0xFF; b = (c >> 16) & 0xFF;
                } else {
                    uint16_t p = pc[idx];
                    r = (uint8_t)((p & 31) * 255 / 31);
                    g = (uint8_t)(((p >> 5) & 31) * 255 / 31);
                    b = (uint8_t)(((p >> 10) & 31) * 255 / 31);
                }
            } else {
                uint16_t p = px[idx];
                if (p == 0) { r = g = b = al = 0; }
                else {
                    al = 255;
                    if (c8) {
                        uint32_t c = c8[idx];
                        r = c & 0xFF; g = (c >> 8) & 0xFF; b = (c >> 16) & 0xFF;
                    } else {
                        r = (uint8_t)((p & 31) * 255 / 31);
                        g = (uint8_t)(((p >> 5) & 31) * 255 / 31);
                        b = (uint8_t)(((p >> 10) & 31) * 255 / 31);
                    }
                }
            }
            /* GPU_RGBA8 in memory is ABGR (A at low byte, R at high byte: R<<24 | G<<16 | B<<8 | A) */
            dst[morton_index(x, y, tw)] = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | al;
        }
    }
    GSPGPU_FlushDataCache(e->tex.data, (uint32_t)(tw * th * 4));
    return lru;
}

/* A texture pack / HD image a recorded primitive draws with. Recording only notes it (a handle);
 * the image is put into the rep cache when the frame is handed over to be shown (prepare_frame),
 * so the GPU, or the presentation thread, never sees a cache entry change under it. */
#define REP_HANDLES 128
typedef struct {
    bool used;
    uint64_t key;
    unsigned gen;
    int w, h;
    const uint16_t *px, *pc;
    const uint8_t *a;
    const uint32_t *c8;
    uint32_t last;
} RepHandle;
static RepHandle g_rep_handles[REP_HANDLES];
static uint32_t g_rep_handle_tick;
static LightLock g_rep_lock;   /* rep_handle runs on the game's thread and the presentation thread */

static int rep_handle(const VkRep *rep) {
    int lru = 0;
    uint32_t lru_last = 0xFFFFFFFFu;
    LightLock_Lock(&g_rep_lock);
    g_rep_handle_tick++;
    for (int i = 0; i < REP_HANDLES; i++) {
        RepHandle *h = &g_rep_handles[i];
        if (h->used && h->key == rep->key && h->gen == g_texpack_gen && h->w == rep->w && h->h == rep->h) {
            h->px = rep->px; h->a = rep->a; h->pc = rep->pc; h->c8 = rep->c8;
            h->last = g_rep_handle_tick;
            LightLock_Unlock(&g_rep_lock);
            return i;
        }
        if (!h->used) { lru = i; lru_last = 0; }
        else if (h->last < lru_last) { lru = i; lru_last = h->last; }
    }
    RepHandle *h = &g_rep_handles[lru];
    h->used = true;
    h->key = rep->key; h->gen = g_texpack_gen; h->w = rep->w; h->h = rep->h;
    h->px = rep->px; h->a = rep->a; h->pc = rep->pc; h->c8 = rep->c8;
    h->last = g_rep_handle_tick;
    LightLock_Unlock(&g_rep_lock);
    return lru;
}

static int rep_handle_slot(int handle) {
    if (handle < 0 || handle >= REP_HANDLES || !g_rep_handles[handle].used) return -1;
    const RepHandle *h = &g_rep_handles[handle];
    if (h->gen != g_texpack_gen) return -1;
    return rep_cache_get(h->key, h->w, h->h, h->px, h->a, h->pc, h->c8);
}

/* (PERF20b: the menu wallpaper's tile is not captured any more. Nothing drew it since the pages have
 * their own ground, and the frame it was first seen in, a new game's first text box, wrote it to the
 * SD card (menu_bg.bin) from the GPU worker: the picture stood still for 8 s on the console.) */

/* ------------------------------------------------------------------ slot recording */
static CmdSlot *active_slot_for_y(int y) {
    if (g_cur_target == 1) return &g_slots[2];
    if (g_cur_target == 2) return &g_half;
    return &g_slots[y >= 240 ? 1 : 0];
}

/* PERF6: the frame shown draws from the recorded slot's own vertices (pres_copy shares the buffer
 * instead of copying ~200 KB a frame on the game's core). A slot that starts over while the shown
 * frame still draws from its buffer moves to the buffer nobody uses: g_vbuf holds the three slots'
 * buffers, the shown frame's and one more, so one is always free. Only the slot the shown frame
 * shares can need it, so two threads never look for it at once; the shown frame's pointer changes
 * only in prepare_frame, while no slot records. */
#define NUM_VBUF (NUM_SLOTS + 2)
static PsxVertex *g_vbuf[NUM_VBUF];

static void slot_unshare(CmdSlot *s) {
    if (s->verts != g_pres_top.verts) return;
    for (int i = 0; i < NUM_VBUF; i++) {
        PsxVertex *b = g_vbuf[i];
        bool used = b == g_pres_top.verts;
        for (int j = 0; j < NUM_SLOTS && !used; j++) used = g_slots[j].verts == b;
        if (!used) { s->verts = b; return; }
    }
}

static void slot_clear(CmdSlot *s, uint32_t clear_rgba) {
    if (s == &g_half) g_half_clear = true;
    card_buf_reset(s);
    slot_unshare(s);
    s->nverts = 0;
    s->nbatches = 0;
    s->clear_color = clear_rgba;
    s->has_draw = true;
    s->dirty_reset = false;
}

static void slot_prepare(CmdSlot *s) {
    if (s->dirty_reset) {
        card_buf_reset(s);
        slot_unshare(s);
        s->nverts = 0;
        s->nbatches = 0;
        s->dirty_reset = false;
    }
    s->has_draw = true;
}

static void slot_push_tri(CmdSlot *s, const PsxVertex v[3],
                          uint8_t textured, uint8_t raw, uint8_t abe, uint8_t abr,
                          uint8_t tex_mode, uint16_t tp_x, uint16_t tp_y,
                          uint16_t clut_x, uint16_t clut_y,
                          int16_t cx0, int16_t cy0, int16_t cx1, int16_t cy1,
                          int16_t rep_slot) {
    if (!s->verts || s->nverts + 3 > MAX_VERTS) return;

    /* Try to merge into the previous batch if state matches */
    if (s->nbatches > 0) {
        DrawBatch *b = &s->batches[s->nbatches - 1];
        if (b->textured == textured && b->raw == raw && b->abe == abe &&
            (!abe || b->abr == abr) &&
            b->clip_x0 == cx0 && b->clip_y0 == cy0 && b->clip_x1 == cx1 && b->clip_y1 == cy1 &&
            (textured == 0 ||
             (textured == 1 && b->tex_mode == tex_mode && b->tp_x == tp_x && b->tp_y == tp_y &&
              (tex_mode >= 2 || (b->clut_x == clut_x && b->clut_y == clut_y))) ||
             (textured == 2 && b->rep_slot == rep_slot))) {
            memcpy(&s->verts[s->nverts], v, 3 * sizeof(PsxVertex));
            s->nverts += 3;
            b->vert_count += 3;
            float *bx = s->uvbox[s->nbatches - 1];
            uvbox_add(bx, &v[0]); uvbox_add(bx, &v[1]); uvbox_add(bx, &v[2]);
            return;
        }
    }

    if (s->nbatches >= MAX_BATCHES) return;
    DrawBatch *b = &s->batches[s->nbatches++];
    b->first_vert = s->nverts;
    b->vert_count = 3;
    b->prim_type  = GPU_TRIANGLES;
    b->textured   = textured;
    b->raw        = raw;
    b->abe        = abe;
    b->abr        = abr;
    b->tex_mode   = tex_mode;
    b->tp_x       = tp_x;
    b->tp_y       = tp_y;
    b->clut_x     = clut_x;
    b->clut_y     = clut_y;
    b->clip_x0    = cx0;
    b->clip_y0    = cy0;
    b->clip_x1    = cx1;
    b->clip_y1    = cy1;
    b->rep_slot   = rep_slot;
    memcpy(&s->verts[s->nverts], v, 3 * sizeof(PsxVertex));
    s->nverts += 3;
    float *bx = s->uvbox[s->nbatches - 1];
    uvbox_start(bx, &v[0]); uvbox_add(bx, &v[1]); uvbox_add(bx, &v[2]);
}

/* ------------------------------------------------------------------ GP0 decoding */
static void set_texpage(Gp0State *st, uint32_t v) {
    st->tp_x = (v & 0xFu) * 64u;
    st->tp_y = (v & 0x10u) ? 256u : 0u;
    st->abr  = (v >> 5) & 3u;
    st->tex_mode = (v >> 7) & 3u;
}

static void record_polygon(Gp0State *st, const uint32_t *p, const VkXform *xf, int edge,
                           const VkRep *rep, const float *prec) {
    (void)edge;
    uint32_t op = p[0] >> 24;
    int gouraud = (op >> 4) & 1;
    int quad    = (op >> 3) & 1;
    int tex     = (op >> 2) & 1;
    int abe     = (op >> 1) & 1;
    int raw     = op & 1;
    int nv      = quad ? 4 : 3;
    int idx     = 0;
    uint32_t clut = 0;

    PsxVertex v[4];
    float psx_u[4], psx_v[4];          /* written and read under tex only */
    float raw_x[4], raw_y[4];          /* the title quads' corners: only read with g_3ds_title_ttl */
    const float offx = (float)st->offx, offy = (float)st->offy;
    const int title = g_3ds_title_ttl > 0;

    for (int i = 0; i < nv; i++) {
        uint32_t col = (i == 0 || gouraud) ? p[idx++] : p[0];
        uint32_t xy  = p[idx++];
        float x = (float)sext11(xy);
        float y = (float)sext11(xy >> 16);
        if (title) {
            raw_x[i] = x + offx;
            raw_y[i] = y + offy;
        }
        float w = 1.0f;
        if (prec && prec[i * 3 + 2] > 0.0f) {
            x = prec[i * 3];
            y = prec[i * 3 + 1];
            w = prec[i * 3 + 2];
        } else if (xf) {
            x = moved_coord(x, st->offx, xf->cx, xf->dx, xf->sx);
            y = moved_coord(y, st->offy, xf->cy, xf->dy, xf->sy);
        }
        v[i].x = x + offx;
        v[i].y = y + offy;
        v[i].z = 0.0f;
        v[i].w = w;
        v[i].u = 0.0f;
        v[i].v = 0.0f;
        v[i].color = (tex && raw) ? 0xFFFFFFFFu : psx_col_to_abgr(col, 0xFF);
        if (tex) {
            uint32_t uv = p[idx++];
            psx_u[i] = (float)(uv & 0xFFu);
            psx_v[i] = (float)((uv >> 8) & 0xFFu);
            if (i == 0) clut = uv >> 16;
            else if (i == 1) set_texpage(st, uv >> 16);
        }
    }

    /* Perspective-correct only when all vertices have valid PGXP depth */
    bool persp = g_pgxp_persp != 0;
    for (int i = 0; i < nv; i++)
        if (v[i].w <= 0.0f) persp = false;
    if (!persp) {
        for (int i = 0; i < nv; i++) v[i].w = 1.0f;
    }

    int slot_y = (st->e3y >= 240) ? 240 : 0;
    CmdSlot *s = active_slot_for_y(slot_y);
    slot_prepare(s);

    int16_t cx0 = (int16_t)(st->e3x * g_scale);
    int16_t cy0 = (int16_t)(st->e3y - slot_y);
    int16_t cx1 = (int16_t)((st->e4x + 1) * g_scale);
    int16_t cy1 = (int16_t)(st->e4y - slot_y + 1);

    uint8_t tex_kind = 0;
    int16_t rep_slot = -1;
    if (tex) {
        if (rep && rep->px && rep->w > 0 && rep->h > 0 && rep->w <= 512 && rep->h <= 512)
            rep_slot = (int16_t)rep_handle(rep);
        if (rep_slot >= 0) {
            float tw = (float)next_pow2(rep->w), th = (float)next_pow2(rep->h);
            tex_kind = 2;
            for (int i = 0; i < nv; i++) {
                v[i].u = ((psx_u[i] - rep->u0) * rep->su) / tw;
                v[i].v = 1.0f - (((psx_v[i] - rep->v0) * rep->sv) / th);
            }
        } else {
            tex_kind = 1;
            for (int i = 0; i < nv; i++) {
                v[i].u = (psx_u[i] + 0.25f) / 256.0f;
                v[i].v = 1.0f - ((psx_v[i] + 0.25f) / 256.0f);
            }
        }
    }

    for (int i = 0; i < nv; i++)
        v[i].y -= (float)slot_y;
    if (quad && !tex && g_cur_target == 0 && (g_card_has[slot_y ? 1 : 0] || g_3ds_title_ttl > 0)) {   /* (a fade over the memory card's wallpaper, or the title's) */
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
        for (int i = 1; i < 4; i++) {
            x0 = fminf(x0, v[i].x); x1 = fmaxf(x1, v[i].x);
            y0 = fminf(y0, v[i].y); y1 = fmaxf(y1, v[i].y);
        }
        if (x0 <= 0.0f && y0 <= 0.0f && x1 >= 320.0f && y1 >= 224.0f)
            card_route_cover(v, (uint8_t)abe, (uint8_t)st->abr, slot_y ? 1 : 0);
    }

    uint16_t clut_x = (uint16_t)((clut & 0x3Fu) << 4);
    uint16_t clut_y = (uint16_t)((clut >> 6) & 0x1FFu);

    if (tex && quad && g_3ds_title_ttl > 0) {
        PsxVertex rv[4];
        for (int i = 0; i < 4; i++) {
            rv[i] = v[i];
            rv[i].x = raw_x[i];
            rv[i].y = raw_y[i] - (float)slot_y;
            rv[i].w = 1.0f;
        }
        if (title_route_quad(rv, tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                             (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y,
                             clut_x, clut_y, rep_slot)) {
            return;
        }
    }

    slot_push_tri(s, &v[0], tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                  (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y,
                  clut_x, clut_y, cx0, cy0, cx1, cy1, rep_slot);
    if (quad) {
        slot_push_tri(s, &v[1], tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                      (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y,
                      clut_x, clut_y, cx0, cy0, cx1, cy1, rep_slot);
    }
}

static void record_rect(Gp0State *st, const uint32_t *p, const VkXform *xf, int nxf, const VkRep *rep) {
    uint32_t op = p[0] >> 24;
    int tex = (op >> 2) & 1;
    int abe = (op >> 1) & 1;
    int raw = op & 1;
    int idx = 1;
    uint32_t xy = p[idx++];
    uint32_t u = 0, vv = 0, clut = 0;
    int32_t w, h;

    if (tex) {
        uint32_t uv = p[idx++];
        u = uv & 0xFFu;
        vv = (uv >> 8) & 0xFFu;
        clut = uv >> 16;
    }
    switch ((op >> 3) & 3u) {
        case 0: w = p[idx] & 0x3FFu; h = (p[idx] >> 16) & 0x1FFu; break;
        case 1: w = h = 1; break;
        case 2: w = h = 8; break;
        default: w = h = 16; break;
    }
    if (!w || !h || nxf < 0) return;

    int slot_y = (st->e3y >= 240) ? 240 : 0;
    CmdSlot *s = active_slot_for_y(slot_y);
    slot_prepare(s);

    uint8_t tex_kind = 0;
    int16_t rep_slot = -1;
    float ua = 0, ub = 0, va = 0, vb = 0;
    if (!tex && w >= 256 && g_cur_target == 0 && (g_card_has[slot_y ? 1 : 0] || g_3ds_title_ttl > 0)) {   /* (a fade over the memory card's wallpaper, or the title's) */
        float rx0 = (float)sext11(xy) + (float)st->offx, ry0 = (float)sext11(xy >> 16) + (float)st->offy - (float)slot_y;
        uint32_t c = psx_col_to_abgr(p[0], 0xFF);
        if (rx0 <= 0.0f && ry0 <= 0.0f && rx0 + w >= 320.0f && ry0 + h >= 224.0f) {
            PsxVertex q[4] = {
                { rx0, ry0, 0, 1, 0, 0, c }, { rx0 + w, ry0, 0, 1, 0, 0, c },
                { rx0, ry0 + h, 0, 1, 0, 0, c }, { rx0 + w, ry0 + h, 0, 1, 0, 0, c },
            };
            card_route_cover(q, (uint8_t)abe, (uint8_t)st->abr, slot_y ? 1 : 0);
        }
    }
    if (tex) {
        if (rep && rep->px && rep->w > 0 && rep->h > 0 && rep->w <= 512 && rep->h <= 512)
            rep_slot = (int16_t)rep_handle(rep);
        if (rep_slot >= 0) {
            float tw = (float)next_pow2(rep->w), th = (float)next_pow2(rep->h);
            tex_kind = 2;
            ua = (((float)u - rep->u0) * rep->su) / tw;
            ub = (((float)(u + w) - rep->u0) * rep->su) / tw;
            va = 1.0f - ((((float)vv - rep->v0) * rep->sv) / th);
            vb = 1.0f - ((((float)(vv + h) - rep->v0) * rep->sv) / th);
        } else {
            tex_kind = 1;
            float u0 = st->flip_x ? (float)(u + 1) : (float)u;
            float u1 = st->flip_x ? (float)(u + 1 - w) : (float)(u + w);
            float v0 = st->flip_y ? (float)(vv + 1) : (float)vv;
            float v1 = st->flip_y ? (float)(vv + 1 - h) : (float)(vv + h);
            ua = u0 / 256.0f; ub = u1 / 256.0f;
            va = 1.0f - (v0 / 256.0f); vb = 1.0f - (v1 / 256.0f);
        }
    }

    uint32_t col = (tex && raw) ? 0xFFFFFFFFu : psx_col_to_abgr(p[0], 0xFF);
    uint16_t clut_x = (uint16_t)((clut & 0x3Fu) << 4);
    uint16_t clut_y = (uint16_t)((clut >> 6) & 0x1FFu);

    int count = nxf > 0 ? nxf : 1;
    /* (in 4:3 nothing tags the tiles: the memory card wallpaper's 24x24 tile, by its texture page) */
    int card_tile = g_cur_target == 0 && (g_c3d_menu_rect ||
                    (tex && w == 24 && h == 24 && st->tp_x == 832 && st->tp_y == 0 && st->tex_mode == 0));
    if (tex && (g_3ds_title_ttl > 0 || card_tile)) {
        float rx0 = (float)sext11(xy) + (float)st->offx;
        float ry0 = (float)sext11(xy >> 16) + (float)st->offy - (float)slot_y;
        float rx1 = rx0 + (float)w, ry1 = ry0 + (float)h;
        PsxVertex rv[4] = {
            { rx0, ry0, 0.0f, 1.0f, ua, va, col },
            { rx1, ry0, 0.0f, 1.0f, ub, va, col },
            { rx0, ry1, 0.0f, 1.0f, ua, vb, col },
            { rx1, ry1, 0.0f, 1.0f, ub, vb, col },
        };
        if (g_3ds_title_ttl <= 0)                   /* (a menu's wallpaper tile: drawn on top as well) */
            card_route_rect(rv, tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                            (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y, clut_x, clut_y, rep_slot,
                            slot_y ? 1 : 0);
        else if (title_route_quad(rv, tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                                  (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y,
                                  clut_x, clut_y, rep_slot)) {
            return;
        }
    }
    for (int k = 0; k < count; k++) {
        float x0 = (float)sext11(xy), y0 = (float)sext11(xy >> 16);
        float x1 = x0 + (float)w, y1 = y0 + (float)h;
        int16_t cx0 = (int16_t)(st->e3x * g_scale);
        int16_t cy0 = (int16_t)(st->e3y - slot_y);
        int16_t cx1 = (int16_t)((st->e4x + 1) * g_scale);
        int16_t cy1 = (int16_t)(st->e4y - slot_y + 1);

        if (nxf > 0) {
            const VkXform *f = &xf[k];
            x0 = moved_coord((float)(f->x - st->offx), st->offx, f->cx, f->dx, f->sx);
            x1 = moved_coord((float)(f->x - st->offx + w), st->offx, f->cx, f->dx, f->sx);
            y0 = moved_coord((float)(f->y - st->offy), st->offy, f->cy, f->dy, f->sy);
            y1 = moved_coord((float)(f->y - st->offy + h), st->offy, f->cy, f->dy, f->sy);
            if (f->clip1 > f->clip0) {
                int c0 = f->clip0;
                int c1 = f->clip1;
                if (c0 > cx0) cx0 = (int16_t)c0;
                if (c1 < cx1) cx1 = (int16_t)c1;
                if (cx1 <= cx0) continue;
            }
        }
        x0 += (float)st->offx; x1 += (float)st->offx;
        y0 += (float)st->offy - (float)slot_y;
        y1 += (float)st->offy - (float)slot_y;

        if (x1 <= 0.0f || x0 >= 1024.0f || y1 <= -240.0f || y0 >= 512.0f) continue;

        PsxVertex v0 = { x0, y0, 0.0f, 1.0f, ua, va, col };
        PsxVertex v1 = { x1, y0, 0.0f, 1.0f, ub, va, col };
        PsxVertex v2 = { x0, y1, 0.0f, 1.0f, ua, vb, col };
        PsxVertex v3 = { x1, y1, 0.0f, 1.0f, ub, vb, col };
        PsxVertex t0[3] = { v0, v1, v2 };
        PsxVertex t1[3] = { v1, v2, v3 };
        slot_push_tri(s, t0, tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                      (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y,
                      clut_x, clut_y, cx0, cy0, cx1, cy1, rep_slot);
        slot_push_tri(s, t1, tex_kind, (uint8_t)(tex && raw), (uint8_t)abe, (uint8_t)st->abr,
                      (uint8_t)st->tex_mode, (uint16_t)st->tp_x, (uint16_t)st->tp_y,
                      clut_x, clut_y, cx0, cy0, cx1, cy1, rep_slot);
    }
}

static void record_line(Gp0State *st, float x0, float y0, uint32_t c0, float x1, float y1, uint32_t c1,
                        int abe, const VkXform *xf) {
    /* The PS1 draws a line through the centres of the pixels at its ends, both ends included: the
     * line at x = 10 fills column 10, [10, 11). Drawn about x itself, as before, it straddled
     * columns 9 and 10 and stopped half a pixel short, which split the window borders' edges
     * into a thin second line once scaled to the screen. */
    x0 += 0.5f; y0 += 0.5f; x1 += 0.5f; y1 += 0.5f;
    if (xf) {
        x0 = moved_coord(x0, st->offx, xf->cx, xf->dx, xf->sx);
        x1 = moved_coord(x1, st->offx, xf->cx, xf->dx, xf->sx);
    }
    int slot_y = (st->e3y >= 240) ? 240 : 0;
    CmdSlot *s = active_slot_for_y(slot_y);
    slot_prepare(s);

    x0 += (float)st->offx; x1 += (float)st->offx;
    y0 += (float)st->offy - (float)slot_y;
    y1 += (float)st->offy - (float)slot_y;

    /* Expand 1px line into a thin quad (2 triangles) */
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    float nx = (len > 0.001f) ? (-dy / len * 0.5f) : 0.0f;
    float ny = (len > 0.001f) ? ( dx / len * 0.5f) : 0.5f;
    /* stretch half a pixel past each end, so the end pixels are covered whole (a single point
     * becomes a 1x1 square) */
    float ex = (len > 0.001f) ? (dx / len * 0.5f) : 0.5f;
    float ey = (len > 0.001f) ? (dy / len * 0.5f) : 0.0f;
    x0 -= ex; y0 -= ey; x1 += ex; y1 += ey;

    uint32_t col0 = psx_col_to_abgr(c0, 0xFF);
    uint32_t col1 = psx_col_to_abgr(c1, 0xFF);
    PsxVertex v0 = { x0 - nx, y0 - ny, 0.0f, 1.0f, 0, 0, col0 };
    PsxVertex v1 = { x0 + nx, y0 + ny, 0.0f, 1.0f, 0, 0, col0 };
    PsxVertex v2 = { x1 - nx, y1 - ny, 0.0f, 1.0f, 0, 0, col1 };
    PsxVertex v3 = { x1 + nx, y1 + ny, 0.0f, 1.0f, 0, 0, col1 };
    int16_t cx0 = (int16_t)(st->e3x * g_scale), cy0 = (int16_t)(st->e3y - slot_y);
    int16_t cx1 = (int16_t)((st->e4x + 1) * g_scale), cy1 = (int16_t)(st->e4y - slot_y + 1);
    PsxVertex t0[3] = { v0, v1, v2 };
    PsxVertex t1[3] = { v1, v2, v3 };
    slot_push_tri(s, t0, 0, 0, (uint8_t)abe, (uint8_t)st->abr, 0, 0, 0, 0, 0, cx0, cy0, cx1, cy1, -1);
    slot_push_tri(s, t1, 0, 0, (uint8_t)abe, (uint8_t)st->abr, 0, 0, 0, 0, 0, cx0, cy0, cx1, cy1, -1);
}

static void record_fill(const uint32_t *p) {
    int x = p[1] & 0x3F0u;
    int y = (p[1] >> 16) & 0x1FFu;
    int w = ((p[2] & 0x3FFu) + 0xFu) & ~0xFu;
    int h = (p[2] >> 16) & 0x1FFu;
    if (!w || !h) return;

    uint8_t r = p[0] & 0xFFu;
    uint8_t g = (p[0] >> 8) & 0xFFu;
    uint8_t b = (p[0] >> 16) & 0xFFu;
    uint32_t clear_rgba = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | 0xFFu;

    /* Full-buffer clear resets the command list for that display buffer */
    if (x == 0 && w >= 256 && h >= 200) {
        int slot_y = (y >= 240) ? 240 : 0;
        CmdSlot *s = active_slot_for_y(slot_y);
        slot_clear(s, clear_rgba);
        return;
    }

    /* Partial fill inside a display buffer -> emit a solid quad */
    if (x < 640) {
        int slot_y = (y >= 240) ? 240 : 0;
        CmdSlot *s = active_slot_for_y(slot_y);
        slot_prepare(s);
        float x0 = (float)x, y0 = (float)(y - slot_y);
        float x1 = x0 + (float)w, y1 = y0 + (float)h;
        uint32_t col = psx_col_to_abgr(p[0], 0xFF);
        PsxVertex v0 = { x0, y0, 0.0f, 1.0f, 0, 0, col };
        PsxVertex v1 = { x1, y0, 0.0f, 1.0f, 0, 0, col };
        PsxVertex v2 = { x0, y1, 0.0f, 1.0f, 0, 0, col };
        PsxVertex v3 = { x1, y1, 0.0f, 1.0f, 0, 0, col };
        PsxVertex t0[3] = { v0, v1, v2 };
        PsxVertex t1[3] = { v1, v2, v3 };
        slot_push_tri(s, t0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, (int16_t)(640 * g_scale), 240, -1);
        slot_push_tri(s, t1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, (int16_t)(640 * g_scale), 240, -1);
    }
}

static void record_env(Gp0State *st, uint32_t w) {
    switch (w >> 24) {
        case 0xE1:
            set_texpage(st, w);
            st->flip_x = (w >> 12) & 1u;
            st->flip_y = (w >> 13) & 1u;
            break;
        case 0xE3:
            st->e3x = (int)(w & 0x3FFu);
            st->e3y = (int)((w >> 10) & 0x1FFu);
            break;
        case 0xE4:
            st->e4x = (int)(w & 0x3FFu);
            st->e4y = (int)((w >> 10) & 0x1FFu);
            break;
        case 0xE5:
            st->offx = sext11(w);
            st->offy = sext11(w >> 11);
            break;
        case 0xE6:
            st->mask_set = w & 1u;
            break;
        default:
            break;
    }
}

/* ------------------------------------------------------------------ vkr_* hooks */
int vkr_init(int scale, int ssaa) {
    (void)ssaa;
    if (!g_c3d_inited) {
        if (!c3d_gpu_init()) return 0;
    }
    g_scale = (scale >= 2) ? scale : 2;
    if (g_scale > 2) g_scale = 2;
    g_vk = g_scale;
    g_vk_cpu_off = 1;
    LOGI("c3d: Citro3D PS1 GPU renderer initialized at %dx (CPU raster off)", g_vk);
    return 1;
}

extern unsigned g_c3d_vcopy_n;
static void vkr_gp0_rec(const uint32_t *p, const VkXform *xf, int nxf, int edge, const VkRep *rep,
                        const float *prec);
/* The frame report's rec= counter is measured with two svcGetSystemTick per GP0 command; on its
 * own that costs ~0.5 ms/frame of core 0 (the kernel call traps), so it is opt-in: put
 * recprof=1 in hmbtn.ini to measure recording again. */
int g_c3d_recprof = 0;

void vkr_gp0(const uint32_t *p, const VkXform *xf, int nxf, int edge, const VkRep *rep,
             const float *prec, const int32_t *under) {
    (void)under;
    if (!g_c3d_inited || !p) return;
    if (g_c3d_recprof) {
        u64 t0 = svcGetSystemTick();
        vkr_gp0_rec(p, xf, nxf, edge, rep, prec);
        g_c3d_rec_ticks += svcGetSystemTick() - t0;
        return;
    }
    vkr_gp0_rec(p, xf, nxf, edge, rep, prec);
}
static void vram_rows_written(int x, int y, int w, int h, int first_page);
static void vkr_gp0_rec(const uint32_t *p, const VkXform *xf, int nxf, int edge, const VkRep *rep,
                        const float *prec) {
    Gp0State *st = &g_st[g_cur_target];
    uint32_t op = p[0] >> 24;

    switch (op >> 5) {
        case 0:
            if (op == 0x02) {
                record_fill(p);
                if (g_cur_target == 0)      /* PERF5: its VRAM rows, for the texture pieces */
                    vram_rows_written((int)(p[1] & 0x3F0u), (int)((p[1] >> 16) & 0x1FFu),
                                      (int)(((p[2] & 0x3FFu) + 15) & ~15u), (int)((p[2] >> 16) & 0x1FFu), 10);
            }
            break;
        case 4:                             /* VRAM to VRAM copy: PERF5, its rows (as the fill's) */
            /* (two pixels onto themselves: the game only waits for the GPU with it, every frame) */
            if (g_cur_target == 0 && ((p[1] ^ p[2]) & 0x01FF03FFu || st->mask_set)) {
                int w = (int)(p[3] & 0x3FFu), h = (int)((p[3] >> 16) & 0x1FFu);
                vram_rows_written((int)(p[2] & 0x3FFu), (int)((p[2] >> 16) & 0x1FFu), w ? w : 1024, h ? h : 512, 0);
                g_c3d_vcopy_n++;
            }
            break;
        case 1:
            record_polygon(st, p, nxf ? xf : NULL, edge, rep, prec);
            break;
        case 2: {
            int abe = (op >> 1) & 1;
            float x0 = (float)sext11(p[1]), y0 = (float)sext11(p[1] >> 16);
            uint32_t c0 = p[0] & 0xFFFFFFu;
            float x1, y1; uint32_t c1;
            if (op & 0x10) {
                c1 = p[2] & 0xFFFFFFu;
                x1 = (float)sext11(p[3]); y1 = (float)sext11(p[3] >> 16);
            } else {
                c1 = c0;
                x1 = (float)sext11(p[2]); y1 = (float)sext11(p[2] >> 16);
            }
            record_line(st, x0, y0, c0, x1, y1, c1, abe, nxf ? xf : NULL);
            if (op & 0x08) {
                st->pl_gouraud = (op >> 4) & 1;
                st->pl_abe = abe;
                st->pl_count = 0;
                st->pl_x = x1; st->pl_y = y1; st->pl_col = c1;
            }
            break;
        }
        case 3:
            record_rect(st, p, xf, nxf, rep);
            break;
        case 7:
            record_env(st, p[0]);
            break;
        default:
            break;
    }
}

void vkr_polyline(uint32_t w) {
    if (!g_c3d_inited) return;
    Gp0State *st = &g_st[g_cur_target];
    if (st->pl_count == 0 && (w & 0xF000F000u) == 0x50005000u) return;
    st->pl_words[st->pl_count++] = w;
    if (st->pl_count < (st->pl_gouraud ? 2 : 1)) return;
    st->pl_count = 0;
    uint32_t c1 = st->pl_gouraud ? (st->pl_words[0] & 0xFFFFFFu) : st->pl_col;
    uint32_t xy = st->pl_gouraud ? st->pl_words[1] : st->pl_words[0];
    float x1 = (float)sext11(xy), y1 = (float)sext11(xy >> 16);
    record_line(st, st->pl_x, st->pl_y, st->pl_col, x1, y1, c1, st->pl_abe, NULL);
    st->pl_x = x1; st->pl_y = y1; st->pl_col = c1;
}

/* PERF5: a fill or a VRAM copy wrote these rows: the texture cache converts only the 32x32 pieces
 * whose rows were written since (tex_cache_get), so the rows a fill or a copy wrote are noted as
 * an upload's are.
 * PERF20b: and the pages' generation too, from the page column first_page on. Until now a copy alone
 * made no texture convert again, and the game moves its water with nothing else: each frame it copies
 * the river's, the waterfall's and the sea's image onto itself a few rows on. They stood still on the
 * 3DS from the port's first build. (A fill: only right of the frame buffers, x >= 640, where the
 * textures are; the game clears the others each frame and nothing is drawn with them.) */
unsigned g_c3d_vcopy_n;                 /* (log, vcp=: copies inside VRAM) */
static void vram_rows_written(int x, int y, int w, int h, int first_page) {
    if (w <= 0 || h <= 0) return;
    int x0 = x & 1023, y0 = y & 511;
    int columns = ((x0 & 63) + w + 63) / 64;
    if (columns > 16) columns = 16;
    if (++g_vram_gen == 0) {
        memset(g_vram_page_gen, 0, sizeof g_vram_page_gen);
        memset(g_vram_clut_gen, 0, sizeof g_vram_clut_gen);
        for (int i = 0; i < g_tex_nslots; i++) g_tex_cache[i].used = false;
        memset(g_tex_bucket, 0, sizeof g_tex_bucket);
        g_vram_gen = 1;
    }
    for (int col = 0; col < columns; col++) {
        int c = ((x0 >> 6) + col) & 15;
        if (c >= first_page) {
            g_vram_page_gen[c][y0 >= 256] = g_vram_gen;
            if ((y0 & 255) + h > 256) g_vram_page_gen[c][y0 < 256] = g_vram_gen;
        }
        for (int i = 0; i < h && i < 512; i++)
            g_vram_clut_gen[(y0 + i) & 511][c] = g_vram_gen;
    }
}

void vkr_upload(int x, int y, int w, int h, const uint16_t *vram) {
    (void)vram;
    if (w <= 0 || h <= 0) return;

    /* Target 1 is the frame-interpolation replay copy: its VRAM is a snapshot of the
     * main VRAM that was already uploaded; do NOT invalidate the texture cache here! */
    if (g_cur_target == 1) return;

    /* Mark touched texpage columns and CLUT row segments dirty. */
    int x0 = x & 1023, y0 = y & 511;
    int columns = ((x0 & 63) + w + 63) / 64;
    if (columns > 16) columns = 16;
    int row0 = y0 >= 256 ? 1 : 0;
    bool crosses_page_row = (y0 & 255) + h > 256;

    if (++g_vram_gen == 0) {
        memset(g_vram_page_gen, 0, sizeof g_vram_page_gen);
        memset(g_vram_clut_gen, 0, sizeof g_vram_clut_gen);
        for (int i = 0; i < g_tex_nslots; i++) g_tex_cache[i].used = false;
        memset(g_tex_bucket, 0, sizeof g_tex_bucket);
        g_vram_gen = 1;
    }
    for (int col = 0; col < columns; col++) {
        int c = ((x0 >> 6) + col) & 15;
        g_vram_page_gen[c][row0] = g_vram_gen;
        if (crosses_page_row) g_vram_page_gen[c][row0 ^ 1] = g_vram_gen;
        for (int i = 0; i < h && i < 512; i++)
            g_vram_clut_gen[(y0 + i) & 511][c] = g_vram_gen;
    }

    /* If the game uploads directly into a display buffer (e.g. splash screens, loading screens),
     * record a 15bpp VRAM textured quad into that slot so it displays! */
    if (x0 < 320 && w >= 16 && h >= 16) {
        int slot_y = (y0 >= 240) ? 240 : 0;
        CmdSlot *s = active_slot_for_y(slot_y);
        slot_prepare(s);
        int rem_w = w;
        int cur_x = x0;
        while (rem_w > 0) {
            int cw = rem_w > 256 ? 256 : rem_w;
            int ch = h > 256 ? 256 : h;
            uint16_t tp_x = (uint16_t)(cur_x & ~63);
            uint16_t tp_y = (uint16_t)(slot_y >= 240 ? 256 : 0);
            float u0 = (float)(cur_x - tp_x) / 256.0f;
            float u1 = (float)(cur_x - tp_x + cw) / 256.0f;
            float v0 = 1.0f - ((float)(y0 - tp_y) / 256.0f);
            float v1 = 1.0f - ((float)(y0 - tp_y + ch) / 256.0f);
            if (y0 < tp_y) { tp_y = 0; v0 = 1.0f - ((float)y0 / 256.0f); v1 = 1.0f - ((float)(y0 + ch) / 256.0f); }
            float dx0 = (float)cur_x, dy0 = (float)(y0 - slot_y);
            float dx1 = dx0 + (float)cw, dy1 = dy0 + (float)ch;
            PsxVertex p0 = { dx0, dy0, 0, 1, u0, v0, 0xFFFFFFFFu };
            PsxVertex p1 = { dx1, dy0, 0, 1, u1, v0, 0xFFFFFFFFu };
            PsxVertex p2 = { dx0, dy1, 0, 1, u0, v1, 0xFFFFFFFFu };
            PsxVertex p3 = { dx1, dy1, 0, 1, u1, v1, 0xFFFFFFFFu };
            PsxVertex t0[3] = { p0, p1, p2 };
            PsxVertex t1[3] = { p1, p2, p3 };
            slot_push_tri(s, t0, 1, 1, 0, 0, 2, tp_x, tp_y, 0, 0, 0, 0, (int16_t)(640 * g_scale), 240, -1);
            slot_push_tri(s, t1, 1, 1, 0, 0, 2, tp_x, tp_y, 0, 0, 0, 0, (int16_t)(640 * g_scale), 240, -1);
            cur_x += cw;
            rem_w -= cw;
        }
    }
}

void vkr_download(int x, int y, int w, int h, uint16_t *vram) { (void)x; (void)y; (void)w; (void)h; (void)vram; }
void vkr_sync(int x, int y, int w, int h, uint16_t *vram) { (void)x; (void)y; (void)w; (void)h; (void)vram; }
static void c3d_replay_wait(void);
void vkr_display(uint32_t *out, int *w, int *h, int x, int y, int dw, int dh) {
    (void)out; (void)x; (void)y;
    if (w) *w = dw * g_scale;
    if (h) *h = dh * g_scale;
    if (g_cur_target == 1) c3d_replay_wait();
    if (g_cur_target == 1 && g_interp_ready) {
        g_use_interp_slot = 1;
        g_interp_ready = 0;
    }
}

void vkr_vblank(int shown, int x, int y, int dw, int dh) {
    g_disp_shown = shown;
    g_disp_x = x;
    g_disp_y = y;
    g_disp_w = dw > 0 ? dw : 320;
    g_disp_h = dh > 0 ? dh : 240;
    g_present_slot = (y >= 240) ? 1 : 0;
    g_use_interp_slot = 0;
}

void vkr_kick(int x, int y, int dw, int dh) {
    (void)x; (void)y; (void)dw; (void)dh;
    if (g_cur_target == 1) {
        g_interp_ready = 1;
    }
}

int  vkr_window(int win, int kind, void *a, void *b) { (void)win; (void)kind; (void)a; (void)b; return 1; }
void vkr_window_size(int win, int w, int h) { (void)win; (void)w; (void)h; }
void vkr_vsync(int win, int on) { (void)win; (void)on; }
void vkr_want_pixels(int want) { (void)want; }
int  vkr_keep(int slot) { (void)slot; return 1; }
void vkr_present(int win, int slot, const uint32_t *px, int w, int h, double aspect, int scaling) {
    (void)win; (void)slot; (void)px; (void)w; (void)h; (void)aspect; (void)scaling;
}
void vkr_overlay(int win, const VkHdPiece *p, int n) {
    if (win != 0) return;
    if (!p || n <= 0) { g_hd_overlay_n = 0; return; }
    if (n > MAX_HD_OVERLAY) n = MAX_HD_OVERLAY;
    memcpy(g_hd_overlay, p, (size_t)n * sizeof(VkHdPiece));
    g_hd_overlay_n = n;
}
void vkr_crt(int mode, const float *params, int n, int smooth) { (void)mode; (void)params; (void)n; (void)smooth; }
void vkr_paused_frame(void) {}
void vkr_target(int k) { g_cur_target = (k & 1); }
int  vkr_enter(int set) { (void)set; int o = g_cur_target; g_cur_target = 0; return o; }

/* ------------------------------------------------------------------ Citro3D init / shutdown */
#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

bool c3d_gpu_init(void) {
    if (g_c3d_inited) return true;
    init_morton_lut();
    LightLock_Init(&g_rep_lock);
    svcGetThreadPriority(&g_main_prio, CUR_THREAD_HANDLE);

    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 2);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();

    g_top_target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    C3D_RenderTargetSetOutput(g_top_target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    g_bot_target = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);

    g_dvlb = DVLB_ParseFile((u32 *)psx_shbin, psx_shbin_size);
    shaderProgramInit(&g_prog);
    shaderProgramSetVsh(&g_prog, &g_dvlb->DVLE[0]);
    g_uloc_proj = shaderInstanceGetUniformLocation(g_prog.vertexShader, "projection");

    AttrInfo_Init(&g_attr);
    AttrInfo_AddLoader(&g_attr, 0, GPU_FLOAT, 4);         /* v0: x, y, z, w */
    AttrInfo_AddLoader(&g_attr, 1, GPU_FLOAT, 2);         /* v1: u, v */
    AttrInfo_AddLoader(&g_attr, 2, GPU_UNSIGNED_BYTE, 4); /* v2: r, g, b, a */

    for (int i = 0; i < NUM_VBUF; i++) {
        g_vbuf[i] = (PsxVertex *)linearAlloc(MAX_VERTS * sizeof(PsxVertex));
        if (!g_vbuf[i]) return false;
    }
    for (int i = 0; i < NUM_SLOTS; i++) {
        memset(&g_slots[i], 0, sizeof(CmdSlot));
        g_slots[i].verts = g_vbuf[i];
        g_slots[i].base_y = (i == 1) ? 240 : 0;
        g_slots[i].clear_color = 0x000000FFu;
    }
    memset(&g_title_bot_slot, 0, sizeof(CmdSlot));
    g_title_bot_slot.verts = (PsxVertex *)linearAlloc(MAX_VERTS * sizeof(PsxVertex));
    g_title_bot_slot.clear_color = 0x000000FFu;
    if (!g_title_bot_slot.verts) return false;
    g_pres_top.verts = g_vbuf[NUM_SLOTS];
    g_pres_title.verts = (PsxVertex *)linearAlloc(MAX_VERTS * sizeof(PsxVertex));
    if (!g_pres_top.verts || !g_pres_title.verts) return false;

    /* Pre-allocate all 48 PS1 texture cache slots up front before the NATSUME logo
     * so opening the title screen or entering new areas never stalls on linearAlloc(). */
    memset(g_tex_bucket, 0, sizeof g_tex_bucket);
    {
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        g_tex_cap = n3ds ? TEX_CACHE_MAX : TEX_CACHE_MAX_OLD;
    }
    g_tex_nslots = 0;
    for (int i = 0; i < TEX_CACHE_SLOTS; i++) {
        if (!C3D_TexInit(&g_tex_cache[i].tex, 256, 256, GPU_RGBA5551)) break;
        C3D_TexSetFilter(&g_tex_cache[i].tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&g_tex_cache[i].tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        g_tex_cache[i].allocated = true;
        g_tex_nslots = i + 1;
    }
    LOGI("c3d: tex cache %d slots (grows to %d), linear free %u KB", g_tex_nslots, g_tex_cap,
         (unsigned)(linearSpaceFree() / 1024));

    memset(g_st, 0, sizeof g_st);
    for (int i = 0; i < 2; i++) {
        g_st[i].e4x = 319;
        g_st[i].e4y = 239;
    }

    g_c3d_inited = true;
    return true;
}

void c3d_reset_state(void) {
    c3d_sync();   /* it clears g_slots[2], which the presentation thread may be writing */
    g_rt_deferred = NULL;
    if (g_rt_on) LightEvent_Signal(&g_rt_replay);   /* PERF12: no replay is to run now */
    for (int i = 0; i < NUM_SLOTS; i++) {
        g_slots[i].nverts = 0;
        g_slots[i].nbatches = 0;
        g_slots[i].clear_color = 0x000000FFu;
        g_slots[i].has_draw = false;
        g_slots[i].dirty_reset = false;
    }
    g_hd_overlay_n = 0;
}

static void rt_stop(void);
void c3d_gpu_shutdown(void) {
    if (!g_c3d_inited) return;
    rt_stop();
    for (int i = 0; i < g_tex_nslots; i++) {
        if (g_tex_cache[i].allocated) {
            C3D_TexDelete(&g_tex_cache[i].tex);
            g_tex_cache[i].allocated = false;
            g_tex_cache[i].used = false;
        }
    }
    for (int i = 0; i < REP_CACHE_SLOTS; i++) {
        if (g_rep_cache[i].used) {
            C3D_TexDelete(&g_rep_cache[i].tex);
            g_rep_cache[i].used = false;
        }
    }
    for (int i = 0; i < NUM_SLOTS; i++) g_slots[i].verts = NULL;
    for (int i = 0; i < NUM_VBUF; i++) {
        if (g_vbuf[i]) linearFree(g_vbuf[i]);
        g_vbuf[i] = NULL;
    }
    if (g_title_bot_slot.verts) {
        linearFree(g_title_bot_slot.verts);
        g_title_bot_slot.verts = NULL;
    }
    linearFree(g_pres_title.verts);
    g_pres_top.verts = g_pres_title.verts = NULL;
    shaderProgramFree(&g_prog);
    DVLB_Free(g_dvlb);
    t3_target = -1;            /* PERF20: gfx's own two buffers again */
    t3_held = -1;
    t3_front = NULL;
    if (!g_3ds_closing) {      /* (they wait for the chip, which the HOME menu may hold: the process's end frees them) */
        C2D_Fini();
        C3D_Fini();
    }
    g_c3d_inited = false;
}

/* ------------------------------------------------------------------ Top Screen Execution */
static void configure_blend(uint8_t abe, uint8_t abr, uint8_t textured) {
    if (textured == 2 && !abe) {
        /* Smooth RGBA8 replacement texture (portraits/texpack): standard alpha blend */
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                       GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                       GPU_ONE, GPU_ZERO);
        return;
    }
    if (!abe) {
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                       GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        return;
    }
    switch (abr & 3u) {
        case 0: /* 0.5*B + 0.5*F */
            C3D_BlendingColor(0x80808080u);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_CONSTANT_ALPHA, GPU_ONE_MINUS_CONSTANT_ALPHA,
                           GPU_ONE, GPU_ZERO);
            break;
        case 1: /* B + F */
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
            break;
        case 2: /* B - F */
            C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD,
                           GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
            break;
        case 3: /* B + 0.25*F */
            C3D_BlendingColor(0x40404040u);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_CONSTANT_ALPHA, GPU_ONE, GPU_ONE, GPU_ZERO);
            break;
    }
}

static void configure_tev(uint8_t textured, uint8_t raw) {
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if (textured == 0) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else if (raw) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else {
        /* PS1 texture color modulation: tex * color * 2.0 */
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);
    }
    /* Clear stage 1..5 */
    for (int i = 1; i < 6; i++)
        C3D_TexEnvInit(C3D_GetTexEnv(i));
}

/* PERF13 (after the dusklight-3ds port's retained draws): C3D_DrawArrays is C3Di_UpdateContext and
 * then eleven GPUCMD_Add calls of one word each, the same eleven every time but for the primitive,
 * the count and the first vertex, and it marks the frame as having drawn (citro3d 1.7: bit 1 of the
 * context's flags, the word at byte 32 of __C3D_Context). draw_arrays writes those 22 words itself
 * after C3Di_UpdateContext and sets that bit. It learns them from citro3d: the first draw of the
 * session goes through C3D_DrawArrays and its words and the bit are compared with ours; any
 * difference keeps citro3d for the session. With no room left in the command buffer, citro3d
 * draws (and splits it). */
void C3Di_UpdateContext(void);
extern u32 __C3D_Context[];
static const u32 g_draw_words[22] = {
    0, 0x0002025e, 1, 0x000f025f, 0x80000000u, 0x000f0227, 0, 0x000f0228, 0, 0x000f022a,
    1, 0x00010253, 0, 0x00010245, 1, 0x000f022e, 1, 0x00010245, 0, 0x00010253, 1, 0x000f0231,
};
static int g_draw_fast = -1;        /* -1 not learned yet, 0 citro3d, 1 ours */
static void draw_arrays(GPU_Primitive_t prim, int first, int count) {
    if (g_draw_fast == 1) {
        C3Di_UpdateContext();
        u32 at = gpuCmdBufOffset;
        if (gpuCmdBuf && at + 22 <= gpuCmdBufSize) {
            u32 *c = gpuCmdBuf + at;
            memcpy(c, g_draw_words, sizeof g_draw_words);
            c[0] = (u32)prim;
            c[6] = (u32)count;
            c[8] = (u32)first;
            gpuCmdBufOffset = at + 22;
            __C3D_Context[8] |= 2u;
            return;
        }
        C3D_DrawArrays(prim, first, count);
        return;
    }
    if (g_draw_fast == 0) {
        C3D_DrawArrays(prim, first, count);
        return;
    }
    C3Di_UpdateContext();
    u32 *buf = gpuCmdBuf;
    u32 at = gpuCmdBufOffset;
    u32 flags0 = __C3D_Context[8];
    __C3D_Context[8] = flags0 & ~2u;
    C3D_DrawArrays(prim, first, count);
    u32 flags1 = __C3D_Context[8];
    __C3D_Context[8] |= flags0 & 2u;
    u32 c[22];
    memcpy(c, g_draw_words, sizeof c);
    c[0] = (u32)prim;
    c[6] = (u32)count;
    c[8] = (u32)first;
    g_draw_fast = (buf && gpuCmdBuf == buf && gpuCmdBufOffset == at + 22 && !memcmp(buf + at, c, sizeof c) &&
                   flags1 == ((flags0 & ~2u) | 2u)) ? 1 : 0;
    LOGI("c3d: draws %s", g_draw_fast ? "written here (the words match citro3d's)" : "through citro3d (its words differ)");
}

/* ------------------------------------------------------------------ Presentation
 * A frame is shown in two steps. prepare_frame runs on the game's thread when the frame is handed
 * over: it copies the recorded slot (and the title screen's bottom picture) into the presented copy,
 * puts the textures they draw with into the caches, and settles everything else drawing reads. It
 * runs only while the 3DS GPU is idle and the presentation thread waits, so a texture is never
 * rewritten under a draw. render_frame then draws that copy: on the presentation thread (another
 * core of the New 3DS), while the game goes on with the next frame, or right away on the game's
 * thread when there is no such thread. */

/* PERF17: the textures a frame's batches resolve, by page and palette: the area's ~1100 batches
 * draw from a few dozen, and a batch whose pieces were all resolved for its page and palette
 * already in this frame takes the same slot without the lookup (tex_cache_get would find that slot,
 * its pieces valid -- the VRAM does not change while a frame is prepared -- and change nothing). A
 * lookup that missed (a slot taken for another page) empties the table, as it may move any slot. */
#define TQ_N 64
typedef struct { uint64_t need; uint16_t tp_x, tp_y, clut_x, clut_y; int16_t slot; uint8_t mode, used; } TexQuick;
static TexQuick g_tq[TQ_N];
#ifdef P17_TQCHK
unsigned g_tq_hits, g_tq_bad;              /* test build: each hit checked against the lookup */
#endif

static int tex_quick_get(uint8_t mode, uint16_t tp_x, uint16_t tp_y, uint16_t clut_x, uint16_t clut_y,
                         uint64_t need) {
    uint16_t kx = mode >= 2 ? 0 : clut_x, ky = mode >= 2 ? 0 : clut_y;   /* (15bpp: no palette, as tex_hash) */
    TexQuick *q = &g_tq[((uint32_t)tp_x >> 6 ^ (uint32_t)tp_y >> 4 ^ (uint32_t)mode << 4 ^
                          (uint32_t)kx >> 4 ^ (uint32_t)ky * 5u) & (TQ_N - 1)];
    bool same = q->used && q->mode == mode && q->tp_x == tp_x && q->tp_y == tp_y &&
                q->clut_x == kx && q->clut_y == ky;
    if (same && !(need & ~q->need)) {
#ifdef P17_TQCHK
        g_tq_hits++;
        if (tex_cache_get(mode, tp_x, tp_y, clut_x, clut_y, need) != q->slot) g_tq_bad++;
#endif
        return q->slot;
    }
    unsigned miss0 = g_c3d_tex_miss;
    int slot = tex_cache_get(mode, tp_x, tp_y, clut_x, clut_y, need);
    if (g_c3d_tex_miss != miss0) {
        memset(g_tq, 0, sizeof g_tq);
        same = false;
    }
    if (slot < 0) return slot;
    q->need = same ? q->need | need : need;
    q->mode = mode; q->tp_x = tp_x; q->tp_y = tp_y; q->clut_x = kx; q->clut_y = ky;
    q->slot = (int16_t)slot;
    q->used = 1;
    return slot;
}

/* copy a recorded slot into the presented one, resolving every batch's texture */
static void pres_copy(PresSlot *d, const CmdSlot *src) {
    d->nverts = 0;
    d->nbatches = 0;
    if (!d->verts || !src->verts) return;
    if (d == &g_pres_top) d->verts = src->verts;   /* PERF6: shared (slot_unshare) */
    else memcpy(d->verts, src->verts, src->nverts * sizeof(PsxVertex));
    d->nverts = src->nverts;
    memset(g_tq, 0, sizeof g_tq);          /* PERF17: a new frame's textures */
    for (uint32_t i = 0; i < src->nbatches; i++) {
        DrawBatch b = src->batches[i];
        if (b.vert_count == 0) continue;
        if (b.textured == 1) {
            const float *bx = src->uvbox[i];
            b.tslot = (int16_t)tex_quick_get(b.tex_mode, b.tp_x, b.tp_y, b.clut_x, b.clut_y,
                                             tex_box_pieces(bx[0], bx[1], bx[2], bx[3]));
            if (b.tslot < 0) continue;
        } else if (b.textured == 2) {
            b.tslot = (int16_t)rep_handle_slot(b.rep_slot);
            if (b.tslot < 0) continue;
        } else {
            b.tslot = -1;
        }
        d->batches[d->nbatches++] = b;
    }
}

static void prepare_frame(int wide_3d, int aspect_mode, int smooth_filter, int sync_draw, int paused,
                          C3D_BottomDrawFn bottom_cb) {
    PresFrame *f = &g_pres;
    f->wide_3d = wide_3d;
    f->aspect_mode = aspect_mode;
    f->smooth_filter = smooth_filter;
    f->sync_draw = sync_draw;
    f->paused = paused;
    f->bottom_cb = bottom_cb;

    g_frame_seq++;
    if (!paused) {
        g_title_active = (g_3ds_title_ttl > 0);
        if (g_3ds_title_ttl > 0) g_3ds_title_ttl--;
    }

    CmdSlot *slot = g_use_interp_slot ? &g_slots[2] : &g_slots[g_present_slot];
    if ((!slot->has_draw || slot->nverts == 0) && g_use_interp_slot) {
        slot = &g_slots[g_present_slot];
    }
    if (!paused) g_use_interp_slot = 0;

    /* PERF4 slotchk: a checksum of what was recorded into the slot this frame (vertices and
     * batches, as they are), to compare runs bit for bit when the recording path changes. The
     * presentation thread is idle here (c3d_present_frame waited for it), so nothing writes
     * beside it. */
    if (g_3ds_slotchk && slot->verts) {
        uint32_t h = 2166136261u;
        const uint8_t *b = (const uint8_t *)slot->verts;
        uint32_t nb = slot->nverts * (uint32_t)sizeof(PsxVertex);
        for (uint32_t i = 0; i < nb; i++) h = (h ^ b[i]) * 16777619u;
        b = (const uint8_t *)slot->batches;
        nb = slot->nbatches * (uint32_t)sizeof(DrawBatch);
        for (uint32_t i = 0; i < nb; i++) h = (h ^ b[i]) * 16777619u;
        LOGI("3ds: slotchk f%u nverts=%u nbatches=%u hash=%08x", g_frame_seq, slot->nverts, slot->nbatches, h);
#ifdef P17_TQCHK
        if ((g_frame_seq & 63) == 0) LOGI("3ds: tqchk f%u hits=%u bad=%u", g_frame_seq, g_tq_hits, g_tq_bad);
#endif
    }

    f->clear_color = g_disp_shown ? slot->clear_color : 0x000000FFu;
    f->disp_x = g_disp_x;
    f->disp_y = g_disp_y;
    f->disp_w = g_disp_w;
    f->disp_h = g_disp_h;
    f->scale = g_scale;
    f->top_draw = g_disp_shown && slot->has_draw && slot->nverts > 0;
    f->hd_n = 0;
    if (f->top_draw) {
        pres_copy(&g_pres_top, slot);
        g_stat_draws = (int)slot->nbatches;
        g_stat_verts = (int)slot->nverts;

        /* HD overlay pieces (redrawn portraits) on top at full resolution */
        for (int i = 0; i < g_hd_overlay_n && f->hd_n < MAX_HD_OVERLAY; i++) {
            const VkHdPiece *hp = &g_hd_overlay[i];
            int rs = rep_cache_get(hp->key, hp->w, hp->h, hp->px, NULL, NULL, hp->c8);
            if (rs < 0) continue;
            RepCacheEntry *re = &g_rep_cache[rs];
            float sx0 = hp->x0 / (float)g_scale + (float)g_disp_x;
            float sy0 = hp->y0 / (float)g_scale;
            float sx1 = hp->x1 / (float)g_scale + (float)g_disp_x;
            float sy1 = hp->y1 / (float)g_scale;
            float u0 = hp->u0 / (float)re->tex_w;
            float v0 = 1.0f - (hp->v0 / (float)re->tex_h);
            float u1 = hp->u1 / (float)re->tex_w;
            float v1 = 1.0f - (hp->v1 / (float)re->tex_h);
            PsxVertex q[6] = {
                { sx0, sy0, 0, 1, u0, v0, 0xFFFFFFFFu },
                { sx1, sy0, 0, 1, u1, v0, 0xFFFFFFFFu },
                { sx0, sy1, 0, 1, u0, v1, 0xFFFFFFFFu },
                { sx1, sy0, 0, 1, u1, v0, 0xFFFFFFFFu },
                { sx0, sy1, 0, 1, u0, v1, 0xFFFFFFFFu },
                { sx1, sy1, 0, 1, u1, v1, 0xFFFFFFFFu },
            };
            memcpy(&f->hd_q[f->hd_n * 6], q, sizeof q);
            f->hd_slot[f->hd_n++] = rs;
        }
        if (!paused) slot->dirty_reset = true;
    } else {
        g_stat_draws = 0;
        g_stat_verts = 0;
    }

    /* The memory card screens (loading, and saving from a game): the bottom shows the wallpaper while
     * the frame shown on top holds it (a top that stays put, as while the card is read, keeps it; its
     * fades go on the bottom too; black or Now Loading on top: black, or the pages in a game) */
    if (!paused)
        g_card_active = !g_title_active && f->top_draw && g_card_has[g_present_slot];   /* (saving: in a game) */
    /* the title's art on the bottom only with a frame of it on top: when the top goes black (leaving the
     * title, or between its pictures) the bottom does too, not a few frames later */
    bool title_now = g_title_active && g_title_bot_seq + 1 == g_frame_seq;
    g_title_dark = title_now ? g_title_dark_acc : 255;
    f->title_draw = (title_now || g_card_active) &&
                    !(g_pres_title_cfg >= 0 ? g_pres_title_cfg : second_screen_3ds_title_cfg_open()) && g_title_bot_slot.nverts > 0;
    if (f->title_draw) pres_copy(&g_pres_title, &g_title_bot_slot);
}

bool c3d_title_shown(void) { return g_pres.title_draw; }
int  c3d_title_dark(void) { return g_title_dark; }

static void render_top(void) {
    const PresFrame *f = &g_pres;
    const PresSlot *slot = &g_pres_top;
    int wide_3d = f->wide_3d, aspect_mode = f->aspect_mode, paused = f->paused;

    C3D_FrameDrawOn(g_top_target);
    C3D_RenderTargetClear(g_top_target, C3D_CLEAR_ALL, f->clear_color, 0);
    if (!f->top_draw || slot->nverts == 0) return;

    /* Flush vertex buffer to FCRAM for PICA200 DMA */
    GSPGPU_FlushDataCache(slot->verts, slot->nverts * sizeof(PsxVertex));

    /* Compute viewport for 4:3 vs 5:3 (400x240) on 3DS top screen.
     * aspect_mode: 0 = Auto (5:3 in 3D when widescreen enabled, 4:3 in menus),
     *              1 = Force 4:3 (320x240 centered), 2 = Force Full 5:3 (400x240). */
    bool full_wide = (aspect_mode == 2) || (aspect_mode == 0 && wide_3d);
    int vp_w = full_wide ? 400 : 320;
    int vp_x = (400 - vp_w) / 2;

    /* On 3DS, the top target is physically 240x400 (rotated 90 deg CCW):
     * screen X maps to target Y, screen Y maps to target X.
     * Mtx_OrthoTilt handles the rotation automatically; C3D_SetViewport takes physical (x, y, w, h)
     * where physical X = 0..240 (screen height), physical Y = vp_x..vp_x+vp_w (screen width)! */
    C3D_SetViewport(0, (u32)vp_x, 240, (u32)vp_w);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 240, 400);

    C3D_BindProgram(&g_prog);
    C3D_SetAttrInfo(&g_attr);

    BufInfo_Init(&g_buf);
    BufInfo_Add(&g_buf, slot->verts, sizeof(PsxVertex), 3, 0x210);
    C3D_SetBufInfo(&g_buf);

    C3D_Mtx proj;
    int local_y  = (f->disp_y >= 240) ? (f->disp_y - 240) : f->disp_y;
    float left   = (float)f->disp_x;
    float right  = (float)(f->disp_x + f->disp_w);
    float top    = (float)local_y;
    float bottom = (float)(local_y + f->disp_h);
    Mtx_OrthoTilt(&proj, left, right, bottom, top, -1.0f, 1.0f, true);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, g_uloc_proj, &proj);

    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(true, GPU_GREATER, 0);

    int last_tex = -2;
    int last_rep = -2;
    int last_textured = -1, last_raw = -1, last_abe = -1, last_abr = -1;
    int16_t last_cx0 = -1, last_cy0 = -1, last_cx1 = -1, last_cy1 = -1;
    GPU_TEXTURE_FILTER_PARAM filt = f->smooth_filter ? GPU_LINEAR : GPU_NEAREST;

    for (uint32_t i = 0; i < slot->nbatches; i++) {
        const DrawBatch *b = &slot->batches[i];

        /* Apply hardware scissor for E3/E4 draw area & widescreen menu-tile column clips.
         * Mtx_OrthoTilt rotates 90 deg CCW:
         *   screen X (left..right) -> physical Y (vp_x+vp_w .. vp_x, inverted!)
         *   screen Y (top..bottom) -> physical X (240 .. 0, inverted!) */
        if (b->clip_x0 != last_cx0 || b->clip_y0 != last_cy0 ||
            b->clip_x1 != last_cx1 || b->clip_y1 != last_cy1) {
            int32_t disp_x_s = f->disp_x * f->scale;
            int32_t disp_w_s = f->disp_w * f->scale;
            int sy0 = 400 - (vp_x + (int)(((int32_t)(b->clip_x1 - disp_x_s) * vp_w + disp_w_s / 2) / disp_w_s));
            int sy1 = 400 - (vp_x + (int)(((int32_t)(b->clip_x0 - disp_x_s) * vp_w + disp_w_s / 2) / disp_w_s));
            int sx0 = 240 - (int)(((int32_t)(b->clip_y1 - local_y) * 240) / f->disp_h);
            int sx1 = 240 - (int)(((int32_t)(b->clip_y0 - local_y) * 240) / f->disp_h);
            int y_min = 400 - (vp_x + vp_w);
            int y_max = 400 - vp_x;
            if (sx0 < 0) sx0 = 0;
            if (sx1 > 240) sx1 = 240;
            if (sy0 < y_min) sy0 = y_min;
            if (sy1 > y_max) sy1 = y_max;
            if (sx1 <= sx0 || sy1 <= sy0) continue;
            C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)sx0, (u32)sy0, (u32)sx1, (u32)sy1);
            last_cx0 = b->clip_x0; last_cy0 = b->clip_y0;
            last_cx1 = b->clip_x1; last_cy1 = b->clip_y1;
        }

        if (b->textured == 1) {
            if (b->tslot != last_tex || last_textured != 1) {
                C3D_TexSetFilter(&g_tex_cache[b->tslot].tex, filt, filt);
                C3D_TexBind(0, &g_tex_cache[b->tslot].tex);
                last_tex = b->tslot;
                last_rep = -2;
            }
        } else if (b->textured == 2) {
            if (b->tslot != last_rep || last_textured != 2) {
                C3D_TexBind(0, &g_rep_cache[b->tslot].tex);
                last_rep = b->tslot;
                last_tex = -2;
            }
        }

        if (b->textured != last_textured || b->raw != last_raw) {
            configure_tev(b->textured, b->raw);
            last_raw = b->raw;
        }
        if (b->abe != last_abe || (b->abe && b->abr != last_abr) ||
            ((b->textured == 2) != (last_textured == 2))) {
            configure_blend(b->abe, b->abr, b->textured);
            last_abe = b->abe;
            last_abr = b->abr;
        }
        last_textured = b->textured;

        draw_arrays(GPU_TRIANGLES, (int)b->first_vert, (int)b->vert_count);
    }

    /* Draw HD overlay pieces (redrawn portraits) on top at full resolution */
    if (f->hd_n > 0) {
        static PsxVertex *hd_lin = NULL;
        if (!hd_lin) hd_lin = (PsxVertex *)linearAlloc(MAX_HD_OVERLAY * 6 * sizeof(PsxVertex));
        if (hd_lin) {
            memcpy(hd_lin, f->hd_q, (size_t)f->hd_n * 6 * sizeof(PsxVertex));
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 240, 400);
            GSPGPU_FlushDataCache(hd_lin, (u32)(f->hd_n * 6 * sizeof(PsxVertex)));
            C3D_BufInfo hbuf;
            BufInfo_Init(&hbuf);
            BufInfo_Add(&hbuf, hd_lin, sizeof(PsxVertex), 3, 0x210);
            C3D_SetBufInfo(&hbuf);
            configure_tev(2, 1);
            configure_blend(0, 0, 2);
            for (int i = 0; i < f->hd_n; i++) {
                C3D_TexBind(0, &g_rep_cache[f->hd_slot[i]].tex);
                C3D_DrawArrays(GPU_TRIANGLES, i * 6, 6);
            }
        }
    }

    /* When paused (Zelda 3 style), darken the top screen with a translucent black veil; ui.c's farm
     * view: black, over the town map it opens first */
    if (paused || g_c3d_top_black) {
        static PsxVertex *dim_lin = NULL;
        if (!dim_lin) dim_lin = (PsxVertex *)linearAlloc(6 * sizeof(PsxVertex));
        if (dim_lin) {
            uint32_t dim_col = g_c3d_top_black ? 0xFF000000u : 0x90000000u; /* A=0x90 (~56% black), B=0, G=0, R=0 */
            PsxVertex dq[6] = {
                { left,  top,    0, 1, 0, 0, dim_col },
                { right, top,    0, 1, 0, 0, dim_col },
                { left,  bottom, 0, 1, 0, 0, dim_col },
                { right, top,    0, 1, 0, 0, dim_col },
                { left,  bottom, 0, 1, 0, 0, dim_col },
                { right, bottom, 0, 1, 0, 0, dim_col },
            };
            memcpy(dim_lin, dq, sizeof dq);
            GSPGPU_FlushDataCache(dim_lin, 6 * sizeof(PsxVertex));
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 240, 400);
            C3D_AlphaTest(false, GPU_ALWAYS, 0);
            C3D_BufInfo dbuf;
            BufInfo_Init(&dbuf);
            BufInfo_Add(&dbuf, dim_lin, sizeof(PsxVertex), 3, 0x210);
            C3D_SetBufInfo(&dbuf);
            configure_tev(0, 0);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_ONE, GPU_ZERO);
            C3D_DrawArrays(GPU_TRIANGLES, 0, 6);
        }
    }
}

static void render_bottom_title(void) {
    const PresSlot *slot = &g_pres_title;
    if (!g_bot_target || slot->nverts == 0) return;

    C3D_FrameDrawOn(g_bot_target);
    C3D_RenderTargetClear(g_bot_target, C3D_CLEAR_ALL, 0x385838FFu, 0);
    GSPGPU_FlushDataCache(slot->verts, slot->nverts * sizeof(PsxVertex));

    C3D_SetViewport(0, 0, 240, 320);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 240, 320);
    C3D_BindProgram(&g_prog);
    C3D_SetAttrInfo(&g_attr);

    BufInfo_Init(&g_buf);
    BufInfo_Add(&g_buf, slot->verts, sizeof(PsxVertex), 3, 0x210);
    C3D_SetBufInfo(&g_buf);

    C3D_Mtx proj;
    Mtx_OrthoTilt(&proj, 0.0f, 320.0f, 240.0f, 0.0f, -1.0f, 1.0f, true);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, g_uloc_proj, &proj);

    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(true, GPU_GREATER, 0);

    int last_tex = -2, last_rep = -2, last_textured = -1;
    int last_raw = -1, last_abe = -1, last_abr = -1;
    /* the title's own pictures are drawn 1:1 here: always NEAREST (a smoothed 4-bit page pulls in the
     * neighbouring pictures' texels at the edges of the letters and of the hand) */
    GPU_TEXTURE_FILTER_PARAM filt = GPU_NEAREST;

    for (uint32_t i = 0; i < slot->nbatches; i++) {
        const DrawBatch *b = &slot->batches[i];
        if (b->textured == 1) {
            if (b->tslot != last_tex || last_textured != 1) {
                C3D_TexSetFilter(&g_tex_cache[b->tslot].tex, filt, filt);
                C3D_TexBind(0, &g_tex_cache[b->tslot].tex);
                last_tex = b->tslot;
            }
        } else if (b->textured == 2) {
            if (b->tslot != last_rep || last_textured != 2) {
                C3D_TexBind(0, &g_rep_cache[b->tslot].tex);
                last_rep = b->tslot;
            }
        }
        if (b->textured != last_textured || b->raw != last_raw) {
            configure_tev(b->textured, b->raw);
            last_raw = b->raw;
        }
        if (b->abe != last_abe || (b->abe && b->abr != last_abr) ||
            ((b->textured == 2) != (last_textured == 2))) {
            configure_blend(b->abe, b->abr, b->textured);
            last_abe = b->abe;
            last_abr = b->abr;
        }
        last_textured = b->textured;
        C3D_DrawArrays(GPU_TRIANGLES, (int)b->first_vert, (int)b->vert_count);
    }
}

/* testing (hmbtn.ini [3ds] botshots = frame,...): the bottom screen as it is shown, from its
 * framebuffer (the frame before the one being drawn), to sdmc:/3ds/hmbtn/bot_<frame>.bmp */
volatile int g_c3d_botshot;
static void bot_dump(gfxScreen_t scr, int n) {
    u16 fw, fh;
    const u8 *fb = gfxGetFramebuffer(scr, GFX_LEFT, &fw, &fh);      /* 240 x 320 (400), a column a line */
    int bpp = (int)gspGetBytesPerPixel(gfxGetScreenFormat(scr)), W = scr == GFX_TOP ? 400 : 320;
    char path[64];
    snprintf(path, sizeof path, "sdmc:/3ds/hmbtn/%s_%06d.bmp", scr == GFX_TOP ? "top" : "bot", n);
    FILE *f = fopen(path, "wb");
    if (!f || !fb) { if (f) fclose(f); return; }
    static u8 row[400 * 3];
    u8 head[54] = { 'B', 'M' };
    u32 size = 54 + (u32)W * 3 * 240, v[] = { size, 0, 54, 40, (u32)W, 240 };
    memcpy(head + 2, &v[0], 4); memcpy(head + 10, &v[2], 4); memcpy(head + 14, &v[3], 4);
    memcpy(head + 18, &v[4], 4); memcpy(head + 22, &v[5], 4);
    head[26] = 1; head[28] = 24;
    fwrite(head, 1, 54, f);
    for (int y = 239; y >= 0; y--) {                /* (bottom-up) */
        for (int x = 0; x < W; x++) {
            const u8 *p = fb + ((u32)x * fw + (u32)(fw - 1 - y)) * (u32)bpp;
            if (bpp == 4) { row[x * 3] = p[1]; row[x * 3 + 1] = p[2]; row[x * 3 + 2] = p[3]; }        /* (RGBA8: A B G R) */
            else if (bpp == 3) { row[x * 3] = p[0]; row[x * 3 + 1] = p[1]; row[x * 3 + 2] = p[2]; }  /* (BGR8) */
            else { u16 c = (u16)(p[0] | p[1] << 8); row[x * 3] = (u8)((c & 31) << 3); row[x * 3 + 1] = (u8)((c >> 5 & 63) << 2); row[x * 3 + 2] = (u8)((c >> 11) << 3); }
        }
        fwrite(row, 1, (size_t)W * 3, f);
    }
    fclose(f);
}

/* draws the prepared frame; the frame has begun (C3D_FrameBegin) */
/* PERF20: no tearing on a late frame. A finished frame is shown at the next VBlank; until then the
 * screen still scans out the one before it. With two buffers that one is the buffer the next frame is
 * copied to: frames start at least a VBlank apart (rt_main), but when one starts late and is done
 * after the VBlank, the next, begun just after it, was copied over the picture being scanned out -- a
 * cut across the top screen whenever the game catches up after a slow frame. So the top screen has a
 * third buffer, and a frame is copied to the one that is neither on the screen nor waiting to be
 * (waiting for the VBlank instead cost up to 5 ms a frame and some fps). libctru's gfx knows two: its
 * two calls that name a buffer (where citro3d copies to, what the GSP shows) are wrapped (Makefile).
 * hmbtn.ini [3ds] notear=0: two buffers, as before (log, tear=: frames copied while one waited).
 *
 * PERF20b: and each frame has its turn on the screen. After a late frame the game catches up, and the
 * next one could be done before the VBlank the late one was waiting for: it took its place, and the
 * late one was never seen (a small jump, two steps at once). Now it is held (t3_held) and presented
 * from the VBlank that shows the one before. At most one is held; the drawing waits for a buffer only
 * if all three are taken. Not while running fast (sync_draw 0): there the newest one is shown.
 * hmbtn.ini [3ds] pace=0: as in PERF20. Log: drop= frames never seen, hold= frames held, rep=
 * refreshes with no new frame, gap= the most refreshes one frame stayed on, bw= waits for a buffer. */
int g_3ds_pace = 1;
unsigned g_c3d_drop_n, g_c3d_hold_n, g_c3d_rep_n, g_c3d_gap_max, g_c3d_bufwait_n;
int g_3ds_notear = 1;
unsigned g_c3d_tear_n;
static u8 *t3_fb[3];                    /* the top screen's buffers */
static volatile int t3_scan, t3_last, t3_target = -1;   /* on the screen; presented last; being drawn (-1: off) */
static const void *t3_front;            /* what gfx presented last on the top screen, before t3 is on */
u8 *__real_gfxGetFramebuffer(gfxScreen_t scr, gfx3dSide_t side, u16 *w, u16 *h);
u8 *__wrap_gfxGetFramebuffer(gfxScreen_t scr, gfx3dSide_t side, u16 *w, u16 *h) {
    u8 *fb = __real_gfxGetFramebuffer(scr, side, w, h);
    return scr == GFX_TOP && t3_target >= 0 ? t3_fb[t3_target] : fb;
}
bool __real_gspPresentBuffer(unsigned scr, unsigned swap, const void *a, const void *b, u32 stride, u32 mode);
static LightLock t3_lock;               /* the GSP event thread presents, the presentation thread picks */
static volatile int t3_held = -1;       /* done, to be presented at the next VBlank (-1: none) */
static unsigned t3_swap[3];             /* gfx's swap flag for the frame in each buffer */
static u32 t3_stride, t3_mode;
static bool t3_waiting;                 /* the one presented last has not been seen on the screen yet */
static unsigned t3_gap;
static ThreadFunc t3_vb_cb;             /* citro3d's own VBlank callback */
static void t3_show(int i) {            /* (t3_lock held) */
    if (gspIsPresentPending(GSP_SCREEN_TOP)) g_c3d_drop_n++;    /* that one is never shown */
    else t3_scan = t3_last;
    t3_last = i;
    t3_waiting = true;
    __real_gspPresentBuffer(GSP_SCREEN_TOP, t3_swap[i], t3_fb[i], t3_fb[i], t3_stride, t3_mode);
}
bool __wrap_gspPresentBuffer(unsigned scr, unsigned swap, const void *a, const void *b, u32 stride, u32 mode) {
    if (scr != GSP_SCREEN_TOP) return __real_gspPresentBuffer(scr, swap, a, b, stride, mode);
    if (t3_target < 0) {
        t3_front = a;
        return __real_gspPresentBuffer(scr, swap, a, b, stride, mode);
    }
    LightLock_Lock(&t3_lock);
    t3_stride = stride;
    t3_mode = mode;
    t3_swap[t3_target] = swap;
    if (g_3ds_pace && g_pres.sync_draw && t3_held < 0 && gspIsPresentPending(GSP_SCREEN_TOP)) {
        t3_held = t3_target;
        g_c3d_hold_n++;
    } else {
        if (t3_held >= 0) { t3_held = -1; g_c3d_drop_n++; }
        t3_show(t3_target);
    }
    LightLock_Unlock(&t3_lock);
    return true;
}
/* (the GSP event thread, at each VBlank of the top screen) */
static void t3_vblank(void *arg) {
    if (t3_target >= 0) {
        LightLock_Lock(&t3_lock);
        if (!gspIsPresentPending(GSP_SCREEN_TOP)) {
            if (t3_waiting) { t3_waiting = false; t3_gap = 1; }
            else { g_c3d_rep_n++; t3_gap++; }
            if (t3_gap > g_c3d_gap_max) g_c3d_gap_max = t3_gap;
            t3_scan = t3_last;
            if (t3_held >= 0) { int i = t3_held; t3_held = -1; t3_show(i); }
        }
        LightLock_Unlock(&t3_lock);
    }
    if (t3_vb_cb) t3_vb_cb(arg);
}
void __real_gspSetEventCallback(GSPGPU_Event id, ThreadFunc cb, void *data, bool one);
void __wrap_gspSetEventCallback(GSPGPU_Event id, ThreadFunc cb, void *data, bool one) {
    if (id == GSPGPU_EVENT_VBlank0 && cb && !one) {
        if (!t3_vb_cb) LightLock_Init(&t3_lock);
        t3_vb_cb = cb;
        cb = t3_vblank;
    }
    __real_gspSetEventCallback(id, cb, data, one);
}
static void t3_start(void) {
    if (t3_target >= 0 || !g_3ds_notear) return;
    u8 *back = __real_gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    if (!t3_front || !back || back == t3_front) return;
    if (!t3_fb[2]) t3_fb[2] = (u8 *)linearAlloc(400 * 240 * 3);     /* kept to the end: it may be on the screen */
    if (!t3_fb[2]) return;                                          /* (two buffers then, as before) */
    memset(t3_fb[2], 0, 400 * 240 * 3);
    GSPGPU_FlushDataCache(t3_fb[2], 400 * 240 * 3);
    t3_fb[0] = (u8 *)t3_front;
    t3_fb[1] = back;
    t3_scan = t3_last = 0;
    t3_held = -1;
    t3_target = 1;
}
/* the buffer for the frame about to be handed to the GPU (the one before is done and presented) */
static void t3_pick(void) {
    bool pend = gspIsPresentPending(GSP_SCREEN_TOP);
    if (pend && g_pres.sync_draw) g_c3d_tear_n++;
    if (t3_target < 0) return;
    /* one held besides the one on the screen and the one waiting: the next VBlank frees a buffer */
    if (t3_held >= 0) g_c3d_bufwait_n++;
    for (int n = 0; t3_held >= 0 && n < 100 && !g_3ds_closing; n++) svcSleepThread(500000);   /* (50 ms at most) */
    LightLock_Lock(&t3_lock);
    if (t3_held >= 0) { t3_held = -1; g_c3d_drop_n++; }     /* (never: no VBlank came) */
    if (!gspIsPresentPending(GSP_SCREEN_TOP)) t3_scan = t3_last;
    int i = 0;
    while (i == t3_scan || i == t3_last) i++;
    t3_target = i;
    LightLock_Unlock(&t3_lock);
}

static void render_frame(void) {
    t3_start();
    if (g_c3d_botshot) { bot_dump(GFX_BOTTOM, g_c3d_botshot); bot_dump(GFX_TOP, g_c3d_botshot); g_c3d_botshot = 0; }
    u64 t0 = svcGetSystemTick();
    render_top();
    if (g_bot_target) {
        if (g_pres.title_draw) render_bottom_title();
        if (g_pres.bottom_cb) {
            /* Restore standard Citro2D render state after PS1 pass */
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 240, 320);
            C3D_AlphaTest(false, GPU_ALWAYS, 0);
            C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
            C2D_Prepare();
            C2D_SceneBegin(g_bot_target);
            g_pres.bottom_cb(g_bot_target);
            C2D_Flush();
        }
    }
    t3_pick();
    C3D_FrameEnd(0);
    g_c3d_bottom_ticks += svcGetSystemTick() - t0;
}

/* ------------------------------------------------------------------ presentation thread */
int g_3ds_present_core = 2;
int g_3ds_syscore_on;               /* PERF11: the app was given a share of core 1 (platform_3ds.c) */         /* hmbtn.ini [3ds] presentcore: the core it runs on, -1 none */
static Thread g_rt;
static LightEvent g_rt_work, g_rt_idle;
static volatile bool g_rt_quit;
static bool g_rt_tried;
/* PERF12: signalled while no replay handed to the presentation thread (c3d_defer) is still to run.
 * Whether the in-between picture is shown (vkr_display) waits for it: on another core than the
 * one that hands it over, the replay may not have run yet where, on the same core, its higher
 * priority had always run it first. */

/* Work to run on the presentation thread after it has drawn the frame it was given (the
 * interpolated frame's replay, gpu.c), or at once on the caller's thread when there is none. */
void c3d_defer(void (*fn)(void)) {
    if (!g_rt_on) {
        fn();
        return;
    }
    LightEvent_Clear(&g_rt_replay);
    g_rt_deferred = fn;
}

uint64_t g_c3d_repwait_ticks;           /* PERF20 (log, rw=): the wait for the in-between picture */
/* PERF20: the second half of the in-between picture (gpu.c interp_vk_replay). g_half_open: 0 none, or
 * somebody's already; 1 to be taken. Who takes it runs it to the end and waits for nobody, so the
 * presentation thread's wait for the worker (split_join) always ends. */
int g_3ds_isplit = 1;
static void (*g_split_fn)(void);
static int g_half_open;
static bool g_half_done;                /* the worker has recorded it */
static LightEvent g_split_done;
unsigned g_c3d_split_n;                 /* (log, sp=): halves the worker did */
uint64_t g_c3d_split_ticks, g_c3d_join_ticks;   /* (log, st=, jw=): its time in them; the presentation thread's wait */
void c3d_replay_split(void (*fn)(void)) {
    if (!g_rt_on) return;
    if (!g_half.verts) {
        g_half.verts = (PsxVertex *)malloc(MAX_VERTS * sizeof(PsxVertex));
        if (!g_half.verts) return;
        LightEvent_Init(&g_split_done, RESET_ONESHOT);
    }
    g_split_fn = fn;
    g_half_done = false;
    __atomic_store_n(&g_half_open, 1, __ATOMIC_RELEASE);
}
int c3d_replay_split_take(void) {
    int one = 1;
    /* (0 with none offered: c3d_replay_split could not, so the caller does it all) */
    if (!g_half.verts || !g_rt_on) return 1;
    return __atomic_compare_exchange_n(&g_half_open, &one, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void split_help(void) {
    if (!__atomic_load_n(&g_half_open, __ATOMIC_ACQUIRE) || !c3d_replay_split_take()) return;
    u64 t0 = svcGetSystemTick();
    int o = g_cur_target;
    g_cur_target = 2;
    g_half.nverts = g_half.nbatches = 0;
    g_half_clear = false;
    g_split_fn();
    g_cur_target = o;
    g_c3d_split_n++;
    g_c3d_split_ticks += svcGetSystemTick() - t0;
    __atomic_store_n(&g_half_done, true, __ATOMIC_RELEASE);
    LightEvent_Signal(&g_split_done);
}
void c3d_replay_split_join(void) {
    u64 t0 = svcGetSystemTick();
    while (!__atomic_load_n(&g_half_done, __ATOMIC_ACQUIRE) && !g_3ds_closing) LightEvent_WaitTimeout(&g_split_done, 1000000);
    g_c3d_join_ticks += svcGetSystemTick() - t0;
    if (!g_half_done) return;
    CmdSlot *s = &g_slots[2];
    if (g_half_clear) slot_clear(s, g_half.clear_color);
    else if (g_half.nbatches) slot_prepare(s);
    if (!s->verts || !g_half.nbatches) return;
    uint32_t nv = g_half.nverts, i = 0;
    if (s->nverts + nv > MAX_VERTS) nv = (MAX_VERTS - s->nverts) / 3 * 3;
    memcpy(&s->verts[s->nverts], g_half.verts, nv * sizeof(PsxVertex));
    if (s->nbatches > 0) {      /* the first goes on from the last one of the first half (slot_push_tri) */
        DrawBatch *b = &s->batches[s->nbatches - 1];
        const DrawBatch *h = &g_half.batches[0];
        if (b->textured == h->textured && b->raw == h->raw && b->abe == h->abe && (!h->abe || b->abr == h->abr) &&
            b->clip_x0 == h->clip_x0 && b->clip_y0 == h->clip_y0 && b->clip_x1 == h->clip_x1 && b->clip_y1 == h->clip_y1 &&
            (h->textured == 0 ||
             (h->textured == 1 && b->tex_mode == h->tex_mode && b->tp_x == h->tp_x && b->tp_y == h->tp_y &&
              (h->tex_mode >= 2 || (b->clut_x == h->clut_x && b->clut_y == h->clut_y))) ||
             (h->textured == 2 && b->rep_slot == h->rep_slot))) {
            float *bx = s->uvbox[s->nbatches - 1];
            const float *hx = g_half.uvbox[0];
            b->vert_count += h->vert_count;
            if (hx[0] < bx[0]) bx[0] = hx[0];
            if (hx[1] > bx[1]) bx[1] = hx[1];
            if (hx[2] < bx[2]) bx[2] = hx[2];
            if (hx[3] > bx[3]) bx[3] = hx[3];
            i = 1;
        }
    }
    for (; i < g_half.nbatches && s->nbatches < MAX_BATCHES; i++) {
        DrawBatch *b = &s->batches[s->nbatches];
        *b = g_half.batches[i];
        if (b->first_vert + b->vert_count > nv) break;
        b->first_vert += s->nverts;
        memcpy(s->uvbox[s->nbatches++], g_half.uvbox[i], sizeof s->uvbox[0]);
    }
    s->nverts += nv;
}
static void c3d_replay_wait(void) {
    if (!g_rt_on || threadGetCurrent() == g_rt || g_3ds_closing) return;
    split_help();
    if (LightEvent_TryWait(&g_rt_replay)) return;
    u64 t0 = svcGetSystemTick();
    LightEvent_Wait(&g_rt_replay);
    g_c3d_repwait_ticks += svcGetSystemTick() - t0;
}

/* PERF20: the replay handed over before is done (it runs once its frame, already given to the
 * presentation thread, is drawn). gpu_interp_prepare waits for it before it writes the next one: only
 * one is kept, so a second one handed over before the first had started took its place, and the frame
 * record lent to the first (gpu.c's lent) never came back -- from there on the PS1 GPU's worker waited
 * 0.1 s at nearly every command it recorded there: the "freeze" seen as a cutscene run fast with START
 * went back to normal speed (console, 2026-12-22: 0.3 fps, gpuw 3.7 s). */
unsigned g_c3d_repfinish;               /* (log, rf=): how many times it was not done yet */
void c3d_replay_finish(void) {
    if (g_rt_on && threadGetCurrent() != g_rt && !LightEvent_TryWait(&g_rt_replay)) g_c3d_repfinish++;
    c3d_replay_wait();
}

static void rt_main(void *arg) {
    (void)arg;
    for (;;) {
        /* waits for the GPU to finish the frame before: from here the caches may change */
        C3D_FrameBegin(0);
        LightEvent_Signal(&g_rt_idle);
        LightEvent_Wait(&g_rt_work);
        if (g_rt_quit || g_3ds_closing) {
            if (!g_3ds_closing) C3D_FrameEnd(0);   /* (closing: the chip may be the HOME menu's) */
            break;
        }
        /* If the emulated frame already crossed a display refresh, show it at once instead of
         * waiting for a second VBlank */
        if (g_pres.sync_draw && C3D_FrameCounter(0) == g_present_vblank) C3D_FrameSync();
        g_present_vblank = C3D_FrameCounter(0);
        render_frame();
        if (g_rt_deferred) {   /* the interp replay of the frame just drawn (gpu.c) */
            void (*fn)(void) = g_rt_deferred;
            g_rt_deferred = NULL;
            u64 t_def0 = svcGetSystemTick();
            fn();
            g_c3d_interp_ticks += svcGetSystemTick() - t_def0;
            LightEvent_Signal(&g_rt_replay);
        }
    }
}

/* PERF13: does a thread made on this core run beside the caller? libctru calls core 3 closed to
 * applications, yet consoles run threads there (the dusklight-3ds port's probe). A thread one step
 * below the caller's priority sets a flag while the caller spins without yielding: on the caller's
 * own core it could not run before the caller stops, so the flag proves another core runs it. */
static volatile int g_probe_ran;
static void core_probe_main(void *arg) { (void)arg; g_probe_ran = 1; }
static bool core_runs_beside(int core) {
    s32 own = 0x30;
    if (R_FAILED(svcGetThreadPriority(&own, CUR_THREAD_HANDLE))) own = 0x30;
    g_probe_ran = 0;
    __sync_synchronize();
    Thread t = threadCreate(core_probe_main, NULL, 4096, own + 1 <= 0x3F ? own + 1 : 0x3F, core, false);
    if (!t) return false;
    const u64 deadline = svcGetSystemTick() + SYSCLOCK_ARM11 / 50;     /* 20 ms */
    while (!g_probe_ran && svcGetSystemTick() < deadline) {}
    bool ran = g_probe_ran != 0;
    if (svcWaitSynchronization(threadGetHandle(t), 100000000LL) == 0) threadFree(t);
    else threadDetach(t);
    return ran;
}

static void rt_start(void) {
    g_rt_tried = true;
    if (g_3ds_present_core == -1) return;
    if (g_3ds_present_core == 3) {      /* PERF13: the New 3DS's fourth core, when it runs our threads */
        bool new_3ds = false;
        APT_CheckNew3DS(&new_3ds);
        if (!new_3ds) return;
        if (!core_runs_beside(3)) {
            LOGW("c3d: core 3 runs no thread of ours: core 2 instead");
            g_3ds_present_core = 2;
        }
    }
    if (g_3ds_present_core == 2) {
        bool new_3ds = false;
        APT_CheckNew3DS(&new_3ds);
        if (!new_3ds) return;       /* the Old 3DS has no free core */
    }
    /* PERF11: core 1 (the system core) only takes the app's threads once the app has asked for a
     * share of it (hmbtn.ini [3ds] syscore=, platform_3ds.c); without it, the usual core 2.
     * (PERF12: with the GPU worker it records alike too, now that showing the in-between picture
     * waits for its replay: c3d_replay_wait) */
    if (g_3ds_present_core == 1 && !g_3ds_syscore_on) {
        bool new_3ds = false;
        APT_CheckNew3DS(&new_3ds);
        LOGW("c3d: presentcore=1 needs syscore= (a share of core 1): core %d instead", new_3ds ? 2 : -1);
        if (!new_3ds) return;
        g_3ds_present_core = 2;
    }
    s32 prio = g_main_prio;   /* (PERF10: the first frame may be shown from the GPU worker) */
    LightEvent_Init(&g_rt_work, RESET_ONESHOT);
    LightEvent_Init(&g_rt_idle, RESET_ONESHOT);
    LightEvent_Init(&g_rt_replay, RESET_STICKY);
    LightEvent_Signal(&g_rt_replay);
    g_rt_quit = false;
    g_rt = threadCreate(rt_main, NULL, 64 * 1024, prio > 0x18 ? prio - 1 : prio, g_3ds_present_core, false);
    g_rt_on = g_rt != NULL;
    if (g_rt_on) LOGI("c3d: frames shown by a thread on core %d", g_3ds_present_core);
    else LOGW("c3d: no presentation thread on core %d, frames shown in turn", g_3ds_present_core);
}

/* waits until the presentation thread is idle (and the GPU done); it stays so */
static void rt_sync(void) {
    if (!g_rt_on || g_3ds_closing) return;
    LightEvent_Wait(&g_rt_idle);
    LightEvent_Signal(&g_rt_idle);
}

void c3d_wake_for_close(void) {
    if (!g_rt_on) return;
    LightEvent_Signal(&g_rt_work);
    LightEvent_Signal(&g_rt_idle);
    LightEvent_Signal(&g_rt_replay);
}

static void rt_stop(void) {
    if (!g_rt_on) return;
    if (!g_3ds_closing) LightEvent_Wait(&g_rt_idle);
    g_rt_quit = true;
    LightEvent_Signal(&g_rt_work);
    threadJoin(g_rt, U64_MAX);
    threadFree(g_rt);
    g_rt = NULL;
    g_rt_on = false;
}

void c3d_present_frame(int wide_3d, int aspect_mode, int smooth_filter, int sync_draw, int paused, C3D_BottomDrawFn bottom_cb) {
    if (!g_c3d_inited) return;
    if (!g_rt_tried) rt_start();

    u64 t0 = svcGetSystemTick();
    if (g_rt_on) {
        LightEvent_Wait(&g_rt_idle);
        u64 t1 = svcGetSystemTick();
        prepare_frame(wide_3d, aspect_mode, smooth_filter, sync_draw, paused, bottom_cb);
        g_c3d_wait_ticks += t1 - t0;
        g_c3d_top_ticks += svcGetSystemTick() - t1;
        LightEvent_Signal(&g_rt_work);
        return;
    }

    /* If the emulated frame already crossed a display refresh, use it instead
     * of waiting for a second VBlank before sending the finished work. */
    u8 flags = sync_draw && C3D_FrameCounter(0) == g_present_vblank ? C3D_FRAME_SYNCDRAW : 0;
    if (!C3D_FrameBegin(flags)) return;
    u64 t1 = svcGetSystemTick();
    g_present_vblank = C3D_FrameCounter(0);
    prepare_frame(wide_3d, aspect_mode, smooth_filter, sync_draw, paused, bottom_cb);
    g_c3d_wait_ticks += t1 - t0;
    g_c3d_top_ticks += svcGetSystemTick() - t1;
    render_frame();
}

/* PERF10: the same, from the GPU worker, with the bottom screen's state the game's core had */
void c3d_present_frame_ex(int wide_3d, int aspect_mode, int smooth_filter, int sync_draw, int paused,
                          C3D_BottomDrawFn bottom_cb, int in_game, int title_cfg) {
    g_pres_in_game = in_game;
    g_pres_title_cfg = title_cfg;
    c3d_present_frame(wide_3d, aspect_mode, smooth_filter, sync_draw, paused, bottom_cb);
    g_pres_in_game = g_pres_title_cfg = -1;
}

/* the presentation thread done with the frame it was given (before the app is suspended, the
 * state reset, or anything else that must not run beside it) */
void c3d_sync(void) {
    if (!g_rt_on) return;
    u64 t0 = svcGetSystemTick();
    rt_sync();
    g_c3d_wait_ticks += svcGetSystemTick() - t0;
}

int c3d_last_draw_calls(void) { return g_stat_draws; }
int c3d_last_vertices(void)   { return g_stat_verts; }
int c3d_tex_cache_count(void) {
    int n = 0;
    for (int i = 0; i < g_tex_nslots; i++) if (g_tex_cache[i].used) n++;
    return n;
}

/* PERF12: citro3d's C3D_UpdateUniforms runs on every draw (C3D_DrawArrays and C3Di_UpdateContext)
 * and goes through its 96 float-uniform dirty bytes one by one even when nothing changed, which is
 * nearly always here (the projection is set once a frame). This front checks them four at a time
 * and skips the call when nothing is dirty. That skip leaves out nothing the real one would send:
 * the shader's own constants are only marked for sending together with the bool uniforms
 * (C3Di_DirtyUniforms and C3Di_LoadShaderUniforms set both, and only C3D_UpdateUniforms clears
 * them), so a clean bool flag means those are clean too. (Makefile: --wrap=C3D_UpdateUniforms) */
void __real_C3D_UpdateUniforms(GPU_SHADER_TYPE type);
void __wrap_C3D_UpdateUniforms(GPU_SHADER_TYPE type) {
    if (!C3D_BoolUnifsDirty[type]) {
        const uint8_t *d = (const uint8_t *)C3D_FVUnifDirty[type];
        uint32_t any = 0;
        for (int i = 0; i < C3D_FVUNIF_COUNT; i += 16) {
            uint32_t a, b, c, e;
            memcpy(&a, d + i, 4); memcpy(&b, d + i + 4, 4);
            memcpy(&c, d + i + 8, 4); memcpy(&e, d + i + 12, 4);
            any |= a | b | c | e;
        }
        for (int i = 0; i < C3D_IVUNIF_COUNT; i++) any |= C3D_IVUnifDirty[type][i];
        if (!any) return;
    }
    __real_C3D_UpdateUniforms(type);
}

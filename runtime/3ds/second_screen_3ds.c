/* Nintendo 3DS bottom screen for HMBTN-ReFarmed.
 *
 * In a game, the bottom screen is the other port's (Nerqs/HMBTN-ReFarmed-3ds, MIT): ui.c draws
 * the pages with the console's font and the game's own art (ui_art.c, ui_draw.c), and this file
 * takes the finished picture (draw_take) into a Citro3D texture and shows it full screen, from
 * the presentation thread, like c3d_renderer.c does for the top screen.
 *
 * On the title screen the bottom stays this port's: c3d_renderer.c draws the game's title art
 * (meadow, flowers, menu, credits) there, and the grazing cow and the hen below are drawn on it.
 * The title's old "SELECT: CONFIG" button and CONFIG menu are gone: SELECT goes to the game.
 *
 * The port's own 3DS options (aspect, smooth filter, A/B swap, volume, overclock, and the video
 * settings that restart the game) live here too: the "3DS" page of the gear's settings (ui.c). */
#include "second_screen_3ds.h"
#include "c3d_renderer.h"
#include "audio_3ds.h"
#include "ui.h"
#include "../psx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int config_save(const char *section, const char *key, const char *value);
extern volatile int g_3ds_restart;

/* ------------------------------------------------------------------ Morton helper */
static uint32_t ss_morton_idx(int x, int y, int tw) {
    static const uint8_t lut[8][8] = {
        { 0, 1, 4, 5, 16, 17, 20, 21 },
        { 2, 3, 6, 7, 18, 19, 22, 23 },
        { 8, 9, 12, 13, 24, 25, 28, 29 },
        { 10, 11, 14, 15, 26, 27, 30, 31 },
        { 32, 33, 36, 37, 48, 49, 52, 53 },
        { 34, 35, 38, 39, 50, 51, 54, 55 },
        { 40, 41, 44, 45, 56, 57, 60, 61 },
        { 42, 43, 46, 47, 58, 59, 62, 63 },
    };
    return (uint32_t)(((y >> 3) * (tw >> 3) + (x >> 3)) << 6) + lut[y & 7][x & 7];
}

static uint32_t g_anim_tick = 0;

/* ------------------------------------------------------------------ the menu wallpaper tile
 * (c3d_renderer.c captures the game's menu tile from VRAM and hands it over; the pages of ui.c
 * draw their own ground from the disc's art, so the tile is only kept, not drawn) */
static C3D_Tex g_bg_tex;
static bool  g_bg_ready = false;

static bool upload_bg_tile_rgba(const uint32_t *rgba, int w, int h) {
    if (!rgba || w < 16 || h < 16 || w > 128 || h > 128) return false;
    int tw = 16; while (tw < w) tw <<= 1;
    int th = 16; while (th < h) th <<= 1;
    if (g_bg_ready) { C3D_TexDelete(&g_bg_tex); g_bg_ready = false; }
    if (!C3D_TexInit(&g_bg_tex, (u16)tw, (u16)th, GPU_RGBA8)) return false;
    C3D_TexSetFilter(&g_bg_tex, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&g_bg_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    uint32_t *dst = (uint32_t *)g_bg_tex.data;
    memset(dst, 0, (size_t)tw * (size_t)th * 4);
    for (int y = 0; y < th; y++) {
        int sy = y % h;
        for (int x = 0; x < tw; x++)
            dst[ss_morton_idx(x, y, tw)] = rgba[sy * w + (x % w)];
    }
    GSPGPU_FlushDataCache(g_bg_tex.data, (u32)(tw * th * 4));
    g_bg_ready = true;
    return true;
}

static void load_cached_bg_tile(void) {
    FILE *f = fopen("sdmc:/3ds/hmbtn/menu_bg.bin", "rb");
    if (!f) return;
    uint32_t hdr[3];
    if (fread(hdr, 4, 3, f) == 3 && hdr[0] == 0x47424D48u &&
        hdr[1] >= 16 && hdr[1] <= 128 && hdr[2] >= 16 && hdr[2] <= 128) {
        size_t n = (size_t)hdr[1] * (size_t)hdr[2];
        uint32_t *buf = (uint32_t *)malloc(n * 4);
        if (buf && fread(buf, 4, n, f) == n)
            upload_bg_tile_rgba(buf, (int)hdr[1], (int)hdr[2]);
        free(buf);
    }
    fclose(f);
}

bool second_screen_3ds_has_bg_tile(void) { return g_bg_ready; }

void second_screen_3ds_set_bg_tile(const uint32_t *rgba, int w, int h) {
    if (g_bg_ready || !rgba) return;
    if (upload_bg_tile_rgba(rgba, w, h)) {
        FILE *f = fopen("sdmc:/3ds/hmbtn/menu_bg.bin", "wb");
        if (f) {
            uint32_t hdr[3] = { 0x47424D48u, (uint32_t)w, (uint32_t)h };
            fwrite(hdr, 4, 3, f);
            fwrite(rgba, 4, (size_t)w * (size_t)h, f);
            fclose(f);
        }
    }
}

/* the SELECT world map is not drawn any more (the pages have their own map from the disc's art):
 * the renderer's capture is kept, the picture dropped */
bool second_screen_3ds_has_world_map(void) { return false; }
void second_screen_3ds_set_world_map(const uint32_t *rgba, int w, int h) { (void)rgba; (void)w; (void)h; }

/* ------------------------------------------------------------------ Title screen animals */
enum {
    TITLE_COW, TITLE_CHICKEN, TITLE_ANIMAL_COUNT,
    TITLE_ANIMAL_FRAMES = 4,
    TITLE_ATLAS_W = 128, TITLE_ATLAS_H = 128,
    TITLE_COW_FRAME_H = 48, TITLE_CHICKEN_ROW = 2 * TITLE_COW_FRAME_H
};

typedef struct {
    uint32_t block_offset;
    int8_t x, y; /* Original frame offsets relative to the animal's ground position. */
} TitleAnimalFrame;

typedef struct {
    uint32_t palette_offset;
    TitleAnimalFrame frames[TITLE_ANIMAL_FRAMES];
    bool flip_x;
} TitleAnimal;

typedef struct {
    uint32_t size_flags; /* 24-bit byte count followed by the PS1 image block flags. */
    uint16_t vram_x, vram_y, width_words, height;
} TitleAnimalBlock;

/* A_FILE.BIN offsets of the farm's original 4bpp graphics, shared by NTSC-U and PT-BR.
 * The adult cow uses poses 3/57/58/59 (stand/graze right), the hen uses 0/31/32/33
 * (stand/peck left). Each pose is a single sprite. */
static const TitleAnimal g_title_animals[TITLE_ANIMAL_COUNT] = {
    [TITLE_COW] = { 0x381F78C, {
        { 0x38208AC, -22, -38 }, { 0x3822010, -22, -38 },
        { 0x38223C0, -22, -38 }, { 0x3822760, -22, -38 },
    }, true },
    [TITLE_CHICKEN] = { 0x380C504, {
        { 0x380C960, -11, -20 }, { 0x380D400, -11, -20 },
        { 0x380D4F4, -11, -22 }, { 0x380D5EC, -11, -23 },
    }, false },
};

static C3D_Tex g_animals_tex;
static Tex3DS_SubTexture g_animals_subtex[TITLE_ANIMAL_COUNT][TITLE_ANIMAL_FRAMES];
static bool g_animals_attempted = false;
static bool g_animals_ready = false;

static bool read_title_asset(uint32_t lba, uint32_t file_size, uint32_t offset,
                             void *dest, size_t size) {
    if (offset > file_size || size > file_size - offset) return false;
    uint8_t *out = dest;
    uint8_t sector[2352];

    while (size) {
        size_t start = offset % 2048;
        size_t count = 2048 - start;
        if (count > size) count = size;
        if (!cdrom_read_sector_raw(lba + offset / 2048, sector)) return false;
        memcpy(out, sector + 24 + start, count);
        offset += count;
        out += count;
        size -= count;
    }
    return true;
}

static bool decode_title_animal_rle(const uint8_t *src, size_t size, uint8_t *out,
                                    size_t length) {
    size_t written = 0;
    while (size && written < length) {
        unsigned code = *src++;
        size--;
        bool literal = code >= 128;
        size_t count = literal ? 256 - code : code;
        size_t consumed = literal ? count : 1;
        if (!count || consumed > size || count > length - written) return false;
        if (literal) memcpy(out + written, src, count);
        else memset(out + written, *src, count);
        src += consumed;
        size -= consumed;
        written += count;
    }
    return written == length && size == 0;
}

static bool load_title_animal(uint32_t lba, uint32_t file_size, int animal) {
    const TitleAnimal *asset = &g_title_animals[animal];
    TitleAnimalBlock block;
    uint16_t clut[16];
    uint32_t palette[16];
    uint32_t offset = asset->palette_offset;
    if (!read_title_asset(lba, file_size, offset, &block, sizeof block) ||
        block.size_flags != 0x06000020u || block.width_words != 16 || block.height != 1 ||
        !read_title_asset(lba, file_size, offset + sizeof block, clut, sizeof clut)) return false;

    for (int i = 0; i < 16; i++) {
        uint16_t c = clut[i];
        uint32_t r = (c & 31) * 255 / 31;
        uint32_t g = ((c >> 5) & 31) * 255 / 31;
        uint32_t b = ((c >> 10) & 31) * 255 / 31;
        palette[i] = c ? (r << 24) | (g << 16) | (b << 8) | 255u : 0;
    }

    int cell_w = animal == TITLE_COW ? 64 : 32;
    int cell_h = animal == TITLE_COW ? TITLE_COW_FRAME_H : TITLE_ATLAS_H - TITLE_CHICKEN_ROW;
    int columns = TITLE_ATLAS_W / cell_w;
    uint32_t *dst = g_animals_tex.data;
    for (int i = 0; i < TITLE_ANIMAL_FRAMES; i++) {
        uint8_t compressed[64 * TITLE_COW_FRAME_H];
        uint8_t pixels[64 * TITLE_COW_FRAME_H / 2];
        offset = asset->frames[i].block_offset;
        if (!read_title_asset(lba, file_size, offset, &block, sizeof block)) return false;
        int w = block.width_words * 4;
        int h = block.height;
        if (w == 0 || w > cell_w || h == 0 || h > cell_h ||
            block.size_flags > sizeof compressed ||
            !read_title_asset(lba, file_size, offset + sizeof block, compressed, block.size_flags) ||
            !decode_title_animal_rle(compressed, block.size_flags, pixels, w * h / 2)) return false;

        int ox = (i % columns) * cell_w;
        int oy = (i / columns) * cell_h + (animal == TITLE_COW ? 0 : TITLE_CHICKEN_ROW);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int sx = asset->flip_x ? w - 1 - x : x;
                uint8_t packed = pixels[(y * w + sx) / 2];
                int index = (packed >> (4 * (sx & 1))) & 15;
                dst[ss_morton_idx(ox + x, oy + y, TITLE_ATLAS_W)] = palette[index];
            }
        }

        g_animals_subtex[animal][i] = (Tex3DS_SubTexture){
            .width = w, .height = h,
            .left = (float)ox / TITLE_ATLAS_W, .right = (float)(ox + w) / TITLE_ATLAS_W,
            .top = 1.0f - (float)oy / TITLE_ATLAS_H,
            .bottom = 1.0f - (float)(oy + h) / TITLE_ATLAS_H,
        };
    }
    return true;
}

static void init_title_animals_tex(void) {
    g_animals_attempted = true;
    uint32_t lba, file_size;
    if (!iso_find_file("A_FILE.BIN", &lba, &file_size) ||
        !C3D_TexInit(&g_animals_tex, TITLE_ATLAS_W, TITLE_ATLAS_H, GPU_RGBA8)) return;

    C3D_TexSetFilter(&g_animals_tex, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&g_animals_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    memset(g_animals_tex.data, 0, TITLE_ATLAS_W * TITLE_ATLAS_H * 4);
    if (!load_title_animal(lba, file_size, TITLE_COW) ||
        !load_title_animal(lba, file_size, TITLE_CHICKEN)) {
        LOGW("3ds: could not read title animal sprites from A_FILE.BIN");
        C3D_TexDelete(&g_animals_tex);
        return;
    }
    C3D_TexFlush(&g_animals_tex);
    g_animals_ready = true;
}

static void draw_title_animal(int animal, int pose, int x, int y) {
    const TitleAnimalFrame *frame = &g_title_animals[animal].frames[pose];
    C2D_Image image = { &g_animals_tex, &g_animals_subtex[animal][pose] };
    if (c3d_title_dark() >= 96) return;           /* (gone with the title's fade on top, halfway down) */
    C2D_DrawImageAt(image, x + frame->x, y + frame->y, 0.45f, NULL, 1.0f, 1.0f);
}

static void draw_title_animals(void) {
    /* Defer the disc reads until the title is drawn, after the disc has been opened. */
    if (!g_animals_attempted) init_title_animals_tex();
    if (!g_animals_ready) return;

    static const uint8_t eating[] = { 1, 2, 3, 2 };
    uint32_t cow_tick = g_anim_tick % 210;
    uint32_t chicken_tick = (g_anim_tick + 37) % 145;
    int cow_pose = cow_tick < 114 ? 0 : eating[(cow_tick - 114) / 8 % 4];
    int chicken_pose = chicken_tick < 85 ? 0 : eating[(chicken_tick - 85) / 5 % 4];

    draw_title_animal(TITLE_COW, cow_pose, 52, 190);
    draw_title_animal(TITLE_CHICKEN, chicken_pose, 278, 183);
}

/* ------------------------------------------------------------------ the game's pages, from ui.c
 * ui_draw.c leaves each finished picture in a shared buffer (draw_take); here it is turned into
 * a 512x256 RGB565 texture in Morton order, as the other uploads in this file are, and drawn
 * full screen with Citro2D. */
#define UI_W 320
#define UI_H 240
static C3D_Tex g_ui_tex;
static Tex3DS_SubTexture g_ui_subtex;
static bool g_ui_ready = false;
static uint16_t g_ui_px[UI_W * UI_H];

static bool upload_ui_picture(const uint16_t *px) {
    if (!g_ui_ready) {
        if (!C3D_TexInit(&g_ui_tex, 512, 256, GPU_RGB565)) return false;
        C3D_TexSetFilter(&g_ui_tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&g_ui_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        memset(g_ui_tex.data, 0, 512 * 256 * 2);
        g_ui_subtex.width  = UI_W;
        g_ui_subtex.height = UI_H;
        g_ui_subtex.left   = 0.0f;
        g_ui_subtex.right  = (float)UI_W / 512.0f;
        g_ui_subtex.top    = 1.0f;
        g_ui_subtex.bottom = 1.0f - (float)UI_H / 256.0f;
        g_ui_ready = true;
    }
    uint16_t *dst = (uint16_t *)g_ui_tex.data;
    for (int y = 0; y < UI_H; y++)
        for (int x = 0; x < UI_W; x++)
            dst[ss_morton_idx(x, y, 512)] = px[y * UI_W + x];
    GSPGPU_FlushDataCache(g_ui_tex.data, 512 * 256 * 2);
    return true;
}

/* ------------------------------------------------------------------ the port's own options
 * (the "3DS" page of ui.c's settings; hmbtn.ini loads them through second_screen_3ds_set_option) */
int  g_ss_aspect = 0;          /* 0 automatic, 1 4:3, 2 5:3 */
int  g_ss_smooth = 0;
int  g_ss_swapab = 0;
int  g_ss_tips = 1;         /* the bottom screen's hints that go away by themselves (on: as the other port) */
int  g_ss_topclock = 0;     /* the game's clock on the top screen too (off: only the bottom screen's) */
int  g_ss_volume = 100;        /* percent */
int  g_pend_pgxp, g_pend_interp, g_pend_wide, g_pend_portraits;   /* video: on "apply and restart" */
bool g_video_dirty;

static void sync_pending_from_cfg(void) {
    g_pend_pgxp      = g_cfg.pgxp ? 1 : 0;
    g_pend_interp    = g_cfg.interp ? 1 : 0;
    g_pend_wide      = g_cfg.ws_w ? 1 : 0;
    g_pend_portraits = g_cfg.portraits ? 1 : 0;
    g_video_dirty    = false;
}

bool second_screen_3ds_set_option(const char *key, const char *val) {
    if (!key || !val) return false;
    if (!strcmp(key, "aspect3ds")) g_ss_aspect = atoi(val) % 3;
    else if (!strcmp(key, "smooth3ds")) g_ss_smooth = atoi(val) ? 1 : 0;
    else if (!strcmp(key, "swapab3ds")) g_ss_swapab = atoi(val) != 0;
    else if (!strcmp(key, "tips3ds")) g_ss_tips = atoi(val) != 0;
    else if (!strcmp(key, "topclock3ds")) { g_ss_topclock = atoi(val) != 0; g_hide_clock = !g_ss_topclock; }
    else if (!strcmp(key, "volume3ds")) {
        g_ss_volume = atoi(val);
        if (g_ss_volume < 0) g_ss_volume = 0;
        if (g_ss_volume > 100) g_ss_volume = 100;
    } else return false;
    return true;
}

int  second_screen_3ds_aspect_mode(void)   { return g_ss_aspect < 0 || g_ss_aspect > 2 ? 0 : g_ss_aspect; }
int  second_screen_3ds_smooth_filter(void) { return g_ss_smooth ? 1 : 0; }
bool second_screen_3ds_swap_ab(void)       { return g_ss_swapab != 0; }

int second_screen_3ds_opt_on(int row) {
    switch (row) {
    case SS_OPT_SMOOTH:    return g_ss_smooth ? 1 : 0;
    case SS_OPT_SWAPAB:    return g_ss_swapab ? 1 : 0;
    case SS_OPT_TOPCLOCK:  return g_ss_topclock ? 1 : 0;
    case SS_OPT_TIPS:      return g_ss_tips ? 1 : 0;
    case SS_OPT_PGXP:      return g_pend_pgxp;
    case SS_OPT_INTERP:    return g_pend_interp;
    case SS_OPT_WIDE:      return g_pend_wide;
    case SS_OPT_PORTRAITS: return g_pend_portraits;
    default: return 0;
    }
}

int second_screen_3ds_opt_later(int row) {
    switch (row) {
    case SS_OPT_PGXP:      return g_pend_pgxp != (g_cfg.pgxp ? 1 : 0);
    case SS_OPT_INTERP:    return g_pend_interp != (g_cfg.interp ? 1 : 0);
    case SS_OPT_WIDE:      return g_pend_wide != (g_cfg.ws_w ? 1 : 0);
    case SS_OPT_PORTRAITS: return g_pend_portraits != (g_cfg.portraits ? 1 : 0);
    default: return 0;
    }
}

const char *second_screen_3ds_opt_step(int row) {
    static char b[8];
    switch (row) {
    case SS_OPT_ASPECT:    return g_ss_aspect == 1 ? "4:3" : g_ss_aspect == 2 ? "5:3" : "Auto";
    case SS_OPT_VOLUME:    snprintf(b, sizeof b, "%d%%", g_ss_volume); return b;
    case SS_OPT_OVERCLOCK: snprintf(b, sizeof b, "%d%%", g_cfg.overclock); return b;
    default: return "";
    }
}

void second_screen_3ds_opt_tap(int row) {
    char v[16];
    switch (row) {
    case SS_OPT_ASPECT:
        g_ss_aspect = (g_ss_aspect + 1) % 3;
        snprintf(v, sizeof v, "%d", g_ss_aspect);
        config_save("3ds", "aspect3ds", v);
        break;
    case SS_OPT_SMOOTH:
        g_ss_smooth = !g_ss_smooth;
        config_save("3ds", "smooth3ds", g_ss_smooth ? "1" : "0");
        break;
    case SS_OPT_SWAPAB:
        g_ss_swapab = !g_ss_swapab;
        config_save("3ds", "swapab3ds", g_ss_swapab ? "1" : "0");
        break;
    case SS_OPT_TOPCLOCK:                           /* (at once: the clock routine looks at it each frame) */
        g_ss_topclock = !g_ss_topclock;
        g_hide_clock = !g_ss_topclock;
        config_save("3ds", "topclock3ds", g_ss_topclock ? "1" : "0");
        break;
    case SS_OPT_TIPS:
        g_ss_tips = !g_ss_tips;
        config_save("3ds", "tips3ds", g_ss_tips ? "1" : "0");
        break;
    case SS_OPT_VOLUME:
        g_ss_volume = (g_ss_volume + 25) % 125;
        audio_3ds_set_volume(g_ss_volume / 100.0f);
        snprintf(v, sizeof v, "%d", g_ss_volume);
        config_save("3ds", "volume3ds", v);
        break;
    case SS_OPT_OVERCLOCK:
        /* PERF2: 200/250/300 -- below 200% heavy scenes (near the river) take 3 VBlank per frame
         * and the interpolation turns off (runtime/3ds/pesquisa/PERF2.md); 100% is no longer an
         * option, so a tap cannot save it to the ini (main.c floors it at 200% all the same). */
        g_cfg.overclock = g_cfg.overclock < 250 ? 250 : g_cfg.overclock < 300 ? 300 : 200;
        snprintf(v, sizeof v, "%d", g_cfg.overclock);
        config_save("video", "overclock", v);
        break;
    case SS_OPT_PGXP:      g_pend_pgxp = !g_pend_pgxp; g_video_dirty = true; break;
    case SS_OPT_INTERP:    g_pend_interp = !g_pend_interp; g_video_dirty = true; break;
    case SS_OPT_WIDE:      g_pend_wide = !g_pend_wide; g_video_dirty = true; break;
    case SS_OPT_PORTRAITS: g_pend_portraits = !g_pend_portraits; g_video_dirty = true; break;
    case SS_OPT_APPLY:
        if (g_video_dirty) {
            config_save("video", "upscale", "2");
            config_save("video", "pgxp", g_pend_pgxp ? "1" : "0");
            config_save("video", "perspective", g_pend_pgxp ? "1" : "0");
            config_save("video", "interp", g_pend_interp ? "1" : "0");
            config_save("video", "widescreen", g_pend_wide ? "5:3" : "off");
            config_save("video", "portraits", g_pend_portraits ? "1" : "0");
            g_3ds_restart = 1;
        }
        break;
    default: break;
    }
}

bool second_screen_3ds_title_cfg_open(void) { return false; }   /* (the title's CONFIG menu is gone) */

/* ------------------------------------------------------------------ Lifecycle */
void second_screen_3ds_init(void) {
    sync_pending_from_cfg();
    g_hide_clock = !g_ss_topclock;
    if (g_ss_volume != 100) audio_3ds_set_volume(g_ss_volume / 100.0f);
    load_cached_bg_tile();
}

void second_screen_3ds_shutdown(void) {
    if (g_bg_ready) { C3D_TexDelete(&g_bg_tex); g_bg_ready = false; }
    if (g_animals_ready) { C3D_TexDelete(&g_animals_tex); g_animals_ready = false; }
    g_animals_attempted = false;
    if (g_ui_ready) { C3D_TexDelete(&g_ui_tex); g_ui_ready = false; }
}

/* ------------------------------------------------------------------ Main Draw */
void second_screen_3ds_draw(C3D_RenderTarget *bottom) {
    g_anim_tick++;

    /* The title screen: c3d_renderer.c drew the game's title art there; the animals on it */
    if (c3d_is_title_screen()) {
        if (c3d_title_shown()) draw_title_animals();    /* (with the art: black with the top) */
        return;
    }

    /* The memory card screens, loading or saving: their wallpaper (c3d_renderer.c) */
    if (c3d_card_screen()) return;

    /* Before the game's pages exist (the boot splash screens): black, as before */
    if (!ui_in_game()) {
        C2D_TargetClear(bottom, C2D_Color32(0, 0, 0, 255));
        return;
    }

    /* In a game: the pages of ui.c, as a texture (the painter redraws only when something changed) */
    if (draw_take(g_ui_px) && !upload_ui_picture(g_ui_px))
        LOGW("3ds: no room for the bottom screen's texture");
    if (g_ui_ready) {
        C2D_Image image = { &g_ui_tex, &g_ui_subtex };
        C2D_DrawImageAt(image, 0, 0, 0.5f, NULL, 1.0f, 1.0f);
    } else {
        C2D_TargetClear(bottom, C2D_Color32(0, 0, 0, 255));
    }
}
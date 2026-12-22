/* The game's own art for the bottom screen, read from the player's disc image (A_FILE.BIN): its
 * letters, icons, windows' ground, the map of each season and the people's portraits.
 *
 * Most of it is in packs: 0D 10, how many, then for each picture its size and how it is packed
 * (u32), where it goes in VRAM (u16 x, y, w, h) and the data.  They are unpacked to a copy of the
 * part of VRAM they belong to (columns 768-1023), so the game's texture coordinates work here.
 *
 * From Nerqs/HMBTN-ReFarmed-3ds (MIT, (c) 2026 Gabriel Bigardi, DarkSpartan); adapted to this
 * port: there is no .cue/.bin on the SD here, so the sectors come from the game's own data
 * (runtime/cdrom.c: the HarvestMoonBTN.pak data pack, or a disc image) through
 * cdrom_read_sector_raw / iso_find_file, which is thread-safe (a LightLock: the painter runs
 * beside the game); the other port's disc_patch is dropped: this build's data already has the
 * PT text. */
#include <stdlib.h>
#include "ui.h"

#define FONT_PACK 0x0u
#define COMMON_PACK 0x263DCu
#define ICON_PACK 0x7EC6574u
#define MAP_PACK(season) (0x3D17400u + (u32)(season) * 0xE800u)

static u32 first;                                       /* A_FILE.BIN's first sector */
static u32 starts[6];                                   /* where its first files start */
static u16 *art;                                        /* 256 x 512: VRAM from column 768 */
static struct { s16 x, y, w, h; u16 cx, cy; } pieces[360];   /* 4-bit pictures and their palettes */
static int n_pieces;
bool art_ready;

static bool sector(u32 lba, u8 *out) {
    static u8 raw[2352];
    if (!cdrom_read_sector_raw(lba, raw)) return false;
    memcpy(out, raw + 24, 2048);
    return true;
}

bool art_read(u32 at, void *out, u32 n) {
    static u8 s[2048];
    u8 *o = out;
    while (n) {
        u32 in = at & 2047, k = 2048 - in < n ? 2048 - in : n;
        if (!first || !sector(first + (at >> 11), s)) return false;
        memcpy(o, s + in, k);
        o += k; at += k; n -= k;
    }
    return true;
}
bool art_file(int file, u32 at, void *out, u32 n) { return art_read(starts[file] + at, out, n); }

static u32 word(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u16 half(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

/* this port: the game's data is already open (the painter waits for g_cdrom_ready): the ISO's
 * own lookup finds the two files, as the game's boot does (runtime/main.c's load_exe) */
static bool find_disc(void) {
    static u8 s[2048];
    u32 bin = 0, hdt = 0, size;
    if (!iso_find_file("A_FILE.BIN", &bin, &size) || !iso_find_file("A_FILE.HDT", &hdt, &size)) {
        LOGW("the bottom screen's art: A_FILE.BIN / A_FILE.HDT not found in %s", g_cfg.disc_path);
        return false;
    }
    if (!sector(hdt, s)) return false;
    for (int i = 0; i < 6; i++) starts[i] = word(s + i * 4);
    first = bin;
    return true;
}

/* unpack into a picture of `stride` halfwords a row whose corner is x0, y0 in VRAM */
static bool unpack(const u8 *b, u32 size, u16 *out, int x0, int y0, int stride, int rows, bool keep) {
    if (size < 4 || b[0] != 0x0D || b[1] != 0x10) return false;
    int n = half(b + 2), pal_x = 0, pal_y = 0;
    u32 p = 4;
    for (int k = 0; k < n && p + 12 <= size; k++) {
        u32 s = word(b + p), fl = s >> 24, q = p + 12;
        int x = half(b + p + 4), y = half(b + p + 6), w = half(b + p + 8), h = half(b + p + 10);
        s &= 0xFFFFFF;
        p = q + ((s + 3) & ~3u);
        if (p > size + 3) return false;
        bool fits = x >= x0 && x + w <= x0 + stride && y >= y0 && y + h <= y0 + rows;
        if (h == 1 && w == 16) { pal_x = x; pal_y = y; }
        else if (keep && n_pieces < 360 && w <= 32) {
            pieces[n_pieces].x = (s16)x; pieces[n_pieces].y = (s16)y; pieces[n_pieces].w = (s16)w; pieces[n_pieces].h = (s16)h;
            pieces[n_pieces].cx = (u16)pal_x; pieces[n_pieces++].cy = (u16)pal_y;
        }
        if (!fits) continue;
        u8 *o = (u8 *)(out + (y - y0) * stride + (x - x0));
        int row = stride * 2, total = w * 2 * h, run = 0, v = 0;
        bool rep = false;
        for (int i = 0; i < total && q < size; i++) {
            int ax, ay;
            if (fl & 8) { ax = i / h; ay = i % h; } else { ax = i % (w * 2); ay = i / (w * 2); }
            if (fl & 4) v = b[q++];
            else {
                if (!run) {
                    int c = b[q++];
                    rep = c < 128;
                    run = rep ? c : 256 - c;
                    if (!run) return false;
                    if (rep) v = b[q++];
                }
                if (!rep) v = b[q++];
                run--;
            }
            o[ay * row + ax] = (u8)v;
        }
    }
    return true;
}

static bool load_pack(u32 at, u32 size) {
    u8 *b = malloc(size);
    bool ok = b && art_read(at, b, size) && unpack(b, size, art, 768, 0, 256, 512, true);
    free(b);
    return ok;
}

static inline u16 c565(u16 c) { return (u16)((c & 31) << 11 | (c >> 5 & 31) << 6 | (c >> 10 & 31)); }

bool art_start(void) {
    art = calloc(256 * 512, 2);
    if (!art || !find_disc()) return false;
    art_ready = load_pack(FONT_PACK, 0x8000) & load_pack(COMMON_PACK, 0x10000) & load_pack(ICON_PACK, 0x18000);
    if (!art_ready) LOGW("the bottom screen's art was not found where it should be");
    return art_ready;
}

/* ------------------------------------------------------------------ pictures */
/* the 4-bit picture whose corner is at texel u, v of a page */
void art_icon(int x, int y, int page_x, int page_y, int u, int v) {
    if (!art_ready) return;
    for (int i = 0; i < n_pieces; i++) {
        if (pieces[i].x != page_x + u / 4 || pieces[i].y != page_y + v) continue;
        const u16 *pal = art + pieces[i].cy * 256 + pieces[i].cx - 768;
        int w = pieces[i].w * 4, h = pieces[i].h;
        draw_check_box(x, y, w, h, "icon");
        for (int j = 0; j < h; j++)
            for (int k = 0; k < w; k++) {
                u16 c = pal[art[(pieces[i].y + j) * 256 + pieces[i].x - 768 + k / 4] >> (k & 3) * 4 & 15];
                if (c) draw_dot(x + k, y + j, c565(c));
            }
        return;
    }
}

/* an icon made small, s x s: each dot the mean of its part of the picture (seen if half of it is) */
void art_icon_small(int x, int y, int s, int page_x, int page_y, int u, int v) {
    if (!art_ready || s < 1) return;
    for (int i = 0; i < n_pieces; i++) {
        if (pieces[i].x != page_x + u / 4 || pieces[i].y != page_y + v) continue;
        const u16 *pal = art + pieces[i].cy * 256 + pieces[i].cx - 768;
        int w = pieces[i].w * 4, h = pieces[i].h;
        for (int b = 0; b < s; b++)
            for (int a = 0; a < s; a++) {
                int r = 0, g = 0, bl = 0, n = 0, all = 0;
                for (int j = b * h / s; j < (b + 1) * h / s; j++)
                    for (int k = a * w / s; k < (a + 1) * w / s; k++, all++) {
                        u16 c = pal[art[(pieces[i].y + j) * 256 + pieces[i].x - 768 + k / 4] >> (k & 3) * 4 & 15];
                        if (c) { r += c & 31; g += c >> 5 & 31; bl += c >> 10 & 31; n++; }
                    }
                if (n * 2 >= all && n) draw_dot(x + a, y + b, c565((u16)(r / n | g / n << 5 | bl / n << 10)));
            }
        return;
    }
}

/* where an icon's drawing is in its picture (its dots that are not see-through): false, no such icon */
bool art_icon_box(int page_x, int page_y, int u, int v, int *x0, int *y0, int *x1, int *y1) {
    if (!art_ready) return false;
    for (int i = 0; i < n_pieces; i++) {
        if (pieces[i].x != page_x + u / 4 || pieces[i].y != page_y + v) continue;
        const u16 *pal = art + pieces[i].cy * 256 + pieces[i].cx - 768;
        int w = pieces[i].w * 4, h = pieces[i].h;
        *x0 = w; *y0 = h; *x1 = -1; *y1 = -1;
        for (int j = 0; j < h; j++)
            for (int k = 0; k < w; k++)
                if (pal[art[(pieces[i].y + j) * 256 + pieces[i].x - 768 + k / 4] >> (k & 3) * 4 & 15]) {
                    if (k < *x0) *x0 = k;
                    if (k > *x1) *x1 = k;
                    if (j < *y0) *y0 = j;
                    if (j > *y1) *y1 = j;
                }
        return *x1 >= 0;
    }
    return false;
}

/* the menus' ground: hens and hats */
void art_ground(int x0, int y0, int w, int h) {
    static const struct { u8 u, v; u16 cy; } tile[4] = { { 20, 61, 152 }, { 68, 60, 131 }, { 92, 59, 131 }, { 44, 62, 152 } };
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++) {
            int t = (x / 24 & 1) | (y / 24 & 1) << 1, u = tile[t].u + x % 24, v = tile[t].v + y % 24;
            u16 c = !art_ready ? 0x7BDE : art[tile[t].cy * 256 + 64 + (art[v * 256 + 64 + u / 4] >> (u & 3) * 4 & 15)];
            draw_dot(x, y, c565(c));
        }
}

/* ------------------------------------------------------------------ the game's letters */
/* how much ink: the font's palette goes from black to white */
static int letter_dot(int g, int x, int y) {
    int n = art[(g >> 4) * 12 * 256 + y * 256 + 128 + (g & 15) * 2 + x / 4] >> (x & 3) * 4 & 15;
    if (!n) return 0;
    u16 c = art[254 * 256 + 128 + n];
    int light = (c & 31) + (c >> 5 & 31) + (c >> 10 & 31);
    return light > 80 ? 0 : 15 - light * 15 / 93;
}

enum { NO_MARK, ACUTE, GRAVE, CIRC, TILDE, CEDIL };
static int letter(u32 code, int *mark) {
    static const struct { u16 code; char base; u8 mark; } more[] = {
        { 0xE1, 'a', ACUTE }, { 0xE0, 'a', GRAVE }, { 0xE2, 'a', CIRC }, { 0xE3, 'a', TILDE }, { 0xE7, 'c', CEDIL }, { 0xE9, 'e', ACUTE },
        { 0xEA, 'e', CIRC }, { 0xED, 'i', ACUTE }, { 0xF3, 'o', ACUTE }, { 0xF4, 'o', CIRC }, { 0xF5, 'o', TILDE }, { 0xFA, 'u', ACUTE },
        { 0xC1, 'A', ACUTE }, { 0xC3, 'A', TILDE }, { 0xC7, 'C', CEDIL }, { 0xC9, 'E', ACUTE }, { 0xCA, 'E', CIRC }, { 0xD3, 'O', ACUTE },
        { 0xD4, 'O', CIRC }, { 0xDA, 'U', ACUTE }, { 0xCD, 'I', ACUTE }, { 0xD5, 'O', TILDE },
    };
    static const struct { char ch; u8 g; } signs[] = { { '-', 0x69 }, { '?', 0x62 }, { '!', 0x63 }, { ':', 0x66 }, { ';', 0x67 }, { '+', 0x68 }, { '(', 0x6A },
        { ')', 0x6B }, { '.', 0x6C }, { '/', 0x71 }, { '~', 0x74 }, { '_', 0x75 }, { '&', 0x76 }, { ',', 0x8C }, { '\'', 0x8D }, { '"', 0x8E }, { '%', 0x8F } };
    *mark = NO_MARK;
    if (code >= 0xC0) for (u32 i = 0; i < sizeof more / sizeof *more; i++) if (more[i].code == code) { *mark = more[i].mark; code = (u8)more[i].base; break; }
    if (code >= 'A' && code <= 'Z') return (int)code - 'A';
    if (code >= 'a' && code <= 'z') return 0x20 + (int)code - 'a';
    if (code >= '0' && code <= '9') return 0x40 + (int)code - '0';
    for (u32 i = 0; i < sizeof signs / sizeof *signs; i++) if ((u32)(u8)signs[i].ch == code) return signs[i].g;
    return -1;
}

/* the columns a letter uses (they are drawn close together, not 8 apart) */
static void letter_span(int g, int *a, int *b) {
    static u8 known[160][2];
    if (!known[g][1]) {
        int lo = 8, hi = 0;
        for (int x = 0; x < 8; x++)
            for (int y = 0; y < 12; y++) if (letter_dot(g, x, y) > 4) { if (x < lo) lo = x; if (x >= hi) hi = x + 1; }
        if (lo >= hi) { lo = 0; hi = 4; }
        known[g][0] = (u8)lo; known[g][1] = (u8)hi;
    }
    *a = known[g][0]; *b = known[g][1];
}

static const u8 marks[6][3][5] = { { { 0 } },
    { { 0, 0, 0, 1, 0 }, { 0, 0, 1, 0, 0 } }, { { 0, 1, 0, 0, 0 }, { 0, 0, 1, 0, 0 } }, { { 0, 0, 1, 0, 0 }, { 0, 1, 0, 1, 0 } },
    { { 0, 1, 1, 0, 1 }, { 1, 0, 1, 1, 0 } }, { { 0, 0, 1, 0, 0 }, { 0, 0, 0, 1, 0 }, { 0, 0, 1, 0, 0 } } };

int art_width_n(const char *s, int n) {             /* of its first n bytes, at scale 1 */
    int w = 0;
    for (const char *end = s + n; s < end && *s;) {
        u32 code;
        ssize_t len = decode_utf8(&code, (const u8 *)s);
        if (len <= 0) { s++; continue; }
        s += len;
        int mark, a = 0, b = 3, k = letter(code, &mark);
        if (k >= 0) letter_span(k, &a, &b);
        w += b - a + 1;
    }
    return w;
}
int art_width(const char *s) { return art_width_n(s, (int)strlen(s)); }

/* Letters at 2x drawn smoothed, not as blocks (the header's clock: the game has no bigger letters or
 * digits than its 12-dot font; the HUD clock's own digits are 9 high): 1 EPX (Scale2x) on the ink,
 * the diagonals made steps of one dot; 2 the ink interpolated and made sharp again */
int art_smooth;

static int ink_at(int g, int x, int y) { return x < 0 || x > 7 || y < 0 || y > 11 ? 0 : letter_dot(g, x, y); }

static int ink2(int g, int x, int y) {              /* x, y: of the 2x picture, from the glyph cell's left */
    int sx = x >> 1, sy = y >> 1;
    if (art_smooth == 1) {
        int p = ink_at(g, sx, sy), a = ink_at(g, sx, sy - 1), b = ink_at(g, sx + 1, sy), c = ink_at(g, sx - 1, sy), d = ink_at(g, sx, sy + 1);
        bool A = a > 4, B = b > 4, C = c > 4, D = d > 4;
        switch ((x & 1) | (y & 1) << 1) {
        case 0: return C == A && C != D && A != B ? (a > c ? a : c) : p;
        case 1: return A == B && A != C && B != D ? (a > b ? a : b) : p;
        case 2: return D == C && D != B && C != A ? (d > c ? d : c) : p;
        default: return B == D && B != A && D != C ? (b > d ? b : d) : p;
        }
    }
    /* the middle of the 2x dot in the glyph's dots: x / 2 - 0.25 or + 0.25, the 4 around weighed */
    int x0 = x & 1 ? sx : sx - 1, y0 = y & 1 ? sy : sy - 1, wx0 = x & 1 ? 3 : 1, wy0 = y & 1 ? 3 : 1;
    int v = (ink_at(g, x0, y0) * wx0 + ink_at(g, x0 + 1, y0) * (4 - wx0)) * wy0
          + (ink_at(g, x0, y0 + 1) * wx0 + ink_at(g, x0 + 1, y0 + 1) * (4 - wx0)) * (4 - wy0);   /* 16ths */
    v = (v - 120) * 2 / 16 + 8;                      /* (sharp again: twice the contrast around the middle) */
    return v < 0 ? 0 : v > 15 ? 15 : v;
}

/* y: the top of the capitals; they are 10 high; returns the width */
int art_text(int x, int y, int scale, int align, u16 colour, int max_w, const char *s) {
    if (!art_ready) return draw_text(x, y - 2, 8 + 6 * scale, align, colour, max_w, s);
    const char *whole = s;
    s16 g[96]; u8 m[96];
    int n = 0, w = 0;
    while (*s && n < 96) {
        u32 code;
        ssize_t len = decode_utf8(&code, (const u8 *)s);
        if (len <= 0) { s++; continue; }
        s += len;
        int mark, a = 0, b = 3, k = letter(code, &mark);
        if (k >= 0) letter_span(k, &a, &b);
        int adv = (b - a + 1) * scale;
        if (max_w && w + adv > max_w) break;
        g[n] = (s16)k; m[n++] = (u8)mark;
        w += adv;
    }
    if (align == CENTER) x -= w / 2;
    if (align == RIGHT) x -= w;
    draw_check_box(x, y, w - scale, 11 * scale, whole);
    for (int i = 0; i < n; i++) {
        int a = 0, b = 3;
        if (g[i] >= 0) {
            letter_span(g[i], &a, &b);
            bool dotless = m[i] && g[i] == 0x28;
            for (int j = 0; j < 12 * scale; j++)
                for (int k = 0; k < (b - a) * scale; k++) {
                    int d = dotless && j / scale < 4 ? 0 : scale == 2 && art_smooth ? ink2(g[i], a * 2 + k, j) : letter_dot(g[i], a + k / scale, j / scale);
                    if (d) draw_blend(x + k, y + j, colour, d);
                }
            if (m[i]) {
                int top = m[i] == CEDIL ? 10 : g[i] < 0x20 ? -3 : 1, left = (b - a - 5) / 2;
                for (int j = 0; j < 3 * scale; j++)
                    for (int k = 0; k < 5 * scale; k++)
                        if (marks[m[i]][j / scale][k / scale]) draw_blend(x + left * scale + k, y + top * scale + j, colour, 15);
            }
        }
        x += (b - a + 1) * scale;
    }
    return w;
}

/* ------------------------------------------------------------------ the map, the people */
/* 320 x 176, as the game shows it for this season */
static u16 *map_px;
static int map_season = -1;
static u16 *map_tmp;

const u16 *art_map(int season) {
    if (season == map_season) return map_px;
    if (!map_px) map_px = malloc(320 * 176 * 2);
    if (!map_tmp) map_tmp = malloc(128 * 256 * 2);
    u8 *b = malloc(0xE800);
    static u16 pal[256];
    bool ok = map_px && map_tmp && b && art_read(MAP_PACK(season), b, 0xE800);
    ok = ok && unpack(b, 0xE800, map_tmp, 896, 256, 128, 256, false) && unpack(b, 0xE800, pal, 0, 492, 256, 1, false);
    free(b);
    if (!ok) return NULL;
    for (int y = 0; y < 176; y++)
        for (int x = 0; x < 320; x++) {
            int vx, vy;                                 /* halfword column and row in the copy */
            if (x < 256) { vx = x / 2; vy = y; }
            else if (y < 80) { vx = (x - 256) / 2; vy = 176 + y; }
            else if (y < 160) { vx = 32 + (x - 256) / 2; vy = 176 + y - 80; }
            else { vx = 64 + (x - 256) / 2; vy = 240 + y - 160; }
            map_px[y * 320 + x] = c565(pal[map_tmp[vy * 128 + vx] >> (x & 1) * 8 & 255]);
        }
    map_season = season;
    return map_px;
}

/* a person's head, 24 x 24, made from the first of their portraits; 0 = clear */
#define HEADS 40
static struct { u16 face; bool tried, ok; u16 px[24 * 24]; } heads[HEADS];
const u16 *art_head(int face) {
    static u8 b[6144];
    static u16 px[40 * 80], pal[256];
    int k = 0;
    while (k < HEADS && heads[k].tried && heads[k].face != face) k++;
    if (k == HEADS) return NULL;
    if (heads[k].tried) return heads[k].ok ? heads[k].px : NULL;
    heads[k].tried = true;
    heads[k].face = (u16)face;
    if (!art_file(1, (u32)face * 6144u, b, sizeof b)) return NULL;
    int px_x = half(b + 4), px_y = half(b + 6), pal_x = 0, pal_y = 0;      /* the palette and the picture, in any order */
    for (u32 p = 4, i = 0; i < half(b + 2) && p + 12 < sizeof b; i++, p += 12 + (((word(b + p) & 0xFFFFFF) + 3) & ~3u)) {
        if (half(b + p + 10) == 1) { pal_x = half(b + p + 4); pal_y = half(b + p + 6); }
        else { px_x = half(b + p + 4); px_y = half(b + p + 6); }
    }
    memset(px, 0, sizeof px);
    if (!unpack(b, sizeof b, px, px_x, px_y, 40, 80, false) || !unpack(b, sizeof b, pal, pal_x, pal_y, 256, 1, false)) return NULL;
    const u8 *dot = (const u8 *)px;
    int top = 0;
    for (; top < 24; top++) {
        int some = 0;
        for (int x = 0; x < 80; x++) some += pal[dot[top * 80 + x]] != 0;
        if (some > 4) break;
    }
    for (int y = 0; y < 24; y++)
        for (int x = 0; x < 24; x++) {
            int r = 0, g = 0, l = 0, n = 0, all = 0;
            for (int j = top + y * 54 / 24; j < top + (y + 1) * 54 / 24 && j < 80; j++)
                for (int i = 13 + x * 54 / 24; i < 13 + (x + 1) * 54 / 24; i++, all++) {
                    u16 c = pal[dot[j * 80 + i]];
                    if (!c) continue;
                    r += c & 31; g += c >> 5 & 31; l += c >> 10 & 31; n++;
                }
            heads[k].px[y * 24 + x] = n * 2 > all ? (u16)((r / n) << 11 | (g / n) << 6 | (l / n) | 0x20) : 0;
        }
    heads[k].ok = true;
    return heads[k].px;
}

/* a thing's own picture: a sector of A_FILE.BIN each, which from 0x100 is a pack of a palette, the thing
 * broken on the ground and the thing as it is, in either order (800D6A94 loads it when it is carried).
 * The tables before it say which: first picture of the first animation -> its piece -> a rectangle. */
#define ITEM_PICTURES 0x3C19000u
const u16 *art_item(int item, int *w, int *h) {
    static struct { bool tried; u8 w, h; u16 *px; } kept[TASTE_ITEMS];
    static u8 b[2048];
    static u16 px[8 * 32], pal[16];
    if (item <= 0 || item >= TASTE_ITEMS) return NULL;
    if (!kept[item].tried) {
        kept[item].tried = true;
        if (!art_read(ITEM_PICTURES + (u32)item * 2048u, b, sizeof b)) return NULL;
        const u8 *k = b + 0x100;
        u32 size = sizeof b - 0x100;
        int x = 0, y = 0, pw = 0, ph = 0, pal_x = -1, pal_y = 0;
        u32 at = word(b + 28) + 2;                      /* 800D6BAC */
        if (at > sizeof b - 2) return NULL;
        if ((at = word(b + 32) + half(b + at)) > sizeof b - 2) return NULL;
        if ((at = word(b + 20) + half(b + at) * 4u) > sizeof b - 4) return NULL;
        if ((at = word(b + 24) + half(b + at + 2) + half(b + at) * 12u - 12) > sizeof b - 2) return NULL;
        if ((at = word(b + 16) + half(b + at) * 8u) > sizeof b - 8) return NULL;
        int want_x = half(b + at), want_y = half(b + at + 2);
        if (k[0] != 0x0D || k[1] != 0x10) return NULL;
        for (u32 p = 4, i = 0; i < half(k + 2) && p + 12 < size; i++, p += 12 + (((word(k + p) & 0xFFFFFF) + 3) & ~3u)) {
            if (half(k + p + 10) == 1) { pal_x = half(k + p + 4); pal_y = half(k + p + 6); }
            else if (half(k + p + 4) == want_x && half(k + p + 6) == want_y) { x = half(k + p + 4); y = half(k + p + 6); pw = half(k + p + 8); ph = half(k + p + 10); }
        }
        if (pal_x < 0 || pw < 1 || pw > 8 || ph < 1 || ph > 32) return NULL;
        memset(px, 0, sizeof px);
        if (!unpack(k, size, px, x, y, 8, 32, false) || !unpack(k, size, pal, pal_x, pal_y, 16, 1, false)) return NULL;
        u16 *o = calloc(32 * 32, 2);
        if (!o) return NULL;
        for (int j = 0; j < ph; j++)
            for (int i = 0; i < pw * 4; i++) o[j * 32 + i] = pal[px[j * 8 + i / 4] >> (i & 3) * 4 & 15];
        kept[item].px = o;
        kept[item].w = (u8)(pw * 4);
        kept[item].h = (u8)ph;
    }
    *w = kept[item].w;
    *h = kept[item].h;
    return kept[item].px;
}

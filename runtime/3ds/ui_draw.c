/* Drawing for the bottom screen, by the processor: only when something on it changes.
 * The letters come from the console's own font (accents included).
 * From Nerqs/HMBTN-ReFarmed-3ds (MIT, (c) 2026 Gabriel Bigardi, DarkSpartan); adapted to this
 * port: draw_show() no longer writes the bottom framebuffer (here the bottom screen is a
 * Citro3D render target redrawn by the presentation thread): it leaves the finished picture in
 * a shared buffer that second_screen_3ds.c takes with draw_take() and uploads to a texture. */
#include "ui.h"

#define W 320
#define H 240
static u16 px[W * H];
static CFNT_s *font;

/* this port: the last complete picture, for the presentation thread (second_screen_3ds.c) */
static u16 ready[W * H];
static volatile bool ready_flag;
static LightLock g_ready_lock;

/* nothing is drawn outside of this */
static int cx0, cy0, cx1 = W, cy1 = H;
void draw_clip(int x, int y, int w, int h) { cx0 = x < 0 ? 0 : x; cy0 = y < 0 ? 0 : y; cx1 = x + w > W ? W : x + w; cy1 = y + h > H ? H : y + h; }
void draw_unclip(void) { draw_clip(0, 0, W, H); }
static inline bool inside(int x, int y) { return x >= cx0 && x < cx1 && y >= cy0 && y < cy1; }

/* testing, boxes = 1 in hmbtn.ini: says what leaves the window its middle is in */
bool draw_check;
static struct { s16 x, y, w, h; } wins[128];
static int n_wins;
void draw_check_start(void) { n_wins = 0; }
void draw_check_window(int x, int y, int w, int h) { if (draw_check && n_wins < 128) { wins[n_wins].x = (s16)x; wins[n_wins].y = (s16)y; wins[n_wins].w = (s16)w; wins[n_wins++].h = (s16)h; } }
void draw_check_box(int x, int y, int w, int h, const char *what) {
    if (!draw_check) return;
    int best = -1, mx = x + w / 2, my = y + h / 2;
    for (int i = 0; i < n_wins; i++)
        if (mx >= wins[i].x && mx < wins[i].x + wins[i].w && my >= wins[i].y && my < wins[i].y + wins[i].h && (best < 0 || wins[i].w * wins[i].h <= wins[best].w * wins[best].h)) best = i;
    if (best < 0) { LOGI("ui box: nowhere: %d,%d %dx%d %s", x, y, w, h, what); return; }
    int l = x - wins[best].x - 2, t = y - wins[best].y - 2, rr = wins[best].x + wins[best].w - 2 - x - w, u = wins[best].y + wins[best].h - 2 - y - h;
    if (l < 0 || t < 0 || rr < 0 || u < 0) LOGI("ui box: left %d top %d right %d bottom %d: %d,%d %dx%d in %d,%d %dx%d %s", l, t, rr, u, x, y, w, h, wins[best].x, wins[best].y, wins[best].w, wins[best].h, what);
}

bool draw_start(void) {
    LightLock_Init(&g_ready_lock);
    if (R_FAILED(fontEnsureMapped())) return false;
    font = fontGetSystemFont();
    return font != NULL;
}

void draw_rect(int x, int y, int w, int h, u16 colour) {
    int x1 = x + w > cx1 ? cx1 : x + w, y1 = y + h > cy1 ? cy1 : y + h;
    for (int j = y < cy0 ? cy0 : y; j < y1; j++)
        for (int i = x < cx0 ? cx0 : x; i < x1; i++) px[j * W + i] = colour;
}

void draw_clear(u16 colour) { draw_rect(0, 0, W, H, colour); }

void draw_box(int x, int y, int w, int h, int r, u16 colour) {
    for (int j = 0; j < h; j++) {
        int d = j < r ? r - j : j >= h - r ? j - (h - r - 1) : 0, in = 0;
        if (d) while (in < r && (r - in) * (r - in) + d * d > r * r + r) in++;
        draw_rect(x + in, y + j, w - 2 * in, 1, colour);
    }
}

u16 draw_mix(u16 a, u16 b, int t) {       /* t 0..15: a to b */
    int r = (a >> 11) * (15 - t) + (b >> 11) * t, g = (a >> 5 & 63) * (15 - t) + (b >> 5 & 63) * t;
    int l = (a & 31) * (15 - t) + (b & 31) * t;
    return (u16)(r / 15 << 11 | g / 15 << 5 | l / 15);
}

/* how much ink (0-15) the font's picture has at x, y: 4 bits a pixel, in 8x8 tiles of Z order */
static int ink(const u8 *sheet, int sw, int x, int y) {
    int z = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3;
    int at = ((y >> 3) * (sw >> 3) + (x >> 3)) * 64 + z;
    return sheet[at >> 1] >> (at & 1) * 4 & 15;
}

/* letters already made smaller */
#define CELL 24
typedef struct { u32 code; u8 size, w, adv, a[CELL * CELL]; s8 left; } Glyph;
static Glyph cache[160];

static const Glyph *glyph(u32 code, int size) {
    Glyph *g = &cache[(code * 31 + (u32)size * 7) % 160];
    if (g->code == code && g->size == size) return g;
    TGLP_s *t = fontGetGlyphInfo(font);
    int n = fontGlyphIndexFromCodePoint(font, code), per = t->nRows * t->nLines;
    charWidthInfo_s *cw = fontGetCharWidthInfo(font, n);
    const u8 *sheet = fontGetGlyphSheetTex(font, n / per);
    int gx = n % per % t->nRows * (t->cellWidth + 1) + 1, gy = n % per / t->nRows * (t->cellHeight + 1) + 1;
    float s = (float)t->cellHeight / (float)size;
    memset(g, 0, sizeof *g);
    g->code = code;
    g->size = (u8)size;
    g->w = (u8)((float)cw->glyphWidth / s + 0.99f);
    if (g->w > CELL) g->w = CELL;
    g->adv = (u8)((float)cw->charWidth / s + 0.5f);
    g->left = (s8)((float)cw->left / s + 0.5f);
    for (int y = 0; y < size && y < CELL; y++)
        for (int x = 0; x < g->w; x++) {
            int sum = 0;
            for (int k = 0; k < 16; k++) {
                int sx = (int)(((float)x + (float)(k & 3) / 4 + 0.125f) * s);
                int sy = (int)(((float)y + (float)(k >> 2) / 4 + 0.125f) * s);
                if (sx < cw->glyphWidth && sy < t->cellHeight) sum += ink(sheet, t->sheetWidth, gx + sx, gy + sy);
            }
            sum = sum * 5 / 64;             /* a little darker: small letters get thin */
            g->a[y * CELL + x] = (u8)(sum > 15 ? 15 : sum);
        }
    return g;
}

int draw_text(int x, int y, int size, int align, u16 colour, int max_w, const char *s) {
    u32 code[96];
    int n = 0, w = 0;
    while (*s && n < 96) {
        ssize_t len = decode_utf8(&code[n], (const u8 *)s);
        if (len <= 0) { s++; continue; }
        s += len;
        int adv = glyph(code[n], size)->adv;
        if (max_w && w + adv > max_w) break;
        w += adv;
        n++;
    }
    if (align == CENTER) x -= w / 2;
    if (align == RIGHT) x -= w;
    for (int i = 0; i < n; i++) {
        const Glyph *g = glyph(code[i], size);
        for (int j = 0; j < size && j < CELL; j++)
            for (int k = 0; k < g->w; k++) {
                int a = g->a[j * CELL + k], dx = x + g->left + k, dy = y + j;
                if (a && inside(dx, dy)) px[dy * W + dx] = draw_mix(px[dy * W + dx], colour, a);
            }
        x += g->adv;
    }
    return w;
}

void draw_icon(int x, int y, int scale, const u16 *src, int w, int h) {
    for (int j = 0; j < h * scale; j++)
        for (int i = 0; i < w * scale; i++) {
            u16 c = src[j / scale * 32 + i / scale];
            int dx = x + i, dy = y + j;
            if (c && inside(dx, dy))
                px[dy * W + dx] = (u16)((c & 31) << 11 | (c >> 5 & 31) << 6 | (c >> 10 & 31));
        }
}

void draw_dot(int x, int y, u16 c) { if (inside(x, y)) px[y * W + x] = c; }
void draw_dim(int t) {                      /* t 0..16: the whole picture toward black (16: black) */
    if (t <= 0) return;
    if (t >= 16) { for (int i = 0; i < W * H; i++) px[i] = 0; return; }
    int k = 16 - t;
    for (int i = 0; i < W * H; i++) {
        u16 c = px[i];
        px[i] = (u16)(((c >> 11) * k >> 4) << 11 | ((c >> 5 & 63) * k >> 4) << 5 | ((c & 31) * k >> 4));
    }
}

void draw_blend(int x, int y, u16 c, int t) { if (inside(x, y)) px[y * W + x] = draw_mix(px[y * W + x], c, t); }

void draw_image(int x, int y, const u16 *src, int w, int h, bool clear) {      /* clear: 0 is not drawn */
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) if (!clear || src[j * w + i]) draw_dot(x + i, y + j, src[j * w + i]);
}

/* the game's window: a ground from light to darker, a light edge and a dark one */
void draw_window(int x, int y, int w, int h) {
    draw_check_window(x, y, w, h);
    for (int j = 0; j < h; j++) {
        int t = h > 1 ? j * 64 / (h - 1) : 0;
        for (int i = 0; i < w; i++) {
            int dither = (i + j) & 1;
            draw_dot(x + i, y + j, RGB(0xF4 + (0xF9 - 0xF4) * t / 64, 0xDF + (0xCF - 0xDF) * t / 64 + dither * 2, 0xBD + (0x8F - 0xBD) * t / 64 + dither * 4));
        }
    }
    draw_rect(x, y, w, 1, RGB(0xFD, 0xEC, 0xD2));
    draw_rect(x, y, 1, h, RGB(0xFD, 0xEC, 0xD2));
    draw_rect(x + 1, y + h - 2, w - 2, 1, RGB(0xC8, 0x9F, 0x60));
    draw_rect(x + w - 2, y + 1, 1, h - 2, RGB(0xC8, 0x9F, 0x60));
    draw_rect(x, y + h - 1, w, 1, RGB(0xBA, 0x8B, 0x47));
    draw_rect(x + w - 1, y, 1, h, RGB(0xBA, 0x8B, 0x47));
}

/* a place cut into a window */
void draw_well(int x, int y, int w, int h, u16 ground) {
    draw_check_window(x - 1, y - 1, w + 2, h + 2);
    draw_rect(x, y, w, h, ground);
    draw_rect(x, y, w, 1, RGB(0xC8, 0x9F, 0x60));
    draw_rect(x, y, 1, h, RGB(0xC8, 0x9F, 0x60));
    draw_rect(x, y + h - 1, w, 1, RGB(0xFD, 0xEC, 0xD2));
    draw_rect(x + w - 1, y, 1, h, RGB(0xFD, 0xEC, 0xD2));
}

void draw_frame(int x, int y, int w, int h, int thick, u16 c) {
    draw_rect(x, y, w, thick, c); draw_rect(x, y + h - thick, w, thick, c);
    draw_rect(x, y, thick, h, c); draw_rect(x + w - thick, y, thick, h, c);
}

/* this port: the picture is not written to a framebuffer (the bottom screen here is a Citro3D
 * render target): it is left for the presentation thread, which uploads it into a texture */
void draw_show(void) {
    LightLock_Lock(&g_ready_lock);
    memcpy(ready, px, sizeof ready);
    ready_flag = true;
    LightLock_Unlock(&g_ready_lock);
}

bool draw_take(uint16_t *dst) {                         /* the presentation thread: once per picture */
    LightLock_Lock(&g_ready_lock);
    bool have = ready_flag;
    if (have) {
        memcpy(dst, ready, sizeof ready);
        ready_flag = false;
    }
    LightLock_Unlock(&g_ready_lock);
    return have;
}

void draw_save(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    u8 hdr[54] = { 'B', 'M' };
    u32 v[] = { 54 + W * H * 3, 0, 54, 40, W, H, 1 | 24 << 16 };
    memcpy(hdr + 2, v, sizeof v);
    fwrite(hdr, 1, 54, f);
    for (int y = H - 1; y >= 0; y--) {
        static u8 row[W * 3];
        for (int x = 0; x < W; x++) {
            u16 c = px[y * W + x];
            row[x * 3] = (u8)((c & 31) << 3);
            row[x * 3 + 1] = (u8)((c >> 5 & 63) << 2);
            row[x * 3 + 2] = (u8)(c >> 11 << 3);
        }
        fwrite(row, 1, sizeof row, f);
    }
    fclose(f);
}

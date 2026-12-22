/* Texture packs: replacement images for the game's textures in the upscaled picture, found by a
 * key of the texture's content (see "Texture packs" in docs/GRAPHICS.md). The images are PNG
 * files named <key>.png in a folder; textures can be dumped to PNG for drawing them anew. */
#include "psx.h"
#include "gpu.h"
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir_one(p) _mkdir(p)
#else
#define mkdir_one(p) mkdir(p, 0755)
#endif

int g_texpack, g_texdump, g_artfix, g_texpack3d, g_texdump3d;
static TexImage *imgs, *imgs3;      /* sorted by key: 2D sprites', 3D polygons' (texpack_load3d) */
static int nimgs, nimgs3;
static TexHint *hints;              /* where the 3D images were in VRAM (their names), each once */
static int nhints;
static char dump_dir[1024], dump3_dir[1024];
#define DUMPED_N (1 << 16)
static uint64_t dumped[DUMPED_N];   /* keys written this session (open addressing, 0 = free) */
static int ndumped;
/* texpack_reload: the folders read (load_dir's dir and d3, in order), and while it runs the images
 * before it, kept when their file is as it was */
#define LOADS_MAX 16
static char *loads[LOADS_MAX];
static int load_d3[LOADS_MAX], nloads, nread;
static const TexImage *reuse, *reuse3;
static int nreuse, nreuse3;
unsigned g_texpack_gen;

/* FNV-1a over the size and the 16-bit texels */
uint64_t texpack_key(int w, int h, const uint16_t *px)
{
    uint64_t k = 0xCBF29CE484222325ull;
    int i;
    k = (k ^ (uint32_t)w) * 0x100000001B3ull;
    k = (k ^ (uint32_t)h) * 0x100000001B3ull;
    for (i = 0; i < w * h; i++)
        k = (k ^ px[i]) * 0x100000001B3ull;
    return k;
}

static int key_cmp(const void *a, const void *b)
{
    uint64_t x = ((const TexImage *)a)->key, y = ((const TexImage *)b)->key;
    return x < y ? -1 : x > y;
}

#ifdef __3DS__
/* On Nintendo 3DS, decoding all 243+ HD portraits (320x320) at boot would exceed
 * FCRAM (~290 MB). Instead, we index <key>.png paths at boot (~64 KB, <20 ms)
 * and lazily decode on demand into an 8-slot LRU cache (~5 MB max). */
typedef struct { uint64_t key; char path[256]; } LazyTex3DS;
static LazyTex3DS *lazy_imgs;
static int nlazy, lazy_cap;
#define LRU_3DS_SLOTS 8
static TexImage lru_3ds[LRU_3DS_SLOTS];
static uint32_t lru_3ds_seq[LRU_3DS_SLOTS];
static uint32_t lru_3ds_tick;

static uint16_t *png_load(const char *path, int *out_w, int *out_h, uint8_t **out_a, uint16_t **out_pc, uint32_t **out_c8);

static int lazy_cmp(const void *a, const void *b)
{
    uint64_t x = ((const LazyTex3DS *)a)->key, y = ((const LazyTex3DS *)b)->key;
    return x < y ? -1 : x > y;
}

const TexImage *texpack_find(uint64_t key)
{
    if (!nlazy) return NULL;
    int lru = 0;
    uint32_t oldest = 0xFFFFFFFFu;
    for (int i = 0; i < LRU_3DS_SLOTS; i++) {
        if (lru_3ds[i].px && lru_3ds[i].key == key) {
            lru_3ds_seq[i] = ++lru_3ds_tick;
            return &lru_3ds[i];
        }
        if (!lru_3ds[i].px) { lru = i; oldest = 0; }
        else if (lru_3ds_seq[i] < oldest) { oldest = lru_3ds_seq[i]; lru = i; }
    }
    LazyTex3DS q = { key, "" };
    const LazyTex3DS *hit = bsearch(&q, lazy_imgs, (size_t)nlazy, sizeof *lazy_imgs, lazy_cmp);
    if (!hit) return NULL;

    TexImage *slot = &lru_3ds[lru];
    if (slot->px) {
        free(slot->px); free(slot->thin); free(slot->a); free(slot->pc); free(slot->c8);
        memset(slot, 0, sizeof *slot);
    }
    slot->px = png_load(hit->path, &slot->w, &slot->h, &slot->a, &slot->pc, &slot->c8);
    if (!slot->px) return NULL;
    slot->key = key;
    lru_3ds_seq[lru] = ++lru_3ds_tick;
    return slot;
}
#else
const TexImage *texpack_find(uint64_t key)
{
    TexImage k;
    k.key = key;
    return nimgs ? bsearch(&k, imgs, (size_t)nimgs, sizeof *imgs, key_cmp) : NULL;
}
#endif

const TexImage *texpack_find3d(uint64_t key)
{
    TexImage k;
    k.key = key;
    return nimgs3 ? bsearch(&k, imgs3, (size_t)nimgs3, sizeof *imgs3, key_cmp) : NULL;
}

/* a 3D texture's key: its image (u), palette (pal) and texel size (4, 8 or 16 bits) */
uint64_t texpack_key3d(uint64_t u, uint32_t pal, int bits)
{
    uint64_t k = u;
    k = (k ^ pal) * 0x100000001B3ull;
    k = (k ^ (uint32_t)bits) * 0x100000001B3ull;
    return k;
}

/* A 3D texture's file name (no .png): <image>-<palette>-<bits>-<x>-<y>-<w>x<h>, x .. h where the image
 * was in VRAM (halfwords). 1 if s is one. */
static int name3d(const char *s, uint64_t *key, TexHint *h)
{
    unsigned long long u;
    unsigned pal;
    int bits, x, y, w, hh, n = 0;
    if (strspn(s, "0123456789abcdefABCDEF") != 16 || s[16] != '-' ||
        sscanf(s, "%16llx-%8x-%d-%d-%d-%dx%d%n", &u, &pal, &bits, &x, &y, &w, &hh, &n) != 7 ||
        (strcmp(s + n, ".png") && strcmp(s + n, ".PNG")) || (bits != 4 && bits != 8 && bits != 16) ||
        x < 0 || y < 0 || w < 1 || hh < 1 || x + w > 1024 || y + hh > 512)
        return 0;
    *key = texpack_key3d(u, pal, bits);
    h->u = u;
    h->x = (int16_t)x;
    h->y = (int16_t)y;
    h->w = (int16_t)w;
    h->h = (int16_t)hh;
    return 1;
}

const TexHint *texpack_hints3d(int *n)
{
    *n = nhints;
    return hints;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int paeth(int a, int b, int c)
{
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

/* An 8-bit RGB or RGBA PNG as texels: 15-bit colour, alpha below 128 transparent (0), black as 0421h
 * (0 would be transparent). NULL when it can't be read. An image with see-through pixels that are not
 * wholly transparent (a smooth edge) also gets *pa, the alpha of each pixel, and *ppc, the colour of
 * each pixel that isn't wholly transparent (as px: black as 0421h), else they are NULL. */
/* FNV-1a of a file's bytes (0: unread): texpack_reload reads a file again when it changed (its time
 * and size can stay the same: saved twice in a second, at the same size) */
static int64_t file_hash(const char *path)
{
    uint8_t buf[65536];
    uint64_t h = 0xCBF29CE484222325ull;
    size_t n, i;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return 0;
    while ((n = fread(buf, 1, sizeof buf, fp)) > 0)
        for (i = 0; i < n; i++)
            h = (h ^ buf[i]) * 0x100000001B3ull;
    fclose(fp);
    return (int64_t)h;
}

static uint16_t *png_load(const char *path, int *pw, int *ph, uint8_t **pa, uint16_t **ppc, uint32_t **pc8)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    uint8_t *f = NULL, *idat = NULL, *raw = NULL;
    uint16_t *px = NULL;
    size_t n = 0, ni = 0, pos = 8, stride = 0;
    int w = 0, h = 0, bpp = 0, x, y, partial = 0;
    uint8_t *al = NULL;
    uint16_t *pc = NULL;
    uint32_t *c8 = NULL;
    long len;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    if (fseek(fp, 0, SEEK_END) == 0 && (len = ftell(fp)) > 8 && len < (64 << 20) && fseek(fp, 0, SEEK_SET) == 0 &&
        (f = malloc((size_t)len)) && fread(f, 1, (size_t)len, fp) == (size_t)len)
        n = (size_t)len;
    fclose(fp);
    if (!n || memcmp(f, sig, 8) || !(idat = malloc(n)))
        goto done;
    while (pos + 12 <= n) {
        uint32_t cl = be32(f + pos);
        const uint8_t *t = f + pos + 4, *d = f + pos + 8;
        if (cl > n - pos - 12)
            goto done;
        if (!memcmp(t, "IHDR", 4) && cl >= 13) {
            w = (int)be32(d);
            h = (int)be32(d + 4);
            bpp = d[9] == 6 ? 4 : d[9] == 2 ? 3 : 0;
            if (d[8] != 8 || d[12] || !bpp || w < 1 || h < 1 || w > 4096 || h > 4096)
                goto done;
        } else if (!memcmp(t, "IDAT", 4)) {
            memcpy(idat + ni, d, cl);
            ni += cl;
        } else if (!memcmp(t, "IEND", 4))
            break;
        pos += 12 + cl;
    }
    stride = (size_t)w * (size_t)bpp;
    if (!bpp || !(raw = malloc((stride + 1) * (size_t)h)) ||
        zlib_inflate(idat, ni, raw, (stride + 1) * (size_t)h) != (long)((stride + 1) * (size_t)h) ||
        !(px = malloc((size_t)w * (size_t)h * sizeof *px)) ||
        (bpp == 4 && (!(al = malloc((size_t)w * (size_t)h)) || !(pc = malloc((size_t)w * (size_t)h * sizeof *pc)))) ||
        (g_truecolor && !(c8 = malloc((size_t)w * (size_t)h * sizeof *c8)))) {
        free(px);
        px = NULL;
        goto done;
    }
    for (y = 0; y < h; y++) {             /* undo the row filters, in place */
        uint8_t *r = raw + (size_t)y * (stride + 1), ft = r[0];
        const uint8_t *up = y ? r - stride : NULL;
        size_t i;
        r++;
        for (i = 0; i < stride; i++) {
            int a = i >= (size_t)bpp ? r[i - bpp] : 0, b = up ? up[i] : 0, c = up && i >= (size_t)bpp ? up[i - bpp] : 0;
            r[i] = (uint8_t)(r[i] + (ft == 1 ? a : ft == 2 ? b : ft == 3 ? (a + b) / 2 : ft == 4 ? paeth(a, b, c) : 0));
        }
        for (x = 0; x < w; x++) {
            const uint8_t *p = r + x * bpp;
            uint16_t c = (uint16_t)((p[0] >> 3) | ((p[1] >> 3) << 5) | ((p[2] >> 3) << 10));
            px[y * w + x] = bpp == 4 && p[3] < 128 ? 0 : c ? c : 0x0421;
            if (c8)
                c8[y * w + x] = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
            if (bpp == 4) {
                al[y * w + x] = p[3];
                pc[y * w + x] = !p[3] ? 0 : c ? c : 0x0421;
                partial |= p[3] && p[3] < 255;
            }
        }
    }
    *pw = w;
    *ph = h;
    *pc8 = c8;
    c8 = NULL;
    if (partial) {
        *pa = al;
        *ppc = pc;
        al = NULL;
        pc = NULL;
    }
done:
    if (!px)
        LOGW("texture pack: cannot read %s (an 8-bit RGB or RGBA PNG)", path);
    free(f);
    free(idat);
    free(raw);
    free(al);
    free(pc);
    free(c8);
    return px;
}

/* im's mip levels (gpu.h TexImage mc, ma): each pixel the average of the 2 x 2 below it (the last
 * column and row of an odd size repeated), its colour weighted by alpha */
static void make_mips(TexImage *im)
{
    int w = im->w, h = im->h, l;
    const uint16_t *sc = im->a ? im->pc : im->px;
    const uint32_t *s8 = im->c8;
    const uint8_t *sa = im->a;
    im->nmip = 0;
    for (l = 1; l < TEX_MIPS && (w > 1 || h > 1); l++) {
        int nw = (w + 1) / 2, nh = (h + 1) / 2, x, y;
        uint16_t *dc = malloc((size_t)nw * (size_t)nh * sizeof *dc);
        uint8_t *da = malloc((size_t)nw * (size_t)nh);
        uint32_t *d8 = s8 ? malloc((size_t)nw * (size_t)nh * sizeof *d8) : NULL;
        if (!dc || !da || (s8 && !d8)) {
            free(dc);
            free(da);
            free(d8);
            break;
        }
        for (y = 0; y < nh; y++)
            for (x = 0; x < nw; x++) {
                uint32_t a = 0, r = 0, g = 0, b = 0, r8 = 0, g8 = 0, b8 = 0, k;
                for (k = 0; k < 4; k++) {
                    int sx = 2 * x + (int)(k & 1), sy = 2 * y + (int)(k >> 1);
                    sx = sx < w ? sx : w - 1;
                    sy = sy < h ? sy : h - 1;
                    const uint32_t c = sc[sy * w + sx], ca = sa ? sa[sy * w + sx] : c ? 255u : 0u;
                    a += ca;
                    r += ca * (c & 31u);
                    g += ca * ((c >> 5) & 31u);
                    b += ca * ((c >> 10) & 31u);
                    if (d8) {
                        const uint32_t e = s8[sy * w + sx];
                        r8 += ca * (e & 0xFFu);
                        g8 += ca * ((e >> 8) & 0xFFu);
                        b8 += ca * (e >> 16);
                    }
                }
                if (d8)
                    d8[y * nw + x] = a ? (r8 + a / 2) / a | ((g8 + a / 2) / a) << 8 | ((b8 + a / 2) / a) << 16 : 0;
                const uint32_t c = a ? ((r + a / 2) / a) | ((g + a / 2) / a) << 5 | ((b + a / 2) / a) << 10 : 0;
                dc[y * nw + x] = (uint16_t)(a && !c ? 0x0421u : c);
                da[y * nw + x] = (uint8_t)((a + 2) / 4);
            }
        im->mw[l] = nw;
        im->mh[l] = nh;
        im->mc[l] = dc;
        im->ma[l] = da;
        im->m8[l] = d8;
        im->nmip = l;
        sc = dc;
        sa = da;
        s8 = d8;
        w = nw;
        h = nh;
    }
}

static void add_hint(const TexHint *h)
{
    int i;
    for (i = 0; i < nhints; i++)
        if (!memcmp(&hints[i], h, sizeof *h))
            return;
    hints = realloc(hints, (size_t)(nhints + 1) * sizeof *hints);
    hints[nhints++] = *h;
}

/* Reads the images in dir and its folders (to keep a pack in parts, e.g. textures/sprites): with d3 0
 * every <key>.png (key: 16 hex digits) but in dump (the dumped textures), portraits (a pack of its own)
 * and 3d (the 3D textures'); with d3 1 every 3D texture's (name3d) into the 3D set, with d3 2 only
 * their names' VRAM places (the dumped ones'). Returns the number of images in the set. */
static int load_dir(const char *dir, int d3)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    TexImage **set = d3 ? &imgs3 : &imgs;
    int *n = d3 ? &nimgs3 : &nimgs;
    if (!d)
        return *n;
#ifdef __3DS__
    if (!d3) {
        /* Fast 3DS path: avoid per-file stat() and O(N^2) qsort inside readdir() */
        while ((e = readdir(d))) {
            const char *s = e->d_name;
            if (s[0] == '.') continue;
            if (strlen(s) == 20 && strspn(s, "0123456789abcdefABCDEF") == 16 &&
                (!strcmp(s + 16, ".png") || !strcmp(s + 16, ".PNG"))) {
                if (nlazy >= lazy_cap) {
                    lazy_cap = lazy_cap ? lazy_cap * 2 : 256;
                    lazy_imgs = realloc(lazy_imgs, (size_t)lazy_cap * sizeof *lazy_imgs);
                }
                lazy_imgs[nlazy].key = strtoull(s, NULL, 16);
                snprintf(lazy_imgs[nlazy].path, sizeof lazy_imgs[nlazy].path, "%s/%s", dir, s);
                nlazy++;
            }
        }
        closedir(d);
        if (nlazy > 1) qsort(lazy_imgs, (size_t)nlazy, sizeof *lazy_imgs, lazy_cmp);
        return nlazy;
    }
#endif
    while ((e = readdir(d))) {
        const char *s = e->d_name;
        char path[1200];
        struct stat st;
        TexImage im = { 0 };
        const TexImage *old;
        TexHint h;
        int64_t stamp;
        snprintf(path, sizeof path, "%s/%s", dir, s);
        if (s[0] == '.' || stat(path, &st))
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (d3 || (strcmp(s, "dump") && strcmp(s, "portraits") && strcmp(s, "3d")))
                load_dir(path, d3);
            continue;
        }
        if (d3 ? !name3d(s, &im.key, &h) :
                 strlen(s) != 20 || strspn(s, "0123456789abcdefABCDEF") != 16 || (strcmp(s + 16, ".png") && strcmp(s + 16, ".PNG")))
            continue;
        if (d3)
            add_hint(&h);
        else
            im.key = strtoull(s, NULL, 16);
        if (d3 == 2 || (d3 ? texpack_find3d(im.key) : texpack_find(im.key)))
            continue;                       /* the same key again (e.g. .png and .PNG): keep the first */
        stamp = file_hash(path);
        old = (d3 ? nreuse3 : nreuse) ? bsearch(&im, d3 ? reuse3 : reuse, (size_t)(d3 ? nreuse3 : nreuse), sizeof im, key_cmp) : NULL;
        if (old && old->stamp == stamp)
            im = *old;                      /* texpack_reload: the file as it was */
        else {
            im.a = NULL;
            im.pc = NULL;
            if (!(im.px = png_load(path, &im.w, &im.h, &im.a, &im.pc, &im.c8)))
                continue;
            im.thin = NULL;
            im.nmip = 0;
            im.stamp = stamp;
            make_mips(&im);
            nread++;
        }
        *set = realloc(*set, (size_t)(*n + 1) * sizeof **set);
        (*set)[(*n)++] = im;
        qsort(*set, (size_t)*n, sizeof **set, key_cmp);
    }
    closedir(d);
    return *n;
}

static void remember(const char *dir, int d3)
{
    if (nloads < LOADS_MAX && (loads[nloads] = malloc(strlen(dir) + 1))) {
        strcpy(loads[nloads], dir);
        load_d3[nloads++] = d3;
    }
}

int texpack_load(const char *dir)
{
    remember(dir, 0);
    load_dir(dir, 0);
#ifdef __3DS__
    g_texpack = nlazy > 0;
    return nlazy;
#else
    g_texpack = nimgs > 0;
    return nimgs;
#endif
}

int texpack_load3d(const char *dir)
{
    remember(dir, 1);
    load_dir(dir, 1);
    g_texpack3d = nimgs3 > 0;
    return nimgs3;
}

/* Button prompts (hmbtn.ini buttonprompts): the font's PS button glyphs drawn with an image of
 * button-styles/<style>/ instead, in the upscaled picture. A glyph is found by the hash of its 4-bit
 * indices (texpack_key of them), so in any of the font's inks: the USA font's 8x12 cells (codes 6Eh x,
 * 6Dh o, 70h square, 6Fh triangle; the translations' fonts keep them) and the Japanese one's 12x12 (212,
 * 211, 214, 213). button: ps_buttons' order (4 cross .. 7 triangle); bx, by, bw: the glyph's box in
 * texels, which the style's square image covers. */
int g_btnstyle;
static const struct { uint64_t key; int w, h, button; float bx, by, bw; } glyphs[] = {
    { 0x6974f5d028d4c50full, 8, 12, 4, 0, 1.5f, 8 },  { 0xa6842f70c1dda909ull, 8, 12, 5, 0, 1.5f, 8 },
    { 0x3263f8454352fffdull, 8, 12, 6, 0, 1.5f, 8 },  { 0x7d0cc52dcd690dbfull, 8, 12, 7, 0, 1.5f, 8 },
    { 0x03057acae98aac50ull, 12, 12, 4, 1, 1, 10 },   { 0x6f8f2e34abb12fdeull, 12, 12, 5, 1, 1, 10 },
    { 0xfb9e848f5dfdd563ull, 12, 12, 6, 1, 1, 10 },   { 0x8a692ce52ec4c87full, 12, 12, 7, 1, 1, 10 },
};
#define NGLYPHS (int)(sizeof glyphs / sizeof *glyphs)
static TexImage btn_img[NGLYPHS];
/* The shoulder buttons have no glyph: the "How to operate" page writes them as two letters, L or R then
 * 1 or 2 (USA 8x12 cells 11 L, 17 R, 65 1, 66 2), which the GPU finds side by side (gpu.c letter_pair).
 * Such a pair is drawn as one button: the style's square image over the two cells (16x12 texels; the
 * image's box 14 texels from 1,-1.5, its middle where the round buttons' is), cut in two, a half for
 * each letter's rectangle. pair_img: l1 r1 l2 r2 (ps_buttons' 8 .. 11), [0] the letter's half, [1] the
 * digit's. */
static const uint64_t letters[4] = { 0x16803953d9dafd45ull, 0x25d9f552e9958faaull, 0x8aa75a0deb435834ull,
                                     0x4b25e9782c3e20adull };   /* L R 1 2 */
static TexImage pair_img[4][2];

/* A binding's file name: lower case, a space as '-', any other character but a-z 0-9 as '_' and its
 * hex code (tools/button_styles.py file_name) */
static void button_file(const char *name, char *out, size_t n)
{
    size_t k = 0;
    for (; *name && k + 4 < n; name++) {
        unsigned char c = (unsigned char)*name;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) out[k++] = (char)c;
        else if (c >= 'A' && c <= 'Z') out[k++] = (char)(c - 'A' + 'a');
        else if (c == ' ') out[k++] = '-';
        else k += (size_t)snprintf(out + k, n - k, "_%02x", c);
    }
    out[k] = 0;
}

/* the square image in im put over the box (bx, by, bw texels) of a cw x ch texel cell: im becomes the
 * cell's image (s pixels a texel, s = its width / bw), transparent around the box */
static int button_cell(TexImage *im, int cw, int ch, float bx, float by, float bw)
{
    int s = (int)((float)im->w / bw + 0.5f), W = cw * s, H = ch * s, ox = (int)(bx * (float)s), oy = (int)(by * (float)s), x, y;
    uint16_t *px = calloc((size_t)W * H, sizeof *px), *pc = im->pc ? calloc((size_t)W * H, sizeof *pc) : NULL;
    uint8_t *a = im->a ? calloc((size_t)W * H, 1) : NULL;
    uint32_t *c8 = im->c8 ? calloc((size_t)W * H, sizeof *c8) : NULL;
    if (s < 1 || !px || (im->pc && !pc) || (im->a && !a) || (im->c8 && !c8)) {
        free(px);
        free(pc);
        free(a);
        free(c8);
        return 0;
    }
    for (y = 0; y < im->h; y++)
        for (x = 0; x < im->w; x++) {
            int tx = ox + x, ty = oy + y, i = y * im->w + x, o = ty * W + tx;
            if (tx < 0 || ty < 0 || tx >= W || ty >= H)
                continue;
            px[o] = im->px[i];
            if (pc) pc[o] = im->pc[i];
            if (a) a[o] = im->a[i];
            if (c8) c8[o] = im->c8[i];
        }
    free(im->px);
    free(im->pc);
    free(im->a);
    free(im->c8);
    im->px = px;
    im->pc = pc;
    im->a = a;
    im->c8 = c8;
    im->w = W;
    im->h = H;
    return 1;
}

static void image_free(TexImage *im)
{
    free(im->px);
    free(im->pc);
    free(im->a);
    free(im->c8);
    memset(im, 0, sizeof *im);
}

/* button b's image (ps_buttons' order) of the style, put over a cw x ch cell (button_cell); 0 if none */
static int button_image(TexImage *im, const char *dir, int style, int b, const char *bind, int cw, int ch, float bx,
                        float by, float bw)
{
    static const char *const ps[] = { "cross", "circle", "square", "triangle", "l1", "r1", "l2", "r2" };
    char file[400], path[1200];
    if (style == 1)
        snprintf(file, sizeof file, "ps/%s", ps[b - 4]);
    else {
        button_file(bind, path, sizeof path);
        snprintf(file, sizeof file, "%s/%s", style == 2 ? "xbox" : "pc", path);
    }
    snprintf(path, sizeof path, "%s/%s.png", dir, file);
    memset(im, 0, sizeof *im);
    if (!(im->px = png_load(path, &im->w, &im->h, &im->a, &im->pc, &im->c8)) || !button_cell(im, cw, ch, bx, by, bw)) {
        LOGW("button prompts: no %s (that button stays as it is)", path);
        image_free(im);
        return 0;
    }
    return 1;
}

/* the columns x0 .. x0 + w - 1 of im */
static int image_cut(TexImage *out, const TexImage *im, int x0, int w)
{
    int y;
    memset(out, 0, sizeof *out);
    out->w = w;
    out->h = im->h;
    out->px = malloc((size_t)w * im->h * sizeof *out->px);
    out->pc = im->pc ? malloc((size_t)w * im->h * sizeof *out->pc) : NULL;
    out->a = im->a ? malloc((size_t)w * im->h) : NULL;
    out->c8 = im->c8 ? malloc((size_t)w * im->h * sizeof *out->c8) : NULL;
    if (!out->px || (im->pc && !out->pc) || (im->a && !out->a) || (im->c8 && !out->c8)) {
        image_free(out);
        return 0;
    }
    for (y = 0; y < im->h; y++) {
        size_t o = (size_t)y * w, i = (size_t)y * im->w + x0;
        memcpy(out->px + o, im->px + i, w * sizeof *out->px);
        if (out->pc) memcpy(out->pc + o, im->pc + i, w * sizeof *out->pc);
        if (out->a) memcpy(out->a + o, im->a + i, w);
        if (out->c8) memcpy(out->c8 + o, im->c8 + i, w * sizeof *out->c8);
    }
    return 1;
}

int texpack_buttons(const char *dir, int style, const char *const bind[8])
{
    int i, n = 0;
    g_btnstyle = 0;
    for (i = 0; i < NGLYPHS && style >= 1 && style <= 3; i++) {
        TexImage *im = &btn_img[i];
        if (!button_image(im, dir, style, glyphs[i].button, bind[glyphs[i].button - 4], glyphs[i].w, glyphs[i].h,
                          glyphs[i].bx, glyphs[i].by, glyphs[i].bw))
            continue;
        im->key = glyphs[i].key ^ (0x42544E0000000000ull + (uint64_t)style);   /* Vulkan keeps images by key */
        make_mips(im);
        n++;
    }
    for (i = 0; i < 4 && style >= 1 && style <= 3; i++) {
        TexImage whole;
        int k;
        if (!button_image(&whole, dir, style, 8 + i, bind[4 + i], 16, 12, 1, -1.5f, 14))
            continue;
        for (k = 0; k < 2; k++) {
            TexImage *im = &pair_img[i][k];
            if (!image_cut(im, &whole, k * whole.w / 2, whole.w / 2))
                continue;
            im->key = letters[k ? 2 + i / 2 : i % 2] ^ (0x42544E0000000000ull + (uint64_t)(style << 4 | i << 1 | k));
            make_mips(im);
        }
        image_free(&whole);
        n++;
    }
    g_btnstyle = n ? style : 0;
    return n;
}

int texpack_glyph(int w, int h, const uint16_t *idx)
{
    uint64_t k = texpack_key(w, h, idx);
    int i;
    for (i = 0; i < NGLYPHS; i++)
        if (glyphs[i].key == k && glyphs[i].w == w && glyphs[i].h == h)
            return i;
    for (i = 0; i < 4 && w == 8 && h == 12; i++)
        if (letters[i] == k)
            return 8 + i;
    return -1;
}

const TexImage *texpack_button(int g)
{
    return g >= 0 && g < NGLYPHS && btn_img[g].px ? &btn_img[g] : NULL;
}

const TexImage *texpack_pair(int pair, int half)
{
    return pair_img[pair & 3][half & 1].px ? &pair_img[pair & 3][half & 1] : NULL;
}

int g_hd_images;
int g_smooth_sprites = 1;

/* r's image with its opaque part shrunk by rad pixels (a pixel stays only if every pixel up to rad
 * away across and down is opaque), made once (the GPU and its in-between redraws on other threads
 * may ask at once: the first one stored is kept) */
const uint16_t *texpack_thin(const TexImage *r, int rad)
{
    TexImage *m = (TexImage *)r;
    uint16_t *have = __atomic_load_n(&m->thin, __ATOMIC_ACQUIRE), *out;
    uint8_t *a, *b;
    int x, y, k, w = r->w, h = r->h;
    if (have)
        return have;
    out = malloc((size_t)w * h * sizeof *out);
    a = malloc((size_t)w * h);
    b = malloc((size_t)w * h);
    if (!out || !a || !b) {
        free(out);
        free(a);
        free(b);
        return r->px;
    }
    for (y = 0; y < h; y++)         /* across: opaque if rad pixels each side are */
        for (x = 0; x < w; x++) {
            int ok = 1;
            for (k = -rad; k <= rad && ok; k++)
                ok = x + k >= 0 && x + k < w && r->px[y * w + x + k] != 0;
            a[y * w + x] = (uint8_t)ok;
        }
    for (y = 0; y < h; y++)         /* then down */
        for (x = 0; x < w; x++) {
            int ok = 1;
            for (k = -rad; k <= rad && ok; k++)
                ok = y + k >= 0 && y + k < h && a[(y + k) * w + x];
            b[y * w + x] = (uint8_t)ok;
        }
    for (k = 0; k < w * h; k++)
        out[k] = b[k] ? r->px[k] : 0;
    free(a);
    free(b);
    if (!__atomic_compare_exchange_n(&m->thin, &have, out, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        free(out);          /* another thread made it first */
        return have;
    }
    return out;
}

/* makes dir and its parents (dir: <exe folder>/textures/dump[/3d]) */
static void mkdirs(const char *dir)
{
    char p[1024];
    size_t i;
    snprintf(p, sizeof p, "%s", dir);
    for (i = 1; p[i]; i++)
        if (p[i] == '/' || p[i] == '\\') {
            char c = p[i];
            p[i] = 0;
            mkdir_one(p);
            p[i] = c;
        }
    mkdir_one(p);
}

void texpack_dump_to(const char *dir)
{
    snprintf(dump_dir, sizeof dump_dir, "%s", dir);
    mkdirs(dir);
    g_texdump = 1;
}

void texpack_places3d(const char *dir)
{
    remember(dir, 2);
    load_dir(dir, 2);
}

static int packs_off, off2, off3;     /* texpack_toggle: off, and g_texpack, g_texpack3d before */

int texpack_toggle(void)
{
    if (!packs_off) {
        off2 = g_texpack;
        off3 = g_texpack3d;
        g_texpack = g_texpack3d = 0;
    } else {
        g_texpack = off2;
        g_texpack3d = off3;
    }
    packs_off = !packs_off;
    __atomic_add_fetch(&g_texpack_gen, 1u, __ATOMIC_RELEASE);
    LOGI("texture packs %s", packs_off ? "off" : "on");
    return !packs_off;
}

int texpack_reload(int *n3)
{
    int i, d2 = 0, d3 = 0;
    if (packs_off)
        texpack_toggle();
    /* ponytail: the arrays before and the images whose file changed aren't freed (drawing threads, HD
     * rectangles and caches may still point at them): the size of what was edited, each reload */
    reuse = imgs;
    nreuse = nimgs;
    reuse3 = imgs3;
    nreuse3 = nimgs3;
    imgs = imgs3 = NULL;
    nimgs = nimgs3 = 0;
    free(hints);
    hints = NULL;
    nhints = 0;
    nread = 0;
    for (i = 0; i < nloads; i++) {
        load_dir(loads[i], load_d3[i]);
        d2 |= !load_d3[i];
        d3 |= load_d3[i] == 1;
    }
    reuse = reuse3 = NULL;
    nreuse = nreuse3 = 0;
    if (d2)
        g_texpack = nimgs > 0;
    if (d3)
        g_texpack3d = nimgs3 > 0;
    __atomic_add_fetch(&g_texpack_gen, 1u, __ATOMIC_RELEASE);
    *n3 = nimgs3;
    LOGI("textures reloaded: %d 2D, %d 3D images (%d read again)", nimgs, nimgs3, nread);
    return nimgs;
}

void texpack_dump3d_to(const char *dir)
{
    snprintf(dump3_dir, sizeof dump3_dir, "%s", dir);
    mkdirs(dir);
    remember(dir, 2);
    load_dir(dir, 2);           /* the places of those dumped before (after a save state is loaded) */
    g_texdump3d = 1;
}

static uint32_t crc_png(uint32_t c, const uint8_t *p, size_t n)
{
    int k;
    c = ~c;
    while (n--)
        for (c ^= *p++, k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    return ~c;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void png_chunk(FILE *fp, const char *type, const uint8_t *d, size_t n)
{
    uint8_t b[8];
    put32(b, (uint32_t)n);
    memcpy(b + 4, type, 4);
    fwrite(b, 1, 8, fp);
    fwrite(d, 1, n, fp);
    put32(b, crc_png(crc_png(0, b + 4, 4), d, n));
    fwrite(b, 1, 4, fp);
}

/* Writes texels to path as an RGBA PNG (texel 0 transparent, bit 15 not kept); 1 = written. */
int texpack_write_png(const char *path, int w, int h, const uint16_t *px)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    size_t stride = (size_t)w * 4 + 1, n = stride * (size_t)h, nb = (n + 65534) / 65535, i, o = 2;
    uint8_t ihdr[13] = { 0 }, *raw, *z;
    uint32_t a = 1, b = 0;
    FILE *fp;
    int k;
    raw = malloc(n);
    z = malloc(n + nb * 5 + 6);
    if (!raw || !z || !(fp = fopen(path, "wb"))) {
        free(raw);
        free(z);
        return 0;
    }
    for (k = 0; k < w * h; k++) {
        uint8_t *p = raw + (size_t)(k / w) * stride + 1 + (size_t)(k % w) * 4;
        uint32_t t = px[k], r = t & 31u, g = (t >> 5) & 31u, bl = (t >> 10) & 31u;
        if (k % w == 0)
            p[-1] = 0;                      /* filter: none */
        p[0] = (uint8_t)((r << 3) | (r >> 2));
        p[1] = (uint8_t)((g << 3) | (g >> 2));
        p[2] = (uint8_t)((bl << 3) | (bl >> 2));
        p[3] = t ? 255 : 0;
    }
    z[0] = 0x78;                            /* zlib, stored (uncompressed) deflate blocks */
    z[1] = 0x01;
    for (i = 0; i < n; i += 65535) {
        size_t m = n - i < 65535 ? n - i : 65535;
        z[o] = i + m == n;
        z[o + 1] = (uint8_t)m;
        z[o + 2] = (uint8_t)(m >> 8);
        z[o + 3] = (uint8_t)~m;
        z[o + 4] = (uint8_t)(~m >> 8);
        memcpy(z + o + 5, raw + i, m);
        o += 5 + m;
    }
    for (i = 0; i < n; i++) {
        a = (a + raw[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    put32(z + o, (b << 16) | a);
    put32(ihdr, (uint32_t)w);
    put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;                            /* 8 bits, RGBA */
    ihdr[9] = 6;
    fwrite(sig, 1, 8, fp);
    png_chunk(fp, "IHDR", ihdr, 13);
    png_chunk(fp, "IDAT", z, o + 4);
    png_chunk(fp, "IEND", NULL, 0);
    fclose(fp);
    free(raw);
    free(z);
    return 1;
}

/* Writes texels as <dump folder>/<key>.png (RGBA; texel 0 transparent, bit 15 not kept), once per key
 * and session, and not over a file that is there already; with name (a 3D texture's, name3d), as
 * <3D dump folder>/<name>.png. */
static void dump_png(uint64_t key, const char *name, int w, int h, const uint16_t *px)
{
    char path[1200];
    uint32_t s = (uint32_t)key & (DUMPED_N - 1);
    FILE *fp;
    while (dumped[s] && dumped[s] != key)
        s = (s + 1) & (DUMPED_N - 1);
    if (dumped[s] == key || ndumped >= DUMPED_N / 2)
        return;
    dumped[s] = key;
    ndumped++;
    if (name)
        snprintf(path, sizeof path, "%s/%s.png", dump3_dir, name);
    else
        snprintf(path, sizeof path, "%s/%016llx.png", dump_dir, (unsigned long long)key);
    if ((fp = fopen(path, "rb")) != NULL) {
        fclose(fp);
        return;
    }
    if (texpack_write_png(path, w, h, px))
        LOGI("texture dumped: %s (%dx%d)", path, w, h);
}

void texpack_dump(uint64_t key, int w, int h, const uint16_t *px)
{
    dump_png(key, NULL, w, h, px);
}

void texpack_dump3d(uint64_t key, const char *name, int w, int h, const uint16_t *px)
{
    dump_png(key, name, w, h, px);
}

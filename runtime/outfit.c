/* Outfits: the farmer's overalls in another colour.
 *
 * The farm's part of the save has six bytes nothing uses between the farm's name and its flags
 * (80070D2A-80070D2F, always 0 in the game): 80070D2A is a mask of the outfits bought (bit n =
 * outfit n) and 80070D2C the outfit worn (0 = the overalls as they are; 1-11, 7 not used).
 *
 * The farmer's sprite builder (80016C08, called at 800CA210 with the screen's list of VRAM places
 * at sp+28) loads the body's palette (256 colours, place 0: rows 485 / 486 by screen, farmer 2's
 * 10 rows down) when it builds a frame. Right after it the palette's bluish colours (the overalls:
 * blue at least 4 over red and not under green) go through the outfit's colour matrix, and the row
 * is sent back. The tools in hand share that palette: their colours (224-255, and the bluish ones
 * of a few places below) keep theirs. */
#include "psx.h"
#include "psx_recomp.h"
#include "gpu.h"
#include <string.h>

#define WORN 0x80070D2Cu
#define OWNED 0x80070D2Au
#define PLAYER 0x80071A00u
#define OUTFITS 12
#define PAL_LEN 256

/* per outfit: the 3x3 matrix (rows r, g, b; 256 = 1.0), the lightening toward white and the scale */
static const int16_t MATRIX[OUTFITS][11] = {
    { 256, 0, 0, 0, 256, 0, 0, 0, 256, 0, 256 },        /* 0 the overalls */
    { -45, 56, 256, 246, -45, 20, 30, 100, -45, 0, 256 },   /* 1 red */
    { 56, 246, -45, -45, 56, 246, 246, -45, 56, 0, 256 },   /* 2 green */
    { 171, -85, 171, 171, 171, -85, -85, 171, 171, 0, 256 },/* 3 purple */
    { 77, 151, 28, 77, 151, 28, 77, 151, 28, 22, 112 },     /* 4 black */
    { 16, 32, 6, 125, 245, 45, 148, 290, 54, 0, 256 },      /* 5 aqua */
    { 158, 309, 57, 33, 64, 12, 98, 193, 36, 0, 256 },      /* 6 pink */
    { 256, 0, 0, 0, 256, 0, 0, 0, 256, 0, 256 },        /* 7 not used */
    { 152, 299, 55, 146, 286, 53, 22, 44, 8, 0, 256 },      /* 8 yellow */
    { 14, 28, 5, 139, 273, 51, 49, 95, 18, 0, 256 },        /* 9 emerald */
    { 225, 100, -69, -69, 225, 100, 100, -69, 225, 0, 256 },/* 10 teal */
    { 6, 12, 2, 5, 10, 2, 126, 247, 46, 0, 256 },           /* 11 dark blue */
};

int outfit_valid(int n) { return n >= 1 && n < OUTFITS && n != 7; }

static int clamp31(int v) { return v < 0 ? 0 : v > 31 ? 31 : v; }

static uint16_t recolour(uint16_t c, const int16_t *m) {
    if (!c) return 0;
    int r = c & 31, g = c >> 5 & 31, b = c >> 10 & 31;
    if (b - r < 4 || b < g) return c;               /* not the overalls' blue */
    int out[3];
    for (int i = 0; i < 3; i++) {
        int v = clamp31((m[i * 3] * r + m[i * 3 + 1] * g + m[i * 3 + 2] * b) >> 8);
        if (m[9]) v += (31 - v) * m[9] >> 8;
        if (m[10] != 256) v = v * m[10] >> 8;
        out[i] = clamp31(v);
    }
    uint16_t o = (uint16_t)(out[0] | out[1] << 5 | out[2] << 10 | (c & 0x8000));
    if (!(o & 0x7FFF)) o |= 0x400;                  /* not the see-through black */
    return o;
}

/* the colours of the tools in hand (they keep theirs) */
static void tool_colours(const uint16_t *pal, uint8_t *keep) {
    static const uint8_t SOME[12] = { 153, 166, 182, 186, 203, 217, 219, 88, 123, 130, 134, 149 };
    static const uint8_t GREY[4] = { 196, 206, 216, 222 };
    for (int i = 224; i < PAL_LEN; i++) keep[i] = 1;
    for (int k = 0; k < 12; k++) {
        uint16_t c = pal[SOME[k]];
        int r = c & 31, g = c >> 5 & 31, b = c >> 10 & 31;
        if (r < 7) continue;
        if (k < 7 ? (r >= 9 && b >= g + 4 && b > r + 5) : (b >= g + 2 && b > r + 3)) keep[SOME[k]] = 1;
    }
    for (int k = 0; k < 4; k++) {
        uint16_t c = pal[GREY[k]];
        int r = c & 31, g = c >> 5 & 31, b = c >> 10 & 31;
        int hi = r > g ? r : g, lo = r < g ? r : g;
        if (b > hi) hi = b;
        if (b < lo) lo = b;
        if (hi - lo >= 3 && r < b) keep[GREY[k]] = 1;
    }
}

/* a tool in this frame: its place (sp+40, from t5) is not -1, or the player's +612 is 72-171 */
static int tool_shown(CPU *c) {
    return (int32_t)MEM_R32(c->r[29] + 40) != -1 || (uint8_t)(MEM_R8(PLAYER + 612) - 72) < 100;
}

/* the rows recoloured last: the game's palette and ours (it loads a palette only when it changes) */
static struct { int x, y, outfit, tool; uint16_t game[PAL_LEN], ours[PAL_LEN]; } done[4];

static void send_row(int x, int y, const uint16_t *pal) {
    gpu_write_gp0(0xA0000000u);
    gpu_write_gp0((uint32_t)y << 16 | (uint32_t)x);
    gpu_write_gp0(1u << 16 | PAL_LEN);
    for (int i = 0; i < PAL_LEN; i += 2) gpu_write_gp0(pal[i] | (uint32_t)pal[i + 1] << 16);
}

void outfit_player_built(CPU *c) {
    int outfit = p2_drawing() ? 0 : (int16_t)MEM_R16(WORN);
    if (!outfit_valid(outfit)) outfit = 0;
    int tool = tool_shown(c);
    uint32_t places = MEM_R32(c->r[29] + 28);
    if (places < 0x80000000u || places >= 0x80200000u) return;
    int x = (int16_t)MEM_R16(places), y = (int16_t)MEM_R16(places + 2);
    if (x < 0 || x + PAL_LEN > 1024 || y < 0 || y >= 512) return;
#ifdef __3DS__
    const uint16_t *gpu_vram_rect(int x, int y, int w, int h);   /* gpu.c (PERF11) */
    const uint16_t *row = gpu_vram_rect(x, y, PAL_LEN, 1) + y * 1024 + x;
#else
    const uint16_t *row = gpu_vram() + y * 1024 + x;
#endif
    int slot = -1;
    for (int i = 0; i < 4; i++) if (done[i].y == y && done[i].x == x) { slot = i; break; }
    if (slot >= 0 && !memcmp(row, done[slot].ours, sizeof done[slot].ours)) {
        if (done[slot].outfit == outfit && (!outfit || done[slot].tool == tool)) return;    /* ours already */
    } else {
        if (!outfit) return;                                /* the game's, and the overalls */
        if (slot < 0) {
            static int next;
            slot = next++ & 3;
        }
        done[slot].x = x;
        done[slot].y = y;
        memcpy(done[slot].game, row, sizeof done[slot].game);
    }
    uint16_t *pal = done[slot].ours;
    memcpy(pal, done[slot].game, sizeof done[slot].ours);
    if (outfit) {
        uint8_t keep[PAL_LEN] = { 0 };
        if (tool) tool_colours(pal, keep);
        for (int i = 0; i < PAL_LEN; i++) if (!keep[i]) pal[i] = recolour(pal[i], MATRIX[outfit]);
    }
    done[slot].outfit = outfit;
    done[slot].tool = tool;
    send_row(x, y, pal);
}

/* Anna sells them (outfitshop). Talking to a villager with X (800C8808: s0 the villager, id at +0;
 * Anna is 13) starts the villager's talk script at 800C88F0; the usual talk, X on the villager in
 * front (800C8FA8: s0 the player, s1 the villager), at 800C9048 (the hook just after, 800C9050). With empty hands (a gift goes on as
 * ever) the first text Anna's talk loads is written over (as the Chef's, sprites.c): a menu whose
 * first answer picks the outfit with left / right (its price, or "wear" for one bought and the
 * overalls) and the second leaves. The answer buys (3000G) and puts it on at once. */
#define ANNA 13
#define PRICE 3000
#define MONEY 0x80071A5Cu
#define HELD_ITEM 0x8Au             /* the player's item in hand (+08A) */
#define MENU_CURSOR 0x8005E4A4u     /* halfword: the menu's line under the cursor (0 the first answer) */
#define PAD_STATE 0x8005E3A8u
#define PAD_LEFT 0x8000u
#define PAD_RIGHT 0x2000u
#define SOUND 0x8001FABCu
#define TEXT_BUF 0x8006E110u        /* the text being shown */
#define MAP 0x8009F790u             /* the loaded area's map number */
#define ANNA_HOUSE 166
#define TEXT_HEAD 5
#define FIELD 24
#define PICKS 11

static const uint8_t ORDER[PICKS] = { 0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11 };
static const char *const NAME_PT[OUTFITS] = { "Macacão", "Vermelho", "Verde", "Roxo", "Preto", "Ciano", "Rosa",
                                              "", "Amarelo", "Esmeralda", "Turquesa", "Azul escuro" };
static const char *const NAME_EN[OUTFITS] = { "Overalls", "Red", "Green", "Purple", "Black", "Aqua", "Pink",
                                              "", "Yellow", "Emerald", "Teal", "Dark blue" };
static int shop, pick, field_at;    /* shop: 1 wanted (the next text), 2 shown */
static uint32_t pad_was;

static int owned(int o) { return o == 0 || (MEM_R16(OWNED) >> o & 1); }

void outfit_talk_start(uint32_t villager, uint32_t player) {
    if (!g_cfg.outfitshop || g_view2_run) return;
    if (MEM_R16(villager) != ANNA || MEM_R16(player + HELD_ITEM)) return;
    if (MEM_R16(MAP) != ANNA_HOUSE) return;     /* only in her house (any season) */
    int worn = (int16_t)MEM_R16(WORN);
    pick = 0;
    for (int i = 0; i < PICKS; i++) if (ORDER[i] == worn) pick = i;
    shop = 1;
}

static uint32_t put_pick(uint32_t at) {
    uint32_t start = at;
    int o = ORDER[pick];
    at = talk_put_words(at, "< ");
    at = talk_put_words(at, (GAME_PT ? NAME_PT : NAME_EN)[o]);
    at = talk_put_words(at, " > ");
    if (o == (int16_t)MEM_R16(WORN)) at = talk_put_words(at, GAME_PT ? "atual" : "worn");
    else if (owned(o)) at = talk_put_words(at, GAME_PT ? "vestir" : "wear");
    else { at = talk_put_number(at, PRICE); at = talk_put_words(at, "G"); }
    while (at - start < FIELD) at = talk_put(at, 0x0FFD);
    return at;
}

/* a text was loaded (80022A94) */
void outfit_text_loaded(void) {
    if (g_view2_run) return;
    if (shop == 2) shop = field_at = 0;     /* another text: the menu was left */
    if (shop != 1) return;
    shop = 2;
    /* the window's first code is the portrait (0FEF - n): Anna smiling (80), as in her first
     * talk of the day; the later talks bring 0F9C, the plain face, and the shop keeps hers */
    MEM_W16(TEXT_BUF, 0x0F9F);
    talk_load_arrows();
    uint32_t at = TEXT_HEAD;
    at = talk_put_words(at, GAME_PT ? "Que tal uma roupa nova?| "
                                    : "How about a new outfit?| ");
    field_at = (int)at;
    at = put_pick(at);
    at = talk_put_words(at, GAME_PT ? "\n Não, obrigado." : "\n No, thank you.");
    talk_put(at, 0xFFFF);
}

/* each tick the text window is drawn (80022B98): left / right on the first answer */
void outfit_text_tick(CPU *c) {
    if (g_view2_run || shop != 2 || !field_at) return;
    uint32_t held = MEM_R32(MEM_R32(PAD_STATE));
    uint32_t pressed = held & ~pad_was;
    pad_was = held;
    if (!(pressed & (PAD_LEFT | PAD_RIGHT)) || MEM_R16(MENU_CURSOR) != 0) return;
    pick = pressed & PAD_RIGHT ? (pick + 1) % PICKS : (pick + PICKS - 1) % PICKS;
    put_pick((uint32_t)field_at);
    talk_game_call(c, SOUND, 5, 0);
}

/* a menu answered (80022CDC, a0 = 1.. the line) */
void outfit_menu_answered(CPU *c, uint32_t answer) {
    (void)c;
    if (g_view2_run || shop != 2) return;
    shop = field_at = 0;
    if (answer != 1) return;
    int o = ORDER[pick];
    if (!owned(o)) {
        if ((int32_t)MEM_R32(MONEY) < PRICE) {
            LOGI("outfit: %d needs %dG", o, PRICE);
            return;
        }
        MEM_W32(MONEY, MEM_R32(MONEY) - PRICE);
        MEM_W16(OWNED, (uint16_t)(MEM_R16(OWNED) | 1u << o));
    }
    MEM_W16(WORN, (uint16_t)o);
    LOGI("outfit: wearing %d (bought %04x)", o, MEM_R16(OWNED));
}

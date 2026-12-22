/* The bottom screen, in the game's own look: the time and the purse on top, pages for the rucksack,
 * the map, the animals, the crops, the people and the farm, and a small gear for the settings.
 * START pauses the game here: the top screen goes dark and the buttons work the pages.
 *
 * Touches and buttons are handled in the game's thread (it costs next to nothing); drawing, reading
 * the disc and writing hmbtn.ini are done by a thread of lower priority, in the time the game
 * leaves free.
 *
 * Changing the tool or the item goes through the game's own R1 / R2, so its animation, sound and
 * rules stay: R1 takes the rucksack's first tool and puts the one in hand last (800C9E3C). The
 * wanted one is moved to the first place, the button is pressed for the game, and afterwards the
 * places are put back in the order they had, so the things do not move about on the screen.
 *
 * From Nerqs/HMBTN-ReFarmed-3ds (MIT, (c) 2026 Gabriel Bigardi, DarkSpartan); adapted to this
 * port: ui_port.h takes the place of the other port's port.h (its gpu_thread view hooks are
 * platform_3ds.c's), the title screen is told by c3d_is_title_screen() instead of the other
 * port's g_title_draws counter, the settings gear gains a "3DS" group with this port's own
 * options (second_screen_3ds.c), and the pause loop leaves the game through g_quit / the
 * restart the settings can ask for. The title screen's bottom is this port's (c3d_renderer.c
 * draws the game's title art there): the pages below are only shown in a game. */
#include <sys/stat.h>
#include "ui_port.h"
#include "ui.h"
#include "psx_recomp.h"
#include "text_pt.h"
#include "second_screen_3ds.h"

/* ------------------------------------------------------------------ what the player carries */
#define PLAYER 0x80071A00u
#define BAG_LEVEL 0x1Eu                 /* 0, 1, 2: 2, 4, 8 places */
#define GAME_HELD 0x801231F4u           /* the buttons the farm / town control is about to read */
#define GAME_PRESSED 0x801231F8u
#define GAME_R1 0x8u
#define GAME_R2 0x2u
#define GAME_TRIANGLE 0x10u
#define GAME_SQUARE 0x80u
#define PICTURES 0x800A0494u            /* 9 tools' numbers, 9 items', then their records (30 bytes each) */

enum { TOOL, ITEM };
static const u32 hand_at[2] = { PLAYER + 0x84, PLAYER + 0x8A }, bag_at[2] = { PLAYER + 0x90, PLAYER + 0xC0 };
typedef struct { u16 id, flag, n; } Thing;      /* as in the game's memory: 6 bytes */
typedef struct { Thing hand[2], bag[2][8]; int places, in_game, basket; } Carried;      /* basket: how many in it, -1 not carried */
#define BASKET 100                      /* the shipping basket, and how many it holds (runtime/shipbin.c) */
#define BASKET_N 0x800712C0u
#define BASKET_MOST 30

static Thing get(u32 at) { return (Thing){ (u16)MEM_R16(at), (u16)MEM_R16(at + 2), (u16)MEM_R16(at + 4) }; }
static void put(u32 at, Thing t) { MEM_W16(at, t.id); MEM_W16(at + 2, t.flag); MEM_W16(at + 4, t.n); }
static bool same(const Thing *a, const Thing *b) { return !memcmp(a, b, 8 * sizeof *a); }
static int s16_at(u32 at) { return (s16)MEM_R16(at); }

/* ------------------------------------------------------------------ the patches */
typedef struct {
    const char *key, *name, *text;
    int *value, on;
    u8 save;                            /* changes what is saved: asks first, keeps a copy of the card */
    u8 restart;                         /* applied when the game starts */
    int wanted, stored;
} Patch;
#define P(key, field, on, save, restart, name, text) { key, name, text, &g_cfg.field, on, save, restart, 0, 0 }
/* (this port: the other port's better3d / abswap / giftback patches are dropped: this runtime
 * has no such fields; A/B swapping is a "3DS" group row below, and there is no giftback here) */
static Patch comfort[] = {
    P("textspeed", textspeed, 2, 0, 0, "Velocidade do texto", "1x é o original. Toque para mudar, até 4x"),
    P("quickui", quickui, 1, 0, 0, "Janelas rápidas", "Menus na hora e portas mais rápidas"),
    P("autoslot", autoslot, 1, 0, 0, "Salvar sem perguntar", "Usa direto o cartão de memória 1"),
    P("fastcard", fastcard, 1, 0, 0, "Cartão rápido", "Menos espera ao salvar e carregar"),
    P("fastload", fastload, 1, 0, 0, "Carregar mais rápido", "Menos tempo no Now Loading e nas portas"),
    P("fastcd", fast_cd, 8, 0, 0, "Disco rápido", "Lê o disco mais rápido ao carregar"),
    P("skipscenes", skipscenes, 1, 0, 0, "Acelerar cenas", "Segure START durante uma cena"),
    P("emptybag", emptybag, 1, 0, 0, "Mochila vazia não trava", "R e ZR não param você sem ter o que trocar"),
    P("clock24", clock24, 1, 0, 0, "Relógio de 24 horas", "14:30 no lugar de PM 2:30"),
    P("birthdays", birthdays, 1, 0, 0, "Aniversários", "Marcados no calendário da sua casa"),
    P("friendpage", friendpage, 1, 0, 0, "Página de amizades", "Corações da cidade, no menu do START"),
    P("animalmarks", animalmarks, 1, 0, 0, "Avisos nos animais", "Mostra o cuidado que falta hoje"),
    P("mailmark", mailmark, 1, 0, 0, "Aviso de carta", "Um envelope na caixa de correio"),
    P("tvmark", tvmark, 1, 0, 0, "Aviso da TV", "Lembra das compras na TV aos sábados"),
    P("eggmarks", eggmarks, 1, 0, 0, "Qualidade dos ovos", "Uma letra na figura: N, G ou E"),
    P("doorreach", doorreach, 1, 0, 0, "Portas mais fáceis", "Abrem mesmo sem ficar bem no meio"),
    P("eggreach", eggreach, 1, 0, 0, "Ovos mais fáceis", "Pega o ovo sem ficar bem alinhado"),
    P("shipreach", shipreach, 1, 0, 0, "Caixa de venda maior", "Item jogado perto da caixa também entra"),
    P("spritechair", spritechair, 1, 0, 0, "Cadeira do duende", "Corrige o pé cortado na casa dos duendes"),
    P("randomnames", randomnames, 1, 0, 0, "Nomes sorteados", "SELECT sugere um nome na hora de batizar"),
};
static Patch rules[] = {
    P("bagstack", bagstack, 1, 1, 1, "Empilhar na mochila", "99 por lugar. Guarde tudo antes de desligar"),
    P("pileamount", pileamount, 1, 0, 0, "Escolher a quantidade", "Com a opção de cima: quantos mover"),
    P("shipopen", shipopen, 1, 0, 0, "Abrir a caixa de venda", "Pegue de volta o que pôs hoje"),
    P("bulkfood", bulkfood, 1, 0, 0, "Comprar em quantidade", "A loja pergunta quantos você quer"),
    P("cropwalk", cropwalk, 1, 0, 0, "Andar nas plantações", "Dá para chegar no meio do 3x3"),
    P("runthrough", runthrough, 1, 0, 0, "Passar pelos animais", "Correndo, vacas e ovelhas não bloqueiam"),
    P("bellherd", bellherd, 1, 0, 0, "Sino chama todos", "Todos saem do celeiro, ou voltam para ele"),
    P("nowilddog", nowilddog, 1, 0, 0, "Sem cão selvagem", "Ele não ataca os animais à noite"),
    P("earlycabinet", earlycabinet, 1, 0, 0, "Armário desde o começo", "As caixas da primeira casa viram armário"),
    P("sturdygreenhouse", sturdygreenhouse, 1, 0, 0, "Estufa resistente", "Tempestades não quebram a estufa"),
    P("biggreenhouse", biggreenhouse, 1, 1, 1, "Estufa maior", "Mais 12 fileiras de canteiros"),
    P("bigfridge", bigfridge, 1, 1, 1, "Geladeira grande", "À venda na TV: mais 64 lugares"),
    P("buildorder", buildorder, 1, 1, 1, "Escolher a construção", "Você decide a ordem com o carpinteiro"),
    P("spritehire", spritehire, 1, 1, 1, "Contratar duendes", "Pagos, por uma semana ou 30 dias"),
    P("outfitshop", outfitshop, 1, 1, 1, "Loja de roupas", "A Anna vende macacões de 10 cores"),
};
static Patch cheats[] = {
    P("cheat_stamina", cheat_stamina, 1, 0, 0, "Energia sem fim", "Você nunca cansa nem desmaia"),
    P("cheat_clock", cheat_clock, 1, 0, 0, "Parar o relógio", "O dia só passa quando você dorme"),
    P("cheat_bag", cheat_bag, 1, 1, 0, "Mochila maior", "Oito lugares. Fica no save"),
    P("cheat_items", cheat_items, 1, 1, 0, "Materiais no máximo", "Madeira, feno e ração: 999. Fica no save"),
    P("cheat_tools", cheat_tools, 1, 1, 0, "Ferramentas treinadas", "Nível máximo. Fica no save"),
    P("cheat_money", cheat_money, 100000, 1, 1, "Começar com 100.000 G", "Ao entrar na fazenda. Fica no save"),
};
#define COUNT(a) (int)(sizeof a / sizeof *a)
static struct { const char *name; Patch *p; int n, scroll; } groups[3] = {
    { "Conforto", comfort, COUNT(comfort), 0 }, { "Jogo", rules, COUNT(rules), 0 }, { "Trapaças", cheats, COUNT(cheats), 0 },
};

/* ------------------------------------------------------------------ state */
enum { BAG, MAP, ANIMALS, CROPS, PEOPLE, FARM, SETTINGS, PAGES };
/* the tab bar: the six pages and the gear, seven slots of the same width over the 320 pixels (3 + 7 * 45 - 2 + 4) */
enum { H_HEAD = 28, H_TABS = 34, Y_TABS = 240 - H_TABS, X_TABS = 3, W_TAB = 45, W_SLOT = W_TAB - 2, X_GEAR = X_TABS + 6 * W_TAB, H_PAGE = Y_TABS - H_HEAD };
static int tab_at(int x) { int i = (x - X_TABS) / W_TAB; return x < X_TABS ? 0 : i > 6 ? 6 : i; }      /* (6: the gear) */
static int page = BAG, group;
static struct { int n, row, top, h, scroll, sel; } lists[PAGES + 1];   /* the pages with rows: set where they are drawn */
static struct { int kind, row, col; } bag_sel = { TOOL, 0, 2 };   /* columns 0 and 1: the hands, 2-5: the rucksack */
static int place_sel = -1;
#define LIKES PAGES                     /* the list of one person's tastes: in the people's page */
static volatile int person = -1;        /* the one whose window is open there */
static volatile int farm_view;          /* the game's own farm map on the top screen: 1 its town map asked, 2 "see the farm" asked, 3 open, 4 back to the town map, being closed */
#define GRID 7                          /* its things: so many a row, */
#define X_GRID 68
#define HIDDEN 0xFFFF                   /* ... 0 none, this a "?" */
static u16 grid[80][GRID];
static volatile int liked_sel;          /* the one whose name is shown */
static int list_now(void) { return page == PEOPLE && person >= 0 ? LIKES : page; }
static int second, second_stored;       /* the tool of the X button: it stays in the rucksack until it is used */
static bool for_x;                      /* the next tool touched is for X */
static Thing shown_thing;               /* the last one touched or picked up: the text under the rucksack is about it */
#define TEXT_TICKS 240                  /* two lines of a description: 4 seconds */
static int shown_at;                    /* ... since this tick, */
static volatile int shown_for;          /* ... for so many: until it has been read */
static Patch *volatile asking;          /* the question on the screen: this one changes the save */
static volatile int backup;             /* 1 asked for, 2 done, 3 could not */
static volatile bool store;             /* hmbtn.ini to be written */
static Carried now;
static char note[80];
static int note_until, clock_now, tick;  /* tick: goes on while the game is paused */
static char meter[6][48];
static volatile u32 changed = 1;        /* the picture is out of date */
static volatile bool quit;
static Thread painter;
static volatile bool paused;
static volatile enum { NB_OFF, NB_OPENING, NB_OPEN, NB_CLOSING } notebook;   /* the game's own START menu, on this screen */
static int notebook_until;

static void open_page(int p);
static void show_thing(const Thing *t) { shown_thing = *t; shown_at = tick; shown_for = TEXT_TICKS; changed++; }
static void say(const char *s) { snprintf(note, sizeof note, "%s", s); note_until = tick + 110; changed++; }
extern int g_ss_tips;                   /* second_screen_3ds.c: the hints that go away by themselves (say keeps the warnings) */
static void tip(const char *s) { if (g_ss_tips) say(s); }

/* ------------------------------------------------------------------ changing the tool / the item */
static struct {
    int step, kind, until, pressed;
    u16 id;
    Thing before[8], hand, moved[8], after[8];
} job;
enum { IDLE, STOW, TAKE, SWAP };

/* the game's rule (800D5810): the basket, the animals, what is eaten at once and others are only carried in the hands */
static bool goes_in_bag(u16 id) { return id && id < 350 && MEM_R32(MEM_R32(0x8006C858u) + id * 40u + 24) >> 31; }

/* with bagstack (runtime/fixes.c) a place of the rucksack holds up to 99 of what piles in storage; the hands one */
#define PILE_MOST 99
static bool piles(u16 id) { return g_cfg.bagstack && id && id < 350 && !MEM_R8(MEM_R32(0x8006C858u) + id * 40u + 2); }
static int many(const Thing *t) { return (s16)t->n < 1 ? 1 : (s16)t->n; }

/* where the hands' item goes when put away (as R2 and bagstack do): its own pile, else a free place; -1 full */
static int room_for(const Thing *bag, int places, u16 id) {
    for (int i = 0; piles(id) && i < places; i++) if (bag[i].id == id && many(&bag[i]) < PILE_MOST) return i;
    for (int i = 0; i < places; i++) if (!bag[i].id) return i;
    return -1;
}

static void put_at(Thing *bag, int i, Thing h) {
    if (bag[i].id) bag[i].n = (u16)(many(&bag[i]) + 1);
    else { bag[i] = h; bag[i].n = 1; }
}

/* the item of place k to the hands, the one in them to the rucksack: what happens in memory, and what the
 * pause shows beforehand.  One comes out of a pile; NULL done, else why not ("" nothing to say) */
static const char *to_hands(Thing *hand, Thing *bag, int places, int k) {
    Thing t = bag[k], h = *hand;
    if (!t.id) return "";
    if (h.id && !goes_in_bag(h.id)) return "O que está na mão não vai na mochila";
    if (!(piles(t.id) && many(&t) >= 2)) { bag[k] = h; *hand = t; return NULL; }
    if (h.id == t.id) return "";
    int to = h.id ? room_for(bag, places, h.id) : -1;
    if (h.id && to < 0) return "A mochila está cheia";
    bag[k].n = (u16)(many(&t) - 1);
    *hand = t;
    hand->n = 1;
    if (h.id) put_at(bag, to, h);
    return NULL;
}

static void press(u32 button) {
    MEM_W32(GAME_HELD, MEM_R32(GAME_HELD) | button);
    MEM_W32(GAME_PRESSED, MEM_R32(GAME_PRESSED) | button);
}

static void read_bag(int kind, Thing *t) { for (u32 i = 0; i < 8; i++) t[i] = get(bag_at[kind] + i * 6); }
static void write_bag(int kind, const Thing *t) { for (u32 i = 0; i < 8; i++) put(bag_at[kind] + i * 6, t[i]); }

/* the wanted thing to the first place, and the order wanted afterwards */
static bool arrange(void) {
    Thing t[8];
    int n = 0, k = -1;
    read_bag(job.kind, job.before);
    job.hand = get(hand_at[job.kind]);
    memset(t, 0, sizeof t);
    for (int i = 0; i < 8; i++) if (job.before[i].id) t[n++] = job.before[i];
    for (int i = 0; i < n && k < 0; i++) if (t[i].id == job.id) k = i;
    if (k < 0) return false;
    memset(job.moved, 0, sizeof job.moved);
    job.moved[0] = t[k];
    for (int i = 0, m = 1; i < n; i++) if (i != k) job.moved[m++] = t[i];
    memcpy(job.after, t, sizeof t);
    job.after[k] = job.hand;                        /* what was in hand takes its place */
    write_bag(job.kind, job.moved);
    return true;
}

static void give_up(const char *why) {
    Thing t[8];
    if (job.step == TAKE) {
        read_bag(job.kind, t);
        if (same(t, job.moved)) write_bag(job.kind, job.before);
    }
    job.step = IDLE;
    say(why);
}

/* ------------------------------------------------------------------ the second tool
 * X uses it: it trades places with the tool in hand (what R1 does too, besides the figure over the
 * player's head), the game sees Square, and they trade back when the player stands still again. */
static struct { bool on, hold, fresh; int until; } x_button;       /* hold: X is down; fresh: not seen by the control yet */
static struct { bool on; int place; u16 back; } duo;
static bool old_x;                       /* testing, bagmenu = 1: X opens the game's own window */

static int place_of_tool(u16 id) {                  /* upgraded meanwhile: the same kind of tool */
    int like = -1;
    for (int i = 0; i < 8; i++) {
        u16 t = (u16)MEM_R16(bag_at[TOOL] + (u32)i * 6);
        if (t && t == id) return i;
        if (t && t <= 25 && id <= 25 && (t - 1) / 5 == (id - 1) / 5) like = i;
    }
    return like;
}

static bool trade(int place) {                     /* the tool in hand and the one at that place */
    if (place < 0) return false;
    u32 at = bag_at[TOOL] + (u32)place * 6;
    Thing a = get(hand_at[TOOL]), b = get(at);
    put(hand_at[TOOL], b);
    put(at, a);
    return true;
}

#define PLAYER_STATE (PLAYER + 108)
#define USING 0x20801870u
#define NOT_NOW (USING | 0x4000014Au)                   /* what keeps the control from minding R1 and R2 (800C9488) */

/* an item of the rucksack for the one in hand.  R2 puts that one away first, which takes a free place;
 * the game's own window changes the two over in memory, and so does this, with what 800CCF58 does after it. */
static void swap_items(void) {
    u32 state = MEM_R32(PLAYER_STATE);
    Thing hand = get(hand_at[ITEM]), bag[8];
    if (state & NOT_NOW) return;
    job.step = IDLE;
    changed++;
    read_bag(ITEM, bag);
    int k = 0, places = 2 << (s16_at(PLAYER + BAG_LEVEL) & 3);
    while (k < 8 && bag[k].id != job.id) k++;
    if (k == 8 || places > 8) return;
    const char *no = to_hands(&hand, bag, places, k);
    if (no) { if (*no) say(no); return; }
    write_bag(ITEM, bag);
    put(hand_at[ITEM], hand);
    u32 kind = MEM_R16(MEM_R32(0x8006C858u) + hand.id * 40u) & 0x180;
    MEM_W32(PLAYER_STATE, (state & 0xE7FFFFFFu) | (kind ? 0x08000000u : 0x10000000u) | 0x8000u);
    if (g_cfg.bagstack) bag_stack_pictures();
}

static void second_tool(void) {
    if (duo.on) {
        if (x_button.hold) MEM_W32(GAME_HELD, MEM_R32(GAME_HELD) | GAME_SQUARE);        /* charging */
        else if (!(MEM_R32(PLAYER_STATE) & USING)) {
            if (get(bag_at[TOOL] + (u32)duo.place * 6).id != duo.back) duo.place = duo.back ? place_of_tool(duo.back) : -1;
            trade(duo.place);
            duo.on = false;
            changed++;
        }
        return;
    }
    if (!x_button.fresh) return;
    x_button.fresh = false;
    if (clock_now > x_button.until) return;
    if (get(hand_at[ITEM]).id) { say("Guarde o item da mão para usar o X"); return; }
    Thing hand = get(hand_at[TOOL]);
    if (second && hand.id == second) { press(GAME_SQUARE); return; }
    duo.place = second ? place_of_tool((u16)second) : -1;
    if (!trade(duo.place)) { open_page(BAG); tip("Escolha na bolsa a ferramenta do X"); return; }
    duo.on = true;
    duo.back = hand.id;
    press(GAME_SQUARE);
}

static void set_second(int place) {                 /* -1: none */
    u16 id = place < 0 ? 0 : now.bag[TOOL][place].id;
    if (place >= 0 && !id) return;
    if (!now.in_game) { say("Agora não dá para trocar"); return; }      /* the demo's tools */
    second = id;
    for_x = false;
    note[0] = 0;
    store = true;
    changed++;
}

/* the title screen left alone shows the game played by itself: a normal game but for bit 0 of 80070C88
 * (set at 800B8D78, cleared when the title comes back). 4000 of 8006C844 is a diary being chosen. */
static volatile bool demo;              /* the pages are there, but nothing in them acts */
static volatile int farm_frame = -1000; /* the last frame the farm or the town ran in */
static volatile bool at_title = true;
static volatile bool after_title;      /* the title left for a game, not in it yet: black, then the pages fade in */
static volatile int fade_from = -100;
#define FADE 18   /* no pages: one picture, and the patches behind the gear */
static volatile bool say_start = true;
static void look_for_demo(void) {
    static int title_frame;
    /* (this port: the title screen is c3d_renderer.c's, told by c3d_is_title_screen(); the other
     * port's g_title_draws counter does not exist here) */
    bool diary = (MEM_R32(0x8006C844) & 0x4000) != 0, d = demo;
    bool title = c3d_is_title_screen();
    if (title) title_frame = clock_now, after_title = true;             /* (every frame it is up: the START line stays) */
    if (title || diary) { now.in_game = 0; d = false; }
    else if (farm_frame + 10 >= clock_now) d = (MEM_R32(0x80070C88) & 1) != 0;
    if (d) now.in_game = 0;
    tastes_frame(clock_now, title, !d && now.in_game && now.in_game + 4 >= clock_now);
    bool s = !diary && title_frame + 30 >= clock_now;
    if (say_start != s) { say_start = s; changed++; }
    if (demo != d) { demo = d; LOGI("demo %d", d); changed++; }
    bool t = !now.in_game && !d;
    if (t != at_title) {
        at_title = t; LOGI("title picture %d", t); if (!asking) page = BAG; changed++;
        if (!t && after_title) { after_title = false; fade_from = clock_now; }
    }
    if (clock_now - fade_from <= FADE) changed++;
}

/* just before the game's control reads the buttons (it only does while the player is in control) */
void __real_quick_bag_filter(void);
void __wrap_quick_bag_filter(void) {
    __real_quick_bag_filter();
    if (demo) return;
    now.in_game = clock_now;
    if (!old_x) {                                   /* (the game's own rucksack window) */
        MEM_W32(GAME_HELD, MEM_R32(GAME_HELD) & ~GAME_TRIANGLE);
        MEM_W32(GAME_PRESSED, MEM_R32(GAME_PRESSED) & ~GAME_TRIANGLE);
    }
    if (!job.step && !old_x) second_tool();
    if (job.step == STOW) {                         /* the item in hand goes into the rucksack first */
        if (!get(hand_at[ITEM]).id) job.step = job.id && arrange() ? TAKE : IDLE;
        else if (!(MEM_R32(PLAYER_STATE) & NOT_NOW) && clock_now >= job.pressed) { press(GAME_R2); job.pressed = clock_now + 30; }
    }
    if (job.step == SWAP) swap_items();
    if (job.step != TAKE) return;
    Thing t[8];
    read_bag(job.kind, t);
    if (same(t, job.moved)) { press(job.kind == TOOL ? GAME_R1 : GAME_R2); return; }
    if (get(hand_at[job.kind]).id == job.id && job.hand.id) {   /* done; the old one went last: back in order */
        Thing want[8];
        int n = 0;
        memset(want, 0, sizeof want);
        for (int i = 1; i < 8; i++) if (job.moved[i].id) want[n++] = job.moved[i];
        want[n] = job.hand;
        if (same(t, want)) write_bag(job.kind, job.after);
    }
    job.step = IDLE;
}

/* while the game is paused: what should be in the hands afterwards (shown at once) */
static struct { bool on; u16 want[2]; int until; } plan;

static void take(int kind, u16 id) {                /* 0: only put away the item in hand */
    if (job.step) return;
    job.kind = kind;
    job.id = id;
    job.pressed = 0;
    job.until = clock_now + 150;
    if (kind == ITEM && id && get(hand_at[ITEM]).id) job.step = SWAP;
    else if (get(hand_at[ITEM]).id) job.step = STOW;        /* with an item in hand R1 does nothing and R2 puts it away */
    else if (id && arrange()) job.step = TAKE;
    changed++;
}

static void choose(int kind, int place) {           /* -1: put away what is in hand */
    Thing t = { 0, 0, 0 };
    if (place >= 0) t = now.bag[kind][place];
    if (place >= 0 && !t.id) return;
    if (now.hand[ITEM].id) {                        /* what the game would not do is not shown either */
        Thing h = now.hand[ITEM], b[8];
        const char *no = NULL;
        memcpy(b, now.bag[ITEM], sizeof b);
        if (!goes_in_bag(h.id)) no = "O que está na mão não vai na mochila";
        else if (kind == TOOL || place < 0) no = room_for(b, now.places, h.id) < 0 ? "A mochila está cheia" : NULL;
        else no = to_hands(&h, b, now.places, place);
        if (no) { if (*no) say(no); return; }
    }
    if (!paused) {
        if (now.in_game + 12 < clock_now || duo.on || job.step) { say("Agora não dá para trocar"); return; }
        take(kind, t.id);
        return;
    }
    if (kind == TOOL && now.hand[ITEM].id) choose(ITEM, -1);        /* (the game's rule) */
    if (kind == ITEM) {                             /* (piles: one comes out, one goes onto its own) */
        if (place >= 0) to_hands(&now.hand[ITEM], now.bag[ITEM], now.places, place);
        else { put_at(now.bag[ITEM], room_for(now.bag[ITEM], now.places, now.hand[ITEM].id), now.hand[ITEM]); memset(&now.hand[ITEM], 0, sizeof(Thing)); }
        plan.on = true;
        changed++;
        return;
    }
    Thing hand = now.hand[kind];
    if (place >= 0) now.bag[kind][place] = hand;
    else {
        int free = 0;
        while (free < now.places && now.bag[kind][free].id) free++;
        if (free == now.places) { say("A mochila está cheia"); return; }
        now.bag[kind][free] = hand;
    }
    now.hand[kind] = t;
    if (kind == TOOL && second && t.id == second) { second = hand.id; store = true; }
    plan.on = true;
    changed++;
}

static void follow_plan(void) {
    if (!plan.on || job.step) return;
    if (clock_now > plan.until) { plan.on = false; return; }
    if (now.in_game + 4 < clock_now) return;
    if (plan.want[TOOL] && get(hand_at[TOOL]).id != plan.want[TOOL]) take(TOOL, plan.want[TOOL]);
    else if (get(hand_at[ITEM]).id != plan.want[ITEM]) take(ITEM, plan.want[ITEM]);
    else plan.on = false;
}

/* ------------------------------------------------------------------ the game's numbers */
#define TIME 0x80070CF0u                /* year, season, day - 1, weekday, hour, minute */
#define MONEY 0x80071A5Cu
#define STAMINA 0x80071A12u             /* left, the most, tiredness */
#define AREA 0x80071AFEu
#define MENU_FLAGS 0x8006C844u
#define MENU_BUSY 0x18000000u
#define MENU_OPEN 0x00800000u
#define PERSON(id) (0x80076220u + (u32)(id) * 0x1D4u)
#define FIELD 0x80071DFCu
#define HOTHOUSE 0x80074124u

static const char *const seasons[4] = { "Primavera", "Verão", "Outono", "Inverno" };
static const char *const season_short[4] = { "Pri", "Ver", "Out", "Inv" };
static const char *const weekdays[7] = { "Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sáb" };

/* the number and first portrait of each (runtime/friends.c) */
static const struct { u8 id; const char *name; u16 face; } people[] = {
    { 3, "Karen", 11 }, { 7, "Ann", 37 }, { 9, "Elli", 53 }, { 14, "Mary", 84 }, { 20, "Popuri", 121 }, { 1, "Jeff", 0 },
    { 2, "Sasha", 6 }, { 4, "Saibara", 19 }, { 5, "Gray", 24 }, { 6, "Doug", 32 }, { 8, "Doctor", 46 }, { 10, "Carter", 62 },
    { 11, "Cliff", 67 }, { 12, "Basil", 74 }, { 13, "Anna", 79 }, { 15, "Barley", 94 }, { 16, "May", 99 }, { 17, "Thomas", 104 },
    { 18, "Lillia", 109 }, { 19, "Rick", 114 }, { 21, "Duke", 130 }, { 22, "Manna", 136 }, { 23, "Ellen", 141 }, { 24, "Gotz", 146 },
    { 25, "Kai", 152 }, { 26, "Zack", 159 }, { 28, "Harris", 169 }, { 29, "Kano", 174 }, { 31, "Louis", 185 }, { 32, "Greg", 190 },
    { 34, "Stu", 200 }, { 35, "Won", 247 },
};

/* the Harvest Sprites, in the order of their records, and their portraits */
static const struct { const char *name; u16 face; } elves[7] = {
    { "Chef", 164 }, { "Nappy", 237 }, { "Timid", 242 }, { "Hoggy", 222 }, { "Staid", 217 }, { "Bold", 227 }, { "Aqua", 232 } };
#define ELF(i) (0x8007A638u + (u32)(i) * 0xF8)
#define BORN (COUNT(people) + COUNT(elves))

/* the map's 15 points, from the game's tables (80128424: areas to points, 801284AC: where they are) */
enum { PLACES = 15, AWAY = -1, ROAD = -2 };
static const struct { s16 x, y; const char *name; } places[PLACES] = {
    { 137, 94, "Sua fazenda" }, { 185, 121, "Granja" }, { 210, 140, "Rancho Yodel" }, { 167, 67, "Ferreiro e vinícola" },
    { 197, 46, "Biblioteca e casas" }, { 231, 62, "Mercado e clínica" }, { 266, 90, "Igreja" }, { 204, 85, "Pousada" },
    { 234, 112, "Praça das Rosas" }, { 261, 134, "Praia" }, { 140, 150, "Casa do Gotz" }, { 80, 100, "Fonte termal" },
    { 48, 78, "Lago" }, { 87, 52, "Montanha" }, { 109, 25, "Topo da montanha" },
};
static int place_of(int area) {
    static const u8 runs[][3] = { { 1, 6, 0 }, { 48, 50, 1 }, { 8, 10, 2 }, { 34, 38, 3 }, { 20, 25, 4 }, { 29, 33, 5 }, { 39, 41, 6 }, { 26, 28, 7 },
        { 42, 42, 8 }, { 44, 45, 9 }, { 52, 53, 10 }, { 12, 12, 11 }, { 17, 17, 11 }, { 68, 77, 11 }, { 13, 13, 12 }, { 18, 18, 12 }, { 56, 66, 12 },
        { 14, 14, 13 }, { 15, 15, 14 } };
    if (area <= 0 || area == 54) return AWAY;
    for (int i = 0; i < COUNT(runs); i++) if (area >= runs[i][0] && area <= runs[i][1]) return runs[i][2];
    return ROAD;
}

/* ------------------------------------------------------------------ touch and buttons */
static bool in(int x, int y, int bx, int by, int w, int h) { return x >= bx && x < bx + w && y >= by && y < by + h; }

static void set_patch(Patch *p) {
    if (p->value == &g_cfg.textspeed) p->wanted = p->wanted >= 4 ? 1 : p->wanted + 1;
    else p->wanted = p->wanted ? 0 : p->on;
    if (p->restart) say(p->wanted ? "Vai valer ao abrir o jogo de novo" : "Desliga ao abrir o jogo de novo");
    else *p->value = p->wanted;
    store = true;
    changed++;
}

static void tap_patch(int i) {
    if (group == 3 || i < 0 || i >= groups[group].n) return;
    Patch *p = &groups[group].p[i];
    if (p->save && !p->wanted) { asking = p; changed++; }
    else set_patch(p);
}

static void all_off(void) {
    for (int g = 0; g < 3; g++)
        for (int i = 0; i < groups[g].n; i++) {
            Patch *p = &groups[g].p[i];
            if (p->value != &g_cfg.textspeed) { if (p->wanted) set_patch(p); }
            else if (p->wanted != 1) { p->wanted = 4; set_patch(p); }
        }
    say("Todos os patches foram desligados");
}

static int label_until = -1;                    /* the name of a page just opened, over its tab, until then */
static void open_page(int p) { if (p != page) label_until = tick + 75; page = p; for_x = false; shown_thing.id = 0; place_sel = person = -1; changed++; }
static void open_farm_view(void);
static void open_person(int i) { person = i < 0 ? -1 : i % BORN; liked_sel = 0; lists[LIKES].scroll = 0; changed++; }
static void resume(void);
static void pause_game(int at);
static void open_notebook(void);

/* the rucksack as the game draws it: what is in hand on the left, the places on the right, a text below */
#define SLOT 32
#define H_PANE (2 * SLOT + 6)
#define PANE_Y(kind) (H_HEAD + 1 + (kind) * H_PANE)
#define SLOT_X(i) (99 + (i) % 4 * 54)
#define SLOT_Y(kind, i) (PANE_Y(kind) + 3 + (i) / 4 * SLOT)
#define HAND_X(i) (10 + (i) * 45)        /* the tool of Y, the tool of X */
#define HAND_Y(kind) (PANE_Y(kind) + 17)
#define ITEM_X 32
#define Y_TEXT PANE_Y(2)
#define Y_SETS (H_HEAD + 24)            /* the settings' own tabs */
#define W_SET 63                        /* each of the five, 2 + 5 * 63 = 317 */
#define Y_LIKES (H_HEAD + 50)           /* a person's window: the list, the way back */
#define X_BACK 246
#define Y_BOOK 166                      /* the farm page's button */

static void scroll_to(int p, int s) {
    int most = lists[p].n * lists[p].row - lists[p].h;
    if (lists[p].row) s = (s + lists[p].row / 2) / lists[p].row * lists[p].row;      /* whole rows */
    s = s < 0 || most < 0 ? 0 : s > most ? most : s;
    if (s != lists[p].scroll) { lists[p].scroll = s; changed++; }
}

static void set_group(int g) { group = (g + 5) % 5; lists[SETTINGS].scroll = lists[SETTINGS].sel = 0; changed++; }

static int place_near(int x, int y) {
    int best = -1, d = 24 * 24;
    for (int i = 0; i < PLACES; i++) {
        int dx = x - places[i].x, dy = y - H_HEAD - places[i].y;
        if (dx * dx + dy * dy < d) { d = dx * dx + dy * dy; best = i; }
    }
    return best;
}

static void tap(int x, int y) {                     /* let go without having dragged */
    if (asking) {
        if (!backup && in(x, y, 20, 150, 135, 40)) { asking = NULL; changed++; }
        else if (!backup && in(x, y, 165, 150, 135, 40)) { backup = 1; changed++; }
        return;
    }
    if (page == MAP) { int p = place_near(x, y); place_sel = p == place_sel ? -1 : p; changed++; }
    else if (page == PEOPLE && person >= 0) {
        if (in(x, y, X_BACK - 12, H_HEAD, 320, 30)) open_person(-1);
        else if (lists[LIKES].row && in(x, y, X_GRID, lists[LIKES].top, GRID * 34, lists[LIKES].h)) {
            int j = (y - lists[LIKES].top + lists[LIKES].scroll) / lists[LIKES].row, id = j < lists[LIKES].n && j < COUNT(grid) ? grid[j][(x - X_GRID) / 34] : 0;
            liked_sel = id == HIDDEN ? 0 : id;
            changed++;
        }
    }
    else if (page == PEOPLE && lists[PEOPLE].row && in(x, y, 4, lists[PEOPLE].top, 304, lists[PEOPLE].h)) {
        int i = (y - lists[PEOPLE].top + lists[PEOPLE].scroll) / lists[PEOPLE].row;
        if (i < BORN) { lists[PEOPLE].sel = i; open_person(i); }
    }
    else if (page == CROPS && in(x, y, 2, H_HEAD + 1, 190, H_PAGE - 2)) open_farm_view();     /* "Seu campo": the game's farm map */
    else if (page == FARM && in(x, y, 10, Y_BOOK, 300, 34)) open_notebook();
    else if (page == SETTINGS && y < Y_SETS) set_group(x < 2 ? 0 : (x - 2) / W_SET > 4 ? 4 : (x - 2) / W_SET);   /* (this port: five groups) */
    else if (page == SETTINGS && group == 4) { if (in(x, y, 8, 166, 304, 36)) all_off(); }
    else if (page == SETTINGS && lists[SETTINGS].row) {
        lists[SETTINGS].sel = (y - lists[SETTINGS].top + lists[SETTINGS].scroll) / lists[SETTINGS].row;
        if (group == 3) second_screen_3ds_opt_tap(lists[SETTINGS].sel);   /* (the port's own options) */
        else tap_patch(lists[SETTINGS].sel);
    }
}

static void touch(bool held, int x, int y) {
    static bool was, moved;
    static int y0, scroll0, lx, ly;
    int l = list_now();
    if (held) { lx = x; ly = y; }
    if (held && !was) {
        y0 = y;
        moved = false;
        scroll0 = lists[l].scroll;
        if (asking) {}
        else if (at_title && (y >= Y_TABS || y < H_HEAD || page != SETTINGS)) {
            if (y >= Y_TABS && x >= X_GEAR) open_page(page == SETTINGS ? BAG : SETTINGS);
            moved = true;
        }
        else if (y >= Y_TABS) { open_page(tab_at(x)); moved = true; }
        else if (y < H_HEAD) {
            moved = true;
            if (x > 284) { if (paused) resume(); else pause_game(-1); }
        } else if (page == BAG) {
            moved = true;
            for (int kind = 0; kind < 2; kind++) {
                for (int i = 0; i < 8; i++) {
                    if (!in(x, y, SLOT_X(i) - 1, SLOT_Y(kind, i), 54, SLOT)) continue;
                    if (now.bag[kind][i].id) show_thing(&now.bag[kind][i]);
                    if (kind == TOOL && for_x) set_second(i); else choose(kind, i);
                }
            }
            if (in(x, y, 2, PANE_Y(ITEM), 92, H_PANE)) { if (now.hand[ITEM].id) choose(ITEM, -1); }
            else if (in(x, y, 2, PANE_Y(TOOL), 49, H_PANE)) { for_x = false; shown_thing.id = 0; changed++; }
            else if (in(x, y, 51, PANE_Y(TOOL), 43, H_PANE)) {
                if (for_x && second) { set_second(-1); tip("X ficou sem ferramenta"); }
                else { for_x = !for_x; if (for_x) tip("Toque na ferramenta que vai para o X"); else changed++; }
            }
        }
    } else if (held && lists[l].n && !asking && y0 >= lists[l].top && y0 < lists[l].top + lists[l].h) {     /* drag the list */
        if (abs(y - y0) > 8) moved = true;
        if (moved) scroll_to(l, scroll0 + y0 - y);
    } else if (!held && was && !moved) tap(lx, ly);
    was = held;
}

static void step_list(int d) {
    int p = list_now(), s = lists[p].sel + d, row = lists[p].row;
    if (!lists[p].n) return;
    if (p == LIKES) { scroll_to(p, lists[p].scroll + d * row); return; }       /* (nothing to choose in it) */
    lists[p].sel = s < 0 ? 0 : s >= lists[p].n ? lists[p].n - 1 : s;
    changed++;
    if (lists[p].sel * row < lists[p].scroll) scroll_to(p, lists[p].sel * row);
    if ((lists[p].sel + 1) * row > lists[p].scroll + lists[p].h) scroll_to(p, (lists[p].sel + 1) * row - lists[p].h);
}

static void step_place(int dx, int dy) {            /* the nearest place in that direction */
    int best = -1, least = 1 << 30;
    if (place_sel < 0) { place_sel = place_of(s16_at(AREA)) >= 0 ? place_of(s16_at(AREA)) : 0; changed++; return; }
    for (int i = 0; i < PLACES; i++) {
        int x = places[i].x - places[place_sel].x, y = places[i].y - places[place_sel].y;
        int along = x * dx + y * dy, across = abs(x * dy) + abs(y * dx);
        if (i == place_sel || along <= 0 || across > along * 2) continue;
        if (along + across * 2 < least) { least = along + across * 2; best = i; }
    }
    if (best >= 0) { place_sel = best; changed++; }
}

/* the bag's cursor: the hands, then 4 places a row; an item has one hand only */
static void step_bag(int dx, int dy) {
    if (dx) {
        bag_sel.col = (bag_sel.col + dx + 6) % 6;
        if (bag_sel.kind == ITEM && !bag_sel.col) bag_sel.col = dx > 0 ? 1 : 5;
    }
    if (dy && bag_sel.col < 2) { bag_sel.kind ^= 1; bag_sel.row = 0; }
    else if (dy) {
        int r = (bag_sel.kind * 2 + bag_sel.row + dy + 4) % 4;
        bag_sel.kind = r / 2; bag_sel.row = r % 2;
    }
    if (bag_sel.kind == ITEM && !bag_sel.col) bag_sel.col = 1;
    changed++;
}

static void pressed(u32 k) {                        /* only while paused */
    if (asking) {
        if (backup) return;
        if (k & KEY_A) backup = 1;
        if (k & (KEY_B | KEY_START)) asking = NULL;
        changed++;
        return;
    }
    if (k & KEY_B && page == PEOPLE && person >= 0) { open_person(-1); return; }
    if (k & (KEY_START | KEY_B)) { resume(); return; }
    if (k & (KEY_L | KEY_ZL)) { open_page((page + PAGES - 1) % PAGES); return; }
    if (k & (KEY_R | KEY_ZR)) { open_page((page + 1) % PAGES); return; }
    int dx = !!(k & KEY_RIGHT) - !!(k & KEY_LEFT), dy = !!(k & KEY_DOWN) - !!(k & KEY_UP);
    if (page == BAG) {
        if (dx | dy) { step_bag(dx, dy); shown_at = tick; note[0] = 0; }     /* (the hint covers the text) */
        int at = bag_sel.col < 2 ? -1 : bag_sel.row * 4 + bag_sel.col - 2;
        if (k & (KEY_A | KEY_Y)) {
            if (at >= 0) choose(bag_sel.kind, at);
            else if (bag_sel.kind == ITEM && now.hand[ITEM].id) choose(ITEM, -1);
        }
        if (k & KEY_X && bag_sel.kind == TOOL && (at >= 0 || bag_sel.col == 1)) set_second(at);
    } else if (page == MAP) {
        if (dx | dy) step_place(dx, dx ? 0 : dy);
        else if (k & KEY_A) { if (place_sel < 0) step_place(0, 0); else { place_sel = -1; changed++; } }
    } else if (page == CROPS && k & KEY_X) {
        open_farm_view();                                       /* (A on the list keeps going to its crops) */
    } else if (page == FARM) {
        if (k & KEY_A) open_notebook();
        if (dy) step_list(dy);
    } else {
        if (page == SETTINGS && dx) set_group(group + dx);
        if (page == PEOPLE && person >= 0 && dx) { lists[PEOPLE].sel = (person + dx + BORN) % BORN; open_person(lists[PEOPLE].sel); }
        else if (page == PEOPLE && person >= 0 && k & KEY_A) {      /* the next one's name */
            int c = 0, most = lists[LIKES].n * GRID, at = -1;
            for (; c < most && liked_sel; c++) if (grid[c / GRID][c % GRID] == liked_sel) { at = c; break; }
            for (c = 1; c <= most; c++) {
                int g = (at + c) % most, id = grid[g / GRID][g % GRID];
                if (!id || id == HIDDEN) continue;
                liked_sel = id;
                int top = g / GRID * lists[LIKES].row;
                if (top < lists[LIKES].scroll || top + lists[LIKES].row > lists[LIKES].scroll + lists[LIKES].h) scroll_to(LIKES, top);
                changed++;
                break;
            }
        }
        else if (page == PEOPLE && person < 0 && k & KEY_A) { open_person(lists[PEOPLE].sel); return; }
        if (dy && !(page == SETTINGS && group == 4)) step_list(dy);
        if (page == SETTINGS && k & KEY_A) {
            if (group == 4) all_off();
            else if (group == 3) second_screen_3ds_opt_tap(lists[SETTINGS].sel);   /* (the port's own options) */
            else tap_patch(lists[SETTINGS].sel);
        }
    }
}

/* ------------------------------------------------------------------ the pause */
static void pause_game(int at) {
    if (now.in_game + 4 < clock_now || job.step || duo.on || notebook) { say("Agora não dá para pausar"); return; }
    if (at >= 0) open_page(at);
    memset(&plan, 0, sizeof plan);
    paused = true;
    tip(page == BAG ? "Y: usar no Y   X: usar no X   L e R: páginas   B: voltar" : "L e R: páginas    A: escolher    B: voltar");
}

static void resume(void) {
    if (backup) return;
    plan.want[TOOL] = now.hand[TOOL].id;
    plan.want[ITEM] = now.hand[ITEM].id;
    plan.until = clock_now + 200;
    note[0] = 0;
    asking = NULL;
    paused = false;
    changed++;
}

static void open_notebook(void) {
    if (!paused && now.in_game + 4 < clock_now) { say("Agora não dá para abrir"); return; }
    if (paused) resume();
    notebook = NB_OPENING;
    notebook_until = clock_now + 40;
    gpu_thread_view(16, true, false);
}

/* "Seu campo": the game's own farm map on the top screen. The game has it only out on the farm, from
 * its town map (SELECT there, then START: "Ver fazenda"); the buttons go to the game while it is open,
 * and leaving it (circle) goes back to the town map, which is closed for the player */
#define FARM_AREA 1
static int farm_until;

static void open_farm_view(void) {
    if (!paused && now.in_game + 4 < clock_now) { say("Agora não dá para abrir"); return; }
    if (MEM_R16(AREA) != FARM_AREA) { say("O mapa da fazenda só abre lá fora, na fazenda"); return; }
    if (paused) resume();
    farm_view = 1;
    farm_until = clock_now + 60;
    notebook = NB_OPENING;
    changed++;
}

extern volatile int g_c3d_top_black;
static uint16_t run_farm_view(uint16_t pad) {
    u32 f = MEM_R32(MENU_FLAGS);
    bool map = (f & MENU_OPEN) != 0;
    uint16_t own = pad;                                     /* the player's own buttons: never kept from the game for long */
    if (farm_view == 1) {                                   /* the town map, asked for */
        pad = 0;
        if (map) { farm_view = 2; farm_until = clock_now + 600; }
        else if (clock_now > farm_until && !(f & MENU_BUSY)) farm_view = 5;
        else if (!(f & MENU_BUSY)) pad = clock_now & 4 ? PAD_SELECT : 0;
    } else if (farm_view == 2) {                            /* "Ver fazenda": START, until the map gives way (it reads from the disc first) */
        pad = 0;
        if (!map && f & MENU_BUSY) { farm_view = 3; notebook = NB_OPEN; tip("Direcional: olhar a fazenda    B: voltar ao jogo"); changed++; }
        else if (!(f & MENU_BUSY)) farm_view = 5;           /* (closed by the player) */
        else if (own & PAD_CIRCLE || clock_now > farm_until) { farm_view = 4; farm_until = clock_now + 300; }
        else if (map) pad = clock_now & 4 ? PAD_START : 0;
    } else if (farm_view == 3) {                            /* open: the player's buttons, but not into the town map */
        pad &= (uint16_t)~PAD_SELECT;
        if (!(f & MENU_BUSY)) farm_view = 5;
        else if (map) { farm_view = 4; farm_until = clock_now + 300; notebook = NB_CLOSING; changed++; }
    } else if (farm_view == 4) {                            /* the town map again: closed for the player */
        pad = 0;
        if (!(f & MENU_BUSY)) farm_view = 5;
        else if (clock_now > farm_until) { farm_view = 5; pad = own; }   /* (given back as it is) */
        else if (map) pad = clock_now & 4 ? PAD_CIRCLE : 0;
    }
    if (farm_view == 5) { farm_view = 0; notebook = NB_OFF; changed++; }
    g_c3d_top_black = farm_view == 1 || farm_view == 2 || farm_view == 4;
    return pad;
}

/* the game's menu goes through: a black fade, the menu, a black fade, the world */
static uint16_t run_notebook(uint16_t pad) {
    u32 f = MEM_R32(MENU_FLAGS);
    if (notebook == NB_OPENING) {
        pad = 0;
        if (f & MENU_OPEN) { notebook = NB_OPEN; gpu_thread_view(16, true, true); }
        else if (clock_now > notebook_until && !(f & MENU_BUSY)) { notebook = NB_OFF; gpu_thread_view(0, false, false); changed++; }
        else if (!(f & MENU_BUSY)) pad = clock_now & 4 ? PAD_START : 0;
    } else if (notebook == NB_OPEN && !(f & MENU_OPEN)) {
        gpu_thread_view(16, true, false);
        gpu_thread_sync();                          /* the painter has the screen back after this */
        notebook = NB_CLOSING;
        changed++;
    } else if (notebook == NB_CLOSING && !(f & MENU_BUSY)) {
        notebook = NB_OFF;
        gpu_thread_view(0, false, false);
        changed++;
    }
    return pad;
}

static void ui_tick(void);
static struct { int frame, frames; u16 b; } pads[64];
static int n_pads;
static const char *pause_keys;                      /* testing: pausekeys = right,a,... one every 40 ticks of a pause */
static u32 scripted_key(void);

/* the buttons on their way to the game; it stays in here while paused */
uint16_t ui_buttons(uint16_t pad) {
    static uint16_t last, swallow;
    for (int i = 0; i < n_pads; i++)                /* testing (hmbtn.ini pad =) */
        if (clock_now >= pads[i].frame && clock_now < pads[i].frame + pads[i].frames) pad |= pads[i].b;
    uint16_t fresh = pad & ~last;
    last = pad;
    swallow &= pad;                                 /* what was pressed for the pages, until it is let go */
    pad &= (uint16_t)~swallow;
    fresh &= (uint16_t)~swallow;
    if (farm_view) return run_farm_view(pad);
    if (notebook) return run_notebook(pad);
    bool control = now.in_game && now.in_game + 4 >= clock_now;
    if (control && fresh & (PAD_START | PAD_SELECT)) pause_game(fresh & PAD_SELECT ? MAP : -1);
    if (paused) {
        int dark = 4;
        while (paused) {
            /* this port: the HOME menu ends the game, as everywhere else here, and the restart the
             * "3DS" settings page can ask for leaves the pause (sched.c takes it from there) */
            if (!aptMainLoop()) { g_quit = 1; break; }
            if (g_3ds_restart) { paused = false; break; }
            /* (the other port's gpu_thread_view only set a view state its GPU thread applied;
             * ours presents the darkened frame, so the pages keep being drawn while paused) */
            gpu_thread_view(dark < 16 ? dark : 16, false, false);
            if (dark < 16) dark += 4;
            hidScanInput();
            u32 k = hidKeysDown() | (hidKeysDownRepeat() & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT)) | platform_circle_nav() | scripted_key();
            touchPosition t;
            hidTouchRead(&t);
            if (k) pressed(k);
            if (paused) touch((hidKeysHeld() & KEY_TOUCH) != 0, t.px, t.py);
            ui_tick();
        }
        if (!notebook) gpu_thread_view(0, false, false);
        swallow = last = 0xFFFF;
        audio_pause();
        return 0;
    }
    static bool eaten;                              /* X pressed for the second tool, until it is let go */
    if (control && fresh & PAD_TRIANGLE) { eaten = x_button.fresh = true; x_button.until = clock_now + 6; }
    if (!(pad & PAD_TRIANGLE)) eaten = false;
    x_button.hold = eaten;
    if ((control || eaten) && !old_x) pad &= (uint16_t)~PAD_TRIANGLE;
    if (control) pad &= (uint16_t)~(PAD_START | PAD_SELECT);
    return pad;
}

/* ------------------------------------------------------------------ testing, from hmbtn.ini */
/* touch = frame:x:y,...   uishots = frame,...   bagtest = frame:id,... (puts a thing into the rucksack: -id an item)
 * poke = frame:address:value:bytes,...   dump = every so many frames, the memory
 * pad = frame:button:frames,... (the game's buttons held: start, select, cross, circle, triangle, square, up...) */
static struct { int frame, x, y; } script[64];
static struct { int frame, id; } gifts[16];
static struct { int frame; u32 at, v; int n; } pokes[64];
static int shots[32], n_script, n_shots, n_gifts, n_pokes, dump_at, tour_at;
static volatile int shot;

static int clock_smooth = 0;                    /* the header clock, the font at 2x: 0 as blocks, the game's own dots (chosen); 1-2 smoothed (art_smooth) */
bool ui_script(const char *key, const char *val) {
    int a, b, c, n;
    if (!strcmp(key, "clocksmooth")) clock_smooth = atoi(val);   /* (testing: the header clock's 2x, art_smooth) */
    else if (!strcmp(key, "touch")) {
        for (; n_script < 64 && sscanf(val, "%d:%d:%d%n", &a, &b, &c, &n) == 3; val += n + (val[n] == ',')) {
            script[n_script].frame = a;
            script[n_script].x = b;
            script[n_script++].y = c;
        }
    } else if (!strcmp(key, "uishots")) {
        for (; n_shots < 32 && sscanf(val, "%d%n", &a, &n) == 1; val += n + (val[n] == ',')) shots[n_shots++] = a;
    } else if (!strcmp(key, "bagtest")) {
        for (; n_gifts < 16 && sscanf(val, "%d:%d%n", &a, &b, &n) == 2; val += n + (val[n] == ',')) {
            gifts[n_gifts].frame = a;
            gifts[n_gifts++].id = b;
        }
    } else if (!strcmp(key, "poke")) {
        unsigned at, v;
        for (; n_pokes < 64 && sscanf(val, "%d:%x:%x:%d%n", &a, &at, &v, &b, &n) == 4; val += n + (val[n] == ',')) {
            pokes[n_pokes].frame = a; pokes[n_pokes].at = at; pokes[n_pokes].v = v; pokes[n_pokes++].n = b;
        }
    } else if (!strcmp(key, "pad")) {
        static const struct { const char *name; u16 b; } names[] = { { "start", PAD_START }, { "select", PAD_SELECT },
            { "cross", PAD_CROSS }, { "circle", PAD_CIRCLE }, { "triangle", PAD_TRIANGLE }, { "square", PAD_SQUARE },
            { "up", PAD_UP }, { "down", PAD_DOWN }, { "left", PAD_LEFT }, { "right", PAD_RIGHT }, { "l1", PAD_L1 }, { "r1", PAD_R1 } };
        char name[12];
        for (; n_pads < 64 && sscanf(val, "%d:%11[a-z0-9]:%d%n", &a, name, &b, &n) == 3; val += n + (val[n] == ',')) {
            for (int i = 0; i < COUNT(names); i++)
                if (!strcmp(name, names[i].name)) { pads[n_pads].frame = a; pads[n_pads].frames = b; pads[n_pads++].b = names[i].b; }
        }
    } else if (!strcmp(key, "second")) second = second_stored = atoi(val);
    else if (!strcmp(key, "bagmenu")) old_x = atoi(val);
    else if (!strcmp(key, "pausekeys")) pause_keys = strdup(val);
    else if (!strcmp(key, "dump")) dump_at = atoi(val);
    else if (!strcmp(key, "tour")) tour_at = atoi(val);
    else if (!strcmp(key, "boxes")) draw_check = atoi(val);
    else return false;
    return true;
}

static u32 scripted_key(void) {
    static const struct { const char *name; u32 key; } names[] = { { "right", KEY_RIGHT }, { "left", KEY_LEFT }, { "up", KEY_UP }, { "down", KEY_DOWN },
        { "a", KEY_A }, { "b", KEY_B }, { "x", KEY_X }, { "y", KEY_Y }, { "l", KEY_L }, { "r", KEY_R }, { "start", KEY_START } };
    static int wait, count;
    if (!pause_keys || !*pause_keys || ++wait % 20) return 0;
    char name[12] = "";
    int n = 0;
    if (wait % 40 == 20) { count++; shot = 900000 + count; changed++; if (count == 1) { gpu_thread_sync(); gpu_thread_shot(900000 + count); } return 0; }
    if (sscanf(pause_keys, "%11[a-z]%n", name, &n) < 1) return 0;
    pause_keys += n + (pause_keys[n] == ',');
    for (int i = 0; i < COUNT(names); i++) if (!strcmp(name, names[i].name)) return names[i].key;
    return 0;
}

static void dump(void) {
    char path[80];
    snprintf(path, sizeof path, DATA_DIR "ram_%06d.bin", clock_now);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(g_ram, 1, 2 << 20, f);
    fclose(f);
}

static void talk(int event) {                       /* starts one of the game's scenes: 351-400 are the talks */
    CPU keep = g_cpu;
    g_cpu.r[4] = (u32)event;
    g_cpu.r[5] = 0;
    g_cpu.r[29] -= 256;
    call_addr(&g_cpu, 0x800F12D0u);
    g_cpu = keep;
}

static void sprite_gift(int i) {                    /* the item in hand given to a Harvest Sprite (8010DE68) */
    CPU keep = g_cpu;
    u32 sprite = 0x8007A638u + (u32)i * 0xF8;
    g_cpu.r[4] = sprite;
    g_cpu.r[29] -= 256;
    call_addr(&g_cpu, 0x8010DE68u);
    g_cpu = keep;
    LOGI("gift to sprite %d: friendship %d, flags %x, text %x %x %x", i, MEM_R16(sprite + 22), MEM_R16(sprite + 184), MEM_R16(0x8006E110u), MEM_R16(0x8006E11Au), MEM_R16(0x8006E11Cu));
}

static void give(int id) {
    int kind = id < 0 ? ITEM : TOOL;
    if (id < 0) id = -id;
    for (u32 k = 0; k < 8; k++)
        if (!MEM_R16(bag_at[kind] + k * 6)) { put(bag_at[kind] + k * 6, (Thing){ (u16)id, (u16)(id <= 25 ? (id - 1) % 5 : 0), 1 }); break; }
    CPU keep = g_cpu;
    g_cpu.r[4] = (u32)id;
    g_cpu.r[29] -= 256;
    call_addr(&g_cpu, 0x800D6A94u);                 /* the game loads its picture */
    g_cpu = keep;
}

/* testing: the farmer put at the area's way out or door number i (8009F78C + 16; runtime/fixes.c) */
static void go_out(int i) {
    for (u32 k = 0; k < 50; k++) {
        u32 e = 0x8009F79Cu + k * 44;
        if (MEM_R16(e + 2) == 0xFFFF) continue;
        int b[4] = { s16_at(e + 14), s16_at(e + 18), s16_at(e + 20), s16_at(e + 24) };
        LOGI("area %d at %ld,%ld: way %lu kind %x to %d dir %d box %d,%d-%d,%d", MEM_R16(AREA), (long)(s32)MEM_R32(0x80071B00u), (long)(s32)MEM_R32(0x80071B08u), (unsigned long)k, MEM_R16(e), s16_at(e + 2), s16_at(e + 8), b[0], b[1], b[2], b[3]);
        if ((int)k != i) continue;
        MEM_W32(0x80071B00u, (u32)((b[0] + b[2]) / 2));
        MEM_W32(0x80071B08u, (u32)((b[1] + b[3]) / 2));
    }
}

/* testing, tour = frame: from there on through all the areas, by the way least used, walking a bit in each */
u16 tour_pad(int frame) {
    static const u16 way[4] = { PAD_DOWN, PAD_LEFT, PAD_UP, PAD_RIGHT };
    static u8 used[256][50], been[256];
    static int area = -1, since, dir;
    if (!tour_at || frame < tour_at) return 0;
    int now_in = (int)MEM_R16(AREA), t = frame - since;
    if (now_in != area) {
        area = now_in; since = frame; t = 0;
        if (!been[area & 255]) LOGI("tour: area %d", area);
        been[area & 255] = 1;
    }
    u16 b = t % 40 < 4 && MEM_R8(0x8006C904u) ? PAD_CROSS : 0;         /* (only for a text: it would open the door again) */
    if (t >= 240 && (t - 240) % 180 == 0 && platform_3d_scene()) {
        int best = -1, least = 1000;
        for (u32 k = 0; k < 50; k++) {
            u32 e = 0x8009F79Cu + k * 44;
            int kind = MEM_R16(e), to = s16_at(e + 2), x0 = s16_at(e + 14), x1 = s16_at(e + 20);
            if (to < 0 || (kind && kind != 0x9000) || x1 <= x0) continue;
            int u = used[area & 255][k] * 3 + (to < 256 && been[to]) + (kind != 0);
            if (u < least) { least = u; best = (int)k; }
        }
        if (best >= 0) {
            u32 e = 0x8009F79Cu + (u32)best * 44;
            used[area & 255][best]++;
            LOGI("tour: area %d way %d kind %x to %d", area, best, MEM_R16(e), s16_at(e + 2));
            dir = s16_at(e + 8) & 3;
            MEM_W32(0x80071B00u, (u32)((s16_at(e + 14) + s16_at(e + 20)) / 2));
            MEM_W32(0x80071B08u, (u32)((s16_at(e + 18) + s16_at(e + 24)) / 2));
        }
    }
    if (t >= 240 && (t - 240) % 180 < 60) return (u16)(way[dir] | (t % 20 < 4 ? PAD_CROSS : 0));
    return t < 240 ? b : (u16)(b | way[t / 30 & 3]);       /* (walking at once would go back through the door) */
}

static void run_script(int frame, bool *held, int *x, int *y) {
    for (int i = 0; i < n_script; i++)
        if (frame >= script[i].frame && frame < script[i].frame + 4) { *held = true; *x = script[i].x; *y = script[i].y; }
    for (int i = 0; i < n_shots; i++) if (frame == shots[i]) { shot = frame; changed++; }
    for (int i = 0; i < n_pokes; i++) {
        if (frame != pokes[i].frame) continue;
        if (!pokes[i].n) talk((int)pokes[i].v);     /* (no bytes: a scene) */
        else if (pokes[i].n == -2) go_out((int)pokes[i].v);
        else if (pokes[i].n < 0) sprite_gift((int)pokes[i].v);
        else if (pokes[i].n == 1) MEM_W8(pokes[i].at, (u8)pokes[i].v);
        else if (pokes[i].n == 2) MEM_W16(pokes[i].at, (u16)pokes[i].v);
        else MEM_W32(pokes[i].at, pokes[i].v);
    }
}

static int gift_next;       /* given inside the farm's tick (the game can load pictures there) */
static void run_gifts(void) {
    if (gift_next < n_gifts && clock_now >= gifts[gift_next].frame) give(gifts[gift_next++].id);
}

/* ------------------------------------------------------------------ once per PS1 frame */
static void ui_tick(void) {
    tick++;
    if (note[0] && tick > note_until && farm_view != 3) { note[0] = 0; changed++; }
    if (label_until >= 0 && tick > label_until) { label_until = -1; changed++; }
    if (!paused && shown_thing.id && tick - shown_at >= shown_for) { shown_thing.id = 0; changed++; }
    if (asking && backup > 1) {
        if (backup == 2) set_patch(asking);
        else say("Não consegui copiar o save: nada mudou");
        asking = NULL;
        backup = 0;
        changed++;
    }
    int found = taste_news();
    if (found) {                                    /* (the one who got it: the sprites think alike) */
        static const char *const thinks[5] = { "ama", "gosta", "acha normal", "não gosta", "odeia" };
        char t[64];
        int who = found >> 8 & 255, i = 0;
        while (i < COUNT(people) && people[i].id != who) i++;
        snprintf(t, sizeof t, "Gosto descoberto! %s: %s", i < COUNT(people) ? people[i].name : "Duendes", thinks[found & 255]);
        if (i < COUNT(people) || who == TASTE_SPRITES) say(t);
    }
    if (tick % 30 == 0) changed++;                  /* the time, who is where, a picture just loaded */
}

/* "How to operate" in the program calls the shoulder buttons by the PS1's names */
static void button_names(void) {
    for (u32 a = 0x80052000u; a < 0x80055000u; a += 2) {
        u32 c = MEM_R16(a), d = MEM_R16(a + 2), before = MEM_R16(a - 2), after = MEM_R16(a + 4);
        if ((c != 11 && c != 17) || (d != 0x41 && d != 0x42) || before != 0x0FFD || (after != 0x0FFD && after != 0xFFFE)) continue;
        if (d == 0x42) { MEM_W16(a, 'Z' - 'A'); MEM_W16(a + 2, (u16)c); }
        else if (after == 0xFFFE) MEM_W16(a + 2, 0x0FFD);
        else { MEM_W16(a, 0x0FFD); MEM_W16(a + 2, (u16)c); }
    }
}

#define SHOWN_TEXT 0x8006E110u           /* runtime/friends.c */
/* a text was loaded: two signs side by side stand for a name that is not told, not for a button */
void __real_birthday_text_loaded(void);
void __wrap_birthday_text_loaded(void) {
    __real_birthday_text_loaded();
    for (u32 i = 0; i < 0x800; i++) {
        u32 c = MEM_R16(SHOWN_TEXT + i * 2);
        if (c == 0xFFFF) break;
        if (c >= 0x6D && c <= 0x70 && MEM_R16(SHOWN_TEXT + i * 2 + 2) == c) { MEM_W16(SHOWN_TEXT + i * 2, 0x62); MEM_W16(SHOWN_TEXT + i * 2 + 2, 0x62); i++; }
    }
}

void ui_frame(int frame, bool held, int x, int y) {
    clock_now = frame;
    static bool named;
    if (!named) { named = true; button_names(); }
    if (dump_at && frame % dump_at == 0) dump();
    if (n_script | n_shots | n_pokes) run_script(frame, &held, &x, &y);
    look_for_demo();
    Carried c;
    memset(&c, 0, sizeof c);
    c.in_game = now.in_game;
    if ((c.in_game || demo) && job.step != TAKE && !plan.on && !duo.on) {    /* (not while the places are being moved) */
        for (int k = 0; k < 2; k++) { c.hand[k] = get(hand_at[k]); read_bag(k, c.bag[k]); }
        int level = s16_at(PLAYER + BAG_LEVEL);
        c.places = 2 << (level < 0 ? 0 : level > 2 ? 2 : level);
        c.basket = c.hand[ITEM].id == BASKET ? 0 : -1;
        for (int i = 0; i < 8; i++) if (c.bag[ITEM][i].id == BASKET) c.basket = 0;
        if (!c.basket) c.basket = s16_at(BASKET_N);
        static u16 had;
        if (demo) {}                               /* (not the player's things) */
        else if (second && c.hand[TOOL].id == second && had && had != second && place_of_tool(had) >= 0) { second = had; store = true; }
        if (!demo && second && c.hand[TOOL].id != second) {      /* upgraded, or no longer carried */
            int k = place_of_tool((u16)second), id = k < 0 ? second : c.bag[TOOL][k].id;
            if (id != second) { second = id; store = true; }
        }
        had = demo ? 0 : c.hand[TOOL].id;
        static bool had_hands;                      /* (not for what a diary starts with) */
        u16 held = c.hand[ITEM].id;
        if (had_hands && held && held != now.hand[ITEM].id) show_thing(&c.hand[ITEM]);
        had_hands = now.in_game != 0;
        if (memcmp(&c, &now, sizeof c)) { now = c; changed++; }
    }
    follow_plan();
    if (job.step && frame > job.until) { plan.on = false; give_up(job.step == STOW ? "Não dá para guardar este item agora" : "Não deu para trocar agora"); }
    ui_tick();
    if (!notebook) touch(held, x, y);
}

bool ui_played(void) { return now.in_game != 0; }

/* this port: the bottom screen shows the picture (second_screen_3ds.c uploads it) when a game is
 * running, the title's self-playing demo included; the title screen itself and the boot splash
 * screens keep this port's own bottom (c3d_renderer.c's title art, black before it) */
bool ui_in_game(void) { return now.in_game != 0 || demo; }

void ui_meter(const char lines[6][48]) {
    memcpy(meter, lines, sizeof meter);
    if (page == SETTINGS && group == 4) changed++;   /* (this port: the system page is the fifth group) */
}

/* ------------------------------------------------------------------ names and pictures of things */
/* a thing's description: text bank 3 = the sixth file of A_FILE.BIN, 8 KB each, the text from 0x1800:
 * 0FF3, the name, FFFE (a new line), the description. */
typedef struct { u16 id; u8 w, h, sure; u32 sum; char name[40], text[260]; u16 px[32 * 32]; } Known;
static Known known[64];

static size_t plain(const u16 *g, int n_g, char *out, size_t n) {       /* the game's letters as text (a new line: \n) */
    static const struct { u8 code; char ch; } more[] = { { 0x69, '-' }, { 0x6C, '.' }, { 0x8C, ',' }, { 0x8D, '\'' }, { 0x62, '?' }, { 0x63, '!' },
        { 0x66, ':' }, { 0x71, '/' }, { 0x6A, '(' }, { 0x6B, ')' }, { 0x8F, '%' } };
    size_t k = 0;
    for (int i = 0; i < n_g && k + 3 < n; i++) {
        u32 h = g[i];
        if (h == 0xFFFE) { out[k++] = '\n'; continue; }
        if (h >= 0xFF00) break;
        if (h < 26) out[k++] = (char)('A' + h);
        else if (h >= 0x20 && h < 0x3A) out[k++] = (char)('a' + h - 0x20);
        else if (h >= 0x40 && h < 0x4A) out[k++] = (char)('0' + h - 0x40);
        else if (h == 0x0FFD) out[k++] = ' ';
        else if (GAME_PT && h < 0x60) {             /* the translation's accented letters */
            for (int c = 0x80; c < 0xC0; c++) {
                char two[3] = { (char)0xC3, (char)c, 0 };
                const char *p = two;
                if (pt_glyph(&p) == (int)h) { out[k++] = two[0]; out[k++] = two[1]; break; }
            }
        }
        else if (h == 0x50 || h == 0x51) { out[k++] = '\''; out[k++] = h == 0x50 ? 't' : 's'; }
        else for (int m = 0; m < COUNT(more); m++) if (more[m].code == h) out[k++] = more[m].ch;
    }
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
    return k;
}

static void read_text(Known *e) {                   /* its name, a new line, what it is for */
    static u16 g[256];
    static char all[300];
    if (!art_file(5, e->id * 0x2000u + 0x1800u, g, sizeof g) || !plain(g, 256, all, sizeof all)) { snprintf(e->name, sizeof e->name, "Item %d", e->id); return; }
    char *line = strchr(all, '\n');
    if (line) {
        *line = 0;
        char *water = e->id > 20 && e->id <= 25 ? strrchr(line + 1, '\n') : NULL;     /* the can: "water left: " and a number */
        if (water) *water = 0;
        if (water && GAME_PT && (water = strrchr(line + 1, '\n'))) *water = 0;
        if (water && !GAME_PT && (water = strstr(line + 1, "The amount"))) *water = 0;
        char *holds = e->id == BASKET ? strstr(line + 1, GAME_PT ? "Contém" : "It contains") : NULL;    /* (the count is shown apart) */
        if (holds) *holds = 0;
        snprintf(e->text, sizeof e->text, "%s", line + 1);
        for (char *c = e->text; *c; c++) if (*c == '\n') *c = ' ';
    }
    snprintf(e->name, sizeof e->name, "%s", all);
}

/* the picture the game has loaded for it (800D7144 draws it: 4 bits a pixel, on page 832, or 960 when
 * its palette is far right too); kept once it has stayed the same */
static void read_picture(Known *e) {
    static u16 px[32 * 32];
    for (u32 kind = 0; kind < 2; kind++)
        for (u32 i = 0; i < 9; i++) {
            if (MEM_R16(PICTURES + kind * 18 + i * 2) != e->id) continue;
            u32 r = PICTURES + 36 + kind * 270 + i * 30;
            int u = (s16)MEM_R16(r), v = (s16)MEM_R16(r + 2), w = (s16)MEM_R16(r + 8), h = (s16)MEM_R16(r + 10);
            int cx = (s16)MEM_R16(r + 24), cy = (s16)MEM_R16(r + 26), page = cx < 1008 ? 832 : 960, some = 0;
            if (w <= 0 || h <= 0 || w > 32 || h > 32 || u < 0 || v < 0 || v + h > 256 || cx < 0 || cx > 1008 || cy < 0 || cy > 511) return;
            const u16 *vram = gpu_vram(), *pal = vram + cy * 1024 + cx;
            memset(px, 0, sizeof px);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    u16 c = pal[vram[(v + y) * 1024 + ((page + u + x / 4) & 1023)] >> (x & 3) * 4 & 15];
                    some |= c;
                    px[y * 32 + x] = c;
                }
            if (!some) return;
            u32 sum = hash_words(px, sizeof px);
            e->sure = sum == e->sum ? (u8)(e->sure + 1) : 0;
            e->sum = sum;
            e->w = (u8)w;
            e->h = (u8)h;
            memcpy(e->px, px, sizeof px);
            return;
        }
}

static const Known *about(u16 id) {
    static int next;
    Known *e = NULL;
    for (int i = 0; i < 64 && !e; i++) if (known[i].id == id) e = &known[i];
    if (!e) {
        e = &known[next++ % 64];
        memset(e, 0, sizeof *e);
        e->id = id;
        read_text(e);
    }
    if (e->sure < 3) read_picture(e);
    return e;
}

/* ------------------------------------------------------------------ the pages */
#define INK RGB(40, 34, 20)
#define SOFT RGB(132, 92, 48)
#define WELL RGB(236, 200, 144)
#define SHUT RGB(214, 172, 112)
#define GREEN RGB(60, 130, 40)
#define RED RGB(206, 40, 24)
#define PINK RGB(244, 110, 130)
#define CURSOR RGB(228, 76, 20)
#define PALE RGB(255, 248, 226)
#define RIPE RGB(210, 96, 10)

#define MENU_ICON(x, y, u, v) art_icon(x, y, 960, 256, u, v)

static void cursor(int x, int y, int w, int h) { if (paused) draw_frame(x, y, w, h, 2, CURSOR); }

static void draw_bar(int x, int y, int w, int h, int v, int most, u16 c) {
    if (most <= 0) most = 1;
    v = v < 0 ? 0 : v > most ? most : v;
    draw_rect(x, y, w, h, SOFT);
    draw_rect(x + 1, y + 1, w - 2, h - 2, PALE);
    draw_rect(x + 1, y + 1, (w - 2) * v / most, h - 2, c);
}

static void draw_hearts(int x, int y, int v) {      /* 0-255: ten hearts */
    static const u8 shape[7] = { 0x36, 0x7F, 0x7F, 0x7F, 0x3E, 0x1C, 0x08 };
    for (int i = 0; i < 10; i++, x += 9)
        for (int j = 0; j < 7; j++)
            for (int k = 0; k < 7; k++)
                if (shape[j] >> k & 1) draw_dot(x + k, y + j, v >= (i + 1) * 25 ? (j == 1 && k == 2 ? PALE : RED) : v >= i * 25 + 13 && k < 4 ? RED : SHUT);
}

static void header(const Carried *c) {
    bool in_game = c->in_game;
    draw_window(0, 0, 320, H_HEAD);
    if (in_game) {
        static const struct { s16 x, y; } icon[4] = { { 953, 0 }, { 953, 12 }, { 956, 0 }, { 956, 12 } };
        int season = s16_at(TIME + 2) & 3, hour = s16_at(TIME + 8), minute = s16_at(TIME + 10) / 10 * 10, day = s16_at(TIME + 6);
        char t[40];
        art_icon(6, 2, icon[season].x, 0, 0, icon[season].y);
        const char *week = weekdays[day >= 0 && day < 7 ? day : 0];
        snprintf(t, sizeof t, "%d de %s. %s Ano %d", s16_at(TIME + 4) + 1, seasons[season], week, s16_at(TIME) + 1);
        art_text(22, 3, 1, LEFT, INK, 0, t);
        int left = s16_at(STAMINA), most = s16_at(STAMINA + 2);
        if (c->basket >= 0) {                       /* it is carried: how full, on every page */
            snprintf(t, sizeof t, "Cesta %d/%d", c->basket, BASKET_MOST);
            art_text(110, 14, 1, RIGHT, c->basket >= BASKET_MOST ? RED : INK, 0, t);
        }
        draw_bar(6, 17, c->basket >= 0 ? 35 : 90, 7, left, most, left * 4 < most ? RED : left * 2 < most ? RGB(236, 160, 30) : RGB(96, 180, 50));
        snprintf(t, sizeof t, "%lu G", (unsigned long)MEM_R32(MONEY));
        art_text(164, 14, 1, RIGHT, SOFT, 66, t);
        if (g_cfg.clock24) snprintf(t, sizeof t, "%d:%02d", hour, minute);
        else snprintf(t, sizeof t, "%s %d:%02d", hour >= 12 && hour < 24 ? "PM" : "AM", hour % 12 ? hour % 12 : 12, minute);
        art_smooth = clock_smooth;                  /* (the game's own font at 2x, as blocks: chosen over smoothed or traced letters) */
        art_text(282, 3, 2, RIGHT, INK, 0, t);
        art_smooth = 0;
    } else { art_text(160, 3, 2, CENTER, INK, 0, "Harvest Moon"); return; }
    draw_well(290, 3, 24, 21, paused ? CURSOR : WELL);
    if (paused) for (int i = 0; i < 12; i++) draw_rect(297, 7 + i, i < 6 ? i * 2 + 1 : 23 - i * 2, 1, PALE);
    else { draw_rect(297, 7, 4, 12, INK); draw_rect(304, 7, 4, 12, INK); }
}

static const u16 gear_px[24 * 32] = {   /* the settings' gear, as the game's icons are made: a model rendered
    * (Blender), made small and given the hammer's greys (runtime/3ds/pesquisa/icone-ajustes) */
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x39AD, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x41EF, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x39AD, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x5252, 0x4E31, 0x316B, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x5252, 0x5252, 0x4E31, 0x2929, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x5252, 0x4E31, 0x4E31, 0x4E31, 0x5252, 0x4E31, 0x39AD, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x4E31, 0x5252, 0x5252, 0x4E31, 0x4E31, 0x39AD, 0x316B, 0x39AD, 0x41EF, 0x4E31, 0x4E31, 0x4E31, 0x5252, 0x4E31, 0x4E31, 0x4E31, 0x41EF, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x316B, 0x4E31, 0x39AD, 0x41EF, 0x4E31, 0x4E31, 0x316B, 0x2929, 0x2929, 0x316B, 0x316B, 0x41EF, 0x4E31, 0x41EF, 0x4E31, 0x5252, 0x4E31, 0x5252, 0x4E31, 0x316B, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x2929, 0x316B, 0x20E7, 0x39AD, 0x4E31, 0x39AD, 0x316B, 0x316B, 0x39AD, 0x39AD, 0x39AD, 0x39AD, 0x4E31, 0x41EF, 0x41EF, 0x5252, 0x4E31, 0x4E31, 0x39AD, 0x2929, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x4E31, 0x316B, 0x1CC6, 0x39AD, 0x4E31, 0x316B, 0x2929, 0x316B, 0x316B, 0x316B, 0x316B, 0x39AD, 0x4E31, 0x39AD, 0x39AD, 0x5252, 0x4E31, 0x2929, 0x1CC6, 0x1CC6, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x4E31, 0x5252, 0x39AD, 0x20E7, 0x39AD, 0x5252, 0x41EF, 0x39AD, 0x316B, 0x316B, 0x39AD, 0x39AD, 0x4E31, 0x4E31, 0x316B, 0x4E31, 0x5252, 0x39AD, 0x1CC6, 0x1CC6, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x4E31, 0x5252, 0x5252, 0x4E31, 0x2929, 0x2929, 0x41EF, 0x5252, 0x4E31, 0x41EF, 0x41EF, 0x4E31, 0x4E31, 0x4E31, 0x316B, 0x39AD, 0x5252, 0x4E31, 0x39AD, 0x1CC6, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x39AD, 0x41EF, 0x41EF, 0x4E31, 0x2929, 0x1CC6, 0x2929, 0x41EF, 0x4E31, 0x4E31, 0x4E31, 0x4E31, 0x39AD, 0x316B, 0x39AD, 0x4E31, 0x5252, 0x4E31, 0x4E31, 0x39AD, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x1CC6, 0x1CC6, 0x1CC6, 0x316B, 0x39AD, 0x316B, 0x39AD, 0x4E31, 0x41EF, 0x39AD, 0x39AD, 0x39AD, 0x39AD, 0x4E31, 0x5252, 0x5252, 0x5252, 0x5252, 0x4E31, 0x39AD, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x1CC6, 0x1CC6, 0x1CC6, 0x41EF, 0x5252, 0x5252, 0x5252, 0x5252, 0x5252, 0x5252, 0x5252, 0x5252, 0x5252, 0x4E31, 0x39AD, 0x316B, 0x39AD, 0x39AD, 0x20E7, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x5252, 0x4E31, 0x4E31, 0x5252, 0x5252, 0x5252, 0x5252, 0x5252, 0x4E31, 0x2929, 0x1CC6, 0x1CC6, 0x1CC6, 0x1CC6, 0x1CC6, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4E31, 0x4E31, 0x39AD, 0x2929, 0x2929, 0x316B, 0x41EF, 0x5252, 0x5252, 0x39AD, 0x1CC6, 0x1CC6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x2929, 0x2929, 0x20E7, 0x1CC6, 0x1CC6, 0x1CC6, 0x2929, 0x41EF, 0x41EF, 0x316B, 0x1CC6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1CC6, 0x1CC6, 0x1CC6, 0x0000, 0x0000, 0x0000, 0x0000, 0x20E7, 0x20E7, 0x1CC6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1CC6, 0x1CC6, 0x1CC6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0, 0, 0, 0, 0, 0, 0, 0
};

/* one slot of the tab bar: all the same square in the same place; the page shown's is only lit
 * (the pale ground), the others as they are */
#define TAB_MID (Y_TABS + 4 + (H_TABS - 8) / 2)     /* the middle of a tab's square */
static void tab_slot(int i) {
    draw_well(X_TABS + i * W_TAB, Y_TABS + 4, W_SLOT, H_TABS - 8, i == page ? PALE : SHUT);
}

static void gear_button(bool alone) {
    (void)alone;
    tab_slot(6);
    draw_icon(X_GEAR + W_SLOT / 2 - 12, TAB_MID - 12, 1, gear_px, 24, 24);
}

/* the name of the page just opened, in a small window over its tab, for a moment */
static void tab_label(void) {
    static const char *const names[7] = { "Mochila", "Mapa", "Animais", "Plantações", "Pessoas", "Fazenda", "Ajustes" };
    if (label_until < 0 || page < 0 || page > 6 || !g_ss_tips) return;
    int w = art_width(names[page]) + 14, cx = X_TABS + page * W_TAB + W_SLOT / 2, x = cx - w / 2;
    if (x < 2) x = 2;
    if (x + w > 318) x = 318 - w;
    draw_window(x, Y_TABS - 24, w, 19);
    art_text(x + w / 2, Y_TABS - 21, 1, CENTER, INK, w - 4, names[page]);
}

static void tabs(void) {
    static const u8 icon[6][2] = { { 0, 47 }, { 0, 0 }, { 72, 47 }, { 0, 23 }, { 192, 0 }, { 48, 71 } };
    draw_window(0, Y_TABS, 320, H_TABS);
    for (int i = 0; i < 6; i++) {
        int x = X_TABS + i * W_TAB;
        tab_slot(i);
        int w, h;
        const u16 *px = i == 0 ? art_item(110, &w, &h) : NULL;     /* the rucksack's page: the game's orange rucksack (the item) */
        if (px) {
            int x0 = w, y0 = h, x1 = -1, y1 = -1;
            for (int b = 0; b < h; b++) for (int a = 0; a < w; a++)
                if (px[b * 32 + a]) { if (a < x0) x0 = a; if (a > x1) x1 = a; if (b < y0) y0 = b; if (b > y1) y1 = b; }
            if (x1 >= 0) { draw_icon(x + W_SLOT / 2 - (x0 + x1 + 1) / 2, TAB_MID - (y0 + y1 + 1) / 2, 1, px, w, h); continue; }
        }
        if (i != MAP) {                             /* (in the middle of its square, by its drawing, not its picture's size) */
            int x0 = 0, y0 = 0, x1 = 23, y1 = 23;
            art_icon_box(960, 256, icon[i][0], icon[i][1], &x0, &y0, &x1, &y1);
            MENU_ICON(x + W_SLOT / 2 - (x0 + x1 + 1) / 2, TAB_MID - (y0 + y1 + 1) / 2, icon[i][0], icon[i][1]);
            continue;
        }
        const u16 *m = art_map(s16_at(TIME + 2) & 3);
        int mx = x + (W_SLOT - 28) / 2, my = TAB_MID - 10;
        draw_rect(mx, my, 28, 20, SOFT);
        if (m) for (int b = 0; b < 18; b++) for (int a = 0; a < 26; a++) draw_dot(mx + 1 + a, my + 1 + b, m[(b * 7 + 20) * 320 + 85 + a * 7]);
    }
    gear_button(false);
    tab_label();
}

/* a place as in the game's window: a thin dark line around rough tan */
static void draw_slot(int x, int y, bool usable) {
    draw_rect(x, y, SLOT, SLOT, RGB(84, 44, 12));
    for (int j = 1; j < SLOT - 1; j++)
        for (int i = 1; i < SLOT - 1; i++) {
            u32 a = (u32)(i / 4 * 73 + j / 3 * 151), b = (u32)(i / 7 * 37 + j / 8 * 91), v = ((a ^ a >> 3) & 7) + ((b ^ b >> 2) & 7);
            if (usable) draw_dot(x + i, y + j, RGB(214 + v * 2, 176 + v * 2, 116 + v * 2));
            else draw_dot(x + i, y + j, RGB(176 + v, 136 + v, 86 + v));          /* not bought yet */
        }
}

static void draw_button(int x, int y, const char *letter, u16 c) {      /* a button of the console */
    draw_box(x, y, 13, 13, 6, PALE);
    draw_box(x + 1, y + 1, 11, 11, 5, c);
    art_text(x + 7, y + 1, 1, CENTER, PALE, 0, letter);
}
#define Y_COLOUR RGB(40, 120, 60)
#define X_COLOUR RGB(50, 80, 170)

#define IS_CAN(id) ((id) > 20 && (id) <= 25)         /* the watering cans: the third word is the water (8001AE34) */
#define WATER_MOST 100                  /* (800C58A8: filled) */
#define WATER RGB(20, 80, 200)
static u16 basket_colour(int have) { return have >= BASKET_MOST ? RED : have >= BASKET_MOST - 5 ? RGB(190, 96, 0) : INK; }

static void draw_thing(const Thing *t, int x, int y, int usable) {      /* 2: the thing alone */
    if (usable < 2) draw_slot(x, y, usable);
    if (!usable || !t->id) return;
    const Known *k = about(t->id);
    if (k->w) {                                     /* (the widest lose the dot that would be on the frame) */
        draw_clip(x + 1, y + 1, SLOT - 2, SLOT - 2);
        draw_icon(x + (SLOT - k->w) / 2, y + (SLOT - k->h) / 2, 1, k->px, k->w, k->h);
        draw_unclip();
    } else art_text(x + SLOT / 2, y + 10, 1, CENTER, INK, SLOT - 4, k->name);
    if (!IS_CAN(t->id) && !(t->id <= 25) && piles(t->id) && many(t) >= 2) {     /* a pile's number */
        char n[8];
        snprintf(n, sizeof n, "%d", many(t));
        for (int i = 0; i < 9; i++) if (i != 4) art_text(x + SLOT - 3 + i % 3 - 1, y + SLOT - 14 + i / 3 - 1, 1, RIGHT, PALE, 0, n);
        art_text(x + SLOT - 3, y + SLOT - 14, 1, RIGHT, INK, 0, n);
    }
    if (IS_CAN(t->id)) {                            /* the water left */
        char n[8];
        snprintf(n, sizeof n, "%d", t->n);
        for (int i = 0; i < 9; i++) if (i != 4) art_text(x + SLOT - 3 + i % 3 - 1, y + SLOT - 14 + i / 3 - 1, 1, RIGHT, PALE, 0, n);
        art_text(x + SLOT - 3, y + SLOT - 14, 1, RIGHT, t->n > WATER_MOST / 5 ? WATER : RED, 0, n);
        return;
    }
    if (t->n > 1 && t->n < 1000 && t->id > 25 && t->id != BASKET) {
        char n[8];
        snprintf(n, sizeof n, "%d", t->n);
        art_text(x + SLOT - 2, y + SLOT - 13, 1, RIGHT, INK, 0, n);
    }
}

/* how much a tool was used, as on the game's "Level" page: at 100 % the blacksmith can make the next one
 * (-1: not one of the five, -2: the best there is) */
static int tool_use(u16 id) {
    static const int step[5] = { 0, 6000, 18000, 36000, 65535 };
    if (!id || id > 25) return -1;
    int level = (id - 1) % 5 + 1, a = 1, use = MEM_R16(PLAYER + 0x40 + (u32)(id - 1) / 5 * 2);
    if (level == 5) return -2;
    while (a < 4 && use >= step[a]) a++;
    use = (use - step[a - 1]) * 100 / (step[a] - step[a - 1]) + (a - level) * 100;
    return use < 0 ? 0 : use;
}

static void draw_use(const Thing *t, int x, int y, int align) {
    int use = t->id ? tool_use(t->id) : -1;
    char s[12];
    if (use == -1) return;
    if (use == -2) snprintf(s, sizeof s, "máx");
    else snprintf(s, sizeof s, "%d%%", use);
    art_text(x, y, 1, align, use == -2 || use >= 100 ? GREEN : SOFT, 0, s);
}

/* text in lines; returns how many there are, draws those from `from` */
static int draw_lines(int x, int y, int w, int from, int rows, u16 colour, const char *s) {
    char line[100];
    int n = 0, used = 0;
    line[0] = 0;
    while (*s) {
        int len = (int)strcspn(s, " ");
        if (used && art_width(line) + 4 + art_width_n(s, len) > w) {
            if (n >= from && n < from + rows) art_text(x, y + (n - from) * 10, 1, LEFT, colour, 0, line);
            n++; used = 0;
        }
        used += snprintf(line + used, sizeof line - (size_t)used, used ? " %.*s" : "%.*s", len, s);
        if (used > 90) used = 90;
        s += len;
        while (*s == ' ') s++;
    }
    if (used) { if (n >= from && n < from + rows) art_text(x, y + (n - from) * 10, 1, LEFT, colour, 0, line); n++; }
    return n;
}

static void page_bag(const Carried *c) {
    Thing x_tool = { 0, 0, 0 }, about_it = shown_thing;
    int x_place = -1;
    for (int i = 0; i < 8; i++) if (second && c->bag[TOOL][i].id == second) { x_place = i; x_tool = c->bag[TOOL][i]; }
    for (int kind = 0; kind < 2; kind++) {
        int y = PANE_Y(kind);
        draw_window(2, y, 93, H_PANE);
        draw_window(95, y, 223, H_PANE);
        art_text(8, y + 3, 1, LEFT, INK, 84, kind == TOOL ? "Ferramentas" : c->hand[ITEM].id ? "Na mão" : "Mochila");
        if (kind == TOOL) {
            draw_thing(&c->hand[TOOL], HAND_X(0), HAND_Y(TOOL), true);
            draw_thing(&x_tool, HAND_X(1), HAND_Y(TOOL), true);
            draw_button(HAND_X(0) - 4, HAND_Y(TOOL) - 3, "Y", Y_COLOUR);
            draw_button(HAND_X(1) - 4, HAND_Y(TOOL) - 3, "X", X_COLOUR);
            draw_use(&c->hand[TOOL], HAND_X(0) + SLOT / 2, HAND_Y(TOOL) + SLOT + 3, CENTER);
            draw_use(&x_tool, HAND_X(1) + SLOT / 2, HAND_Y(TOOL) + SLOT + 3, CENTER);
            if (for_x) draw_frame(HAND_X(1) - 2, HAND_Y(TOOL) - 2, SLOT + 4, SLOT + 4, 2, CURSOR);
        } else {
            bool loose = c->hand[ITEM].id && !goes_in_bag(c->hand[ITEM].id);        /* (no place drawn round it) */
            draw_thing(&c->hand[ITEM], ITEM_X, HAND_Y(ITEM), loose ? 2 : 1);
            if (loose && c->hand[ITEM].id != BASKET) art_text(48, HAND_Y(ITEM) + SLOT + 3, 1, CENTER, SOFT, 88, "Não se guarda");
            if (c->hand[ITEM].id == BASKET) {
                char n[12];
                snprintf(n, sizeof n, "%d/%d", c->basket, BASKET_MOST);
                art_text(ITEM_X + SLOT / 2, HAND_Y(ITEM) + SLOT + 3, 1, CENTER, basket_colour(c->basket), 0, n);
            }
        }
        for (int i = 0; i < 8; i++) {
            const Thing *t = &c->bag[kind][i];
            draw_thing(t, SLOT_X(i), SLOT_Y(kind, i), i < c->places);
            if (i < c->places && t->id == BASKET) {
                char n[8];
                snprintf(n, sizeof n, "%d", c->basket);
                art_text(SLOT_X(i) + SLOT + 11, SLOT_Y(kind, i) + 6, 1, CENTER, basket_colour(c->basket), 0, n);
                snprintf(n, sizeof n, "/%d", BASKET_MOST);
                art_text(SLOT_X(i) + SLOT + 11, SLOT_Y(kind, i) + 17, 1, CENTER, basket_colour(c->basket), 0, n);
            }
            if (kind != TOOL || i >= c->places) continue;
            if (i == x_place) draw_button(SLOT_X(i) - 1, SLOT_Y(kind, i) - 1, "X", X_COLOUR);
            int use = t->id ? tool_use(t->id) : -1;
            if (use >= 0) {
                char n[8];
                u16 ink = use >= 100 ? GREEN : SOFT;
                if (use < 100) { snprintf(n, sizeof n, "%d%%", use); art_text(SLOT_X(i) + SLOT + 11, SLOT_Y(kind, i) + 11, 1, CENTER, ink, 0, n); continue; }
                snprintf(n, sizeof n, "%d", use);
                art_text(SLOT_X(i) + SLOT + 11, SLOT_Y(kind, i) + 6, 1, CENTER, ink, 0, n);
                art_text(SLOT_X(i) + SLOT + 11, SLOT_Y(kind, i) + 17, 1, CENTER, ink, 0, "%");
            } else if (use == -2) art_text(SLOT_X(i) + SLOT + 11, SLOT_Y(kind, i) + 11, 1, CENTER, GREEN, 0, "máx");
        }
        if (!paused || bag_sel.kind != kind) continue;
        if (bag_sel.col > 1) {
            int i = bag_sel.row * 4 + bag_sel.col - 2;
            cursor(SLOT_X(i) - 1, SLOT_Y(kind, i) - 1, SLOT + 2, SLOT + 2);
            about_it = c->bag[kind][i];
        } else {
            cursor((kind == TOOL ? HAND_X(bag_sel.col) : ITEM_X) - 2, HAND_Y(kind) - 2, SLOT + 4, SLOT + 4);
            about_it = kind == ITEM ? c->hand[ITEM] : bag_sel.col ? x_tool : c->hand[TOOL];
        }
    }
    if (!about_it.id && !paused) { draw_window(2, Y_TEXT, 316, Y_TABS - Y_TEXT); return; }   /* (no gap down to the tabs) */
    for (int k = 0; about_it.id && k < 2; k++) {     /* (the one touched, as it is now) */
        if (c->hand[k].id == about_it.id) { about_it = c->hand[k]; break; }
        int i = 0;
        while (i < 8 && c->bag[k][i].id != about_it.id) i++;
        if (i < 8) { about_it = c->bag[k][i]; break; }
    }
    draw_window(2, Y_TEXT, 316, Y_TABS - Y_TEXT);
    if (!about_it.id) { art_text(8, Y_TEXT + 3, 1, LEFT, SOFT, 300, "Lugar vazio"); return; }
    const Known *k = about(about_it.id);
    int use = tool_use(about_it.id);
    art_text(8, Y_TEXT + 2, 1, LEFT, INK, 160, k->name);
    if (IS_CAN(about_it.id)) {
        char t[60];
        snprintf(t, sizeof t, use >= 100 ? "Água %d de %d. Dá para melhorar" : use >= 0 ? "Água %d de %d. Uso %d%%" : "Água %d de %d", about_it.n, WATER_MOST, use);
        art_text(312, Y_TEXT + 2, 1, RIGHT, about_it.n > WATER_MOST / 5 ? WATER : RED, 0, t);
    } else if (use >= 0) {
        char t[60];
        snprintf(t, sizeof t, use >= 100 ? "Uso %d%%: já dá para melhorar" : "Uso %d%% para a próxima melhoria", use);
        art_text(312, Y_TEXT + 2, 1, RIGHT, use >= 100 ? GREEN : SOFT, 0, t);
    } else if (use == -2) art_text(312, Y_TEXT + 2, 1, RIGHT, GREEN, 0, "É a melhor que existe");
    else if (about_it.id == BASKET) {
        char t[60];
        int have = s16_at(BASKET_N);
        if (have >= BASKET_MOST) snprintf(t, sizeof t, "Cheia: leve para a caixa de venda");
        else if (!have) snprintf(t, sizeof t, "Vazia: cabem %d", BASKET_MOST);
        else snprintf(t, sizeof t, "%d de %d: cabem mais %d", have, BASKET_MOST, BASKET_MOST - have);
        art_text(312, Y_TEXT + 2, 1, RIGHT, basket_colour(have), 0, t);
    }
    int lines = draw_lines(8, 0, 302, 999, 0, SOFT, k->text), turns = (lines + 1) / 2;
    draw_lines(8, Y_TEXT + 13, 302, turns > 1 ? (tick - shown_at) / TEXT_TICKS % turns * 2 : 0, 2, SOFT, k->text);
    shown_for = TEXT_TICKS * (turns > 1 ? turns : 1);
}

static void draw_head(int i, int x, int y) {
    const u16 *h = art_head(people[i].face);
    if (h) draw_image(x, y, h, 24, 24, true);
    else art_text(x + 12, y + 7, 1, CENTER, INK, 24, people[i].name);
}

static void page_map(void) {
    int who[PLACES + 1][COUNT(people)], n[PLACES + 1] = { 0 }, mine = place_of(s16_at(AREA)), turn = tick / 90;
    const u16 *m = art_map(s16_at(TIME + 2) & 3);
    if (m) draw_image(0, H_HEAD, m, 320, 176, false);
    for (int i = 0; i < COUNT(people); i++) {
        int p = place_of(s16_at(PERSON(people[i].id) + 20));
        if (p == AWAY) continue;
        if (p == ROAD) p = PLACES;
        who[p][n[p]++] = i;
    }
    for (int p = 0; p < PLACES; p++) {              /* two at a time, taking turns */
        int x = places[p].x, y = places[p].y + H_HEAD, show = n[p] > 2 ? 2 : n[p];
        for (int k = show - 1; k >= 0; k--) draw_head(who[p][(turn + k) % n[p]], x - 12 + k * 12 - (show - 1) * 6, y - 12);
        if (n[p] > 2) {
            char t[8];
            snprintf(t, sizeof t, "%d", n[p]);
            draw_box(x + 8, y + 5, 14, 13, 5, PALE);
            art_text(x + 15, y + 6, 1, CENTER, INK, 0, t);
        }
        if (p == place_sel) draw_frame(x - 20, y - 15, 42, 32, 2, CURSOR);
    }
    if (mine >= 0) MENU_ICON(places[mine].x - 30, places[mine].y + H_HEAD - 14 - (tick / 30 & 1), 96, 71);
    if (n[PLACES] || mine == ROAD) {                /* on the way somewhere */
        int show = n[PLACES] > 4 ? 4 : n[PLACES], x = 6, w = 10 + (show + (mine == ROAD)) * 26;
        draw_window(2, H_HEAD + 2, w > 60 ? w : 60, 42);
        art_text(8, H_HEAD + 5, 1, LEFT, SOFT, 0, "Na rua");
        if (mine == ROAD) { MENU_ICON(x, H_HEAD + 17, 96, 71); x += 26; }
        for (int k = 0; k < show; k++, x += 26) draw_head(who[PLACES][(turn * (n[PLACES] > 4) + k) % n[PLACES]], x, H_HEAD + 17);
    }
    if (place_sel >= 0) {
        int p = place_sel, y = places[p].y > 88 ? H_HEAD + 2 : Y_TABS - 60;
        draw_window(2, y, 316, 58);
        art_text(10, y + 5, 1, LEFT, INK, 200, places[p].name);
        if (!n[p]) art_text(10, y + 28, 1, LEFT, SOFT, 0, p == mine ? "Só você" : "Ninguém aqui agora");
        for (int k = 0; k < n[p] && k < 8; k++) {
            draw_head(who[p][k], 14 + k * 38, y + 17);
            art_text(26 + k * 38, y + 43, 1, CENTER, INK, 37, people[who[p][k]].name);
        }
    }
}

/* the rows of a list that can be seen: returns the first */
static int list_begin(int p, int n, int row, int y0, int y1) {       /* between these lines: whole rows, in the middle */
    int h = (y1 - y0) / row * row;
    lists[p].n = n; lists[p].row = row; lists[p].top = y0 + (y1 - y0 - h) / 2; lists[p].h = h;
    if (lists[p].sel >= n) lists[p].sel = n ? n - 1 : 0;
    int most = n * row - lists[p].h;
    if (lists[p].scroll > most) lists[p].scroll = most < 0 ? 0 : most;
    draw_clip(4, lists[p].top, 312, h);
    return lists[p].scroll / row;
}
#define LIST_END(p) (lists[p].top + lists[p].h)

static void list_end(int p) {
    draw_unclip();
    int h = lists[p].h, total = lists[p].n * lists[p].row;
    if (total > h) draw_box(311, lists[p].top + 2 + lists[p].scroll * (h - 4) / total, 5, h * (h - 4) / total, 2, SOFT);
}

unsigned animal_cares(uint32_t rec);                /* runtime/marks.c */

static void page_animals(void) {
    static const char *const care[5] = { "conversar", "escovar", "ordenhar", "tosquiar", "alimentar" };
    u32 rec[32];
    int n = 0;
    if (MEM_R16(0x800759E4u)) rec[n++] = 0x800759E4u;
    if (MEM_R16(0x80075AD4u)) rec[n++] = 0x80075AD4u;
    for (u32 i = 0; i < 20; i++) if (MEM_R16(0x800749F4u + i * 184)) rec[n++] = 0x800749F4u + i * 184;
    for (u32 i = 0; i < 10; i++) if (MEM_R16(0x800742ECu + i * 180) && !(MEM_R32(0x800742ECu + i * 180 + 52) & 0x02000000)) rec[n++] = 0x800742ECu + i * 180;
    draw_window(2, H_HEAD + 1, 316, H_PAGE - 2);
    if (!n) { art_text(160, 110, 1, CENTER, SOFT, 0, "Você ainda não tem animais"); lists[ANIMALS].n = 0; return; }
    for (int i = list_begin(ANIMALS, n, 42, H_HEAD + 3, Y_TABS - 3); i < n; i++) {
        int y = lists[ANIMALS].top + i * 42 - lists[ANIMALS].scroll, kind = MEM_R16(rec[i]), u = 96, v = 109;    /* the dog */
        if (y >= LIST_END(ANIMALS)) break;
        if (kind == 350 || kind == 351) { u = 96; v = 47; }
        else if (kind == 265) { u = 192; v = 47; }
        else if (kind == 266) { u = 216; v = 140; }
        else if (kind >= 352 && kind <= 355) { u = 72; v = 47; }
        else if (kind >= 356 && kind <= 358) { u = 48; v = 0; }
        char name[24], t[80] = "";
        u16 g[8];
        for (u32 k = 0; k < 8; k++) g[k] = (u16)MEM_R16(rec[i] + 4 + k * 2);
        if (!plain(g, 8, name, sizeof name)) snprintf(name, sizeof name, "Sem nome");
        MENU_ICON(8, y + 8, u, v);
        art_text(40, y + 8, 1, LEFT, INK, 120, name);
        draw_hearts(210, y + 10, MEM_R16(rec[i] + 22));
        unsigned need = animal_cares(rec[i]);
        for (int k = 0; k < 5; k++) if (need >> k & 1) { strcat(t, t[0] ? ", " : "Falta: "); strcat(t, care[k]); }
        art_text(40, y + 23, 1, LEFT, need ? RED : GREEN, 266, need ? t : "Cuidado por hoje");
        draw_rect(8, y + 41, 298, 1, SHUT);
        if (i == lists[ANIMALS].sel) cursor(4, y, 304, 41);
    }
    list_end(ANIMALS);
}

static const struct { const char *name; s16 u, v; } crops[17] = {
    { "Nabo", 0, 23 }, { "Batata", 96, 130 }, { "Pepino", 24, 23 }, { "Morango", 0, 0 }, { "Repolho", 0, 71 }, { "Tomate", 120, 130 },
    { "Milho", 72, 23 }, { "Cebola", 0, 109 }, { "Abóbora", 24, 0 }, { "Abacaxi", 120, 23 }, { "Berinjela", 216, 60 }, { "Cenoura", 96, 23 },
    { "Batata-doce", 48, 23 }, { "Espinafre", 144, 23 }, { "Pimentão", 24, 109 }, { "Capim", 72, 0 }, { "Flores", -1, 0 },
};

/* what stands on a place of the field: its crop's number, or -1; ripe, watered */
static int crop_at(u32 at, bool *ripe, bool *wet) {
    int type = MEM_R16(at), ground = MEM_R16(at + 2), k = type > 0 && type < 512 ? (s8)MEM_R8(0x8004B1A4u + (u32)type * 40 + 3) : -1;
    *wet = ground == 361 || ground == 363;
    if (k < 0 || k > 21) return -1;
    *ripe = MEM_R8(at + 4) >= MEM_R16(0x8004B044u + (u32)k * 16 + 2);
    return k > 16 ? 16 : k;
}

/* "Seu campo" opened: the field as the game keeps it (45 x 25 places), 6 dots a place: the ground
 * (tilled, watered), what grows (a sprout, the crop's own icon made small when it is ripe),
 * weeds, stones, wood; the hothouse's count under it */

static void page_crops(void) {
    int all[17] = { 0 }, ready[17] = { 0 }, seen[17], n = 0, sum = 0, dry = 0, readies = 0;
    char t[48];
    bool ripe = false, wet;
    draw_window(2, H_HEAD + 1, 190, H_PAGE - 2);
    art_text(10, H_HEAD + 6, 1, LEFT, INK, 0, "Seu campo");
    draw_rect(6, H_HEAD + 21, 182, 102, SOFT);
    for (u32 i = 0; i < 45 * 25 + 49; i++) {        /* the field, then the hothouse */
        bool house = i >= 45 * 25;
        if (house && !MEM_R16(0x80070D0Cu)) break;
        u32 at = house ? HOTHOUSE + (i - 45 * 25) * 8 : FIELD + i * 8;
        int k = crop_at(at, &ripe, &wet), type = MEM_R16(at), ground = MEM_R16(at + 2), px = 7 + (int)(i % 45) * 4, py = H_HEAD + 22 + (int)(i / 45) * 4;
        if (k >= 0) {
            all[k]++; sum++;
            if (ripe) { ready[k]++; readies++; } else if (!wet && k != 15) dry++;
        }
        if (house) continue;
        draw_rect(px, py, 4, 4, wet ? RGB(96, 60, 32) : ground >= 360 && ground <= 363 ? RGB(160, 108, 60) : RGB(208, 168, 112));
        if (k >= 0) draw_rect(px, py, 3, 3, ripe ? RGB(250, 130, 20) : k == 15 ? RGB(130, 180, 60) : RGB(50, 140, 40));
        else if (type == 58) draw_rect(px + 1, py + 1, 2, 2, RGB(110, 160, 70));                /* weeds */
        else if (type >= 59 && type <= 64) draw_rect(px + 1, py + 1, 2, 2, RGB(130, 126, 120)); /* stones, wood */
    }
    int y = H_HEAD + 128;
    if (!sum) art_text(10, y, 1, LEFT, SOFT, 176, "Nada plantado ainda");
    else {
        snprintf(t, sizeof t, dry ? "%d para regar" : "Tudo regado", dry);
        art_text(10, y, 1, LEFT, dry ? RED : GREEN, 88, t);
        snprintf(t, sizeof t, "%d para colher", readies);
        art_text(184, y, 1, RIGHT, readies ? RIPE : SOFT, 90, t);
    }
    static const struct { u16 c; const char *s; } key[4] = { { RGB(96, 60, 32), "regado" }, { RGB(50, 140, 40), "crescendo" }, { RGB(250, 130, 20), "maduro" }, { RGB(130, 126, 120), "pedra, tronco" } };
    for (int i = 0; i < 4; i++) {
        draw_rect(10 + i % 2 * 80, y + 18 + i / 2 * 14, 8, 8, key[i].c);
        art_text(22 + i % 2 * 80, y + 17 + i / 2 * 14, 1, LEFT, SOFT, 0, key[i].s);
    }
    draw_window(194, H_HEAD + 1, 124, H_PAGE - 2);
    for (int k = 0; k < 17; k++) if (all[k]) seen[n++] = k;
    if (!n) {                                       /* a bag of the season's seeds, the game's own picture of it */
        static const u8 bag[4] = { 34, 39, 44, 34 };    /* turnip, tomato, eggplant; in winter the turnip's */
        int w, h;
        const u16 *px = art_item(bag[s16_at(TIME + 2) & 3], &w, &h);
        if (px) draw_icon(256 - w / 2, 104 - h / 2, 1, px, w, h);
        else MENU_ICON(244, 92, 72, 0);
        art_text(256, 122, 1, CENTER, SOFT, 116, "Plante algo!");
    }
    for (int i = list_begin(CROPS, n, 34, H_HEAD + 3, Y_TABS - 3); i < n; i++) {
        int k = seen[i], ry = lists[CROPS].top + i * 34 - lists[CROPS].scroll;
        if (ry >= LIST_END(CROPS)) break;
        if (crops[k].u >= 0) MENU_ICON(198, ry + 4, crops[k].u, crops[k].v);
        else for (int a = 0; a < 5; a++) draw_box(205 + (a == 1 ? 6 : a == 3 ? -6 : 0), ry + 11 + (a == 0 ? -6 : a == 2 ? 6 : 0), 7, 7, 3, a == 4 ? RGB(250, 210, 60) : PINK);
        art_text(226, ry + 4, 1, LEFT, INK, 84, crops[k].name);
        if (ready[k]) snprintf(t, sizeof t, "%d, %d maduros", all[k], ready[k]);
        else snprintf(t, sizeof t, "%d plantados", all[k]);
        art_text(226, ry + 18, 1, LEFT, ready[k] ? RIPE : SOFT, 84, t);
        if (i == lists[CROPS].sel) cursor(196, ry, 114, 33);
    }
    list_end(CROPS);
}

/* the people's page has the Harvest Sprites after the others */
typedef struct { const char *name; u32 rec; int id, hearts, place, season, day; bool elf, talked, gave; } Person;
static Person person_at(int i) {
    Person p;
    memset(&p, 0, sizeof p);
    p.elf = i >= COUNT(people);
    if (p.elf) {
        u32 r = ELF(i - COUNT(people));
        p.name = elves[i - COUNT(people)].name;
        p.id = TASTE_SPRITES;
        p.hearts = MEM_R16(r + 22);
        p.gave = (MEM_R16(r + 184) & 0x10) != 0;
        p.place = s16_at(r + 180) >= 1 && MEM_R16(r + 184) & 7;         /* (hired, and for what) */
        p.season = s16_at(r + 196); p.day = s16_at(r + 198) + 1;
    } else {
        u32 r = PERSON(people[i].id);
        int f = MEM_R16(r + 30);
        p.name = people[i].name;
        p.id = people[i].id;
        p.hearts = MEM_R16(r + 2) & 255;
        p.talked = (f & 0x400) != 0;
        p.gave = (f & 0x200) != 0;
        p.place = place_of(s16_at(r + 20));
        p.season = s16_at(r + 36); p.day = s16_at(r + 38) + 1;          /* (kept from 0) */
    }
    if (p.season < 0 || p.season > 3 || p.day < 1 || p.day > 30) p.day = 0;
    return p;
}
static const char *whereabouts(const Person *p) {
    if (p->elf) return p->place ? "Contratado" : "Duende";
    return p->place >= 0 ? places[p->place].name : p->place == ROAD ? "Na rua" : "Fora da vila";
}
static void draw_face(int i, int x, int y) {
    if (i < COUNT(people)) { draw_head(i, x, y); return; }
    const u16 *h = art_head(elves[i - COUNT(people)].face);
    if (h) draw_image(x, y, h, 24, 24, true);
}

static const char *item_name(int id) {              /* (read from the disc once) */
    static char names[TASTE_ITEMS][36];
    if (!names[id][0]) {
        static Known k;
        memset(&k, 0, sizeof k);
        k.id = (u16)id;
        read_text(&k);
        snprintf(names[id], sizeof names[id], "%s", k.name);
    }
    return names[id];
}

/* one of them: who it is, and what was found out of their tastes: pictures, a "?" for what was not */
static void page_person(int i) {
    static const char *const words[5] = { "Ama", "Gosta", "Normal", "Não gosta", "Odeia" };
    static const u16 ink[5] = { RED, GREEN, INK, RIPE, SOFT };
    static u16 ids[5][TASTE_ITEMS];
    static u8 kinds[256];                           /* 1 known, 2 counted as not known */
    int n[5] = { 0 }, hidden[5] = { 0 }, all = 0, rows = 0, row = 0;
    char t[64];
    Person p = person_at(i);
    draw_window(2, H_HEAD + 1, 316, Y_LIKES - H_HEAD - 2);
    draw_face(i, 8, H_HEAD + 5);
    art_text(38, H_HEAD + 10, 1, LEFT, INK, 56, p.name);
    draw_hearts(98, H_HEAD + 13, p.hearts);
    draw_well(X_BACK, H_HEAD + 5, 64, 20, WELL);
    art_text(X_BACK + 32, H_HEAD + 9, 1, CENTER, INK, 60, "Voltar");
    bool today = p.day && p.season == s16_at(TIME + 2) && p.day == s16_at(TIME + 4) + 1;
    if (today) snprintf(t, sizeof t, "Aniversário hoje!");
    else if (p.day) snprintf(t, sizeof t, "Aniv. %d %s", p.day, season_short[p.season]);
    else t[0] = 0;
    art_text(10, H_HEAD + 32, 1, LEFT, today ? RED : SOFT, 98, t);
    art_text(112, H_HEAD + 32, 1, LEFT, SOFT, 122, whereabouts(&p));
    art_text(308, H_HEAD + 32, 1, RIGHT, p.gave ? GREEN : SHUT, 0, p.gave ? "Presenteou" : "Presente");

    memset(kinds, 0, sizeof kinds);
    for (int id = 1; id < TASTE_ITEMS; id++) {
        int l = taste_of(p.id, id);
        if (l < 0 || !taste_known(p.id, id)) continue;
        kinds[taste_kind(id)] = 1;
        int k = 0;                                  /* (the same thing can have several numbers) */
        while (k < n[l] && strcmp(item_name(ids[l][k]), item_name(id))) k++;
        if (k == n[l]) { ids[l][n[l]++] = (u16)id; all++; }
    }
    for (int id = 1; id < TASTE_ITEMS; id++) {
        int l = taste_of(p.id, id), k = taste_kind(id);
        if (l >= 0 && !kinds[k]) { kinds[k] = 2; hidden[l]++; }
    }
    for (int l = 0; l < 5; l++) {                   /* as many "?" as fill the row */
        int room = GRID - n[l] % GRID;
        if (hidden[l] > room) hidden[l] = room;
        for (int j = 0, cells = n[l] + hidden[l]; (j < cells || !j) && rows < COUNT(grid); j += GRID, rows++)
            for (int k = 0; k < GRID; k++) grid[rows][k] = j + k < n[l] ? ids[l][j + k] : j + k < cells ? HIDDEN : 0;
    }
    draw_window(2, Y_LIKES, 316, Y_TABS - Y_LIKES - 1);
    list_begin(LIKES, rows, 34, Y_LIKES + 18, Y_TABS - 3);
    for (int l = 0; l < 5; l++) {
        int cells = n[l] + hidden[l], lines = cells ? (cells + GRID - 1) / GRID : 1;
        for (int j = 0; j < lines && row < rows; j++, row++) {
            int y = lists[LIKES].top + row * 34 - lists[LIKES].scroll;
            if (y + 34 <= lists[LIKES].top || y >= LIST_END(LIKES)) continue;
            if (!j) art_text(8, y + 11, 1, LEFT, ink[l], 57, words[l]);
            for (int k = 0; k < GRID; k++) {
                int id = grid[row][k], x = X_GRID + k * 34, w, h;
                if (!id) continue;
                draw_slot(x, y + 1, id != HIDDEN);
                if (id == HIDDEN) { art_text(x + 17, y + 11, 1, CENTER, WELL, 0, "?"); continue; }
                const u16 *px = art_item(id, &w, &h);
                if (px) draw_icon(x + (SLOT - w) / 2, y + 1 + (SLOT - h) / 2, 1, px, w, h);
                else art_text(x + 16, y + 11, 1, CENTER, INK, 30, item_name(id));
                if (id == liked_sel) draw_frame(x - 1, y, SLOT + 2, SLOT + 2, 2, CURSOR);
            }
        }
    }
    list_end(LIKES);
    int sel = liked_sel;
    if (sel && taste_known(p.id, sel)) art_text(10, Y_LIKES + 4, 1, LEFT, INK, 190, item_name(sel));
    else art_text(10, Y_LIKES + 4, 1, LEFT, SOFT, 190, all ? "Toque em um item" : "Dê um presente para descobrir");
    snprintf(t, sizeof t, all == 1 ? "%d descoberto" : "%d descobertos", all);
    art_text(308, Y_LIKES + 4, 1, RIGHT, SOFT, 0, t);
}

static void page_people(void) {
    int n = BORN;
    char t[48];
    int one = person;
    if (one >= 0) { page_person(one); return; }
    draw_window(2, H_HEAD + 1, 316, H_PAGE - 2);
    for (int i = list_begin(PEOPLE, n, 42, H_HEAD + 3, Y_TABS - 3); i < n; i++) {
        int y = lists[PEOPLE].top + i * 42 - lists[PEOPLE].scroll;
        if (y >= LIST_END(PEOPLE)) break;
        Person p = person_at(i);
        draw_face(i, 8, y + 8);
        art_text(40, y + 8, 1, LEFT, INK, 54, p.name);
        draw_hearts(96, y + 10, p.hearts);
        art_text(306, y + 8, 1, RIGHT, SOFT, 116, whereabouts(&p));
        if (!p.elf) art_text(40, y + 23, 1, LEFT, p.talked ? GREEN : SHUT, 0, p.talked ? "Conversou" : "Conversar");
        art_text(112, y + 23, 1, LEFT, p.gave ? GREEN : SHUT, 0, p.gave ? "Presenteou" : "Presente");
        if (p.day) {
            bool today = p.season == s16_at(TIME + 2) && p.day == s16_at(TIME + 4) + 1;
            if (today) snprintf(t, sizeof t, "Aniversário hoje!");
            else snprintf(t, sizeof t, "Aniv. %d %s", p.day, season_short[p.season]);
            art_text(306, y + 23, 1, RIGHT, today ? RED : SOFT, 116, t);
        }
        draw_rect(8, y + 41, 298, 1, SHUT);
        if (i == lists[PEOPLE].sel) cursor(4, y, 304, 41);
    }
    list_end(PEOPLE);
}

/* the town's days (80126F8C), by the translation's names */
static const struct { u8 season, day; const char *name, *place; } events[18] = {
    { 0, 1, "Festa de Ano-Novo", "Praça" }, { 0, 8, "Festival da Deusa", "Praça" }, { 0, 14, "Dia dos cookies", "Dê às garotas" },
    { 0, 18, "Corrida de Cavalos", "Praça" }, { 0, 22, "Festival de Culinária", "Praça" }, { 1, 1, "Abertura da Praia", "Praia" },
    { 1, 7, "Festival das Galinhas", "Praça" }, { 1, 12, "Festival do Tomate", "Praça" }, { 1, 20, "Festival das Vacas", "Rancho Yodel" },
    { 1, 24, "Queima de Fogos", "Praia, à noite" }, { 2, 3, "Festival de Música", "Igreja, à noite" }, { 2, 9, "Festival da Colheita", "Praça" },
    { 2, 13, "Noite da Lua", "À noite" }, { 2, 21, "Festival das Ovelhas", "Rancho Yodel" }, { 3, 10, "Corrida de Cães", "Praça" },
    { 3, 14, "Dia do chocolate", "As garotas dão" }, { 3, 24, "Noite Estrelada", "Nas casas" }, { 3, 30, "Véspera de Ano-Novo", "Topo, à noite" },
};

#define FARMER_NAME PLAYER              /* 9 of the game's letters */
#define POWER_BERRIES 0x800712BCu       /* eaten, of 10 (runtime/fixes.c) */
#define BERRY_FLAGS 0x80071A6Cu         /* 0x200: the Mystic Berry too */

static void page_farm(void) {
    char t[64];
    int today = s16_at(TIME + 2) * 30 + s16_at(TIME + 4) + 1;
    draw_window(2, H_HEAD + 1, 134, 131);
    draw_window(138, H_HEAD + 1, 180, 131);
    MENU_ICON(10, H_HEAD + 8, 96, 71);
    u16 g[9];
    for (u32 i = 0; i < 9; i++) g[i] = (u16)MEM_R16(FARMER_NAME + i * 2);
    if (!plain(g, 9, t, sizeof t)) snprintf(t, sizeof t, "Você");
    art_text(42, H_HEAD + 15, 1, LEFT, INK, 90, t);
    int berries = s16_at(POWER_BERRIES), all = 10 + !!(MEM_R32(BERRY_FLAGS) & 0x200);
    berries = berries < 0 ? 0 : berries > 10 ? 10 : berries;
    art_text(10, H_HEAD + 37, 1, LEFT, SOFT, 0, "Frutas secretas");
    snprintf(t, sizeof t, berries < 10 ? "%d/10" : "%d", berries);       /* ("10/10" has no room) */
    art_text(128, H_HEAD + 37, 1, RIGHT, berries == 10 ? GREEN : INK, 0, t);
    for (int i = 0; i < all; i++) {                 /* the 11th: the Mystic Berry, only once it was eaten */
        int x = 10 + i * (all > 10 ? 11 : 12);
        if (i == 10) draw_box(x, H_HEAD + 51, 8, 8, 4, RGB(90, 60, 190));
        else if (i < berries) MENU_ICON(x, H_HEAD + 51, 248, 148);
        else { draw_box(x + 1, H_HEAD + 52, 6, 6, 3, SHUT); }
    }
    art_text(10, H_HEAD + 66, 1, LEFT, SOFT, 0, "Energia");
    draw_bar(64, H_HEAD + 67, 64, 9, s16_at(STAMINA), s16_at(STAMINA + 2), RGB(96, 180, 50));
    art_text(10, H_HEAD + 82, 1, LEFT, SOFT, 0, "Cansaço");
    draw_bar(64, H_HEAD + 83, 64, 9, s16_at(STAMINA + 4), 100, RGB(230, 120, 40));
    MENU_ICON(10, H_HEAD + 100, 120, 0);
    snprintf(t, sizeof t, "%lu G", (unsigned long)MEM_R32(MONEY));
    art_text(42, H_HEAD + 108, 1, LEFT, INK, 0, t);
    art_text(144, H_HEAD + 5, 1, LEFT, INK, 170, "Próximos dias");
    static struct { int when, person, event; } next[BORN + COUNT(events)];
    int n = 0;
    for (int i = 0; i < BORN + COUNT(events); i++) {               /* in order, over the year ahead */
        int e = i - BORN, s, d;
        if (e >= 0) { s = events[e].season; d = events[e].day; }
        else {                                      /* (the day is kept from 0, as the calendar's) */
            u32 at = i < COUNT(people) ? PERSON(people[i].id) + 36 : ELF(i - COUNT(people)) + 196;
            s = s16_at(at); d = s16_at(at + 2) + 1;
        }
        if (s < 0 || s > 3 || d < 1 || d > 30) continue;
        int when = (s * 30 + d - today + 120) % 120, k = n++;
        while (k && next[k - 1].when > when) { next[k] = next[k - 1]; k--; }
        next[k].when = when; next[k].person = e < 0 ? i : -1; next[k].event = e;
    }
    for (int i = list_begin(FARM, n, 27, H_HEAD + 20, H_HEAD + 130); i < n; i++) {
        int y = lists[FARM].top + i * 27 - lists[FARM].scroll, day = (today + next[i].when - 1) % 120 % 30 + 1, season = (today + next[i].when - 1) % 120 / 30;
        if (y >= LIST_END(FARM)) break;
        {
            if (next[i].person >= 0) {
                int who = next[i].person;
                draw_face(who, 142, y + 1);
                art_text(170, y + 1, 1, LEFT, INK, 136, who < COUNT(people) ? people[who].name : elves[who - COUNT(people)].name);
                snprintf(t, sizeof t, "Aniversário");
            } else {
                draw_box(142, y + 1, 24, 23, 3, SOFT);                      /* a calendar's leaf */
                draw_box(143, y + 2, 22, 21, 2, PALE);
                draw_rect(143, y + 3, 22, 5, RED);
                snprintf(t, sizeof t, "%d", day);
                art_text(154, y + 10, 1, CENTER, INK, 0, t);
                art_text(170, y + 1, 1, LEFT, INK, 136, events[next[i].event].name);
                snprintf(t, sizeof t, "%s", events[next[i].event].place);
            }
            art_text(170, y + 13, 1, LEFT, SOFT, 80, t);
            if (!next[i].when) snprintf(t, sizeof t, "hoje!");
            else if (next[i].when == 1) snprintf(t, sizeof t, "amanhã");
            else snprintf(t, sizeof t, "%d %s", day, season_short[season & 3]);
            art_text(306, y + 13, 1, RIGHT, next[i].when < 2 ? RED : SOFT, 0, t);
            draw_rect(142, y + 26, 164, 1, SHUT);
            if (i == lists[FARM].sel) cursor(140, y, 168, 26);
        }
    }
    list_end(FARM);
    draw_window(138, H_HEAD + 1, 180, 18);          /* (over a row scrolled half out) */
    art_text(144, H_HEAD + 5, 1, LEFT, INK, 170, "Próximos dias");
    art_ground(138, Y_BOOK - 3, 182, Y_TABS - Y_BOOK + 3);
    draw_window(10, Y_BOOK, 300, 34);
    MENU_ICON(24, Y_BOOK + 5, 96, 0);
    art_text(168, Y_BOOK + 12, 1, CENTER, INK, 0, "Abrir o caderno da fazenda");
    cursor(8, Y_BOOK - 2, 304, 38);
}

static void draw_switch(int x, int y, bool on, bool later) {
    draw_box(x, y, 40, 20, 9, on ? GREEN : RGB(176, 150, 112));
    draw_box(on ? x + 22 : x + 2, y + 2, 16, 16, 7, PALE);
    if (later) draw_box(on ? x + 27 : x + 7, y + 7, 6, 6, 3, CURSOR);
}

/* this port: the "3DS" group, the port's own options (second_screen_3ds.c), which the game's
 * patches are not: kind 0 a switch, 1 a value that steps, 2 the apply-and-restart button */
static const struct { const char *name, *text; } opts3ds[SS_OPT_COUNT] = {
    { "Proporção da tela", "A imagem de cima: automática, 4:3 ou 5:3" },
    { "Filtro suave", "Suaviza a imagem de cima" },
    { "Trocar A e B", "A confirma e B cancela, no jogo" },
    { "Relógio na tela de cima", "Mostra também o relógio do jogo em cima" },
    { "Dicas na tela de baixo", "Mostra avisos e dicas que somem sozinhos" },
    { "Volume", "O volume do som" },
    { "Velocidade do CPU", "100%, 150% ou 200%. Vale ao reiniciar" },
    { "PGXP", "Vértices precisos: a cena não treme. Reinicia o jogo" },
    { "Interpolação", "A câmera a 60 quadros por segundo. Reinicia o jogo" },
    { "Tela larga", "A imagem de cima em 5:3. Reinicia o jogo" },
    { "Retratos", "Retratos redesenhados nos diálogos. Reinicia o jogo" },
    { "Aplicar e reiniciar", "Grava as opções de vídeo e recomeça o jogo" },
};
static const u8 opt3ds_kind[SS_OPT_COUNT] = { 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 2 };

static void page_settings(void) {
    static const char *const name[5] = { "Conforto", "Jogo", "Trapaças", "3DS", "Sistema" };
    draw_window(2, Y_SETS, 316, Y_TABS - Y_SETS - 1);
    if (group < 3) {
        int n = groups[group].n;
        for (int i = list_begin(SETTINGS, n, 37, Y_SETS + 2, Y_TABS - 3); i < n; i++) {
            const Patch *p = &groups[group].p[i];
            int y = lists[SETTINGS].top + i * 37 - lists[SETTINGS].scroll;
            if (y >= LIST_END(SETTINGS)) break;
            art_text(10, y + 5, 1, LEFT, INK, 250, p->name);
            art_text(10, y + 20, 1, LEFT, SOFT, 254, p->text);
            if (p->value == &g_cfg.textspeed) {
                char t[8];
                snprintf(t, sizeof t, "%dx", p->wanted);
                draw_box(266, y + 8, 40, 20, 9, p->wanted > 1 ? GREEN : RGB(176, 150, 112));
                art_text(286, y + 13, 1, CENTER, PALE, 0, t);
            } else draw_switch(266, y + 8, p->wanted != 0, p->restart && (p->wanted != 0) != (*p->value != 0));
            draw_rect(8, y + 36, 300, 1, SHUT);
            if (i == lists[SETTINGS].sel) cursor(4, y, 306, 36);
        }
        list_end(SETTINGS);
    } else if (group == 3) {                       /* this port's own options (second_screen_3ds.c) */
        for (int i = list_begin(SETTINGS, SS_OPT_COUNT, 37, Y_SETS + 2, Y_TABS - 3); i < SS_OPT_COUNT; i++) {
            int y = lists[SETTINGS].top + i * 37 - lists[SETTINGS].scroll;
            if (y >= LIST_END(SETTINGS)) break;
            art_text(10, y + 5, 1, LEFT, INK, 250, opts3ds[i].name);
            art_text(10, y + 20, 1, LEFT, SOFT, 254, opts3ds[i].text);
            if (opt3ds_kind[i] == 1) {             /* a value that steps */
                draw_box(262, y + 8, 44, 20, 9, GREEN);
                art_text(284, y + 13, 1, CENTER, PALE, 0, second_screen_3ds_opt_step(i));
            } else if (opt3ds_kind[i] == 0) {
                draw_switch(266, y + 8, second_screen_3ds_opt_on(i) != 0, second_screen_3ds_opt_later(i) != 0);
            } else {
                draw_box(266, y + 8, 40, 20, 9, CURSOR);
                art_text(286, y + 13, 1, CENTER, PALE, 0, "OK");
            }
            draw_rect(8, y + 36, 300, 1, SHUT);
            if (i == lists[SETTINGS].sel) cursor(4, y, 306, 36);
        }
        list_end(SETTINGS);
    } else {
        lists[SETTINGS].n = 0;
        for (int i = 0; i < 6; i++) art_text(12, Y_SETS + 8 + i * 16, 1, LEFT, i ? SOFT : INK, 296, meter[i]);
        draw_window(8, 166, 304, 36);
        art_text(160, 178, 1, CENTER, INK, 0, "Desligar todos os patches");
        cursor(6, 164, 308, 40);
    }
    art_ground(0, H_HEAD, 320, Y_SETS - H_HEAD);    /* over a row scrolled half out */
    for (int g = 0; g < 5; g++) {                   /* (this port: five groups over the 316 pixels, the 3DS one added) */
        int x = 2 + g * W_SET;                      /* (as the page's tabs: the same square, the one shown lit) */
        draw_well(x, H_HEAD + 4, W_SET - 2, Y_SETS - H_HEAD - 6, g == group ? PALE : SHUT);
        art_text(x + (W_SET - 2) / 2, H_HEAD + 8, 1, CENTER, g == group ? INK : SOFT, W_SET - 6, name[g]);
    }
}

static void page_question(const Patch *p) {
    draw_window(10, 36, 300, 164);
    art_text(160, 46, 2, CENTER, INK, 290, p->name);
    art_text(160, 80, 1, CENTER, SOFT, 284, "Esta opção muda o que fica no seu save.");
    art_text(160, 98, 1, CENTER, SOFT, 284, "Antes de ligar, guardo uma cópia dele");
    art_text(160, 116, 1, CENTER, SOFT, 284, "na pasta saves do cartão.");
    draw_window(20, 150, 135, 40);
    art_text(87, 165, 1, CENTER, INK, 130, paused ? "B: Voltar" : "Voltar");
    draw_window(165, 150, 135, 40);
    art_text(232, 165, 1, CENTER, GREEN, 130, backup == 1 ? "Copiando..." : paused ? "A: Copiar e ligar" : "Copiar e ligar");
}

/* before a game is loaded: one picture, no pages, and the patches behind the gear */
static void title_bar(void) {
    draw_window(0, Y_TABS, 320, H_TABS);
    const char *t = page == SETTINGS ? "Toque na engrenagem para voltar" : note[0] ? note : say_start ? "Aperte START para começar" : "";
    art_text(160, Y_TABS + 11, 1, CENTER, page == SETTINGS ? SOFT : INK, 2 * (X_GEAR - 160) - 8, t);      /* the middle of the whole bar, clear of the gear */
    gear_button(true);
}
static void page_title(void) {
    const u16 *m = art_map(0);
    art_ground(0, 0, 320, 240);
    if (m) draw_image(0, 36, m, 320, 176, false);
    draw_window(0, 0, 320, 38);
    art_text(160, 1, 2, CENTER, INK, 0, "Harvest Moon");
    art_text(160, 24, 1, CENTER, SOFT, 0, "Back to Nature");
    title_bar();
}

static void paint(void) {
    Carried c = now;
    const Patch *question = asking;
    int p = page;
    draw_unclip();
    draw_check_start();
    if (demo) c.in_game = 1;                   /* the demo: the pages as in a game */
    if (!c.in_game && p != SETTINGS) { if (after_title && !c3d_is_title_screen()) draw_clear(0); else page_title(); return; }
    art_ground(0, H_HEAD, 320, H_PAGE);
    if (p == SETTINGS) page_settings();
    else if (p == BAG) page_bag(&c);
    else if (p == MAP) page_map();
    else if (p == ANIMALS) page_animals();
    else if (p == CROPS) page_crops();
    else if (p == PEOPLE) page_people();
    else page_farm();
    header(&c);                         /* (over a row scrolled half out) */
    if (c.in_game) tabs(); else title_bar();
    if (question) page_question(question);
    if (note[0]) {
        if (p == BAG && c.in_game) draw_window(2, Y_TEXT, 316, Y_TABS - Y_TEXT);     /* in place of the description */
        else draw_window(8, Y_TABS - 30, 304, 28);
        art_text(160, p == BAG && c.in_game ? (Y_TEXT + Y_TABS) / 2 - 6 : Y_TABS - 21, 1, CENTER, INK, 296, note);
    }
    int f = clock_now - fade_from;                  /* after the loading: from black, as the top screen comes in */
    if (f >= 0 && f < FADE) draw_dim(16 - f * 16 / FADE);
}

/* ------------------------------------------------------------------ the painter's thread */
int config_save(const char *section, const char *key, const char *value);       /* runtime/main.c */

static void save_options(void) {
    char v[16];
    bool ok = true;
    for (int g = 0; g < 3; g++)
        for (int i = 0; i < groups[g].n; i++) {
            Patch *p = &groups[g].p[i];
            int want = p->wanted;
            if (want == p->stored) continue;
            snprintf(v, sizeof v, "%d", want);
            if (config_save(g == 2 ? "cheats" : "behaviour", p->key, v)) p->stored = want;
            else ok = false;
        }
    if (ok && second != second_stored) {
        int want = second;
        snprintf(v, sizeof v, "%d", want);
        if (config_save("port", "second", v)) second_stored = want;
        else ok = false;
    }
    if (!ok) say("Não consegui gravar no cartão SD");
}

static bool copy_card(void) {                       /* saves/card1.mcd -> saves/copia_N.mcd */
    static char from[sizeof g_cfg.save_dir + 24], to[sizeof g_cfg.save_dir + 24];
    static u8 buf[8192];
    struct stat st;
    snprintf(from, sizeof from, "%s/card1.mcd", g_cfg.save_dir);
    if (stat(from, &st)) return true;               /* nothing saved yet */
    for (int i = 1; ; i++) {
        snprintf(to, sizeof to, "%s/copia_%d.mcd", g_cfg.save_dir, i);
        if (stat(to, &st)) break;
        if (i == 999) return false;
    }
    char tmp[sizeof to + 8];                         /* (written aside, named when whole: a close meanwhile leaves no half copy) */
    snprintf(tmp, sizeof tmp, "%s.tmp", to);
    FILE *a = fopen(from, "rb"), *b = fopen(tmp, "wb");
    size_t n, all = 0;
    bool ok = a && b;
    while (ok && (n = fread(buf, 1, sizeof buf, a)) > 0) { ok = fwrite(buf, 1, n, b) == n; all += n; }
    if (a) fclose(a);
    if (b && fclose(b)) ok = false;
    ok = ok && all == 128 * 1024 && !rename(tmp, to);
    if (!ok) remove(tmp);
    return ok;
}

static void painter_main(void *arg) {
    (void)arg;
    u32 done = 0;
    /* this port: wait until the game's data is open (cdrom.c's g_cdrom_ready, after the data pack
     * or the disc image is read); the other port waited for g_cfg.disc_path to be filled */
    while (!g_cdrom_ready && !quit) svcSleepThread(50000000);
    if (!quit) { art_start(); tastes_load(); }
    while (!quit) {
        if (changed != done && (notebook != NB_OPEN || farm_view || shot)) {
            done = changed;
            int s = shot;
            paint();
            if (notebook != NB_OPEN || farm_view) draw_show();
            if (s) {
                char path[80];
                snprintf(path, sizeof path, DATA_DIR "ui_%06d.bmp", s);
                shot = 0;
                draw_save(path);
            }
        }
        if (backup == 1) backup = copy_card() ? 2 : 3;
        if (store) { store = false; save_options(); }
        if (!tastes_write()) say("Não consegui gravar os gostos no cartão SD");
        svcSleepThread(16000000);
    }
    tastes_write();
}

void ui_start(void) {
    for (int g = 0; g < 3; g++)
        for (int i = 0; i < groups[g].n; i++) {
            Patch *p = &groups[g].p[i];
            int v = *p->value;
            p->wanted = p->stored = p->value == &g_cfg.textspeed && v < 1 ? 1 : v;
        }
    /* (this port: no ini migration to write -- main.c's defaults are the code's own) */
    store = false;
    g_cfg.staminabar = 0;                           /* (it is under the clock, which is down here now) */
    /* (this port: the other port's g_hide_clock / pause_text are dropped: its recompiled code
     * has no such hooks, and our renderer's pause is only the dimmed top screen) */
    hidSetRepeatParameters(20, 6);
    if (!draw_start()) { LOGE("no system font: the bottom screen stays empty"); return; }
    /* core 2, after the sound and the graphics: in the town the game leaves nothing of core 0 */
    painter = threadCreate(painter_main, NULL, 64 * 1024, 0x38, 2, false);
    if (!painter) painter = threadCreate(painter_main, NULL, 64 * 1024, 0x38, 0, false);
}

void ui_stop(void) {
    if (!painter) return;
    quit = true;
    if (R_FAILED(threadJoin(painter, 2000000000))) { painter = NULL; return; }
    threadFree(painter);
    painter = NULL;
}

/* the farm / town's frame begins */
void __real_cheats_tick(void);
void __wrap_cheats_tick(void) {
    __real_cheats_tick();
    farm_frame = clock_now;
    run_gifts();
}

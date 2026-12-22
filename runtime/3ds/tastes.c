/* From Nerqs/HMBTN-ReFarmed-3ds (MIT, (c) 2026 Gabriel Bigardi, DarkSpartan); here the hooks it wraps
 * (gift_liked, gift_sprite) are runtime/friends.c's no-op ones, called from tools/recomp.py's GF_FARM hooks. */
/* What the people think of the things given to them, shown on the bottom screen once found out.
 *
 * What each one thinks is the game's own table (800D60F0 reads it): a thing's record (40 bytes each, the
 * table at 8006C858) has the number of its tastes at +14, and these (16 bytes each, the table at 8006C86C)
 * three bits a person, ten people a word: 0 loves ... 4 hates.  The Harvest Sprites are all person 27.
 *
 * What has been found out is not in the game's save, which is only read here: it goes to gostos.dat, next
 * to the cards, one record a diary.  A diary is told by a sum of its blocks on the card, so that the
 * record is always that of the moment it was saved; what is found out and not saved is gone with the day. */
#include "ui.h"
#include "psx_recomp.h"
#include <sys/stat.h>
#include <unistd.h>

#define HAND_ITEM 0x80071A8Au           /* 164: wrapped, what is in it comes after */
#define WRAPPED 164
#define SCRIPT_AT 0x801291B4u           /* the talk script running (the other port's runtime/giftback.c) */
#define SCRIPT_VARS 0x80129560u
#define FARMER_NAME 0x80071A00u
#define FARM_NAME 0x80070D18u
#define MAGIC 0x31534F47u               /* "GOS1" */
#define RECORDS 32

typedef struct { u32 key, names, seq, found[TASTE_PEOPLE][TASTE_ITEMS / 32]; } Record;
static struct { u32 magic, seq; Record r[RECORDS]; } file, out;
static u32 found[TASTE_PEOPLE][TASTE_ITEMS / 32];      /* of the game going on */
static volatile bool dirty, ready;
static volatile int news;                   /* person << 8 | what they think, + 1 << 16 */

int taste_kind(int item) {
    u32 things = MEM_R32(0x8006C858u), at = things + (u32)item * 40;
    if (item <= 0 || item >= TASTE_ITEMS || things >> 21 != 0x80000000u >> 21) return -1;
    if (MEM_R16(at) & 0x4180) return -1;                /* (not to be given; animals, only shown) */
    int k = (s16)MEM_R16(at + 14);
    return k < 0 || k > 255 ? -1 : k;
}

int taste_of(int person, int item) {
    int k = taste_kind(item);
    u32 tastes = MEM_R32(0x8006C86Cu);
    if (k < 0 || person < 0 || person >= TASTE_PEOPLE || tastes >> 21 != 0x80000000u >> 21) return -1;
    int t = MEM_R32(tastes + (u32)k * 16 + (u32)(person / 10) * 4) >> (person % 10 * 3) & 7;
    return t < 5 ? t : -1;
}

bool taste_known(int person, int item) { return found[person][item / 32] >> (item & 31) & 1; }

int taste_news(void) { int n = news; news = 0; return n; }

static void given(int person, int like) {
    int item = MEM_R16(HAND_ITEM);
    if (item == WRAPPED) item = MEM_R16(HAND_ITEM + 2);
    if (person <= 0 || person >= TASTE_PEOPLE || item <= 0 || item >= TASTE_ITEMS || taste_of(person, item) != like || taste_known(person, item)) return;
    found[person][item / 32] |= 1u << (item & 31);
    news = 1 << 16 | person << 8 | like;
    LOGI("taste: person %d, item %d: %d", person, item, like);
}

/* a villager's script has asked what they think of the item in hand (the answer: 1-5, or an animal's) */
void __real_gift_liked(void);
void __wrap_gift_liked(void) {
    u32 at = MEM_R32(SCRIPT_AT);
    if (at >> 21 == 0x80000000u >> 21 && MEM_R8(at) == 57 && !MEM_R32(at + 8)) {
        int into = (s16)MEM_R16(at + 6), like = into >= 0 && into < 64 ? (int)MEM_R32(SCRIPT_VARS + (u32)into * 4) : 0;
        if (like >= 1 && like <= 5) given((s16)MEM_R16(at + 4), like - 1);
    }
    __real_gift_liked();
}

u32 __real_gift_sprite(u32 like, int today, u32 sprite, int item);
u32 __wrap_gift_sprite(u32 like, int today, u32 sprite, int item) {
    if (like < 5) given(TASTE_SPRITES, (int)like);
    return __real_gift_sprite(like, today, sprite, item);
}

/* ------------------------------------------------------------------ whose they are */
static u32 sum(u32 h, const u8 *p, u32 n) {
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* diary 0-2 of the card: a sum of its blocks, 0 if there is none */
static u32 diary_key(int n) {
    const u8 *card = memcard_data(0);
    char name[24];
    if (!card) return 0;
    snprintf(name, sizeof name, "BASLUS-01115-FARM%d", n);
    for (int b = 1; b < 16; b++) {
        if (card[b * 128] != 0x51 || strncmp((const char *)card + b * 128 + 10, name, 20)) continue;
        u32 h = 2166136261u;
        for (int left = 15; b > 0 && b < 16 && left; left--) {
            h = sum(h, card + b * 0x2000, 0x2000);
            int next = card[b * 128 + 8] | card[b * 128 + 9] << 8;
            b = next == 0xFFFF ? 0 : next + 1;
        }
        return h ? h : 1;
    }
    return 0;
}

static u32 names_key(void) {                /* the farmer's and the farm's */
    u32 h = 2166136261u;
    for (int k = 0; k < 2; k++)
        for (u32 i = 0; i < 9; i++) {
            u32 c = MEM_R16((k ? FARM_NAME : FARMER_NAME) + i * 2);
            if (c == 0xFFFF) break;
            h = (h ^ (c + (u32)k * 65536)) * 16777619u;
        }
    return h;
}

static Record *record_of(u32 key) {
    for (int i = 0; key && i < RECORDS; i++) if (file.r[i].key == key) return &file.r[i];
    return NULL;
}

static u32 loaded;                          /* the diary chosen to go on with */
static int loaded_at, saving = -1, saving_at;
static u32 before, last;                    /* the diary being written: as it was, as it was a moment ago */

int __real_memcard_diary_menu(u32 result, int loading);
u32 __wrap_memcard_diary_menu(u32 result, int loading) {
    u32 r = (u32)__real_memcard_diary_menu(result, loading);
    if (r > 2) return r;
    int now = (int)frame_count();
    if (loading) { loaded = diary_key((int)r); loaded_at = now; }
    else { saving = (int)r; saving_at = now; before = last = diary_key((int)r); }
    return r;
}

static void start_with(u32 key) {
    memset(found, 0, sizeof found);
    if (!key) { LOGI("tastes: a new game"); return; }
    Record *r = record_of(key);
    u32 names = names_key(), on_card[3];
    if (r && r->names != names) r = NULL;
    for (int i = 0; i < 3; i++) on_card[i] = diary_key(i);
    /* the diary was written without this being told: the last of the same names that no diary has */
    for (int i = 0; !record_of(key) && i < RECORDS; i++) {
        Record *o = &file.r[i];
        if (!o->key || o->names != names || o->key == on_card[0] || o->key == on_card[1] || o->key == on_card[2]) continue;
        if (!r || o->seq > r->seq) r = o;
    }
    if (r) memcpy(found, r->found, sizeof found);
    LOGI("tastes: diary %08lX, %s", (unsigned long)key, !r ? "nothing yet" : r->key == key ? "found" : "by its names");
}

static void keep(u32 key) {
    Record *r = record_of(key);
    if (!r) r = record_of(before);          /* (the diary written over is no more) */
    if (!r) {
        r = &file.r[0];
        for (int i = 1; i < RECORDS && r->key; i++) if (!file.r[i].key || file.r[i].seq < r->seq) r = &file.r[i];
    }
    r->key = key;
    r->names = names_key();
    r->seq = ++file.seq;
    memcpy(r->found, found, sizeof found);
    before = key;
    dirty = true;
    LOGI("tastes: kept with diary %08lX", (unsigned long)key);
}

/* once a frame: is the title on the screen, is the player in control */
void tastes_frame(int frame, bool title, bool control) {
    static bool fresh = true;
    if (!ready) return;
    if (title) {
        fresh = true;
        saving = -1;
        if (frame - loaded_at > 600) loaded = 0;
    }
    if (control && (fresh || loaded)) { start_with(loaded); fresh = false; loaded = 0; }
    if (saving < 0 || frame % 30) return;
    u32 key = diary_key(saving);
    if (key && key == last && key != before) keep(key);     /* written, and at rest */
    if (key != last) saving_at = frame;
    last = key;
    if (frame - saving_at > 3600) saving = -1;
}

/* ------------------------------------------------------------------ the file (the painter's thread) */
static void path_of(char *p, size_t n, const char *end) { snprintf(p, n, "%s/gostos.dat%s", g_cfg.save_dir, end); }

void tastes_load(void) {
    char p[sizeof g_cfg.save_dir + 24];
    for (int k = 0; k < 2; k++) {           /* (the new one, if it was cut short between the two names) */
        path_of(p, sizeof p, k ? ".tmp" : "");
        FILE *f = fopen(p, "rb");
        bool ok = f && fread(&file, 1, sizeof file, f) == sizeof file && file.magic == MAGIC;
        if (f) fclose(f);
        if (ok) break;
        memset(&file, 0, sizeof file);
    }
    file.magic = MAGIC;
    ready = true;
}

bool tastes_write(void) {                   /* false: could not */
    if (!dirty) return true;
    dirty = false;
    memcpy(&out, &file, sizeof out);
    char p[sizeof g_cfg.save_dir + 24], t[sizeof g_cfg.save_dir + 24];
    path_of(p, sizeof p, "");
    path_of(t, sizeof t, ".tmp");
    FILE *f = fopen(t, "wb");
    bool ok = f && fwrite(&out, 1, sizeof out, f) == sizeof out;
    if (f && fclose(f)) ok = false;
    if (!ok) return false;
    remove(p);
    return !rename(t, p);
}

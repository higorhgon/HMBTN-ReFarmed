/* Entry point: configuration, game data discovery (the HarvestMoonBTN.pak data pack, or a
 * .cue/.bin disc image as an alternative), boot (loads the game executable from the game data
 * and jumps into the recompiled code). */
#include "psx.h"
#include "gpu.h"
#include "spu.h"
#include "gte.h"
#include "workers.h"
#ifdef HMBTN_VULKAN
#include "vk/vk_renderer.h"
#include "crt_params.h"
#endif
#include <stdarg.h>
#include <time.h>
#include <ctype.h>
#include <sys/stat.h>
#ifdef __3DS__
#include <3ds.h>
#include <setjmp.h>
#include "gpuw.h"
#include "sndw.h"
jmp_buf g_3ds_restart_jb;
volatile int g_3ds_restart;
extern void c3d_reset_state(void);
#endif
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define mkdir_one(p) _mkdir(p)
#else
#include <unistd.h>
#include <dirent.h>
#include <strings.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#define mkdir_one(p) mkdir(p, 0755)
#endif

/* create a directory and any missing parents */
static void mkdir_p(const char *path) {
    char p[1200];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) {
        if ((*s == '/' || *s == '\\') && s[-1] != ':') {
            char c = *s;
            *s = 0;
            mkdir_one(p);
            *s = c;
        }
    }
    mkdir_one(p);
}

/* The per-user folder (made if missing), for what can't go into a read-only game folder: memory
 * cards, the log, screenshots. Windows: %APPDATA%\HarvestMoonBTN; else $XDG_DATA_HOME or
 * ~/.local/share/HarvestMoonBTN. */
void config_user_dir(char *out, size_t n) {
#ifdef __3DS__
    snprintf(out, n, "sdmc:/3ds/hmbtn");
    mkdir_p(out);
    return;
#elif defined(_WIN32)
    const char *base = getenv("APPDATA");
    snprintf(out, n, "%s/HarvestMoonBTN", base ? base : ".");
#else
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (xdg) snprintf(out, n, "%s/HarvestMoonBTN", xdg);
    else if (home) {
        char d[1100];
        snprintf(d, sizeof d, "%s/.local", home); mkdir_p(d);
        snprintf(d, sizeof d, "%s/.local/share", home); mkdir_p(d);
        snprintf(out, n, "%s/.local/share/HarvestMoonBTN", home);
    } else snprintf(out, n, "./HarvestMoonBTN");
#endif
    mkdir_p(out);
}

Config g_cfg;
int g_log_level = LOG_INFO;
volatile int g_quit;
static FILE *log_file;

int platform_init(void);
void platform_vulkan(void);
void platform_crt(int mode);
int platform_3d_scene(void);
void platform_shutdown(void);
void platform_error_box(const char *title, const char *msg);
bool platform_set_binding(const char *key, const char *val);
void platform_first_binding(int pad, int i, char *out, size_t n);

void log_msg(int level, const char *fmt, ...) {
    static const char *tag[] = { "ERROR", "WARN", "INFO", "DEBUG", "TRACE" };
    if (level > g_log_level) return;
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    const char *who = g_machine ? "B " : "";     /* the second machine (machine.c) */
    fprintf(stderr, "[%s] %s%s\n", tag[level], who, buf);
    if (log_file) { fprintf(log_file, "[%s] f%llu %s%s\n", tag[level], (unsigned long long)frame_count(), who, buf); fflush(log_file); }
}

void fatal(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_msg(LOG_ERR, "FATAL: %s", buf);
    memcard_flush();
    platform_error_box("Harvest Moon: Back to Nature", buf);
    exit(1);
}

/* ------------------------------------------------------------------ paths */
static char exe_dir[1024];

const char *exe_dir_path(void) { return exe_dir; }

static void find_exe_dir(const char *argv0) {
#ifdef __3DS__
    (void)argv0;
    snprintf(exe_dir, sizeof exe_dir, "sdmc:/3ds/hmbtn/");
    mkdir_p("sdmc:/3ds/hmbtn");
    return;
#elif defined(_WIN32)
    GetModuleFileNameA(NULL, exe_dir, sizeof exe_dir);
#elif defined(__APPLE__)
    uint32_t size = sizeof exe_dir;
    if (_NSGetExecutablePath(exe_dir, &size)) snprintf(exe_dir, sizeof exe_dir, "%s", argv0);
#else
    ssize_t n = readlink("/proc/self/exe", exe_dir, sizeof exe_dir - 1);
    if (n > 0) exe_dir[n] = 0; else snprintf(exe_dir, sizeof exe_dir, "%s", argv0);
#endif
    char *s1 = strrchr(exe_dir, '/'), *s2 = strrchr(exe_dir, '\\');
    char *s = s1 > s2 ? s1 : s2;
    if (s) s[1] = 0; else snprintf(exe_dir, sizeof exe_dir, "./");
}

static bool file_exists(const char *p) { struct stat st; return stat(p, &st) == 0 && !(st.st_mode & S_IFDIR); }


/* look for a .cue (preferred) or .bin in a directory */
static bool scan_dir_for_disc(const char *dir, char *out, size_t n) {
#ifdef _WIN32
    char pat[1200];
    WIN32_FIND_DATAA fd;
    const char *exts[2] = { ".cue", ".bin" };
    for (int k = 0; k < 2; k++) {
        snprintf(pat, sizeof pat, "%s*%s", dir, exts[k]);
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            snprintf(out, n, "%s%s", dir, fd.cFileName);
            FindClose(h);
            return true;
        }
    }
    return false;
#else
    const char *exts[2] = { ".cue", ".bin" };
    for (int k = 0; k < 2; k++) {
        DIR *d = opendir(dir[0] ? dir : ".");
        if (!d) return false;
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l > 4 && !strcasecmp(e->d_name + l - 4, exts[k])) {
                snprintf(out, n, "%s%s", dir, e->d_name);
                closedir(d);
                return true;
            }
        }
        closedir(d);
    }
    return false;
#endif
}

static bool locate_disc(void) {
    /* the game built from the translated disc (build.py --lang) needs that disc, which the build
     * leaves in disc-<lang>/: it comes first */
    if (g_game_lang) {
        char dir[1200];
        snprintf(dir, sizeof dir, "%sdisc-%s/", exe_dir, GAME_LANG_CODE);
        if (scan_dir_for_disc(dir, g_cfg.disc_path, sizeof g_cfg.disc_path)) return true;
        /* a translation that changes text only (build.py --lang id) has the USA code: without its
         * disc the game would run in English without a word, so say it like a missing disc */
        if (g_game_lang != 1)
            fatal("This game was built with its text in another language and needs that disc image\n"
                  "(the disc-%s folder the build made), which is missing.\n"
                  "Build again in the launcher to make it again, or to play in English.", GAME_LANG_CODE);
    }
    if (g_cfg.disc_path[0]) {
        if (file_exists(g_cfg.disc_path)) return true;
        LOGW("configured game data not found: %s - searching the default locations", g_cfg.disc_path);
        g_cfg.disc_path[0] = 0;
    }
    /* a data pack made from the player's disc (tools/makepak.py) */
    const char *pakdirs[] = { "", "data/", "../" };
    for (size_t i = 0; i < sizeof pakdirs / sizeof *pakdirs; i++) {
        char p[1400];
        snprintf(p, sizeof p, "%s%sHarvestMoonBTN.pak", exe_dir, pakdirs[i]);
        if (file_exists(p)) { snprintf(g_cfg.disc_path, sizeof g_cfg.disc_path, "%s", p); return true; }
    }
    /* otherwise the player's disc image ("../../disc/" = the repository's disc folder for
     * development builds in build/<config>/) */
    const char *subdirs[] = { "", "disc/", "Disc/", "../../disc/" };
    for (size_t i = 0; i < sizeof subdirs / sizeof *subdirs; i++) {
        char dir[1200];
        snprintf(dir, sizeof dir, "%s%s", exe_dir, subdirs[i]);
        char p[1400];
        snprintf(p, sizeof p, "%sHarvest Moon - Back to Nature.cue", dir);
        if (file_exists(p)) { snprintf(g_cfg.disc_path, sizeof g_cfg.disc_path, "%s", p); return true; }
        if (scan_dir_for_disc(dir, g_cfg.disc_path, sizeof g_cfg.disc_path)) return true;
    }
    return false;
}

/* ------------------------------------------------------------------ config */
static char ui_language[8] = "en";
const char *config_language(void) { return ui_language; }

/* [crt] hyllian_<name> / lottes_<name>: a CRT filter's setting (crt_params.h), kept in its range */
static int crt_option(const char *key, const char *val) {
    for (int s = 0; s < 2; s++) {
        size_t n = strlen(crt_shader_key[s]);
        if (strncmp(key, crt_shader_key[s], n)) continue;
        for (int i = 0; i < crt_param_count(s); i++) {
            const CrtParam *p = &crt_params[s][i];
            if (strcmp(key + n, p->name)) continue;
            float v = (float)atof(val);
            g_cfg.crt_param[s][i] = v < p->min ? p->min : v > p->max ? p->max : v;
            return 1;
        }
    }
    return 0;
}

static void trim(char *s) {
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    char *b = s;
    while (isspace((unsigned char)*b)) b++;
    if (b != s) memmove(s, b, strlen(b) + 1);
}

static void set_scaling(const char *val) {
    if (!strcmp(val, "sharp-bilinear")) g_cfg.scaling = SCALING_SHARP_BILINEAR;
    else if (!strcmp(val, "sharp")) g_cfg.scaling = SCALING_SHARP;
    else if (!strcmp(val, "smooth")) g_cfg.scaling = SCALING_SMOOTH;
    else LOGW("unknown scaling '%s' (sharp-bilinear, sharp or smooth)", val);
}

/* "off" / "0", "1" (= 16:9) or an aspect ratio W:H wider than 4:3 */
static void set_widescreen(const char *val) {
    int w = 0, h = 0;
    if (sscanf(val, "%d:%d", &w, &h) == 2 && w > 0 && h > 0 && w * 3 > h * 4) { g_cfg.ws_w = w; g_cfg.ws_h = h; }
    else if (!strcmp(val, "1")) { g_cfg.ws_w = 16; g_cfg.ws_h = 9; }
    else if (!strcmp(val, "0") || !strcmp(val, "off")) g_cfg.ws_w = g_cfg.ws_h = 0;
    else LOGW("unknown widescreen '%s' (off, 16:9, 16:10, 21:9, ...)", val);
}

/* buttonprompts: classic, ps, xbox or pc (texpack.c g_btnstyle) */
static int button_style(const char *val) {
    static const char *const names[] = { "classic", "ps", "xbox", "pc" };
    for (int i = 0; i < 4; i++)
        if (!strcmp(val, names[i]) || (val[0] == '0' + i && !val[1])) return i;
    LOGW("unknown buttonprompts '%s' (classic, ps, xbox or pc)", val);
    return 0;
}

static void set_option(const char *key, const char *val) {
    if (!strcmp(key, "disc")) snprintf(g_cfg.disc_path, sizeof g_cfg.disc_path, "%s", val);
    else if (!strcmp(key, "savedir")) snprintf(g_cfg.save_dir, sizeof g_cfg.save_dir, "%s", val);
    else if (!strcmp(key, "scale")) g_cfg.scale = atoi(val);
    else if (!strcmp(key, "upscale")) g_cfg.upscale = atoi(val);
    else if (!strcmp(key, "renderer")) g_cfg.renderer_vk = !strcmp(val, "vulkan");
    else if (!strcmp(key, "ssaa")) g_cfg.ssaa = atoi(val);
    else if (!strcmp(key, "drawthreads")) g_cfg.draw_threads = !strcmp(val, "auto") ? -1 : atoi(val);
    else if (!strcmp(key, "p2view_upscale")) g_cfg.p2view_upscale = atoi(val);
    else if (!strcmp(key, "pgxp")) g_cfg.pgxp = atoi(val);
    else if (!strcmp(key, "perspective")) g_cfg.perspective = atoi(val);
    else if (!strcmp(key, "sprite_depth")) {}   /* older ini files: always on now, with pgxp (--no-sprite-depth to compare) */
    else if (!strcmp(key, "crackfix")) g_cfg.crackfix = atoi(val);
    else if (!strcmp(key, "smoothshading")) g_cfg.smoothshading = atoi(val);
    else if (!strcmp(key, "depthtest")) g_cfg.depthtest = atoi(val);
    else if (!strcmp(key, "precisecull")) g_cfg.precisecull = atoi(val);
    else if (!strcmp(key, "interp")) g_cfg.interp = atoi(val);
    else if (!strcmp(key, "vsync")) g_cfg.vsync = atoi(val);
    else if (!strcmp(key, "crt")) g_cfg.crt = !strcmp(val, "crt") ? 2 : !strcmp(val, "scanlines") ? 1 : atoi(val) == 1 || atoi(val) == 2 ? atoi(val) : 0;
    else if (!strcmp(key, "texturepack")) g_cfg.texturepack = atoi(val);
    else if (!strcmp(key, "artfix")) g_cfg.artfix = atoi(val);
    else if (!strcmp(key, "dumptextures")) g_cfg.dumptextures = atoi(val);
    else if (!strcmp(key, "texturepack3d")) g_cfg.texturepack3d = atoi(val);
    else if (!strcmp(key, "dumptextures3d")) g_cfg.dumptextures3d = atoi(val);
    else if (!strcmp(key, "portraits")) g_cfg.portraits = atoi(val);
    else if (!strcmp(key, "hdimages")) g_cfg.hdimages = atoi(val);
    else if (!strcmp(key, "buttonprompts")) g_cfg.buttonprompts = button_style(val);
    else if (!strcmp(key, "smoothsprites")) g_cfg.smoothsprites = atoi(val);
    else if (!strcmp(key, "truecolor")) g_cfg.truecolor = atoi(val);
    else if (!strcmp(key, "widescreen")) set_widescreen(val);
    else if (!strcmp(key, "edgefill")) g_cfg.edgefill = atoi(val);
    else if (!strcmp(key, "mapext")) g_cfg.mapext = atoi(val);
    else if (!strcmp(key, "fullscreen")) g_cfg.fullscreen = atoi(val);
    else if (!strcmp(key, "fastcd")) g_cfg.fast_cd = atoi(val);
    else if (!strcmp(key, "record")) g_cfg.record = atoi(val);
    else if (!strcmp(key, "autoslot")) g_cfg.autoslot = atoi(val);
    else if (!strcmp(key, "fastcard")) g_cfg.fastcard = atoi(val);
    else if (!strcmp(key, "quickui")) g_cfg.quickui = atoi(val);
    else if (!strcmp(key, "fastload")) g_cfg.fastload = atoi(val);
    else if (!strcmp(key, "skipscenes")) g_cfg.skipscenes = atoi(val);
    else if (!strcmp(key, "textspeed")) g_cfg.textspeed = atoi(val);
    else if (!strcmp(key, "overclock")) g_cfg.overclock = atoi(val);
    else if (!strcmp(key, "emptybag")) g_cfg.emptybag = atoi(val);
    else if (!strcmp(key, "earlycabinet")) g_cfg.earlycabinet = atoi(val);
    else if (!strcmp(key, "cropwalk")) g_cfg.cropwalk = atoi(val);
    else if (!strcmp(key, "spritechair")) g_cfg.spritechair = atoi(val);
    else if (!strcmp(key, "shipreach")) g_cfg.shipreach = atoi(val);
    else if (!strcmp(key, "friendpage")) g_cfg.friendpage = atoi(val);
    else if (!strcmp(key, "birthdays")) g_cfg.birthdays = atoi(val);
    else if (!strcmp(key, "staminabar")) g_cfg.staminabar = atoi(val);
    else if (!strcmp(key, "bulkfood")) g_cfg.bulkfood = atoi(val);
    else if (!strcmp(key, "spritehire")) g_cfg.spritehire = atoi(val);
    else if (!strcmp(key, "spritespeed")) g_cfg.spritespeed = atoi(val);
    else if (!strcmp(key, "sturdygreenhouse")) g_cfg.sturdygreenhouse = atoi(val);
    else if (!strcmp(key, "biggreenhouse")) g_cfg.biggreenhouse = atoi(val);
    else if (!strcmp(key, "buildorder")) g_cfg.buildorder = atoi(val);
    else if (!strcmp(key, "runthrough")) g_cfg.runthrough = atoi(val);
    else if (!strcmp(key, "bellherd")) g_cfg.bellherd = atoi(val);
    else if (!strcmp(key, "doorreach")) g_cfg.doorreach = atoi(val);
    else if (!strcmp(key, "eggreach")) g_cfg.eggreach = atoi(val);
    else if (!strcmp(key, "bagstack")) g_cfg.bagstack = atoi(val);
    else if (!strcmp(key, "shipopen")) g_cfg.shipopen = atoi(val);
    else if (!strcmp(key, "pileamount")) g_cfg.pileamount = atoi(val);
    else if (!strcmp(key, "bigfridge")) g_cfg.bigfridge = atoi(val);
    else if (!strcmp(key, "jukebox")) jukebox_set(atoi(val));     /* the F7 overlay saves it */
    else if (!strcmp(key, "animalmarks")) g_cfg.animalmarks = atoi(val);
    else if (!strcmp(key, "mailmark")) g_cfg.mailmark = atoi(val);
    else if (!strcmp(key, "tvmark")) g_cfg.tvmark = atoi(val);
    else if (!strcmp(key, "nowilddog")) g_cfg.nowilddog = atoi(val);
    else if (!strcmp(key, "eggmarks")) g_cfg.eggmarks = atoi(val);
    else if (!strcmp(key, "outfitshop")) g_cfg.outfitshop = atoi(val);
    else if (!strcmp(key, "clock24")) g_cfg.clock24 = atoi(val);
    else if (!strcmp(key, "randomnames")) g_cfg.randomnames = atoi(val);
    else if (!strcmp(key, "split")) g_split = atoi(val) != 0;      /* the farmers in different places (machine.c) */
    else if (!strcmp(key, "cheat_money")) g_cfg.cheat_money = atoi(val);
    else if (!strcmp(key, "cheat_stamina")) g_cfg.cheat_stamina = atoi(val);
    else if (!strcmp(key, "cheat_clock")) g_cfg.cheat_clock = atoi(val);
    else if (!strcmp(key, "cheat_bag")) g_cfg.cheat_bag = atoi(val);
    else if (!strcmp(key, "cheat_items")) g_cfg.cheat_items = atoi(val);
    else if (!strcmp(key, "cheat_tools")) g_cfg.cheat_tools = atoi(val);
    else if (!strcmp(key, "smooth")) { if (atoi(val)) g_cfg.scaling = SCALING_SMOOTH; }   /* older ini files */
    else if (!strcmp(key, "scaling")) set_scaling(val);
    else if (!strcmp(key, "aspect43")) g_cfg.aspect_4_3 = atoi(val);
    else if (!strcmp(key, "fastforward")) g_cfg.allow_fast_forward = atoi(val);
    else if (!strcmp(key, "loglevel")) g_log_level = atoi(val);
    else if (!strncmp(key, "coop_", 5)) {}   /* the launcher's co-op page: it passes them as --host / --join */
    else if (crt_option(key, val)) {}
    else if (!strcmp(key, "crt_smooth")) g_cfg.crt_smooth = atoi(val) != 0;
    else if (!strcmp(key, "language")) snprintf(ui_language, sizeof ui_language, "%s", val);   /* the launcher's (and the overlay's) */
    else if (!strcmp(key, "game_pt")) {}     /* the launcher's: the language its Build page makes */
    else if (!platform_set_binding(key, val)) LOGW("unknown config option '%s'", key);
}

static void load_ini(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (!line[0] || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        trim(k);
        trim(v);
        set_option(k, v);
    }
    fclose(f);
}

/* the cheats, changed while the game runs (the launcher opened by F5 saves the ini at each change):
 * 1 = the ini changed since last asked, with v = the cheat_ keys below */
static char ini_path[1200];
static time_t ini_time;

static time_t ini_changed(void) {
    struct stat st;
    return stat(ini_path, &st) == 0 ? st.st_mtime : 0;
}

/* Sets one option in hmbtn.ini, keeping everything else as it is (as the launcher's set_ini): its
 * line, else a new one at the top of its [section] (made at the end if missing). 0: not written */
int config_save(const char *section, const char *key, const char *value) {
    static char text[1 << 18];
    size_t len = 0, kl = strlen(key);
    FILE *f = fopen(ini_path, "r");
    if (f) {
        len = fread(text, 1, sizeof text - 1, f);
        fclose(f);
        if (len == sizeof text - 1) return 0;   /* not all of it */
    }
    text[len] = 0;
    char line[1200], head[80];
    snprintf(line, sizeof line, "%s = %s\n", key, value);
    snprintf(head, sizeof head, "[%s]", section);
    char *at = NULL, *end = NULL, *sec = NULL;
    for (char *l = text; *l; l = end) {
        end = strchr(l, '\n');
        end = end ? end + 1 : l + strlen(l);
        char *b = l;
        while (*b == ' ' || *b == '\t') b++;
        if (!strncmp(b, key, kl) && (b[kl] == ' ' || b[kl] == '\t' || b[kl] == '=')) { at = l; break; }
        if (!sec && !strncmp(b, head, strlen(head))) sec = end;
    }
    /* written beside it and put in its place: an end in the middle (the 3DS's close, a power cut)
     * leaves the old file whole */
    char tmp[sizeof ini_path + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", ini_path);
    if (!(f = fopen(tmp, "w"))) return 0;
    if (at) {                       /* the key's line, replaced */
        fwrite(text, 1, (size_t)(at - text), f);
        fputs(line, f);
        fputs(end, f);
    } else if (sec) {               /* a new line at the top of its section */
        fwrite(text, 1, (size_t)(sec - text), f);
        fputs(line, f);
        fputs(sec, f);
    } else {
        fputs(text, f);
        fprintf(f, "%s\n%s\n%s", len && text[len - 1] != '\n' ? "\n" : "", head, line);
    }
    if (fclose(f)) { remove(tmp); return 0; }
    remove(ini_path);               /* (rename over a file fails on some systems, the SD card's included) */
    if (rename(tmp, ini_path)) return 0;
    ini_time = ini_changed();       /* (not a change for config_cheats) */
    return 1;
}

int config_cheats(int v[CHEATS]) {
    time_t t = ini_changed();
    if (!t || t == ini_time) return 0;
    ini_time = t;
    FILE *f = fopen(ini_path, "r");
    if (!f) return 0;
    char line[1200];
    memset(v, 0, CHEATS * sizeof *v);
    while (fgets(line, sizeof line, f)) {
        trim(line);
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        trim(line);
        static const char *const keys[CHEATS] = { "cheat_money", "cheat_stamina", "cheat_clock", "cheat_bag",
                                                  "cheat_items", "cheat_tools" };
        for (int k = 0; k < CHEATS; k++) if (!strcmp(line, keys[k])) v[k] = atoi(eq + 1);
    }
    fclose(f);
    return 1;
}

/* F5: the launcher on its Cheats page, over the game (the exe, or launcher.pyw with Python) */
void open_cheats_window(void) {
#ifdef _WIN32
    char cmd[2400], exe[1100];
    snprintf(exe, sizeof exe, "%sHarvestMoonBTN-Launcher.exe", exe_dir);
    if (GetFileAttributesA(exe) != INVALID_FILE_ATTRIBUTES)
        snprintf(cmd, sizeof cmd, "\"%s\" --page cheats --live", exe);
    else
        snprintf(cmd, sizeof cmd, "pythonw \"%slauncher.pyw\" --page cheats --live", exe_dir);
    /* the game may have been started by the launcher (a PyInstaller one-file exe), whose variables it
     * inherited: a new launcher took them for its own and looked for the old one's files, gone ("Failed
     * to load Python DLL"). A fresh start for it */
    static const char *const pyi[] = { "_MEIPASS2", "_PYI_ARCHIVE_FILE", "_PYI_APPLICATION_HOME_DIR",
                                       "_PYI_PARENT_PROCESS_LEVEL", "_PYI_SPLASH_IPC" };
    for (size_t i = 0; i < sizeof pyi / sizeof *pyi; i++) SetEnvironmentVariableA(pyi[i], NULL);
    SetEnvironmentVariableA("PYINSTALLER_RESET_ENVIRONMENT", "1");
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, exe_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        LOGW("cannot open the launcher (%s)", cmd);
    }
#endif
}

static void usage(void) {
    printf("Harvest Moon: Back to Nature - native port\n"
           "usage: hmbtn [options] [HarvestMoonBTN.pak|disc.cue|disc.bin]\n"
           "  --fullscreen          start in fullscreen (F11 toggles)\n"
           "  --no-vsync            don't wait for the screen's refresh (vsync is on by default)\n"
           "  --scale N             initial window scale (default 3)\n"
           "  --upscale N           internal resolution 1..4, 1..8 with Vulkan (default 1 = 320x240)\n"
           "  --drawthreads N       threads drawing the upscaled 3D, 0..4 (default: by processor)\n"
           "  --renderer R          cpu (default) or vulkan (experiment: parallel-psx draws the picture)\n"
           "  --ssaa                smooth 3D edges: Vulkan draws at twice the upscale (2..4) and shrinks it\n"
           "  --pgxp                precise 3D vertex positions, less wobble (needs --upscale 2+)\n"
           "  --perspective         perspective-correct textures (needs --pgxp)\n"
           "  --no-sprite-depth     2D objects keep one size (they scale with depth by default, with --pgxp)\n"
           "  --crackfix            close the cracks between models (about 1 ms a frame slower)\n"
           "  --no-smoothshading    the game's own shading steps between 3D polygons (smoothed by default, with --pgxp)\n"
           "  --no-truecolor        shading in the console's 15-bit colour (in steps), not smooth\n"
           "  --widescreen W:H      wider 3D view, e.g. 16:9 (2D objects keep their shape with --upscale 2+)\n"
           "  --no-edgefill         widescreen: leave the ground ending at the edge of the area (black past it)\n"
           "  --no-mapext           widescreen: don't draw an extension of the area (textures/maps/<id>.hmx, else the one the game makes of the area itself)\n"
           "  --interp              in-between pictures: camera and 3D scenery at 60 fps (needs --pgxp)\n"
           "  --texturepack         draw 2D sprites with the images in textures/ (needs --upscale 2+)\n"
           "  --no-artfix           leave the palettes the original game ships broken as they are\n"
           "  --portraits           redrawn dialogue portraits from textures/portraits/ (needs --upscale 2+)\n"
           "  --no-hdimages         pack images (portraits) at the picture's resolution, not the window's\n"
           "  --buttonprompts S     the PS button glyphs in texts as: classic, ps, xbox or pc (needs --upscale 2+)\n"
           "  --no-smoothsprites    pack images drawn with their pixels as they are (nearest), not filtered\n"
           "  --dumptextures        write the 2D sprites' textures to textures/dump/ (needs --upscale 2+)\n"
           "  --texturepack3d       draw 3D models, floors and walls with the images in textures/3d/ (needs --pgxp)\n"
           "  --dumptextures3d      write the 3D polygons' textures to textures/dump/3d/ (needs --pgxp)\n"
           "  --savedir DIR         memory card directory\n"
           "  --fastcd              faster disc loading (music streaming unaffected)\n"
           "  --no-autoslot         ask for the MEMORY CARD slot when saving/loading\n"
           "  --card N              start with memory card N (1-4) in slot 1 (F1-F4 switch)\n"
           "  --scaling MODE        sharp-bilinear (default), sharp or smooth\n"
           "  --log N               log level 0..4\n"
           "  --host [PORT]         online co-op: wait for a friend (default port 7845)\n"
           "  --join ADDRESS[:PORT] online co-op: play on a friend's game\n"
           "  --netdelay N          online co-op: input delay in frames (the host's counts, default 3)\n"
           "  --verify-data         check the game data pack against its checksums and exit\n"
           "testing options:\n"
           "  --headless --frames N --unthrottled --shots N --shotstart F --shotdir DIR --input SCRIPT|@FILE\n"
           "  --record FILE (pad input, replays with --input @FILE) --trace\n"
           "  --loadstate N         start from the save state states/slotN.state\n");
}

/* ------------------------------------------------------------------ boot */
static void load_exe(void) {
    uint32_t lba, size;
    if (!iso_find_file("SYSTEM.CNF", &lba, &size)) fatal("SYSTEM.CNF not found on disc");
    uint8_t raw[2352];
    cdrom_read_sector_raw(lba, raw);
    char cnf[2049];
    memcpy(cnf, raw + 24, 2048);
    cnf[size < 2048 ? size : 2048] = 0;
    char *boot = strstr(cnf, "BOOT");
    if (!boot) fatal("SYSTEM.CNF has no BOOT line");
    char *p = strchr(boot, ':');
    if (!p) fatal("bad BOOT line");
    p++;
    while (*p == '\\' || *p == '/') p++;
    char path[128];
    int n = 0;
    while (*p && *p != '\r' && *p != '\n' && *p != ' ' && n < 127) path[n++] = *p++;
    path[n] = 0;
    if (!iso_find_file(path, &lba, &size)) fatal("boot file %s not found", path);
    LOGI("boot executable: %s (%u bytes)", path, size);
    uint8_t *exe = malloc(size + 2048);
    for (uint32_t i = 0; i * 2048 < size; i++) {
        cdrom_read_sector_raw(lba + i, raw);
        memcpy(exe + i * 2048, raw + 24, 2048);
    }
    if (memcmp(exe, "PS-X EXE", 8)) fatal("boot file is not a PS-X EXE");
    uint32_t pc, gp, taddr, tsize, saddr, ssize;
    memcpy(&pc, exe + 0x10, 4);
    memcpy(&gp, exe + 0x14, 4);
    memcpy(&taddr, exe + 0x18, 4);
    memcpy(&tsize, exe + 0x1C, 4);
    memcpy(&saddr, exe + 0x30, 4);
    memcpy(&ssize, exe + 0x34, 4);
    if (tsize > size - 0x800) tsize = size - 0x800;
    memcpy(ram_ptr(taddr), exe + 0x800, tsize);
    free(exe);

    /* verify this disc matches the recompiled executable */
    const ModuleDesc *m = &g_modules[0];
    int bad = 0;
    for (int i = 0; i < m->nfuncs; i++)
        if (ram_r32(m->funcs[i].addr) != m->funcs[i].w0 || ram_r32(m->funcs[i].addr + 4) != m->funcs[i].w1) bad++;
    if (bad && GAME_PT)
        fatal("This game was built from the Portuguese translation and needs its disc image\n"
              "(the disc-pt folder the build made). %d of %d code checks failed.\n"
              "Build again in the launcher to play in English or to make that image again.", bad, m->nfuncs);
    if (bad) fatal("This disc image does not match Harvest Moon: Back to Nature (USA, SLUS-01115).\n"
                   "%d of %d code checks failed.", bad, m->nfuncs);

    g_cpu.r[28] = gp;
    uint32_t sp = saddr ? saddr + ssize : 0x801FFF00u;
    g_cpu.r[29] = sp;
    g_cpu.r[30] = sp;
    g_cpu.r[31] = 0x80000080u;
    LOGI("entry %08X gp %08X sp %08X (%s)", pc, gp, sp, g_game_lang_tag);
    call_addr(&g_cpu, pc);
    LOGW("game returned from main()");
}

int main(int argc, char **argv) {
    int verify_data = 0;
    int card_bank = 0;   /* 1-4 from --card, 0 = the one last used */
    find_exe_dir(argv[0]);
    g_cfg.scale = 3;
    g_cfg.aspect_4_3 = 1;
    g_cfg.vsync = 1;
    g_cfg.allow_fast_forward = 1;
    g_cfg.autoslot = 1;
    g_cfg.artfix = 1;
    g_cfg.fastcard = 1;
    g_cfg.draw_threads = -1;
    g_cfg.precisecull = -1;
    g_cfg.dualshock = 2;
    g_cfg.sprite_depth = 1;
    g_cfg.quickui = 1;
    g_cfg.hdimages = 1;
    g_cfg.smoothsprites = 1;
    g_cfg.truecolor = 1;
    g_cfg.fastload = 1;
    g_cfg.skipscenes = 1;
    g_cfg.textspeed = 3;
    g_cfg.overclock = 200;
    g_cfg.emptybag = 1;
    g_cfg.spritechair = 1;
    g_cfg.spritespeed = 3;
    g_cfg.shipreach = 1;
    g_cfg.shipfree = 1;
    g_cfg.edgefill = 1;
    g_cfg.mapext = 1;
    g_cfg.depthtest = 1;
    g_cfg.smoothshading = 1;
#ifdef __3DS__
    g_cfg.renderer_vk = 1;
    g_cfg.upscale = 2;
    g_cfg.pgxp = 1;
    g_cfg.perspective = 1;
    g_cfg.interp = 1;
    g_cfg.ws_w = 5;
    g_cfg.ws_h = 3;
    g_cfg.portraits = 1;
    g_cfg.fast_cd = 1;
    /* 200% on every 3DS (PERF2, runtime/3ds/pesquisa/PERF2.md): the game's own work in a frame
     * is charged in emulated cycles, and in heavy scenes (near the river, ~480 draws) it passes
     * one VBlank's budget below 200% -- the frame then takes 3 VBlank (the world at 20 fps) and
     * the interpolation turns off. The Old 3DS gets it too: that cliff is worse than running a
     * heavy scene a little slow in real time at the game's 30 fps. */
    g_cfg.overclock = 200;
    g_cfg.smoothshading = 0;
    g_cfg.depthtest = 0;
    g_cfg.crackfix = 0;
    g_cfg.mapext = 0;
#endif
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < CRT_PARAMS; i++) g_cfg.crt_param[s][i] = crt_params[s][i].def;
    g_cfg.crt_smooth = 1;
    char ini[1200];
    snprintf(ini, sizeof ini, "%shmbtn.ini", exe_dir);
    load_ini(ini);
    snprintf(ini_path, sizeof ini_path, "%s", ini);
    ini_time = ini_changed();           /* what is in it now is in use */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *nx = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(); return 0; }
        else if (!strcmp(a, "--fullscreen")) g_cfg.fullscreen = 1;
        else if (!strcmp(a, "--mirror")) g_mirror = 1;
        else if (!strcmp(a, "--split")) g_split = 1;
        else if (!strcmp(a, "--mirror-park") && nx[0]) { g_mirror = 1; g_mirror_park = atoi(nx); i++; }
        else if (!strcmp(a, "--mirror-resume") && nx[0]) { g_mirror_resume = atoi(nx); i++; }
        else if (!strcmp(a, "--scale")) { g_cfg.scale = atoi(nx); i++; }
        else if (!strcmp(a, "--upscale")) { g_cfg.upscale = atoi(nx); i++; }
        else if (!strcmp(a, "--renderer")) { g_cfg.renderer_vk = !strcmp(nx, "vulkan"); i++; }
        else if (!strcmp(a, "--ssaa")) g_cfg.ssaa = 1;
        else if (!strcmp(a, "--no-ssaa")) g_cfg.ssaa = 0;
        else if (!strcmp(a, "--drawthreads")) { g_cfg.draw_threads = atoi(nx); i++; }
        else if (!strcmp(a, "--pgxp")) g_cfg.pgxp = 1;
        else if (!strcmp(a, "--perspective")) g_cfg.perspective = 1;
        else if (!strcmp(a, "--sprite-depth")) g_cfg.sprite_depth = 1;
        else if (!strcmp(a, "--no-sprite-depth")) g_cfg.sprite_depth = 0;
        else if (!strcmp(a, "--crackfix")) g_cfg.crackfix = 1;
        else if (!strcmp(a, "--no-crackfix")) g_cfg.crackfix = 0;
        else if (!strcmp(a, "--smoothshading")) g_cfg.smoothshading = 1;
        else if (!strcmp(a, "--no-smoothshading")) g_cfg.smoothshading = 0;
        else if (!strcmp(a, "--interp")) g_cfg.interp = 1;
        else if (!strcmp(a, "--no-interp")) g_cfg.interp = 0;
        else if (!strcmp(a, "--vsync")) g_cfg.vsync = 1;
        else if (!strcmp(a, "--no-vsync")) g_cfg.vsync = 0;
        else if (!strcmp(a, "--texturepack")) g_cfg.texturepack = 1;
        else if (!strcmp(a, "--no-texturepack")) g_cfg.texturepack = 0;
        else if (!strcmp(a, "--artfix")) g_cfg.artfix = 1;
        else if (!strcmp(a, "--no-artfix")) g_cfg.artfix = 0;
        else if (!strcmp(a, "--edgefill")) g_cfg.edgefill = 1;
        else if (!strcmp(a, "--no-edgefill")) g_cfg.edgefill = 0;
        else if (!strcmp(a, "--mapext")) g_cfg.mapext = 1;
        else if (!strcmp(a, "--no-mapext")) g_cfg.mapext = 0;
        else if (!strcmp(a, "--portraits")) g_cfg.portraits = 1;
        else if (!strcmp(a, "--no-portraits")) g_cfg.portraits = 0;
        else if (!strcmp(a, "--hdimages")) g_cfg.hdimages = 1;
        else if (!strcmp(a, "--buttonprompts")) { g_cfg.buttonprompts = button_style(nx); i++; }
        else if (!strcmp(a, "--no-hdimages")) g_cfg.hdimages = 0;
        else if (!strcmp(a, "--smoothsprites")) g_cfg.smoothsprites = 1;
        else if (!strcmp(a, "--no-smoothsprites")) g_cfg.smoothsprites = 0;
        else if (!strcmp(a, "--truecolor")) g_cfg.truecolor = 1;
        else if (!strcmp(a, "--no-truecolor")) g_cfg.truecolor = 0;
        else if (!strcmp(a, "--dumptextures")) g_cfg.dumptextures = 1;
        else if (!strcmp(a, "--texturepack3d")) g_cfg.texturepack3d = 1;
        else if (!strcmp(a, "--no-texturepack3d")) g_cfg.texturepack3d = 0;
        else if (!strcmp(a, "--dumptextures3d")) g_cfg.dumptextures3d = 1;
        else if (!strcmp(a, "--widescreen")) { set_widescreen(nx); i++; }
        else if (!strcmp(a, "--savedir")) { snprintf(g_cfg.save_dir, sizeof g_cfg.save_dir, "%s", nx); i++; }
        else if (!strcmp(a, "--fastcd")) g_cfg.fast_cd = 1;
        else if (!strcmp(a, "--no-autoslot")) g_cfg.autoslot = 0;
        else if (!strcmp(a, "--card")) { card_bank = atoi(nx); i++; }
        else if (!strcmp(a, "--overclock")) { g_cfg.overclock = atoi(nx); i++; }
        else if (!strcmp(a, "--smooth")) g_cfg.scaling = SCALING_SMOOTH;
        else if (!strcmp(a, "--scaling")) { set_scaling(nx); i++; }
        else if (!strcmp(a, "--log")) { g_log_level = atoi(nx); i++; }
        else if (!strcmp(a, "--host")) { if (isdigit((unsigned char)nx[0])) { netplay_host(atoi(nx)); i++; } else netplay_host(0); }
        else if (!strcmp(a, "--join")) { netplay_join(nx); i++; }
        else if (!strcmp(a, "--netdelay")) { netplay_set_delay(atoi(nx)); i++; }
        else if (!strcmp(a, "--p2")) g_p2_enabled = 1;
        else if (!strcmp(a, "--p2demo")) g_p2_enabled = g_p2_demo = 1;
        else if (!strcmp(a, "--p2view")) { g_view2 = atoi(nx); i++; }
        else if (!strcmp(a, "--p2view-upscale")) { g_cfg.p2view_upscale = atoi(nx); i++; }
        else if (!strcmp(a, "--headless")) g_cfg.headless = 1;
        else if (!strcmp(a, "--verify-data")) { verify_data = 1; g_cfg.headless = 1; }
        else if (!strcmp(a, "--frames")) { g_cfg.max_frames = atoi(nx); i++; }
        else if (!strcmp(a, "--savestate-test")) { sscanf(nx, "%d:%d", &g_cfg.state_test_at, &g_cfg.state_test_frames); i++; }
        else if (!strcmp(a, "--loadstate")) { g_cfg.load_state = atoi(nx); i++; }
        else if (!strcmp(a, "--unthrottled")) g_cfg.unthrottled = 1;
        else if (!strcmp(a, "--shots")) { g_cfg.screenshot_every = atoi(nx); i++; }
        else if (!strcmp(a, "--shotstart")) { g_cfg.screenshot_start = atoi(nx); i++; }
        else if (!strcmp(a, "--shotdir")) { snprintf(g_cfg.screenshot_dir, sizeof g_cfg.screenshot_dir, "%s", nx); i++; }
        else if (!strcmp(a, "--input")) { snprintf(g_cfg.input_script, sizeof g_cfg.input_script, "%s", nx); i++; }
        else if (!strcmp(a, "--record")) { snprintf(g_cfg.record_path, sizeof g_cfg.record_path, "%s", nx); i++; }
        else if (!strcmp(a, "--dumpram")) {
            for (int k = 0; k < 8; k++) if (!g_cfg.dump_frame[k]) { g_cfg.dump_frame[k] = atoi(nx); break; }
            i++;
        }
        else if (!strcmp(a, "--calltest")) {
            for (int k = 0; k < 4; k++) if (!g_cfg.call_frame[k]) {
                sscanf(nx, "%d:%x:%x", &g_cfg.call_frame[k], &g_cfg.call_addr[k], &g_cfg.call_a0[k]);
                break;
            }
            i++;
        }
        else if (!strcmp(a, "--poke")) {
            for (int k = 0; k < 8; k++) if (!g_cfg.poke_frame[k]) {
                sscanf(nx, "%d:%x:%x", &g_cfg.poke_frame[k], &g_cfg.poke_addr[k], &g_cfg.poke_val[k]);
                break;
            }
            i++;
        }
        else if (!strcmp(a, "--fuzz")) { g_cfg.fuzz_seed = atoi(nx); i++; }
        else if (!strcmp(a, "--fuzzstart")) { g_cfg.fuzz_start = atoi(nx); i++; }
        else if (!strcmp(a, "--wav")) { snprintf(g_cfg.wav_path, sizeof g_cfg.wav_path, "%s", nx); i++; }
        else if (!strcmp(a, "--trace")) g_trace_calls = 1;
        else if (!strcmp(a, "--tracecalls")) g_trace_calls = 2;
        else if (!strcmp(a, "--logfile")) { log_file = fopen(nx, "w"); i++; }
        else if (a[0] != '-') snprintf(g_cfg.disc_path, sizeof g_cfg.disc_path, "%s", a);
        else { usage(); return 1; }
    }
    if (g_cfg.upscale < 1) g_cfg.upscale = 1;
    if (g_cfg.upscale > (g_cfg.renderer_vk ? 8 : 4)) g_cfg.upscale = g_cfg.renderer_vk ? 8 : 4;   /* Vulkan: up to 8 */
    if (!g_cfg.save_dir[0]) snprintf(g_cfg.save_dir, sizeof g_cfg.save_dir, "%ssaves", exe_dir);
    if (!log_file && !g_cfg.headless) {
        char lp[1200];
        snprintf(lp, sizeof lp, "%sHarvestMoonBTN.log", exe_dir);
        if (!(log_file = fopen(lp, "w"))) {     /* the game folder read-only: the per-user folder */
            char d[1100];
            config_user_dir(d, sizeof d);
            snprintf(lp, sizeof lp, "%s/HarvestMoonBTN.log", d);
            log_file = fopen(lp, "w");
        }
    }
    if (!g_cfg.screenshot_dir[0]) snprintf(g_cfg.screenshot_dir, sizeof g_cfg.screenshot_dir, "%sscreenshots", exe_dir);
    if (netplay_role() == 2) { g_cfg.record = 0; g_cfg.record_path[0] = 0; }   /* the host's session is the one */
    if (g_cfg.record && !g_cfg.record_path[0] && !g_cfg.headless) {   /* recordings/session_<date>_<time>.txt */
        char d[1100];
        time_t now = time(NULL);
        struct tm *t = localtime(&now);
        snprintf(d, sizeof d, "%srecordings", exe_dir);
        mkdir_p(d);
        snprintf(g_cfg.record_path, sizeof g_cfg.record_path, "%s/session_%04d%02d%02d_%02d%02d%02d.txt", d,
                 t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
    }

    if (g_view2 < 0 && netplay_role() != 2) g_view2 = g_p2_enabled && !netplay_role();   /* a window for farmer 2 */
    if (g_cfg.precisecull < 0) g_cfg.precisecull = g_cfg.pgxp && g_cfg.upscale > 1;   /* a replay / the host may change it */
    if (platform_init() != 0) return 1;

    if (!locate_disc())
        fatal("Game data not found.\n\nThis port needs your own copy of Harvest Moon: Back to Nature (USA).\n"
              "Put your disc image (.cue + .bin) into the \"disc\" folder next to the executable,\n"
              "set \"disc =\" in hmbtn.ini, or pass the path on the command line.\n"
              "(A HarvestMoonBTN.pak data pack made from your disc also works.)");
    if (!cdrom_open_image(g_cfg.disc_path)) fatal("Cannot open game data:\n%s", g_cfg.disc_path);
    if (verify_data) {
        cdpak_verify_all();
        printf("game data OK: %s\n", g_cfg.disc_path);
        return 0;
    }

    mkdir_p(g_cfg.save_dir);
    {
        /* fall back to a per-user folder when the game directory is not writable */
        char probe[1200];
        snprintf(probe, sizeof probe, "%s/.write_test", g_cfg.save_dir);
        FILE *t = fopen(probe, "wb");
        if (t) { fclose(t); remove(probe); }
        else {
            config_user_dir(g_cfg.save_dir, sizeof g_cfg.save_dir);
            LOGW("game folder is read-only; saving memory cards to %s", g_cfg.save_dir);
        }
    }
    if (netplay_role() == 2) {          /* co-op guest: plays on copies of the host's cards */
        char netdir[1200];
        snprintf(netdir, sizeof netdir, "%s/netplay", g_cfg.save_dir);
        mkdir_p(netdir);
        if (!netplay_start(&card_bank, netdir)) {
            if (!g_quit) fatal("%s", netplay_status(NULL));
            return 0;
        }
        if (g_view2 < 0) g_view2 = g_p2_enabled ? 2 : 0;   /* two farmers: the guest's window follows farmer 2 */
    }
    memcard_open_banks(card_bank);
    if (netplay_role() == 1) {          /* co-op host: sends its cards once the friend is in */
        int b = memcard_bank();
        if (!netplay_start(&b, NULL)) {
            if (!g_quit) fatal("%s", netplay_status(NULL));
            return 0;
        }
    }
    if (g_cfg.overclock < 100) g_cfg.overclock = 100;
    if (g_cfg.overclock > 400) g_cfg.overclock = 400;
#ifdef __3DS__
    /* PERF2: the floor on the 3DS is 200%, not 100%: an hmbtn.ini left by an older build (the
     * bottom screen's overclock option used to save 100% with one tap) must not put the emulated
     * CPU back below the budget heavy scenes need to fit one VBlank (see the default above). */
    if (g_cfg.overclock < 200) g_cfg.overclock = 200;
#endif
    g_cycle_scale = 256u * 100u / (uint32_t)g_cfg.overclock;
    if (g_cfg.overclock != 100) LOGI("CPU overclock %d%%", g_cfg.overclock);
    LOGI("build %08x (online co-op connects only to the same)", netplay_build_id());
    char card1[1200];
    memcard_bank_file(card1, sizeof card1);
    if (g_cfg.record_path[0]) {         /* the replay starts from the same memory card (the one in slot 1): <recording>_card1.mcd */
        char copy[1200];
        size_t k = strlen(g_cfg.record_path);
        FILE *in = fopen(card1, "rb"), *out;
        snprintf(copy, sizeof copy, "%.*s_card1.mcd", (int)(k > 4 && !strcmp(g_cfg.record_path + k - 4, ".txt") ? k - 4 : k), g_cfg.record_path);
        if (in && (out = fopen(copy, "wb")) != NULL) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0)
                fwrite(buf, 1, n, out);
            fclose(out);
        }
        if (in) fclose(in);
        LOGI("recording the session to %s", g_cfg.record_path);
    }

    mem_reset();
    gte_reset();
    gte_set_precise_cull(g_cfg.precisecull);
    gpu_init();
    g_truecolor = g_cfg.truecolor;  /* before the renderers and the upscaled copy */
    int vk = 0;
#ifdef HMBTN_VULKAN
    /* experiment: parallel-psx draws the picture at the upscale (runtime/vk); the GPU (gpu.c) keeps
     * the native VRAM, and the upscaled copy's features are drawn by Vulkan */
    if (g_cfg.renderer_vk && !(vk = vkr_init(g_cfg.upscale, g_cfg.ssaa))) {
        LOGW("renderer vulkan: not available, using the CPU renderer");
        if (g_cfg.upscale > 4) g_cfg.upscale = 4;
    }
    if (vk)
        platform_vulkan();          /* the windows show its pictures from the GPU */
#endif
    platform_crt(g_cfg.crt);
    g_pgxp_cracks = g_cfg.pgxp && g_cfg.crackfix;   /* before: the upscaled copy gets what it needs */
    g_smooth_shading = g_cfg.pgxp && g_cfg.smoothshading;
    {   /* the depth test: 0.2% (HMBTN_DEPTHTEST: another margin, for testing) */
        const char *e = getenv("HMBTN_DEPTHTEST");
        g_depth_margin = !g_cfg.pgxp ? 0.0 : e ? atof(e) : g_cfg.depthtest ? 0.002 : 0.0;
    }
    gpu_set_upscale(vk ? 1 : g_cfg.upscale);
    if (gpu_upscale() != g_cfg.upscale && !vk) LOGW("upscale %d: not enough memory, using 1", g_cfg.upscale);
    if (gpu_upscale() > 1) {
        /* by processor: one thread per logical processor but the game's, up to 4 */
        int n = g_cfg.draw_threads >= 0 ? g_cfg.draw_threads : wk_cpu_count() - 1;
        gpu_set_threads(n);
        if (gpu_threads()) LOGI("upscaled 3D drawn by %d threads", gpu_threads());
    }
    g_pgxp = g_cfg.pgxp && (gpu_upscale() > 1 || (vk && g_cfg.upscale > 1));
    g_pgxp_persp = g_pgxp && g_cfg.perspective;
    g_sprite_depth = g_pgxp && g_cfg.sprite_depth;
    if (g_cfg.pgxp && !g_pgxp) LOGW("pgxp has no effect without upscale 2 or more");
    if (g_cfg.ws_w) {
        /* the game's projection is made for a 4:3 TV: squeeze x by (4/3) / (W/H) */
        int num = 4 * g_cfg.ws_h, den = 3 * g_cfg.ws_w;
        gte_set_widescreen(num, den);
        if (gpu_upscale() > 1 || (vk && g_cfg.upscale > 1)) g_sprite_ws = (float)num / (float)den;
        else LOGW("widescreen: 2D objects and people look wider without upscale 2 or more");
        g_scene_3d = platform_3d_scene;
        LOGI("widescreen %d:%d", g_cfg.ws_w, g_cfg.ws_h);
    }
    g_artfix = g_cfg.artfix;
    if ((g_cfg.texturepack || g_cfg.portraits || g_cfg.dumptextures) && gpu_upscale() < 2 && !(vk && g_cfg.upscale > 1))
        LOGW("texture packs need upscale 2 or more");
    else if (g_cfg.texturepack || g_cfg.portraits || g_cfg.dumptextures) {
        char dir[1200];
        int n = 0;
        snprintf(dir, sizeof dir, "%stextures", exe_dir);
        if (g_cfg.texturepack) LOGI("texture pack: %d images in %s", (n = texpack_load(dir)), dir);
        if (g_cfg.portraits) {
            /* the redrawn portraits are a pack of their own, so they can be switched on and off alone;
             * texpack_load keeps the images it already has and returns the total */
            snprintf(dir, sizeof dir, "%stextures/portraits", exe_dir);
            LOGI("portraits: %d images in %s", texpack_load(dir) - n, dir);
        }
        g_hd_images = g_cfg.hdimages && g_texpack;
        g_smooth_sprites = g_cfg.smoothsprites;
        if (g_cfg.dumptextures) {
            snprintf(dir, sizeof dir, "%stextures/dump", exe_dir);
            texpack_dump_to(dir);
            LOGI("dumping textures to %s", dir);
        }
    }
    if (g_cfg.buttonprompts && gpu_upscale() < 2 && !(vk && g_cfg.upscale > 1))
        LOGW("button prompts need upscale 2 or more");
    else if (g_cfg.buttonprompts) {
        char dir[1200], b[8][128];
        const char *bind[8] = { b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7] };
        for (int i = 0; i < 8; i++)     /* cross .. triangle, l1 .. r2: the controller's or the keyboard's */
            platform_first_binding(g_cfg.buttonprompts == 2, 4 + i, b[i], sizeof b[i]);
        snprintf(dir, sizeof dir, "%sbutton-styles", exe_dir);
        LOGI("button prompts: %d of the PS buttons in texts drawn anew", texpack_buttons(dir, g_cfg.buttonprompts, bind));
        g_hd_images = g_cfg.hdimages;
        g_smooth_sprites = g_cfg.smoothsprites;
    }
    if ((g_cfg.texturepack3d || g_cfg.dumptextures3d) && !g_pgxp)
        LOGW("3D texture packs need pgxp (and upscale 2 or more)");
    else if (g_cfg.texturepack3d || g_cfg.dumptextures3d) {
        char dir[1200];
        g_smooth_sprites = g_cfg.smoothsprites;
        if (g_cfg.texturepack3d) {
            snprintf(dir, sizeof dir, "%stextures/3d", exe_dir);
            LOGI("3D texture pack: %d images in %s", texpack_load3d(dir), dir);
            snprintf(dir, sizeof dir, "%stextures/dump/3d", exe_dir);
            texpack_places3d(dir);  /* where they were, too: images found again after a save state */
        }
        if (g_cfg.dumptextures3d) {
            snprintf(dir, sizeof dir, "%stextures/dump/3d", exe_dir);
            texpack_dump3d_to(dir);
            LOGI("dumping 3D textures to %s", dir);
        }
    }
    /* sprite quads at projected points are found by their tags, so texture packs record tags too
     * (without pgxp and widescreen they don't move or scale anything) */
    g_sprite_tags = (gpu_upscale() > 1 || (vk && g_cfg.upscale > 1)) && (g_pgxp || g_cfg.ws_w || g_texpack || g_texdump || g_texpack3d || g_texdump3d || g_btnstyle);
    if (g_cfg.interp && g_pgxp) gpu_interp_enable();
    else if (g_cfg.interp) LOGW("interp needs upscale 2 or more and pgxp");
    p2view_init();
    spu_init();
    dma_init();
    cdrom_init();
    sio_init();
    timers_init();
    sched_init();
    bios_init();
    g_cpu.sr = 0x40000401u;   /* COP2 enabled, IRQs enabled (I_MASK is still 0) */
    g_pad_connected[0] = true;

#ifdef __3DS__
    if (setjmp(g_3ds_restart_jb) != 0) {
        g_3ds_restart = 0;
        g_quit = 0;
        gpuw_reset();   /* PERF3: no queued GPU/SPU command of the old run may reach the fresh state */
        sndw_reset();
        c3d_reset_state();
        load_ini(ini_path);
        if (g_cfg.upscale < 1) g_cfg.upscale = 1;
        if (g_cfg.upscale > 2) g_cfg.upscale = 2;
        g_cfg.renderer_vk = 1;
        if (g_cfg.overclock < 200) g_cfg.overclock = 200;   /* PERF2: the boot path's floor again -- a restart re-reads the ini */
        g_cycle_scale = 256u * 100u / (uint32_t)g_cfg.overclock;
        mem_reset();
        gte_reset();
        gte_set_precise_cull(g_cfg.precisecull);
        gpu_init();
        g_truecolor = g_cfg.truecolor;
        vkr_init(g_cfg.upscale, 0);
        g_pgxp = g_cfg.pgxp && g_cfg.upscale > 1;
        g_pgxp_persp = g_pgxp && g_cfg.perspective;
        g_sprite_depth = g_pgxp && g_cfg.sprite_depth;
        if (g_cfg.ws_w) {
            int num = 4 * g_cfg.ws_h, den = 3 * g_cfg.ws_w;
            gte_set_widescreen(num, den);
            g_sprite_ws = g_cfg.upscale > 1 ? (float)num / (float)den : 1.0f;
            g_scene_3d = platform_3d_scene;
        } else {
            gte_set_widescreen(1, 1);
            g_sprite_ws = 1.0f;
            g_scene_3d = NULL;
        }
        g_sprite_tags = (g_cfg.upscale > 1) && (g_pgxp || g_cfg.ws_w || g_texpack || g_btnstyle);
        if (g_cfg.interp && g_pgxp) gpu_interp_enable();
        spu_init();
        dma_init();
        cdrom_init();
        sio_init();
        timers_init();
        sched_init();
        bios_init();
        g_cpu.sr = 0x40000401u;
        g_pad_connected[0] = true;
        gpuw_apply();   /* PERF3: the ini may have switched the workers on or off since the boot */
        sndw_apply();
    }
#endif
    machine_init(load_exe);
    load_exe();
    netplay_quit();
    memcard_flush();
    platform_shutdown();
    return 0;
}

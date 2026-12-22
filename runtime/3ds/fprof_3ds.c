/* PERF5 (testing): a sampling profile of the game's code. hmbtn.ini [3ds] fprof=1 starts a thread on
 * core 2 that, every ~250 us, notes which recompiled function the game's core last entered
 * (g_cpu.cur_func, set by FUNC_ENTER) and, apart, whether the game's core is in the PS1 GPU's lists,
 * the edge fill, etc. is not known here: only the game's functions are. Every ~4 s the hottest ones go
 * to the log ("3ds: fprof:"), as a share of the samples. Off: nothing runs. */
#include <3ds.h>
#include <string.h>
#include "../psx.h"

#define FP_SIZE 4096
static struct { uint32_t addr, n; } s_tab[FP_SIZE];
static volatile uint32_t s_total;
static volatile int s_run;
static Thread s_thread;
static LightLock s_lock;

static void fp_main(void *arg) {
    (void)arg;
    while (s_run) {
        svcSleepThread(250000);
        uint32_t a = g_cpu.cur_func;
        uint32_t h = (a >> 2) * 2654435761u >> 20;
        LightLock_Lock(&s_lock);
        for (int k = 0; k < 64; k++) {
            uint32_t i = (h + (uint32_t)k) & (FP_SIZE - 1);
            if (s_tab[i].addr == a) { s_tab[i].n++; break; }
            if (!s_tab[i].addr) { s_tab[i].addr = a; s_tab[i].n = 1; break; }
        }
        s_total++;
        LightLock_Unlock(&s_lock);
    }
}

void fprof_start(void) {
    if (s_run) return;
    LightLock_Init(&s_lock);
    s_run = 1;
    s_thread = threadCreate(fp_main, NULL, 8 * 1024, 0x18, 2, false);
    if (!s_thread) s_thread = threadCreate(fp_main, NULL, 8 * 1024, 0x18, 1, false);
    if (!s_thread) s_run = 0;
    LOGI("3ds: fprof %s", s_run ? "on" : "could not start");
}

/* the hottest functions since the last report, then start again */
void fprof_report(void) {
    if (!s_run) return;
    static uint32_t top_a[16], top_n[16];
    LightLock_Lock(&s_lock);
    uint32_t total = s_total;
    memset(top_a, 0, sizeof top_a);
    memset(top_n, 0, sizeof top_n);
    for (int i = 0; i < FP_SIZE; i++) {
        uint32_t n = s_tab[i].n;
        if (!n) continue;
        for (int k = 0; k < 16; k++)
            if (n > top_n[k]) {
                memmove(&top_n[k + 1], &top_n[k], (15 - k) * sizeof *top_n);
                memmove(&top_a[k + 1], &top_a[k], (15 - k) * sizeof *top_a);
                top_n[k] = n;
                top_a[k] = s_tab[i].addr;
                break;
            }
    }
    memset(s_tab, 0, sizeof s_tab);
    s_total = 0;
    LightLock_Unlock(&s_lock);
    if (!total) return;
    char line[512];
    int o = snprintf(line, sizeof line, "3ds: fprof: n=%lu", (unsigned long)total);
    for (int k = 0; k < 16 && top_n[k] && o < (int)sizeof line - 24; k++)
        o += snprintf(line + o, sizeof line - o, " %08lX=%.1f%%", (unsigned long)top_a[k], 100.0f * top_n[k] / total);
    LOGI("%s", line);
}

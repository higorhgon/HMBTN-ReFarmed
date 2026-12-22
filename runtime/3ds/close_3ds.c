/* The program's end (the HOME menu's "close", or the game asked to quit).
 *
 * The HOME menu closes a program that it has suspended: the screens and the graphics chip are not the
 * program's then, and a thread that waits for either (the presentation thread's last frame, the GPU
 * worker's drain, C3D_Fini's wait for the chip, gfxExit) waits for ever -- the console stays on
 * "Fechando software" (Closing software).  So the parts are stopped by a thread of their own, with a
 * time limit; when they don't all stop in time the program ends anyway, the way libctru ends one but
 * without its waits: the files closed first, the HOME menu told last (telling the menu and using the SD
 * card after it, or svcExitProcess with everything still open, restarted the console -- the other
 * port's finding, f089e9c).  close.log, beside the game's log, says how far it came.
 * (After the other port's platform_3ds.c port_close / closer.) */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include "ui_port.h"
#include "../psx.h"
#include "close_3ds.h"

volatile bool g_3ds_closing;

void platform_shutdown(void);

static u64 close_start;
static void close_step(const char *what) {
    FILE *f = fopen(DATA_DIR "close.log", "a");
    if (f) {
        fprintf(f, "%6.0f ms  %s\n", (double)(svcGetSystemTick() - close_start) * 1000.0 / SYSCLOCK_ARM11, what);
        fclose(f);
    }
}

static volatile bool closed;
static void closer(void *arg) {
    (void)arg;
    platform_shutdown();            /* the bottom screen, the sound, the workers, the presentation, c3d, the screens */
    close_step("all parts stopped");
    closed = true;
}

void platform_close(void) {
    close_start = svcGetSystemTick();
    g_3ds_closing = true;           /* every wait between the threads ends: nothing waits for the chip now */
    __sync_synchronize();
    gpuw_wake_for_close();
    sndw_wake_for_close();
    c3d_wake_for_close();
    remove(DATA_DIR "close.log");
    close_step("asked to close (the save was written)");
    LOGI("3ds: closing");
    fflush(NULL);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    Thread t = threadCreate(closer, NULL, 32 * 1024, prio - 1, 0, false);
    for (int i = 0; t && !closed && i < 250; i++) svcSleepThread(10000000);   /* 2.5 s at most */
    osSetSpeedupEnable(false);
    if (closed) {
        threadJoin(t, U64_MAX);
        threadFree(t);
        close_step("normal end");
        exit(0);
    }
    close_step(t ? "not all stopped in 2.5 s: leaving anyway" : "no thread to stop the parts: leaving anyway");
    fflush(NULL);                   /* the threads still running end with the process */
    archiveUnmountAll();
    fsExit();
    hidExit();
    aptExit();
    srvExit();
    svcExitProcess();
}

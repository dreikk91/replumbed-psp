/* Replumbed (New Super Mario Bros. DS) Native PSP Port — Entry Point & Boot Diagnostics.
 * Follows PSP real-hardware best practices:
 *  - PSP_HEAP_SIZE_KB(-4096) + PSP_HEAP_THRESHOLD_SIZE_KB(4096) (leaves thread stack headroom)
 *  - sceIoChdir to argv[0] folder (required under ARK CFW)
 *  - Timed-loop CPU clock check in log header (never trusts scePowerGetCpuClockFrequency)
 *  - Crash-safe open-append-write-close logging + watchdog hang detector
 *  - Clean shutdown order: audio -> GE -> ROM/save -> sceKernelExitGame
 */
#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspiofilemgr.h>
#include <pspge.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psp_port.h"

PSP_MODULE_INFO("REPLUMBED_NSMB", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_MAIN_THREAD_PRIORITY(32);
PSP_MAIN_THREAD_STACK_SIZE_KB(PSP_MAIN_STACK_KB); /* includes the Nitro thread stacks */
PSP_HEAP_SIZE_KB(-4096);
PSP_HEAP_THRESHOLD_SIZE_KB(4096);

static char g_base_dir[256] = "ms0:/PSP/GAME/NSMB/";
static char g_log_path[300] = "ms0:/PSP/GAME/NSMB/nsmb_psp.log";
static char g_prev_log[300] = "ms0:/PSP/GAME/NSMB/nsmb_psp.prev.log";
static volatile int g_running = 1;
static int g_is_ppsspp = 0;
static int g_cpu_mhz = 333;
static volatile uint32_t g_frame_counter = 0;
static SceUID g_log_sema = -1;
static int g_screen_lines = 0;
static volatile int g_debug_screen_active = 0;

const char *psp_base_dir(void) { return g_base_dir; }
int psp_is_ppsspp(void) { return g_is_ppsspp; }
int psp_is_running(void) { return g_running; }
int psp_cpu_mhz(void) { return g_cpu_mhz; }
uint32_t psp_frame_count(void) { return g_frame_counter; }
void psp_note_frame(void) { g_frame_counter++; }

static void init_base_dir(const char *argv0)
{
    if (argv0 && argv0[0]) {
        const char *slash = strrchr(argv0, '/');
        if (slash) {
            size_t len = (size_t)(slash - argv0 + 1);
            if (len < sizeof(g_base_dir)) {
                memcpy(g_base_dir, argv0, len);
                g_base_dir[len] = '\0';
            }
        }
    }
    /* Strip trailing slash for sceIoChdir. */
    char dir_noslash[256];
    strncpy(dir_noslash, g_base_dir, sizeof(dir_noslash) - 1);
    dir_noslash[sizeof(dir_noslash) - 1] = '\0';
    size_t n = strlen(dir_noslash);
    if (n > 1 && dir_noslash[n - 1] == '/')
        dir_noslash[n - 1] = '\0';
    sceIoChdir(dir_noslash);

    snprintf(g_log_path, sizeof(g_log_path), "%snsmb_psp.log", g_base_dir);
    snprintf(g_prev_log, sizeof(g_prev_log), "%snsmb_psp.prev.log", g_base_dir);
}

static void log_write_raw(const char *buf, int len)
{
    if (len <= 0)
        return;
    SceUID fd = sceIoOpen(g_log_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, buf, (SceSize)len);
        sceIoClose(fd);
    }
}

void psp_log(const char *fmt, ...)
{
    char line[512];
    unsigned int us = sceKernelGetSystemTimeLow();
    int pfx = snprintf(line, sizeof(line), "[%u.%03u] ", us / 1000000u, (us / 1000u) % 1000u);
    va_list ap;
    va_start(ap, fmt);
    int body = vsnprintf(line + pfx, sizeof(line) - (size_t)pfx, fmt, ap);
    va_end(ap);
    int total = pfx + (body > 0 ? body : 0);
    if (total >= (int)sizeof(line))
        total = (int)sizeof(line) - 1;

    if (g_log_sema >= 0)
        sceKernelWaitSema(g_log_sema, 1, NULL);
    log_write_raw(line, total);
    if (g_debug_screen_active && g_screen_lines < 28) {
        pspDebugScreenPrintf("%s", line);
        g_screen_lines++;
    }
    if (g_log_sema >= 0)
        sceKernelSignalSema(g_log_sema, 1);
}

/* Timed CPU loop (PSPBench clock.c method: 30.2 ms = 333 MHz, 22.1 ms = ARK 454 MHz). */
static int measure_real_cpu_mhz(void)
{
    uint32_t t0 = sceKernelGetSystemTimeLow();
    volatile uint32_t acc = 0;
    for (uint32_t i = 0; i < 2000000u; i++) {
        acc += i;
    }
    uint32_t dt = sceKernelGetSystemTimeLow() - t0;
    if (dt < 5000u) {
        /* PPSSPP JIT executes tight loops far faster than real MIPS32. */
        g_is_ppsspp = 1;
        return 333;
    }
    /* 100 dependent additions take exactly 100 cycles (102 with the loop). The loop above cannot be used for this:
     * its load/store stalls cost ~9 cycles per pass, which made 333 MHz read as 183. */
    uint32_t n = 20000, x = 0;
    t0 = sceKernelGetSystemTimeLow();
    __asm__ volatile(".set push\n.set noreorder\n1:\n.rept 100\naddiu %1, %1, 1\n.endr\n"
                     "addiu %0, %0, -1\nbnez %0, 1b\nnop\n.set pop\n" : "+r"(n), "+r"(x));
    dt = sceKernelGetSystemTimeLow() - t0;
    int mhz = (int)((20000u * 103u + dt / 2u) / dt);
    return mhz > 0 ? mhz : 333;
}

static size_t probe_free_mem_kb(void)
{
    /* Touch via volatile so GCC cannot elide the malloc probe. */
    size_t lo = 256, hi = 56 * 1024, best = 0;
    while (lo <= hi) {
        size_t mid = (lo + hi) / 2;
        volatile uint8_t *p = (volatile uint8_t *)malloc(mid * 1024);
        if (p) {
            p[0] = 1;
            p[mid * 1024 - 1] = 2;
            free((void *)p);
            best = mid;
            lo = mid + 256;
        } else {
            if (mid < 256) break;
            hi = mid - 256;
        }
    }
    return best;
}

static int watchdog_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t last = 0xFFFFFFFFu;
    int still = 0;
    while (g_running) {
        sceKernelDelayThread(1000000);
        uint32_t now = g_frame_counter;
        still = (now == last) ? (still + 1) : 0;
        last = now;
        if (still == 6) {
            psp_log("HANG: no frame for 6s (frame=%u ge=%d)\n",
                    (unsigned)now, sceGeDrawSync(1));
        }
    }
    return 0;
}

static int exit_callback(int arg1, int arg2, void *common)
{
    (void)arg1;
    (void)arg2;
    (void)common;
    g_running = 0;
    psp_log("EXIT: callback triggered\n");
    psp_audio_shutdown();
    psp_ge_shutdown();
    psp_save_shutdown();
    psp_rom_shutdown();
    sceKernelExitGame();
    return 0;
}

static int callback_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

int main(int argc, char **argv)
{
    psp_fpu_disable_traps();

    /* Set 333/166 MHz on real hardware (first line of main per skill guidance). */
    scePowerSetClockFrequency(333, 333, 166);

    pspDebugScreenInit();
    g_debug_screen_active = 1;
    init_base_dir(argc > 0 ? argv[0] : NULL);

    /* Rotate previous log and start fresh crash-safe log. */
    sceIoRemove(g_prev_log);
    sceIoRename(g_log_path, g_prev_log);
    g_log_sema = sceKernelCreateSema("log_sema", 0, 1, 1, NULL);

    SceUID cb_th = sceKernelCreateThread("exit_cb", callback_thread, 0x11, 0x1000, 0, NULL);
    if (cb_th >= 0)
        sceKernelStartThread(cb_th, 0, NULL);

    g_cpu_mhz = measure_real_cpu_mhz();
    size_t free_kb = probe_free_mem_kb();
    psp_log("Replumbed PSP b%d | dir=%s | env=%s | est_cpu=%dMHz (reported=%d/%d) | free_heap=%uKB\n",
            NSMB_PSP_BUILD_NUM, g_base_dir, g_is_ppsspp ? "PPSSPP" : "PSP-HW",
            g_cpu_mhz, scePowerGetCpuClockFrequency(), scePowerGetBusClockFrequency(),
            (unsigned)free_kb);

    SceUID wd = sceKernelCreateThread("watchdog", watchdog_thread, 0x18, 0x4000, 0, NULL);
    if (wd >= 0)
        sceKernelStartThread(wd, 0, NULL);

    psp_input_init();
    if (!psp_rom_init(g_base_dir)) {
        psp_log("FATAL: Put New_Super_Mario_Bros_USA_NDS-pSyDS.nds (or nsmb.nds) next to EBOOT.PBP\n");
        while (g_running) sceKernelDelayThread(100000);
        return 1;
    }

    if (!psp_rom_load_pc_assets()) {
        psp_log("FATAL: failed to load PC_assets from ROM\n");
        while (g_running) sceKernelDelayThread(100000);
        return 1;
    }

    /* Snapshot initial .data (including loaded PC_assets) for overlay reloads. */
    psp_sys_snapshot_initial_data();
    psp_tas_init(g_base_dir);
    psp_bot_init(g_base_dir);
    psp_save_init(g_base_dir);
    psp_gx3d_init();

    /* Stop debug-screen VRAM writes before GE claims FBP0/FBP1 (prevents console text bleed-through). */
    if (g_log_sema >= 0) sceKernelWaitSema(g_log_sema, 1, NULL);
    g_debug_screen_active = 0;
    if (g_log_sema >= 0) sceKernelSignalSema(g_log_sema, 1);

    psp_ge_init();
    psp_audio_init();
    psp_screen_init();

    if (strncmp(g_base_dir, "host", 4) == 0) {
        /* PSPLink sessions: the palette copy that crashed b4 when a snow or cave level restarted after a death. */
        extern void GX_LoadBGExtPltt(const void *from, unsigned int offset, unsigned int size);
        GX_LoadBGExtPltt((const void *)0x140, 0x4640, 16);
        psp_log("MEM: null-table copy survived\n");
    }

    psp_log("BOOT: starting NitroMain...\n");
    psp_sys_start_game();

    psp_log("EXIT: game returned cleanly\n");
    psp_audio_shutdown();
    psp_ge_shutdown();
    psp_save_shutdown();
    psp_rom_shutdown();
    sceKernelExitGame();
    return 0;
}

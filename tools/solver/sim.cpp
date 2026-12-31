/* The game's surroundings in the solver: a PSP port without screen, sound, pad and memory stick. The game runs as a coroutine
 * of the host (solver.cpp): once a frame, where the PSP reads its pad, it tells the host what it sees and waits for the keys.
 * Everything here that changes is part of the state a snapshot holds, except .sim_static. */
#include <math.h>
#include <pspctrl.h>
#include <pspkernel.h>
#include <psprtc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Actors/BellowsPipe.hpp"
#include "Actors/BowserJr.hpp"
#include "Actors/Cheepskipper.hpp"
#include "Actors/Lakithunder.hpp"
#include "Actors/MegaGoomba.hpp"
#include "Actors/MontyTank.hpp"
#include "Actors/Mummipokey.hpp"
#include "Actors/PeteyPiranha.hpp"
#include "Actors/SavageLift.hpp"
#include "Entity/List.hpp"
#include "Entity/Process.hpp"
#include "Entity/Scene.hpp"
#include "Game/Entrance.hpp"
#include "Game/Game.hpp"
#include "Game/Stage.hpp"
#include "Game/StageData.hpp"
#include "Game/StageLayout.hpp"
#include "Game/StageProgress.hpp"
#include "Nitro/Gx.hpp"
#include "Nitro/G3d.hpp"
#include "Nitro/Mic.hpp"
#include "Nitro/Pad.hpp"
#include "Nitro/SndDriver.hpp"
#include "Player/Player.hpp"
#include "System/App.hpp"
#include "System/Heap.hpp"
#include "System/Save.hpp"
#include "ds_gx3d.h"
#include "psp_ds_hw.hpp"
#include "psp_port.h"
#include "sim.h"

extern "C" {

SimShared sim_shared __attribute__((section(".sim_static")));
void sim_switch(uint64_t *keep_rsp_at, uint64_t rsp);

static void to_host(uint32_t request)
{
    sim_shared.request = request;
    sim_switch(&sim_shared.game_rsp, sim_shared.host_rsp);
}

/* ---- What libc does on the PSP ---- */

void *memcpy(void *to, const void *from, size_t size)
{
    char *t = (char *)to;
    const char *f = (const char *)from;
    typedef long long Block __attribute__((vector_size(16), aligned(1)));
    for (; size >= 16; size -= 16, t += 16, f += 16) *(Block *)t = *(const Block *)f;
    for (; size; size--) *t++ = *f++;
    return to;
}

void *memmove(void *to, const void *from, size_t size)
{
    char *t = (char *)to;
    const char *f = (const char *)from;
    if (t <= f || t >= f + size) {
        while (size--) *t++ = *f++;
    } else {
        while (size--) t[size] = f[size];
    }
    return to;
}

void *memset(void *to, int value, size_t size)
{
    void *t = to;
    __asm__ volatile("rep stosb" : "+D"(t), "+c"(size) : "a"(value) : "memory");
    return to;
}

int memcmp(const void *a, const void *b, size_t size)
{
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (; size; size--, x++, y++)
        if (*x != *y) return *x - *y;
    return 0;
}

size_t strlen(const char *text) { size_t n = 0; while (text[n]) n++; return n; }

int strncmp(const char *a, const char *b, size_t size)
{
    for (; size; size--, a++, b++)
        if (*a != *b || !*a) return (unsigned char)*a - (unsigned char)*b;
    return 0;
}

int strcmp(const char *a, const char *b) { return strncmp(a, b, ~(size_t)0); }

char *strncpy(char *to, const char *from, size_t size)
{
    size_t i = 0;
    for (; i < size && from[i]; i++) to[i] = from[i];
    for (; i < size; i++) to[i] = 0;
    return to;
}

/* The ROM's tables and other things of the boot: nothing is ever given back, nothing changes later. */
static uint32_t g_boot_heap_used;
void *malloc(size_t size)
{
    char *block = (char *)sim_shared.boot_heap + g_boot_heap_used;
    g_boot_heap_used += (size + 15) & ~15u;
    return g_boot_heap_used <= SIM_BOOT_HEAP ? block : NULL;
}
void *calloc(size_t count, size_t size) { return malloc(count * size); } /* the host's pages are zero */
void free(void *) {}

/* %d %i %u %x %X %c %s %p with flags 0 and -, width, precision of strings and l, which is what the game and the logs use. */
int vsnprintf(char *to, size_t size, const char *format, va_list args)
{
    size_t n = 0;
    #define PUT(c) do { if (n + 1 < size) to[n] = (c); n++; } while (0)
    for (const char *f = format; *f; f++) {
        if (*f != '%') { PUT(*f); continue; }
        bool zero = false, left = false;
        for (f++; *f == '0' || *f == '-' || *f == '+' || *f == ' '; f++) { zero |= *f == '0'; left |= *f == '-'; }
        int width = 0, precision = -1;
        if (*f == '*') { width = va_arg(args, int); f++; }
        else for (; *f >= '0' && *f <= '9'; f++) width = width * 10 + *f - '0';
        if (*f == '.') for (f++, precision = 0; *f >= '0' && *f <= '9'; f++) precision = precision * 10 + *f - '0';
        while (*f == 'l' || *f == 'h' || *f == 'z') f++;
        char digits[16];
        const char *text = digits;
        int length = 0;
        if (*f == 's') {
            text = va_arg(args, const char *);
            if (!text) text = "(null)";
            while (text[length] && length != precision) length++;
            zero = false;
        } else if (*f == 'c') {
            digits[0] = (char)va_arg(args, int);
            length = 1;
        } else if (*f == 'd' || *f == 'i' || *f == 'u' || *f == 'x' || *f == 'X' || *f == 'p') {
            uint32_t v = va_arg(args, uint32_t), base = *f == 'x' || *f == 'X' || *f == 'p' ? 16 : 10;
            bool minus = (*f == 'd' || *f == 'i') && (int32_t)v < 0;
            if (minus) v = -v;
            char *d = digits + sizeof(digits);
            do *--d = (*f == 'X' ? "0123456789ABCDEF" : "0123456789abcdef")[v % base]; while (v /= base);
            if (minus && !zero) *--d = '-';
            if (minus && zero) { PUT('-'); width--; }
            text = d;
            length = digits + sizeof(digits) - d;
        } else {
            if (*f) PUT(*f);
            continue;
        }
        int pad = width - length;
        if (!left) while (pad-- > 0) PUT(zero ? '0' : ' ');
        for (int i = 0; i < length; i++) PUT(text[i]);
        if (left) while (pad-- > 0) PUT(' ');
    }
    if (size) to[n < size ? n : size - 1] = 0;
    return (int)n;
    #undef PUT
}

int vsprintf(char *to, const char *format, va_list args) { return vsnprintf(to, 0x7FFFFFFF, format, args); }
int snprintf(char *to, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int n = vsnprintf(to, size, format, args);
    va_end(args);
    return n;
}
unsigned long strtoul(const char *, char **, int) { return 0; } /* only PSPLink's test scripts call it */

int abs(int x) { return x < 0 ? -x : x; }
char *strcpy(char *to, const char *from) { return (char *)memcpy(to, from, strlen(from) + 1), to; }
float ceilf(float x) { return __builtin_elementwise_ceil(x); }
/* Only the world map's camera: the x87's functions. */
float sinf(float x) { float r; __asm__("fsin" : "=t"(r) : "0"(x)); return r; }
float cosf(float x) { float r; __asm__("fcos" : "=t"(r) : "0"(x)); return r; }
float atan2f(float y, float x) { float r; __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }

/* Divisions as the PSP's CPU does them, where the PC's would trap (build.py: guard_divisions). */
int32_t SIM_sdiv32(int32_t a, int32_t b) { return b == 0 ? (a < 0 ? 1 : -1) : b == -1 ? (int32_t)-(uint32_t)a : a / b; }
int32_t SIM_srem32(int32_t a, int32_t b) { return b == 0 ? a : b == -1 ? 0 : a % b; }
uint32_t SIM_udiv32(uint32_t a, uint32_t b) { return b == 0 ? 0xFFFFFFFFu : a / b; }
uint32_t SIM_urem32(uint32_t a, uint32_t b) { return b == 0 ? a : a % b; }
int64_t SIM_sdiv64(int64_t a, int64_t b) { return b == 0 ? -1 : b == -1 ? (int64_t)-(uint64_t)a : a / b; }
int64_t SIM_srem64(int64_t a, int64_t b) { return b == 0 ? a : b == -1 ? 0 : a % b; }
uint64_t SIM_udiv64(uint64_t a, uint64_t b) { return b == 0 ? ~0ull : a / b; }
uint64_t SIM_urem64(uint64_t a, uint64_t b) { return b == 0 ? a : a % b; }

/* ---- PSPSDK ---- */

u8 sim_stack[PSP_MAIN_STACK_KB * 1024] __attribute__((aligned(64)));

unsigned int sceKernelGetSystemTimeLow(void) { return 0; }
long long sceKernelGetSystemTimeWide(void) { return 0; }
int sceKernelGetThreadId(void) { return 1; }
int sceKernelReferThreadStatus(SceUID, SceKernelThreadInfo *info)
{
    info->stack = sim_stack;
    info->stackSize = sizeof(sim_stack);
    return 0;
}
void sceKernelExitGame(void) { for (;;) to_host(SIM_STOPPED); }
int sceKernelDelayThread(unsigned int us)
{
    if (us >= 100000) sceKernelExitGame(); /* PC_stop() waits for the player to leave */
    return 0;
}

/* The only file is the ROM. */
static uint32_t g_rom_at;
SceUID sceIoOpen(const char *path, int, int)
{
    size_t n = strlen(path);
    return n > 4 && strcmp(path + n - 4, ".nds") == 0 ? 1 : -1;
}
int sceIoClose(SceUID) { return 0; }
int sceIoRead(SceUID, void *to, SceSize size)
{
    memcpy(to, (const char *)sim_shared.rom + g_rom_at, size);
    g_rom_at += size;
    return size;
}
int sceIoWrite(SceUID, const void *, SceSize size) { return size; }
SceOff sceIoLseek(SceUID, SceOff offset, int whence) { return g_rom_at = (whence == PSP_SEEK_END ? sim_shared.rom_size : 0) + (uint32_t)offset; }
int sceIoRemove(const char *) { return 0; }
int sceIoRename(const char *, const char *) { return 0; }
int sceIoMkdir(const char *, int) { return 0; }
int sceRtcGetCurrentClockLocalTime(ScePspDateTime *t)
{
    ScePspDateTime at = { 2006, 5, 15, 12, 0, 0, 0 };
    *t = at;
    return 0;
}
int sceRtcGetDayOfWeek(int, int, int) { return 1; }

/* ---- psp_main.c, psp_tas.cpp, ge_*.c, ds_sound.cpp ---- */

static uint32_t g_frames;
static char g_log_line[512];

void psp_log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(g_log_line, sizeof(g_log_line), format, args);
    va_end(args);
    sim_shared.text = (uint32_t)g_log_line;
    to_host(SIM_LOG);
}
const char *psp_base_dir(void) { return ""; }
int psp_is_ppsspp(void) { return 0; }
int psp_is_running(void) { return 1; }
int psp_cpu_mhz(void) { return 333; }
uint32_t psp_frame_count(void) { return g_frames; }
void psp_note_frame(void) { g_frames++; }

int  psp_tas_active(void) { return 0; }
int  psp_tas_force_43(void) { return 0; }
int  psp_tas_blank_save(void) { return 0; }
uint32_t psp_tas_frame(void) { return 0; }
void psp_tas_on_scene(uint16_t, int) {}
void psp_tas_get_rtc(int *, int *, int *, int *, int *, int *) {}
void psp_ge_shutdown(void) {}
void psp_ge_render_frame(void) {}

static SNDSharedWork *g_sound;
void psp_audio_shutdown(void) {}
void psp_audio_reset(void) { g_sound = NULL; }
void psp_snd_notify(void) {}
/* Of the driver only what the game can read back: with a bot the PSP doesn't show it the sequences' variables either. */
void psp_snd_submit_commands(void *head)
{
    for (const SNDCommand *c = (const SNDCommand *)head; c != NULL; c = c->next) {
        if (c->id == SND_COMMAND_SHARED_WORK)
            g_sound = (SNDSharedWork *)c->args[0];
        else if (g_sound == NULL)
            continue;
        else if (c->id == SND_COMMAND_PREPARE_SEQ && c->args[0] < 16)
            for (int v = 0; v < 16; v++) g_sound->players[c->args[0]].variables[v] = -1;
        else if (c->id == SND_COMMAND_PLAYER_LOCAL_VAR && c->args[0] < 16 && c->args[1] < 16)
            g_sound->players[c->args[0]].variables[c->args[1]] = (s16)c->args[2];
        else if (c->id == SND_COMMAND_PLAYER_GLOBAL_VAR && c->args[0] < 16)
            g_sound->globalVariables[c->args[0]] = (s16)c->args[1];
    }
    if (g_sound)
        g_sound->finishedCommandTag++;
}

/* ---- ds_gx3d.cpp: only the matrices, which the game reads back to place what the player carries ---- */

struct Mat4 { float m[16]; };
#define FX_TO_F (1.0f / 4096.0f)
static int g_mode;
static Mat4 g_proj, g_pos, g_vec, g_proj_stack[2], g_pos_stack[32], g_vec_stack[32];
static int g_proj_sp, g_pv_sp;
static uint32_t g_fifo, g_params[32];
static int g_cmd, g_need, g_got;

static const u8 k_params[256] = {
    /* 00 */ 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,2,2,
    /* 10 */ 1,0,1,1, 1,0,16,12, 16,12,9,3, 3,0,0,0,
    /* 20 */ 1,1,1,2, 1,1,1,1, 1,1,1,1, 0,0,0,0,
    /* 30 */ 1,1,1,1, 32,0,0,0, 0,0,0,0, 0,0,0,0,
    /* 40 */ 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    /* 50 */ 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    /* 60 */ 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    /* 70 */ 3,2,1,0
};

static void identity(Mat4 *m)
{
    memset(m, 0, sizeof(*m));
    m->m[0] = m->m[5] = m->m[10] = m->m[15] = 1.0f;
}

static void multiply(Mat4 *out, const Mat4 *a, const Mat4 *b)
{
    Mat4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r.m[i * 4 + j] = a->m[i * 4] * b->m[j] + a->m[i * 4 + 1] * b->m[4 + j] + a->m[i * 4 + 2] * b->m[8 + j] + a->m[i * 4 + 3] * b->m[12 + j];
    *out = r;
}

static void translate(Mat4 *out, const float *t)
{
    float *m = out->m;
    for (int j = 0; j < 4; j++) m[12 + j] += t[0] * m[j] + t[1] * m[4 + j] + t[2] * m[8 + j];
}

static void matrix_command(int cmd, const u32 *p)
{
    if (cmd < 0x10 || cmd > 0x1C)
        return;
    Mat4 m;
    int pv = g_mode == 1 || g_mode == 2;
    switch (cmd) {
    case 0x10:
        g_mode = p[0] & 3;
        return;
    case 0x11:
        if (g_mode == 0) {
            if (g_proj_sp < 2) g_proj_stack[g_proj_sp++] = g_proj;
        } else if (pv && g_pv_sp < 31) {
            g_pos_stack[g_pv_sp] = g_pos;
            g_vec_stack[g_pv_sp++] = g_vec;
        }
        return;
    case 0x12:
        if (g_mode == 0) {
            if (g_proj_sp > 0) g_proj = g_proj_stack[--g_proj_sp];
        } else if (pv) {
            g_pv_sp -= (s32)(p[0] << 26) >> 26;
            if (g_pv_sp < 0) g_pv_sp = 0;
            if (g_pv_sp > 31) g_pv_sp = 31;
            g_pos = g_pos_stack[g_pv_sp];
            g_vec = g_vec_stack[g_pv_sp];
        }
        return;
    case 0x13:
        if (g_mode == 0) g_proj_stack[0] = g_proj;
        else if (pv) { g_pos_stack[p[0] & 31] = g_pos; g_vec_stack[p[0] & 31] = g_vec; }
        return;
    case 0x14:
        if (g_mode == 0) g_proj = g_proj_stack[0];
        else if (pv) { g_pos = g_pos_stack[p[0] & 31]; g_vec = g_vec_stack[p[0] & 31]; }
        return;
    case 0x1B: {
        Mat4 *out = g_mode == 0 ? &g_proj : pv ? &g_pos : NULL;     /* not the vectors' matrix */
        if (out)
            for (int i = 0; i < 12; i++) out->m[i] *= (float)(s32)p[i / 4] * FX_TO_F;
        return;
    }
    case 0x1C: {
        float t[3];
        for (int i = 0; i < 3; i++) t[i] = (float)(s32)p[i] * FX_TO_F;
        if (g_mode == 0) translate(&g_proj, t);
        else if (pv) translate(&g_pos, t);
        return;
    }
    }
    identity(&m);
    int columns = cmd == 0x16 || cmd == 0x18 ? 4 : 3, count = k_params[cmd];
    for (int i = 0; i < count; i++) m.m[i / columns * 4 + i % columns] = (float)(s32)p[i] * FX_TO_F;
    if (cmd <= 0x17) {
        if (g_mode == 0) g_proj = m;
        else if (pv) g_pos = m;
        if (g_mode == 2) g_vec = m;
    } else {
        if (g_mode == 0) multiply(&g_proj, &m, &g_proj);
        else if (pv) multiply(&g_pos, &m, &g_pos);
        if (g_mode == 2) multiply(&g_vec, &m, &g_vec);
    }
}

static void take_commands(void)
{
    while (g_fifo != 0 && g_need == 0) {
        int cmd = g_fifo & 0xFF;
        g_fifo >>= 8;
        g_cmd = cmd;
        g_got = 0;
        g_need = k_params[cmd];
        if (g_need == 0 && cmd - 0x10u < 0xD) matrix_command(cmd, g_params);
    }
}

void psp_gx_fifo_write(u32 value)
{
    if (g_need == 0) {
        g_fifo = value;
        take_commands();
        return;
    }
    if (g_got < 32) g_params[g_got] = value;
    if (++g_got >= g_need) {
        g_need = 0;
        matrix_command(g_cmd, g_params);
        take_commands();
    }
}

/* For two commands: how many parameters they need, and MATRIX if one of them is a matrix's. */
static u8 g_pair_params[0x10000] __attribute__((section(".sim_static")));
enum { MATRIX = 0x80 };

static void fill_pair_params(void)
{
    for (u32 pair = 0; pair < 0x10000; pair++) {
        u32 a = pair & 0xFF, b = pair >> 8;
        g_pair_params[pair] = a - 0x10 < 0xD || b - 0x10 < 0xD ? MATRIX : 0;
        g_pair_params[pair] += k_params[a] + k_params[b];
    }
}

void psp_gx_fifo_send(const uint32_t *words, uint32_t count)
{
    if (sim_shared.draft && count > 192)        /* more than NNS_G3dGeBufferOP_N collects: a model's display list */
        return;
    while (count) {
        if (g_need == 0) {      /* four commands and what they need at once: most of a model has nothing to do with matrices */
            u32 a = g_pair_params[*words & 0xFFFF], b = g_pair_params[*words >> 16], need = 1 + (a & ~MATRIX) + (b & ~MATRIX);
            if (need <= count) {
                if ((a | b) & MATRIX) {
                    const u32 *p = words + 1;
                    for (u32 w = *words; w; w >>= 8) {
                        if ((w & 0xFF) - 0x10 < 0xD) matrix_command(w & 0xFF, p);
                        p += k_params[w & 0xFF];
                    }
                }
                words += need;
                count -= need;
                continue;
            }
        }
        psp_gx_fifo_write(*words++);
        count--;
    }
}

void psp_gx_cmd_write(u32 addr, u32 value)
{
    int cmd = (u8)((addr - 0x04000400u) >> 2), need = k_params[cmd];
    if (need <= 1) {
        matrix_command(cmd, &value);
        return;
    }
    if (g_need == 0 || g_cmd != cmd) {
        g_cmd = cmd;
        g_need = need;
        g_got = 0;
    }
    if (g_got < 32) g_params[g_got] = value;
    if (++g_got >= g_need) {
        g_need = 0;
        matrix_command(cmd, g_params);
    }
}

u32 psp_gx_stat_read(void) { return 0x06000000u | (((u32)g_pv_sp & 0x1Fu) << 8) | (((u32)g_proj_sp & 1u) << 13); }
void psp_gx_stat_write(u32) {}
void psp_gx3d_swap_buffers(uint32_t, uint32_t) {}
const Ds3dScene *psp_gx3d_get_scene(void) { return NULL; }

void psp_gx3d_init(void)
{
    fill_pair_params();
    identity(&g_proj);
    identity(&g_pos);
    identity(&g_vec);
    g_proj_sp = g_pv_sp = g_need = g_got = 0;
    g_fifo = 0;
}

static s32 store(const Mat4 &from, int rows, int columns, void *to)
{
    fx32 *out = (fx32 *)to;
    if (out)
        for (int r = 0; r < rows; r++)
            for (int c = 0; c < columns; c++) *out++ = (fx32)(from.m[r * 4 + c] * 4096.0f);
    return 0;
}

void GX_SendFifo48B(const void *from, volatile u32 *) { psp_gx_fifo_send((const u32 *)from, 12); }
void G3_MultMtx33(const MtxFx33 *m) { psp_gx_fifo_write(0x1A); psp_gx_fifo_send((const u32 *)m, 9); }
void G3_MultMtx43(const MtxFx43 *m) { psp_gx_fifo_write(0x19); psp_gx_fifo_send((const u32 *)m, 12); }
void G3_LoadMtx43(const MtxFx43 *m) { psp_gx_fifo_write(0x17); psp_gx_fifo_send((const u32 *)m, 12); }
void G3_RotZ(fx32 s, fx32 c)
{
    MtxFx33 m;
    memset(&m, 0, sizeof(m));
    m.m[0][0] = c;  m.m[0][1] = s;
    m.m[1][0] = -s; m.m[1][1] = c;
    m.m[2][2] = FX32(1);
    G3_MultMtx33(&m);
}
void GXi_NopClearFifo128_(volatile u32 *) { g_fifo = 0; g_need = g_got = 0; }
void G3X_Init() { psp_gx3d_init(); }
void G3X_ResetMtxStack() { g_proj_sp = g_pv_sp = 0; identity(&g_pos); identity(&g_vec); }
void G3X_InitMtxStack() { G3X_ResetMtxStack(); identity(&g_proj); }
void G3X_Reset() { G3X_ResetMtxStack(); }
void G3X_InitTable() {}
void G3X_ClearFifo() { GXi_NopClearFifo128_(NULL); }
s32  G3X_GetMtxStackLevelPJ(s32 *level) { if (level) *level = g_proj_sp; return 0; }
s32  G3X_GetMtxStackLevelPV(s32 *level) { if (level) *level = g_pv_sp; return 0; }
void G3X_SetHOffset(s32) {}
void G3X_SetClearColor(u16, s32, s32, s32, s32) {}
void G3X_SetToonTable(const u16 *) {}
void G3X_SetFogTable(const void *) {}
void G3X_SetFog(s32, s32, s32, s32) {}
s32  G3X_GetClipMtx(MtxFx44 *out) { Mat4 clip; multiply(&clip, &g_pos, &g_proj); return store(clip, 4, 4, out); }
s32  G3X_GetVectorMtx(MtxFx33 *out) { return store(g_vec, 3, 3, out); }

void G3i_PerspectiveW_(fx32 fovySin, fx32 fovyCos, fx32 aspect, fx32 near, fx32 far, fx32 scaleW, s32 draw, MtxFx44 *out)
{
    float s = (float)fovySin * FX_TO_F, c = (float)fovyCos * FX_TO_F, a = (float)aspect * FX_TO_F;
    float n = (float)near * FX_TO_F, f = (float)far * FX_TO_F;
    float sw = scaleW != 0 ? (float)scaleW * FX_TO_F : 1.0f;
    float cot = s != 0.0f ? c / s : 1.0f, inv_nf = n != f ? 1.0f / (n - f) : -1.0f;
    Mat4 m;
    memset(&m, 0, sizeof(m));
    m.m[0] = (a != 0.0f ? cot / a : cot) * sw;
    m.m[5] = cot * sw;
    m.m[10] = (f + n) * inv_nf * sw;
    m.m[11] = -1.0f * sw;
    m.m[14] = (2.0f * f * n) * inv_nf * sw;
    store(m, 4, 4, out);
    if (draw) { g_mode = 0; g_proj = m; }
}

void G3i_OrthoW_(fx32 top, fx32 bottom, fx32 left, fx32 right, fx32 near, fx32 far, fx32 scaleW, s32 draw, MtxFx44 *out)
{
    float t = (float)top * FX_TO_F, b = (float)bottom * FX_TO_F, l = (float)left * FX_TO_F, r = (float)right * FX_TO_F;
    float n = (float)near * FX_TO_F, f = (float)far * FX_TO_F, sw = scaleW != 0 ? (float)scaleW * FX_TO_F : 1.0f;
    Mat4 m;
    memset(&m, 0, sizeof(m));
    m.m[0] = (r != l ? 2.0f / (r - l) : 1.0f) * sw;
    m.m[5] = (t != b ? 2.0f / (t - b) : 1.0f) * sw;
    m.m[10] = (n != f ? 2.0f / (n - f) : -1.0f) * sw;
    m.m[12] = (r != l ? -(r + l) / (r - l) : 0.0f) * sw;
    m.m[13] = (t != b ? -(t + b) / (t - b) : 0.0f) * sw;
    m.m[14] = (n != f ? (f + n) / (n - f) : 0.0f) * sw;
    m.m[15] = sw;
    store(m, 4, 4, out);
    if (draw) { g_mode = 0; g_proj = m; }
}

void G3i_LookAt_(const VecFx32 *pos, const VecFx32 *up, const VecFx32 *target, s32 draw, MtxFx43 *out)
{
    float px = (float)pos->x * FX_TO_F, py = (float)pos->y * FX_TO_F, pz = (float)pos->z * FX_TO_F;
    float ux = (float)up->x * FX_TO_F, uy = (float)up->y * FX_TO_F, uz = (float)up->z * FX_TO_F;
    float zx = px - (float)target->x * FX_TO_F, zy = py - (float)target->y * FX_TO_F, zz = pz - (float)target->z * FX_TO_F;
    float zl = sqrtf(zx * zx + zy * zy + zz * zz);
    if (zl > 1e-6f) { float inv = 1.0f / zl; zx *= inv; zy *= inv; zz *= inv; }
    float xx = uy * zz - uz * zy, xy = uz * zx - ux * zz, xz = ux * zy - uy * zx;
    float xl = sqrtf(xx * xx + xy * xy + xz * xz);
    if (xl > 1e-6f) { float inv = 1.0f / xl; xx *= inv; xy *= inv; xz *= inv; }
    float yx = zy * xz - zz * xy, yy = zz * xx - zx * xz, yz = zx * xy - zy * xx;
    Mat4 m;
    identity(&m);
    m.m[0] = xx; m.m[1] = yx; m.m[2] = zx;
    m.m[4] = xy; m.m[5] = yy; m.m[6] = zy;
    m.m[8] = xz; m.m[9] = yz; m.m[10] = zz;
    m.m[12] = -(px * xx + py * xy + pz * xz);
    m.m[13] = -(px * yx + py * yy + pz * yz);
    m.m[14] = -(px * zx + py * zy + pz * zz);
    store(m, 4, 3, out);
    if (draw) {
        g_mode = 2;
        g_pos = g_vec = m;
        g_vec.m[12] = g_vec.m[13] = g_vec.m[14] = 0.0f;
    }
}

/* ---- The pad (psp_input.cpp) and the host's questions ---- */

static uint16_t g_keyinput = 0x03FF, g_xy = 0x2C00;
static int g_launch_wanted;
static TPData *g_tp_ring;
static u16 g_tp_count;
static s32 g_tp_latest;

int sim_next_level(int *group, int *stage, int *powerup, int *area)
{
    if (!g_launch_wanted)
        return 0;
    g_launch_wanted = 0;
    *group = sim_shared.group;
    *stage = sim_shared.stage;
    *powerup = sim_shared.powerup;
    *area = sim_shared.area;
    return 1;
}
uint32_t sim_keys(void) { return sim_shared.keys; }

/* How far the fight with a boss has come. */
static void observe_boss(SimObs *o)
{
    for (const Base *b = NULL; (b = ProcessManager::getNextObjectByType(OBJECT_ACTOR, b)) != NULL;) {
        const Actor *a = (const Actor *)b;
        int percent, end = a->position.y;
        switch (b->id) {
        case 43:  percent = ((const MontyTank *)b)->damage * 100 / (MontyTank::BODY_COUNT << 12); break;
        case 93:        /* the key that a beaten boss leaves: it has to be taken */
            if (Stage::stageClearerID != -1) continue;
            percent = 100;
            break;
        case 113: percent = ((const BowserJr *)b)->damage * 100 / BowserJr::DAMAGE_MAX; break;
        case 119: percent = ((const PeteyPiranha *)b)->damage * 100 / PeteyPiranha::DAMAGE_MAX; break;
        case 128: percent = ((const Mummipokey *)b)->damage * 100 / Mummipokey::DAMAGE_MAX; break;
        case 129: percent = ((const Lakithunder *)b)->damage * 100 / Lakithunder::DAMAGE_MAX; break;
        case 135: percent = ((const Cheepskipper *)b)->damage * 100 / Cheepskipper::DAMAGE_MAX; break;
        case 239: {
            const MegaGoomba *g = (const MegaGoomba *)b;
            percent = (g->damageStage * MegaGoomba::DAMAGE_STAGE + g->damageTaken) * 100 / MegaGoomba::DAMAGE_MAX;
            break;
        }
        case 204: {     /* to be jumped on, or better pounded, until the cork flies off */
            const BellowsPipe *pipe = (const BellowsPipe *)b;
            percent = pipe->bellows ? pipe->swelling >> 10 : 100;
            if (pipe->bellows) a = (const Actor *)pipe->bellows;
            break;
        }
        case 215: {     /* rides up and down by itself: the place is where that will end */
            const SavageLift *lift = (const SavageLift *)b;
            int step = lift->scriptStep;
            if (step < 1 || abs(o->x - a->position.x) > 80 << 12 || abs(o->y - a->position.y) > 100 << 12) continue;
            percent = step * 100 / (SavageLift::SCRIPT_LENGTH - 1);
            end = lift->startY;
            for (; step < SavageLift::SCRIPT_LENGTH; step++) {
                int arg = SavageLift::script[step].arg, tiles = arg & SavageLift::MOVE_DISTANCE;
                if (SavageLift::script[step].state == SavageLift::STATE_MOVE) end += (arg & SavageLift::MOVE_DOWN_MASK ? -tiles : tiles) << 16;
            }
            break;
        }
        default:  continue;
        }
        o->boss = b->id;
        o->boss_x = a->position.x;
        o->boss_y = b->id == 215 ? end : a->position.y;
        o->progress = percent;
        return;
    }
}

static void observe(SimObs *o)
{
    memset(o, 0, sizeof(*o));
    o->frame = psp_bot_frame();
    o->scene = Scene::currentSceneID;
    o->switching = (App::sleepControl & App::SWITCHING_SCENE) != 0;
    o->area = Stage::loadedAreaID;
    o->end_flags = Stage::endFlags;
    o->time_left = Stage::timeLeft;
    o->flagpole_x = Stage::flagpoleX;
    o->random = Game::random.value;
    o->beaten = o->frame != ~0u && (Save::mainSave.nodeFlags[Save::mainSave.currentWorld][(u8)Save::mainSave.currentWorldmapNode] & MainSave::NODE_COMPLETED) != 0;
    o->busy = Stage::busyFlags;
    memcpy(o->events, &Stage::events, sizeof(o->events));
    const Player *p = Game::players[0];
    if (o->scene != SCENE_STAGE || p == NULL)
        return;
    o->has_player = 1;
    o->x = p->position.x;
    o->y = p->position.y;
    observe_boss(o);
    o->vx = p->velocity.x;
    o->vy = p->velocity.y;
    o->action = p->actionFlag;
    o->sub_action = p->subActionFlag;
    o->physics = p->physicsFlag;
    o->collision = p->collisionFlag;
    o->powerup = p->currentPowerup;
    o->runtime_powerup = p->runtimePowerup;
    o->dead = Game::playerDead[0];
    o->defeated = p->defeatedFlag;
    o->transitioning = p->transitioningFlag;
    o->constrained = p->constrainedMovement;
    o->damage_cooldown = p->damageCooldown;
}

/* The tiles of the whole area as they are now, its entrances and views, what its file has in it, and who is there. */
static void read_map(void)
{
    SimShared &s = sim_shared;
    s.area_count = Stage::getAreaCount(Stage::stageGroup, Stage::stageID);
    s.door_count = s.view_count = s.object_count = s.actor_count = 0;
    memset(s.tiles, 0, sizeof(s.tiles));
    if (Scene::currentSceneID != SCENE_STAGE || Stage::stageLayout == NULL)
        return;
    for (u32 y = 0; y < SIM_MAP_H; y++)
        for (u32 x = 0; x < SIM_MAP_W; x++)
            s.tiles[y * SIM_MAP_W + x] = Stage::stageLayout->getTileBehavior(x * 16, y * 16, 0);
    for (u32 i = 0; i < Stage::stageBlocksElements[StageBlocks::ENTRANCES] && i < SIM_MAX_DOORS; i++) {
        const StageEntrance &e = Stage::stageBlocks.entrances[i];
        SimDoor d = { e.x, e.y, e.id, e.targetStageArea, e.targetEntrance, e.type, e.flags, e.viewID, 0, 0, 0 };
        const StagePath *path = e.flags & 8 ? Stage::getPath(e.targetStageIndex) : NULL;
        if (path) {
            const StagePathNode &end = Stage::stageBlocks.pathNodes[path->nodeOffset + (e.targetStageArea ? 0 : path->nodeCount - 1)];
            d.end_x = end.x;
            d.end_y = end.y;
        }
        s.doors[s.door_count++] = d;
    }
    for (u32 i = 0; i < Stage::stageBlocksElements[StageBlocks::VIEWS] && i < SIM_MAX_VIEWS; i++) {
        const StageView &v = Stage::stageBlocks.views[i];
        SimView view = { v.rect.x, v.rect.y, v.rect.width, v.rect.height, v.id };
        s.views[s.view_count++] = view;
    }
    for (u32 i = 0; i < Stage::stageBlocksElements[StageBlocks::OBJECTS] && i < SIM_MAX_OBJECTS; i++) {
        const StageObject &o = Stage::stageBlocks.objects[i];
        if (o.id >= sizeof(Stage::objectIDTable) / 2)
            break;
        SimObject object = { Stage::objectIDTable[o.id], (s16)(o.events[0] | o.events[1] << 8), o.x * 16, o.y * 16, o.settings };
        s.objects[s.object_count++] = object;
    }
    for (const Base *b = NULL; (b = ProcessManager::getNextObjectByType(OBJECT_ACTOR, b)) != NULL && s.actor_count < SIM_MAX_OBJECTS;) {
        const Actor *a = (const Actor *)b;
        SimObject object = { b->id, 0, a->position.x >> 12, -a->position.y >> 12, b->settings };
        s.actors[s.actor_count++] = object;
    }
}

struct Undrawn : Base {
    s32 skip() { return sim_shared.undrawn[id & 511] ? 1 : processRender(); }
};

void psp_input_poll(void)
{
    for (;;) {
        observe(&sim_shared.obs);
        to_host(SIM_FRAME);
        if (sim_shared.command == SIM_STEP)
            break;
        if (sim_shared.command == SIM_LAUNCH)
            g_launch_wanted = 1;
        if (sim_shared.command == SIM_READ_MAP)
            read_map();
    }
    bool drawn = !sim_shared.draft || Scene::currentSceneID != SCENE_STAGE || App::sleepControl & App::SWITCHING_SCENE;
    Game::renderProcess.executor = drawn ? (ProcessFunction)&Base::processRender : (ProcessFunction)&Undrawn::skip;
    uint16_t keys = 0;
    psp_bot_poll(&keys);
    g_keyinput = ~keys & 0x03FF;
    g_xy = ~keys & 0x2C00;
}

void psp_input_set_touch_mode(int, int, int) {}
u16 psp_pad_keyinput_read(void) { return g_keyinput; }
u16 psp_pad_xy_read(void) { return g_xy; }

void MIC_Init() {}
MICResult MIC_StartAutoSampling(const MICAutoParam *) { return MIC_RESULT_SUCCESS; }
MICResult MIC_StopAutoSampling() { return MIC_RESULT_SUCCESS; }
void *MIC_GetLastSamplingAddress() { return NULL; }

/* As on the PSP with a bot: the ring keeps the "not touched" samples that TP_RequestAutoSamplingStartAsync put there. */
void TP_Init() { g_tp_ring = NULL; g_tp_count = 0; g_tp_latest = 0; }
BOOL TP_GetUserInfo(TPCalibrateParam *c)
{
    memset(c, 0, sizeof(*c));
    c->xDotSize = c->yDotSize = 16;
    return 1;
}
void TP_SetCalibrateParam(const TPCalibrateParam *) {}
void TP_RequestAutoSamplingStartAsync(u16, u16, TPData *samples, u16 count)
{
    g_tp_ring = samples;
    g_tp_count = count;
    g_tp_latest = 0;
    if (samples && count > 0) memset(samples, 0, sizeof(TPData) * count);
}
void TP_WaitBusy(u32) {}
u32 TP_CheckError(u32) { return 0; }
s32 TP_GetLatestIndexInAuto() { return g_tp_latest; }
void TP_GetCalibratedPoint(TPData *point, const TPData *raw)
{
    point->x = raw->x >> 4;
    point->y = raw->y >> 4;
    point->touch = raw->touch;
    point->validity = raw->validity;
}

/* ---- The start: main() of psp_main.c ---- */

static __attribute__((used)) void boot(void)
{
    if (!psp_rom_init("nsmb") || !psp_rom_load_pc_assets())
        sceKernelExitGame();
    psp_sys_snapshot_initial_data();
    psp_bot_init("");
    psp_save_init("");
    psp_gx3d_init();
    psp_screen_init();
    psp_sys_start_game();
    sceKernelExitGame();
}

__attribute__((naked, section(".text.sim_entry"))) void sim_entry(void)
{
    __asm__("movl $sim_stack + %c0, %%esp\n andq $-16, %%rsp\n call boot\n ud2" : : "i"(sizeof(sim_stack)));
}

} /* extern "C" */

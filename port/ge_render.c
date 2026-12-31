/* Native PSP GE Core Renderer:
 *  - 16-bit GU_PSM_5650 triple-buffered framebuffer (480x272) with dithering
 *  - Double-buffered GE command lists (64-byte aligned, decoupled CPU + GE)
 *  - Double-buffered dynamic vertex arena in main RAM (vertices in RAM, never shared mid-frame)
 *  - 64-pixel-wide vertical striped clears (color + depth)
 *  - Per-phase microsecond profiler + crisp 8x8 OSD (R+SELECT toggle)
 */
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psp_ds_hw.hpp"
#include "psp_port.h"
#include "ds_gx3d.h"
#include "ge_internal.h"

/* Double-buffered GE command lists (512 KB each, 64-byte aligned). */
static unsigned int __attribute__((aligned(64))) g_list[2][131072];
/* Double-buffered dynamic vertex arena in main RAM (1 MB each, 64-byte aligned). */
#define VERT_ARENA_SIZE (1024u * 1024u)
static uint8_t __attribute__((aligned(64))) g_vert_arena[2][VERT_ARENA_SIZE];
static unsigned int g_vert_pos[2] = { 0, 0 };

static int g_buf_idx = 0;
/* Three framebuffers: one on screen, one waiting for the next vblank and one being drawn. A frame that takes a little
 * longer than a vblank then costs only that time, not a whole second vblank. */
static const uintptr_t k_fb_off[3] = { FBP0_OFF, FBP1_OFF, FBP2_OFF };
static int g_draw_fb = 0;
static uint32_t g_flip_vcount = 0; /* vblank count when the last finished frame was queued for display */
static int g_ge_ready = 0;
static int g_ge_pending = 0;

/* Profiler stats */
static uint32_t g_last_frame_us = 0;
static uint32_t g_fps_win_us = 0;
static uint32_t g_fps_frames = 0;
static uint32_t g_fps_tenths = 0;
static uint32_t g_cpu_us_avg = 0;
static uint32_t g_ge_us_avg = 0;
static uint32_t g_acc_cpu_us = 0;
static uint32_t g_acc_ge_us = 0;
static uint32_t g_acc_n = 0;
extern uint32_t g_prof_3d_us;
static int g_osd_valid = 0;
static uint32_t g_prof_after_swap_us = 0;

/* PSPLink sessions only (host0:): per-frame times, read from the PC to compare two builds frame by frame. */
#define FRAME_LOG_LEN 16384u
typedef struct { uint16_t work_us4, draw_us4, scene, vblanks; } FrameLogEntry; /* times in units of 4 us */
FrameLogEntry *g_frame_log = NULL;
static uint32_t g_frame_log_vcount = 0;

static int g_shot_wanted = 0;
void psp_ge_request_shot(void) { g_shot_wanted = 1; }

static void save_shot(uintptr_t fb_off)
{
    char path[300];
    g_shot_wanted = 0;
    snprintf(path, sizeof(path), "%sshot_%05u.raw", psp_base_dir(), (unsigned)psp_frame_count());
    sceGuSync(0, 0);
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return;
    static uint8_t line[BUF_W * 2 * 16] __attribute__((aligned(64)));
    const uint8_t *src = (const uint8_t *)sceGeEdramGetAddr() + fb_off + 0x40000000u;
    for (int y = 0; y < SCR_H; y += 16, src += sizeof(line)) {
        memcpy(line, src, sizeof(line));
        sceIoWrite(fd, line, sizeof(line));
    }
    sceIoClose(fd);
}

static uint16_t us4(uint32_t us) { return (uint16_t)(us > 262140u ? 65535u : us / 4u); }

/* Standard PSPSDK 4x4 Bayer dither matrix for 16-bit 5650 framebuffer */
static const ScePspIMatrix4 g_dither_mtx = {
    { -4,  0, -3,  1 },
    {  2, -2,  3, -1 },
    { -3,  1, -4,  0 },
    {  3, -1,  2, -2 }
};

/* PSPSDK fast 16-byte x 8-row texture swizzler (1 swizzle block = 1 GE texture cache line). */
void ge_swizzle_fast(uint8_t *out, const uint8_t *in, unsigned int byte_width, unsigned int height)
{
    unsigned int width_blocks = byte_width / 16u;
    unsigned int height_blocks = height / 8u;
    unsigned int src_pitch = (byte_width - 16u) / 4u;
    unsigned int src_row = byte_width * 8u;
    const uint8_t *ysrc = in;
    uint32_t *dst = (uint32_t *)out;

    for (unsigned int blocky = 0; blocky < height_blocks; blocky++) {
        const uint8_t *xsrc = ysrc;
        for (unsigned int blockx = 0; blockx < width_blocks; blockx++) {
            const uint32_t *src = (const uint32_t *)xsrc;
            for (unsigned int j = 0; j < 8u; j++) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = src[3];
                dst += 4;
                src += 4 + src_pitch;
            }
            xsrc += 16u;
        }
        ysrc += src_row;
    }
}

void *ge_alloc_verts(unsigned int bytes)
{
    unsigned int aligned = (bytes + 15u) & ~15u;
    if (g_vert_pos[g_buf_idx] + aligned > VERT_ARENA_SIZE)
        return NULL;
    void *p = &g_vert_arena[g_buf_idx][g_vert_pos[g_buf_idx]];
    g_vert_pos[g_buf_idx] += aligned;
    return p;
}

void ge_commit_verts(void *base, unsigned int used_bytes)
{
    if (!base) return;
    uintptr_t start = (uintptr_t)&g_vert_arena[g_buf_idx][0];
    uintptr_t off = (uintptr_t)base - start;
    unsigned int new_pos = (unsigned int)off + ((used_bytes + 15u) & ~15u);
    if (new_pos <= VERT_ARENA_SIZE)
        g_vert_pos[g_buf_idx] = new_pos;
}

void ge_sync_before_tex_mutate(void)
{
    /* g_ge_pending == 1 means previous frame's async GE list may still be reading textures/CLUTs.
     * Sync once before mutating any shared texture/CLUT buffer in-place, then mark as already synced (2). */
    if (g_ge_pending == 1) {
        sceGuSync(0, 0);
        g_ge_pending = 2;
    }
}

/* 64-pixel-wide vertical striped clear (maximizes GE memory controller bandwidth for 16-bit 5650). */
void ge_striped_clear(uint32_t abgr_color, uint16_t depth_val, int clear_color, int clear_depth)
{
    if (!clear_color && !clear_depth)
        return;

    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_DITHER);

    if (clear_depth) {
        sceGuEnable(GU_DEPTH_TEST);
        sceGuDepthFunc(GU_ALWAYS);
        sceGuDepthMask(GU_FALSE);
    } else {
        sceGuDisable(GU_DEPTH_TEST);
        sceGuDepthMask(GU_TRUE);
    }
    if (!clear_color) {
        sceGuPixelMask(0xFFFFFFFFu);
    } else {
        sceGuPixelMask(0x00000000u);
    }

    /* 480 / 64 = 7.5 -> 8 vertical stripes of 64 px wide (last stripe 32 px) */
    const int nstripes = 8;
    GeVtx2DCol *v = (GeVtx2DCol *)ge_alloc_verts((unsigned int)(nstripes * 2 * sizeof(GeVtx2DCol)));
    if (v) {
        for (int i = 0; i < nstripes; i++) {
            int x0 = i * 64;
            int x1 = x0 + 64;
            if (x1 > SCR_W) x1 = SCR_W;
            v[i * 2 + 0].color = abgr_color;
            v[i * 2 + 0].x = (int16_t)x0;
            v[i * 2 + 0].y = 0;
            v[i * 2 + 0].z = (int16_t)depth_val;
            v[i * 2 + 1].color = abgr_color;
            v[i * 2 + 1].x = (int16_t)x1;
            v[i * 2 + 1].y = SCR_H;
            v[i * 2 + 1].z = (int16_t)depth_val;
        }
        sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, nstripes * 2, NULL, v);
    }

    sceGuPixelMask(0x00000000u);
    sceGuEnable(GU_DITHER);
    sceGuDepthFunc(GU_LEQUAL);
}

void ge_draw_rect(int x0, int y0, int x1, int y1, uint32_t abgr_color)
{
    if (x1 <= x0 || y1 <= y0) return;
    GeVtx2DCol *v = (GeVtx2DCol *)ge_alloc_verts(2 * sizeof(GeVtx2DCol));
    if (!v) return;
    v[0].color = abgr_color; v[0].x = (int16_t)x0; v[0].y = (int16_t)y0; v[0].z = 0;
    v[1].color = abgr_color; v[1].x = (int16_t)x1; v[1].y = (int16_t)y1; v[1].z = 0;
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, NULL, v);
}

/* Minimal 5x7 ASCII bitmap font for crisp profiler OSD (zero external files). */
static const uint8_t k_font5x7[96][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},{0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
    {0x7C,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7F,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x08,0x04,0x08,0x10,0x08},{0x00,0x00,0x00,0x00,0x00},
};

/* The OSD text only changes twice a second, so its vertices are kept: one sprite per vertical run of pixels.
 * Three buffers, because the GE may still be reading the last two. */
#define OSD_MAX_V 2048
static GeVtx2DCol g_osd_v[3][OSD_MAX_V] __attribute__((aligned(64)));
static int g_osd_buf = 0, g_osd_nv = 0;

static void osd_build(int x, int y, uint32_t abgr_color, const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;

    g_osd_buf = (g_osd_buf + 1) % 3;
    GeVtx2DCol *v = g_osd_v[g_osd_buf];
    int nv = 0;
    for (int i = 0; i < len; i++, x += 6) {
        int ch = (unsigned char)buf[i] - 32;
        if (ch < 0 || ch >= 96) continue;
        for (int c = 0; c < 5; c++) {
            uint32_t bits = k_font5x7[ch][c];
            for (int r = 0; r < 7; r++) {
                if (!(bits & (1u << r))) continue;
                int r0 = r;
                while (r < 7 && (bits & (1u << r))) r++;
                if (nv + 2 > OSD_MAX_V) break;
                v[nv++] = (GeVtx2DCol){ abgr_color, (int16_t)(x + c), (int16_t)(y + r0), 0 };
                v[nv++] = (GeVtx2DCol){ abgr_color, (int16_t)(x + c + 1), (int16_t)(y + r), 0 };
            }
        }
    }
    g_osd_nv = nv;
    sceKernelDcacheWritebackRange(v, (unsigned int)nv * sizeof(GeVtx2DCol) + 63u);
}

static void osd_draw(void)
{
    if (g_osd_nv == 0) return;
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, g_osd_nv, NULL, g_osd_v[g_osd_buf]);
}

void psp_ge_init(void)
{
    if (g_ge_ready)
        return;

    sceGuInit();
    sceGuStart(GU_DIRECT, g_list[0]);
    sceGuDrawBuffer(GU_PSM_5650, (void *)FBP0_OFF, BUF_W);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)FBP1_OFF, BUF_W);
    sceGuDepthBuffer((void *)ZBP_OFF, BUF_W);
    sceGuOffset(2048 - (SCR_W / 2), 2048 - (SCR_H / 2));
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuDepthRange(0, 65535);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDepthFunc(GU_LEQUAL);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuFrontFace(GU_CCW);
    sceGuShadeModel(GU_SMOOTH);
    sceGuSetDither(&g_dither_mtx);
    sceGuEnable(GU_DITHER);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_BLEND);
    sceGuFinish();
    sceGuSync(0, 0);

    /* Clear all 5650 framebuffers to black so leftover boot debug-screen VRAM never flashes. */
    g_buf_idx = 0;
    g_vert_pos[0] = 0;
    sceGuStart(GU_SEND, g_list[0]);
    sceGuDrawBufferList(GU_PSM_5650, (void *)FBP1_OFF, BUF_W);
    ge_striped_clear(0xFF000000u, 65535, 1, 0);
    sceGuDrawBufferList(GU_PSM_5650, (void *)FBP2_OFF, BUF_W);
    ge_striped_clear(0xFF000000u, 65535, 1, 0);
    sceGuDrawBufferList(GU_PSM_5650, (void *)FBP0_OFF, BUF_W);
    ge_striped_clear(0xFF000000u, 65535, 1, 1);
    int init_lb = sceGuFinish();
    if (g_vert_pos[0] > 0)
        sceKernelDcacheWritebackRange(g_vert_arena[0], (g_vert_pos[0] + 63u) & ~63u);
    if (init_lb > 0)
        sceKernelDcacheWritebackRange(g_list[0], ((unsigned int)init_lb + 63u) & ~63u);
    sceGuSendList(GU_TAIL, g_list[0], NULL);
    sceGuSync(0, 0);
    g_vert_pos[0] = 0;

    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);

    ge_2d_init();
    ge_3d_init();
    if (strncmp(psp_base_dir(), "host", 4) == 0)
        g_frame_log = (FrameLogEntry *)calloc(FRAME_LOG_LEN, sizeof(FrameLogEntry));

    g_buf_idx = 0;
    g_draw_fb = 2; /* 1 is on screen */
    g_ge_pending = 0;
    g_ge_ready = 1;
    g_last_frame_us = sceKernelGetSystemTimeLow();
    g_fps_win_us = g_last_frame_us;
    psp_log("GE: initialized 480x272 GU_PSM_5650 triple-buffered + dither + 64px striped clears\n");
}

void psp_ge_shutdown(void)
{
    if (!g_ge_ready)
        return;
    sceGuSync(0, 0);
    sceGuTerm();
    g_ge_ready = 0;
}

/* Minigames with 3D on both screens: the DS draws one screen per frame and captures it, and the sub engine shows that
 * capture on the other screen, as a bitmap in background 2 or as bitmap sprites. */
static int sub_shows_capture(void)
{
    if (!(*(const volatile uint32_t *)(g_ds_io + 0x64) & 0x80000000u)) /* DISPCAPCNT */
        return 0;
    uint32_t dispcnt = *(const volatile uint32_t *)(g_ds_io + 0x1000);
    uint16_t bg2cnt = *(const volatile uint16_t *)(g_ds_io + 0x100C);
    if ((dispcnt & 0x400u) && (dispcnt & 7u) == 5 && (bg2cnt & 0x84u) == 0x84u)
        return 1;
    return (dispcnt & 0x1000u) && (*(const uint16_t *)(g_ds_oam + 0x400) & 0xC00u) == 0xC00u;
}

/* The capture is what the main engine drew at this very place one frame ago, so it is still in the last framebuffer. */
static void copy_from_last_frame(int x, int y, int w, int h)
{
    enum { STRIP = 32 };
    int n = 2 * ((w + STRIP - 1) / STRIP);
    GeVtx2DTex *v = (GeVtx2DTex *)ge_alloc_verts((unsigned int)n * sizeof(GeVtx2DTex));
    if (!v) return;
    int nv = 0;
    for (int sx = x; sx < x + w; sx += STRIP) {
        int ex = sx + STRIP < x + w ? sx + STRIP : x + w;
        v[nv++] = (GeVtx2DTex){ (int16_t)sx, (int16_t)y, 0xFFFFFFFFu, (int16_t)sx, (int16_t)y, 0 };
        v[nv++] = (GeVtx2DTex){ (int16_t)ex, (int16_t)(y + h), 0xFFFFFFFFu, (int16_t)ex, (int16_t)(y + h), 0 };
    }
    ge_commit_verts(v, (unsigned int)nv * sizeof(GeVtx2DTex));
    sceGuScissor(x, y, w, h);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_DITHER);    /* dithered already */
    sceGuTexMode(GU_PSM_5650, 0, 0, GU_FALSE);
    sceGuTexImage(0, 512, 512, BUF_W, (uint8_t *)sceGeEdramGetAddr() + k_fb_off[(g_draw_fb + 2) % 3]);
    sceGuTexFlush();
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, nv, NULL, v);
    sceGuEnable(GU_DITHER);
}

void psp_ge_render_frame(void)
{
    if (!g_ge_ready)
        return;

    uint32_t t_start = sceKernelGetSystemTimeLow();
    g_prof_3d_us = 0;
    const PspScreenState *st = psp_screen_state();

    /* Reset current dynamic vertex arena (safe: previous frame using this slot already synced). */
    g_vert_pos[g_buf_idx] = 0;

    /* True decoupled double-buffered command list:
     * Record frame N completely into g_list[g_buf_idx] (GU_SEND) targeting back buffer g_draw_fb
     * WHILE the GE finishes rendering frame N-1 from g_list[1-g_buf_idx] into the previous framebuffer! */
    uintptr_t draw_off = k_fb_off[g_draw_fb];
    sceGuStart(GU_SEND, g_list[g_buf_idx]);
    sceGuDrawBufferList(GU_PSM_5650, (void *)draw_off, BUF_W);
    sceGuDepthBuffer((void *)ZBP_OFF, BUF_W);
    sceGuOffset(2048 - (SCR_W / 2), 2048 - (SCR_H / 2));
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuDepthRange(0, 65535);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_DITHER);

    /* 64-pixel vertical striped clear of color + depth */
    ge_striped_clear(0xFF000000u, 65535, 1, 1);

    /* Determine which DS engine(s) to display on PSP's 480x272 screen */
    uint16_t powcnt1 = *(const volatile uint16_t *)(g_ds_io + 0x304);
    int main_on_top = (powcnt1 & 0x8000u) != 0;
    int top_eng = main_on_top ? 0 : 1;
    int bot_eng = main_on_top ? 1 : 0;

    if (st->both_screens) {
        /* Minigames: show both DS screens side-by-side (240x180 each, centered vertically) */
        int sw = 240, sh = 180;
        int sy = (SCR_H - sh) / 2;
        int captured = sub_shows_capture();
        for (int bottom = 0; bottom < 2; bottom++) {
            int eng = bottom ? bot_eng : top_eng;
            if (eng == 1 && captured)
                copy_from_last_frame(bottom * 240, sy, sw, sh);
            else
                ge_2d_render_engine(eng, bottom * 240, sy, sw, sh, 256.0f, 0.0f, 0, eng == 0, 256.0f);
        }
    } else if (psp_input_sub_peek()) {
        /* User toggled Sub-screen peek (L+SELECT): show bottom screen full-height centered */
        int sw = 362, sh = SCR_H;
        int sx = (SCR_W - sw) / 2;
        ge_2d_render_engine(bot_eng, sx, 0, sw, sh, 256.0f, 0.0f, 0, bot_eng == 0, 256.0f);
    } else if (st->bottom_focus) {
        if (psp_tas_force_43()) {
            int sw = 362, sx = (SCR_W - sw) / 2;
            ge_2d_render_engine(bot_eng, sx, 0, sw, SCR_H, 256.0f, 0.0f,
                                st->narrow_layers, bot_eng == 0, 256.0f);
        } else {
            /* Menus on bottom screen (Title menu, File Select, Options, Save): fill 480x272 widescreen */
            ge_2d_render_engine(bot_eng, 0, 0, SCR_W, SCR_H, st->top_width, st->top_shift,
                                st->narrow_layers, bot_eng == 0, st->game_width);
        }
    } else {
        if (psp_tas_force_43()) {
            int sw = 362, sx = (SCR_W - sw) / 2;
            ge_2d_render_engine(top_eng, sx, 0, sw, SCR_H, 256.0f, 0.0f,
                                st->narrow_layers, top_eng == 0, 256.0f);
        } else {
            /* Primary widescreen gameplay / World Map / Intro: full 480x272 (16:9)! */
            ge_2d_render_engine(top_eng, 0, 0, SCR_W, SCR_H, st->top_width, st->top_shift,
                                st->narrow_layers, top_eng == 0, st->game_width);
        }
    }

    /* Draw touch cursor if visible (minigames / sub-screen peek) */
    int cx = 0, cy = 0, cvis = 0, cdown = 0;
    psp_input_get_cursor(&cx, &cy, &cvis, &cdown);
    if (cvis) {
        int px, py;
        if (st->both_screens) {
            px = 240 + (cx * 240) / 256;
            py = (SCR_H - 180) / 2 + (cy * 180) / 192;
        } else {
            int sw = 362;
            int sx = (SCR_W - sw) / 2;
            px = sx + (cx * sw) / 256;
            py = (cy * SCR_H) / 192;
        }
        uint32_t col = cdown ? 0xFF0040FFu : 0xFF00FFFFu;
        ge_draw_rect(px - 4, py - 1, px + 5, py + 2, col);
        ge_draw_rect(px - 1, py - 4, px + 2, py + 5, col);
    }

    /* Compact FPS / Profiler OSD at bottom-left (never covers top HUD; toggle with R+SELECT) */
    if (psp_input_osd_enabled()) {
        sceGuScissor(0, 0, SCR_W, SCR_H);
        sceGuDisable(GU_BLEND);
        sceGuDisable(GU_ALPHA_TEST);
        sceGuDisable(GU_DEPTH_TEST);
        ge_draw_rect(2, SCR_H - 13, (psp_tas_active() || psp_bot_active()) ? 360 : 276, SCR_H - 2, 0xA0000000u);
        if (!g_osd_valid) {
            g_osd_valid = 1;
            if (psp_tas_active()) {
                osd_build(5, SCR_H - 11, 0xFF00FFFFu, "NSMB b%d %u.%ufps CPU:%u.%ums TAS f=%u",
                          NSMB_PSP_BUILD_NUM,
                          (unsigned)(g_fps_tenths / 10u), (unsigned)(g_fps_tenths % 10u),
                          (unsigned)(g_cpu_us_avg / 1000u), (unsigned)((g_cpu_us_avg / 100u) % 10u),
                          (unsigned)psp_tas_frame());
            } else if (psp_bot_active()) {
                char btxt[48];
                psp_bot_osd_text(btxt, sizeof(btxt));
                osd_build(5, SCR_H - 11, 0xFF00FFFFu, "NSMB b%d %u.%ufps CPU:%u.%ums %s",
                          NSMB_PSP_BUILD_NUM,
                          (unsigned)(g_fps_tenths / 10u), (unsigned)(g_fps_tenths % 10u),
                          (unsigned)(g_cpu_us_avg / 1000u), (unsigned)((g_cpu_us_avg / 100u) % 10u),
                          btxt);
            } else {
                osd_build(5, SCR_H - 11, 0xFF00FF80u, "NSMB b%d %u.%ufps CPU:%u.%ums GE:%u.%ums %dMHz",
                          NSMB_PSP_BUILD_NUM,
                          (unsigned)(g_fps_tenths / 10u), (unsigned)(g_fps_tenths % 10u),
                          (unsigned)(g_cpu_us_avg / 1000u), (unsigned)((g_cpu_us_avg / 100u) % 10u),
                          (unsigned)(g_ge_us_avg / 1000u), (unsigned)((g_ge_us_avg / 100u) % 10u),
                          psp_cpu_mhz());
            }
        }
        osd_draw();
    }

    /* Flush vertex arena & command list written by CPU so PSP GE reads coherent RAM! */
    int list_bytes = sceGuFinish();
    if (g_vert_pos[g_buf_idx] > 0) {
        if (g_vert_pos[g_buf_idx] > 16384u) /* more than the whole cache */
            sceKernelDcacheWritebackAll();
        else
            sceKernelDcacheWritebackRange(g_vert_arena[g_buf_idx], (g_vert_pos[g_buf_idx] + 63u) & ~63u);
    }
    if (list_bytes > 0) {
        sceKernelDcacheWritebackRange(g_list[g_buf_idx], ((unsigned int)list_bytes + 63u) & ~63u);
    }

    uint32_t t_submit = sceKernelGetSystemTimeLow();

    /* Wait for PREVIOUS frame's GE list (if not already synced) to finish, queue it for the next VBlank,
     * then immediately enqueue THIS frame's command list asynchronously on the GE! */
    if (g_ge_pending == 1) {
        sceGuSync(0, 0);
    }
    uint32_t t_ge_done = sceKernelGetSystemTimeLow();
    FrameLogEntry *fl = (g_frame_log && psp_frame_count() < FRAME_LOG_LEN) ? &g_frame_log[psp_frame_count()] : NULL;
    if (fl) {
        fl->work_us4 = us4(t_submit - g_prof_after_swap_us);
        fl->draw_us4 = us4(t_submit - t_start);
        fl->scene = st->scene;
    }

    /* The frame queued last time must be on screen first: then the one before it is free to draw into. */
    if (g_ge_pending == 0 || sceDisplayGetVcount() == g_flip_vcount)
        sceDisplayWaitVblankStart();
    if (g_ge_pending != 0) {
        sceDisplaySetFrameBuf((void *)((uintptr_t)sceGeEdramGetAddr() + k_fb_off[(g_draw_fb + 2) % 3]),
                              BUF_W, PSP_DISPLAY_PIXEL_FORMAT_565, PSP_DISPLAY_SETBUF_NEXTFRAME);
        g_flip_vcount = sceDisplayGetVcount();
    }

    if (fl) {
        uint32_t vc = sceDisplayGetVcount();
        fl->vblanks = (uint16_t)(vc - g_frame_log_vcount);
        g_frame_log_vcount = vc;
    }

    sceGuSendList(GU_TAIL, g_list[g_buf_idx], NULL);
    if (g_shot_wanted)
        save_shot(draw_off);

    g_buf_idx ^= 1;
    g_draw_fb = (g_draw_fb + 1) % 3;
    g_ge_pending = 1;

    /* Update rolling profiler stats */
    uint32_t cpu_us = t_submit - g_prof_after_swap_us; /* everything: game, sound and drawing */
    uint32_t ge_us  = t_ge_done - t_submit;
    g_acc_cpu_us += cpu_us;
    g_acc_ge_us  += ge_us;
    g_acc_n++;
    g_fps_frames++;

    uint32_t now = sceKernelGetSystemTimeLow();
    g_prof_after_swap_us = now;
    uint32_t win = now - g_fps_win_us;
    if (win >= 500000u) {
        g_fps_tenths = (g_fps_frames * 10000000u) / win;
        if (g_acc_n > 0) {
            g_cpu_us_avg = g_acc_cpu_us / g_acc_n;
            g_ge_us_avg  = g_acc_ge_us / g_acc_n;
        }
        g_osd_valid = 0;
        g_fps_win_us = now;
        g_fps_frames = 0;
        g_acc_cpu_us = 0;
        g_acc_ge_us = 0;
        g_acc_n = 0;
    }
    g_last_frame_us = now;
}

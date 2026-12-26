#pragma once
/* Internal shared definitions for native PSP GE renderer (ge_render.c, ge_2d.c, ge_3d.c). */
#include <stdint.h>
#include <pspgu.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCR_W      480
#define SCR_H      272
#define BUF_W      512
#define FBP0_OFF   0u
#define FBP1_OFF   ((unsigned int)(BUF_W * SCR_H * 2)) /* 278,528 bytes (5650) */
#define ZBP_OFF    ((unsigned int)(BUF_W * SCR_H * 4)) /* 557,056 bytes (16-bit depth) */
#define VRAM_FREE_OFF ((unsigned int)(BUF_W * SCR_H * 6)) /* 835,584 bytes -> ~1.2 MB free eDRAM */
#define VRAM_TOTAL    (2u * 1024u * 1024u)

/* Compact 2D vertex formats (non-indexed, RAM-resident per PSPBench rules) */
typedef struct {
    int16_t  u, v;
    uint32_t color; /* 0xAABBGGRR */
    int16_t  x, y, z;
} GeVtx2DTex;

typedef struct {
    uint32_t color; /* 0xAABBGGRR */
    int16_t  x, y, z;
} GeVtx2DCol;

/* Fast 16-byte x 8-row PSP texture swizzler */
void ge_swizzle_fast(uint8_t *out, const uint8_t *in, unsigned int byte_width, unsigned int height);

/* Convert DS 15-bit BGR555 -> PSP ABGR1555 (bit 15 = alpha) */
static inline uint16_t ds_col555_to_5551(uint16_t c, int opaque)
{
    return (uint16_t)((c & 0x7FFFu) | (opaque ? 0x8000u : 0u));
}

/* Convert DS 15-bit BGR555 -> PSP 0xAABBGGRR */
static inline uint32_t ds_col555_to_abgr(uint16_t c, uint8_t a)
{
    uint32_t r = (c & 0x1Fu); r = (r << 3) | (r >> 2);
    uint32_t g = ((c >> 5) & 0x1Fu); g = (g << 3) | (g >> 2);
    uint32_t b = ((c >> 10) & 0x1Fu); b = (b << 3) | (b >> 2);
    return ((uint32_t)a << 24) | (b << 16) | (g << 8) | r;
}

/* Per-frame scratch vertex arena (double-buffered so GE never reads overwritten vertices!). */
void *ge_alloc_verts(unsigned int bytes);
void  ge_commit_verts(void *base, unsigned int used_bytes);
/* Sync previous async GE list before mutating shared texture/CLUT RAM in-place (real-HW race guard). */
void  ge_sync_before_tex_mutate(void);

/* Striped 64-pixel-wide vertical clear (color and/or depth). */
void ge_striped_clear(uint32_t abgr_color, uint16_t depth_val, int clear_color, int clear_depth);

/* Draw a colored 2D rectangle (screen coordinates). */
void ge_draw_rect(int x0, int y0, int x1, int y1, uint32_t abgr_color);

/* Draw tiny built-in bitmap text for FPS / profiler OSD. */
void ge_osd_printf(int x, int y, uint32_t abgr_color, const char *fmt, ...);

/* Sub-renderers */
void ge_2d_init(void);
void ge_2d_render_engine(int eng, int dst_x, int dst_y, int dst_w, int dst_h,
                         float view_w, float shift_x, uint32_t narrow_layers,
                         int render_3d_bg0, float game_w_3d);

void ge_3d_init(void);
void ge_3d_render(int dst_x, int dst_y, int dst_w, int dst_h,
                  float view_w, float game_w, float shift_x);

#ifdef __cplusplus
}
#endif

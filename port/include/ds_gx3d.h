#pragma once
/* Captured Nintendo DS 3D frame geometry (produced by ds_gx3d.cpp, rendered by ge_3d.c).
 * Uses PSP-friendly float32 clip/NDC coordinates and 0xAABBGGRR vertex colors (zero doubles!). */
#include <stdint.h>
#include "ds_gxlist.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DS3D_MAX_VERTS  16384
#define DS3D_MAX_DRAWS  2048
#define DS3D_MAX_LISTS  256
#define DS3D_MAX_MTXS   1024

/* Single pre-transformed vertex ready for PSP GE 3D submission.
 * Note: x,y,z are in DS clip-space (-w..+w) with w kept so ge_3d.c can clip against near plane
 * and project cleanly to PSP 480x272 screen space (avoids PSP GE's 4096-px guard-band drop!). */
typedef struct {
    float x, y, z, w;
    float u, v;       /* texels (0..texW, 0..texH) */
    uint32_t color;   /* 0xAABBGGRR; the alpha comes from the draw (poly_attr) */
    uint32_t flags;   /* DS3D_FLAG_*: which clip planes this vertex is outside of */
} __attribute__((aligned(16))) Ds3dVert;

#define DS3D_FLAG_NEAR    0x00004040u /* behind the near plane (z + w < 0), or w too small to divide by */

typedef struct {
    uint32_t first_vert;
    uint16_t num_verts;
    uint8_t  prim_type;    /* 0=TRIS, 1=QUADS, 2=TRI_STRIP, 3=QUAD_STRIP */
    uint8_t  cull_mode;    /* 0=ALL, 1=FRONT, 2=BACK, 3=NONE */
    uint32_t tex_param;    /* raw DS GX_TexImageParam */
    uint32_t pltt_base;    /* raw DS GX_TexPlttBase */
    uint32_t poly_attr;    /* raw DS GX_PolygonAttr (alpha, mode, depth, fog) */
    uint8_t  vp_x0, vp_y0, vp_x1, vp_y1;
    uint8_t  is_translucent;
    uint8_t  depth_equal;
    uint8_t  xlu_depth_write;
    uint8_t  invisible;    /* every vertex is outside the same plane */
    int32_t  list;         /* index into the scene's lists, or -1: num_verts vertices from first_vert */
} Ds3dDraw;

/* A converted display list with everything the GE needs to transform and light it. */
typedef struct {
    float    proj[16];            /* DS projection matrix, row vectors */
    const GxBatch *batches;       /* they and their vertices outlive the scene, the GxList itself may not */
    uint32_t num_batches;
    uint32_t first_mtx;           /* scene's mtxs: one per key of the list */
    uint8_t  color_mode;          /* GXL_* */
    uint8_t  num_lights;
    float    uv_scale[2], uv_offset[2]; /* stored u16 to texels: texel = value * scale + offset */
    uint32_t color;               /* GXL_UNIFORM */
    uint32_t emissive, diffuse;   /* GXL_LIT, 0x00BBGGRR */
    float    light_dir[4][3];     /* towards the light */
    uint32_t light_color[4];
} __attribute__((aligned(16))) Ds3dList;

typedef struct {
    uint32_t num_verts;
    uint32_t num_draws;
    uint32_t num_lists, num_mtxs;
    int32_t  min_w, max_w; /* range over the vertices in front of the near plane, as float bits; min > max if none */
    float    min_z, max_z;
    uint32_t clear_color;  /* raw DS REG_CLEAR_COLOR */
    uint16_t clear_depth;  /* raw DS REG_CLEAR_DEPTH */
    uint16_t disp3dcnt;    /* raw DS REG_DISP3DCNT */
    uint8_t  alpha_ref;
    uint8_t  valid;
    uint8_t  manual_sort;
    uint8_t  w_buffer;
    Ds3dVert verts[DS3D_MAX_VERTS] __attribute__((aligned(64))); /* whole cache lines, see ds_new_cache_line */
    Ds3dDraw draws[DS3D_MAX_DRAWS];
    Ds3dList lists[DS3D_MAX_LISTS];
    float    mtxs[DS3D_MAX_MTXS][16] __attribute__((aligned(64))); /* GE units to DS view space, row vectors */
} Ds3dScene;

/* Gives the 64-byte cache line at p to the CPU without reading it from memory first: only for a line that is about
 * to be overwritten (its old contents are lost). */
static inline void ds_new_cache_line(void *p)
{
    __asm__ volatile("cache 0x18, 0(%0)" : : "r"(p) : "memory");
}

/* Double-buffered 3D scene: game builds into front, SwapBuffers flips to renderable scene. */
const Ds3dScene *psp_gx3d_get_scene(void);

#ifdef __cplusplus
}
#endif

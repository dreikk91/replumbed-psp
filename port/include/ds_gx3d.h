#pragma once
/* Captured Nintendo DS 3D frame geometry (produced by ds_gx3d.cpp, rendered by ge_3d.c).
 * Uses PSP-friendly float32 clip/NDC coordinates and 0xAABBGGRR vertex colors (zero doubles!). */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DS3D_MAX_VERTS  16384
#define DS3D_MAX_DRAWS  2048

/* Single pre-transformed vertex ready for PSP GE 3D submission.
 * Note: x,y,z are in DS clip-space (-w..+w) with w kept so ge_3d.c can clip against near plane
 * and project cleanly to PSP 480x272 screen space (avoids PSP GE's 4096-px guard-band drop!). */
typedef struct {
    float x, y, z, w;
    float u, v;       /* texels (0..texW, 0..texH) */
    uint32_t color;   /* 0xAABBGGRR */
} Ds3dVert;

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
    uint8_t  pad;
} Ds3dDraw;

typedef struct {
    uint32_t num_verts;
    uint32_t num_draws;
    uint32_t clear_color;  /* raw DS REG_CLEAR_COLOR */
    uint16_t clear_depth;  /* raw DS REG_CLEAR_DEPTH */
    uint16_t disp3dcnt;    /* raw DS REG_DISP3DCNT */
    uint8_t  alpha_ref;
    uint8_t  valid;
    uint8_t  manual_sort;
    uint8_t  w_buffer;
    Ds3dVert verts[DS3D_MAX_VERTS];
    Ds3dDraw draws[DS3D_MAX_DRAWS];
} Ds3dScene;

/* Double-buffered 3D scene: game builds into front, SwapBuffers flips to renderable scene. */
const Ds3dScene *psp_gx3d_get_scene(void);

#ifdef __cplusplus
}
#endif

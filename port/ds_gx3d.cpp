/* Native PSP implementation of the Nintendo DS 3D Geometry Engine (GXFIFO, G3_*, G3X_*, G3i_*).
 * Decodes DS packed FIFO commands & direct G3_COMMAND writes into a clean double-buffered
 * Ds3dScene (pure 32-bit float math, zero doubles, 0xAABBGGRR colors, precomputed DS lighting). */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "Nitro/Gx.hpp"
#include "Nitro/GxInternal.hpp"
#include "Nitro/Mi.hpp"
#include "psp_ds_hw.hpp"
#include "psp_port.h"
#include "ds_gx3d.h"

#define FX_TO_F (1.0f / 4096.0f)

/* Double-buffered scenes: g_build_idx is written by game, 1 - g_build_idx is drawn by PSP GE. */
static Ds3dScene g_scenes[2];
static int g_build_idx = 0;

/* Matrix stacks (4x4 column-major / DS row-major: DS transforms row-vector v * M) */
struct Mat4 { float m[16]; };

static int g_mtx_mode = 0;
static Mat4 g_proj_mtx;
static Mat4 g_pos_mtx;
static Mat4 g_vec_mtx;
static Mat4 g_tex_mtx;
static Mat4 g_clip_mtx;
static int  g_clip_dirty = 1;

static Mat4 g_proj_stack[2];
static int  g_proj_sp = 0;
static Mat4 g_pos_stack[32];
static Mat4 g_vec_stack[32];
static int  g_pv_sp = 0;

/* Current GX vertex / material / lighting state */
static float g_cur_vx = 0.0f, g_cur_vy = 0.0f, g_cur_vz = 0.0f;
static float g_cur_s = 0.0f, g_cur_t = 0.0f;
static float g_cur_raw_s = 0.0f, g_cur_raw_t = 0.0f;
static uint32_t g_cur_color = 0xFFFFFFFFu; /* 0xAABBGGRR */

static uint32_t g_poly_attr_next = 0x001F00C0u; /* alpha=31, cull=NONE */
static uint32_t g_poly_attr_cur  = 0x001F00C0u;
static uint32_t g_tex_param = 0;
static uint32_t g_pltt_base = 0;
static uint8_t  g_vp_x0 = 0, g_vp_y0 = 0, g_vp_x1 = 255, g_vp_y1 = 191;

static float g_mat_diff[3] = { 1.0f, 1.0f, 1.0f };
static float g_mat_amb[3]  = { 0.0f, 0.0f, 0.0f };
static float g_mat_spec[3] = { 0.0f, 0.0f, 0.0f };
static float g_mat_emi[3]  = { 0.0f, 0.0f, 0.0f };
static float g_light_dir[4][3];
static float g_light_col[4][3];

static int g_in_prim = 0;
static int g_cur_draw_idx = -1;

/* Packed GXFIFO command state machine */
static uint32_t g_fifo_cmds = 0;
static uint8_t  g_cur_cmd = 0;
static int      g_param_need = 0;
static int      g_param_got = 0;
static uint32_t g_params[32];

/* ---- Matrix math (DS row-vector: out = a * b) ---- */
static void mat_ident(Mat4* m)
{
    memset(m->m, 0, sizeof(m->m));
    m->m[0] = m->m[5] = m->m[10] = m->m[15] = 1.0f;
}

static void mat_mul(Mat4* out, const Mat4* a, const Mat4* b)
{
    Mat4 r;
    for (int row = 0; row < 4; row++) {
        float a0 = a->m[row * 4 + 0], a1 = a->m[row * 4 + 1];
        float a2 = a->m[row * 4 + 2], a3 = a->m[row * 4 + 3];
        r.m[row * 4 + 0] = a0 * b->m[0] + a1 * b->m[4] + a2 * b->m[8]  + a3 * b->m[12];
        r.m[row * 4 + 1] = a0 * b->m[1] + a1 * b->m[5] + a2 * b->m[9]  + a3 * b->m[13];
        r.m[row * 4 + 2] = a0 * b->m[2] + a1 * b->m[6] + a2 * b->m[10] + a3 * b->m[14];
        r.m[row * 4 + 3] = a0 * b->m[3] + a1 * b->m[7] + a2 * b->m[11] + a3 * b->m[15];
    }
    *out = r;
}

/* In-place fast left-multipliers for DS row-vector transforms (out = M * out) */
static inline void mat_scale_left(Mat4* out, float sx, float sy, float sz)
{
    float* m = out->m;
    m[0] *= sx; m[1] *= sx; m[2]  *= sx; m[3]  *= sx;
    m[4] *= sy; m[5] *= sy; m[6]  *= sy; m[7]  *= sy;
    m[8] *= sz; m[9] *= sz; m[10] *= sz; m[11] *= sz;
}

static inline void mat_trans_left(Mat4* out, float tx, float ty, float tz)
{
    float* m = out->m;
    m[12] += tx * m[0] + ty * m[4] + tz * m[8];
    m[13] += tx * m[1] + ty * m[5] + tz * m[9];
    m[14] += tx * m[2] + ty * m[6] + tz * m[10];
    m[15] += tx * m[3] + ty * m[7] + tz * m[11];
}

static void mat_mul_4x3_left(Mat4* out, const uint32_t* p)
{
    const float* b = out->m;
    Mat4 r;
    for (int row = 0; row < 3; row++) {
        float a0 = (float)(int32_t)p[row * 3 + 0] * FX_TO_F;
        float a1 = (float)(int32_t)p[row * 3 + 1] * FX_TO_F;
        float a2 = (float)(int32_t)p[row * 3 + 2] * FX_TO_F;
        r.m[row * 4 + 0] = a0 * b[0] + a1 * b[4] + a2 * b[8];
        r.m[row * 4 + 1] = a0 * b[1] + a1 * b[5] + a2 * b[9];
        r.m[row * 4 + 2] = a0 * b[2] + a1 * b[6] + a2 * b[10];
        r.m[row * 4 + 3] = a0 * b[3] + a1 * b[7] + a2 * b[11];
    }
    float t0 = (float)(int32_t)p[9]  * FX_TO_F;
    float t1 = (float)(int32_t)p[10] * FX_TO_F;
    float t2 = (float)(int32_t)p[11] * FX_TO_F;
    r.m[12] = t0 * b[0] + t1 * b[4] + t2 * b[8]  + b[12];
    r.m[13] = t0 * b[1] + t1 * b[5] + t2 * b[9]  + b[13];
    r.m[14] = t0 * b[2] + t1 * b[6] + t2 * b[10] + b[14];
    r.m[15] = t0 * b[3] + t1 * b[7] + t2 * b[11] + b[15];
    *out = r;
}

static void mat_mul_3x3_left(Mat4* out, const uint32_t* p)
{
    const float* b = out->m;
    float r[12];
    for (int row = 0; row < 3; row++) {
        float a0 = (float)(int32_t)p[row * 3 + 0] * FX_TO_F;
        float a1 = (float)(int32_t)p[row * 3 + 1] * FX_TO_F;
        float a2 = (float)(int32_t)p[row * 3 + 2] * FX_TO_F;
        r[row * 4 + 0] = a0 * b[0] + a1 * b[4] + a2 * b[8];
        r[row * 4 + 1] = a0 * b[1] + a1 * b[5] + a2 * b[9];
        r[row * 4 + 2] = a0 * b[2] + a1 * b[6] + a2 * b[10];
        r[row * 4 + 3] = a0 * b[3] + a1 * b[7] + a2 * b[11];
    }
    memcpy(out->m, r, sizeof(r));
}

static inline void update_clip(void)
{
    if (g_clip_dirty) {
        mat_mul(&g_clip_mtx, &g_pos_mtx, &g_proj_mtx);
        g_clip_dirty = 0;
    }
}

static inline uint32_t rgb555_to_abgr(uint16_t c, uint8_t a)
{
    uint32_t r = (c & 0x1Fu); r = (r << 3) | (r >> 2);
    uint32_t g = ((c >> 5) & 0x1Fu); g = (g << 3) | (g >> 2);
    uint32_t b = ((c >> 10) & 0x1Fu); b = (b << 3) | (b >> 2);
    return ((uint32_t)a << 24) | (b << 16) | (g << 8) | r;
}

static inline void rgb555_to_f3(uint16_t c, float out[3])
{
    out[0] = (float)(c & 0x1Fu) * (1.0f / 31.0f);
    out[1] = (float)((c >> 5) & 0x1Fu) * (1.0f / 31.0f);
    out[2] = (float)((c >> 10) & 0x1Fu) * (1.0f / 31.0f);
}

static inline float s10_to_f(uint32_t raw)
{
    int32_t s = (int32_t)(raw << 22) >> 22;
    return (float)s * (1.0f / 512.0f);
}

static void emit_vertex(void)
{
    if (!g_in_prim || g_cur_draw_idx < 0)
        return;
    Ds3dScene* sc = &g_scenes[g_build_idx];
    if (sc->num_verts >= DS3D_MAX_VERTS)
        return;
    update_clip();

    float x = g_cur_vx, y = g_cur_vy, z = g_cur_vz;
    const float* m = g_clip_mtx.m;
    Ds3dVert* v = &sc->verts[sc->num_verts++];
    v->x = x * m[0] + y * m[4] + z * m[8]  + m[12];
    v->y = x * m[1] + y * m[5] + z * m[9]  + m[13];
    v->z = x * m[2] + y * m[6] + z * m[10] + m[14];
    v->w = x * m[3] + y * m[7] + z * m[11] + m[15];

    uint32_t texgen = g_tex_param >> 30;
    if (texgen == 1) {
        /* DS TexCoord transform: [S_px, T_px, 1/16, 1/16] * texMtx (NNS_G3d pre-shifts trans by << 4) */
        const float* tm = g_tex_mtx.m;
        v->u = g_cur_raw_s * tm[0] + g_cur_raw_t * tm[4] + (tm[8]  + tm[12]) * (1.0f / 16.0f);
        v->v = g_cur_raw_s * tm[1] + g_cur_raw_t * tm[5] + (tm[9]  + tm[13]) * (1.0f / 16.0f);
    } else if (texgen == 3) {
        const float* tm = g_tex_mtx.m;
        v->u = x * tm[0] + y * tm[4] + z * tm[8]  + g_cur_raw_s;
        v->v = x * tm[1] + y * tm[5] + z * tm[9]  + g_cur_raw_t;
    } else {
        v->u = g_cur_s;
        v->v = g_cur_t;
    }

    uint32_t alpha5 = (g_poly_attr_cur >> 16) & 0x1Fu;
    uint8_t a8 = (alpha5 == 0) ? 255 : (uint8_t)((alpha5 << 3) | (alpha5 >> 2));
    v->color = (g_cur_color & 0x00FFFFFFu) | ((uint32_t)a8 << 24);

    sc->draws[g_cur_draw_idx].num_verts++;
}

static int cmd_param_count(uint8_t cmd)
{
    switch (cmd) {
    case 0x00: return 0;  /* NOP */
    case 0x0E: return 2;  /* Replumbed PC_model tag (ignored on PSP GE) */
    case 0x0F: return 2;  /* Replumbed PC_owner tag (ignored on PSP GE) */
    case 0x10: return 1;  /* MTX_MODE */
    case 0x11: return 0;  /* MTX_PUSH */
    case 0x12: return 1;  /* MTX_POP */
    case 0x13: return 1;  /* MTX_STORE */
    case 0x14: return 1;  /* MTX_RESTORE */
    case 0x15: return 0;  /* MTX_IDENTITY */
    case 0x16: return 16; /* MTX_LOAD_4x4 */
    case 0x17: return 12; /* MTX_LOAD_4x3 */
    case 0x18: return 16; /* MTX_MULT_4x4 */
    case 0x19: return 12; /* MTX_MULT_4x3 */
    case 0x1A: return 9;  /* MTX_MULT_3x3 */
    case 0x1B: return 3;  /* MTX_SCALE */
    case 0x1C: return 3;  /* MTX_TRANS */
    case 0x20: return 1;  /* COLOR */
    case 0x21: return 1;  /* NORMAL */
    case 0x22: return 1;  /* TEXCOORD */
    case 0x23: return 2;  /* VTX_16 */
    case 0x24: return 1;  /* VTX_10 */
    case 0x25: return 1;  /* VTX_XY */
    case 0x26: return 1;  /* VTX_XZ */
    case 0x27: return 1;  /* VTX_YZ */
    case 0x28: return 1;  /* VTX_DIFF */
    case 0x29: return 1;  /* POLYGON_ATTR */
    case 0x2A: return 1;  /* TEXIMAGE_PARAM */
    case 0x2B: return 1;  /* PLTT_BASE */
    case 0x30: return 1;  /* DIF_AMB */
    case 0x31: return 1;  /* SPE_EMI */
    case 0x32: return 1;  /* LIGHT_VECTOR */
    case 0x33: return 1;  /* LIGHT_COLOR */
    case 0x34: return 32; /* SHININESS */
    case 0x40: return 1;  /* BEGIN_VTXS */
    case 0x41: return 0;  /* END_VTXS */
    case 0x50: return 1;  /* SWAP_BUFFERS */
    case 0x60: return 1;  /* VIEWPORT */
    case 0x70: return 3;  /* BOX_TEST */
    case 0x71: return 2;  /* POS_TEST */
    case 0x72: return 1;  /* VEC_TEST */
    default:   return 0;
    }
}

static void apply_mtx_load(const Mat4* m)
{
    switch (g_mtx_mode) {
    case 0: g_proj_mtx = *m; g_clip_dirty = 1; break;
    case 1: g_pos_mtx = *m; g_clip_dirty = 1; break;
    case 2: g_pos_mtx = *m; g_vec_mtx = *m; g_clip_dirty = 1; break;
    case 3: g_tex_mtx = *m; break;
    }
}

static void apply_mtx_mul(const Mat4* m)
{
    switch (g_mtx_mode) {
    case 0: mat_mul(&g_proj_mtx, m, &g_proj_mtx); g_clip_dirty = 1; break;
    case 1: mat_mul(&g_pos_mtx, m, &g_pos_mtx); g_clip_dirty = 1; break;
    case 2: mat_mul(&g_pos_mtx, m, &g_pos_mtx); mat_mul(&g_vec_mtx, m, &g_vec_mtx); g_clip_dirty = 1; break;
    case 3: mat_mul(&g_tex_mtx, m, &g_tex_mtx); break;
    }
}

static void exec_cmd(uint8_t cmd, const uint32_t* p)
{
    switch (cmd) {
    case 0x00:
    case 0x0E:
    case 0x0F:
        break;
    case 0x10: /* MTX_MODE */
        g_mtx_mode = (int)(p[0] & 3u);
        break;
    case 0x11: /* MTX_PUSH */
        if (g_mtx_mode == 0) {
            if (g_proj_sp < 2) g_proj_stack[g_proj_sp++] = g_proj_mtx;
        } else if (g_mtx_mode == 1 || g_mtx_mode == 2) {
            if (g_pv_sp < 31) {
                g_pos_stack[g_pv_sp] = g_pos_mtx;
                g_vec_stack[g_pv_sp] = g_vec_mtx;
                g_pv_sp++;
            }
        }
        break;
    case 0x12: /* MTX_POP */
        if (g_mtx_mode == 0) {
            if (g_proj_sp > 0) g_proj_mtx = g_proj_stack[--g_proj_sp];
            g_clip_dirty = 1;
        } else if (g_mtx_mode == 1 || g_mtx_mode == 2) {
            int n = (int)((int32_t)(p[0] << 26) >> 26);
            g_pv_sp -= n;
            if (g_pv_sp < 0) g_pv_sp = 0;
            if (g_pv_sp > 31) g_pv_sp = 31;
            g_pos_mtx = g_pos_stack[g_pv_sp];
            g_vec_mtx = g_vec_stack[g_pv_sp];
            g_clip_dirty = 1;
        }
        break;
    case 0x13: /* MTX_STORE */
        if (g_mtx_mode == 0) {
            g_proj_stack[0] = g_proj_mtx;
        } else if (g_mtx_mode == 1 || g_mtx_mode == 2) {
            int idx = (int)(p[0] & 31u);
            g_pos_stack[idx] = g_pos_mtx;
            g_vec_stack[idx] = g_vec_mtx;
        }
        break;
    case 0x14: /* MTX_RESTORE */
        if (g_mtx_mode == 0) {
            g_proj_mtx = g_proj_stack[0];
            g_clip_dirty = 1;
        } else if (g_mtx_mode == 1 || g_mtx_mode == 2) {
            int idx = (int)(p[0] & 31u);
            g_pos_mtx = g_pos_stack[idx];
            g_vec_mtx = g_vec_stack[idx];
            g_clip_dirty = 1;
        }
        break;
    case 0x15: /* MTX_IDENTITY */
    {
        Mat4 id; mat_ident(&id);
        apply_mtx_load(&id);
        break;
    }
    case 0x16: /* MTX_LOAD_4x4 */
    case 0x18: /* MTX_MULT_4x4 */
    {
        Mat4 m;
        for (int i = 0; i < 16; i++) m.m[i] = (float)(int32_t)p[i] * FX_TO_F;
        if (cmd == 0x16) apply_mtx_load(&m); else apply_mtx_mul(&m);
        break;
    }
    case 0x17: /* MTX_LOAD_4x3 */
    {
        Mat4 m; mat_ident(&m);
        for (int r = 0; r < 4; r++) {
            m.m[r * 4 + 0] = (float)(int32_t)p[r * 3 + 0] * FX_TO_F;
            m.m[r * 4 + 1] = (float)(int32_t)p[r * 3 + 1] * FX_TO_F;
            m.m[r * 4 + 2] = (float)(int32_t)p[r * 3 + 2] * FX_TO_F;
        }
        apply_mtx_load(&m);
        break;
    }
    case 0x19: /* MTX_MULT_4x3 */
    {
        switch (g_mtx_mode) {
        case 0: mat_mul_4x3_left(&g_proj_mtx, p); g_clip_dirty = 1; break;
        case 1: mat_mul_4x3_left(&g_pos_mtx, p);  g_clip_dirty = 1; break;
        case 2: mat_mul_4x3_left(&g_pos_mtx, p); mat_mul_4x3_left(&g_vec_mtx, p); g_clip_dirty = 1; break;
        case 3: mat_mul_4x3_left(&g_tex_mtx, p); break;
        }
        break;
    }
    case 0x1A: /* MTX_MULT_3x3 */
    {
        switch (g_mtx_mode) {
        case 0: mat_mul_3x3_left(&g_proj_mtx, p); g_clip_dirty = 1; break;
        case 1: mat_mul_3x3_left(&g_pos_mtx, p);  g_clip_dirty = 1; break;
        case 2: mat_mul_3x3_left(&g_pos_mtx, p); mat_mul_3x3_left(&g_vec_mtx, p); g_clip_dirty = 1; break;
        case 3: mat_mul_3x3_left(&g_tex_mtx, p); break;
        }
        break;
    }
    case 0x1B: /* MTX_SCALE */
    {
        float sx = (float)(int32_t)p[0] * FX_TO_F;
        float sy = (float)(int32_t)p[1] * FX_TO_F;
        float sz = (float)(int32_t)p[2] * FX_TO_F;
        /* DS MTX_SCALE in mode 2 does NOT scale vector matrix! */
        switch (g_mtx_mode) {
        case 0: mat_scale_left(&g_proj_mtx, sx, sy, sz); g_clip_dirty = 1; break;
        case 1:
        case 2: mat_scale_left(&g_pos_mtx, sx, sy, sz);  g_clip_dirty = 1; break;
        case 3: mat_scale_left(&g_tex_mtx, sx, sy, sz); break;
        }
        break;
    }
    case 0x1C: /* MTX_TRANS */
    {
        float tx = (float)(int32_t)p[0] * FX_TO_F;
        float ty = (float)(int32_t)p[1] * FX_TO_F;
        float tz = (float)(int32_t)p[2] * FX_TO_F;
        switch (g_mtx_mode) {
        case 0: mat_trans_left(&g_proj_mtx, tx, ty, tz); g_clip_dirty = 1; break;
        case 1: mat_trans_left(&g_pos_mtx, tx, ty, tz);  g_clip_dirty = 1; break;
        case 2: mat_trans_left(&g_pos_mtx, tx, ty, tz); mat_trans_left(&g_vec_mtx, tx, ty, tz); g_clip_dirty = 1; break;
        case 3: mat_trans_left(&g_tex_mtx, tx, ty, tz); break;
        }
        break;
    }
    case 0x20: /* COLOR */
        g_cur_color = rgb555_to_abgr((uint16_t)p[0], 255);
        break;
    case 0x21: /* NORMAL -> compute DS directional lighting into g_cur_color */
    {
        float nx = s10_to_f(p[0]);
        float ny = s10_to_f(p[0] >> 10);
        float nz = s10_to_f(p[0] >> 20);
        const float* vm = g_vec_mtx.m;
        float tx = nx * vm[0] + ny * vm[4] + nz * vm[8];
        float ty = nx * vm[1] + ny * vm[5] + nz * vm[9];
        float tz = nx * vm[2] + ny * vm[6] + nz * vm[10];

        if ((g_tex_param >> 30) == 2) {
            /* Environment mapping (texgen normal) */
            const float* tm = g_tex_mtx.m;
            g_cur_s = tx * tm[0] + ty * tm[4] + tz * tm[8]  + g_cur_raw_s;
            g_cur_t = tx * tm[1] + ty * tm[5] + tz * tm[9]  + g_cur_raw_t;
        }

        float cr = g_mat_emi[0], cg = g_mat_emi[1], cb = g_mat_emi[2];
        uint32_t lmask = g_poly_attr_cur & 0xFu;
        if (lmask == 1u) {
            /* Fast path: 99% of NSMB models use only Light 0 */
            float dot = -(tx * g_light_dir[0][0] + ty * g_light_dir[0][1] + tz * g_light_dir[0][2]);
            if (dot < 0.0f) dot = 0.0f; else if (dot > 1.0f) dot = 1.0f;
            cr += (g_mat_amb[0] + g_mat_diff[0] * dot) * g_light_col[0][0];
            cg += (g_mat_amb[1] + g_mat_diff[1] * dot) * g_light_col[0][1];
            cb += (g_mat_amb[2] + g_mat_diff[2] * dot) * g_light_col[0][2];
        } else if (lmask != 0u) {
            for (int i = 0; i < 4; i++) {
                if (!(lmask & (1u << i))) continue;
                float dot = -(tx * g_light_dir[i][0] + ty * g_light_dir[i][1] + tz * g_light_dir[i][2]);
                if (dot < 0.0f) dot = 0.0f; else if (dot > 1.0f) dot = 1.0f;
                cr += (g_mat_amb[0] + g_mat_diff[0] * dot) * g_light_col[i][0];
                cg += (g_mat_amb[1] + g_mat_diff[1] * dot) * g_light_col[i][1];
                cb += (g_mat_amb[2] + g_mat_diff[2] * dot) * g_light_col[i][2];
            }
        }
        if (cr > 1.0f) cr = 1.0f;
        if (cg > 1.0f) cg = 1.0f;
        if (cb > 1.0f) cb = 1.0f;
        uint32_t r8 = (uint32_t)(cr * 255.0f);
        uint32_t g8 = (uint32_t)(cg * 255.0f);
        uint32_t b8 = (uint32_t)(cb * 255.0f);
        g_cur_color = 0xFF000000u | (b8 << 16) | (g8 << 8) | r8;
        break;
    }
    case 0x22: /* TEXCOORD */
        g_cur_raw_s = (float)(int16_t)(p[0] & 0xFFFFu) * (1.0f / 16.0f);
        g_cur_raw_t = (float)(int16_t)(p[0] >> 16) * (1.0f / 16.0f);
        g_cur_s = g_cur_raw_s;
        g_cur_t = g_cur_raw_t;
        break;
    case 0x23: /* VTX_16 */
        g_cur_vx = (float)(int16_t)(p[0] & 0xFFFFu) * FX_TO_F;
        g_cur_vy = (float)(int16_t)(p[0] >> 16) * FX_TO_F;
        g_cur_vz = (float)(int16_t)(p[1] & 0xFFFFu) * FX_TO_F;
        emit_vertex();
        break;
    case 0x24: /* VTX_10 */
        g_cur_vx = (float)((int32_t)(p[0] << 22) >> 22) * (1.0f / 64.0f);
        g_cur_vy = (float)((int32_t)(p[0] << 12) >> 22) * (1.0f / 64.0f);
        g_cur_vz = (float)((int32_t)(p[0] << 2)  >> 22) * (1.0f / 64.0f);
        emit_vertex();
        break;
    case 0x25: /* VTX_XY */
        g_cur_vx = (float)(int16_t)(p[0] & 0xFFFFu) * FX_TO_F;
        g_cur_vy = (float)(int16_t)(p[0] >> 16) * FX_TO_F;
        emit_vertex();
        break;
    case 0x26: /* VTX_XZ */
        g_cur_vx = (float)(int16_t)(p[0] & 0xFFFFu) * FX_TO_F;
        g_cur_vz = (float)(int16_t)(p[0] >> 16) * FX_TO_F;
        emit_vertex();
        break;
    case 0x27: /* VTX_YZ */
        g_cur_vy = (float)(int16_t)(p[0] & 0xFFFFu) * FX_TO_F;
        g_cur_vz = (float)(int16_t)(p[0] >> 16) * FX_TO_F;
        emit_vertex();
        break;
    case 0x28: /* VTX_DIFF */
        g_cur_vx += (float)((int32_t)(p[0] << 22) >> 22) * FX_TO_F;
        g_cur_vy += (float)((int32_t)(p[0] << 12) >> 22) * FX_TO_F;
        g_cur_vz += (float)((int32_t)(p[0] << 2)  >> 22) * FX_TO_F;
        emit_vertex();
        break;
    case 0x29: /* POLYGON_ATTR */
        g_poly_attr_next = p[0];
        break;
    case 0x2A: /* TEXIMAGE_PARAM */
        g_tex_param = p[0];
        break;
    case 0x2B: /* PLTT_BASE */
        g_pltt_base = p[0];
        break;
    case 0x30: /* DIF_AMB */
        rgb555_to_f3((uint16_t)(p[0] & 0x7FFFu), g_mat_diff);
        rgb555_to_f3((uint16_t)((p[0] >> 16) & 0x7FFFu), g_mat_amb);
        if (p[0] & 0x8000u)
            g_cur_color = rgb555_to_abgr((uint16_t)(p[0] & 0x7FFFu), 255);
        break;
    case 0x31: /* SPE_EMI */
        rgb555_to_f3((uint16_t)(p[0] & 0x7FFFu), g_mat_spec);
        rgb555_to_f3((uint16_t)((p[0] >> 16) & 0x7FFFu), g_mat_emi);
        break;
    case 0x32: /* LIGHT_VECTOR */
    {
        int id = (int)(p[0] >> 30);
        float lx = s10_to_f(p[0]);
        float ly = s10_to_f(p[0] >> 10);
        float lz = s10_to_f(p[0] >> 20);
        const float* vm = g_vec_mtx.m;
        g_light_dir[id][0] = lx * vm[0] + ly * vm[4] + lz * vm[8];
        g_light_dir[id][1] = lx * vm[1] + ly * vm[5] + lz * vm[9];
        g_light_dir[id][2] = lx * vm[2] + ly * vm[6] + lz * vm[10];
        break;
    }
    case 0x33: /* LIGHT_COLOR */
    {
        int id = (int)(p[0] >> 30);
        rgb555_to_f3((uint16_t)(p[0] & 0x7FFFu), g_light_col[id]);
        break;
    }
    case 0x34: /* SHININESS */
        break;
    case 0x40: /* BEGIN_VTXS */
    {
        g_poly_attr_cur = g_poly_attr_next;
        g_in_prim = 1;
        Ds3dScene* sc = &g_scenes[g_build_idx];
        if (sc->num_draws < DS3D_MAX_DRAWS) {
            g_cur_draw_idx = (int)sc->num_draws++;
            Ds3dDraw* d = &sc->draws[g_cur_draw_idx];
            d->first_vert = sc->num_verts;
            d->num_verts = 0;
            d->prim_type = (uint8_t)(p[0] & 3u);
            d->cull_mode = (uint8_t)((g_poly_attr_cur >> 6) & 3u);
            d->tex_param = g_tex_param;
            d->pltt_base = g_pltt_base;
            d->poly_attr = g_poly_attr_cur;
            d->vp_x0 = g_vp_x0; d->vp_y0 = g_vp_y0;
            d->vp_x1 = g_vp_x1; d->vp_y1 = g_vp_y1;
            uint32_t alpha5 = (g_poly_attr_cur >> 16) & 0x1Fu;
            uint32_t texfmt = (g_tex_param >> 26) & 7u;
            d->is_translucent = (uint8_t)((alpha5 > 0 && alpha5 < 31) || texfmt == 1 || texfmt == 6);
            d->depth_equal = (uint8_t)((g_poly_attr_cur & GX_POLYGON_ATTR_MISC_DEPTHTEST_DECAL) != 0);
            d->xlu_depth_write = (uint8_t)((g_poly_attr_cur & GX_POLYGON_ATTR_MISC_XLU_DEPTH_UPDATE) != 0);
            d->pad = 0;
        } else {
            g_cur_draw_idx = -1;
        }
        break;
    }
    case 0x41: /* END_VTXS */
        g_in_prim = 0;
        g_cur_draw_idx = -1;
        break;
    case 0x50: /* SWAP_BUFFERS */
        psp_gx3d_swap_buffers(p[0] & 1u, (p[0] >> 1) & 1u);
        break;
    case 0x60: /* VIEWPORT */
        g_vp_x0 = (uint8_t)(p[0] & 0xFFu);
        g_vp_y0 = (uint8_t)((p[0] >> 8) & 0xFFu);
        g_vp_x1 = (uint8_t)((p[0] >> 16) & 0xFFu);
        g_vp_y1 = (uint8_t)((p[0] >> 24) & 0xFFu);
        break;
    default:
        break;
    }
}

static void drain_zero_param_cmds(void)
{
    while (g_fifo_cmds != 0 && g_param_need == 0) {
        uint8_t c = (uint8_t)(g_fifo_cmds & 0xFFu);
        g_fifo_cmds >>= 8;
        if (c == 0) continue;
        int need = cmd_param_count(c);
        if (need == 0) {
            exec_cmd(c, g_params);
        } else {
            g_cur_cmd = c;
            g_param_need = need;
            g_param_got = 0;
            break;
        }
    }
}

extern "C" {

void psp_gx3d_init(void)
{
    memset(g_scenes, 0, sizeof(g_scenes));
    g_build_idx = 0;
    mat_ident(&g_proj_mtx);
    mat_ident(&g_pos_mtx);
    mat_ident(&g_vec_mtx);
    mat_ident(&g_tex_mtx);
    mat_ident(&g_clip_mtx);
    g_clip_dirty = 0;
    g_proj_sp = 0;
    g_pv_sp = 0;
    g_fifo_cmds = 0;
    g_param_need = 0;
    g_param_got = 0;
    g_in_prim = 0;
    g_cur_draw_idx = -1;
    g_vp_x0 = 0; g_vp_y0 = 0; g_vp_x1 = 255; g_vp_y1 = 191;
}

void psp_gx_fifo_send(const uint32_t* words, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint32_t value = words[i];
        if (g_param_need > 0) {
            g_params[g_param_got++] = value;
            if (g_param_got >= g_param_need) {
                uint8_t c = g_cur_cmd;
                g_param_need = 0;
                g_param_got = 0;
                exec_cmd(c, g_params);
                drain_zero_param_cmds();
            }
            continue;
        }
        if (value == 0)
            continue;
        g_fifo_cmds = value;
        drain_zero_param_cmds();
    }
}

void psp_gx_fifo_write(u32 value)
{
    if (g_param_need > 0) {
        g_params[g_param_got++] = value;
        if (g_param_got >= g_param_need) {
            uint8_t c = g_cur_cmd;
            g_param_need = 0;
            g_param_got = 0;
            exec_cmd(c, g_params);
            drain_zero_param_cmds();
        }
        return;
    }
    if (value == 0)
        return;
    g_fifo_cmds = value;
    drain_zero_param_cmds();
}

void psp_gx_cmd_write(u32 addr, u32 value)
{
    uint8_t cmd = (uint8_t)((addr - 0x04000400u) >> 2);
    int need = cmd_param_count(cmd);
    if (need == 0) {
        exec_cmd(cmd, &value);
        return;
    }
    if (g_param_need > 0 && g_cur_cmd == cmd) {
        g_params[g_param_got++] = value;
        if (g_param_got >= g_param_need) {
            g_param_need = 0;
            g_param_got = 0;
            exec_cmd(cmd, g_params);
        }
    } else if (need == 1) {
        exec_cmd(cmd, &value);
    } else {
        g_cur_cmd = cmd;
        g_param_need = need;
        g_param_got = 1;
        g_params[0] = value;
    }
}

u32 psp_gx_stat_read(void)
{
    /* FIFO always ready/empty, never busy, return current stack levels cleanly */
    return 0x06000000u | (((u32)g_pv_sp & 0x1Fu) << 8) | (((u32)g_proj_sp & 1u) << 13);
}

void psp_gx_stat_write(u32 value)
{
    (void)value;
}

void psp_gx3d_swap_buffers(uint32_t sort_mode, uint32_t buffer_mode)
{
    Ds3dScene* sc = &g_scenes[g_build_idx];
    sc->clear_color = GX_REG32(0x04000350u);
    sc->clear_depth = GX_REG16(0x04000354u);
    sc->disp3dcnt   = REG_DISP3DCNT;
    sc->alpha_ref   = GX_REG8(0x04000340u) & 0x1Fu;
    sc->manual_sort = (uint8_t)(sort_mode & 1u);
    sc->w_buffer    = (uint8_t)(buffer_mode & 1u);
    sc->valid = 1;

    /* Flip to next build buffer */
    g_build_idx ^= 1;
    Ds3dScene* next = &g_scenes[g_build_idx];
    next->num_verts = 0;
    next->num_draws = 0;
    next->valid = 0;
    g_in_prim = 0;
    g_cur_draw_idx = -1;
}

const Ds3dScene* psp_gx3d_get_scene(void)
{
    return &g_scenes[g_build_idx ^ 1];
}

void psp_gx3d_get_clip_mtx(void* out_mtx44)
{
    update_clip();
    fx32* out = (fx32*)out_mtx44;
    for (int i = 0; i < 16; i++)
        out[i] = (fx32)(g_clip_mtx.m[i] * 4096.0f);
}

void psp_gx3d_get_vec_mtx(void* out_mtx33)
{
    fx32* out = (fx32*)out_mtx33;
    for (int r = 0; r < 3; r++) {
        out[r * 3 + 0] = (fx32)(g_vec_mtx.m[r * 4 + 0] * 4096.0f);
        out[r * 3 + 1] = (fx32)(g_vec_mtx.m[r * 4 + 1] * 4096.0f);
        out[r * 3 + 2] = (fx32)(g_vec_mtx.m[r * 4 + 2] * 4096.0f);
    }
}

/* ---- Nitro G3 / G3X / G3i API ---- */

void GX_SendFifo48B(const void* from, volatile u32* to)
{
    (void)to;
    psp_gx_fifo_send((const u32*)from, 12);
}

void G3_MultMtx33(const MtxFx33* m)
{
    psp_gx_fifo_write(G3OP_MTX_MULT_3x3);
    const u32* w = (const u32*)m;
    for (int i = 0; i < 9; i++) psp_gx_fifo_write(w[i]);
}

void G3_MultMtx43(const MtxFx43* m)
{
    psp_gx_fifo_write(G3OP_MTX_MULT_4x3);
    GX_SendFifo48B(m, NULL);
}

void G3_LoadMtx43(const MtxFx43* m)
{
    psp_gx_fifo_write(G3OP_MTX_LOAD_4x3);
    GX_SendFifo48B(m, NULL);
}

void G3_RotZ(fx32 s, fx32 c)
{
    MtxFx33 m;
    memset(&m, 0, sizeof(m));
    m.m[0][0] = c;  m.m[0][1] = s;
    m.m[1][0] = -s; m.m[1][1] = c;
    m.m[2][2] = FX32(1);
    G3_MultMtx33(&m);
}

void GXi_NopClearFifo128_(volatile u32*)
{
    g_fifo_cmds = 0;
    g_param_need = 0;
    g_param_got = 0;
}

void G3X_Init()
{
    psp_gx3d_init();
    REG_DISP3DCNT = 0;
    GX_REG32(0x04000350u) = 0;
    GX_REG16(0x04000354u) = 0x7FFFu;
}

void G3X_Reset()
{
    G3X_ResetMtxStack();
    G3_PolygonAttr(0, 0, GX_CULL_BACK, 0, 31, 0);
    G3_TexImageParam(0);
    G3_TexPlttBase(0);
}

void G3X_InitTable() {}
void G3X_ClearFifo() { GXi_NopClearFifo128_(NULL); }
s32  G3X_GetMtxStackLevelPJ(s32* lvl) { if (lvl) *lvl = g_proj_sp; return 0; }
s32  G3X_GetMtxStackLevelPV(s32* lvl) { if (lvl) *lvl = g_pv_sp; return 0; }
void G3X_SetHOffset(s32 ofs) { REG_BG0OFS = (u32)ofs; }
void G3X_SetClearColor(u16 col, s32 alpha, s32 depth, s32 polyID, s32 fog)
{
    u32 v = col | ((u32)alpha << 16) | ((u32)polyID << 24) | (fog ? 0x8000u : 0u);
    GX_REG32(0x04000350u) = v;
    GX_REG16(0x04000354u) = (u16)depth;
}
void G3X_SetToonTable(const u16* colors) { if (psp_readable(colors)) memcpy(g_ds_io + 0x380, colors, 0x40); }
void G3X_SetFogTable(const void* table)  { if (psp_readable(table)) memcpy(g_ds_io + 0x360, table, 0x20); }
void G3X_SetFog(s32 en, s32 aonly, s32 slope, s32 ofs)
{
    if (!en) { REG_DISP3DCNT = (u16)(REG_DISP3DCNT & ~0x80u); return; }
    GX_REG16(0x0400035Cu) = (u16)ofs;
    REG_DISP3DCNT = (u16)((REG_DISP3DCNT & ~0x0FC0u) | ((slope & 0xF) << 8) | ((aonly & 1) << 6) | 0x80u);
}
s32 G3X_GetClipMtx(MtxFx44* m)   { if (m) psp_gx3d_get_clip_mtx(m); return 0; }
s32 G3X_GetVectorMtx(MtxFx33* m) { if (m) psp_gx3d_get_vec_mtx(m); return 0; }

void G3X_ResetMtxStack()
{
    g_proj_sp = 0;
    g_pv_sp = 0;
    mat_ident(&g_tex_mtx);
    mat_ident(&g_pos_mtx);
    mat_ident(&g_vec_mtx);
    g_clip_dirty = 1;
}

void G3X_InitMtxStack()
{
    G3X_ResetMtxStack();
    mat_ident(&g_proj_mtx);
    g_clip_dirty = 1;
}

void G3i_PerspectiveW_(fx32 fovySin, fx32 fovyCos, fx32 aspect, fx32 near, fx32 far, fx32 scaleW, s32 draw, MtxFx44* out)
{
    float s = (float)fovySin * FX_TO_F;
    float c = (float)fovyCos * FX_TO_F;
    float a = (float)aspect * FX_TO_F;
    float n = (float)near * FX_TO_F;
    float f = (float)far * FX_TO_F;
    float sw = (scaleW != 0) ? ((float)scaleW * FX_TO_F) : 1.0f;
    float cot = (s != 0.0f) ? (c / s) : 1.0f;
    float inv_nf = (n != f) ? (1.0f / (n - f)) : -1.0f;

    Mat4 m;
    memset(&m, 0, sizeof(m));
    m.m[0]  = (a != 0.0f ? (cot / a) : cot) * sw;
    m.m[5]  = cot * sw;
    m.m[10] = (f + n) * inv_nf * sw;
    m.m[11] = -1.0f * sw;
    m.m[14] = (2.0f * f * n) * inv_nf * sw;

    if (out) {
        fx32* o = (fx32*)out;
        for (int i = 0; i < 16; i++) o[i] = (fx32)(m.m[i] * 4096.0f);
    }
    if (draw) {
        g_mtx_mode = GX_MTXMODE_PROJECTION;
        g_proj_mtx = m;
        g_clip_dirty = 1;
    }
}

void G3i_OrthoW_(fx32 top, fx32 bottom, fx32 left, fx32 right, fx32 near, fx32 far, fx32 scaleW, s32 draw, MtxFx44* out)
{
    float t = (float)top * FX_TO_F, b = (float)bottom * FX_TO_F;
    float l = (float)left * FX_TO_F, r = (float)right * FX_TO_F;
    float n = (float)near * FX_TO_F, f = (float)far * FX_TO_F;
    float sw = (scaleW != 0) ? ((float)scaleW * FX_TO_F) : 1.0f;

    Mat4 m;
    memset(&m, 0, sizeof(m));
    m.m[0]  = (r != l ? 2.0f / (r - l) : 1.0f) * sw;
    m.m[5]  = (t != b ? 2.0f / (t - b) : 1.0f) * sw;
    m.m[10] = (n != f ? 2.0f / (n - f) : -1.0f) * sw;
    m.m[12] = (r != l ? -(r + l) / (r - l) : 0.0f) * sw;
    m.m[13] = (t != b ? -(t + b) / (t - b) : 0.0f) * sw;
    m.m[14] = (n != f ? (f + n) / (n - f) : 0.0f) * sw;
    m.m[15] = sw;

    if (out) {
        fx32* o = (fx32*)out;
        for (int i = 0; i < 16; i++) o[i] = (fx32)(m.m[i] * 4096.0f);
    }
    if (draw) {
        g_mtx_mode = GX_MTXMODE_PROJECTION;
        g_proj_mtx = m;
        g_clip_dirty = 1;
    }
}

void G3i_LookAt_(const VecFx32* pos, const VecFx32* up, const VecFx32* target, s32 draw, MtxFx43* out)
{
    float px = (float)pos->x * FX_TO_F, py = (float)pos->y * FX_TO_F, pz = (float)pos->z * FX_TO_F;
    float ux = (float)up->x * FX_TO_F,  uy = (float)up->y * FX_TO_F,  uz = (float)up->z * FX_TO_F;
    float tx = (float)target->x * FX_TO_F, ty = (float)target->y * FX_TO_F, tz = (float)target->z * FX_TO_F;

    float zx = px - tx, zy = py - ty, zz = pz - tz;
    float zl = sqrtf(zx * zx + zy * zy + zz * zz);
    if (zl > 1e-6f) { float inv = 1.0f / zl; zx *= inv; zy *= inv; zz *= inv; }

    float xx = uy * zz - uz * zy;
    float xy = uz * zx - ux * zz;
    float xz = ux * zy - uy * zx;
    float xl = sqrtf(xx * xx + xy * xy + xz * xz);
    if (xl > 1e-6f) { float inv = 1.0f / xl; xx *= inv; xy *= inv; xz *= inv; }

    float yx = zy * xz - zz * xy;
    float yy = zz * xx - zx * xz;
    float yz = zx * xy - zy * xx;

    Mat4 m;
    mat_ident(&m);
    m.m[0] = xx; m.m[1] = yx; m.m[2]  = zx;
    m.m[4] = xy; m.m[5] = yy; m.m[6]  = zy;
    m.m[8] = xz; m.m[9] = yz; m.m[10] = zz;
    m.m[12] = -(px * xx + py * xy + pz * xz);
    m.m[13] = -(px * yx + py * yy + pz * yz);
    m.m[14] = -(px * zx + py * zy + pz * zz);

    if (out) {
        for (int r = 0; r < 4; r++) {
            out->m[r][0] = (fx32)(m.m[r * 4 + 0] * 4096.0f);
            out->m[r][1] = (fx32)(m.m[r * 4 + 1] * 4096.0f);
            out->m[r][2] = (fx32)(m.m[r * 4 + 2] * 4096.0f);
        }
    }
    if (draw) {
        g_mtx_mode = GX_MTXMODE_POSITION_VECTOR;
        g_pos_mtx = m;
        g_vec_mtx = m;
        g_vec_mtx.m[12] = g_vec_mtx.m[13] = g_vec_mtx.m[14] = 0.0f;
        g_clip_dirty = 1;
    }
}

} /* extern "C" */

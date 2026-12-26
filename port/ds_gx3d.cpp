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
static uint32_t g_scene_no = 0;

/* Matrix stacks (4x4 column-major / DS row-major: DS transforms row-vector v * M) */
struct alignas(16) Mat4 { float m[16]; }; /* 16-byte aligned for the VFPU (never on a Nitro stack) */

static int g_mtx_mode = 0;
static Mat4 g_proj_mtx;
static Mat4 g_pos_mtx;
static Mat4 g_vec_mtx;
static Mat4 g_tex_mtx;
static Mat4 g_clip_mtx;

static Mat4 g_proj_stack[2];
static int  g_proj_sp = 0;
static Mat4 g_pos_stack[32];
static Mat4 g_vec_stack[32];
static int  g_pv_sp = 0;

/* Current GX vertex / material / lighting state. One struct, so the decoder reaches all of it from one register. */
static struct alignas(64) {
    float    vtx[4];              /* current position; w is unused */
    float    s, t;                /* current texcoord (texels) */
    uint32_t color;               /* 0xAABBGGRR; the alpha is replaced by the polygon's when drawing */
    float    small_w;             /* smallest w that may be divided by */
    float    min_z, max_z;
    float    raw_s, raw_t;        /* texcoord as sent; differs from s, t with normal-based texgen */
    float    normal_to_light[4];  /* light 0 seen from object space: dot(normal, this) = cosine */
    float    color_base[4];       /* emission + ambient * light 0, alpha 1 */
    float    color_slope[4];      /* diffuse * light 0, alpha 0 */
    uint32_t tex_param;
    uint32_t poly_attr_cur;
    Ds3dDraw* draw;               /* open primitive, or NULL: vertices are ignored */
    Ds3dVert* next_vert;
    Ds3dVert* end_vert;
    uint32_t out_and;             /* clip flags shared by every vertex of the primitive */
    int32_t  min_w, max_w;        /* w range of the scene, as float bits (positive floats order like ints) */
    int      clip_dirty;
    int      light_dirty;
} G;

static uint32_t g_poly_attr_next = 0x001F00C0u; /* alpha=31, cull=NONE */
static uint32_t g_pltt_base = 0;
static uint8_t  g_vp_x0 = 0, g_vp_y0 = 0, g_vp_x1 = 255, g_vp_y1 = 191;

static float g_mat_diff[3] = { 1.0f, 1.0f, 1.0f };
static float g_mat_amb[3]  = { 0.0f, 0.0f, 0.0f };
static float g_mat_spec[3] = { 0.0f, 0.0f, 0.0f };
static float g_mat_emi[3]  = { 0.0f, 0.0f, 0.0f };
static float g_light_dir[4][3];
static float g_light_col[4][3];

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

/* The game reads matrices back to place what it throws and carries. The VFPU's last bit is not that of the PC, where the
 * bot's inputs were found, but the FPU's is: tools/solver/sim.cpp multiplies in the same order. */
static __attribute__((noinline)) void mat_mul_exact(Mat4* out, const Mat4* a, const Mat4* b)
{
    Mat4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r.m[i * 4 + j] = a->m[i * 4] * b->m[j] + a->m[i * 4 + 1] * b->m[4 + j] + a->m[i * 4 + 2] * b->m[8 + j] + a->m[i * 4 + 3] * b->m[12 + j];
    *out = r;
}

static __attribute__((noinline)) void mat_mul_exact(Mat4* out, const uint32_t* p, int rows)
{
    Mat4 m;
    mat_ident(&m);
    for (int i = 0; i < rows * 3; i++) m.m[i / 3 * 4 + i % 3] = (float)(int32_t)p[i] * FX_TO_F;
    mat_mul_exact(out, &m, out);
}

/* out = a * b. VFPU registers: M000-M200 belong to these helpers, M500-M700 to gx_run. */
static void mat_mul(Mat4* out, const Mat4* a, const Mat4* b)
{
    if (psp_bot_active()) { mat_mul_exact(out, a, b); return; }
    __asm__ volatile(
        "lv.q C000,  0(%2)\n lv.q C010, 16(%2)\n lv.q C020, 32(%2)\n lv.q C030, 48(%2)\n"
        "lv.q C100,  0(%1)\n lv.q C110, 16(%1)\n lv.q C120, 32(%1)\n lv.q C130, 48(%1)\n"
        "vtfm4.q C200, E000, C100\n vtfm4.q C210, E000, C110\n"
        "vtfm4.q C220, E000, C120\n vtfm4.q C230, E000, C130\n"
        "sv.q C200,  0(%0)\n sv.q C210, 16(%0)\n sv.q C220, 32(%0)\n sv.q C230, 48(%0)\n"
        : : "r"(out->m), "r"(a->m), "r"(b->m) : "memory");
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

/* out = (4x3 fixed-point matrix p) * out */
static void mat_mul_4x3_left(Mat4* out, const uint32_t* p)
{
    if (psp_bot_active()) { mat_mul_exact(out, p, 4); return; }
    __asm__ volatile(
        "lv.q C000,  0(%0)\n lv.q C010, 16(%0)\n lv.q C020, 32(%0)\n lv.q C030, 48(%0)\n"
        "lv.s S100,  0(%1)\n lv.s S101,  4(%1)\n lv.s S102,  8(%1)\n"
        "lv.s S110, 12(%1)\n lv.s S111, 16(%1)\n lv.s S112, 20(%1)\n"
        "lv.s S120, 24(%1)\n lv.s S121, 28(%1)\n lv.s S122, 32(%1)\n"
        "lv.s S130, 36(%1)\n lv.s S131, 40(%1)\n lv.s S132, 44(%1)\n"
        "vi2f.t C100, C100, 12\n vi2f.t C110, C110, 12\n vi2f.t C120, C120, 12\n vi2f.t C130, C130, 12\n"
        "vzero.s S103\n vzero.s S113\n vzero.s S123\n vone.s S133\n"
        "vtfm4.q C200, E000, C100\n vtfm4.q C210, E000, C110\n"
        "vtfm4.q C220, E000, C120\n vtfm4.q C230, E000, C130\n"
        "sv.q C200,  0(%0)\n sv.q C210, 16(%0)\n sv.q C220, 32(%0)\n sv.q C230, 48(%0)\n"
        : : "r"(out->m), "r"(p) : "memory");
}

/* out = (3x3 fixed-point matrix p) * out; the translation row stays */
static void mat_mul_3x3_left(Mat4* out, const uint32_t* p)
{
    if (psp_bot_active()) { mat_mul_exact(out, p, 3); return; }
    __asm__ volatile(
        "lv.q C000,  0(%0)\n lv.q C010, 16(%0)\n lv.q C020, 32(%0)\n"
        "vzero.q C030\n"
        "lv.s S100,  0(%1)\n lv.s S101,  4(%1)\n lv.s S102,  8(%1)\n"
        "lv.s S110, 12(%1)\n lv.s S111, 16(%1)\n lv.s S112, 20(%1)\n"
        "lv.s S120, 24(%1)\n lv.s S121, 28(%1)\n lv.s S122, 32(%1)\n"
        "vi2f.t C100, C100, 12\n vi2f.t C110, C110, 12\n vi2f.t C120, C120, 12\n"
        "vzero.s S103\n vzero.s S113\n vzero.s S123\n"
        "vtfm4.q C200, E000, C100\n vtfm4.q C210, E000, C110\n vtfm4.q C220, E000, C120\n"
        "sv.q C200,  0(%0)\n sv.q C210, 16(%0)\n sv.q C220, 32(%0)\n"
        : : "r"(out->m), "r"(p) : "memory");
}

static inline void update_clip(void)
{
    if (G.clip_dirty) {
        mat_mul(&g_clip_mtx, &g_pos_mtx, &g_proj_mtx);
        G.clip_dirty = 0;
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

/* Folds light 0 and the material into three vectors, so that a normal costs one dot product. */
static void update_light(void)
{
    const float* vm = g_vec_mtx.m;
    const float* l = g_light_dir[0];
    for (int i = 0; i < 3; i++) {
        G.normal_to_light[i] = -(vm[i * 4 + 0] * l[0] + vm[i * 4 + 1] * l[1] + vm[i * 4 + 2] * l[2]);
        G.color_base[i]  = g_mat_emi[i] + g_mat_amb[i] * g_light_col[0][i];
        G.color_slope[i] = g_mat_diff[i] * g_light_col[0][i];
    }
    G.color_base[3] = 1.0f;
    G.color_slope[3] = 0.0f;
    G.light_dirty = 0;
}

static void close_draw(void)
{
    if (G.draw) {
        const Ds3dScene* sc = &g_scenes[g_build_idx];
        G.draw->num_verts = (uint16_t)((uint32_t)(G.next_vert - sc->verts) - G.draw->first_vert);
        G.draw->invisible = (uint8_t)(G.out_and != 0);
        G.draw = NULL;
    }
}

static void open_scene(void)
{
    Ds3dScene* sc = &g_scenes[g_build_idx];
    sc->num_verts = 0;
    sc->num_draws = 0;
    sc->num_lists = 0;
    sc->num_mtxs = 0;
    sc->valid = 0;
    g_scene_no++;
    G.draw = NULL;
    G.next_vert = sc->verts;
    G.end_vert = sc->verts + DS3D_MAX_VERTS;
    G.min_w = 0x7F7FFFFF;
    G.max_w = 0;
    G.min_z = 1e30f;
    G.max_z = -1e30f;
}

/* Parameter words of every GX command (0 for unused codes and NOP). */
static const uint8_t k_params[256] = {
    /* 00 */ 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,2,2,      /* 0E/0F: Replumbed PC_model / PC_owner tags, ignored */
    /* 10 */ 1,0,1,1, 1,0,16,12, 16,12,9,3, 3,0,0,0,  /* matrices */
    /* 20 */ 1,1,1,2, 1,1,1,1, 1,1,1,1, 0,0,0,0,      /* COLOR NORMAL TEXCOORD VTX_* POLYGON_ATTR TEXIMAGE PLTT */
    /* 30 */ 1,1,1,1, 32,0,0,0, 0,0,0,0, 0,0,0,0,     /* materials, lights, SHININESS */
    /* 40 */ 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,      /* BEGIN_VTXS END_VTXS */
    /* 50 */ 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,      /* SWAP_BUFFERS */
    /* 60 */ 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,      /* VIEWPORT */
    /* 70 */ 3,2,1,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,      /* tests */
};

static void apply_mtx_load(const Mat4* m)
{
    switch (g_mtx_mode) {
    case 0: g_proj_mtx = *m; G.clip_dirty = 1; break;
    case 1: g_pos_mtx = *m; G.clip_dirty = 1; break;
    case 2: g_pos_mtx = *m; g_vec_mtx = *m; G.clip_dirty = 1; break;
    case 3: g_tex_mtx = *m; break;
    }
}

static void apply_mtx_mul(const Mat4* m)
{
    switch (g_mtx_mode) {
    case 0: mat_mul(&g_proj_mtx, m, &g_proj_mtx); G.clip_dirty = 1; break;
    case 1: mat_mul(&g_pos_mtx, m, &g_pos_mtx); G.clip_dirty = 1; break;
    case 2: mat_mul(&g_pos_mtx, m, &g_pos_mtx); mat_mul(&g_vec_mtx, m, &g_vec_mtx); G.clip_dirty = 1; break;
    case 3: mat_mul(&g_tex_mtx, m, &g_tex_mtx); break;
    }
}

/* Every command except the per-vertex ones, which gx_run handles itself. */
static __attribute__((noinline)) void exec_cmd(uint8_t cmd, const uint32_t* p)
{
    if (cmd != 0x21)
        G.light_dirty = 1;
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
            G.clip_dirty = 1;
        } else if (g_mtx_mode == 1 || g_mtx_mode == 2) {
            int n = (int)((int32_t)(p[0] << 26) >> 26);
            g_pv_sp -= n;
            if (g_pv_sp < 0) g_pv_sp = 0;
            if (g_pv_sp > 31) g_pv_sp = 31;
            g_pos_mtx = g_pos_stack[g_pv_sp];
            g_vec_mtx = g_vec_stack[g_pv_sp];
            G.clip_dirty = 1;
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
            G.clip_dirty = 1;
        } else if (g_mtx_mode == 1 || g_mtx_mode == 2) {
            int idx = (int)(p[0] & 31u);
            g_pos_mtx = g_pos_stack[idx];
            g_vec_mtx = g_vec_stack[idx];
            G.clip_dirty = 1;
        }
        break;
    case 0x15: /* MTX_IDENTITY */
    {
        static Mat4 id; mat_ident(&id);
        apply_mtx_load(&id);
        break;
    }
    case 0x16: /* MTX_LOAD_4x4 */
    case 0x18: /* MTX_MULT_4x4 */
    {
        static Mat4 m;
        for (int i = 0; i < 16; i++) m.m[i] = (float)(int32_t)p[i] * FX_TO_F;
        if (cmd == 0x16) apply_mtx_load(&m); else apply_mtx_mul(&m);
        break;
    }
    case 0x17: /* MTX_LOAD_4x3 */
    {
        static Mat4 m; mat_ident(&m);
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
        case 0: mat_mul_4x3_left(&g_proj_mtx, p); G.clip_dirty = 1; break;
        case 1: mat_mul_4x3_left(&g_pos_mtx, p);  G.clip_dirty = 1; break;
        case 2: mat_mul_4x3_left(&g_pos_mtx, p); mat_mul_4x3_left(&g_vec_mtx, p); G.clip_dirty = 1; break;
        case 3: mat_mul_4x3_left(&g_tex_mtx, p); break;
        }
        break;
    }
    case 0x1A: /* MTX_MULT_3x3 */
    {
        switch (g_mtx_mode) {
        case 0: mat_mul_3x3_left(&g_proj_mtx, p); G.clip_dirty = 1; break;
        case 1: mat_mul_3x3_left(&g_pos_mtx, p);  G.clip_dirty = 1; break;
        case 2: mat_mul_3x3_left(&g_pos_mtx, p); mat_mul_3x3_left(&g_vec_mtx, p); G.clip_dirty = 1; break;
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
        case 0: mat_scale_left(&g_proj_mtx, sx, sy, sz); G.clip_dirty = 1; break;
        case 1:
        case 2: mat_scale_left(&g_pos_mtx, sx, sy, sz);  G.clip_dirty = 1; break;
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
        case 0: mat_trans_left(&g_proj_mtx, tx, ty, tz); G.clip_dirty = 1; break;
        case 1: mat_trans_left(&g_pos_mtx, tx, ty, tz);  G.clip_dirty = 1; break;
        case 2: mat_trans_left(&g_pos_mtx, tx, ty, tz); mat_trans_left(&g_vec_mtx, tx, ty, tz); G.clip_dirty = 1; break;
        case 3: mat_trans_left(&g_tex_mtx, tx, ty, tz); break;
        }
        break;
    }
    case 0x20: /* COLOR */
        G.color = rgb555_to_abgr((uint16_t)p[0], 255);
        break;
    case 0x21: /* NORMAL -> compute DS directional lighting into G.color */
    {
        float nx = s10_to_f(p[0]);
        float ny = s10_to_f(p[0] >> 10);
        float nz = s10_to_f(p[0] >> 20);
        const float* vm = g_vec_mtx.m;
        float tx = nx * vm[0] + ny * vm[4] + nz * vm[8];
        float ty = nx * vm[1] + ny * vm[5] + nz * vm[9];
        float tz = nx * vm[2] + ny * vm[6] + nz * vm[10];

        if ((G.tex_param >> 30) == 2) {
            /* Environment mapping (texgen normal) */
            const float* tm = g_tex_mtx.m;
            G.s = tx * tm[0] + ty * tm[4] + tz * tm[8]  + G.raw_s;
            G.t = tx * tm[1] + ty * tm[5] + tz * tm[9]  + G.raw_t;
        }

        float cr = g_mat_emi[0], cg = g_mat_emi[1], cb = g_mat_emi[2];
        uint32_t lmask = G.poly_attr_cur & 0xFu;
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
        G.color = 0xFF000000u | (b8 << 16) | (g8 << 8) | r8;
        break;
    }
    case 0x29: /* POLYGON_ATTR */
        g_poly_attr_next = p[0];
        break;
    case 0x2A: /* TEXIMAGE_PARAM */
        G.tex_param = p[0];
        break;
    case 0x2B: /* PLTT_BASE */
        g_pltt_base = p[0];
        break;
    case 0x30: /* DIF_AMB */
        rgb555_to_f3((uint16_t)(p[0] & 0x7FFFu), g_mat_diff);
        rgb555_to_f3((uint16_t)((p[0] >> 16) & 0x7FFFu), g_mat_amb);
        if (p[0] & 0x8000u)
            G.color = rgb555_to_abgr((uint16_t)(p[0] & 0x7FFFu), 255);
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

static void begin_vtxs(uint32_t prim)
{
    close_draw();
    G.poly_attr_cur = g_poly_attr_next;
    uint32_t alpha5 = (G.poly_attr_cur >> 16) & 0x1Fu;
    Ds3dScene* sc = &g_scenes[g_build_idx];
    if (sc->num_draws >= DS3D_MAX_DRAWS)
        return;
    Ds3dDraw* d = &sc->draws[sc->num_draws++];
    d->first_vert = (uint32_t)(G.next_vert - sc->verts);
    d->num_verts = 0;
    d->prim_type = (uint8_t)(prim & 3u);
    d->cull_mode = (uint8_t)((G.poly_attr_cur >> 6) & 3u);
    d->tex_param = G.tex_param;
    d->pltt_base = g_pltt_base;
    d->poly_attr = G.poly_attr_cur;
    d->vp_x0 = g_vp_x0; d->vp_y0 = g_vp_y0;
    d->vp_x1 = g_vp_x1; d->vp_y1 = g_vp_y1;
    uint32_t texfmt = (G.tex_param >> 26) & 7u;
    d->is_translucent = (uint8_t)((alpha5 > 0 && alpha5 < 31) || texfmt == 1 || texfmt == 6);
    d->depth_equal = (uint8_t)((G.poly_attr_cur & GX_POLYGON_ATTR_MISC_DEPTHTEST_DECAL) != 0);
    d->xlu_depth_write = (uint8_t)((G.poly_attr_cur & GX_POLYGON_ATTR_MISC_XLU_DEPTH_UPDATE) != 0);
    d->invisible = 0;
    d->list = -1;
    G.draw = d;
    G.out_and = ~0u;
}

/* Texture coordinates made from the matrix (texgen 1: from the texcoord, 3: from the position). */
static __attribute__((noinline)) void texgen_vertex(Ds3dVert* v)
{
    const float* tm = g_tex_mtx.m;
    if ((G.tex_param >> 30) == 1) {
        /* DS TexCoord transform: [S_px, T_px, 1/16, 1/16] * texMtx (NNS_G3d pre-shifts trans by << 4) */
        v->u = G.raw_s * tm[0] + G.raw_t * tm[4] + (tm[8]  + tm[12]) * (1.0f / 16.0f);
        v->v = G.raw_s * tm[1] + G.raw_t * tm[5] + (tm[9]  + tm[13]) * (1.0f / 16.0f);
    } else {
        float x = G.vtx[0], y = G.vtx[1], z = G.vtx[2];
        v->u = x * tm[0] + y * tm[4] + z * tm[8]  + G.raw_s;
        v->v = x * tm[1] + y * tm[5] + z * tm[9]  + G.raw_t;
    }
}

/* Runs packed commands until the words run out; a command cut off by the end is kept for the next call.
 * This is where most of the 3D time goes, so the per-vertex commands are inline, keep their state in registers and
 * do their maths on the VFPU without moving results back to the CPU (each move waits for the whole pipeline):
 *   M700 clip matrix | C500/C510/C520 light vectors | C530 = s, t, packed color, smallest w
 *   C600 position    | C610-C631 scratch            | S632/S633 z range
 * exec_cmd works on G instead: SAVE before it, LOAD after it. It only touches M000-M200. */
static __attribute__((noinline)) void gx_run(uint32_t cmds, const uint32_t* p, const uint32_t* end)
{
    static const void* go[256];
    if (!go[0]) {
        for (int i = 0; i < 256; i++) go[i] = &&cold;
        go[0x00] = &&nop;
        go[0x21] = &&normal;
        go[0x22] = &&texcoord;
        go[0x23] = &&vtx_16;
        go[0x24] = &&vtx_10;
        go[0x25] = &&vtx_xy;
        go[0x26] = &&vtx_xz;
        go[0x27] = &&vtx_yz;
        go[0x28] = &&vtx_diff;
        go[0x40] = &&begin;
        go[0x41] = &&end_vtxs;
    }

    uint32_t c;
    int clip_loaded = 0, light_loaded = 0, new_st = 0;
    Ds3dVert *v, *last;  /* next vertex; v == last: no room or no open primitive */
    uint32_t out_and;
    int32_t min_w, max_w;

#define LOAD_DRAW() do { v = G.next_vert; last = G.draw ? G.end_vert : v; out_and = G.out_and; } while (0)
#define SAVE_DRAW() do { G.next_vert = v; G.out_and = out_and; } while (0)
#define LOAD() do { \
        LOAD_DRAW(); min_w = G.min_w; max_w = G.max_w; \
        __asm__ volatile("lv.q C600, 0(%0)\n lv.q C530, 16(%0)\n lv.s S632, 32(%0)\n lv.s S633, 36(%0)\n" \
                         : : "r"(&G) : "memory"); \
    } while (0)
#define SAVE() do { \
        SAVE_DRAW(); G.min_w = min_w; G.max_w = max_w; \
        __asm__ volatile("sv.q C600, 0(%0)\n sv.q C530, 16(%0)\n sv.s S632, 32(%0)\n sv.s S633, 36(%0)\n" \
                         : : "r"(&G) : "memory"); \
        if (new_st) { G.raw_s = G.s; G.raw_t = G.t; new_st = 0; } \
    } while (0)
#define NEXT() do { \
        if (cmds == 0) goto word; \
        c = (uint8_t)cmds; cmds >>= 8; \
        goto *go[c]; \
    } while (0)
#define NEED(N) do { if (__builtin_expect(p + (N) > end, 0)) goto cut_off; } while (0)

    LOAD();
    NEXT();

word:
    if (p >= end) {
        SAVE();
        return;
    }
    cmds = *p++;
nop:
    NEXT();

cold:
    {
        uint32_t need = k_params[c];
        NEED(need);
        SAVE();
        exec_cmd((uint8_t)c, p);
        LOAD();
        p += need;
        if (G.light_dirty) light_loaded = 0;
    }
    NEXT();

cut_off:
    g_fifo_cmds = cmds;
    g_cur_cmd = (uint8_t)c;
    g_param_need = k_params[c];
    g_param_got = 0;
    while (p < end) g_params[g_param_got++] = *p++;
    SAVE();
    return;

normal:
    NEED(1);
    if (__builtin_expect(!light_loaded, 0)) {
        if ((G.poly_attr_cur & 0xFu) != 1u || (G.tex_param >> 30) == 2u)
            goto cold; /* several lights, or texture coordinates from the normal */
        if (G.light_dirty) update_light();
        __asm__ volatile("lv.q C500, 0(%0)\n lv.q C510, 16(%0)\n lv.q C520, 32(%0)\n" : : "r"(G.normal_to_light));
        light_loaded = 1;
    }
    {
        uint32_t n = *p++;
        __asm__ volatile(
            "mtv %0, S000\n mtv %1, S001\n mtv %2, S002\n"
            "vi2f.t C000, C000, 31\n"          /* 10-bit fractions of 512 */
            "vdot.t S010, C000, C500\n"
            "vfim.s S011, 255\n"
            "vsat0.s S010, S010\n"
            "vscl.q C020, C520, S010\n"
            "vadd.q C020, C020, C510\n"
            "vsat0.q C020, C020\n"
            "vscl.q C020, C020, S011\n"
            "vf2iz.q C020, C020, 23\n"
            "vi2uc.q S532, C020\n"
            : : "r"(n << 22), "r"((n << 12) & 0xFFC00000u), "r"((n << 2) & 0xFFC00000u));
    }
    NEXT();

texcoord: /* two signed 12.4 values */
    NEED(1);
    __asm__ volatile("lv.s S000, 0(%0)\n vs2i.s C000, S000\n vi2f.p C530, C000, 20\n" : : "r"(p), "m"(*p));
    p++;
    new_st = 1;
    NEXT();

vtx_16:
    NEED(2);
    __asm__ volatile("lv.s S600, 0(%0)\n lv.s S602, 4(%0)\n vs2i.s C600, S600\n vs2i.s C602, S602\n"
                     "vi2f.q C600, C600, 28\n" : : "r"(p), "m"(p[0]), "m"(p[1]));
    p += 2;
    goto vertex;

vtx_10:
    NEED(1);
    __asm__ volatile("mtv %0, S600\n mtv %1, S601\n mtv %2, S602\n vi2f.t C600, C600, 28\n"
                     : : "r"(p[0] << 22), "r"((p[0] << 12) & 0xFFC00000u), "r"((p[0] << 2) & 0xFFC00000u));
    p++;
    goto vertex;

vtx_xy:
    NEED(1);
    __asm__ volatile("lv.s S000, 0(%0)\n vs2i.s C000, S000\n vi2f.p C600, C000, 28\n" : : "r"(p), "m"(*p));
    p++;
    goto vertex;

vtx_xz:
    NEED(1);
    __asm__ volatile("lv.s S000, 0(%0)\n vs2i.s C000, S000\n vi2f.p C000, C000, 28\n"
                     "vmov.s S600, S000\n vmov.s S602, S001\n" : : "r"(p), "m"(*p));
    p++;
    goto vertex;

vtx_yz:
    NEED(1);
    __asm__ volatile("lv.s S000, 0(%0)\n vs2i.s C000, S000\n vi2f.p C000, C000, 28\n"
                     "vmov.s S601, S000\n vmov.s S602, S001\n" : : "r"(p), "m"(*p));
    p++;
    goto vertex;

vtx_diff:
    NEED(1);
    __asm__ volatile("mtv %0, S000\n mtv %1, S001\n mtv %2, S002\n vi2f.t C000, C000, 12\n"
                     "vadd.t C600, C600, C000\n"
                     : : "r"((int32_t)(p[0] << 22) >> 22), "r"((int32_t)(p[0] << 12) >> 22),
                         "r"((int32_t)(p[0] << 2) >> 22));
    p++;
    goto vertex;

begin:
    NEED(1);
    SAVE_DRAW();
    begin_vtxs(*p++);
    LOAD_DRAW();
    if ((G.poly_attr_cur & 0xFu) != 1u) light_loaded = 0;
    NEXT();

end_vtxs:
    SAVE_DRAW();
    close_draw();
    last = v;
    NEXT();

vertex:
    if (__builtin_expect(v == last, 0))
        NEXT();
    if (__builtin_expect(!clip_loaded | G.clip_dirty, 0)) {
        update_clip();
        __asm__ volatile("lv.q C700, 0(%0)\n lv.q C710, 16(%0)\n lv.q C720, 32(%0)\n lv.q C730, 48(%0)\n"
                         : : "r"(g_clip_mtx.m));
        clip_loaded = 1;
    }
    if (((uintptr_t)v & 63u) == 0)
        ds_new_cache_line(v);
    /* Clip position, and the signs of the distances to the 4 side planes, the near plane and the smallest w
     * (vi2c packs the top byte of each float into one word). */
    __asm__ volatile(
        "vhtfm4.q C610, E700, C600\n"
        "sv.s S530, 16(%0)\n"
        "sv.s S531, 20(%0)\n"
        "sv.s S532, 24(%0)\n"
        "vadd.q C620, C610[w,w,w,w], C610[x,-x,y,-y]\n"
        "vadd.s S630, S612, S613\n"
        "vsub.s S631, S613, S533\n"
        "sv.q C610, 0(%0)\n"
        "vmin.s S632, S632, S612\n"
        "vmax.s S633, S633, S612\n"
        "vi2c.q S000, C620\n"
        "vi2c.q S001, C630\n"
        : : "r"(v) : "memory");
    if (__builtin_expect(G.tex_param & 0x40000000u, 0)) {
        SAVE();
        texgen_vertex(v);
    }
    {
        int32_t w;
        uint32_t side, front;
        memcpy(&w, &v->w, 4);
        __asm__ volatile("mfv %0, S000\n mfv %1, S001\n" : "=r"(side), "=r"(front));
        uint32_t flags = (side & 0x80808080u) | ((front & 0x8080u) >> 1);
        v->flags = flags;
        v++;
        out_and &= flags;
        if (!(flags & DS3D_FLAG_NEAR)) {
            if (w < min_w) min_w = w;
            if (w > max_w) max_w = w;
        }
    }
    NEXT();
#undef LOAD_DRAW
#undef SAVE_DRAW
#undef LOAD
#undef SAVE
#undef NEXT
#undef NEED
}

/* One complete command with its parameters */
static void gx_one(uint8_t cmd, const uint32_t* p)
{
    gx_run(cmd, p, p + k_params[cmd]);
}

static void drain_zero_param_cmds(void)
{
    while (g_fifo_cmds != 0 && g_param_need == 0) {
        uint8_t c = (uint8_t)(g_fifo_cmds & 0xFFu);
        g_fifo_cmds >>= 8;
        if (c == 0) continue;
        int need = k_params[c];
        if (need == 0) {
            gx_one(c, g_params);
        } else {
            g_cur_cmd = c;
            g_param_need = need;
            g_param_got = 0;
            break;
        }
    }
}

static inline uint32_t f3_to_bgr(const float c[3])
{
    uint32_t out = 0;
    for (int i = 0; i < 3; i++) {
        float v = c[i] < 0.0f ? 0.0f : c[i] > 1.0f ? 1.0f : c[i];
        out |= (uint32_t)(v * 255.0f + 0.5f) << (i * 8);
    }
    return out;
}

/* Matrix of one key: GE units to view space, with the key's scale. Then the key's bounding box in clip space as
 * center and extent. */
static inline void key_matrix(float* out, const Mat4* pos, const GxKey* key, const Mat4* proj, float bounds[8])
{
    static const float unit __attribute__((aligned(16))) = 8.0f; /* 32768 / 4096 */
    __asm__ volatile(
        "lv.q C000,  0(%3)\n lv.q C010, 16(%3)\n lv.q C020, 32(%3)\n lv.q C030, 48(%3)\n"
        "lv.s S200,  0(%2)\n lv.s S201,  4(%2)\n lv.s S202,  8(%2)\n lv.s S203, 0(%5)\n"
        "lv.q C100,  0(%1)\n lv.q C110, 16(%1)\n lv.q C120, 32(%1)\n lv.q C130, 48(%1)\n"
        "vscl.t C200, C200, S203\n"
        "vscl.q C100, C100, S200\n vscl.q C110, C110, S201\n vscl.q C120, C120, S202\n"
        "lv.q C230, 16(%2)\n"
        "sv.q C100,  0(%0)\n sv.q C110, 16(%0)\n sv.q C120, 32(%0)\n sv.q C130, 48(%0)\n"
        /* M300 = clip matrix of the key */
        "vtfm4.q C300, E000, C100\n vtfm4.q C310, E000, C110\n"
        "vtfm4.q C320, E000, C120\n vtfm4.q C330, E000, C130\n"
        "vtfm4.q C210, E300, C230\n"
        "lv.q C230, 32(%2)\n"
        "vabs.q C300, C300\n vabs.q C310, C310\n vabs.q C320, C320\n"
        "vscl.q C300, C300, S230\n vscl.q C310, C310, S231\n vscl.q C320, C320, S232\n"
        "vadd.q C300, C300, C310\n vadd.q C300, C300, C320\n"
        "sv.q C210, 0(%4)\n sv.q C300, 16(%4)\n"
        : : "r"(out), "r"(pos->m), "r"(key), "r"(proj->m), "r"(bounds), "r"(&unit) : "memory");
}

/* Sends a whole display list as one draw that the GE transforms. Returns 0 if the decoder has to do it. */
static int send_converted(const uint32_t* words, uint32_t count, uint32_t prefix)
{
    if (G.draw)
        return 0;
    const GxList* l = gxl_get(words, count, prefix, g_scene_no);
    if (!l)
        return 0;
    Ds3dScene* sc = &g_scenes[g_build_idx];
    if (sc->num_draws >= DS3D_MAX_DRAWS || sc->num_lists >= DS3D_MAX_LISTS ||
        sc->num_mtxs + l->num_keys > DS3D_MAX_MTXS || (l->uses_matrices && (g_mtx_mode == 0 || g_mtx_mode == 3))) {
        g_gxl_stats.back_scene++;
        return 0;
    }
    uint32_t tex_param = G.tex_param;
    uint32_t texgen = ((tex_param >> 26) & 7u) ? tex_param >> 30 : 0u;
    const float* tm = g_tex_mtx.m;
    if (texgen > 1 || (texgen == 1 && (tm[1] != 0.0f || tm[4] != 0.0f))) {
        g_gxl_stats.back_texgen++;
        return 0;
    }

    float (*mtx)[16] = &sc->mtxs[sc->num_mtxs];
    uint32_t hidden = ~0u;
    float lo_w = 1e30f, hi_w = 0.0f, lo_z = 1e30f, hi_z = -1e30f;
    int near_hit = 0, guard_hit = 0;
    for (int k = 0; k < l->num_keys; k++) {
        static float b[8] __attribute__((aligned(16)));
        const GxKey* key = &l->keys[k];
        key_matrix(mtx[k], key->stack < 0 ? &g_pos_mtx : &g_pos_stack[key->stack], key, &g_proj_mtx, b);
        float w0 = b[3] - b[7], w1 = b[3] + b[7];
        uint32_t out = 0;
        if (b[0] - b[4] > w1) out |= 1;
        if (b[0] + b[4] < -w1) out |= 2;
        if (b[1] - b[5] > w1) out |= 4;
        if (b[1] + b[5] < -w1) out |= 8;
        if (b[2] + b[6] < -w1) out |= 16;
        hidden &= out;
        /* The GE drops triangles that reach far outside the screen, and clips at another near plane than the DS */
        if (w0 <= 1e-3f || b[2] - b[6] + w0 < 0.0f) near_hit = 1;
        if (fabsf(b[0]) + b[4] > 6.5f * w0 || fabsf(b[1]) + b[5] > 6.5f * w0) guard_hit = 1;
        if (w0 < lo_w) lo_w = w0;
        if (w1 > hi_w) hi_w = w1;
        if (b[2] - b[6] < lo_z) lo_z = b[2] - b[6];
        if (b[2] + b[6] > hi_z) hi_z = b[2] + b[6];
    }
    if (!hidden && near_hit) { g_gxl_stats.back_near++; return 0; }
    if (!hidden && guard_hit) { g_gxl_stats.back_guard++; return 0; }

    begin_vtxs(l->end_prim);
    Ds3dDraw* d = G.draw;
    G.draw = NULL;
    if (hidden || d->cull_mode == 0) {
        sc->num_draws--;
        g_gxl_stats.hidden++;
    } else {
        Ds3dList* g = &sc->lists[sc->num_lists];
        d->list = (int32_t)sc->num_lists++;
        memcpy(g->proj, g_proj_mtx.m, sizeof(g->proj));
        g->batches = l->batches;
        g->num_batches = l->num_batches;
        g->first_mtx = sc->num_mtxs;
        sc->num_mtxs += l->num_keys;
        g->color_mode = l->color_mode;
        g->num_lights = 0;
        g->color = G.color;

        float s0 = l->has_uv ? (float)l->uv_min[0] * (1.0f / 16.0f) : G.raw_s;
        float t0 = l->has_uv ? (float)l->uv_min[1] * (1.0f / 16.0f) : G.raw_t;
        float su = 1.0f, sv = 1.0f, ou = 0.0f, ov = 0.0f;
        if (texgen == 1) { /* as in texgen_vertex */
            su = tm[0]; ou = (tm[8] + tm[12]) * (1.0f / 16.0f);
            sv = tm[5]; ov = (tm[9] + tm[13]) * (1.0f / 16.0f);
        }
        g->uv_scale[0] = su * (1.0f / 16.0f); g->uv_offset[0] = s0 * su + ou;
        g->uv_scale[1] = sv * (1.0f / 16.0f); g->uv_offset[1] = t0 * sv + ov;

        if (l->color_mode == GXL_LIT) {
            /* The GE makes normals and lights unit length; the DS does not, so their length goes into the colour. */
            const Mat4* vec = l->keys[0].stack < 0 ? &g_vec_mtx : &g_vec_stack[l->keys[0].stack];
            const float* vm = vec->m;
            float vec_len = sqrtf(vm[0] * vm[0] + vm[1] * vm[1] + vm[2] * vm[2]);
            float base[3] = { g_mat_emi[0], g_mat_emi[1], g_mat_emi[2] };
            uint32_t mask = G.poly_attr_cur & 0xFu;
            for (int i = 0; i < 4; i++) {
                if (!(mask & (1u << i))) continue;
                const float* dir = g_light_dir[i];
                float len = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
                float inv = len > 1e-6f ? -1.0f / len : 0.0f;
                float strength = len * vec_len;
                float col[3];
                for (int c = 0; c < 3; c++) {
                    base[c] += g_mat_amb[c] * g_light_col[i][c];
                    col[c] = g_light_col[i][c] * strength;
                    g->light_dir[g->num_lights][c] = dir[c] * inv;
                }
                g->light_color[g->num_lights++] = f3_to_bgr(col);
            }
            g->emissive = f3_to_bgr(base);
            g->diffuse = f3_to_bgr(g_mat_diff);
        }

        union { float f; int32_t i; } a = { lo_w }, b = { hi_w };
        if (a.i < G.min_w) G.min_w = a.i;
        if (b.i > G.max_w) G.max_w = b.i;
        if (lo_z < G.min_z) G.min_z = lo_z;
        if (hi_z > G.max_z) G.max_z = hi_z;
        g_gxl_stats.drawn++;
        g_gxl_stats.drawn_verts += l->num_verts;
    }

    /* Leave everything as the list's own commands would have */
    if (l->end_stack >= 0) {
        g_pos_mtx = g_pos_stack[l->end_stack];
        g_vec_mtx = g_vec_stack[l->end_stack];
        G.clip_dirty = 1;
        G.light_dirty = 1;
    }
    if (l->uses_matrices) {
        mat_scale_left(&g_pos_mtx, l->end_scale[0], l->end_scale[1], l->end_scale[2]);
        G.clip_dirty = 1;
    }
    for (int i = 0; i < 3; i++) G.vtx[i] = (float)l->end_pos[i] * FX_TO_F;
    if (l->has_uv) {
        G.s = G.raw_s = (float)l->end_uv[0] * (1.0f / 16.0f);
        G.t = G.raw_t = (float)l->end_uv[1] * (1.0f / 16.0f);
    }
    if (l->color_mode == GXL_COLOR) exec_cmd(0x20, &l->end_color);
    else if (l->color_mode == GXL_LIT) exec_cmd(0x21, &l->end_color);
    return 1;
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
    G.clip_dirty = 0;
    G.light_dirty = 1;
    G.color = 0xFFFFFFFFu;
    G.small_w = 1e-4f;
    G.poly_attr_cur = 0x001F00C0u;
    g_proj_sp = 0;
    g_pv_sp = 0;
    g_fifo_cmds = 0;
    g_param_need = 0;
    g_param_got = 0;
    open_scene();
    g_vp_x0 = 0; g_vp_y0 = 0; g_vp_x1 = 255; g_vp_y1 = 191;
}

void psp_gx_fifo_send(const uint32_t* words, uint32_t count)
{
    const uint32_t* end = words + count;
    if (count >= 24) {
        /* NNS_G3dGeSendDL sends the first command word of a short list on its own */
        int split = g_param_need > 0 && g_param_got == 0;
        if (split || g_param_need == 0) {
            uint32_t prefix = split ? (g_fifo_cmds << 8) | g_cur_cmd : 0u;
            if (send_converted(words, count, prefix)) {
                g_fifo_cmds = 0;
                g_param_need = 0;
                return;
            }
        }
    }
    while (g_param_need > 0 && words < end) /* finish a command that the last call left incomplete */
        psp_gx_fifo_write(*words++);
    if (words < end)
        gx_run(0, words, end);
}

void psp_gx_fifo_write(u32 value)
{
    if (g_param_need > 0) {
        g_params[g_param_got++] = value;
        if (g_param_got >= g_param_need) {
            uint8_t c = g_cur_cmd;
            g_param_need = 0;
            g_param_got = 0;
            gx_one(c, g_params);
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
    int need = k_params[cmd];
    if (need == 0) {
        gx_one(cmd, &value);
        return;
    }
    if (g_param_need > 0 && g_cur_cmd == cmd) {
        g_params[g_param_got++] = value;
        if (g_param_got >= g_param_need) {
            g_param_need = 0;
            g_param_got = 0;
            gx_one(cmd, g_params);
        }
    } else if (need == 1) {
        gx_one(cmd, &value);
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
    close_draw();
    sc->num_verts = (uint32_t)(G.next_vert - sc->verts);
    sc->min_w = G.min_w;
    sc->max_w = G.max_w;
    sc->min_z = G.min_z;
    sc->max_z = G.max_z;
    sc->clear_color = GX_REG32(0x04000350u);
    sc->clear_depth = GX_REG16(0x04000354u);
    sc->disp3dcnt   = REG_DISP3DCNT;
    sc->alpha_ref   = GX_REG8(0x04000340u) & 0x1Fu;
    sc->manual_sort = (uint8_t)(sort_mode & 1u);
    sc->w_buffer    = (uint8_t)(buffer_mode & 1u);
    sc->valid = 1;

    /* Flip to next build buffer */
    g_build_idx ^= 1;
    open_scene();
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
    G.clip_dirty = 1;
    G.light_dirty = 1;
}

void G3X_InitMtxStack()
{
    G3X_ResetMtxStack();
    mat_ident(&g_proj_mtx);
    G.clip_dirty = 1;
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
        G.clip_dirty = 1;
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
        G.clip_dirty = 1;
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
        G.clip_dirty = 1;
    }
}

} /* extern "C" */

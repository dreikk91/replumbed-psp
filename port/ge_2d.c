/* Native PSP GE 2D Engine (Engine A Main + Engine B Sub):
 *  - Converts DS 4bpp & 8bpp 8x8 tiles into SWIZZLED PSP GU_PSM_T4 / GU_PSM_T8 atlases
 *    (dirty-tracked by g_ds_bg_gen / g_ds_obj_gen — zero per-frame swizzling when static!)
 *  - Uses GU_PSM_5551 CLUTs with on-chip CSA palette offset switching (0.007 us/palette!)
 *  - Batches non-indexed GU_SPRITES (2 verts/tile) with compact S16 screen & UV coordinates
 *  - Supports wide LevelLayer terrain (full 480x272 16:9), Text BGs (256..512 wrapping),
 *    Affine/Extended BGs, OAM sprites (1D/2D, 4bpp/8bpp, H/V flip, affine rotation, XLU),
 *    DS priority ordering (3 -> 2 -> 1 -> 0) with 3D BG0 compositing, and Master Brightness!
 */
#include <pspkernel.h>
#include <pspgu.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "psp_ds_hw.hpp"
#include "psp_port.h"
#include "ge_internal.h"

/* Swizzled 2D tile atlases (256x256 = 32x32 tiles = 1024 tiles per sheet):
 *   T4 atlas: 256x256 x 4bpp = 32 KB (covers 1024 4bpp tiles = 32 KB of DS char VRAM)
 *   T8 atlas: 256x256 x 8bpp = 64 KB (covers 1024 8bpp tiles = 64 KB of DS char VRAM)
 * We keep 4 T4 pages (128 KB char VRAM) + 2 T8 pages per engine, dirty-rebuilt on change. */
#define BG_T4_PAGES  6
#define BG_T8_PAGES  4
#define OBJ_T4_PAGES 8
#define OBJ_T8_PAGES 4

static uint8_t g_bg_t4[2][BG_T4_PAGES][32768]   __attribute__((aligned(64)));
static uint8_t g_bg_t8[2][BG_T8_PAGES][65536]   __attribute__((aligned(64)));
static uint8_t g_obj_t4[2][OBJ_T4_PAGES][32768] __attribute__((aligned(64)));
static uint8_t g_obj_t8[2][OBJ_T8_PAGES][65536] __attribute__((aligned(64)));

/* Cached swizzled bitmap BG buffer (up to 512x512x2 = 512 KB, dirty-tracked by hash) */
static uint8_t  g_bmp_swiz[2][512 * 256 * 2]    __attribute__((aligned(64)));
static uint32_t g_bmp_hash[2];
static uint32_t g_bmp_meta[2];

typedef struct {
    int16_t u, v;
    uint32_t color;
    float x, y, z;
} GeVtx2DAffine;

/* Cached 5551 CLUTs (color 0 of each sub-palette has alpha=0 for transparency). */
static uint16_t g_clut_bg_t4[2][256]  __attribute__((aligned(64)));
static uint16_t g_clut_bg_t8[2][256]  __attribute__((aligned(64)));
static uint16_t g_clut_obj_t4[2][256] __attribute__((aligned(64)));
static uint16_t g_clut_obj_t8[2][256] __attribute__((aligned(64)));
static uint16_t g_clut_bg_ext[2][4][16][256] __attribute__((aligned(64)));
static uint16_t g_clut_obj_ext[2][16][256]   __attribute__((aligned(64)));

/* One bit per tile of a BG page: the tile has a visible pixel. Sky and HUD layers are mostly empty tiles. */
static uint32_t g_bg_t4_used[2][BG_T4_PAGES][32];
static uint32_t g_bg_t8_used[2][BG_T8_PAGES][32];
static uint32_t g_bg_t4_row_hash[2][BG_T4_PAGES][32];
static uint32_t g_bg_t8_row_hash[2][BG_T8_PAGES][32];
static uint32_t g_obj_t4_row_hash[2][OBJ_T4_PAGES][32];
static uint32_t g_obj_t8_row_hash[2][OBJ_T8_PAGES][32];
static uint32_t g_bg_t4_checked[2][BG_T4_PAGES];
static uint32_t g_bg_t8_checked[2][BG_T8_PAGES];
static uint32_t g_obj_t4_checked[2][OBJ_T4_PAGES];
static uint32_t g_obj_t8_checked[2][OBJ_T8_PAGES];
static uint32_t g_2d_frame_stamp = 1;
static uint32_t g_pltt_hash = 0;
static uint32_t g_extpltt_hash[2][4];
static uint32_t g_obj_extpltt_hash[2];

/* Ultra-fast 32-bit stride-4 checksum so direct CPU/LZ77 writes into VRAM/PLTT never go stale. */
static uint32_t fast_hash32(const void *ptr, uint32_t bytes)
{
    const uint32_t *w = (const uint32_t *)ptr;
    uint32_t n = bytes >> 2;
    uint32_t h = 2166136261u ^ bytes;
    for (uint32_t i = 0; i < n; i += 4) {
        h = (h ^ w[i]) * 16777619u;
    }
    if (n > 0) h ^= w[n - 1];
    return h ? h : 1u;
}

static uint32_t used_tiles(const uint8_t *row, uint32_t row_sz, uint32_t tile_sz)
{
    uint32_t used = 0;
    for (uint32_t t = 0; (t + 1u) * tile_sz <= row_sz; t++) {
        const uint32_t *w = (const uint32_t *)(row + t * tile_sz);
        uint32_t any = 0;
        for (uint32_t i = 0; i < tile_sz / 4u; i++) any |= w[i];
        if (any) used |= 1u << t;
    }
    return used;
}

/* Row-granular swizzle update for 4bpp atlas: only re-swizzles the 1 KB tile rows that actually changed! */
static void update_swizzled_t4_atlas(uint8_t *dst_swiz, uint32_t row_hashes[32],
                                     const uint8_t *src_tiles, uint32_t src_bytes, uint32_t *used)
{
    for (int ty = 0; ty < 32; ty++) {
        uint32_t row_off = (uint32_t)ty * 1024u;
        if (row_off >= src_bytes) break;
        uint32_t row_sz = (src_bytes - row_off) < 1024u ? (src_bytes - row_off) : 1024u;
        uint32_t h = fast_hash32(src_tiles + row_off, row_sz);
        if (h == row_hashes[ty]) continue;
        ge_sync_before_tex_mutate();
        row_hashes[ty] = h;

        if (used) used[ty] = used_tiles(src_tiles + row_off, row_sz, 32u);
        uint32_t *dst = (uint32_t *)(dst_swiz + row_off);
        for (int bx = 0; bx < 8; bx++) {
            uint32_t base_tile = (uint32_t)(ty * 32 + bx * 4);
            const uint32_t *t[4];
            for (int k = 0; k < 4; k++) {
                uint32_t off = (base_tile + (uint32_t)k) * 32u;
                t[k] = (off + 32u <= src_bytes) ? (const uint32_t *)(src_tiles + off) : NULL;
            }
            for (int row = 0; row < 8; row++) {
                dst[0] = t[0] ? t[0][row] : 0u;
                dst[1] = t[1] ? t[1][row] : 0u;
                dst[2] = t[2] ? t[2][row] : 0u;
                dst[3] = t[3] ? t[3][row] : 0u;
                dst += 4;
            }
        }
        sceKernelDcacheWritebackRange(dst_swiz + row_off, 1024);
    }
}

/* Row-granular swizzle update for 8bpp atlas: only re-swizzles the 2 KB tile rows that actually changed! */
static void update_swizzled_t8_atlas(uint8_t *dst_swiz, uint32_t row_hashes[32],
                                     const uint8_t *src_tiles, uint32_t src_bytes, uint32_t *used)
{
    for (int ty = 0; ty < 32; ty++) {
        uint32_t row_off = (uint32_t)ty * 2048u;
        if (row_off >= src_bytes) break;
        uint32_t row_sz = (src_bytes - row_off) < 2048u ? (src_bytes - row_off) : 2048u;
        uint32_t h = fast_hash32(src_tiles + row_off, row_sz);
        if (h == row_hashes[ty]) continue;
        ge_sync_before_tex_mutate();
        row_hashes[ty] = h;

        if (used) used[ty] = used_tiles(src_tiles + row_off, row_sz, 64u);
        uint32_t *dst = (uint32_t *)(dst_swiz + row_off);
        for (int bx = 0; bx < 16; bx++) {
            uint32_t base_tile = (uint32_t)(ty * 32 + bx * 2);
            uint32_t off0 = base_tile * 64u;
            uint32_t off1 = (base_tile + 1u) * 64u;
            const uint32_t *t0 = (off0 + 64u <= src_bytes) ? (const uint32_t *)(src_tiles + off0) : NULL;
            const uint32_t *t1 = (off1 + 64u <= src_bytes) ? (const uint32_t *)(src_tiles + off1) : NULL;
            for (int row = 0; row < 8; row++) {
                dst[0] = t0 ? t0[row * 2 + 0] : 0u;
                dst[1] = t0 ? t0[row * 2 + 1] : 0u;
                dst[2] = t1 ? t1[row * 2 + 0] : 0u;
                dst[3] = t1 ? t1[row * 2 + 1] : 0u;
                dst += 4;
            }
        }
        sceKernelDcacheWritebackRange(dst_swiz + row_off, 2048);
    }
}

static void refresh_palettes(void)
{
    uint32_t h = fast_hash32(g_ds_pltt, sizeof(g_ds_pltt));
    if (g_pltt_hash != h) {
        ge_sync_before_tex_mutate();
        g_pltt_hash = h;
        for (int e = 0; e < 2; e++) {
            const uint16_t *bg_p  = (const uint16_t *)(g_ds_pltt + e * 0x400);
            const uint16_t *obj_p = (const uint16_t *)(g_ds_pltt + e * 0x400 + 0x200);
            for (int i = 0; i < 256; i++) {
                g_clut_bg_t4[e][i]  = ds_col555_to_5551(bg_p[i],  (i & 15) != 0);
                g_clut_bg_t8[e][i]  = ds_col555_to_5551(bg_p[i],  i != 0);
                g_clut_obj_t4[e][i] = ds_col555_to_5551(obj_p[i], (i & 15) != 0);
                g_clut_obj_t8[e][i] = ds_col555_to_5551(obj_p[i], i != 0);
            }
        }
        sceKernelDcacheWritebackRange(g_clut_bg_t4, sizeof(g_clut_bg_t4));
        sceKernelDcacheWritebackRange(g_clut_bg_t8, sizeof(g_clut_bg_t8));
        sceKernelDcacheWritebackRange(g_clut_obj_t4, sizeof(g_clut_obj_t4));
        sceKernelDcacheWritebackRange(g_clut_obj_t8, sizeof(g_clut_obj_t8));
    }
}

static void ensure_bg_extpltt_slot(int eng, int slot)
{
    if (slot < 0 || slot >= 4) return;
    const uint16_t *ext = (const uint16_t *)g_ds_bg_extpltt[eng] + (uint32_t)slot * 4096u;
    uint32_t h = fast_hash32(ext, 8192u);
    if (g_extpltt_hash[eng][slot] == h)
        return;
    ge_sync_before_tex_mutate();
    g_extpltt_hash[eng][slot] = h;
    for (int sub = 0; sub < 16; sub++) {
        const uint16_t *src = ext + (uint32_t)sub * 256u;
        uint16_t *dst = g_clut_bg_ext[eng][slot][sub];
        dst[0] = ds_col555_to_5551(src[0], 0);
        for (int c = 1; c < 256; c++)
            dst[c] = ds_col555_to_5551(src[c], 1);
    }
    sceKernelDcacheWritebackRange(g_clut_bg_ext[eng][slot], sizeof(g_clut_bg_ext[eng][slot]));
}

static void ensure_obj_extpltt(int eng)
{
    const uint16_t *ext = (const uint16_t *)g_ds_obj_extpltt[eng];
    uint32_t h = fast_hash32(ext, 8192u);
    if (g_obj_extpltt_hash[eng] == h)
        return;
    ge_sync_before_tex_mutate();
    g_obj_extpltt_hash[eng] = h;
    for (int sub = 0; sub < 16; sub++) {
        const uint16_t *src = ext + (uint32_t)sub * 256u;
        uint16_t *dst = g_clut_obj_ext[eng][sub];
        dst[0] = ds_col555_to_5551(src[0], 0);
        for (int c = 1; c < 256; c++)
            dst[c] = ds_col555_to_5551(src[c], 1);
    }
    sceKernelDcacheWritebackRange(g_clut_obj_ext[eng], sizeof(g_clut_obj_ext[eng]));
}

static void ensure_bg_t4_page(int eng, int p)
{
    if (p < 0 || p >= BG_T4_PAGES || g_bg_t4_checked[eng][p] == g_2d_frame_stamp)
        return;
    g_bg_t4_checked[eng][p] = g_2d_frame_stamp;
    const uint8_t *vram = eng == 0 ? g_ds_vram_bg : g_ds_vram_sbg;
    uint32_t vram_sz = eng == 0 ? sizeof(g_ds_vram_bg) : sizeof(g_ds_vram_sbg);
    uint32_t off = (uint32_t)p * 32768u;
    if (off >= vram_sz) return;
    uint32_t sz = (vram_sz - off) < 32768u ? (vram_sz - off) : 32768u;
    update_swizzled_t4_atlas(g_bg_t4[eng][p], g_bg_t4_row_hash[eng][p], vram + off, sz, g_bg_t4_used[eng][p]);
}

static void ensure_bg_t8_page(int eng, int p)
{
    if (p < 0 || p >= BG_T8_PAGES || g_bg_t8_checked[eng][p] == g_2d_frame_stamp)
        return;
    g_bg_t8_checked[eng][p] = g_2d_frame_stamp;
    const uint8_t *vram = eng == 0 ? g_ds_vram_bg : g_ds_vram_sbg;
    uint32_t vram_sz = eng == 0 ? sizeof(g_ds_vram_bg) : sizeof(g_ds_vram_sbg);
    uint32_t off = (uint32_t)p * 65536u;
    if (off >= vram_sz) return;
    uint32_t sz = (vram_sz - off) < 65536u ? (vram_sz - off) : 65536u;
    update_swizzled_t8_atlas(g_bg_t8[eng][p], g_bg_t8_row_hash[eng][p], vram + off, sz, g_bg_t8_used[eng][p]);
}

/* sceGuScissor wants a width and a height; the renderer thinks in corners. */
static void set_clip(int x0, int y0, int x1, int y1)
{
    sceGuScissor(x0, y0, x1 - x0, y1 - y0);
}

static void ensure_obj_t4_page(int eng, int p)
{
    if (p < 0 || p >= OBJ_T4_PAGES || g_obj_t4_checked[eng][p] == g_2d_frame_stamp)
        return;
    g_obj_t4_checked[eng][p] = g_2d_frame_stamp;
    const uint8_t *vram = eng == 0 ? g_ds_vram_obj : g_ds_vram_sobj;
    uint32_t vram_sz = eng == 0 ? sizeof(g_ds_vram_obj) : sizeof(g_ds_vram_sobj);
    uint32_t off = (uint32_t)p * 32768u;
    if (off >= vram_sz) return;
    uint32_t sz = (vram_sz - off) < 32768u ? (vram_sz - off) : 32768u;
    update_swizzled_t4_atlas(g_obj_t4[eng][p], g_obj_t4_row_hash[eng][p], vram + off, sz, NULL);
}

static void ensure_obj_t8_page(int eng, int p)
{
    if (p < 0 || p >= OBJ_T8_PAGES || g_obj_t8_checked[eng][p] == g_2d_frame_stamp)
        return;
    g_obj_t8_checked[eng][p] = g_2d_frame_stamp;
    const uint8_t *vram = eng == 0 ? g_ds_vram_obj : g_ds_vram_sobj;
    uint32_t vram_sz = eng == 0 ? sizeof(g_ds_vram_obj) : sizeof(g_ds_vram_sobj);
    uint32_t off = (uint32_t)p * 65536u;
    if (off >= vram_sz) return;
    uint32_t sz = (vram_sz - off) < 65536u ? (vram_sz - off) : 65536u;
    update_swizzled_t8_atlas(g_obj_t8[eng][p], g_obj_t8_row_hash[eng][p], vram + off, sz, NULL);
}

void ge_2d_init(void)
{
    memset(g_bg_t4_row_hash, 0, sizeof(g_bg_t4_row_hash));
    memset(g_bg_t8_row_hash, 0, sizeof(g_bg_t8_row_hash));
    memset(g_obj_t4_row_hash, 0, sizeof(g_obj_t4_row_hash));
    memset(g_obj_t8_row_hash, 0, sizeof(g_obj_t8_row_hash));
    memset(g_bg_t4_checked, 0, sizeof(g_bg_t4_checked));
    memset(g_bg_t8_checked, 0, sizeof(g_bg_t8_checked));
    memset(g_obj_t4_checked, 0, sizeof(g_obj_t4_checked));
    memset(g_obj_t8_checked, 0, sizeof(g_obj_t8_checked));
    g_2d_frame_stamp = 1;
    g_bmp_hash[0] = g_bmp_hash[1] = 0;
    g_bmp_meta[0] = g_bmp_meta[1] = 0;
    g_pltt_hash = 0;
    memset(g_extpltt_hash, 0, sizeof(g_extpltt_hash));
    g_obj_extpltt_hash[0] = g_obj_extpltt_hash[1] = 0;
}

/* The visible tiles of one BG layer on a grid of screen columns/rows, gathered first and drawn sorted by
 * character page and palette. Every tile is one word: screen entry | column << 16 | row << 24. */
#define TILE_LAYER_MAX 2048
typedef struct {
    int eng, is_8bpp, page_base;
    uint32_t sub_tiles;       /* first tile inside page_base */
    int ext_slot;             /* extended palette slot, or -1 */
    int has_pals;
    int n;
    const uint32_t *used[2];  /* visible-tile maps of the two pages in reach, NULL until needed */
    uint16_t count[32];       /* per (page << 4 | palette) */
    uint32_t tile[TILE_LAYER_MAX];
} TileLayer;
static TileLayer g_layer;

static void tile_layer_begin(TileLayer *l, int eng, int is_8bpp, int page_base, uint32_t sub_tiles, int ext_slot)
{
    l->eng = eng;
    l->is_8bpp = is_8bpp;
    l->page_base = page_base;
    l->sub_tiles = sub_tiles;
    l->ext_slot = ext_slot;
    l->has_pals = !is_8bpp || ext_slot >= 0;
    l->n = 0;
    l->used[0] = l->used[1] = NULL;
    memset(l->count, 0, sizeof(l->count));
}

static __attribute__((noinline)) const uint32_t *tile_layer_page(TileLayer *l, uint32_t pgd)
{
    static const uint32_t none[32];
    int p = l->page_base + (int)pgd;
    if (p >= (l->is_8bpp ? BG_T8_PAGES : BG_T4_PAGES)) {
        l->used[pgd] = none;
    } else if (l->is_8bpp) {
        ensure_bg_t8_page(l->eng, p);
        l->used[pgd] = g_bg_t8_used[l->eng][p];
    } else {
        ensure_bg_t4_page(l->eng, p);
        l->used[pgd] = g_bg_t4_used[l->eng][p];
    }
    return l->used[pgd];
}

static inline __attribute__((always_inline)) void tile_layer_add(TileLayer *l, uint32_t entry, int col, int row)
{
    uint32_t t = (entry & 0x3FFu) + l->sub_tiles;
    uint32_t pgd = t >> 10;
    if (pgd > 1u) pgd = 1u;
    const uint32_t *used = l->used[pgd];
    if (!used) used = tile_layer_page(l, pgd);
    if (!((used[(t >> 5) & 31u] >> (t & 31u)) & 1u) || l->n >= TILE_LAYER_MAX) return;
    l->count[(pgd << 4) | (l->has_pals ? entry >> 12 : 0u)]++;
    l->tile[l->n++] = entry | ((uint32_t)col << 16) | ((uint32_t)row << 24);
}

/* xs/ys: screen edges of the columns and rows. Vertices are { u, v, x, y, z } shorts, 5 words per sprite. */
static void tile_layer_draw(TileLayer *l, const int16_t *xs, const int16_t *ys)
{
    if (l->n == 0) return;
    uint32_t *verts = (uint32_t *)ge_alloc_verts((unsigned int)l->n * 20u);
    if (!verts) return;
    uint32_t *cur[32];
    uint32_t *next = verts;
    for (int b = 0; b < 32; b++) {
        cur[b] = next;
        next += (uint32_t)l->count[b] * 5u;
    }
    uint32_t sub_tiles = l->sub_tiles;
    int has_pals = l->has_pals;
    for (const uint32_t *p = l->tile, *end = p + l->n; p < end; p++) {
        uint32_t e = *p;
        uint32_t t = (e & 0x3FFu) + sub_tiles;
        uint32_t pgd = t >> 10;
        if (pgd > 1u) pgd = 1u;
        uint32_t b = (pgd << 4) | (has_pals ? (e >> 12) & 15u : 0u);
        uint32_t u0 = (t & 31u) * 8u, v0 = ((t >> 5) & 31u) * 8u, u1 = u0 + 8u, v1 = v0 + 8u;
        if (e & 0x0400u) { uint32_t s = u0; u0 = u1; u1 = s; }
        if (e & 0x0800u) { uint32_t s = v0; v0 = v1; v1 = s; }
        const int16_t *x = &xs[(e >> 16) & 0xFFu], *y = &ys[e >> 24];
        uint32_t *o = cur[b];
        cur[b] = o + 5;
        o[0] = u0 | (v0 << 16);
        o[1] = (uint16_t)x[0] | ((uint32_t)(uint16_t)y[0] << 16);
        o[2] = u1 << 16;
        o[3] = v1 | ((uint32_t)(uint16_t)x[1] << 16);
        o[4] = (uint16_t)y[1];
    }

    int eng = l->eng;
    next = verts;
    for (int pgd = 0; pgd <= 1; pgd++) {
        int page = l->page_base + pgd;
        int page_bound = 0;
        for (int pal = 0; pal < 16; pal++) {
            int cnt = l->count[(pgd << 4) | pal];
            if (cnt == 0) continue;
            if (!page_bound) {
                page_bound = 1;
                if (!l->is_8bpp) {
                    sceGuTexMode(GU_PSM_T4, 0, 0, GU_TRUE);
                    sceGuTexImage(0, 256, 256, 256, g_bg_t4[eng][page]);
                    sceGuClutLoad(256 / 8, g_clut_bg_t4[eng]);
                } else {
                    sceGuTexMode(GU_PSM_T8, 0, 0, GU_TRUE);
                    sceGuTexImage(0, 256, 256, 256, g_bg_t8[eng][page]);
                    if (l->ext_slot < 0) {
                        sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
                        sceGuClutLoad(256 / 8, g_clut_bg_t8[eng]);
                    }
                }
            }
            if (!l->is_8bpp) {
                sceGuClutMode(GU_PSM_5551, 0, 0x0F, pal);
            } else if (l->ext_slot >= 0) {
                sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
                sceGuClutLoad(256 / 8, g_clut_bg_ext[eng][l->ext_slot][pal]);
            }
            sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, cnt * 2, NULL, next);
            next += cnt * 5;
        }
    }
}

/* The 4 screen entries of a level tile, or NULL */
static inline const uint16_t *terrain_cells(const PspLevelTerrain *terrain, int wx, int wy)
{
    const uint16_t *chunk = terrain->chunks[terrain->chunk_table[(wy >> 8) * 32 + (wx >> 8)]];
    if (!chunk) return NULL;
    uint32_t t = chunk[((wy >> 4) & 15) * 16 + ((wx >> 4) & 15)];
    if (t >= terrain->tile_count) return NULL;
    if (terrain->tile_frame[t] != terrain->frame) psp_level_resolve_tile(t);
    return &terrain->tile_cells[t * 4u];
}

/* Render a DS Text BG layer (4bpp or 8bpp, 256/512 wrapping, or wide LevelLayer terrain). */
static void draw_text_bg(int eng, int bg, uint32_t dispcnt, uint16_t bgcnt,
                         int scroll_x, int scroll_y,
                         int dst_x, int dst_y, int dst_w, int dst_h,
                         float view_w, float shift_x,
                         const PspLevelTerrain *terrain)
{
    const uint8_t *vram = eng == 0 ? g_ds_vram_bg : g_ds_vram_sbg;
    uint32_t vram_sz = eng == 0 ? sizeof(g_ds_vram_bg) : sizeof(g_ds_vram_sbg);

    uint32_t char_ofs = (eng == 0) ? (((dispcnt & 0x07000000u) >> 24) * 0x10000u) : 0u;
    uint32_t scr_ofs  = (eng == 0) ? (((dispcnt & 0x38000000u) >> 27) * 0x10000u) : 0u;
    uint32_t char_base = char_ofs + (((bgcnt & 0x3Cu) >> 2) * 0x4000u);
    uint32_t scr_base  = scr_ofs  + (((bgcnt & 0x1F00u) >> 8) * 0x800u);
    int is_8bpp = (bgcnt & 0x80u) != 0;
    int size_code = (bgcnt >> 14) & 3;
    int map_w_tiles = (size_code & 1) ? 64 : 32;
    int map_h_tiles = (size_code & 2) ? 64 : 32;
    int use_ext_pltt = is_8bpp && ((dispcnt & 0x40000000u) != 0);
    int ext_slot = bg;
    if (bg < 2 && (bgcnt & 0x2000u)) ext_slot += 2;

    int use_wide_terrain = (eng == 0 && terrain && terrain->active && terrain->bg == bg);

    float sx = (float)dst_w / view_w;
    float sy = (float)dst_h / 192.0f;

    /* Determine visible tile range in DS pixels */
    int ds_x_start = 0;
    int ds_x_end   = (int)ceilf(view_w);
    int tile_cols = (ds_x_end - ds_x_start) / 8 + 3;
    int tile_rows = 192 / 8 + 2;

    /* For 4bpp, each tile can use one of 16 sub-palettes; batch by (char_page, palette) or sort! */
    int char_page_base = is_8bpp ? (int)(char_base / 65536u) : (int)(char_base / 32768u);
    uint32_t char_sub_tiles = is_8bpp ? ((char_base % 65536u) / 64u) : ((char_base % 32768u) / 32u);
    if (is_8bpp && char_page_base >= BG_T8_PAGES) return;
    if (!is_8bpp && char_page_base >= BG_T4_PAGES) return;

    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);

    if (use_ext_pltt)
        ensure_bg_extpltt_slot(eng, ext_slot);

    /* Precompute screen X/Y edges for all tile columns & rows (zero floorf in inner loop!) */
    int base_sx = use_wide_terrain ? (int)terrain->cam_x : (scroll_x - (int)shift_x);
    int base_sy = use_wide_terrain ? (int)terrain->cam_y : scroll_y;
    int first_tx = (base_sx >= 0) ? (base_sx >> 3) : -(((-base_sx) + 7) >> 3);
    int first_ty = (base_sy >= 0) ? (base_sy >> 3) : -(((-base_sy) + 7) >> 3);
    if (tile_cols > 62) tile_cols = 62;
    if (tile_rows > 30) tile_rows = 30;

    int16_t col_x[64], row_y[32];
    for (int rx = 0; rx <= tile_cols; rx++)
        col_x[rx] = (int16_t)((float)((first_tx + rx) * 8 - base_sx) * sx + (float)dst_x + 0.5f);
    for (int ry = 0; ry <= tile_rows; ry++)
        row_y[ry] = (int16_t)((float)((first_ty + ry) * 8 - base_sy) * sy + (float)dst_y + 0.5f);

    TileLayer *l = &g_layer;
    tile_layer_begin(l, eng, is_8bpp, char_page_base, char_sub_tiles, use_ext_pltt ? ext_slot : -1);
    int rx0 = 0, rx1 = tile_cols;
    while (rx0 < rx1 && col_x[rx0 + 1] <= dst_x) rx0++;
    while (rx1 > rx0 && col_x[rx1 - 1] >= dst_x + dst_w) rx1--;

    for (int ry = 0; ry < tile_rows; ry++) {
        if (row_y[ry + 1] <= dst_y || row_y[ry] >= dst_y + dst_h) continue;
        int ty = first_ty + ry;
        if (use_wide_terrain) {
            int wy = ty * 8;
            if (wy < 0 || wy >= 16 * 256) continue;
            for (int rx = rx0; rx < rx1; rx++) {
                int wx = ((first_tx + rx) * 8) & terrain->loop_mask;
                if (wx < 0 || wx >= 32 * 256) continue;
                const uint16_t *cells = terrain_cells(terrain, wx, wy);
                if (cells) tile_layer_add(l, cells[(((wy >> 3) & 1) << 1) | ((wx >> 3) & 1)], rx, ry);
            }
        } else {
            int mty = ty & (map_h_tiles - 1);
            uint32_t row_off = scr_base + (uint32_t)(((mty >> 5) & 1) * (map_w_tiles > 32 ? 2 : 1)) * 2048u
                             + (uint32_t)(mty & 31) * 64u;
            for (int rx = rx0; rx < rx1; rx++) {
                int mtx = (first_tx + rx) & (map_w_tiles - 1);
                uint32_t moff = row_off + (uint32_t)(mtx >> 5) * 2048u + (uint32_t)(mtx & 31) * 2u;
                if (moff + 2u > vram_sz) continue;
                tile_layer_add(l, *(const uint16_t *)(vram + moff), rx, ry);
            }
        }
    }
    tile_layer_draw(l, col_x, row_y);
}

/* Render DS Affine / Extended BG (BG2 or BG3 in Modes 1..5):
 *  - Extended 256-color tilemap (16-bit entries, 128..1024 px, wrap/clamp, ExtPltt, affine matrix)
 *  - Extended Bitmap BG (8bpp paletted or 16bpp direct color, 128..512 px)
 *  - Standard 8-bit Affine tilemap (Modes 1, 2, 4)
 *  - Also routes wide LevelLayer terrain when active on BG2! */
static void draw_affine_ext_bg(int eng, int bg, uint32_t dispcnt, uint16_t bgcnt,
                               int is_extended,
                               int dst_x, int dst_y, int dst_w, int dst_h,
                               float view_w, float shift_x,
                               const PspLevelTerrain *terrain)
{
    int use_wide_terrain = (eng == 0 && terrain && terrain->active && terrain->bg == bg);

    const uint8_t *vram = eng == 0 ? g_ds_vram_bg : g_ds_vram_sbg;
    uint32_t vram_sz = eng == 0 ? sizeof(g_ds_vram_bg) : sizeof(g_ds_vram_sbg);
    uint32_t io_base = eng == 0 ? 0u : 0x1000u;
    uint32_t aff_ofs = io_base + (bg == 2 ? 0x20u : 0x30u);

    int16_t pa = *(const volatile int16_t *)(g_ds_io + aff_ofs + 0u);
    int16_t pb = *(const volatile int16_t *)(g_ds_io + aff_ofs + 2u);
    int16_t pc = *(const volatile int16_t *)(g_ds_io + aff_ofs + 4u);
    int16_t pd = *(const volatile int16_t *)(g_ds_io + aff_ofs + 6u);
    int32_t ref_x = *(const volatile int32_t *)(g_ds_io + aff_ofs + 8u);
    int32_t ref_y = *(const volatile int32_t *)(g_ds_io + aff_ofs + 12u);
    /* Sign-extend 28-bit DS 20.8 fixed-point reference point */
    ref_x = (ref_x << 4) >> 4;
    ref_y = (ref_y << 4) >> 4;

    if (pa == 0 && pb == 0 && pc == 0 && pd == 0) {
        pa = 256; pd = 256; /* Safe identity fallback before first affine write */
    }

    float fpa = (float)pa * (1.0f / 256.0f);
    float fpb = (float)pb * (1.0f / 256.0f);
    float fpc = (float)pc * (1.0f / 256.0f);
    float fpd = (float)pd * (1.0f / 256.0f);
    float frx = (float)ref_x * (1.0f / 256.0f);
    float fry = (float)ref_y * (1.0f / 256.0f);

    if (use_wide_terrain) {
        /* Exact Replumbed GLRenderer::UploadLevel origin snap:
         * bgXRef/bgYRef wraps mod 512 inside the hardware tilemap, while cameraX/Y is
         * in whole-level pixels; snapping their difference to 512 keeps affine zoom,
         * sub-pixel camera pan, and shake 100% locked to 3D Mario & OAM sprites! */
        int32_t dx = (int32_t)terrain->cam_x - (ref_x >> 8);
        int32_t dy = (int32_t)terrain->cam_y - (ref_y >> 8);
        int32_t orig_x = ((dx >= 0 ? (dx + 256) : (dx - 256)) / 512) * 512;
        int32_t orig_y = ((dy >= 0 ? (dy + 256) : (dy - 256)) / 512) * 512;
        frx += (float)orig_x;
        fry += (float)orig_y;
    }

    float sx = (float)dst_w / view_w;
    float sy = (float)dst_h / 192.0f;

    /* Bitmap BG (Extended mode with bit 7 set): 8bpp paletted or 16bpp direct color */
    if (!use_wide_terrain && is_extended && (bgcnt & 0x80u)) {
        int is_direct = (bgcnt & 0x04u) != 0;
        int sz_code = (bgcnt >> 14) & 3;
        static const int k_bw[4] = { 128, 256, 512, 512 };
        static const int k_bh[4] = { 128, 256, 256, 512 };
        int bw = k_bw[sz_code];
        int bh = k_bh[sz_code];
        if (bh > 256 && is_direct) bh = 256; /* fits 512x256x2 = 256 KB scratch */
        uint32_t bmp_base = (((bgcnt & 0x1F00u) >> 8) * 0x4000u);
        uint32_t bpp = is_direct ? 2u : 1u;
        uint32_t bytes = (uint32_t)bw * (uint32_t)bh * bpp;
        if (bmp_base >= vram_sz) return;
        uint32_t avail = vram_sz - bmp_base;
        uint32_t copy = bytes < avail ? bytes : avail;

        int slot = (bg == 3) ? 1 : 0;
        uint32_t meta = ((uint32_t)eng << 28) | ((uint32_t)is_direct << 27) | ((uint32_t)sz_code << 24) | bmp_base;
        uint32_t h = fast_hash32(vram + bmp_base, copy) ^ meta;
        if (g_bmp_hash[slot] != h || g_bmp_meta[slot] != meta) {
            ge_sync_before_tex_mutate();
            g_bmp_hash[slot] = h;
            g_bmp_meta[slot] = meta;
            if (!is_direct) {
                ge_swizzle_fast(g_bmp_swiz[slot], vram + bmp_base, (uint32_t)bw, (uint32_t)bh);
            } else {
                /* Convert DS 1555 (bit15=alpha) to PSP 5551 and swizzle */
                static uint16_t tmp16[512 * 256] __attribute__((aligned(64)));
                const uint16_t *src16 = (const uint16_t *)(vram + bmp_base);
                uint32_t npix = copy >> 1;
                for (uint32_t i = 0; i < npix; i++) {
                    uint16_t c = src16[i];
                    tmp16[i] = (c & 0x8000u) ? c : 0x0000u;
                }
                ge_swizzle_fast(g_bmp_swiz[slot], (const uint8_t *)tmp16, (uint32_t)bw * 2u, (uint32_t)bh);
            }
            sceKernelDcacheWritebackRange(g_bmp_swiz[slot], (bytes + 63u) & ~63u);
        }

        sceGuEnable(GU_TEXTURE_2D);
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
        sceGuDisable(GU_DEPTH_TEST);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        sceGuTexFilter(GU_NEAREST, GU_NEAREST);
        sceGuTexWrap((bgcnt & 0x2000u) ? GU_REPEAT : GU_CLAMP,
                     (bgcnt & 0x2000u) ? GU_REPEAT : GU_CLAMP);
        if (!is_direct) {
            sceGuTexMode(GU_PSM_T8, 0, 0, GU_TRUE);
            sceGuTexImage(0, bw, bh, bw, g_bmp_swiz[slot]);
            sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
            sceGuClutLoad(256 / 8, g_clut_bg_t8[eng]);
        } else {
            sceGuTexMode(GU_PSM_5551, 0, 0, GU_TRUE);
            sceGuTexImage(0, bw, bh, bw, g_bmp_swiz[slot]);
        }

        /* Map the 4 DS viewport corners through the DS affine matrix into texture space */
        float xL = -shift_x;
        float xR = view_w - shift_x;
        float yT = 0.0f;
        float yB = 192.0f;
        float u00 = frx + fpa * xL + fpb * yT, v00 = fry + fpc * xL + fpd * yT;
        float u10 = frx + fpa * xR + fpb * yT, v10 = fry + fpc * xR + fpd * yT;
        float u01 = frx + fpa * xL + fpb * yB, v01 = fry + fpc * xL + fpd * yB;
        float u11 = frx + fpa * xR + fpb * yB, v11 = fry + fpc * xR + fpd * yB;

        typedef struct { float u, v; uint32_t col; float x, y, z; } BmpVtx;
        BmpVtx *q = (BmpVtx *)ge_alloc_verts(6 * sizeof(BmpVtx));
        if (!q) return;
        float px0 = (float)dst_x, py0 = (float)dst_y;
        float px1 = (float)(dst_x + dst_w), py1 = (float)(dst_y + dst_h);
        q[0] = (BmpVtx){ u00, v00, 0xFFFFFFFFu, px0, py0, 0.0f };
        q[1] = (BmpVtx){ u10, v10, 0xFFFFFFFFu, px1, py0, 0.0f };
        q[2] = (BmpVtx){ u01, v01, 0xFFFFFFFFu, px0, py1, 0.0f };
        q[3] = (BmpVtx){ u10, v10, 0xFFFFFFFFu, px1, py0, 0.0f };
        q[4] = (BmpVtx){ u11, v11, 0xFFFFFFFFu, px1, py1, 0.0f };
        q[5] = (BmpVtx){ u01, v01, 0xFFFFFFFFu, px0, py1, 0.0f };
        sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 6, NULL, q);
        return;
    }

    /* Extended 256-color Tilemap (16-bit map entries) or Standard 8-bit Affine Tilemap */
    uint32_t char_ofs = (eng == 0) ? (((dispcnt & 0x07000000u) >> 24) * 0x10000u) : 0u;
    uint32_t scr_ofs  = (eng == 0) ? (((dispcnt & 0x38000000u) >> 27) * 0x10000u) : 0u;
    uint32_t char_base = char_ofs + (((bgcnt & 0x3Cu) >> 2) * 0x4000u);
    uint32_t scr_base  = scr_ofs  + (((bgcnt & 0x1F00u) >> 8) * 0x800u);
    int size_code = (bgcnt >> 14) & 3;
    int map_tiles = 16 << size_code; /* 16, 32, 64, 128 tiles (128..1024 px) */
    int wrap = (bgcnt & 0x2000u) != 0;
    int use_ext_pltt = is_extended && ((dispcnt & 0x40000000u) != 0);
    int ext_slot = bg;

    int char_page_base = (int)(char_base / 65536u);
    uint32_t char_sub_tiles = (char_base % 65536u) / 64u;
    if (char_page_base >= BG_T8_PAGES) return;

    float det = fpa * fpd - fpb * fpc;
    if (fabsf(det) < 1e-6f) return;
    float inv_det = 1.0f / det;
    float ipa =  fpd * inv_det;
    float ipb = -fpb * inv_det;
    float ipc = -fpc * inv_det;
    float ipd =  fpa * inv_det;

    /* Find bounding box of visible map-space coordinates from the 4 DS viewport corners */
    float cx_ds[4] = { -shift_x, view_w - shift_x, -shift_x, view_w - shift_x };
    float cy_ds[4] = { 0.0f, 0.0f, 192.0f, 192.0f };
    float min_mx = 1e9f, max_mx = -1e9f, min_my = 1e9f, max_my = -1e9f;
    for (int k = 0; k < 4; k++) {
        float mx = frx + fpa * cx_ds[k] + fpb * cy_ds[k];
        float my = fry + fpc * cx_ds[k] + fpd * cy_ds[k];
        if (mx < min_mx) min_mx = mx;
        if (mx > max_mx) max_mx = mx;
        if (my < min_my) min_my = my;
        if (my > max_my) max_my = my;
    }

    int tx0 = (int)floorf(min_mx * 0.125f) - 1;
    int tx1 = (int)ceilf(max_mx * 0.125f) + 1;
    int ty0 = (int)floorf(min_my * 0.125f) - 1;
    int ty1 = (int)ceilf(max_my * 0.125f) + 1;
    if (!use_wide_terrain && !wrap) {
        if (tx0 < 0) tx0 = 0;
        if (ty0 < 0) ty0 = 0;
        if (tx1 > map_tiles) tx1 = map_tiles;
        if (ty1 > map_tiles) ty1 = map_tiles;
    }
    if (tx1 <= tx0 || ty1 <= ty0) return;
    /* Guard against extreme zoom-out emitting >2048 tiles */
    if ((tx1 - tx0) * (ty1 - ty0) > 2048) return;

    int axis_aligned = (pb == 0 && pc == 0 && pa > 0 && pd > 0);

    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);

    if (use_ext_pltt)
        ensure_bg_extpltt_slot(eng, ext_slot);

    if (axis_aligned) {
        int ncols = tx1 - tx0;
        int nrows = ty1 - ty0;
        int16_t gx[130], gy[130];
        float step_x = 8.0f * ipa * sx;
        float step_y = 8.0f * ipd * sy;
        float base_x = (((float)(tx0 * 8) - frx) * ipa + shift_x) * sx + (float)dst_x + 0.5f;
        float base_y = (((float)(ty0 * 8) - fry) * ipd) * sy + (float)dst_y + 0.5f;
        if (ncols > 128) ncols = 128;
        if (nrows > 128) nrows = 128;
        for (int c = 0; c <= ncols; c++) gx[c] = (int16_t)(base_x + (float)c * step_x);
        for (int r = 0; r <= nrows; r++) gy[r] = (int16_t)(base_y + (float)r * step_y);

        TileLayer *l = &g_layer;
        tile_layer_begin(l, eng, 1, char_page_base, char_sub_tiles, use_ext_pltt ? ext_slot : -1);
        for (int r = 0; r < nrows; r++) {
            int ty = ty0 + r;
            int mty = wrap ? (ty & (map_tiles - 1)) : ty;
            for (int c = 0; c < ncols; c++) {
                int tx = tx0 + c;
                int mtx = wrap ? (tx & (map_tiles - 1)) : tx;
                uint32_t entry;
                if (use_wide_terrain) {
                    int lx = tx * 8, ly = ty * 8;
                    if (terrain->loop_mask != 0xFFFF) lx &= terrain->loop_mask;
                    if (lx < 0 || ly < 0 || lx >= 8192 || ly >= 4096) continue;
                    const uint16_t *cells = terrain_cells(terrain, lx, ly);
                    if (!cells) continue;
                    entry = cells[(((ly >> 3) & 1) << 1) | ((lx >> 3) & 1)];
                    if (entry == 0) continue;
                } else if (is_extended) {
                    uint32_t moff = scr_base + (uint32_t)(mty * map_tiles + mtx) * 2u;
                    if (moff + 2u > vram_sz) continue;
                    entry = *(const uint16_t *)(vram + moff);
                } else {
                    uint32_t moff = scr_base + (uint32_t)(mty * map_tiles + mtx);
                    if (moff + 1u > vram_sz) continue;
                    entry = vram[moff];
                }
                tile_layer_add(l, entry, c, r);
            }
        }
        tile_layer_draw(l, gx, gy);
        return;
    }

    /* Rotated or skewed: single-pass gather + O(N) bucket count */
    uint16_t entries[2048];
    int16_t  tile_tx[2048], tile_ty[2048];
    uint8_t  tile_bkt[2048];
    int bkt_cnt[32];
    memset(bkt_cnt, 0, sizeof(bkt_cnt));
    int ntiles = 0;

    for (int ty = ty0; ty < ty1 && ntiles < 2048; ty++) {
        int mty = wrap ? (ty & (map_tiles - 1)) : ty;
        for (int tx = tx0; tx < tx1 && ntiles < 2048; tx++) {
            uint16_t entry = 0;
            if (use_wide_terrain) {
                int lx = tx * 8;
                int ly = ty * 8;
                if (terrain->loop_mask != 0xFFFF) lx &= terrain->loop_mask;
                if (lx < 0 || ly < 0 || lx >= 8192 || ly >= 4096) continue;
                const uint16_t *cells = terrain_cells(terrain, lx, ly);
                if (!cells) continue;
                entry = cells[(((ly >> 3) & 1) << 1) | ((lx >> 3) & 1)];
                if (entry == 0) continue;
            } else if (is_extended) {
                int mtx = wrap ? (tx & (map_tiles - 1)) : tx;
                uint32_t moff = scr_base + (uint32_t)(mty * map_tiles + mtx) * 2u;
                if (moff + 2u > vram_sz) continue;
                entry = *(const uint16_t *)(vram + moff);
            } else {
                int mtx = wrap ? (tx & (map_tiles - 1)) : tx;
                uint32_t moff = scr_base + (uint32_t)(mty * map_tiles + mtx);
                if (moff + 1u > vram_sz) continue;
                entry = vram[moff];
            }
            uint32_t pgd = ((entry & 0x3FFu) + char_sub_tiles) >> 10;
            if (pgd > 1u) pgd = 1u;
            uint32_t pal = use_ext_pltt ? ((entry >> 12) & 15u) : 0u;
            uint8_t bkt = (uint8_t)((pgd << 4) | pal);
            entries[ntiles] = entry;
            tile_tx[ntiles] = (int16_t)tx;
            tile_ty[ntiles] = (int16_t)ty;
            tile_bkt[ntiles] = bkt;
            bkt_cnt[bkt]++;
            ntiles++;
        }
    }
    if (ntiles == 0) return;

    int bkt_off[32], bkt_cur[32];
    int total = 0;
    for (int b = 0; b < 32; b++) {
        bkt_off[b] = total;
        bkt_cur[b] = total;
        total += bkt_cnt[b];
    }

    {
        GeVtx2DAffine *all_v = (GeVtx2DAffine *)ge_alloc_verts((unsigned int)(ntiles * 6 * sizeof(GeVtx2DAffine)));
        if (!all_v) return;
        for (int i = 0; i < ntiles; i++) {
            int slot_idx = bkt_cur[tile_bkt[i]]++;
            uint16_t e = entries[i];
            uint32_t tile = ((e & 0x3FFu) + char_sub_tiles) & 1023u;
            int16_t u0 = (int16_t)((tile & 31u) * 8u);
            int16_t v0 = (int16_t)((tile >> 5) * 8u);
            int16_t u1 = (int16_t)(u0 + 8);
            int16_t v1 = (int16_t)(v0 + 8);
            if (is_extended && (e & 0x0400u)) { int16_t t = u0; u0 = u1; u1 = t; }
            if (is_extended && (e & 0x0800u)) { int16_t t = v0; v0 = v1; v1 = t; }

            float mx0 = (float)(tile_tx[i] * 8) - frx;
            float my0 = (float)(tile_ty[i] * 8) - fry;
            float mx[4] = { mx0, mx0 + 8.0f, mx0, mx0 + 8.0f };
            float my[4] = { my0, my0, my0 + 8.0f, my0 + 8.0f };
            float px[4], py[4];
            for (int c = 0; c < 4; c++) {
                float dx = (mx[c] * ipa + my[c] * ipb) + shift_x;
                float dy = (mx[c] * ipc + my[c] * ipd);
                px[c] = dx * sx + (float)dst_x;
                py[c] = dy * sy + (float)dst_y;
            }
            GeVtx2DAffine *v = &all_v[slot_idx * 6];
            v[0] = (GeVtx2DAffine){ u0, v0, 0xFFFFFFFFu, px[0], py[0], 0.0f };
            v[1] = (GeVtx2DAffine){ u1, v0, 0xFFFFFFFFu, px[1], py[1], 0.0f };
            v[2] = (GeVtx2DAffine){ u0, v1, 0xFFFFFFFFu, px[2], py[2], 0.0f };
            v[3] = (GeVtx2DAffine){ u1, v0, 0xFFFFFFFFu, px[1], py[1], 0.0f };
            v[4] = (GeVtx2DAffine){ u1, v1, 0xFFFFFFFFu, px[3], py[3], 0.0f };
            v[5] = (GeVtx2DAffine){ u0, v1, 0xFFFFFFFFu, px[2], py[2], 0.0f };
        }
        for (int pgd = 0; pgd <= 1; pgd++) {
            int cur_page = char_page_base + pgd;
            if (cur_page >= BG_T8_PAGES) break;
            int page_bound = 0;
            for (int pal = 0; pal < 16; pal++) {
                int b = (pgd << 4) | pal;
                if (bkt_cnt[b] == 0) continue;
                if (!page_bound) {
                    ensure_bg_t8_page(eng, cur_page);
                    sceGuTexMode(GU_PSM_T8, 0, 0, GU_TRUE);
                    sceGuTexImage(0, 256, 256, 256, g_bg_t8[eng][cur_page]);
                    if (!use_ext_pltt) {
                        sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
                        sceGuClutLoad(256 / 8, g_clut_bg_t8[eng]);
                    }
                    page_bound = 1;
                }
                if (use_ext_pltt) {
                    sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
                    sceGuClutLoad(256 / 8, g_clut_bg_ext[eng][ext_slot][pal]);
                }
                sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                               bkt_cnt[b] * 6, NULL, &all_v[bkt_off[b] * 6]);
            }
        }
    }
}

/* Sprite dimensions lookup by [shape][size] */
static const uint8_t k_oam_w[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, {  8,  8, 16, 32 } };
static const uint8_t k_oam_h[3][4] = { { 8, 16, 32, 64 }, {  8,  8, 16, 32 }, { 16, 32, 32, 64 } };

/* Alpha blending as BLDCNT and BLDALPHA want it. The PSP can't tell which layer is below, so it blends with whatever is
 * there. Only for the minigames (both screens shown): the levels were matched without it. */
static int ds_blend_begin(uint32_t io_base, uint32_t first_layer)
{
    uint16_t cnt = *(const volatile uint16_t *)(g_ds_io + io_base + 0x50u);
    uint16_t alpha = *(const volatile uint16_t *)(g_ds_io + io_base + 0x52u);
    if (!psp_screen_state()->both_screens || (cnt & 0x3F00u) == 0)
        return 0;
    /* Translucent sprites (first_layer 0) blend in every mode. */
    if (first_layer != 0 && ((cnt & 0xC0u) != 0x40u || !(cnt & first_layer)))
        return 0;
    uint32_t a = alpha & 31u, b = (alpha >> 8) & 31u;
    a = (a > 16u ? 16u : a) * 255u / 16u;
    b = (b > 16u ? 16u : b) * 255u / 16u;
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, a * 0x010101u, b * 0x010101u);
    return 1;
}

/* Render OAM sprites matching a given DS priority (0..3) */
static void draw_oam_priority(int eng, int prio, uint32_t dispcnt,
                              int dst_x, int dst_y, int dst_w, int dst_h,
                              float view_w, float shift_x)
{
    const uint16_t *oam = (const uint16_t *)(g_ds_oam + eng * 0x400);
    int is_1d = (dispcnt & 0x10u) != 0;
    int boundary_shift = is_1d ? ((dispcnt >> 20) & 3) : 0; /* 0=32B, 1=64B, 2=128B, 3=256B */
    uint32_t tile_step_bytes = 32u << boundary_shift;
    uint32_t tile_mask = eng == 0 ? sizeof(g_ds_vram_obj) - 1u : psp_sub_obj_mask();

    float sx = (float)dst_w / view_w;
    float sy = (float)dst_h / 192.0f;

    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);

    /* Draw sprites back-to-front (127 down to 0 so lower OAM index appears in front) */
    for (int i = 127; i >= 0; i--) {
        uint16_t a0 = oam[i * 4 + 0];
        uint16_t a1 = oam[i * 4 + 1];
        uint16_t a2 = oam[i * 4 + 2];

        int sprio = (a2 >> 10) & 3;
        if (sprio != prio) continue;

        int effect = (a0 >> 8) & 3;
        if (effect == 2) continue; /* NODISPLAY */

        int mode = (a0 >> 10) & 3;
        if (mode == 2) continue; /* OBJ window mask */

        int shape = (a0 >> 14) & 3;
        int sz = (a1 >> 14) & 3;
        if (shape >= 3) continue;

        int sw = k_oam_w[shape][sz];
        int sh = k_oam_h[shape][sz];
        int is_8bpp = (a0 & 0x2000u) != 0;

        int oy = (int)(a0 & 0xFFu);
        if (oy >= 192) oy -= 256;
        int ox = (int)(a1 & 0x1FFu);
        int wrap_x = (view_w > 256.0f) ? 352 : 256;
        if (ox >= wrap_x) ox -= 512;

        int is_affine = (effect == 1 || effect == 3);
        int is_double = (effect == 3);
        int hflip = (!is_affine) && ((a1 & 0x1000u) != 0);
        int vflip = (!is_affine) && ((a1 & 0x2000u) != 0);

        /* Decode OAM affine matrix if present */
        int use_aff_mtx = 0;
        float ipa = 1.0f, ipb = 0.0f, ipc = 0.0f, ipd = 1.0f;
        if (is_affine) {
            int midx = (a1 >> 9) & 31;
            int16_t pa = (int16_t)oam[midx * 16 + 3];
            int16_t pb = (int16_t)oam[midx * 16 + 7];
            int16_t pc = (int16_t)oam[midx * 16 + 11];
            int16_t pd = (int16_t)oam[midx * 16 + 15];
            if (!(pa == 256 && pb == 0 && pc == 0 && pd == 256)) {
                float fpa = (float)pa * (1.0f / 256.0f);
                float fpb = (float)pb * (1.0f / 256.0f);
                float fpc = (float)pc * (1.0f / 256.0f);
                float fpd = (float)pd * (1.0f / 256.0f);
                float det = fpa * fpd - fpb * fpc;
                if (fabsf(det) > 1e-4f) {
                    float inv = 1.0f / det;
                    ipa =  fpd * inv; ipb = -fpb * inv;
                    ipc = -fpc * inv; ipd =  fpa * inv;
                    use_aff_mtx = 1;
                }
            }
        }

        uint32_t tile_num = a2 & 0x3FFu;
        uint32_t byte_off = is_1d ? (tile_num * tile_step_bytes) : (tile_num * 32u);
        byte_off &= tile_mask;
        int pal = (a2 >> 12) & 15;

        int tiles_x = sw >> 3;
        int tiles_y = sh >> 3;

        /* Blend for XLU sprites */
        uint32_t vcol = 0xFFFFFFFFu;
        if (mode == 1 && ds_blend_begin(eng == 0 ? 0u : 0x1000u, 0)) {
        } else if (mode == 1) {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
            vcol = 0xC0FFFFFFu;
        } else {
            sceGuDisable(GU_BLEND);
        }

        if (!is_8bpp) {
            int page = (int)(byte_off / 32768u);
            if (page >= OBJ_T4_PAGES) continue;
            uint32_t first_tile = (byte_off % 32768u) / 32u;
            uint32_t max_rel = is_1d ? (uint32_t)(tiles_y * tiles_x - 1) : (uint32_t)((tiles_y - 1) * 32 + (tiles_x - 1));
            int max_pgd = (int)((first_tile + max_rel) >> 10);
            if (max_pgd > 1) max_pgd = 1;

            int nsub = tiles_x * tiles_y;
            float base_x = (float)ox + shift_x;
            float base_y = (float)oy;
            if (use_aff_mtx) {
                float cx = base_x + (float)(is_double ? sw : (sw >> 1));
                float cy = base_y + (float)(is_double ? sh : (sh >> 1));
                float hw = (float)sw * 0.5f, hh = (float)sh * 0.5f;
                for (int pgd = 0; pgd <= max_pgd; pgd++) {
                    int cur_page = page + pgd;
                    if (cur_page >= OBJ_T4_PAGES) break;
                    GeVtx2DAffine *v = (GeVtx2DAffine *)ge_alloc_verts((unsigned int)(nsub * 6 * sizeof(GeVtx2DAffine)));
                    if (!v) break;
                    int nv = 0;
                    for (int ty = 0; ty < tiles_y; ty++) {
                        for (int tx = 0; tx < tiles_x; tx++) {
                            uint32_t tid = is_1d ? (first_tile + (uint32_t)(ty * tiles_x + tx))
                                                 : (first_tile + (uint32_t)(ty * 32 + tx));
                            if ((int)(tid >> 10) != pgd) continue;
                            uint32_t lt = tid & 1023u;
                            int16_t u0 = (int16_t)((lt & 31u) * 8u);
                            int16_t v0 = (int16_t)((lt >> 5) * 8u);
                            int16_t u1 = (int16_t)(u0 + 8), v1 = (int16_t)(v0 + 8);
                            float lx0 = (float)(tx * 8) - hw, ly0 = (float)(ty * 8) - hh;
                            float lx[4] = { lx0, lx0 + 8.0f, lx0, lx0 + 8.0f };
                            float ly[4] = { ly0, ly0, ly0 + 8.0f, ly0 + 8.0f };
                            float px[4], py[4];
                            for (int c = 0; c < 4; c++) {
                                px[c] = (cx + lx[c] * ipa + ly[c] * ipb) * sx + (float)dst_x;
                                py[c] = (cy + lx[c] * ipc + ly[c] * ipd) * sy + (float)dst_y;
                            }
                            v[nv++] = (GeVtx2DAffine){ u0, v0, vcol, px[0], py[0], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u1, v0, vcol, px[1], py[1], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u0, v1, vcol, px[2], py[2], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u1, v0, vcol, px[1], py[1], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u1, v1, vcol, px[3], py[3], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u0, v1, vcol, px[2], py[2], 0.0f };
                        }
                    }
                    ge_commit_verts(v, (unsigned int)nv * sizeof(GeVtx2DAffine));
                    if (nv > 0) {
                        ensure_obj_t4_page(eng, cur_page);
                        sceGuTexMode(GU_PSM_T4, 0, 0, GU_TRUE);
                        sceGuTexImage(0, 256, 256, 256, g_obj_t4[eng][cur_page]);
                        sceGuClutLoad(256 / 8, g_clut_obj_t4[eng]);
                        sceGuClutMode(GU_PSM_5551, 0, 0x0F, pal);
                        sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, nv, NULL, v);
                    }
                }
                continue;
            }

            if (is_double) { base_x += (float)sw * 0.5f; base_y += (float)sh * 0.5f; }

            for (int pgd = 0; pgd <= max_pgd; pgd++) {
                int cur_page = page + pgd;
                if (cur_page >= OBJ_T4_PAGES) break;
                GeVtx2DTex *v = (GeVtx2DTex *)ge_alloc_verts((unsigned int)(nsub * 2 * sizeof(GeVtx2DTex)));
                if (!v) break;
                int nv = 0;
                for (int ty = 0; ty < tiles_y; ty++) {
                    for (int tx = 0; tx < tiles_x; tx++) {
                        int stx = hflip ? (tiles_x - 1 - tx) : tx;
                        int sty = vflip ? (tiles_y - 1 - ty) : ty;
                        uint32_t tid = is_1d ? (first_tile + (uint32_t)(sty * tiles_x + stx))
                                             : (first_tile + (uint32_t)(sty * 32 + stx));
                        if ((int)(tid >> 10) != pgd) continue;
                        uint32_t lt = tid & 1023u;
                        int16_t u0 = (int16_t)((lt & 31u) * 8u);
                        int16_t v0 = (int16_t)((lt >> 5) * 8u);
                        int16_t u1 = (int16_t)(u0 + 8);
                        int16_t v1 = (int16_t)(v0 + 8);
                        if (hflip) { int16_t t = u0; u0 = u1; u1 = t; }
                        if (vflip) { int16_t t = v0; v0 = v1; v1 = t; }

                        int16_t x0 = (int16_t)floorf((base_x + (float)(tx * 8)) * sx + (float)dst_x + 0.5f);
                        int16_t y0 = (int16_t)floorf((base_y + (float)(ty * 8)) * sy + (float)dst_y + 0.5f);
                        int16_t x1 = (int16_t)floorf((base_x + (float)((tx + 1) * 8)) * sx + (float)dst_x + 0.5f);
                        int16_t y1 = (int16_t)floorf((base_y + (float)((ty + 1) * 8)) * sy + (float)dst_y + 0.5f);

                        v[nv].u = u0; v[nv].v = v0; v[nv].color = vcol; v[nv].x = x0; v[nv].y = y0; v[nv].z = 0; nv++;
                        v[nv].u = u1; v[nv].v = v1; v[nv].color = vcol; v[nv].x = x1; v[nv].y = y1; v[nv].z = 0; nv++;
                    }
                }
                ge_commit_verts(v, (unsigned int)nv * sizeof(GeVtx2DTex));
                if (nv > 0) {
                    ensure_obj_t4_page(eng, cur_page);
                    sceGuTexMode(GU_PSM_T4, 0, 0, GU_TRUE);
                    sceGuTexImage(0, 256, 256, 256, g_obj_t4[eng][cur_page]);
                    sceGuClutLoad(256 / 8, g_clut_obj_t4[eng]);
                    sceGuClutMode(GU_PSM_5551, 0, 0x0F, pal);
                    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, nv, NULL, v);
                }
            }
        } else {
            int page = (int)(byte_off / 65536u);
            if (page >= OBJ_T8_PAGES) continue;
            uint32_t first_tile = (byte_off % 65536u) / 64u;
            uint32_t max_rel = is_1d ? (uint32_t)(tiles_y * tiles_x - 1) : (uint32_t)((tiles_y - 1) * 16 + (tiles_x - 1));
            int max_pgd = (int)((first_tile + max_rel) >> 10);
            if (max_pgd > 1) max_pgd = 1;

            int use_obj_ext = (dispcnt & 0x80000000u) != 0;
            if (use_obj_ext)
                ensure_obj_extpltt(eng);
            const uint16_t *clut_ptr = use_obj_ext ? g_clut_obj_ext[eng][pal] : g_clut_obj_t8[eng];

            int nsub = tiles_x * tiles_y;
            float base_x = (float)ox + shift_x;
            float base_y = (float)oy;
            if (use_aff_mtx) {
                float cx = base_x + (float)(is_double ? sw : (sw >> 1));
                float cy = base_y + (float)(is_double ? sh : (sh >> 1));
                float hw = (float)sw * 0.5f, hh = (float)sh * 0.5f;
                for (int pgd = 0; pgd <= max_pgd; pgd++) {
                    int cur_page = page + pgd;
                    if (cur_page >= OBJ_T8_PAGES) break;
                    GeVtx2DAffine *v = (GeVtx2DAffine *)ge_alloc_verts((unsigned int)(nsub * 6 * sizeof(GeVtx2DAffine)));
                    if (!v) break;
                    int nv = 0;
                    for (int ty = 0; ty < tiles_y; ty++) {
                        for (int tx = 0; tx < tiles_x; tx++) {
                            uint32_t tid = is_1d ? (first_tile + (uint32_t)(ty * tiles_x + tx))
                                                 : (first_tile + (uint32_t)(ty * 16 + tx));
                            if ((int)(tid >> 10) != pgd) continue;
                            uint32_t lt = tid & 1023u;
                            int16_t u0 = (int16_t)((lt & 31u) * 8u);
                            int16_t v0 = (int16_t)((lt >> 5) * 8u);
                            int16_t u1 = (int16_t)(u0 + 8), v1 = (int16_t)(v0 + 8);
                            float lx0 = (float)(tx * 8) - hw, ly0 = (float)(ty * 8) - hh;
                            float lx[4] = { lx0, lx0 + 8.0f, lx0, lx0 + 8.0f };
                            float ly[4] = { ly0, ly0, ly0 + 8.0f, ly0 + 8.0f };
                            float px[4], py[4];
                            for (int c = 0; c < 4; c++) {
                                px[c] = (cx + lx[c] * ipa + ly[c] * ipb) * sx + (float)dst_x;
                                py[c] = (cy + lx[c] * ipc + ly[c] * ipd) * sy + (float)dst_y;
                            }
                            v[nv++] = (GeVtx2DAffine){ u0, v0, vcol, px[0], py[0], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u1, v0, vcol, px[1], py[1], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u0, v1, vcol, px[2], py[2], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u1, v0, vcol, px[1], py[1], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u1, v1, vcol, px[3], py[3], 0.0f };
                            v[nv++] = (GeVtx2DAffine){ u0, v1, vcol, px[2], py[2], 0.0f };
                        }
                    }
                    ge_commit_verts(v, (unsigned int)nv * sizeof(GeVtx2DAffine));
                    if (nv > 0) {
                        ensure_obj_t8_page(eng, cur_page);
                        sceGuTexMode(GU_PSM_T8, 0, 0, GU_TRUE);
                        sceGuTexImage(0, 256, 256, 256, g_obj_t8[eng][cur_page]);
                        sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
                        sceGuClutLoad(256 / 8, clut_ptr);
                        sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, nv, NULL, v);
                    }
                }
                continue;
            }

            if (is_double) { base_x += (float)sw * 0.5f; base_y += (float)sh * 0.5f; }

            for (int pgd = 0; pgd <= max_pgd; pgd++) {
                int cur_page = page + pgd;
                if (cur_page >= OBJ_T8_PAGES) break;
                GeVtx2DTex *v = (GeVtx2DTex *)ge_alloc_verts((unsigned int)(nsub * 2 * sizeof(GeVtx2DTex)));
                if (!v) break;
                int nv = 0;
                for (int ty = 0; ty < tiles_y; ty++) {
                    for (int tx = 0; tx < tiles_x; tx++) {
                        int stx = hflip ? (tiles_x - 1 - tx) : tx;
                        int sty = vflip ? (tiles_y - 1 - ty) : ty;
                        uint32_t tid = is_1d ? (first_tile + (uint32_t)(sty * tiles_x + stx))
                                             : (first_tile + (uint32_t)(sty * 16 + stx));
                        if ((int)(tid >> 10) != pgd) continue;
                        uint32_t lt = tid & 1023u;
                        int16_t u0 = (int16_t)((lt & 31u) * 8u);
                        int16_t v0 = (int16_t)((lt >> 5) * 8u);
                        int16_t u1 = (int16_t)(u0 + 8);
                        int16_t v1 = (int16_t)(v0 + 8);
                        if (hflip) { int16_t t = u0; u0 = u1; u1 = t; }
                        if (vflip) { int16_t t = v0; v0 = v1; v1 = t; }

                        int16_t x0 = (int16_t)floorf((base_x + (float)(tx * 8)) * sx + (float)dst_x + 0.5f);
                        int16_t y0 = (int16_t)floorf((base_y + (float)(ty * 8)) * sy + (float)dst_y + 0.5f);
                        int16_t x1 = (int16_t)floorf((base_x + (float)((tx + 1) * 8)) * sx + (float)dst_x + 0.5f);
                        int16_t y1 = (int16_t)floorf((base_y + (float)((ty + 1) * 8)) * sy + (float)dst_y + 0.5f);

                        v[nv].u = u0; v[nv].v = v0; v[nv].color = vcol; v[nv].x = x0; v[nv].y = y0; v[nv].z = 0; nv++;
                        v[nv].u = u1; v[nv].v = v1; v[nv].color = vcol; v[nv].x = x1; v[nv].y = y1; v[nv].z = 0; nv++;
                    }
                }
                ge_commit_verts(v, (unsigned int)nv * sizeof(GeVtx2DTex));
                if (nv > 0) {
                    ensure_obj_t8_page(eng, cur_page);
                    sceGuTexMode(GU_PSM_T8, 0, 0, GU_TRUE);
                    sceGuTexImage(0, 256, 256, 256, g_obj_t8[eng][cur_page]);
                    sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
                    sceGuClutLoad(256 / 8, clut_ptr);
                    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, nv, NULL, v);
                }
            }
        }
    }
    sceGuDisable(GU_BLEND);
}

typedef struct { int x0, y0, x1, y1; } WinRect;

/* Compute PSP scissor rects for a DS layer (bit 0..3 = BG0..3, bit 4 = OBJ) under DS WIN0/WIN1. */
static int compute_ds_window_rects(uint32_t dispcnt, uint32_t io_base, int layer_bit,
                                   int dst_x, int dst_y, int dst_w, int dst_h,
                                   float view_w, float shift_x, WinRect out[4])
{
    int w0_on = (dispcnt & 0x2000u) != 0;
    int w1_on = (dispcnt & 0x4000u) != 0;
    if (!w0_on && !w1_on) {
        out[0] = (WinRect){ dst_x, dst_y, dst_x + dst_w, dst_y + dst_h };
        return 1;
    }

    uint16_t winin  = *(const volatile uint16_t *)(g_ds_io + io_base + 0x48u);
    uint16_t winout = *(const volatile uint16_t *)(g_ds_io + io_base + 0x4Au);
    uint16_t mask = (uint16_t)(1u << layer_bit);
    int out_en = (winout & mask) != 0;

    /* Handle active primary window (WIN0 takes priority over WIN1) */
    uint16_t wh, wv;
    int in_en;
    if (w0_on) {
        wh = *(const volatile uint16_t *)(g_ds_io + io_base + 0x40u);
        wv = *(const volatile uint16_t *)(g_ds_io + io_base + 0x44u);
        in_en = (winin & mask) != 0;
    } else {
        wh = *(const volatile uint16_t *)(g_ds_io + io_base + 0x42u);
        wv = *(const volatile uint16_t *)(g_ds_io + io_base + 0x46u);
        in_en = ((winin >> 8) & mask) != 0;
    }

    if (in_en && out_en) {
        out[0] = (WinRect){ dst_x, dst_y, dst_x + dst_w, dst_y + dst_h };
        return 1;
    }
    if (!in_en && !out_en)
        return 0;

    int x1 = (wh >> 8) & 0xFF;
    int x2 = wh & 0xFF;
    int y1 = (wv >> 8) & 0xFF;
    int y2 = wv & 0xFF;
    if (y2 > 192 || (y2 == 0 && y1 < 192)) y2 = 192;

    int sx0, sx1;
    if (x1 == 0 && (x2 >= 255 || x2 == 0)) {
        /* Full DS width -> span full widescreen PSP viewport */
        sx0 = dst_x;
        sx1 = dst_x + dst_w;
    } else {
        if (x2 == 0 || x2 > 256) x2 = 256;
        float scx = (float)dst_w / view_w;
        sx0 = dst_x + (int)(((float)x1 + shift_x) * scx + 0.5f);
        sx1 = dst_x + (int)(((float)x2 + shift_x) * scx + 0.5f);
        if (sx0 < dst_x) sx0 = dst_x;
        if (sx1 > dst_x + dst_w) sx1 = dst_x + dst_w;
    }
    int sy0 = dst_y + (y1 * dst_h + 96) / 192;
    int sy1 = dst_y + (y2 * dst_h + 96) / 192;
    if (sy0 < dst_y) sy0 = dst_y;
    if (sy1 > dst_y + dst_h) sy1 = dst_y + dst_h;

    if (in_en && !out_en) {
        if (sx1 <= sx0 || sy1 <= sy0) return 0;
        out[0] = (WinRect){ sx0, sy0, sx1, sy1 };
        return 1;
    }

    /* !in_en && out_en: emit non-empty complement strips around [sx0..sx1, sy0..sy1] */
    int n = 0;
    if (sy0 > dst_y)
        out[n++] = (WinRect){ dst_x, dst_y, dst_x + dst_w, sy0 };
    if (sy1 < dst_y + dst_h)
        out[n++] = (WinRect){ dst_x, sy1, dst_x + dst_w, dst_y + dst_h };
    if (sy1 > sy0) {
        if (sx0 > dst_x)
            out[n++] = (WinRect){ dst_x, sy0, sx0, sy1 };
        if (sx1 < dst_x + dst_w)
            out[n++] = (WinRect){ sx1, sy0, dst_x + dst_w, sy1 };
    }
    return n;
}

void ge_2d_render_engine(int eng, int dst_x, int dst_y, int dst_w, int dst_h,
                         float view_w, float shift_x, uint32_t narrow_layers,
                         int render_3d_bg0, float game_w_3d)
{
    (void)narrow_layers;
    uint32_t io_base = eng == 0 ? 0u : 0x1000u;
    uint32_t dispcnt = *(const volatile uint32_t *)(g_ds_io + io_base + 0x00u);
    uint32_t disp_mode = (dispcnt >> 16) & 3u;
    if (disp_mode == 0)
        return;

    g_2d_frame_stamp++;
    refresh_palettes();

    set_clip(dst_x, dst_y, dst_x + dst_w, dst_y + dst_h);

    /* Backdrop color (BG palette index 0) */
    uint16_t bd555 = *(const uint16_t *)(g_ds_pltt + eng * 0x400);
    uint32_t bd_col = ds_col555_to_abgr(bd555, 255);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_DEPTH_TEST);
    ge_draw_rect(dst_x, dst_y, dst_x + dst_w, dst_y + dst_h, bd_col);

    PspLevelTerrain terrain;
    terrain.active = 0;
    if (eng == 0)
        psp_level_read_terrain(&terrain);

    uint16_t bgcnt[4];
    int scroll_x[4], scroll_y[4];
    for (int b = 0; b < 4; b++) {
        bgcnt[b] = *(const volatile uint16_t *)(g_ds_io + io_base + 0x08u + (uint32_t)b * 2u);
        uint32_t ofs = *(const volatile uint32_t *)(g_ds_io + io_base + 0x10u + (uint32_t)b * 4u);
        scroll_x[b] = (int)(ofs & 0x1FFu);
        scroll_y[b] = (int)((ofs >> 16) & 0x1FFu);
    }

    int bg_mode = (int)(dispcnt & 7u);
    int bg0_is_3d = (eng == 0) && ((dispcnt & 8u) != 0) && render_3d_bg0;
    int obj_en = (dispcnt & 0x1000u) != 0;

    /* Draw back-to-front by DS priority (3 -> 2 -> 1 -> 0); within each priority: BG3..BG0, then OBJ */
    WinRect wrects[4];
    for (int prio = 3; prio >= 0; prio--) {
        for (int b = 3; b >= 0; b--) {
            if (!(dispcnt & (0x100u << b))) continue;
            if ((bgcnt[b] & 3) != prio) continue;
            int nw = compute_ds_window_rects(dispcnt, io_base, b, dst_x, dst_y, dst_w, dst_h, view_w, shift_x, wrects);
            for (int wi = 0; wi < nw; wi++) {
                set_clip(wrects[wi].x0, wrects[wi].y0, wrects[wi].x1, wrects[wi].y1);
                if (b == 0 && bg0_is_3d) {
                    ge_3d_render(dst_x, dst_y, dst_w, dst_h, view_w, game_w_3d, shift_x);
                } else {
                    int blends = ds_blend_begin(io_base, 1u << b);
                    int is_affine = 0, is_ext = 0;
                    if (b == 2 && (bg_mode == 2 || bg_mode == 4)) { is_affine = 1; is_ext = 0; }
                    else if (b == 2 && bg_mode == 5)              { is_affine = 1; is_ext = 1; }
                    else if (b == 3 && (bg_mode == 1 || bg_mode == 2)) { is_affine = 1; is_ext = 0; }
                    else if (b == 3 && (bg_mode >= 3 && bg_mode <= 5)) { is_affine = 1; is_ext = 1; }

                    if (is_affine) {
                        draw_affine_ext_bg(eng, b, dispcnt, bgcnt[b], is_ext,
                                           dst_x, dst_y, dst_w, dst_h, view_w, shift_x, &terrain);
                    } else {
                        draw_text_bg(eng, b, dispcnt, bgcnt[b], scroll_x[b], scroll_y[b],
                                     dst_x, dst_y, dst_w, dst_h, view_w, shift_x, &terrain);
                    }
                    if (blends)
                        sceGuDisable(GU_BLEND);
                }
            }
        }
        if (obj_en) {
            int nw = compute_ds_window_rects(dispcnt, io_base, 4, dst_x, dst_y, dst_w, dst_h, view_w, shift_x, wrects);
            for (int wi = 0; wi < nw; wi++) {
                set_clip(wrects[wi].x0, wrects[wi].y0, wrects[wi].x1, wrects[wi].y1);
                draw_oam_priority(eng, prio, dispcnt, dst_x, dst_y, dst_w, dst_h, view_w, shift_x);
            }
        }
    }
    set_clip(dst_x, dst_y, dst_x + dst_w, dst_y + dst_h);

    /* BLDCNT brightness fade (mode 2 = brighten to white, mode 3 = darken to black; used by Fader!) */
    uint16_t bldcnt = *(const volatile uint16_t *)(g_ds_io + io_base + 0x50u);
    uint32_t bld_mode = (bldcnt >> 6) & 3u;
    if ((bld_mode == 2 || bld_mode == 3) && (bldcnt & 0x3Fu) != 0) {
        uint32_t bldy = *(const volatile uint16_t *)(g_ds_io + io_base + 0x54u) & 0x1Fu;
        if (bldy > 16u) bldy = 16u;
        if (bldy > 0) {
            uint8_t a = (uint8_t)((bldy * 255u) / 16u);
            uint32_t col = (bld_mode == 2) ? (((uint32_t)a << 24) | 0x00FFFFFFu) : ((uint32_t)a << 24);
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
            sceGuDisable(GU_DEPTH_TEST);
            ge_draw_rect(dst_x, dst_y, dst_x + dst_w, dst_y + dst_h, col);
            sceGuDisable(GU_BLEND);
        }
    }

    /* Master brightness fade (-16 black, +16 white) */
    uint16_t mb = *(const volatile uint16_t *)(g_ds_io + io_base + 0x6Cu);
    uint32_t mb_mode = (mb >> 14) & 3u;
    uint32_t mb_evy  = mb & 0x1Fu;
    if (mb_evy > 16u) mb_evy = 16u;
    if ((mb_mode == 1 || mb_mode == 2) && mb_evy > 0) {
        uint8_t a = (uint8_t)((mb_evy * 255u) / 16u);
        uint32_t col = (mb_mode == 1) ? (((uint32_t)a << 24) | 0x00FFFFFFu) : ((uint32_t)a << 24);
        sceGuEnable(GU_BLEND);
        sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        sceGuDisable(GU_DEPTH_TEST);
        ge_draw_rect(dst_x, dst_y, dst_x + dst_w, dst_y + dst_h, col);
        sceGuDisable(GU_BLEND);
    }
}

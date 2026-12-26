/* Native PSP GE 3D Renderer for captured Nintendo DS 3D scenes (ds_gx3d.cpp):
 *  - Swizzled GU_PSM_T4 / GU_PSM_T8 texture cache (A3I5 & A5I3 stay 8-bit T8 + 4444 CLUT!)
 *  - Only COMP4x4 / DIRECT use 16-bit swizzled GU_PSM_5551 (zero 32-bit textures!)
 *  - Dirty-tracked against g_ds_tex_gen / g_ds_texpltt_gen with explicit dcache writeback
 *  - Near-plane clip-space clipping + screen-space backface culling (avoids GE 4096px drop)
 *  - Converted display lists (ds_gxlist.cpp) are transformed, lit and culled by the GE itself
 *  - Other draws: indexed GU_TRIANGLES projected here; opaque pass then translucent pass
 */
#include <pspkernel.h>
#include <pspgu.h>
#include <math.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "psp_ds_hw.hpp"
#include "psp_port.h"
#include "ds_gx3d.h"
#include "ge_internal.h"

typedef struct {
    float u, v;
    uint32_t color; /* 0xAABBGGRR */
    float x, y, z;
} GeVtx3DScreen;

/* ---- Swizzled 3D Texture Cache ---- */
#define TEX_CACHE_SLOTS 96
#define TEX_POOL_BYTES  (3u * 1024u * 1024u) /* 3 MB aligned main-RAM pool for converted DS 3D textures */

typedef struct {
    uint32_t tex_param;
    uint32_t pltt_base;
    uint32_t tex_gen;
    uint32_t pltt_gen;
    uint32_t tex_hash;
    uint32_t pltt_hash;
    uint32_t last_frame;
    uint16_t width, height, tbw;
    uint8_t  psp_fmt;   /* GU_PSM_T4, GU_PSM_T8, GU_PSM_5551 */
    uint8_t  clut_fmt;  /* GU_PSM_5551, GU_PSM_4444 */
    uint8_t  swizzled;
    uint8_t  valid;
    uint16_t clut_entries;
    uint8_t *tex_data;
    uint16_t clut[256] __attribute__((aligned(64)));
} TexCacheEntry;

static uint32_t hash_range_fast(const uint8_t *p, uint32_t len, uint32_t cap)
{
    if (len == 0 || cap == 0) return 1u;
    if (len > cap) len = cap;
    const uint32_t *w = (const uint32_t *)p;
    uint32_t n = len >> 2;
    uint32_t step = (n > 32u) ? (n >> 5) : 1u;
    uint32_t h = 2166136261u ^ len;
    for (uint32_t i = 0; i < n; i += step)
        h = (h ^ w[i]) * 16777619u;
    if (n > 0) h = (h ^ w[n - 1]) * 16777619u;
    return h ? h : 1u;
}

static void calc_ds_tex_hashes(uint32_t tex_param, uint32_t pltt_base,
                               uint32_t *out_th, uint32_t *out_ph)
{
    uint32_t fmt = (tex_param >> 26) & 7u;
    int w = 8 << ((tex_param >> 20) & 7u);
    int h = 8 << ((tex_param >> 23) & 7u);
    if (w > 512) w = 512;
    if (h > 512) h = 512;
    uint32_t npix = (uint32_t)w * (uint32_t)h;
    uint32_t vram_off = (tex_param & 0xFFFFu) << 3;
    uint32_t pltt_off = (fmt == 2) ? (pltt_base << 3) : (pltt_base << 4);
    uint32_t tbytes = (fmt == 2 || fmt == 5) ? (npix >> 2)
                    : (fmt == 3) ? (npix >> 1)
                    : (fmt == 7) ? (npix << 1) : npix;
    uint32_t pbytes = (fmt == 2) ? 8u : (fmt == 3) ? 32u : (fmt == 7) ? 0u : 512u;
    uint32_t th = (vram_off < sizeof(g_ds_tex_ram))
                  ? hash_range_fast(g_ds_tex_ram + vram_off, tbytes, sizeof(g_ds_tex_ram) - vram_off) : 1u;
    if (fmt == 5) {
        uint32_t slot1 = 0x20000u + ((vram_off & 0x1FFFFu) >> 1) + ((vram_off >= 0x40000u) ? 0x10000u : 0u);
        if (slot1 < sizeof(g_ds_tex_ram))
            th ^= hash_range_fast(g_ds_tex_ram + slot1, tbytes >> 1, sizeof(g_ds_tex_ram) - slot1) * 31u;
    }
    uint32_t ph = (pbytes > 0 && pltt_off < sizeof(g_ds_texpltt_ram))
                  ? hash_range_fast(g_ds_texpltt_ram + pltt_off, pbytes, sizeof(g_ds_texpltt_ram) - pltt_off) : 1u;
    *out_th = th;
    *out_ph = ph;
}

static TexCacheEntry g_tex_cache[TEX_CACHE_SLOTS];
static uint8_t *g_tex_pool = NULL;
static uint32_t g_tex_pool_used = 0;
static uint32_t g_tex_frame = 0;
static uint8_t g_swiz_tmp[512 * 512 * 2] __attribute__((aligned(64)));

static inline uint16_t rgba_to_4444(uint32_t r5, uint32_t g5, uint32_t b5, uint32_t a5)
{
    uint32_t r4 = r5 >> 1;
    uint32_t g4 = g5 >> 1;
    uint32_t b4 = b5 >> 1;
    uint32_t a4 = a5 >> 1;
    return (uint16_t)((a4 << 12) | (b4 << 8) | (g4 << 4) | r4);
}

static uint8_t *tex_pool_alloc(uint32_t bytes)
{
    bytes = (bytes + 63u) & ~63u;
    if (!g_tex_pool)
        return NULL;
    if (g_tex_pool_used + bytes > TEX_POOL_BYTES) {
        /* Pool full: reset all cache entries cleanly (repopulates on demand next frame) */
        for (int i = 0; i < TEX_CACHE_SLOTS; i++) g_tex_cache[i].valid = 0;
        g_tex_pool_used = 0;
    }
    uint8_t *p = g_tex_pool + g_tex_pool_used;
    g_tex_pool_used += bytes;
    return p;
}

static TexCacheEntry *get_ds_texture(uint32_t tex_param, uint32_t pltt_base)
{
    uint32_t fmt = (tex_param >> 26) & 7u;
    if (fmt == 0)
        return NULL;

    uint32_t key_param = tex_param & 0x3FFFFFFFu; /* ignore texgen bits */
    uint32_t cur_tgen = g_ds_tex_gen;
    uint32_t cur_pgen = g_ds_texpltt_gen;

    static uint8_t hint[64]; /* where this texture was found last time */
    uint8_t *h_slot = &hint[(key_param ^ (key_param >> 7) ^ (key_param >> 20) ^ pltt_base) & 63u];
    TexCacheEntry *he = &g_tex_cache[*h_slot];
    if (he->valid && he->tex_param == key_param && he->pltt_base == pltt_base &&
        he->tex_gen == cur_tgen && he->pltt_gen == cur_pgen) {
        he->last_frame = g_tex_frame;
        return he;
    }

    int lru = 0;
    uint32_t lru_frame = 0xFFFFFFFFu;
    for (int i = 0; i < TEX_CACHE_SLOTS; i++) {
        TexCacheEntry *e = &g_tex_cache[i];
        if (e->valid && e->tex_param == key_param && e->pltt_base == pltt_base) {
            *h_slot = (uint8_t)i;
            if (e->tex_gen == cur_tgen && e->pltt_gen == cur_pgen) {
                e->last_frame = g_tex_frame;
                return e;
            }
            /* Generation changed elsewhere in VRAM: verify if THIS texture/palette actually changed! */
            uint32_t th, ph;
            calc_ds_tex_hashes(key_param, pltt_base, &th, &ph);
            if (th == e->tex_hash && ph == e->pltt_hash) {
                e->tex_gen = cur_tgen;
                e->pltt_gen = cur_pgen;
                e->last_frame = g_tex_frame;
                return e;
            }
            /* Re-use this same slot in-place when this texture actually updated */
            lru = i;
            break;
        }
        if (!e->valid) {
            lru = i;
            lru_frame = 0;
        } else if (e->last_frame < lru_frame) {
            lru_frame = e->last_frame;
            lru = i;
        }
    }

    int w = 8 << ((tex_param >> 20) & 7u);
    int h = 8 << ((tex_param >> 23) & 7u);
    if (w > 512 || h > 512) {
        /* PSP GE max texture dim is 512x512 */
        if (w > 512) w = 512;
        if (h > 512) h = 512;
    }
    uint32_t vram_off = (tex_param & 0xFFFFu) << 3;
    int col0_trans = (tex_param & (1u << 29)) != 0;
    uint32_t pltt_off = (fmt == 2) ? (pltt_base << 3) : (pltt_base << 4);

    ge_sync_before_tex_mutate();
    TexCacheEntry *e = &g_tex_cache[lru];
    e->valid = 0;
    e->tex_param = key_param;
    e->pltt_base = pltt_base;
    e->tex_gen = cur_tgen;
    e->pltt_gen = cur_pgen;
    calc_ds_tex_hashes(key_param, pltt_base, &e->tex_hash, &e->pltt_hash);
    e->last_frame = g_tex_frame;
    e->width = (uint16_t)w;
    e->height = (uint16_t)h;

    uint32_t npix = (uint32_t)w * (uint32_t)h;
    uint32_t byte_w = 0;
    uint32_t tex_bytes = 0;

    if (fmt == 2) {
        /* PLTT4 (2bpp, 4 colors) -> expand to 4bpp GU_PSM_T4 + 5551 CLUT */
        byte_w = (uint32_t)w / 2u;
        tex_bytes = npix / 2u;
        const uint8_t *src = g_ds_tex_ram + vram_off;
        for (uint32_t i = 0; i < tex_bytes; i++) {
            uint32_t sidx = i >> 1;
            uint8_t b = (vram_off + sidx < sizeof(g_ds_tex_ram)) ? src[sidx] : 0;
            uint8_t p0, p1;
            if ((i & 1u) == 0) { p0 = b & 3u; p1 = (b >> 2) & 3u; }
            else               { p0 = (b >> 4) & 3u; p1 = (b >> 6) & 3u; }
            g_swiz_tmp[i] = (uint8_t)(p0 | (p1 << 4));
        }
        for (int c = 0; c < 16; c++) {
            uint16_t raw = (c < 4 && pltt_off + (uint32_t)c * 2u + 2u <= sizeof(g_ds_texpltt_ram))
                           ? *(const uint16_t *)(g_ds_texpltt_ram + pltt_off + (uint32_t)c * 2u) : 0;
            e->clut[c] = ds_col555_to_5551(raw, !(col0_trans && c == 0));
        }
        e->psp_fmt = GU_PSM_T4;
        e->clut_fmt = GU_PSM_5551;
        e->clut_entries = 16;
    } else if (fmt == 3) {
        /* PLTT16 (4bpp, 16 colors) -> native GU_PSM_T4 + 5551 CLUT! */
        byte_w = (uint32_t)w / 2u;
        tex_bytes = npix / 2u;
        uint32_t avail = (vram_off < sizeof(g_ds_tex_ram)) ? (sizeof(g_ds_tex_ram) - vram_off) : 0;
        uint32_t copy = tex_bytes < avail ? tex_bytes : avail;
        if (copy) memcpy(g_swiz_tmp, g_ds_tex_ram + vram_off, copy);
        if (copy < tex_bytes) memset(g_swiz_tmp + copy, 0, tex_bytes - copy);
        for (int c = 0; c < 16; c++) {
            uint16_t raw = (pltt_off + (uint32_t)c * 2u + 2u <= sizeof(g_ds_texpltt_ram))
                           ? *(const uint16_t *)(g_ds_texpltt_ram + pltt_off + (uint32_t)c * 2u) : 0;
            e->clut[c] = ds_col555_to_5551(raw, !(col0_trans && c == 0));
        }
        e->psp_fmt = GU_PSM_T4;
        e->clut_fmt = GU_PSM_5551;
        e->clut_entries = 16;
    } else if (fmt == 4) {
        /* PLTT256 (8bpp, 256 colors) -> native GU_PSM_T8 + 5551 CLUT! */
        byte_w = (uint32_t)w;
        tex_bytes = npix;
        uint32_t avail = (vram_off < sizeof(g_ds_tex_ram)) ? (sizeof(g_ds_tex_ram) - vram_off) : 0;
        uint32_t copy = tex_bytes < avail ? tex_bytes : avail;
        if (copy) memcpy(g_swiz_tmp, g_ds_tex_ram + vram_off, copy);
        if (copy < tex_bytes) memset(g_swiz_tmp + copy, 0, tex_bytes - copy);
        for (int c = 0; c < 256; c++) {
            uint16_t raw = (pltt_off + (uint32_t)c * 2u + 2u <= sizeof(g_ds_texpltt_ram))
                           ? *(const uint16_t *)(g_ds_texpltt_ram + pltt_off + (uint32_t)c * 2u) : 0;
            e->clut[c] = ds_col555_to_5551(raw, !(col0_trans && c == 0));
        }
        e->psp_fmt = GU_PSM_T8;
        e->clut_fmt = GU_PSM_5551;
        e->clut_entries = 256;
    } else if (fmt == 1 || fmt == 6) {
        /* A3I5 (fmt=1) & A5I3 (fmt=6): keep raw 8-bit texels as SWIZZLED GU_PSM_T8 + 256-entry 4444 CLUT! */
        byte_w = (uint32_t)w;
        tex_bytes = npix;
        uint32_t avail = (vram_off < sizeof(g_ds_tex_ram)) ? (sizeof(g_ds_tex_ram) - vram_off) : 0;
        uint32_t copy = tex_bytes < avail ? tex_bytes : avail;
        if (copy) memcpy(g_swiz_tmp, g_ds_tex_ram + vram_off, copy);
        if (copy < tex_bytes) memset(g_swiz_tmp + copy, 0, tex_bytes - copy);
        for (int idx = 0; idx < 256; idx++) {
            uint32_t ci, a5;
            if (fmt == 1) {
                ci = (uint32_t)(idx & 31);
                uint32_t a3 = (uint32_t)(idx >> 5);
                a5 = (a3 << 2) | (a3 >> 1);
            } else {
                ci = (uint32_t)(idx & 7);
                a5 = (uint32_t)(idx >> 3);
            }
            uint16_t raw = (pltt_off + ci * 2u + 2u <= sizeof(g_ds_texpltt_ram))
                           ? *(const uint16_t *)(g_ds_texpltt_ram + pltt_off + ci * 2u) : 0;
            e->clut[idx] = rgba_to_4444(raw & 31u, (raw >> 5) & 31u, (raw >> 10) & 31u, a5);
        }
        e->psp_fmt = GU_PSM_T8;
        e->clut_fmt = GU_PSM_4444;
        e->clut_entries = 256;
    } else if (fmt == 5) {
        /* COMP4x4 (DS 4x4 texel compressed) -> decode to 16-bit GU_PSM_5551 */
        byte_w = (uint32_t)w * 2u;
        tex_bytes = npix * 2u;
        uint16_t *dst16 = (uint16_t *)g_swiz_tmp;
        uint32_t slot1_base = 0x20000u + ((vram_off & 0x1FFFFu) >> 1) + ((vram_off >= 0x40000u) ? 0x10000u : 0u);
        int bw = w >> 2, bh = h >> 2;
        for (int by = 0; by < bh; by++) {
            for (int bx = 0; bx < bw; bx++) {
                uint32_t blk = (uint32_t)(by * bw + bx);
                uint32_t tex_word = (vram_off + blk * 4u + 4u <= sizeof(g_ds_tex_ram))
                                    ? *(const uint32_t *)(g_ds_tex_ram + vram_off + blk * 4u) : 0;
                uint16_t pinfo = (slot1_base + blk * 2u + 2u <= sizeof(g_ds_tex_ram))
                                 ? *(const uint16_t *)(g_ds_tex_ram + slot1_base + blk * 2u) : 0;
                uint32_t paddr = pltt_off + ((uint32_t)(pinfo & 0x3FFFu) << 2);
                uint32_t mode = (pinfo >> 14) & 3u;

                uint16_t c[4] = { 0, 0, 0, 0 };
                for (int k = 0; k < 4; k++) {
                    if (paddr + (uint32_t)k * 2u + 2u <= sizeof(g_ds_texpltt_ram))
                        c[k] = *(const uint16_t *)(g_ds_texpltt_ram + paddr + (uint32_t)k * 2u);
                }
                uint16_t pal[4];
                pal[0] = ds_col555_to_5551(c[0], 1);
                pal[1] = ds_col555_to_5551(c[1], 1);
                if (mode == 0) {
                    pal[2] = ds_col555_to_5551(c[2], 1);
                    pal[3] = 0x0000u; /* transparent */
                } else if (mode == 1) {
                    uint32_t r = ((c[0] & 31u) + (c[1] & 31u)) >> 1;
                    uint32_t g = (((c[0] >> 5) & 31u) + ((c[1] >> 5) & 31u)) >> 1;
                    uint32_t b = (((c[0] >> 10) & 31u) + ((c[1] >> 10) & 31u)) >> 1;
                    pal[2] = (uint16_t)(0x8000u | r | (g << 5) | (b << 10));
                    pal[3] = 0x0000u;
                } else if (mode == 2) {
                    pal[2] = ds_col555_to_5551(c[2], 1);
                    pal[3] = ds_col555_to_5551(c[3], 1);
                } else {
                    uint32_t r2 = ((c[0] & 31u) * 5u + (c[1] & 31u) * 3u) >> 3;
                    uint32_t g2 = (((c[0] >> 5) & 31u) * 5u + ((c[1] >> 5) & 31u) * 3u) >> 3;
                    uint32_t b2 = (((c[0] >> 10) & 31u) * 5u + ((c[1] >> 10) & 31u) * 3u) >> 3;
                    uint32_t r3 = ((c[0] & 31u) * 3u + (c[1] & 31u) * 5u) >> 3;
                    uint32_t g3 = (((c[0] >> 5) & 31u) * 3u + ((c[1] >> 5) & 31u) * 5u) >> 3;
                    uint32_t b3 = (((c[0] >> 10) & 31u) * 3u + ((c[1] >> 10) & 31u) * 5u) >> 3;
                    pal[2] = (uint16_t)(0x8000u | r2 | (g2 << 5) | (b2 << 10));
                    pal[3] = (uint16_t)(0x8000u | r3 | (g3 << 5) | (b3 << 10));
                }

                for (int py = 0; py < 4; py++) {
                    uint32_t row_bits = (tex_word >> (py * 8)) & 0xFFu;
                    uint16_t *out_row = dst16 + (by * 4 + py) * w + bx * 4;
                    out_row[0] = pal[(row_bits >> 0) & 3u];
                    out_row[1] = pal[(row_bits >> 2) & 3u];
                    out_row[2] = pal[(row_bits >> 4) & 3u];
                    out_row[3] = pal[(row_bits >> 6) & 3u];
                }
            }
        }
        e->psp_fmt = GU_PSM_5551;
        e->clut_fmt = GU_PSM_5551;
        e->clut_entries = 0;
    } else {
        /* DIRECT 16-bit (fmt=7) -> GU_PSM_5551 */
        byte_w = (uint32_t)w * 2u;
        tex_bytes = npix * 2u;
        uint32_t avail = (vram_off < sizeof(g_ds_tex_ram)) ? (sizeof(g_ds_tex_ram) - vram_off) : 0;
        uint32_t copy = tex_bytes < avail ? tex_bytes : avail;
        if (copy) memcpy(g_swiz_tmp, g_ds_tex_ram + vram_off, copy);
        if (copy < tex_bytes) memset(g_swiz_tmp + copy, 0, tex_bytes - copy);
        e->psp_fmt = GU_PSM_5551;
        e->clut_fmt = GU_PSM_5551;
        e->clut_entries = 0;
    }

    /* DS Mirrored Repeat (GX_TEXFLIP_S bit 18 / GX_TEXFLIP_T bit 19):
     * PSP GE lacks hardware mirrored repeat, so double-and-mirror the decoded texture
     * in-place (up to 512x512) so GU_REPEAT gives bit-exact DS mirroring at zero draw cost! */
    int flip_s = ((tex_param & (1u << 16)) && (tex_param & (1u << 18)) && w <= 256) ? 1 : 0;
    int flip_t = ((tex_param & (1u << 17)) && (tex_param & (1u << 19)) && h <= 256) ? 1 : 0;
    int out_w = flip_s ? (w * 2) : w;
    int out_h = flip_t ? (h * 2) : h;

    if (flip_s || flip_t) {
        if (e->psp_fmt == GU_PSM_5551) {
            uint16_t *p = (uint16_t *)g_swiz_tmp;
            if (flip_s) {
                for (int y = h - 1; y >= 0; y--) {
                    const uint16_t *src_row = p + y * w;
                    uint16_t *dst_row = p + y * out_w;
                    /* Copy right half (mirrored) first, then left half backwards if overlapping */
                    for (int x = w - 1; x >= 0; x--) {
                        uint16_t px = src_row[x];
                        dst_row[out_w - 1 - x] = px;
                        dst_row[x] = px;
                    }
                }
            }
            if (flip_t) {
                for (int y = 0; y < h; y++)
                    memcpy(p + (out_h - 1 - y) * out_w, p + y * out_w, (size_t)out_w * 2u);
            }
            byte_w = (uint32_t)out_w * 2u;
            tex_bytes = (uint32_t)out_w * (uint32_t)out_h * 2u;
        } else if (e->psp_fmt == GU_PSM_T8) {
            uint8_t *p = g_swiz_tmp;
            if (flip_s) {
                for (int y = h - 1; y >= 0; y--) {
                    const uint8_t *src_row = p + y * w;
                    uint8_t *dst_row = p + y * out_w;
                    for (int x = w - 1; x >= 0; x--) {
                        uint8_t px = src_row[x];
                        dst_row[out_w - 1 - x] = px;
                        dst_row[x] = px;
                    }
                }
            }
            if (flip_t) {
                for (int y = 0; y < h; y++)
                    memcpy(p + (out_h - 1 - y) * out_w, p + y * out_w, (size_t)out_w);
            }
            byte_w = (uint32_t)out_w;
            tex_bytes = (uint32_t)out_w * (uint32_t)out_h;
        } else if (e->psp_fmt == GU_PSM_T4) {
            uint8_t *p = g_swiz_tmp;
            int src_bw = w >> 1;
            int dst_bw = out_w >> 1;
            if (flip_s) {
                for (int y = h - 1; y >= 0; y--) {
                    const uint8_t *src_row = p + y * src_bw;
                    uint8_t *dst_row = p + y * dst_bw;
                    for (int bx = src_bw - 1; bx >= 0; bx--) {
                        uint8_t b = src_row[bx];
                        uint8_t rev = (uint8_t)((b >> 4) | (b << 4));
                        dst_row[dst_bw - 1 - bx] = rev;
                        dst_row[bx] = b;
                    }
                }
            }
            if (flip_t) {
                for (int y = 0; y < h; y++)
                    memcpy(p + (out_h - 1 - y) * dst_bw, p + y * dst_bw, (size_t)dst_bw);
            }
            byte_w = (uint32_t)dst_bw;
            tex_bytes = (uint32_t)dst_bw * (uint32_t)out_h;
        }
        e->width = (uint16_t)out_w;
        e->height = (uint16_t)out_h;
    }

    /* PSP GE requires texture row stride (tbw) >= 16 bytes (32px T4, 16px T8, 8px 5551)!
     * Pad narrower textures (e.g. 16x16 T4 -> byte_w=8) to 16 bytes/row in-place while
     * keeping e->width = out_w for exact UV repeat/clamp. */
    if (byte_w < 16u) {
        for (int y = out_h - 1; y >= 0; y--) {
            uint8_t *dst_row = g_swiz_tmp + (uint32_t)y * 16u;
            const uint8_t *src_row = g_swiz_tmp + (uint32_t)y * byte_w;
            memmove(dst_row, src_row, byte_w);
            memset(dst_row + byte_w, 0, 16u - byte_w);
        }
        byte_w = 16u;
        tex_bytes = 16u * (uint32_t)out_h;
    }
    e->tbw = (e->psp_fmt == GU_PSM_T4) ? (uint16_t)(byte_w * 2u)
           : (e->psp_fmt == GU_PSM_T8) ? (uint16_t)byte_w
                                       : (uint16_t)(byte_w >> 1);

    e->tex_data = tex_pool_alloc(tex_bytes);
    if (!e->tex_data)
        return NULL;

    /* Swizzle whenever width >= 16 bytes & height >= 8 rows (1 PSP texture cache line = 16B x 8)! */
    if (byte_w >= 16u && (uint32_t)out_h >= 8u) {
        ge_swizzle_fast(e->tex_data, g_swiz_tmp, byte_w, (uint32_t)out_h);
        e->swizzled = 1;
    } else {
        memcpy(e->tex_data, g_swiz_tmp, tex_bytes);
        e->swizzled = 0;
    }
    sceKernelDcacheWritebackRange(e->tex_data, (tex_bytes + 63u) & ~63u);
    if (e->clut_entries > 0)
        sceKernelDcacheWritebackRange(e->clut, 512);
    e->valid = 1;
    return e;
}

void ge_3d_init(void)
{
    memset(g_tex_cache, 0, sizeof(g_tex_cache));
    if (!g_tex_pool)
        g_tex_pool = (uint8_t *)memalign(64, TEX_POOL_BYTES);
    g_tex_pool_used = 0;
    g_tex_frame = 0;
}

/* Clip a triangle in homogeneous clip space against near plane (z + w >= 0) and project to PSP screen. */
static inline Ds3dVert lerp_vert(const Ds3dVert *a, const Ds3dVert *b, float t)
{
    Ds3dVert r;
    r.x = a->x + (b->x - a->x) * t;
    r.y = a->y + (b->y - a->y) * t;
    r.z = a->z + (b->z - a->z) * t;
    r.w = a->w + (b->w - a->w) * t;
    r.u = a->u + (b->u - a->u) * t;
    r.v = a->v + (b->v - a->v) * t;
    /* Component-wise color lerp */
    uint32_t ca = a->color, cb = b->color;
    uint32_t r0 = ca & 0xFFu, g0 = (ca >> 8) & 0xFFu, b0 = (ca >> 16) & 0xFFu, a0 = ca >> 24;
    uint32_t r1 = cb & 0xFFu, g1 = (cb >> 8) & 0xFFu, b1 = (cb >> 16) & 0xFFu, a1 = cb >> 24;
    uint32_t cr = (uint32_t)((float)r0 + (float)((int)r1 - (int)r0) * t);
    uint32_t cg = (uint32_t)((float)g0 + (float)((int)g1 - (int)g0) * t);
    uint32_t cb_ = (uint32_t)((float)b0 + (float)((int)b1 - (int)b0) * t);
    uint32_t ca_ = (uint32_t)((float)a0 + (float)((int)a1 - (int)a0) * t);
    r.color = (ca_ << 24) | (cb_ << 16) | (cg << 8) | cr;
    return r;
}

static int clip_tri_near(const Ds3dVert in[3], Ds3dVert out[4])
{
    /* Clip against z + w >= 0.001f (prevents w <= 0 division explosion) */
    float d[3];
    int n_in = 0;
    for (int i = 0; i < 3; i++) {
        d[i] = in[i].z + in[i].w;
        if (d[i] >= 0.0f && in[i].w > 1e-4f) n_in++;
    }
    if (n_in == 0) return 0;
    if (n_in == 3) {
        out[0] = in[0]; out[1] = in[1]; out[2] = in[2];
        return 3;
    }
    int n_out = 0;
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        int in_i = (d[i] >= 0.0f && in[i].w > 1e-4f);
        int in_j = (d[j] >= 0.0f && in[j].w > 1e-4f);
        if (in_i) out[n_out++] = in[i];
        if (in_i != in_j) {
            float denom = d[i] - d[j];
            float t = (fabsf(denom) > 1e-6f) ? (d[i] / denom) : 0.5f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            out[n_out++] = lerp_vert(&in[i], &in[j], t);
        }
    }
    return n_out;
}

/* Per-frame depth mapping state (auto-normalized to fill PSP's 16-bit Z buffer [16..65500]!).
 * Where w varies the depth is made from -1/w over the range that the scene really uses. Unlike w itself the GE can
 * compute that for the lists it transforms, and like the DS's own depth it is linear on the screen. */
static int   g_use_w_depth = 0;
static float g_depth_min = -1.0f;
static float g_depth_scale = 32742.0f;

static inline float map_depth_16(float z_clip, float w_clip, float inv_w)
{
    float d = g_use_w_depth ? -inv_w : (z_clip * inv_w);
    (void)w_clip;
    float sz = 16.0f + (d - g_depth_min) * g_depth_scale;
    if (sz < 0.0f) sz = 0.0f;
    else if (sz > 65534.0f) sz = 65534.0f;
    return sz;
}

static inline void project_vert(const Ds3dVert *v, GeVtx3DScreen *o,
                                float vp_x0, float vp_y0, float vp_w, float vp_h)
{
    float inv_w = (fabsf(v->w) > 1e-5f) ? (1.0f / v->w) : 1.0f;
    float nx = v->x * inv_w;
    float ny = v->y * inv_w;

    float sx = vp_x0 + (nx * 0.5f + 0.5f) * vp_w;
    float sy = vp_y0 + (0.5f - ny * 0.5f) * vp_h;
    float sz = map_depth_16(v->z, v->w, inv_w);
    /* Clamp screen coords within PSP GE safe guard band [-1024..+1504] to prevent drop */
    if (sx < -1024.0f) sx = -1024.0f; else if (sx > 1504.0f) sx = 1504.0f;
    if (sy < -1024.0f) sy = -1024.0f; else if (sy > 1296.0f) sy = 1296.0f;

    o->u = v->u;
    o->v = v->v;
    o->color = v->color;
    o->x = sx;
    o->y = sy;
    o->z = sz;
}

typedef struct {
    const Ds3dVert *src;   /* the draw's vertices in clip space */
    GeVtx3DScreen *out;    /* all vertices of the frame in screen space */
    uint16_t *idx;
    int base;              /* the draw's first vertex in out */
    int nv, max_v;
    int ni, max_i;
    float vp_x0, vp_y0, vp_w, vp_h;
    uint32_t alpha;
    uint8_t cull_mode;
} TriSink;

/* Rare: the triangle crosses the near plane -> exact clip */
static __attribute__((noinline)) void emit_tri_clipped(TriSink *k, int a, int b, int c)
{
    Ds3dVert tri[3] = { k->src[a], k->src[b], k->src[c] };
    for (int i = 0; i < 3; i++)
        tri[i].color = (tri[i].color & 0x00FFFFFFu) | k->alpha;
    Ds3dVert clipped[4];
    int nc = clip_tri_near(tri, clipped);
    if (nc < 3 || k->nv + nc > k->max_v) return;

    GeVtx3DScreen proj[4];
    for (int i = 0; i < nc; i++)
        project_vert(&clipped[i], &proj[i], k->vp_x0, k->vp_y0, k->vp_w, k->vp_h);

    /* Screen-space winding test (DS cull: 0=ALL, 1=FRONT, 2=BACK, 3=NONE) */
    if (k->cull_mode != 3) {
        float cross = (proj[1].x - proj[0].x) * (proj[2].y - proj[0].y) -
                      (proj[1].y - proj[0].y) * (proj[2].x - proj[0].x);
        /* In screen coords (Y down): CCW on DS (Y up) has cross < 0 = front-facing */
        if (k->cull_mode == 2 && cross > 0.0f) return; /* cull back */
        if (k->cull_mode == 1 && cross < 0.0f) return; /* cull front */
    }

    int first = k->nv;
    for (int i = 0; i < nc; i++)
        k->out[k->nv++] = proj[i];
    for (int i = 2; i < nc; i++) {
        k->idx[k->ni++] = (uint16_t)first;
        k->idx[k->ni++] = (uint16_t)(first + i - 1);
        k->idx[k->ni++] = (uint16_t)(first + i);
    }
}

/* Loads the viewport and depth mapping into the VFPU for project_draw. */
static void load_projection(float vp_x0, float vp_y0, float vp_w, float vp_h)
{
    static float k[5][4] __attribute__((aligned(16)));
    float hw = vp_w * 0.5f, hh = vp_h * 0.5f;
    k[0][0] = hw;           k[0][1] = -hh;          k[0][2] = g_depth_scale; k[0][3] = g_depth_min;
    k[1][0] = vp_x0 + hw;   k[1][1] = vp_y0 + hh;   k[1][2] = 16.0f;         k[1][3] = 0.0f;
    k[2][0] = -1024.0f;     k[2][1] = -1024.0f;     k[2][2] = 0.0f;          k[2][3] = 0.0f; /* GE safe guard band */
    k[3][0] = 1504.0f;      k[3][1] = 1296.0f;      k[3][2] = 65534.0f;      k[3][3] = 0.0f;
    __asm__ volatile("lv.q C400, 0(%0)\n lv.q C410, 16(%0)\n lv.q C420, 32(%0)\n lv.q C430, 48(%0)\n"
                     : : "r"(k), "m"(k));
}

/* Projects a draw's vertices, two at a time so that the VFPU does not wait for its own results. Strips and quads share
 * vertices, so each one is projected once and the triangles are index lists. Vertices behind the near plane give
 * garbage here; their triangles are clipped from the originals instead. An odd count writes one vertex too many.
 * new_line: first cache line of the output that nothing was written to yet; returns its new value. */
static char *project_draw(const Ds3dVert *v, int n, uint32_t alpha, GeVtx3DScreen *o, char *new_line)
{
    uint32_t alpha8 = alpha >> 24;
#define PROJECT(DEPTH)                                                                                      \
    for (int i = 0; i < n; i += 2, v += 2, o += 2) {                                                        \
        if (new_line < (char *)(o + 2)) {                                                                   \
            ds_new_cache_line(new_line);                                                                    \
            new_line += 64;                                                                                 \
        }                                                                                                   \
        uint32_t a, b, c;                                                                                   \
        __asm__ volatile("lv.q C000, 0(%3)\n lv.q C100, 32(%3)\n"                                           \
                         "vrcp.s S010, S003\n vrcp.s S110, S103\n"                                          \
                         "lw %0, 16(%3)\n lw %1, 20(%3)\n lw %2, 24(%3)\n"                                  \
                         "ins %2, %5, 24, 8\n"                                                              \
                         "sw %0, 0(%4)\n sw %1, 4(%4)\n sw %2, 8(%4)\n"                                     \
                         "vscl.t C000, C000, S010\n vscl.t C100, C100, S110\n"                              \
                         "lw %0, 48(%3)\n lw %1, 52(%3)\n lw %2, 56(%3)\n"                                  \
                         DEPTH                                                                              \
                         "vsub.s S002, S002, S403\n vsub.s S102, S102, S403\n"                              \
                         "ins %2, %5, 24, 8\n"                                                              \
                         "sw %0, 24(%4)\n"                                                                  \
                         "vmul.t C000, C000, C400\n vmul.t C100, C100, C400\n"                              \
                         "sw %1, 28(%4)\n sw %2, 32(%4)\n"                                                  \
                         "vadd.t C000, C000, C410\n vadd.t C100, C100, C410\n"                              \
                         "vmax.t C000, C000, C420\n vmax.t C100, C100, C420\n"                              \
                         "vmin.t C000, C000, C430\n vmin.t C100, C100, C430\n"                              \
                         "sv.s S000, 12(%4)\n sv.s S001, 16(%4)\n sv.s S002, 20(%4)\n"                      \
                         "sv.s S100, 36(%4)\n sv.s S101, 40(%4)\n sv.s S102, 44(%4)\n"                      \
                         : "=&r"(a), "=&r"(b), "=&r"(c) : "r"(v), "r"(o), "r"(alpha8) : "memory");          \
    }
    if (g_use_w_depth) {
        PROJECT("vneg.s S002, S010\n vneg.s S102, S110\n")
    } else {
        PROJECT("")
    }
#undef PROJECT
    return new_line;
}

static inline __attribute__((always_inline)) void emit_tri(TriSink *k, int a, int b, int c)
{
    uint32_t fa = k->src[a].flags, fb = k->src[b].flags, fc = k->src[c].flags;
    if (fa & fb & fc) return; /* all three outside the same plane */
    if (k->ni + 6 > k->max_i) return;
    if ((fa | fb | fc) & DS3D_FLAG_NEAR) {
        emit_tri_clipped(k, a, b, c);
        return;
    }
    a += k->base; b += k->base; c += k->base;
    if (k->cull_mode != 3) {
        const GeVtx3DScreen *pa = &k->out[a], *pb = &k->out[b], *pc = &k->out[c];
        float cross = (pb->x - pa->x) * (pc->y - pa->y) - (pb->y - pa->y) * (pc->x - pa->x);
        if (k->cull_mode == 2 ? cross > 0.0f : cross < 0.0f) return;
    }
    uint16_t *o = &k->idx[k->ni];
    o[0] = (uint16_t)a; o[1] = (uint16_t)b; o[2] = (uint16_t)c;
    k->ni += 3;
}

/* ---- Converted display lists: the GE transforms them ---- */

/* The list that libpspgu is writing (its own global); commands are added to it directly. */
extern struct { uint32_t *start, *current; } *gu_list;

static inline uint32_t ge_float(uint32_t cmd, float f)
{
    union { float f; uint32_t u; } v = { f };
    return (cmd << 24) | (v.u >> 8);
}

/* Matrix commands take the rows of a DS matrix as they are. */
static inline uint32_t *ge_mtx_4x3(uint32_t *o, uint32_t num_cmd, uint32_t first, const float *m)
{
    uint32_t data = num_cmd + 1u;
    *o++ = (num_cmd << 24) | first;
    for (int r = 0; r < 4; r++, m += 4) {
        *o++ = ge_float(data, m[0]);
        *o++ = ge_float(data, m[1]);
        *o++ = ge_float(data, m[2]);
    }
    return o;
}

enum {
    GE_VADDR = 0x01, GE_PRIM = 0x04, GE_BASE = 0x10, GE_VTYPE = 0x12, GE_LIGHTING = 0x17, GE_LIGHT0 = 0x18,
    GE_CULL_ON = 0x1D, GE_BONE = 0x2A, GE_WORLD = 0x3A, GE_VIEW = 0x3C, GE_PROJ = 0x3E,
    GE_TEX_SU = 0x48, GE_TEX_SV = 0x49, GE_TEX_OU = 0x4A, GE_TEX_OV = 0x4B,
    GE_MAT_UPDATE = 0x53, GE_MAT_EMISSIVE = 0x54, GE_MAT_AMBIENT = 0x55, GE_MAT_DIFFUSE = 0x56, GE_MAT_ALPHA = 0x58,
    GE_AMBIENT = 0x5C, GE_AMBIENT_ALPHA = 0x5D, GE_LIGHT_MODE = 0x5E, GE_LIGHT_TYPE = 0x5F, GE_LIGHT_POS = 0x63,
    GE_LIGHT_COL = 0x8F, GE_CULL_FACE = 0x9B
};

static const float k_identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

typedef struct {
    float proj[16];
    uint8_t vp[4];
    int valid;          /* the matrices above are loaded */
    int world_identity;
    int cull;           /* what the GE has: -1 off, else a cull mode */
} ListState;

static void draw_list(const Ds3dScene *sc, const Ds3dDraw *d, ListState *st,
                      float vp_x0, float vp_y0, float vp_w, float vp_h)
{
    const Ds3dList *g = &sc->lists[d->list];
    uint32_t *o = gu_list->current;

    if (!st->valid || memcmp(st->vp, &d->vp_x0, 4) != 0 || memcmp(st->proj, g->proj, sizeof(st->proj)) != 0) {
        /* DS clip space -> the GE's, with the viewport and the depth mapping folded in. The GE viewport is the whole
         * screen, 65535 depths high. */
        float ax = vp_w * (1.0f / SCR_W), bx = (vp_x0 + vp_w * 0.5f) * (2.0f / SCR_W) - 1.0f;
        float ay = vp_h * (1.0f / SCR_H), by = 1.0f - (vp_y0 + vp_h * 0.5f) * (2.0f / SCR_H);
        /* depth = 16 + (d - min) * scale, and the GE computes 32767 + 32767 * z / w */
        float zs = g_depth_scale * (1.0f / 32767.0f);
        float zc = (16.0f - g_depth_min * g_depth_scale) * (1.0f / 32767.0f) - 1.0f;
        *o++ = GE_PROJ << 24;
        for (int r = 0; r < 4; r++) {
            const float *m = &g->proj[r * 4];
            float z = g_use_w_depth ? (r == 3 ? -zs : 0.0f) : m[2] * zs;
            *o++ = ge_float(GE_PROJ + 1, m[0] * ax + m[3] * bx);
            *o++ = ge_float(GE_PROJ + 1, m[1] * ay + m[3] * by);
            *o++ = ge_float(GE_PROJ + 1, z + m[3] * zc);
            *o++ = ge_float(GE_PROJ + 1, m[3]);
        }
        if (!st->valid)
            o = ge_mtx_4x3(o, GE_VIEW, 0, k_identity);
        memcpy(st->proj, g->proj, sizeof(st->proj));
        memcpy(st->vp, &d->vp_x0, 4);
        st->valid = 1;
    }

    int cull = d->cull_mode == 3 ? -1 : d->cull_mode;
    if (cull != st->cull) {
        *o++ = (GE_CULL_ON << 24) | (cull >= 0);
        if (cull >= 0) *o++ = (GE_CULL_FACE << 24) | (cull == 2 ? 0u : 1u); /* 0: clockwise ones on the screen are hidden */
        st->cull = cull;
    }

    uint32_t tfmt = (d->tex_param >> 26) & 7u;
    if (tfmt != 0) {
        float iu = 1.0f / (float)(8 << ((d->tex_param >> 20) & 7u));
        float iv = 1.0f / (float)(8 << ((d->tex_param >> 23) & 7u));
        /* mirrored textures are stored twice as large */
        if ((d->tex_param & 0x50000u) == 0x50000u) iu *= 0.5f;
        if ((d->tex_param & 0xA0000u) == 0xA0000u) iv *= 0.5f;
        *o++ = ge_float(GE_TEX_SU, g->uv_scale[0] * iu * 32768.0f);
        *o++ = ge_float(GE_TEX_SV, g->uv_scale[1] * iv * 32768.0f);
        *o++ = ge_float(GE_TEX_OU, g->uv_offset[0] * iu);
        *o++ = ge_float(GE_TEX_OV, g->uv_offset[1] * iv);
    }

    uint32_t alpha5 = (d->poly_attr >> 16) & 0x1Fu;
    uint32_t alpha = alpha5 == 0 ? 255u : (alpha5 << 3) | (alpha5 >> 2);
    if (g->color_mode == GXL_LIT) {
        *o++ = (GE_LIGHTING << 24) | 1u;
        *o++ = GE_MAT_UPDATE << 24;
        *o++ = GE_LIGHT_MODE << 24;
        *o++ = (GE_MAT_EMISSIVE << 24) | g->emissive;
        *o++ = GE_MAT_AMBIENT << 24;
        *o++ = (GE_MAT_DIFFUSE << 24) | g->diffuse;
        *o++ = (GE_MAT_ALPHA << 24) | alpha;
        *o++ = GE_AMBIENT << 24;
        *o++ = (GE_AMBIENT_ALPHA << 24) | 0xFFu;
        for (uint32_t i = 0; i < 4; i++) {
            *o++ = ((GE_LIGHT0 + i) << 24) | (i < g->num_lights);
            if (i >= g->num_lights) continue;
            *o++ = (GE_LIGHT_TYPE + i) << 24; /* directional, diffuse only */
            for (uint32_t c = 0; c < 3; c++)
                *o++ = ge_float(GE_LIGHT_POS + i * 3 + c, g->light_dir[i][c]);
            *o++ = (GE_LIGHT_COL + i * 3) << 24;
            *o++ = ((GE_LIGHT_COL + i * 3 + 1) << 24) | g->light_color[i];
        }
    } else if (g->color_mode == GXL_COLOR && alpha != 255u) {
        /* Vertex colours have one bit of alpha: let them be the ambient material under white light, whose alpha is ours */
        *o++ = (GE_LIGHTING << 24) | 1u;
        *o++ = (GE_MAT_UPDATE << 24) | 1u;
        *o++ = GE_LIGHT_MODE << 24;
        *o++ = GE_MAT_EMISSIVE << 24;
        *o++ = (GE_AMBIENT << 24) | 0xFFFFFFu;
        *o++ = (GE_AMBIENT_ALPHA << 24) | alpha;
        for (uint32_t i = 0; i < 4; i++) *o++ = (GE_LIGHT0 + i) << 24;
    } else {
        *o++ = GE_LIGHTING << 24;
        if (g->color_mode == GXL_UNIFORM) {
            *o++ = (GE_MAT_AMBIENT << 24) | (g->color & 0xFFFFFFu);
            *o++ = (GE_MAT_ALPHA << 24) | alpha;
        }
    }

    const float (*mtx)[16] = &sc->mtxs[g->first_mtx];
    for (uint32_t i = 0; i < g->num_batches; i++) {
        const GxBatch *b = &g->batches[i];
        if (b->num_keys == 1) {
            o = ge_mtx_4x3(o, GE_WORLD, 0, mtx[b->keys[0]]);
            st->world_identity = 0;
        } else {
            if (!st->world_identity) o = ge_mtx_4x3(o, GE_WORLD, 0, k_identity);
            st->world_identity = 1;
            for (uint32_t k = 0; k < b->num_keys; k++)
                o = ge_mtx_4x3(o, GE_BONE, k * 12u, mtx[b->keys[k]]);
        }
        uint32_t addr = (uint32_t)(uintptr_t)b->verts;
        *o++ = (GE_VTYPE << 24) | b->vtype;
        *o++ = (GE_BASE << 24) | ((addr >> 8) & 0xF0000u);
        *o++ = (GE_VADDR << 24) | (addr & 0xFFFFFFu);
        *o++ = (GE_PRIM << 24) | (GU_TRIANGLE_STRIP << 16) | b->count;
    }
    gu_list->current = o;
}

uint32_t g_prof_3d_us = 0;

void ge_3d_render(int dst_x, int dst_y, int dst_w, int dst_h,
                  float view_w, float game_w, float shift_x)
{
    uint32_t t0_3d = sceKernelGetSystemTimeLow();
    const Ds3dScene *sc = psp_gx3d_get_scene();
    if (!sc || !sc->valid || sc->num_draws == 0)
        return;

    g_tex_frame++;

    /* Compute tight depth bounds across the scene so PSP's 16-bit Z-buffer gets full precision!
     * For perspective scenes (or DS GX_BUFFERMODE_W), linear W-buffering eliminates Z-fighting. */
    union { int32_t i; float f; } lo = { sc->min_w }, hi = { sc->max_w };
    float min_w = lo.f, max_w = hi.f;
    int has_w = sc->min_w <= sc->max_w;
    int perspective = has_w && max_w > min_w * 1.05f && min_w > 0.01f;
    float min_nz = 1e30f, max_nz = -1e30f;
    if (has_w && !perspective) { /* w is the same everywhere */
        min_nz = sc->min_z / max_w;
        max_nz = sc->max_z / max_w;
        if (min_nz < -1.05f) min_nz = -1.05f;
        if (max_nz > 1.05f) max_nz = 1.05f;
    }
    /* If perspective (w varies significantly), linear W still beats 16-bit 1/z by 100x! */
    if (has_w && (perspective || (sc->w_buffer && max_w > min_w + 1e-3f))) {
        g_use_w_depth = 1;
        g_depth_min = -1.0f / min_w;
        g_depth_scale = 65480.0f / (1.0f / min_w - 1.0f / max_w);
    } else if (max_nz > min_nz + 1e-5f) {
        g_use_w_depth = 0;
        g_depth_min = min_nz;
        g_depth_scale = 65480.0f / (max_nz - min_nz);
    } else {
        g_use_w_depth = 0;
        g_depth_min = -1.0f;
        g_depth_scale = 32740.0f;
    }

    /* Clear 3D depth buffer with 64-px vertical stripes; keep 2D backdrop untouched! */
    ge_striped_clear(0, 65535, 0, 1);

    /* Optional 3D clear color if alpha > 0 */
    uint32_t cc_alpha = (sc->clear_color >> 16) & 0x1Fu;
    if (cc_alpha > 0) {
        uint8_t a8 = (uint8_t)((cc_alpha << 3) | (cc_alpha >> 2));
        uint32_t col = ds_col555_to_abgr((uint16_t)(sc->clear_color & 0x7FFFu), a8);
        if (cc_alpha < 31) {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        } else {
            sceGuDisable(GU_BLEND);
        }
        sceGuDisable(GU_DEPTH_TEST);
        ge_draw_rect(dst_x, dst_y, dst_x + dst_w, dst_y + dst_h, col);
        sceGuDisable(GU_BLEND);
    }

    sceGuEnable(GU_DEPTH_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0x08, 0xFF);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);

    /* Widescreen 3D stretch: DS squeezes game_w into 256 px; map back onto view_w inside dst rect */
    float scale_x = (float)dst_w / view_w;
    float scale_y = (float)dst_h / 192.0f;
    float base_3d_w = game_w * scale_x;
    float base_3d_x = (float)dst_x + ((view_w - game_w) * 0.5f) * scale_x;
    if (shift_x == 0.0f && fabsf(game_w - view_w) < 0.5f) {
        base_3d_x = (float)dst_x;
        base_3d_w = (float)dst_w;
    }

    int tex_enabled_global = (sc->disp3dcnt & 1u) != 0;

    /* Batch consecutive draws with identical texture/state into ONE sceGuDrawArray! */
    #define BATCH_MAX_I  65535 /* the GE's limit for one draw */
    #define DRAW_MAX_V   4096
    #define CLIP_EXTRA_V 2048  /* room for the vertices made by near-plane clipping */
    uint32_t loaded_vp = 0;
    int vp_loaded = 0;
    TriSink k;
    k.nv = 0;
    k.ni = 0;
    k.max_v = (int)sc->num_verts + CLIP_EXTRA_V;
    k.max_i = (int)sc->num_verts * 3 + CLIP_EXTRA_V * 2;
    /* 8 more: an odd draw writes one too many, and whole cache lines are claimed */
    k.out = (GeVtx3DScreen *)ge_alloc_verts((unsigned int)(k.max_v + 8) * sizeof(GeVtx3DScreen));
    k.idx = (uint16_t *)ge_alloc_verts((unsigned int)k.max_i * 2u);
    if (!k.out || !k.idx) {
        if (k.out) ge_commit_verts(k.out, 0);
        return;
    }
    char *new_line = (char *)(((uintptr_t)k.out + 63u) & ~(uintptr_t)63u);

    static uint16_t xlu_list[DS3D_MAX_DRAWS]; /* found in the first pass, so the second need not read every draw */
    uint32_t num_xlu = 0;
    ListState ls;
    ls.valid = 0;
    ls.world_identity = 0;
    ls.cull = -1;

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0) {
            sceGuDisable(GU_BLEND);
            sceGuDepthMask(GU_FALSE);
        } else {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        }

        uint32_t cur_tex_param = 0xFFFFFFFFu;
        uint32_t cur_pltt_base = 0xFFFFFFFFu;
        uint32_t cur_state_key = 0xFFFFFFFFu;
        int cur_textured = -1;
        int batch_start = k.ni;

        uint32_t num = pass ? num_xlu : sc->num_draws;
        for (uint32_t di = 0; di < num; di++) {
            const Ds3dDraw *d = &sc->draws[pass ? xlu_list[di] : di];
            if (pass == 0) {
                if (d->list < 0 && (d->num_verts < 3 || d->invisible || d->cull_mode == 0)) continue;
                if (d->is_translucent) {
                    xlu_list[num_xlu++] = (uint16_t)di;
                    continue;
                }
            }

            uint32_t tfmt = tex_enabled_global ? ((d->tex_param >> 26) & 7u) : 0u;
            uint32_t pmode = (d->poly_attr >> 4) & 3u;
            uint32_t state_key = ((uint32_t)d->depth_equal) | ((uint32_t)d->xlu_depth_write << 1) |
                                 (pmode << 2) | ((tfmt != 0) ? 16u : 0u);
            int need_flush = d->list >= 0 || (state_key != cur_state_key) ||
                             (tfmt != 0 && (d->tex_param != cur_tex_param || d->pltt_base != cur_pltt_base)) ||
                             (k.ni - batch_start + DRAW_MAX_V * 6 > BATCH_MAX_I);

            if (need_flush && k.ni > batch_start) {
                if (ls.cull >= 0) {
                    sceGuDisable(GU_CULL_FACE); /* done here already */
                    ls.cull = -1;
                }
                sceGuDrawArray(GU_TRIANGLES,
                               GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                               k.ni - batch_start, &k.idx[batch_start], k.out);
                batch_start = k.ni;
            }

            if (state_key != cur_state_key || (tfmt != 0 && (d->tex_param != cur_tex_param || d->pltt_base != cur_pltt_base))) {
                if (pass == 1)
                    sceGuDepthMask(d->xlu_depth_write ? GU_FALSE : GU_TRUE);
                sceGuDepthFunc(d->depth_equal ? GU_EQUAL : GU_LEQUAL);

                if (tfmt != 0) {
                    if (cur_textured != 1 || d->tex_param != cur_tex_param || d->pltt_base != cur_pltt_base) {
                        TexCacheEntry *tex = get_ds_texture(d->tex_param, d->pltt_base);
                        if (tex) {
                            sceGuEnable(GU_TEXTURE_2D);
                            sceGuTexMode(tex->psp_fmt, 0, 0, tex->swizzled ? GU_TRUE : GU_FALSE);
                            sceGuTexImage(0, tex->width, tex->height, tex->tbw, tex->tex_data);
                            if (tex->clut_entries > 0) {
                                sceGuClutMode(tex->clut_fmt, 0, (tex->clut_entries == 16) ? 0x0F : 0xFF, 0);
                                sceGuClutLoad(tex->clut_entries / 8, tex->clut);
                            }
                            int rep_s = (d->tex_param & (1u << 16)) != 0;
                            int rep_t = (d->tex_param & (1u << 17)) != 0;
                            sceGuTexWrap(rep_s ? GU_REPEAT : GU_CLAMP, rep_t ? GU_REPEAT : GU_CLAMP);
                            sceGuTexFunc((pmode == 1) ? GU_TFX_DECAL : GU_TFX_MODULATE, GU_TCC_RGBA);
                            cur_textured = 1;
                            cur_tex_param = d->tex_param;
                            cur_pltt_base = d->pltt_base;
                        } else {
                            sceGuDisable(GU_TEXTURE_2D);
                            cur_textured = 0;
                        }
                    }
                } else if (cur_textured != 0) {
                    sceGuDisable(GU_TEXTURE_2D);
                    cur_textured = 0;
                }
                cur_state_key = state_key;
            }

            float vp_x0 = base_3d_x + ((float)d->vp_x0 * (1.0f / 256.0f)) * base_3d_w;
            float vp_w  = ((float)(d->vp_x1 - d->vp_x0 + 1) * (1.0f / 256.0f)) * base_3d_w;
            float vp_y0 = (float)dst_y + ((float)(191 - d->vp_y1) * scale_y);
            float vp_h  = (float)(d->vp_y1 - d->vp_y0 + 1) * scale_y;

            if (d->list >= 0) {
                draw_list(sc, d, &ls, vp_x0, vp_y0, vp_w, vp_h);
                continue;
            }

            int n = (int)d->num_verts;
            if (n > DRAW_MAX_V) n = DRAW_MAX_V;
            if (k.nv + n > k.max_v) break;
            int prev_ni = k.ni;

            uint32_t vp_key;
            memcpy(&vp_key, &d->vp_x0, 4);
            if (!vp_loaded || vp_key != loaded_vp) {
                load_projection(vp_x0, vp_y0, vp_w, vp_h);
                loaded_vp = vp_key;
                vp_loaded = 1;
            }
            k.src = &sc->verts[d->first_vert];
            k.vp_x0 = vp_x0; k.vp_y0 = vp_y0; k.vp_w = vp_w; k.vp_h = vp_h;
            k.cull_mode = d->cull_mode;
            uint32_t alpha5 = (d->poly_attr >> 16) & 0x1Fu;
            k.alpha = (alpha5 == 0) ? 0xFF000000u : (((alpha5 << 3) | (alpha5 >> 2)) << 24);
            k.base = k.nv;
            k.nv += n;
            new_line = project_draw(k.src, n, k.alpha, &k.out[k.base], new_line);

            if (d->prim_type == 0) {
                for (int i = 0; i + 2 < n; i += 3)
                    emit_tri(&k, i, i + 1, i + 2);
            } else if (d->prim_type == 1) {
                for (int i = 0; i + 3 < n; i += 4) {
                    emit_tri(&k, i, i + 1, i + 2);
                    emit_tri(&k, i, i + 2, i + 3);
                }
            } else if (d->prim_type == 2) {
                for (int i = 0; i + 2 < n; i++)
                    emit_tri(&k, i + (i & 1), i + 1 - (i & 1), i + 2);
            } else {
                for (int i = 0; i + 3 < n; i += 2) {
                    emit_tri(&k, i, i + 1, i + 3);
                    emit_tri(&k, i, i + 3, i + 2);
                }
            }
            if (k.nv != k.base + n) { /* clipping added vertices: do not claim the lines they are in */
                char *used = (char *)(((uintptr_t)&k.out[k.nv] + 63u) & ~(uintptr_t)63u);
                if (new_line < used) new_line = used;
            }

            /* Widescreen fix for full-DS-screen untextured translucent flashes (e.g. TitleCloud lightning):
             * expand 4:3 edge-to-edge screen overlays to span the full 16:9 PSP viewport cleanly! */
            if (pass == 1 && tfmt == 0 && k.ni - prev_ni == 6) {
                float xmin = 1e9f, xmax = -1e9f, ymin = 1e9f, ymax = -1e9f;
                for (int i = prev_ni; i < k.ni; i++) {
                    const GeVtx3DScreen *o = &k.out[k.idx[i]];
                    if (o->x < xmin) xmin = o->x;
                    if (o->x > xmax) xmax = o->x;
                    if (o->y < ymin) ymin = o->y;
                    if (o->y > ymax) ymax = o->y;
                }
                if (xmin <= (float)dst_x + (float)dst_w * 0.22f &&
                    xmax >= (float)dst_x + (float)dst_w * 0.78f &&
                    ymin <= (float)dst_y + 12.0f &&
                    ymax >= (float)(dst_y + dst_h) - 12.0f) {
                    float midx = (xmin + xmax) * 0.5f;
                    for (int i = prev_ni; i < k.ni; i++) { /* shared vertices: moving one twice changes nothing */
                        GeVtx3DScreen *o = &k.out[k.idx[i]];
                        o->x = (o->x < midx) ? (float)dst_x : (float)(dst_x + dst_w);
                    }
                }
            }
        }

        if (k.ni > batch_start) {
            if (ls.cull >= 0) {
                sceGuDisable(GU_CULL_FACE);
                ls.cull = -1;
            }
            sceGuDrawArray(GU_TRIANGLES,
                           GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                           k.ni - batch_start, &k.idx[batch_start], k.out);
        }
    }

    sceGuDisable(GU_LIGHTING);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_FALSE);
    sceGuDepthFunc(GU_LEQUAL);
    ge_commit_verts(k.idx, (unsigned int)k.ni * 2u);
    g_prof_3d_us += sceKernelGetSystemTimeLow() - t0_3d;
}

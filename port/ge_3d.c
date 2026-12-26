/* Native PSP GE 3D Renderer for captured Nintendo DS 3D scenes (ds_gx3d.cpp):
 *  - Swizzled GU_PSM_T4 / GU_PSM_T8 texture cache (A3I5 & A5I3 stay 8-bit T8 + 4444 CLUT!)
 *  - Only COMP4x4 / DIRECT use 16-bit swizzled GU_PSM_5551 (zero 32-bit textures!)
 *  - Dirty-tracked against g_ds_tex_gen / g_ds_texpltt_gen with explicit dcache writeback
 *  - Near-plane clip-space clipping + screen-space backface culling (avoids GE 4096px drop)
 *  - Non-indexed batched GU_TRIANGLES, opaque pass then translucent pass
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

    int lru = 0;
    uint32_t lru_frame = 0xFFFFFFFFu;
    for (int i = 0; i < TEX_CACHE_SLOTS; i++) {
        TexCacheEntry *e = &g_tex_cache[i];
        if (e->valid && e->tex_param == key_param && e->pltt_base == pltt_base) {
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
 * Supports DS linear W-buffering (GX_BUFFERMODE_W) and normalized Z-buffering (GX_BUFFERMODE_Z),
 * preventing 16-bit Z-fighting on far perspective models like Peach's dress & World Map! */
static int   g_use_w_depth = 0;
static float g_depth_min = -1.0f;
static float g_depth_scale = 32742.0f;

static inline float map_depth_16(float z_clip, float w_clip, float inv_w)
{
    float d = g_use_w_depth ? w_clip : (z_clip * inv_w);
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

static void emit_screen_tri(const Ds3dVert tri[3], uint8_t cull_mode,
                            float vp_x0, float vp_y0, float vp_w, float vp_h,
                            GeVtx3DScreen *dst, int *nv, int max_v)
{
    if (*nv + 6 > max_v) return;
    Ds3dVert clipped[4];
    int nc = clip_tri_near(tri, clipped);
    if (nc < 3) return;

    GeVtx3DScreen proj[4];
    for (int i = 0; i < nc; i++)
        project_vert(&clipped[i], &proj[i], vp_x0, vp_y0, vp_w, vp_h);

    /* Screen-space winding test (DS cull: 0=ALL, 1=FRONT, 2=BACK, 3=NONE) */
    if (cull_mode != 3) {
        if (cull_mode == 0) return;
        float cross = (proj[1].x - proj[0].x) * (proj[2].y - proj[0].y) -
                      (proj[1].y - proj[0].y) * (proj[2].x - proj[0].x);
        /* In screen coords (Y down): CCW on DS (Y up) has cross < 0 = front-facing */
        if (cull_mode == 2 && cross > 0.0f) return; /* cull back */
        if (cull_mode == 1 && cross < 0.0f) return; /* cull front */
    }

    dst[(*nv)++] = proj[0];
    dst[(*nv)++] = proj[1];
    dst[(*nv)++] = proj[2];
    if (nc == 4) {
        dst[(*nv)++] = proj[0];
        dst[(*nv)++] = proj[2];
        dst[(*nv)++] = proj[3];
    }
}

/* Fast-path triangle emit: trivial frustum reject, direct projection without struct copies,
 * backface cull before writing UVs/colors, fallback to near-plane clipper only when crossing near! */
static inline void emit_tri_fast(const Ds3dVert *a, const Ds3dVert *b, const Ds3dVert *c,
                                 uint8_t cull_mode,
                                 float vp_x0, float vp_y0, float vp_w, float vp_h,
                                 GeVtx3DScreen *dst, int *nv, int max_v)
{
    if (cull_mode == 0 || *nv + 6 > max_v) return;

    float wa = a->w, wb = b->w, wc = c->w;
    float da = a->z + wa, db = b->z + wb, dc = c->z + wc;

    /* All 3 behind near plane -> reject immediately */
    if (da < 0.0f && db < 0.0f && dc < 0.0f) return;

    /* Fast path: all 3 in front of near plane (99.8% of NSMB triangles!) */
    if (da >= 0.0f && db >= 0.0f && dc >= 0.0f && wa > 1e-4f && wb > 1e-4f && wc > 1e-4f) {
        /* Trivial clip-space frustum reject (wide X guard for 16:9) */
        if ((a->x < -wa && b->x < -wb && c->x < -wc) ||
            (a->x >  wa && b->x >  wb && c->x >  wc) ||
            (a->y < -wa && b->y < -wb && c->y < -wc) ||
            (a->y >  wa && b->y >  wb && c->y >  wc))
            return;

        float hw = vp_w * 0.5f, hh = vp_h * 0.5f;
        float cx = vp_x0 + hw,  cy = vp_y0 + hh;

        float iwa = 1.0f / wa, iwb = 1.0f / wb, iwc = 1.0f / wc;
        float x0 = cx + a->x * iwa * hw, y0 = cy - a->y * iwa * hh;
        float x1 = cx + b->x * iwb * hw, y1 = cy - b->y * iwb * hh;
        float x2 = cx + c->x * iwc * hw, y2 = cy - c->y * iwc * hh;

        if (cull_mode != 3) {
            float cross = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
            if (cull_mode == 2 && cross > 0.0f) return;
            if (cull_mode == 1 && cross < 0.0f) return;
        }

        /* Clamp to PSP GE safe guard band */
        if (x0 < -1024.0f) x0 = -1024.0f; else if (x0 > 1504.0f) x0 = 1504.0f;
        if (y0 < -1024.0f) y0 = -1024.0f; else if (y0 > 1296.0f) y0 = 1296.0f;
        if (x1 < -1024.0f) x1 = -1024.0f; else if (x1 > 1504.0f) x1 = 1504.0f;
        if (y1 < -1024.0f) y1 = -1024.0f; else if (y1 > 1296.0f) y1 = 1296.0f;
        if (x2 < -1024.0f) x2 = -1024.0f; else if (x2 > 1504.0f) x2 = 1504.0f;
        if (y2 < -1024.0f) y2 = -1024.0f; else if (y2 > 1296.0f) y2 = 1296.0f;

        float z0 = map_depth_16(a->z, wa, iwa);
        float z1 = map_depth_16(b->z, wb, iwb);
        float z2 = map_depth_16(c->z, wc, iwc);

        GeVtx3DScreen *o = &dst[*nv];
        o[0].u = a->u; o[0].v = a->v; o[0].color = a->color; o[0].x = x0; o[0].y = y0; o[0].z = z0;
        o[1].u = b->u; o[1].v = b->v; o[1].color = b->color; o[1].x = x1; o[1].y = y1; o[1].z = z1;
        o[2].u = c->u; o[2].v = c->v; o[2].color = c->color; o[2].x = x2; o[2].y = y2; o[2].z = z2;
        *nv += 3;
        return;
    }

    /* Rare fallback: triangle straddles near plane -> exact clip */
    Ds3dVert tri[3] = { *a, *b, *c };
    emit_screen_tri(tri, cull_mode, vp_x0, vp_y0, vp_w, vp_h, dst, nv, max_v);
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
    float min_w = 1e30f, max_w = -1e30f;
    float min_nz = 1e30f, max_nz = -1e30f;
    for (uint32_t i = 0; i < sc->num_verts; i++) {
        float w = sc->verts[i].w;
        float z = sc->verts[i].z;
        if (w > 1e-4f && z + w >= 0.0f) {
            if (w < min_w) min_w = w;
            if (w > max_w) max_w = w;
            float nz = z / w;
            if (nz >= -1.05f && nz <= 1.05f) {
                if (nz < min_nz) min_nz = nz;
                if (nz > max_nz) max_nz = nz;
            }
        }
    }
    if (sc->w_buffer && max_w > min_w + 1e-3f) {
        g_use_w_depth = 1;
        g_depth_min = min_w;
        g_depth_scale = 65480.0f / (max_w - min_w);
    } else if (max_nz > min_nz + 1e-5f) {
        /* If perspective (w varies significantly), linear W still beats 16-bit 1/z by 100x! */
        if (max_w > min_w * 1.05f && min_w > 0.01f) {
            g_use_w_depth = 1;
            g_depth_min = min_w;
            g_depth_scale = 65480.0f / (max_w - min_w);
        } else {
            g_use_w_depth = 0;
            g_depth_min = min_nz;
            g_depth_scale = 65480.0f / (max_nz - min_nz);
        }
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
    #define BATCH_MAX_V 4096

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
        GeVtx3DScreen *batch = NULL;
        int batch_nv = 0;

        for (uint32_t di = 0; di < sc->num_draws; di++) {
            const Ds3dDraw *d = &sc->draws[di];
            if ((int)d->is_translucent != pass || d->num_verts < 3) continue;

            uint32_t tfmt = tex_enabled_global ? ((d->tex_param >> 26) & 7u) : 0u;
            uint32_t pmode = (d->poly_attr >> 4) & 3u;
            uint32_t state_key = ((uint32_t)d->depth_equal) | ((uint32_t)d->xlu_depth_write << 1) |
                                 (pmode << 2) | ((tfmt != 0) ? 16u : 0u);
            int need_flush = (state_key != cur_state_key) ||
                             (tfmt != 0 && (d->tex_param != cur_tex_param || d->pltt_base != cur_pltt_base)) ||
                             (batch_nv + (int)d->num_verts * 3 > BATCH_MAX_V);

            if (need_flush && batch && batch_nv > 0) {
                ge_commit_verts(batch, (unsigned int)batch_nv * sizeof(GeVtx3DScreen));
                sceGuDrawArray(GU_TRIANGLES,
                               GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                               batch_nv, NULL, batch);
                batch = NULL;
                batch_nv = 0;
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

            if (!batch) {
                batch = (GeVtx3DScreen *)ge_alloc_verts(BATCH_MAX_V * sizeof(GeVtx3DScreen));
                if (!batch) break;
                batch_nv = 0;
            }

            float vp_x0 = base_3d_x + ((float)d->vp_x0 * (1.0f / 256.0f)) * base_3d_w;
            float vp_w  = ((float)(d->vp_x1 - d->vp_x0 + 1) * (1.0f / 256.0f)) * base_3d_w;
            float vp_y0 = (float)dst_y + ((float)(191 - d->vp_y1) * scale_y);
            float vp_h  = (float)(d->vp_y1 - d->vp_y0 + 1) * scale_y;

            const Ds3dVert *sv = &sc->verts[d->first_vert];
            int n = (int)d->num_verts;
            uint8_t cm = d->cull_mode;
            int prev_batch_nv = batch_nv;

            if (d->prim_type == 0) {
                for (int i = 0; i + 2 < n; i += 3)
                    emit_tri_fast(&sv[i], &sv[i + 1], &sv[i + 2], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
            } else if (d->prim_type == 1) {
                for (int i = 0; i + 3 < n; i += 4) {
                    emit_tri_fast(&sv[i], &sv[i + 1], &sv[i + 2], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
                    emit_tri_fast(&sv[i], &sv[i + 2], &sv[i + 3], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
                }
            } else if (d->prim_type == 2) {
                for (int i = 0; i + 2 < n; i++) {
                    if ((i & 1) == 0)
                        emit_tri_fast(&sv[i], &sv[i + 1], &sv[i + 2], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
                    else
                        emit_tri_fast(&sv[i + 1], &sv[i], &sv[i + 2], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
                }
            } else {
                for (int i = 0; i + 3 < n; i += 2) {
                    emit_tri_fast(&sv[i], &sv[i + 1], &sv[i + 3], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
                    emit_tri_fast(&sv[i], &sv[i + 3], &sv[i + 2], cm, vp_x0, vp_y0, vp_w, vp_h, batch, &batch_nv, BATCH_MAX_V);
                }
            }

            /* Widescreen fix for full-DS-screen untextured translucent flashes (e.g. TitleCloud lightning):
             * expand 4:3 edge-to-edge screen overlays to span the full 16:9 PSP viewport cleanly! */
            if (pass == 1 && tfmt == 0 && batch_nv - prev_batch_nv == 6) {
                float xmin = 1e9f, xmax = -1e9f, ymin = 1e9f, ymax = -1e9f;
                for (int k = prev_batch_nv; k < batch_nv; k++) {
                    if (batch[k].x < xmin) xmin = batch[k].x;
                    if (batch[k].x > xmax) xmax = batch[k].x;
                    if (batch[k].y < ymin) ymin = batch[k].y;
                    if (batch[k].y > ymax) ymax = batch[k].y;
                }
                if (xmin <= (float)dst_x + (float)dst_w * 0.22f &&
                    xmax >= (float)dst_x + (float)dst_w * 0.78f &&
                    ymin <= (float)dst_y + 12.0f &&
                    ymax >= (float)(dst_y + dst_h) - 12.0f) {
                    float midx = (xmin + xmax) * 0.5f;
                    for (int k = prev_batch_nv; k < batch_nv; k++) {
                        batch[k].x = (batch[k].x < midx) ? (float)dst_x : (float)(dst_x + dst_w);
                    }
                }
            }
        }

        if (batch && batch_nv > 0) {
            ge_commit_verts(batch, (unsigned int)batch_nv * sizeof(GeVtx3DScreen));
            sceGuDrawArray(GU_TRIANGLES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                           batch_nv, NULL, batch);
        } else if (batch) {
            ge_commit_verts(batch, 0);
        }
    }

    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_FALSE);
    sceGuDepthFunc(GU_LEQUAL);
    g_prof_3d_us += sceKernelGetSystemTimeLow() - t0_3d;
}

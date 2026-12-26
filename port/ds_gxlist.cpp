/* Converts DS display lists into GE vertices: one or a few long triangle strips per list with s16 positions,
 * u16 texture coordinates and s8 normals or 16-bit colours. Models never change after loading, so a list is
 * converted when it is first sent and kept. Parts that hang on different matrices of the DS stack become bone
 * weights. No PSP or DS headers here, so that the converter can also be tested on a PC. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ds_gxlist.h"
#ifdef __PSP__
#include <malloc.h>
#include <pspkernel.h>
#endif

#define MAX_VERTS   4096
#define MAX_PRIMS   2048
#define MAX_STRIP   (MAX_VERTS * 4)
#define TABLE_SIZE  512u /* power of two */
#define POOL_BYTES  (2u * 1024u * 1024u)

/* GE vertex type bits */
#define VT_UV16      (2u << 0)
#define VT_COL5551   (5u << 2)
#define VT_NRM8      (1u << 5)
#define VT_POS16     (2u << 7)
#define VT_WEIGHT8   (1u << 9)
#define VT_WEIGHTS(n) (((n) - 1u) << 14)

GxlStats g_gxl_stats;

struct Vtx {
    int16_t  pos[3];
    int16_t  uv[2];
    uint16_t key;
    uint32_t color; /* parameter of COLOR or NORMAL */
};
struct Prim {
    uint16_t first, count;
    uint32_t keys; /* bit set */
    uint8_t  type, done;
};

static Vtx      g_v[MAX_VERTS];
static Prim     g_p[MAX_PRIMS];
static uint16_t g_strip[MAX_STRIP];

static GxList   g_table[TABLE_SIZE];
/* Two pools: frames that are still being drawn use the old one while the new one fills. */
static uint8_t* g_pool[2];
static int      g_pool_idx = 0;
static uint32_t g_pool_used = 0;

static void* pool_alloc(uint32_t bytes)
{
    bytes = (bytes + 63u) & ~63u;
    if (g_pool_used + bytes > POOL_BYTES)
        return NULL;
    void* p = g_pool[g_pool_idx] + g_pool_used;
    g_pool_used += bytes;
    return p;
}

extern "C" void gxl_reset(void)
{
    memset(g_table, 0, sizeof(g_table));
    g_pool_idx ^= 1;
    g_pool_used = 0;
    if (!g_pool[0]) {
#ifdef __PSP__
        g_pool[0] = (uint8_t*)memalign(64, POOL_BYTES * 2u);
#else
        g_pool[0] = (uint8_t*)malloc(POOL_BYTES * 2u);
#endif
        g_pool[1] = g_pool[0] ? g_pool[0] + POOL_BYTES : NULL;
    }
}

/* Parameter words of the commands that a model's list may contain; 0xFF: not for us. */
static int param_words(uint32_t cmd)
{
    switch (cmd) {
    case 0x00: case 0x41: return 0;
    case 0x14: case 0x20: case 0x21: case 0x22: case 0x24: case 0x25: case 0x26: case 0x27: case 0x28: case 0x40: return 1;
    case 0x23: return 2;
    case 0x1B: return 3;
    default: return 0xFF;
    }
}

struct Parse {
    int num_verts, num_prims, num_keys;
};

/* Reads the commands into g_v and g_p. Returns 0 if there is anything that the GE path does not cover. */
static int parse(GxList* l, GxKey* keys, Parse* out)
{
    const uint32_t* p = l->words;
    const uint32_t* end = p + l->count;
    int nv = 0, np = 0, nk = 0;
    int16_t pos[3] = { 0, 0, 0 }, uv[2] = { 0, 0 };
    uint32_t known = 0, color = 0;
    int color_from = 0, mode = -1, uv_set = 0, uv_mode = -1;
    int stack = -1, key = -1, open = 0;
    float scale[3] = { 1.0f, 1.0f, 1.0f };
    uint32_t cmds = l->prefix;

    l->uses_matrices = 0;
    for (;;) {
        if (cmds == 0) {
            if (p >= end) break;
            cmds = *p++;
            continue;
        }
        uint32_t c = cmds & 0xFFu;
        cmds >>= 8;
        int n = param_words(c);
        if (n == 0xFF || p + n > end)
            return 0;
        int is_vtx = 0;
        switch (c) {
        case 0x14:
            stack = (int)(p[0] & 31u);
            scale[0] = scale[1] = scale[2] = 1.0f;
            key = -1;
            l->uses_matrices = 1;
            break;
        case 0x1B:
            for (int i = 0; i < 3; i++) scale[i] *= (float)(int32_t)p[i] * (1.0f / 4096.0f);
            key = -1;
            l->uses_matrices = 1;
            break;
        case 0x20: color = p[0]; color_from = GXL_COLOR; break;
        case 0x21: color = p[0]; color_from = GXL_LIT; break;
        case 0x22:
            uv[0] = (int16_t)p[0];
            uv[1] = (int16_t)(p[0] >> 16);
            uv_set = 1;
            break;
        case 0x23:
            pos[0] = (int16_t)p[0]; pos[1] = (int16_t)(p[0] >> 16); pos[2] = (int16_t)p[1];
            known = 7; is_vtx = 1;
            break;
        case 0x24:
            for (int i = 0; i < 3; i++) pos[i] = (int16_t)(((p[0] >> (i * 10)) & 0x3FFu) << 6);
            known = 7; is_vtx = 1;
            break;
        case 0x25: pos[0] = (int16_t)p[0]; pos[1] = (int16_t)(p[0] >> 16); known |= 3; is_vtx = 1; break;
        case 0x26: pos[0] = (int16_t)p[0]; pos[2] = (int16_t)(p[0] >> 16); known |= 5; is_vtx = 1; break;
        case 0x27: pos[1] = (int16_t)p[0]; pos[2] = (int16_t)(p[0] >> 16); known |= 6; is_vtx = 1; break;
        case 0x28:
            for (int i = 0; i < 3; i++) pos[i] = (int16_t)(pos[i] + ((int32_t)(p[0] << (22 - i * 10)) >> 22));
            is_vtx = 1;
            break;
        case 0x40:
            if (np >= MAX_PRIMS) return 0;
            g_p[np].first = (uint16_t)nv;
            g_p[np].count = 0;
            g_p[np].keys = 0;
            g_p[np].done = 0;
            g_p[np].type = (uint8_t)(p[0] & 3u);
            l->end_prim = p[0];
            np++;
            open = 1;
            break;
        case 0x41: open = 0; break;
        }
        p += n;
        if (!is_vtx)
            continue;
        if (!open || known != 7 || nv >= MAX_VERTS)
            return 0;
        if (mode < 0) mode = color_from;
        if (uv_mode < 0) uv_mode = uv_set;
        if (mode != color_from || uv_mode != uv_set) /* part of the list uses what was set before it */
            return 0;
        if (key < 0) {
            for (key = 0; key < nk; key++)
                if (keys[key].stack == stack && memcmp(keys[key].scale, scale, sizeof(scale)) == 0) break;
            if (key == nk) {
                if (nk >= GXL_MAX_KEYS) return 0;
                keys[nk].stack = stack;
                memcpy(keys[nk].scale, scale, sizeof(scale));
                nk++;
            }
        }
        Vtx* v = &g_v[nv++];
        memcpy(v->pos, pos, sizeof(pos));
        memcpy(v->uv, uv, sizeof(uv));
        v->key = (uint16_t)key;
        v->color = color;
        g_p[np - 1].count++;
        g_p[np - 1].keys |= 1u << key;
    }
    if (nv < 3)
        return 0;

    l->color_mode = (uint8_t)mode;
    l->has_uv = (uint8_t)uv_mode;
    memcpy(l->end_pos, pos, sizeof(pos));
    memcpy(l->end_uv, uv, sizeof(uv));
    l->end_stack = stack;
    memcpy(l->end_scale, scale, sizeof(scale));
    l->end_color = color;
    out->num_verts = nv;
    out->num_prims = np;
    out->num_keys = nk;
    return 1;
}

static int same_vertex(int a, int b)
{
    return memcmp(&g_v[a], &g_v[b], sizeof(Vtx)) == 0;
}

/* Adds a strip to g_strip. Its first triangle must start at an even place, or the winding turns round. */
static int join_strip(int n, const uint16_t* s, int count)
{
    if (n + count + 3 > MAX_STRIP)
        return -1;
    int from = 0;
    if (n > 0) {
        if (n >= 2 && (n & 1) == 0 && same_vertex(g_strip[n - 2], s[0]) && same_vertex(g_strip[n - 1], s[1])) {
            from = 2; /* goes on where the last one ended */
        } else {
            g_strip[n] = g_strip[n - 1];
            n++;
            g_strip[n++] = s[0];
            if (n & 1) g_strip[n++] = s[0];
        }
    }
    for (int i = from; i < count; i++) g_strip[n++] = s[i];
    return n;
}

static int join_prim(int n, const Prim* p)
{
    uint16_t s[4];
    int f = p->first, c = p->count;
    if (p->type == 0) {
        for (int i = 0; i + 2 < c && n >= 0; i += 3) {
            for (int k = 0; k < 3; k++) s[k] = (uint16_t)(f + i + k);
            n = join_strip(n, s, 3);
        }
    } else if (p->type == 1) {
        for (int i = 0; i + 3 < c && n >= 0; i += 4) {
            s[0] = (uint16_t)(f + i + 1); s[1] = (uint16_t)(f + i + 2); s[2] = (uint16_t)(f + i); s[3] = (uint16_t)(f + i + 3);
            n = join_strip(n, s, 4);
        }
    } else {
        /* A quad strip has the vertex order of a triangle strip */
        if (p->type == 3) c &= ~1;
        if (c < (p->type == 3 ? 4 : 3))
            return n;
        static uint16_t all[MAX_VERTS];
        for (int i = 0; i < c; i++) all[i] = (uint16_t)(f + i);
        n = join_strip(n, all, c);
    }
    return n;
}

static int count_bits(uint32_t v)
{
    int n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

/* Cuts primitives that hang on more matrices than the GE can blend. The pieces of a strip share two vertices and
 * start at even places. Returns the new number of primitives, or -1. */
static int split_strips(int np)
{
    for (int i = 0; i < np; i++) {
        Prim* p = &g_p[i];
        if (count_bits(p->keys) <= GXL_BATCH_KEYS) continue;
        if (np >= MAX_PRIMS) return -1;
        uint32_t set = 0;
        int n = 0;
        while (n < p->count && count_bits(set | (1u << g_v[p->first + n].key)) <= GXL_BATCH_KEYS)
            set |= 1u << g_v[p->first + n++].key;
        int shared = p->type < 2 ? 0 : 2;
        n -= n % (p->type == 0 ? 3 : p->type == 1 ? 4 : 2);
        Prim* rest = &g_p[np++]; /* checked later in this loop */
        *rest = *p;
        rest->first = (uint16_t)(p->first + n - shared);
        rest->count = (uint16_t)(p->count - n + shared);
        p->count = (uint16_t)n;
        for (Prim* q = p; q; q = (q == p) ? rest : NULL) {
            q->keys = 0;
            for (int k = 0; k < q->count; k++) q->keys |= 1u << g_v[q->first + k].key;
        }
    }
    return np;
}

static int write_batch(const GxList* l, GxBatch* b, uint32_t keys, int n)
{
    int nk = 0;
    uint8_t slot[GXL_MAX_KEYS];
    for (int k = 0; k < GXL_MAX_KEYS; k++) {
        if (!(keys & (1u << k))) continue;
        slot[k] = (uint8_t)nk;
        b->keys[nk++] = (uint8_t)k;
    }
    uint32_t weights = nk > 1 ? (uint32_t)nk : 0u;
    uint32_t size = ((weights + 1u) & ~1u) + 4u;
    uint32_t vtype = VT_UV16 | VT_POS16;
    if (weights) vtype |= VT_WEIGHT8 | VT_WEIGHTS(weights);
    if (l->color_mode == GXL_COLOR) { vtype |= VT_COL5551; size += 2u; }
    if (l->color_mode == GXL_LIT) { vtype |= VT_NRM8; size += 4u; }
    size += 6u;

    uint8_t* o = (uint8_t*)pool_alloc((uint32_t)n * size);
    if (!o) return -1;
    b->verts = o;
    b->vtype = vtype;
    b->count = (uint16_t)n;
    b->num_keys = (uint8_t)nk;
    for (int i = 0; i < n; i++) {
        const Vtx* v = &g_v[g_strip[i]];
        if (weights) {
            memset(o, 0, (weights + 1u) & ~1u);
            o[slot[v->key]] = 128; /* 1.0 */
            o += (weights + 1u) & ~1u;
        }
        uint16_t* h = (uint16_t*)o;
        *h++ = (uint16_t)(v->uv[0] - l->uv_min[0]);
        *h++ = (uint16_t)(v->uv[1] - l->uv_min[1]);
        if (l->color_mode == GXL_COLOR) {
            *h++ = (uint16_t)(v->color | 0x8000u);
        } else if (l->color_mode == GXL_LIT) {
            int8_t* c = (int8_t*)h;
            for (int k = 0; k < 3; k++) c[k] = (int8_t)((int32_t)(v->color << (22 - k * 10)) >> 24);
            c[3] = 0;
            h += 2;
        }
        for (int k = 0; k < 3; k++) *h++ = (uint16_t)v->pos[k];
        o = (uint8_t*)h;
    }
#ifdef __PSP__
    sceKernelDcacheWritebackRange(b->verts, ((uint32_t)n * size + 63u) & ~63u);
#endif
    return 0;
}

/* 1: converted, 0: unsupported, -1: the pool is full */
static int convert(GxList* l)
{
    static GxKey keys[GXL_MAX_KEYS];
    static GxBatch batches[GXL_MAX_BATCHES];
    Parse r;
    if (!parse(l, keys, &r))
        return 0;

    int16_t lo[GXL_MAX_KEYS][3], hi[GXL_MAX_KEYS][3];
    for (int k = 0; k < r.num_keys; k++)
        for (int i = 0; i < 3; i++) { lo[k][i] = 32767; hi[k][i] = -32768; }
    l->uv_min[0] = l->uv_min[1] = 32767;
    for (int i = 0; i < r.num_verts; i++) {
        const Vtx* v = &g_v[i];
        for (int k = 0; k < 3; k++) {
            if (v->pos[k] < lo[v->key][k]) lo[v->key][k] = v->pos[k];
            if (v->pos[k] > hi[v->key][k]) hi[v->key][k] = v->pos[k];
        }
        for (int k = 0; k < 2; k++)
            if (v->uv[k] < l->uv_min[k]) l->uv_min[k] = v->uv[k];
    }
    for (int k = 0; k < r.num_keys; k++) {
        for (int i = 0; i < 3; i++) {
            keys[k].center[i] = ((float)hi[k][i] + (float)lo[k][i]) * (0.5f / 32768.0f);
            keys[k].extent[i] = ((float)hi[k][i] - (float)lo[k][i]) * (0.5f / 32768.0f);
        }
        keys[k].center[3] = 1.0f;
        keys[k].extent[3] = 0.0f;
    }

    /* Each batch takes every primitive that still fits into its 8 matrices */
    r.num_prims = split_strips(r.num_prims);
    if (r.num_prims < 0) return 0;
    int nb = 0, left = 0;
    for (int i = 0; i < r.num_prims; i++) {
        if (g_p[i].count < 3) g_p[i].done = 1;
        else left++;
    }
    while (left > 0) {
        if (nb >= GXL_MAX_BATCHES) return 0;
        uint32_t set = 0;
        int n = 0;
        for (int i = 0; i < r.num_prims; i++) {
            if (g_p[i].done || count_bits(set | g_p[i].keys) > GXL_BATCH_KEYS) continue;
            if (n + g_p[i].count * 3 + 8 > MAX_STRIP) break;
            n = join_prim(n, &g_p[i]);
            set |= g_p[i].keys;
            g_p[i].done = 1;
            left--;
        }
        if (n < 3) continue;
        if (write_batch(l, &batches[nb], set, n) < 0) return -1;
        nb++;
    }
    if (nb == 0) return 0;

    l->keys = (GxKey*)pool_alloc((uint32_t)r.num_keys * sizeof(GxKey));
    l->batches = (GxBatch*)pool_alloc((uint32_t)nb * sizeof(GxBatch));
    if (!l->keys || !l->batches) return -1;
    memcpy(l->keys, keys, (uint32_t)r.num_keys * sizeof(GxKey));
    memcpy(l->batches, batches, (uint32_t)nb * sizeof(GxBatch));
    l->num_keys = (uint8_t)r.num_keys;
    l->num_batches = (uint8_t)nb;
    l->num_verts = (uint32_t)r.num_verts;
    return 1;
}

static uint32_t hash_words(const uint32_t* w, uint32_t count, uint32_t step)
{
    uint32_t h = 2166136261u ^ count;
    for (uint32_t i = 0; i < count; i += step) h = (h ^ w[i]) * 16777619u;
    return (h ^ w[count - 1]) * 16777619u;
}

extern "C" const GxList* gxl_get(const uint32_t* words, uint32_t count, uint32_t prefix, uint32_t frame)
{
    if (!g_pool[0]) gxl_reset();
    if (!g_pool[0]) return NULL;
    uint32_t at = ((uint32_t)(uintptr_t)words >> 2) * 2654435761u >> 23;
    GxList* l = NULL;
    for (uint32_t i = 0; i < 16; i++) {
        GxList* e = &g_table[(at + i) & (TABLE_SIZE - 1u)];
        if (e->words == words || !e->words) { l = e; break; }
    }
    if (!l) { /* crowded: start again */
        g_gxl_stats.pool_resets++;
        gxl_reset();
        l = &g_table[at & (TABLE_SIZE - 1u)];
    }

    /* Lists do not change while a model is in use, so a few words are enough to see that it is still there. After a
     * pause the memory may belong to another model: then every word is compared. */
    uint32_t sample = hash_words(words, count, (count >> 3) | 1u);
    int known = l->words && l->count == count && l->prefix == prefix && l->sample == sample;
    if (known && l->ok && frame - l->last_frame > 2u)
        known = l->hash == hash_words(words, count, 1);
    if (known) {
        l->last_frame = frame;
        return l->ok ? l : NULL;
    }

    uint32_t rebuilds = 0;
    if (l->words) {
        if (l->rebuilds >= 8 && frame - l->last_frame <= 2u) { /* written anew all the time */
            l->last_frame = frame;
            return NULL;
        }
        rebuilds = frame - l->last_frame <= 2u ? l->rebuilds + 1u : 0u;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        memset(l, 0, sizeof(*l));
        l->words = words;
        l->count = count;
        l->prefix = prefix;
        l->sample = sample;
        l->hash = hash_words(words, count, 1);
        l->last_frame = frame;
        l->rebuilds = (uint8_t)rebuilds;
        int r = convert(l);
        if (r >= 0) {
            l->ok = (uint8_t)r;
            if (r) g_gxl_stats.converted++; else g_gxl_stats.unsupported++;
            return r ? l : NULL;
        }
        g_gxl_stats.pool_resets++;
        gxl_reset();
        l = &g_table[at & (TABLE_SIZE - 1u)];
    }
    l->words = NULL;
    return NULL;
}

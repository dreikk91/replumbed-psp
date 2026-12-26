#pragma once
/* Nintendo DS display lists converted once into vertices that the PSP GE reads and transforms itself.
 * ds_gxlist.cpp converts and caches them, ds_gx3d.cpp records each use of one, ge_3d.c draws it. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GXL_MAX_KEYS    32
#define GXL_MAX_BATCHES 24
#define GXL_BATCH_KEYS  8 /* the GE blends at most 8 bone matrices */

enum { GXL_UNIFORM = 0, GXL_COLOR = 1, GXL_LIT = 2 }; /* where the vertex colours come from */

/* One object space of the list: a position matrix from the DS stack (or the current one) and a scale on top of it. */
typedef struct {
    float   scale[3];
    int32_t stack;            /* stack entry, or -1: the matrix that is current when the list is sent */
    float   center[4];        /* bounding box in GE units (position / 32768); w is 1 */
    float   extent[4];        /* w is 0 */
} GxKey;

typedef struct {
    const void *verts;
    uint32_t vtype;
    uint16_t count;           /* one long triangle strip */
    uint8_t  num_keys;        /* more than 1: every vertex has that many weights, one of them 1 */
    uint8_t  keys[GXL_BATCH_KEYS];
} GxBatch;

typedef struct {
    const uint32_t *words;    /* where the game keeps the list */
    uint32_t count, prefix;   /* prefix: the first command word, when it was sent on its own */
    uint32_t sample, hash;    /* of a few words, and of all of them */
    uint32_t last_frame;
    uint32_t num_verts;       /* vertices of the DS list */
    uint8_t  ok;              /* 0: contains something that only the decoder can do */
    uint8_t  rebuilds;
    uint8_t  color_mode;
    uint8_t  has_uv;
    uint8_t  num_keys, num_batches;
    uint8_t  uses_matrices;
    int16_t  uv_min[2];       /* texture coordinates are stored relative to this, in 1/16 texel */
    /* State that the list leaves behind */
    int16_t  end_pos[3], end_uv[2];
    int32_t  end_stack;
    float    end_scale[3];
    uint32_t end_color;       /* parameter of the last COLOR or NORMAL command */
    uint32_t end_prim;
    GxKey   *keys;
    GxBatch *batches;
} GxList;

/* The converted list, or NULL if it has to be decoded. frame: a number that goes up by one per 3D frame. */
const GxList *gxl_get(const uint32_t *words, uint32_t count, uint32_t prefix, uint32_t frame);
void gxl_reset(void);

/* What happened to the lists that were sent (read from the PC through PSPLink). */
typedef struct {
    uint32_t converted, unsupported, pool_resets;
    uint32_t drawn, hidden, drawn_verts;
    uint32_t back_near, back_guard, back_texgen, back_scene, back_scale; /* handed back to the decoder, by reason */
} GxlStats;
extern GxlStats g_gxl_stats;

#ifdef __cplusplus
}
#endif

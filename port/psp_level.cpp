/* Native PSP wide-level terrain reader (reads StageLayout chunks directly from memory
 * so the PSP GE 2D renderer draws full 339-DS-pixel wide 16:9 level terrain cleanly). */
#include <stdint.h>
#include <string.h>
#include "Game/Stage.hpp"
#include "Game/StageLayout.hpp"
#include "psp_port.h"

extern "C" {
extern const void* PC_tileKinds[];
}

static uint16_t drawn_tile(uint16_t t)
{
    uint16_t blank = StageLayout::replacements[0];
    uint16_t set = StageLayout::tileset;
    uint8_t kind = 0;
    const uint8_t* t300 = (const uint8_t*)PC_tileKinds[0];
    const uint8_t* t315 = (const uint8_t*)PC_tileKinds[1];
    const uint8_t* qsand = (const uint8_t*)PC_tileKinds[2];
    const uint16_t* water = (const uint16_t*)PC_tileKinds[3];

    if (set == 1 || set == 0x3A || set == 0x2D || set == 0x29 || set == 0x2F || set == 0x31 || set == 0x27) {
        if (t >= 0x300 && t <= 0x30C && t300) kind = t300[t - 0x300];
        if (t >= 0x311 && t <= 0x314) t -= 4;
        if ((t >= 0x320 && t <= 0x323) || (t >= 0x32C && t <= 0x330)) t = blank;
        if (t >= 0x315 && t <= 0x31D && t315) kind = t315[t - 0x315];
        if (set == 0x2F && (uint16_t)(t - 0x1D9) <= 1 && qsand) kind = qsand[t - 0x1D9];
    }
    if ((set == 6 || set == 0x34 || set == 0x35 || set == 0x14 || set == 2) && (uint16_t)(t - 0x130) <= 1 && qsand)
        kind = qsand[t - 0x130];
    if ((t >= 0x5B0 && t <= 0x5BB) || (t >= 0x5F0 && t <= 0x5F8))
        return t;
    if (kind == 0 && t >= 0x70 && t < 0x100 && StageLayout::modelTileTextures[t - 0x70])
        kind = StageLayout::modelTileTextures[t - 0x70];
    if (kind == 0 && water) {
        for (int i = 0; i < 256; i++) {
            uint16_t listed = water[i];
            if (listed == 0xFFFF) break;
            if (listed == t) return t;
        }
    }
    return kind ? blank : t;
}

/* Tile -> 4 BG2 screen entries, resolved on first use in each frame (a level has ~1000 tiles, a screen shows ~100). */
static uint16_t g_resolved_entries[0x1000 * 4];
static uint32_t g_resolved_frame[0x1000];
static uint32_t g_terrain_frame = 0;

void psp_level_resolve_tile(uint32_t t)
{
    const uint16_t* src = (const uint16_t*)StageLayout::tileCells + (uint32_t)drawn_tile((uint16_t)t) * 4;
    memcpy(&g_resolved_entries[t * 4], src, 8);
    g_resolved_frame[t] = g_terrain_frame;
}

/* Largest tile number of a chunk. Chunks are rescanned one per frame: the game edits them in place. */
static uint16_t chunk_max_tile(const uint16_t* p)
{
    uint16_t m = 0;
    for (int k = 0; k < 256; k++)
        if (p[k] > m) m = p[k];
    return m;
}

int psp_level_read_terrain(PspLevelTerrain *out)
{
    if (!out) return 0;
    out->active = 0;
    out->bg = -1;

    if (StageLayout::turn >= 4)
        return 0;
    StageLayout* layout = Stage::stageLayout;
    if (!layout || !StageLayout::tileCells)
        return 0;

    /* Chunk table is at StageLayout + 0x64 (32 x 16 bytes = 512 bytes) */
    const uint8_t* layout_bytes = (const uint8_t*)layout;
    memcpy(out->chunk_table, layout_bytes + 0x64, 512);

    int max_chunk = 0;
    for (int i = 0; i < 512; i++) {
        if ((int)out->chunk_table[i] + 1 > max_chunk)
            max_chunk = (int)out->chunk_table[i] + 1;
    }
    if (max_chunk <= 0 || max_chunk > 256)
        return 0;

    static const uint16_t* seen[256];
    static uint16_t chunk_max[256];
    static uint32_t rescan = 0;
    rescan++;
    for (int c = 0; c < max_chunk; c++) {
        const uint16_t* p = StageLayout::chunks[c];
        if (!p) return 0;
        out->chunks[c] = p;
        if (p != seen[c] || c == (int)(rescan & 0xFFu)) {
            seen[c] = p;
            chunk_max[c] = chunk_max_tile(p);
        }
        if (chunk_max[c] >= 0x1000)
            return 0;
    }
    g_terrain_frame++;

    out->tile_cells = g_resolved_entries;
    out->tile_count = 0x1000;
    out->tile_frame = g_resolved_frame;
    out->frame = g_terrain_frame;
    out->cam_x = (uint16_t)((int32_t)Stage::cameraX[0] >> 12);
    out->cam_y = (uint16_t)((int32_t)Stage::cameraY[0] >> 12);
    out->loop_mask = (Stage::stageBlocks.header && (Stage::stageBlocks.header->settings & STAGE_WRAP_AROUND))
                     ? (int)(*(const uint16_t*)(layout_bytes + 0x470))
                     : 0xFFFF;
    out->bg = 2;
    out->active = 1;
    return 1;
}

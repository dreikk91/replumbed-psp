/* Native PSP .nds ROM reader and boot-time PC_assets unpacker.
 * Keeps a SINGLE persistent SceUID open (avoiding 15-18ms Memory Stick open costs),
 * caches the ROM header, FAT, and overlay table in RAM, and unpacks BLZ-compressed
 * ARM9/overlay sections at boot to populate decomp/config/assets.txt symbols. */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "Nitro/FsInternal.hpp"
#include "psp_ds_hw.hpp"
#include "psp_port.h"

struct PspOverlay {
    uint32_t id, ram, size, bss, init_start, init_end, file_id, flags;
    uint32_t rom_offset, rom_size;
};

struct PCAssetEntry {
    uint32_t kind;   /* 0=main, 1=arm9b, 2=itcm, 3+n=overlay n */
    uint32_t place;
    uint32_t size;
    uint32_t dest;
};

extern "C" const PCAssetEntry PC_assets[];

static SceUID g_rom_fd = -1;
static char g_rom_path[320];
static uint32_t g_rom_size = 0;
static uint8_t g_rom_hdr[0x200] __attribute__((aligned(64)));
static PspOverlay *g_overlays = NULL;
static uint32_t g_overlay_count = 0;

/* 64-byte aligned staging buffer for unaligned Memory Stick reads (avoids 6x odd-buffer penalty). */
#define ROM_STAGE_SIZE 65536
static uint8_t g_stage_buf[ROM_STAGE_SIZE] __attribute__((aligned(64)));

static inline uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Nintendo BLZ backwards decompressor (matches replumbed pc/host/game_host.cpp::Unpack). */
static uint8_t *blz_unpack(const uint8_t *data, size_t size, size_t *out_size)
{
    if (size < 8) {
        uint8_t *out = (uint8_t *)malloc(size ? size : 1);
        if (out && size) memcpy(out, data, size);
        *out_size = size;
        return out;
    }
    uint32_t bounds = get32(data + size - 8);
    uint32_t growth = get32(data + size - 4);
    size_t total = size + growth;
    uint8_t *out = (uint8_t *)malloc(total ? total : 1);
    if (!out) {
        *out_size = 0;
        return NULL;
    }
    memcpy(out, data, size);
    if (growth == 0) {
        *out_size = size;
        return out;
    }
    size_t from = size - (bounds >> 24);
    size_t to = total;
    size_t stop = size - (bounds & 0xFFFFFFu);
    while (from > stop) {
        uint32_t bits = data[--from];
        for (int i = 0; i < 8 && from > stop; i++, bits <<= 1) {
            if (!(bits & 0x80u)) {
                out[--to] = data[--from];
                continue;
            }
            uint32_t high = data[--from];
            uint32_t low = data[--from];
            size_t dist = (((high << 8) | low) & 0xFFFu) + 3;
            uint32_t n = (high >> 4) + 3;
            while (n--) {
                to--;
                out[to] = out[to + dist];
            }
        }
    }
    *out_size = total;
    return out;
}

static int read_rom_file(uint32_t offset, void *dst, uint32_t size)
{
    if (sceIoLseek(g_rom_fd, (SceOff)offset, PSP_SEEK_SET) < 0)
        return 0;

    uint8_t *out = (uint8_t *)dst;
    /* Direct read if 64-byte aligned; otherwise chunk through aligned staging buffer. */
    if ((((uintptr_t)out) & 63u) == 0 && (size & 63u) == 0) {
        uint32_t rem = size;
        while (rem > 0) {
            int got = sceIoRead(g_rom_fd, out, rem);
            if (got <= 0)
                return 0;
            out += got;
            rem -= (uint32_t)got;
        }
        return 1;
    }

    uint32_t rem = size;
    while (rem > 0) {
        uint32_t chunk = rem > ROM_STAGE_SIZE ? ROM_STAGE_SIZE : rem;
        int got = sceIoRead(g_rom_fd, g_stage_buf, chunk);
        if (got <= 0)
            return 0;
        memcpy(out, g_stage_buf, (size_t)got);
        out += got;
        rem -= (uint32_t)got;
    }
    return 1;
}

int psp_rom_read(uint32_t offset, void *dst, uint32_t size)
{
    if (g_rom_fd < 0 || !dst || size == 0)
        return 0;
    if (offset >= g_rom_size)
        return 0;
    if (offset + size > g_rom_size)
        size = g_rom_size - offset;
    if (read_rom_file(offset, dst, size))
        return 1;

    /* Sleep mode closes the file, and the Memory Stick needs a moment after waking up. The game cannot go on without
     * its data (it doesn't look at errors), so wait until the file is back. */
    psp_log("ROM: read at 0x%x failed, opening the file again\n", (unsigned)offset);
    while (psp_is_running()) {
        if (g_rom_fd >= 0)
            sceIoClose(g_rom_fd);
        g_rom_fd = sceIoOpen(g_rom_path, PSP_O_RDONLY, 0);
        if (g_rom_fd >= 0 && read_rom_file(offset, dst, size)) {
            psp_log("ROM: reading again\n");
            return 1;
        }
        sceKernelDelayThread(100000);
    }
    return 0;
}

int psp_rom_init(const char *base_dir)
{
    static const char *const kNames[] = {
        "New_Super_Mario_Bros_USA_NDS-pSyDS.nds",
        "nsmb.nds",
        "rom.nds",
        "NSMB.NDS",
    };
    for (unsigned i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        snprintf(g_rom_path, sizeof(g_rom_path), "%s%s", base_dir, kNames[i]);
        g_rom_fd = sceIoOpen(g_rom_path, PSP_O_RDONLY, 0);
        if (g_rom_fd >= 0) {
            psp_log("ROM: opened %s\n", g_rom_path);
            break;
        }
    }
    if (g_rom_fd < 0) {
        psp_log("ROM: ERROR no .nds ROM found in %s\n", base_dir);
        return 0;
    }

    SceOff len = sceIoLseek(g_rom_fd, 0, PSP_SEEK_END);
    sceIoLseek(g_rom_fd, 0, PSP_SEEK_SET);
    g_rom_size = (len > 0) ? (uint32_t)len : 0;
    if (g_rom_size < 0x200 || !psp_rom_read(0, g_rom_hdr, 0x200)) {
        psp_log("ROM: ERROR header read failed (size=%u)\n", (unsigned)g_rom_size);
        return 0;
    }

    char code[5];
    memcpy(code, g_rom_hdr + 0x0C, 4);
    code[4] = '\0';
    psp_log("ROM: gamecode=%s size=%u KB\n", code, (unsigned)(g_rom_size / 1024));
    if (memcmp(code, "A2DE", 4) != 0) {
        psp_log("ROM: WARNING expected USA A2DE, got %s\n", code);
    }

    /* Copy ROM header to DS shared memory at 0x027FFE00 (where Nitro Card/FS reads it). */
    memcpy(g_ds_shared + 0xFE00, g_rom_hdr, 0x170);
    memcpy(g_ds_shared + 0xFA80, g_rom_hdr, 0x170);
    /* Mirror ROM ID at 0x027FF800 and 0x027FFC00 */
    uint32_t rom_id = 0x00001FC2u;
    memcpy(g_ds_shared + 0xF800, &rom_id, 4);
    memcpy(g_ds_shared + 0xFC00, &rom_id, 4);

    /* Parse ARM9 overlay table + FAT offsets */
    uint32_t fat_off = get32(g_rom_hdr + 0x48);
    uint32_t fat_size = get32(g_rom_hdr + 0x4C);
    uint32_t ov_off = get32(g_rom_hdr + 0x50);
    uint32_t ov_size = get32(g_rom_hdr + 0x54);
    if (ov_size == 0 || ov_off + ov_size > g_rom_size || fat_off + fat_size > g_rom_size) {
        psp_log("ROM: ERROR invalid overlay/FAT bounds\n");
        return 0;
    }

    uint8_t *fat_raw = (uint8_t *)malloc(fat_size);
    uint8_t *ov_raw = (uint8_t *)malloc(ov_size);
    if (!fat_raw || !ov_raw) {
        free(fat_raw);
        free(ov_raw);
        psp_log("ROM: ERROR OOM for FAT/OVT\n");
        return 0;
    }
    psp_rom_read(fat_off, fat_raw, fat_size);
    psp_rom_read(ov_off, ov_raw, ov_size);

    g_overlay_count = ov_size / 32;
    g_overlays = (PspOverlay *)calloc(g_overlay_count, sizeof(PspOverlay));
    for (uint32_t i = 0; i < g_overlay_count; i++) {
        const uint8_t *e = ov_raw + i * 32;
        PspOverlay *o = &g_overlays[i];
        o->id         = get32(e + 0);
        o->ram        = get32(e + 4);
        o->size       = get32(e + 8);
        o->bss        = get32(e + 12);
        o->init_start = get32(e + 16);
        o->init_end   = get32(e + 20);
        o->file_id    = get32(e + 24);
        o->flags      = get32(e + 28);
        if (o->file_id * 8 + 8 <= fat_size) {
            uint32_t s = get32(fat_raw + o->file_id * 8);
            uint32_t end = get32(fat_raw + o->file_id * 8 + 4);
            o->rom_offset = s;
            o->rom_size = (end >= s) ? (end - s) : 0;
        }
    }
    free(fat_raw);
    free(ov_raw);
    psp_log("ROM: parsed %u ARM9 overlays\n", (unsigned)g_overlay_count);
    return 1;
}

int psp_rom_load_pc_assets(void)
{
    uint32_t arm9_off = get32(g_rom_hdr + 0x20);
    uint32_t arm9_ram = get32(g_rom_hdr + 0x28);
    uint32_t arm9_len = get32(g_rom_hdr + 0x2C);
    if (arm9_off + arm9_len + 12 > g_rom_size) {
        psp_log("ROM: ARM9 out of bounds\n");
        return 0;
    }

    uint8_t *arm9_raw = (uint8_t *)malloc(arm9_len + 12);
    if (!arm9_raw || !psp_rom_read(arm9_off, arm9_raw, arm9_len + 12)) {
        free(arm9_raw);
        psp_log("ROM: failed to read ARM9\n");
        return 0;
    }

    if (get32(arm9_raw + arm9_len) != 0xDEC00621u) {
        free(arm9_raw);
        psp_log("ROM: missing ARM9 module params magic\n");
        return 0;
    }
    uint32_t params = get32(arm9_raw + arm9_len + 4);
    uint32_t list_addr = get32(arm9_raw + params);
    uint32_t list_end  = get32(arm9_raw + params + 4);
    uint32_t data_at   = get32(arm9_raw + params + 8);
    uint32_t packed_end = get32(arm9_raw + params + 20);

    uint8_t *main_buf = NULL;
    size_t main_size = 0;
    if (packed_end) {
        size_t packed_len = packed_end - arm9_ram;
        size_t unpacked_len = 0;
        uint8_t *unpacked = blz_unpack(arm9_raw, packed_len, &unpacked_len);
        size_t tail_len = arm9_len - packed_len;
        main_size = unpacked_len + tail_len;
        main_buf = (uint8_t *)malloc(main_size);
        if (main_buf && unpacked) {
            memcpy(main_buf, unpacked, unpacked_len);
            if (tail_len)
                memcpy(main_buf + unpacked_len, arm9_raw + packed_len, tail_len);
        }
        free(unpacked);
    } else {
        main_size = arm9_len;
        main_buf = (uint8_t *)malloc(main_size);
        if (main_buf) memcpy(main_buf, arm9_raw, main_size);
    }
    free(arm9_raw);
    if (!main_buf) {
        psp_log("ROM: OOM unpacking ARM9\n");
        return 0;
    }

    /* Extract autoload blocks (ITCM, arm9b, etc.) */
    struct Block { uint32_t ram; uint32_t size; const uint8_t *data; };
    Block blocks[16];
    int nblocks = 0;
    blocks[nblocks++] = { arm9_ram, (uint32_t)main_size, main_buf };
    uint32_t at = data_at - arm9_ram;
    for (uint32_t p = list_addr - arm9_ram; p < list_end - arm9_ram && p + 12 <= main_size && nblocks < 16; p += 12) {
        uint32_t to = get32(main_buf + p);
        uint32_t bytes = get32(main_buf + p + 4);
        if (at + bytes <= main_size) {
            blocks[nblocks++] = { to, bytes, main_buf + at };
            at += bytes;
        }
    }

    /* Cache last unpacked overlay so multiple assets from the same overlay unpack once */
    int32_t cached_ov = -1;
    uint8_t *cached_ov_buf = NULL;
    size_t cached_ov_size = 0;
    uint32_t loaded = 0;

    for (const PCAssetEntry *e = PC_assets; e->size != 0; e++) {
        const uint8_t *src = NULL;
        uint32_t base = 0;
        size_t avail = 0;
        if (e->kind >= 3) {
            uint32_t ov_id = e->kind - 3;
            if (ov_id >= g_overlay_count) {
                psp_log("ROM: asset overlay %u out of range\n", (unsigned)ov_id);
                free(cached_ov_buf);
                free(main_buf);
                return 0;
            }
            if ((int32_t)ov_id != cached_ov) {
                free(cached_ov_buf);
                cached_ov_buf = NULL;
                cached_ov_size = 0;
                const PspOverlay *o = &g_overlays[ov_id];
                uint8_t *raw = (uint8_t *)malloc(o->rom_size ? o->rom_size : 1);
                if (!raw || !psp_rom_read(o->rom_offset, raw, o->rom_size)) {
                    free(raw);
                    free(main_buf);
                    psp_log("ROM: failed reading overlay %u\n", (unsigned)ov_id);
                    return 0;
                }
                if (o->flags & (1u << 24)) {
                    cached_ov_buf = blz_unpack(raw, o->flags & 0xFFFFFFu, &cached_ov_size);
                    free(raw);
                } else {
                    cached_ov_buf = raw;
                    cached_ov_size = o->rom_size;
                }
                cached_ov = (int32_t)ov_id;
            }
            src = cached_ov_buf;
            base = g_overlays[ov_id].ram;
            avail = cached_ov_size;
        } else {
            for (int b = nblocks - 1; b >= 0; b--) {
                if (e->place >= blocks[b].ram && e->place + e->size <= blocks[b].ram + blocks[b].size) {
                    src = blocks[b].data;
                    base = blocks[b].ram;
                    avail = blocks[b].size;
                    break;
                }
            }
        }
        if (!src || e->place < base || (size_t)(e->place - base) + e->size > avail) {
            psp_log("ROM: asset mismatch kind=%u place=0x%08x size=%u\n",
                    (unsigned)e->kind, (unsigned)e->place, (unsigned)e->size);
            free(cached_ov_buf);
            free(main_buf);
            return 0;
        }
        memcpy((void *)(uintptr_t)e->dest, src + (e->place - base), e->size);
        loaded++;
    }

    free(cached_ov_buf);
    free(main_buf);
    psp_log("ROM: loaded %u PC_assets tables from ROM\n", (unsigned)loaded);
    return 1;
}

int psp_rom_overlay_info(uint32_t id, void *out_info)
{
    if (id >= g_overlay_count || !out_info)
        return 0;
    const PspOverlay *o = &g_overlays[id];
    uint32_t *out = (uint32_t *)out_info;
    out[0] = o->id;
    out[1] = o->ram;
    out[2] = o->size;
    out[3] = o->bss;
    out[4] = o->init_start;
    out[5] = o->init_end;
    out[6] = o->file_id;
    out[7] = o->flags;
    /* out[8] is target (filled by FS_LoadOverlayInfo) */
    out[9] = o->rom_offset;
    out[10] = o->rom_size;
    return 1;
}

uint32_t psp_rom_size(void) { return g_rom_size; }
const uint8_t *psp_rom_header(void) { return g_rom_hdr; }

void psp_rom_shutdown(void)
{
    if (g_rom_fd >= 0) {
        sceIoClose(g_rom_fd);
        g_rom_fd = -1;
    }
    free(g_overlays);
    g_overlays = NULL;
    g_overlay_count = 0;
}

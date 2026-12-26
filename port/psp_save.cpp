/* Native PSP save backup replacing DS EEPROM/Flash CARD backup (atomic .tmp + .bak). */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "psp_port.h"

#define SAVE_MAX_SIZE (64 * 1024) /* NSMB uses 8 KB EEPROM (0x2000); 64 KB cap covers all DS backups */

static uint8_t g_save_buf[SAVE_MAX_SIZE] __attribute__((aligned(64)));
static uint32_t g_save_size = 0x2000;
static int g_save_dirty = 0;
static int g_save_quiet_frames = 0;
static char g_save_dir[280];
static char g_save_path[320];
static char g_save_tmp[320];
static char g_save_bak[320];

static int load_file(const char *path)
{
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    int got = sceIoRead(fd, g_save_buf, SAVE_MAX_SIZE);
    sceIoClose(fd);
    if (got > 0) {
        if ((uint32_t)got > g_save_size)
            g_save_size = (uint32_t)got;
        return 1;
    }
    return 0;
}

static void flush_save(void)
{
    if (!g_save_dirty || psp_tas_blank_save() || psp_bot_blank_save())
        return;
    sceIoMkdir(g_save_dir, 0777);
    SceUID fd = sceIoOpen(g_save_tmp, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) {
        psp_log("SAVE: failed to open %s (0x%08x)\n", g_save_tmp, (unsigned)fd);
        return;
    }
    int wrote = sceIoWrite(fd, g_save_buf, g_save_size);
    sceIoClose(fd);
    if (wrote != (int)g_save_size) {
        psp_log("SAVE: short write %d/%u\n", wrote, (unsigned)g_save_size);
        sceIoRemove(g_save_tmp);
        return;
    }
    /* Keep previous save as .bak, then rename .tmp -> main. */
    sceIoRemove(g_save_bak);
    sceIoRename(g_save_path, g_save_bak);
    if (sceIoRename(g_save_tmp, g_save_path) < 0) {
        psp_log("SAVE: rename failed, restoring .bak\n");
        sceIoRename(g_save_bak, g_save_path);
        return;
    }
    g_save_dirty = 0;
    psp_log("SAVE: wrote %u bytes to %s\n", (unsigned)g_save_size, g_save_path);
}

void psp_save_init(const char *base_dir)
{
    memset(g_save_buf, 0xFF, sizeof(g_save_buf));
    snprintf(g_save_dir, sizeof(g_save_dir), "%sSAVES", base_dir);
    snprintf(g_save_path, sizeof(g_save_path), "%sSAVES/nsmb.sav", base_dir);
    snprintf(g_save_tmp, sizeof(g_save_tmp), "%sSAVES/nsmb.sav.tmp", base_dir);
    snprintf(g_save_bak, sizeof(g_save_bak), "%sSAVES/nsmb.sav.bak", base_dir);
    g_save_dirty = 0;

    if (psp_tas_blank_save() || psp_bot_blank_save()) {
        psp_log("SAVE: automated test blank in-memory save active (user nsmb.sav untouched)\n");
    } else if (load_file(g_save_path)) {
        psp_log("SAVE: loaded %s (%u bytes)\n", g_save_path, (unsigned)g_save_size);
    } else if (load_file(g_save_bak)) {
        psp_log("SAVE: restored backup %s (%u bytes)\n", g_save_bak, (unsigned)g_save_size);
    } else {
        psp_log("SAVE: fresh save buffer (%u bytes)\n", (unsigned)g_save_size);
    }
}

void psp_save_shutdown(void)
{
    flush_save();
}

void psp_save_tick(void)
{
    if (!g_save_dirty)
        return;
    if (++g_save_quiet_frames >= 30) {
        flush_save();
        g_save_quiet_frames = 0;
    }
}

int psp_save_read(uint32_t offset, void *dst, uint32_t size)
{
    if (!dst || offset >= SAVE_MAX_SIZE)
        return 0;
    if (offset + size > SAVE_MAX_SIZE)
        size = SAVE_MAX_SIZE - offset;
    memcpy(dst, g_save_buf + offset, size);
    return 1;
}

int psp_save_write(uint32_t offset, const void *src, uint32_t size)
{
    if (!src || offset >= SAVE_MAX_SIZE)
        return 0;
    if (offset + size > SAVE_MAX_SIZE)
        size = SAVE_MAX_SIZE - offset;
    if (memcmp(g_save_buf + offset, src, size) != 0) {
        memcpy(g_save_buf + offset, src, size);
        if (offset + size > g_save_size)
            g_save_size = offset + size;
        g_save_dirty = 1;
        g_save_quiet_frames = 0;
    }
    return 1;
}

/* Nintendo DS TAS Movie Player (.bk2 / .dsm converted to compact RLE tas.bin).
 * Loads <base_dir>tas.bin if present; zero overhead when absent.
 * Supports:
 *  - Exact frame-by-frame DS 12-button + touchscreen playback
 *  - Optional 4:3 DS view width (256px) for bit-exact enemy spawn timing
 *  - Optional blank in-memory save so TAS runs never overwrite the user's nsmb.sav
 *  - Deterministic RTC clock anchored to movie InitialTime
 *  - Scene-transition sync anchors to absorb DS cartridge DMA vs PSP load-time drift
 *  - Instant abort via SELECT + START on real PSP
 */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Entity/Scene.hpp"
#include "Game/Game.hpp"
#include "Game/Stage.hpp"
#include "Player/Player.hpp"
#include "Sound/SND.hpp"
#include "psp_port.h"

#define TAS_FLAG_FORCE_43   (1u << 0)
#define TAS_FLAG_BLANK_SAVE (1u << 1)
#define TAS_FLAG_ANCHORS    (1u << 2)

struct TasHeader {
    char     magic[4];
    uint16_t version;
    uint16_t flags;
    uint32_t start_frame;
    uint32_t num_runs;
    uint32_t total_frames;
    uint8_t  rtc_year;
    uint8_t  rtc_month;
    uint8_t  rtc_day;
    uint8_t  rtc_hour;
    uint8_t  rtc_min;
    uint8_t  rtc_sec;
    uint16_t num_anchors;
    uint32_t reserved;
};

struct TasAnchor {
    uint16_t scene_id;
    uint16_t flags;     /* bit 0: snap on scene enter; bit 1: snap on in_level rising edge */
    uint32_t tas_frame;
};

struct TasRun {
    uint16_t ds_buttons;
    uint8_t  tx;
    uint8_t  ty;
    uint8_t  touch;
    uint8_t  pad;
    uint16_t count;
};

static int        g_tas_loaded = 0;
static int        g_tas_active = 0;
static TasHeader  g_hdr;
static TasAnchor *g_anchors = NULL;
static TasRun    *g_runs = NULL;
static uint32_t   g_cur_frame = 0;
static uint32_t   g_run_idx = 0;
static uint32_t   g_run_off = 0;
static uint32_t   g_next_anchor = 0;
static int        g_prev_in_stage = 0;
static int32_t    g_prev_area_id = -999;
static int        g_stage_area_count = 0;

static void seek_to_frame(uint32_t target)
{
    if (target >= g_hdr.total_frames) {
        g_cur_frame = g_hdr.total_frames;
        g_run_idx = g_hdr.num_runs;
        g_run_off = 0;
        return;
    }
    uint32_t f = 0;
    for (uint32_t i = 0; i < g_hdr.num_runs; i++) {
        uint32_t c = g_runs[i].count;
        if (target < f + c) {
            g_cur_frame = target;
            g_run_idx = i;
            g_run_off = target - f;
            return;
        }
        f += c;
    }
    g_cur_frame = g_hdr.total_frames;
    g_run_idx = g_hdr.num_runs;
    g_run_off = 0;
}

void psp_tas_init(const char *base_dir)
{
    g_tas_loaded = 0;
    g_tas_active = 0;
    g_next_anchor = 0;

    char path[320];
    snprintf(path, sizeof(path), "%stas.bin", base_dir);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0)
        return;

    int got = sceIoRead(fd, &g_hdr, sizeof(g_hdr));
    if (got != (int)sizeof(g_hdr) || memcmp(g_hdr.magic, "NTAS", 4) != 0 || g_hdr.version != 1) {
        psp_log("TAS: invalid header in %s\n", path);
        sceIoClose(fd);
        return;
    }

    if (g_hdr.num_anchors > 0) {
        size_t abytes = (size_t)g_hdr.num_anchors * sizeof(TasAnchor);
        g_anchors = (TasAnchor *)malloc(abytes);
        if (!g_anchors || sceIoRead(fd, g_anchors, (SceSize)abytes) != (int)abytes) {
            psp_log("TAS: failed reading %u anchors\n", (unsigned)g_hdr.num_anchors);
            free(g_anchors);
            g_anchors = NULL;
            sceIoClose(fd);
            return;
        }
    }

    size_t rbytes = (size_t)g_hdr.num_runs * sizeof(TasRun);
    g_runs = (TasRun *)malloc(rbytes);
    if (!g_runs || sceIoRead(fd, g_runs, (SceSize)rbytes) != (int)rbytes) {
        psp_log("TAS: failed reading %u runs (%u bytes)\n",
                (unsigned)g_hdr.num_runs, (unsigned)rbytes);
        free(g_anchors); g_anchors = NULL;
        free(g_runs); g_runs = NULL;
        sceIoClose(fd);
        return;
    }
    sceIoClose(fd);

    seek_to_frame(g_hdr.start_frame);
    g_tas_loaded = 1;
    g_tas_active = 1;
    psp_log("TAS: loaded %s (%u frames, %u runs, start=%u, flags=0x%x, anchors=%u)\n",
            path, (unsigned)g_hdr.total_frames, (unsigned)g_hdr.num_runs,
            (unsigned)g_hdr.start_frame, (unsigned)g_hdr.flags, (unsigned)g_hdr.num_anchors);
}

int psp_tas_active(void) { return g_tas_active; }
int psp_tas_force_43(void) { return g_tas_active && ((g_hdr.flags & TAS_FLAG_FORCE_43) != 0); }
int psp_tas_blank_save(void) { return g_tas_loaded && ((g_hdr.flags & TAS_FLAG_BLANK_SAVE) != 0); }
uint32_t psp_tas_frame(void) { return g_cur_frame; }

void psp_tas_stop(void)
{
    if (!g_tas_active)
        return;
    g_tas_active = 0;
    psp_log("TAS: stopped at tas_frame=%u / %u (psp_frame=%u)\n",
            (unsigned)g_cur_frame, (unsigned)g_hdr.total_frames, (unsigned)psp_frame_count());
}

void psp_tas_on_scene(uint16_t scene_id, int is_level_start)
{
    if (!g_tas_active)
        return;
    psp_log("TAS: event scene=%u lvl_start=%d at psp_frame=%u tas_frame=%u\n",
            (unsigned)scene_id, is_level_start, (unsigned)psp_frame_count(), (unsigned)g_cur_frame);

    if (!g_anchors || g_next_anchor >= g_hdr.num_anchors)
        return;

    /* Look ahead up to 3 anchors for a matching event within a reasonable window. */
    uint32_t lim = g_next_anchor + 3u;
    if (lim > g_hdr.num_anchors) lim = g_hdr.num_anchors;
    for (uint32_t i = g_next_anchor; i < lim; i++) {
        const TasAnchor &a = g_anchors[i];
        int want_lvl = (a.flags & 1u) != 0;
        if (a.scene_id == scene_id && want_lvl == (is_level_start != 0)) {
            int32_t diff = (int32_t)a.tas_frame - (int32_t)g_cur_frame;
            if (diff >= -450 && diff <= 450) {
                psp_log("TAS: anchor[%u] snap %u -> %u (delta=%+d)\n",
                        (unsigned)i, (unsigned)g_cur_frame, (unsigned)a.tas_frame, (int)diff);
                seek_to_frame(a.tas_frame);
                g_next_anchor = i + 1u;
                return;
            }
        }
    }
}

void psp_tas_pre_poll(void)
{
    if (!g_tas_active || !g_runs || g_run_idx >= g_hdr.num_runs)
        return;

    int in_stage = (Scene::currentSceneID == SCENE_STAGE);
    if (!in_stage) {
        g_prev_in_stage = 0;
        g_prev_area_id = -999;
        g_stage_area_count = 0;
        return;
    }

    int32_t area_id = Stage::loadedAreaID;
    if (!g_prev_in_stage || (area_id >= 0 && area_id != g_prev_area_id)) {
        g_prev_in_stage = 1;
        g_prev_area_id = area_id;
        g_stage_area_count++;
        psp_log("TAS: stage W%u-%u area=%d (#%d) loaded at psp_frame=%u tas_frame=%u\n",
                (unsigned)Stage::stageGroup + 1u, (unsigned)Stage::stageID + 1u,
                (int)area_id, g_stage_area_count, (unsigned)psp_frame_count(), (unsigned)g_cur_frame);

        /* Compensate DS cartridge/overlay DMA load time (~42 frames faster on PSP) right when
         * SCENE 13 -> 3 finishes loading, preserving in-stage entrance animations. */
        if (g_stage_area_count == 1 && !g_anchors) {
            const TasRun &r = g_runs[g_run_idx];
            if (r.ds_buttons == 0 && r.touch == 0) {
                uint32_t rem = (uint32_t)r.count - g_run_off;
                uint32_t skip = (rem > 42u) ? 42u : 0u;
                if (skip > 0u) {
                    uint32_t old_f = g_cur_frame;
                    g_cur_frame += skip;
                    g_run_off += skip;
                    if (g_run_off >= r.count) {
                        g_run_idx++;
                        g_run_off = 0;
                    }
                    psp_log("TAS: stage-load sync W%u-%u: %u -> %u (+%u load frames, idle_rem=%u)\n",
                            (unsigned)Stage::stageGroup + 1u, (unsigned)Stage::stageID + 1u,
                            (unsigned)old_f, (unsigned)g_cur_frame, (unsigned)skip, (unsigned)(rem - skip));
                }
            }
        }
    }
}

int psp_tas_poll(uint16_t *ds_buttons, int *tx, int *ty, int *touch_down)
{
    if (!g_tas_active)
        return 0;
    if (g_run_idx >= g_hdr.num_runs || g_cur_frame >= g_hdr.total_frames) {
        psp_tas_stop();
        return 0;
    }

    const TasRun &r = g_runs[g_run_idx];
    if (ds_buttons) *ds_buttons = r.ds_buttons;
    if (tx)         *tx = r.tx;
    if (ty)         *ty = r.ty;
    if (touch_down) *touch_down = r.touch;

    g_cur_frame++;
    g_run_off++;
    if (g_run_off >= r.count) {
        g_run_idx++;
        g_run_off = 0;
    }
    return 1;
}

void psp_tas_get_rtc(int *year, int *month, int *day, int *hour, int *min, int *sec)
{
    uint32_t total_sec = (uint32_t)g_hdr.rtc_sec + (g_cur_frame / 60u);
    uint32_t s = total_sec % 60u;
    uint32_t total_min = (uint32_t)g_hdr.rtc_min + (total_sec / 60u);
    uint32_t m = total_min % 60u;
    uint32_t total_hr = (uint32_t)g_hdr.rtc_hour + (total_min / 60u);
    uint32_t h = total_hr % 24u;
    uint32_t d = (uint32_t)g_hdr.rtc_day + (total_hr / 24u);
    if (year)  *year  = 2000 + (int)g_hdr.rtc_year;
    if (month) *month = (int)g_hdr.rtc_month;
    if (day)   *day   = (int)d;
    if (hour)  *hour  = (int)h;
    if (min)   *min   = (int)m;
    if (sec)   *sec   = (int)s;
}

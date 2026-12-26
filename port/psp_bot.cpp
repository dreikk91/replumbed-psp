/* Native In-Engine Reactive Mario AI Bot & Multi-World Automated Level Tour.
 * Reads live game state directly from NSMB's C++ engine at 60 Hz (zero desync, works in 16:9 widescreen!):
 *  - Stage::stageLayout->getTileBehavior(x, y, 0): exact pits, walls, pipes, water, hazards, ceilings
 *  - ActiveCollider::listHead: live enemy / projectile radar for stomping & dodging
 *  - Entrance::getEntranceBlock(): automatic exit pipe & door entry
 *  - Game::loadLevel(): direct automated tour across all 8 worlds (Grass, Cave, Desert, Water, Jungle, Snow, Mountain, Sky, Lava, Towers, Castles)
 *
 * Activates only when <base_dir>bot.txt exists (zero overhead when absent).
 * Press SELECT + START on PSP at any time to stop the bot and take manual control.
 */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Entity/Scene.hpp"
#include "Game/Entrance.hpp"
#include "Game/Game.hpp"
#include "Game/Stage.hpp"
#include "Game/StageData.hpp"
#include "Game/StageLayout.hpp"
#include "Nitro/Pad.hpp"
#include "Physics/ActiveCollider.hpp"
#include "Physics/CollisionMgr.hpp"
#include "Player/Player.hpp"
#include "System/App.hpp"
#include "psp_port.h"

enum BotMode {
    BOT_MODE_TOUR = 0,
    BOT_MODE_PLAY = 1
};

struct BotStageTarget {
    uint8_t group; /* 0..7 -> World 1..8 */
    uint8_t stage; /* 0-based stage index */
};

#define BOT_MAX_STAGES 96

static int            g_bot_loaded = 0;
static int            g_bot_active = 0;
static int            g_bot_mode = BOT_MODE_TOUR;
static int            g_bot_godmode = 0;
static int            g_bot_powerup = 1; /* Super Mario by default */
static uint32_t       g_bot_stage_frames = 20u * 60u;
static int            g_bot_all_stages = 0;
static BotStageTarget g_targets[BOT_MAX_STAGES];
static int            g_num_targets = 0;
static int            g_cur_target = -1;
static int            g_tour_started = 0;
static int            g_tour_cleared = 0;
static int            g_tour_tested = 0;

/* Per-stage live AI state */
static int32_t  g_cur_area = -999;
static int      g_stage_frames = 0;
static int      g_play_frames = 0;
static int      g_start_x = 0;
static int      g_best_x = 0;
static int      g_stuck_frames = 0;
static int      g_jump_hold = 0;
static int      g_jump_cd = 0;
static int      g_swim_cd = 0;
static int      g_fire_cd = 0;
static int      g_jumps_cnt = 0;
static int      g_enemies_seen = 0;
static int      g_in_stage_active = 0;
static int      g_stage_loaded_once = 0;
static int      g_menu_timer = 0;
static int      g_last_px = 0;
static uint32_t g_stage_start_us = 0;

/* Default diverse 10-stage tour spanning all 8 worlds (grass, cave, tower, desert, beach, jungle, snow, mountain, sky, lava) */
static const BotStageTarget kDefaultTour[] = {
    { 0, 0 }, /* W1-1 Grassland */
    { 0, 1 }, /* W1-2 Underground Cave */
    { 0, 3 }, /* W1-Tower */
    { 1, 0 }, /* W2-1 Desert */
    { 2, 0 }, /* W3-1 Beach / Water */
    { 3, 0 }, /* W4-1 Jungle */
    { 4, 0 }, /* W5-1 Snow */
    { 5, 0 }, /* W6-1 Mountain */
    { 6, 0 }, /* W7-1 Sky / Clouds */
    { 7, 0 }, /* W8-1 Volcanic / Lava */
};

static void add_target(int world1, int stage1)
{
    if (g_num_targets >= BOT_MAX_STAGES) return;
    if (world1 < 1 || world1 > 8 || stage1 < 1 || stage1 > 16) return;
    g_targets[g_num_targets].group = (uint8_t)(world1 - 1);
    g_targets[g_num_targets].stage = (uint8_t)(stage1 - 1);
    g_num_targets++;
}

static void populate_all_stages(void)
{
    g_num_targets = 0;
    for (int g = 0; g < 8; g++) {
        int cnt = Stage::getStageCount((u8)g);
        for (int s = 0; s < cnt && g_num_targets < BOT_MAX_STAGES; s++) {
            g_targets[g_num_targets].group = (uint8_t)g;
            g_targets[g_num_targets].stage = (uint8_t)s;
            g_num_targets++;
        }
    }
    psp_log("BOT: populated ALL %d stages across Worlds 1..8\n", g_num_targets);
}

void psp_bot_init(const char *base_dir)
{
    g_bot_loaded = 0;
    g_bot_active = 0;
    g_bot_mode = BOT_MODE_TOUR;
    g_bot_godmode = 0;
    g_bot_powerup = 1;
    g_bot_stage_frames = 20u * 60u;
    g_bot_all_stages = 0;
    g_num_targets = 0;
    g_cur_target = -1;
    g_tour_started = 0;
    g_tour_cleared = 0;
    g_tour_tested = 0;

    char path[320];
    snprintf(path, sizeof(path), "%sbot.txt", base_dir);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0)
        return;

    static char buf[4096];
    int n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n < 0) n = 0;
    buf[n] = '\0';

    char *p = buf;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        char *cr = strchr(p, '\r');
        if (cr) *cr = '\0';
        char *hash = strchr(p, '#');
        if (hash) *hash = '\0';
        while (*p == ' ' || *p == '\t') p++;

        if (strncmp(p, "mode ", 5) == 0) {
            const char *v = p + 5;
            while (*v == ' ') v++;
            if (strncmp(v, "play", 4) == 0) g_bot_mode = BOT_MODE_PLAY;
            else g_bot_mode = BOT_MODE_TOUR;
        } else if (strncmp(p, "seconds ", 8) == 0) {
            int sec = atoi(p + 8);
            if (sec < 5) sec = 5;
            if (sec > 300) sec = 300;
            g_bot_stage_frames = (uint32_t)sec * 60u;
        } else if (strncmp(p, "godmode ", 8) == 0) {
            g_bot_godmode = atoi(p + 8) != 0 ? 1 : 0;
        } else if (strncmp(p, "powerup ", 8) == 0) {
            int pw = atoi(p + 8);
            if (pw >= 0 && pw <= 4) g_bot_powerup = pw;
        } else if (strncmp(p, "stages ", 7) == 0) {
            const char *v = p + 7;
            while (*v == ' ') v++;
            if (strncmp(v, "all", 3) == 0) {
                g_bot_all_stages = 1;
            } else {
                while (*v) {
                    while (*v == ' ' || *v == ',' || *v == '\t') v++;
                    if (!*v) break;
                    int w = 0, s = 0;
                    if (sscanf(v, "%d-%d", &w, &s) == 2)
                        add_target(w, s);
                    while (*v && *v != ' ' && *v != ',' && *v != '\t') v++;
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }

    if (g_bot_mode == BOT_MODE_TOUR && !g_bot_all_stages && g_num_targets == 0) {
        int def_n = (int)(sizeof(kDefaultTour) / sizeof(kDefaultTour[0]));
        for (int i = 0; i < def_n; i++)
            g_targets[g_num_targets++] = kDefaultTour[i];
    }

    g_bot_loaded = 1;
    g_bot_active = 1;
    psp_log("BOT: enabled from %s (mode=%s, sec=%u, targets=%s%d, godmode=%d, powerup=%d)\n",
            path, g_bot_mode == BOT_MODE_TOUR ? "tour" : "play",
            (unsigned)(g_bot_stage_frames / 60u),
            g_bot_all_stages ? "ALL/" : "", g_num_targets, g_bot_godmode, g_bot_powerup);
}

int psp_bot_active(void) { return g_bot_active; }
int psp_bot_blank_save(void) { return g_bot_loaded; }

void psp_bot_stop(void)
{
    if (!g_bot_active) return;
    g_bot_active = 0;
    psp_log("BOT: stopped (tested=%d, cleared=%d)\n", g_tour_tested, g_tour_cleared);
}

void psp_bot_osd_text(char *out, size_t sz)
{
    if (!out || sz == 0) return;
    if (g_bot_mode == BOT_MODE_TOUR && g_cur_target >= 0 && g_cur_target < g_num_targets) {
        snprintf(out, sz, "BOT %d/%d W%u-%u x=%d",
                 g_cur_target + 1, g_num_targets,
                 (unsigned)g_targets[g_cur_target].group + 1u,
                 (unsigned)g_targets[g_cur_target].stage + 1u,
                 g_last_px);
    } else {
        snprintf(out, sz, "BOT W%u-%u x=%d",
                 (unsigned)Stage::stageGroup + 1u,
                 (unsigned)Stage::stageID + 1u,
                 g_last_px);
    }
}

/* ---- Tile collision helpers (world pixels, y positive downward) ---- */
static inline uint32_t tile_at(StageLayout *lay, int x, int y)
{
    if (!lay || x < 0 || y < 0 || x >= 16384 || y >= 2048) return 0u;
    return lay->getTileBehavior((u32)x, (u32)y, 0);
}

static inline int is_ground_tile(uint32_t tb)
{
    if (tb & TILE_HARMFUL) return 0;
    return (tb & (TILE_ANY_GROUND | TILE_SLOPE | TILE_DONUT)) != 0;
}

static inline int is_solid_wall(uint32_t tb)
{
    return (tb & TILE_ANY_SOLID) != 0;
}

static void reset_stage_ai(int px)
{
    g_stage_frames = 0;
    g_play_frames = 0;
    g_start_x = px;
    g_best_x = px;
    g_stuck_frames = 0;
    g_jump_hold = 0;
    g_jump_cd = 0;
    g_swim_cd = 0;
    g_fire_cd = 0;
    g_jumps_cnt = 0;
    g_enemies_seen = 0;
    g_stage_start_us = sceKernelGetSystemTimeLow();
}

static void log_stage_summary(const char *reason)
{
    if (!g_in_stage_active) return;
    g_in_stage_active = 0;
    g_tour_tested++;
    uint32_t dt_us = sceKernelGetSystemTimeLow() - g_stage_start_us;
    uint32_t sec_t = ((uint32_t)g_play_frames * 10u) / 60u;
    uint32_t fps_t = (dt_us > 100000u && g_play_frames > 0)
                     ? (uint32_t)(((uint64_t)(uint32_t)g_play_frames * 10000000ULL) / (uint64_t)dt_us)
                     : 0u;
    int dist = g_best_x - g_start_x;
    if (dist < 0) dist = 0;
    psp_log("BOT: W%u-%u %s | play=%df (%u.%us) | dist=%dpx (x=%d) | jumps=%d | enemies=%d | avg_fps=%u.%u\n",
            (unsigned)Stage::stageGroup + 1u, (unsigned)Stage::stageID + 1u,
            reason, g_play_frames, (unsigned)(sec_t / 10u), (unsigned)(sec_t % 10u),
            dist, g_best_x, g_jumps_cnt, g_enemies_seen,
            (unsigned)(fps_t / 10u), (unsigned)(fps_t % 10u));
}

static void launch_next_tour_stage(void)
{
    if (App::sleepControl & App::SWITCHING_SCENE)
        return;

    if (g_bot_all_stages && g_num_targets == 0)
        populate_all_stages();

    g_cur_target++;
    if (g_cur_target >= g_num_targets) {
        psp_log("BOT: TOUR COMPLETE! tested=%d cleared=%d\n", g_tour_tested, g_tour_cleared);
        g_bot_active = 0;
        return;
    }

    uint8_t grp = g_targets[g_cur_target].group;
    uint8_t stg = g_targets[g_cur_target].stage;
    int max_s = Stage::getStageCount(grp);
    if (stg >= max_s && max_s > 0) stg = (uint8_t)(max_s - 1);

    g_stage_loaded_once = 0;
    g_cur_area = -999;
    psp_log("BOT: [%d/%d] loading W%u-%u...\n",
            g_cur_target + 1, g_num_targets, (unsigned)grp + 1u, (unsigned)stg + 1u);

    /* Ensure Mario has lives and clean powerup state before entering stage */
    Game::setPlayerLives(0, 5);
    Game::loadLevel(SCENE_STAGE_INTRO, 0, grp, stg, 0, 0, 1, 0, 1, (s8)g_bot_powerup,
                    0xFF, Game::LOAD_WITH_OBJECTS, 1, 0xFF, 1, 0, 0xFFFFFFFFu);
}

static uint16_t compute_stage_ai(void)
{
    if (Stage::status != Stage::STATUS_STARTED || (App::sleepControl & App::SWITCHING_SCENE))
        return 0;
    Player *p0 = Game::players[0];
    StageLayout *lay = Stage::stageLayout;
    if (!p0 || !lay)
        return 0;

    int px = (int)(p0->position.x >> 12);
    int fy = -(int)(p0->position.y >> 12); /* feet Y, positive downward */
    int vy = (int)(p0->velocity.y >> 12);
    g_last_px = px;

    /* Reset tracking on new stage or area transition */
    int32_t area = Stage::loadedAreaID;
    if (!g_in_stage_active) {
        g_in_stage_active = 1;
        g_stage_loaded_once = 1;
        g_cur_area = area;
        reset_stage_ai(px);
    } else if (area >= 0 && area != g_cur_area) {
        psp_log("BOT: W%u-%u area transition %d -> %d at x=%d\n",
                (unsigned)Stage::stageGroup + 1u, (unsigned)Stage::stageID + 1u,
                (int)g_cur_area, (int)area, px);
        g_cur_area = area;
        g_best_x = px;
        g_stuck_frames = 0;
    }

    g_stage_frames++;
    /* Pure data-field control check (zero virtual calls: safe even during player death/teardown) */
    int controllable = (!p0->transitioningFlag) && (!p0->defeatedFlag) &&
                       (p0->constrainedMovement == PlayerBase::CONSTRAINED_NONE ||
                        p0->constrainedMovement == PlayerBase::CONSTRAINED_PUSHING);
    int unlocked = (Stage::actorFreezeFlag == 0) && controllable;
    if (!unlocked) {
        g_jump_hold = 0;
        return 0;
    }

    g_play_frames++;

    /* Optional godmode: keep Starman active for uninterrupted soak testing */
    if (g_bot_godmode && Game::playerStarmanTimer[0] < 120)
        Game::playerStarmanTimer[0] = 240;

    /* In Tour mode, exit cleanly via Stage::exitLevel() so STATUS_LEAVING clears fileCache0/VRAM */
    if (g_bot_mode == BOT_MODE_TOUR && (uint32_t)g_play_frames >= g_bot_stage_frames) {
        log_stage_summary("timeout");
        Stage::exitLevel(Stage::EXIT_NONE);
        return 0;
    }

    /* Track forward progress */
    if (px > g_best_x + 6) {
        g_best_x = px;
        g_stuck_frames = 0;
    } else {
        g_stuck_frames++;
    }

    if (g_jump_cd > 0) g_jump_cd--;
    if (g_swim_cd > 0) g_swim_cd--;
    if (g_fire_cd > 0) g_fire_cd--;

    /* 1. Check nearby exit pipes / doors leading to another area */
    StageEntrance *ents = Entrance::getEntranceBlock();
    u32 ent_cnt = Entrance::getEntranceCount();
    if (ents && ent_cnt > 0 && ent_cnt < 64) {
        for (u32 i = 0; i < ent_cnt; i++) {
            const StageEntrance &e = ents[i];
            if (e.flags & ENTRANCE_EXIT_ONLY) continue;
            if (e.id == Entrance::spawnEntranceID[0] && e.targetStageArea == 0) continue;
            if (e.targetStageArea == 0 && e.targetStageIndex == 0) continue;
            int ex = (int)e.x + 8;
            int ey = (int)e.y + 8;
            int dx = ex - px;
            int dy = ey - fy;
            if (dx >= -20 && dx <= 20 && dy >= -36 && dy <= 36) {
                if (e.type == ENTRANCE_PIPE_DOWN || e.type == ENTRANCE_MINI_PIPE_DOWN)
                    return PAD_KEY_DOWN;
                if (e.type == ENTRANCE_DOOR || e.type == ENTRANCE_INVISIBLE_DOOR)
                    return PAD_KEY_UP;
                if (e.type == ENTRANCE_PIPE_RIGHT || e.type == ENTRANCE_MINI_PIPE_RIGHT)
                    return PAD_KEY_RIGHT;
                if (e.type == ENTRANCE_PIPE_LEFT || e.type == ENTRANCE_MINI_PIPE_LEFT)
                    return PAD_KEY_LEFT;
                if (e.type == ENTRANCE_PIPE_UP || e.type == ENTRANCE_MINI_PIPE_UP)
                    return PAD_KEY_UP | PAD_BUTTON_B;
            }
        }
    }

    /* 2. Check if Mario is underwater (static TILE_WATER or dynamic Stage::liquidPosition) */
    uint32_t tb_body = tile_at(lay, px, fy - 10);
    int liquid_y = -(int)(Stage::liquidPosition[0] >> 12);
    int in_water = ((tb_body & TILE_WATER) != 0) ||
                   (Stage::liquidPosition[0] != 0 && fy >= liquid_y - 4);
    if (in_water) {
        uint16_t ds = PAD_KEY_RIGHT | PAD_BUTTON_Y;
        int wall_ahead = is_solid_wall(tile_at(lay, px + 18, fy - 10)) ||
                         is_solid_wall(tile_at(lay, px + 18, fy - 24));
        if (wall_ahead || g_swim_cd == 0) {
            ds |= PAD_BUTTON_B;
            g_swim_cd = wall_ahead ? 5 : 14;
        }
        return ds;
    }

    /* 3. Determine travel direction & stuck-recovery maneuver */
    int dir = 1; /* +1 = right, -1 = left */
    uint16_t ds = PAD_KEY_RIGHT | PAD_BUTTON_Y;
    int want_jump = 0;
    int jump_len = 20;

    if (g_stuck_frames >= 45) {
        int phase = (g_stuck_frames - 45) % 130;
        if (phase < 24) {
            /* Back up to get a running start */
            dir = -1;
            ds = PAD_KEY_LEFT | PAD_BUTTON_Y;
        } else if (phase < 64) {
            /* Sprint right + big jump */
            dir = 1;
            ds = PAD_KEY_RIGHT | PAD_BUTTON_Y;
            if (phase == 34 || phase == 50) { want_jump = 1; jump_len = 24; }
        } else if (phase < 106) {
            /* Wall-jump oscillation to climb high ledges/shafts */
            int sub = (phase - 64) % 21;
            if (sub < 10) {
                dir = 1; ds = PAD_KEY_RIGHT | PAD_BUTTON_Y;
                if (sub == 0) { want_jump = 1; jump_len = 14; }
            } else {
                dir = -1; ds = PAD_KEY_LEFT | PAD_BUTTON_Y;
                if (sub == 10) { want_jump = 1; jump_len = 14; }
            }
        } else {
            /* Try door/vine/pipe interaction */
            ds = PAD_KEY_RIGHT | ((phase & 4) ? PAD_KEY_UP : PAD_KEY_DOWN);
        }
    }

    /* 4. Tile lookahead: walls, steps, pipes, pits, spikes/lava */
    int on_ground = (vy >= -3 && vy <= 1) && (is_ground_tile(tile_at(lay, px, fy + 4)) ||
                                              is_ground_tile(tile_at(lay, px - 6, fy + 4)) ||
                                              is_ground_tile(tile_at(lay, px + 6, fy + 4)));

    /* Release jump immediately upon landing so chain-jumps across steps/pits work with 1-frame edge */
    if (on_ground && g_jump_hold > 0 && g_jump_hold < 18)
        g_jump_hold = 0;

    uint32_t t_wall1 = tile_at(lay, px + dir * 16, fy - 8);
    uint32_t t_wall2 = tile_at(lay, px + dir * 32, fy - 8);
    uint32_t t_head1 = tile_at(lay, px + dir * 16, fy - 24);
    uint32_t t_floor1 = tile_at(lay, px + dir * 14, fy + 6);
    uint32_t t_floor2 = tile_at(lay, px + dir * 28, fy + 6);

    /* Low 1-tile crouch gap (only when Big/Fire Mario) */
    if (on_ground && Game::playerPowerup[0] != 0 && !is_solid_wall(t_wall1) && is_solid_wall(t_head1)) {
        ds = (dir > 0 ? PAD_KEY_RIGHT : PAD_KEY_LEFT) | PAD_KEY_DOWN;
    }

    /* Wall / pipe / hazard ahead -> jump */
    if (is_solid_wall(t_wall1) || is_solid_wall(t_wall2) ||
        (t_wall1 & TILE_HARMFUL) || (t_floor1 & TILE_HARMFUL) || (t_floor2 & TILE_HARMFUL)) {
        want_jump = 1;
        jump_len = 22;
    }

    /* Early pit lookahead: check 14px and 28px ahead down to 84px below feet */
    int urgent_pit = 0;
    if (on_ground && (!is_ground_tile(t_floor1) || !is_ground_tile(t_floor2))) {
        int probe_x = !is_ground_tile(t_floor1) ? (px + dir * 14) : (px + dir * 28);
        int found_drop = 0;
        for (int dy = 20; dy <= 84; dy += 16) {
            if (is_ground_tile(tile_at(lay, probe_x, fy + dy))) {
                found_drop = 1;
                break;
            }
        }
        if (!found_drop) {
            want_jump = 1;
            urgent_pit = 1;
            jump_len = 24;
        }
    }

    /* 5. Live Enemy / Projectile Radar (ActiveCollider linked list) */
    int enemy_close = 0;
    int enemy_fire_range = 0;
    for (ActiveCollider *ac = ActiveCollider::listHead; ac != NULL; ac = ac->next) {
        if (ac->collisionState & ActiveCollider::DISABLED) continue;
        if (!ac->owner || ac->owner == (StageActor *)p0) continue;
        u8 grp = ac->config.group;
        if (grp != GROUP_ENTITY && grp != GROUP_CHASER && grp != GROUP_BULLET) continue;

        int ex = (int)((ac->owner->position.x + ac->config.rect.x) >> 12);
        int ey = -(int)((ac->owner->position.y + ac->config.rect.y) >> 12);
        int dx = (ex - px) * dir;
        int dy = ey - (fy - 8);
        if (dx >= -6 && dx <= 52 && dy >= -36 && dy <= 28) {
            enemy_close = 1;
            break;
        }
        if (dx > 28 && dx <= 110 && dy >= -24 && dy <= 24)
            enemy_fire_range = 1;
    }

    if (enemy_close) {
        g_enemies_seen++;
        want_jump = 1;
        jump_len = 18;
    }

    /* Fire Mario shoots fireballs at medium-range enemies */
    if (enemy_fire_range && Game::playerPowerup[0] == 2 && g_fire_cd == 0) {
        ds &= ~PAD_BUTTON_Y; /* release 1 frame -> next frame presses Y to shoot */
        g_fire_cd = 16;
    }

    /* 6. Jump execution with crisp 1-frame release edge */
    if (g_jump_hold > 0) {
        ds |= PAD_BUTTON_B;
        g_jump_hold--;
        if (vy < 0 && g_jump_hold > 3)
            g_jump_hold = 3; /* falling down: release soon so next landing jump fires cleanly */
    } else if (want_jump && (g_jump_cd == 0 || urgent_pit) && (on_ground || g_stuck_frames >= 70)) {
        ds |= PAD_BUTTON_B;
        g_jump_hold = jump_len;
        g_jump_cd = 1;
        g_jumps_cnt++;
    }

    return ds;
}

int psp_bot_poll(uint16_t *ds_buttons)
{
    if (!g_bot_active)
        return 0;

    uint16_t scene = Scene::currentSceneID;
    uint16_t ds = 0;

    if (scene == SCENE_STAGE) {
        ds = compute_stage_ai();
    } else {
        /* If we just left a stage (cleared or died), log summary */
        if (g_in_stage_active) {
            int cleared = (Game::getPlayerLives(0) >= 5);
            if (cleared) g_tour_cleared++;
            log_stage_summary(cleared ? "CLEARED" : "died/exited");
        }

        if (g_bot_mode == BOT_MODE_TOUR) {
            /* Start tour as soon as Title Screen (or World Map) is reached, or advance after stage exit */
            if (scene == SCENE_TITLE || scene == SCENE_WORLD_MAP) {
                g_menu_timer++;
                if (g_menu_timer >= 30) {
                    g_menu_timer = 0;
                    g_tour_started = 1;
                    launch_next_tour_stage();
                }
            } else {
                g_menu_timer = 0;
            }
        } else {
            /* PLAY mode: navigate Title -> File 1 -> World Map -> levels automatically */
            g_menu_timer++;
            if (scene == SCENE_TITLE) {
                if ((g_menu_timer % 45) == 0)
                    ds = PAD_BUTTON_A;
            } else if (scene == SCENE_WORLD_MAP) {
                int cycle = g_menu_timer % 90;
                if (cycle == 20) ds = PAD_KEY_RIGHT;
                else if (cycle == 55) ds = PAD_BUTTON_A;
            }
        }
    }

    if (ds_buttons) *ds_buttons = ds;
    return 1;
}

/* Plays the levels one after another with inputs that were found by searching in the game itself (tools/solver).
 * Active when L and R are held while the game starts, in development builds also when bot.txt (its settings) lies next to
 * EBOOT.PBP; the inputs are in bot_levels.txt (format: tools/solver/solver.cpp, write_level).
 * The game is the same from run to run once clocks, noise and the music's beat are out of it (psp_bot_active() in psp_sys.cpp
 * and ds_sound.cpp), so the inputs of each frame are enough. SELECT + START stops the bot.
 * The solver's build has this file too: there the level and the keys come from the search (tools/solver/sim.cpp).
 */
#include <pspkernel.h>
#include <pspctrl.h>
#include <pspiofilemgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Entity/Scene.hpp"
#include "Game/Game.hpp"
#include "Game/Stage.hpp"
#include "Math/Math.hpp"
#include "Player/Player.hpp"
#include "System/App.hpp"
#include "System/Save.hpp"
#include "PC/Port.hpp"
#include "psp_port.h"

#define CHECK_FRAMES 60     /* how often the player's position is compared with the one in the solver */

struct BotLevel {
    int group, stage, powerup;
    int area;               /* where it starts: only the solver looks at others than the first */
    const char *keys;       /* "<hex keys>*<frames> " and so on, to the end of the line */
    const char *checks;     /* "<x>,<y> ", fx32: before the keys of frame CHECK_FRAMES, 2 * CHECK_FRAMES and so on */
};

static int g_loaded = 0, g_active = 0, g_fast = 0;
static BotLevel g_level;
static int g_frame = -1;    /* of the stage's input; -1 before the stage runs */
static int g_launched = 0, g_idle = 0, g_won = 0;
static int g_done = 0, g_beaten = 0, g_total = 0;

#ifdef NSMB_SOLVER
extern "C" int sim_next_level(int *group, int *stage, int *powerup, int *area);
extern "C" uint32_t sim_keys(void); /* more than 16 bits: there are no more */
void psp_bot_init(const char *) { g_loaded = g_active = 1; }
static int next_level(void) { return sim_next_level(&g_level.group, &g_level.stage, &g_level.powerup, &g_level.area); }
static uint16_t level_keys(void) { return sim_keys(); }
static int keys_are_over(void) { return sim_keys() > 0xFFFF; }
static void check_position(void) {}
#else
static char *g_levels = NULL;       /* bot_levels.txt */
static const char *g_next = NULL;   /* the next level's line in it */
static char g_stages[1024];         /* bot.txt's list, with a space before and behind each; empty: all */
static const char *g_run = NULL;
static int g_run_left = 0, g_off_course = 0;
static uint16_t g_run_keys = 0;

static char *read_file(const char *base_dir, const char *name)
{
    char path[320];
    snprintf(path, sizeof(path), "%s%s", base_dir, name);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0)
        return NULL;
    int size = (int)sceIoLseek(fd, 0, PSP_SEEK_END);
    sceIoLseek(fd, 0, PSP_SEEK_SET);
    char *text = (char *)malloc(size + 1);
    int n = text ? sceIoRead(fd, text, size) : 0;
    sceIoClose(fd);
    if (text)
        text[n > 0 ? n : 0] = '\0';
    return text;
}

static const char *next_line(const char *p)
{
    while (*p && *p != '\n') p++;
    return *p ? p + 1 : p;
}

/* Three lines for each level: "<world>-<stage> <powerup>", its keys, its positions. */
static int next_level(void)
{
    while (*g_next) {
        const char *line = g_next;
        int world = 0, stage = 0, powerup = 0;
        if (sscanf(line, "%d-%d %d", &world, &stage, &powerup) != 3) {
            g_next = next_line(line);
            continue;
        }
        g_level.keys = next_line(line);
        g_level.checks = next_line(g_level.keys);
        g_next = next_line(g_level.checks);
        char name[24];
        snprintf(name, sizeof(name), " %d-%d ", world, stage);
        if (g_stages[0] && !strstr(g_stages, name))
            continue;
        g_level.group = world - 1;
        g_level.stage = stage - 1;
        g_level.powerup = powerup;
        g_run = g_level.keys;
        g_run_left = 0;
        g_off_course = 0;
        return 1;
    }
    return 0;
}

static uint16_t level_keys(void)
{
    while (g_run_left == 0) {
        char *end;
        g_run_keys = (uint16_t)strtoul(g_run, &end, 16);
        if (end == g_run || *end != '*')
            return 0;       /* the level is over: the game goes on by itself */
        g_run_left = strtoul(end + 1, &end, 10);
        g_run = *end == ' ' ? end + 1 : end;
    }
    g_run_left--;
    return g_run_keys;
}

/* The keys last until the level has ended. If it hasn't by then, it won't. */
static int keys_are_over(void)
{
    static int frames;
    frames = g_run_left == 0 && *g_run < ' ' ? frames + 1 : 0;
    return frames >= 300;
}

static void check_position(void)
{
    if (g_frame % CHECK_FRAMES != 0 || g_off_course || *g_level.checks < ' ')
        return;
    char *end;
    int x = strtol(g_level.checks, &end, 10), y = strtol(end + 1, &end, 10);
    g_level.checks = *end == ' ' ? end + 1 : end;
    const Player *player = Game::players[0];
    if (player && (player->position.x != x || player->position.y != y)) {
        g_off_course = 1;
        psp_log("BOT: W%d-%d is off course at frame %d: %d,%d instead of %d,%d\n", g_level.group + 1, g_level.stage + 1,
                g_frame, (int)player->position.x, (int)player->position.y, x, y);
    }
}

void psp_bot_init(const char *base_dir)
{
    SceCtrlData pad = {};
    sceCtrlPeekBufferPositive(&pad, 1);
    const uint32_t both = PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER;
    int held = (pad.Buttons & both) == both;
    g_active = 0;
#ifdef NSMB_RELEASE
    if (!held)
        return;
#endif
    char *text = read_file(base_dir, "bot.txt");
    if (!text && !held)
        return;
    g_fast = text && strstr(text, "fast") != NULL;
    const char *list = text ? strstr(text, "stages ") : NULL;
    if (list && strncmp(list + 7, "all", 3) != 0) {
        size_t n = 0;
        g_stages[n++] = ' ';
        for (list += 7; *list >= ' ' && n < sizeof(g_stages) - 2; list++)
            g_stages[n++] = *list;
        g_stages[n++] = ' ';
        g_stages[n] = '\0';
    }
    free(text);
    g_levels = read_file(base_dir, "bot_levels.txt");
    if (!g_levels) {
        psp_log("BOT: bot_levels.txt is missing\n");
        return;
    }
    g_loaded = 1;
    for (g_next = g_levels; next_level();)
        g_total++;
    g_next = g_levels;
    g_active = 1;
    psp_log("BOT: %d levels to play\n", g_total);
}
#endif

int psp_bot_active(void) { return g_active; }
int psp_bot_blank_save(void) { return g_loaded; }
int psp_bot_frame(void) { return g_frame; }
/* "fast": the game runs as fast as it can and shows only some of its frames. */
int psp_bot_skips_picture(void) { return g_active && g_fast && psp_frame_count() % 32 != 0; }

void psp_bot_stop(void)
{
    if (!g_active) return;
    g_active = 0;
    psp_log("BOT: stopped, %d of %d levels beaten\n", g_beaten, g_done);
}

void psp_bot_osd_text(char *out, size_t size)
{
    snprintf(out, size, "BOT %d/%d W%d-%d f=%d", g_done + 1, g_total, g_level.group + 1, g_level.stage + 1, g_frame);
}

/* The world map's note about the level the player is in: the game sets NODE_COMPLETED when it is beaten. */
static auto &level_flags(void)
{
    return Save::mainSave.nodeFlags[Save::mainSave.currentWorld][(u8)Save::mainSave.currentWorldmapNode];
}

static void launch(void)
{
    Game::reset();
    level_flags() &= ~MainSave::NODE_COMPLETED;
    Game::checkpointCollected = false;
    Game::setPlayerLives(0, 5);
    Game::loadLevel(SCENE_STAGE_INTRO, 0, g_level.group, g_level.stage, g_level.area, 0, 1, 0, 1, (s8)g_level.powerup, 0xFF,
                    Game::LOAD_WITH_OBJECTS, 1, 0xFF, 1, 0, 0xFFFFFFFFu);
    g_launched = 1;
    g_won = 0;
}

int psp_bot_poll(uint16_t *keys)
{
    *keys = 0;
    uint16_t scene = Scene::currentSceneID;
    int switching = (App::sleepControl & App::SWITCHING_SCENE) != 0;

    if (g_frame >= 0) {
        g_won |= (level_flags() & MainSave::NODE_COMPLETED) != 0;
        if (switching || scene == SCENE_STAGE) {
            check_position();
            *keys = level_keys();
            g_frame++;
            if (!switching && keys_are_over())
                Stage::exitLevel(Stage::EXIT_RETURN_TO_MAP);
            return 1;
        }
        g_done++;
        g_beaten += g_won;
        psp_log("BOT: W%d-%d %s after %d frames (%d of %d beaten)\n", g_level.group + 1, g_level.stage + 1,
                g_won ? "BEATEN" : "LOST", g_frame, g_beaten, g_done);
        g_frame = -1;
        g_launched = g_idle = 0;
        PC_reset(0);    /* the next level starts from the same state, whatever came before it */
    }
    if (g_launched) {
        if (scene == SCENE_STAGE && !switching) {
            Math::resetCounters();
            *keys = level_keys();
            g_frame = 1;
        }
    } else if ((scene == SCENE_TITLE || scene == SCENE_WORLD_MAP) && !switching) {
        if (++g_idle >= 30) {
            if (next_level())
                launch();
            else
                psp_bot_stop();
        }
    } else {
        g_idle = 0;
    }
    return 1;
}

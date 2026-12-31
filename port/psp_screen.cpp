/* Native PSP widescreen (480x272 = 16:9 -> 339 DS pixels wide) and single-screen
 * focus controller (mirrors replumbed/pc/screen/state.cpp & widescreen.cpp directly
 * against linked game symbols with zero double precision). */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "Entity/Scene.hpp"
#include "Game/Game.hpp"
#include "Game/Stage.hpp"
#include "Game/Task.hpp"
#include "Graphics/Fader.hpp"
#include "Graphics/Font.hpp"
#include "Graphics/OAM.hpp"
#include "Math/Math.hpp"
#include "Nitro/Os.hpp"
#include "System/App.hpp"
#include "PC/Link.hpp"
#include "PC/Port.hpp"
#include "PC/Values.hpp"
#include "PC/View.hpp"
#include "ds_gx3d.h"
#include "psp_ds_hw.hpp"
#include "psp_port.h"

/* PSP native screen: 480x272. Aspect = 480/272 = 1.7647059 -> 192 * 480/272 = 338.8235 DS px */
#define PSP_WIDE_PX     339.0f
#define PSP_ASPECT_FX   7228   /* lround(480.0f / 272.0f * 4096.0f) */
#define DS_ASPECT_43    0x1555 /* 4/3 in fx32 */

extern "C" {
extern fx32 PC_playerViewWidths[];
}

/* External game symbols (exact mangled names from decomp) */
namespace Minigame { struct Scene { static Scene* currentScene; u8 pad[12]; u16 id; }; }
struct OptionsMenu { static u8 step; };
/* Minigame/Scene.hpp's SCENE_FIRST and SCENE_MEMORY_MATCH: the menus between them are left only by touching their arrow. */
#define MINIGAME_FIRST_MENU 0x148
#define MINIGAME_FIRST_GAME 0x154

static PspScreenState g_state;
static uint32_t g_prev_cam_frames = 0;
static int g_cam_ran = 0;
static int32_t g_map_aspect = DS_ASPECT_43;

static inline void set_val(int idx, uint32_t v)
{
    if (idx >= 0 && idx < PC_VALUE_COUNT)
        PC_shared.values[idx] = v;
}

static inline uint32_t get_val(int idx)
{
    return (idx >= 0 && idx < PC_VALUE_COUNT) ? PC_shared.values[idx] : 0;
}

static void set_title_values(float shift, float beyond, int lower_wide)
{
    int left = (int)ceilf(shift);
    set_val(PC_SPRITE_LEFT, (uint32_t)(-left));
    set_val(PC_SPRITE_LEFT_SUB, lower_wide ? (uint32_t)(-left) : 0u);
    set_val(PC_SPRITE_RIGHT_SUB, lower_wide ? (uint32_t)(256 + left) : 256u);
    set_val(PC_INTRO_BEYOND, (uint32_t)(beyond > 0.0f ? (int)ceilf(beyond) : 0));
}

void psp_screen_init(void)
{
    memset(&g_state, 0, sizeof(g_state));
    float init_w = psp_tas_force_43() ? 256.0f : PSP_WIDE_PX;
    g_state.top_width = init_w;
    g_state.game_width = 256.0f;
    g_prev_cam_frames = 0;
    g_cam_ran = 0;
    g_map_aspect = DS_ASPECT_43;

    set_val(PC_VIEW_WIDTH, (uint32_t)(int32_t)(init_w * 4096.0f + 0.5f));
    set_val(PC_MAP_ASPECT, DS_ASPECT_43);
    set_val(PC_SPRITE_RIGHT, (uint32_t)init_w);
    set_val(PC_HUD_EXTRA, 0);
    set_val(PC_TEXT_SHIFT, 0);
    set_val(PC_TILE_COLUMNS, psp_tas_force_43() ? 20u : 28u);
    set_val(PC_HUD_PIECES, 0);
    set_val(PC_AUTOSAVE, 1);
    set_val(PC_MODELS, 0);
    set_title_values(0.0f, 0.0f, 0);
}

void psp_screen_after_frame(void)
{
    uint16_t scene = Scene::currentSceneID;
    int both_screens = 0;
    int bottom_menu = 0;
    int back_arrow = 0;

    if (App::bootTarget == App::BOOT_MINIGAMES) {
        both_screens = 1;
        const Minigame::Scene *menu = Minigame::Scene::currentScene;
        back_arrow = menu && menu->id > MINIGAME_FIRST_MENU && menu->id < MINIGAME_FIRST_GAME;
    } else {
        uint16_t left = OAM::objSlotsLeftSub;
        int sub_sprites = (left <= 128) ? (128 - (int)left) : 0;
        int menu_scene = (scene == SCENE_TITLE || scene == SCENE_VS_MENU ||
                          scene == SCENE_VS_CONNECT || scene == 7 ||
                          scene == SCENE_FILE_CORRUPTED || scene == SCENE_SOUND_TEST);
        bottom_menu = menu_scene && (sub_sprites > 0 || scene == SCENE_VS_CONNECT || scene == SCENE_VS_MENU);
        /* Its error text is on the upper screen, the lower one is empty then. */
        if (scene == SCENE_VS_CONNECT && PC_message == PC_MESSAGE_INTERRUPTED)
            bottom_menu = 0;
        if (scene == SCENE_TITLE) {
            uint32_t v = get_val(PC_OUT_TITLE_MENU);
            if (v && (int8_t)(v & 0xFF) > 0)
                bottom_menu = 1;
        }
        int paused = (scene == SCENE_STAGE) && ((Stage::actorFreezeFlag & 0x80) != 0);
        g_state.paused = (uint8_t)paused;
        /* Options menu on bottom screen when paused or on world map */
        uint8_t step = OptionsMenu::step;
        if ((paused || scene == SCENE_WORLD_MAP) && step > (paused ? 1 : 2) && step < 10)
            bottom_menu = 1;
    }

    int in_level = (scene == SCENE_STAGE);
    uint32_t cam_frames = get_val(PC_OUT_CAMERA_FRAMES);
    if (!in_level) g_cam_ran = 0;
    else if (cam_frames != g_prev_cam_frames) g_cam_ran = 1;
    g_prev_cam_frames = cam_frames;
    int drawn = in_level && g_cam_ran;

    int force_43 = psp_tas_force_43();
    int on_map = (scene == SCENE_WORLD_MAP);
    float map_width = (on_map && !force_43 && g_map_aspect != DS_ASPECT_43)
                      ? ((float)g_map_aspect * (192.0f / 4096.0f))
                      : 256.0f;
    g_map_aspect = (on_map && !force_43) ? PSP_ASPECT_FX : DS_ASPECT_43;
    set_val(PC_MAP_ASPECT, (uint32_t)g_map_aspect);

    int on_title = (scene == SCENE_TITLE);
    int32_t title_seen = (int32_t)get_val(PC_OUT_TITLE_WIDTH);
    float title_width = (on_title && !force_43 && title_seen > 0x100000) ? ((float)title_seen * (1.0f / 4096.0f)) : 256.0f;
    int options = (in_level || on_map) && bottom_menu;
    int versus = scene == SCENE_VS_CONNECT || (bottom_menu && scene == SCENE_VS_MENU);
    int results = (scene == SCENE_VS_RESULT);

    float width = force_43 ? 256.0f : PSP_WIDE_PX;
    set_val(PC_VIEW_WIDTH, (uint32_t)(int32_t)(width * 4096.0f + 0.5f));
    set_val(PC_TILE_COLUMNS, force_43 ? 20u : 28u);
    float shift = (on_title || options || versus || results) ? ((width - 256.0f) * 0.5f) : 0.0f;

    g_state.scene = scene;
    g_state.bottom_focus = (uint8_t)bottom_menu;
    g_state.both_screens = (uint8_t)both_screens;
    g_state.in_level = (uint8_t)drawn;
    g_state.top_shift = shift;
    g_state.top_width = (drawn || on_title || options || versus || results) ? width : map_width;
    g_state.game_width = drawn ? width : (on_title ? title_width : map_width);
    g_state.narrow_layers = (versus && scene == SCENE_VS_MENU) ? 0x512u : 0u;
    g_state.hud_slide = (int)(int32_t)get_val(PC_OUT_HUD_SLIDE);

    set_title_values((on_title || versus) ? shift : 0.0f,
                     (title_width - 256.0f) * 0.5f,
                     (on_title && bottom_menu) || versus);
    if (options)
        set_val(PC_SPRITE_RIGHT_SUB, (uint32_t)(256 + (int)ceilf(shift)));
    set_val(PC_SPRITE_RIGHT, (uint32_t)(int)ceilf(on_title ? (width - shift) : width));
    set_val(PC_TEXT_SHIFT, (drawn || on_map) ? (uint32_t)(int)((width - 256.0f) * 0.5f + 0.5f) : 0u);
    set_val(PC_HUD_EXTRA,  (drawn || on_map) ? (uint32_t)(int)((width - 256.0f) + 0.5f) : 0u);

    static uint16_t s_prev_scene = 0xFFFF;
    static int s_prev_bot = -1;
    static int s_prev_drawn = 0;
    if (scene != s_prev_scene || bottom_menu != s_prev_bot) {
        const Ds3dScene *sc3d = psp_gx3d_get_scene();
        uint32_t dc0 = *(const volatile uint32_t *)(g_ds_io + 0x00);
        uint32_t dc1 = *(const volatile uint32_t *)(g_ds_io + 0x1000);
        psp_log("SCENE: %u -> %u | bot=%d both=%d lvl=%d | dcA=%08x dcB=%08x | 3d=%u/%u\n",
                (unsigned)s_prev_scene, (unsigned)scene, bottom_menu, both_screens, drawn,
                (unsigned)dc0, (unsigned)dc1,
                sc3d ? (unsigned)sc3d->num_draws : 0u,
                sc3d ? (unsigned)sc3d->num_verts : 0u);
        if (scene != s_prev_scene)
            psp_tas_on_scene(scene, 0);
        s_prev_scene = scene;
        s_prev_bot = bottom_menu;
    }
    if (drawn && !s_prev_drawn)
        psp_tas_on_scene(scene, 1);
    s_prev_drawn = drawn;

    psp_input_set_touch_mode(bottom_menu, both_screens, back_arrow);
}

const PspScreenState *psp_screen_state(void)
{
    return &g_state;
}

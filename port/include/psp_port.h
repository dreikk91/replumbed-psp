#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NSMB_PSP_BUILD_NUM 11

/* Nitro OSThread stacks are carved out of the PSP main thread's own stack: the firmware switches the
 * console off when a system call is made with $sp outside the calling thread's stack (PPSSPP does not check). */
#define PSP_NITRO_STACK_COUNT 24
#define PSP_NITRO_STACK_KB    48
#define PSP_MAIN_OWN_STACK_KB 128
#define PSP_MAIN_STACK_KB     (PSP_MAIN_OWN_STACK_KB + PSP_NITRO_STACK_COUNT * PSP_NITRO_STACK_KB)

/* Threads start with the FPU invalid/div0/overflow traps on (FCR31 = 0xE00), an unhandled exception on hardware.
 * Clear causes and enables, flush denormals to zero. Call first in every thread that uses floats. */
static inline void psp_fpu_disable_traps(void)
{
    __asm__ volatile("ctc1 %0, $31" : : "r"(1u << 24));
}

/* Core PSP logging, clock, lifecycle (psp_main.c) */
void psp_log(const char *fmt, ...);
const char *psp_base_dir(void);
int psp_is_ppsspp(void);
int psp_is_running(void);
int psp_cpu_mhz(void);
uint32_t psp_frame_count(void);
void psp_ge_request_shot(void); /* PSPLink tests: save the next rendered frame to host0: */
void psp_note_frame(void);

/* ROM & asset loader (psp_rom.cpp) */
int  psp_rom_init(const char *base_dir);
void psp_rom_shutdown(void);
int  psp_rom_read(uint32_t offset, void *dst, uint32_t size);
uint32_t psp_rom_size(void);
const uint8_t *psp_rom_header(void);
int  psp_rom_overlay_info(uint32_t id, void *out_info);
int  psp_rom_load_pc_assets(void);

/* Save backup (psp_save.cpp) */
void psp_save_init(const char *base_dir);
void psp_save_shutdown(void);
void psp_save_tick(void);
int  psp_save_read(uint32_t offset, void *dst, uint32_t size);
int  psp_save_write(uint32_t offset, const void *src, uint32_t size);

/* Input & Touch (psp_input.cpp) */
void psp_input_init(void);
void psp_input_poll(void);
void psp_input_set_touch_mode(int bottom_menu, int both_screens);
void psp_input_get_cursor(int *x, int *y, int *visible, int *pressed);
int  psp_input_sub_peek(void);
int  psp_input_osd_enabled(void);

/* Modules & game start (psp_sys.cpp) */
void psp_sys_snapshot_initial_data(void);
void psp_sys_start_game(void);
void psp_sys_vblank_step(void);
void psp_audio_reset(void);
void psp_vram_reset(void);

/* DS 3D Geometry Engine (ds_gx3d.cpp) */
void psp_gx3d_init(void);
void psp_gx_fifo_send(const uint32_t *words, uint32_t count);
void psp_gx3d_swap_buffers(uint32_t sort_mode, uint32_t buffer_mode);
void psp_gx3d_get_clip_mtx(void *out_mtx44);
void psp_gx3d_get_vec_mtx(void *out_mtx33);

/* Native PSP GE Renderer (ge_render.c, ge_2d.c, ge_3d.c) */
void psp_ge_init(void);
void psp_ge_shutdown(void);
void psp_ge_render_frame(void);

/* Widescreen / single-screen state (psp_screen.cpp) */
typedef struct {
    uint16_t scene;
    uint8_t  bottom_focus;
    uint8_t  both_screens;
    uint8_t  in_level;
    uint8_t  paused;
    float    top_width;
    float    game_width;
    float    top_shift;
    uint32_t narrow_layers;
    int      hud_slide;
} PspScreenState;

void psp_screen_init(void);
void psp_screen_after_frame(void);
const PspScreenState *psp_screen_state(void);

/* Native PSP Nitro Sound Engine (ds_sound.cpp, psp_audio.c) */
void psp_audio_init(void);
void psp_audio_shutdown(void);
void psp_snd_submit_commands(void *head_cmd);
void psp_snd_notify(void);

/* Wide level terrain reader (psp_level.cpp) */
typedef struct {
    int      active;
    int      bg;
    uint16_t cam_x;
    uint16_t cam_y;
    uint16_t scroll_x;
    uint16_t scroll_y;
    uint8_t  chunk_table[512];
    const uint16_t *chunks[256];
    const uint16_t *tile_cells;
    uint32_t tile_count;
    const uint32_t *tile_frame; /* tile_cells[t] is valid when tile_frame[t] == frame, else call psp_level_resolve_tile */
    uint32_t frame;
    int      loop_mask;
} PspLevelTerrain;

int psp_level_read_terrain(PspLevelTerrain *out);
void psp_level_resolve_tile(uint32_t t);

/* Frame-locked DS TAS movie player (psp_tas.cpp) */
void psp_tas_init(const char *base_dir);
int  psp_tas_active(void);
int  psp_tas_force_43(void);
int  psp_tas_blank_save(void);
uint32_t psp_tas_frame(void);
void psp_tas_stop(void);
void psp_tas_on_scene(uint16_t scene_id, int is_level_start);
void psp_tas_pre_poll(void);
int  psp_tas_poll(uint16_t *ds_buttons, int *tx, int *ty, int *touch_down);
void psp_tas_get_rtc(int *year, int *month, int *day, int *hour, int *min, int *sec);

/* Plays the levels with the inputs that tools/solver found (psp_bot.cpp). Release builds have no bot. */
#ifdef NSMB_RELEASE
#define psp_bot_init(base_dir)      ((void)(base_dir))
#define psp_bot_active()            0
#define psp_bot_blank_save()        0
#define psp_bot_stop()              ((void)0)
#define psp_bot_poll(ds_buttons)    ((void)(ds_buttons), 0)
#define psp_bot_skips_picture()     0
#define psp_bot_osd_text(out, sz)   ((void)(sz), (void)((out)[0] = 0))
#else
void psp_bot_init(const char *base_dir);
int  psp_bot_active(void);
int  psp_bot_blank_save(void);
void psp_bot_stop(void);
int  psp_bot_poll(uint16_t *ds_buttons);
int  psp_bot_frame(void);
int  psp_bot_skips_picture(void);
void psp_bot_osd_text(char *out, size_t sz);
#endif

#ifdef __cplusplus
}
#endif

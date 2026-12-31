/* Native PSP controller + touchscreen emulation for DS PAD and TP libraries.
 * Button layout matches Nintendo DS face layout on PSP:
 *   Circle   -> DS A (Confirm / Jump)
 *   Cross    -> DS B (Cancel / Jump / Run)
 *   Triangle -> DS X (Run / Fire)
 *   Square   -> DS Y (Run / Fire)
 *   D-Pad / Analog Stick -> DS D-Pad
 * Minigames: D-Pad / Analog Stick move the pointer, Circle or R touches, Cross goes back (in a game: pause),
 *   L, Triangle or Square blow into the microphone.
 *   L / R    -> DS L / R. Hold Select, then L: the lower screen and back (the stick moves the pointer, R touches);
 *   hold Select, then R: the OSD
 */
#include <pspctrl.h>
#include <pspiofilemgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Nitro/Mic.hpp"
#include "Nitro/Pad.hpp"
#include "psp_ds_hw.hpp"
#include "psp_port.h"

static uint16_t g_keyinput = 0x03FF; /* active-low bits 0..9 */
static uint16_t g_xy_buf   = 0x2C00; /* active-low bits 10,11,13 */
static uint32_t g_prev_buttons = 0;

static void input_self_test(void);

/* Touch state for TP_* */
static int g_touch_mode_bottom = 0;
static int g_touch_mode_both   = 0;
static int g_back_arrow = 0;     /* a minigame menu with an arrow to touch for going back */
static int g_blowing = 0;
static float g_cursor_x = 128.0f;
static float g_cursor_y = 96.0f;
static int g_cursor_visible = 0;
static int g_touch_down = 0;
static int g_sub_peek = 0;
static int g_osd_enabled = 1;

static TPData *g_tp_ring = NULL;
static uint16_t g_tp_count = 0;
static int32_t g_tp_latest = 0;

void psp_input_init(void)
{
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    g_keyinput = 0x03FF;
    g_xy_buf = 0x2C00;
    g_prev_buttons = 0;
    g_cursor_x = 128.0f;
    g_cursor_y = 96.0f;
    g_cursor_visible = 0;
    g_touch_down = 0;
    input_self_test();
}

void psp_input_set_touch_mode(int bottom_menu, int both_screens, int back_arrow)
{
    g_back_arrow = back_arrow;
    g_touch_mode_bottom = bottom_menu;
    g_touch_mode_both = both_screens;
    g_cursor_visible = both_screens || g_sub_peek;
}

void psp_input_get_cursor(int *x, int *y, int *visible, int *pressed)
{
    if (x) *x = (int)g_cursor_x;
    if (y) *y = (int)g_cursor_y;
    if (visible) *visible = g_cursor_visible;
    if (pressed) *pressed = g_touch_down;
}

int psp_input_sub_peek(void) { return g_sub_peek; }
int psp_input_osd_enabled(void) { return g_osd_enabled; }

static float clamp(float v, float most)
{
    return v < 0.0f ? 0.0f : v > most ? most : v;
}

/* The DS samples the touch screen four times a frame, and the game wants three of these to agree. */
#define TOUCH_SAMPLES_PER_FRAME 4

static void sample_touch(float x, float y)
{
    if (!g_tp_ring || g_tp_count == 0)
        return;
    for (int i = 0; i < TOUCH_SAMPLES_PER_FRAME; i++) {
        g_tp_latest = (g_tp_latest + 1) % (int32_t)g_tp_count;
        TPData *d = &g_tp_ring[g_tp_latest];
        d->x = g_touch_down ? (uint16_t)((int)x << 4) : 0;
        d->y = g_touch_down ? (uint16_t)((int)y << 4) : 0;
        d->touch = (uint16_t)(g_touch_down ? 1 : 0);
        d->validity = 0;
    }
}

static void apply_pad(const SceCtrlData &pad)
{
    uint32_t b = pad.Buttons;
    uint32_t pressed = b & ~g_prev_buttons;
    g_prev_buttons = b;

    /* Hotkeys: L+SELECT toggles sub-screen peek; R+SELECT toggles FPS/profiler OSD. */
    if ((b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_LTRIGGER))
        g_sub_peek ^= 1;
    if ((b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_RTRIGGER))
        g_osd_enabled ^= 1;

    int ax = (int)pad.Lx - 128;
    int ay = (int)pad.Ly - 128;

    uint16_t ds = 0;
    if (b & PSP_CTRL_CIRCLE)   ds |= PAD_BUTTON_A;
    if (b & PSP_CTRL_CROSS)    ds |= PAD_BUTTON_B;
    if (b & PSP_CTRL_TRIANGLE) ds |= PAD_BUTTON_X;
    if (b & PSP_CTRL_SQUARE)   ds |= PAD_BUTTON_Y;
    if (b & PSP_CTRL_START)    ds |= PAD_BUTTON_START;
    if ((b & PSP_CTRL_SELECT) && !(b & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)))
        ds |= PAD_BUTTON_SELECT;
    if (b & PSP_CTRL_LTRIGGER) ds |= PAD_BUTTON_L;
    if (b & PSP_CTRL_RTRIGGER) ds |= PAD_BUTTON_R;

    if (b & PSP_CTRL_UP)    ds |= PAD_KEY_UP;
    if (b & PSP_CTRL_DOWN)  ds |= PAD_KEY_DOWN;
    if (b & PSP_CTRL_LEFT)  ds |= PAD_KEY_LEFT;
    if (b & PSP_CTRL_RIGHT) ds |= PAD_KEY_RIGHT;

    float touch_x = g_cursor_x, touch_y = g_cursor_y;
    if (g_touch_mode_both) {
        if (ax < -24 || ax > 24) g_cursor_x += (float)ax * 0.032f;
        if (ay < -24 || ay > 24) g_cursor_y += (float)ay * 0.032f;
        g_cursor_x += (float)(((ds & PAD_KEY_RIGHT) != 0) - ((ds & PAD_KEY_LEFT) != 0)) * 2.8f;
        g_cursor_y += (float)(((ds & PAD_KEY_DOWN) != 0) - ((ds & PAD_KEY_UP) != 0)) * 2.8f;
        g_cursor_x = clamp(g_cursor_x, 255.0f);
        g_cursor_y = clamp(g_cursor_y, 191.0f);
        g_touch_down = (b & (PSP_CTRL_CIRCLE | PSP_CTRL_RTRIGGER)) != 0;
        g_blowing = (b & (PSP_CTRL_LTRIGGER | PSP_CTRL_TRIANGLE | PSP_CTRL_SQUARE)) != 0;
        if (g_back_arrow && !g_touch_down && (b & PSP_CTRL_CROSS)) {
            g_touch_down = 1;
            touch_x = 236.0f;
            touch_y = 171.0f;
            ds &= ~PAD_BUTTON_B;
        } else {
            touch_x = g_cursor_x;
            touch_y = g_cursor_y;
        }
        /* What the pointer takes is not for the game: A would pause it. */
        ds &= PAD_BUTTON_B | PAD_BUTTON_START | PAD_BUTTON_SELECT;
    } else {
        /* Analog stick mirrors D-pad during platforming and menus. */
        if (ax < -42) ds |= PAD_KEY_LEFT;
        if (ax >  42) ds |= PAD_KEY_RIGHT;
        if (ay < -42) ds |= PAD_KEY_UP;
        if (ay >  42) ds |= PAD_KEY_DOWN;
        g_touch_down = 0;
        g_blowing = 0;
        /* In sub-screen peek mode, analog + R can touch bottom screen (e.g. stored item). */
        if (g_sub_peek) {
            g_cursor_visible = 1;
            if (ax < -24 || ax > 24) g_cursor_x += (float)ax * 0.032f;
            if (ay < -24 || ay > 24) g_cursor_y += (float)ay * 0.032f;
            touch_x = g_cursor_x = clamp(g_cursor_x, 255.0f);
            touch_y = g_cursor_y = clamp(g_cursor_y, 191.0f);
            if (b & PSP_CTRL_RTRIGGER) g_touch_down = 1;
        } else {
            g_cursor_visible = 0;
        }
    }

    /* DS active-low encoding: bit=0 means pressed. */
    uint16_t inv = (uint16_t)((~ds) & PAD_ALL_MASK);
    g_keyinput = inv & 0x03FFu;
    g_xy_buf = inv & 0x2C00u; /* X, Y, debug only: PAD_Read ORs this with KEYINPUT, where 0x0040 is UP */

    /* Update TP auto-sampling ring buffer if active. */
    sample_touch(touch_x, touch_y);
}

/* The microphone of Balloon Racing: silence, or while a button is held what BlowDetector.cpp takes for wind (as in
 * upstream's pc/frontend/platform.cpp): as loud as can be, short waves of 5 samples and now and then one of 32. */
static uint8_t *g_mic_buffer = NULL;
static uint32_t g_mic_size = 0, g_mic_at = 0, g_mic_wave = 0;
static uint8_t g_mic_silence = 0;

static void sample_microphone(void)
{
    if (!g_mic_buffer)
        return;
    for (int i = 0; i < 8000 / 60; i++) {
        int high = g_mic_wave < 32 ? g_mic_wave < 16 : (g_mic_wave - 32) % 5 < 3;
        g_mic_wave = (g_mic_wave + 1) % 640;
        g_mic_buffer[g_mic_at] = (uint8_t)((!g_blowing ? 0 : high ? 127 : -127) + g_mic_silence);
        g_mic_at = (g_mic_at + 1) % g_mic_size;
    }
}

struct InputCheck {
    const char *name;
    uint32_t psp;
    unsigned char lx, ly;
    uint16_t ds;
};
static const InputCheck kInputChecks[] = {
    { "CIRCLE",   PSP_CTRL_CIRCLE,   128, 128, PAD_BUTTON_A },
    { "CROSS",    PSP_CTRL_CROSS,    128, 128, PAD_BUTTON_B },
    { "TRIANGLE", PSP_CTRL_TRIANGLE, 128, 128, PAD_BUTTON_X },
    { "SQUARE",   PSP_CTRL_SQUARE,   128, 128, PAD_BUTTON_Y },
    { "START",    PSP_CTRL_START,    128, 128, PAD_BUTTON_START },
    { "SELECT",   PSP_CTRL_SELECT,   128, 128, PAD_BUTTON_SELECT },
    { "L",        PSP_CTRL_LTRIGGER, 128, 128, PAD_BUTTON_L },
    { "R",        PSP_CTRL_RTRIGGER, 128, 128, PAD_BUTTON_R },
    { "UP",       PSP_CTRL_UP,       128, 128, PAD_KEY_UP },
    { "DOWN",     PSP_CTRL_DOWN,     128, 128, PAD_KEY_DOWN },
    { "LEFT",     PSP_CTRL_LEFT,     128, 128, PAD_KEY_LEFT },
    { "RIGHT",    PSP_CTRL_RIGHT,    128, 128, PAD_KEY_RIGHT },
    { "STICK-UP",    0, 128, 0,   PAD_KEY_UP },
    { "STICK-DOWN",  0, 128, 255, PAD_KEY_DOWN },
    { "STICK-LEFT",  0, 0,   128, PAD_KEY_LEFT },
    { "STICK-RIGHT", 0, 255, 128, PAD_KEY_RIGHT },
};
static const int kInputCheckCount = (int)(sizeof(kInputChecks) / sizeof(kInputChecks[0]));

/* Feeds every button through the mapping and reads it back the way the game does (PAD_Read). */
static void input_self_test(void)
{
    int ok = 0;
    SceCtrlData pad;
    for (int i = 0; i < kInputCheckCount; i++) {
        const InputCheck &c = kInputChecks[i];
        memset(&pad, 0, sizeof(pad));
        pad.Lx = pad.Ly = 128;
        apply_pad(pad);
        uint16_t idle = PAD_Read();
        pad.Buttons = c.psp;
        pad.Lx = c.lx;
        pad.Ly = c.ly;
        apply_pad(pad);
        uint16_t got = PAD_Read();
        if (idle == 0 && got == c.ds)
            ok++;
        else
            psp_log("INPUT: self-test %s FAILED: idle=%04x got=%04x want=%04x\n", c.name, idle, got, c.ds);
    }
    memset(&pad, 0, sizeof(pad));
    pad.Lx = pad.Ly = 128;
    apply_pad(pad);
    psp_log("INPUT: self-test %d/%d\n", ok, kInputCheckCount);
}

/* PSPLink sessions only (host0:): logs the first real press of every button and what the game reads for it. */
static void log_first_presses(const SceCtrlData &pad)
{
    static uint32_t seen = 0;
    if (strncmp(psp_base_dir(), "host", 4) != 0)
        return;
    for (int i = 0; i < kInputCheckCount; i++) {
        const InputCheck &c = kInputChecks[i];
        int down = c.psp ? (pad.Buttons & c.psp) != 0
                         : (c.lx == 0 && pad.Lx < 40) || (c.lx == 255 && pad.Lx > 215) ||
                           (c.ly == 0 && pad.Ly < 40) || (c.ly == 255 && pad.Ly > 215);
        if (!down || (seen & (1u << i)))
            continue;
        seen |= 1u << i;
        uint16_t got = PAD_Read();
        psp_log("INPUT: pressed %s -> game reads %04x %s (%d/%d seen, stick %d,%d)\n", c.name, got,
                (got & c.ds) ? "OK" : "MISSING", __builtin_popcount(seen), kInputCheckCount, pad.Lx, pad.Ly);
    }
}

/* PSPLink sessions only (host0:): input_script.txt holds "<frame> <pad bits in hex> <frames held>" lines, so that
 * two builds can be measured on exactly the same play-through. Real buttons still work on top of it.
 * Pad bits "ffffffff" save the frame as shot_<frame>.raw instead (512x272, 16-bit 565). */
static uint32_t scripted_buttons(void)
{
    static int count = -1;
    static uint32_t from[128], held[128], bits[128];
    if (count < 0) {
        count = 0;
        char path[300];
        static char text[4096];
        snprintf(path, sizeof(path), "%sinput_script.txt", psp_base_dir());
        SceUID fd = strncmp(path, "host", 4) == 0 ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
        if (fd >= 0) {
            int n = sceIoRead(fd, text, sizeof(text) - 1);
            sceIoClose(fd);
            text[n > 0 ? n : 0] = '\0';
            for (char *p = text, *end; count < 128; count++) {
                from[count] = strtoul(p, &end, 10);
                if (end == p) break;
                bits[count] = strtoul(end, &p, 16);
                held[count] = strtoul(p, &p, 10);
            }
            psp_log("INPUT: script with %d steps\n", count);
        }
    }
    uint32_t b = 0, now = psp_frame_count();
    for (int i = 0; i < count; i++)
        if (now >= from[i] && now < from[i] + held[i]) {
            if (bits[i] == 0xFFFFFFFFu) psp_ge_request_shot();
            else b |= bits[i];
        }
    return b;
}

void psp_input_poll(void)
{
    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    sceCtrlPeekBufferPositive(&pad, 1);

    if (psp_tas_active()) {
        uint32_t b = pad.Buttons;
        uint32_t pressed = b & ~g_prev_buttons;
        g_prev_buttons = b;
        if ((b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_RTRIGGER))
            g_osd_enabled ^= 1;
        if ((b & (PSP_CTRL_SELECT | PSP_CTRL_START)) == (PSP_CTRL_SELECT | PSP_CTRL_START)) {
            psp_tas_stop();
        } else {
            psp_tas_pre_poll();
            uint16_t ds = 0;
            int tx = 0, ty = 0, td = 0;
            if (psp_tas_poll(&ds, &tx, &ty, &td)) {
                uint16_t inv = (uint16_t)((~ds) & PAD_ALL_MASK);
                g_keyinput = inv & 0x03FFu;
                g_xy_buf = inv & 0x2C00u;
                g_cursor_x = (float)tx;
                g_cursor_y = (float)ty;
                g_touch_down = td;
                g_cursor_visible = td;
                if (g_tp_ring && g_tp_count > 0) {
                    g_tp_latest = (g_tp_latest + 1) % (int32_t)g_tp_count;
                    TPData *d = &g_tp_ring[g_tp_latest];
                    d->x = td ? (uint16_t)(tx << 4) : 0;
                    d->y = td ? (uint16_t)(ty << 4) : 0;
                    d->touch = (uint16_t)(td ? 1 : 0);
                    d->validity = 0;
                }
                return;
            }
        }
    }

    if (psp_bot_active()) {
        uint32_t b = pad.Buttons;
        uint32_t pressed = b & ~g_prev_buttons;
        g_prev_buttons = b;
        if ((b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_RTRIGGER))
            g_osd_enabled ^= 1;
        if ((b & (PSP_CTRL_SELECT | PSP_CTRL_START)) == (PSP_CTRL_SELECT | PSP_CTRL_START)) {
            psp_bot_stop();
        } else {
            uint16_t ds = 0;
            if (psp_bot_poll(&ds)) {
                uint16_t inv = (uint16_t)((~ds) & PAD_ALL_MASK);
                g_keyinput = inv & 0x03FFu;
                g_xy_buf = inv & 0x2C00u;
                g_touch_down = 0;
                g_cursor_visible = 0;
                return;
            }
        }
    }

    pad.Buttons |= scripted_buttons();
    apply_pad(pad);
    sample_microphone();
    log_first_presses(pad);
}

extern "C" {

u16 psp_pad_keyinput_read(void) { return g_keyinput; }
u16 psp_pad_xy_read(void) { return g_xy_buf; }

void MIC_Init() { g_mic_buffer = NULL; }

MICResult MIC_StartAutoSampling(const MICAutoParam *param)
{
    /* The game only records 8-bit samples. */
    g_mic_buffer = param->size > 0 ? (uint8_t *)param->buffer : NULL;
    g_mic_size = param->size;
    g_mic_at = g_mic_wave = 0;
    g_mic_silence = param->type == MIC_SAMPLING_TYPE_8BIT ? 128 : 0;
    if (g_mic_buffer)
        memset(g_mic_buffer, g_mic_silence, g_mic_size);
    return MIC_RESULT_SUCCESS;
}

MICResult MIC_StopAutoSampling()
{
    g_mic_buffer = NULL;
    return MIC_RESULT_SUCCESS;
}

/* Never NULL while it records: the game looks at what is before this address. */
void *MIC_GetLastSamplingAddress() { return g_mic_buffer ? g_mic_buffer + g_mic_at : NULL; }

/* Nitro TP (Touch Panel) native implementation */
void TP_Init()
{
    g_tp_ring = NULL;
    g_tp_count = 0;
    g_tp_latest = 0;
}

BOOL TP_GetUserInfo(TPCalibrateParam *calibration)
{
    if (calibration) {
        calibration->x0 = 0;
        calibration->y0 = 0;
        calibration->xDotSize = 16;
        calibration->yDotSize = 16;
        calibration->dummy[0] = 0;
        calibration->dummy[1] = 0;
    }
    return 1;
}

void TP_SetCalibrateParam(const TPCalibrateParam *calibration)
{
    (void)calibration;
}

void TP_RequestAutoSamplingStartAsync(u16 vcount, u16 frequency, TPData *samples, u16 count)
{
    (void)vcount;
    (void)frequency;
    g_tp_ring = samples;
    g_tp_count = count;
    g_tp_latest = 0;
    if (samples && count > 0)
        memset(samples, 0, sizeof(TPData) * count);
}

void TP_WaitBusy(u32 commands) { (void)commands; }
u32 TP_CheckError(u32 commands) { (void)commands; return 0; }
s32 TP_GetLatestIndexInAuto() { return g_tp_latest; }

void TP_GetCalibratedPoint(TPData *point, const TPData *raw)
{
    if (!point || !raw)
        return;
    point->x = raw->x >> 4;
    point->y = raw->y >> 4;
    point->touch = raw->touch;
    point->validity = raw->validity;
}

} /* extern "C" */

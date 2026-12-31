/* Native PSP DS VRAM Bank Manager, GX 2D/G2 helpers, and Palette/OAM/Texture loaders.
 * Implements all GX_SetBankFor*, GX_ResetBankFor*, GX_DisableBankFor*, GX_Load*, GXS_Load*,
 * G2_GetBG*Ptr, G2S_GetBG*Ptr, G2x_SetBGyAffine_, G2x_SetBlend*, GX_SetGraphicsMode, etc.
 * Direct pointer reads/writes into g_ds_vram_*, g_ds_pltt, g_ds_oam run at native MIPS speed. */
#include <stdint.h>
#include <string.h>
#include "Nitro/Gx.hpp"
#include "Nitro/GxInternal.hpp"
#include "Nitro/Mi.hpp"
#include "psp_ds_hw.hpp"
#include "psp_port.h"

extern "C" {

GXVRamBanks GXi_Banks;
u16 GXi_VRamLockID = 0;
s32 GXi_DmaChannel = 3;
u16 GXi_DispMode = 0;
u16 GXi_IsDispOn = 1;

void OSi_InitVramExclusive() {}
void OSi_UnlockVram(u16, u16) {}

/* Physical DS VRAM bank sizes (A..I = 656 KB total) */
static u32 bank_size(s32 banks)
{
    u32 sz = 0;
    if (banks & GX_VRAM_A) sz += 0x20000;
    if (banks & GX_VRAM_B) sz += 0x20000;
    if (banks & GX_VRAM_C) sz += 0x20000;
    if (banks & GX_VRAM_D) sz += 0x20000;
    if (banks & GX_VRAM_E) sz += 0x10000;
    if (banks & GX_VRAM_F) sz += 0x4000;
    if (banks & GX_VRAM_G) sz += 0x4000;
    if (banks & GX_VRAM_H) sz += 0x8000;
    if (banks & GX_VRAM_I) sz += 0x4000;
    return sz;
}

u32 GX_GetSizeOfX_(s32 banks) { return bank_size(banks); }
u32 GX_GetSizeOfTexPltt()     { return bank_size(GXi_Banks.texPltt); }
u32 GX_GetBankForTex()        { return GXi_Banks.tex; }
u32 GX_GetBankForSubBG()      { return GXi_Banks.subBG; }
u32 GX_GetBankForSubOBJ()     { return GXi_Banks.subOBJ; }

void GX_VRAMCNT_SetLCDC_(s32 banks) { GXi_Banks.lcdc |= (u16)banks; }

u32 GXi_DisableBanks(u16* use)
{
    u16 prev = *use;
    *use = 0;
    return prev;
}

u32 GXi_ResetBanks(u16* use)
{
    u16 prev = *use;
    *use = 0;
    GXi_Banks.lcdc |= prev;
    return prev;
}

/* Disable bank APIs */
u32 GX_DisableBankForLCDC()         { return GXi_DisableBanks(&GXi_Banks.lcdc); }
u32 GX_DisableBankForBG()           { return GXi_DisableBanks(&GXi_Banks.bg); }
u32 GX_DisableBankForOBJ()          { return GXi_DisableBanks(&GXi_Banks.obj); }
u32 GX_DisableBankForARM7()         { return GXi_DisableBanks(&GXi_Banks.arm7); }
u32 GX_DisableBankForTex()          { G3X_Texture(false); return GXi_DisableBanks(&GXi_Banks.tex); }
u32 GX_DisableBankForTexPltt()      { return GXi_DisableBanks(&GXi_Banks.texPltt); }
u32 GX_DisableBankForClearImage()   { return GXi_DisableBanks(&GXi_Banks.clearImage); }
u32 GX_DisableBankForBGExtPltt()    { REG_DISPCNT &= ~GX_DISPCNT_BG_EXT_PLTT; return GXi_DisableBanks(&GXi_Banks.bgExtPltt); }
u32 GX_DisableBankForOBJExtPltt()   { REG_DISPCNT &= ~GX_DISPCNT_OBJ_EXT_PLTT; return GXi_DisableBanks(&GXi_Banks.objExtPltt); }
u32 GX_DisableBankForSubBG()        { return GXi_DisableBanks(&GXi_Banks.subBG); }
u32 GX_DisableBankForSubOBJ()       { return GXi_DisableBanks(&GXi_Banks.subOBJ); }
u32 GX_DisableBankForSubBGExtPltt() { REG_DB_DISPCNT &= ~GX_DISPCNT_BG_EXT_PLTT; return GXi_DisableBanks(&GXi_Banks.subBGExtPltt); }
u32 GX_DisableBankForSubOBJExtPltt(){ REG_DB_DISPCNT &= ~GX_DISPCNT_OBJ_EXT_PLTT; return GXi_DisableBanks(&GXi_Banks.subOBJExtPltt); }

/* Reset bank APIs */
u32 GX_ResetBankForBG()             { return GXi_ResetBanks(&GXi_Banks.bg); }
u32 GX_ResetBankForOBJ()            { return GXi_ResetBanks(&GXi_Banks.obj); }
u32 GX_ResetBankForBGExtPltt()      { REG_DISPCNT &= ~GX_DISPCNT_BG_EXT_PLTT; return GXi_ResetBanks(&GXi_Banks.bgExtPltt); }
u32 GX_ResetBankForOBJExtPltt()     { REG_DISPCNT &= ~GX_DISPCNT_OBJ_EXT_PLTT; return GXi_ResetBanks(&GXi_Banks.objExtPltt); }
u32 GX_ResetBankForTex()            { G3X_Texture(false); return GXi_ResetBanks(&GXi_Banks.tex); }
u32 GX_ResetBankForTexPltt()        { return GXi_ResetBanks(&GXi_Banks.texPltt); }
u32 GX_ResetBankForClearImage()     { return GXi_ResetBanks(&GXi_Banks.clearImage); }
u32 GX_ResetBankForSubBG()          { return GXi_ResetBanks(&GXi_Banks.subBG); }
u32 GX_ResetBankForSubOBJ()         { return GXi_ResetBanks(&GXi_Banks.subOBJ); }
u32 GX_ResetBankForSubBGExtPltt()   { REG_DB_DISPCNT &= ~GX_DISPCNT_BG_EXT_PLTT; return GXi_ResetBanks(&GXi_Banks.subBGExtPltt); }
u32 GX_ResetBankForSubOBJExtPltt()  { REG_DB_DISPCNT &= ~GX_DISPCNT_OBJ_EXT_PLTT; return GXi_ResetBanks(&GXi_Banks.subOBJExtPltt); }

/* Set bank APIs */
/* The sub engine's sprites live in bank D or in bank I (16 KB), and the minigames switch between the two: the game's
 * own tiles stay in D while I holds the pause buttons. Here both share one buffer, so the part they have in common is
 * put aside for the bank that goes and brought back for the one that comes. */
#define SUB_OBJ_SHARED 0x4000u
static u8 g_sub_obj_aside[2][SUB_OBJ_SHARED];
static u16 g_sub_obj_bank = 0;       /* the last one mapped; stays when the bank is only disabled */

static void forget_sub_obj_banks()
{
    memset(g_sub_obj_aside, 0, sizeof(g_sub_obj_aside));
    g_sub_obj_bank = 0;
}

static void switch_sub_obj_bank(u16 bank)
{
    if (bank == 0) return;
    if (g_sub_obj_bank != 0) {
        int from = g_sub_obj_bank == GX_VRAM_I, to = bank == GX_VRAM_I;
        if (from != to) {
            memcpy(g_sub_obj_aside[from], g_ds_vram_sobj, SUB_OBJ_SHARED);
            memcpy(g_ds_vram_sobj, g_sub_obj_aside[to], SUB_OBJ_SHARED);
        }
    }
    g_sub_obj_bank = bank;
}

u32 psp_sub_obj_mask(void) { return g_sub_obj_bank == GX_VRAM_I ? SUB_OBJ_SHARED - 1 : sizeof(g_ds_vram_sobj) - 1; }

void GX_SetBankForLCDC(s32 b)
{
    GXi_Banks.lcdc = (u16)b;
    if (b == GX_VRAM_ALL)            /* only done to clear all of it */
        forget_sub_obj_banks();
}
void GX_SetBankForBG(s32 b)         { GXi_Banks.bg = (u16)b; g_ds_bg_gen[0]++; }
void GX_SetBankForOBJ(s32 b)        { GXi_Banks.obj = (u16)b; g_ds_obj_gen[0]++; }
void GX_SetBankForTex(s32 b)        { GXi_Banks.tex = (u16)b; G3X_Texture(b != 0); g_ds_tex_gen++; }
void GX_SetBankForTexPltt(s32 b)    { GXi_Banks.texPltt = (u16)b; g_ds_texpltt_gen++; }
void GX_SetBankForSubBG(s32 b)      { GXi_Banks.subBG = (u16)b; g_ds_bg_gen[1]++; }
void GX_SetBankForSubOBJ(s32 b)     { switch_sub_obj_bank((u16)b); GXi_Banks.subOBJ = (u16)b; g_ds_obj_gen[1]++; }
void GX_SetBankForBGExtPltt(s32 b)
{
    GXi_Banks.bgExtPltt = (u16)b;
    if (b) REG_DISPCNT |= GX_DISPCNT_BG_EXT_PLTT;
    g_ds_pltt_gen++;
}
void GX_SetBankForOBJExtPltt(s32 b)
{
    GXi_Banks.objExtPltt = (u16)b;
    if (b) REG_DISPCNT |= GX_DISPCNT_OBJ_EXT_PLTT;
    g_ds_pltt_gen++;
}
void GX_SetBankForSubBGExtPltt(s32 b)
{
    GXi_Banks.subBGExtPltt = (u16)b;
    if (b) REG_DB_DISPCNT |= GX_DISPCNT_BG_EXT_PLTT;
    g_ds_pltt_gen++;
}
void GX_SetBankForSubOBJExtPltt(s32 b)
{
    GXi_Banks.subOBJExtPltt = (u16)b;
    if (b) REG_DB_DISPCNT |= GX_DISPCNT_OBJ_EXT_PLTT;
    g_ds_pltt_gen++;
}

/* ---- Direct VRAM / Palette / Texture Loaders ---- */
static u16 g_saved_tex_banks = 0;
static u16 g_saved_texpltt_banks = 0;
static u16 g_saved_bgext_banks = 0;
static u16 g_saved_objext_banks = 0;
static u16 g_saved_subbgext_banks = 0;

void GX_BeginLoadTex() { g_saved_tex_banks = (u16)GX_ResetBankForTex(); }
void GX_LoadTex(const void* from, u32 offset, u32 size)
{
    if (!psp_readable(from) || offset >= sizeof(g_ds_tex_ram)) return;
    if (offset + size > sizeof(g_ds_tex_ram)) size = sizeof(g_ds_tex_ram) - offset;
    memcpy(g_ds_tex_ram + offset, from, size);
    g_ds_tex_gen++;
}
void GX_EndLoadTex() { GX_SetBankForTex(g_saved_tex_banks); g_saved_tex_banks = 0; }

void GX_BeginLoadTexPltt() { g_saved_texpltt_banks = (u16)GX_ResetBankForTexPltt(); }
void GX_LoadTexPltt(const void* from, u32 offset, u32 size)
{
    if (!psp_readable(from) || offset >= sizeof(g_ds_texpltt_ram)) return;
    if (offset + size > sizeof(g_ds_texpltt_ram)) size = sizeof(g_ds_texpltt_ram) - offset;
    memcpy(g_ds_texpltt_ram + offset, from, size);
    g_ds_texpltt_gen++;
}
void GX_EndLoadTexPltt() { GX_SetBankForTexPltt(g_saved_texpltt_banks); g_saved_texpltt_banks = 0; }

void GX_BeginLoadBGExtPltt() { g_saved_bgext_banks = (u16)GX_ResetBankForBGExtPltt(); }
void GX_LoadBGExtPltt(const void* from, u32 offset, u32 size)
{
    if (!psp_readable(from) || offset >= sizeof(g_ds_bg_extpltt[0])) return;
    if (offset + size > sizeof(g_ds_bg_extpltt[0])) size = sizeof(g_ds_bg_extpltt[0]) - offset;
    memcpy(g_ds_bg_extpltt[0] + offset, from, size);
    g_ds_pltt_gen++;
}
void GX_EndLoadBGExtPltt() { GX_SetBankForBGExtPltt(g_saved_bgext_banks); g_saved_bgext_banks = 0; }

void GXS_BeginLoadBGExtPltt() { g_saved_subbgext_banks = (u16)GX_ResetBankForSubBGExtPltt(); }
void GXS_LoadBGExtPltt(const void* from, u32 offset, u32 size)
{
    if (!psp_readable(from) || offset >= sizeof(g_ds_bg_extpltt[1])) return;
    if (offset + size > sizeof(g_ds_bg_extpltt[1])) size = sizeof(g_ds_bg_extpltt[1]) - offset;
    memcpy(g_ds_bg_extpltt[1] + offset, from, size);
    g_ds_pltt_gen++;
}
void GXS_EndLoadBGExtPltt() { GX_SetBankForSubBGExtPltt(g_saved_subbgext_banks); g_saved_subbgext_banks = 0; }

void GX_BeginLoadOBJExtPltt() { g_saved_objext_banks = (u16)GX_ResetBankForOBJExtPltt(); }
void GX_LoadOBJExtPltt(const void* from, u32 offset, u32 size)
{
    if (!psp_readable(from) || offset >= sizeof(g_ds_obj_extpltt[0])) return;
    if (offset + size > sizeof(g_ds_obj_extpltt[0])) size = sizeof(g_ds_obj_extpltt[0]) - offset;
    memcpy(g_ds_obj_extpltt[0] + offset, from, size);
    g_ds_pltt_gen++;
}
void GX_EndLoadOBJExtPltt() { GX_SetBankForOBJExtPltt(g_saved_objext_banks); g_saved_objext_banks = 0; }

void psp_vram_reset(void)
{
    memset(&GXi_Banks, 0, sizeof(GXi_Banks));
    forget_sub_obj_banks();
    GXi_VRamLockID = 0;
    GXi_DmaChannel = 3;
    GXi_DispMode = 0;
    GXi_IsDispOn = 1;
    g_saved_tex_banks = g_saved_texpltt_banks = g_saved_bgext_banks = 0;
    g_saved_objext_banks = g_saved_subbgext_banks = 0;
}

/* Standard 2D VRAM / OAM / Palette Loaders */
void GX_LoadOAM(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= 0x400) memcpy(g_ds_oam + offset, from, size);
}
void GXS_LoadOAM(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= 0x400) memcpy(g_ds_oam + 0x400 + offset, from, size);
}
void GXS_LoadOBJ(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= sizeof(g_ds_vram_sobj)) {
        memcpy(g_ds_vram_sobj + offset, from, size);
        g_ds_obj_gen[1]++;
    }
}
void GX_LoadBGPltt(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= 0x200) { memcpy(g_ds_pltt + offset, from, size); g_ds_pltt_gen++; }
}
void GX_LoadOBJPltt(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= 0x200) { memcpy(g_ds_pltt + 0x200 + offset, from, size); g_ds_pltt_gen++; }
}
void GXS_LoadBGPltt(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= 0x200) { memcpy(g_ds_pltt + 0x400 + offset, from, size); g_ds_pltt_gen++; }
}
void GXS_LoadOBJPltt(const void* from, u32 offset, u32 size)
{
    if (psp_readable(from) && offset + size <= 0x200) { memcpy(g_ds_pltt + 0x600 + offset, from, size); g_ds_pltt_gen++; }
}

void GX_LoadBG1Char(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2_GetBG1CharPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[0]++; }
}
void GXS_LoadBG0Char(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2S_GetBG0CharPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[1]++; }
}
void GX_LoadBG1Scr(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2_GetBG1ScrPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[0]++; }
}
void GX_LoadBG2Scr(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2_GetBG2ScrPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[0]++; }
}
void GX_LoadBG3Scr(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2_GetBG3ScrPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[0]++; }
}
void GXS_LoadBG0Scr(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2S_GetBG0ScrPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[1]++; }
}
void GXS_LoadBG2Scr(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2S_GetBG2ScrPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[1]++; }
}
void GXS_LoadBG3Scr(const void* from, u32 offset, u32 size)
{
    u8* dst = (u8*)G2S_GetBG3ScrPtr();
    if (psp_readable(from) && dst) { memcpy(dst + offset, from, size); g_ds_bg_gen[1]++; }
}

/* ---- GX / G2 Display & BG Control Helpers ---- */

#define BG_MODE(dc)       ((dc) & 7u)
#define IS_BITMAP(c)      ((c) & 0x80u)
#define CHAR_BASE(c)      ((((c) & 0x3Cu) >> 2) * 0x4000u)
#define SCR_BASE(c)       ((((c) & 0x1F00u) >> 8) * 0x800u)
#define BITMAP_BASE(c)    ((((c) & 0x1F00u) >> 8) * 0x4000u)

static inline u32 main_char_ofs() { return ((REG_DISPCNT & 0x07000000u) >> 24) * 0x10000u; }
static inline u32 main_scr_ofs()  { return ((REG_DISPCNT & 0x38000000u) >> 27) * 0x10000u; }

void* G2_GetBG0CharPtr()  { return g_ds_vram_bg + main_char_ofs() + CHAR_BASE(REG_BG0CNT); }
void* G2_GetBG1CharPtr()  { return g_ds_vram_bg + main_char_ofs() + CHAR_BASE(REG_BG1CNT); }
void* G2_GetBG2CharPtr()
{
    s32 mode = BG_MODE(REG_DISPCNT);
    u32 c = REG_BG2CNT;
    if (mode < 5 || !IS_BITMAP(c)) return g_ds_vram_bg + main_char_ofs() + CHAR_BASE(c);
    return NULL;
}
void* G2_GetBG3CharPtr()
{
    s32 mode = BG_MODE(REG_DISPCNT);
    u32 c = REG_BG3CNT;
    if (mode < 3 || (mode < 6 && !IS_BITMAP(c))) return g_ds_vram_bg + main_char_ofs() + CHAR_BASE(c);
    return NULL;
}

void* G2S_GetBG0CharPtr() { return g_ds_vram_sbg + CHAR_BASE(REG_DB_BG0CNT); }
void* G2S_GetBG1CharPtr() { return g_ds_vram_sbg + CHAR_BASE(REG_DB_BG1CNT); }
void* G2S_GetBG2CharPtr()
{
    s32 mode = BG_MODE(REG_DB_DISPCNT);
    u32 c = REG_DB_BG2CNT;
    if (mode < 5 || !IS_BITMAP(c)) return g_ds_vram_sbg + CHAR_BASE(c);
    return NULL;
}
void* G2S_GetBG3CharPtr()
{
    s32 mode = BG_MODE(REG_DB_DISPCNT);
    u32 c = REG_DB_BG3CNT;
    if (mode < 3 || (mode < 6 && !IS_BITMAP(c))) return g_ds_vram_sbg + CHAR_BASE(c);
    return NULL;
}

void* G2_GetBG0ScrPtr()  { return g_ds_vram_bg + main_scr_ofs() + SCR_BASE(REG_BG0CNT); }
void* G2_GetBG1ScrPtr()  { return g_ds_vram_bg + main_scr_ofs() + SCR_BASE(REG_BG1CNT); }
void* G2_GetBG2ScrPtr()
{
    u32 c = REG_BG2CNT;
    s32 m = BG_MODE(REG_DISPCNT);
    if (m == 6) return g_ds_vram_bg;
    if (m == 5 && IS_BITMAP(c)) return g_ds_vram_bg + BITMAP_BASE(c);
    return g_ds_vram_bg + main_scr_ofs() + SCR_BASE(c);
}
void* G2_GetBG3ScrPtr()
{
    u32 c = REG_BG3CNT;
    s32 m = BG_MODE(REG_DISPCNT);
    if (m >= 3 && m <= 5 && IS_BITMAP(c)) return g_ds_vram_bg + BITMAP_BASE(c);
    return g_ds_vram_bg + main_scr_ofs() + SCR_BASE(c);
}

void* G2S_GetBG0ScrPtr() { return g_ds_vram_sbg + SCR_BASE(REG_DB_BG0CNT); }
void* G2S_GetBG1ScrPtr() { return g_ds_vram_sbg + SCR_BASE(REG_DB_BG1CNT); }
void* G2S_GetBG2ScrPtr()
{
    u32 c = REG_DB_BG2CNT;
    s32 m = BG_MODE(REG_DB_DISPCNT);
    if (m == 5 && IS_BITMAP(c)) return g_ds_vram_sbg + BITMAP_BASE(c);
    return g_ds_vram_sbg + SCR_BASE(c);
}
void* G2S_GetBG3ScrPtr()
{
    u32 c = REG_DB_BG3CNT;
    s32 m = BG_MODE(REG_DB_DISPCNT);
    if (m >= 3 && m <= 5 && IS_BITMAP(c)) return g_ds_vram_sbg + BITMAP_BASE(c);
    return g_ds_vram_sbg + SCR_BASE(c);
}

void GXx_SetMasterBrightness_(u32 reg, s32 brightness)
{
    if (brightness == 0)       GX_REG16(reg) = 0;
    else if (brightness > 0)   GX_REG16(reg) = (u16)(0x4000 | brightness);
    else                       GX_REG16(reg) = (u16)(0x8000 | (-brightness));
}

void GXS_SetGraphicsMode(s32 bgMode)
{
    REG_DB_DISPCNT = (REG_DB_DISPCNT & ~7u) | (u32)bgMode;
}

void GX_SetGraphicsMode(s32 dispMode, s32 bgMode, s32 bg0As)
{
    u32 control = REG_DISPCNT & ~0xF000Fu;
    GXi_DispMode = (u16)dispMode;
    if (!GXi_IsDispOn)
        dispMode = GX_DISPMODE_OFF;
    REG_DISPCNT = control | ((u32)dispMode << 16) | (u32)bgMode | ((u32)bg0As << 3);
    if (GXi_DispMode == GX_DISPMODE_OFF)
        GXi_IsDispOn = 0;
}

void GX_DispOn()
{
    GXi_IsDispOn = 1;
    if (GXi_DispMode != GX_DISPMODE_OFF)
        REG_DISPCNT = (REG_DISPCNT & ~0x30000u) | ((u32)GXi_DispMode << 16);
    else
        REG_DISPCNT |= ((u32)GX_DISPMODE_GRAPHICS << 16);
}

s32 GX_VBlankIntr(s32 enable)
{
    s32 before = REG_DISPSTAT & 8;
    if (enable) REG_DISPSTAT |= 8;
    else        REG_DISPSTAT &= (u16)~8;
    return before;
}

s32 GX_HBlankIntr(s32 enable)
{
    s32 before = REG_DISPSTAT & 0x10;
    if (enable) REG_DISPSTAT |= 0x10;
    else        REG_DISPSTAT &= (u16)~0x10;
    return before;
}

void G2x_SetBlendBrightness_(u32 reg, s32 planes, s32 brightness)
{
    if (brightness < 0) {
        GX_REG16(reg) = (u16)(planes | 0xC0);
        GX_REG16(reg + 4) = (u16)(-brightness);
    } else {
        GX_REG16(reg) = (u16)(planes | 0x80);
        GX_REG16(reg + 4) = (u16)brightness;
    }
}

void G2x_SetBlendAlpha_(u32 reg, s32 plane1, s32 plane2, s32 ev1, s32 ev2)
{
    GX_REG32(reg) = (u32)plane1 | 0x40u | ((u32)plane2 << 8) | (((u32)ev1 | ((u32)ev2 << 8)) << 16);
}

void G2x_SetBGyAffine_(u32 reg, const MtxFx22* m, s32 centerX, s32 centerY, s32 x, s32 y)
{
    if (!m) return;
    s16 a = (s16)(m->m[0][0] >> 4);
    s16 b = (s16)(m->m[0][1] >> 4);
    s16 c = (s16)(m->m[1][0] >> 4);
    s16 d = (s16)(m->m[1][1] >> 4);
    GX_REG32(reg)     = ((u16)a) | ((u32)(u16)b << 16);
    GX_REG32(reg + 4) = ((u16)c) | ((u32)(u16)d << 16);
    s32 sx = ((x - centerX) * m->m[0][0] + (y - centerY) * m->m[0][1]) + (centerX << 12);
    s32 sy = ((x - centerX) * m->m[1][0] + (y - centerY) * m->m[1][1]) + (centerY << 12);
    GX_REG32(reg + 8)  = (u32)(sx >> 4);
    GX_REG32(reg + 12) = (u32)(sy >> 4);
}

} /* extern "C" */

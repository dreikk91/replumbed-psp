#pragma once
/* Virtualized Nintendo DS hardware buffers and register proxies for native PSP port.
 * Zero emulation traps: 2D registers, DTCM, Shared, PLTT, OAM and VRAM map directly to
 * aligned PSP RAM buffers; GXFIFO / G3 commands and write-1-to-clear IF dispatch inline. */

#include "Types.hpp"

#ifdef __cplusplus
extern "C" {
#endif

/* DS hardware memory buffers in PSP main RAM (64-byte aligned for DMAC/cache hygiene). */
extern u8 g_ds_io[0x1100];         /* 0x04000000 .. 0x040010FF */
extern u8 g_ds_dtcm[0x4000];       /* 0x027E0000 .. 0x027E3FFF (16 KB) */
extern u8 g_ds_shared[0x10000];    /* 0x027F0000 .. 0x027FFFFF (64 KB) */
extern u8 g_ds_pltt[0x800];        /* 0x05000000 .. 0x050007FF (2 KB: Main BG+OBJ, Sub BG+OBJ) */
extern u8 g_ds_oam[0x800];         /* 0x07000000 .. 0x070007FF (2 KB: Main OAM, Sub OAM) */

extern u8 g_ds_vram_bg[0x80000];   /* 0x06000000 (512 KB Main BG) */
/* 128 KB, and what the DS mirrors behind them: Mario's Slides keeps the end of its saved drawing there. */
extern u8 g_ds_vram_sbg[0x24000];  /* 0x06200000 (Sub BG) */
extern u8 g_ds_vram_obj[0x40000];  /* 0x06400000 (256 KB Main OBJ) */
extern u8 g_ds_vram_sobj[0x20000]; /* 0x06600000 (128 KB Sub OBJ) */
extern u8 g_ds_vram_lcdc[0xA4000]; /* 0x06800000 (656 KB LCDC flat view) */

extern u8 g_ds_tex_ram[0x80000];       /* 512 KB 3D texture slots 0..3 */
extern u8 g_ds_texpltt_ram[0x18000];   /* 96 KB 3D texture palette slots 0..5 */
extern u8 g_ds_bg_extpltt[2][0x8000];  /* 32 KB Main / Sub BG ext palettes */
extern u8 g_ds_obj_extpltt[2][0x2000]; /* 8 KB Main / Sub OBJ ext palettes */

/* Dirty generation counters so PSP GE texture/palette caches update only when written. */
extern volatile u32 g_ds_tex_gen;
extern volatile u32 g_ds_texpltt_gen;
extern volatile u32 g_ds_bg_gen[2];
extern volatile u32 g_ds_obj_gen[2];
extern volatile u32 g_ds_pltt_gen;

/* How far the sub engine's sprite tiles reach before they repeat: bank I has only 16 KB. */
u32 psp_sub_obj_mask(void);

/* Special hardware register hooks. */
void psp_gx_fifo_write(u32 value);
void psp_gx_cmd_write(u32 addr, u32 value);
u32  psp_gx_stat_read(void);
void psp_gx_stat_write(u32 value);

u16  psp_vcount_read(void);
u16  psp_dispstat_read(void);
void psp_dispstat_write(u16 value);

u16  psp_ime_read(void);
void psp_ime_write(u16 value);
u32  psp_ie_read(void);
void psp_ie_write(u32 value);
u32  psp_if_read(void);
void psp_if_write(u32 value);

u16  psp_pad_keyinput_read(void);
u16  psp_pad_xy_read(void);
u32  psp_vblank_count_read(void);

/* Translate raw DS hardware addresses (0x027E.., 0x027F.., 0x04.., 0x05.., 0x06.., 0x07..) to PSP RAM. */
void* psp_ds_ptr(u32 addr);

/* Logs a refused copy source (the first few only). */
void psp_note_bad_source(const void* from, const void* caller);

/* The DS can read near address 0 (ITCM), and the game does: a null table plus an offset. On the PSP that is a bus
 * error, so checking for NULL alone is not enough. Nothing the game may read lies below 0x04000000. */
static inline int psp_readable(const void* from)
{
    if ((u32)from >= 0x04000000u) return 1;
    if (from) psp_note_bad_source(from, __builtin_return_address(0));
    return 0;
}

#ifdef __cplusplus
}

/* Inline RAM-backed IO register helpers (zero overhead for 2D/BG/Window/Blend/Brightness regs). */
inline volatile u8&  psp_io8(u32 addr)  { return *(volatile u8*)(g_ds_io + (addr - 0x04000000u)); }
inline volatile u16& psp_io16(u32 addr) { return *(volatile u16*)(g_ds_io + (addr - 0x04000000u)); }
inline volatile u32& psp_io32(u32 addr) { return *(volatile u32*)(g_ds_io + (addr - 0x04000000u)); }

/* Proxy for G3_COMMAND(0x040004xx) and REG_GXFIFO (0x04000400). */
struct DsG3CmdProxy {
    u32 addr;
    inline explicit DsG3CmdProxy(u32 a) : addr(a) {}
    inline u32 operator=(u32 v) const {
        if (addr == 0x04000400u) psp_gx_fifo_write(v);
        else psp_gx_cmd_write(addr, v);
        return v;
    }
    inline volatile u32* operator&() const { return (volatile u32*)(uintptr_t)addr; }
    inline operator u32() const { return 0; }
};
inline DsG3CmdProxy psp_g3_cmd(u32 addr) { return DsG3CmdProxy(addr); }

struct DsRegIFProxy {
    inline operator u32() const { return psp_if_read(); }
    inline u32 operator=(u32 v) const { psp_if_write(v); return psp_if_read(); }
    inline u32 operator|=(u32 v) const { psp_if_write(v); return psp_if_read(); }
    inline u32 operator&=(u32 v) const { return psp_if_read() & v; }
};

struct DsRegIEProxy {
    inline operator u32() const { return psp_ie_read(); }
    inline u32 operator=(u32 v) const { psp_ie_write(v); return v; }
    inline u32 operator|=(u32 v) const { u32 n = psp_ie_read() | v; psp_ie_write(n); return n; }
    inline u32 operator&=(u32 v) const { u32 n = psp_ie_read() & v; psp_ie_write(n); return n; }
};

struct DsRegIMEProxy {
    inline operator u16() const { return psp_ime_read(); }
    inline u16 operator=(u16 v) const { psp_ime_write(v); return v; }
    inline volatile u16* operator&() const { return (volatile u16*)(g_ds_io + 0x208); }
};

struct DsRegVCountProxy {
    inline operator u16() const { return psp_vcount_read(); }
    inline u16 operator=(u16 v) const { psp_io16(0x04000006u) = v; return v; }
};

struct DsRegDispStatProxy {
    inline operator u16() const { return psp_dispstat_read(); }
    inline u16 operator=(u16 v) const { psp_dispstat_write(v); return v; }
    inline u16 operator|=(u16 v) const { u16 n = psp_dispstat_read() | v; psp_dispstat_write(n); return n; }
    inline u16 operator&=(u16 v) const { u16 n = psp_dispstat_read() & v; psp_dispstat_write(n); return n; }
};

struct DsRegGxStatProxy {
    inline operator u32() const { return psp_gx_stat_read(); }
    inline u32 operator=(u32 v) const { psp_gx_stat_write(v); return v; }
    inline u32 operator|=(u32 v) const { u32 n = psp_gx_stat_read() | v; psp_gx_stat_write(n); return n; }
    inline u32 operator&=(u32 v) const { u32 n = psp_gx_stat_read() & v; psp_gx_stat_write(n); return n; }
};

static const DsRegIFProxy       g_psp_reg_if       = {};
static const DsRegIEProxy       g_psp_reg_ie       = {};
static const DsRegIMEProxy      g_psp_reg_ime      = {};
static const DsRegVCountProxy   g_psp_reg_vcount   = {};
static const DsRegDispStatProxy g_psp_reg_dispstat = {};
static const DsRegGxStatProxy   g_psp_reg_gxstat   = {};
static const DsG3CmdProxy       g_psp_reg_gxfifo(0x04000400u);

#endif

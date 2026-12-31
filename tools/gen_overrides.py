"""Generate PSP override headers and minimal patched copies of the handful of decomp files
that hardcode DS hardware/memory addresses. Leaves replumbed/ completely unmodified."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DECOMP_INC = ROOT / "replumbed" / "decomp" / "include"
DECOMP_SRC = ROOT / "replumbed" / "decomp" / "src"
OVR_INC = ROOT / "build" / "override"
OVR_SRC = ROOT / "build" / "patched_src"


def patch_file(src: Path, dst: Path, replacements: list[tuple[str, str]]):
    text = src.read_text(encoding="utf-8")
    for old, new in replacements:
        if old not in text:
            raise SystemExit(f"gen_overrides: pattern not found in {src}:\n{old}")
        text = text.replace(old, new, 1)
    dst.parent.mkdir(parents=True, exist_ok=True)
    if not dst.exists() or dst.read_text(encoding="utf-8") != text:
        dst.write_text(text, encoding="utf-8", newline="\n")


def main():
    # 1. Nitro/Gx.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Gx.hpp",
        OVR_INC / "Nitro" / "Gx.hpp",
        [
            ('#include "Nitro/Fx.hpp"\n', '#include "Nitro/Fx.hpp"\n#include "psp_ds_hw.hpp"\n'),
            (
                "#define GX_REG8(address) (*(volatile u8*)(address))\n"
                "#define GX_REG16(address) (*(volatile u16*)(address))\n"
                "#define GX_REG32(address) (*(volatile u32*)(address))",
                "#define GX_REG8(address) psp_io8(address)\n"
                "#define GX_REG16(address) psp_io16(address)\n"
                "#define GX_REG32(address) psp_io32(address)",
            ),
            (
                "#define REG_DISPSTAT GX_REG16(0x04000004)\n"
                "#define REG_VCOUNT GX_REG16(0x04000006)",
                "#define REG_DISPSTAT g_psp_reg_dispstat\n"
                "#define REG_VCOUNT g_psp_reg_vcount",
            ),
            (
                "#define REG_GXFIFO GX_REG32(0x04000400)            // takes packed commands and their parameters\n"
                "#define REG_GXSTAT GX_REG32(0x04000600)",
                "#define REG_GXFIFO g_psp_reg_gxfifo\n"
                "#define REG_GXSTAT g_psp_reg_gxstat",
            ),
            (
                "#define GX_PLTT 0x05000000              // the main engine's palettes: BG, 0x200 further on OBJ\n"
                "#define GX_OBJ_PLTT 0x05000200\n"
                "#define GXS_PLTT 0x05000400\n"
                "#define GXS_OBJ_PLTT 0x05000600\n"
                "#define GX_VRAM_LCDC 0x06800000\n"
                "#define GX_VRAM_BG 0x06000000\n"
                "#define GXS_VRAM_BG 0x06200000\n"
                "#define GX_VRAM_OBJ 0x06400000\n"
                "#define GXS_VRAM_OBJ 0x06600000\n"
                "#define GX_OAM 0x07000000\n"
                "#define GXS_OAM 0x07000400",
                "#define GX_PLTT ((u32)(uintptr_t)g_ds_pltt)\n"
                "#define GX_OBJ_PLTT ((u32)(uintptr_t)(g_ds_pltt + 0x200))\n"
                "#define GXS_PLTT ((u32)(uintptr_t)(g_ds_pltt + 0x400))\n"
                "#define GXS_OBJ_PLTT ((u32)(uintptr_t)(g_ds_pltt + 0x600))\n"
                "#define GX_VRAM_LCDC ((u32)(uintptr_t)g_ds_vram_lcdc)\n"
                "#define GX_VRAM_BG ((u32)(uintptr_t)g_ds_vram_bg)\n"
                "#define GXS_VRAM_BG ((u32)(uintptr_t)g_ds_vram_sbg)\n"
                "#define GX_VRAM_OBJ ((u32)(uintptr_t)g_ds_vram_obj)\n"
                "#define GXS_VRAM_OBJ ((u32)(uintptr_t)g_ds_vram_sobj)\n"
                "#define GX_OAM ((u32)(uintptr_t)g_ds_oam)\n"
                "#define GXS_OAM ((u32)(uintptr_t)(g_ds_oam + 0x400))",
            ),
            (
                "#define G3_COMMAND(address) GX_REG32(address)",
                "#define G3_COMMAND(address) psp_g3_cmd(address)",
            ),
        ],
    )

    # 2. Nitro/Os.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Os.hpp",
        OVR_INC / "Nitro" / "Os.hpp",
        [
            ('#include "Types.hpp"\n', '#include "Types.hpp"\n#include "psp_ds_hw.hpp"\n'),
            (
                "#define OS_CARD_LOCK_WORD ((OSLockWord*)0x027FFFE0)\n"
                "#define OS_CARTRIDGE_LOCK_WORD ((OSLockWord*)0x027FFFE8)\n"
                "#define OS_INIT_LOCK_WORD ((OSLockWord*)0x027FFFF0)",
                "#define OS_CARD_LOCK_WORD ((OSLockWord*)(g_ds_shared + 0xFFE0))\n"
                "#define OS_CARTRIDGE_LOCK_WORD ((OSLockWord*)(g_ds_shared + 0xFFE8))\n"
                "#define OS_INIT_LOCK_WORD ((OSLockWord*)(g_ds_shared + 0xFFF0))",
            ),
            (
                "#define REG_IME (*(volatile u16*)0x04000208)\n"
                "#define REG_IE (*(volatile u32*)0x04000210)     // each interrupt's switch\n"
                "#define REG_IF (*(volatile u32*)0x04000214)     // those that came; written bits go off",
                "#define REG_IME g_psp_reg_ime\n"
                "#define REG_IE g_psp_reg_ie\n"
                "#define REG_IF g_psp_reg_if",
            ),
            (
                "#define OS_IRQ_CHECK_FLAGS (*(volatile u32*)0x027E3FF8)",
                "#define OS_IRQ_CHECK_FLAGS (*(volatile u32*)(g_ds_dtcm + 0x3FF8))",
            ),
            (
                "    return *(volatile u32*)0x027FFC3C;",
                "    return psp_vblank_count_read();",
            ),
            (
                "    return *(volatile u16*)0x027FFC40;",
                "    return *(volatile u16*)(g_ds_shared + 0xFC40);",
            ),
            (
                "    return *(volatile u32*)0x027FFC20;",
                "    return *(volatile u32*)(g_ds_shared + 0xFC20);",
            ),
        ],
    )

    # 3. Nitro/OsInternal.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "OsInternal.hpp",
        OVR_INC / "Nitro" / "OsInternal.hpp",
        [
            (
                "#define OS_DTCM_ARENA_START 0x027E0840\n"
                "#define OS_MAIN_STACK_BOTTOM 0x027E3980",
                "#define OS_DTCM_ARENA_START ((u32)(uintptr_t)(g_ds_dtcm + 0x0840))\n"
                "#define OS_MAIN_STACK_BOTTOM ((u32)(uintptr_t)(g_ds_dtcm + 0x3980))",
            ),
        ],
    )

    # 4. Nitro/Pad.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Pad.hpp",
        OVR_INC / "Nitro" / "Pad.hpp",
        [
            (
                "#define reg_PAD_KEYINPUT (*(volatile u16*)0x04000130)",
                "#define reg_PAD_KEYINPUT (psp_pad_keyinput_read())",
            ),
            (
                "#define HW_BUTTON_XY_BUF (*(volatile u16*)0x027FFFA8)",
                "#define HW_BUTTON_XY_BUF (psp_pad_xy_read())",
            ),
        ],
    )

    # 5. Nitro/Mi.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Mi.hpp",
        OVR_INC / "Nitro" / "Mi.hpp",
        [
            ('#include "Types.hpp"\n', '#include "Types.hpp"\n#include "psp_ds_hw.hpp"\n'),
            (
                "#define REG_DMA_CONTROL(channel) (*(volatile u32*)(0x040000B8 + (channel) * 12))",
                "#define REG_DMA_CONTROL(channel) psp_io32(0x040000B8u + (channel) * 12u)",
            ),
        ],
    )

    # 6. Nitro/Pxi.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Pxi.hpp",
        OVR_INC / "Nitro" / "Pxi.hpp",
        [
            (
                "#define REG_PXI_FIFO_CONTROL (*(volatile u16*)0x04000184)\n"
                "#define REG_PXI_FIFO_SEND (*(volatile u32*)0x04000188)\n"
                "#define REG_PXI_FIFO_RECEIVE (*(volatile u32*)0x04100000)",
                "#define REG_PXI_FIFO_CONTROL psp_io16(0x04000184u)\n"
                "#define REG_PXI_FIFO_SEND psp_io32(0x04000188u)\n"
                "#define REG_PXI_FIFO_RECEIVE psp_io32(0x0400018Cu)",
            ),
        ],
    )

    # 7. Nitro/Wm.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Wm.hpp",
        OVR_INC / "Nitro" / "Wm.hpp",
        [
            (
                "#define MB_DOWNLOAD_PARAMETER ((u8*)0x027FFBE0)\n"
                "#define MB_PARENT_BSS_DESC ((WMBssDesc*)0x027FFC42)",
                "#define MB_DOWNLOAD_PARAMETER ((u8*)(g_ds_shared + 0xFBE0))\n"
                "#define MB_PARENT_BSS_DESC ((WMBssDesc*)(g_ds_shared + 0xFC42))",
            ),
        ],
    )

    # 8. Nitro/Cp15.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Cp15.hpp",
        OVR_INC / "Nitro" / "Cp15.hpp",
        [
            (
                '#define CP15_WRITE(n, m, op, value) asm volatile("mcr p15, 0, %0, c" #n ", c" #m ", " #op : : "r"((u32)(value)) : "memory")\n'
                '#define CP15_READ(n, m, op, value) asm volatile("mrc p15, 0, %0, c" #n ", c" #m ", " #op : "=r"(value))',
                "#define CP15_WRITE(n, m, op, value) ((void)(value))\n"
                "#define CP15_READ(n, m, op, value) ((value) = 0)",
            ),
        ],
    )

    # 9. Nitro/Fs.hpp, Ctrdg.hpp, CardInternal.hpp
    patch_file(
        DECOMP_INC / "Nitro" / "Fs.hpp",
        OVR_INC / "Nitro" / "Fs.hpp",
        [
            (
                "#define FS_ROM_TABLES ((const FSRomTables*)0x027FFE40)      // of the card",
                "#define FS_ROM_TABLES ((const FSRomTables*)(g_ds_shared + 0xFE40))",
            ),
        ],
    )
    patch_file(
        DECOMP_INC / "Nitro" / "Ctrdg.hpp",
        OVR_INC / "Nitro" / "Ctrdg.hpp",
        [
            (
                "#define CTRDG_MODULE_INFO ((volatile CTRDGModuleInfo*)0x027FFC30)",
                "#define CTRDG_MODULE_INFO ((volatile CTRDGModuleInfo*)(g_ds_shared + 0xFC30))",
            ),
        ],
    )
    patch_file(
        DECOMP_INC / "Nitro" / "CardInternal.hpp",
        OVR_INC / "Nitro" / "CardInternal.hpp",
        [
            (
                "#define CARD_ROM_CONTROL (*(volatile u32*)0x027FFE60)            // from the card's header: how fast it may go",
                "#define CARD_ROM_CONTROL (*(volatile u32*)(g_ds_shared + 0xFE60))",
            ),
        ],
    )

    # 9b. Nitro/Cp.hpp -> native PSP divider & sqrt (fixes FX_Div / FX_Sqrt / FX_Inv across entire game!)
    cp_override = """#pragma once
#include "Nitro/Gx.hpp"
#include "Nitro/Os.hpp"

#define CP_DIV_32_32 0
#define CP_DIV_64_32 1
#define CP_DIV_64_64 2
#define CP_DIV_MODE_MASK 3
#define CP_DIV_BUSY 0x8000
#define CP_SQRT_64 1
#define CP_SQRT_MODE_MASK 1
#define CP_SQRT_BUSY 0x8000

extern "C" {
void CP_SaveContext(CPContext* context);
void CP_RestoreContext(const CPContext* context);
void CP_SetDiv32_32(u32 numerator, u32 denominator);
void CP_SetDiv64_32(u64 numerator, u32 denominator);
void CP_SetDiv64_64(u64 numerator, u64 denominator);
void CP_SetDivNumerator64(u64 numerator);
void CP_SetDivDenominator64(u64 denominator);
void CP_SetSqrt32(u32 value);
void CP_SetSqrt64(u64 value);
void CP_WaitDiv();
void CP_WaitSqrt();
u64  CP_GetDivResult64();
u32  CP_GetDivResult32();
u32  CP_GetDivRemainder32();
u32  CP_GetSqrtResult32();
}
"""
    cp_dst = OVR_INC / "Nitro" / "Cp.hpp"
    cp_dst.parent.mkdir(parents=True, exist_ok=True)
    if not cp_dst.exists() or cp_dst.read_text(encoding="utf-8") != cp_override:
        cp_dst.write_text(cp_override, encoding="utf-8", newline="\n")

    # 10. Nitro/Types.hpp -> include stdint for uintptr_t
    patch_file(
        DECOMP_INC / "Types.hpp",
        OVR_INC / "Types.hpp",
        [
            ("#pragma once\n", "#pragma once\n#include <stdint.h>\n"),
        ],
    )

    # Nitro/FsRom.cpp: read ROM synchronously cleanly via native PSP SceUID
    patch_file(
        DECOMP_SRC / "Nitro" / "FsRom.cpp",
        OVR_SRC / "Nitro" / "FsRom.cpp",
        [
            (
                "s32 FSi_ReadRomCallback(FSArchive* archive, void* to, u32 from, u32 size)\n"
                "{\n"
                "    CARDi_ReadRom(FSi_RomDmaChannel, from, to, size, FSi_OnRomReadDone, archive, true);\n"
                "    return FS_RESULT_PROC_ASYNC;\n"
                "}",
                "s32 FSi_ReadRomCallback(FSArchive* archive, void* to, u32 from, u32 size)\n"
                "{\n"
                "    (void)archive;\n"
                "    CARDi_ReadRom(FSi_RomDmaChannel, from, to, size, NULL, NULL, false);\n"
                "    return FS_RESULT_SUCCESS;\n"
                "}",
            ),
        ],
    )

    # ---- Patched source files (tiny, exact fixes for DS hardcoded addresses) ----

    # Math/Vec.cpp: replace hardware SQRT register accesses with native integer sqrt
    patch_file(
        DECOMP_SRC / "Math" / "Vec.cpp",
        OVR_SRC / "Math" / "Vec.cpp",
        [
            (
                "#define REG_SQRTCNT (*(volatile u16*)0x040002B0)\n"
                "#define REG_SQRT_RESULT (*(volatile u32*)0x040002B4)\n"
                "#define REG_SQRT_PARAM ((volatile u32*)0x040002B8)",
                "static inline u32 psp_isqrt64(u64 v) {\n"
                "    u64 r = 0;\n"
                "    for (u64 b = 1ULL << 62; b != 0; b >>= 2) {\n"
                "        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else { r >>= 1; }\n"
                "    }\n"
                "    return (u32)r;\n"
                "}\n"
                "#define PSP_NATIVE_SQRT 1",
            ),
            (
                "    REG_SQRTCNT = 1;\n"
                "    u64 param = (u64)value << 2;\n"
                "    REG_SQRT_PARAM[0] = (u32)param;\n"
                "    REG_SQRT_PARAM[1] = (u32)(param >> 32);\n"
                "    while (REG_SQRTCNT & 0x8000) {\n"
                "    }\n"
                "    return (s32)(REG_SQRT_RESULT + 1) >> 1;",
                "    u64 param = (u64)value << 2;\n"
                "    return (s32)(psp_isqrt64(param) + 1) >> 1;",
            ),
        ],
    )

    # Game/StageLayoutTables.cpp: point bgVram to PSP RAM mirror of Main BG VRAM
    patch_file(
        DECOMP_SRC / "Game" / "StageLayoutTables.cpp",
        OVR_SRC / "Game" / "StageLayoutTables.cpp",
        [
            (
                "void* const StageLayout::bgVram = (void*)0x06000000;",
                '#include "psp_ds_hw.hpp"\nvoid* const StageLayout::bgVram = (void*)g_ds_vram_bg;',
            ),
        ],
    )

    # Minigame/Banner.cpp: "Go!", "Finish" and so on are unpacked into the sprites' tiles
    patch_file(
        DECOMP_SRC / "Minigame" / "Banner.cpp",
        OVR_SRC / "Minigame" / "Banner.cpp",
        [
            (
                "#define MAIN_SPRITE_TILES 0x6400000     // the hardware's addresses\n"
                "#define SUB_SPRITE_TILES 0x6600000",
                "#define MAIN_SPRITE_TILES GX_VRAM_OBJ\n"
                "#define SUB_SPRITE_TILES GXS_VRAM_OBJ",
            ),
        ],
    )

    # Game/ErrorScreen.cpp: avoid raw 0x023FF000 stack walk
    patch_file(
        DECOMP_SRC / "Game" / "ErrorScreen.cpp",
        OVR_SRC / "Game" / "ErrorScreen.cpp",
        [
            (
                "    u32 mainEnd = OSi_MainExArenaEnabled ? 0x027E0000 : 0x023FF000;",
                "    u32 mainEnd = 0x0C000000u;",
            ),
        ],
    )

    # Nitro/OsThread.cpp: redirect OS_THREAD_INFO_POINTER to g_ds_shared
    patch_file(
        DECOMP_SRC / "Nitro" / "OsThread.cpp",
        OVR_SRC / "Nitro" / "OsThread.cpp",
        [
            (
                "#define OS_THREAD_INFO_POINTER (*(OSThreadInfo**)0x027FFFA0)",
                "#define OS_THREAD_INFO_POINTER (*(OSThreadInfo**)(g_ds_shared + 0xFFA0))",
            ),
        ],
    )

    # Nitro/MiUncompress.cpp: VRAM is plain RAM on PSP, no scratch bounce needed
    patch_file(
        DECOMP_SRC / "Nitro" / "MiUncompress.cpp",
        OVR_SRC / "Nitro" / "MiUncompress.cpp",
        [
            (
                "void MI_UncompressLZ16(const void* from, void* to)\n"
                "{\n"
                "    u32 size = (MI_GetUncompressedSize(from) + 1) & ~1;\n"
                "    if ((u32)to - 0x05000000 >= 0x03000000 || size > sizeof(PC_scratch)) {\n"
                "        uncompressLZ16(from, to);\n"
                "        return;\n"
                "    }\n"
                "    uncompressLZ16(from, PC_scratch);\n"
                "    MIi_CpuCopy16(PC_scratch, to, size);\n"
                "}",
                "void MI_UncompressLZ16(const void* from, void* to)\n"
                "{\n"
                "    uncompressLZ16(from, to);\n"
                "}",
            ),
        ],
    )

    # Nitro/Wh.cpp, WmSystem.cpp, WmSync.cpp: redirect 0x027F... shared addresses
    patch_file(
        DECOMP_SRC / "Nitro" / "Wh.cpp",
        OVR_SRC / "Nitro" / "Wh.cpp",
        [
            (
                "#define FRAME_COUNT_AT_START (*(volatile u32*)0x027FFC3C)",
                "#define FRAME_COUNT_AT_START (*(volatile u32*)(g_ds_shared + 0xFC3C))",
            ),
        ],
    )
    patch_file(
        DECOMP_SRC / "Nitro" / "WmSystem.cpp",
        OVR_SRC / "Nitro" / "WmSystem.cpp",
        [
            (
                "#define FIFO_FLAGS (*(volatile u16*)0x027FFF96)",
                "#define FIFO_FLAGS (*(volatile u16*)(g_ds_shared + 0xFF96))",
            ),
        ],
    )
    patch_file(
        DECOMP_SRC / "Nitro" / "WmSync.cpp",
        OVR_SRC / "Nitro" / "WmSync.cpp",
        [
            (
                "#define ALLOWED_CHANNELS (*(volatile u16*)0x027FFCFA)",
                "#define ALLOWED_CHANNELS (*(volatile u16*)(g_ds_shared + 0xFCFA))",
            ),
        ],
    )
    # Nitro/SndCommand.cpp: remove raw 0x04FFF200 emulator register read
    patch_file(
        DECOMP_SRC / "Nitro" / "SndCommand.cpp",
        OVR_SRC / "Nitro" / "SndCommand.cpp",
        [
            (
                "#define EMULATOR_REGISTER (*(volatile u32*)0x04FFF200)      // what the console doesn't have",
                "static volatile u32 psp_emu_snd_reg = 1;\n#define EMULATOR_REGISTER psp_emu_snd_reg",
            ),
        ],
    )
    print("gen_overrides: generated override headers and patched sources.")


if __name__ == "__main__":
    main()

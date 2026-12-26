"""Build Replumbed (New Super Mario Bros. DS) natively for PSP (MIPS32 Allegrex + GE).

Usage:
  python tools/build_psp.py --compile-only   # compile census of all decomp C++ units
  python tools/build_psp.py                  # full build -> build/psp_dist/PSP/GAME/NSMB/EBOOT.PBP
  python tools/build_psp.py --release        # the bot only starts with L+R held -> build/release/PSP/GAME/NSMB/EBOOT.PBP
"""
import concurrent.futures
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

from local_env import pspdev

ROOT = Path(__file__).resolve().parents[1]
PSPDEV = pspdev()
BIN = PSPDEV / "bin"
SDK = PSPDEV / "psp" / "sdk"

DECOMP_SRC = ROOT / "replumbed" / "decomp" / "src"
DECOMP_INC = ROOT / "replumbed" / "decomp" / "include"
DECOMP_CFG = ROOT / "replumbed" / "decomp" / "config"
PC_GAME = ROOT / "replumbed" / "pc" / "game"

BUILD = ROOT / "build"
OVR_INC = BUILD / "override"
OVR_SRC = BUILD / "patched_src"
OBJ = BUILD / "obj"
RELEASE = "--release" in sys.argv
OUT = BUILD / ("psp_release" if RELEASE else "psp")
DIST = BUILD / ("release" if RELEASE else "psp_dist") / "PSP" / "GAME" / "NSMB"
PORT = ROOT / "port"

# Low-level DS hardware / runtime units natively replaced in port/
REPLACED = {
    "Nitro/Init.cpp",
    "Nitro/OsCache.cpp",
    "Nitro/OsException.cpp",
    "Nitro/OsProtection.cpp",
    "Nitro/OsReset.cpp",
    "Nitro/OsSystem.cpp",
    "Nitro/Svc.cpp",
    "Nitro/OsInit.cpp",
    "Nitro/OsIrq.cpp",
    "Nitro/OsTick.cpp",
    "Nitro/OsAlarm.cpp",
    "Nitro/OsLock.cpp",
    "Nitro/OsOwnerInfo.cpp",
    "Nitro/OsEntropy.cpp",
    "Nitro/OsVram.cpp",
    "Nitro/OsConsole.cpp",
    "Nitro/OsPrintf.cpp",
    "Nitro/MiCpuCopy.cpp",
    "Nitro/MiDma.cpp",
    "Nitro/MiDmaCopy.cpp",
    "Nitro/MiGxCommand.cpp",
    "Nitro/Card.cpp",
    "Nitro/CardRom.cpp",
    "Nitro/CardBackup.cpp",
    "Nitro/CardRequest.cpp",
    "Nitro/CardPullOut.cpp",
    "Nitro/FsOverlay.cpp",
    "Nitro/Pxi.cpp",
    "Nitro/PxiHandler.cpp",
    "Nitro/Pm.cpp",
    "Nitro/Rtc.cpp",
    "Nitro/Tp.cpp",
    "Nitro/TpInit.cpp",
    "Nitro/Mic.cpp",
    "Nitro/Ctrdg.cpp",
    "Nitro/Cp.cpp",
    "Nitro/Gx.cpp",
    "Nitro/G2.cpp",
    "Nitro/G3.cpp",
    "Nitro/G3i.cpp",
    "Nitro/G3x.cpp",
    "Nitro/GxVram.cpp",
    "Nitro/GxLoad.cpp",
    "Runtime/Console.cpp",
    "Runtime/Division.cpp",
    "Runtime/Exception.cpp",
    "Runtime/File.cpp",
    "Runtime/Float.cpp",
    "Runtime/Signal.cpp",
    "Runtime/StandardFiles.cpp",
    "Runtime/Stdlib.cpp",
    "Runtime/String.cpp",
    "Runtime/StaticObjects.cpp",
    "Runtime/TypeCompare.cpp",
    "System/Allocation.cpp",
}

# pc/game units kept (pure game logic for widescreen / file select / owner tags / models)
PC_GAME_KEPT = [
    "Owner.cpp",
    "Models.cpp",
    "TitleRows.cpp",
    "Link.cpp",
    "Watch.cpp",
]

# Compiler flags for decomp C++ units (32-bit MIPS Allegrex, zero exceptions/RTTI).
# IMPORTANT: -fno-toplevel-reorder and NO -fdata-sections preserve source declaration order
# of adjacent globals (e.g. Save::mainSave + minigameSave + optionSave cleared as one block).
DECOMP_CXXFLAGS = [
    "-O2", "-G0",
    "-std=gnu++98",
    "-DNSMB_PC", "-DNSMB_PSP",
    "-fno-builtin", "-fno-exceptions", "-fno-rtti",
    "-fsigned-char", "-fshort-wchar",
    "-fno-strict-aliasing",
    "-ffunction-sections",
    "-fno-toplevel-reorder",
    "-mno-check-zero-division",
    "-fwrapv", "-fno-delete-null-pointer-checks",
    "-fno-lifetime-dse", "-fcheck-new",
    # GCC otherwise turns a possible x/0 into `break`, which kills a real PSP (the DS just returns a value).
    "-fno-isolate-erroneous-paths-dereference",
    "-fno-threadsafe-statics", "-fno-use-cxa-atexit",
    "-fsingle-precision-constant",
    "-w",
    f"-I{OVR_INC}",
    f"-I{PORT / 'include'}",
    f"-I{DECOMP_INC}",
    f"-I{PC_GAME}",
]

PORT_CFLAGS = [
    "-O2", "-G0",
    "-ffunction-sections", "-fdata-sections",
    "-Wall", "-Wextra", "-Wdouble-promotion", "-Wfloat-conversion",
    "-fsingle-precision-constant",
    "-D_PSP_FW_VERSION=600",
    "-DNSMB_PC", "-DNSMB_PSP",
    f"-I{SDK / 'include'}",
    f"-I{OVR_INC}",
    f"-I{PORT / 'include'}",
    f"-I{DECOMP_INC}",
    f"-I{PC_GAME}",
]

PORT_CXXFLAGS = [
    "-O2", "-G0",
    "-std=gnu++17",
    "-fno-exceptions", "-fno-rtti",
    "-fsigned-char", "-fshort-wchar",
    "-fno-strict-aliasing",
    "-ffunction-sections", "-fdata-sections",
    "-fno-threadsafe-statics",
    "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wdouble-promotion",
    "-fsingle-precision-constant",
    "-D_PSP_FW_VERSION=600",
    "-DNSMB_PC", "-DNSMB_PSP",
    f"-I{SDK / 'include'}",
    f"-I{OVR_INC}",
    f"-I{PORT / 'include'}",
    f"-I{DECOMP_INC}",
    f"-I{PC_GAME}",
]

if RELEASE:
    PORT_CFLAGS.append("-DNSMB_RELEASE")
    PORT_CXXFLAGS.append("-DNSMB_RELEASE")

LIB_FLAGS = [
    "-lpspaudio", "-lpspgu", "-lpsprtc", "-lpsppower",
    "-lpspdebug", "-lpspdisplay", "-lpspge", "-lpspctrl", "-lm",
]


def run_cmd(cmd):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, errors="replace")
    if r.returncode:
        raise RuntimeError(f"FAILED ({r.returncode}): {' '.join(str(c) for c in cmd[-6:])}\n{r.stdout}\n{r.stderr[:8000]}")
    if "stubs out of order" in (r.stdout + r.stderr).lower():
        raise RuntimeError(f"FATAL: psp-fixup-imports stubs out of order!\n{r.stdout}\n{r.stderr}")
    return r.stdout


def module_of(path: Path) -> int:
    with open(path, encoding="utf-8", errors="replace") as f:
        first = f.readline()
    m = re.match(r"// ov(\d+)", first)
    return int(m[1]) + 1 if m else 0


def header_digest() -> bytes:
    h = hashlib.sha1()
    for root in (OVR_INC, DECOMP_INC):
        if root.exists():
            for p in sorted(root.rglob("*.h*")):
                h.update(p.read_bytes())
    ds_hw = PORT / "include" / "psp_ds_hw.hpp"
    if ds_hw.exists():
        h.update(ds_hw.read_bytes())
    h.update(repr(DECOMP_CXXFLAGS).encode())
    return h.digest()


def compile_decomp_unit(item):
    rel, src_path, out_obj, hdr_hash = item
    key = hashlib.sha1(src_path.read_bytes() + hdr_hash).hexdigest()
    key_file = out_obj.with_suffix(".o.key")
    if out_obj.exists() and key_file.exists() and key_file.read_text() == key:
        return rel, out_obj, False, None
    r = subprocess.run(
        [str(BIN / "psp-g++.exe"), *DECOMP_CXXFLAGS, "-c", str(src_path), "-o", str(out_obj)],
        capture_output=True, text=True, errors="replace",
    )
    if r.returncode != 0:
        return rel, out_obj, False, r.stderr
    key_file.write_text(key)
    return rel, out_obj, True, None


def symbols_of(obj_path: Path):
    data = obj_path.read_bytes()
    shoff, = struct.unpack_from("<I", data, 32)
    size, count, _ = struct.unpack_from("<HHH", data, 46)
    heads = [struct.unpack_from("<10I", data, shoff + i * size) for i in range(count)]
    for h in heads:
        if h[1] != 2:
            continue
        strings = heads[h[6]][4]
        for at in range(h[4], h[4] + h[5], 16):
            name, value, length, info, _, section = struct.unpack_from("<IIIBBH", data, at)
            if name and section and section < 0xFF00:
                end = data.index(b"\0", strings + name)
                yield data[strings + name:end].decode("ascii", errors="replace")


def check_import_stubs(elf_path: Path):
    """Verify .lib.stub ranges do not overlap."""
    data = elf_path.read_bytes()
    e_shoff = struct.unpack_from("<I", data, 32)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 46)
    shstr_off = struct.unpack_from("<I", data, e_shoff + e_shstrndx * e_shentsize + 16)[0]
    sections = []
    for i in range(e_shnum):
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size = struct.unpack_from(
            "<6I", data, e_shoff + i * e_shentsize
        )
        end = data.index(b"\0", shstr_off + sh_name)
        name = data[shstr_off + sh_name:end].decode("ascii", errors="replace")
        sections.append((name, sh_addr, data[sh_offset:sh_offset + sh_size]))
    ranges = []
    for name, _, sec in sections:
        if name != ".lib.stub":
            continue
        for off in range(0, len(sec), 20):
            ptr, flags, counts, nids, start = struct.unpack_from("<5I", sec, off)
            count = counts >> 16
            mod = "?"
            for _, va, content in sections:
                if va and va <= ptr < va + len(content):
                    mod = content[ptr - va:].split(b"\0", 1)[0].decode("ascii", errors="replace")
                    break
            ranges.append((start, start + count * 8, mod, count))
    ranges.sort()
    for a, b in zip(ranges, ranges[1:]):
        if a[1] > b[0]:
            raise SystemExit(f"FATAL: overlapping .lib.stub entries: {a} vs {b}")
    print(f"Verified .lib.stub: {len(ranges)} modules, all contiguous")


def generate_assets_obj():
    """Generate assets.S from decomp/config/assets.txt (populated from .nds ROM at boot)."""
    asset_lines = []
    listing = [
        '    .section .assetlist,"a",@progbits',
        '    .balign 4',
        '    .globl PC_assets',
        'PC_assets:',
    ]
    for line in (DECOMP_CFG / "assets.txt").read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        module, place, size, name = line.split()
        index = int(module[2:]) + 1 if module.startswith("ov") else 0
        kind = {"main": 0, "arm9b": 1, "itcm": 2}.get(module, index + 2)
        asset_lines += [
            f'    .section .asset.m{index},"aw",@progbits',
            '    .balign 32',
            f'    .globl {name}',
            f'{name}:',
            f'    .skip {size}',
        ]
        listing += [f'    .long {kind}, 0x{place}, {size}, {name}']
    listing += ['    .long 0, 0, 0, 0']
    asm_path = OUT / "assets.S"
    obj_path = OUT / "assets.o"
    src = "\n".join(asset_lines + listing) + "\n"
    if not asm_path.exists() or asm_path.read_text(encoding="utf-8") != src:
        asm_path.write_text(src, encoding="utf-8", newline="\n")
    run_cmd([BIN / "psp-gcc.exe", "-G0", "-c", asm_path, "-o", obj_path])
    return obj_path


def main():
    compile_only = "--compile-only" in sys.argv
    OBJ.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)

    # 1. Generate overrides
    sys.path.insert(0, str(ROOT / "tools"))
    import gen_overrides
    gen_overrides.main()

    hdr_hash = header_digest()

    # 2. Collect all decomp + pc/game units
    items = []
    decomp_files = sorted(DECOMP_SRC.rglob("*.cpp"))
    for p in decomp_files:
        rel = p.relative_to(DECOMP_SRC).as_posix()
        if rel in REPLACED:
            continue
        patched = OVR_SRC / rel
        actual = patched if patched.exists() else p
        obj_name = "decomp__" + rel[:-4].replace("/", "__") + ".o"
        items.append((rel, actual, OBJ / obj_name, hdr_hash))

    for name in PC_GAME_KEPT:
        p = PC_GAME / name
        obj_name = "pcgame__" + p.stem + ".o"
        items.append((f"pc/game/{name}", p, OBJ / obj_name, hdr_hash))

    jobs = int(os.environ.get("NSMB_JOBS", str(min(16, os.cpu_count() or 8))))
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        results = list(pool.map(compile_decomp_unit, items))

    failures = [(rel, err) for rel, _, _, err in results if err]
    compiled = sum(1 for _, _, fresh, err in results if fresh and not err)
    print(f"Decomp census: {len(results) - len(failures)}/{len(results)} compiled OK ({compiled} rebuilt, {len(failures)} failed)")
    if failures:
        for rel, err in failures[:15]:
            print(f"--- FAIL: {rel} ---")
            print(err[:1200])
        sys.exit(1)

    if compile_only:
        return

    # 3. Sort decomp units by module and DS symbol address (matches static initializer order)
    address = {}
    for line in (DECOMP_CFG / "symbols.txt").read_text(encoding="utf-8").splitlines():
        part = line.split()
        if len(part) >= 3 and not part[0].startswith("#"):
            address.setdefault(part[2], int(part[1], 16))

    modules = {}
    pcgame_objs = []
    for rel, src_path, out_obj, _ in items:
        if rel.startswith("pc/game/"):
            pcgame_objs.append(out_obj)
            continue
        m = module_of(DECOMP_SRC / rel)
        places = [address[n] for n in symbols_of(out_obj) if n in address]
        modules.setdefault(m, []).append((min(places, default=0xFFFFFFFF), out_obj))

    count = max(modules) + 1
    for m in modules:
        modules[m].sort(key=lambda x: (x[0], str(x[1])))

    # 4. Compile assets.S and port/ sources
    assets_obj = generate_assets_obj()

    def compile_port(src):
        o = OUT / (src.stem + ".o")
        if src.suffix == ".c":
            run_cmd([BIN / "psp-gcc.exe", *PORT_CFLAGS, "-c", src, "-o", o])
        elif src.suffix == ".cpp":
            run_cmd([BIN / "psp-g++.exe", *PORT_CXXFLAGS, "-c", src, "-o", o])
        else:
            run_cmd([BIN / "psp-gcc.exe", "-G0", f"-I{SDK / 'include'}", "-c", src, "-o", o])
        return o

    port_srcs = [p for p in sorted(PORT.glob("*")) if p.suffix in (".c", ".cpp", ".S")]
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        port_objs = list(pool.map(compile_port, port_srcs))
    print(f"Compiled {len(port_objs)} port objects")

    # 5. Generate linker script fragment grouping per-module .data/.bss/.init_array and PC_modules[]
    # Note: we use INSERT AFTER .rodata / .data / .bss via a clean custom section layout
    mod_files = {m: [o for _, o in modules.get(m, [])] for m in range(count)}
    mod_files[0] = mod_files.get(0, []) + pcgame_objs

    def file_secs(m, kinds):
        return [f'    "{o.as_posix()}"({kinds})' for o in mod_files.get(m, [])]

    ld = ["SECTIONS {"]
    # Executable per-module .text placed right after .text (keeps EBOOT small & properly marked RX!)
    ld.append("  .nsmb_text : ALIGN(16) {")
    for m in range(count):
        if m not in modules:
            continue
        ld.append(f"    . = ALIGN(16); PC_text{m} = .;")
        ld.extend(file_secs(m, ".text .text.*"))
        ld.append(f"    PC_textEnd{m} = .;")
    ld.append("  }")
    ld.append("} INSERT AFTER .text;")

    # Per-module .data + .asset + metadata placed after .data (before .bss -> no file bloat!)
    ld.append("SECTIONS {")
    ld.append("  .nsmb_data : ALIGN(32) {")
    ld.append("    PC_allDataStart = .;")
    for m in range(count):
        if m not in modules:
            continue
        ld.append(f"    . = ALIGN(32); PC_data{m} = .;")
        ld.extend(file_secs(m, ".data .data.*"))
        ld.append(f'    "{assets_obj.as_posix()}"(.asset.m{m})')
        ld.append(f"    . = ALIGN(32); PC_dataEnd{m} = .;")
    ld.append("    PC_allDataEnd = .;")
    ld.append("  }")

    ld.append("  .nsmb_meta : ALIGN(32) {")
    for m in range(count):
        ld.append(f"    . = ALIGN(4); PC_init{m} = .;")
        if m in modules:
            ld.extend(file_secs(m, ".init_array .init_array.* .ctors .ctors.*"))
        ld.append(f"    PC_initEnd{m} = .;")
    ld.append("    . = ALIGN(4); PC_modules = .;")
    for m in range(count):
        if m in modules:
            ld.append(f"    LONG(PC_text{m}); LONG(PC_textEnd{m}); LONG(PC_data{m}); LONG(PC_dataEnd{m}); "
                      f"LONG(PC_bss{m}); LONG(PC_bssEnd{m}); LONG(PC_init{m}); LONG(PC_initEnd{m});")
        else:
            ld.append(f"    LONG(0); LONG(0); LONG(0); LONG(0); LONG(0); LONG(0); LONG(PC_init{m}); LONG(PC_initEnd{m});")
    ld.append(f"    PC_moduleCount = .; LONG({count});")
    ld.append('    *(.assetlist)')
    ld.append("  }")
    ld.append("} INSERT AFTER .data;")

    # Per-module .bss (NOLOAD) after .bss
    ld.append("SECTIONS {")
    ld.append("  .nsmb_bss (NOLOAD) : ALIGN(32) {")
    for m in range(count):
        if m not in modules:
            continue
        ld.append(f"    . = ALIGN(32); PC_bss{m} = .;")
        ld.extend(file_secs(m, ".bss .bss.* COMMON"))
        ld.append(f"    . = ALIGN(32); PC_bssEnd{m} = .;")
    ld.append("  }")
    ld.append("} INSERT AFTER .bss;")

    ld_path = OUT / "nsmb_modules.ld"
    ld_path.write_text("\n".join(ld) + "\n", encoding="utf-8", newline="\n")

    all_decomp_objs = [o for m in range(count) for o in mod_files.get(m, [])] + [assets_obj]
    rsp = OUT / "objects.rsp"
    rsp.write_text("\n".join(f'"{o.as_posix()}"' for o in all_decomp_objs) + "\n", encoding="utf-8", newline="\n")

    if "--prx-only" in sys.argv: # quick PSPLink test build
        link_prx(port_objs, rsp, ld, modules, count)
        return

    # 6. Link ELF (using psp-gcc so we don't pull libstdc++; new/delete come from port/psp_alloc.cpp)
    elf = OUT / "replumbed.elf"
    run_cmd([
        BIN / "psp-gcc.exe", "-G0",
        f"-L{SDK / 'lib'}",
        "-Wl,-zmax-page-size=128",
        f"-Wl,-T,{ld_path.as_posix()}",
        *port_objs,
        f"@{rsp.as_posix()}",
        *LIB_FLAGS,
        "-o", elf,
    ])
    run_cmd([BIN / "psp-fixup-imports.exe", elf])
    check_import_stubs(elf)
    print(run_cmd([BIN / "psp-size.exe", elf]).strip())

    # 7. Package PARAM.SFO + EBOOT.PBP (MEMSIZE=1 for 64 MB PSP-2000/3000/Street)
    run_cmd([BIN / "mksfoex.exe", "-d", "MEMSIZE=1", "New Super Mario Bros. (Replumbed)", OUT / "PARAM.SFO"])
    run_cmd([BIN / "psp-strip.exe", elf, "-o", OUT / "strip.elf"])
    run_cmd([
        BIN / "pack-pbp.exe", OUT / "EBOOT.PBP", OUT / "PARAM.SFO",
        "NULL", "NULL", "NULL", "NULL", "NULL", OUT / "strip.elf", "NULL",
    ])
    DIST.mkdir(parents=True, exist_ok=True)
    shutil.copy2(OUT / "EBOOT.PBP", DIST / "EBOOT.PBP")
    shutil.copy2(ROOT / "tools" / "bot_levels.txt", DIST / "bot_levels.txt")
    if not RELEASE:
        shutil.copy2(elf, DIST / "replumbed.elf")
    print(f"SUCCESS: {DIST / 'EBOOT.PBP'} ({(DIST / 'EBOOT.PBP').stat().st_size // 1024} KB)")
    if "--prx" in sys.argv:
        link_prx(port_objs, rsp, ld, modules, count)


def link_prx(port_objs, rsp, ld, modules, count):
    """replumbed.prx for PSPLink, which cannot start the static EBOOT (0x80020148): same objects, relocatable."""
    # ld emits no relocations for LONG(): the module table comes from an object file here, so that it is relocated.
    table = ['    .section .nsmb_modtable,"aw",@progbits', "    .balign 4", "    .globl PC_modules", "PC_modules:"]
    for m in range(count):
        if m in modules:
            table.append(f"    .long PC_text{m}, PC_textEnd{m}, PC_data{m}, PC_dataEnd{m}, "
                         f"PC_bss{m}, PC_bssEnd{m}, PC_init{m}, PC_initEnd{m}")
        else:
            table.append(f"    .long 0, 0, 0, 0, 0, 0, PC_init{m}, PC_initEnd{m}")
    table += ["    .globl PC_moduleCount", "PC_moduleCount:", f"    .long {count}"]
    (OUT / "modtable.S").write_text("\n".join(table) + "\n", encoding="utf-8", newline="\n")
    table_obj = OUT / "modtable.o"
    run_cmd([BIN / "psp-gcc.exe", "-G0", "-c", OUT / "modtable.S", "-o", table_obj])

    prx_ld = [l.replace("PC_modules = .;", f'"{table_obj.as_posix()}"(.nsmb_modtable)') for l in ld
              if not l.lstrip().startswith(("LONG(", "PC_moduleCount"))]
    assert sum(".nsmb_modtable" in l for l in prx_ld) == 1
    ld_path = OUT / "nsmb_modules_prx.ld"
    ld_path.write_text("\n".join(prx_ld) + "\n", encoding="utf-8", newline="\n")

    elf = OUT / "replumbed_prx.elf"
    run_cmd([
        BIN / "psp-gcc.exe", "-G0", f"-L{SDK / 'lib'}", "-Wl,-zmax-page-size=128",
        f"-specs={(SDK / 'lib' / 'prxspecs').as_posix()}",
        f"-Wl,-q,-T,{ld_path.as_posix()}", f"-Wl,-T,{(SDK / 'lib' / 'linkfile.prx').as_posix()}",
        *port_objs, table_obj, SDK / "lib" / "prxexports.o",
        f"@{rsp.as_posix()}", *LIB_FLAGS, "-o", elf,
    ])
    run_cmd([BIN / "psp-fixup-imports.exe", elf])
    check_import_stubs(elf)
    run_cmd([BIN / "psp-prxgen.exe", elf, OUT / "replumbed.prx"])
    print(f"PRX: {OUT / 'replumbed.prx'} ({(OUT / 'replumbed.prx').stat().st_size // 1024} KB)")


if __name__ == "__main__":
    main()

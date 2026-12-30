"""Builds the level solver: the game's own code for this PC, without pictures and sound (sim.elf), and the program that searches (solver.exe).

  python tools/solver/build.py

The code and the header overrides are the PSP build's (tools/build_psp.py), as x86-64 code with 32-bit pointers ("x32"), so that
the game's structures are the console's. Needs clang and lld: MSYS2's clang64, or NSMB_CLANG_BIN names their folder.
"""
import concurrent.futures
import hashlib
import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import build_psp as psp
import gen_overrides

TOOLS = Path(os.environ.get("NSMB_CLANG_BIN", "C:/msys64/clang64/bin"))
OUT = ROOT / "build" / "solver"
OBJ = OUT / "obj"
TARGET = "--target=x86_64-unknown-linux-gnux32"
CODEGEN = [TARGET, "-march=x86-64-v2", "-mno-red-zone", "-O2", "-fno-pic", "-ffunction-sections", "-w"]
INCLUDES = [f"-I{p}" for p in (HERE / "include", psp.OVR_INC, psp.PORT / "include", psp.DECOMP_INC, psp.PC_GAME)]
FLAGS = [*CODEGEN, "-DNSMB_PC", "-DNSMB_PSP", "-DNSMB_SOLVER", "-ffreestanding", "-fno-builtin", "-fno-exceptions", "-fno-rtti",
         "-fsigned-char", "-fshort-wchar", "-fno-strict-aliasing", "-fwrapv", "-fwrapv-pointer",
         "-fno-delete-null-pointer-checks", "-fcheck-new", "-fno-threadsafe-statics", "-fno-use-cxa-atexit",
         "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-fno-vectorize", "-fno-slp-vectorize", *INCLUDES]
# The port's logic that the solver keeps; sim.cpp stands in for the rest (GE, audio, pad, files).
PORT_KEPT = ["psp_sys.cpp", "psp_rom.cpp", "psp_screen.cpp", "psp_alloc.cpp", "psp_save.cpp", "psp_bot.cpp", "ds_vram.cpp"]
NEWLIB = ["-U__INT32_TYPE__", "-D__INT32_TYPE__=long int", "-U__UINT32_TYPE__", "-D__UINT32_TYPE__=long unsigned int"]  # its int32_t
BASE = 0x20000000

# A division by zero ends a PC program; the PSP's CPU goes on (sim.cpp: SIM_sdiv32 and so on).
DIVIDE = re.compile(r'^(\s*)(%[-\w.$"]+) = ([su])(div|rem)(?: exact)? (i8|i16|i32|i64) (\S+), (%[-\w.$"]+)(.*)$')


def guard_divisions(text):
    out, used = [], set()
    for count, line in enumerate(text.split("\n")):
        m = DIVIDE.match(line)
        if not m:
            out.append(line)
            continue
        indent, result, sign, what, size, a, b, _ = m.groups()
        wide = "i64" if size == "i64" else "i32"
        name = f"SIM_{sign}{what}{wide[1:]}"
        used.add(f"declare {wide} @{name}({wide}, {wide}) memory(none)")
        if size == wide:
            out.append(f"{indent}{result} = call {wide} @{name}({wide} {a}, {wide} {b})")
            continue
        t, ext = f"%sim.t{count}", "sext" if sign == "s" else "zext"
        out += [f"{indent}{t}.a = {ext} {size} {a} to i32", f"{indent}{t}.b = {ext} {size} {b} to i32",
                f"{indent}{t}.r = call i32 @{name}(i32 {t}.a, i32 {t}.b)", f"{indent}{result} = trunc i32 {t}.r to {size}"]
    return "\n".join(out) + "".join(d + "\n" for d in sorted(used))


def compile_unit(item):
    src, obj, std, common = item
    key = hashlib.sha1(src.read_bytes() + common).hexdigest()
    key_file = obj.with_suffix(".key")
    if obj.exists() and key_file.exists() and key_file.read_text() == key:
        return None
    clang = TOOLS / "clang.exe"
    if src.suffix == ".S":
        psp.run_cmd([clang, TARGET, "-c", src, "-o", obj])
    else:
        ir = obj.with_suffix(".ll")
        psp.run_cmd([clang, *FLAGS, *(NEWLIB if std != "gnu++98" else []), f"-std={std}", "-S", "-emit-llvm", src, "-o", ir])
        if src.name != "sim.cpp":
            ir.write_text(guard_divisions(ir.read_text(encoding="utf-8")), encoding="utf-8", newline="\n")
        psp.run_cmd([clang, *CODEGEN, "-c", "-x", "ir", ir, "-o", obj])
        ir.unlink()
    key_file.write_text(key)
    return src.name


def main():
    OBJ.mkdir(parents=True, exist_ok=True)
    gen_overrides.main()
    h = hashlib.sha1(repr(FLAGS).encode())
    for root in (psp.OVR_INC, psp.DECOMP_INC):
        for p in sorted(root.rglob("*.h*")):
            h.update(p.read_bytes())
    h.update((psp.PORT / "include" / "psp_ds_hw.hpp").read_bytes())
    common = h.digest()     # what the game's own files depend on; the port's also on:
    for p in [*(psp.PORT / "include").iterdir(), *(HERE / "include").iterdir(), HERE / "sim.h"]:
        h.update(p.read_bytes())
    port_common = h.digest()

    items, modules = [], {}
    for p in sorted(psp.DECOMP_SRC.rglob("*.cpp")):
        rel = p.relative_to(psp.DECOMP_SRC).as_posix()
        if rel in psp.REPLACED:
            continue
        patched = psp.OVR_SRC / rel
        obj = OBJ / ("decomp__" + rel[:-4].replace("/", "__") + ".o")
        items.append((patched if patched.exists() else p, obj, "gnu++98", common))
        modules.setdefault(psp.module_of(p), []).append(obj)
    pc_game, port = [], []
    for p in [psp.PC_GAME / n for n in psp.PC_GAME_KEPT]:
        pc_game.append(OBJ / f"pcgame__{p.stem}.o")
        items.append((p, pc_game[-1], "gnu++98", common))
    for p in [psp.PORT / n for n in PORT_KEPT] + [HERE / "sim.cpp", HERE / "sim_context.S"]:
        port.append(OBJ / f"port__{p.stem}.o")
        items.append((p, port[-1], "gnu++17", port_common))
    failed = []

    def attempt(item):
        try:
            return compile_unit(item)
        except RuntimeError as e:
            failed.append(str(e))
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        fresh = [n for n in pool.map(attempt, items) if n]
    print(f"solver: {len(fresh)} of {len(items)} files compiled, {len(failed)} failed")
    if failed:
        sys.exit("\n".join(f[:3000] for f in failed[:6]))

    # The order in the DS's program is the order in which the static initializers run, as in the PSP build.
    address = {}
    for line in (psp.DECOMP_CFG / "symbols.txt").read_text(encoding="utf-8").splitlines():
        part = line.split()
        if len(part) >= 3 and not part[0].startswith("#"):
            address.setdefault(part[2], int(part[1], 16))
    for m in modules:
        modules[m].sort(key=lambda o: (min((address[n] for n in psp.symbols_of(o) if n in address), default=0xFFFFFFFF), str(o)))
    modules[0] += pc_game
    count = max(modules) + 1

    lines, listing = [], ['    .section .assetlist,"a",@progbits', "    .globl PC_assets", "PC_assets:"]
    for line in (psp.DECOMP_CFG / "assets.txt").read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        module, place, size, name = line.split()
        index = int(module[2:]) + 1 if module.startswith("ov") else 0
        kind = {"main": 0, "arm9b": 1, "itcm": 2}.get(module, index + 2)
        lines += [f'    .section .asset.m{index},"aw",@progbits', "    .balign 32", f"    .globl {name}", f"{name}:", f"    .skip {size}"]
        listing.append(f"    .long {kind}, 0x{place}, {size}, {name}")
    listing.append("    .long 0, 0, 0, 0")
    (OUT / "assets.S").write_text("\n".join(lines + listing) + "\n", newline="\n")
    assets = OBJ / "assets.o"
    psp.run_cmd([TOOLS / "clang.exe", TARGET, "-c", OUT / "assets.S", "-o", assets])

    def each(m, kinds):
        return [f'"{o.as_posix()}"({kinds})' for o in (port if m == "port" else modules.get(m, []))]
    # The port is no module: what a reset of the game clears is only the modules'.
    ld = ["ENTRY(sim_entry)", "SECTIONS {", f". = {BASE:#x};", ".text : {", *each("port", ".text .text.*"), "}"]
    for m in range(count):
        ld += [f".text.m{m} : ALIGN(16) {{ PC_text{m} = .;", *each(m, ".text .text.*"), f"PC_textEnd{m} = .; }}"]
    ld += [".rodata : ALIGN(4096) { *(.rodata .rodata.*) . = ALIGN(4);"]
    for m in range(count):
        ld += [f"PC_init{m} = .;", *each(m, ".init_array .init_array.*"), f"PC_initEnd{m} = .;"]
    ld += ["PC_modules = .;"]
    for m in range(count):
        ld.append(" ".join(f"LONG(PC_{n}{m});" for n in ("text", "textEnd", "data", "dataEnd", "bss", "bssEnd", "init", "initEnd")))
    # From sim_state on is what a snapshot holds; the pictures' memory (.bss of ds_vram's buffers) is in sim_static, behind it.
    ld += [f"PC_moduleCount = .; LONG({count}); *(.assetlist) }}", ". = ALIGN(0x10000); sim_state = .;",
           ".data.port : {", *each("port", ".data .data.*"), "}", ".data : { PC_allDataStart = .;"]
    for m in range(count):
        ld += [f". = ALIGN(32); PC_data{m} = .;", *each(m, ".data .data.*"), f'"{assets.as_posix()}"(.asset.m{m})',
               f". = ALIGN(32); PC_dataEnd{m} = .;"]
    ld += ["PC_allDataEnd = .; }", ".bss.port (NOLOAD) : ALIGN(64) {", *each("port", ".bss .bss.* COMMON"), "}"]
    for m in range(count):
        ld += [f".bss.m{m} (NOLOAD) : ALIGN(32) {{ PC_bss{m} = .;", *each(m, ".bss .bss.* COMMON"), f". = ALIGN(32); PC_bssEnd{m} = .; }}"]
    ld += [". = ALIGN(0x10000); sim_state_end = .;", ".static (NOLOAD) : { *(.sim_static) }", "sim_end = .;",
           "/DISCARD/ : { *(.comment) *(.note.GNU-stack) *(.llvm_addrsig) *(.eh_frame) }", "}"]
    (OUT / "sim.ld").write_text("\n".join(ld) + "\n", newline="\n")
    (OUT / "objects.rsp").write_text("\n".join(f'"{o.as_posix()}"' for m in ["port", *range(count)] for o in (port if m == "port" else modules.get(m, []))) + f'\n"{assets.as_posix()}"\n',
                                     newline="\n")
    psp.run_cmd([TOOLS / "ld.lld.exe", "-m", "elf32_x86_64", "-static", "--no-undefined", "--error-limit=0", "-T", OUT / "sim.ld",
                 f"@{OUT / 'objects.rsp'}", "-o", OUT / "sim.elf", f"-Map={OUT / 'sim.map'}"])
    print(f"solver: {OUT / 'sim.elf'}")
    if (HERE / "solver.cpp").exists():
        psp.run_cmd([TOOLS / "clang++.exe", "-O2", "-std=c++20", "-Wall", "-static", HERE / "solver.cpp", "-o", OUT / "solver.exe"])
        print(f"solver: {OUT / 'solver.exe'}")


if __name__ == "__main__":
    main()

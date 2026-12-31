#!/usr/bin/env python3
"""Build the PSP EBOOT on this computer (Windows x64).

Downloads the PSP compiler and the pinned upstream sources on the first run, compiles, and writes a NSMB folder
to copy to ms0:/PSP/GAME/.

  builder.py                              # asks for the folders
  builder.py OUTPUT_FOLDER [--rom GAME.nds]
  builder.py --package                    # build/builder/nsmb-psp-builder-windows-x64.zip (needs PyInstaller)
"""
# build_psp.py runs inside the frozen program: everything it imports has to be imported here too.
import concurrent.futures  # noqa: F401
import hashlib
import os
import re  # noqa: F401
import runpy
import shutil
import struct  # noqa: F401
import subprocess
import sys
import traceback
import urllib.request
import zipfile
from pathlib import Path

UPSTREAM = "045655c778e577e120c6c01935623996bd7eb23a"  # gminustwo/replumbed v0.0.1, as the submodule
UPSTREAM_URL = f"https://github.com/gminustwo/replumbed/archive/{UPSTREAM}.zip"
TOOLCHAIN_URL = ("https://github.com/dreikk91/persona4-psp/releases/download/toolchain-gcc15.2/"
                 "pspdev-windows-x64-gcc15.2.zip")
TOOLCHAIN_SHA256 = "ba3adc5a33a9119b59b029f7d10df17f2658dc89f9c3fcec660b235a91ff5020"
# The C++ compiler of the same GCC build, which that archive lacks.
CXX_URL = ("https://github.com/dreikk91/replumbed-psp/releases/download/toolchain-gcc15.2/"
           "pspdev-cxx-windows-x64-gcc15.2.zip")
CXX_SHA256 = "4f63e5ad08105cbf98eaa0fa7ecf34d4d714256f364a6234cf42dc9cfba5a03c"

FROZEN = getattr(sys, "frozen", False)
SOURCE = Path(sys._MEIPASS) / "source" if FROZEN else Path(__file__).resolve().parents[1]
CACHE = Path(os.environ.get("LOCALAPPDATA", str(Path.home()))) / "nsmb-psp-builder"
LICENSES = ("LICENSE", "THIRD_PARTY.md", "README.md")


def download(url, path, sha256=None):
    if path.exists():
        return path
    print(f"Downloading {url}", flush=True)
    part = path.with_name(path.name + ".part")
    digest = hashlib.sha256()
    with urllib.request.urlopen(url, timeout=60) as response, part.open("wb") as out:
        while chunk := response.read(1 << 20):
            digest.update(chunk)
            out.write(chunk)
    if sha256 and digest.hexdigest() != sha256:
        part.unlink()
        raise SystemExit(f"Checksum mismatch: {url}")
    part.replace(path)
    return path


def unpack(archive, to):
    """Extract once; a marker tells a complete extraction from an interrupted one."""
    done = to / ".complete"
    if not done.exists():
        print(f"Extracting {archive.name}", flush=True)
        shutil.rmtree(to, ignore_errors=True)
        with zipfile.ZipFile(archive) as z:
            z.extractall(to)
        done.touch()
    return to


def build(out: Path, rom: Path | None):
    CACHE.mkdir(parents=True, exist_ok=True)
    toolchain = unpack(download(TOOLCHAIN_URL, CACHE / "pspdev.zip", TOOLCHAIN_SHA256), CACHE / "toolchain")
    with zipfile.ZipFile(download(CXX_URL, CACHE / "pspdev-cxx.zip", CXX_SHA256)) as z:
        z.extractall(toolchain)
    pspdev = next(toolchain.rglob("psp-gcc.exe")).parents[1]
    upstream = unpack(download(UPSTREAM_URL, CACHE / f"replumbed-{UPSTREAM}.zip"), CACHE / "upstream")

    work = CACHE / "work"
    for folder in ("port", "tools"):
        shutil.rmtree(work / folder, ignore_errors=True)
        shutil.copytree(SOURCE / folder, work / folder, ignore=shutil.ignore_patterns("__pycache__"))
    shutil.copytree(upstream / f"replumbed-{UPSTREAM}", work / "replumbed", dirs_exist_ok=True)

    command = [sys.executable] if FROZEN else [sys.executable, str(Path(__file__).resolve())]
    subprocess.run([*command, "--build-worker", str(work / "tools" / "build_psp.py"), "--release"],
                   env={**os.environ, "PSPDEV": str(pspdev)}, check=True)

    game = out / "NSMB"
    shutil.copytree(work / "build" / "release" / "PSP" / "GAME" / "NSMB", game, dirs_exist_ok=True)
    if rom:
        shutil.copy2(rom, game / "nsmb.nds")
    print(f"\nDone. Copy {game} to ms0:/PSP/GAME/" + ("" if rom else " and put your ROM in it as nsmb.nds"))


def package():
    root = SOURCE
    out = root / "build" / "builder"
    stage = out / "source"
    shutil.rmtree(out, ignore_errors=True)
    # Only what git tracks goes into the package: no local settings, ROMs or build output.
    tracked = subprocess.run(["git", "ls-files", "port", "tools", *LICENSES], cwd=root,
                             capture_output=True, text=True, check=True).stdout.split()
    for name in tracked:
        (stage / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root / name, stage / name)
    subprocess.run([sys.executable, "-m", "PyInstaller", "--noconfirm", "--onefile", "--console",
                    "--name", "nsmb-psp-builder", "--add-data", f"{stage}{os.pathsep}source",
                    "--distpath", str(out / "dist"), "--workpath", str(out / "work"), "--specpath", str(out),
                    str(root / "tools" / "builder.py")], check=True)
    archive = out / "nsmb-psp-builder-windows-x64.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(out / "dist" / "nsmb-psp-builder.exe", "nsmb-psp-builder.exe")
        for name in LICENSES:
            z.write(root / name, name)
    print(archive)


def ask():
    from tkinter import Tk, filedialog
    window = Tk()
    window.withdraw()
    window.attributes("-topmost", True)  # or the dialogs can open behind the console
    print("PSP builder for Replumbed. Two windows will ask you to choose files.\n")
    print("Step 1 of 2: choose the OUTPUT FOLDER. The NSMB folder is created in it.", flush=True)
    out = filedialog.askdirectory(parent=window, title="Step 1 of 2: output folder")
    if not out:
        raise SystemExit("No output folder chosen.")
    print(f"  {out}\n")
    print("Step 2 of 2: choose your ROM, the .nds file of the USA version.")
    print("  Cancel to copy it yourself later.", flush=True)
    rom = filedialog.askopenfilename(parent=window, title="Step 2 of 2: your .nds file",
                                     filetypes=[("Nintendo DS ROM", "*.nds")])
    window.destroy()
    print(f"  {rom or 'skipped'}\n")
    print("Building. The first run downloads about 100 MB and takes a few minutes.\n", flush=True)
    return Path(out), Path(rom) if rom else None


def main(args):
    if args[:1] == ["--build-worker"]:
        script = Path(args[1])
        sys.path.insert(0, str(script.parent))
        sys.argv = args[1:]
        runpy.run_path(str(script), run_name="__main__")
        return
    if args == ["--package"]:
        package()
        return
    if args:
        rom = Path(args[args.index("--rom") + 1]) if "--rom" in args else None
        build(Path(args[0]), rom)
        return
    try:
        build(*ask())
    except (Exception, SystemExit):  # keep the console open when started by a double click
        traceback.print_exc()
    input("Press Enter to close.")


if __name__ == "__main__":
    main(sys.argv[1:])

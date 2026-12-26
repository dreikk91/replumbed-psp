#!/usr/bin/env python3
"""Convert Nintendo DS TAS movies (.bk2, .zip containing .bk2, or .dsm) to compact PSP tas.bin.

Usage:
  python tools/convert_tas.py build/tas/5704M.zip build/psp_dist/PSP/GAME/NSMB/tas.bin \
      [--start-frame N] [--widescreen] [--keep-save] [--anchors anchors.txt]

Also supports deploying directly to PPSSPP memstick with --deploy.
"""
import argparse
import io
import json
import re
import shutil
import struct
import zipfile
from pathlib import Path

from local_env import ppsspp_dir

# DS PAD bitmask (matches Nitro/Pad.hpp)
PAD_A      = 1 << 0
PAD_B      = 1 << 1
PAD_SELECT = 1 << 2
PAD_START  = 1 << 3
PAD_RIGHT  = 1 << 4
PAD_LEFT   = 1 << 5
PAD_UP     = 1 << 6
PAD_DOWN   = 1 << 7
PAD_R      = 1 << 8
PAD_L      = 1 << 9
PAD_X      = 1 << 10
PAD_Y      = 1 << 11

TAS_FLAG_FORCE_43   = 1 << 0
TAS_FLAG_BLANK_SAVE = 1 << 1
TAS_FLAG_ANCHORS    = 1 << 2


def parse_bk2_bytes(bk2_bytes: bytes):
    """Parse BizHawk NDS .bk2 archive -> (frames, rtc_tuple)."""
    rtc = (0, 7, 27, 11, 25, 12)  # default 2000-07-27 11:25:12
    with zipfile.ZipFile(io.BytesIO(bk2_bytes)) as zf:
        if "SyncSettings.json" in zf.namelist():
            try:
                ss = json.loads(zf.read("SyncSettings.json").decode("utf-8", "replace"))
                it = ss.get("o", {}).get("InitialTime", "")
                m = re.match(r"(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})", it)
                if m:
                    yr, mo, dy, hr, mn, sc = (int(x) for x in m.groups())
                    rtc = (max(0, yr - 2000), mo, dy, hr, mn, sc)
            except Exception:
                pass

        log_text = zf.read("Input Log.txt").decode("utf-8", "replace").splitlines()

    # Determine button column indices from LogKey
    key_line = ""
    for line in log_text[:10]:
        if line.startswith("LogKey:"):
            key_line = line[len("LogKey:"):]
            break

    # Typical BizHawk MelonDS LogKey:
    # #Mic Volume|Touch X|Touch Y|GBA Light Sensor|Up|Down|Left|Right|Start|Select|B|A|Y|X|L|R|LidOpen|LidClose|Touch|Power|
    cols = [c.strip() for c in key_line.lstrip("#").split("|") if c.strip()]
    # Numeric prefix fields are comma-separated before the button string in BizHawk Input Log
    num_fields = {"Mic Volume", "Touch X", "Touch Y", "GBA Light Sensor"}
    num_idx = {}
    btn_idx = {}
    ni = 0
    bi = 0
    for c in cols:
        if c in num_fields:
            num_idx[c] = ni
            ni += 1
        else:
            btn_idx[c] = bi
            bi += 1

    tx_col = num_idx.get("Touch X", 1)
    ty_col = num_idx.get("Touch Y", 2)
    bmap = [
        (btn_idx.get("A", 7), PAD_A),
        (btn_idx.get("B", 6), PAD_B),
        (btn_idx.get("Select", 5), PAD_SELECT),
        (btn_idx.get("Start", 4), PAD_START),
        (btn_idx.get("Right", 3), PAD_RIGHT),
        (btn_idx.get("Left", 2), PAD_LEFT),
        (btn_idx.get("Up", 0), PAD_UP),
        (btn_idx.get("Down", 1), PAD_DOWN),
        (btn_idx.get("R", 11), PAD_R),
        (btn_idx.get("L", 10), PAD_L),
        (btn_idx.get("X", 9), PAD_X),
        (btn_idx.get("Y", 8), PAD_Y),
    ]
    touch_col = btn_idx.get("Touch", 14)

    frames = []
    for line in log_text:
        if not line.startswith("|"):
            continue
        inner = line.strip("|")
        parts = inner.split(",")
        if len(parts) < ni + 1:
            continue
        tx = max(0, min(255, int(parts[tx_col])))
        ty = max(0, min(191, int(parts[ty_col])))
        bstr = parts[ni]
        mask = 0
        for idx, bit in bmap:
            if idx < len(bstr) and bstr[idx] != ".":
                mask |= bit
        touch = 1 if (touch_col < len(bstr) and bstr[touch_col] != ".") else 0
        frames.append((mask, tx, ty, touch))
    return frames, rtc


def parse_dsm_bytes(dsm_bytes: bytes):
    """Parse DeSmuME .dsm text file -> (frames, rtc_tuple)."""
    rtc = (0, 1, 1, 0, 0, 0)
    lines = dsm_bytes.decode("utf-8", "replace").splitlines()
    # DeSmuME format: |0|RLDUTSBAWEYX.|xxx yyy p| (order: R L D U T(Start) S(Select) B A Y X W(L) E(R) ...)
    dsm_bits = [
        (0, PAD_RIGHT), (1, PAD_LEFT), (2, PAD_DOWN), (3, PAD_UP),
        (4, PAD_START), (5, PAD_SELECT), (6, PAD_B), (7, PAD_A),
        (8, PAD_Y), (9, PAD_X), (10, PAD_L), (11, PAD_R),
    ]
    frames = []
    for line in lines:
        if line.startswith("rtcStartNew "):
            m = re.search(r"(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})", line)
            if m:
                yr, mo, dy, hr, mn, sc = (int(x) for x in m.groups())
                rtc = (max(0, yr - 2000), mo, dy, hr, mn, sc)
        if not line.startswith("|"):
            continue
        segs = line.split("|")
        if len(segs) < 4:
            continue
        bstr = segs[2]
        mask = 0
        for idx, bit in dsm_bits:
            if idx < len(bstr) and bstr[idx] != ".":
                mask |= bit
        tparts = segs[3].split()
        tx = max(0, min(255, int(tparts[0]))) if len(tparts) >= 3 else 0
        ty = max(0, min(191, int(tparts[1]))) if len(tparts) >= 3 else 0
        touch = 1 if (len(tparts) >= 3 and int(tparts[2]) != 0) else 0
        frames.append((mask, tx, ty, touch))
    return frames, rtc


def load_movie(path: Path):
    raw = path.read_bytes()
    if path.suffix.lower() == ".dsm":
        return parse_dsm_bytes(raw)
    if path.suffix.lower() == ".bk2":
        return parse_bk2_bytes(raw)
    if path.suffix.lower() == ".zip":
        with zipfile.ZipFile(io.BytesIO(raw)) as zf:
            for name in zf.namelist():
                if name.lower().endswith(".bk2"):
                    return parse_bk2_bytes(zf.read(name))
                if name.lower().endswith(".dsm"):
                    return parse_dsm_bytes(zf.read(name))
    raise ValueError(f"Unsupported TAS movie file: {path}")


def rle_encode(frames):
    runs = []
    for f in frames:
        if runs and runs[-1][0] == f and runs[-1][1] < 65535:
            runs[-1] = (f, runs[-1][1] + 1)
        else:
            runs.append((f, 1))
    return runs


def parse_anchors(path: Path):
    """Parse anchor file: each line '<scene_id> <flags> <tas_frame>' (comments with #)."""
    anchors = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        scene_id = int(parts[0], 0)
        flags = int(parts[1], 0) if len(parts) > 2 else 0
        tas_frame = int(parts[-1], 0)
        anchors.append((scene_id, flags, tas_frame))
    return anchors


def main():
    ap = argparse.ArgumentParser(description="Convert DS TAS (.bk2/.dsm/.zip) to PSP tas.bin")
    ap.add_argument("input", type=Path, help="Input .bk2, .dsm, or .zip containing one")
    ap.add_argument("output", type=Path, nargs="?", default=Path("build/psp_dist/PSP/GAME/NSMB/tas.bin"))
    ap.add_argument("--start-frame", type=int, default=0, help="First TAS frame to start at (skips DS BIOS)")
    ap.add_argument("--widescreen", action="store_true", help="Keep 16:9 widescreen instead of 4:3 DS sync width")
    ap.add_argument("--keep-save", action="store_true", help="Use existing nsmb.sav instead of blank in-memory save")
    ap.add_argument("--anchors", type=Path, default=None, help="Optional scene-sync anchor table file")
    ap.add_argument("--deploy", action="store_true", help="Also copy tas.bin to PPSSPP memstick")
    args = ap.parse_args()

    frames, rtc = load_movie(args.input)
    runs = rle_encode(frames)
    anchors = parse_anchors(args.anchors) if args.anchors else []

    flags = 0
    if not args.widescreen:
        flags |= TAS_FLAG_FORCE_43
    if not args.keep_save:
        flags |= TAS_FLAG_BLANK_SAVE
    if anchors:
        flags |= TAS_FLAG_ANCHORS

    header = struct.pack(
        "<4sHHIII6BHI",
        b"NTAS",
        1,
        flags,
        args.start_frame,
        len(runs),
        len(frames),
        rtc[0], rtc[1], rtc[2], rtc[3], rtc[4], rtc[5],
        len(anchors),
        0,
    )
    assert len(header) == 32

    out = bytearray(header)
    for scene_id, aflags, tframe in anchors:
        out += struct.pack("<HHI", scene_id, aflags, tframe)
    for (mask, tx, ty, touch), cnt in runs:
        out += struct.pack("<HBBBBH", mask, tx, ty, touch, 0, cnt)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(out)
    print(f"Wrote {args.output} ({len(out)} bytes): {len(frames)} frames ({len(frames)/60.0:.1f}s) "
          f"in {len(runs)} RLE runs, start={args.start_frame}, anchors={len(anchors)}, "
          f"RTC=20{rtc[0]:02d}-{rtc[1]:02d}-{rtc[2]:02d} {rtc[3]:02d}:{rtc[4]:02d}:{rtc[5]:02d}")

    if args.deploy:
        dst = ppsspp_dir() / "memstick" / "PSP" / "GAME" / "NSMB" / "tas.bin"
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(args.output, dst)
        print(f"Deployed to {dst}")


if __name__ == "__main__":
    main()

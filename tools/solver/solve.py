"""Finds the inputs with which tools/bot_levels.txt beats the levels, for the bot of the PSP version (port/psp_bot.cpp).

  python tools/solver/solve.py [-t seconds] [level ...]   searches for these, or for all that aren't in the file
  python tools/solver/solve.py --check                    plays all that are in the file

Not solved yet: 7-8, 7-9, 8-2, 8-9, 8-10, 8-12. To see how far solver.exe gets with one, set SOLVER_WAY=1: it prints
the keys to the nearest place now and then. With these in SOLVER_FROM it goes on from there.

Build it first: python tools/solver/build.py. The game itself is needed too: the .nds file in the repository's folder.
"""
import argparse
import concurrent.futures
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILD = ROOT / "build/solver"
FILE = ROOT / "tools/bot_levels.txt"
STAGES = [9, 10, 10, 11, 11, 12, 11, 12]    # of each world

# Places to go to first where the way to the goal isn't to be seen on the map: area (from 0), x, y in pixels[, the event a switch there causes]
# (65: gets a mini mushroom there, 66: hits the block above with the head, 67: or one that flies about there; below 0: the event ends soon, the next stop must be reached before).
STOPS = {
    "2-3": ["1,2088,584,-48", "1,2600,504", "1,3140,1300"],
    "2-4": ["0,2984,440,3"],
    "2-9": ["1,1040,360,1", "1,2464,344,24"],
    "2-7": ["1,608,592"],
    "3-7": ["0,1824,1240,2", "0,2120,1256,-1", "1,208,952"],
    "7-7": ["0,1344,936", "0,1384,810", "0,1208,730", "0,1310,695", "0,1256,622", "0,1184,600"],
    "7-8": ["1,584,664,65", "1,184,536", "1,184,448", "1,600,528,66", "1,600,528,66", "1,600,528,66", "1,600,424"],
    "7-9": ["0,952,484,66", "0,952,416,3", "0,192,488,67", "0,48,488", "0,190,412,1"],
    "4-8": ["0,1880,330,2", "1,88,730,3"],
    "5-7": ["1,2960,464,1"],
}


def solver(*args, timeout=None):
    rom = next(ROOT.glob("*.nds"))
    return subprocess.run([BUILD / "solver.exe", BUILD / "sim.elf", rom, *args], capture_output=True, text=True, timeout=timeout)


def key(level):
    return tuple(map(int, level.split("-")))


def read():
    lines = FILE.read_text().splitlines() if FILE.exists() else []
    return {lines[i].split()[0]: "\n".join(lines[i:i + 3]) + "\n" for i in range(0, len(lines), 3)}


def write(levels):
    FILE.write_text("".join(levels[l] for l in sorted(levels, key=key)), newline="\n")


def search(level, seconds):
    try:
        run = solver("solve", level, "10", *STOPS.get(level, []), timeout=seconds)
    except subprocess.TimeoutExpired as e:
        log = e.stderr or b""
        return None, log.decode(errors="replace") if isinstance(log, bytes) else log
    return run.stdout if run.returncode == 0 else None, run.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-t", "--time", type=int, default=120, help="seconds for each level")
    parser.add_argument("-j", "--jobs", type=int, default=max(os.cpu_count() - 1, 1), help="how many at once; each takes up to 1.5 GB")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("levels", nargs="*")
    args = parser.parse_args()
    known = read()
    if args.check:
        run = solver("play", FILE)
        print(run.stdout, end="")
        sys.exit(run.returncode)
    todo = args.levels or [f"{w}-{s}" for w, count in enumerate(STAGES, 1) for s in range(1, count + 1) if f"{w}-{s}" not in known]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        runs = {pool.submit(search, level, args.time): level for level in todo}
        for run in concurrent.futures.as_completed(runs):
            found, log = run.result()
            if found:
                known[runs[run]] = found
                write(known)
            print(runs[run], "found:" if found else "NOT found:", (log.strip().splitlines() or ["no output"])[-1], flush=True)
    print(f"{len(known)} of {sum(STAGES)} levels are in {FILE.relative_to(ROOT)}")


if __name__ == "__main__":
    main()

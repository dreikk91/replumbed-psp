# Replumbed for PSP

A native PSP port of [Replumbed](https://github.com/gminustwo/replumbed), the decompilation of New Super Mario Bros. (Nintendo DS).
The game's code is compiled for the PSP's CPU; `port/` replaces the DS hardware: graphics on the GE, sound, input, saves and files.

**No game data is included.** You need your own `.nds` file of the USA version (game code `A2DE`).
This is an unofficial fan project, not affiliated with or endorsed by Nintendo or the authors of Replumbed.

## Status

Runs on real hardware through PSPLink. Development build: only part of the game has been tested (title, intro, the first world map, level 1-1).

A PSP with 64 MB of memory (PSP-2000 or later) and custom firmware are required.

## Build

On Windows, with [pspdev](https://github.com/pspdev/pspdev) and Python 3:

```
git clone --recurse-submodules <this repository>
```

Create `local.env` in the repository's folder, or set the same environment variables:

```
PSPDEV=C:/path/to/pspdev
PPSSPP_DIR=C:/path/to/ppsspp
```

`PPSSPP_DIR` is only needed for `tools/run_ppsspp.py`. Then:

```
python tools/build_psp.py              # build/psp_dist/PSP/GAME/NSMB/EBOOT.PBP
python tools/build_psp.py --prx-only   # build/psp/replumbed.prx, for PSPLink
```

## Install

Copy the `NSMB` folder to `ms0:/PSP/GAME/` and put your ROM next to `EBOOT.PBP` as `nsmb.nds`.
The save is written to `SAVES/nsmb.sav` in the same folder, the log to `nsmb_psp.log`.

## Automated runs

- `tools/bot_tour.txt`: copy it as `bot.txt` next to `EBOOT.PBP`, and a bot plays through levels of all worlds.
- `tools/convert_tas.py` converts a TAS movie (`.bk2`, `.dsm`) to `tas.bin`, played back if it is next to `EBOOT.PBP`.

Both start from a blank save in memory and leave yours alone (except a movie converted with `--keep-save`). SELECT+START stops them.

## Layout

| Path | Contents |
|---|---|
| `port/` | The PSP side: 3D (`ds_gx3d`, `ds_gxlist`, `ge_3d`), 2D (`ge_2d`), sound, input, files, saves |
| `tools/` | Build, override generator, PPSSPP runner, TAS converter |
| `replumbed/` | Upstream, as a git submodule at a fixed commit. It is never modified: `tools/gen_overrides.py` writes patched copies of a few files to `build/` |

To move to a newer upstream: `git -C replumbed checkout <tag>`, rebuild, test, then commit the `replumbed` entry.

## Licence

GPL-3.0, like Replumbed: see [LICENSE](LICENSE).

# Replumbed for PSP

A native PSP port of [Replumbed](https://github.com/gminustwo/replumbed), the decompilation of New Super Mario Bros. (Nintendo DS).
The game's code is compiled for the PSP's CPU; `port/` replaces the DS hardware: graphics on the GE, sound, input, saves and files.

**No game data is included.** You need your own `.nds` file of the USA version (game code `A2DE`).
This is an unofficial fan project, not affiliated with or endorsed by Nintendo or the authors of Replumbed.

## Status

Runs on real hardware. On a PSP the built-in bot has beaten 80 of the 86 levels at about 60 game frames per second (build 12, several runs). It has no inputs for 7-8, 7-9, 8-2, 8-9, 8-10 and 8-12, so these are untested. Manual play has been tested much less.

All 18 one-player minigames start, run and quit on a PSP at about 60 frames per second (build 14); none has been played to its end by hand.

Mario vs. Luigi and the minigames' Vs. Battle do not work: they need a link between two consoles, which the port does not have. Mario vs. Luigi reports an interrupted connection, Vs. Battle stays in the menu.

A PSP with 64 MB of memory (PSP-2000 or later) and custom firmware are required.

## Builder (Windows x64)

Download `nsmb-psp-builder-windows-x64.zip` from the releases, extract it and run `nsmb-psp-builder.exe`. It asks in two steps for an output folder and, optionally, your `.nds` file. On the first run it downloads the PSP compiler (about 100 MB) and the upstream sources, then writes the `NSMB` folder. No Python or PSPDEV installation is needed.

From the command line: `nsmb-psp-builder.exe OUTPUT_FOLDER --rom GAME.nds`.

## Build from source

On Windows, with [pspdev](https://github.com/pspdev/pspdev) and Python 3:

```
git clone --recurse-submodules https://github.com/dreikk91/replumbed-psp
cd replumbed-psp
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
python tools/build_psp.py --release    # build/release/PSP/GAME/NSMB/EBOOT.PBP, where only L+R starts the bot
python tools/builder.py --package      # the builder above (needs PyInstaller)
```

## Install

Copy the `NSMB` folder to `ms0:/PSP/GAME/` and put your ROM next to `EBOOT.PBP` as `nsmb.nds`.
The save is written to `SAVES/nsmb.sav` in the same folder, the log to `nsmb_psp.log`.

## Controls

### Menus, map and levels

| PSP | DS | Action |
|---|---|---|
| D-pad, analog stick | D-pad | Move; choose in menus |
| Circle | A | Jump; accept in menus |
| Cross | B | Jump; back in menus |
| Square, Triangle | Y, X | Hold to run; throw fireballs |
| L, R | L, R | Look left or right, in levels and on the world map |
| START | START | Pause |
| Hold SELECT, press L | | Show the lower screen; again to go back |
| Hold SELECT, press R | | Hide or show the line with the frame rate |

This is the game's default layout. The other one in the game's options jumps with Circle and Triangle and runs with Cross and Square.

**Stored item:** the DS drops it when you touch it on the lower screen. Here, hold SELECT and press L, move the pointer to the item (lower right) with the analog stick and press R. Then hold SELECT and press L again. The game does not stop meanwhile, and the stick moves Mario too.

### Minigames

Both DS screens are shown side by side; the pointer is on the lower one, to the right.

| PSP | Action |
|---|---|
| D-pad, analog stick | Move the pointer |
| Circle, R | Touch (hold to drag) |
| Cross | Back; in a game, pause |
| L, Triangle, Square | Blow into the microphone (Balloon Racing) |
| START | Pause |

### Bot and recorded movies

| PSP | Action |
|---|---|
| Hold L+R while the game starts | Start the bot |
| SELECT+START | Stop the bot or the movie |

## Automated runs

- Hold L+R while the game starts and a bot beats the levels one after another without being hit (80 of 86; not yet 7-8, 7-9, 8-2, 8-9, 8-10, 8-12). It needs `bot_levels.txt` (the build puts it there) next to `EBOOT.PBP`. `tools/bot_tour.txt`, copied there as `bot.txt`, has its settings and in development builds starts it without the buttons: instead of `all` it takes a list (`stages 1-1 8-11`); a line `fast` runs the game as fast as it can and shows only one frame in 32.
- `tools/solver/` finds these inputs: it builds the same game logic for the computer and searches in it. Whatever changes that logic can make them wrong: `python tools/solver/build.py`, then `python tools/solver/solve.py --check`.
- `tools/convert_tas.py` converts a TAS movie (`.bk2`, `.dsm`) to `tas.bin`, played back if it is next to `EBOOT.PBP`.

Both start from a blank save in memory and leave yours alone (except a movie converted with `--keep-save`). SELECT+START stops them.

## Layout

| Path | Contents |
|---|---|
| `port/` | The PSP side: 3D (`ds_gx3d`, `ds_gxlist`, `ge_3d`), 2D (`ge_2d`), sound, input, files, saves |
| `tools/` | Build, override generator, PPSSPP runner, TAS converter, level solver |
| `replumbed/` | Upstream, as a git submodule at a fixed commit. It is never modified: `tools/gen_overrides.py` writes patched copies of a few files to `build/` |

To move to a newer upstream: `git -C replumbed checkout <tag>`, rebuild, test, then commit the `replumbed` entry.

## Credits

- [Replumbed](https://github.com/gminustwo/replumbed) by [gminustwo](https://github.com/gminustwo): the decompilation and PC port this project is based on.
- [NSMB-Code-Reference](https://github.com/MammaMiaTeam/NSMB-Code-Reference): names and addresses used by Replumbed.
- [PSPDEV and PSPSDK](https://github.com/pspdev): the toolchain and libraries.

## License

GPL-3.0-or-later, like Replumbed: see [LICENSE](LICENSE). It does not cover the game's code or data: see [THIRD_PARTY.md](THIRD_PARTY.md).

# Third-party notices

This project is under the GNU General Public License, version 3 or later ([LICENSE](LICENSE)). It is derived from [Replumbed](https://github.com/gminustwo/replumbed) by [gminustwo](https://github.com/gminustwo), which has the same license.

## Upstream

`replumbed/` is a git submodule and keeps its own license. As its README states, that license covers the port's own code only, not the game's: neither the decompiled source in `decomp/` nor the game code that a build contains in compiled form.

For this reason no EBOOT.PBP is distributed. It is built on the user's computer.

## Game

No game code, assets or data are included in this repository or its releases, and no license here grants rights to them. New Super Mario Bros. is a trademark of Nintendo. This is an unofficial project, not affiliated with or endorsed by Nintendo or the authors of Replumbed.

## Tools

The builder downloads the [PSPDEV](https://github.com/pspdev) toolchain; its license texts are in the download, and its corresponding source is in the same [release](https://github.com/dreikk91/persona4-psp/releases/tag/toolchain-gcc15.2). The C++ compiler added to it (release `toolchain-gcc15.2` of this repository) is built from the same GCC commit; the same source archive applies. The packaged builder contains Python, Tcl/Tk and the PyInstaller bootloader, each under its own license.

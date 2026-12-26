"""Settings of this machine: KEY=VALUE lines in local.env (not in git) next to the tools folder.

Real environment variables win over the file. Keys: PSPDEV (toolchain folder), PPSSPP_DIR (folder of PPSSPPWindows64.exe).
"""
import os
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def load():
    path = ROOT / "local.env"
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            key, eq, value = line.partition("=")
            if eq and not key.lstrip().startswith("#"):
                os.environ.setdefault(key.strip(), value.strip())


def pspdev() -> Path:
    load()
    if os.environ.get("PSPDEV"):
        return Path(os.environ["PSPDEV"])
    gcc = shutil.which("psp-gcc")
    if gcc:
        return Path(gcc).resolve().parents[1]
    raise SystemExit("Set PSPDEV to the pspdev toolchain folder (environment variable or local.env)")


def ppsspp_dir() -> Path:
    load()
    if os.environ.get("PPSSPP_DIR"):
        return Path(os.environ["PPSSPP_DIR"])
    raise SystemExit("Set PPSSPP_DIR to the PPSSPP folder (environment variable or local.env)")

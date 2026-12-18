"""Select one Agni driver for standalone and project test operations."""
import os
from pathlib import Path
import sys


def find_agni(explicit=None) -> Path:
    selected = explicit or os.environ.get("AGNI_BIN", "").strip()
    if selected:
        path = Path(selected).expanduser()
        if not path.is_file():
            raise FileNotFoundError(f"Agni executable not found at {path}")
        return path.absolute()

    root = Path(__file__).resolve().parents[1]
    name = "agni.exe" if os.name == "nt" else "agni"
    for directory in ("build-release", "build", "build-debug", "build/Release", "build/Debug"):
        path = root / directory / name
        if path.is_file():
            return path
    raise FileNotFoundError("Build agni or set AGNI_BIN to the executable path")


def unittest_agni() -> Path:
    # Leave unittest selectors (including class.method) and options in argv.
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg = Path(sys.argv[1])
        if arg.is_file() or arg.parent != Path(".") or arg.name in ("agni", "agni.exe"):
            return find_agni(sys.argv.pop(1))
    return find_agni()

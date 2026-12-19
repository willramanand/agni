"""Stage CMake-built probes where they can find the installed standard library."""
import os
from pathlib import Path
import shutil


def stage_probe(work: Path, build: Path, name: str) -> Path:
    suffix = ".exe" if os.name == "nt" else ""
    probe = Path(os.environ.get("AGNI_FRONTEND_PROBE") or build / f"{name}{suffix}")
    source = Path(__file__).resolve().parents[1] / "stdlib"
    shutil.copytree(source, work / "share" / "agni" / "stdlib")
    binary = work / "bin" / probe.name
    binary.parent.mkdir()
    return Path(shutil.copy2(probe, binary))

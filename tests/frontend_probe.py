"""Installed layout for temporary executables linked to the Agni frontend."""
from pathlib import Path
import shutil


def stage_probe(work: Path, name: str) -> Path:
    # The frontend locates std relative to the running probe outside the CMake build tree.
    source = Path(__file__).resolve().parents[1] / "stdlib"
    shutil.copytree(source, work / "share" / "agni" / "stdlib")
    binary = work / "bin" / name
    binary.parent.mkdir()
    return binary

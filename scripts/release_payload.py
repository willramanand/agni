"""Check the Agni installation layout before shipping the exact staged bytes."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import stat
import tarfile
import zipfile

import stage_vendors

ROOT = Path(__file__).resolve().parents[1]
VENDOR = "lib/agni/vendor"


def share_files() -> dict[str, Path]:
    """Inputs for verification only. No source path is added to the archive."""
    standard = ROOT / "stdlib"
    files = {"agni/stdlib/" + p.relative_to(standard).as_posix(): p for p in standard.rglob("*.agni")}
    if "agni/stdlib/std/math.agni" not in files:
        raise ValueError("cannot verify the staged standard library without its build inputs")
    for name in ("agni.natvis", "agni_gdb.py", "agni_lldb.py"):
        files["agni/debug/" + name] = ROOT / "runtime/debug" / name
    for name in ("bundle.json", "guide.json", "examples.json", "explain_links.json"):
        files["agni/agents/" + name] = ROOT / "data/agents" / name
    for name, src in {
        "tomlplusplus/LICENSE": "tomlplusplus/LICENSE",
        "tomlplusplus/NOTICE.md": "tomlplusplus/NOTICE.md",
        "LICENSE-LLVM.txt": "llvm/LICENSE.TXT",
        "LICENSE-compiler-rt.txt": "compiler-rt/LICENSE.TXT",
        "LICENSE-llvm-libc.txt": "llvm-libc/LICENSE.TXT",
        "LICENSE-CORE-MATH.txt": "core-math/LICENSE",
        "LICENSE-BLAKE3.txt": "blake3/LICENSE_A2",
    }.items():
        files["licenses/agni/" + name] = ROOT / "third_party" / src
    return {"share/" + key: path for key, path in files.items()}


def staged_files(stage: Path, windows: bool, *, release: bool = True) -> list[tuple[Path, str]]:
    exe = "bin/agni.exe" if windows else "bin/agni"
    share = share_files()
    files = {}

    def walk(directory):
        for p in directory.iterdir():
            info = stage_vendors.checked_stat(p)
            name = p.relative_to(stage).as_posix()
            if stat.S_ISDIR(info.st_mode):
                if name.startswith("bin/") or name.split("/")[0] not in {"share", "lib", "bin"}:
                    raise ValueError(f"unexpected staged directory {name}")
                walk(p)
            elif stat.S_ISREG(info.st_mode):
                files[name] = p
            else:
                raise ValueError(f"unexpected staged entry {name}")

    if not stat.S_ISDIR(stage_vendors.checked_stat(stage).st_mode):
        raise ValueError(f"expected stage directory {stage}")
    walk(stage)
    tool = files.get(exe)
    if tool is None or not tool.stat().st_size or (not windows and os.name != "nt" and not os.access(tool, os.X_OK)):
        raise ValueError(f"missing, empty or non-executable {exe}")
    for name, source in share.items():
        if name not in files or files[name].read_bytes() != source.read_bytes():
            raise ValueError(f"missing or stale staged data {name}")
    for name, path in files.items():
        if name == exe or name in share:
            continue
        if not name.startswith(VENDOR + "/"):
            raise ValueError(f"unexpected staged file {name}")
        if name.endswith(".a") and not path.stat().st_size:
            raise ValueError(f"empty staged archive {name}")
    vendor = stage / VENDOR
    if release or vendor.exists():
        stage_vendors.check_stage(vendor)
        if release and {p.name for p in vendor.iterdir()} != set(stage_vendors.LIBRARIES):
            raise ValueError("incomplete release vendor set")
    return [(files[name], name) for name in sorted(files)]


def verify_archive(archive: Path, entries: list[tuple[Path, str]], windows: bool) -> None:
    """Require one regular member for every staged file, with identical bytes."""
    pending = {name: p for p, name in entries}

    def compare(name, reader):
        if reader is None:
            raise ValueError(f"missing reader for {name}")
        with reader:
            src = pending.pop(name, None)
            if src is None:
                raise ValueError(f"unexpected or duplicate member {name}")
            with src.open("rb") as staged:
                if hashlib.file_digest(staged, "sha256").digest() != hashlib.file_digest(reader, "sha256").digest():
                    raise ValueError(f"mismatched archive member {name}")

    if windows:
        with zipfile.ZipFile(archive) as z:
            for item in z.infolist():
                if item.is_dir() or stat.S_ISLNK(item.external_attr >> 16):
                    raise ValueError(f"expected regular member {item.filename}")
                compare(item.filename, z.open(item))
    else:
        with tarfile.open(archive, "r:gz") as tar:
            for item in tar:
                if not item.isfile() or (item.name == "bin/agni" and not item.mode & 0o111):
                    raise ValueError(f"invalid archive member {item.name}")
                compare(item.name, tar.extractfile(item))
    if pending:
        raise ValueError(f"archive omitted {min(pending)}")

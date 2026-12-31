"""Check the Agni installation layout before shipping the exact staged bytes."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import tarfile
import zipfile

import stage_vendors

ROOT = Path(__file__).resolve().parents[1]
VENDOR = "lib/agni/vendor"
AGENT_BUNDLE_MANIFEST = "share/agni/agents/bundle.json"
STATIC_AGENT_NAMES = ("guide.json", "examples.json", "explain_links.json")
GENERATED_AGENT_FILES = (
    "share/agni/agents/std-index.json",
    "share/agni/agents/std-coverage.json",
)
SUPPORTED_HOST_TARGETS = (
    "windows-x64",
    "linux-x64",
    "linux-arm64",
    "macos-x64",
    "macos-arm64",
)
EXPECTED_BINARY_MACHINE: dict[str, str] = {
    "windows-x64": "pe-x64",
    "windows-arm64": "pe-arm64",
    "linux-x64": "elf-x64",
    "linux-arm64": "elf-arm64",
    "macos-x64": "macho-x64",
    "macos-arm64": "macho-arm64",
}
_PE_MACHINES = {0x8664: "pe-x64", 0xAA64: "pe-arm64"}
_ELF_MACHINES = {62: "elf-x64", 183: "elf-arm64"}
_MACHO_CPUS = {0x01000007: "macho-x64", 0x0100000C: "macho-arm64"}
_KNOWN_BINARY_MAGICS = (
    b"MZ",
    b"\x7fELF",
    b"\xcf\xfa\xed\xfe",
    b"\xfe\xed\xfa\xcf",
    b"\xce\xfa\xed\xfe",
    b"\xfe\xed\xfa\xce",
)


def target_is_windows(target: str) -> bool:
    return target.startswith("windows-")


def host_archive_name(version: str, target: str) -> str:
    if target not in SUPPORTED_HOST_TARGETS:
        raise ValueError(
            f"unsupported host target {target!r} (expected one of {', '.join(SUPPORTED_HOST_TARGETS)})"
        )
    ext = "zip" if target_is_windows(target) else "tar.gz"
    return f"agni-{version}-{target}.{ext}"


def target_sdk_archive_name(version: str, profile: str, abi: str = "gnu") -> str:
    if not profile or "/" in profile or "\\" in profile:
        raise ValueError(f"invalid target SDK profile: {profile!r}")
    if not abi or "/" in abi or "\\" in abi:
        raise ValueError(f"invalid target SDK abi: {abi!r}")
    return f"agni-sdk-{version}-{profile}-{abi}.tar.gz"


def detect_binary_machine(path: Path) -> str:
    """Identify PE, ELF, or Mach-O executable architecture from file header bytes."""
    with path.open("rb") as fh:
        raw = fh.read(128)
    if raw.startswith(b"\x7fELF"):
        if len(raw) < 20 or raw[4] != 2 or raw[5] != 1:
            raise ValueError(f"truncated or non-ELF64-LSB binary: {path}")
        e_machine = struct.unpack_from("<H", raw, 18)[0]
        kind = _ELF_MACHINES.get(e_machine)
        if kind is None:
            raise ValueError(f"unsupported ELF machine {e_machine} in {path}")
        return kind
    if raw.startswith(b"MZ"):
        if len(raw) < 64:
            raise ValueError(f"truncated PE binary: {path}")
        pe_offset = struct.unpack_from("<I", raw, 60)[0]
        with path.open("rb") as fh:
            fh.seek(pe_offset)
            pe_hdr = fh.read(6)
        if len(pe_hdr) < 6 or pe_hdr[:4] != b"PE\x00\x00":
            raise ValueError(f"invalid PE signature in {path}")
        machine = struct.unpack_from("<H", pe_hdr, 4)[0]
        kind = _PE_MACHINES.get(machine)
        if kind is None:
            raise ValueError(f"unsupported PE machine {machine:#x} in {path}")
        return kind
    if len(raw) >= 8 and raw[:4] in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf"):
        endian = "<" if raw[:4] == b"\xcf\xfa\xed\xfe" else ">"
        cputype = struct.unpack_from(f"{endian}I", raw, 4)[0]
        kind = _MACHO_CPUS.get(cputype)
        if kind is None:
            raise ValueError(f"unsupported Mach-O cputype {cputype:#x} in {path}")
        return kind
    raise ValueError(f"unrecognized executable format in {path}")


def _looks_like_binary(path: Path) -> bool:
    with path.open("rb") as fh:
        head = fh.read(4)
    return any(head.startswith(magic) for magic in _KNOWN_BINARY_MAGICS)


def verify_binary_machine(path: Path, target: str, *, require_binary: bool = True) -> None:
    expected = EXPECTED_BINARY_MACHINE.get(target)
    if expected is None:
        raise ValueError(f"unsupported target for binary verification: {target!r}")
    if not require_binary and not _looks_like_binary(path):
        return
    actual = detect_binary_machine(path)
    if actual != expected:
        raise ValueError(
            f"binary machine mismatch for {target}: {path} is {actual}, expected {expected}"
        )


def share_files() -> dict[str, Path]:
    """Inputs for verification only. No source path is added to the archive."""
    standard = ROOT / "stdlib"
    files = {"agni/stdlib/" + p.relative_to(standard).as_posix(): p for p in standard.rglob("*.agni")}
    if "agni/stdlib/std/math.agni" not in files:
        raise ValueError("cannot verify the staged standard library without its build inputs")
    for name in ("agni.natvis", "agni_gdb.py", "agni_lldb.py"):
        files["agni/debug/" + name] = ROOT / "runtime/debug" / name
    for name in STATIC_AGENT_NAMES:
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


def staged_files(
    stage: Path,
    windows: bool,
    *,
    release: bool = True,
    target: str | None = None,
    require_binary: bool = False,
) -> list[tuple[Path, str]]:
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
    if target is not None:
        verify_binary_machine(tool, target, require_binary=require_binary)
    for name, source in share.items():
        if name not in files or files[name].read_bytes() != source.read_bytes():
            raise ValueError(f"missing or stale staged data {name}")
    manifest_path = files.get(AGENT_BUNDLE_MANIFEST)
    if manifest_path is None:
        raise ValueError(f"missing staged agent bundle manifest {AGENT_BUNDLE_MANIFEST}")
    try:
        staged_bundle = json.loads(manifest_path.read_bytes().decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        raise ValueError(f"invalid JSON in staged {AGENT_BUNDLE_MANIFEST}: {exc}") from exc
    if not isinstance(staged_bundle, dict):
        raise ValueError(f"expected JSON object in staged {AGENT_BUNDLE_MANIFEST}")
    static_bundle = json.loads((ROOT / "data/agents/bundle.json").read_bytes().decode("utf-8"))
    staged_meta = {k: v for k, v in staged_bundle.items() if k != "files"}
    static_meta = {k: v for k, v in static_bundle.items() if k != "files"}
    if (set(staged_bundle.keys()) != set(static_bundle.keys())
            or json.dumps(staged_meta, sort_keys=True) != json.dumps(static_meta, sort_keys=True)):
        raise ValueError(f"staged {AGENT_BUNDLE_MANIFEST} metadata does not match data/agents/bundle.json")
    bundle_files = staged_bundle.get("files")
    if not isinstance(bundle_files, dict):
        raise ValueError(f"expected 'files' object in staged {AGENT_BUNDLE_MANIFEST}")
    allowed_agent_names = set(STATIC_AGENT_NAMES) | {Path(name).name for name in GENERATED_AGENT_FILES}
    for entry_name, entry_meta in bundle_files.items():
        if (not isinstance(entry_name, str) or not entry_name
                or "/" in entry_name or "\\" in entry_name or "\x00" in entry_name
                or entry_name in {".", ".."} or Path(entry_name).name != entry_name):
            raise ValueError(f"invalid filename {entry_name!r} in staged {AGENT_BUNDLE_MANIFEST}")
        if entry_name not in allowed_agent_names:
            raise ValueError(f"unexpected entry {entry_name!r} in staged {AGENT_BUNDLE_MANIFEST}")
        if not isinstance(entry_meta, dict) or set(entry_meta.keys()) != {"bytes", "sha256"}:
            raise ValueError(f"invalid manifest entry for {entry_name!r} in staged {AGENT_BUNDLE_MANIFEST}")
        expected_bytes = entry_meta["bytes"]
        expected_sha = entry_meta["sha256"]
        if type(expected_bytes) is not int or expected_bytes < 0:
            raise ValueError(f"invalid byte count for {entry_name!r} in staged {AGENT_BUNDLE_MANIFEST}")
        if (not isinstance(expected_sha, str) or len(expected_sha) != 64
                or not all(c in "0123456789abcdef" for c in expected_sha)):
            raise ValueError(f"invalid sha256 for {entry_name!r} in staged {AGENT_BUNDLE_MANIFEST}")
        rel_path = f"share/agni/agents/{entry_name}"
        staged_path = files.get(rel_path)
        if staged_path is None:
            raise ValueError(f"manifest entry {entry_name!r} missing staged file {rel_path}")
        raw = staged_path.read_bytes()
        if len(raw) != expected_bytes or hashlib.sha256(raw).hexdigest() != expected_sha:
            raise ValueError(f"manifest mismatch for {rel_path}")
    for entry_name in STATIC_AGENT_NAMES:
        if entry_name not in bundle_files:
            raise ValueError(f"missing static entry {entry_name!r} in staged {AGENT_BUNDLE_MANIFEST}")
    for name in GENERATED_AGENT_FILES:
        path = files.get(name)
        if path is None:
            if release:
                raise ValueError(f"missing staged generated agent data {name}")
            continue
        base = Path(name).name
        if base not in bundle_files:
            raise ValueError(f"staged generated agent data {name} missing from {AGENT_BUNDLE_MANIFEST}")
        raw = path.read_bytes()
        if not raw.strip():
            raise ValueError(f"empty staged generated agent data {name}")
        try:
            parsed = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as exc:
            raise ValueError(f"invalid JSON in staged generated agent data {name}: {exc}") from exc
        if not isinstance(parsed, (dict, list)):
            raise ValueError(f"expected JSON object or array in staged generated agent data {name}")
    for name, path in files.items():
        if name == exe or name in share or name == AGENT_BUNDLE_MANIFEST or name in GENERATED_AGENT_FILES:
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

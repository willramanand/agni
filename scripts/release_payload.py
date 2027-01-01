"""Check the Agni installation layout before shipping the exact staged bytes."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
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
# Portable archive namespace (strictly disjoint from legacy asset names, V17).
PORTABLE_HOST_SLUGS: dict[str, tuple[str, str]] = {
    "windows-x64-gnu": ("windows-x64-ucrt", "zip"),
    "windows-x64-ucrt": ("windows-x64-ucrt", "zip"),
    "linux-x64": ("linux-x64-gnu", "tar.gz"),
    "linux-arm64": ("linux-arm64-gnu", "tar.gz"),
}
SUPPORTED_PORTABLE_HOST_TARGETS = ("windows-x64-gnu", "linux-x64", "linux-arm64")
PORTABLE_REQUIRED_ROOT_FILES = ("toolchain.json", "host-files.json", "README.md", "LICENSE")
PORTABLE_TOP_LEVEL_DIRS = frozenset({"bin", "lib", "share"})
PORTABLE_TOOLCHAIN_SCHEMA = 1
PORTABLE_HOST_FILES_SCHEMA = 1
_WIN_RESERVED_NAMES = frozenset(
    {"CON", "PRN", "AUX", "NUL"}
    | {f"COM{i}" for i in range(1, 10)}
    | {f"LPT{i}" for i in range(1, 10)}
)
_LEGACY_ASSET_RE = re.compile(
    r"^agni-(?:v)?\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?-(?:windows-x64|windows-arm64|linux-x64|linux-arm64|macos-x64|macos-arm64)\.(?:zip|tar\.gz)$"
)
_PORTABLE_HOST_ASSET_RE = re.compile(
    r"^agni-\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?-portable-(?:windows-x64-ucrt\.zip|linux-(?:x64|arm64)-gnu\.tar\.gz)$"
)
_PORTABLE_SDK_ASSET_RE = re.compile(
    r"^agni-\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?-portable-sdk-[a-z0-9][a-z0-9._-]*-r[1-9][0-9]*\.tar\.gz$"
)
EXPECTED_BINARY_MACHINE: dict[str, str] = {
    "windows-x64": "pe-x64",
    "windows-x64-gnu": "pe-x64",
    "windows-x64-ucrt": "pe-x64",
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


def portable_host_archive_name(version: str, target: str) -> str:
    if not version or "/" in version or "\\" in version or version.startswith("v"):
        raise ValueError(f"invalid portable release version: {version!r}")
    entry = PORTABLE_HOST_SLUGS.get(target)
    if entry is None:
        raise ValueError(
            f"unsupported portable host target {target!r} "
            f"(expected one of {', '.join(SUPPORTED_PORTABLE_HOST_TARGETS)})"
        )
    slug, ext = entry
    return f"agni-{version}-portable-{slug}.{ext}"


def portable_enclosing_dir(version: str, target: str) -> str:
    if not version or "/" in version or "\\" in version or version.startswith("v"):
        raise ValueError(f"invalid portable release version: {version!r}")
    entry = PORTABLE_HOST_SLUGS.get(target)
    if entry is None:
        raise ValueError(
            f"unsupported portable host target {target!r} "
            f"(expected one of {', '.join(SUPPORTED_PORTABLE_HOST_TARGETS)})"
        )
    slug, _ = entry
    return f"agni-{version}-portable-{slug}"


def portable_sdk_archive_name(version: str, profile: str, runtime_abi: int = 1) -> str:
    if not version or "/" in version or "\\" in version or version.startswith("v"):
        raise ValueError(f"invalid portable SDK version: {version!r}")
    if not profile or "/" in profile or "\\" in profile or ".." in profile:
        raise ValueError(f"invalid portable SDK profile: {profile!r}")
    if type(runtime_abi) is not int or runtime_abi <= 0:
        raise ValueError(f"invalid portable SDK runtimeAbi: {runtime_abi!r}")
    return f"agni-{version}-portable-sdk-{profile}-r{runtime_abi}.tar.gz"


def is_portable_asset_name(name: str) -> bool:
    return bool(_PORTABLE_HOST_ASSET_RE.fullmatch(name) or _PORTABLE_SDK_ASSET_RE.fullmatch(name))


def is_legacy_asset_name(name: str) -> bool:
    if "-portable-" in name:
        return False
    return bool(_LEGACY_ASSET_RE.fullmatch(name))


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def _loads_strict_json(path: Path, label: str) -> dict:
    def reject_dups(pairs):
        obj = {}
        for k, v in pairs:
            if k in obj:
                raise ValueError(f"duplicate JSON key {k!r} in {label}")
            obj[k] = v
        return obj

    try:
        raw = path.read_bytes().decode("utf-8")
        doc = json.loads(raw, object_pairs_hook=reject_dups)
    except (UnicodeDecodeError, ValueError) as exc:
        raise ValueError(f"invalid JSON in {label}: {exc}") from exc
    if not isinstance(doc, dict):
        raise ValueError(f"expected JSON object in {label}")
    return doc


def _validate_portable_rel_path(rel_path: str, label: str) -> None:
    if not isinstance(rel_path, str) or not rel_path:
        raise ValueError(f"empty relative path in {label}")
    if "\\" in rel_path or ":" in rel_path or "\x00" in rel_path:
        raise ValueError(f"forbidden character in path {rel_path!r} ({label})")
    if rel_path.startswith("/") or rel_path.endswith("/"):
        raise ValueError(f"path must be normalized relative without leading/trailing slash: {rel_path!r} ({label})")
    for seg in rel_path.split("/"):
        if not seg or seg in {".", ".."}:
            raise ValueError(f"invalid path segment {seg!r} in {rel_path!r} ({label})")
        if seg.endswith(".") or seg.endswith(" "):
            raise ValueError(f"trailing dot/space in path segment {seg!r} ({label})")
        stem = seg.split(".", 1)[0].upper()
        if stem in _WIN_RESERVED_NAMES:
            raise ValueError(f"Windows reserved device name {seg!r} in {rel_path!r} ({label})")


def _is_abs_host_path(value: str) -> bool:
    if not value:
        return False
    if value.startswith("/") or value.startswith("\\"):
        return True
    if len(value) >= 2 and value[0].isalpha() and value[1] == ":":
        return True
    return False


def _check_no_abs_host_paths(obj, label: str, *, allow_keys: frozenset[str] = frozenset()) -> None:
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k in allow_keys:
                continue
            _check_no_abs_host_paths(v, f"{label}.{k}", allow_keys=allow_keys)
    elif isinstance(obj, list):
        for idx, item in enumerate(obj):
            _check_no_abs_host_paths(item, f"{label}[{idx}]", allow_keys=allow_keys)
    elif isinstance(obj, str) and _is_abs_host_path(obj):
        raise ValueError(f"absolute host path leaked in {label}: {obj!r}")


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


def _validate_agent_bundle(files: dict[str, Path], *, release: bool) -> None:
    manifest_path = files.get(AGENT_BUNDLE_MANIFEST)
    if manifest_path is None:
        raise ValueError(f"missing staged agent bundle manifest {AGENT_BUNDLE_MANIFEST}")
    staged_bundle = _loads_strict_json(manifest_path, AGENT_BUNDLE_MANIFEST)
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


def portable_staged_files(
    stage: Path,
    target: str,
    *,
    require_binary: bool = False,
    check_share_parity: bool = True,
) -> list[tuple[Path, str]]:
    """Validate a complete portable host distribution tree (Phase 11 / §3.2 / §4.1–§4.2).

    Returns sorted (src_path, rel_posix_path) entries. Rejects symlinks, hardlinks,
    special files, absolute host paths, case collisions, missing/extra host files,
    or inconsistent toolchain.json / host-files.json / target SDK manifests.
    """
    entry = PORTABLE_HOST_SLUGS.get(target)
    if entry is None:
        raise ValueError(
            f"unsupported portable host target {target!r} "
            f"(expected one of {', '.join(SUPPORTED_PORTABLE_HOST_TARGETS)})"
        )
    _, ext = entry
    windows = ext == "zip"
    exe = "bin/agni.exe" if windows else "bin/agni"
    files: dict[str, Path] = {}
    lower_seen: dict[str, str] = {}

    if not stat.S_ISDIR(stage_vendors.checked_stat(stage).st_mode):
        raise ValueError(f"expected stage directory {stage}")

    def walk(directory: Path) -> None:
        for p in sorted(directory.iterdir(), key=lambda item: item.name):
            info = stage_vendors.checked_stat(p)
            rel = p.relative_to(stage).as_posix()
            _validate_portable_rel_path(rel, "portable stage")
            low = rel.lower()
            prev = lower_seen.get(low)
            if prev is not None and prev != rel:
                raise ValueError(f"case-folding path collision: {prev!r} vs {rel!r}")
            lower_seen[low] = rel
            if stat.S_ISDIR(info.st_mode):
                top = rel.split("/", 1)[0]
                if rel.startswith("bin/") or top not in PORTABLE_TOP_LEVEL_DIRS:
                    raise ValueError(f"unexpected portable staged directory {rel}")
                walk(p)
            elif stat.S_ISREG(info.st_mode):
                if info.st_nlink > 1:
                    raise ValueError(f"hardlink forbidden in portable stage: {rel}")
                if "/" not in rel and rel not in PORTABLE_REQUIRED_ROOT_FILES:
                    raise ValueError(f"unexpected portable root file {rel}")
                files[rel] = p
            else:
                raise ValueError(f"symlink or non-regular entry forbidden in portable stage: {rel}")

    walk(stage)

    # Required root metadata & docs.
    for req in PORTABLE_REQUIRED_ROOT_FILES:
        if req not in files or not files[req].stat().st_size:
            raise ValueError(f"missing or empty portable root file {req}")

    # Forbid legacy names.
    for name in files:
        if name.startswith(("bin/agnic", "bin/crux", "bin/fmt-cx", "stdlib/", "lib/crux/")):
            raise ValueError(f"legacy path forbidden in portable stage: {name}")

    # Validate CLI executable.
    tool = files.get(exe)
    if tool is None or not tool.stat().st_size or (not windows and os.name != "nt" and not os.access(tool, os.X_OK)):
        raise ValueError(f"missing, empty or non-executable {exe}")
    if any(n.startswith("bin/") and n != exe for n in files):
        extra = min(n for n in files if n.startswith("bin/") and n != exe)
        raise ValueError(f"unexpected portable bin entry {extra}")
    verify_binary_machine(tool, target, require_binary=require_binary)

    # Validate standard library, debug aids, static agent files, licenses.
    share = share_files()
    for name, source in share.items():
        if name not in files:
            raise ValueError(f"missing staged portable data {name}")
        if check_share_parity and files[name].read_bytes() != source.read_bytes():
            raise ValueError(f"stale staged portable data {name}")
    _validate_agent_bundle(files, release=True)

    # Validate bundled host LLVM layout.
    if not any(n.startswith("lib/agni/llvm/bin/") for n in files):
        raise ValueError("missing bundled host LLVM binaries under lib/agni/llvm/bin/")
    if not any(n.startswith("lib/agni/llvm/lib/") for n in files):
        raise ValueError("missing bundled host LLVM libraries under lib/agni/llvm/lib/")
    if not windows and os.name != "nt":
        for name, path in files.items():
            if name.startswith("lib/agni/llvm/bin/") and not os.access(path, os.X_OK):
                raise ValueError(f"bundled host LLVM tool is not executable: {name}")

    # Parse & validate toolchain.json (schema 1).
    tc = _loads_strict_json(files["toolchain.json"], "toolchain.json")
    if tc.get("schema") != PORTABLE_TOOLCHAIN_SCHEMA or type(tc.get("schema")) is not int:
        raise ValueError(f"unsupported toolchain.json schema: {tc.get('schema')!r}")
    required_tc_keys = (
        "schema", "id", "compilerBuildId", "host", "mode", "defaultProfile",
        "llvm", "tools", "inventory", "sdkSchemas", "runtimeAbis", "features", "targets",
    )
    for key in required_tc_keys:
        if key not in tc:
            raise ValueError(f"toolchain.json missing required key {key!r}")
    if tc["mode"] != "bundled":
        raise ValueError(f"portable toolchain.json mode must be 'bundled', got {tc['mode']!r}")
    _check_no_abs_host_paths(tc, "toolchain.json")

    inv_ref = tc["inventory"]
    if not isinstance(inv_ref, dict) or inv_ref.get("path") != "host-files.json":
        raise ValueError("toolchain.json inventory.path must be 'host-files.json'")
    inv_sha = inv_ref.get("sha256")
    actual_inv_sha = _sha256_file(files["host-files.json"])
    if not isinstance(inv_sha, str) or inv_sha != actual_inv_sha:
        raise ValueError("toolchain.json inventory.sha256 does not match host-files.json")

    llvm_info = tc["llvm"]
    if not isinstance(llvm_info, dict) or not isinstance(llvm_info.get("resourceDir"), str):
        raise ValueError("toolchain.json llvm.resourceDir missing")
    res_dir = llvm_info["resourceDir"]
    _validate_portable_rel_path(res_dir, "toolchain.json llvm.resourceDir")
    if not any(n.startswith(res_dir + "/") for n in files):
        raise ValueError(f"toolchain.json llvm.resourceDir missing or empty on disk: {res_dir}")
    features = tc["features"]
    if not isinstance(features, list) or not all(isinstance(f, str) for f in features):
        raise ValueError("toolchain.json features must be a list of strings")
    supported_features = frozenset({"native", "c-import", "c-source"})
    if "mandatoryFeatures" in tc:
        mandatory = tc["mandatoryFeatures"]
        if not isinstance(mandatory, list) or not all(isinstance(f, str) for f in mandatory):
            raise ValueError("toolchain.json mandatoryFeatures must be a list of strings")
        for feat in mandatory:
            if feat not in supported_features or feat not in features:
                raise ValueError(f"unsupported or undeclared mandatory feature in toolchain.json: {feat!r}")
    tools_map = tc["tools"]
    if not isinstance(tools_map, dict) or not tools_map:
        raise ValueError("toolchain.json tools map must be non-empty object")
    for role, rel in tools_map.items():
        if not isinstance(rel, str):
            raise ValueError(f"toolchain.json tools.{role} must be string")
        _validate_portable_rel_path(rel, f"toolchain.json tools.{role}")
        if rel not in files:
            raise ValueError(f"toolchain.json tools.{role} references missing file {rel}")

    # Validate bundled target SDKs declared in toolchain.json.
    targets = tc["targets"]
    if not isinstance(targets, list) or not targets:
        raise ValueError("toolchain.json targets must be non-empty list")
    sdk_prefixes: set[str] = set()
    for idx, tentry in enumerate(targets):
        if not isinstance(tentry, dict):
            raise ValueError(f"toolchain.json targets[{idx}] must be object")
        profile = tentry.get("profile")
        manifest_rel = tentry.get("manifest")
        manifest_sha = tentry.get("sha256")
        if not isinstance(profile, str) or not profile or "/" in profile or "\\" in profile:
            raise ValueError(f"invalid target profile in toolchain.json targets[{idx}]")
        expected_prefix = f"share/agni/targets/{profile}/"
        expected_manifest = expected_prefix + "target-sdk.json"
        if manifest_rel != expected_manifest:
            raise ValueError(f"target manifest must be {expected_manifest!r}, got {manifest_rel!r}")
        if manifest_rel not in files:
            raise ValueError(f"missing target SDK manifest {manifest_rel}")
        if not isinstance(manifest_sha, str) or manifest_sha != _sha256_file(files[manifest_rel]):
            raise ValueError(f"toolchain.json sha256 mismatch for {manifest_rel}")
        sdk_manifest = _loads_strict_json(files[manifest_rel], manifest_rel)
        if type(sdk_manifest.get("schema")) is not int or sdk_manifest["schema"] not in (1, 2):
            raise ValueError(f"unsupported target-sdk.json schema in {manifest_rel}")
        _check_no_abs_host_paths(sdk_manifest, manifest_rel, allow_keys=frozenset({"interpreter"}))
        inv_rel = expected_prefix + "files.json"
        if inv_rel not in files:
            raise ValueError(f"missing target SDK inventory {inv_rel}")
        sdk_inv = _loads_strict_json(files[inv_rel], inv_rel)
        if type(sdk_inv.get("schema")) is not int or sdk_inv["schema"] not in (1, 2):
            raise ValueError(f"unsupported files.json schema in {inv_rel}")
        _check_no_abs_host_paths(sdk_inv, inv_rel)
        sdk_files_list = sdk_inv.get("files")
        if not isinstance(sdk_files_list, list):
            raise ValueError(f"invalid files list in {inv_rel}")
        declared_sdk: set[str] = set()
        for fitem in sdk_files_list:
            if not isinstance(fitem, dict) or not isinstance(fitem.get("path"), str):
                raise ValueError(f"invalid entry in {inv_rel}")
            _validate_portable_rel_path(fitem["path"], inv_rel)
            fsize = fitem.get("size")
            fsha = fitem.get("sha256")
            if type(fsize) is not int or fsize < 0:
                raise ValueError(f"SDK inventory entry missing valid size in {inv_rel}: {fitem['path']!r}")
            if not isinstance(fsha, str) or len(fsha) != 64 or not all(c in "0123456789abcdef" for c in fsha):
                raise ValueError(f"SDK inventory entry missing valid sha256 in {inv_rel}: {fitem['path']!r}")
            full_rel = expected_prefix + fitem["path"]
            if full_rel not in files:
                raise ValueError(f"SDK inventory entry missing on disk: {full_rel}")
            declared_sdk.add(full_rel)
            if files[full_rel].stat().st_size != fsize:
                raise ValueError(f"SDK file size mismatch: {full_rel}")
            if _sha256_file(files[full_rel]) != fsha:
                raise ValueError(f"SDK file sha256 mismatch: {full_rel}")
        excluded_sdk = {inv_rel}
        if manifest_rel not in declared_sdk:
            excluded_sdk.add(manifest_rel)
        actual_sdk = {
            n for n in files if n.startswith(expected_prefix) and n not in excluded_sdk
        }
        if actual_sdk != declared_sdk:
            extra = sorted(actual_sdk - declared_sdk)
            missing = sorted(declared_sdk - actual_sdk)
            raise ValueError(f"SDK inventory mismatch for {profile}: extra={extra[:3]} missing={missing[:3]}")
        sdk_prefixes.add(expected_prefix)

    # Reject any undeclared target directories under share/agni/targets/.
    for name in files:
        if name.startswith("share/agni/targets/") and not any(name.startswith(p) for p in sdk_prefixes):
            raise ValueError(f"undeclared target SDK file in portable stage: {name}")

    # Validate host-files.json (schema 1) exact 1:1 coverage of all non-SDK host files.
    hf = _loads_strict_json(files["host-files.json"], "host-files.json")
    if hf.get("schema") != PORTABLE_HOST_FILES_SCHEMA or type(hf.get("schema")) is not int:
        raise ValueError(f"unsupported host-files.json schema: {hf.get('schema')!r}")
    _check_no_abs_host_paths(hf, "host-files.json")
    hf_list = hf.get("files")
    if not isinstance(hf_list, list):
        raise ValueError("host-files.json missing 'files' list")
    seen_hf: list[str] = []
    for idx, item in enumerate(hf_list):
        if not isinstance(item, dict):
            raise ValueError(f"host-files.json files[{idx}] must be object")
        rel = item.get("path")
        size = item.get("size")
        sha = item.get("sha256")
        role = item.get("role")
        executable = item.get("executable")
        component = item.get("component")
        if not isinstance(rel, str):
            raise ValueError(f"host-files.json files[{idx}].path must be string")
        _validate_portable_rel_path(rel, "host-files.json")
        if rel in ("toolchain.json", "host-files.json") or rel.startswith("share/agni/targets/"):
            raise ValueError(f"host-files.json must exclude {rel!r}")
        if type(size) is not int or size < 0:
            raise ValueError(f"host-files.json invalid size for {rel!r}")
        if not isinstance(sha, str) or len(sha) != 64 or not all(c in "0123456789abcdef" for c in sha):
            raise ValueError(f"host-files.json invalid sha256 for {rel!r}")
        if not isinstance(role, str) or not role:
            raise ValueError(f"host-files.json invalid role for {rel!r}")
        if type(executable) is not bool:
            raise ValueError(f"host-files.json executable must be bool for {rel!r}")
        if not isinstance(component, str) or not component:
            raise ValueError(f"host-files.json invalid component for {rel!r}")
        if rel not in files:
            raise ValueError(f"host-files.json lists missing file {rel}")
        actual_size = files[rel].stat().st_size
        if actual_size != size:
            raise ValueError(f"host-files.json size mismatch for {rel}: expected {size}, got {actual_size}")
        actual_sha = _sha256_file(files[rel])
        if actual_sha != sha:
            raise ValueError(f"host-files.json sha256 mismatch for {rel}")
        seen_hf.append(rel)
    if seen_hf != sorted(set(seen_hf)):
        raise ValueError("host-files.json files must be sorted and unique")
    expected_host_set = {
        n for n in files
        if n not in ("toolchain.json", "host-files.json") and not n.startswith("share/agni/targets/")
    }
    if set(seen_hf) != expected_host_set:
        extra = sorted(expected_host_set - set(seen_hf))
        missing = sorted(set(seen_hf) - expected_host_set)
        raise ValueError(f"host-files.json mismatch: unlisted={extra[:3]} missing={missing[:3]}")

    return [(files[name], name) for name in sorted(files)]


def verify_portable_archive(
    archive: Path,
    entries: list[tuple[Path, str]],
    enclosing_dir: str,
    windows: bool,
    *,
    executable_paths: set[str] | None = None,
) -> None:
    """Verify deterministic single-enclosing-root portable archive bytes and metadata."""
    prefix = enclosing_dir + "/"
    pending = {prefix + name: p for p, name in entries}
    exec_set = {prefix + name for name in (executable_paths or set())}
    exec_set.add(prefix + ("bin/agni.exe" if windows else "bin/agni"))

    def compare(name: str, reader) -> None:
        if reader is None:
            raise ValueError(f"missing reader for {name}")
        with reader:
            src = pending.pop(name, None)
            if src is None:
                raise ValueError(f"unexpected or duplicate archive member {name}")
            with src.open("rb") as staged:
                if hashlib.file_digest(staged, "sha256").digest() != hashlib.file_digest(reader, "sha256").digest():
                    raise ValueError(f"mismatched archive member {name}")

    if windows:
        with zipfile.ZipFile(archive) as z:
            for item in z.infolist():
                if not item.filename.startswith(prefix):
                    raise ValueError(f"archive member outside enclosing folder {prefix!r}: {item.filename}")
                if item.is_dir() or stat.S_ISLNK(item.external_attr >> 16):
                    raise ValueError(f"expected regular member {item.filename}")
                if item.date_time != (1980, 1, 1, 0, 0, 0):
                    raise ValueError(f"non-normalized timestamp for {item.filename}: {item.date_time}")
                _validate_portable_rel_path(item.filename[len(prefix):], "portable zip")
                compare(item.filename, z.open(item))
    else:
        with tarfile.open(archive, "r:gz") as tar:
            for item in tar:
                if not item.name.startswith(prefix):
                    raise ValueError(f"archive member outside enclosing folder {prefix!r}: {item.name}")
                if not item.isfile():
                    raise ValueError(f"invalid non-regular archive member {item.name}")
                if item.mtime != 0 or item.uid != 0 or item.gid != 0:
                    raise ValueError(f"non-normalized metadata for {item.name}")
                rel = item.name[len(prefix):]
                _validate_portable_rel_path(rel, "portable tar")
                if (item.name in exec_set or rel.startswith("lib/agni/llvm/bin/")) and not (item.mode & 0o111):
                    raise ValueError(f"missing executable bit on {item.name}")
                compare(item.name, tar.extractfile(item))
    if pending:
        raise ValueError(f"archive omitted {min(pending)}")

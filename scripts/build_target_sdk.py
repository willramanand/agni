"""Reproducible producer for relocatable target SDKs (e.g. linux-arm64 GNU).

Produces a self-contained, symlink-free SDK directory (and optional deterministic
.tar.gz archive) containing:
  target-sdk.json   (schema=1 metadata, glibc floor, versioned symbols, provenance)
  files.json        (schema=1 SHA-256 inventory of every file except files.json)
  NOTICE.txt        (attribution summary)
  licenses/...      (sysroot and runtime third-party license texts)
  sysroot/include/  (target C/POSIX/Linux headers, case-collision checked)
  sysroot/lib/      (glibc CRT, shared libs, normalized target-relative linker scripts)
  sysroot/lib/gcc/  (libgcc / crtbegin* / crtend* / libgcc_s.so)
  runtime/          (panic-{O0,O0_TRACE,O2,O2_TRACE}.o + lazy builtins.a)
  vendor/           (optional target-verified vendor archives)
"""

from __future__ import annotations

import argparse
import collections
import gzip
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
from typing import Any

SCHEMA_VERSION = 1
RUNTIME_ABI_VERSION = 1
DEFAULT_SOURCE_DATE_EPOCH = 1700000000

PROFILE_DEFAULTS: dict[str, dict[str, Any]] = {
    "linux-arm64": {
        "triple": "aarch64-unknown-linux-gnu",
        "abi": "aapcs64",
        "libc": "glibc",
        "cpu": "generic",
        "objectFormat": "elf64-littleaarch64",
        "machine": "EM_AARCH64",
        "elfMachineId": 183,
        "interpreter": "/lib/ld-linux-aarch64.so.1",
        "defaultSysroot": "/usr/aarch64-linux-gnu",
        "defaultGccLib": "/usr/lib/gcc-cross/aarch64-linux-gnu/13",
        "debianPackages": (
            "libc6-arm64-cross",
            "libc6-dev-arm64-cross",
            "libgcc-13-dev-arm64-cross",
            "libgcc-s1-arm64-cross",
            "linux-libc-dev-arm64-cross",
        ),
        "licenseDocs": (
            "/usr/share/doc/libc6-arm64-cross/copyright",
            "/usr/share/doc/libgcc-13-dev-arm64-cross/copyright",
            "/usr/share/doc/linux-libc-dev-arm64-cross/copyright",
        ),
    },
}

RUNTIME_VARIANTS: tuple[tuple[str, str, int], ...] = (
    ("O0", "O0", 0),
    ("O0_TRACE", "O0", 1),
    ("O2", "O2", 0),
    ("O2_TRACE", "O2", 1),
)

GCC_SUPPORT_FILES: tuple[str, ...] = (
    "crtbegin.o",
    "crtbeginS.o",
    "crtbeginT.o",
    "crtend.o",
    "crtendS.o",
    "crtfastmath.o",
    "libgcc.a",
    "libgcc_eh.a",
    "libgcc_s.so",
)

# Linux UAPI iptables headers in Ubuntu 24.04 linux-libc-dev-arm64-cross that collide
# on case-insensitive filesystems (Windows NTFS / default macOS APFS). Dropping the
# uppercase iptables target variants keeps lowercase headers intact; xt_DSCP/CONNMARK/
# MARK/ipt_ECN only include their lowercase counterparts or other dropped headers.
KNOWN_LINUX_HEADER_CASE_COLLISIONS: frozenset[str] = frozenset({
    "include/linux/netfilter_ipv6/ip6t_HL.h",
    "include/linux/netfilter/xt_TCPMSS.h",
    "include/linux/netfilter/xt_DSCP.h",
    "include/linux/netfilter/xt_CONNMARK.h",
    "include/linux/netfilter/xt_RATEEST.h",
    "include/linux/netfilter/xt_MARK.h",
    "include/linux/netfilter_ipv4/ipt_TTL.h",
    "include/linux/netfilter_ipv4/ipt_ECN.h",
})

WINDOWS_RESERVED_NAMES: frozenset[str] = frozenset({
    "CON", "PRN", "AUX", "NUL",
    *(f"COM{i}" for i in range(1, 10)),
    *(f"LPT{i}" for i in range(1, 10)),
})
WINDOWS_INVALID_CHARS = set('<>:"|?*')

FALLBACK_INT128_SOURCES: tuple[str, ...] = (
    "udivmodti4", "clzti2", "divti3", "modti3", "udivti3", "umodti3",
    "fixdfti", "fixsfti", "fixunsdfti", "fixunssfti",
    "floattidf", "floattisf", "floatuntidf", "floatuntisf",
    "extendhfsf2", "truncsfhf2", "truncdfhf2", "truncsfbf2", "truncdfbf2",
)

FALLBACK_MATH_FUNCTIONS: tuple[tuple[str, int], ...] = (
    ("cbrtf", 1), ("hypotf", 2), ("expf", 1), ("exp2f", 1), ("expm1f", 1),
    ("logf", 1), ("log2f", 1), ("log10f", 1), ("log1pf", 1), ("powf", 2),
    ("sinf", 1), ("cosf", 1), ("tanf", 1), ("sincosf", 5), ("asinf", 1),
    ("acosf", 1), ("atanf", 1), ("atan2f", 2), ("sinhf", 1), ("coshf", 1),
    ("tanhf", 1), ("asinhf", 1), ("acoshf", 1), ("atanhf", 1),
    ("cbrt", 3), ("hypot", 4), ("exp", 3), ("exp2", 3), ("expm1", 3),
    ("log", 3), ("log2", 3), ("log10", 3), ("log1p", 3), ("pow", 4),
    ("sin", 3), ("cos", 3), ("tan", 3), ("sincos", 6), ("asin", 3),
    ("acos", 3), ("atan", 3), ("atan2", 4),
    ("sinh", 7), ("cosh", 7), ("tanh", 7), ("asinh", 7), ("acosh", 7), ("atanh", 7),
    ("fmaf", 8), ("fma", 9),
)

LINKER_SCRIPT_PATH_RE = re.compile(r"(?<![A-Za-z0-9_.\-/])(/[A-Za-z0-9_.\-/+]+)")
HOST_PATH_MARKERS = (
    "/usr/aarch64-linux-gnu/",
    "/usr/x86_64-linux-gnu/",
    "/usr/lib/gcc-cross/",
    "/usr/lib/x86_64-linux-gnu/",
    "/home/",
    "/root/",
)


class SdkBuildError(RuntimeError):
    """Raised when SDK production fails validation or build steps."""


def _find_tool(explicit: str | None, candidates: tuple[str, ...]) -> str:
    if explicit:
        path = shutil.which(explicit) or (explicit if Path(explicit).is_file() else None)
        if not path:
            raise SdkBuildError(f"configured tool not found: {explicit}")
        # Preserve symlink basename (e.g. ld.lld-23, llvm-readelf-23); multi-call binaries inspect argv[0].
        return os.path.abspath(path)
    for name in candidates:
        found = shutil.which(name)
        if found:
            return os.path.abspath(found)
    raise SdkBuildError(f"required tool not found (tried: {', '.join(candidates)})")


def _find_optional_tool(explicit: str | None, candidates: tuple[str, ...]) -> str | None:
    if explicit:
        return _find_tool(explicit, ())
    for name in candidates:
        found = shutil.which(name)
        if found:
            return str(Path(found).resolve())
    return None


def _run(cmd: list[str], *, env: dict[str, str] | None = None, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=300,
    )
    if proc.returncode != 0:
        raise SdkBuildError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"stdout: {proc.stdout[:1000]}\nstderr: {proc.stderr[:1000]}"
        )
    return proc


def _sanitized_env(source_date_epoch: int) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if k not in {
            "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
            "LIBRARY_PATH", "INCLUDE", "LIB", "LIBPATH", "LD_LIBRARY_PATH",
        }
        and not k.startswith("PKG_CONFIG_")
    }
    env["SOURCE_DATE_EPOCH"] = str(source_date_epoch)
    env["LC_ALL"] = "C"
    env["TZ"] = "UTC"
    return env


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def _parse_runtime_recipe(runtime_root: Path) -> tuple[list[str], list[tuple[str, int]]]:
    for rel in ("cmake/RuntimeRecipe.cmake", "cmake/Runtime.cmake"):
        cmake_path = runtime_root / rel
        if not cmake_path.is_file():
            continue
        text = cmake_path.read_text(encoding="utf-8")
        int_match = re.search(r"set\((?:AGNI_INT128_SOURCES|int128_sources)\s+([^)]+)\)", text, re.DOTALL)
        math_match = re.search(r"set\((?:AGNI_MATH_FUNCTIONS|math_functions)\s+([^)]+)\)", text, re.DOTALL)
        if not int_match or not math_match:
            continue
        int_sources = [tok for tok in int_match.group(1).split() if not tok.startswith("#")]
        math_entries: list[tuple[str, int]] = []
        for tok in math_match.group(1).split():
            if tok.startswith("#"):
                continue
            name, kind_str = tok.split(":", 1)
            math_entries.append((name, int(kind_str)))
        if not int_sources or not math_entries:
            raise SdkBuildError(f"empty runtime recipe parsed from {cmake_path}")
        return int_sources, math_entries
    return list(FALLBACK_INT128_SOURCES), list(FALLBACK_MATH_FUNCTIONS)


def validate_rel_posix_path(rel_path: str) -> None:
    if not rel_path or rel_path.startswith("/") or rel_path.startswith("\\") or "\x00" in rel_path:
        raise SdkBuildError(f"invalid relative path: {rel_path!r}")
    if "\\" in rel_path:
        raise SdkBuildError(f"backslash not allowed in SDK path: {rel_path!r}")
    parts = rel_path.split("/")
    for part in parts:
        if not part or part in {".", ".."}:
            raise SdkBuildError(f"invalid path component {part!r} in {rel_path!r}")
        if part.endswith(" ") or part.endswith("."):
            raise SdkBuildError(f"Windows-invalid trailing space/dot in {rel_path!r}")
        if any(ch in WINDOWS_INVALID_CHARS or ord(ch) < 0x20 for ch in part):
            raise SdkBuildError(f"Windows-invalid character in {rel_path!r}")
        stem = part.split(".", 1)[0].upper()
        if stem in WINDOWS_RESERVED_NAMES:
            raise SdkBuildError(f"Windows reserved filename in {rel_path!r}")


def check_tree_portability(root: Path) -> None:
    """Enforce zero symlinks, valid Windows filenames, and zero case collisions."""
    seen: dict[str, str] = {}
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames.sort()
        filenames.sort()
        for name in dirnames + filenames:
            full = Path(dirpath) / name
            info = full.lstat()
            if stat.S_ISLNK(info.st_mode) or (getattr(info, "st_file_attributes", 0) & 0x400):
                raise SdkBuildError(f"symlink or reparse point forbidden in SDK: {full}")
            if not (stat.S_ISDIR(info.st_mode) or stat.S_ISREG(info.st_mode)):
                raise SdkBuildError(f"non-regular entry forbidden in SDK: {full}")
            rel = full.relative_to(root).as_posix()
            validate_rel_posix_path(rel)
            key = rel.lower()
            prev = seen.get(key)
            if prev is not None and prev != rel:
                raise SdkBuildError(f"case-folding collision in SDK: {prev!r} vs {rel!r}")
            seen[key] = rel


def _resolve_contained_symlink(link_path: Path, root: Path) -> Path:
    """Resolve a symlink chain while guaranteeing every target stays within root."""
    root_real = root.resolve()
    current = link_path
    for _ in range(32):
        info = current.lstat()
        if not stat.S_ISLNK(info.st_mode):
            resolved = current.resolve()
            try:
                resolved.relative_to(root_real)
            except ValueError as exc:
                raise SdkBuildError(f"symlink escapes sysroot: {link_path} -> {resolved}") from exc
            if not resolved.exists():
                raise SdkBuildError(f"broken symlink in sysroot: {link_path} -> {resolved}")
            return resolved
        raw_target = os.readlink(current)
        if os.path.isabs(raw_target):
            # Treat absolute symlink target as either inside root (if prefixed by root)
            # or sysroot-relative (e.g. /lib/foo.so -> <root>/lib/foo.so).
            cand = Path(raw_target)
            try:
                cand.resolve().relative_to(root_real)
                current = cand
            except ValueError:
                candidate_in_root = root_real / raw_target.lstrip("/")
                if candidate_in_root.exists() or os.path.lexists(candidate_in_root):
                    current = candidate_in_root
                else:
                    raise SdkBuildError(f"external symlink escapes sysroot: {link_path} -> {raw_target}")
        else:
            current = current.parent / raw_target
        try:
            current.parent.resolve().relative_to(root_real)
        except ValueError as exc:
            raise SdkBuildError(f"symlink escapes sysroot via traversal: {link_path} -> {raw_target}") from exc
    raise SdkBuildError(f"symlink loop detected in sysroot: {link_path}")


def _copy_file_regular(src: Path, dst: Path, executable: bool = False) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)
    os.chmod(dst, 0o755 if executable else 0o644)


def _normalize_linker_script(path: Path, source_prefix: str, target_lib_prefix: str = "/lib/") -> bool:
    """Rewrite absolute host paths inside GNU ld scripts to target-relative sysroot paths."""
    size = path.stat().st_size
    if size == 0 or size > 8192:
        return False
    raw = path.read_bytes()
    if raw.startswith(b"\x7fELF") or raw.startswith(b"!<arch>\n"):
        return False
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        return False
    if not any(tok in text for tok in ("GROUP", "INPUT", "OUTPUT_FORMAT")):
        return False

    norm_src_prefix = source_prefix.rstrip("/") + "/lib/"

    def repl(match: re.Match[str]) -> str:
        val = match.group(1)
        if val.startswith(norm_src_prefix):
            return target_lib_prefix + val[len(norm_src_prefix):]
        if val.startswith("/usr/aarch64-linux-gnu/lib/"):
            return target_lib_prefix + val[len("/usr/aarch64-linux-gnu/lib/"):]
        if val.startswith("/lib/aarch64-linux-gnu/"):
            return target_lib_prefix + val[len("/lib/aarch64-linux-gnu/"):]
        if val.startswith("/usr/lib/aarch64-linux-gnu/"):
            return target_lib_prefix + val[len("/usr/lib/aarch64-linux-gnu/"):]
        return val

    updated = LINKER_SCRIPT_PATH_RE.sub(repl, text)
    src_root_marker = source_prefix.rstrip("/") + "/"
    for marker in (*HOST_PATH_MARKERS, src_root_marker):
        if marker != target_lib_prefix and marker != "/" and marker in updated:
            raise SdkBuildError(f"host path {marker!r} remained in linker script {path}: {updated!r}")
    if updated != text:
        path.write_bytes(updated.encode("utf-8"))
        return True
    return False


def _stage_sysroot_from_dir(
    src_root: Path,
    dst_sysroot: Path,
    gcc_lib_dir: Path | None,
    *,
    drop_known_case_collisions: bool,
    cxx_runtime: str,
) -> tuple[list[str], list[str]]:
    """Copy include/ and lib/ from a sysroot dir into dst_sysroot with zero symlinks."""
    normalized_scripts: list[str] = []
    dropped_collisions: list[str] = []

    src_include = src_root / "include"
    src_lib = src_root / "lib"
    if not src_include.is_dir() or not src_lib.is_dir():
        raise SdkBuildError(f"sysroot source missing include/ or lib/: {src_root}")

    # Copy include/
    for dirpath, dirnames, filenames in os.walk(src_include, followlinks=False):
        dirnames.sort()
        filenames.sort()
        for dname in dirnames:
            dir_entry = Path(dirpath) / dname
            if dir_entry.is_symlink():
                raise SdkBuildError(f"unexpected directory symlink in include/: {dir_entry}")
        for fname in filenames:
            src_file = Path(dirpath) / fname
            rel_inside = src_file.relative_to(src_root).as_posix()
            if drop_known_case_collisions and rel_inside in KNOWN_LINUX_HEADER_CASE_COLLISIONS:
                dropped_collisions.append(rel_inside)
                continue
            resolved = _resolve_contained_symlink(src_file, src_root)
            if resolved.is_dir():
                raise SdkBuildError(f"unexpected directory symlink in include/: {src_file}")
            _copy_file_regular(resolved, dst_sysroot / rel_inside, executable=False)

    # Copy lib/ (skip host bin/ and optionally skip libstdc++/sanitizers when cxx_runtime == "none")
    for item in sorted(src_lib.iterdir(), key=lambda p: p.name):
        if item.name == "gcc":
            continue
        info = item.lstat()
        if stat.S_ISDIR(info.st_mode) and not stat.S_ISLNK(info.st_mode):
            continue
        if cxx_runtime == "none" and item.name.startswith("libstdc++"):
            continue
        if item.name.startswith(("libasan.", "libtsan.", "liblsan.", "libhwasan.", "libubsan.", "libgomp.", "libitm.")):
            continue
        resolved = _resolve_contained_symlink(item, src_root)
        if not resolved.is_file():
            continue
        dst_file = dst_sysroot / "lib" / item.name
        is_exec = item.name.startswith("ld-linux-") or item.name.startswith("libc.so.")
        _copy_file_regular(resolved, dst_file, executable=is_exec)
        if item.name.endswith((".so", ".a")) and _normalize_linker_script(dst_file, str(src_root)):
            normalized_scripts.append(f"sysroot/lib/{item.name}")

    # Copy GCC cross runtime/CRT support files into sysroot/lib/gcc/
    if gcc_lib_dir is not None:
        if not gcc_lib_dir.is_dir():
            raise SdkBuildError(f"gcc lib dir not found: {gcc_lib_dir}")
        dst_gcc = dst_sysroot / "lib/gcc"
        dst_gcc.mkdir(parents=True, exist_ok=True)
        for name in GCC_SUPPORT_FILES:
            cand = gcc_lib_dir / name
            if not cand.exists() and not os.path.lexists(cand):
                continue
            if cand.is_symlink():
                raise SdkBuildError(f"unexpected symlink for GCC support file: {cand}")
            dst_file = dst_gcc / name
            _copy_file_regular(cand, dst_file, executable=False)
            if name.endswith(".so") and _normalize_linker_script(dst_file, str(gcc_lib_dir)):
                normalized_scripts.append(f"sysroot/lib/gcc/{name}")

    return sorted(normalized_scripts), sorted(dropped_collisions)


def _extract_tarball_safely(tar_path: Path, dst_dir: Path) -> Path:
    """Extract a sysroot tarball rejecting traversal, absolute paths, and device nodes."""
    dst_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, "r:*") as tf:
        for member in tf.getmembers():
            raw_name = member.name.replace("\\", "/")
            if raw_name.startswith("./"):
                raw_name = raw_name[2:]
            if not raw_name or raw_name == ".":
                continue
            if raw_name.startswith("/") or ".." in PurePosixPath(raw_name).parts:
                raise SdkBuildError(f"unsafe tarball member path: {member.name!r}")
            if not (member.isreg() or member.isdir() or member.issym() or member.islnk()):
                raise SdkBuildError(f"unsupported tarball member type for {member.name!r}")
        tf.extractall(dst_dir, filter="tar")
    # If tarball had a single top-level directory containing include/ and lib/, unwrap it.
    if (dst_dir / "include").is_dir() and (dst_dir / "lib").is_dir():
        return dst_dir
    children = [p for p in dst_dir.iterdir() if p.is_dir()]
    if len(children) == 1 and (children[0] / "include").is_dir() and (children[0] / "lib").is_dir():
        return children[0]
    return dst_dir


def _compile_runtime(
    *,
    runtime_root: Path,
    sysroot_dir: Path,
    out_runtime_dir: Path,
    triple: str,
    clang: str,
    ar: str,
    env: dict[str, str],
    build_tmp: Path,
) -> tuple[dict[str, str], list[str], list[str]]:
    """Build real AArch64 panic runtime variants and lazy builtins.a."""
    out_runtime_dir.mkdir(parents=True, exist_ok=True)
    int_dir = build_tmp / "int128"
    math_dir = build_tmp / "math"
    int_dir.mkdir(parents=True, exist_ok=True)
    math_dir.mkdir(parents=True, exist_ok=True)

    prefix_flags = [
        f"-ffile-prefix-map={runtime_root}=/agni-src",
        f"-ffile-prefix-map={build_tmp}=/agni-build",
        f"-ffile-prefix-map={sysroot_dir}=/agni-sysroot",
        "-no-canonical-prefixes",
    ]
    common_flags = [
        "--no-default-config",
        f"--target={triple}",
        f"--sysroot={sysroot_dir}",
        "-fPIC",
        "-ffunction-sections",
        "-fdata-sections",
        *prefix_flags,
    ]

    panic_src = runtime_root / "runtime/panic.c"
    if not panic_src.is_file():
        raise SdkBuildError(f"runtime source not found: {panic_src}")

    variant_entries: dict[str, dict[str, Any]] = {}
    for name, opt_level, trace in RUNTIME_VARIANTS:
        obj = out_runtime_dir / f"panic-{name}.o"
        cmd = [
            clang,
            *common_flags,
            f"-{opt_level}",
            f"-DAGNI_TRACE_RESOURCES={trace}",
            "-c",
            str(panic_src),
            "-o",
            str(obj),
        ]
        _run(cmd, env=env)
        os.chmod(obj, 0o644)
        variant_entries[name] = {
            "path": f"runtime/{obj.name}",
            "sha256": _sha256_file(obj),
            "pic": True,
        }

    int_sources, math_functions = _parse_runtime_recipe(runtime_root)
    builtins_dir = runtime_root / "third_party/compiler-rt/builtins"
    libc_dir = runtime_root / "third_party/llvm-libc"
    core_math_dir = runtime_root / "third_party/core-math/src/binary64"
    math_src = runtime_root / "runtime/math.cpp"
    random_src = runtime_root / "runtime/os_random.c"

    member_paths: list[Path] = []
    member_names: list[str] = []

    for helper in int_sources:
        src = builtins_dir / f"{helper}.c"
        if not src.is_file():
            raise SdkBuildError(f"builtin source not found: {src}")
        obj = int_dir / f"{helper}.o"
        cmd = [
            clang,
            *common_flags,
            "-O2",
            "-ffreestanding",
            "-fno-builtin",
            "-DCOMPILER_RT_HAS_FLOAT16",
            "-DCOMPILER_RT_HAS_BFLOAT16",
            "-c",
            str(src),
            "-o",
            str(obj),
        ]
        _run(cmd, env=env)
        member_paths.append(obj)
        member_names.append(obj.name)

    for func_name, kind in math_functions:
        extra: list[str]
        if kind == 7:
            extra = [f"-I{core_math_dir / func_name}", f"-Dcr_{func_name}=agni_math_{func_name}"]
        elif kind in (8, 9):
            extra = []
        else:
            extra = ["-include", f"shared/math/{func_name}.h"]
        obj = math_dir / f"agni_math_{func_name}.o"
        cmd = [
            clang,
            "-x", "c++",
            *common_flags,
            "-std=c++17",
            "-O2",
            "-ffreestanding",
            "-nostdinc++",
            "-fno-exceptions",
            "-fno-rtti",
            "-fno-threadsafe-statics",
            "-fno-math-errno",
            "-ffp-contract=off",
            "-U__linux__",
            "-U__APPLE__",
            "-U__MACH__",
            "-DLIBC_FULL_BUILD",
            "-DLIBC_ERRNO_MODE=LIBC_ERRNO_MODE_UNDEFINED",
            "-DLIBC_COPT_USE_C_ASSERT",
            "-DLIBC_ASSERT(x)=",
            "-DLIBC_NAMESPACE=__agni_libc",
            "-DLIBC_MATH=0x2C",
            f"-I{libc_dir}",
            f"-I{libc_dir / 'include'}",
            *extra,
            f"-DAGNI_MATH_NAME={func_name}",
            f"-DAGNI_MATH_KIND={kind}",
            "-c",
            str(math_src),
            "-o",
            str(obj),
        ]
        _run(cmd, env=env)
        member_paths.append(obj)
        member_names.append(obj.name)

    random_obj = build_tmp / "os_random.o"
    _run(
        [
            clang,
            *common_flags,
            "-O2",
            "-ffreestanding",
            "-fno-builtin",
            "-c",
            str(random_src),
            "-o",
            str(random_obj),
        ],
        env=env,
    )
    member_paths.append(random_obj)
    member_names.append(random_obj.name)

    builtins_archive = out_runtime_dir / "builtins.a"
    if builtins_archive.exists():
        builtins_archive.unlink()
    _run([ar, "rcsD", str(builtins_archive), *(str(p) for p in member_paths)], env=env)
    os.chmod(builtins_archive, 0o644)

    recorded_flags = [
        "--no-default-config",
        f"--target={triple}",
        "-fPIC",
        "-ffunction-sections",
        "-fdata-sections",
    ]
    builtins_entry = {
        "path": "runtime/builtins.a",
        "sha256": _sha256_file(builtins_archive),
        "pic": True,
    }
    return variant_entries, builtins_entry, member_names, recorded_flags


def _version_tuple(label: str) -> tuple[int, ...]:
    nums = re.findall(r"\d+", label)
    return tuple(int(n) for n in nums)


def _probe_symbol_versions(sysroot_lib: Path, readelf: str, env: dict[str, str]) -> tuple[str, dict[str, str]]:
    """Inspect ELF version definitions in key sysroot shared libraries."""
    highest: dict[str, str] = {}
    targets = ("libc.so.6", "libm.so.6", "libmvec.so.1", "libgcc_s.so.1")
    is_readobj = Path(readelf).name.lower().startswith("llvm-readobj")
    for lib_name in targets:
        lib_path = sysroot_lib / lib_name
        if not lib_path.is_file():
            continue
        cmd = [readelf]
        if is_readobj:
            cmd.append("--elf-output-style=GNU")
        cmd.extend(["-V", str(lib_path)])
        proc = _run(cmd, env=env)
        versions: list[str] = []
        pattern = r"GCC_\d+(?:\.\d+)+" if lib_name.startswith("libgcc") else r"GLIBC_\d+(?:\.\d+)+"
        for match in re.finditer(pattern, proc.stdout):
            versions.append(match.group(0))
        if versions:
            highest[lib_name] = max(set(versions), key=_version_tuple)
    glibc_max = highest.get("libc.so.6", "")
    glibc_floor = glibc_max.removeprefix("GLIBC_") if glibc_max else ""
    if not glibc_floor:
        raise SdkBuildError("could not determine glibc floor from sysroot/lib/libc.so.6")
    return glibc_floor, highest


def _query_debian_packages(packages: tuple[str, ...]) -> dict[str, str]:
    if not shutil.which("dpkg-query"):
        return {}
    result: dict[str, str] = {}
    for pkg in packages:
        proc = subprocess.run(
            ["dpkg-query", "-W", "-f=${Version}", pkg],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=15,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            result[pkg] = proc.stdout.strip()
    return result


def _collect_licenses(
    *,
    runtime_root: Path,
    license_docs: tuple[str, ...],
    out_dir: Path,
    profile: str,
    triple: str,
    glibc_floor: str,
) -> list[str]:
    lic_dir = out_dir / "licenses"
    lic_dir.mkdir(parents=True, exist_ok=True)
    recorded: list[str] = []

    for doc in license_docs:
        src = Path(doc)
        if src.is_file():
            pkg_name = src.parent.name
            dst = lic_dir / f"{pkg_name}-copyright"
            _copy_file_regular(src, dst)
            recorded.append(f"licenses/{dst.name}")

    for dst_name, rel_src in (
        ("LICENSE-compiler-rt.txt", "third_party/compiler-rt/LICENSE.TXT"),
        ("LICENSE-llvm-libc.txt", "third_party/llvm-libc/LICENSE.TXT"),
        ("LICENSE-CORE-MATH.txt", "third_party/core-math/LICENSE"),
    ):
        src = runtime_root / rel_src
        if src.is_file():
            _copy_file_regular(src, lic_dir / dst_name)
            recorded.append(f"licenses/{dst_name}")

    notice_lines = [
        f"Agni Target SDK ({profile} / {triple})",
        f"glibc floor: {glibc_floor}",
        "",
        "This SDK packages target headers, CRT/support libraries, Agni runtime objects,",
        "and third-party license notices listed in target-sdk.json.",
        "",
        "Included license files:",
        *(f"  - {item}" for item in sorted(recorded)),
        "",
    ]
    notice_path = out_dir / "NOTICE.txt"
    notice_path.write_text("\n".join(notice_lines), encoding="utf-8", newline="\n")
    os.chmod(notice_path, 0o644)
    return ["NOTICE.txt", *sorted(recorded)]


def _check_elf_machine(path: Path, expected_machine: int) -> None:
    raw = path.read_bytes()
    if raw[:4] != b"\x7fELF" or len(raw) < 20:
        raise SdkBuildError(f"not a valid ELF object: {path}")
    ei_class, ei_data = raw[4], raw[5]
    if ei_class != 2 or ei_data != 1:
        raise SdkBuildError(f"expected ELF64 LSB in {path}")
    e_machine = struct.unpack_from("<H", raw, 18)[0]
    if e_machine != expected_machine:
        raise SdkBuildError(f"ELF machine mismatch in {path}: got {e_machine}, expected {expected_machine}")


def _verify_archive_members_elf(archive_path: Path, expected_machine: int, ar: str, env: dict[str, str]) -> None:
    """Parse Unix ar archive strictly in-memory (no extraction to disk, zero traversal risk)."""
    del ar, env
    raw = archive_path.read_bytes()
    if len(raw) < 8 or raw[:8] != b"!<arch>\n":
        raise SdkBuildError(f"invalid ar archive magic in {archive_path}")
    pos = 8
    strtab = b""
    member_count = 0
    while pos < len(raw):
        if pos + 60 > len(raw):
            raise SdkBuildError(f"truncated ar header in {archive_path}")
        hdr = raw[pos:pos + 60]
        if hdr[58:60] != b"`\n":
            raise SdkBuildError(f"corrupt ar header terminator in {archive_path}")
        raw_name = hdr[:16].decode("ascii", errors="replace").strip()
        try:
            size = int(hdr[48:58].decode("ascii").strip())
        except ValueError as exc:
            raise SdkBuildError(f"invalid ar member size in {archive_path}") from exc
        data_start = pos + 60
        data_end = data_start + size
        if data_end > len(raw):
            raise SdkBuildError(f"truncated ar member {raw_name!r} in {archive_path}")
        payload = raw[data_start:data_end]
        pos = data_end + (size & 1)
        if raw_name in ("/", "/SYM64/", "SYMDEF", "SYMDEF SORTED"):
            continue
        if raw_name == "//":
            strtab = payload
            continue
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            offset = int(raw_name[1:])
            end = strtab.find(b"/\n", offset)
            if end < 0:
                end = strtab.find(b"\n", offset)
            name = strtab[offset:end if end >= 0 else len(strtab)].decode("utf-8", errors="replace").rstrip("/")
        else:
            name = raw_name.rstrip("/")
        if "/" in name or "\\" in name or name in {"", ".", ".."}:
            raise SdkBuildError(f"unsafe archive member name {name!r} in {archive_path}")
        if len(payload) < 20 or payload[:4] != b"\x7fELF" or payload[4] != 2 or payload[5] != 1:
            raise SdkBuildError(f"invalid ELF64 LSB member {name!r} in {archive_path}")
        e_machine = struct.unpack_from("<H", payload, 18)[0]
        if e_machine != expected_machine:
            raise SdkBuildError(
                f"ELF machine mismatch in {archive_path}({name}): got {e_machine}, expected {expected_machine}"
            )
        member_count += 1
    if member_count == 0:
        raise SdkBuildError(f"empty archive in vendor stage: {archive_path}")


def _stage_vendor_dir(src_vendor: Path, dst_vendor: Path, expected_machine: int, ar: str, env: dict[str, str]) -> list[str]:
    if not src_vendor.is_dir():
        raise SdkBuildError(f"vendor stage directory not found: {src_vendor}")
    entries: list[str] = []
    for dirpath, dirnames, filenames in os.walk(src_vendor, followlinks=False):
        dirnames.sort()
        filenames.sort()
        for fname in filenames:
            src_file = Path(dirpath) / fname
            info = src_file.lstat()
            if stat.S_ISLNK(info.st_mode) or not stat.S_ISREG(info.st_mode):
                raise SdkBuildError(f"non-regular entry in vendor stage: {src_file}")
            rel = src_file.relative_to(src_vendor).as_posix()
            validate_rel_posix_path(rel)
            if fname.endswith(".a"):
                _verify_archive_members_elf(src_file, expected_machine, ar, env)
            elif fname.endswith((".o", ".so")) or ".so." in fname:
                _check_elf_machine(src_file, expected_machine)
            _copy_file_regular(src_file, dst_vendor / rel)
            entries.append(f"vendor/{rel}")
    return sorted(entries)


def _normalize_mtimes(root: Path, epoch: int) -> None:
    for dirpath, dirnames, filenames in os.walk(root):
        for name in filenames:
            os.utime(Path(dirpath) / name, (epoch, epoch))
        for name in dirnames:
            os.utime(Path(dirpath) / name, (epoch, epoch))
    os.utime(root, (epoch, epoch))


def _write_inventory(out_dir: Path, epoch: int) -> None:
    entries: list[dict[str, Any]] = []
    for dirpath, dirnames, filenames in os.walk(out_dir):
        dirnames.sort()
        filenames.sort()
        for name in filenames:
            full = Path(dirpath) / name
            rel = full.relative_to(out_dir).as_posix()
            if rel == "files.json":
                continue
            info = full.stat()
            mode = "0755" if (info.st_mode & 0o111) else "0644"
            entries.append({
                "path": rel,
                "kind": "file",
                "size": info.st_size,
                "sha256": _sha256_file(full),
                "mode": mode,
            })
    entries.sort(key=lambda item: item["path"])
    doc = {
        "schema": SCHEMA_VERSION,
        "algorithm": "sha256",
        "files": entries,
    }
    inv_path = out_dir / "files.json"
    inv_path.write_text(json.dumps(doc, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    os.chmod(inv_path, 0o644)
    os.utime(inv_path, (epoch, epoch))


def write_deterministic_tar_gz(src_dir: Path, archive_path: Path) -> None:
    """Write a byte-deterministic .tar.gz archive with zeroed timestamps/uid/gid."""
    archive_path.parent.mkdir(parents=True, exist_ok=True)
    recorded_modes: dict[str, int] = {}
    inv_file = src_dir / "files.json"
    if inv_file.is_file():
        try:
            inv_doc = json.loads(inv_file.read_text(encoding="utf-8"))
            for item in inv_doc.get("files", []):
                if isinstance(item, dict) and isinstance(item.get("path"), str) and isinstance(item.get("mode"), str):
                    recorded_modes[item["path"]] = int(item["mode"], 8)
        except (OSError, ValueError):
            pass

    files: list[tuple[str, Path]] = []
    for dirpath, dirnames, filenames in os.walk(src_dir):
        dirnames.sort()
        filenames.sort()
        for name in filenames:
            full = Path(dirpath) / name
            files.append((full.relative_to(src_dir).as_posix(), full))
    files.sort(key=lambda pair: pair[0])

    fd, tmp_name = tempfile.mkstemp(dir=archive_path.parent, prefix=".agni-sdk-tar-", suffix=".tmp")
    os.close(fd)
    tmp_path = Path(tmp_name)
    try:
        with tmp_path.open("wb") as raw_out:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw_out, compresslevel=6, mtime=0) as gz:
                with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as tf:
                    for rel, full in files:
                        data = full.read_bytes()
                        info = tarfile.TarInfo(name=rel)
                        info.size = len(data)
                        info.mtime = 0
                        info.uid = 0
                        info.gid = 0
                        info.uname = "root"
                        info.gname = "root"
                        if rel in recorded_modes:
                            info.mode = recorded_modes[rel]
                        else:
                            info.mode = 0o755 if (full.stat().st_mode & 0o111) else 0o644
                        tf.addfile(info, io.BytesIO(data))
        os.replace(tmp_path, archive_path)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink()
        raise


def _atomic_publish(candidate: Path, target_dir: Path, *, overwrite: bool) -> None:
    if target_dir.exists():
        if not overwrite:
            raise SdkBuildError(f"output directory already exists (use --overwrite): {target_dir}")
        backup = target_dir.with_name(target_dir.name + ".previous")
        if backup.exists():
            shutil.rmtree(backup)
        target_dir.rename(backup)
        try:
            candidate.rename(target_dir)
        except Exception:
            backup.rename(target_dir)
            raise
        shutil.rmtree(backup)
    else:
        target_dir.parent.mkdir(parents=True, exist_ok=True)
        candidate.rename(target_dir)


def _normalize_clang_version(clang_out: str) -> str:
    first = clang_out.splitlines()[0].strip() if clang_out.strip() else "unknown"
    return first


def build_sdk(args: argparse.Namespace) -> dict[str, Any]:
    profile = args.profile
    if profile not in PROFILE_DEFAULTS:
        raise SdkBuildError(f"unsupported profile: {profile!r}")
    spec = PROFILE_DEFAULTS[profile]
    triple = args.triple or spec["triple"]
    if triple != spec["triple"]:
        raise SdkBuildError(f"triple {triple!r} does not match profile {profile!r} ({spec['triple']!r})")

    runtime_root = Path(args.runtime_root).resolve()
    out_dir = Path(args.out_dir).resolve()
    epoch = int(args.source_date_epoch)
    env = _sanitized_env(epoch)

    clang = _find_tool(args.clang, ("clang-23", "clang"))
    lld = _find_tool(args.lld, ("ld.lld-23", "ld.lld"))
    ar = _find_tool(args.ar, ("llvm-ar-23", "llvm-ar"))
    readelf = _find_tool(args.readelf, ("llvm-readelf-23", "llvm-readelf", "llvm-readobj-23", "llvm-readobj"))

    sysroot_arg = args.sysroot_source or spec["defaultSysroot"]
    sysroot_src = Path(sysroot_arg).resolve()
    if not sysroot_src.exists():
        raise SdkBuildError(f"sysroot source not found: {sysroot_src}")

    gcc_lib_dir: Path | None = None
    if args.gcc_lib_dir:
        gcc_lib_dir = Path(args.gcc_lib_dir).resolve()
    elif sysroot_src.is_dir() and Path(spec["defaultGccLib"]).is_dir():
        gcc_lib_dir = Path(spec["defaultGccLib"])

    out_dir.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out_dir.parent, prefix=".agni-sdk-stage-") as stage_td, \
         tempfile.TemporaryDirectory(prefix="agni-sdk-work-") as work_td:
        candidate = Path(stage_td) / "sdk"
        candidate.mkdir(parents=True, exist_ok=True)
        work = Path(work_td)

        if sysroot_src.is_file():
            extracted_root = _extract_tarball_safely(sysroot_src, work / "extracted-sysroot")
            sysroot_id = f"tarball:{sysroot_src.name}:{_sha256_file(sysroot_src)[:16]}"
        else:
            extracted_root = sysroot_src
            sysroot_id = args.sysroot_id or f"dir:{sysroot_src.name}"

        dst_sysroot = candidate / "sysroot"
        normalized_scripts, dropped_collisions = _stage_sysroot_from_dir(
            extracted_root,
            dst_sysroot,
            gcc_lib_dir,
            drop_known_case_collisions=not args.strict_case_collisions,
            cxx_runtime=args.cxx_runtime,
        )

        # Verify glibc floor and highest symbol versions before compiling runtime.
        glibc_floor, highest_versions = _probe_symbol_versions(dst_sysroot / "lib", readelf, env)

        variant_entries, builtins_entry, builtins_members, compiler_flags = _compile_runtime(
            runtime_root=runtime_root,
            sysroot_dir=dst_sysroot,
            out_runtime_dir=candidate / "runtime",
            triple=triple,
            clang=clang,
            ar=ar,
            env=env,
            build_tmp=work / "rt-build",
        )

        vendor_entries: list[str] = []
        if args.vendor_stage:
            vendor_entries = _stage_vendor_dir(
                Path(args.vendor_stage).resolve(),
                candidate / "vendor",
                spec["elfMachineId"],
                ar,
                env,
            )

        licenses = _collect_licenses(
            runtime_root=runtime_root,
            license_docs=spec["licenseDocs"],
            out_dir=candidate,
            profile=profile,
            triple=triple,
            glibc_floor=glibc_floor,
        )

        include_roots = ["sysroot/include"]
        library_roots = ["sysroot/lib"]
        if (dst_sysroot / "lib/gcc").is_dir():
            library_roots.append("sysroot/lib/gcc")

        clang_version = _normalize_clang_version(_run([clang, "--version"], env=env).stdout)
        packages = _query_debian_packages(spec["debianPackages"])

        sdk_id = args.sdk_id or f"{profile}-{spec['abi']}-{spec['libc']}-{glibc_floor}"
        manifest: dict[str, Any] = {
            "schema": SCHEMA_VERSION,
            "id": sdk_id,
            "profile": profile,
            "triple": triple,
            "abi": spec["abi"],
            "libc": spec["libc"],
            "libcVersion": glibc_floor,
            "glibcFloor": glibc_floor,
            "highestSymbolVersions": dict(sorted(highest_versions.items())),
            "cpu": spec["cpu"],
            "objectFormat": spec["objectFormat"],
            "machine": spec["machine"],
            "interpreter": spec["interpreter"],
            "sysroot": "sysroot",
            "includeRoots": include_roots,
            "libraryRoots": library_roots,
            "runtimeAbi": RUNTIME_ABI_VERSION,
            "compilerSupportRuntime": args.support_runtime,
            "cxxRuntimePolicy": args.cxx_runtime,
            "runtimeVariants": dict(sorted(variant_entries.items())),
            "builtins": builtins_entry,
            "builtinsMembers": builtins_members,
            "licenses": licenses,
            "normalizedLinkerScripts": normalized_scripts,
            "provenance": {
                "producer": "scripts/build_target_sdk.py",
                "producerSchema": SCHEMA_VERSION,
                "sysrootId": sysroot_id,
                "packages": dict(sorted(packages.items())),
                "clangVersion": clang_version,
                "compilerFlags": compiler_flags,
                "droppedHeaderCaseCollisions": dropped_collisions,
            },
            "inventory": "files.json",
        }
        if vendor_entries:
            manifest["vendor"] = vendor_entries

        manifest_path = candidate / "target-sdk.json"
        manifest_path.write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
            newline="\n",
        )
        os.chmod(manifest_path, 0o644)

        check_tree_portability(candidate)
        _normalize_mtimes(candidate, epoch)
        _write_inventory(candidate, epoch)

        if not args.skip_verify:
            script_dir = str(Path(__file__).resolve().parent)
            if script_dir not in sys.path:
                sys.path.insert(0, script_dir)
            import verify_target_sdk  # noqa: PLC0415

            verify_target_sdk.verify_sdk(
                candidate,
                clang=clang,
                lld=lld,
                readelf=readelf,
                ar=ar,
                run_probe=True,
                run_qemu=False,
            )

        if args.archive_out:
            write_deterministic_tar_gz(candidate, Path(args.archive_out).resolve())

        _atomic_publish(candidate, out_dir, overwrite=args.overwrite)
        return manifest


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    repo_root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--profile", default="linux-arm64", choices=sorted(PROFILE_DEFAULTS))
    parser.add_argument("--triple", default="", help="Target triple (defaults from profile)")
    parser.add_argument("--sysroot-source", "--sysroot", dest="sysroot_source", default="",
                        help="Directory or tarball holding target sysroot")
    parser.add_argument("--sysroot-id", default="", help="Logical identifier recorded in provenance (avoids host paths)")
    parser.add_argument("--sdk-id", default="", help="Logical SDK identifier (default: <profile>-<abi>-<libc>-<glibcFloor>)")
    parser.add_argument("--gcc-lib-dir", default="", help="Directory holding crtbegin*/crtend*/libgcc*")
    parser.add_argument("--runtime-root", default=str(repo_root), help="Agni repository root with runtime/ and third_party/")
    parser.add_argument("--vendor-stage", default="", help="Optional pre-staged target vendor library directory")
    parser.add_argument("--support-runtime", default="libgcc", choices=("libgcc", "compiler-rt"))
    parser.add_argument("--cxx-runtime", default="none", choices=("none", "libstdc++"))
    parser.add_argument("--clang", default="", help="Path/name of clang driver")
    parser.add_argument("--lld", default="", help="Path/name of ld.lld linker")
    parser.add_argument("--ar", default="", help="Path/name of llvm-ar")
    parser.add_argument("--readelf", default="", help="Path/name of llvm-readelf or llvm-readobj")
    parser.add_argument("--source-date-epoch", type=int,
                        default=int(os.environ.get("SOURCE_DATE_EPOCH", str(DEFAULT_SOURCE_DATE_EPOCH))))
    parser.add_argument("--out-dir", "--out", dest="out_dir", required=True,
                        help="Output SDK directory (atomically published)")
    parser.add_argument("--archive-out", default="", help="Optional deterministic .tar.gz output path")
    parser.add_argument("--overwrite", action="store_true", help="Atomically replace an existing output directory")
    parser.add_argument("--strict-case-collisions", action="store_true",
                        help="Fail even on known Ubuntu netfilter header case collisions")
    parser.add_argument("--skip-verify", action="store_true", help="Skip post-build verify_target_sdk check")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    try:
        args = parse_args(argv)
        manifest = build_sdk(args)
    except (SdkBuildError, OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.stderr.write(f"build_target_sdk: error: {exc}\n")
        return 1
    print(
        f"build_target_sdk: built {manifest['profile']} ({manifest['triple']}) "
        f"glibc={manifest['glibcFloor']} runtimeAbi={manifest['runtimeAbi']} -> {Path(args.out_dir).resolve()}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

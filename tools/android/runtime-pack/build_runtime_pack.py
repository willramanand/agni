"""Deterministic PIC Android runtime pack producer & verifier (Phase A2: A2-01..A2-03, A2-08).

Reads the single source of truth recipe lists from cmake/RuntimeRecipe.cmake (panic variants,
int128/float16 builtins, LLVM libc / CORE-MATH math functions, os_random.c, and Android Bionic
runtime shims) and builds API-qualified, relocatable, deterministic PIC runtime packs for
android-arm64 (arm64-v8a) and android-x64 (x86_64) using the pinned Android NDK LLVM toolchain.

Outputs under <out_dir>/<target>/:
  runtime-pack.json      (schema=1 inventory: abi_version, target, abi, triple, min_api,
                          ndk_revision, ndk_digest, recipe_digest, pic, elf_segment_align,
                          required_system_libs, variants, android_shims, builtins, files[])
  runtime/panic-O0.o
  runtime/panic-O0_TRACE.o
  runtime/panic-O2.o
  runtime/panic-O2_TRACE.o
  runtime/libagni_android_rt.a
  runtime/builtins.a     (lazy per-symbol members: int128, f16/bf16, agni_math_*, os_random.o)
  runtime/android_runtime.h
  licenses/NOTICE.txt
  licenses/LICENSE-*.txt

Enforces:
  - ELF64 LSB, expected e_machine (EM_AARCH64=183 / EM_X86_64=62)
  - PIC compilation (-fPIC) on every runtime object & archive member
  - Zero undefined __errno_location or GLIBC_ references
  - Zero libc dependency inside agni_math_* members
  - Deterministic archive creation (llvm-ar rcsD, SOURCE_DATE_EPOCH, -ffile-prefix-map)
  - API-floor check: rejects a runtime pack whose min_api is newer than the consuming app's min_api
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any

SCHEMA_VERSION = 1
ABI_VERSION = 1
DEFAULT_MIN_API = 28
DEFAULT_SOURCE_DATE_EPOCH = 1700000000
ELF_SEGMENT_ALIGN = 16384

TARGETS: dict[str, dict[str, Any]] = {
    "android-arm64": {
        "abi": "arm64-v8a",
        "clang_prefix": "aarch64-linux-android",
        "llvm_triple": "aarch64-unknown-linux-android",
        "elf_machine": 183,
        "machine_name": "EM_AARCH64",
        "calling_convention": "aapcs64",
        "extra_flags": ["-mfix-cortex-a53-835769"],
        "required_system_libs": ["libc.so", "libdl.so", "liblog.so", "libm.so"],
    },
    "android-x64": {
        "abi": "x86_64",
        "clang_prefix": "x86_64-linux-android",
        "llvm_triple": "x86_64-unknown-linux-android",
        "elf_machine": 62,
        "machine_name": "EM_X86_64",
        "calling_convention": "sysv64",
        "extra_flags": [],
        "required_system_libs": ["libc.so", "libdl.so", "liblog.so", "libm.so"],
    },
}

DEFAULT_VARIANTS: tuple[tuple[str, str, int], ...] = (
    ("O0", "O0", 0),
    ("O0_TRACE", "O0", 1),
    ("O2", "O2", 0),
    ("O2_TRACE", "O2", 1),
)

FORBIDDEN_UNDEF_EXACT = frozenset({"__errno_location"})
FORBIDDEN_SYMBOL_PREFIXES = ("GLIBC_",)
# Standard freestanding block-copy symbol LLVM lowers 192-byte struct copies to on x86_64 -mno-sse4.2
# (exp_f128 / sin / cos / tan). Never allows libm, errno, TLS, or libc++ runtime symbols.
ALLOWED_MATH_FREESTANDING_UNDEF = frozenset({"memcpy"})
REQUIRED_LICENSE_FILES = (
    ("LICENSE-compiler-rt.txt", "third_party/compiler-rt/LICENSE.TXT"),
    ("LICENSE-llvm-libc.txt", "third_party/llvm-libc/LICENSE.TXT"),
    ("LICENSE-CORE-MATH.txt", "third_party/core-math/LICENSE"),
)


class PackError(RuntimeError):
    """Raised when runtime pack production or verification fails."""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_cmake_list(text: str, var_name: str) -> list[str]:
    match = re.search(rf"set\({re.escape(var_name)}\s+([^)]+)\)", text, re.DOTALL)
    if not match:
        raise PackError(f"missing {var_name} in cmake/RuntimeRecipe.cmake")
    items: list[str] = []
    for raw in match.group(1).splitlines():
        line = raw.split("#", 1)[0].strip()
        if line:
            items.extend(line.split())
    if not items:
        raise PackError(f"empty {var_name} in cmake/RuntimeRecipe.cmake")
    return items


def load_recipe(repo_root: Path) -> dict[str, Any]:
    recipe_path = repo_root / "cmake" / "RuntimeRecipe.cmake"
    if not recipe_path.is_file():
        raise PackError(f"recipe file not found: {recipe_path}")
    text = recipe_path.read_text(encoding="utf-8")
    int128_sources = parse_cmake_list(text, "int128_sources")
    math_raw = parse_cmake_list(text, "math_functions")
    math_functions: list[tuple[str, int]] = []
    for entry in math_raw:
        name, kind_s = entry.split(":", 1)
        math_functions.append((name, int(kind_s)))
    android_shims = parse_cmake_list(text, "android_shim_sources")
    return {
        "recipe_path": recipe_path,
        "recipe_digest": sha256_file(recipe_path),
        "int128_sources": int128_sources,
        "math_functions": math_functions,
        "android_shims": android_shims,
    }


def detect_ndk_host_dir(ndk_root: Path) -> Path:
    prebuilt = ndk_root / "toolchains" / "llvm" / "prebuilt"
    if not prebuilt.is_dir():
        raise PackError(f"NDK LLVM prebuilt directory missing: {prebuilt}")
    for candidate in ("windows-x86_64", "linux-x86_64", "darwin-x86_64", "darwin-arm64"):
        p = prebuilt / candidate
        if p.is_dir():
            return p
    children = sorted(p for p in prebuilt.iterdir() if p.is_dir())
    if len(children) == 1:
        return children[0]
    raise PackError(f"cannot determine unique NDK host prebuilt dir under {prebuilt}")


def read_ndk_info(ndk_root: Path) -> dict[str, str]:
    sp = ndk_root / "source.properties"
    if not sp.is_file():
        raise PackError(f"NDK source.properties missing: {sp}")
    raw = sp.read_bytes()
    revision = ""
    for line in raw.decode("utf-8", errors="replace").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if k.strip() == "Pkg.Revision":
                revision = v.strip()
                break
    if not revision:
        raise PackError(f"Pkg.Revision missing in {sp}")
    return {
        "revision": revision,
        "digest": sha256_bytes(raw),
    }


def sanitized_env(source_date_epoch: int) -> dict[str, str]:
    strip = {
        "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
        "LIBRARY_PATH", "INCLUDE", "LIB", "LIBPATH", "LD_LIBRARY_PATH",
    }
    env = {k: v for k, v in os.environ.items() if k not in strip and not k.startswith("PKG_CONFIG_")}
    env["SOURCE_DATE_EPOCH"] = str(source_date_epoch)
    env["ZERO_AR_DATE"] = "1"
    env["LC_ALL"] = "C"
    env["TZ"] = "UTC"
    return env


def run_cmd(cmd: list[str], env: dict[str, str]) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        cmd,
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=300,
    )
    if proc.returncode != 0:
        raise PackError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"stdout: {proc.stdout[:1200]}\nstderr: {proc.stderr[:1200]}"
        )
    return proc


def check_elf64_header(data: bytes, expected_machine: int, label: str) -> None:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise PackError(f"invalid ELF in {label}")
    if data[4] != 2 or data[5] != 1:
        raise PackError(f"expected ELF64 LSB in {label}")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    if e_machine != expected_machine:
        raise PackError(f"ELF machine mismatch in {label}: got {e_machine}, expected {expected_machine}")


def verify_ar_members(archive: Path, expected_machine: int) -> list[str]:
    raw = archive.read_bytes()
    if len(raw) < 8 or raw[:8] != b"!<arch>\n":
        raise PackError(f"invalid ar archive header: {archive}")
    pos = 8
    strtab = b""
    members: list[str] = []
    while pos < len(raw):
        if pos + 60 > len(raw):
            raise PackError(f"truncated ar header in {archive}")
        hdr = raw[pos:pos + 60]
        if hdr[58:60] != b"`\n":
            raise PackError(f"corrupt ar header terminator in {archive}")
        raw_name = hdr[:16].decode("ascii", errors="replace").strip()
        size = int(hdr[48:58].decode("ascii").strip())
        data_start = pos + 60
        data_end = data_start + size
        if data_end > len(raw):
            raise PackError(f"truncated ar member {raw_name!r} in {archive}")
        payload = raw[data_start:data_end]
        pos = data_end + (size & 1)
        if raw_name in ("/", "/SYM64/", "SYMDEF", "SYMDEF SORTED"):
            continue
        if raw_name == "//":
            strtab = payload
            continue
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            off = int(raw_name[1:])
            end = strtab.find(b"/\n", off)
            if end < 0:
                end = strtab.find(b"\n", off)
            name = strtab[off:end if end >= 0 else len(strtab)].decode("utf-8", errors="replace").rstrip("/")
        else:
            name = raw_name.rstrip("/")
        check_elf64_header(payload, expected_machine, f"{archive.name}({name})")
        members.append(name)
    if not members:
        raise PackError(f"empty ar archive: {archive}")
    return members


def verify_symbols_clean(nm_bin: str, artifact: Path, env: dict[str, str], *, check_math_no_libc: bool = False) -> None:
    proc = run_cmd([nm_bin, "--print-file-name", str(artifact)], env)
    math_defs: dict[str, bool] = {}
    for line in proc.stdout.splitlines():
        m = re.match(r"^.*?(?:[:(]([^:()]+)\)?):\s*(?:[0-9a-fA-F]+\s+)?([A-Za-z])\s+(\S+)$", line)
        if not m:
            continue
        member, kind, sym = m.groups()
        if sym in FORBIDDEN_UNDEF_EXACT and kind == "U":
            raise PackError(f"forbidden glibc symbol {sym!r} undefined in {artifact} ({member})")
        if any(sym.startswith(prefix) or f"@{prefix}" in sym for prefix in FORBIDDEN_SYMBOL_PREFIXES):
            raise PackError(f"forbidden glibc versioned symbol {sym!r} in {artifact} ({member})")
        if check_math_no_libc and member.startswith("agni_math_") and member.endswith(".o"):
            stem = member[:-2]
            math_defs.setdefault(stem, False)
            if kind == "U" and sym not in ALLOWED_MATH_FREESTANDING_UNDEF:
                raise PackError(f"math member {member} has forbidden undefined symbol {sym!r}")
            if kind in "TtWw" and sym == stem:
                math_defs[stem] = True
    if check_math_no_libc:
        if not math_defs:
            raise PackError(f"no agni_math_* members found in {artifact}")
        for stem, ok in sorted(math_defs.items()):
            if not ok:
                raise PackError(f"math member {stem}.o does not define {stem}")


def verify_no_textrel_or_local_exec_tls(readelf_bin: str, obj: Path, env: dict[str, str]) -> None:
    proc = run_cmd([readelf_bin, "-r", str(obj)], env)
    for forbidden in ("R_X86_64_TPOFF32", "R_X86_64_TPOFF64", "R_AARCH64_TLSLE_"):
        if forbidden in proc.stdout:
            raise PackError(f"non-PIC local-exec TLS relocation {forbidden!r} in {obj}")


def check_app_api_compatibility(manifest: dict[str, Any], app_min_api: int) -> None:
    pack_api = int(manifest["min_api"])
    if pack_api > app_min_api:
        raise PackError(
            f"android_runtime_api_floor: runtime pack requires API {pack_api}, "
            f"which is newer than consuming app min_api {app_min_api}"
        )


def build_pack_for_target(
    *,
    repo_root: Path,
    ndk_root: Path,
    out_dir: Path,
    target: str,
    min_api: int,
    source_date_epoch: int,
    include_liblog: bool = True,
) -> Path:
    if target not in TARGETS:
        raise PackError(f"unsupported Android target: {target!r} (expected: {', '.join(TARGETS)})")
    if min_api < DEFAULT_MIN_API:
        raise PackError(f"min_api {min_api} is below Agni Android floor {DEFAULT_MIN_API}")

    spec = TARGETS[target]
    recipe = load_recipe(repo_root)
    ndk_info = read_ndk_info(ndk_root)
    host_dir = detect_ndk_host_dir(ndk_root)
    bin_dir = host_dir / "bin"
    exe = ".exe" if os.name == "nt" else ""
    clang_bin = str(bin_dir / f"clang{exe}")
    ar_bin = str(bin_dir / f"llvm-ar{exe}")
    nm_bin = str(bin_dir / f"llvm-nm{exe}")
    readelf_bin = str(bin_dir / f"llvm-readelf{exe}")
    for tool in (clang_bin, ar_bin, nm_bin, readelf_bin):
        if not Path(tool).is_file():
            raise PackError(f"required NDK tool not found: {tool}")

    env = sanitized_env(source_date_epoch)
    clang_ver_proc = run_cmd([clang_bin, "--version"], env)
    clang_version = clang_ver_proc.stdout.splitlines()[0].strip() if clang_ver_proc.stdout else ""

    triple = f"{spec['clang_prefix']}{min_api}"
    pack_dir = out_dir / target
    rt_dir = pack_dir / "runtime"
    lic_dir = pack_dir / "licenses"
    if pack_dir.exists():
        shutil.rmtree(pack_dir)
    rt_dir.mkdir(parents=True, exist_ok=True)
    lic_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="agni-android-rt-") as td:
        tmp = Path(td)
        prefix_flags = [
            f"-ffile-prefix-map={repo_root}=/agni-src",
            f"-ffile-prefix-map={tmp}=/agni-build",
            f"-ffile-prefix-map={ndk_root}=/agni-ndk",
            f"-fdebug-prefix-map={repo_root}=/agni-src",
            "-no-canonical-prefixes",
            "-fno-ident",
        ]
        common_flags = [
            f"--target={triple}",
            "-fPIC",
            "-ffunction-sections",
            "-fdata-sections",
            "-D__ANDROID_MIN_SDK_VERSION__=" + str(min_api),
            *spec["extra_flags"],
            *prefix_flags,
        ]

        # 1. Panic runtime variants (O0, O0_TRACE, O2, O2_TRACE).
        panic_src = repo_root / "runtime" / "panic.c"
        variants_manifest: dict[str, dict[str, Any]] = {}
        for var_name, opt, trace in DEFAULT_VARIANTS:
            obj = rt_dir / f"panic-{var_name}.o"
            run_cmd(
                [
                    clang_bin, *common_flags, f"-{opt}",
                    f"-DAGNI_TRACE_RESOURCES={trace}",
                    "-c", str(panic_src), "-o", str(obj),
                ],
                env,
            )
            check_elf64_header(obj.read_bytes(), spec["elf_machine"], obj.name)
            verify_no_textrel_or_local_exec_tls(readelf_bin, obj, env)
            verify_symbols_clean(nm_bin, obj, env)
            variants_manifest[var_name] = {
                "path": f"runtime/{obj.name}",
                "opt": opt,
                "trace": bool(trace),
                "pic": True,
                "sha256": sha256_file(obj),
                "bytes": obj.stat().st_size,
            }

        # 2. Android Bionic runtime shims archive (libagni_android_rt.a).
        shim_dir = tmp / "android"
        shim_dir.mkdir(parents=True, exist_ok=True)
        shim_objs: list[Path] = []
        shim_names: list[str] = []
        for shim in recipe["android_shims"]:
            src = repo_root / "runtime" / f"{shim}.c"
            if not src.is_file():
                raise PackError(f"Android shim source not found: {src}")
            obj = shim_dir / f"{shim}.o"
            extra = ["-DAGNI_ANDROID_HAS_LIBLOG=1"] if (shim == "android_log" and include_liblog) else []
            run_cmd(
                [
                    clang_bin, *common_flags, "-std=c11", "-O2",
                    "-Wall", "-Wextra", "-Werror", *extra,
                    "-c", str(src), "-o", str(obj),
                ],
                env,
            )
            check_elf64_header(obj.read_bytes(), spec["elf_machine"], obj.name)
            verify_no_textrel_or_local_exec_tls(readelf_bin, obj, env)
            shim_objs.append(obj)
            shim_names.append(obj.name)
        android_archive = rt_dir / "libagni_android_rt.a"
        run_cmd([ar_bin, "rcsD", str(android_archive), *(str(p) for p in shim_objs)], env)
        verify_ar_members(android_archive, spec["elf_machine"])
        verify_symbols_clean(nm_bin, android_archive, env)

        # Copy public shim header into runtime pack.
        shutil.copyfile(repo_root / "runtime" / "android_runtime.h", rt_dir / "android_runtime.h")

        # 3. Lazy builtins.a (int128, f16/bf16, LLVM libc / CORE-MATH math, os_random.o).
        builtins_dir = repo_root / "third_party" / "compiler-rt" / "builtins"
        libc_dir = repo_root / "third_party" / "llvm-libc"
        core_math_dir = repo_root / "third_party" / "core-math" / "src" / "binary64"
        math_src = repo_root / "runtime" / "math.cpp"
        random_src = repo_root / "runtime" / "os_random.c"

        int_dir = tmp / "int128"
        math_dir = tmp / "math"
        int_dir.mkdir(parents=True, exist_ok=True)
        math_dir.mkdir(parents=True, exist_ok=True)

        lazy_objs: list[Path] = []
        lazy_names: list[str] = []

        for helper in recipe["int128_sources"]:
            src = builtins_dir / f"{helper}.c"
            obj = int_dir / f"{helper}.o"
            run_cmd(
                [
                    clang_bin, *common_flags, "-O2", "-ffreestanding", "-fno-builtin",
                    "-DCOMPILER_RT_HAS_FLOAT16", "-DCOMPILER_RT_HAS_BFLOAT16",
                    "-c", str(src), "-o", str(obj),
                ],
                env,
            )
            lazy_objs.append(obj)
            lazy_names.append(obj.name)

        for name, kind in recipe["math_functions"]:
            if kind == 7:
                hdr = [f"-I{core_math_dir / name}", f"-Dcr_{name}=agni_math_{name}"]
            elif kind in (8, 9):
                hdr = []
            else:
                hdr = ["-include", f"shared/math/{name}.h"]
            # NDK defaults x86_64-linux-android to SSE4.2, which causes vendored llvm-libc to
            # include missing x86_64/nearest_integer.h; -mno-sse4.2 selects the portable generic
            # correctly-rounded implementation and keeps builtins.a generic-floor compatible.
            math_arch_flags = ["-mno-sse4.2"] if target == "android-x64" else []
            obj = math_dir / f"agni_math_{name}.o"
            run_cmd(
                [
                    clang_bin, "-x", "c++", *common_flags, *math_arch_flags,
                    "-std=c++17", "-O2", "-ffreestanding",
                    "-nostdinc++", "-fno-exceptions", "-fno-rtti",
                    "-fno-threadsafe-statics", "-fno-math-errno", "-ffp-contract=off",
                    "-U__linux__", "-U__APPLE__", "-U__MACH__",
                    "-DLIBC_FULL_BUILD", "-DLIBC_ERRNO_MODE=LIBC_ERRNO_MODE_UNDEFINED",
                    "-DLIBC_COPT_USE_C_ASSERT", "-DLIBC_ASSERT(x)=",
                    "-DLIBC_NAMESPACE=__agni_libc", "-DLIBC_MATH=0x2C",
                    f"-I{libc_dir}", f"-I{libc_dir / 'include'}",
                    *hdr,
                    f"-DAGNI_MATH_NAME={name}", f"-DAGNI_MATH_KIND={kind}",
                    "-c", str(math_src), "-o", str(obj),
                ],
                env,
            )
            lazy_objs.append(obj)
            lazy_names.append(obj.name)

        random_obj = tmp / "os_random.o"
        run_cmd(
            [
                clang_bin, *common_flags, "-O2", "-ffreestanding", "-fno-builtin",
                "-c", str(random_src), "-o", str(random_obj),
            ],
            env,
        )
        lazy_objs.append(random_obj)
        lazy_names.append(random_obj.name)

        builtins_archive = rt_dir / "builtins.a"
        run_cmd([ar_bin, "rcsD", str(builtins_archive), *(str(p) for p in lazy_objs)], env)
        verify_ar_members(builtins_archive, spec["elf_machine"])
        verify_symbols_clean(nm_bin, builtins_archive, env, check_math_no_libc=True)

    # 4. Licenses & NOTICE.txt.
    copied_licenses: list[str] = []
    for dst_name, rel_src in REQUIRED_LICENSE_FILES:
        src = repo_root / rel_src
        if src.is_file():
            dst = lic_dir / dst_name
            shutil.copyfile(src, dst)
            copied_licenses.append(f"licenses/{dst_name}")
    notice = [
        f"Agni Android Runtime Pack ({target} / {spec['abi']})",
        f"triple: {triple}",
        f"min_api: {min_api}",
        f"ndk_revision: {ndk_info['revision']}",
        f"elf_segment_align: {ELF_SEGMENT_ALIGN}",
        "",
        "Included third-party notices:",
        *(f"  - {p}" for p in sorted(copied_licenses)),
        "",
    ]
    (lic_dir / "NOTICE.txt").write_text("\n".join(notice), encoding="utf-8", newline="\n")

    # 5. Normalized deterministic inventory JSON.
    file_entries: list[dict[str, Any]] = []
    for p in sorted(pack_dir.rglob("*")):
        if p.is_file():
            rel = p.relative_to(pack_dir).as_posix()
            file_entries.append({
                "path": rel,
                "sha256": sha256_file(p),
                "bytes": p.stat().st_size,
            })

    manifest: dict[str, Any] = {
        "schema": SCHEMA_VERSION,
        "abi_version": ABI_VERSION,
        "target": target,
        "abi": spec["abi"],
        "triple": triple,
        "llvm_triple": spec["llvm_triple"],
        "calling_convention": spec["calling_convention"],
        "machine": spec["machine_name"],
        "elf_machine": spec["elf_machine"],
        "min_api": min_api,
        "pic": True,
        "elf_segment_align": ELF_SEGMENT_ALIGN,
        "ndk_revision": ndk_info["revision"],
        "ndk_digest": ndk_info["digest"],
        "clang_version": clang_version,
        "recipe_digest": recipe["recipe_digest"],
        "source_date_epoch": source_date_epoch,
        "required_system_libs": list(spec["required_system_libs"]),
        "variants": variants_manifest,
        "android_shims": {
            "path": "runtime/libagni_android_rt.a",
            "header": "runtime/android_runtime.h",
            "members": sorted(shim_names),
            "pic": True,
            "sha256": sha256_file(android_archive),
            "bytes": android_archive.stat().st_size,
        },
        "builtins": {
            "path": "runtime/builtins.a",
            "members": sorted(lazy_names),
            "pic": True,
            "sha256": sha256_file(builtins_archive),
            "bytes": builtins_archive.stat().st_size,
        },
        "licenses": sorted(["licenses/NOTICE.txt", *copied_licenses]),
        "files": file_entries,
    }
    manifest_path = pack_dir / "runtime-pack.json"
    manifest_path.write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    emit_target_sdk_manifests(pack_dir, manifest)
    return manifest_path


def emit_target_sdk_manifests(pack_dir: Path, manifest: dict[str, Any]) -> None:
    """Emit Agni TargetSdkManifest-compatible target-sdk.json + files.json alongside runtime-pack.json.

    Matches src/Target.cpp (m_Abi / m_LlvmTriple) and src/target/AndroidTarget.cpp
    (ValidateAndroidRuntimePackCompatibility) so `--target-sdk <pack_dir>` works directly.
    """
    target = manifest["target"]
    compiler_abi = "aapcs64" if target == "android-arm64" else "sysv"
    compiler_triple = "aarch64-linux-android" if target == "android-arm64" else "x86_64-linux-android"

    # Build files.json over every regular file except files.json itself (including runtime-pack.json & target-sdk.json).
    def write_files_json() -> str:
        entries: list[dict[str, Any]] = []
        for p in sorted(pack_dir.rglob("*")):
            if p.is_file() and p.name != "files.json":
                rel = p.relative_to(pack_dir).as_posix()
                entries.append({
                    "kind": "file",
                    "path": rel,
                    "sha256": sha256_file(p),
                    "size": p.stat().st_size,
                })
        inv = {"algorithm": "sha256", "files": entries, "schema": SCHEMA_VERSION}
        inv_path = pack_dir / "files.json"
        inv_path.write_text(json.dumps(inv, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
        return sha256_file(inv_path)

    variants_sdk = {
        name: {"path": v["path"], "pic": bool(v["pic"]), "sha256": v["sha256"]}
        for name, v in sorted(manifest["variants"].items())
    }
    sdk_manifest: dict[str, Any] = {
        "abi": compiler_abi,
        "builtins": {
            "path": manifest["builtins"]["path"],
            "pic": bool(manifest["builtins"]["pic"]),
            "sha256": manifest["builtins"]["sha256"],
        },
        "cpu": "generic",
        "id": f"agni-android-runtime-{target}-api{manifest['min_api']}",
        "includeRoots": ["runtime"],
        "interpreter": "",
        "inventory": "files.json",
        "libc": "bionic",
        "libraryRoots": ["runtime"],
        "minApi": int(manifest["min_api"]),
        "ndkRevision": manifest["ndk_revision"],
        "profile": target,
        "runtimeAbi": int(manifest["abi_version"]),
        "runtimeVariants": variants_sdk,
        "schema": SCHEMA_VERSION,
        "sysroot": "runtime",
        "triple": compiler_triple,
    }
    sdk_path = pack_dir / "target-sdk.json"
    sdk_path.write_text(json.dumps(sdk_manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    write_files_json()


def verify_pack(pack_dir: Path, *, ndk_root: Path | None = None, app_min_api: int | None = None) -> dict[str, Any]:
    manifest_path = pack_dir / "runtime-pack.json"
    if not manifest_path.is_file():
        raise PackError(f"missing runtime-pack.json in {pack_dir}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("schema") != SCHEMA_VERSION or manifest.get("abi_version") != ABI_VERSION:
        raise PackError("unsupported runtime-pack.json schema/abi_version")
    if manifest.get("pic") is not True:
        raise PackError("runtime pack is not PIC")
    if manifest.get("elf_segment_align") != ELF_SEGMENT_ALIGN:
        raise PackError(f"unexpected elf_segment_align: {manifest.get('elf_segment_align')}")
    target = manifest.get("target")
    if target not in TARGETS:
        raise PackError(f"unknown target in runtime pack: {target!r}")
    if app_min_api is not None:
        check_app_api_compatibility(manifest, app_min_api)

    expected_machine = TARGETS[target]["elf_machine"]
    actual_files = {
        p.relative_to(pack_dir).as_posix(): p
        for p in sorted(pack_dir.rglob("*"))
        if p.is_file() and p != manifest_path and p.name not in ("target-sdk.json", "files.json")
    }
    listed = set()
    for entry in manifest.get("files", []):
        rel = entry["path"]
        if rel not in actual_files:
            raise PackError(f"missing inventoried file: {rel}")
        p = actual_files[rel]
        if p.stat().st_size != entry["bytes"]:
            raise PackError(f"size mismatch for {rel}")
        if sha256_file(p) != entry["sha256"]:
            raise PackError(f"sha256 mismatch for {rel}")
        listed.add(rel)
    extras = sorted(set(actual_files) - listed)
    if extras:
        raise PackError(f"uninventoried file(s) in runtime pack: {extras}")

    for var_name, v in manifest["variants"].items():
        obj = pack_dir / v["path"]
        check_elf64_header(obj.read_bytes(), expected_machine, f"variant {var_name}")

    verify_ar_members(pack_dir / manifest["android_shims"]["path"], expected_machine)
    verify_ar_members(pack_dir / manifest["builtins"]["path"], expected_machine)

    if ndk_root is not None:
        host_dir = detect_ndk_host_dir(ndk_root)
        exe = ".exe" if os.name == "nt" else ""
        nm_bin = str(host_dir / "bin" / f"llvm-nm{exe}")
        readelf_bin = str(host_dir / "bin" / f"llvm-readelf{exe}")
        env = sanitized_env(DEFAULT_SOURCE_DATE_EPOCH)
        for v in manifest["variants"].values():
            p = pack_dir / v["path"]
            verify_no_textrel_or_local_exec_tls(readelf_bin, p, env)
            verify_symbols_clean(nm_bin, p, env)
        verify_symbols_clean(nm_bin, pack_dir / manifest["android_shims"]["path"], env)
        verify_symbols_clean(nm_bin, pack_dir / manifest["builtins"]["path"], env, check_math_no_libc=True)

    return manifest


def compare_packs(pack_a: Path, pack_b: Path) -> list[str]:
    ma = json.loads((pack_a / "runtime-pack.json").read_text(encoding="utf-8"))
    mb = json.loads((pack_b / "runtime-pack.json").read_text(encoding="utf-8"))
    diffs: list[str] = []
    if ma != mb:
        fa = {e["path"]: e["sha256"] for e in ma.get("files", [])}
        fb = {e["path"]: e["sha256"] for e in mb.get("files", [])}
        for key in sorted(set(fa) | set(fb)):
            if fa.get(key) != fb.get(key):
                diffs.append(f"file digest mismatch: {key}: {fa.get(key)} != {fb.get(key)}")
        for key in sorted(set(ma) | set(mb)):
            if key != "files" and ma.get(key) != mb.get(key):
                diffs.append(f"manifest field mismatch: {key}")
    return diffs


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Build deterministic PIC Android runtime pack(s)")
    p_build.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[3])
    p_build.add_argument("--ndk", type=Path, required=True, help="Path to pinned Android NDK root")
    p_build.add_argument("--out", type=Path, required=True, help="Output root directory")
    p_build.add_argument("--target", action="append", choices=tuple(TARGETS), help="Target(s) to build (default: both)")
    p_build.add_argument("--min-api", type=int, default=DEFAULT_MIN_API)
    p_build.add_argument("--source-date-epoch", type=int, default=DEFAULT_SOURCE_DATE_EPOCH)

    p_verify = sub.add_parser("verify", help="Verify an Android runtime pack directory")
    p_verify.add_argument("pack_dir", type=Path)
    p_verify.add_argument("--ndk", type=Path, default=None)
    p_verify.add_argument("--app-min-api", type=int, default=None)

    p_cmp = sub.add_parser("compare", help="Compare two runtime packs for bit-for-bit determinism")
    p_cmp.add_argument("pack_a", type=Path)
    p_cmp.add_argument("pack_b", type=Path)

    args = parser.parse_args(argv)
    try:
        if args.cmd == "build":
            targets = args.target or list(TARGETS)
            results = []
            for t in targets:
                mp = build_pack_for_target(
                    repo_root=args.repo_root.resolve(),
                    ndk_root=args.ndk.resolve(),
                    out_dir=args.out.resolve(),
                    target=t,
                    min_api=args.min_api,
                    source_date_epoch=args.source_date_epoch,
                )
                results.append(str(mp))
            print(json.dumps({"ok": True, "manifests": results}, indent=2))
            return 0
        if args.cmd == "verify":
            m = verify_pack(
                args.pack_dir.resolve(),
                ndk_root=args.ndk.resolve() if args.ndk else None,
                app_min_api=args.app_min_api,
            )
            print(json.dumps({"ok": True, "target": m["target"], "min_api": m["min_api"], "files": len(m["files"])}))
            return 0
        if args.cmd == "compare":
            diffs = compare_packs(args.pack_a.resolve(), args.pack_b.resolve())
            if diffs:
                print(json.dumps({"ok": False, "diffs": diffs}, indent=2))
                return 1
            print(json.dumps({"ok": True, "deterministic": True}))
            return 0
    except PackError as exc:
        print(json.dumps({"ok": False, "error": str(exc)}), file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    sys.exit(main())

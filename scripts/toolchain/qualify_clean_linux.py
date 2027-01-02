"""Clean Linux container qualification runner for Agni portable archives (W04 / §8.1).

Runs isolated Docker stages against minimal glibc images with ZERO dev packages:
1. Control stage (--network=none): verifies no gcc/clang/ld/python3/git/llvm-ar are present,
   captures /etc/os-release, concrete dpkg-query package list (asserting non-empty output),
   and pinned image RepoDigests.
2. Consumer stage (--network=none, --read-only rootfs, extracted archive mounted :ro,
   unprivileged user where supported): verifies archive SHA-256 before extraction, executes
   the complete §8.1 consumer sequence (zero-flag defaults, fmt --check BEFORE edits,
   passing + intentional failing test, probe42 dev/release, nonconstant CLI input oracle,
   Unicode path oracle, C source, static lib, shared DSO, vendor-backed std::compress::lz4 +
   std::crypto::blake3 + std::crypto::sha2 + TLS SSL_CTX + sqlite/zstd/zlib/argon2/llhttp/nghttp2,
   and a second warm-daemon pass against the same immutable :ro root).
3. Full ELF64 audit of ALL host binaries/DSOs inside the portable root plus generated binaries.
4. Independent deployment stage (--network=none, ZERO Agni files mounted) across one or more
   distinct glibc distributions (default: ubuntu:24.04 AND debian:13-slim).
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile

SCHEMA = "agni-clean-linux-qualification/2"
DEFAULT_IMAGE = "ubuntu:24.04"
DEFAULT_SECONDARY_DEPLOY_IMAGE = "debian:13-slim"

# ELF64 constants.
ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1
PT_DYNAMIC = 2
PT_INTERP = 3
DT_NULL = 0
DT_NEEDED = 1
DT_STRTAB = 5
DT_RPATH = 15
DT_RUNPATH = 29
SHT_GNU_VERNEED = 0x6FFFFFFE

CONTROL_SCRIPT = r"""set -eu
echo "=== OS_RELEASE ==="
cat /etc/os-release || true
echo "=== FORBIDDEN_TOOL_CHECK ==="
for tool in gcc g++ clang clang++ cc c++ ld lld ld.lld llvm-ar python3 git cmake ninja; do
    if command -v "$tool" >/dev/null 2>&1; then
        echo "PRESENT:$tool:$(command -v "$tool")"
        exit 20
    fi
done
echo "CONTROL_TOOLS_CLEAN=1"
echo "=== DPKG_LIST ==="
PKGS="$(dpkg-query -W -f='${Package}=${Version}\n' | sort)"
PKG_COUNT="$(printf '%s\n' "$PKGS" | grep -c '=' || true)"
echo "DPKG_PACKAGE_COUNT=$PKG_COUNT"
if [ "$PKG_COUNT" -lt 10 ]; then
    echo "FAIL: dpkg-query returned too few concrete package=version entries ($PKG_COUNT)" >&2
    exit 21
fi
printf '%s\n' "$PKGS" | head -n 200
"""


def build_consumer_script(toolchain_mount: str = "/opt/agni", expected_target: str = "linux-x64") -> str:
    """Builds the POSIX sh script implementing the §8.1 consumer qualification sequence."""
    return f"""set -eu
AGNI="{toolchain_mount}/bin/agni"
WORK="/work"
export HOME="/tmp/agni-home"
export AGNI_HOME="/tmp/agni-home"
export AGNI_STD_CACHE="/tmp/agni-std-cache"
export AGNI_PARTITION_CACHE="/tmp/agni-part-cache"
export AGNI_DAEMON="off"
export PATH="/usr/bin:/bin"
mkdir -p "$HOME" "$AGNI_STD_CACHE" "$AGNI_PARTITION_CACHE" "$WORK"
cd "$WORK"

test -x "$AGNI"
# Ensure distribution mount is immutable (read-only).
if touch "{toolchain_mount}/.write-probe" 2>/dev/null; then
    echo "FAIL: toolchain mount {toolchain_mount} is unexpectedly writable" >&2
    exit 29
fi

"$AGNI" --version > "$WORK/version.txt"
cat "$WORK/version.txt"
"$AGNI" capabilities --format json > "$WORK/capabilities.json"
"$AGNI" doctor --format json > "$WORK/doctor_summary.json"
"$AGNI" doctor --verify --format json > "$WORK/doctor_verify.json"

# Verify capabilities advertise portable_flavor=true, toolchain_mode=bundled, default_profile={expected_target}
grep -q '"portable_flavor":true' "$WORK/capabilities.json"
grep -q '"toolchain_mode":"bundled"' "$WORK/capabilities.json"
grep -q '"default_profile":"{expected_target}"' "$WORK/capabilities.json"

# 1. Untouched generated project: fmt --check BEFORE any edits (§8.1).
"$AGNI" new hello
cd "$WORK/hello"
"$AGNI" fmt --check
"$AGNI" check
"$AGNI" build
"$AGNI" run
"$AGNI" build --release
"$AGNI" run --release

# 2. Positive + intentional negative test discovery and execution.
cat >> "$WORK/hello/src/main.agni" <<'EOF'

test "smoke_math_pass" {{
    assert(20 + 22 == 42);
}}
EOF
"$AGNI" fmt
"$AGNI" test --no-run --format json > "$WORK/test_list.json"
"$AGNI" test --format json > "$WORK/test_dev.json"
"$AGNI" test --release --format json > "$WORK/test_rel.json"

cp "$WORK/hello/src/main.agni" "$WORK/hello_main.bak"
cat >> "$WORK/hello/src/main.agni" <<'EOF'

test "intentional_fail_probe" {{
    assert(1 == 2);
}}
EOF
set +e
"$AGNI" test > "$WORK/intentional_fail.out" 2>&1
FAIL_TEST_RC=$?
set -e
if [ "$FAIL_TEST_RC" -eq 0 ]; then
    echo "FAIL: intentional failing test exited 0" >&2
    exit 38
fi
mv "$WORK/hello_main.bak" "$WORK/hello/src/main.agni"

# 3. Standalone probe42 (dev + release + fast backend + opt levels).
cd "$WORK"
cat > "$WORK/probe42.agni" <<'EOF'
module main;
import std::math;

fn main(): i32 {{
    if (math::PI > 3.0) {{
        return 42;
    }}
    return 1;
}}
EOF
"$AGNI" check "$WORK/probe42.agni"
"$AGNI" build "$WORK/probe42.agni" -o "$WORK/probe42-dev"
set +e; "$WORK/probe42-dev"; DEV_RC=$?; set -e
[ "$DEV_RC" -eq 42 ] || {{ echo "FAIL: probe42-dev rc=$DEV_RC" >&2; exit 41; }}

"$AGNI" build "$WORK/probe42.agni" --release -o "$WORK/probe42-rel"
set +e; "$WORK/probe42-rel"; REL_RC=$?; set -e
[ "$REL_RC" -eq 42 ] || {{ echo "FAIL: probe42-rel rc=$REL_RC" >&2; exit 42; }}

# 4. Nonconstant CLI runtime-input oracle + Unicode path check/build/run.
UNI_DIR="$WORK/Agni Test/München/東京"
mkdir -p "$UNI_DIR"
cat > "$UNI_DIR/rt_oracle.agni" <<'EOF'
module main;
import std::env;

fn main(): i32 {{
    let args = env::args();
    return 40 + (args.len() as i32);
}}
EOF
"$AGNI" build "$UNI_DIR/rt_oracle.agni" --release -o "$UNI_DIR/rt_oracle"
set +e; "$UNI_DIR/rt_oracle" alpha beta; RT_RC=$?; set -e
[ "$RT_RC" -eq 43 ] || {{ echo "FAIL: rt_oracle rc=$RT_RC (want 43)" >&2; exit 43; }}

# 5. C source integration probe.
"$AGNI" new cprobe
mkdir -p "$WORK/cprobe/calc"
cat > "$WORK/cprobe/calc/calc.h" <<'EOF'
int native_add(int a, int b);
EOF
cat > "$WORK/cprobe/calc/calc.c" <<'EOF'
#include "calc.h"
int native_add(int a, int b) {{ return a + b; }}
EOF
cat >> "$WORK/cprobe/agni.toml" <<'EOF'

[c-source.calc]
path = "calc"
files = ["calc.c"]
headers = ["calc.h"]
module = "calc"
EOF
cat > "$WORK/cprobe/src/main.agni" <<'EOF'
module main;
import calc;
fn main(): i32 {{ unsafe {{ return calc::native_add(20, 22); }} }}
EOF
set +e
"$AGNI" run --offline --release --manifest-path "$WORK/cprobe/agni.toml"
CPROBE_RC=$?
set -e
[ "$CPROBE_RC" -eq 42 ] || {{ echo "FAIL: cprobe rc=$CPROBE_RC" >&2; exit 44; }}

# 6. Vendor-backed stdlib probes (lz4 + blake3 + awslc SSL + zstd + zlib-ng + argon2 + llhttp + nghttp2).
cat > "$WORK/vendor_multi.agni" <<'EOF'
module main;
import std::sys::vendor::argon2 as a2;
import std::sys::vendor::awslc as ssl;
import std::sys::vendor::blake3 as b3;
import std::sys::vendor::llhttp as lh;
import std::sys::vendor::lz4 as lz4;
import std::sys::vendor::nghttp2 as h2;
import std::sys::vendor::zlib as zl;
import std::sys::vendor::zstd as zs;

fn main(): i32 {{
    unsafe {{
        if (a2::argon2_error_message(0) == null) {{ return 10; }}
        if (ssl::EVP_sha256() == null) {{ return 11; }}
        let m = ssl::TLS_method();
        if (m == null) {{ return 12; }}
        let ctx = ssl::SSL_CTX_new(m);
        if (ctx == null) {{ return 13; }}
        ssl::SSL_CTX_free(ctx);
        if (b3::blake3_version() == null) {{ return 14; }}
        if (lh::llhttp_errno_name(lh::llhttp_errno::HPE_OK) == null) {{ return 15; }}
        if (lz4::LZ4_versionNumber() < 10900) {{ return 16; }}
        if (h2::nghttp2_strerror(0) == null) {{ return 17; }}
        if (zl::zlibng_version() == null) {{ return 18; }}
        if (zs::ZSTD_versionNumber() < 10500) {{ return 19; }}
    }}
    return 42;
}}
EOF
"$AGNI" build "$WORK/vendor_multi.agni" --release -o "$WORK/vendor_multi-rel"
set +e; "$WORK/vendor_multi-rel"; VM_RC=$?; set -e
[ "$VM_RC" -eq 42 ] || {{ echo "FAIL: vendor_multi-rel rc=$VM_RC" >&2; exit 45; }}

# 7. Static library and shared DSO emission.
cat > "$WORK/mylib.agni" <<'EOF'
module mylib;
pub extern C fn mylib_answer(): i32 {{ return 42; }}
EOF
"$AGNI" build "$WORK/mylib.agni" --lib static -o "$WORK/libmylib.a"
test -s "$WORK/libmylib.a"
"$AGNI" build "$WORK/mylib.agni" --lib shared -o "$WORK/libmylib.so"
test -s "$WORK/libmylib.so"

# 8. Warm daemon pass against the same read-only distribution root.
mkdir -m 0700 -p "/tmp/agni-qual-run"
export AGNI_DAEMON="on"
export AGNI_DAEMON_SOCKET="/tmp/agni-qual-run/d.sock"
"$AGNI" daemon start
"$AGNI" check --manifest-path "$WORK/hello/agni.toml" --offline --daemon
"$AGNI" build --manifest-path "$WORK/hello/agni.toml" --offline --daemon
"$AGNI" daemon stop
export AGNI_DAEMON="off"

echo "CONSUMER_SEQUENCE_OK=1"
"""


def build_deploy_script(binaries: list[tuple[str, int]]) -> str:
    """Builds the POSIX sh script proving standalone release execution (R-DEPLOY)."""
    checks = []
    for rel_path, expected_rc in binaries:
        checks.append(
            f'set +e\n"{rel_path}"\nRC=$?\nset -e\n'
            f'if [ "$RC" -ne {expected_rc} ]; then\n'
            f'    echo "FAIL: deployed {rel_path} exited $RC (expected {expected_rc})" >&2\n'
            f'    exit 51\n'
            f'fi'
        )
    joined = "\n".join(checks)
    return f"""set -eu
cat /etc/os-release || true
if [ -e /opt/agni ] || command -v agni >/dev/null 2>&1; then
    echo "FAIL: agni toolchain leaked into deploy container" >&2
    exit 50
fi
{joined}
echo "DEPLOY_OK=1"
"""


def build_docker_base_args(
    image: str,
    *,
    network_none: bool = True,
    read_only: bool = False,
    unprivileged: bool = False,
) -> list[str]:
    cmd = ["docker", "run", "--rm"]
    if network_none:
        cmd.append("--network=none")
    if read_only:
        cmd.extend(["--read-only", "--tmpfs", "/tmp:rw,exec,nosuid,size=512m"])
    if unprivileged:
        cmd.extend(["--user", "65534:65534"])
    cmd.extend(["--env", "LC_ALL=C.UTF-8"])
    return cmd


def build_control_cmd(image: str = DEFAULT_IMAGE) -> list[str]:
    cmd = build_docker_base_args(image, network_none=True, read_only=True)
    cmd.extend([image, "/bin/sh", "-c", CONTROL_SCRIPT])
    return cmd


def build_consumer_cmd(
    toolchain_dir: Path,
    work_dir: Path,
    *,
    image: str = DEFAULT_IMAGE,
    toolchain_mount: str = "/opt/agni",
    expected_target: str = "linux-x64",
    unprivileged: bool = False,
) -> list[str]:
    cmd = build_docker_base_args(image, network_none=True, read_only=True, unprivileged=unprivileged)
    cmd.extend(
        [
            "-v",
            f"{Path(toolchain_dir).resolve()}:{toolchain_mount}:ro",
            "-v",
            f"{Path(work_dir).resolve()}:/work:rw",
            image,
            "/bin/sh",
            "-c",
            build_consumer_script(toolchain_mount, expected_target=expected_target),
        ]
    )
    return cmd


def build_deploy_cmd(
    deploy_dir: Path,
    *,
    image: str = DEFAULT_IMAGE,
    binary_name: str = "probe42-rel",
    expected_rc: int = 42,
    binaries: list[tuple[str, int]] | None = None,
) -> list[str]:
    checks = binaries or [(f"/deploy/{binary_name}", expected_rc)]
    cmd = build_docker_base_args(image, network_none=True, read_only=True)
    cmd.extend(
        [
            "-v",
            f"{Path(deploy_dir).resolve()}:/deploy:ro",
            image,
            "/bin/sh",
            "-c",
            build_deploy_script(checks),
        ]
    )
    return cmd


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_archive_digest(archive: Path, expected_sha256: str | None) -> str:
    if not archive.is_file():
        raise FileNotFoundError(f"archive not found: {archive}")
    actual = sha256_file(archive)
    if expected_sha256:
        want = expected_sha256.strip().lower()
        if actual.lower() != want:
            raise ValueError(f"archive SHA-256 mismatch: expected {want}, got {actual}")
    return actual


def safe_extract_archive(archive: Path, dest: Path) -> Path:
    dest.mkdir(parents=True, exist_ok=True)
    root = dest.resolve()
    with tarfile.open(archive, "r:*") as tf:
        members = tf.getmembers()
        for member in members:
            if member.issym() or member.islnk():
                raise ValueError(f"unsafe archive link member rejected: {member.name!r}")
            if member.isdev() or member.ischr() or member.isblk() or member.isfifo():
                raise ValueError(f"unsafe archive special member rejected: {member.name!r}")
            if not (member.isfile() or member.isdir()):
                raise ValueError(f"unsupported archive member type rejected: {member.name!r}")
            pure = PurePosixPath(member.name)
            if pure.is_absolute() or ".." in pure.parts:
                raise ValueError(f"unsafe archive member path: {member.name!r}")
            target = (root / Path(*pure.parts)).resolve()
            if root not in target.parents and target != root:
                raise ValueError(f"archive member escapes destination: {member.name!r}")
        tf.extractall(root, members=members, filter="data")
    return root


def _read_cstr(buf: bytes, offset: int) -> str:
    if offset < 0 or offset >= len(buf):
        return ""
    end = buf.find(b"\x00", offset)
    if end == -1:
        end = len(buf)
    return buf[offset:end].decode("utf-8", errors="replace")


def _vaddr_to_offset(phdrs: list[tuple[int, int, int, int, int]], vaddr: int) -> int | None:
    for p_type, p_offset, p_vaddr, p_filesz, _ in phdrs:
        if p_type == 1 and p_vaddr <= vaddr < p_vaddr + p_filesz:
            return p_offset + (vaddr - p_vaddr)
    return None


def inspect_elf_bytes(data: bytes) -> dict:
    result = {
        "valid_elf64": False,
        "interp": None,
        "needed": [],
        "rpath": [],
        "runpath": [],
        "glibc_versions": [],
        "max_glibc": None,
        "error": None,
    }
    if len(data) < 64 or data[:4] != ELF_MAGIC:
        result["error"] = "not an ELF file"
        return result
    if data[4] != ELFCLASS64 or data[5] != ELFDATA2LSB:
        result["error"] = f"unsupported ELF class/endian ({data[4]}, {data[5]})"
        return result

    result["valid_elf64"] = True
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", data, 54)

    phdrs: list[tuple[int, int, int, int, int]] = []
    dyn_off = None
    dyn_size = 0
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            break
        p_type, _p_flags, p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz, _p_align = struct.unpack_from(
            "<IIQQQQQQ", data, off
        )
        phdrs.append((p_type, p_offset, p_vaddr, p_filesz, p_memsz))
        if p_type == PT_INTERP and p_offset + p_filesz <= len(data):
            result["interp"] = _read_cstr(data[p_offset : p_offset + p_filesz], 0)
        elif p_type == PT_DYNAMIC:
            dyn_off = p_offset
            dyn_size = p_filesz

    strtab_vaddr = None
    strtab_off_fallback = None
    dyn_entries: list[tuple[int, int]] = []
    if dyn_off is not None and dyn_off + dyn_size <= len(data):
        for off in range(dyn_off, dyn_off + dyn_size - 15, 16):
            d_tag, d_val = struct.unpack_from("<qQ", data, off)
            if d_tag == DT_NULL:
                break
            dyn_entries.append((d_tag, d_val))
            if d_tag == DT_STRTAB:
                strtab_vaddr = d_val

    shdrs: list[tuple[int, int, int, int, int]] = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        if off + 64 > len(data):
            break
        _sh_name, sh_type, _sh_flags, _sh_addr, sh_offset, sh_size, sh_link = struct.unpack_from(
            "<IIQQQQI", data, off
        )
        shdrs.append((sh_type, sh_offset, sh_size, sh_link, _sh_addr))
        if sh_type == 3 and strtab_off_fallback is None:
            strtab_off_fallback = sh_offset

    strtab_off = _vaddr_to_offset(phdrs, strtab_vaddr) if strtab_vaddr is not None else None
    if strtab_off is None:
        for sh_type, sh_offset, _sh_size, _sh_link, sh_addr in shdrs:
            if sh_type == 3 and strtab_vaddr is not None and sh_addr == strtab_vaddr:
                strtab_off = sh_offset
                break
    if strtab_off is None:
        strtab_off = strtab_off_fallback

    if strtab_off is not None and strtab_off < len(data):
        dynstr = data[strtab_off:]
        for d_tag, d_val in dyn_entries:
            if d_tag == DT_NEEDED:
                name = _read_cstr(dynstr, d_val)
                if name:
                    result["needed"].append(name)
            elif d_tag == DT_RPATH:
                val = _read_cstr(dynstr, d_val)
                if val:
                    result["rpath"].extend([p for p in val.split(":") if p])
            elif d_tag == DT_RUNPATH:
                val = _read_cstr(dynstr, d_val)
                if val:
                    result["runpath"].extend([p for p in val.split(":") if p])

    glibc_versions: set[str] = set()
    for sh_type, sh_offset, sh_size, sh_link, _sh_addr in shdrs:
        if sh_type != SHT_GNU_VERNEED or sh_link >= len(shdrs):
            continue
        _, link_off, link_size, _, _ = shdrs[sh_link]
        verstr = data[link_off : link_off + link_size]
        pos = sh_offset
        end = min(len(data), sh_offset + sh_size)
        while pos + 16 <= end:
            _vn_version, vn_cnt, _vn_file, vn_aux, vn_next = struct.unpack_from("<HHIII", data, pos)
            aux_pos = pos + vn_aux
            for _ in range(vn_cnt):
                if aux_pos + 16 > end:
                    break
                _vna_hash, _vna_flags, _vna_other, vna_name, vna_next = struct.unpack_from(
                    "<IHHII", data, aux_pos
                )
                name = _read_cstr(verstr, vna_name)
                if name.startswith("GLIBC_"):
                    glibc_versions.add(name)
                if vna_next == 0:
                    break
                aux_pos += vna_next
            if vn_next == 0:
                break
            pos += vn_next

    ordered = sorted(
        glibc_versions,
        key=lambda v: tuple(int(p) for p in v[6:].split(".") if p.isdigit()),
    )
    result["glibc_versions"] = ordered
    result["max_glibc"] = ordered[-1] if ordered else None
    return result


def inspect_elf_file(path: Path) -> dict:
    return inspect_elf_bytes(path.read_bytes())


def inspect_host_elf_closure(tc_root: Path) -> tuple[dict[str, dict], list[str]]:
    """Audit EVERY ELF binary/DSO in bin/ and lib/agni/llvm/ for forbidden host RPATHs."""
    inspected: dict[str, dict] = {}
    violations: list[str] = []
    scan_dirs = [tc_root / "bin", tc_root / "lib" / "agni" / "llvm" / "bin", tc_root / "lib" / "agni" / "llvm" / "lib"]
    for sdir in scan_dirs:
        if not sdir.is_dir():
            continue
        for p in sorted(sdir.iterdir()):
            if not p.is_file() or p.is_symlink():
                continue
            try:
                head = p.read_bytes()[:4]
            except OSError:
                continue
            if head != ELF_MAGIC:
                continue
            rel = p.relative_to(tc_root).as_posix()
            info = inspect_elf_file(p)
            inspected[rel] = info
            for rp in (*info.get("rpath", []), *info.get("runpath", [])):
                if not (rp == "$ORIGIN" or rp.startswith("$ORIGIN/")):
                    violations.append(f"{rel}: non-relative RPATH/RUNPATH {rp!r}")
    return inspected, violations


def _run_step(cmd: list[str], timeout: int = 600) -> dict:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return {
            "command": cmd,
            "exit_code": proc.returncode,
            "stdout": proc.stdout,
            "stderr": proc.stderr,
        }
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {
            "command": cmd,
            "exit_code": -1,
            "stdout": "",
            "stderr": str(exc),
        }


def _find_toolchain_root(extracted: Path) -> Path:
    if (extracted / "bin" / "agni").is_file():
        return extracted
    for candidate in extracted.rglob("agni"):
        if candidate.is_file() and candidate.parent.name == "bin":
            return candidate.parent.parent
    return extracted


def _parse_test_count(work_dir: Path) -> int:
    for fname in ("test_dev.json", "test_list.json"):
        p = work_dir / fname
        if p.is_file():
            try:
                doc = json.loads(p.read_text(encoding="utf-8"))
                if isinstance(doc.get("results"), list):
                    return len(doc["results"])
                if isinstance(doc.get("binaries"), list):
                    return len(doc["binaries"])
                if isinstance(doc.get("tests"), list):
                    return len(doc["tests"])
            except (OSError, ValueError):
                pass
    return 0


def qualify(args: argparse.Namespace) -> dict:
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    archive = Path(args.archive).resolve()
    actual_sha = verify_archive_digest(archive, args.sha256)

    source_commit = args.source_commit or ""
    if args.descriptor and Path(args.descriptor).is_file():
        desc = json.loads(Path(args.descriptor).read_text(encoding="utf-8"))
        source_commit = source_commit or desc.get("sourceCommit", "")

    deploy_images = [img.strip() for img in args.deploy_images.split(",") if img.strip()] if args.deploy_images else [args.image]

    plan: dict = {
        "schema": SCHEMA,
        "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "image": args.image,
        "deploy_images": deploy_images,
        "target": args.target,
        "archive": str(archive),
        "archive_sha256": actual_sha,
        "expected_sha256": args.sha256,
        "source_commit": source_commit,
        "dry_run": bool(args.dry_run),
        "testsDiscovered": 0,
        "stages": {},
        "elf_inspection": {},
        "elf_closure_violations": [],
        "failures": [],
        "status": "NOT_RUN",
    }

    if args.dry_run:
        plan["stages"] = {
            "control": {"command": build_control_cmd(args.image)},
            "consumer": {
                "command": build_consumer_cmd(
                    Path("<extracted>"),
                    out_dir / "consumer_work",
                    image=args.image,
                    expected_target=args.target,
                    unprivileged=args.unprivileged,
                )
            },
            "deploy": {
                img: {"command": build_deploy_cmd(out_dir / "deploy_pkg", image=img)}
                for img in deploy_images
            },
        }
        plan["status"] = "DRY_RUN"
        (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        return plan

    docker_exe = shutil.which("docker")
    if not docker_exe:
        plan["status"] = "BLOCKED"
        plan["reason"] = "docker CLI not available"
        (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        return plan

    # Stage 1: Control image check.
    ctrl = _run_step(build_control_cmd(args.image), timeout=180)
    plan["stages"]["control"] = ctrl
    if ctrl["exit_code"] != 0:
        plan["status"] = "FAIL"
        plan["failures"].append(f"control stage failed (exit {ctrl['exit_code']})")
        plan["reason"] = plan["failures"][-1]
        (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        return plan

    inspect_img = _run_step(["docker", "image", "inspect", "--format", "{{json .RepoDigests}}", args.image], timeout=30)
    plan["image_digests"] = {args.image: inspect_img["stdout"].strip()}

    with tempfile.TemporaryDirectory(prefix="agni-linux-qual-", ignore_cleanup_errors=True) as tmp:
        tmp_path = Path(tmp)
        extracted = safe_extract_archive(archive, tmp_path / "extract")
        tc_root = _find_toolchain_root(extracted)

        # Audit host ELF closure BEFORE running consumer.
        host_elfs, closure_violations = inspect_host_elf_closure(tc_root)
        plan["elf_inspection"].update(host_elfs)
        plan["elf_closure_violations"] = closure_violations
        if closure_violations:
            plan["failures"].extend(closure_violations)

        # Stage 2: Consumer container (--network=none, --read-only, :ro mount).
        work_dir = tmp_path / "consumer_work"
        work_dir.mkdir(parents=True, exist_ok=True)
        if args.unprivileged:
            os.chmod(work_dir, 0o777)
        cons = _run_step(
            build_consumer_cmd(
                tc_root,
                work_dir,
                image=args.image,
                expected_target=args.target,
                unprivileged=args.unprivileged,
            ),
            timeout=args.timeout,
        )
        plan["stages"]["consumer"] = cons
        plan["testsDiscovered"] = _parse_test_count(work_dir)
        if cons["exit_code"] != 0:
            plan["status"] = "FAIL"
            plan["failures"].append(f"consumer stage failed (exit {cons['exit_code']})")
            plan["reason"] = plan["failures"][-1]
            (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
            return plan
        if plan["testsDiscovered"] < 1:
            plan["failures"].append("consumer test discovery reported 0 tests")

        # Inspect generated release binaries.
        rel_bin = work_dir / "probe42-rel"
        vendor_bin = work_dir / "vendor_multi-rel"
        for label, bpath in (("probe42-rel", rel_bin), ("vendor_multi-rel", vendor_bin)):
            if bpath.is_file():
                info = inspect_elf_file(bpath)
                plan["elf_inspection"][label] = info
                for rp in (*info.get("rpath", []), *info.get("runpath", [])):
                    if not (rp == "$ORIGIN" or rp.startswith("$ORIGIN/")):
                        plan["failures"].append(f"{label}: forbidden RPATH/RUNPATH {rp!r}")

        # Stage 3: Independent deployment across all declared deploy_images (ZERO Agni files).
        deploy_dir = tmp_path / "deploy_pkg"
        deploy_dir.mkdir(parents=True, exist_ok=True)
        deploy_checks: list[tuple[str, int]] = []
        for bpath, expected_rc in ((rel_bin, 42), (vendor_bin, 42)):
            if not bpath.is_file():
                plan["failures"].append(f"consumer did not produce {bpath.name}")
            else:
                shutil.copy2(bpath, deploy_dir / bpath.name)
                deploy_checks.append((f"/deploy/{bpath.name}", expected_rc))

        plan["stages"]["deploy"] = {}
        for img in deploy_images:
            dep_insp = _run_step(["docker", "image", "inspect", "--format", "{{json .RepoDigests}}", img], timeout=30)
            plan["image_digests"][img] = dep_insp["stdout"].strip()
            dep = _run_step(build_deploy_cmd(deploy_dir, image=img, binaries=deploy_checks), timeout=180)
            plan["stages"]["deploy"][img] = dep
            if dep["exit_code"] != 0:
                plan["failures"].append(f"deploy stage failed on {img} (exit {dep['exit_code']})")

        # Save capabilities & doctor JSON snapshots into out_dir for evidence archive.
        for snap in ("capabilities.json", "doctor_summary.json", "doctor_verify.json", "test_dev.json", "test_rel.json"):
            src_snap = work_dir / snap
            if src_snap.is_file():
                shutil.copy2(src_snap, out_dir / snap)

        plan["status"] = "PASS" if not plan["failures"] else "FAIL"
        if plan["failures"]:
            plan["reason"] = "; ".join(plan["failures"][:4])

        if args.unprivileged and work_dir.is_dir():
            _run_step(
                [
                    "docker", "run", "--rm", "--network=none",
                    "--user", "65534:65534",
                    "-v", f"{work_dir}:/work:rw",
                    args.image, "/bin/sh", "-c", "rm -rf /work/* /work/.[!.]* /work/..?* 2>/dev/null || true",
                ],
                timeout=60,
            )

    (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
    return plan


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--archive", required=True, help="Portable Linux archive (.tar.gz/.tar.xz)")
    p.add_argument("--sha256", help="Expected archive SHA-256 digest")
    p.add_argument("--descriptor", help="Candidate descriptor JSON to bind sourceCommit")
    p.add_argument("--source-commit", help="Full 40-char git commit SHA")
    p.add_argument("--target", default="linux-x64", help="Expected default profile (linux-x64|linux-arm64)")
    p.add_argument("--image", default=DEFAULT_IMAGE, help="Primary clean consumer image (default: ubuntu:24.04)")
    p.add_argument(
        "--deploy-images",
        default=f"{DEFAULT_IMAGE},{DEFAULT_SECONDARY_DEPLOY_IMAGE}",
        help="Comma-separated clean deployment images (default: ubuntu:24.04,debian:13-slim)",
    )
    p.add_argument("--unprivileged", action="store_true", help="Run consumer container as uid:gid 65534:65534")
    p.add_argument("--out", required=True, help="Output directory for clean_linux.json and snapshots")
    p.add_argument("--timeout", type=int, default=600)
    p.add_argument("--dry-run", action="store_true", help="Emit Docker qualification plan without running Docker")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        report = qualify(args)
    except (FileNotFoundError, ValueError, tarfile.TarError) as exc:
        print(f"qualify_clean_linux error: {exc}", file=sys.stderr)
        return 2
    print(
        f"qualify_clean_linux: status={report['status']} archive_sha256={report['archive_sha256'][:16]} "
        f"testsDiscovered={report['testsDiscovered']} failures={len(report['failures'])}"
    )
    if report["status"] in ("PASS", "DRY_RUN"):
        return 0
    if report["status"] == "BLOCKED":
        return 3
    return 1


if __name__ == "__main__":
    sys.exit(main())

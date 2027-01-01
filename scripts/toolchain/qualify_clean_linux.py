"""Clean Linux container qualification runner for Agni portable archives (§8.2, Phase 12).

Runs three isolated Docker stages using minimal ubuntu:24.04 with ZERO dev packages:
1. Control stage (--network=none): verifies no gcc/clang/ld/python3/git/llvm-ar are present,
   captures /etc/os-release, installed package list, and image digest.
2. Consumer stage (--network=none, extracted archive mounted read-only): verifies archive
   SHA-256 digest before extraction, executes the §8.2 minimum executable test sequence
   (--version, capabilities, doctor --verify, new, fmt --check, check, build, run,
   build --release, run --release, test, exit-42 std::math probe, C-source/C-import probe).
3. Deployment stage (--network=none, ZERO Agni files mounted): copies ONLY the built release
   binary into a second clean ubuntu:24.04 container to prove independent deployment (R-DEPLOY).

Also includes a pure-Python ELF64 inspector reading PT_INTERP, DT_NEEDED, DT_RUNPATH,
DT_RPATH, and GLIBC_* version requirements directly from binary bytes.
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

SCHEMA = "agni-clean-linux-qualification/1"
DEFAULT_IMAGE = "ubuntu:24.04"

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
echo "=== DPKG_COUNT ==="
dpkg-query -W -f='${Package}=${Version}\n' | sort | head -n 200
"""


def build_consumer_script(toolchain_mount: str = "/opt/agni") -> str:
    """Builds the POSIX sh script implementing the §8.2 minimum executable test sequence."""
    return f"""set -eu
AGNI="{toolchain_mount}/bin/agni"
WORK="/work"
export HOME="/tmp/agni-home"
export AGNI_HOME="/tmp/agni-home"
export AGNI_DAEMON="off"
export PATH="/usr/bin:/bin"
mkdir -p "$HOME" "$WORK"
cd "$WORK"

test -x "$AGNI"
"$AGNI" --version
"$AGNI" capabilities --format json > "$WORK/capabilities.json"
"$AGNI" doctor --verify --format json > "$WORK/doctor_verify.json"

"$AGNI" new hello
cd "$WORK/hello"
"$AGNI" fmt
"$AGNI" fmt --check
"$AGNI" check
"$AGNI" build
"$AGNI" run
"$AGNI" build --release
"$AGNI" run --release
cat >> "$WORK/hello/src/main.agni" <<'EOF'

test "smoke_math_pass" {{
    assert(20 + 22 == 42);
}}
EOF
"$AGNI" fmt
"$AGNI" test --no-run --format json > "$WORK/test_list.json"
"$AGNI" test
"$AGNI" test --release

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

"$AGNI" build "$WORK/probe42.agni" -o "$WORK/probe42-dev"
set +e
"$WORK/probe42-dev"
DEV_RC=$?
set -e
if [ "$DEV_RC" -ne 42 ]; then
    echo "FAIL: probe42-dev exited $DEV_RC (expected 42)" >&2
    exit 41
fi

"$AGNI" build "$WORK/probe42.agni" --release -o "$WORK/probe42-rel"
set +e
"$WORK/probe42-rel"
REL_RC=$?
set -e
if [ "$REL_RC" -ne 42 ]; then
    echo "FAIL: probe42-rel exited $REL_RC (expected 42)" >&2
    exit 42
fi

cd "$WORK"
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
if [ "$CPROBE_RC" -ne 42 ]; then
    echo "FAIL: cprobe exited $CPROBE_RC (expected 42)" >&2
    exit 43
fi

echo "CONSUMER_SEQUENCE_OK=1"
"""


def build_deploy_script(binary_path: str = "/deploy/app", expected_rc: int = 42) -> str:
    """Builds the POSIX sh script proving standalone release execution (R-DEPLOY)."""
    return f"""set -eu
if [ -e /opt/agni ] || command -v agni >/dev/null 2>&1; then
    echo "FAIL: agni toolchain leaked into deploy container" >&2
    exit 50
fi
set +e
"{binary_path}"
RC=$?
set -e
if [ "$RC" -ne {expected_rc} ]; then
    echo "FAIL: deployed binary exited $RC (expected {expected_rc})" >&2
    exit 51
fi
echo "DEPLOY_OK=1"
"""


# ---------------------------------------------------------------------------------------------
# Docker command construction (network-isolated, digest-verified, read-only toolchain mount).


def build_docker_base_args(image: str, *, network_none: bool = True) -> list[str]:
    cmd = ["docker", "run", "--rm"]
    if network_none:
        cmd.append("--network=none")
    cmd.extend(["--env", "LC_ALL=C.UTF-8"])
    return cmd


def build_control_cmd(image: str = DEFAULT_IMAGE) -> list[str]:
    cmd = build_docker_base_args(image, network_none=True)
    cmd.extend([image, "/bin/sh", "-c", CONTROL_SCRIPT])
    return cmd


def build_consumer_cmd(
    toolchain_dir: Path,
    work_dir: Path,
    *,
    image: str = DEFAULT_IMAGE,
    toolchain_mount: str = "/opt/agni",
) -> list[str]:
    cmd = build_docker_base_args(image, network_none=True)
    cmd.extend(
        [
            "-v",
            f"{Path(toolchain_dir).resolve()}:{toolchain_mount}:ro",
            "-v",
            f"{Path(work_dir).resolve()}:/work:rw",
            image,
            "/bin/sh",
            "-c",
            build_consumer_script(toolchain_mount),
        ]
    )
    return cmd


def build_deploy_cmd(
    deploy_dir: Path,
    *,
    image: str = DEFAULT_IMAGE,
    binary_name: str = "probe42-rel",
    expected_rc: int = 42,
) -> list[str]:
    cmd = build_docker_base_args(image, network_none=True)
    cmd.extend(
        [
            "-v",
            f"{Path(deploy_dir).resolve()}:/deploy:ro",
            image,
            "/bin/sh",
            "-c",
            build_deploy_script(f"/deploy/{binary_name}", expected_rc=expected_rc),
        ]
    )
    return cmd


# ---------------------------------------------------------------------------------------------
# Archive verification & safe extraction.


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
    """Extracts a tar.* archive safely: regular files & dirs only, no links/devices/traversal (§4.2)."""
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


# ---------------------------------------------------------------------------------------------
# Pure-Python ELF64 inspector: PT_INTERP, DT_NEEDED, DT_RUNPATH/DT_RPATH, GLIBC_* versions.


def _read_cstr(buf: bytes, offset: int) -> str:
    if offset < 0 or offset >= len(buf):
        return ""
    end = buf.find(b"\x00", offset)
    if end == -1:
        end = len(buf)
    return buf[offset:end].decode("utf-8", errors="replace")


def _vaddr_to_offset(phdrs: list[tuple[int, int, int, int, int]], vaddr: int) -> int | None:
    for p_type, p_offset, p_vaddr, p_filesz, _ in phdrs:
        if p_type == 1 and p_vaddr <= vaddr < p_vaddr + p_filesz:  # PT_LOAD
            return p_offset + (vaddr - p_vaddr)
    return None


def inspect_elf_bytes(data: bytes) -> dict:
    """Extracts PT_INTERP, DT_NEEDED, DT_RPATH, DT_RUNPATH, and GLIBC_* versions from ELF64 LE."""
    result = {
        "valid_elf64": False,
        "interp": None,
        "needed": [],
        "rpath": [],
        "runpath": [],
        "glibc_versions": [],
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

    # Parse dynamic entries.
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

    # Parse section headers for .dynstr fallback and SHT_GNU_VERNEED.
    shdrs: list[tuple[int, int, int, int, int]] = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        if off + 64 > len(data):
            break
        _sh_name, sh_type, _sh_flags, _sh_addr, sh_offset, sh_size, sh_link = struct.unpack_from(
            "<IIQQQQI", data, off
        )
        shdrs.append((sh_type, sh_offset, sh_size, sh_link, _sh_addr))
        if sh_type == 3 and strtab_off_fallback is None:  # SHT_STRTAB candidate
            strtab_off_fallback = sh_offset

    # Resolve dynamic string table offset.
    strtab_off = _vaddr_to_offset(phdrs, strtab_vaddr) if strtab_vaddr is not None else None
    if strtab_off is None:
        # Match section with sh_addr == strtab_vaddr if present.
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

    # Parse SHT_GNU_VERNEED for GLIBC_* version requirements.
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

    result["glibc_versions"] = sorted(
        glibc_versions,
        key=lambda v: tuple(int(p) for p in v[6:].split(".") if p.isdigit()),
    )
    return result


def inspect_elf_file(path: Path) -> dict:
    return inspect_elf_bytes(path.read_bytes())


# ---------------------------------------------------------------------------------------------
# Runner.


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


def qualify(args: argparse.Namespace) -> dict:
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    archive = Path(args.archive).resolve()
    actual_sha = verify_archive_digest(archive, args.sha256)

    plan = {
        "schema": SCHEMA,
        "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "image": args.image,
        "archive": str(archive),
        "archive_sha256": actual_sha,
        "expected_sha256": args.sha256,
        "dry_run": bool(args.dry_run),
        "stages": {},
        "elf_inspection": {},
        "status": "NOT_RUN",
    }

    if args.dry_run:
        plan["stages"] = {
            "control": {"command": build_control_cmd(args.image)},
            "consumer": {
                "command": build_consumer_cmd(Path("<extracted>"), out_dir / "consumer_work", image=args.image)
            },
            "deploy": {"command": build_deploy_cmd(out_dir / "deploy_pkg", image=args.image)},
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
        plan["reason"] = f"control stage failed (exit {ctrl['exit_code']})"
        (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        return plan

    # Capture resolved image digest.
    inspect_img = _run_step(["docker", "image", "inspect", "--format", "{{json .RepoDigests}}", args.image], timeout=30)
    plan["image_digests"] = inspect_img["stdout"].strip()

    with tempfile.TemporaryDirectory(prefix="agni-linux-qual-") as tmp:
        tmp_path = Path(tmp)
        extracted = safe_extract_archive(archive, tmp_path / "extract")
        tc_root = _find_toolchain_root(extracted)

        # Stage 2: Consumer container (--network=none, :ro mount).
        work_dir = tmp_path / "consumer_work"
        work_dir.mkdir(parents=True, exist_ok=True)
        cons = _run_step(build_consumer_cmd(tc_root, work_dir, image=args.image), timeout=args.timeout)
        plan["stages"]["consumer"] = cons
        if cons["exit_code"] != 0:
            plan["status"] = "FAIL"
            plan["reason"] = f"consumer stage failed (exit {cons['exit_code']})"
            (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
            return plan

        # Inspect ELF metadata of built release binary and agni binary.
        rel_bin = work_dir / "probe42-rel"
        if rel_bin.is_file():
            plan["elf_inspection"]["probe42-rel"] = inspect_elf_file(rel_bin)
        agni_bin = tc_root / "bin" / "agni"
        if agni_bin.is_file():
            plan["elf_inspection"]["bin/agni"] = inspect_elf_file(agni_bin)

        # Stage 3: Independent deployment container (ZERO Agni files).
        deploy_dir = tmp_path / "deploy_pkg"
        deploy_dir.mkdir(parents=True, exist_ok=True)
        if not rel_bin.is_file():
            plan["status"] = "FAIL"
            plan["reason"] = "consumer did not produce probe42-rel"
            (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
            return plan
        shutil.copy2(rel_bin, deploy_dir / "probe42-rel")
        dep = _run_step(build_deploy_cmd(deploy_dir, image=args.image), timeout=120)
        plan["stages"]["deploy"] = dep
        plan["status"] = "PASS" if dep["exit_code"] == 0 else "FAIL"
        if dep["exit_code"] != 0:
            plan["reason"] = f"deploy stage failed (exit {dep['exit_code']})"

    (out_dir / "clean_linux.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
    return plan


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--archive", required=True, help="Portable Linux archive (.tar.gz/.tar.xz)")
    p.add_argument("--sha256", help="Expected archive SHA-256 digest")
    p.add_argument("--image", default=DEFAULT_IMAGE, help="Minimal Linux Docker image (default: ubuntu:24.04)")
    p.add_argument("--out", required=True, help="Output directory for clean_linux.json")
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
    print(f"qualify_clean_linux: status={report['status']} archive_sha256={report['archive_sha256'][:16]}")
    if report["status"] in ("PASS", "DRY_RUN"):
        return 0
    if report["status"] == "BLOCKED":
        return 3
    return 1


if __name__ == "__main__":
    sys.exit(main())

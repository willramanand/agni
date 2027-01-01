"""End-to-end tests for relocatable linux-arm64 GNU SDK producer, verifier, and packaging.

Covers:
  - XC-027: Reproducible double-build on independent paths in WSL2 (identical manifest,
            files.json, and deterministic .tar.gz archive digests).
  - XC-028: Unpack and verify on Windows under a path containing spaces and Unicode with
            zero symlinks, probing real AArch64 PIE and shared-library links via host Clang/LLD.
  - XC-029: Negative fixtures (bad schema, wrong runtimeAbi, duplicate JSON key, truncated file,
            tampered digest, uninventoried file, path traversal, case collision, host path leak,
            mixed EM_X86_64 object in runtime and builtins.a).
  - QEMU:   Real execution of the SDK's PIE probe (linking panic-O2.o + os_random.o from builtins.a)
            under qemu-aarch64 exiting 42.
  - Pkg:    Arch-keyed host archive names, target SDK archive packaging, and strict ELF/PE
            machine-type validation in release_payload / package_release.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
sys.path.insert(0, str(SCRIPTS))

import build_target_sdk as producer  # noqa: E402
import release_payload as payload  # noqa: E402
import stage_vendors  # noqa: E402
import verify_target_sdk as verifier  # noqa: E402

sys.path.insert(0, str(SCRIPTS / "toolchain"))
import windows_ucrt_probe as ucrt_probe  # noqa: E402

WINDOWS_LLVM_BIN = Path(r"C:\Program Files\LLVM\bin")


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def _to_wsl_path(win_path: Path) -> str:
    resolved = str(win_path.resolve())
    if os.name != "nt":
        return resolved
    drive, rest = resolved.split(":", 1)
    return f"/mnt/{drive.lower()}{rest.replace(os.sep, '/')}"


def _wsl_available() -> bool:
    if os.name != "nt":
        return shutil.which("clang-23") is not None and Path("/usr/aarch64-linux-gnu").is_dir()
    if shutil.which("wsl") is None:
        return False
    proc = subprocess.run(
        ["wsl", "bash", "-lc", "which clang-23 ld.lld-23 llvm-ar-23 llvm-readelf-23 qemu-aarch64 && test -d /usr/aarch64-linux-gnu"],
        capture_output=True,
        timeout=30,
    )
    return proc.returncode == 0


def _run_linux_bash(script: str) -> subprocess.CompletedProcess[str]:
    clean = script.replace("\r\n", "\n").replace("\r", "\n").encode("utf-8")
    cmd = ["wsl", "bash", "-l"] if os.name == "nt" else ["bash", "-l"]
    proc = subprocess.run(
        cmd,
        input=clean,
        capture_output=True,
        timeout=600,
    )
    return subprocess.CompletedProcess(
        args=proc.args,
        returncode=proc.returncode,
        stdout=proc.stdout.decode("utf-8", errors="replace"),
        stderr=proc.stderr.decode("utf-8", errors="replace"),
    )


def _make_elf64(e_machine: int, e_type: int = 1) -> bytes:
    header = bytearray(64)
    header[0:4] = b"\x7fELF"
    header[4] = 2  # ELFCLASS64
    header[5] = 1  # ELFDATA2LSB
    header[6] = 1  # EV_CURRENT
    struct.pack_into("<HH", header, 16, e_type, e_machine)
    return bytes(header)


def _make_ar(members: list[tuple[str, bytes]]) -> bytes:
    buf = bytearray(b"!<arch>\n")
    for name, data in members:
        hdr = f"{name + '/':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(data):<10}`\n".encode("ascii")
        assert len(hdr) == 60
        buf.extend(hdr)
        buf.extend(data)
        if len(data) & 1:
            buf.extend(b"\n")
    return bytes(buf)


def _make_pe(machine: int) -> bytes:
    buf = bytearray(128)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 60, 64)
    buf[64:68] = b"PE\x00\x00"
    struct.pack_into("<H", buf, 68, machine)
    return bytes(buf)


def _make_coff_obj(machine: int = 0x8664, drectve: str = "") -> bytes:
    if not drectve:
        hdr = struct.pack("<HHIIIHH", machine, 0, 0, 0, 0, 0, 0)
        return hdr
    d_bytes = drectve.encode("ascii")
    hdr = struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, 0, 0)
    sec_hdr = struct.pack("<8sIIIIIIHHI", b".drectve", 0, 0, len(d_bytes), 60, 0, 0, 0, 0, 0x00100A00)
    return hdr + sec_hdr + d_bytes


def _make_coff_short_import(machine: int = 0x8664) -> bytes:
    return struct.pack("<HHHHIIHH", 0, 0xFFFF, 0, machine, 0, 0, 0, 0)


def _make_pe32_plus_with_imports(dll_names: list[str], machine: int = 0x8664, characteristics: int = 0x0022) -> bytes:
    # Minimal valid PE32+ image with one .rdata section at RVA 0x1000 holding import descriptors and DLL strings.
    pe_off = 0x40
    opt_size = 0xF0
    sec_off = pe_off + 24 + opt_size
    raw_ptr = 0x200
    rva_base = 0x1000

    num_desc = len(dll_names) + 1
    desc_table_size = num_desc * 20
    str_cursor = desc_table_size
    strings = bytearray()
    descs = bytearray()
    for dll in dll_names:
        name_rva = rva_base + str_cursor
        enc = dll.encode("ascii") + b"\x00"
        strings.extend(enc)
        str_cursor += len(enc)
        descs.extend(struct.pack("<IIIII", 0, 0, 0, name_rva, 0))
    descs.extend(b"\x00" * 20)
    rdata = bytes(descs) + bytes(strings)
    raw_size = ((len(rdata) + 511) // 512) * 512
    rdata_padded = rdata.ljust(raw_size, b"\x00")

    buf = bytearray(raw_ptr + raw_size)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 60, pe_off)
    buf[pe_off:pe_off + 4] = b"PE\x00\x00"
    struct.pack_into("<HHIIIHH", buf, pe_off + 4, machine, 1, 0, 0, 0, opt_size, characteristics)
    opt_off = pe_off + 24
    struct.pack_into("<H", buf, opt_off, 0x20B)  # PE32+
    struct.pack_into("<I", buf, opt_off + 108, 16)  # NumberOfRvaAndSizes
    struct.pack_into("<II", buf, opt_off + 112 + 8, rva_base, len(descs))  # Import Directory
    buf[sec_off:sec_off + 40] = struct.pack(
        "<8sIIIIIIHHI", b".rdata\x00\x00", len(rdata), rva_base, raw_size, raw_ptr, 0, 0, 0, 0, 0x40000040
    )
    buf[raw_ptr:raw_ptr + raw_size] = rdata_padded
    return bytes(buf)


def _make_elf64_with_runpath(e_machine: int, runpath: str) -> bytes:
    # Minimal ELF64 LSB with PT_LOAD (covering offset 0x0..0x200 at vaddr 0x0) and PT_DYNAMIC containing DT_RUNPATH.
    str_bytes = b"\x00" + runpath.encode("utf-8") + b"\x00"
    str_off = 0x100
    dyn_off = 0x180
    dyn_entries = (
        struct.pack("<qQ", 5, str_off)       # DT_STRTAB
        + struct.pack("<qQ", 29, 1)          # DT_RUNPATH -> offset 1 in strtab
        + struct.pack("<qQ", 0, 0)           # DT_NULL
    )
    buf = bytearray(0x200)
    buf[0:4] = b"\x7fELF"
    buf[4] = 2
    buf[5] = 1
    buf[6] = 1
    struct.pack_into("<HH", buf, 16, 3, e_machine)  # ET_DYN
    struct.pack_into("<Q", buf, 32, 64)             # e_phoff
    struct.pack_into("<HH", buf, 54, 56, 2)         # e_phentsize, e_phnum
    # PT_LOAD
    struct.pack_into("<IIQQQQQQ", buf, 64, 1, 4, 0, 0, 0, 0x200, 0x200, 0x1000)
    # PT_DYNAMIC
    struct.pack_into("<IIQQQQQQ", buf, 120, 2, 6, dyn_off, dyn_off, dyn_off, len(dyn_entries), len(dyn_entries), 8)
    buf[str_off:str_off + len(str_bytes)] = str_bytes
    buf[dyn_off:dyn_off + len(dyn_entries)] = dyn_entries
    return bytes(buf)


def _write_sdk_inventory(sdk_dir: Path, schema: int = 1) -> None:
    entries = []
    for dirpath, dirnames, filenames in os.walk(sdk_dir):
        dirnames.sort()
        filenames.sort()
        for name in filenames:
            full = Path(dirpath) / name
            rel = full.relative_to(sdk_dir).as_posix()
            if rel == "files.json":
                continue
            entries.append({
                "path": rel,
                "kind": "file",
                "size": full.stat().st_size,
                "sha256": _sha256(full),
                "mode": "0644",
            })
    entries.sort(key=lambda e: e["path"])
    (sdk_dir / "files.json").write_text(
        json.dumps({"schema": schema, "algorithm": "sha256", "files": entries}, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )


def _build_synthetic_windows_gnu_sdk(root: Path) -> Path:
    (root / "sysroot/include").mkdir(parents=True, exist_ok=True)
    (root / "sysroot/lib").mkdir(parents=True, exist_ok=True)
    (root / "runtime").mkdir(parents=True, exist_ok=True)
    (root / "licenses").mkdir(parents=True, exist_ok=True)
    (root / "sysroot/include/stdio.h").write_text("/* ucrt stdio */\n", encoding="utf-8")
    (root / "sysroot/lib/crt2.o").write_bytes(_make_coff_obj(0x8664))
    (root / "sysroot/lib/dllcrt2.o").write_bytes(_make_coff_obj(0x8664))
    (root / "sysroot/lib/libucrt.a").write_bytes(_make_ar([("ucrt_imp.o", _make_coff_short_import(0x8664))]))
    (root / "sysroot/lib/libmingw32.a").write_bytes(_make_ar([("mingw32.o", _make_coff_obj(0x8664))]))
    (root / "sysroot/lib/libkernel32.a").write_bytes(_make_ar([("k32.o", _make_coff_short_import(0x8664))]))
    (root / "licenses/mingw-copyright").write_text("Zope Public License\n", encoding="utf-8")
    (root / "NOTICE.txt").write_text("Agni Target SDK (windows-x64-gnu)\n", encoding="utf-8")

    variants = {}
    for var in ("O0", "O0_TRACE", "O2", "O2_TRACE"):
        p = root / "runtime" / f"panic-{var}.o"
        p.write_bytes(_make_coff_obj(0x8664, " /INCLUDE:agni_runtime_variant "))
        variants[var] = {"path": f"runtime/panic-{var}.o", "sha256": _sha256(p), "pic": False}
    builtins = root / "runtime/builtins.a"
    builtins.write_bytes(_make_ar([("os_random.o", _make_coff_obj(0x8664))]))

    manifest = {
        "schema": 2,
        "id": "windows-x64-gnu-gnu-ucrt-ucrt",
        "profile": "windows-x64-gnu",
        "triple": "x86_64-w64-windows-gnu",
        "abi": "gnu",
        "libc": "ucrt",
        "libcVersion": "ucrt",
        "glibcFloor": "",
        "environment": "ucrt",
        "cpu": "x86-64",
        "objectFormat": "coff-x86-64",
        "machine": "IMAGE_FILE_MACHINE_AMD64",
        "coffMachineId": 0x8664,
        "linkRecipe": "coff-gnu",
        "interpreter": "",
        "sysroot": "sysroot",
        "includeRoots": ["sysroot/include"],
        "libraryRoots": ["sysroot/lib"],
        "crtStartup": ["sysroot/lib/crt2.o", "sysroot/lib/dllcrt2.o"],
        "importLibs": ["sysroot/lib/libkernel32.a", "sysroot/lib/libmingw32.a", "sysroot/lib/libucrt.a"],
        "runtimeAbi": 1,
        "compilerSupportRuntime": "libgcc",
        "cxxRuntimePolicy": "none",
        "runtimeVariants": variants,
        "builtins": {"path": "runtime/builtins.a", "sha256": _sha256(builtins), "pic": False},
        "licenses": ["NOTICE.txt", "licenses/mingw-copyright"],
        "inventory": "files.json",
    }
    (root / "target-sdk.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    _write_sdk_inventory(root, schema=2)
    return root


def _update_inventory_entry(sdk_dir: Path, rel: str) -> None:
    inv_path = sdk_dir / "files.json"
    inv = json.loads(inv_path.read_text(encoding="utf-8"))
    full = sdk_dir / rel
    for entry in inv["files"]:
        if entry["path"] == rel:
            entry["size"] = full.stat().st_size
            entry["sha256"] = _sha256(full)
            break
    else:
        inv["files"].append({
            "path": rel,
            "kind": "file",
            "size": full.stat().st_size,
            "sha256": _sha256(full),
            "mode": "0644",
        })
        inv["files"].sort(key=lambda e: e["path"])
    inv_path.write_text(json.dumps(inv, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def _update_artifact_sha(sdk_dir: Path, section: str, key: str | None = None) -> None:
    m_path = sdk_dir / "target-sdk.json"
    m = json.loads(m_path.read_text(encoding="utf-8"))
    if key is not None:
        rel = m[section][key]["path"]
        m[section][key]["sha256"] = _sha256(sdk_dir / rel)
    else:
        rel = m[section]["path"]
        m[section]["sha256"] = _sha256(sdk_dir / rel)
    m_path.write_text(json.dumps(m, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    _update_inventory_entry(sdk_dir, rel)
    _update_inventory_entry(sdk_dir, "target-sdk.json")


def _windows_llvm_tool(name: str) -> str | None:
    cand = WINDOWS_LLVM_BIN / f"{name}.exe"
    if cand.is_file():
        return str(cand)
    return shutil.which(name)


class PackagingAndMachineTests(unittest.TestCase):
    def test_archive_naming_and_machine_validation(self) -> None:
        self.assertEqual(payload.host_archive_name("0.9.0", "windows-x64"), "agni-0.9.0-windows-x64.zip")
        self.assertEqual(payload.host_archive_name("0.9.0", "linux-x64"), "agni-0.9.0-linux-x64.tar.gz")
        self.assertEqual(payload.host_archive_name("0.9.0", "linux-arm64"), "agni-0.9.0-linux-arm64.tar.gz")
        self.assertEqual(
            payload.target_sdk_archive_name("0.9.0", "linux-arm64", "gnu"),
            "agni-sdk-0.9.0-linux-arm64-gnu.tar.gz",
        )
        with self.assertRaises(ValueError):
            payload.host_archive_name("0.9.0", "beos-sparc")

        with tempfile.TemporaryDirectory(prefix="agni-mach-") as td:
            root = Path(td)
            elf_arm = root / "arm"
            elf_x64 = root / "x64"
            pe_x64 = root / "win.exe"
            pe_arm = root / "winarm.exe"
            trunc = root / "trunc"
            elf_arm.write_bytes(_make_elf64(183))
            elf_x64.write_bytes(_make_elf64(62))
            pe_x64.write_bytes(_make_pe(0x8664))
            pe_arm.write_bytes(_make_pe(0xAA64))
            trunc.write_bytes(b"\x7fELF\x02")

            self.assertEqual(payload.detect_binary_machine(elf_arm), "elf-arm64")
            self.assertEqual(payload.detect_binary_machine(elf_x64), "elf-x64")
            self.assertEqual(payload.detect_binary_machine(pe_x64), "pe-x64")
            self.assertEqual(payload.detect_binary_machine(pe_arm), "pe-arm64")

            payload.verify_binary_machine(elf_arm, "linux-arm64")
            payload.verify_binary_machine(elf_x64, "linux-x64")
            payload.verify_binary_machine(pe_x64, "windows-x64")

            with self.assertRaisesRegex(ValueError, "mismatch"):
                payload.verify_binary_machine(elf_x64, "linux-arm64")
            with self.assertRaisesRegex(ValueError, "mismatch"):
                payload.verify_binary_machine(elf_arm, "linux-x64")
            with self.assertRaisesRegex(ValueError, "mismatch"):
                payload.verify_binary_machine(pe_x64, "linux-arm64")
            with self.assertRaisesRegex(ValueError, "truncated"):
                payload.verify_binary_machine(trunc, "linux-arm64")

    def test_package_release_rejects_mismatched_host_binary(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-badhost-") as td:
            stage = Path(td) / "stage"
            out = Path(td) / "dist"
            (stage / "bin").mkdir(parents=True)
            (stage / "bin/agni").write_bytes(_make_elf64(62, e_type=3))  # EM_X86_64
            (stage / "bin/agni").chmod(0o755)
            # Even without --verify-machine, recognizable wrong-arch ELF is rejected immediately.
            proc = subprocess.run(
                [
                    sys.executable, "-IB", str(SCRIPTS / "package_release.py"),
                    "--staged-dir", str(stage),
                    "--version", "0.9.0",
                    "--target", "linux-arm64",
                    "--out-dir", str(out),
                ],
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("mismatch", proc.stderr)

    def test_producer_cli_aliases_recipe_and_security_helpers(self) -> None:
        # L9 CI CLI aliases: --sysroot and --out
        parsed = producer.parse_args(["--sysroot", "/opt/sysroot", "--out", "/tmp/sdk-out"])
        self.assertEqual(parsed.sysroot_source, "/opt/sysroot")
        self.assertEqual(parsed.out_dir, "/tmp/sdk-out")

        with tempfile.TemporaryDirectory(prefix="agni-recipe-") as td:
            root = Path(td)
            (root / "cmake").mkdir()
            (root / "cmake/RuntimeRecipe.cmake").write_text(
                "set(int128_sources\n  udivmodti4 divti3)\n"
                "set(math_functions\n  sinf:1 fma:9)\n",
                encoding="utf-8",
            )
            ints, maths = producer._parse_runtime_recipe(root)
            self.assertEqual(ints, ["udivmodti4", "divti3"])
            self.assertEqual(maths, [("sinf", 1), ("fma", 9)])

            # Custom source_prefix leak rejected in linker script normalization.
            script = root / "libc.so"
            script.write_text("GROUP ( /opt/custom-cross/lib/libc.so.6 /opt/custom-cross/other/leak.so )\n", encoding="utf-8")
            with self.assertRaisesRegex(producer.SdkBuildError, "host path"):
                producer._normalize_linker_script(script, "/opt/custom-cross")

            # Malicious traversal member inside .a rejected strictly in-memory.
            bad_ar = root / "bad.a"
            bad_ar.write_bytes(_make_ar([("../escape.o", _make_elf64(183))]))
            with self.assertRaisesRegex(producer.SdkBuildError, "unsafe archive member"):
                producer._verify_archive_members_elf(bad_ar, 183, "llvm-ar", {})


class TargetSdkIntegrationTests(unittest.TestCase):
    shared_tmp: tempfile.TemporaryDirectory[str]
    sdk_dir: Path
    sdk_archive: Path
    archive_sha_a: str
    archive_sha_b: str
    files_json_sha_a: str
    files_json_sha_b: str
    manifest_sha_a: str
    manifest_sha_b: str

    @classmethod
    def setUpClass(cls) -> None:
        if not _wsl_available():
            raise unittest.SkipTest("WSL2 Ubuntu 24.04 aarch64 cross toolchain not available")
        cls.shared_tmp = tempfile.TemporaryDirectory(prefix="agni-sdk-test-")
        base = Path(cls.shared_tmp.name)
        cls.sdk_archive = base / "sdk-a.tar.gz"
        cls.sdk_dir = base / "sdk-unpacked 日本語 space"

        wsl_repo = _to_wsl_path(ROOT)
        wsl_archive_out = _to_wsl_path(cls.sdk_archive)
        script = f"""
set -euo pipefail
WORK=$(mktemp -d /tmp/agni-sdk-repro-XXXXXX)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/src/cmake" "$WORK/src/third_party"
cp -r "{wsl_repo}/runtime" "$WORK/src/runtime"
cp "{wsl_repo}/cmake/Runtime.cmake" "$WORK/src/cmake/Runtime.cmake"
cp -r "{wsl_repo}/third_party/compiler-rt" "{wsl_repo}/third_party/llvm-libc" "{wsl_repo}/third_party/core-math" "$WORK/src/third_party/"
python3 -IB "{wsl_repo}/scripts/build_target_sdk.py" \\
  --profile linux-arm64 \\
  --sysroot-source /usr/aarch64-linux-gnu \\
  --sysroot-id ubuntu-24.04-arm64 \\
  --gcc-lib-dir /usr/lib/gcc-cross/aarch64-linux-gnu/13 \\
  --runtime-root "$WORK/src" \\
  --out-dir "$WORK/path one/sdk-a" \\
  --archive-out "$WORK/sdk-a.tar.gz"
python3 -IB "{wsl_repo}/scripts/build_target_sdk.py" \\
  --profile linux-arm64 \\
  --sysroot-source /usr/aarch64-linux-gnu \\
  --sysroot-id ubuntu-24.04-arm64 \\
  --gcc-lib-dir /usr/lib/gcc-cross/aarch64-linux-gnu/13 \\
  --runtime-root "$WORK/src" \\
  --out-dir "$WORK/completely-different-location-two/sdk-b" \\
  --archive-out "$WORK/sdk-b.tar.gz"
python3 -IB "{wsl_repo}/scripts/verify_target_sdk.py" "$WORK/path one/sdk-a" --qemu --format json > "$WORK/verify.json"
cp "$WORK/sdk-a.tar.gz" "{wsl_archive_out}"
echo "SHA_ARCHIVE_A=$(sha256sum "$WORK/sdk-a.tar.gz" | awk '{{print $1}}')"
echo "SHA_ARCHIVE_B=$(sha256sum "$WORK/sdk-b.tar.gz" | awk '{{print $1}}')"
echo "SHA_FILES_A=$(sha256sum "$WORK/path one/sdk-a/files.json" | awk '{{print $1}}')"
echo "SHA_FILES_B=$(sha256sum "$WORK/completely-different-location-two/sdk-b/files.json" | awk '{{print $1}}')"
echo "SHA_MANIFEST_A=$(sha256sum "$WORK/path one/sdk-a/target-sdk.json" | awk '{{print $1}}')"
echo "SHA_MANIFEST_B=$(sha256sum "$WORK/completely-different-location-two/sdk-b/target-sdk.json" | awk '{{print $1}}')"
echo "VERIFY_JSON=$(tr -d '\\n' < "$WORK/verify.json")"
"""
        proc = _run_linux_bash(script)
        if proc.returncode != 0:
            raise AssertionError(
                f"WSL2 SDK double-build failed ({proc.returncode}):\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        kv = {}
        for line in proc.stdout.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                kv[k.strip()] = v.strip()
        cls.archive_sha_a = kv["SHA_ARCHIVE_A"]
        cls.archive_sha_b = kv["SHA_ARCHIVE_B"]
        cls.files_json_sha_a = kv["SHA_FILES_A"]
        cls.files_json_sha_b = kv["SHA_FILES_B"]
        cls.manifest_sha_a = kv["SHA_MANIFEST_A"]
        cls.manifest_sha_b = kv["SHA_MANIFEST_B"]
        cls.verify_json = json.loads(kv["VERIFY_JSON"])

        # Unpack on Windows (or host OS) into path containing spaces + Unicode without symlinks.
        cls.sdk_dir.mkdir(parents=True, exist_ok=True)
        with tarfile.open(cls.sdk_archive, "r:gz") as tf:
            for member in tf.getmembers():
                if member.issym() or member.islnk():
                    raise AssertionError(f"SDK archive contains forbidden link member: {member.name}")
            tf.extractall(cls.sdk_dir, filter="data")

    @classmethod
    def tearDownClass(cls) -> None:
        if hasattr(cls, "shared_tmp"):
            cls.shared_tmp.cleanup()

    def _clone_sdk(self, dst: Path) -> Path:
        shutil.copytree(self.sdk_dir, dst)
        return dst

    def test_xc027_reproducible_double_build_and_qemu(self) -> None:
        self.assertEqual(self.manifest_sha_a, self.manifest_sha_b, "target-sdk.json not reproducible")
        self.assertEqual(self.files_json_sha_a, self.files_json_sha_b, "files.json not reproducible")
        self.assertEqual(self.archive_sha_a, self.archive_sha_b, "deterministic .tar.gz not reproducible")
        self.assertTrue(self.verify_json["ok"])
        self.assertTrue(self.verify_json["probe"]["pieVerified"])
        self.assertTrue(self.verify_json["probe"]["dsoVerified"])
        self.assertEqual(self.verify_json["probe"]["qemuExit"], 42)

        manifest = json.loads((self.sdk_dir / "target-sdk.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], 1)
        self.assertIs(type(manifest["runtimeAbi"]), int)
        self.assertEqual(manifest["runtimeAbi"], 1)
        self.assertEqual(manifest["profile"], "linux-arm64")
        self.assertEqual(manifest["triple"], "aarch64-unknown-linux-gnu")
        self.assertEqual(manifest["abi"], "aapcs64")
        self.assertEqual(manifest["libc"], "glibc")
        self.assertEqual(manifest["interpreter"], "/lib/ld-linux-aarch64.so.1")
        self.assertEqual(manifest["compilerSupportRuntime"], "libgcc")
        self.assertEqual(manifest["cxxRuntimePolicy"], "none")
        for var_name in ("O0", "O0_TRACE", "O2", "O2_TRACE"):
            var_entry = manifest["runtimeVariants"][var_name]
            self.assertIsInstance(var_entry, dict)
            self.assertEqual(var_entry["pic"], True)
            self.assertEqual(var_entry["sha256"], _sha256(self.sdk_dir / var_entry["path"]))
        self.assertIsInstance(manifest["builtins"], dict)
        self.assertEqual(manifest["builtins"]["pic"], True)
        self.assertEqual(manifest["builtins"]["sha256"], _sha256(self.sdk_dir / manifest["builtins"]["path"]))
        inv = json.loads((self.sdk_dir / "files.json").read_text(encoding="utf-8"))
        self.assertTrue(all(item.get("kind") == "file" for item in inv["files"]))
        self.assertIn("os_random.o", manifest["builtinsMembers"])
        self.assertGreaterEqual(len(manifest["builtinsMembers"]), 60)
        self.assertTrue(manifest["glibcFloor"].startswith("2."))
        self.assertIn("libc.so.6", manifest["highestSymbolVersions"])

        # Ensure linker scripts never leak host paths.
        libc_script = (self.sdk_dir / "sysroot/lib/libc.so").read_text(encoding="utf-8")
        self.assertNotIn("/usr/aarch64-linux-gnu/", libc_script)
        self.assertIn("/lib/libc.so.6", libc_script)

    def test_xc028_verify_on_host_with_spaces_and_unicode(self) -> None:
        self.assertIn(" ", str(self.sdk_dir))
        self.assertIn("日本語", str(self.sdk_dir))
        # Structural + integrity verification always runs on the host OS (no symlinks).
        report = verifier.verify_sdk(self.sdk_dir, run_probe=False)
        self.assertTrue(report["ok"])

        clang = _windows_llvm_tool("clang") if os.name == "nt" else shutil.which("clang-23") or shutil.which("clang")
        lld = _windows_llvm_tool("ld.lld") if os.name == "nt" else shutil.which("ld.lld-23") or shutil.which("ld.lld")
        readelf = (
            _windows_llvm_tool("llvm-readobj")
            if os.name == "nt"
            else shutil.which("llvm-readelf-23") or shutil.which("llvm-readelf") or shutil.which("llvm-readobj")
        )
        if clang and lld and readelf:
            probe_report = verifier.verify_sdk(
                self.sdk_dir,
                clang=clang,
                lld=lld,
                readelf=readelf,
                run_probe=True,
                run_qemu=False,
            )
            self.assertTrue(probe_report["probe"]["pieVerified"])
            self.assertTrue(probe_report["probe"]["dsoVerified"])

    def test_xc029_negative_fixtures(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-sdk-neg-") as td:
            root = Path(td)

            # 1. Bad schema (unsupported schema 99; schema 2 without linkRecipe also rejected)
            bad_schema = self._clone_sdk(root / "bad-schema")
            m = json.loads((bad_schema / "target-sdk.json").read_text(encoding="utf-8"))
            m["schema"] = 99
            (bad_schema / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(bad_schema, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "schema"):
                verifier.verify_sdk(bad_schema, run_probe=False)

            bad_v2_missing_recipe = self._clone_sdk(root / "bad-v2-recipe")
            m = json.loads((bad_v2_missing_recipe / "target-sdk.json").read_text(encoding="utf-8"))
            m["schema"] = 2
            (bad_v2_missing_recipe / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(bad_v2_missing_recipe, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "linkRecipe"):
                verifier.verify_sdk(bad_v2_missing_recipe, run_probe=False)

            # 2. Wrong runtimeAbi
            bad_abi = self._clone_sdk(root / "bad-abi")
            m = json.loads((bad_abi / "target-sdk.json").read_text(encoding="utf-8"))
            m["runtimeAbi"] = 99
            (bad_abi / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(bad_abi, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "runtimeAbi"):
                verifier.verify_sdk(bad_abi, run_probe=False)

            # 3. Duplicate JSON key
            dup_key = self._clone_sdk(root / "dup-key")
            raw_m = (dup_key / "target-sdk.json").read_text(encoding="utf-8")
            (dup_key / "target-sdk.json").write_text(
                raw_m.replace('"schema": 1,', '"schema": 1,\n  "schema": 1,', 1),
                encoding="utf-8",
            )
            _update_inventory_entry(dup_key, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "duplicate JSON key"):
                verifier.verify_sdk(dup_key, run_probe=False)

            # 4. Truncated file
            trunc = self._clone_sdk(root / "trunc")
            (trunc / "runtime/panic-O2.o").write_bytes(b"\x7fELF\x02")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "sha256 mismatch|size mismatch|truncated"):
                verifier.verify_sdk(trunc, run_probe=False)

            # 5. Tampered digest
            tampered = self._clone_sdk(root / "tampered")
            inv = json.loads((tampered / "files.json").read_text(encoding="utf-8"))
            inv["files"][0]["sha256"] = "0" * 64
            (tampered / "files.json").write_text(json.dumps(inv), encoding="utf-8")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "sha256 mismatch"):
                verifier.verify_sdk(tampered, run_probe=False)

            # 6. Case collision in inventory (works on both Windows NTFS and Linux)
            case_col = self._clone_sdk(root / "case-col")
            inv = json.loads((case_col / "files.json").read_text(encoding="utf-8"))
            inv["files"].append({
                "path": "NOTICE.TXT",
                "kind": "file",
                "size": (case_col / "NOTICE.txt").stat().st_size,
                "sha256": _sha256(case_col / "NOTICE.txt"),
                "mode": "0644",
            })
            (case_col / "files.json").write_text(json.dumps(inv), encoding="utf-8")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "case-colliding|duplicate"):
                verifier.verify_sdk(case_col, run_probe=False)

            # 7. Path traversal (..)
            traversal = self._clone_sdk(root / "traversal")
            inv = json.loads((traversal / "files.json").read_text(encoding="utf-8"))
            inv["files"].append({"path": "../escape.txt", "kind": "file", "size": 1, "sha256": "a" * 64, "mode": "0644"})
            (traversal / "files.json").write_text(json.dumps(inv), encoding="utf-8")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "traversal"):
                verifier.verify_sdk(traversal, run_probe=False)

            # 8. Mixed EM_X86_64 object replacing runtime variant
            mixed_rt = self._clone_sdk(root / "mixed-rt")
            (mixed_rt / "runtime/panic-O2.o").write_bytes(_make_elf64(62))
            _update_artifact_sha(mixed_rt, "runtimeVariants", "O2")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "wrong ELF machine"):
                verifier.verify_sdk(mixed_rt, run_probe=False)

            # 9. Mixed EM_X86_64 object inside runtime/builtins.a
            mixed_ar = self._clone_sdk(root / "mixed-ar")
            (mixed_ar / "runtime/builtins.a").write_bytes(_make_ar([("bad.o", _make_elf64(62))]))
            _update_artifact_sha(mixed_ar, "builtins")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "wrong ELF machine"):
                verifier.verify_sdk(mixed_ar, run_probe=False)

            # 10. Host path leak in linker script
            leak = self._clone_sdk(root / "host-leak")
            (leak / "sysroot/lib/libc.so").write_text(
                "GROUP ( /usr/aarch64-linux-gnu/lib/libc.so.6 )\n", encoding="utf-8"
            )
            _update_inventory_entry(leak, "sysroot/lib/libc.so")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "host path"):
                verifier.verify_sdk(leak, run_probe=False)

            # 11. Uninventoried extra file
            extra = self._clone_sdk(root / "extra")
            (extra / "unexpected.bin").write_bytes(b"sneaky")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "uninventoried"):
                verifier.verify_sdk(extra, run_probe=False)

            # 12. Unknown mandatoryExtensions
            bad_ext = self._clone_sdk(root / "bad-ext")
            m = json.loads((bad_ext / "target-sdk.json").read_text(encoding="utf-8"))
            m["mandatoryExtensions"] = ["future_unrecognized_ext"]
            (bad_ext / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(bad_ext, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "mandatory SDK extension"):
                verifier.verify_sdk(bad_ext, run_probe=False)

            # 13. runtimeVariants.<name>.sha256 mismatch
            bad_var_sha = self._clone_sdk(root / "bad-var-sha")
            m = json.loads((bad_var_sha / "target-sdk.json").read_text(encoding="utf-8"))
            m["runtimeVariants"]["O2"]["sha256"] = "f" * 64
            (bad_var_sha / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(bad_var_sha, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "sha256 mismatch"):
                verifier.verify_sdk(bad_var_sha, run_probe=False)

            # 14. Missing files.json "kind": "file"
            bad_kind = self._clone_sdk(root / "bad-kind")
            inv = json.loads((bad_kind / "files.json").read_text(encoding="utf-8"))
            inv["files"][0].pop("kind", None)
            (bad_kind / "files.json").write_text(json.dumps(inv), encoding="utf-8")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "missing 'kind'"):
                verifier.verify_sdk(bad_kind, run_probe=False)

            # 15. Unexpected empty archive in sysroot/lib (non-glibc-stub)
            empty_a = self._clone_sdk(root / "empty-a")
            (empty_a / "sysroot/lib/libbogus.a").write_bytes(b"!<arch>\n")
            _update_inventory_entry(empty_a, "sysroot/lib/libbogus.a")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "empty archive"):
                verifier.verify_sdk(empty_a, run_probe=False)

    def test_xc029_real_symlink_and_fs_case_collision_in_wsl(self) -> None:
        wsl_repo = _to_wsl_path(ROOT)
        wsl_archive = _to_wsl_path(self.sdk_archive)
        script = f"""
set -euo pipefail
WORK=$(mktemp -d /tmp/agni-sdk-wslneg-XXXXXX)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/sym" "$WORK/case"
tar -xzf "{wsl_archive}" -C "$WORK/sym"
tar -xzf "{wsl_archive}" -C "$WORK/case"
ln -s /etc/hosts "$WORK/sym/evil-link"
if python3 -IB "{wsl_repo}/scripts/verify_target_sdk.py" "$WORK/sym" --no-probe; then
  echo "ERROR: symlink was not rejected" >&2
  exit 1
fi
cp "$WORK/case/NOTICE.txt" "$WORK/case/notice.txt"
if python3 -IB "{wsl_repo}/scripts/verify_target_sdk.py" "$WORK/case" --no-probe; then
  echo "ERROR: fs case collision was not rejected" >&2
  exit 1
fi
echo "WSL_NEG_OK"
"""
        proc = _run_linux_bash(script)
        self.assertEqual(proc.returncode, 0, f"{proc.stdout}\n{proc.stderr}")
        self.assertIn("WSL_NEG_OK", proc.stdout)

    def test_package_release_target_sdk_and_wrong_arch_rejection(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-sdk-pkg-") as td:
            out_dir = Path(td) / "dist"
            proc = subprocess.run(
                [
                    sys.executable, "-IB", str(SCRIPTS / "package_release.py"),
                    "--kind", "target-sdk",
                    "--staged-dir", str(self.sdk_dir),
                    "--version", "v0.9.0",
                    "--target", "linux-arm64",
                    "--out-dir", str(out_dir),
                ],
                capture_output=True,
                text=True,
                timeout=300,
            )
            self.assertEqual(proc.returncode, 0, f"{proc.stdout}\n{proc.stderr}")
            expected_archive = out_dir / "agni-sdk-0.9.0-linux-arm64-gnu.tar.gz"
            self.assertTrue(expected_archive.is_file())
            sums = (out_dir / "SHA256SUMS.txt").read_text(encoding="utf-8").strip()
            self.assertEqual(sums, f"{_sha256(expected_archive)}  {expected_archive.name}")
            # Must match reproducible WSL2 archive digest byte-for-byte!
            self.assertEqual(_sha256(expected_archive), self.archive_sha_a)

            # Wrong profile target rejected.
            bad_proc = subprocess.run(
                [
                    sys.executable, "-IB", str(SCRIPTS / "package_release.py"),
                    "--kind", "target-sdk",
                    "--staged-dir", str(self.sdk_dir),
                    "--version", "v0.9.0",
                    "--target", "linux-x64",
                    "--out-dir", str(out_dir),
                ],
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(bad_proc.returncode, 0)


class MultiTargetLinuxX64Tests(unittest.TestCase):
    def test_discover_gcc_lib_dir_dynamic_version(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-gcc-disc-") as td:
            root = Path(td)
            v12 = root / "12"
            v14 = root / "14"
            for d in (v12, v14):
                d.mkdir(parents=True)
                (d / "crtbeginS.o").write_bytes(_make_elf64(62))
                (d / "libgcc.a").write_bytes(_make_ar([("g.o", _make_elf64(62))]))
            found = producer._discover_gcc_lib_dir({"gccLibGlobs": (str(root / "*"),)})
            self.assertEqual(found, v14)

    def test_linux_x64_linker_script_normalization(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-ls-x64-") as td:
            script = Path(td) / "libc.so"
            script.write_text(
                "GROUP ( /lib/x86_64-linux-gnu/libc.so.6 /usr/lib/x86_64-linux-gnu/libc_nonshared.a "
                "AS_NEEDED ( /lib64/ld-linux-x86-64.so.2 ) )\n",
                encoding="utf-8",
            )
            changed = producer._normalize_linker_script(script, "/usr")
            self.assertTrue(changed)
            text = script.read_text(encoding="utf-8")
            self.assertIn("/lib/libc.so.6", text)
            self.assertIn("/lib/libc_nonshared.a", text)
            self.assertIn("/lib/ld-linux-x86-64.so.2", text)
            self.assertNotIn("/usr/lib/x86_64-linux-gnu/", text)
            self.assertNotIn("/lib/x86_64-linux-gnu/", text)

    def test_elf64_dynamic_runpath_leak_rejected(self) -> None:
        bad = _make_elf64_with_runpath(62, "/home/builder/llvm/lib")
        with self.assertRaisesRegex(verifier.SdkVerifyError, "RUNPATH"):
            verifier._check_elf64_dynamic_leaks(bad, "test.so")

        good = _make_elf64_with_runpath(62, "$ORIGIN/../lib")
        verifier._check_elf64_dynamic_leaks(good, "test.so")

    def test_linux_x64_build_and_verify_in_wsl(self) -> None:
        if os.name == "nt":
            if shutil.which("wsl") is None:
                self.skipTest("WSL2 not available")
            probe = subprocess.run(
                ["wsl", "bash", "-lc", "which clang-23 ld.lld-23 llvm-ar-23 llvm-readelf-23 && test -d /usr/lib/x86_64-linux-gnu"],
                capture_output=True,
                timeout=30,
            )
            if probe.returncode != 0:
                self.skipTest("WSL2 Ubuntu x86_64 toolchain not available")
        elif not Path("/usr/lib/x86_64-linux-gnu").is_dir():
            self.skipTest("multiarch /usr/lib/x86_64-linux-gnu not available")

        wsl_repo = _to_wsl_path(ROOT)
        script = f"""
set -euo pipefail
WORK=$(mktemp -d /tmp/agni-sdk-x64-XXXXXX)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/src/cmake" "$WORK/src/third_party"
cp -r "{wsl_repo}/runtime" "$WORK/src/runtime"
cp "{wsl_repo}/cmake/Runtime.cmake" "$WORK/src/cmake/Runtime.cmake"
cp -r "{wsl_repo}/third_party/compiler-rt" "{wsl_repo}/third_party/llvm-libc" "{wsl_repo}/third_party/core-math" "$WORK/src/third_party/"
python3 -IB "{wsl_repo}/scripts/build_target_sdk.py" \\
  --profile linux-x64 \\
  --sysroot-source /usr \\
  --sysroot-id ubuntu-24.04-x64 \\
  --runtime-root "$WORK/src" \\
  --out-dir "$WORK/sdk-x64"
python3 -IB "{wsl_repo}/scripts/build_target_sdk.py" \\
  --profile linux-x64 \\
  --schema 2 \\
  --sysroot-source /usr \\
  --sysroot-id ubuntu-24.04-x64 \\
  --runtime-root "$WORK/src" \\
  --out-dir "$WORK/sdk-x64-v2"
python3 -IB "{wsl_repo}/scripts/verify_target_sdk.py" "$WORK/sdk-x64" --run-probe --format json > "$WORK/verify-v1.json"
python3 -IB "{wsl_repo}/scripts/verify_target_sdk.py" "$WORK/sdk-x64-v2" --run-probe --format json > "$WORK/verify-v2.json"
echo "MANIFEST_V1=$(tr -d '\\n' < "$WORK/sdk-x64/target-sdk.json")"
echo "MANIFEST_V2=$(tr -d '\\n' < "$WORK/sdk-x64-v2/target-sdk.json")"
echo "VERIFY_V1=$(tr -d '\\n' < "$WORK/verify-v1.json")"
echo "VERIFY_V2=$(tr -d '\\n' < "$WORK/verify-v2.json")"
"""
        proc = _run_linux_bash(script)
        self.assertEqual(proc.returncode, 0, f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}")
        kv = {}
        for line in proc.stdout.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                kv[k.strip()] = v.strip()
        m1 = json.loads(kv["MANIFEST_V1"])
        m2 = json.loads(kv["MANIFEST_V2"])
        v1 = json.loads(kv["VERIFY_V1"])
        v2 = json.loads(kv["VERIFY_V2"])

        self.assertEqual(m1["schema"], 1)
        self.assertEqual(m1["profile"], "linux-x64")
        self.assertEqual(m1["triple"], "x86_64-unknown-linux-gnu")
        self.assertEqual(m1["abi"], "sysv")
        self.assertEqual(m1["libc"], "glibc")
        self.assertEqual(m1["cpu"], "x86-64")
        self.assertEqual(m1["objectFormat"], "elf64-x86-64")
        self.assertEqual(m1["machine"], "EM_X86_64")
        self.assertEqual(m1["interpreter"], "/lib64/ld-linux-x86-64.so.2")

        self.assertEqual(m2["schema"], 2)
        self.assertEqual(m2["linkRecipe"], "elf-gnu")
        self.assertEqual(m2["environment"], "gnu")

        self.assertTrue(v1["ok"])
        self.assertTrue(v1["probe"]["pieVerified"])
        self.assertTrue(v1["probe"]["dsoVerified"])
        self.assertTrue(any(s.startswith("GLIBC_") for s in v1["probe"]["exeSymbolVersions"]))
        self.assertTrue(v2["ok"])
        self.assertEqual(v2["schema"], 2)


class WindowsGnuSchema2Tests(unittest.TestCase):
    def test_valid_schema2_and_negative_fixtures(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-win-gnu-") as td:
            root = Path(td)
            good = _build_synthetic_windows_gnu_sdk(root / "good")
            report = verifier.verify_sdk(good, run_probe=False)
            self.assertTrue(report["ok"])
            self.assertEqual(report["schema"], 2)
            self.assertEqual(report["profile"], "windows-x64-gnu")

            # 1. Schema 1 rejected for windows-x64-gnu
            s1 = root / "bad-s1"
            shutil.copytree(good, s1)
            m = json.loads((s1 / "target-sdk.json").read_text(encoding="utf-8"))
            m["schema"] = 1
            (s1 / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(s1, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "not allowed for profile"):
                verifier.verify_sdk(s1, run_probe=False)

            # 2. Schema 3 rejected
            s3 = root / "bad-s3"
            shutil.copytree(good, s3)
            m = json.loads((s3 / "target-sdk.json").read_text(encoding="utf-8"))
            m["schema"] = 3
            (s3 / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(s3, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "unsupported target-sdk.json schema"):
                verifier.verify_sdk(s3, run_probe=False)

            # 3. Duplicate JSON key in schema 2 rejected
            dup = root / "bad-dup"
            shutil.copytree(good, dup)
            raw = (dup / "target-sdk.json").read_text(encoding="utf-8")
            (dup / "target-sdk.json").write_text(raw.replace('"schema": 2,', '"schema": 2,\n  "schema": 2,', 1), encoding="utf-8")
            _update_inventory_entry(dup, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "duplicate JSON key"):
                verifier.verify_sdk(dup, run_probe=False)

            # 4. Unknown mandatory extension rejected
            ext = root / "bad-ext"
            shutil.copytree(good, ext)
            m = json.loads((ext / "target-sdk.json").read_text(encoding="utf-8"))
            m["mandatoryExtensions"] = ["unknown-ext"]
            (ext / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(ext, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "mandatory SDK extension"):
                verifier.verify_sdk(ext, run_probe=False)

            # 5. Wrong linkRecipe rejected
            recipe = root / "bad-recipe"
            shutil.copytree(good, recipe)
            m = json.loads((recipe / "target-sdk.json").read_text(encoding="utf-8"))
            m["linkRecipe"] = "elf-gnu"
            (recipe / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(recipe, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "linkRecipe mismatch"):
                verifier.verify_sdk(recipe, run_probe=False)

            # 6. Non-empty interpreter rejected
            interp = root / "bad-interp"
            shutil.copytree(good, interp)
            m = json.loads((interp / "target-sdk.json").read_text(encoding="utf-8"))
            m["interpreter"] = "/lib64/ld-linux-x86-64.so.2"
            (interp / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(interp, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "interpreter mismatch"):
                verifier.verify_sdk(interp, run_probe=False)

            # 7. Wrong COFF machine (ARM64) in runtime variant rejected
            mach = root / "bad-mach"
            shutil.copytree(good, mach)
            (mach / "runtime/panic-O2.o").write_bytes(_make_coff_obj(0xAA64))
            _update_artifact_sha(mach, "runtimeVariants", "O2")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "wrong COFF machine"):
                verifier.verify_sdk(mach, run_probe=False)

            # 8. Forbidden MSVC /DEFAULTLIB:libcmt.lib in .drectve rejected
            drectve_cmt = root / "bad-libcmt"
            shutil.copytree(good, drectve_cmt)
            (drectve_cmt / "runtime/panic-O2.o").write_bytes(_make_coff_obj(0x8664, " /DEFAULTLIB:libcmt.lib "))
            _update_artifact_sha(drectve_cmt, "runtimeVariants", "O2")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "forbidden MSVC directive"):
                verifier.verify_sdk(drectve_cmt, run_probe=False)

            # 9. Forbidden MSVC /DEFAULTLIB:msvcrt inside .a archive rejected
            drectve_ar = root / "bad-msvcrt-ar"
            shutil.copytree(good, drectve_ar)
            (drectve_ar / "runtime/builtins.a").write_bytes(
                _make_ar([("bad.o", _make_coff_obj(0x8664, " /DEFAULTLIB:msvcrt "))])
            )
            _update_artifact_sha(drectve_ar, "builtins")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "forbidden MSVC directive"):
                verifier.verify_sdk(drectve_ar, run_probe=False)

            # 10. Wrong machine in COFF short-import member rejected
            bad_imp = root / "bad-imp"
            shutil.copytree(good, bad_imp)
            (bad_imp / "sysroot/lib/libkernel32.a").write_bytes(
                _make_ar([("k32.o", _make_coff_short_import(0x014C))])
            )
            _update_inventory_entry(bad_imp, "sysroot/lib/libkernel32.a")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "wrong COFF import machine"):
                verifier.verify_sdk(bad_imp, run_probe=False)

            # 11. Windows reserved filename rejected in inventory
            rsv = root / "bad-rsv"
            shutil.copytree(good, rsv)
            inv = json.loads((rsv / "files.json").read_text(encoding="utf-8"))
            inv["files"].append({"path": "sysroot/include/COM1.h", "kind": "file", "size": 1, "sha256": "a" * 64, "mode": "0644"})
            (rsv / "files.json").write_text(json.dumps(inv), encoding="utf-8")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "reserved name"):
                verifier.verify_sdk(rsv, run_probe=False)

            # 12. Case collision rejected in inventory
            cc = root / "bad-cc"
            shutil.copytree(good, cc)
            inv = json.loads((cc / "files.json").read_text(encoding="utf-8"))
            inv["files"].append({"path": "sysroot/include/STDIO.H", "kind": "file", "size": 1, "sha256": "b" * 64, "mode": "0644"})
            (cc / "files.json").write_text(json.dumps(inv), encoding="utf-8")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "case-colliding|duplicate"):
                verifier.verify_sdk(cc, run_probe=False)


class StageVendorsProvenanceTests(unittest.TestCase):
    def test_target_spec_and_archive_verification(self) -> None:
        win_gnu = stage_vendors.resolve_target_spec("windows-x64-gnu")
        self.assertEqual(win_gnu["profile"], "windows-x64-gnu")
        self.assertEqual(win_gnu["triple"], "x86_64-w64-windows-gnu")
        self.assertEqual(win_gnu["abi"], "gnu")
        self.assertEqual(win_gnu["crt"], "ucrt")
        self.assertEqual(stage_vendors.format_target_marker(win_gnu), "windows-x64-gnu x86_64-w64-windows-gnu gnu ucrt\n")

        lx64 = stage_vendors.resolve_target_spec("linux-x64")
        self.assertEqual(stage_vendors.format_target_marker(lx64), "linux-x64 x86_64-unknown-linux-gnu sysv glibc\n")

        with self.assertRaises(stage_vendors.vendor_c.Refused):
            stage_vendors.resolve_target_spec("windows-x64-gnu", crt="msvc")

        with tempfile.TemporaryDirectory(prefix="agni-vprov-") as td:
            root = Path(td)
            # ELF machine mismatch rejected
            arm_ar = root / "arm.a"
            arm_ar.write_bytes(_make_ar([("a.o", _make_elf64(183))]))
            with self.assertRaisesRegex(stage_vendors.vendor_c.Refused, "machine mismatch"):
                stage_vendors.verify_vendor_archive_for_target(arm_ar, lx64)

            # MSVC /DEFAULTLIB:libcmt rejected for windows-x64-gnu UCRT
            msvc_ar = root / "msvc.a"
            msvc_ar.write_bytes(_make_ar([("m.o", _make_coff_obj(0x8664, " /DEFAULTLIB:libcmt.lib "))]))
            with self.assertRaisesRegex(stage_vendors.vendor_c.Refused, "MSVC directive"):
                stage_vendors.verify_vendor_archive_for_target(msvc_ar, win_gnu)

            # Clean COFF x64 archive accepted for windows-x64-gnu UCRT and provenance built
            clean_ar = root / "lz4-1.10.0.a"
            clean_ar.write_bytes(_make_ar([("lz4.o", _make_coff_obj(0x8664))]))
            rec = stage_vendors.verify_vendor_archive_for_target(clean_ar, win_gnu)
            self.assertEqual(rec["sha256"], _sha256(clean_ar))
            self.assertTrue(rec["machineVerified"])
            self.assertTrue(rec["crtVerified"])

            vendor_dir = ROOT / "third_party/vendor/lz4"
            if (vendor_dir / "MANIFEST").is_file():
                manifest = stage_vendors.vendor_c.read_manifest(vendor_dir)
                ar_name = f"lz4-{manifest['version']}.a"
                ar_path = root / ar_name
                ar_path.write_bytes(_make_ar([("lz4.o", _make_coff_obj(0x8664))]))
                prov = stage_vendors.build_provenance_doc(
                    vendor_dir, root, [ar_name], win_gnu, compiler="clang-23", flags=["-O2"]
                )
                self.assertEqual(prov["profile"], "windows-x64-gnu")
                self.assertEqual(prov["abi"], "gnu")
                self.assertEqual(prov["crt"], "ucrt")
                self.assertEqual(prov["archives"][0]["sha256"], _sha256(ar_path))
                self.assertEqual(prov["notice"], "NOTICE.txt")


class WindowsUcrtProbeTests(unittest.TestCase):
    def test_pe_import_closure_and_blocked_decision_without_sysroot(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni-ucrt-poc-") as td:
            root = Path(td)
            pe_path = root / "fake_agni.exe"
            pe_path.write_bytes(_make_pe32_plus_with_imports(["KERNEL32.dll", "VCRUNTIME140.dll", "MSVCP140.dll"]))
            parsed = ucrt_probe.parse_pe_imports(pe_path)
            self.assertTrue(parsed["ok"])
            self.assertEqual(parsed["machineHex"], "0x8664")
            self.assertEqual(ucrt_probe.classify_dll("KERNEL32.dll"), "os-baseline")
            self.assertEqual(ucrt_probe.classify_dll("VCRUNTIME140.dll"), "vc-runtime")
            self.assertEqual(ucrt_probe.classify_dll("MSVCP140.dll"), "vc-runtime")

            out_dir = root / "out"
            args = ucrt_probe.parse_args(["--out", str(out_dir), "--libs", "sqlite,blake3,lz4"])
            summary = ucrt_probe.run_probes(args)
            poc_dir = out_dir / "windows-poc"
            for name in ("host.json", "link.json", "abi.json", "vendor.json", "decision.md"):
                self.assertTrue((poc_dir / name).is_file(), f"missing {name}")
            host_doc = json.loads((poc_dir / "host.json").read_text(encoding="utf-8"))
            link_doc = json.loads((poc_dir / "link.json").read_text(encoding="utf-8"))
            abi_doc = json.loads((poc_dir / "abi.json").read_text(encoding="utf-8"))
            vendor_doc = json.loads((poc_dir / "vendor.json").read_text(encoding="utf-8"))
            decision_md = (poc_dir / "decision.md").read_text(encoding="utf-8")

            self.assertEqual(host_doc["id"], "P07-01")
            self.assertEqual(link_doc["status"], "blocked")
            self.assertEqual(abi_doc["status"], "blocked")
            self.assertEqual(vendor_doc["status"], "blocked")
            self.assertIn(summary["decision"], ("BLOCKED", "NO-GO"))
            self.assertNotEqual(summary["decision"], "GO")
            self.assertIn("MinGW-w64/UCRT", decision_md)

            # Decision must NOT return GO when PRIORITY_VENDORS are omitted from vendor_doc.
            ok_doc = {"status": "passed", "missingPrerequisites": [], "vcRuntimeImports": {}}
            subset_vendor = {"status": "passed", "vendors": {"zlib-ng": {"status": "passed"}}}
            dec, _ = ucrt_probe.render_decision_md(ok_doc, ok_doc, ok_doc, subset_vendor)
            self.assertNotEqual(dec, "GO")

            # Supplied agni failing to launch must mark host status failed.
            bad_agni = root / "bad_agni.cmd"
            bad_agni.write_text("@exit /b 9\r\n", encoding="utf-8")
            h_bad = ucrt_probe.probe_host(agni=bad_agni, clang=None, lld=None, ar=None, readobj=None)
            self.assertIn("agni", h_bad["launchFailures"])

    def test_hyphen_defaultlib_and_glibc_floor_checks(self) -> None:
        # GLIBC floor validation
        verifier._check_glibc_floor(["GLIBC_2.17", "GLIBC_2.39", "GCC_3.0"], "2.39", "probe PIE")
        with self.assertRaisesRegex(verifier.SdkVerifyError, "exceeding declared glibcFloor"):
            verifier._check_glibc_floor(["GLIBC_2.40"], "2.39", "probe PIE")
        with self.assertRaisesRegex(verifier.SdkVerifyError, "invalid glibcFloor"):
            verifier._check_glibc_floor(["GLIBC_2.17"], "", "probe PIE")

        # Hyphen-prefixed -defaultlib: caught in all 4 tools
        obj_hyphen = _make_coff_obj(0x8664, " -defaultlib:libcmt.lib ")
        with self.assertRaisesRegex(producer.SdkBuildError, "forbidden MSVC directive"):
            producer._check_coff_object(obj_hyphen, 0x8664, "hyphen.o")
        with self.assertRaisesRegex(verifier.SdkVerifyError, "forbidden MSVC directive"):
            verifier._check_coff_object(obj_hyphen, 0x8664, "hyphen.o")
        with self.assertRaisesRegex(stage_vendors.vendor_c.Refused, "MSVC directive"):
            stage_vendors._inspect_coff_member(obj_hyphen, 0x8664, "ucrt", "hyphen.o")
        with tempfile.TemporaryDirectory(prefix="agni-hyp-") as td:
            p = Path(td) / "hyphen.o"
            p.write_bytes(obj_hyphen)
            self.assertTrue(ucrt_probe._check_coff_drectve_clean(p))


if __name__ == "__main__":
    unittest.main()

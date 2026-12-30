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
import verify_target_sdk as verifier  # noqa: E402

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

            # 1. Bad schema
            bad_schema = self._clone_sdk(root / "bad-schema")
            m = json.loads((bad_schema / "target-sdk.json").read_text(encoding="utf-8"))
            m["schema"] = 2
            (bad_schema / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
            _update_inventory_entry(bad_schema, "target-sdk.json")
            with self.assertRaisesRegex(verifier.SdkVerifyError, "schema"):
                verifier.verify_sdk(bad_schema, run_probe=False)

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


if __name__ == "__main__":
    unittest.main()

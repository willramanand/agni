#!/usr/bin/env python3
"""A5-05 / A5-07 packaging verifier & real NDK ELF/build-ID parity tests."""

from __future__ import annotations

import os
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
VERIFIER_DIR = REPO_ROOT / "tools" / "android" / "device-runner"
sys.path.insert(0, str(VERIFIER_DIR))
import verify_packaging as vp  # type: ignore


PINNED_NDK = Path(r"C:\repos\android-work\state\sdk\ndk\30.0.16248370")


def make_synthetic_elf64(e_type: int = 3, e_machine: int = 183, pt_load_align: int = 16384, with_interp: bool = False) -> bytes:
    buf = bytearray(256)
    buf[0:4] = b"\x7fELF"
    buf[4] = 2  # ELFCLASS64
    buf[5] = 1  # little-endian
    struct.pack_into("<HH", buf, 16, e_type, e_machine)
    e_phoff = 64
    e_phentsize = 56
    ph_count = 2 if with_interp else 1
    struct.pack_into("<Q", buf, 32, e_phoff)
    struct.pack_into("<HH", buf, 54, e_phentsize, ph_count)
    # PT_LOAD
    struct.pack_into("<I", buf, e_phoff, 1)
    struct.pack_into("<Q", buf, e_phoff + 48, pt_load_align)
    if with_interp:
        off = e_phoff + e_phentsize
        struct.pack_into("<I", buf, off, 3)  # PT_INTERP
    return bytes(buf)


class PackagingVerifierTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="agni-a5-pkg-")
        self.tmp = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_synthetic_elf_checks(self) -> None:
        ok_arm64 = vp.inspect_elf_bytes_basic(make_synthetic_elf64(3, 183, 16384, False), "arm64-v8a")
        self.assertTrue(ok_arm64["ok"], ok_arm64)

        ok_x64 = vp.inspect_elf_bytes_basic(make_synthetic_elf64(3, 62, 16384, False), "x86_64")
        self.assertTrue(ok_x64["ok"], ok_x64)

        bad_align = vp.inspect_elf_bytes_basic(make_synthetic_elf64(3, 183, 4096, False), "arm64-v8a")
        self.assertFalse(bad_align["ok"])
        self.assertTrue(any("16384" in e for e in bad_align["errors"]))

        bad_interp = vp.inspect_elf_bytes_basic(make_synthetic_elf64(3, 183, 16384, True), "arm64-v8a")
        self.assertFalse(bad_interp["ok"])
        self.assertTrue(any("PT_INTERP" in e for e in bad_interp["errors"]))

        bad_mach = vp.inspect_elf_bytes_basic(make_synthetic_elf64(3, 62, 16384, False), "arm64-v8a")
        self.assertFalse(bad_mach["ok"])
        self.assertTrue(any("machine mismatch" in e for e in bad_mach["errors"]))

    def test_zip_16k_alignment_checks(self) -> None:
        # Unaligned stored .so
        unaligned_apk = self.tmp / "unaligned.apk"
        with zipfile.ZipFile(unaligned_apk, "w", compression=zipfile.ZIP_STORED) as zf:
            zf.writestr("lib/arm64-v8a/libtest.so", b"\x00" * 64)
        res = vp.check_zip_16k_alignment(unaligned_apk)
        self.assertFalse(res["ok"])

        # Compressed .so rejected
        compressed_apk = self.tmp / "compressed.apk"
        with zipfile.ZipFile(compressed_apk, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("lib/arm64-v8a/libtest.so", b"\x00" * 64)
        res = vp.check_zip_16k_alignment(compressed_apk)
        self.assertFalse(res["ok"])
        self.assertIn("compressed", res["unaligned"][0]["reason"])

        # Properly 16 KB aligned stored .so using ZIP extra field padding
        aligned_apk = self.tmp / "aligned.apk"
        entry_name = "lib/arm64-v8a/libtest.so"
        header_base = 30 + len(entry_name.encode("utf-8"))
        pad = (16384 - (header_base % 16384)) % 16384
        zi = zipfile.ZipInfo(entry_name)
        zi.compress_type = zipfile.ZIP_STORED
        zi.extra = b"\x00" * pad
        with zipfile.ZipFile(aligned_apk, "w") as zf:
            zf.writestr(zi, b"\x00" * 64)
        res = vp.check_zip_16k_alignment(aligned_apk)
        self.assertTrue(res["ok"], res)

    def test_aar_missing_classes_jar_rejected(self) -> None:
        bad_aar = self.tmp / "bad.aar"
        with zipfile.ZipFile(bad_aar, "w") as zf:
            zf.writestr("AndroidManifest.xml", "<manifest/>")
        res = vp.verify_aar(bad_aar, None, [])
        self.assertFalse(res["ok"])
        self.assertTrue(any("classes.jar" in e for e in res["errors"]))

    def test_real_ndk_dso_audit_and_symbol_build_id_parity(self) -> None:
        ndk = Path(os.environ.get("AGNI_ANDROID_NDK", str(PINNED_NDK)))
        clang = vp.find_ndk_tool("clang", ndk)
        strip = vp.find_ndk_tool("llvm-strip", ndk)
        readelf = vp.find_ndk_tool("llvm-readelf", ndk)
        if not (clang and strip and readelf):
            self.skipTest("NDK r30 not present in environment")

        src = self.tmp / "probe.c"
        src.write_text(
            "#include <stdint.h>\n"
            "int32_t agni_probe_total(int64_t q, int64_t p, int64_t* out) {\n"
            "  if (q < 0 || p < 0) return 1;\n"
            "  if (q > 0 && p > 9223372036854775807LL / q) return 2;\n"
            "  *out = q * p;\n"
            "  return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        for abi, triple in (("arm64-v8a", "aarch64-linux-android28"), ("x86_64", "x86_64-linux-android28")):
            unstripped = self.tmp / f"unstripped_{abi}.so"
            stripped = self.tmp / f"stripped_{abi}.so"
            proc = subprocess.run(
                [
                    str(clang), f"--target={triple}", "-shared", "-fPIC", "-g", "-O2",
                    "-Wl,-soname,libagni_probe.so",
                    "-Wl,-z,defs",
                    "-Wl,-z,max-page-size=16384",
                    "-Wl,--build-id=sha1",
                    "-o", str(unstripped), str(src),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            sproc = subprocess.run(
                [str(strip), "--strip-unneeded", "-o", str(stripped), str(unstripped)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(sproc.returncode, 0, sproc.stderr)

            audit = vp.audit_so_with_readelf(stripped, abi, readelf)
            self.assertTrue(audit["ok"], audit)
            self.assertEqual(audit["soname"], "libagni_probe.so")
            self.assertIsNotNone(audit["build_id"])
            self.assertGreaterEqual(audit["basic"]["min_pt_load_align"], 16384)

            pair = vp.verify_symbol_pair(
                stripped, unstripped, readelf,
                vp.find_ndk_tool("ndk-stack", ndk),
                vp.find_ndk_tool("llvm-symbolizer", ndk),
            )
            self.assertTrue(pair["ok"], pair)


if __name__ == "__main__":
    unittest.main()

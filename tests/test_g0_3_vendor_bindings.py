"""Tests for G0.3 Phase 3: stdlib vendor C-FFI generation via `clynx bind-c --cimport` and runtime smoke tests.

Usage:
  python -I tests/test_g0_3_vendor_bindings.py [clynx.exe] [clynxc.exe] [-v]
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
GEN_BIND = REPO / "scripts" / "gen_vendor_bindings.py"
VENDOR_C = REPO / "scripts" / "vendor_c.py"
EXE = ".exe" if os.name == "nt" else ""
STD_VENDOR_LIBS = ("argon2", "aws-lc", "blake3", "llhttp", "lz4", "nghttp2", "zlib-ng", "zstd")

sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402


def pop_tool_args() -> tuple[Path, Path]:
    clynx = REPO / "build-release" / f"clynx{EXE}"
    clynxc = REPO / "build-release" / f"clynxc{EXE}"
    rest: list[str] = []
    pos: list[str] = []
    for arg in sys.argv[1:]:
        if not arg.startswith("-") and (
            arg.endswith(f"clynx{EXE}") or arg.endswith(f"clynxc{EXE}") or Path(arg).is_file()
        ):
            pos.append(arg)
        else:
            rest.append(arg)
    if len(pos) >= 1:
        clynx = Path(pos[0])
    if len(pos) >= 2:
        clynxc = Path(pos[1])
    sys.argv = [sys.argv[0], *rest]
    return clynx.resolve(), clynxc.resolve()


CLYNX_BIN, CLYNXC_BIN = pop_tool_args()


def find_vendor_cache() -> Path:
    for cand in (
        REPO / "build-release" / "vendor-cache",
        Path("C:/repos/cairn/build-release/vendor-cache"),
    ):
        if cand.is_dir():
            return cand
    raise RuntimeError("vendor-cache directory not found")


def find_built_root(work: Path) -> Path:
    local = REPO / "build-release" / "vendor-built"
    if local.is_dir() and all((local / lib / "include").is_dir() for lib in STD_VENDOR_LIBS):
        return local
    cache = find_vendor_cache()
    built = work / "vendor-built"
    built.mkdir(parents=True, exist_ok=True)
    env = vendor_c.msvc_environment()
    for lib in STD_VENDOR_LIBS:
        if not (built / lib / "include").is_dir():
            subprocess.run(
                [sys.executable, "-I", str(VENDOR_C), "build", lib, "--cache", str(cache), "--out", str(built / lib)],
                check=True,
                env=env,
            )
    return built


def find_vendor_stage(built_root: Path, work: Path) -> Path:
    for cand in (
        REPO / "build-release" / "vendor-stage",
        Path("C:/repos/cairn/build-release/vendor-stage"),
    ):
        if cand.is_dir() and all((cand / lib / "ARCHIVES").is_file() for lib in STD_VENDOR_LIBS):
            return cand
    stage = work / "vendor-stage"
    stage.mkdir(parents=True, exist_ok=True)
    for lib in STD_VENDOR_LIBS:
        subprocess.run(
            [sys.executable, "-I", str(VENDOR_C), "stage", lib, "--built", str(built_root / lib), "--into", str(stage)],
            check=True,
        )
    return stage


class G03VendorBindingsTests(unittest.TestCase):
    tmp_root: Path
    built_root: Path
    stage_root: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp_root = Path(tempfile.mkdtemp(prefix="g03-vendor-bind-"))
        cls.built_root = find_built_root(cls.tmp_root)
        cls.stage_root = find_vendor_stage(cls.built_root, cls.tmp_root)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp_root, ignore_errors=True)

    def test_regeneration_check_and_cimport_cache_hit(self) -> None:
        cimport_cache = self.tmp_root / "cimport_cache"
        res = subprocess.run(
            [
                sys.executable,
                "-I",
                str(GEN_BIND),
                "--all",
                "--built-root",
                str(self.built_root),
                "--crux",
                str(CLYNX_BIN),
                "--cimport-cache",
                str(cimport_cache),
                "--check",
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        self.assertEqual(res.returncode, 0, f"{res.stdout}\n{res.stderr}")
        for lib in STD_VENDOR_LIBS:
            lib_cache = cimport_cache / lib
            cx_files = list(lib_cache.glob("linux-x64-*.cx"))
            man_files = list(lib_cache.glob("linux-x64-*.manifest.toml"))
            self.assertEqual(len(cx_files), 1, f"{lib}: {list(lib_cache.iterdir())}")
            self.assertEqual(len(man_files), 1, f"{lib}: {list(lib_cache.iterdir())}")
            manifest = tomllib.loads(man_files[0].read_text(encoding="utf-8"))
            self.assertEqual(manifest["target"], "linux-x64")

        # Warm second run preserves cached `.cx` mtime and reports cache hit cleanly.
        b3_cx = next((cimport_cache / "blake3").glob("linux-x64-*.cx"))
        mtime_1 = b3_cx.stat().st_mtime_ns
        res2 = subprocess.run(
            [
                sys.executable,
                "-I",
                str(GEN_BIND),
                "blake3",
                "--built",
                str(self.built_root / "blake3"),
                "--crux",
                str(CLYNX_BIN),
                "--cimport-cache",
                str(cimport_cache),
                "--check",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(res2.returncode, 0, f"{res2.stdout}\n{res2.stderr}")
        self.assertEqual(b3_cx.stat().st_mtime_ns, mtime_1)

        direct_hit = subprocess.run(
            [
                str(CLYNX_BIN),
                "bind-c",
                "--cimport",
                "--header",
                "blake3_umbrella.h",
                "--module",
                "std::sys::vendor::blake3",
                "--target",
                "linux-x64",
                "--caller-dir",
                str(cimport_cache / "umbrellas" / "blake3"),
                "--cache-dir",
                str(cimport_cache / "blake3"),
                "--include",
                str(self.built_root / "blake3" / "include"),
                "--system-include",
                str(REPO / "third_party" / "vendor" / "_bind_sys"),
                "--strip-prefix",
                "crux_blake3_1_8_",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(direct_hit.returncode, 0, direct_hit.stderr)
        self.assertIn("is up to date", direct_hit.stdout)

        # Drift check fails non-zero when committed file is altered.
        tampered = self.tmp_root / "tampered_zlib.cx"
        orig = (REPO / "stdlib" / "std" / "sys" / "vendor" / "zlib.cx").read_text(encoding="utf-8")
        tampered.write_text("// tampered\n" + orig, encoding="utf-8", newline="\n")
        drift = subprocess.run(
            [
                sys.executable,
                "-I",
                str(GEN_BIND),
                "zlib-ng",
                "--built",
                str(self.built_root / "zlib-ng"),
                "--crux",
                str(CLYNX_BIN),
                "--cimport-cache",
                str(cimport_cache),
                "--out",
                str(tampered),
                "--check",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(drift.returncode, 1)

    def test_stdlib_vendor_smoke_compile_and_run(self) -> None:
        smoke_dir = self.tmp_root / "smoke"
        smoke_dir.mkdir(parents=True, exist_ok=True)
        src = smoke_dir / "vendor_smoke.cx"
        exe = smoke_dir / f"vendor_smoke{EXE}"
        src.write_text(
            'module main;\n'
            'import std::sys::vendor::zlib as vz;\n'
            'import std::sys::vendor::zstd as vzstd;\n'
            'import std::sys::vendor::lz4 as vlz4;\n'
            'import std::sys::vendor::blake3 as vb3;\n'
            'import std::sys::vendor::argon2 as va2;\n'
            'import std::sys::vendor::llhttp as vhttp;\n'
            'import std::sys::vendor::nghttp2 as vh2;\n'
            'import std::sys::vendor::awslc as vssl;\n'
            'import std::crypto::blake3;\n'
            'import std::crypto::sha2;\n'
            '\n'
            'fn main(): i32 {\n'
            '    // 1. High-level stdlib wrappers backed by generated vendor bindings.\n'
            '    let b3 = blake3::blake3("hello".bytes());\n'
            '    let s256 = sha2::sha256("hello".bytes());\n'
            '    if (b3[0] == 0 && s256[0] == 0) { return 1; }\n'
            '\n'
            '    // 2. Direct vendored FFI symbol calls across all 8 generated vendor modules.\n'
            '    unsafe {\n'
            '        if (vz::zlibng_version() == null) { return 2; }\n'
            '        if (vzstd::ZSTD_versionNumber() < 10500) { return 3; }\n'
            '        if (vlz4::LZ4_versionNumber() < 10900) { return 4; }\n'
            '        if (vb3::blake3_version() == null) { return 5; }\n'
            '        if (va2::argon2_error_message(0) == null) { return 6; }\n'
            '        var settings = vhttp::llhttp_settings_t {\n'
            '            on_message_begin: null, on_protocol: null, on_url: null, on_status: null, on_method: null,\n'
            '            on_version: null, on_header_field: null, on_header_value: null,\n'
            '            on_chunk_extension_name: null, on_chunk_extension_value: null,\n'
            '            on_headers_complete: null, on_body: null, on_message_complete: null,\n'
            '            on_protocol_complete: null, on_url_complete: null, on_status_complete: null,\n'
            '            on_method_complete: null, on_version_complete: null, on_header_field_complete: null,\n'
            '            on_header_value_complete: null, on_chunk_extension_name_complete: null,\n'
            '            on_chunk_extension_value_complete: null, on_chunk_header: null,\n'
            '            on_chunk_complete: null, on_reset: null,\n'
            '        };\n'
            '        vhttp::llhttp_settings_init(&raw mut settings);\n'
            '        if (vhttp::llhttp_errno_name(vhttp::llhttp_errno.HPE_OK) == null) { return 6; }\n'
            '        var cb: vh2::nghttp2_session_callbacks*? = null;\n'
            '        if (vh2::nghttp2_session_callbacks_new((&raw mut cb).cast<vh2::nghttp2_session_callbacks*>()) != 0 || cb == null) { return 7; }\n'
            '        vh2::nghttp2_session_callbacks_del(cb);\n'
            '        vssl::CRYPTO_library_init();\n'
            '        if (vssl::EVP_sha256() == null) { return 8; }\n'
            '    }\n'
            '    return 0;\n'
            '}\n',
            encoding="utf-8",
        )
        env = vendor_c.msvc_environment()
        env["CRUX_INTERNAL_VENDOR_ROOT"] = str(self.stage_root)
        env["CLYNX_DAEMON"] = "off"
        bld = subprocess.run(
            [str(CLYNXC_BIN), "build", str(src), "-o", str(exe), "--no-daemon"],
            capture_output=True,
            text=True,
            env=env,
            check=False,
        )
        self.assertEqual(bld.returncode, 0, f"{bld.stdout}\n{bld.stderr}")
        run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
        self.assertEqual(run.returncode, 0, f"smoke exit={run.returncode}\n{run.stdout}\n{run.stderr}")


if __name__ == "__main__":
    unittest.main()

"""Tests for G0.3 Phase 1: C header interop core engine (confinement, pkg-config, Tier 1 + clang fallback, request-keyed cache).

Usage:
  python -I tests/test_g0_3_c_import.py [clynx.exe] [clynxc.exe] [-v]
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
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402
EXE = ".exe" if os.name == "nt" else ""
HOST_TARGET = "windows-x64" if os.name == "nt" else "linux-x64"


def pop_tool_args() -> tuple[Path, Path]:
    clynx = REPO / "build-release" / f"clynx{EXE}"
    clynxc = REPO / "build-release" / f"clynxc{EXE}"
    rest: list[str] = []
    pos: list[str] = []
    for arg in sys.argv[1:]:
        if not arg.startswith("-") and (arg.endswith(f"clynx{EXE}") or arg.endswith(f"clynxc{EXE}") or Path(arg).is_file()):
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


def find_clang() -> str:
    for candidate in (
        os.environ.get("CLYNX_CLANG", ""),
        os.environ.get("CRUX_CLANG", ""),
        "C:/Program Files/LLVM/bin/clang.exe" if os.name == "nt" else "clang",
        "clang",
    ):
        if candidate and (Path(candidate).is_file() or shutil.which(candidate)):
            return candidate
    raise RuntimeError("clang compiler executable not found for test helper build")


CLANG_BIN = find_clang()

MOCK_PKG_CONFIG_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    const char* mode = getenv("MOCK_PKG_MODE");
    if (!mode) mode = "ok";
    const char* inc = getenv("MOCK_PKG_INC");
    const char* sys_inc = getenv("MOCK_PKG_SYS");
    const char* lib_dir = getenv("MOCK_PKG_LIB");
    if (strcmp(mode, "bad_plugin") == 0) {
        printf("-I%s -fplugin=/tmp/evil.so\n", inc ? inc : ".");
        return 0;
    }
    if (strcmp(mode, "bad_colon_lib") == 0) {
        printf("-l:libevil.a\n");
        return 0;
    }
    if (strcmp(mode, "bad_flag_spec") == 0) {
        printf("-Wl,--no-as-needed\n");
        return 0;
    }
    if (strcmp(mode, "bad_dash_inc") == 0) {
        printf("-I-evil\n");
        return 0;
    }
    if (strcmp(mode, "bad_rsp_inc") == 0) {
        printf("-L@evil.rsp\n");
        return 0;
    }
    (void)argc;
    (void)argv;
    printf("-I\"%s\" -isystem \"%s\" -DMOCK_PKG_ENABLED=77 -lmyz -L\"%s\"\n",
           inc ? inc : ".", sys_inc ? sys_inc : ".", lib_dir ? lib_dir : ".");
    return 0;
}
"""


class G03CImportTests(unittest.TestCase):
    tmp_root: Path
    mock_pkg_exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp_root = Path(tempfile.mkdtemp(prefix="g03-cimport-"))
        cls.mock_pkg_exe = cls.tmp_root / f"mock_pkg_config{EXE}"
        src = cls.tmp_root / "mock_pkg_config.c"
        src.write_text(MOCK_PKG_CONFIG_C, encoding="utf-8")
        res = subprocess.run(
            [CLANG_BIN, str(src), "-o", str(cls.mock_pkg_exe)],
            capture_output=True,
            text=True,
            env=vendor_c.msvc_environment(),
            check=False,
        )
        if res.returncode != 0:
            raise RuntimeError(f"failed to compile mock_pkg_config:\n{res.stdout}\n{res.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp_root, ignore_errors=True)

    def run_bind(
        self, args: list[str], env: dict[str, str] | None = None
    ) -> subprocess.CompletedProcess[str]:
        merged = os.environ.copy()
        if env:
            merged.update(env)
        return subprocess.run(
            [str(CLYNX_BIN), "bind-c", *args],
            capture_output=True,
            text=True,
            env=merged,
            check=False,
        )

    def test_header_spec_and_confinement_rejections(self) -> None:
        work = self.tmp_root / "confine"
        pkg = work / "pkg"
        (pkg / "inc").mkdir(parents=True)
        outside = work / "secret.h"
        outside.write_text("#define SECRET 1\n", encoding="utf-8")
        evil = pkg / "inc" / "evil.h"
        evil.write_text('#include "../../secret.h"\nint ok(void);\n', encoding="utf-8")

        for bad_spec in (
            "../secret.h",
            "inc\\evil.h",
            "/abs/foo.h",
            "C:\\foo.h",
            "\\\\server\\s\\foo.h",
            "<bad.h",
        ):
            res = self.run_bind([
                "--cimport",
                "--header", bad_spec,
                "--module", "c::bad",
                "--target", HOST_TARGET,
                "--caller-dir", str(pkg),
                "--cache-dir", str(work / "cache"),
            ])
            self.assertNotEqual(res.returncode, 0, bad_spec)

        # Dependency mode refuses ${ENV} path roots.
        res_dep = self.run_bind(
            [
                "--cimport",
                "--dependency",
                "--env-include", "${TEST_ENV_ROOT}/inc",
                "--header", "inc/evil.h",
                "--module", "c::dep",
                "--target", HOST_TARGET,
                "--caller-dir", str(pkg),
                "--cache-dir", str(work / "cache"),
            ],
            env={"TEST_ENV_ROOT": str(pkg)},
        )
        self.assertNotEqual(res_dep.returncode, 0)
        self.assertIn("PKG0001", res_dep.stderr)

        # Transitive include outside declared roots rejected by both libclang and clang fallback.
        for extra in ([], ["--force-clang-fallback", "--clang-bin", CLANG_BIN]):
            res_esc = self.run_bind([
                "--cimport",
                *extra,
                "--header", "inc/evil.h",
                "--module", "c::esc",
                "--target", HOST_TARGET,
                "--caller-dir", str(pkg),
                "--confine", str(pkg),
                "--cache-dir", str(work / "cache_esc"),
            ])
            self.assertNotEqual(res_esc.returncode, 0, str(extra))
            self.assertIn("outside", res_esc.stderr)

    def test_pkg_config_security_and_allowlist(self) -> None:
        work = self.tmp_root / "pkgcfg"
        inc = work / "inc"
        sys_inc = work / "sys"
        lib_dir = work / "lib"
        inc.mkdir(parents=True)
        sys_inc.mkdir(parents=True)
        lib_dir.mkdir(parents=True)
        (inc / "sample.h").write_text(
            "#ifdef MOCK_PKG_ENABLED\n#define PKG_OK MOCK_PKG_ENABLED\n#endif\n",
            encoding="utf-8",
        )
        (sys_inc / "sys_empty.h").write_text("", encoding="utf-8")

        base_env = {
            "MOCK_PKG_INC": str(inc),
            "MOCK_PKG_SYS": str(sys_inc),
            "MOCK_PKG_LIB": str(lib_dir),
        }

        # Spec starting with '-' rejected cleanly before invocation.
        bad_spec = self.run_bind([
            "--cimport",
            "--pkg-config", "--cflags",
            "--pkg-config-bin", str(self.mock_pkg_exe),
            "--header", "sample.h",
            "--module", "c::p1",
            "--target", HOST_TARGET,
            "--caller-dir", str(inc),
            "--cache-dir", str(work / "c1"),
        ], env=base_env)
        self.assertNotEqual(bad_spec.returncode, 0)
        self.assertIn("PKG0001", bad_spec.stderr)

        # Dependency mode forbids pkg_config.
        dep_pkg = self.run_bind([
            "--cimport",
            "--dependency",
            "--pkg-config", "myz",
            "--pkg-config-bin", str(self.mock_pkg_exe),
            "--header", "sample.h",
            "--module", "c::p2",
            "--target", HOST_TARGET,
            "--caller-dir", str(inc),
            "--cache-dir", str(work / "c2"),
        ], env=base_env)
        self.assertNotEqual(dep_pkg.returncode, 0)
        self.assertIn("PKG0001", dep_pkg.stderr)

        # Disallowed compiler flags emitted by pkg-config must be rejected.
        for bad_mode in ("bad_plugin", "bad_colon_lib", "bad_flag_spec", "bad_dash_inc", "bad_rsp_inc"):
            res = self.run_bind(
                [
                    "--cimport",
                    "--pkg-config", "myz",
                    "--pkg-config-bin", str(self.mock_pkg_exe),
                    "--header", "sample.h",
                    "--module", "c::badflag",
                    "--target", HOST_TARGET,
                    "--caller-dir", str(inc),
                    "--cache-dir", str(work / f"c_{bad_mode}"),
                ],
                env={**base_env, "MOCK_PKG_MODE": bad_mode},
            )
            self.assertNotEqual(res.returncode, 0, bad_mode)
            self.assertIn("PKG0001", res.stderr)

        # Valid pkg-config flags propagate -I and -D cleanly (including under --confine)!
        out_cx = work / "pkg_ok.cx"
        ok = self.run_bind(
            [
                "--cimport",
                "--pkg-config", "myz >= 1.0",
                "--pkg-config-bin", str(self.mock_pkg_exe),
                "--confine", str(work),
                "--header", "sample.h",
                "--module", "c::sample",
                "--target", HOST_TARGET,
                "--caller-dir", str(work),
                "--out", str(out_cx),
            ],
            env={**base_env, "MOCK_PKG_MODE": "ok"},
        )
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn("pub const PKG_OK: c_int = 77;", out_cx.read_text(encoding="utf-8"))

    def test_tier1_translation_string_macros_and_clang_fallback(self) -> None:
        work = self.tmp_root / "tier1"
        inc = work / "inc"
        inc.mkdir(parents=True)
        header = inc / "demo.h"
        header.write_text(
            '#include "sub.h"\n'
            '#define DEMO_VER "1.3." "1"\n'
            '#define DEMO_CTRL "a\\x07" "b"\n'
            '#define DEMO_BITS (1u << 5)\n'
            '#define DEMO_BIG 3000000000\n'
            '#define DEMO_MUL(x) ((x) * 2)\n'
            'struct OpaqueCtx;\n'
            'struct Vec2 { int x; long w_or_l; int grid[2][3]; };\n'
            'typedef struct { int flag; } AnonRec;\n'
            'union Cell { int i; double d; };\n'
            'enum Mode { MODE_A = 0, MODE_B = 5 };\n'
            'typedef int (*demo_cb)(const char* msg, int code);\n'
            'static inline int helper_inline(int x) { return x + 1; }\n'
            'void take_const_pp(const int** pp);\n'
            'int demo_apply(struct OpaqueCtx* ctx, struct Vec2 v, union Cell c, AnonRec r, demo_cb cb);\n',
            encoding="utf-8",
        )
        (inc / "sub.h").write_text("#define SUB_MAGIC 99\n", encoding="utf-8")

        for mode_name, extra_args in (
            ("libclang", []),
            ("clang-ast-fallback", ["--force-clang-fallback", "--clang-bin", CLANG_BIN]),
        ):
            out_win = work / f"demo_{mode_name}_win.cx"
            res_win = self.run_bind([
                "--cimport",
                *extra_args,
                "--header", "inc/demo.h",
                "--module", "c::demo",
                "--target", "windows-x64",
                "--caller-dir", str(work),
                "--out", str(out_win),
            ])
            self.assertEqual(res_win.returncode, 0, f"{mode_name}: {res_win.stderr}")
            cx_text = out_win.read_text(encoding="utf-8")
            self.assertIn("import std::ffi::CStr;", cx_text)
            self.assertIn('pub const DEMO_VER: CStr = c"1.3.1";', cx_text)
            self.assertIn('pub const DEMO_CTRL: CStr = c"a\\u{07}b";', cx_text)
            self.assertIn("pub const SUB_MAGIC: c_int = 99;", cx_text)
            self.assertIn("DEMO_BITS", cx_text)
            self.assertIn("pub const DEMO_BIG: i64 = 3000000000;", cx_text)
            self.assertIn("pub c opaque OpaqueCtx;", cx_text)
            self.assertIn("pub c struct Vec2", cx_text)
            self.assertIn("pub grid: c_int[3][2];", cx_text)
            self.assertIn("pub c struct AnonRec", cx_text)
            self.assertIn("pub c union Cell", cx_text)
            self.assertIn("pub c enum Mode: c_int", cx_text)
            self.assertIn("pub type demo_cb = extern C fn", cx_text)
            self.assertIn("pp: (const c_int*)*?", cx_text)
            self.assertIn("pub extern C fn demo_apply", cx_text)
            self.assertIn("helper_inline: no external linkage (static / inline)", cx_text)
            self.assertIn("DEMO_MUL: function-like macros are not bound", cx_text)

            # Verify emitted Clynx code compiles cleanly with clynxc.exe + caller unsafe call!
            mod_root = work / f"mod_{mode_name}"
            (mod_root / "c").mkdir(parents=True, exist_ok=True)
            (mod_root / "c" / "demo.cx").write_text(cx_text, encoding="utf-8")
            caller = mod_root / "caller.cx"
            caller.write_text(
                "module test_caller;\n"
                "import std::ffi::CStr;\n"
                "import c::demo;\n"
                "fn check_use(): i32 {\n"
                "    let v: CStr = demo::DEMO_VER;\n"
                "    if (v.len() != 5) { return 1; }\n"
                "    return demo::SUB_MAGIC as i32;\n"
                "}\n"
                "fn main(): i32 { return check_use(); }\n",
                encoding="utf-8",
            )
            chk = subprocess.run(
                [str(CLYNXC_BIN), "check", "--module-root", str(mod_root), str(caller)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(chk.returncode, 0, f"{mode_name} clynxc check failed:\n{chk.stdout}\n{chk.stderr}")

            # Verify Linux target emits c_uint enum (LP64 default).
            out_lin = work / f"demo_{mode_name}_lin.cx"
            res_lin = self.run_bind([
                "--cimport",
                *extra_args,
                "--header", "inc/demo.h",
                "--module", "c::demo",
                "--target", "linux-x64",
                "--caller-dir", str(work),
                "--out", str(out_lin),
            ])
            self.assertEqual(res_lin.returncode, 0, res_lin.stderr)
            self.assertIn("pub c enum Mode: c_uint", out_lin.read_text(encoding="utf-8"))

        # Automatic fallback when CLYNX_LIBCLANG points to a missing library in --cimport mode!
        auto_out = work / "demo_auto_fb.cx"
        auto_res = self.run_bind(
            [
                "--cimport",
                "--clang-bin", CLANG_BIN,
                "--header", "inc/demo.h",
                "--module", "c::demo",
                "--target", HOST_TARGET,
                "--caller-dir", str(work),
                "--out", str(auto_out),
            ],
            env={"CLYNX_LIBCLANG": str(work / f"does_not_exist_libclang{EXE}")},
        )
        self.assertEqual(auto_res.returncode, 0, auto_res.stderr)
        self.assertIn('pub const DEMO_VER: CStr = c"1.3.1";', auto_out.read_text(encoding="utf-8"))

    def test_request_keyed_cache_hit_and_invalidation(self) -> None:
        work = self.tmp_root / "req_cache"
        inc = work / "inc"
        cache_dir = work / ".clynx" / "cimport"
        inc.mkdir(parents=True)
        (inc / "sub.h").write_text("#define CACHE_VAL 10\n", encoding="utf-8")
        (inc / "top.h").write_text('#include "sub.h"\nint top_fn(void);\n', encoding="utf-8")

        base_args = [
            "--cimport",
            "--header", "inc/top.h",
            "--module", "c::top",
            "--target", HOST_TARGET,
            "--caller-dir", str(work),
            "--cache-dir", str(cache_dir),
        ]

        # 1. Cold run generates <target>-<req_hash>.{cx,manifest.toml}
        r1 = self.run_bind(base_args)
        self.assertEqual(r1.returncode, 0, r1.stderr)
        cx_files = list(cache_dir.glob(f"{HOST_TARGET}-*.cx"))
        man_files = list(cache_dir.glob(f"{HOST_TARGET}-*.manifest.toml"))
        self.assertEqual(len(cx_files), 1)
        self.assertEqual(len(man_files), 1)
        cx_path = cx_files[0]
        mtime_1 = cx_path.stat().st_mtime_ns
        manifest = tomllib.loads(man_files[0].read_text(encoding="utf-8"))
        req_hash = cx_path.stem.rsplit("-", 1)[1]
        self.assertEqual(manifest["key"], req_hash)
        self.assertIn("pub const CACHE_VAL: c_int = 10;", cx_path.read_text(encoding="utf-8"))

        # 2. Warm hit skips regeneration completely ("up to date", same mtime).
        r2 = self.run_bind(base_args)
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertIn("is up to date", r2.stdout)
        self.assertEqual(cx_path.stat().st_mtime_ns, mtime_1)

        # 3. Transitive included header edit invalidates cache and regenerates cleanly.
        (inc / "sub.h").write_text("#define CACHE_VAL 22\n", encoding="utf-8")
        r3 = self.run_bind(base_args)
        self.assertEqual(r3.returncode, 0, r3.stderr)
        self.assertNotIn("is up to date", r3.stdout)
        self.assertIn("pub const CACHE_VAL: c_int = 22;", cx_path.read_text(encoding="utf-8"))

        # 4. Tampered .cx file fails output digest check and triggers clean regeneration.
        cx_path.write_text("// tampered output\n", encoding="utf-8")
        r4 = self.run_bind(base_args)
        self.assertEqual(r4.returncode, 0, r4.stderr)
        self.assertIn("pub const CACHE_VAL: c_int = 22;", cx_path.read_text(encoding="utf-8"))

        # 5. Uncacheable (non-ASCII transitive path) writes zero manifest key so stale hits fail.
        uncache_dir = work / "uncache"
        (inc / "sub_café.h").write_text("#define CAFE 1\n", encoding="utf-8")
        (inc / "cafe_top.h").write_text('#include "sub_café.h"\n', encoding="utf-8")
        for extra in ([], ["--force-clang-fallback", "--clang-bin", CLANG_BIN]):
            tag = "fb" if extra else "lc"
            out_uc = uncache_dir / f"uc_{tag}.cx"
            out_uc.parent.mkdir(parents=True, exist_ok=True)
            res_uc = self.run_bind([
                "--cimport",
                *extra,
                "--header", "inc/cafe_top.h",
                "--module", "c::cafetop",
                "--target", HOST_TARGET,
                "--caller-dir", str(work),
                "--out", str(out_uc),
            ])
            self.assertEqual(res_uc.returncode, 0, f"{tag}: {res_uc.stderr}")
            uc_man = tomllib.loads((uncache_dir / f"uc_{tag}.bind-c.toml").read_text(encoding="utf-8"))
            self.assertEqual(uc_man["key"], "0" * 64)


if __name__ == "__main__":
    unittest.main()

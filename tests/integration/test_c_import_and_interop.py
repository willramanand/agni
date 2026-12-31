"""C import, vendor bindings, and external model/project interop integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import platform
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_c_import_basic() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for G0.3 Phase 1: C header interop core engine (confinement, pkg-config, Tier 1 + clang fallback, request-keyed cache).

Usage:
  python -I tests/test_g0_3_c_import.py [agni.exe] [-v]
"""

    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import tomllib
    import unittest
    from pathlib import Path

    REPO = _AGNI_REPO_ROOT
    sys.path.insert(0, str(REPO / "scripts"))
    import vendor_c  # noqa: E402
    EXE = ".exe" if os.name == "nt" else ""
    HOST_TARGET = "windows-x64" if os.name == "nt" else ("linux-arm64" if platform.machine().lower() in ("aarch64", "arm64") else "linux-x64")


    AGNI_BIN = (Path(str(get_compiler())).resolve()
                if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
                else REPO / "build-release" / f"agni{EXE}")


    def find_clang() -> str:
        for candidate in (
            os.environ.get("AGNI_CLANG", ""),
            "C:/Program Files/LLVM/bin/clang.exe" if os.name == "nt" else "clang",
            "clang",
        ):
            if candidate and (found := shutil.which(candidate)):
                return os.path.abspath(found)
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
                [str(AGNI_BIN), "bind-c", *args],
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
            out_cx = work / "pkg_ok.agni"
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
                out_win = work / f"demo_{mode_name}_win.agni"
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

                # Verify emitted Agni code compiles cleanly with agni.exe + caller unsafe call!
                mod_root = work / f"mod_{mode_name}"
                (mod_root / "c").mkdir(parents=True, exist_ok=True)
                (mod_root / "c" / "demo.agni").write_text(cx_text, encoding="utf-8")
                caller = mod_root / "caller.agni"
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
                    [str(AGNI_BIN), "check", "--module-root", str(mod_root), str(caller)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(chk.returncode, 0, f"{mode_name} agni check failed:\n{chk.stdout}\n{chk.stderr}")

                # Verify Linux target emits c_uint enum (LP64 default).
                out_lin = work / f"demo_{mode_name}_lin.agni"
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

            # Automatic fallback when AGNI_LIBCLANG points to a missing library in --cimport mode!
            auto_out = work / "demo_auto_fb.agni"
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
                env={"AGNI_LIBCLANG": str(work / f"does_not_exist_libclang{EXE}")},
            )
            self.assertEqual(auto_res.returncode, 0, auto_res.stderr)
            self.assertIn('pub const DEMO_VER: CStr = c"1.3.1";', auto_out.read_text(encoding="utf-8"))

        def test_request_keyed_cache_hit_and_invalidation(self) -> None:
            work = self.tmp_root / "req_cache"
            inc = work / "inc"
            cache_dir = work / ".agni" / "cimport"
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
            cx_files = list(cache_dir.glob(f"{HOST_TARGET}-*.agni"))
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

            # 4. Tampered .agni file fails output digest check and triggers clean regeneration.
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
                out_uc = uncache_dir / f"uc_{tag}.agni"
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

    return [("CImportTests", G03CImportTests)]


def _section_c_import_project() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for G0.3 Phase 2A: [c-interop] manifest, source pre-scan, vendor-stage, .agni/cimport cache, linking, and --locked.

Usage:
  python -I tests/test_g0_3_c_import_project.py [agni.exe] [-v]
"""

    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import tomllib
    import unittest
    from pathlib import Path

    REPO = _AGNI_REPO_ROOT
    sys.path.insert(0, str(REPO / "scripts"))
    import vendor_c  # noqa: E402

    EXE = ".exe" if os.name == "nt" else ""
    HOST_TARGET = "windows-x64" if os.name == "nt" else ("linux-arm64" if platform.machine().lower() in ("aarch64", "arm64") else "linux-x64")
    INACTIVE_OS = "linux" if os.name == "nt" else "windows"


    AGNI_BIN = (Path(str(get_compiler())).resolve()
                if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
                else REPO / "build-release" / f"agni{EXE}")


    def find_clang() -> str:
        for candidate in (
            os.environ.get("AGNI_CLANG", ""),
            "C:/Program Files/LLVM/bin/clang.exe" if os.name == "nt" else "clang",
            "clang",
        ):
            if candidate and (found := shutil.which(candidate)):
                return os.path.abspath(found)
        raise RuntimeError("clang executable not found")


    def find_archiver() -> str:
        clang = Path(find_clang())
        for name in ("llvm-ar.exe", "llvm-ar", "ar.exe", "ar"):
            cand = clang.parent / name
            if cand.is_file():
                return str(cand)
            found = shutil.which(name)
            if found:
                return found
        raise RuntimeError("archiver (llvm-ar / ar) not found")


    CLANG_BIN = find_clang()
    AR_BIN = find_archiver()

    MOCK_PKG_CONFIG_C = r"""
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    const char* inc = getenv("MOCK_PKG_INC");
    const char* libdir = getenv("MOCK_PKG_LIB");
    printf("-I\"%s\" -DMOCK_BIAS=5 -lmockcalc -L\"%s\"\n",
           inc ? inc : ".", libdir ? libdir : ".");
    return 0;
}
"""


    def compile_static_lib(c_src: Path, out_dir: Path, stem: str) -> Path:
        out_dir.mkdir(parents=True, exist_ok=True)
        obj = out_dir / f"{stem}.obj"
        lib = out_dir / (f"{stem}.lib" if os.name == "nt" else f"lib{stem}.a")
        env = vendor_c.msvc_environment()
        r1 = subprocess.run(
            [CLANG_BIN, "-c", str(c_src), "-o", str(obj)],
            capture_output=True,
            text=True,
            env=env,
            check=False,
        )
        if r1.returncode != 0:
            raise RuntimeError(f"clang -c failed:\n{r1.stdout}\n{r1.stderr}")
        r2 = subprocess.run(
            [AR_BIN, "rcs", str(lib), str(obj)],
            capture_output=True,
            text=True,
            env=env,
            check=False,
        )
        if r2.returncode != 0:
            raise RuntimeError(f"ar failed:\n{r2.stdout}\n{r2.stderr}")
        return lib


    class G03CImportProjectTests(unittest.TestCase):
        tmp_root: Path

        @classmethod
        def setUpClass(cls) -> None:
            cls.tmp_root = Path(tempfile.mkdtemp(prefix="g03-cimport-proj-"))

        @classmethod
        def tearDownClass(cls) -> None:
            shutil.rmtree(cls.tmp_root, ignore_errors=True)

        def run_agni(
            self, args: list[str], extra_env: dict[str, str] | None = None
        ) -> subprocess.CompletedProcess[str]:
            env = vendor_c.msvc_environment()
            env["AGNI_DAEMON"] = "off"
            if extra_env:
                env.update(extra_env)
            return subprocess.run(
                [str(AGNI_BIN), *args],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=env,
                check=False,
            )

        def test_c_interop_multifile_check_build_test_cache_and_locked(self) -> None:
            proj = self.tmp_root / "multifile_proj"
            (proj / "c" / "include").mkdir(parents=True)
            (proj / "c" / "src").mkdir(parents=True)
            (proj / "src").mkdir(parents=True)
            (proj / "tests").mkdir(parents=True)

            header = proj / "c" / "include" / "calc.h"
            header.write_text(
                '#pragma once\n'
                '#define CALC_BANNER "g03"\n'
                '#ifndef EXTRA_ADD\n'
                '#define EXTRA_ADD 0\n'
                '#endif\n'
                '#ifdef TARGET_OK\n'
                '#define EFFECTIVE_TARGET_OK TARGET_OK\n'
                '#endif\n'
                'int c_calc_add(int a, int b);\n'
                'const char* c_calc_tag(void);\n',
                encoding="utf-8",
            )
            c_file = proj / "c" / "src" / "calc.c"
            c_file.write_text(
                '#include "../include/calc.h"\n'
                'int c_calc_add(int a, int b) { return a + b + EXTRA_ADD; }\n'
                'const char* c_calc_tag(void) { return CALC_BANNER; }\n',
                encoding="utf-8",
            )
            compile_static_lib(c_file, proj / "c" / "lib", "calc")

            (proj / "agni.toml").write_text(
                '[package]\n'
                'name = "multidemo"\n'
                'version = "0.1.0"\n\n'
                '[c-interop]\n'
                'include_dirs = ["c/include"]\n'
                'defines = ["EXTRA_ADD=2"]\n'
                'libs = ["nonexistent_fallback"]\n'
                'library_dirs = ["c/lib"]\n'
                'headers = { calc = "calc.h" }\n\n'
                f'[c-interop.target.{HOST_TARGET}]\n'
                'libs = ["calc"]\n'
                'defines = ["TARGET_OK=1"]\n',
                encoding="utf-8",
            )
            (proj / "src" / "wrap.agni").write_text(
                'module wrap;\n'
                'import c::calc;\n'
                'import std::ffi::CStr;\n'
                'pub fn add_bias(a: i32, b: i32): i32 {\n'
                '    unsafe { return (calc::c_calc_add(a as c_int, b as c_int) as i32) + (calc::EFFECTIVE_TARGET_OK as i32); }\n'
                '}\n'
                'pub fn banner_len(): i32 {\n'
                '    let s: CStr = calc::CALC_BANNER;\n'
                '    return s.len() as i32;\n'
                '}\n',
                encoding="utf-8",
            )
            (proj / "src" / "main.agni").write_text(
                'module main;\n'
                'import wrap;\n'
                'import c::calc;\n'
                'fn main(): i32 {\n'
                '    let v = wrap::add_bias(10, 29);\n'
                '    let b = wrap::banner_len();\n'
                '    return v + b;\n'
                '}\n'
                'test "unit calc works" {\n'
                '    assert(wrap::add_bias(4, 5) == 10);\n'
                '    assert(wrap::banner_len() == 3);\n'
                '}\n',
                encoding="utf-8",
            )
            (proj / "tests" / "smoke_test.agni").write_text(
                'module smoke_test;\n'
                'import multidemo;\n'
                'import c::calc;\n'
                'fn main(): i32 {\n'
                '    unsafe {\n'
                '        if (calc::c_calc_add(1 as c_int, 2 as c_int) != 3) { return 1; }\n'
                '    }\n'
                '    return 0;\n'
                '}\n',
                encoding="utf-8",
            )

            # 1. `agni check` populates `.agni/cimport/<target>-<hash>.{cx,manifest.toml}` on miss.
            chk = self.run_agni(["check", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(chk.returncode, 0, f"{chk.stdout}\n{chk.stderr}")
            cimport_dir = proj / ".agni" / "cimport"
            cx_files = sorted(cimport_dir.glob(f"{HOST_TARGET}-*.agni"))
            man_files = sorted(cimport_dir.glob(f"{HOST_TARGET}-*.manifest.toml"))
            self.assertEqual(len(cx_files), 1, list(cimport_dir.iterdir()))
            self.assertEqual(len(man_files), 1)
            cached_cx = cx_files[0]
            mtime_before = cached_cx.stat().st_mtime_ns

            # 2. `agni build` + `agni run` links `[c-interop]` static library & executes (10+29+1 + 3 = 43? Wait: 10+29+2? EXTRA_ADD was defined in calc.c only at ar time = 0, so c_calc_add(10,29)=39, +1 TARGET_OK=40, +3 len("g03") = 43).
            bld = self.run_agni(["build", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(bld.returncode, 0, f"{bld.stdout}\n{bld.stderr}")
            run = self.run_agni(["run", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(run.returncode, 43, f"{run.stdout}\n{run.stderr}")

            # 3. Warm cache hit preserves cached .agni mtime without re-translating (even with bogus AGNI_LIBCLANG on probe if using cached check, and normal build skips libclang load).
            bld2 = self.run_agni(["build", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(bld2.returncode, 0, f"{bld2.stdout}\n{bld2.stderr}")
            self.assertEqual(cached_cx.stat().st_mtime_ns, mtime_before)

            # 4. `agni test` runs unit + integration tests cleanly.
            tst = self.run_agni(["test", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(tst.returncode, 0, f"{tst.stdout}\n{tst.stderr}")

            # 5. `--offline --locked` succeeds while headers match agni.lock.
            lock_data = tomllib.loads((proj / "agni.lock").read_text(encoding="utf-8"))
            self.assertGreaterEqual(len(lock_data.get("c_import", [])), 1)
            chk_locked = self.run_agni(
                ["check", "--manifest-path", str(proj / "agni.toml"), "--offline", "--locked"]
            )
            self.assertEqual(chk_locked.returncode, 0, f"{chk_locked.stdout}\n{chk_locked.stderr}")
            bld_locked = self.run_agni(
                ["build", "--manifest-path", str(proj / "agni.toml"), "--offline", "--locked"]
            )
            self.assertEqual(bld_locked.returncode, 0, f"{bld_locked.stdout}\n{bld_locked.stderr}")

            # 6. Editing header invalidates `--locked` (PKG0007) and triggers regeneration on unlocked `build`.
            header.write_text(
                '#pragma once\n'
                '#define CALC_BANNER "g03v2"\n'
                '#ifndef EXTRA_ADD\n'
                '#define EXTRA_ADD 0\n'
                '#endif\n'
                '#ifdef TARGET_OK\n'
                '#define EFFECTIVE_TARGET_OK TARGET_OK\n'
                '#endif\n'
                'int c_calc_add(int a, int b);\n'
                'const char* c_calc_tag(void);\n',
                encoding="utf-8",
            )
            chk_drift = self.run_agni(
                ["check", "--manifest-path", str(proj / "agni.toml"), "--offline", "--locked"]
            )
            self.assertNotEqual(chk_drift.returncode, 0)
            self.assertIn("PKG0007", chk_drift.stdout + chk_drift.stderr)
            bld_drift = self.run_agni(
                ["build", "--manifest-path", str(proj / "agni.toml"), "--offline", "--locked"]
            )
            self.assertNotEqual(bld_drift.returncode, 0)
            self.assertIn("PKG0007", bld_drift.stdout + bld_drift.stderr)

            run_updated = self.run_agni(["run", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            # "g03v2" has len 5 -> 39 + 1 + 5 = 45.
            self.assertEqual(run_updated.returncode, 45, f"{run_updated.stdout}\n{run_updated.stderr}")

        def test_source_prescan_import_c_builtin_and_vendor_stage(self) -> None:
            proj = self.tmp_root / "prescan_proj"
            (proj / "src").mkdir(parents=True)
            (proj / "vendor-stage" / "vdemo" / "include").mkdir(parents=True)

            # Auto-discovered header in vendor-stage/vdemo/include + relative local header next to src/main.agni.
            (proj / "vendor-stage" / "vdemo" / "include" / "vdemo.h").write_text(
                "#pragma once\n#define VDEMO_CONST 17\n", encoding="utf-8"
            )
            local_h = proj / "src" / "lmath.h"
            local_h.write_text("#pragma once\nint lmath_double(int x);\n", encoding="utf-8")
            c_file = proj / "src" / "lmath.c"
            c_file.write_text("int lmath_double(int x) { return x * 2; }\n", encoding="utf-8")
            compile_static_lib(c_file, proj / "lib", "lmath")

            (proj / "agni.toml").write_text(
                '[package]\n'
                'name = "prescandemo"\n'
                'version = "0.1.0"\n\n'
                '[c-interop]\n'
                'include_dirs = ["src"]\n'
                'libs = ["lmath"]\n'
                'library_dirs = ["lib"]\n',
                encoding="utf-8",
            )
            (proj / "src" / "sub.agni").write_text(
                'module sub;\n'
                'const vd = @import_c("vdemo.h");\n'
                '@import_c("vdemo.h") as vdir;\n'
                'pub fn vconst(): i32 {\n'
                '    if ((vd::VDEMO_CONST as i32) != (vdir::VDEMO_CONST as i32)) { return -1; }\n'
                '    return vd::VDEMO_CONST as i32;\n'
                '}\n',
                encoding="utf-8",
            )
            (proj / "src" / "main.agni").write_text(
                'module main;\n'
                'import std::string::StringView;\n'
                f'@target::os("{INACTIVE_OS}")\n'
                'import c "nonexistent_for_other_os.h" as other_os;\n'
                'import c\n'
                '    /* multiline header import */\n'
                '    "lmath.h"\n'
                '    as lmath;\n'
                'import c "vdemo.h";\n'
                'import sub;\n'
                '/* comment with import c "nonexistent_comment.h" as bogus; inside */\n'
                'fn dummy_str(take_a: bool): StringView {\n'
                '    let a = "import c \\"nonexistent_str.h\\" as bogus;";\n'
                '    let b = """\nimport c "nonexistent_ml.h" as bogus;\n""";\n'
                '    if (take_a) { return a; }\n'
                '    return b;\n'
                '}\n'
                'fn main(): i32 {\n'
                '    unsafe {\n'
                '        if ((vdemo::VDEMO_CONST as i32) != sub::vconst()) { return 1; }\n'
                '        return (lmath::lmath_double(12 as c_int) as i32) + sub::vconst();\n'
                '    }\n'
                '}\n'
                'test "prescan test" {\n'
                '    unsafe { assert(lmath::lmath_double(5 as c_int) == 10); }\n'
                '    assert(sub::vconst() == 17);\n'
                '}\n',
                encoding="utf-8",
            )
            (proj / "tests").mkdir(parents=True)
            (proj / "tests" / "dup_prescan_test.agni").write_text(
                'module dup_prescan_test;\n'
                'import c "lmath.h" as lmath;\n'
                '@import_c("vdemo.h");\n'
                'fn main(): i32 {\n'
                '    if ((vdemo::VDEMO_CONST as i32) != 17) { return 2; }\n'
                '    unsafe { if (lmath::lmath_double(3 as c_int) != 6) { return 1; } }\n'
                '    return 0;\n'
                '}\n',
                encoding="utf-8",
            )

            chk = self.run_agni(["check", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(chk.returncode, 0, f"{chk.stdout}\n{chk.stderr}")
            cimport_dir = proj / ".agni" / "cimport"
            self.assertEqual(len(list(cimport_dir.glob(f"{HOST_TARGET}-*.agni"))), 4)
            self.assertFalse((cimport_dir / "staged").exists())

            run = self.run_agni(["run", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(run.returncode, 41, f"{run.stdout}\n{run.stderr}")
            self.assertFalse((cimport_dir / "staged").exists())

            tst = self.run_agni(["test", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(tst.returncode, 0, f"{tst.stdout}\n{tst.stderr}")
            self.assertFalse((cimport_dir / "staged").exists())

        def test_dependency_env_and_pkg_config_rejected_and_confined_dep_allowed(self) -> None:
            base = self.tmp_root / "dep_rules"
            dep = base / "dep_pkg"
            app = base / "app_pkg"
            (dep / "src").mkdir(parents=True)
            (dep / "cinc").mkdir(parents=True)
            (app / "src").mkdir(parents=True)

            (dep / "cinc" / "depc.h").write_text("#define DEP_C_VAL 19\n", encoding="utf-8")
            (dep / "src" / "lib.agni").write_text(
                'module lib;\n'
                'import c::depc;\n'
                'pub fn dep_val(): i32 { return depc::DEP_C_VAL as i32; }\n',
                encoding="utf-8",
            )
            (app / "agni.toml").write_text(
                '[package]\n'
                'name = "app_pkg"\n'
                'version = "0.1.0"\n\n'
                '[dependencies]\n'
                'dep_pkg = { path = "../dep_pkg" }\n',
                encoding="utf-8",
            )
            (app / "src" / "main.agni").write_text(
                'module main;\n'
                'import dep_pkg;\n'
                'fn main(): i32 { return dep_pkg::dep_val(); }\n',
                encoding="utf-8",
            )

            for label, bad_interop in (
                ("dep_env_include", '[c-interop]\ninclude_dirs = ["${HOME}/inc"]\n'),
                ("dep_env_libdir", '[c-interop]\nlibrary_dirs = ["${LIB_ROOT}/lib"]\n'),
                ("dep_pkg_config", '[c-interop]\npkg_config = ["sqlite3"]\n'),
                (
                    "dep_target_pkg_config",
                    f'[c-interop.target.{HOST_TARGET}]\npkg_config = ["zlib"]\n',
                ),
            ):
                (dep / "agni.toml").write_text(
                    '[package]\nname = "dep_pkg"\nversion = "0.1.0"\n\n' + bad_interop,
                    encoding="utf-8",
                )
                res = self.run_agni(["check", "--manifest-path", str(app / "agni.toml"), "--offline"])
                self.assertNotEqual(res.returncode, 0, label)
                self.assertIn("PKG0001", res.stdout + res.stderr, label)

            # Valid package-confined dependency `[c-interop]` builds and runs cleanly!
            (dep / "agni.toml").write_text(
                '[package]\n'
                'name = "dep_pkg"\n'
                'version = "0.1.0"\n\n'
                '[c-interop]\n'
                'include_dirs = ["cinc"]\n'
                'headers = { depc = "depc.h" }\n',
                encoding="utf-8",
            )
            run = self.run_agni(["run", "--manifest-path", str(app / "agni.toml"), "--offline"])
            self.assertEqual(run.returncode, 19, f"{run.stdout}\n{run.stderr}")

        def test_root_env_and_pkg_config_resolution(self) -> None:
            base = self.tmp_root / "root_env_pkgcfg"
            ext_sdk = base / "ext_sdk"
            mock_inc = ext_sdk / "mock_inc"
            mock_lib = ext_sdk / "mock_lib"
            proj = base / "proj"
            mock_inc.mkdir(parents=True)
            mock_lib.mkdir(parents=True)
            (proj / "src").mkdir(parents=True)

            (mock_inc / "mockcalc.h").write_text(
                "#pragma once\n"
                "#ifdef MOCK_BIAS\n"
                "#define MOCK_EFFECTIVE_BIAS MOCK_BIAS\n"
                "#endif\n"
                "int mock_val(int x);\n",
                encoding="utf-8",
            )
            c_src = base / "mockcalc.c"
            c_src.write_text("int mock_val(int x) { return x + MOCK_BIAS; }\n", encoding="utf-8")
            # Compile mockcalc with MOCK_BIAS=5 hardcoded to simulate external installed lib.
            obj = mock_lib / "mockcalc.obj"
            lib = mock_lib / ("mockcalc.lib" if os.name == "nt" else "libmockcalc.a")
            env = vendor_c.msvc_environment()
            subprocess.run(
                [CLANG_BIN, "-c", "-DMOCK_BIAS=5", str(c_src), "-o", str(obj)],
                check=True,
                env=env,
            )
            subprocess.run([AR_BIN, "rcs", str(lib), str(obj)], check=True, env=env)

            mock_pkg_exe = base / f"mock_pkg_config{EXE}"
            pkg_c = base / "mock_pkg_config.c"
            pkg_c.write_text(MOCK_PKG_CONFIG_C, encoding="utf-8")
            subprocess.run(
                [CLANG_BIN, str(pkg_c), "-o", str(mock_pkg_exe)],
                check=True,
                env=env,
            )

            (proj / "agni.toml").write_text(
                '[package]\n'
                'name = "rootpkgcfg"\n'
                'version = "0.1.0"\n\n'
                '[c-interop]\n'
                'include_dirs = ["${TEST_EXT_SDK}/mock_inc"]\n'
                'pkg_config = ["mockcalc >= 1.0"]\n'
                'headers = { mockcalc = "mockcalc.h" }\n',
                encoding="utf-8",
            )
            (proj / "src" / "main.agni").write_text(
                'module main;\n'
                'import c::mockcalc;\n'
                'fn main(): i32 {\n'
                '    unsafe {\n'
                '        return (mockcalc::mock_val(20 as c_int) as i32) + (mockcalc::MOCK_EFFECTIVE_BIAS as i32);\n'
                '    }\n'
                '}\n',
                encoding="utf-8",
            )

            run = self.run_agni(
                ["run", "--manifest-path", str(proj / "agni.toml"), "--offline"],
                extra_env={
                    "TEST_EXT_SDK": str(ext_sdk),
                    "AGNI_PKG_CONFIG": str(mock_pkg_exe),
                    "MOCK_PKG_INC": str(mock_inc),
                    "MOCK_PKG_LIB": str(mock_lib),
                },
            )
            # mock_val(20) = 25, MOCK_BIAS = 5 -> 30.
            self.assertEqual(run.returncode, 30, f"{run.stdout}\n{run.stderr}")

        def test_named_subtable_links_and_invalid_lib_rejected(self) -> None:
            proj = self.tmp_root / "subtable_proj"
            (proj / "src").mkdir(parents=True)
            (proj / "cinc").mkdir(parents=True)
            (proj / "cinc" / "baseh.h").write_text("#pragma once\n#define BASE_OK 2\n", encoding="utf-8")
            (proj / "cinc" / "subh.h").write_text("#pragma once\nint sub_mul(int x);\n", encoding="utf-8")
            c_src = proj / "subh.c"
            c_src.write_text("int sub_mul(int x) { return x * 3; }\n", encoding="utf-8")
            compile_static_lib(c_src, proj / "sublib", "subh")

            (proj / "agni.toml").write_text(
                '[package]\n'
                'name = "subtabledemo"\n'
                'version = "0.1.0"\n\n'
                '[c-interop]\n'
                'include_dirs = ["cinc"]\n'
                'headers = { baseh = "baseh.h" }\n\n'
                '[c-interop.submod]\n'
                'defines = ["SUB_ONLY=1"]\n'
                'library_dirs = ["sublib"]\n'
                f'[c-interop.submod.target.{HOST_TARGET}]\n'
                'libs = ["subh"]\n'
                'headers = { submod = "subh.h" }\n',
                encoding="utf-8",
            )
            (proj / "src" / "main.agni").write_text(
                'module main;\n'
                'import c::baseh;\n'
                'import c::submod;\n'
                'fn main(): i32 {\n'
                '    unsafe { return (submod::sub_mul(7 as c_int) as i32) + (baseh::BASE_OK as i32); }\n'
                '}\n',
                encoding="utf-8",
            )
            run = self.run_agni(["run", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(run.returncode, 23, f"{run.stdout}\n{run.stderr}")

            for bad_lib in ("a,b", "x=y", "foo..bar", "-evil"):
                (proj / "agni.toml").write_text(
                    '[package]\n'
                    'name = "subtabledemo"\n'
                    'version = "0.1.0"\n\n'
                    '[c-interop]\n'
                    f'libs = ["{bad_lib}"]\n',
                    encoding="utf-8",
                )
                bad = self.run_agni(["check", "--manifest-path", str(proj / "agni.toml"), "--offline"])
                self.assertNotEqual(bad.returncode, 0, bad_lib)
                self.assertIn("PKG0001", bad.stdout + bad.stderr, bad_lib)

        def test_phase2b_invalid_header_keyword_and_inactive_target(self) -> None:
            proj = self.tmp_root / "phase2b_guards"
            (proj / "inc").mkdir(parents=True)
            (proj / "src").mkdir(parents=True)
            (proj / "inc" / "type.h").write_text("#define T_VAL 1\n", encoding="utf-8")
            (proj / "inc" / "ok.h").write_text("#define OK_VAL 7\n", encoding="utf-8")
            (proj / "agni.toml").write_text(
                '[package]\nname = "guards"\nversion = "0.1.0"\n'
                'entry = "custom_entry.agni"\n\n'
                '[c-interop]\ninclude_dirs = ["inc"]\n',
                encoding="utf-8",
            )

            # Entry file outside `src/` is discovered and `@target` filters inactive headers cleanly.
            (proj / "custom_entry.agni").write_text(
                'module main;\n'
                f'@target::os("{INACTIVE_OS}")\n'
                '@import_c("missing_inactive_os.h") as inactive_c;\n'
                'import c "ok.h" as okh;\n'
                'fn main(): i32 { return okh::OK_VAL as i32; }\n',
                encoding="utf-8",
            )
            run = self.run_agni(["run", "--manifest-path", str(proj / "agni.toml"), "--offline"])
            self.assertEqual(run.returncode, 7, f"{run.stdout}\n{run.stderr}")

            for label, bad_decl in (
                ("reserved_keyword_stem", 'import c "type.h";'),
                ("parent_escape", 'import c "../ok.h" as bad;'),
                ("triple_quoted_raw", 'import c """ok.h""" as bad;'),
                ("windows_drive_colon", 'import c "C:/ok.h" as bad;'),
            ):
                (proj / "custom_entry.agni").write_text(
                    f'module main;\n{bad_decl}\nfn main(): i32 {{ return 0; }}\n',
                    encoding="utf-8",
                )
                bad = self.run_agni(["check", "--manifest-path", str(proj / "agni.toml"), "--offline"])
                self.assertNotEqual(bad.returncode, 0, label)
                self.assertIn("E0003", bad.stdout + bad.stderr, label)

    return [("CImportProjectTests", G03CImportProjectTests)]


def _section_model_export() -> list[tuple[str, type[unittest.TestCase]]]:
    """Run with Python -I test_veyl_export.py <agni>. Uses only temporary projects."""
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    AGNI = get_compiler()
    MODEL = """module app::types;
import std::string::String;

pub enum UserRole: i32 impl Copy {
    viewer = 0,
    editor = 1,
    administrator = 2,
}

pub struct User {
    pub id: i64;
    pub name: String;
    pub email: String?;
    pub role: UserRole;
    private_note: String;
    pub(pkg) local_note: String;
}

pub fn user(email: String?): User {
    return User {
        id: 8, name: String::from("Rae"), email: move email, role: .editor,
        private_note: String::new(), local_note: String::new()
    };
}
"""
    SELECTOR = '''source = "src/app/types.agni"
module = "app.types"
generated = "ui"
enums = ["app::types::UserRole"]

[records]
"app::types::User" = ["id", "name", "email", "role"]
'''
    CONSUMER = """module main;
import app::types;
import veyl_models as project;
import std::string::String;

fn main(): i32 {
    let empty = types::user(null);
    assert(project::User_id(&empty) == 8);
    assert(project::User_name(&empty) == "Rae");
    assert(project::User_role(&empty) == 1);
    if let unwanted = project::User_email(&empty) { return 10; }
    let full = types::user(String::from("rae@example.test"));
    if let email = project::User_email(&full) {
        assert(email == "rae@example.test");
    } else { return 11; }
    if let unknown = project::UserRole_from_tag(3) { return 12; }
    if let role = project::UserRole_from_tag(2) {
        assert(project::UserRole_tag(&role) == 2);
        assert(role == types::UserRole::administrator);
    } else { return 13; }
    return 0;
}
"""


    class Export(unittest.TestCase):
        def setUp(self):
            tmp = tempfile.TemporaryDirectory()
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)
            self.src = self.root / "src"
            self.model = self.src / "app" / "types.agni"
            self.model.parent.mkdir(parents=True)
            self.selector = self.root / "models.toml"
            self.out = self.root / "projection"
            self.model.write_text(MODEL, encoding="utf-8")
            self.selector.write_text(SELECTOR, encoding="utf-8")

        def invoke(self, *args, succeeds=True):
            result = subprocess.run([AGNI, *args, "--no-daemon", "--format", "json"],
                                    cwd=self.root, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode == 0, succeeds, (args, result.stdout, result.stderr))
            report = json.loads(result.stdout)
            self.assertEqual(report["status"], "success" if succeeds else "error")
            return report["diagnostics"]

        def export(self, succeeds=True):
            return self.invoke("check", self.model, "--module-root", "src", "--veyl-export",
                               "models.toml", "--veyl-out", self.out, succeeds=succeeds)

        def reject(self, needle, token, path=None):
            diagnostics = self.export(False)
            d = next((d for d in diagnostics if needle in d["message"]), None)
            self.assertIsNotNone(d, diagnostics)
            span = d["primary_span"]
            path = path or self.model
            self.assertTrue(Path(span["file"]).samefile(path))
            self.assertIn(token.encode(), path.read_bytes()[span["start_byte"]:span["end_byte"]])
            self.assertFalse(self.out.exists())

        def test_export_provenance_and_runtime_adapter(self):
            self.export()
            generated = (self.out / "types.uix").read_bytes()
            self.assertIn(b"@ui 2\n@module app.types", generated)
            self.assertIn(b"email: string?", generated)
            self.assertIn(b"role: UserRole", generated)
            self.assertIn(b"administrator = 2", generated)
            for artifact in self.out.iterdir():
                self.assertNotIn(b"private_note", artifact.read_bytes())
                self.assertNotIn(b"local_note", artifact.read_bytes())
                self.assertNotIn(str(self.root).encode(), artifact.read_bytes())
            origins = json.loads((self.out / "types.origin.json").read_bytes())
            declarations = origins["declarations"]
            entries = {item["id"]: item for item in declarations}
            self.assertTrue(entries["app.types.User"]["partial"])
            self.assertTrue(entries["app.types.User.email"]["optional"])
            self.assertEqual(entries["app.types.User.role"]["type"], "app.types.UserRole")
            self.assertEqual(entries["app.types.UserRole.editor"]["tag"], 1)
            self.assertEqual(len(declarations), 9)
            self.assertEqual(len({item["id"] for item in declarations}), 9)
            for item in declarations:
                self.assertEqual(item["file"], "app/types.agni")
                self.assertTrue(item["id"].startswith("app.types."))
                name = item["id"].split(".")[-1].encode()
                self.assertEqual(name, generated[item["generatedStart"]:item["generatedEnd"]])
                self.assertIn(name, self.model.read_bytes()[item["start"]:item["end"]])
            (self.src / "veyl_models.agni").write_bytes((self.out / "veyl_models.agni").read_bytes())
            (self.src / "main.agni").write_text(CONSUMER, encoding="utf-8")
            binary = self.root / ("consumer.exe" if os.name == "nt" else "consumer")
            self.invoke("build", "src/main.agni", "--module-root", "src", "-o", binary)
            subprocess.run([binary], cwd=self.root, check=True, timeout=20)

        def test_cache_and_checked_tags(self):
            self.model.write_text("""module app::types;
pub enum UserRole: i32 { later = 4 + 3, earlier = -2, }
pub struct User { pub role: UserRole; pub id: i64; }
""", encoding="utf-8")
            select = SELECTOR.replace('"name", "email", ', '')
            self.selector.write_text(select, encoding="utf-8")
            self.export()
            files = list(self.out.iterdir())
            self.assertEqual(len(files), 3)
            snapshot = {p: (p.read_bytes(), p.stat().st_mtime_ns) for p in files}
            self.export()
            self.assertEqual(snapshot, {p: (p.read_bytes(), p.stat().st_mtime_ns) for p in files})
            schema = self.out / "types.uix"
            data = schema.read_bytes()
            self.assertLess(data.index(b"earlier = -2"), data.index(b"later = 7"))
            schema.unlink()
            self.export()
            self.assertEqual(schema.read_bytes(), data)
            self.selector.write_text(select.replace('"id", ', ''), encoding="utf-8")
            self.export()
            self.assertNotIn(b"id: i64", schema.read_bytes())
            self.model.write_text(self.model.read_text().replace("4 + 3", "4 + 4"), encoding="utf-8")
            self.export()
            self.assertIn(b"later = 8", schema.read_bytes())

        def test_unsafe_and_private_fields(self):
            self.selector.write_text(SELECTOR.replace('enums = ["app::types::UserRole"]', '')
                                     .replace('["id", "name", "email", "role"]', '["data"]'),
                                     encoding="utf-8")
            for field in ["pub data: i64*;", "pub data: fn(i64): bool;", "pub data: Child;",
                          "pub data: String;",
                          "pub data: u64;", "pub data: usize;", "pub data: i64??;",
                          "data: i64;", "pub(pkg) data: i64;"]:
                with self.subTest(field=field):
                    self.model.write_text("module app::types; pub struct Child { pub x: i64; }\n"
                                          "pub struct String { pub value: i64; }\n"
                                          "pub struct User { " + field + " }\n", encoding="utf-8")
                    if "??" in field:
                        self.reject("repeated optional suffixes", "??")
                    else:
                        self.reject("User.data", "data")
            for visibility in ("", "pub(pkg) "):
                self.model.write_text("module app::types; " + visibility +
                                      "struct User { pub data: i64; }", encoding="utf-8")
                self.reject("public outside its package", "User")

        def test_closed_enum_requires_explicit_stable_tags(self):
            self.selector.write_text(SELECTOR.split("[records]")[0], encoding="utf-8")
            self.model.write_text("module app::types; pub enum UserRole: i32 { guest, owner = 20 }")
            self.reject("explicit", "guest")
            self.model.write_text("module app::types; pub enum UserRole: u64 { bad = 4294967296 }")
            self.reject("i32 backing", "UserRole")

        def test_transitive_generated_cycle_with_or_without_old_output(self):
            self.model.write_text("module app::types; import app::intermediate; pub struct User { pub id: i64; }")
            other = self.model.parent / "intermediate.agni"
            other.write_text("module app::intermediate; import ui::View;")
            path = "app::types -> app::intermediate -> ui::View -> app::types"
            self.reject(path, "ui::View", other)
            (self.src / "ui.agni").write_text("module ui; pub struct View { pub n: i64; }")
            self.reject(path, "ui::View", other)

        def test_selected_imports_and_optional_adapter(self):
            other = self.model.parent / "state.agni"
            other.write_text("module app::state; pub enum Mode: i32 { quiet = -20, busy = 60 }")
            self.model.write_text("module app::types; import app::state::Mode; "
                                  "pub struct User { pub role: Mode?; pub flag: bool?; pub weight: f64; }")
            self.selector.write_text(SELECTOR.replace("app::types::UserRole", "app::state::Mode")
                                     .replace('"id", "name", "email", ', '"flag", "weight", '))
            self.export()
            self.invoke("check", self.out / "veyl_models.agni", "--module-root", "src")
            mapping = json.loads((self.out / "types.origin.json").read_bytes())
            record = next(item for item in mapping["declarations"] if item["id"] == "app.types.User")
            self.assertFalse(record["partial"])
            schema = (self.out / "types.uix").read_bytes()
            self.assertIn(b"role: Mode?", schema)
            self.assertIn(b"flag: bool?", schema)
            self.assertIn(b"weight: f64", schema)

        def test_export_flags_and_artifact_guards(self):
            common = ("check", self.model, "--module-root", "src")
            options = ("--veyl-export", self.selector, "--veyl-out", self.out)
            for flag in ("--veyl-export", "--veyl-out"):
                with self.subTest(flag=flag):
                    diagnostics = self.invoke(*common, *options, flag, "extra", succeeds=False)
                    self.assertIn(flag + " requires exactly one path", diagnostics[0]["message"])
            for name in ("types.uix", "types.origin.json", "veyl_models.agni"):
                with self.subTest(name=name):
                    diagnostics = self.invoke(*common, *options, "--emit-deps", self.out / name,
                                              succeeds=False)
                    self.assertIn("Veyl export conflicts with another file", diagnostics[0]["message"])
                    self.assertFalse(self.out.exists())

        def test_strict_opt_in(self):
            self.invoke("check", self.model, "--module-root", "src", "--veyl-export", self.selector,
                        succeeds=False)
            self.invoke("build", self.model, "--module-root", "src", "--veyl-export", self.selector,
                        "--veyl-out", self.out, succeeds=False)
            for bad in [SELECTOR.replace('"id",', '"id", "id",'), 'junk = 1\n' + SELECTOR,
                        SELECTOR.replace("src/app/types.agni", "src/wrong.agni"),
                        SELECTOR.replace("app.types\"", "app.2bad\"")]:
                self.selector.write_text(bad, encoding="utf-8")
                self.assertIn("selector", self.export(False)[0]["message"])
                self.assertFalse(self.out.exists())

    return [("Export", Export)]


def _section_sdk_free_interop() -> list[tuple[str, type[unittest.TestCase]]]:
    """Project and editor behavior with no Veyl SDK, including deliberate opt-in."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    AGNI = get_compiler()
    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    import test_lsp as rpc  # noqa: E402

    PACKAGE = '[package]\nname = "hello"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
    UI = '\n[veyl]\nproject = "ui/veyl.json"\nmodule = "ui"\n'
    MAIN = "module main;\nfn answer(): i32 { return 42; }\nfn main(): i32 { return answer(); }\n"


    class SdkFree(unittest.TestCase):
        def setUp(self):
            project = tempfile.TemporaryDirectory(prefix="agni without sdk ")
            self.addCleanup(project.cleanup)
            self.root = Path(project.name)
            self.cache = self.root / ".agni/veyl"
            self.env = dict(AGNI_VEYL_SDK=str(self.root / "absent SDK"), AGNI_DAEMON="off", AGNI_STD_CACHE="off",
                            AGNI_JOBS="1", AGNI_BUILD_JOBS="1", AGNI_FRONTEND_THREADS="1")
            self.write("agni.toml", PACKAGE)
            self.write("src/main.agni", MAIN)
            self.write("ui/veyl.json", '{"uiVersion":2,"components":[]}')

        def write(self, name, value):
            file = self.root / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(value, encoding="utf-8")

        def invoke(self, *args, error=None):
            proc = subprocess.run([AGNI, *args, "--offline"], env={**os.environ, **self.env}, cwd=self.root,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
            self.assertEqual(proc.returncode == 0, error is None, proc.stdout)
            if error:
                self.assertIn(error, proc.stdout)
            self.assertFalse(self.cache.exists())
            return proc.stdout

        def test_ordinary_project_and_warm_build(self):
            self.invoke("check")
            for _ in range(2):
                self.invoke("build")
                binary = self.root / ".agni/build/dev" / ("hello.exe" if os.name == "nt" else "hello")
                self.assertEqual(subprocess.run([binary], cwd=self.root, timeout=15).returncode, 42)

        def test_explicit_opt_in(self):
            self.write("agni.toml", PACKAGE + UI)
            for command in ("check", "build"):
                text = self.invoke(command, error="AGNI_VEYL_SDK")
                self.assertIn("PKG0002", text)

        def test_manifest_validation_precedes_sdk_lookup(self):
            for section, expected in (
                    ('\n[veyl]\nproject = "missing.json"\n', "[veyl].project"),
                    (UI + 'exec = "ignored"\n', "[veyl] accepts"),
                    (UI + 'assets = "other"\n', "[veyl].assets"),
                    (UI + 'models = "missing.toml"\n', "[veyl].models"),
                    (UI.replace('module = "ui"', 'module = "veyl_types"'), "[veyl].module"),
                    ('\n[veyl_extension]\nname = "other"\n', "unsupported manifest section")):
                with self.subTest(section=section):
                    self.write("agni.toml", PACKAGE + section)
                    self.assertNotIn("AGNI_VEYL_SDK", self.invoke("check", error=expected))

        def test_dependency_cannot_trigger_sdk(self):
            self.write("agni.toml", PACKAGE + '\n[dependencies]\nwidget = { path = "widget" }\n')
            self.write("widget/agni.toml", PACKAGE.replace("hello", "widget").replace("main.agni", "lib.agni") + UI)
            self.write("widget/src/lib.agni", "module lib;\npub fn answer(): i32 { return 42; }\n")
            self.assertNotIn("AGNI_VEYL_SDK", self.invoke("check", error="[veyl] is a root project build input"))

        def test_workspace_inputs_follow_the_entry_on_fresh_and_locked_resolves(self):
            self.write("agni.toml", PACKAGE + UI + '\n[workspace]\nmembers = ["member"]\n')
            self.write("member/agni.toml", PACKAGE.replace("hello", "member"))
            self.write("member/src/main.agni", MAIN)
            member = self.root / "member/agni.toml"
            self.invoke("fetch", "--manifest-path", member)
            lock = self.root / "agni.lock"
            pinned = lock.read_bytes()
            self.invoke("check", "--locked", "--manifest-path", member)
            self.invoke("check", "--locked", error="AGNI_VEYL_SDK")
            self.assertEqual(lock.read_bytes(), pinned)
            self.assertFalse((member.parent / ".agni/veyl").exists())

        def test_editor_queries_do_not_require_generation(self):
            for manifest in (PACKAGE, PACKAGE + UI):
                with self.subTest(manifest=manifest):
                    self.write("agni.toml", manifest)
                    client = rpc.Client(self.root, self.env, tool=AGNI)
                    try:
                        client.initialize(folders=[self.root])
                        source = self.root / "src/main.agni"
                        client.open(source, MAIN)
                        self.assertFalse(rpc.errors(client.diagnostics(source)))
                        args = dict(textDocument={"uri": rpc.uri(source)},
                                    position=rpc.position(MAIN, MAIN.rindex("answer") + 1, False))

                        def query(method, **extra):
                            return client.result("textDocument/" + method, {**args, **extra})

                        self.assertEqual(query("definition")["range"]["start"]["line"], 1)
                        self.assertIn("answer", query("hover")["contents"]["value"])
                        self.assertEqual(query("prepareRename")["placeholder"], "answer")
                        self.assertEqual(len(query("references", context={"includeDeclaration": True})), 2)
                        edits = query("rename", newName="sum")["documentChanges"]
                        self.assertEqual(sum(len(change["edits"]) for change in edits), 2)
                        self.assertFalse(self.cache.exists())
                    finally:
                        client.stop()

    return [("SdkFree", SdkFree)]


for _factory in (
    _section_c_import_basic,
    _section_c_import_project,
    _section_model_export,
    _section_sdk_free_interop,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()

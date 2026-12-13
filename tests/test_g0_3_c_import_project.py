"""Tests for G0.3 Phase 2A: [c-interop] manifest, source pre-scan, vendor-stage, .clynx/cimport cache, linking, and --locked.

Usage:
  python -I tests/test_g0_3_c_import_project.py [clynx.exe] [clynxc.exe] [-v]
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
INACTIVE_OS = "linux" if os.name == "nt" else "windows"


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


def find_clang() -> str:
    for candidate in (
        os.environ.get("CLYNX_CLANG", ""),
        os.environ.get("CRUX_CLANG", ""),
        "C:/Program Files/LLVM/bin/clang.exe" if os.name == "nt" else "clang",
        "clang",
    ):
        if candidate and (Path(candidate).is_file() or shutil.which(candidate)):
            return candidate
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

    def run_clynx(
        self, args: list[str], extra_env: dict[str, str] | None = None
    ) -> subprocess.CompletedProcess[str]:
        env = vendor_c.msvc_environment()
        env["CLYNX_COMPILER"] = str(CLYNXC_BIN)
        env["CLYNX_DAEMON"] = "off"
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [str(CLYNX_BIN), *args],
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

        (proj / "clynx.toml").write_text(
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
        (proj / "src" / "wrap.cx").write_text(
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
        (proj / "src" / "main.cx").write_text(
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
        (proj / "tests" / "smoke_test.cx").write_text(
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

        # 1. `clynx check` populates `.clynx/cimport/<target>-<hash>.{cx,manifest.toml}` on miss.
        chk = self.run_clynx(["check", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(chk.returncode, 0, f"{chk.stdout}\n{chk.stderr}")
        cimport_dir = proj / ".clynx" / "cimport"
        cx_files = sorted(cimport_dir.glob(f"{HOST_TARGET}-*.cx"))
        man_files = sorted(cimport_dir.glob(f"{HOST_TARGET}-*.manifest.toml"))
        self.assertEqual(len(cx_files), 1, list(cimport_dir.iterdir()))
        self.assertEqual(len(man_files), 1)
        cached_cx = cx_files[0]
        mtime_before = cached_cx.stat().st_mtime_ns

        # 2. `clynx build` + `clynx run` links `[c-interop]` static library & executes (10+29+1 + 3 = 43? Wait: 10+29+2? EXTRA_ADD was defined in calc.c only at ar time = 0, so c_calc_add(10,29)=39, +1 TARGET_OK=40, +3 len("g03") = 43).
        bld = self.run_clynx(["build", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(bld.returncode, 0, f"{bld.stdout}\n{bld.stderr}")
        run = self.run_clynx(["run", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(run.returncode, 43, f"{run.stdout}\n{run.stderr}")

        # 3. Warm cache hit preserves cached .cx mtime without re-translating (even with bogus CLYNX_LIBCLANG on probe if using cached check, and normal build skips libclang load).
        bld2 = self.run_clynx(["build", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(bld2.returncode, 0, f"{bld2.stdout}\n{bld2.stderr}")
        self.assertEqual(cached_cx.stat().st_mtime_ns, mtime_before)

        # 4. `clynx test` runs unit + integration tests cleanly.
        tst = self.run_clynx(["test", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(tst.returncode, 0, f"{tst.stdout}\n{tst.stderr}")

        # 5. `--offline --locked` succeeds while headers match clynx.lock.
        lock_data = tomllib.loads((proj / "clynx.lock").read_text(encoding="utf-8"))
        self.assertGreaterEqual(len(lock_data.get("c_import", [])), 1)
        chk_locked = self.run_clynx(
            ["check", "--manifest-path", str(proj / "clynx.toml"), "--offline", "--locked"]
        )
        self.assertEqual(chk_locked.returncode, 0, f"{chk_locked.stdout}\n{chk_locked.stderr}")
        bld_locked = self.run_clynx(
            ["build", "--manifest-path", str(proj / "clynx.toml"), "--offline", "--locked"]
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
        chk_drift = self.run_clynx(
            ["check", "--manifest-path", str(proj / "clynx.toml"), "--offline", "--locked"]
        )
        self.assertNotEqual(chk_drift.returncode, 0)
        self.assertIn("PKG0007", chk_drift.stdout + chk_drift.stderr)
        bld_drift = self.run_clynx(
            ["build", "--manifest-path", str(proj / "clynx.toml"), "--offline", "--locked"]
        )
        self.assertNotEqual(bld_drift.returncode, 0)
        self.assertIn("PKG0007", bld_drift.stdout + bld_drift.stderr)

        run_updated = self.run_clynx(["run", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        # "g03v2" has len 5 -> 39 + 1 + 5 = 45.
        self.assertEqual(run_updated.returncode, 45, f"{run_updated.stdout}\n{run_updated.stderr}")

    def test_source_prescan_import_c_builtin_and_vendor_stage(self) -> None:
        proj = self.tmp_root / "prescan_proj"
        (proj / "src").mkdir(parents=True)
        (proj / "vendor-stage" / "vdemo" / "include").mkdir(parents=True)

        # Auto-discovered header in vendor-stage/vdemo/include + relative local header next to src/main.cx.
        (proj / "vendor-stage" / "vdemo" / "include" / "vdemo.h").write_text(
            "#pragma once\n#define VDEMO_CONST 17\n", encoding="utf-8"
        )
        local_h = proj / "src" / "lmath.h"
        local_h.write_text("#pragma once\nint lmath_double(int x);\n", encoding="utf-8")
        c_file = proj / "src" / "lmath.c"
        c_file.write_text("int lmath_double(int x) { return x * 2; }\n", encoding="utf-8")
        compile_static_lib(c_file, proj / "lib", "lmath")

        (proj / "clynx.toml").write_text(
            '[package]\n'
            'name = "prescandemo"\n'
            'version = "0.1.0"\n\n'
            '[c-interop]\n'
            'include_dirs = ["src"]\n'
            'libs = ["lmath"]\n'
            'library_dirs = ["lib"]\n',
            encoding="utf-8",
        )
        (proj / "src" / "sub.cx").write_text(
            'module sub;\n'
            'const vd = @import_c("vdemo.h");\n'
            '@import_c("vdemo.h") as vdir;\n'
            'pub fn vconst(): i32 {\n'
            '    if ((vd::VDEMO_CONST as i32) != (vdir::VDEMO_CONST as i32)) { return -1; }\n'
            '    return vd::VDEMO_CONST as i32;\n'
            '}\n',
            encoding="utf-8",
        )
        (proj / "src" / "main.cx").write_text(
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
        (proj / "tests" / "dup_prescan_test.cx").write_text(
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

        chk = self.run_clynx(["check", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(chk.returncode, 0, f"{chk.stdout}\n{chk.stderr}")
        cimport_dir = proj / ".clynx" / "cimport"
        self.assertEqual(len(list(cimport_dir.glob(f"{HOST_TARGET}-*.cx"))), 4)
        self.assertFalse((cimport_dir / "staged").exists())

        run = self.run_clynx(["run", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(run.returncode, 41, f"{run.stdout}\n{run.stderr}")
        self.assertFalse((cimport_dir / "staged").exists())

        tst = self.run_clynx(["test", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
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
        (dep / "src" / "lib.cx").write_text(
            'module lib;\n'
            'import c::depc;\n'
            'pub fn dep_val(): i32 { return depc::DEP_C_VAL as i32; }\n',
            encoding="utf-8",
        )
        (app / "clynx.toml").write_text(
            '[package]\n'
            'name = "app_pkg"\n'
            'version = "0.1.0"\n\n'
            '[dependencies]\n'
            'dep_pkg = { path = "../dep_pkg" }\n',
            encoding="utf-8",
        )
        (app / "src" / "main.cx").write_text(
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
            (dep / "clynx.toml").write_text(
                '[package]\nname = "dep_pkg"\nversion = "0.1.0"\n\n' + bad_interop,
                encoding="utf-8",
            )
            res = self.run_clynx(["check", "--manifest-path", str(app / "clynx.toml"), "--offline"])
            self.assertNotEqual(res.returncode, 0, label)
            self.assertIn("PKG0001", res.stdout + res.stderr, label)

        # Valid package-confined dependency `[c-interop]` builds and runs cleanly!
        (dep / "clynx.toml").write_text(
            '[package]\n'
            'name = "dep_pkg"\n'
            'version = "0.1.0"\n\n'
            '[c-interop]\n'
            'include_dirs = ["cinc"]\n'
            'headers = { depc = "depc.h" }\n',
            encoding="utf-8",
        )
        run = self.run_clynx(["run", "--manifest-path", str(app / "clynx.toml"), "--offline"])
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

        (proj / "clynx.toml").write_text(
            '[package]\n'
            'name = "rootpkgcfg"\n'
            'version = "0.1.0"\n\n'
            '[c-interop]\n'
            'include_dirs = ["${TEST_EXT_SDK}/mock_inc"]\n'
            'pkg_config = ["mockcalc >= 1.0"]\n'
            'headers = { mockcalc = "mockcalc.h" }\n',
            encoding="utf-8",
        )
        (proj / "src" / "main.cx").write_text(
            'module main;\n'
            'import c::mockcalc;\n'
            'fn main(): i32 {\n'
            '    unsafe {\n'
            '        return (mockcalc::mock_val(20 as c_int) as i32) + (mockcalc::MOCK_EFFECTIVE_BIAS as i32);\n'
            '    }\n'
            '}\n',
            encoding="utf-8",
        )

        run = self.run_clynx(
            ["run", "--manifest-path", str(proj / "clynx.toml"), "--offline"],
            extra_env={
                "TEST_EXT_SDK": str(ext_sdk),
                "CLYNX_PKG_CONFIG": str(mock_pkg_exe),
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

        (proj / "clynx.toml").write_text(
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
        (proj / "src" / "main.cx").write_text(
            'module main;\n'
            'import c::baseh;\n'
            'import c::submod;\n'
            'fn main(): i32 {\n'
            '    unsafe { return (submod::sub_mul(7 as c_int) as i32) + (baseh::BASE_OK as i32); }\n'
            '}\n',
            encoding="utf-8",
        )
        run = self.run_clynx(["run", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(run.returncode, 23, f"{run.stdout}\n{run.stderr}")

        for bad_lib in ("a,b", "x=y", "foo..bar", "-evil"):
            (proj / "clynx.toml").write_text(
                '[package]\n'
                'name = "subtabledemo"\n'
                'version = "0.1.0"\n\n'
                '[c-interop]\n'
                f'libs = ["{bad_lib}"]\n',
                encoding="utf-8",
            )
            bad = self.run_clynx(["check", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
            self.assertNotEqual(bad.returncode, 0, bad_lib)
            self.assertIn("PKG0001", bad.stdout + bad.stderr, bad_lib)

    def test_phase2b_invalid_header_keyword_and_inactive_target(self) -> None:
        proj = self.tmp_root / "phase2b_guards"
        (proj / "inc").mkdir(parents=True)
        (proj / "src").mkdir(parents=True)
        (proj / "inc" / "type.h").write_text("#define T_VAL 1\n", encoding="utf-8")
        (proj / "inc" / "ok.h").write_text("#define OK_VAL 7\n", encoding="utf-8")
        (proj / "clynx.toml").write_text(
            '[package]\nname = "guards"\nversion = "0.1.0"\n'
            'entry = "custom_entry.cx"\n\n'
            '[c-interop]\ninclude_dirs = ["inc"]\n',
            encoding="utf-8",
        )

        # Entry file outside `src/` is discovered and `@target` filters inactive headers cleanly.
        (proj / "custom_entry.cx").write_text(
            'module main;\n'
            f'@target::os("{INACTIVE_OS}")\n'
            '@import_c("missing_inactive_os.h") as inactive_c;\n'
            'import c "ok.h" as okh;\n'
            'fn main(): i32 { return okh::OK_VAL as i32; }\n',
            encoding="utf-8",
        )
        run = self.run_clynx(["run", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
        self.assertEqual(run.returncode, 7, f"{run.stdout}\n{run.stderr}")

        for label, bad_decl in (
            ("reserved_keyword_stem", 'import c "type.h";'),
            ("parent_escape", 'import c "../ok.h" as bad;'),
            ("triple_quoted_raw", 'import c """ok.h""" as bad;'),
            ("windows_drive_colon", 'import c "C:/ok.h" as bad;'),
        ):
            (proj / "custom_entry.cx").write_text(
                f'module main;\n{bad_decl}\nfn main(): i32 {{ return 0; }}\n',
                encoding="utf-8",
            )
            bad = self.run_clynx(["check", "--manifest-path", str(proj / "clynx.toml"), "--offline"])
            self.assertNotEqual(bad.returncode, 0, label)
            self.assertIn("E0003", bad.stdout + bad.stderr, label)


if __name__ == "__main__":
    unittest.main()

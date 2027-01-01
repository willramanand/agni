"""Language and standard-library regression integration suite."""

from __future__ import annotations

import os
from pathlib import Path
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

def _section_doc_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 P4 `agni doc` items 31 (FR-85) and 32 (FR-86)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch2DocTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-batch2-doc-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def write_source(self, name: str, text: str) -> Path:
            path = self.root / name
            path.write_text(text, encoding="utf-8")
            return path

        def run_agni(self, *args: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=60,
            )

        def doc_items(self, source: Path) -> dict[str, dict]:
            result = self.run_agni("doc", str(source), "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            data = json.loads(result.stdout)
            return {item["id"]: item for item in data["modules"][0]["items"]}

        def doc_check_codes(self, source: Path) -> tuple[int, list[str]]:
            result = self.run_agni("check", str(source), "--doc-check", "--format", "json")
            data = json.loads(result.stdout)
            return result.returncode, [d["code"] for d in data["diagnostics"]]

        def test_fr85_free_text_fails_accepted_on_enum_error(self):
            source = self.write_source(
                "fr85.agni",
                """module main;

/// Read failure.
pub enum ReadError {
    missing,
}

/// Reads a number.
///
/// @fails missing There is no number.
pub fn accepted(): u32 fails ReadError {
    return err(.missing);
}

/// Reads a number.
///
/// @fails Returns an error when there is no number.
pub fn refused(): u32 fails ReadError {
    return err(.missing);
}

fn main() {}
""",
            )
            rc, codes = self.doc_check_codes(source)
            self.assertEqual((rc, codes), (0, []))
            items = self.doc_items(source)
            self.assertIn("main::accepted", items)
            self.assertIn("main::refused", items)

        def test_fr85_negative_cases_still_error(self):
            infallible = self.write_source(
                "fr85_infallible.agni",
                """module main;

/// Does not fail.
///
/// @fails Returns an error even though it cannot fail.
pub fn plain(): u32 {
    return 1;
}

fn main() {}
""",
            )
            rc, codes = self.doc_check_codes(infallible)
            self.assertEqual((rc, codes), (1, ["E0704"]))

            typo = self.write_source(
                "fr85_typo.agni",
                """module main;

/// Read failure.
pub enum ReadError {
    missing,
}

/// Reads a number.
///
/// @fails mising Typo in case name.
pub fn bad(): u32 fails ReadError {
    return err(.missing);
}

fn main() {}
""",
            )
            rc, codes = self.doc_check_codes(typo)
            self.assertEqual(rc, 1)
            self.assertEqual(sorted(codes), ["E0704", "W0706"])

            duplicate = self.write_source(
                "fr85_dup.agni",
                """module main;

/// Read failure.
pub enum ReadError {
    missing,
}

/// Reads a number.
///
/// @fails Returns an error when empty.
/// @fails Reports another failure sentence.
pub fn dup(): u32 fails ReadError {
    return err(.missing);
}

fn main() {}
""",
            )
            rc, codes = self.doc_check_codes(duplicate)
            self.assertEqual((rc, codes), (1, ["E0704"]))

        def test_fr86_visibility_and_annotated_signatures(self):
            source = self.write_source(
                "fr86.agni",
                """module main;

/// Only for the package.
pub(pkg) fn plain(): u32 {
    return 1;
}

/// Only for the package.
@codegen::inline
pub(pkg) fn annotated(): u32 {
    return 2;
}

/// For everyone.
@codegen::inline
pub fn exported(): u32 {
    return 3;
}

/// Stacked annotations.
@target::os("windows")
@codegen::inline
pub fn stacked_win(x: u32): u32 {
    return x;
}

/// Stacked annotations.
@target::os("linux")
@codegen::inline
pub fn stacked_linux(x: u32): u32 {
    return x;
}

/// Package constant.
pub(pkg) const PKG_CONST: u32 = 7;

/// Package alias.
pub(pkg) type PkgAlias = u32;

/// Package global.
pub(pkg) static PKG_GLOBAL: u32 = 9;

/// Public struct with mixed field visibility.
pub struct Mixed {
    /// Open field.
    pub open: u32;
    /// Package field.
    pub(pkg) inner: u32;
    /// Private field.
    hidden: u32;
}

/// Package struct.
pub(pkg) struct PkgStruct {
    /// Bounded by enclosing struct.
    pub value: u32;
}

/// Package enum.
pub(pkg) enum PkgEnum {
    /// Variant inherits enum visibility.
    only,
}

/// Package interface.
pub(pkg) interface PkgIface {
    /// Requirement inherits interface visibility.
    fn ping(): u32;
}

/// Private helper.
fn secret(): u32 {
    return 0;
}

fn main() {}
""",
            )
            items = self.doc_items(source)
            self.assertEqual(items["main::plain"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::plain"]["signature"], "pub(pkg) fn plain(): u32")

            self.assertEqual(items["main::annotated"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::annotated"]["signature"], "pub(pkg) fn annotated(): u32")

            self.assertEqual(items["main::exported"]["visibility"], "pub")
            self.assertEqual(items["main::exported"]["signature"], "pub fn exported(): u32")

            stacked_id = "main::stacked_win" if os.name == "nt" else "main::stacked_linux"
            stacked_name = "stacked_win" if os.name == "nt" else "stacked_linux"
            self.assertEqual(items[stacked_id]["visibility"], "pub")
            self.assertEqual(items[stacked_id]["signature"], f"pub fn {stacked_name}(x: u32): u32")

            self.assertEqual(items["main::PKG_CONST"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::PkgAlias"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::PKG_GLOBAL"]["visibility"], "pub(pkg)")

            self.assertEqual(items["main::Mixed"]["visibility"], "pub")
            self.assertEqual(items["main::Mixed.open"]["visibility"], "pub")
            self.assertEqual(items["main::Mixed.inner"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::Mixed.hidden"]["visibility"], "private")

            self.assertEqual(items["main::PkgStruct"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::PkgStruct.value"]["visibility"], "pub(pkg)")

            self.assertEqual(items["main::PkgEnum"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::PkgEnum.only"]["visibility"], "pub(pkg)")

            self.assertEqual(items["main::PkgIface"]["visibility"], "pub(pkg)")
            self.assertEqual(items["main::PkgIface.ping"]["visibility"], "pub(pkg)")

            self.assertEqual(items["main::secret"]["visibility"], "private")

        def test_fr86_user_annotation_brace_skipped_in_signature(self):
            source = self.write_source(
                "fr86_user_ann.agni",
                """module sample;

@meta::annotation("fn")
struct Mark {
    pub count: i32 = 1;
}

/// Annotated function.
@sample::Mark { count: 2 }
pub fn marked(x: i32): i32 {
    return x;
}

fn main() {}
""",
            )
            items = self.doc_items(source)
            self.assertEqual(items["sample::marked"]["visibility"], "pub")
            self.assertEqual(items["sample::marked"]["signature"], "pub fn marked(x: i32): i32")

    return [("KilnBatch2DocTests", KilnBatch2DocTests)]


def _section_syntax_and_types_a() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 items 1 (FR-135), 4 (FR-115), and 7 (FR-93)."""

    import ctypes.util
    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build", "build-release", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    def _find_non_llvm_library() -> Path | None:
        if os.name == "nt":
            system_root = Path(os.environ.get("SystemRoot", r"C:\Windows"))
            for name in ("version.dll", "userenv.dll"):
                candidate = system_root / "System32" / name
                if candidate.is_file():
                    return candidate.resolve()
            return None
        found = ctypes.util.find_library("c")
        if found and Path(found).is_absolute() and Path(found).is_file():
            return Path(found).resolve()
        return None


    def _build_fake_llvm20_library(out_dir: Path) -> Path | None:
        c_src = out_dir / "fake_llvm20.c"
        if os.name == "nt":
            out_lib = out_dir / "LLVM-C.dll"
            c_src.write_text(
                "__declspec(dllexport) void LLVMGetVersion(unsigned* major, unsigned* minor, unsigned* patch) {\n"
                "    if (major) *major = 20;\n"
                "    if (minor) *minor = 1;\n"
                "    if (patch) *patch = 8;\n"
                "}\n",
                encoding="utf-8",
            )
            for compiler in ("clang", "gcc"):
                exe = shutil.which(compiler)
                if not exe:
                    continue
                res = subprocess.run(
                    [exe, "-shared", "-o", str(out_lib), str(c_src)],
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                if res.returncode == 0 and out_lib.is_file():
                    return out_lib.resolve()
            cl = shutil.which("cl")
            if cl:
                res = subprocess.run(
                    [cl, "/nologo", "/LD", str(c_src), f"/Fe:{out_lib}"],
                    cwd=out_dir,
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                if res.returncode == 0 and out_lib.is_file():
                    return out_lib.resolve()
            return None

        ext = ".dylib" if sys.platform == "darwin" else ".so"
        out_lib = out_dir / f"libLLVM-20{ext}"
        c_src.write_text(
            "void LLVMGetVersion(unsigned* major, unsigned* minor, unsigned* patch) {\n"
            "    if (major) *major = 20;\n"
            "    if (minor) *minor = 1;\n"
            "    if (patch) *patch = 8;\n"
            "}\n",
            encoding="utf-8",
        )
        for compiler in ("clang", "cc", "gcc"):
            exe = shutil.which(compiler)
            if not exe:
                continue
            res = subprocess.run(
                [exe, "-shared", "-fPIC", "-o", str(out_lib), str(c_src)],
                capture_output=True,
                text=True,
                timeout=30,
            )
            if res.returncode == 0 and out_lib.is_file():
                return out_lib.resolve()
        return None


    class KilnBatch2P1Tests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-batch2-p1-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args, env_override: dict[str, str] | None = None):
            env = self.env if env_override is None else {**self.env, **env_override}
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return res, run

        def test_fr135_w0921_preserves_width_sensitive_casts(self):
            repro = """module main;
import std::io;

fn wide(value: u32): usize {
    return (value *% 0x9E37_79B1) >> 22;
}

fn narrow(value: u32): usize {
    return ((value *% 0x9E37_79B1) >> 22) as usize;
}

fn main() {
    discard io::println($"{wide(7)} {narrow(7)}");
}
"""
            _, run = self.build_and_run("fr135_repro", repro, expected_exit=0)
            self.assertEqual(run.stdout.strip(), "4430 334")

            src = self.root / "fr135_repro.agni"
            lint = self.invoke(
                "check", str(src), "--lint", "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(lint.returncode, 0, (lint.stdout, lint.stderr))
            data = json.loads(lint.stdout)
            w0921 = [d for d in data["diagnostics"] if d["code"] == "W0921"]
            self.assertEqual(w0921, [], data)

            ops_source = """module main;

fn add_wrap(a: u32, b: u32): u64 {
    return (a +% b) as u64;
}

fn shift_left(a: u32): usize {
    return (a << 3) as usize;
}

fn negate(x: i32): i64 {
    return (-x) as i64;
}

fn mul(a: u32, b: u32): u64 {
    return (a * b) as u64;
}

fn main(): i32 {
    discard add_wrap(1, 2) + (shift_left(1) as u64) + (negate(1) as u64) + mul(2, 3);
    return 0;
}
"""
            ops_src = self.root / "fr135_ops.agni"
            ops_src.write_text(ops_source, encoding="utf-8")
            ops_lint = self.invoke(
                "check", str(ops_src), "--lint", "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(ops_lint.returncode, 0, (ops_lint.stdout, ops_lint.stderr))
            ops_data = json.loads(ops_lint.stdout)
            self.assertEqual([d for d in ops_data["diagnostics"] if d["code"] == "W0921"], [], ops_data)

        def test_fr135_w0921_still_flags_redundant_simple_casts(self):
            source = """module main;

fn callee(x: u32): u32 {
    return x;
}

fn widen_name(x: u32): usize {
    return x as usize;
}

fn same_type(x: i32): i32 {
    return x as i32;
}

fn widen_call(x: u32): u64 {
    return callee(x) as u64;
}

fn main(): i32 {
    discard widen_name(1) + (same_type(0) as usize) + (widen_call(2) as usize);
    return 0;
}
"""
            src = self.root / "fr135_redundant.agni"
            src.write_text(source, encoding="utf-8")
            lint = self.invoke(
                "check", str(src), "--lint", "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(lint.returncode, 0, (lint.stdout, lint.stderr))
            data = json.loads(lint.stdout)
            lines = [d["primary_span"]["start_line"] for d in data["diagnostics"] if d["code"] == "W0921"]
            self.assertEqual(lines, [8, 12, 16], data)

        def test_fr115_non_llvm_library_exits_cleanly(self):
            foreign = _find_non_llvm_library()
            if foreign is None:
                self.skipTest("no loadable non-LLVM system library found")
            src = self.root / "fr115.agni"
            src.write_text(
                "module main;\nfn main(): i32 {\n    let x: f64 = 1.5;\n    return if (x > 1.0) { 0 } else { 1 };\n}\n",
                encoding="utf-8",
            )
            res = self.invoke(
                "build",
                str(src),
                "--release",
                "--no-daemon",
                "--cache-root",
                str(self.root / "cache"),
                env_override={"AGNI_LLVM_LIBRARY": str(foreign)},
            )
            self.assertEqual(res.returncode, 1, (res.stdout, res.stderr))
            combined = res.stdout + res.stderr
            self.assertIn("lacks LLVMGetVersion", combined)

        def test_fr115_old_llvm_version_checked_before_symbols_no_crash(self):
            fake = _build_fake_llvm20_library(self.root)
            if fake is None:
                self.skipTest("no C compiler available to build fake LLVM-C library")
            src = self.root / "fr115_old.agni"
            src.write_text(
                "module main;\nfn main(): i32 {\n    let x: f64 = 1.5;\n    return if (x > 1.0) { 0 } else { 1 };\n}\n",
                encoding="utf-8",
            )
            res = self.invoke(
                "build",
                str(src),
                "--release",
                "--no-daemon",
                "--cache-root",
                str(self.root / "cache"),
                env_override={"AGNI_LLVM_LIBRARY": str(fake)},
            )
            self.assertEqual(res.returncode, 1, (res.stdout, res.stderr))
            combined = res.stdout + res.stderr
            self.assertIn("20.1.8", combined)
            self.assertIn("23.x", combined)
            self.assertNotIn("lacks ", combined)

        def test_fr93_inline_on_interface_default_methods(self):
            source = """module main;

pub interface Wire {
    @codegen::inline
    fn bits(): u32 {
        return 8;
    }

    @codegen::inline
    mut fn bump(): u32 {
        return 1;
    }

    @codegen::inline
    move fn take_code(): u32 => 4;

    @codegen::inline
    unsafe fn raw_code(): u32 {
        return 2;
    }
}

struct Ping: Wire {}

fn main() {
    var ping = Ping {};
    assert(ping.bits() == 8);
    assert(ping.bump() == 1);
    unsafe {
        assert(ping.raw_code() == 2);
    }
    assert(ping.take_code() == 4);
}
"""
            self.build_and_run("fr93_inline_default", source, expected_exit=0)
            fmt = self.invoke("fmt", str(self.root / "fr93_inline_default.agni"), "--check")
            self.assertEqual(fmt.returncode, 0, (fmt.stdout, fmt.stderr))

            conflict = """module main;

pub interface Bad {
    @codegen::inline
    @codegen::noinline
    fn bits(): u32 {
        return 8;
    }
}

fn main() {}
"""
            conflict_src = self.root / "fr93_conflict.agni"
            conflict_src.write_text(conflict, encoding="utf-8")
            res = self.invoke(
                "check", "-j", "1", str(conflict_src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            report = json.loads(res.stdout)
            self.assertTrue(
                any(d["severity"] == "error" and d["code"] == "E0803" for d in report["diagnostics"]),
                report,
            )

            on_type = """module main;

pub interface BadType {
    @codegen::inline
    type Item;
}

fn main() {}
"""
            on_type_src = self.root / "fr93_on_type.agni"
            on_type_src.write_text(on_type, encoding="utf-8")
            res2 = self.invoke(
                "check", "-j", "1", str(on_type_src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res2.returncode, 0, (res2.stdout, res2.stderr))
            report2 = json.loads(res2.stdout)
            self.assertTrue(
                any(d["severity"] == "error" and d["code"] == "E0801" for d in report2["diagnostics"]),
                report2,
            )

    return [("KilnBatch2P1Tests", KilnBatch2P1Tests)]


def _section_const_and_tests() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 items 2 (FR-33) and 3 (FR-25)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build", "build-release", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    FR33_BASE = """module main;

import std::meta;

interface Holder {
    type Item;
}

struct Box<T: Owned>: Holder {
    value: T;
}

type Box::Item = T;

struct Pair {
    pub first: Box<u32>;
    pub second: Box<__SECOND__>;
}

const fn repeats<Q: meta::Record>(): bool {
    var count: usize = 0;
    const for <F: Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<Box<F::Item>>()) {
                count += 1;
            }
        }
    }
    return count > 2;
}

fn check<Q: meta::Record>() {
    static_assert(!repeats<Q>(), "a type is repeated");
}

fn main() {
    check<Pair>();
    assert(__EXPECT_REPEATS__);
}
"""


    class KilnBatch2P1ConstTestTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-batch2-p1-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args, cwd: Path | None = None):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return res, run

        def check_reject(self, name: str, source: str, expected_code: str, expected_text: str = ""):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            matching = [
                d
                for d in report["diagnostics"]
                if d["severity"] == "error" and d["code"] == expected_code
            ]
            self.assertTrue(matching, (name, expected_code, report))
            if expected_text:
                self.assertTrue(
                    any(expected_text in d["message"] for d in matching),
                    (name, expected_text, matching),
                )
            return report

        def _write_pkg(self, name: str, files: dict[str, str], deps: dict[str, Path] | None = None) -> Path:
            pkg = self.root / name
            (pkg / "src").mkdir(parents=True, exist_ok=True)
            toml = f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
            if deps:
                toml += "\n[dependencies]\n"
                for dep_name, dep_path in deps.items():
                    rel = os.path.relpath(dep_path, pkg).replace("\\", "/")
                    toml += f'{dep_name} = {{ path = "{rel}" }}\n'
            (pkg / "agni.toml").write_text(toml, encoding="utf-8")
            for rel_path, content in files.items():
                full = pkg / rel_path
                full.parent.mkdir(parents=True, exist_ok=True)
                full.write_text(content, encoding="utf-8")
            return pkg

        def test_fr33_const_associated_type_duplicate_rejected(self):
            source = FR33_BASE.replace("__SECOND__", "u32").replace("__EXPECT_REPEATS__", "repeats<Pair>()")
            self.check_reject("fr33_dup", source, "E0835", "a type is repeated")

        def test_fr33_const_associated_type_distinct_passes(self):
            source = FR33_BASE.replace("__SECOND__", "i32").replace("__EXPECT_REPEATS__", "!repeats<Pair>()")
            self.build_and_run("fr33_distinct", source, expected_exit=0)

        def test_fr33_const_associated_type_direct_projection(self):
            source = """module main;

import std::meta;

interface Holder {
    type Item;
}

struct Box<T: Owned>: Holder {
    value: T;
}

type Box::Item = T;

struct Pair {
    pub first: Box<u32>;
    pub second: u32;
}

const fn has_item_match<Q: meta::Record>(): bool {
    const for <F: Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<F::Item>()) {
                return true;
            }
        }
    }
    return false;
}

fn check<Q: meta::Record>() {
    static_assert(!has_item_match<Q>(), "matched F::Item");
}

fn main() {
    check<Pair>();
}
"""
            self.check_reject("fr33_direct_proj", source, "E0835", "matched F::Item")

        def test_fr33_cross_package_private_fields(self):
            def make_mod(name: str, second: str, expose_all: bool) -> str:
                attr = '@meta::fields("all")\n' if expose_all else ""
                return f"""module {name};

    import std::meta;

    pub interface Holder {{
        type Item;
    }}

    pub struct Box<T: Owned>: Holder {{
        value: T;
    }}

    type Box::Item = T;

    {attr}pub struct Pair {{
        first: Box<u32>;
        second: Box<{second}>;
    }}

    pub const fn repeats<Q: meta::Record>(): bool {{
        var count: usize = 0;
        const for <F: Holder>(_other in meta::fields<Q>()) {{
            const for (field in meta::fields<Q>()) {{
                if (field.is<Box<F::Item>>()) {{
                    count += 1;
                }}
            }}
        }}
        return count > 2;
    }}
    """

            # Helper defined inside dep module sees private fields of dep::Pair in both
            # const eval and runtime even without @meta::fields("all").
            dep_dup = self._write_pkg("dep_dup", {"src/lib.agni": make_mod("dep_dup", "u32", False)})
            app_dup = self._write_pkg(
                "app_dup",
                {
                    "src/main.agni": """module main;
import std::meta;
import dep_dup;

fn check<Q: meta::Record>() {
    static_assert(!dep_dup::repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_dup::Pair>();
}
"""
                },
                deps={"dep_dup": dep_dup},
            )
            fetch_dup = self.invoke("fetch", "--manifest-path", str(app_dup / "agni.toml"), "--offline")
            self.assertEqual(fetch_dup.returncode, 0, (fetch_dup.stdout, fetch_dup.stderr))
            res_dup = self.invoke("check", "--manifest-path", str(app_dup / "agni.toml"), "--offline", "--format", "json")
            self.assertNotEqual(res_dup.returncode, 0, (res_dup.stdout, res_dup.stderr))
            self.assertIn("a type is repeated", res_dup.stdout + res_dup.stderr)

            dep_ok = self._write_pkg("dep_ok", {"src/lib.agni": make_mod("dep_ok", "i32", False)})
            app_ok = self._write_pkg(
                "app_ok",
                {
                    "src/main.agni": """module main;
import std::meta;
import dep_ok;

fn check<Q: meta::Record>() {
    static_assert(!dep_ok::repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_ok::Pair>();
    assert(!dep_ok::repeats<dep_ok::Pair>());
}
"""
                },
                deps={"dep_ok": dep_ok},
            )
            fetch_ok = self.invoke("fetch", "--manifest-path", str(app_ok / "agni.toml"), "--offline")
            self.assertEqual(fetch_ok.returncode, 0, (fetch_ok.stdout, fetch_ok.stderr))
            res_ok = self.invoke("run", "--manifest-path", str(app_ok / "agni.toml"), "--offline")
            self.assertEqual(res_ok.returncode, 0, (res_ok.stdout, res_ok.stderr))

            # External module iterating dep::Pair without @meta::fields("all") sees 0 hidden fields
            # (matching runtime), while @meta::fields("all") exposes them to external callers too.
            app_ext_hidden = self._write_pkg(
                "app_ext_hidden",
                {
                    "src/main.agni": """module main;
import std::meta;
import dep_dup;

const fn ext_repeats<Q: meta::Record>(): bool {
    var count: usize = 0;
    const for <F: dep_dup::Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<dep_dup::Box<F::Item>>()) {
                count += 1;
            }
        }
    }
    return count > 2;
}

fn check<Q: meta::Record>() {
    static_assert(!ext_repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_dup::Pair>();
    assert(!ext_repeats<dep_dup::Pair>());
}
"""
                },
                deps={"dep_dup": dep_dup},
            )
            fetch_ext_hidden = self.invoke("fetch", "--manifest-path", str(app_ext_hidden / "agni.toml"), "--offline")
            self.assertEqual(fetch_ext_hidden.returncode, 0, (fetch_ext_hidden.stdout, fetch_ext_hidden.stderr))
            res_ext_hidden = self.invoke("run", "--manifest-path", str(app_ext_hidden / "agni.toml"), "--offline")
            self.assertEqual(res_ext_hidden.returncode, 0, (res_ext_hidden.stdout, res_ext_hidden.stderr))

            dep_all = self._write_pkg("dep_all", {"src/lib.agni": make_mod("dep_all", "u32", True)})
            app_ext_all = self._write_pkg(
                "app_ext_all",
                {
                    "src/main.agni": """module main;
import std::meta;
import dep_all;

const fn ext_repeats<Q: meta::Record>(): bool {
    var count: usize = 0;
    const for <F: dep_all::Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<dep_all::Box<F::Item>>()) {
                count += 1;
            }
        }
    }
    return count > 2;
}

fn check<Q: meta::Record>() {
    static_assert(!ext_repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_all::Pair>();
}
"""
                },
                deps={"dep_all": dep_all},
            )
            fetch_ext_all = self.invoke("fetch", "--manifest-path", str(app_ext_all / "agni.toml"), "--offline")
            self.assertEqual(fetch_ext_all.returncode, 0, (fetch_ext_all.stdout, fetch_ext_all.stderr))
            res_ext_all = self.invoke(
                "check", "--manifest-path", str(app_ext_all / "agni.toml"), "--offline", "--format", "json"
            )
            self.assertNotEqual(res_ext_all.returncode, 0, (res_ext_all.stdout, res_ext_all.stderr))
            self.assertIn("a type is repeated", res_ext_all.stdout + res_ext_all.stderr)

        def test_fr25_inline_test_excluded_in_non_test_builds(self):
            lib = self._write_pkg(
                "lib",
                {
                    "src/lib.agni": """module lib;

pub fn one(): i32 {
    return 1;
}

@build::test
fn helper(): i32 {
    return 1;
}

test "one" {
    assert(one() == helper());
}

@build::test
test "explicit" {
    assert(helper() == 1);
}
"""
                },
            )
            app = self._write_pkg(
                "app",
                {
                    "src/main.agni": """module main;
import lib;

fn main(): i32 {
    return lib::one() - 1;
}
"""
                },
                deps={"lib": lib},
            )

            # Library `check` and `build` pass (inline `test` blocks excluded).
            lib_check = self.invoke("check", "--manifest-path", str(lib / "agni.toml"), "--offline")
            self.assertEqual(lib_check.returncode, 0, (lib_check.stdout, lib_check.stderr))

            lib_build = self.invoke("build", "--manifest-path", str(lib / "agni.toml"), "--offline")
            self.assertEqual(lib_build.returncode, 0, (lib_build.stdout, lib_build.stderr))

            # Dependent package `check` passes.
            app_fetch = self.invoke("fetch", "--manifest-path", str(app / "agni.toml"), "--offline")
            self.assertEqual(app_fetch.returncode, 0, (app_fetch.stdout, app_fetch.stderr))
            app_check = self.invoke("check", "--manifest-path", str(app / "agni.toml"), "--offline")
            self.assertEqual(app_check.returncode, 0, (app_check.stdout, app_check.stderr))

            # Library `test` includes and runs both `test "one"` and `@build::test test "explicit"`.
            lib_test = self.invoke("test", "--manifest-path", str(lib / "agni.toml"), "--offline", "--format", "json")
            self.assertEqual(lib_test.returncode, 0, (lib_test.stdout, lib_test.stderr))
            report = json.loads(lib_test.stdout)
            names = {tc["name"] for tc in report.get("test_cases", [])}
            self.assertEqual(names, {"one", "explicit"}, report)

            # Intentional error inside inline `test` still fails `agni test` and `agni check --test`,
            # while plain `agni check` excludes it.
            (lib / "src/lib.agni").write_text(
                """module lib;

pub fn one(): i32 {
    return 1;
}

@build::test
fn helper(): i32 {
    return 1;
}

test "one" {
    assert(one() == missing_fn());
}
""",
                encoding="utf-8",
            )
            lib_check_ok = self.invoke("check", "--manifest-path", str(lib / "agni.toml"), "--offline")
            self.assertEqual(lib_check_ok.returncode, 0, (lib_check_ok.stdout, lib_check_ok.stderr))

            lib_test_fail = self.invoke("test", "--manifest-path", str(lib / "agni.toml"), "--offline")
            self.assertNotEqual(lib_test_fail.returncode, 0, (lib_test_fail.stdout, lib_test_fail.stderr))

    return [("KilnBatch2P1ConstTestTests", KilnBatch2P1ConstTestTests)]


def _section_syntax_and_types_b() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 P2 items 5 (FR-34/48) and 6 (FR-56)."""

    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest


    def extract_llvm_define(ir_text: str, name_fragment: str) -> str:
        pattern = re.compile(rf"^define [^\n]*@{re.escape(name_fragment)}\(", re.M)
        match = pattern.search(ir_text)
        if not match:
            # Fallback for mangled suffixes/prefixes containing name_fragment.
            pattern = re.compile(rf"^define [^\n]*@[^\s(]*{re.escape(name_fragment)}[^\s(]*\(", re.M)
            match = pattern.search(ir_text)
        assert match, f"missing LLVM define matching {name_fragment!r}"
        rest = ir_text[match.start():]
        end = rest.find("\n}\n")
        if end == -1:
            end = rest.find("\n}")
        assert end != -1, f"unterminated LLVM define for {name_fragment!r}"
        return rest[:end + 2]


    class KilnBatch2P2Tests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-b2p2-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args, env_extra=None):
            env = dict(self.env, **(env_extra or {}))
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_err(self, source: str, code: str):
            path = self.root / "bad.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
            self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
            self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

        def build_and_run(self, source: str, release: bool = False, emit_llvm: bool = False):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            cache_dir = self.root / ("cache-rel" if release else "cache-dev")
            src.write_text(source, encoding="utf-8")
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir)]
            if release:
                args.append("--release")
            if emit_llvm:
                args.extend(["--backend=llvm", "--emit-llvm"])
            res = self.invoke(*args)
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))
            ir_text = ""
            if emit_llvm:
                ll_files = sorted(cache_dir.rglob("*.ll"))
                self.assertTrue(ll_files, f"no .ll files emitted under {cache_dir}")
                ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)
            return run, ir_text

        def test_fr48_repro_explicit_inline_closure(self):
            source = """module main;

@codegen::inline
fn apply<F: FnMut(usize): void>(count: usize, body: F) {
    var call = move body;
    for (row in 0..count) {
        call(row);
    }
}

fn main() {
    var sum: usize = 0;
    apply(
        4,
        @codegen::inline fn(row: usize) {
            sum += row;
        }
    );
    assert(sum == 6);
}
"""
            self.build_and_run(source, release=True)
            src = self.root / "main.agni"
            fmt = self.invoke("fmt", str(src), "--check")
            self.assertEqual(fmt.returncode, 0, (fmt.stdout, fmt.stderr))

        def test_fr48_large_closure_inlined_explicit_and_implicit(self):
            source = """module main;

@codegen::inline
fn each<F: FnMut(usize): void>(count: usize, body: F) {
    var call = move body;
    for (row in 0..count) {
        call(row);
    }
}

@codegen::noinline
fn run_explicit(n: usize, pos: &mut f32[64], vel: &f32[64], acc: &f32[64], mass: &f32[64], dt: f32): f32 {
    var total: f32 = 0.0;
    each(n, @codegen::inline fn(row: usize) {
        let p = pos[row];
        let v = vel[row] + acc[row] * dt;
        let m = mass[row];
        let next = p + v * dt;
        pos[row] = next;
        total += next * m + v * 0.5 + acc[row] * 0.25;
    });
    return total;
}

@codegen::noinline
fn run_implicit(n: usize, pos: &mut f32[64], vel: &f32[64], acc: &f32[64], mass: &f32[64], dt: f32): f32 {
    var total: f32 = 0.0;
    each(n, fn(row: usize) {
        let p = pos[row];
        let v = vel[row] + acc[row] * dt;
        let m = mass[row];
        let next = p + v * dt;
        pos[row] = next;
        total += next * m + v * 0.5 + acc[row] * 0.25;
    });
    return total;
}

fn main() {
    var p1: f32[64] = [1.0; 64];
    var p2: f32[64] = [1.0; 64];
    let vel: f32[64] = [2.0; 64];
    let acc: f32[64] = [4.0; 64];
    let mass: f32[64] = [3.0; 64];
    let r1 = run_explicit(64, &mut p1, &vel, &acc, &mass, 0.5);
    let r2 = run_implicit(64, &mut p2, &vel, &acc, &mass, 0.5);
    assert(r1 == r2);
    assert(p1[0] == p2[0]);
    assert(p1[63] == p2[63]);
}
"""
            _, ir_text = self.build_and_run(source, release=True, emit_llvm=True)
            for fn_name in ("run_explicit", "run_implicit"):
                body = extract_llvm_define(ir_text, fn_name)
                self.assertNotRegex(body, r"\bcall\b[^\n]*\$closure", body)

        def test_fr48_closure_noinline_and_diagnostics(self):
            source = """module main;

@codegen::inline
fn apply<F: FnMut(usize): void>(count: usize, body: F) {
    var call = move body;
    for (row in 0..count) {
        call(row);
    }
}

fn main() {
    var sum: usize = 0;
    apply(4, @codegen::noinline fn(row: usize) {
        sum += row;
    });
    assert(sum == 6);
}
"""
            _, ir_text = self.build_and_run(source, release=True, emit_llvm=True)
            self.assertRegex(ir_text, r"define[^\n]*\$closure[^\n]*\bnoinline\b|attributes\s+#\d+\s*=\s*\{[^}]*\bnoinline\b")

            self.check_err(
                "module main;\nfn main() { let f = @codegen::inline @codegen::noinline fn(x: i32): i32 => x; }\n",
                "E0803",
            )
            self.check_err(
                "module main;\nfn main() { let f = @codegen::inline @codegen::inline fn(x: i32): i32 => x; }\n",
                "E0803",
            )
            self.check_err(
                "module main;\nfn main() { let f = @codegen::inline(1) fn(x: i32): i32 => x; }\n",
                "E0802",
            )
            self.check_err(
                "module main;\nfn main() { let x = @codegen::inline 123; }\n",
                "E0122",
            )
            self.check_err(
                'module main;\nfn main() { let f = @target::os("linux") fn(x: i32): i32 => x; }\n',
                "E0122",
            )

        def test_fr56_enum64_tag_first_eq(self):
            variants = ",\n    ".join(f"a{i}" for i in range(64))
            source = f"""module main;

    import std::meta;
    import std::ops;

    pub enum Op: Copy, ops::Eq {{
        {variants}
    }}

    @codegen::noinline
    fn same(a: &Op, b: &Op): bool => *a == *b;

    fn main() {{
        let first: Op = .a0;
        let mid: Op = .a31;
        let last: Op = .a63;
        assert(meta::enum_tag(&first) == 0);
        assert(meta::enum_tag(&mid) == 31);
        assert(meta::enum_tag(&last) == 63);
        assert(same(&first, &first));
        assert(same(&mid, &mid));
        assert(same(&last, &last));
        assert(!same(&first, &last));
        assert(!same(&mid, &last));
    }}
    """
            _, ir_text = self.build_and_run(source, release=True, emit_llvm=True)
            same_ir = extract_llvm_define(ir_text, "same")
            icmps = re.findall(r"\bicmp\b", same_ir)
            branches = re.findall(r"\bbr\b", same_ir)
            self.assertLessEqual(len(icmps), 2, same_ir)
            self.assertLessEqual(len(branches), 1, same_ir)
            self.assertNotIn("switch ", same_ir, same_ir)

        def test_fr56_payload_and_backed_enum_eq(self):
            source = """module main;

import std::meta;
import std::ops;

pub enum Msg: Copy, ops::Eq {
    idle,
    ping { value: i32 },
    pair { a: i32, b: i32 },
    quit
}

pub enum Code: u16 impl Copy, ops::Eq {
    ok = 10,
    fail = 42
}

fn main() {
    let i1: Msg = .idle;
    let i2: Msg = .idle;
    let p1: Msg = .ping { value: 7 };
    let p2: Msg = .ping { value: 7 };
    let p3: Msg = .ping { value: 9 };
    let q1: Msg = .pair { a: 1, b: 2 };
    let q2: Msg = .pair { a: 1, b: 2 };
    let q3: Msg = .pair { a: 1, b: 3 };
    let e: Msg = .quit;

    assert(i1 == i2);
    assert(i1 != e);
    assert(i1 != p1);
    assert(p1 == p2);
    assert(p1 != p3);
    assert(q1 == q2);
    assert(q1 != q3);
    assert(meta::enum_tag(&i1) == 0);
    assert(meta::enum_tag(&p1) == 1);
    assert(meta::enum_tag(&q1) == 2);
    assert(meta::enum_tag(&e) == 3);

    let c1: Code = .ok;
    let c2: Code = .fail;
    assert(meta::enum_tag(&c1) == 10);
    assert(meta::enum_tag(&c2) == 42);
    assert(c1 == .ok);
    assert(c1 != c2);
}
"""
            self.build_and_run(source, release=True)

    return [("KilnBatch2P2Tests", KilnBatch2P2Tests)]


def _section_borrow_regressions_a() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 items 13 (FR-26), 14 (FR-30), and 17 (FR-31)."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class KilnBatch2P3BorrowsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-b2p3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_err(self, source: str, code: str):
            path = self.root / "bad.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache-err"))
            self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
            self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

        def build_and_run(self, source: str, expected_exit: int = 0):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            cache_dir = self.root / "cache-dev"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(cache_dir))
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
            return run

        def test_fr26_shared_getter_ref_param(self):
            source = """module main;

ref struct Holder<ref T> {
    item: T;
}

fn Holder.value(): &T {
    return &self.item;
}

fn main(): i32 {
    let number: i32 = 0;
    let holder = Holder<&i32> { item: &number };
    return **holder.value();
}
"""
            self.build_and_run(source, expected_exit=0)

        def test_fr26_shared_getter_mut_elem_and_mut_method(self):
            source = """module main;

ref struct Holder<ref T> {
    item: T;
}

ref struct Wrapper<ref T> {
    inner: Holder<T>;
}

fn Holder.value(): &T {
    return &self.item;
}

mut fn Holder.value_mut(): &mut T {
    return &mut self.item;
}

fn Wrapper.value(): &T {
    return self.inner.value();
}

fn main(): i32 {
    var owned = Holder<i32> { item: 1 };
    *owned.value_mut() = 7;
    assert(*owned.value() == 7);
    let b: i32 = 0;
    let h = Holder<&i32> { item: &b };
    assert(**h.value() == 0);
    let w = Wrapper<&i32> { inner: Holder<&i32> { item: &b } };
    return **w.value();
}
"""
            self.build_and_run(source, expected_exit=0)

            mut_inner = """module main;

ref struct Holder<ref T> {
    item: T;
}

fn Holder.value(): &T {
    return &self.item;
}

fn main(): i32 {
    var a: i32 = 1;
    let hm = Holder<&mut i32> { item: &mut a };
    return **hm.value();
}
"""
            self.check_err(mut_inner, "E0902")

        def test_fr26_rejects_mut_ref_from_shared_self(self):
            for ret_ty, expected in (("&mut T", "E0204"), ("&mut T?", "E0902"), ("&mut T fails i32", "E0902")):
                with self.subTest(ret_ty=ret_ty):
                    source = f"""module main;

    ref struct Holder<ref T> {{
        item: T;
    }}

    fn Holder.bad_mut(): {ret_ty} {{
        return &mut self.item;
    }}

    fn main(): i32 {{
        return 0;
    }}
    """
                    self.check_err(source, expected)

        def test_fr30_method_mut_ref_param(self):
            source = """module main;

ref struct Game {
    window: &i32;
    sum: i32;
}

struct Driver<ref S> {
    step: fn(&mut S): void;
}

fn Driver.run(state: &mut S) {
    let step = self.step;
    step(state);
}

fn run_step<ref S>(step: fn(&mut S): void, state: &mut S) {
    step(state);
}

fn add(game: &mut Game) {
    game.sum += *game.window;
}

fn main(): i32 {
    let window: i32 = 3;
    var game = Game { window: &window, sum: -6 };
    run_step(add, &mut game);
    let driver = Driver<Game> { step: add };
    driver.run(&mut game);
    return game.sum;
}
"""
            self.build_and_run(source, expected_exit=0)

        def test_fr30_rejects_driver_storing_s_or_ref_s(self):
            stored_value = """module main;

ref struct Game {
    window: &i32;
    sum: i32;
}

ref struct BadDriver<ref S> {
    saved: S;
}

fn BadDriver.run(state: &mut S) {
    discard state;
    discard self;
}

fn main(): i32 {
    let window: i32 = 3;
    let saved = Game { window: &window, sum: 1 };
    var game = Game { window: &window, sum: -6 };
    let driver = BadDriver<Game> { saved: saved };
    driver.run(&mut game);
    return game.sum;
}
"""
            self.check_err(stored_value, "E0204")

            stored_ref = """module main;

ref struct Game {
    window: &i32;
    sum: i32;
}

ref struct BadRefDriver<ref S> {
    saved: &S;
}

fn BadRefDriver.run(state: &mut S) {
    discard state;
    discard self;
}

fn main(): i32 {
    let window: i32 = 3;
    let saved = Game { window: &window, sum: 1 };
    var game = Game { window: &window, sum: -6 };
    let driver = BadRefDriver<Game> { saved: &saved };
    driver.run(&mut game);
    return game.sum;
}
"""
            self.check_err(stored_ref, "E0207")

        def test_fr31_map_err_borrowing_repro(self):
            source = """module main;

import std::result;

ref struct View {
    number: &i32;
}

fn view(number: &i32): View fails i32 {
    return ok(View { number: number });
}

fn main(): i32 {
    let number: i32 = 0;
    let result = view(&number).map_err(fn(cause: i32): i64 => cause as i64);
    return match result {
        ok(view) => *view.number,
        err(_) => 1,
    };
}
"""
            self.build_and_run(source, expected_exit=0)

        def test_fr31_result_combinators_borrowing(self):
            source = """module main;

import std::result;

ref struct View {
    number: &i32;
}

fn view(number: &i32): View fails i32 {
    return ok(View { number: number });
}

fn make_err(n: &i32): i32 fails &i32 {
    return err(n);
}

fn make_plain_err(): i32 fails i32 {
    return err(1);
}

fn main(): i32 {
    let n: i32 = 5;
    let mapped = view(&n).map(fn(v: View): i32 => *v.number);
    let mapped_val = match mapped {
        ok(x) => x,
        err(_) => -1,
    };
    assert(mapped_val == 5);

    let or_e = view(&n).or_err(7 as i64);
    let or_e_val = match or_e {
        ok(v) => *v.number,
        err(_) => -1,
    };
    assert(or_e_val == 5);

    let or_e_borrow = make_plain_err().or_err(&n);
    let or_e_borrow_val = match or_e_borrow {
        ok(_) => -1,
        err(e) => *e,
    };
    assert(or_e_borrow_val == 5);

    let err_mapped = make_err(&n).map_err(fn(cause: &i32): i32 => *cause + 1);
    let err_mapped_val = match err_mapped {
        ok(_) => -1,
        err(e) => e,
    };
    assert(err_mapped_val == 6);

    let err_else = make_err(&n).or_else(fn(cause: &i32): i32 fails i32 => err(*cause + 2));
    let err_else_val = match err_else {
        ok(_) => -1,
        err(e) => e,
    };
    assert(err_else_val == 7);

    let chained = view(&n).and_then(fn(v: View): i32 fails i32 => ok(*v.number));
    let chained_val = match chained {
        ok(x) => x,
        err(_) => -1,
    };
    assert(chained_val == 5);

    return 0;
}
"""
            self.build_and_run(source, expected_exit=0)

        def test_fr31_rejects_escaping_local_borrow_via_map_err(self):
            escape_ok = """module main;

import std::result;

ref struct View {
    number: &i32;
}

fn view(number: &i32): View fails i32 {
    return ok(View { number: number });
}

fn escape(): View fails i64 {
    let number: i32 = 0;
    return view(&number).map_err(fn(cause: i32): i64 => cause as i64);
}

fn main(): i32 {
    return 0;
}
"""
            self.check_err(escape_ok, "E0204")

            escape_err = """module main;

import std::result;

fn make_plain_err(): i32 fails i32 {
    return err(1);
}

fn escape(): i32 fails &i32 {
    let number: i32 = 0;
    return make_plain_err().or_err(&number);
}

fn main(): i32 {
    return 0;
}
"""
            self.check_err(escape_err, "E0204")

    return [("KilnBatch2P3BorrowsTests", KilnBatch2P3BorrowsTests)]


def _section_syntax_const_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 items 19 (FR-47/52), 20 (FR-55), and 22 (FR-91)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build", "build-release", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch2P3SyntaxConstTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-batch2-p3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args, cwd: Path | None = None):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return src, res, run

        def check_reject(self, name: str, source: str, expected_code: str, expected_text: str = ""):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            matching = [
                d
                for d in report["diagnostics"]
                if d["severity"] == "error" and d["code"] == expected_code
            ]
            self.assertTrue(matching, (name, expected_code, report))
            if expected_text:
                self.assertTrue(
                    any(expected_text in d["message"] for d in matching),
                    (name, expected_text, matching),
                )

        def assert_fmt_clean(self, src: Path):
            fmt = self.invoke("fmt", str(src), "--check")
            self.assertEqual(fmt.returncode, 0, (src.name, fmt.stdout, fmt.stderr))

        def test_fr47_generic_fn_name_before_brace(self):
            source = """module main;

struct Cell<T> {
    value: T;
}

fn make<T>(): fn(T): void {
    return keep<T>;
}

fn keep<T>(_value: T) {}

fn pick<T>(): fn(T): void {
    let chosen: Cell<fn(T): void> = { value: keep<T> };
    return chosen.value;
}

fn main() {
    let f = pick<u32>();
    let g = make<u32>();
    f(1);
    g(2);
}
"""
            src, _, _ = self.build_and_run("fr47_generic_name_before_brace", source)
            self.assert_fmt_clean(src)

        def test_fr52_generic_function_before_brace(self):
            source = """module main;

struct Header {
    size: usize;
    free: fn(u8*);
}

fn drop_value<T: Owned>(_memory: u8*) {}

fn header<T: Owned>(): Header {
    return { size: 4, free: drop_value<T> };
}

fn main() {
    assert(header<u32>().size == 4);
}
"""
            src, _, _ = self.build_and_run("fr52_generic_function_before_brace", source)
            self.assert_fmt_clean(src)

        def test_fr47_generic_fn_tail_before_brace(self):
            source = """module main;

fn first<T>(_v: T) {}

fn second<T>(_v: T) {}

fn choose<T>(flag: bool): fn(T): void {
    return if (flag) { first<T> } else { second<T> };
}

fn main() {
    let a = choose<u32>(true);
    let b = choose<u32>(false);
    a(1);
    b(2);
}
"""
            src, _, _ = self.build_and_run("fr47_generic_fn_tail_before_brace", source)
            self.assert_fmt_clean(src)

        def test_fr55_generic_struct_field_default(self):
            source = """module main;

import std::string::StringView;

struct Request<K> {
    key: K;
    priority: i32 = 0;
}

ref struct Multi<K> {
    key: K;
    priority: i32 = 0;
    flag: bool = true;
    arr: u32[4] = [0; 4];
    name: StringView = "x";
}

fn main() {
    let request: Request<u32> = { key: 1 };
    assert(request.priority == 0);
    let multi: Multi<u32> = { key: 7 };
    assert(multi.key == 7 && multi.priority == 0 && multi.flag && multi.arr[3] == 0);
    assert(multi.name.byte_len() == 1 && multi.name.byte(0) == b'x');
}
"""
            src, _, _ = self.build_and_run("fr55_generic_struct_field_default", source)
            self.assert_fmt_clean(src)

        def test_fr55_generic_dependent_field_default_rejected(self):
            self.check_reject(
                "fr55_bad_type_param",
                """module main;

struct Bad<T> {
    value: T = 0;
}

fn main() {}
""",
                "E0901",
                "generic parameters",
            )
            self.check_reject(
                "fr55_bad_const_array",
                """module main;

struct Bad<const N: usize> {
    arr: u32[N] = [0; N];
}

fn main() {}
""",
                "E0901",
                "generic parameters",
            )
            self.check_reject(
                "fr55_bad_const_value",
                """module main;

struct Bad<const N: i32> {
    count: i32 = N;
}

fn main() {}
""",
                "E0901",
                "generic parameters",
            )

        def test_fr91_static_assert_const_parameter_pass(self):
            source = """module main;

struct Angle<const BITS: u32> {
    code: u32;
}

fn Angle.bits(): u32 {
    static_assert(BITS <= 16, "at most 16 bits");
    return BITS;
}

struct Signed<const N: i32> {
    tag: i32;
}

fn Signed.check(): i32 {
    static_assert(N < 0, "must be negative");
    return N;
}

fn check_fn<const LIMIT: u32>(): u32 {
    static_assert(LIMIT <= 4, "limit exceeded");
    return LIMIT;
}

fn main() {
    let angle = Angle<8> { code: 3 };
    assert(angle.bits() == 8 && angle.code == 3);
    let neg = Signed<-5> { tag: 1 };
    assert(neg.check() == -5 && neg.tag == 1);
    assert(check_fn<4>() == 4);
}
"""
            self.build_and_run("fr91_static_assert_const_parameter_pass", source)

        def test_fr91_static_assert_const_parameter_fail(self):
            self.check_reject(
                "fr91_angle_too_wide",
                """module main;

struct Angle<const BITS: u32> {
    code: u32;
}

fn Angle.bits(): u32 {
    static_assert(BITS <= 16, "at most 16 bits");
    return BITS;
}

fn main() {
    let angle = Angle<32> { code: 3 };
    assert(angle.bits() == 32);
}
""",
                "E0835",
                "at most 16 bits",
            )
            self.check_reject(
                "fr91_signed_fail",
                """module main;

struct Signed<const N: i32> {
    tag: i32;
}

fn Signed.check(): i32 {
    static_assert(N < 0, "must be negative");
    return N;
}

fn main() {
    let pos = Signed<5> { tag: 1 };
    assert(pos.check() == 5);
}
""",
                "E0835",
                "must be negative",
            )
            self.check_reject(
                "fr91_fn_const_param_fail",
                """module main;

fn check_fn<const LIMIT: u32>(): u32 {
    static_assert(LIMIT <= 4, "limit exceeded");
    return LIMIT;
}

fn main() {
    assert(check_fn<8>() == 8);
}
""",
                "E0835",
                "limit exceeded",
            )

    return [("KilnBatch2P3SyntaxConstTests", KilnBatch2P3SyntaxConstTests)]


def _section_stdlib_regressions_a() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 2 P4 stdlib items 26-30.

Covers:
- Item 26 (FR-80): `std::compress::zstd::Decoder` and `Encoder` implement `Transfer`.
- Item 27 (FR-40): `f64 as f32` rounds below `0x1.ffffffp127` without trapping `P0004`,
  traps at/above `0x1.ffffffp127`, and `f64.to_f32_ieee()` returns `+-inf` without trapping.
- Item 28 (FR-76): `std::hint::spin_loop()` and `std::thread::Builder.priority(.below_normal)`.
- Item 29 (FR-29): `std::memory::allocation_count`, `deallocation_count`,
  `thread_allocation_count`, and `thread_deallocation_count`.
- Item 30 (FR-120): `std::build::IS_RELEASE` / `std::build::IS_DEBUG` across debug and `--release`.
"""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    AGNI: Path = get_compiler()
    class KilnBatch2Stdlib(unittest.TestCase):
        def setUp(self):
            temp = tempfile.TemporaryDirectory(prefix="agni-kiln-b2-")
            self.addCleanup(temp.cleanup)
            self.root = Path(temp.name).resolve()

        def _env(self):
            return dict(
                os.environ,
                NO_COLOR="1",
                AGNI_DAEMON="off",
                AGNI_JOBS="1",
                AGNI_BUILD_JOBS="1",
                AGNI_FRONTEND_THREADS="1",
            )

        def _compile(self, source: str, name: str, *flags: str) -> tuple[subprocess.CompletedProcess[str], Path]:
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            proc = subprocess.run(
                [str(AGNI), "build", str(src), "-o", str(exe), *flags],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=120,
            )
            return proc, exe

        def _run(self, source: str, name: str, *flags: str, expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
            build_proc, exe = self._compile(source, name, *flags)
            self.assertEqual(build_proc.returncode, 0, f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}")
            run_proc = subprocess.run(
                [str(exe)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=60,
            )
            self.assertEqual(run_proc.returncode, expect_exit, f"run output:\n{run_proc.stdout}\n{run_proc.stderr}")
            return run_proc

        def test_item26_fr80_zstd_decoder_encoder_transfer(self):
            src = """module main;
import std::compress::zstd::Decoder;
import std::compress::zstd::Encoder;

fn needs_transfer<T: Owned + Transfer>(_value: &T) {}

fn main(): i32 {
    match Decoder::new({ max_output: 1024, window_log_max: 20 }) {
        ok(decoder) => {
            needs_transfer(&decoder);
        },
        err(_) => {
            return 1;
        },
    }
    match Encoder::new(3) {
        ok(encoder) => {
            needs_transfer(&encoder);
        },
        err(_) => {
            return 2;
        },
    }
    return 0;
}
"""
            self._run(src, "fr80_zstd_transfer")

        def test_item27_fr40_f64_to_f32_rounding_and_ieee(self):
            src = """module main;
import std::hint;
import std::math;

fn narrow(bits: u64): f32 {
    return hint::black_box(f64::from_bits(bits)) as f32;
}

fn narrow_ieee(bits: u64): f32 {
    return hint::black_box(f64::from_bits(bits)).to_f32_ieee();
}

fn main(): i32 {
    assert(narrow(0x7FF0_0000_0000_0000).to_bits() == 0x7F80_0000, "pos inf converts");
    assert(narrow(0xFFF0_0000_0000_0000).to_bits() == 0xFF80_0000, "neg inf converts");
    assert(narrow(0x7FF8_0000_0000_0000).is_nan(), "NaN converts");
    // One step above FLT_MAX: IEEE round-to-nearest-even yields FLT_MAX (0x7F7F_FFFF).
    assert(narrow(0x47EF_FFFF_E000_0001).to_bits() == 0x7F7F_FFFF, "rounds to FLT_MAX");
    // Largest f64 strictly below the tie midpoint 0x47EF_FFFF_F000_0000.
    assert(narrow(0x47EF_FFFF_EFFF_FFFF).to_bits() == 0x7F7F_FFFF, "just below tie rounds to FLT_MAX");
    assert(narrow(0xC7EF_FFFF_EFFF_FFFF).to_bits() == 0xFF7F_FFFF, "neg just below tie rounds to -FLT_MAX");

    // Non-trapping IEEE narrowing at and beyond the tie midpoint.
    assert(narrow_ieee(0x47EF_FFFF_E000_0001).to_bits() == 0x7F7F_FFFF, "ieee rounds to FLT_MAX");
    assert(narrow_ieee(0x47EF_FFFF_F000_0000).to_bits() == 0x7F80_0000, "ieee tie overflows to +inf");
    assert(narrow_ieee(0xC7EF_FFFF_F000_0000).to_bits() == 0xFF80_0000, "ieee neg tie overflows to -inf");
    assert(narrow_ieee(0x7FF0_0000_0000_0000).to_bits() == 0x7F80_0000, "ieee +inf");
    assert(narrow_ieee(0xFFF0_0000_0000_0000).to_bits() == 0xFF80_0000, "ieee -inf");
    assert(narrow_ieee(0x7FF8_0000_0000_0000).is_nan(), "ieee NaN");
    assert(narrow_ieee(0x8000_0000_0000_0000).to_bits() == 0x8000_0000, "ieee -0.0");
    return 0;
}
"""
            self._run(src, "fr40_ok")

            trap_src = """module main;
import std::hint;
import std::math;

fn main(): i32 {
    let x = hint::black_box(f64::from_bits(0x47EF_FFFF_F000_0000)) as f32;
    return if (x > 0.0) { 0 } else { 1 };
}
"""
            build_proc, exe = self._compile(trap_src, "fr40_trap")
            self.assertEqual(build_proc.returncode, 0, f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}")
            trap_run = subprocess.run(
                [str(exe)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=60,
            )
            self.assertNotEqual(trap_run.returncode, 0, "expected P0004 trap at 0x47EF_FFFF_F000_0000")
            self.assertIn("P0004", trap_run.stderr)

        def test_item28_fr76_thread_priority_and_spin_loop(self):
            src = """module main;
import std::hint;
import std::thread;

fn main(): i32 {
    hint::spin_loop();
    match thread::Builder::new().name("mesh").priority(.below_normal).start_void(
        fn() {
            hint::spin_loop();
        }
    ) {
        ok(worker) => {
            (move worker).join();
        },
        err(_) => {
            return 1;
        },
    }
    return 0;
}
"""
            self._run(src, "fr76_priority_spin")

        def test_item29_fr29_allocation_counts(self):
            src = """module main;
import std::collection::array_list::ArrayList;
import std::memory::allocation_count;
import std::memory::deallocation_count;
import std::memory::thread_allocation_count;
import std::memory::thread_deallocation_count;

fn main(): i32 {
    let g_alloc_before = allocation_count();
    let g_dealloc_before = deallocation_count();
    let t_alloc_before = thread_allocation_count();
    let t_dealloc_before = thread_deallocation_count();
    {
        var list = ArrayList<u32>::new();
        list.push(1);
        if (allocation_count() - g_alloc_before != 1) {
            return 1;
        }
        if (thread_allocation_count() - t_alloc_before != 1) {
            return 2;
        }
    }
    if (deallocation_count() - g_dealloc_before != 1) {
        return 3;
    }
    if (thread_deallocation_count() - t_dealloc_before != 1) {
        return 4;
    }
    return 0;
}
"""
            self._run(src, "fr29_alloc_count")

        def test_item30_fr120_build_profile_constants(self):
            src = """module main;
import std::build;

fn main(): i32 {
    assert(build::IS_RELEASE != build::IS_DEBUG, "release and debug must be opposite");
    return if (build::IS_RELEASE) { 10 } else { 20 };
}
"""
            self._run(src, "fr120_dev", expect_exit=20)
            self._run(src, "fr120_release", "--release", expect_exit=10)

    return [("KilnBatch2Stdlib", KilnBatch2Stdlib)]


def _section_codegen_simd_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 3 items 1 (FR-210), 21 (FR-211), 22 (FR-165), and 23 (FR-166)."""

    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest


    def extract_llvm_define(ir_text: str, name_fragment: str) -> str:
        pattern = re.compile(rf"^define [^\n]*@{re.escape(name_fragment)}\(", re.M)
        match = pattern.search(ir_text)
        if not match:
            pattern = re.compile(rf"^define [^\n]*@[^\s(]*{re.escape(name_fragment)}[^\s(]*\(", re.M)
            match = pattern.search(ir_text)
        assert match, f"missing LLVM define matching {name_fragment!r}"
        rest = ir_text[match.start():]
        end = rest.find("\n}\n")
        if end == -1:
            end = rest.find("\n}")
        assert end != -1, f"unterminated LLVM define for {name_fragment!r}"
        return rest[:end + 2]


    class KilnBatch3CodegenSimdTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-b3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args, cwd=None, env_extra=None):
            env = dict(self.env, **(env_extra or {}))
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_err(self, source: str, code: str):
            path = self.root / "bad.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache-err"))
            self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
            self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

        def build_and_run(self, source: str, release: bool = False, emit_llvm: bool = False, extra_args=()):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            cache_dir = self.root / ("cache-rel" if release else "cache-dev")
            src.write_text(source, encoding="utf-8")
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), *extra_args]
            if release:
                args.append("--release")
            if emit_llvm:
                args.extend(["--backend=llvm", "--emit-llvm"])
            res = self.invoke(*args)
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))
            ir_text = ""
            if emit_llvm:
                ll_files = sorted(cache_dir.rglob("*.ll"))
                self.assertTrue(ll_files, f"no .ll files emitted under {cache_dir}")
                ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)
            return res, run, ir_text

        def test_fr210_cross_module_const_for_non_generic(self):
            proj = self.root / "const_for_pkg"
            (proj / "src").mkdir(parents=True)
            (proj / "agni.toml").write_text('[package]\nname = "const_for_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
            (proj / "src" / "helper.agni").write_text(
                """module helper;

import std::meta;

pub struct Row {
    pub a: i32;
    pub b: f32;
    pub c: bool;
}

pub fn count_row_fields(): i32 {
    var count: i32 = 0;
    const for (f in meta::fields<Row>()) {
        if (f.index() >= 0) {
            count += 1;
        }
    }
    return count;
}

pub(pkg) fn count_row_fields_pkg(): i32 {
    var count: i32 = 0;
    const for (f in meta::fields<Row>()) {
        if (f.index() >= 0) {
            count += 10;
        }
    }
    return count;
}
""",
                encoding="utf-8",
            )
            (proj / "src" / "main.agni").write_text(
                """module main;

import helper;

fn main() {
    assert(helper::count_row_fields() == 3);
    assert(helper::count_row_fields_pkg() == 30);
}
""",
                encoding="utf-8",
            )
            for release in (False, True):
                exe = self.root / f"const_for_{'rel' if release else 'dev'}{'.exe' if os.name == 'nt' else ''}"
                cache_dir = self.root / f"cache_cf_{'rel' if release else 'dev'}"
                args = ["build", str(proj / "src" / "main.agni"), "-o", str(exe), "--cache-root", str(cache_dir)]
                if release:
                    args.append("--release")
                res = self.invoke(*args, cwd=proj)
                self.assertEqual(res.returncode, 0, (release, res.stdout, res.stderr))
                run = subprocess.run([str(exe)], cwd=proj, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 0, (release, run.stdout, run.stderr))

        def test_fr211_lld_ignore_imported_dllmain(self):
            if os.name != "nt":
                self.skipTest("Windows lld-link xinput check only applies on Windows")
            source = """module main;

extern C fn XInputGetState(dwUserIndex: u32, pState: usize): u32;

fn main() {
    if (false) {
        unsafe {
            discard XInputGetState(0, 0);
        }
    }
    assert(true);
}
"""
            res, _, _ = self.build_and_run(source, release=False, extra_args=["--link-lib=xinput"])
            combined = res.stdout + res.stderr
            self.assertNotIn("skipping imported DllMain", combined, combined)

        def test_fr165_simd_min_max_fast(self):
            source = """module main;

@codegen::noinline
fn min_f32x4(a: f32x4, b: f32x4): f32x4 => a.min_fast(b);

@codegen::noinline
fn max_f32x4(a: f32x4, b: f32x4): f32x4 => a.max_fast(b);

@codegen::noinline
fn min_f64x2(a: f64x2, b: f64x2): f64x2 => a.min_fast(b);

@codegen::noinline
fn max_f64x2(a: f64x2, b: f64x2): f64x2 => a.max_fast(b);

@codegen::noinline
fn min_f32x8(a: f32x8, b: f32x8): f32x8 => a.min_fast(b);

@codegen::noinline
fn max_f32x8(a: f32x8, b: f32x8): f32x8 => a.max_fast(b);

fn main() {
    let a4: f32x4 = [1.0, 5.0, -3.0, 4.0];
    let b4: f32x4 = [2.0, 3.0, -1.0, 4.0];
    let lo4 = min_f32x4(a4, b4).to_array();
    let hi4 = max_f32x4(a4, b4).to_array();
    assert(lo4[0] == 1.0 && lo4[1] == 3.0 && lo4[2] == -3.0 && lo4[3] == 4.0);
    assert(hi4[0] == 2.0 && hi4[1] == 5.0 && hi4[2] == -1.0 && hi4[3] == 4.0);

    let a2: f64x2 = [10.5, -2.25];
    let b2: f64x2 = [7.5, 1.25];
    let lo2 = min_f64x2(a2, b2).to_array();
    let hi2 = max_f64x2(a2, b2).to_array();
    assert(lo2[0] == 7.5 && lo2[1] == -2.25);
    assert(hi2[0] == 10.5 && hi2[1] == 1.25);

    let a8: f32x8 = [0.0, 9.0, -5.0, 2.0, 8.0, -1.0, 3.0, 6.0];
    let b8: f32x8 = [1.0, 4.0, -2.0, 7.0, 5.0, -4.0, 3.0, 10.0];
    let lo8 = min_f32x8(a8, b8).to_array();
    let hi8 = max_f32x8(a8, b8).to_array();
    assert(lo8[0] == 0.0 && lo8[1] == 4.0 && lo8[2] == -5.0 && lo8[3] == 2.0);
    assert(lo8[4] == 5.0 && lo8[5] == -4.0 && lo8[6] == 3.0 && lo8[7] == 6.0);
    assert(hi8[0] == 1.0 && hi8[1] == 9.0 && hi8[2] == -2.0 && hi8[3] == 7.0);
    assert(hi8[4] == 8.0 && hi8[5] == -1.0 && hi8[6] == 3.0 && hi8[7] == 10.0);
}
"""
            _, _, ir_text = self.build_and_run(source, release=False, emit_llvm=True)
            for name, pred in (
                ("min_f32x4", "olt"),
                ("max_f32x4", "ogt"),
                ("min_f64x2", "olt"),
                ("max_f64x2", "ogt"),
                ("min_f32x8", "olt"),
                ("max_f32x8", "ogt"),
            ):
                body = extract_llvm_define(ir_text, name)
                self.assertRegex(body, rf"\bfcmp\s+{pred}\b", body)
                self.assertIn("select ", body, body)
                self.assertNotIn("minimumnum", body, body)
                self.assertNotIn("maximumnum", body, body)

            self.build_and_run(source, release=True)
            self.check_err(
                "module main;\nfn main() { let a: i32x4 = [1, 2, 3, 4]; let r = a.min_fast(a); }\n",
                "E0102",
            )
            self.check_err(
                "module main;\nfn main() { let a: i32x4 = [1, 2, 3, 4]; let r = a.max_fast(a); }\n",
                "E0102",
            )

        def test_fr166_simd_to_bitmask(self):
            source = """module main;

fn main() {
    let f4: f32x4 = [1.0, 2.0, 3.0, 4.0];
    let b4: u64 = f4.lanes_gt(f32x4::splat(2.5)).to_bitmask();
    assert(b4 == 12);

    let m4: i32x4 = [-1, 0, 5, -42];
    let mb4: u64 = m4.to_bitmask();
    assert(mb4 == 9);

    let m8: i32x8 = [-1, 2, 0, -3, -4, 7, -8, 1];
    let mb8: u64 = m8.to_bitmask();
    assert(mb8 == 0b01011001);

    let m16: i8x16 = [
        -1, 0, 1, -2,
        127, -128, 0, -1,
        -1, -1, 0, 0,
        5, -5, 0, -1
    ];
    let mb16: u64 = m16.to_bitmask();
    assert(mb16 == 0b1010001110101001);
}
"""
            self.build_and_run(source, release=False)
            self.build_and_run(source, release=True)
            self.check_err(
                "module main;\nfn main() { let a: f32x4 = [1.0, 2.0, 3.0, 4.0]; let r = a.to_bitmask(); }\n",
                "E0102",
            )

    return [("KilnBatch3CodegenSimdTests", KilnBatch3CodegenSimdTests)]


def _section_sema_syntax_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 3 sema/syntax items (6, 7, 12, 13, 14, 15, 18, 19)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build", "build-release", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch3SemaSyntaxTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch3-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            )

        def _write_files(self, files: dict[str, str]) -> Path:
            root = self.tmp / "proj"
            root.mkdir(parents=True, exist_ok=True)
            entry = None
            for rel, content in files.items():
                path = root / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
                if rel == "main.agni":
                    entry = path
            assert entry is not None
            return entry

        def _run_check(self, src: Path) -> dict:
            proc = subprocess.run(
                [str(COMPILER), "check", str(src), "--format", "json"],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            return {
                "returncode": proc.returncode,
                "stdout": proc.stdout,
                "stderr": proc.stderr,
                "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
            }

        def _build_and_run(self, src: Path) -> subprocess.CompletedProcess:
            exe = self.tmp / f"out{EXE}"
            build = subprocess.run(
                [str(COMPILER), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(build.returncode, 0, msg=build.stdout + build.stderr)
            return subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)

        def _assert_diag(self, result: dict, code: str, substring: str | None = None) -> None:
            self.assertNotEqual(result["returncode"], 0, msg=result["stdout"] + result["stderr"])
            diags = result["data"].get("diagnostics", [])
            matching = [d for d in diags if d.get("code") == code]
            self.assertTrue(matching, msg=f"expected {code} in {diags}")
            if substring is not None:
                self.assertTrue(
                    any(substring in d.get("message", "") for d in matching),
                    msg=f"expected {substring!r} in {matching}",
                )

        def test_item6_for_in_constant_array(self) -> None:
            src = self._write_files(
                {
                    "vals.agni": "module vals;\npub const NUMS: u32[3] = [10, 20, 12];\n",
                    "main.agni": """module main;
import vals;
import vals::NUMS;
import std::string;
import std::string::StringView;

const LOCAL: u32[3] = [1, 2, 3];
const NAMES: StringView[2] = ["alpha", "beta"];

fn main(): i32 {
    var sum: u32 = 0;
    for (x in LOCAL) {
        sum += *x;
    }
    for (x in vals::NUMS) {
        sum += *x;
    }
    for (x in NUMS) {
        sum += *x;
    }
    var bytes: usize = 0;
    for (name in NAMES) {
        bytes += name.byte_len();
    }
    if (sum != 90 || bytes != 9) {
        return 1;
    }
    return 0;
}
""",
                }
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_item7_struct_bound_parent_interface(self) -> None:
            src = self._write_files(
                {
                    "main.agni": """module main;

interface Carry {
    fn size(): usize;
}

interface Dial: Carry {
    fn dial(): usize;
}

struct Server<T: Carry> {
    road: T;
}

struct Host<A: Dial> {
    server: Server<A>;
}

struct Line: Dial {}

fn Line.size(): usize {
    return 1;
}

fn Line.dial(): usize {
    return 2;
}

fn main(): i32 {
    let host = Host<Line> { server: Server<Line> { road: Line {} } };
    if (host.server.road.dial() != 2 || host.server.road.size() != 1) {
        return 1;
    }
    return 0;
}
"""
                }
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_item12_field_default_const_fn(self) -> None:
            src = self._write_files(
                {
                    "main.agni": """module main;

import std::time as t;
import std::time::Duration;

struct Vec3 {
    pub x: i32;
    pub y: i32;
    pub z: i32;
}

pub const fn Vec3::zero(): Vec3 {
    return Vec3 { x: 0, y: 0, z: 0 };
}

type LocalVec3 = Vec3;

struct Options {
    pub wait: Duration = Duration::from_millis(20);
    pub aliased_wait: t::Duration = t::Duration::from_millis(20);
    pub secs: Duration = Duration::from_secs(2);
    pub micros: Duration = Duration::from_micros(500);
    pub nanos: Duration = Duration::from_nanos(75);
    pub origin: Vec3 = Vec3::zero();
    pub local_alias_origin: LocalVec3 = LocalVec3::zero();
}

fn main(): i32 {
    let options = Options {};
    if (options.wait != Duration::from_millis(20)) { return 1; }
    if (options.aliased_wait != Duration::from_millis(20)) { return 6; }
    if (options.secs != Duration::from_secs(2)) { return 2; }
    if (options.micros != Duration::from_micros(500)) { return 3; }
    if (options.nanos != Duration::from_nanos(75)) { return 4; }
    if (options.origin.x != 0 || options.origin.y != 0 || options.origin.z != 0) { return 5; }
    if (options.local_alias_origin.x != 0) { return 7; }
    return 0;
}
"""
                }
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_item13_named_constant_match_patterns(self) -> None:
            src = self._write_files(
                {
                    "codes.agni": """module codes;
pub const EXT_ONE: i32 = 10;
pub const EXT_TWO: i32 = 20;
pub const EXT_LO: i32 = 30;
pub const EXT_HI: i32 = 40;
""",
                    "main.agni": """module main;
import codes;
import codes as c;
import codes::EXT_ONE;

const ZERO: i32 = 0;
const ONE: i32 = 1;
const TWO: i32 = 2;
const LO: i32 = 3;
const HI: i32 = 5;
const YES: bool = true;

enum Color {
    red,
    blue,
}

fn classify(x: i32): i32 {
    return match x {
        ZERO => 100,
        ONE | TWO => 101,
        LO..=HI => 102,
        codes::EXT_ONE => 103,
        codes::EXT_TWO | 21 => 104,
        codes::EXT_LO..codes::EXT_HI => 105,
        _ => 199,
    };
}

fn classify_aliased(x: i32): i32 {
    return match x {
        c::EXT_ONE => 10,
        c::EXT_TWO | 21 => 20,
        c::EXT_LO..c::EXT_HI => 30,
        _ => 40,
    };
}

fn tuple_check(pair: (i32, i32)): i32 {
    return match pair {
        (ONE, rest) => rest + 10,
        (EXT_ONE, rest) => rest + 20,
        (c::EXT_TWO, rest) => rest + 30,
        (other, rest) => other + rest,
    };
}

fn bool_check(b: bool): i32 {
    return match b {
        YES => 1,
        false => 0,
    };
}

fn bool_alt_check(b: bool): i32 {
    return match b {
        YES | false => 1,
    };
}

fn enum_check(c: Color): i32 {
    return match c {
        Color::red => 1,
        Color::blue => 2,
    };
}

fn main(): i32 {
    if (classify(0) != 100) { return 1; }
    if (classify(2) != 101) { return 2; }
    if (classify(4) != 102) { return 3; }
    if (classify(10) != 103) { return 4; }
    if (classify(20) != 104 || classify(21) != 104) { return 5; }
    if (classify(35) != 105 || classify(40) != 199) { return 6; }
    if (classify_aliased(10) != 10 || classify_aliased(21) != 20 || classify_aliased(35) != 30) { return 12; }
    if (tuple_check((1, 5)) != 15) { return 7; }
    if (tuple_check((10, 5)) != 25) { return 8; }
    if (tuple_check((20, 5)) != 35) { return 13; }
    if (tuple_check((7, 3)) != 10) { return 9; }
    if (bool_check(true) != 1 || bool_check(false) != 0) { return 10; }
    if (bool_alt_check(true) != 1 || bool_alt_check(false) != 1) { return 14; }
    if (enum_check(Color::red) != 1 || enum_check(Color::blue) != 2) { return 11; }
    return 0;
}
""",
                }
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_item13_non_const_local_rejected(self) -> None:
            src = self._write_files(
                {
                    "main.agni": """module main;
fn main() {
    let local: i32 = 1;
    let x: i32 = 1;
    let _y = match x {
        local => 1,
        _ => 2,
    };
}
"""
                }
            )
            self._assert_diag(self._run_check(src), "E0102", "constant")

        def test_item14_const_string_view_array_cross_module(self) -> None:
            src = self._write_files(
                {
                    "labels.agni": """module labels;
import std::string::StringView;
pub const NAMES: StringView[2] = ["one", "three"];
""",
                    "main.agni": """module main;
import labels;
import std::string;
import std::string::StringView;

const GREETING: StringView = "hi";
const ALL: StringView[2] = [GREETING, "world"];

fn main(): i32 {
    if (labels::NAMES[0].byte_len() != 3 || labels::NAMES[1].byte_len() != 5) { return 1; }
    if (ALL[0].byte_len() != 2 || ALL[1].byte_len() != 5) { return 2; }
    return 0;
}
""",
                }
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_item14_rejects_ref_struct_borrow_const(self) -> None:
            src = self._write_files(
                {
                    "main.agni": """module main;
ref struct Holder {
    r: &i32;
}
const X: i32 = 1;
const BAD: Holder[1] = [Holder { r: &X }];
fn main() {}
"""
                }
            )
            self._assert_diag(self._run_check(src), "E0207")

        def test_item15_optional_compare_diagnostic(self) -> None:
            for expr in ("a == b", "b == a", "a != b"):
                with self.subTest(expr=expr):
                    src = self._write_files(
                        {
                            "main.agni": f"""module main;
    fn main() {{
        let a: u32? = 1;
        let b: u32 = 1;
        let _c = {expr};
    }}
    """
                        }
                    )
                    self._assert_diag(self._run_check(src), "E0102", "cannot compare optional")

        def test_item18_reserved_word_identifier_diagnostic(self) -> None:
            src = self._write_files(
                {
                    "main.agni": """module main;
fn main() {
    let type = 1;
}
"""
                }
            )
            self._assert_diag(self._run_check(src), "E0003", "expected identifier, found reserved keyword 'type'")

        def test_item19_primitive_type_import_hint(self) -> None:
            src_missing = self._write_files(
                {
                    "main.agni": """module main;
fn main() {
    let nan = f32::from_bits(0x7FC0_0000);
    assert(nan != nan);
}
"""
                }
            )
            self._assert_diag(self._run_check(src_missing), "E0110", "import std::math;")

            src_present = self._write_files(
                {
                    "main.agni": """module main;
import std::math;
fn main() {
    let nan = f32::from_bits(0x7FC0_0000);
    assert(nan != nan);
}
"""
                }
            )
            run = self._build_and_run(src_present)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

            for typ, hint in (
                ("Option", "import std::option;"),
                ("Result", "import std::result;"),
                ("StringView", "import std::string;"),
                ("Slice", "import std::slice;"),
            ):
                with self.subTest(typ=typ):
                    src = self._write_files(
                        {
                            "main.agni": f"""module main;
    fn main() {{
        let _x = {typ}::unknown_fn();
    }}
    """
                        }
                    )
                    self._assert_diag(self._run_check(src), "E0110", hint)

    return [("KilnBatch3SemaSyntaxTests", KilnBatch3SemaSyntaxTests)]


def _section_stdlib_regressions_b() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 3 stdlib items 4 and 24.

Covers:
- Item 4 (FR-240): `std::fs::File` OS-released advisory locks (`lock`, `lock_shared`, `try_lock`,
  `try_lock_shared`, `unlock`) and `OpenOptions.lock_exclusive` (fails `ErrorKind::busy`).
- Item 24 (FR-185): `std::cell::RefCell<T>`, `Ref<T>`, and `RefMut<T>` runtime-checked lending cell
  with `Deref`/`DerefMut`, RAII drop release, `Shared<RefCell<T>>`, `with`/`with_mut`/`replace`/
  `swap`/`into_inner`/`get_mut`, and panic on borrow conflict.
"""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    AGNI: Path = get_compiler()
    class KilnBatch3Stdlib(unittest.TestCase):
        def setUp(self):
            temp = tempfile.TemporaryDirectory(prefix="agni-kiln-b3-")
            self.addCleanup(temp.cleanup)
            self.root = Path(temp.name).resolve()

        def _env(self):
            return dict(
                os.environ,
                NO_COLOR="1",
                AGNI_DAEMON="off",
                AGNI_JOBS="1",
                AGNI_BUILD_JOBS="1",
                AGNI_FRONTEND_THREADS="1",
            )

        def _compile(
            self, source: str, name: str, *flags: str
        ) -> tuple[subprocess.CompletedProcess[str], Path]:
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            proc = subprocess.run(
                [str(AGNI), "build", str(src), "-o", str(exe), *flags],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=120,
            )
            return proc, exe

        def _run(
            self, source: str, name: str, *flags: str, expect_exit: int = 0
        ) -> subprocess.CompletedProcess[str]:
            build_proc, exe = self._compile(source, name, *flags)
            self.assertEqual(
                build_proc.returncode,
                0,
                f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}",
            )
            run_proc = subprocess.run(
                [str(exe)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=60,
            )
            self.assertEqual(
                run_proc.returncode,
                expect_exit,
                f"run output:\n{run_proc.stdout}\n{run_proc.stderr}",
            )
            return run_proc

        def test_item4_fr240_file_locks_and_lock_exclusive(self):
            src = """module main;
import std::fs::{File, OpenOptions};
import std::io::error::{ErrorKind, IoError};

fn run_checks(): i32 fails IoError {
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;

    let f1 = try File::open_with("world.lock", &opts);
    let f2 = try File::open_with("world.lock", &opts);
    let f3 = try File::open_with("world.lock", &opts);

    // Exclusive lock blocks second handle's try_lock / try_lock_shared and OpenOptions.lock_exclusive.
    try f1.lock();
    if (try f2.try_lock()) {
        return ok(1);
    }
    if (try f2.try_lock_shared()) {
        return ok(2);
    }
    var excl = OpenOptions::new();
    excl.read = true;
    excl.write = true;
    excl.create = true;
    excl.lock_exclusive = true;
    match File::open_with("world.lock", &excl) {
        ok(_f) => {
            return ok(3);
        },
        err(e) => {
            match e.kind {
                .busy => {},
                _ => {
                    return ok(4);
                },
            }
        },
    }

    // Unlock lets second handle acquire exclusive lock.
    try f1.unlock();
    if (!(try f2.try_lock())) {
        return ok(5);
    }
    if (try f1.try_lock()) {
        return ok(6);
    }
    try f2.unlock();

    // Shared locks coexist, while exclusive try_lock fails.
    try f1.lock_shared();
    if (!(try f2.try_lock_shared())) {
        return ok(7);
    }
    if (try f3.try_lock()) {
        return ok(8);
    }
    try f1.unlock();
    if (try f3.try_lock()) {
        return ok(9);
    }
    try f2.unlock();
    if (!(try f3.try_lock())) {
        return ok(10);
    }
    try f3.unlock();

    // OpenOptions.lock_exclusive acquires lock when free and drops release it.
    {
        let _held = try File::open_with("world.lock", &excl);
        if (try f1.try_lock()) {
            return ok(11);
        }
    }
    if (!(try f1.try_lock())) {
        return ok(12);
    }
    try f1.unlock();
    return ok(0);
}

fn main(): i32 {
    return match run_checks() {
        ok(code) => code,
        err(_e) => 99,
    };
}
"""
            self._run(src, "fr240_file_locks")

        def test_item4_fr240_os_releases_lock_on_child_crash(self):
            holder_src = """module main;
import std::fs::{File, OpenOptions};
import std::io;
import std::io::error::IoError;

fn hold(): i32 fails IoError {
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;
    opts.lock_exclusive = true;
    let _f = try File::open_with("crash.lock", &opts);
    discard io::println("LOCKED");
    discard io::stdout().flush();
    var buf: u8[8] = [0; 8];
    let _n = try io::stdin().read(&mut buf);
    return ok(0);
}

fn main(): i32 {
    return match hold() {
        ok(code) => code,
        err(_e) => 1,
    };
}
"""
            probe_src = """module main;
import std::fs::{File, OpenOptions};
import std::io::error::IoError;

fn probe(): i32 fails IoError {
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;
    let f = try File::open_with("crash.lock", &opts);
    if (try f.try_lock()) {
        try f.unlock();
        return ok(0);
    }
    return ok(10);
}

fn main(): i32 {
    return match probe() {
        ok(code) => code,
        err(_e) => 20,
    };
}
"""
            holder_build, holder_exe = self._compile(holder_src, "fr240_holder")
            self.assertEqual(
                holder_build.returncode,
                0,
                f"holder build failed:\n{holder_build.stdout}\n{holder_build.stderr}",
            )
            probe_build, probe_exe = self._compile(probe_src, "fr240_probe")
            self.assertEqual(
                probe_build.returncode,
                0,
                f"probe build failed:\n{probe_build.stdout}\n{probe_build.stderr}",
            )

            child = subprocess.Popen(
                [str(holder_exe)],
                cwd=self.root,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=self._env(),
            )
            try:
                assert child.stdout is not None
                line = child.stdout.readline().strip()
                self.assertEqual(line, "LOCKED")

                # While child holds the lock, probe must see contention (exit 10).
                while_held = subprocess.run(
                    [str(probe_exe)],
                    cwd=self.root,
                    text=True,
                    capture_output=True,
                    env=self._env(),
                    stdin=subprocess.DEVNULL,
                    timeout=30,
                )
                self.assertEqual(while_held.returncode, 10)
            finally:
                child.kill()
                child.wait(timeout=15)
                if child.stdin is not None:
                    child.stdin.close()
                if child.stdout is not None:
                    child.stdout.close()
                if child.stderr is not None:
                    child.stderr.close()

            # After abrupt child termination, OS must have released the lock (exit 0).
            after_kill = subprocess.run(
                [str(probe_exe)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=30,
            )
            self.assertEqual(after_kill.returncode, 0)

        def test_item24_fr185_refcell_semantics(self):
            src = """module main;
import std::cell::RefCell;
import std::collection::ArrayList;
import std::shared::Shared;

fn main(): i32 {
    // Shared<RefCell<ArrayList<u32>>> (FR-185 pattern).
    let state = Shared::new(RefCell::new(ArrayList<u32>::new()));
    let other = state.clone();
    {
        var w1 = state.get().borrow_mut();
        w1.push(1);
    }
    {
        var w2 = other.get().borrow_mut();
        w2.push(2);
    }
    other.get().with_mut(fn(list: &mut ArrayList<u32>) {
        list.push(3);
    });
    assert(state.get().with(fn(list: &ArrayList<u32>): usize {
        return list.len();
    }) == 3, "len after pushes");

    // Multiple shared borrows coexist; borrow_mut_if_free returns null until all drop.
    {
        let r1 = state.get().borrow();
        let r2 = other.get().borrow();
        assert(r1.len() == 3, "deref r1");
        assert(r2.deref()[0] == 1 && r2.get()[1] == 2 && r1.deref()[2] == 3, "shared reads");
        assert(state.get().borrow_mut_if_free() == null, "borrow_mut_if_free blocked by shared borrows");
    }

    // Exclusive borrow blocks both borrow_if_free and borrow_mut_if_free until dropped.
    {
        var w = state.get().borrow_mut();
        w.push(4);
        w.deref_mut()[0] = 10;
        assert(other.get().borrow_if_free() == null, "borrow_if_free blocked by RefMut");
        assert(other.get().borrow_mut_if_free() == null, "borrow_mut_if_free blocked by RefMut");
        assert(w.get().len() == 4, "RefMut get");
        assert(w.get_mut()[0] == 10, "RefMut get_mut");
    }
    assert(state.get().borrow_if_free() != null, "shared borrow succeeds after RefMut drop");

    // replace, swap (including self-swap no-op), get_mut, and into_inner on linear T.
    var list_cell = RefCell::new(ArrayList<u32>::new());
    list_cell.get_mut().push(7);
    var replacement = ArrayList<u32>::new();
    replacement.push(9);
    replacement.push(8);
    let old = list_cell.replace(move replacement);
    assert(old.len() == 1 && old[0] == 7, "replace returns old");
    {
        let r = list_cell.borrow();
        assert(r.len() == 2, "replace stores new");
    }

    let c1 = RefCell::new(100);
    let c2 = RefCell::new(200);
    c1.swap(&c1);
    assert(c1.with(fn(v: &i32): bool { return *v == 100; }), "self-swap no-op");
    c1.swap(&c2);
    assert(c1.with(fn(v: &i32): bool { return *v == 200; }), "swap exchanges c1");
    assert(c2.with(fn(v: &i32): bool { return *v == 100; }), "swap exchanges c2");
    assert((move c1).into_inner() == 200, "copy into_inner");

    let unwrapped = (move list_cell).into_inner();
    assert(unwrapped.len() == 2 && unwrapped[0] == 9 && unwrapped[1] == 8, "linear into_inner");
    return 0;
}
"""
            self._run(src, "fr185_refcell_ok")

        def test_item24_fr185_refcell_panics_on_conflict(self):
            double_mut = """module main;
import std::cell::RefCell;

fn main(): i32 {
    let cell = RefCell::new(1);
    let _a = cell.borrow_mut();
    let _b = cell.borrow_mut();
    return 0;
}
"""
            build_proc, exe = self._compile(double_mut, "fr185_double_mut")
            self.assertEqual(
                build_proc.returncode,
                0,
                f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}",
            )
            run_proc = subprocess.run(
                [str(exe)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=60,
            )
            self.assertNotEqual(run_proc.returncode, 0, "expected panic on double borrow_mut")
            self.assertIn("already borrowed", run_proc.stderr)

            borrow_during_mut = """module main;
import std::cell::RefCell;

fn main(): i32 {
    let cell = RefCell::new(1);
    let _a = cell.borrow_mut();
    let _b = cell.borrow();
    return 0;
}
"""
            build_proc2, exe2 = self._compile(borrow_during_mut, "fr185_borrow_during_mut")
            self.assertEqual(
                build_proc2.returncode,
                0,
                f"build failed:\n{build_proc2.stdout}\n{build_proc2.stderr}",
            )
            run_proc2 = subprocess.run(
                [str(exe2)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=60,
            )
            self.assertNotEqual(run_proc2.returncode, 0, "expected panic on borrow during borrow_mut")
            self.assertIn("already mutably borrowed", run_proc2.stderr)

    return [("KilnBatch3Stdlib", KilnBatch3Stdlib)]


def _section_lint_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 4 lint items (FR-297: W0925 comment suppression + explain)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    AGNI: Path = get_compiler()
    EXPECTED_SUPPRESSION_TOKENS = (
        "allow(W0925)",
        "allow(lossy_cast)",
        "nolint",
        "lint:ignore",
        "intentional",
        "deliberate",
        "by design",
        "on purpose",
        "expected",
        "truncat",
        "wrap",
        "lossy",
        "narrow",
        "sign",
        "clamp",
        "bounded",
        "bounds",
        "range",
        "below",
        "above",
        "at most",
        "at least",
        "never negative",
        "non-negative",
        "nonnegative",
        "positive",
        "maximum",
        "minimum",
        "<=",
        ">=",
        "< ",
        "fits",
        "checked",
        "verified",
        "invariant",
        "guaranteed",
        "exact",
        "known",
        "safe",
        "bit",
        "reinterp",
        "provenance",
        "ffi",
        "abi",
        "c_int",
        "c_size",
        "syscall",
        "win32",
        "posix",
    )


    class KilnBatch4Lint(unittest.TestCase):
        def setUp(self):
            temp = tempfile.TemporaryDirectory(prefix="agni-kiln-b4-lint-")
            self.addCleanup(temp.cleanup)
            self.root = Path(temp.name).resolve()

        def _env(self):
            return dict(
                os.environ,
                NO_COLOR="1",
                AGNI_DAEMON="off",
                AGNI_JOBS="1",
                AGNI_BUILD_JOBS="1",
            )

        def _check_lint(self, source_text: str, name: str, *extra: str):
            path = self.root / f"{name}.agni"
            path.write_text(source_text, encoding="utf-8")
            return subprocess.run(
                [str(AGNI), "check", str(path), "--lint", *extra],
                capture_output=True,
                text=True,
                timeout=60,
                env=self._env(),
            )

        def test_fr297_bound_comments_suppress_w0925(self):
            src = """module main;

fn casts(x: i32, big: u64): u64 {
    // Below 32.
    let a = big as u8;
    // At most 16
    let b = big as u8;
    // Never negative
    let c = x as u32;
    let d = big as u8; // non-negative and x<=255
    let e = x as u32; // at least 0
    let f = big as u8; // verified invariant
    let g = big as u8; // guaranteed < 32
    let h = big as u8; // above 0
    let i = big as u8; // allow(W0925)
    let j = big as u8; // allow(lossy_cast)
    return (a as u64) + (b as u64) + (c as u64) + (d as u64) + (e as u64)
        + (f as u64) + (g as u64) + (h as u64) + (i as u64) + (j as u64);
}

fn main(): i32 {
    discard casts(1, 2);
    return 0;
}
"""
            res = self._check_lint(src, "fr297_suppressed", "--format", "json")
            self.assertEqual(res.returncode, 0, res.stderr or res.stdout)
            data = json.loads(res.stdout)
            w0925 = [d for d in data["diagnostics"] if d["code"] == "W0925"]
            self.assertEqual(w0925, [], w0925)

        def test_fr297_unrelated_comments_still_emit_w0925(self):
            src = """module main;

fn casts(big: u64): i32 {
    // TODO
    let a = big as u8;
    // convert value
    let b = big as u8;
    // u64 -> u8
    let c = big as u8;
    // minor tweak
    let d = big as u8;
    return (a as i32) + (b as i32) + (c as i32) + (d as i32);
}

fn main(): i32 {
    return casts(2);
}
"""
            res = self._check_lint(src, "fr297_unrelated", "--format", "json")
            self.assertEqual(res.returncode, 0, res.stderr or res.stdout)
            data = json.loads(res.stdout)
            w0925 = [d for d in data["diagnostics"] if d["code"] == "W0925"]
            self.assertEqual(len(w0925), 4, w0925)
            for diag in w0925:
                msg = diag["message"]
                for token in EXPECTED_SUPPRESSION_TOKENS:
                    self.assertIn(token, msg, f"missing {token!r} in W0925 message: {msg!r}")

        def test_fr297_human_w0925_and_explain_list_suppression_words(self):
            src = """module main;

fn narrow(big: u64): u8 {
    return big as u8;
}

fn main(): i32 {
    return narrow(2) as i32;
}
"""
            lint_res = self._check_lint(src, "fr297_human")
            self.assertEqual(lint_res.returncode, 0, lint_res.stderr)
            self.assertIn("W0925", lint_res.stderr)
            for token in EXPECTED_SUPPRESSION_TOKENS:
                self.assertIn(token, lint_res.stderr, f"missing {token!r} in human W0925 output")

            for color_flag in ("never", "always"):
                exp = subprocess.run(
                    [str(AGNI), "explain", "W0925", f"--color={color_flag}"],
                    capture_output=True,
                    text=True,
                    timeout=60,
                    env=self._env(),
                )
                self.assertEqual(exp.returncode, 0, exp.stderr)
                for token in EXPECTED_SUPPRESSION_TOKENS:
                    self.assertIn(token, exp.stdout, f"missing {token!r} in `agni explain W0925 --color={color_flag}`")

    return [("KilnBatch4Lint", KilnBatch4Lint)]


def _section_llvm_fmt_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 4: FR-310 (LLVM AsmParser + spin_loop) and FR-309 (marked closures fmt)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class KilnBatch4LlvmFmtTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="kiln-b4-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)
            self.env.pop("AGNI_FMT_ENGINE", None)

        def invoke(self, *args, input_bytes=None, env_extra=None, cwd=None):
            env = dict(self.env, **(env_extra or {}))
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.root,
                env=env,
                input=input_bytes,
                capture_output=True,
                timeout=120,
            )

        def test_fr310_spin_loop_and_black_box_debug_release_run_test(self):
            main_src = """module main;
import std::hint;

fn main(): i32 {
    hint::spin_loop();
    let v = hint::black_box(42);
    assert(v == 42);
    return 0;
}

test "spin_loop_and_black_box" {
    hint::spin_loop();
    let x: i32 = hint::black_box(7);
    assert(x == 7);
}
"""
            src = self.root / "main.agni"
            src.write_text(main_src, encoding="utf-8")

            for release in (False, True):
                exe = self.root / (("rel" if release else "dev") + (".exe" if os.name == "nt" else ""))
                cache = self.root / ("cache-rel" if release else "cache-dev")
                args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
                if release:
                    args.append("--release")
                build = self.invoke(*args)
                self.assertEqual(
                    build.returncode,
                    0,
                    (release, build.stdout.decode(errors="replace"), build.stderr.decode(errors="replace")),
                )
                run_exe = subprocess.run([str(exe)], cwd=self.root, capture_output=True, timeout=30)
                self.assertEqual(
                    run_exe.returncode,
                    0,
                    (release, run_exe.stdout.decode(errors="replace"), run_exe.stderr.decode(errors="replace")),
                )

            run_cmd = self.invoke("run", str(src), "--cache-root", str(self.root / "cache-run"))
            self.assertEqual(
                run_cmd.returncode,
                0,
                (run_cmd.stdout.decode(errors="replace"), run_cmd.stderr.decode(errors="replace")),
            )

            pkg = self.root / "pkg"
            (pkg / "src").mkdir(parents=True)
            (pkg / "agni.toml").write_text(
                '[package]\nname = "spin_pkg"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                encoding="utf-8",
            )
            (pkg / "src" / "main.agni").write_text(main_src, encoding="utf-8")
            test_cmd = self.invoke("test", "--no-daemon", cwd=pkg)
            self.assertEqual(
                test_cmd.returncode,
                0,
                (test_cmd.stdout.decode(errors="replace"), test_cmd.stderr.decode(errors="replace")),
            )

        def test_fr310_spin_loop_only_release(self):
            src = self.root / "spin_only.agni"
            src.write_text("module main;\nimport std::hint;\nfn main() { hint::spin_loop(); }\n", encoding="utf-8")
            exe = self.root / ("spin_only" + (".exe" if os.name == "nt" else ""))
            build = self.invoke("build", str(src), "--release", "-o", str(exe), "--cache-root", str(self.root / "cache-s"))
            self.assertEqual(
                build.returncode,
                0,
                (build.stdout.decode(errors="replace"), build.stderr.decode(errors="replace")),
            )
            run_exe = subprocess.run([str(exe)], cwd=self.root, capture_output=True, timeout=30)
            self.assertEqual(run_exe.returncode, 0)

        def test_fr309_marked_closures_all_positions_and_engines(self):
            source = (
                "module main;\n"
                "\n"
                "@codegen::inline\n"
                "fn apply<F: FnMut(usize): void>(count: usize, body: F) {\n"
                "    var call = move body;\n"
                "    for (row in 0..count) {\n"
                "        call(row);\n"
                "    }\n"
                "}\n"
                "\n"
                "fn main() {\n"
                "    var sum: usize = 0;\n"
                "    apply(4, @codegen::inline fn(row: usize) { sum += row; });\n"
                "    var f = @codegen::inline fn(x: i32): i32 { return x + 1; };\n"
                "    let g = (@codegen::inline fn(x: i32): i32 { return x + 1; });\n"
                "    @codegen::inline fn(x: i32): i32 { return x + 1; };\n"
                "    let h = @codegen::noinline fn(x: i32): i32 => x + 1;\n"
                "    let k = @codegen::inline\n"
                "        fn(x: i32): i32 { return x + 1; };\n"
                "    assert(sum == 6);\n"
                "    assert(f(1) == 2);\n"
                "    assert(g(2) == 3);\n"
                "    assert(h(3) == 4);\n"
                "    assert(k(4) == 5);\n"
                "}\n"
            ).encode("utf-8")

            cfg = self.root / "agni-fmt.toml"
            cfg.write_bytes(b'profile = "first-party"\n')
            filepath = str(self.root / "marked.agni")

            for engine in (None, "cxx"):
                env_extra = {"AGNI_FMT_ENGINE": engine} if engine else None
                r1 = self.invoke(
                    "fmt", "--stdin", "--stdin-filepath", filepath, "--config", str(cfg),
                    input_bytes=source,
                    env_extra=env_extra,
                )
                self.assertEqual(
                    r1.returncode,
                    0,
                    (engine, r1.stdout.decode(errors="replace"), r1.stderr.decode(errors="replace")),
                )
                self.assertNotIn(b"@@", r1.stdout)
                r2 = self.invoke(
                    "fmt", "--stdin", "--stdin-filepath", filepath, "--config", str(cfg), "--check",
                    input_bytes=r1.stdout,
                    env_extra=env_extra,
                )
                self.assertEqual(
                    r2.returncode,
                    0,
                    (engine, r2.stdout.decode(errors="replace"), r2.stderr.decode(errors="replace")),
                )

            rj = self.invoke(
                "fmt", "--stdin", "--stdin-filepath", filepath, "--config", str(cfg), "--format", "json",
                input_bytes=source,
            )
            self.assertEqual(
                rj.returncode,
                0,
                (rj.stdout.decode(errors="replace"), rj.stderr.decode(errors="replace")),
            )
            payload = json.loads(rj.stdout.decode("utf-8"))
            self.assertEqual(payload["status"], "success")
            self.assertNotIn("@@", payload["formatted_source"])

            formatted_path = self.root / "marked.agni"
            formatted_path.write_bytes(r1.stdout)
            build = self.invoke("build", str(formatted_path), "--release", "--cache-root", str(self.root / "cache-fmt"))
            self.assertEqual(
                build.returncode,
                0,
                (build.stdout.decode(errors="replace"), build.stderr.decode(errors="replace")),
            )

    return [("KilnBatch4LlvmFmtTests", KilnBatch4LlvmFmtTests)]


def _section_sema_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 4 sema items (FR-308, FR-317, FR-307, FR-318)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build", "build-release", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch4SemaTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch4-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            )

        def _write_main(self, code: str) -> Path:
            path = self.tmp / "main.agni"
            path.write_text(code, encoding="utf-8")
            return path

        def _run_check(self, src: Path, *extra: str) -> dict:
            proc = subprocess.run(
                [str(COMPILER), "check", str(src), "--format", "json", *extra],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            return {
                "returncode": proc.returncode,
                "stdout": proc.stdout,
                "stderr": proc.stderr,
                "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
            }

        def _build_and_run(self, src: Path) -> subprocess.CompletedProcess:
            exe = self.tmp / f"out{EXE}"
            build = subprocess.run(
                [str(COMPILER), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(build.returncode, 0, msg=build.stdout + build.stderr)
            return subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)

        def _assert_diag(self, result: dict, code: str) -> list[dict]:
            self.assertNotEqual(result["returncode"], 0, msg=result["stdout"] + result["stderr"])
            diags = result["data"].get("diagnostics", [])
            matching = [d for d in diags if d.get("code") == code]
            self.assertTrue(matching, msg=f"expected {code} in {diags}")
            return matching

        def test_fr308_closure_derefmut_field_assign(self) -> None:
            src = self._write_main(
                """module main;
import std::ops;

struct Score {
    landed: i32;
}

struct Pair {
    a: i32;
    b: i32;
}

ref struct Guard: ops::Deref, ops::DerefMut {
    value: &mut Score;
}
type Guard::Target = Score;

fn Guard.deref(): &Score {
    return &*self.value;
}

mut fn Guard.deref_mut(): &mut Score {
    return &mut *self.value;
}

fn each<F: FnMut()>(f: F) {
    var cb = move f;
    cb();
    cb();
    cb();
}

fn main() {
    var score = Score { landed: 0 };
    {
        var guard = Guard { value: &mut score };
        let mine = &mut guard;
        mine.landed += 1;
        each(fn() { mine.landed += 1; });
    }
    assert(score.landed == 4, "deref_mut field assign inside closure");

    var total = 0;
    {
        var guard = Guard { value: &mut score };
        let shared: &Guard = &guard;
        each(fn() { total += shared.landed; });
    }
    assert(total == 12, "shared deref field read inside closure");

    var pair = Pair { a: 1, b: 10 };
    {
        var bump_a = fn() { pair.a += 1; };
        pair.b += 5;
        bump_a();
    }
    assert(pair.a == 2 && pair.b == 15, "disjoint field capture preserved");
}
"""
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_fr317_chained_call_on_temporary_guard(self) -> None:
            src = self._write_main(
                """module main;
import std::cell::RefCell;
import std::collection::ArrayList;
import std::sync::Mutex;

struct Score {
    landed: i32;
}

fn main() {
    let c = RefCell::new(ArrayList<u32>::new());
    c.borrow_mut().push(1);
    assert(c.borrow().len() == 1, "borrow_mut released before borrow");
    c.borrow_mut().push(2);
    assert(c.borrow().len() == 2, "second borrow_mut released before borrow");

    let m = Mutex::new(ArrayList<u32>::new());
    m.lock().push(42);
    assert(m.lock().len() == 1, "mutex temporary guard released");

    let s = RefCell::new(Score { landed: 0 });
    s.borrow_mut().landed += 3;
    assert(s.borrow().landed == 3, "field mutation through temporary guard");
    let first: u32 = c.borrow()[0];
    assert(first == 1, "index through temporary guard");
    let arr = RefCell::new([10, 20, 30]);
    assert(arr.borrow()[0..2][0] == 10 && arr.borrow()[0..2][1] == 20, "slice through temporary guard");
}
"""
            )
            run = self._build_and_run(src)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        def test_fr307_closure_field_capture_e0863_note(self) -> None:
            src = self._write_main(
                """module main;

/// Raw pointer is never dereferenced across threads.
struct RawHolder: unsafe Share {
    p: const u8*;
}

fn need_share<T: Share>(v: T) {
    discard move v;
}

fn main() {
    let x: u8 = 7;
    let h = RawHolder { p: &raw x };
    need_share(fn() {
        discard h.p;
    });
}
"""
            )
            res = self._run_check(src, "--diagnostics-version", "1.2")
            matching = self._assert_diag(res, "E0863")
            combined = "\n".join(
                [d.get("message", "") for d in matching]
                + [n for d in matching for n in d.get("notes", [])]
            )
            self.assertIn("h.p", combined)
            self.assertIn("let whole = &h;", combined)
            self.assertIn("fn [move h]", combined)

            human = subprocess.run(
                [str(COMPILER), "check", str(src)],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertNotEqual(human.returncode, 0)
            self.assertIn("E0863", human.stderr)
            self.assertIn("let whole = &h;", human.stderr)

        def test_fr318_e0412_associated_type_double_colon(self) -> None:
            src = self._write_main(
                """module main;
import std::ops;

struct Score {
    landed: i32;
}

ref struct Guard: ops::Deref {
    value: &Score;
}

fn Guard.deref(): &Score {
    return self.value;
}

fn main() {}
"""
            )
            res = self._run_check(src)
            matching = self._assert_diag(res, "E0412")
            msg = matching[0].get("message", "")
            self.assertIn("type Guard::Target = ..;", msg)
            self.assertNotIn("type Guard.Target = ..;", msg)

    return [("KilnBatch4SemaTests", KilnBatch4SemaTests)]


def _section_language_regressions_a() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 5 items (compiler bugs 1-12, tests 21, wishlist wins)."""

    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build", "build-release", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch5Tests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch5-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _check(self, src: Path, *extra: str) -> dict:
            proc = subprocess.run(
                [str(COMPILER), "check", str(src), "--format", "json", *extra],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            return {
                "returncode": proc.returncode,
                "stdout": proc.stdout,
                "stderr": proc.stderr,
                "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
            }

        def _build_and_run(self, src: Path, expect_exit: int = 0) -> subprocess.CompletedProcess:
            exe = self.tmp / f"{src.stem}{EXE}"
            build = subprocess.run(
                [str(COMPILER), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run(
                [str(exe)],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=60,
            )
            self.assertEqual(run.returncode, expect_exit, f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
            return run

        def test_fr437_static_atomic_array_writable(self) -> None:
            src = self._write(
                "fr437.agni",
                """module main;
import std::atomic::Atomic;
static COUNTS: Atomic<i64>[2] = [Atomic::new(1), Atomic::new(2)];
fn main(): i32 {
    COUNTS[0].store_explicit(7, .relaxed);
    return (COUNTS[0].load_explicit(.relaxed) - 7) as i32;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr350_incremental_second_debug_build(self) -> None:
            pkg = self.tmp / "fr350"
            (pkg / "src").mkdir(parents=True)
            (pkg / "agni.toml").write_text(
                '[package]\nname = "fr350"\nversion = "0.1.0"\n', encoding="utf-8"
            )
            (pkg / "src" / "main.agni").write_text(
                """module main;
import std::collection::ArrayList;
import std::io;
fn least(numbers: &mut ArrayList<i64>): i64 {
    numbers.as_mut_slice().sort_unstable_by_key(fn(number) => *number);
    return numbers[0];
}
fn main() {
    var n = ArrayList<i64>::new();
    n.push(2);
    n.push(1);
    let found = least(&mut n);
    discard io::println($"{found}");
}
""",
                encoding="utf-8",
            )
            r1 = subprocess.run(
                [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(r1.returncode, 0, f"run 1 failed:\n{r1.stdout}\n{r1.stderr}")
            self.assertIn("1", r1.stdout)
            shutil.rmtree(pkg / ".agni" / "build" / "dev", ignore_errors=True)
            r2 = subprocess.run(
                [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(r2.returncode, 0, f"run 2 failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("1", r2.stdout)

        def test_fr463_const_for_temp_drop_in_dead_branch(self) -> None:
            self._write(
                "note.agni",
                """module note;
import std::meta;
@meta::annotation("struct")
pub struct OneOf: Copy {}
""",
            )
            src = self._write(
                "fr463.agni",
                """module main;
import note;
import std::meta;
import std::string::String;
pub struct Faults { texts: String; }
mut fn Faults.add(text: String) { self.texts.push_str(move text); }
pub interface Shape {
    fn Self::is_optional(): bool { return false; }
    fn Self::describe(faults: &mut Faults) {
        let is_choice = meta::of<Self>().has<note::OneOf>();
        const for <F: Shape>(field in meta::fields<Self>()) {
            if (is_choice && (field.has_default() || !F::is_optional())) {
                faults.add(String::format($"the field {field.name()}"));
            }
        }
    }
}
i32 impl Shape;
pub fn i32::describe(faults: &mut Faults) { faults.add(String::from("number")); }
fn describe<T: Shape>(faults: &mut Faults) { T::describe(faults); }
struct Plain: Shape { a: i32; b: i32 = 3; }
fn main(): i32 {
    var faults = Faults { texts: String::new() };
    describe<Plain>(&mut faults);
    return faults.texts.len() as i32;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr447_bitnot_inverts_before_widening(self) -> None:
            bad = self._write(
                "fr447_implicit.agni",
                """module main;
struct Column { free: u64; }
fn inverted(low: u32, high: u32): Column {
    return { free: ~(low | high) };
}
fn main(): i32 {
    return if (inverted(0, 0).free == 0) { 1 } else { 0 };
}
""",
            )
            res = self._check(bad)
            self.assertNotEqual(res["returncode"], 0, "implicit widening of unsigned ~ must fail")
            combined = res["stdout"] + res["stderr"]
            self.assertIn("E0102", combined)
            self.assertIn("cannot implicitly widen bitwise complement", combined)
            self.assertIn("as u64", combined)

            ok = self._write(
                "fr447_explicit.agni",
                """module main;
struct Column { free: u64; }
fn inverted_narrow(low: u32, high: u32): Column {
    return { free: (~(low | high)) as u64 };
}
fn inverted_wide(low: u32, high: u32): Column {
    return { free: ~((low | high) as u64) };
}
fn main(): i32 {
    let narrow = inverted_narrow(0, 0);
    if (narrow.free != 0x0000_0000_FFFF_FFFF) { return 1; }
    let wide = inverted_wide(0, 0);
    if (wide.free != 0xFFFF_FFFF_FFFF_FFFF) { return 2; }
    let all_ones: u64 = ~0;
    if (all_ones != 0xFFFF_FFFF_FFFF_FFFF) { return 3; }
    return 0;
}
""",
            )
            ok_check = self._check(ok)
            self.assertEqual(ok_check["returncode"], 0, f"check failed:\n{ok_check['stdout']}\n{ok_check['stderr']}")
            self.assertEqual(
                ok_check["data"].get("diagnostics", []),
                [],
                f"unexpected diagnostics:\n{ok_check['stdout']}\n{ok_check['stderr']}",
            )
            self.assertEqual(
                ok_check["data"].get("warnings", []),
                [],
                f"unexpected warnings:\n{ok_check['stdout']}\n{ok_check['stderr']}",
            )
            self._build_and_run(ok, expect_exit=0)

        def test_fr427_442_377_fn_bound_result_typing(self) -> None:
            src = self._write(
                "fr427.agni",
                """module main;
enum Kind: u8 { solid, air }
fn first<F: FnMut(u32): u64?>(var giver_of: F): u64? {
    let giver: u64? = giver_of(1);
    return giver;
}
fn is_solid<F: Fn(i32): Kind>(kinds: &F): bool {
    return kinds(1) == .solid;
}
fn main(): i32 {
    let g = first(fn(x: u32): u64? => (x as u64) + 5);
    let f = fn(x: i32): Kind => if (x > 0) { Kind::solid } else { Kind::air };
    if (!is_solid(&f)) { return 1; }
    return if ((g ?? 0) == 6) { 0 } else { 2 };
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr372_closure_assign_through_derefmut_guard_field(self) -> None:
            src = self._write(
                "fr372.agni",
                """module main;
import std::ops;
struct Score { landed: i32; }
ref struct Guard: ops::Deref, ops::DerefMut {
    target: &mut Score;
}
type Guard::Target = Score;
fn Guard.deref(): &Score { return self.target; }
mut fn Guard.deref_mut(): &mut Score { return &mut *self.target; }
ref struct Res { score: Guard; }
fn each<F: FnMut()>(var f: F) { f(); }
fn tick(my: &mut Res) {
    each(fn() { my.score.landed += 1; });
}
fn main(): i32 {
    var s = Score { landed: 41 };
    var r = Res { score: Guard { target: &mut s } };
    tick(&mut r);
    return s.landed - 42;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr551_fmt_file_const_match_arm(self) -> None:
            src = self._write(
                "fr551.agni",
                """module main;
const AIR: u32 = 0;
fn is_open(value: u32): bool {
    return match value {
        AIR => true,
        _ => false,
    };
}
""",
            )
            res = subprocess.run(
                [str(COMPILER), "fmt", "--check", str(src)],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=60,
            )
            self.assertNotIn("F0001", res.stderr + res.stdout, f"fmt refused const match arm:\n{res.stdout}\n{res.stderr}")
            self.assertIn(res.returncode, (0, 1))

        def test_fr482_cast_followed_by_less_than(self) -> None:
            src = self._write(
                "fr482.agni",
                """module main;
fn cmp(x: u32, y: i32): bool { return x as i32 < y; }
fn main(): i32 { return if (cmp(3, 5) && !(cmp(7, 5))) { 0 } else { 1 }; }
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr532_operator_with_if_rhs(self) -> None:
            src = self._write(
                "fr532.agni",
                """module main;
import std::ops;
struct Vec: ops::Mul<f64>, ops::Mul<Vec> { x: f64; }
type Vec::ops::Mul<f64>::Output = Vec;
type Vec::ops::Mul<Vec>::Output = Vec;
move fn Vec::ops::Mul<f64>.mul(s: f64): Vec { return Vec { x: self.x * s }; }
move fn Vec::ops::Mul<Vec>.mul(other: Vec): Vec { return Vec { x: self.x * other.x }; }
const FAST: f64 = 2.0;
const SLOW: f64 = 0.5;
fn main(): i32 {
    let d = Vec { x: 4.0 };
    let way = d * (if (true) { FAST } else { SLOW });
    return if (way.x == 8.0) { 0 } else { 1 };
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr508_concrete_interface_default_assoc_fn(self) -> None:
            src = self._write(
                "fr508.agni",
                """module main;
interface Blankable {
    fn Self::blank(): i32 { return 7; }
}
struct Manifest: Blankable { v: i32; }
fn main(): i32 {
    return Manifest::blank() - 7;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_fr519_result_expect_void_and_no_bogus_option_hint(self) -> None:
            src_ok = self._write(
                "fr519_ok.agni",
                """module main;
import std::result;
enum Err { bad }
fn work() fails Err { return ok(); }
fn main(): i32 {
    work().expect("should succeed");
    return 0;
}
""",
            )
            self._build_and_run(src_ok, expect_exit=0)

            src_bad = self._write(
                "fr519_bad.agni",
                """module main;
import std::option;
import std::result;
enum Err { bad }
fn work() fails Err { return ok(); }
fn main() { work().ok().expect("nope"); }
""",
            )
            res = self._check(src_bad)
            self.assertNotEqual(res["returncode"], 0)
            self.assertNotIn("import std::option", res["stdout"] + res["stderr"])

        def test_fr349_pub_import_prefers_exported_fn_over_submodule(self) -> None:
            pkg_a = self.tmp / "anim"
            (pkg_a / "src").mkdir(parents=True)
            (pkg_a / "agni.toml").write_text('[package]\nname = "anim"\nversion = "0.1.0"\n', encoding="utf-8")
            (pkg_a / "src" / "blend.agni").write_text(
                "module blend;\npub fn helper(): i32 { return 9; }\n", encoding="utf-8"
            )
            (pkg_a / "src" / "lib.agni").write_text(
                "module anim;\nimport blend as blend_mod;\npub fn blend(): i32 { return blend_mod::helper(); }\n",
                encoding="utf-8",
            )
            pkg_b = self.tmp / "app"
            (pkg_b / "src").mkdir(parents=True)
            (pkg_b / "agni.toml").write_text(
                f'[package]\nname = "app"\nversion = "0.1.0"\n[dependencies]\nanim = {{ path = "{pkg_a.as_posix()}" }}\n',
                encoding="utf-8",
            )
            (pkg_b / "src" / "lib.agni").write_text("module app;\npub import anim::{blend};\n", encoding="utf-8")
            pkg_c = self.tmp / "consumer"
            (pkg_c / "src").mkdir(parents=True)
            (pkg_c / "agni.toml").write_text(
                f'[package]\nname = "consumer"\nversion = "0.1.0"\n[dependencies]\napp = {{ path = "{pkg_b.as_posix()}" }}\n',
                encoding="utf-8",
            )
            (pkg_c / "src" / "main.agni").write_text(
                "module main;\nimport app::blend;\nfn main(): i32 { return blend() - 9; }\n",
                encoding="utf-8",
            )
            res = subprocess.run(
                [str(COMPILER), "run", "--manifest-path", str(pkg_c / "agni.toml")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, f"FR-349 failed:\n{res.stdout}\n{res.stderr}")

        def test_fr334_483_520_lazy_assert_and_failed_test_stdout(self) -> None:
            src = self._write(
                "fr334_pass.agni",
                """module main;
import std::atomic::Atomic;
import std::string::String;
static CALLS: Atomic<i64> = Atomic::new(0);
fn side_effect(): i64 { CALLS.store_explicit(1, .relaxed); return 1; }
fn main(): i32 {
    let got = 42;
    assert(got == 42, $"unexpected {side_effect()}");
    return CALLS.load_explicit(.relaxed) as i32;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

            pkg = self.tmp / "fr520"
            (pkg / "src").mkdir(parents=True)
            (pkg / "agni.toml").write_text('[package]\nname = "fr520"\nversion = "0.1.0"\n', encoding="utf-8")
            (pkg / "src" / "lib.agni").write_text(
                """module fr520;
import std::io;
import std::string::String;
test "fails_with_details" {
    discard io::println("measured_stdout=123");
    let got = 7;
    assert(got == 9, $"got={got}, want=9");
}
""",
                encoding="utf-8",
            )
            t = subprocess.run(
                [str(COMPILER), "test", "--manifest-path", str(pkg / "agni.toml")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertNotEqual(t.returncode, 0)
            combined = t.stdout + t.stderr
            self.assertIn("got=7, want=9", combined)
            self.assertIn("measured_stdout=123", combined)

        def test_fr633_x87_stack_no_tailcall_leak(self) -> None:
            self._write(
                "fr633_part.agni",
                """module fr633_part;

pub struct F32x3 { pub a: f32; pub b: f32; pub c: f32; }
pub struct F32x4 { pub a: f32; pub b: f32; pub c: f32; pub d: f32; }
pub struct F64x3 { pub a: f64; pub b: f64; pub c: f64; }

@codegen::noinline
pub fn mk_f32x3(x: f32): F32x3 { return { a: x, b: x + 1.0, c: x + 2.0 }; }
@codegen::noinline
pub fn first_f32x3(x: f32): f32 { return mk_f32x3(x).a; }

@codegen::noinline
pub fn mk_f32x4(x: f32): F32x4 { return { a: x, b: x + 1.0, c: x + 2.0, d: x + 3.0 }; }
@codegen::noinline
pub fn first_f32x4(x: f32): f32 { return mk_f32x4(x).a; }

@codegen::noinline
pub fn mk_f64x3(x: f64): F64x3 { return { a: x, b: x + 1.0, c: x + 2.0 }; }
@codegen::noinline
pub fn first_f64x3(x: f64): f64 { return mk_f64x3(x).a; }
""",
            )
            src = self._write(
                "fr633_main.agni",
                """module main;
import fr633_part::{first_f32x3, mk_f32x3, first_f32x4, mk_f32x4, first_f64x3, mk_f64x3};

fn main(): i32 {
    var s1: f32 = 0.0;
    for (_ in 0..16) { s1 += first_f32x3(1.0); }
    let r1 = mk_f32x3(1.0);
    if (r1.a != 1.0 || r1.b != 2.0 || r1.c != 3.0 || s1 != 16.0) { return 1; }

    var s2: f32 = 0.0;
    for (_ in 0..16) { s2 += first_f32x4(2.0); }
    let r2 = mk_f32x4(2.0);
    if (r2.a != 2.0 || r2.b != 3.0 || r2.c != 4.0 || r2.d != 5.0 || s2 != 32.0) { return 2; }

    var s3: f64 = 0.0;
    for (_ in 0..16) { s3 += first_f64x3(3.0); }
    let r3 = mk_f64x3(3.0);
    if (r3.a != 3.0 || r3.b != 4.0 || r3.c != 5.0 || s3 != 48.0) { return 3; }

    return 0;
}
""",
            )
            for level in (1, 2, 3):
                exe = self.tmp / f"fr633_o{level}{EXE}"
                build = subprocess.run(
                    [
                        str(COMPILER),
                        "build",
                        str(src),
                        "--release",
                        f"--opt-level={level}",
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(self.tmp / f"cache_o{level}"),
                    ],
                    capture_output=True,
                    text=True,
                    env=self.env,
                    timeout=120,
                )
                self.assertEqual(build.returncode, 0, f"O{level} build failed:\n{build.stdout}\n{build.stderr}")
                run = subprocess.run([str(exe)], capture_output=True, text=True, env=self.env, timeout=60)
                self.assertEqual(run.returncode, 0, f"O{level} run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")

        def test_fr354_value_match_block_arm_with_discard_io(self) -> None:
            src = self._write(
                "fr354.agni",
                """module main;
import std::io;
fn choose(count: u32): i32 {
    let is_one = match count {
        1 => true,
        _ => {
            discard io::println("usage");
            return 2;
        },
    };
    return if is_one { 0 } else { 1 };
}
fn main(): i32 {
    if (choose(1) != 0) { return 1; }
    if (choose(2) != 2) { return 2; }
    return 0;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

        def test_wishlist_wins_and_diagnostics(self) -> None:
            # FR-394/324 (.hit { place, .. }), FR-507 (Slice<StringView>.contains),
            # FR-527 (if let (x, z) = opt_pair), FR-518 (array literal of tuples in for),
            # FR-509 (i128/u128 interpolation), FR-512 (two _ params), FR-462 (json Reader.token_offset)
            src = self._write(
                "wishlist_ok.agni",
                """module main;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::json;

enum Hit { miss, hit { place: i32, dist: i32 } }

fn ignore_two(_: i32, _: i32): i32 { return 1; }

fn main(): i32 {
    let h = Hit::hit { place: 5, dist: 9 };
    let p = match h {
        .hit { place, .. } => place,
        .miss => 0,
    };
    if (p != 5) { return 1; }

    let names: StringView[2] = ["alpha", "beta"];
    let view: Slice<StringView> = &names;
    let needle: StringView = "beta";
    if (!view.contains(&needle)) { return 2; }

    let pair: (i32, i32)? = (3, 4);
    var sum: i32 = 0;
    if let (x, z) = pair { sum = x + z; }
    if (sum != 7) { return 3; }

    var acc: i32 = 0;
    for ((a, b) in [(1, 2), (3, 4)]) { acc += *a + *b; }
    if (acc != 10) { return 4; }

    let big: i128 = -170141183460469231731687303715884105727 - 1;
    let s = String::format($"{big}");
    if (s.view() != "-170141183460469231731687303715884105728") { return 5; }

    if (ignore_two(1, 2) != 1) { return 6; }

    var r = json::Reader::from_str("  true");
    discard r.next();
    if (r.token_offset() != 2) { return 7; }

    return 0;
}
""",
            )
            self._build_and_run(src, expect_exit=0)

            # Diagnostics: FR-484 (Slice.eq), FR-359 (slice::empty), FR-517 (* deref), FR-402 (field name + line)
            diag_slice = self._check(
                self._write(
                    "d_slice.agni",
                    "module main;\nfn f(a: Slice<u8>, b: Slice<u8>): bool { return a == b; }\n",
                )
            )
            self.assertIn("eq", diag_slice["stdout"] + diag_slice["stderr"])

            diag_empty = self._check(
                self._write("d_empty.agni", "module main;\nfn f(): Slice<u8> { return []; }\n")
            )
            self.assertIn("slice::empty", diag_empty["stdout"] + diag_empty["stderr"])

            diag_deref = self._check(
                self._write(
                    "d_deref.agni",
                    'module main;\nimport std::string::String;\nfn f(c: &i32): String { return String::format($"{c}"); }\n',
                )
            )
            self.assertIn("*", diag_deref["stdout"] + diag_deref["stderr"])

            diag_collide = self._check(
                self._write(
                    "d_collide.agni",
                    "module main;\nstruct S { foo: i32; }\nfn S.foo(): i32 { return self.foo; }\n",
                )
            )
            self.assertIn("foo", diag_collide["stdout"] + diag_collide["stderr"])

    return [("KilnBatch5Tests", KilnBatch5Tests)]


def _section_language_regressions_b() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 items (FR-669 f16/bf16 interpolation, FR-529 enum Clone, FR-733 bitnot shift literal width)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6Tests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def _check_json(self, src: Path) -> dict:
            proc = self._run(["check", str(src), "--format", "json"])
            return {
                "returncode": proc.returncode,
                "stdout": proc.stdout,
                "stderr": proc.stderr,
                "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
            }

        def _build_and_run(self, code: str, release: bool = False) -> subprocess.CompletedProcess[str]:
            src = self._write("main.agni", code)
            out = self.tmp / f"prog{EXE}"
            args = ["build", str(src), "-o", str(out), "--cache-root", str(self.tmp / "cache")]
            if release:
                args.append("--release")
            res = self._run(args)
            self.assertEqual(res.returncode, 0, msg=f"build failed:\n{res.stdout}\n{res.stderr}")
            return subprocess.run(
                [str(out)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=60,
            )

        def test_fr669_f16_bf16_interpolation(self) -> None:
            code = """\
module main;

import std::io;
import std::string::String;

fn main() {
    let half: f16 = 1.5;
    let bf: bf16 = 2.5 as bf16;
    discard io::println($"{half}");
    discard io::println($"{half:F2}");
    discard io::println($"{bf}");
    discard io::println($"{bf:F1}");
    let s = String::format($"h={half:F2},b={bf:F1}");
    assert(s.view() == "h=1.50,b=2.5");
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)
                    lines = [ln.strip() for ln in run.stdout.splitlines()]
                    self.assertEqual(lines, ["1.5", "1.50", "2.5", "2.5"])

        def test_fr669_f16_invalid_specifier_rejected(self) -> None:
            src = self._write(
                "bad.agni",
                """\
module main;
import std::io;
fn main() {
    let half: f16 = 1.5;
    discard io::println($"{half:X}");
}
""",
            )
            res = self._run(["check", str(src)])
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("E0125", res.stdout + res.stderr)

        def test_fr529_clone_backing_int_enum_and_struct(self) -> None:
            code = """\
module main;

import std::ops;

pub enum Kind: u8 impl ops::Eq, ops::Clone, Copy {
    first,
    second,
}

struct Rule: ops::Clone {
    pub kind: Kind;
}

fn main() {
    let rule = Rule { kind: .first };
    assert(rule.clone().kind == .first);
    let second = Kind::second;
    assert(second.clone() == .second);
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_fr529_clone_fieldless_and_payload_enums(self) -> None:
            code = """\
module main;

import std::ops;
import std::string::String;

enum Color: ops::Eq, ops::Clone {
    red,
    green,
    blue,
}

enum Msg: ops::Eq, ops::Clone {
    empty,
    num { v: i32 },
    text { s: String },
    pair { a: String, b: i32 },
}

fn main() {
    let c = Color::green;
    assert(c.clone() == Color::green);

    let m0 = Msg::empty;
    assert(m0.clone() == Msg::empty);

    let m1 = Msg::num { v: 42 };
    assert(m1.clone() == Msg::num { v: 42 });

    let m2 = Msg::text { s: String::from("hello") };
    let m2_copy = m2.clone();
    assert(m2_copy == m2);

    let m3 = Msg::pair { a: String::from("world"), b: 7 };
    let m3_copy = m3.clone();
    assert(m3_copy == m3);
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_fr529_clone_enum_with_non_clone_payload_rejected(self) -> None:
            src = self._write(
                "bad_clone.agni",
                """\
module main;

import std::ops;

struct NoClone {
    pub x: i32;
}

enum Bad: ops::Clone {
    a { v: NoClone },
    b,
}

fn main() {
    let x = Bad::b;
    let _ = x.clone();
}
""",
            )
            res = self._run(["check", str(src)])
            self.assertNotEqual(res.returncode, 0)
            self.assertNotIn("E9000", res.stdout + res.stderr)

        def test_fr646_if_let_value_with_continue_and_break(self) -> None:
            code = """\
module main;

enum Form {
    slope { up: bool },
    flat,
    stop,
}

fn count(forms: Slice<Form>): i32 {
    var total: i32 = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            continue;
        };
        total += if (is_up) { 1 } else { 0 };
    }
    return total;
}

fn count_until_stop(forms: Slice<Form>): i32 {
    var total: i32 = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            break;
        };
        total += if (is_up) { 2 } else { 1 };
    }
    return total;
}

fn main() {
    let forms: Form[4] = [.slope { up: true }, .flat, .slope { up: false }, .stop];
    assert(count(forms[..]) == 1);
    let forms2: Form[3] = [.slope { up: true }, .slope { up: false }, .stop];
    assert(count_until_stop(forms2[..]) == 3);
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_fr646_borrow_soundness_move_before_continue_or_break(self) -> None:
            cont_src = self._write(
                "move_before_continue.agni",
                """\
module main;

import std::string::String;

enum Form {
    slope { up: bool },
    flat,
}

fn consume(s: String): usize => s.len();

fn bad(forms: Slice<Form>): usize {
    var s = String::from("hi");
    var n: usize = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            n += consume(move s);
            continue;
        };
        if (is_up) {
            n += s.len();
        }
    }
    return n;
}

fn main() {}
""",
            )
            res = self._run(["check", str(cont_src)])
            self.assertNotEqual(res.returncode, 0, msg="move before continue must be rejected")
            self.assertIn("E0203", res.stdout + res.stderr)

            brk_src = self._write(
                "move_before_break.agni",
                """\
module main;

import std::string::String;

enum Form {
    slope { up: bool },
    flat,
}

fn consume(s: String): usize => s.len();

fn bad(forms: Slice<Form>): usize {
    var s = String::from("hi");
    var n: usize = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            n += consume(move s);
            break;
        };
        if (is_up) { n += 1; }
    }
    return n + s.len();
}

fn main() {}
""",
            )
            res2 = self._run(["check", str(brk_src)])
            self.assertNotEqual(res2.returncode, 0, msg="move before break must be rejected after loop")
            self.assertIn("E0203", res2.stdout + res2.stderr)

        def test_fr466_borrowed_empty_array_slice_hint(self) -> None:
            src = self._write(
                "empty_slice_arg.agni",
                """\
module main;

fn count(needs: Slice<u32>): usize {
    return needs.len();
}

fn main(): i32 {
    return if (count(&[]) == 0) { 0 } else { 1 };
}
""",
            )
            res = self._run(["check", str(src)])
            self.assertNotEqual(res.returncode, 0)
            combined = res.stdout + res.stderr
            self.assertIn("E0102", combined)
            self.assertIn("slice::empty()", combined)

        def test_fr733_bitnot_shift_literal_width_and_explicit_widen(self) -> None:
            code = """\
module main;

@codegen::noinline
fn without(bits: u64, bit: u32): u64 {
    return bits & ~(1 << bit);
}

@codegen::noinline
fn without_rev(bits: u64, bit: u32): u64 {
    return ~(1 << bit) & bits;
}

@codegen::noinline
fn clear_low3(bits: u64): u64 {
    return bits & ~3;
}

@codegen::noinline
fn pick_bit(bits: u64, bit: u32): u64 {
    return bits & (1 << bit);
}

@codegen::noinline
fn without_i64(bits: i64, bit: u32): i64 {
    return bits & ~(1 << bit);
}

@codegen::noinline
fn without_i64_rev(bits: i64, bit: u32): i64 {
    return ~(1 << bit) & bits;
}

@codegen::noinline
fn clear_low3_i64(bits: i64): i64 {
    return bits & ~3;
}

@codegen::noinline
fn pick_bit_i64(bits: i64, bit: u32): i64 {
    return bits & (1 << bit);
}

@codegen::noinline
fn pair128(hi: u64, lo: u64): u128 {
    return ((hi as u128) << 64) | (lo as u128);
}

@codegen::noinline
fn without_u128(bits: u128, bit: u32): u128 {
    return bits & ~(1 << bit);
}

@codegen::noinline
fn without_u128_rev(bits: u128, bit: u32): u128 {
    return ~(1 << bit) & bits;
}

@codegen::noinline
fn clear_low3_u128(bits: u128): u128 {
    return bits & ~3;
}

@codegen::noinline
fn pick_bit_u128(bits: u128, bit: u32): u128 {
    return bits & (1 << bit);
}

@codegen::noinline
fn nested_shl(bits: u64, bit: u32): u64 {
    return bits & ~((1 << bit) << 1);
}

@codegen::noinline
fn nested_add(bits: u64, bit: u32): u64 {
    return bits & ~(1 << (bit + 1));
}

@codegen::noinline
fn nested_shr(bits: u64, bit: u32): u64 {
    return bits & ~((1 << bit) >> 1);
}

@codegen::noinline
fn nested_or(bits: u64, bit: u32): u64 {
    return bits & ~((1 << bit) | 3);
}

@codegen::noinline
fn neg_shift(bit: u32): i64 {
    let neg64: i64 = -(1 << bit);
    return neg64;
}

@codegen::noinline
fn neg_wrap_shift(bit: u32): i64 {
    let neg64: i64 = -%(1 << bit);
    return neg64;
}

@codegen::noinline
fn add_neg_shift(x_i64: i64, bit: u32): i64 {
    return x_i64 + -(1 << bit);
}

@codegen::noinline
fn inv_neg_shift(bit: u32): i64 {
    let inv_neg: i64 = ~(-(1 << bit));
    return inv_neg;
}

@codegen::noinline
fn explicit_widen_preserve(wide: u64, narrow: u32): u64 {
    return wide & ~(narrow as u64);
}

@codegen::noinline
fn explicit_widen_clear_upper(wide: u64, narrow: u32): u64 {
    return wide & ((~narrow) as u64);
}

@codegen::noinline
fn signed_widen_implicit(wide_i64: i64, narrow_i32: i32): i64 {
    return wide_i64 & ~narrow_i32;
}

@codegen::noinline
fn pack_unit_compat(bits: u32, slot: u32, unit: u32): u32 {
    let shift = slot * 2;
    let mask = 3 << shift;
    return (bits & ~mask) | ((unit & 3) << shift);
}

fn signed_widen_explicit(wide_i64: i64, narrow_i32: i32): i64 {
    return wide_i64 & ~(narrow_i32 as i64);
}

fn main() {
    let all64: u64 = 0xFFFF_FFFF_FFFF_FFFF;
    assert(without(all64, 0) == 0xFFFF_FFFF_FFFF_FFFE);
    assert(without(all64, 1) == 0xFFFF_FFFF_FFFF_FFFD);
    assert(without(all64, 31) == 0xFFFF_FFFF_7FFF_FFFF);
    assert(without(all64, 32) == 0xFFFF_FFFE_FFFF_FFFF);
    assert(without(all64, 63) == 0x7FFF_FFFF_FFFF_FFFF);
    assert(without_rev(all64, 0) == 0xFFFF_FFFF_FFFF_FFFE);
    assert(without_rev(all64, 1) == 0xFFFF_FFFF_FFFF_FFFD);
    assert(without_rev(all64, 31) == 0xFFFF_FFFF_7FFF_FFFF);
    assert(without_rev(all64, 32) == 0xFFFF_FFFE_FFFF_FFFF);
    assert(without_rev(all64, 63) == 0x7FFF_FFFF_FFFF_FFFF);
    assert(clear_low3(all64) == 0xFFFF_FFFF_FFFF_FFFC);
    assert(pick_bit(all64, 0) == 0x0000_0000_0000_0001);
    assert(pick_bit(all64, 1) == 0x0000_0000_0000_0002);
    assert(pick_bit(all64, 31) == 0x0000_0000_8000_0000);
    assert(pick_bit(all64, 32) == 0x0000_0001_0000_0000);
    assert(pick_bit(all64, 63) == 0x8000_0000_0000_0000);

    let all_i64: i64 = -1;
    assert(without_i64(all_i64, 0) == -2);
    assert(without_i64(all_i64, 1) == -3);
    assert(without_i64(all_i64, 31) == -2147483649);
    assert(without_i64(all_i64, 40) == -1099511627777);
    assert(without_i64(all_i64, 62) == -4611686018427387905);
    assert(without_i64_rev(all_i64, 0) == -2);
    assert(without_i64_rev(all_i64, 40) == -1099511627777);
    assert(without_i64_rev(all_i64, 62) == -4611686018427387905);
    assert(clear_low3_i64(all_i64) == -4);
    assert(pick_bit_i64(all_i64, 31) == 2147483648);
    assert(pick_bit_i64(all_i64, 40) == 1099511627776);
    assert(pick_bit_i64(all_i64, 62) == 4611686018427387904);

    let all128: u128 = pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF);
    assert(without_u128(all128, 0) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFE));
    assert(without_u128(all128, 1) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFD));
    assert(without_u128(all128, 31) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_7FFF_FFFF));
    assert(without_u128(all128, 32) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFE_FFFF_FFFF));
    assert(without_u128(all128, 63) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0x7FFF_FFFF_FFFF_FFFF));
    assert(without_u128(all128, 64) == pair128(0xFFFF_FFFF_FFFF_FFFE, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128(all128, 65) == pair128(0xFFFF_FFFF_FFFF_FFFD, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128(all128, 127) == pair128(0x7FFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128_rev(all128, 64) == pair128(0xFFFF_FFFF_FFFF_FFFE, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128_rev(all128, 127) == pair128(0x7FFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF));
    assert(clear_low3_u128(all128) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFC));
    assert(pick_bit_u128(all128, 64) == pair128(0x0000_0000_0000_0001, 0x0000_0000_0000_0000));
    assert(pick_bit_u128(all128, 127) == pair128(0x8000_0000_0000_0000, 0x0000_0000_0000_0000));

    assert(nested_shl(all64, 32) == 0xFFFF_FFFD_FFFF_FFFF);
    assert(nested_add(all64, 32) == 0xFFFF_FFFD_FFFF_FFFF);
    assert(nested_shr(all64, 32) == 0xFFFF_FFFF_7FFF_FFFF);
    assert(nested_or(all64, 32) == 0xFFFF_FFFE_FFFF_FFFC);
    assert(neg_shift(40) == -1099511627776);
    assert(neg_wrap_shift(40) == -1099511627776);
    assert(add_neg_shift(1099511627780, 40) == 4);
    assert(inv_neg_shift(40) == 1099511627775);

    assert(explicit_widen_preserve(all64, 0x0000_000F) == 0xFFFF_FFFF_FFFF_FFF0);
    assert(explicit_widen_clear_upper(all64, 0x0000_000F) == 0x0000_0000_FFFF_FFF0);

    assert(signed_widen_implicit(all_i64, 15) == -16);
    assert(signed_widen_implicit(all_i64, 15) == signed_widen_explicit(all_i64, 15));
    assert(signed_widen_implicit(all_i64, -16) == 15);
    assert(signed_widen_implicit(all_i64, -16) == signed_widen_explicit(all_i64, -16));
    assert(pack_unit_compat(0x0000_000F, 1, 2) == 0x0000_000B);
}
"""
            ok_src = self._write("fr733_ok.agni", code)
            ok_check = self._check_json(ok_src)
            self.assertEqual(ok_check["returncode"], 0, msg=f"check failed:\n{ok_check['stdout']}\n{ok_check['stderr']}")
            self.assertEqual(
                ok_check["data"].get("diagnostics", []),
                [],
                msg=f"unexpected diagnostics:\n{ok_check['stdout']}\n{ok_check['stderr']}",
            )
            self.assertEqual(
                ok_check["data"].get("warnings", []),
                [],
                msg=f"unexpected warnings:\n{ok_check['stdout']}\n{ok_check['stderr']}",
            )

            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=f"stdout={run.stdout}\nstderr={run.stderr}")

            rejected_cases = [
                (
                    "wide_and_not_narrow_u32",
                    "fn f(wide: u64, narrow_u32: u32): u64 { return wide & ~narrow_u32; }\n",
                ),
                (
                    "not_narrow_u32_and_wide",
                    "fn f(wide: u64, narrow_u32: u32): u64 { return ~narrow_u32 & wide; }\n",
                ),
                (
                    "bits_and_not_narrow_u32_shl",
                    "fn f(bits: u64, narrow_u32: u32, bit: u32): u64 { return bits & ~(narrow_u32 << bit); }\n",
                ),
                (
                    "let_u64_not_narrow_u32",
                    "fn f(narrow_u32: u32): u64 { let x: u64 = ~narrow_u32; return x; }\n",
                ),
                (
                    "let_i64_not_narrow_u32",
                    "fn f(narrow_u32: u32): i64 { let x: i64 = ~narrow_u32; return x; }\n",
                ),
                (
                    "let_u128_not_narrow_u64",
                    "fn f(narrow_u64: u64): u128 { let x: u128 = ~narrow_u64; return x; }\n",
                ),
                (
                    "let_u64_not_0_as_u32",
                    "fn f(): u64 { let x: u64 = ~(0 as u32); return x; }\n",
                ),
            ]
            for name, body in rejected_cases:
                with self.subTest(rejected=name):
                    bad = self._write(f"fr733_bad_{name}.agni", f"module main;\n{body}fn main() {{}}\n")
                    res = self._check_json(bad)
                    self.assertNotEqual(res["returncode"], 0, msg=f"{name} must be rejected")
                    combined = res["stdout"] + res["stderr"]
                    self.assertIn("E0102", combined, msg=f"{name}: {combined}")
                    self.assertIn("cannot implicitly widen bitwise complement", combined, msg=f"{name}: {combined}")

        def test_fr733_all_integer_widths_and_contexts(self) -> None:
            code = """module main;

@codegen::noinline
fn check_u8(n: u32): bool {
    let a: u8 = ~(1 << n);
    let b: u8 = ~((1 as u8) << n);
    return a == b;
}

@codegen::noinline
fn check_i8(n: u32): bool {
    let a: i8 = ~(1 << n);
    let b: i8 = ~((1 as i8) << n);
    return a == b;
}

@codegen::noinline
fn check_u16(n: u32): bool {
    let a: u16 = ~(1 << n);
    let b: u16 = ~((1 as u16) << n);
    return a == b;
}

@codegen::noinline
fn check_i16(n: u32): bool {
    let a: i16 = ~(1 << n);
    let b: i16 = ~((1 as i16) << n);
    return a == b;
}

@codegen::noinline
fn check_u32(n: u32): bool {
    let a: u32 = ~(1 << n);
    let b: u32 = ~((1 as u32) << n);
    return a == b;
}

@codegen::noinline
fn check_i32(n: u32): bool {
    let a: i32 = ~(1 << n);
    let b: i32 = ~((1 as i32) << n);
    return a == b;
}

@codegen::noinline
fn check_u64(n: u32): bool {
    let a: u64 = ~(1 << n);
    let b: u64 = ~((1 as u64) << n);
    return a == b;
}

@codegen::noinline
fn check_i64(n: u32): bool {
    let a: i64 = ~(1 << n);
    let b: i64 = ~((1 as i64) << n);
    return a == b;
}

@codegen::noinline
fn check_u128(n: u32): bool {
    let a: u128 = ~(1 << n);
    let b: u128 = ~((1 as u128) << n);
    return a == b;
}

@codegen::noinline
fn check_i128(n: u32): bool {
    let a: i128 = ~(1 << n);
    let b: i128 = ~((1 as i128) << n);
    return a == b;
}

@codegen::noinline
fn take_u64(v: u64): u64 {
    return v;
}

@codegen::noinline
fn take_i64(v: i64): i64 {
    return v;
}

@codegen::noinline
fn check_contexts(flag: bool, m: u32): bool {
    let if_u64: u64 = if (flag) { ~(1 << m) } else { 0 };
    let if_i64: i64 = if (flag) { ~(1 << m) } else { 0 };
    let call_u64: u64 = take_u64(~(1 << m));
    let call_i64: i64 = take_i64(~(1 << m));
    let sub1_u64: u64 = ~((1 << m) - 1);
    let sub1_ref: u64 = ~(((1 as u64) << m) - 1);
    let inv0_u64: u64 = ~(~0 << m);
    let inv0_ref: u64 = ~((~(0 as u64)) << m);
    let sub1_i64: i64 = ~((1 << m) - 1);
    let sub1_i64_ref: i64 = ~(((1 as i64) << m) - 1);
    let inv0_i64: i64 = ~(~0 << m);
    let inv0_i64_ref: i64 = ~((~(0 as i64)) << m);
    return if_u64 == ~((1 as u64) << m) &&
        if_i64 == ~((1 as i64) << m) &&
        call_u64 == ~((1 as u64) << m) &&
        call_i64 == ~((1 as i64) << m) &&
        sub1_u64 == sub1_ref &&
        inv0_u64 == inv0_ref &&
        sub1_i64 == sub1_i64_ref &&
        inv0_i64 == inv0_i64_ref;
}

fn main() {
    var n: u32 = 0;
    while (n < 8) {
        assert(check_u8(n));
        assert(check_i8(n));
        n += 1;
    }
    n = 0;
    while (n < 16) {
        assert(check_u16(n));
        assert(check_i16(n));
        n += 1;
    }
    n = 0;
    while (n < 32) {
        assert(check_u32(n));
        assert(check_i32(n));
        n += 1;
    }
    n = 0;
    while (n < 64) {
        assert(check_u64(n));
        assert(check_i64(n));
        n += 1;
    }
    n = 0;
    while (n < 128) {
        assert(check_u128(n));
        assert(check_i128(n));
        n += 1;
    }

    let neg1: i64 = ~(1 << (1 as u32));
    assert(neg1 == -3);
    let neg2: i64 = ~(1 << (2 as u32));
    assert(neg2 == -5);

    assert(check_contexts(true, 1));
    assert(check_contexts(true, 31));
    assert(check_contexts(true, 32));
    assert(check_contexts(true, 40));
    assert(check_contexts(true, 62));
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=f"stdout={run.stdout}\nstderr={run.stderr}")

            for name, body in (
                ("not_u8_to_u64", "fn f(b: u8): u64 { return ~b; }\n"),
                ("not_u16_to_u64", "fn f(b: u16): u64 { return ~b; }\n"),
                ("not_u32_to_u64", "fn f(b: u32): u64 { return ~b; }\n"),
                ("not_u8_to_u32", "fn f(b: u8): u32 { return ~b; }\n"),
            ):
                with self.subTest(rejected=name):
                    bad = self._write(f"fr733_widen_{name}.agni", f"module main;\n{body}fn main() {{}}\n")
                    res = self._check_json(bad)
                    self.assertNotEqual(res["returncode"], 0, msg=f"{name} must be rejected")
                    combined = res["stdout"] + res["stderr"]
                    self.assertIn("E0102", combined, msg=f"{name}: {combined}")
                    self.assertIn("cannot implicitly widen bitwise complement", combined, msg=f"{name}: {combined}")

        def test_seq17_shift_let_direct_equivalence_and_same_width_and(self) -> None:
            code = """\
module main;

import std::math;
import std::string::String;

@codegen::noinline
fn take_u64(v: u64): u64 {
    return v;
}

@codegen::noinline
fn take_i64(v: i64): i64 {
    return v;
}

@codegen::noinline
fn take_u8(v: u8): u8 {
    return v;
}

@codegen::noinline
fn take_usize(v: usize): usize {
    return v;
}

@codegen::noinline
fn work_compare(bit: u64) {
    let one = 1 << bit;
    assert((one > 0) == ((1 << bit) > 0));
    assert((one > 0) == true);
    assert((one > 5) == ((1 << bit) > 5));
    assert((one > 5) == true);
    assert((one == (1 as u64) << bit) && ((1 << bit) == (1 as u64) << bit));
}

@codegen::noinline
fn work_cast(bit: u8) {
    let inv = ~(1 << bit);
    assert((inv as i64) == 223);
    assert((~(1 << bit) as i64) == 223);
    assert((inv as u64) == 223);
    assert((~(1 << bit) as u64) == 223);
}

@codegen::noinline
fn work_method(bit: u64) {
    let one = 1 << bit;
    assert(one.count_ones() == 1 && (1 << bit).count_ones() == 1);
}

@codegen::noinline
fn work_convert(bit: u32) {
    let one = 1 << bit;
    assert(one.saturating_to_u8() == 32 && (1 << bit).saturating_to_u8() == 32);
}

@codegen::noinline
fn work_interp(bit: u64, bit_u8: u8) {
    let one = 1 << bit;
    let s_let = String::format($"let {one}");
    let s_direct = String::format($"direct {1 << bit}");
    assert(s_let.view() == "let 1099511627776");
    assert(s_direct.view() == "direct 1099511627776");

    let inv = ~(1 << bit_u8);
    let s_inv_let = String::format($"inv {inv}");
    let s_inv_direct = String::format($"inv {~(1 << bit_u8)}");
    assert(s_inv_let.view() == "inv 223");
    assert(s_inv_direct.view() == "inv 223");
    assert(s_inv_let.view() == s_inv_direct.view());
}

@codegen::noinline
fn work_call_args(bit_u64: u64, bit_u32: u32, bit_u8: u8) {
    let s_u64: u64 = 1 << bit_u64;
    let inv_u64: u64 = ~(1 << bit_u64);
    assert(take_u64(1 << bit_u64) == take_u64(s_u64));
    assert(take_u64(1 << bit_u64) == ((1 as u64) << bit_u64));
    assert(take_u64(~(1 << bit_u64)) == take_u64(inv_u64));
    assert(take_u64(~(1 << bit_u64)) == ~((1 as u64) << bit_u64));

    let s_i64: i64 = 1 << bit_u32;
    let inv_i64: i64 = ~(1 << bit_u32);
    assert(take_i64(1 << bit_u32) == take_i64(s_i64));
    assert(take_i64(1 << bit_u32) == 1099511627776);
    assert(take_i64(~(1 << bit_u32)) == take_i64(inv_i64));
    assert(take_i64(~(1 << bit_u32)) == -1099511627777);

    let s_u8: u8 = 1 << bit_u8;
    let inv_u8: u8 = ~(1 << bit_u8);
    assert(take_u8(1 << bit_u8) == take_u8(s_u8));
    assert(take_u8(1 << bit_u8) == 32);
    assert(take_u8(~(1 << bit_u8)) == take_u8(inv_u8));
    assert(take_u8(~(1 << bit_u8)) == 223);
}

@codegen::noinline
fn work_explicit_and_mixed(link: u32, mask: u32, wide: u64, b1: u8, b2: u8) {
    assert(take_usize((link & ~mask) as usize) == 8);
    assert(take_usize(link & ~(mask as usize)) == 8);
    assert(take_u64((b1 & ~b2) as u64) == 8);
    let mix: u64 = ~(mask | wide);
    assert(mix == ~((mask as u64) | wide));
}

@codegen::noinline
fn work_seq18_wider_peer(flags: u8, small: u8, bit_u32: u32, bit_u64: u64, bit_i32: i32) {
    let cleared = flags ^ ~(1 << bit_u32);
    assert(cleared == 4294967162);
    let high_bit = (1 as u8) | (1 << (9 as u32));
    assert(high_bit == 513);
    let high_bit_right = (1 << bit_u64) | (1 as u8);
    assert(high_bit_right == 1099511627777);
    let sum = small + (1 << (7 as u32));
    assert(sum == 328);
    let minus = flags | -(1 << bit_i32);
    assert(minus == -27);
    let lit = flags ^ ~4;
    assert(lit == 94);
    let twice_let = flags ^ ~(1 << (5 as u64));
    let twice_direct: u64 = flags ^ ~(1 << (5 as u64));
    assert(take_u64(twice_let) == twice_direct);
    assert(twice_direct == 18446744073709551482);
    let lo8: u8 = 0x08;
    assert((lo8 | ~(1 << (3 as u32))) == 0xFFFF_FFFF);
}

@codegen::noinline
fn work_seq19_signed_not_shift(flags_i32: i32, flags_i8: i8, bit_u32: u32, bit_u64: u64, bit_i32: i32) {
    let a: i64 = ~(flags_i32 | 1 << bit_u32);
    let b: i64 = ~(1 << bit_u32 | flags_i32);
    let c: i64 = ~(flags_i32 | (1 << bit_u32));
    let d: i64 = ~(flags_i32 ^ 1 << bit_u32);
    let e: i64 = ~(flags_i32 + (1 << bit_u32));
    let f: i64 = -(flags_i32 | 1 << bit_u32);
    assert(a == -2147483650);
    assert(b == -2147483650);
    assert(c == -2147483650);
    assert(d == -2147483650);
    assert(e == -2147483650);
    assert(f == -2147483649);

    let hi_a: i64 = ~(flags_i32 | 1 << (40 as u32));
    let hi_b: i64 = ~(1 << (40 as u32) | flags_i32);
    let hi_c: i64 = ~(flags_i32 | 1 << bit_u64);
    let hi_d: i64 = ~(1 << bit_u64 | flags_i32);
    assert(hi_a == -1099511627778);
    assert(hi_b == -1099511627778);
    assert(hi_c == -1099511627778);
    assert(hi_d == -1099511627778);

    let s8_a: i64 = ~(flags_i8 | 1 << (7 as u32));
    let s8_b: i64 = ~(1 << (7 as u32) | flags_i8);
    let s8_c: i64 = ~(flags_i8 | 1 << bit_i32);
    let s8_hi: i64 = ~(flags_i8 | 1 << bit_u64);
    assert(s8_a == -130);
    assert(s8_b == -130);
    assert(s8_c == -130);
    assert(s8_hi == -1099511627778);
}

fn main() {
    work_compare(31);
    work_compare(40);
    work_cast(5);
    work_method(5);
    work_method(40);
    work_convert(5);
    work_interp(40, 5);
    work_call_args(40, 40, 5);
    work_explicit_and_mixed(13, 5, 0x0000_0001_0000_0000, 13, 5);
    work_seq18_wider_peer(0xA5, 200, 5, 40, 5);
    work_seq19_signed_not_shift(1, 1, 31, 40, 7);
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=f"stdout={run.stdout}\nstderr={run.stderr}")

            rejected_cases = [
                (
                    "u32_or_not_mask",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(link: u32, mask: u32): usize { return take_usize(link | ~mask); }\n",
                ),
                (
                    "u32_xor_not_mask",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(link: u32, mask: u32): usize { return take_usize(link ^ ~mask); }\n",
                ),
                (
                    "both_sides_not",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(link: u32, mask: u32): usize { return take_usize(~link & ~mask); }\n",
                ),
                (
                    "other_side_contains_not",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(link: u32, other: u32, mask: u32): usize { return take_usize((link | ~other) & ~mask); }\n",
                ),
                (
                    "other_side_if_contains_not",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(flag: bool, link: u32, other: u32, mask: u32): usize {\n"
                    "    return take_usize((if (flag) { ~link } else { other }) & ~mask);\n"
                    "}\n",
                ),
                (
                    "bare_not_mask",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(mask: u32): usize { return take_usize(~mask); }\n",
                ),
                (
                    "mismatched_u32_u16",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(link_u32: u32, mask_u16: u16): usize { return take_usize(link_u32 & ~mask_u16); }\n",
                ),
                (
                    "mixed_u64_u32",
                    "fn f(wide_u64: u64, mask_u32: u32): u64 { return wide_u64 & ~mask_u32; }\n",
                ),
                (
                    "same_width_u32_and_not_into_usize",
                    "fn take_usize(v: usize): usize { return v; }\n"
                    "fn f(link: u32, mask: u32): usize { return take_usize(link & ~mask); }\n",
                ),
                (
                    "narrower_u8_and_not_u16_into_u64",
                    "fn f(p8: u8, p16: u16): u64 { return p8 & ~p16; }\n",
                ),
                (
                    "shift_widened_u8_by_u32_count",
                    "fn f(flags: u8, bit: u32): u32 { return ~(flags << bit); }\n",
                ),
                (
                    "shift_widened_u8_let_no_place",
                    "fn f(flags: u8, bit: u32): u32 { let x = ~(flags << bit); return x; }\n",
                ),
                (
                    "u32_or_shift_in_u64_lhs",
                    "fn f(flags: u32, bit: u32): u64 { return ~(flags | 1 << bit); }\n",
                ),
                (
                    "u32_or_shift_in_u64_rhs",
                    "fn f(flags: u32, bit: u32): u64 { return ~(1 << bit | flags); }\n",
                ),
                (
                    "u8_or_neg1_in_i64",
                    "fn f(b: u8): i64 { return ~(b | -1); }\n",
                ),
                (
                    "null_coalesce_u8_in_u64",
                    "fn f(b: u8): u64 { return ~(null ?? b); }\n",
                ),
            ]
            for name, body in rejected_cases:
                with self.subTest(rejected=name):
                    bad = self._write(f"seq17_bad_{name}.agni", f"module main;\n{body}fn main() {{}}\n")
                    res = self._check_json(bad)
                    self.assertNotEqual(res["returncode"], 0, msg=f"{name} must be rejected")
                    combined = res["stdout"] + res["stderr"]
                    self.assertIn("E0102", combined, msg=f"{name}: {combined}")
                    self.assertIn("cannot implicitly widen bitwise complement", combined, msg=f"{name}: {combined}")

    return [("KilnBatch6Tests", KilnBatch6Tests)]


def _section_borrow_regressions_b() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set F (FR-27, FR-392, FR-197, FR-220, FR-35, FR-110, FR-4)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6BorrowTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-borrow-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_json(
            self,
            src: Path,
            exe: Path,
            cache_dir: Path,
            *extra: str,
        ) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(
                ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra]
            )
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
            cache_dir: Path | None = None,
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            cache = cache_dir or (self.tmp / f"cache-{mode}")
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        @staticmethod
        def _diag_text(diag: dict) -> str:
            parts: list[str] = []
            for key in ("message", "help", "note"):
                val = diag.get(key)
                if isinstance(val, str):
                    parts.append(val)
            for key in ("notes", "helps", "hints", "suggestions"):
                items = diag.get(key)
                if isinstance(items, list):
                    for item in items:
                        if isinstance(item, str):
                            parts.append(item)
                        elif isinstance(item, dict):
                            for sub in ("message", "text", "replacement"):
                                if isinstance(item.get(sub), str):
                                    parts.append(item[sub])
            for rel in diag.get("related") or []:
                if isinstance(rel, dict) and isinstance(rel.get("message"), str):
                    parts.append(rel["message"])
            return "\n".join(parts)

        def _assert_check_ok(self, name: str, code: str) -> Path:
            src = self._write(f"{name}.agni", code)
            res, _ = self._check_json(src)
            self.assertEqual(
                res.returncode,
                0,
                msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
            )
            return src

        def _assert_diags(
            self,
            label: str,
            res: subprocess.CompletedProcess[str],
            data: dict,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            self.assertNotEqual(
                res.returncode,
                0,
                msg=f"{label} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
            )
            diags = data.get("diagnostics") or []
            self.assertTrue(diags, msg=f"{label} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
            got_codes = {d.get("code") for d in diags if d.get("code")}
            if codes is not None:
                self.assertTrue(
                    got_codes & codes,
                    msg=f"{label}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
                )
                matching = [d for d in diags if d.get("code") in codes]
            else:
                matching = diags
            combined = "\n".join(
                part
                for d in matching
                for part in (
                    d.get("message", ""),
                    " ".join(
                        n if isinstance(n, str) else (n.get("message", "") if isinstance(n, dict) else "")
                        for n in (d.get("notes") or [])
                    ),
                    " ".join(
                        r.get("message", "") for r in (d.get("related") or []) if isinstance(r, dict)
                    ),
                    self._diag_text(d),
                )
                if part
            )
            for needle in contains:
                self.assertIn(needle, combined, msg=f"{label}: missing {needle!r} in:\n{combined}")
            combined_lower = combined.lower()
            for bad in forbid_ci:
                self.assertNotIn(bad.lower(), combined_lower, msg=f"{label}: unexpected {bad!r} in:\n{combined}")
            return matching

        def _assert_check_err(
            self,
            name: str,
            code: str,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            src = self._write(f"{name}.agni", code)
            res, data = self._check_json(src)
            return self._assert_diags(
                f"check:{name}",
                res,
                data,
                codes=codes,
                contains=contains,
                forbid_ci=forbid_ci,
            )

        def test_07b_to_07e_nested_borrowed_views_and_safe_alternatives(self) -> None:
            # Negative: preserved nested-view / self-referential ref struct restrictions
            neg_cases = (
                (
                    "07_ref_struct_slice_stringview",
                    """module main;
import std::string::StringView;
ref struct Names {
    all: Slice<StringView>;
}
fn main() {}
""",
                    {"E0207", "E0902"},
                ),
                (
                    "07_self_ref_struct",
                    """module main;
ref struct Node {
    next: &Node;
}
fn main() {}
""",
                    {"E0207", "E0902"},
                ),
                (
                    "07_inner_string_expires_while_slice_live",
                    """module main;
import std::string::String;
import std::string::StringView;

fn first(xs: Slice<StringView>): StringView from xs {
    return xs[0];
}

fn main(): usize {
    var arr: StringView[2] = ["init", "static"];
    {
        let s = String::from("inner");
        arr[0] = s.view();
    }
    let xs: Slice<StringView> = &arr;
    let keep = first(xs);
    return keep.byte_len();
}
""",
                    {"E0204"},
                ),
                (
                    "07_outer_array_expires_while_slice_live",
                    """module main;
import std::slice;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    let s = String::from("outer");
    var keep: Slice<StringView> = slice::empty();
    {
        let arr: StringView[2] = [s.view(), "two"];
        keep = &arr;
    }
    return keep.len();
}
""",
                    {"E0204"},
                ),
                (
                    "07_return_slice_stringview_err",
                    """module main;
import std::string::StringView;

fn pick_slice(c: bool, a: Slice<StringView>, b: Slice<StringView>): Slice<StringView> {
    if (c) {
        return a;
    }
    return b;
}

fn main() {}
""",
                    {"E0902"},
                ),
                (
                    "07_mutate_outer_array_while_slice_borrowed",
                    """module main;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    let s = String::from("alpha");
    var arr: StringView[2] = [s.view(), "beta"];
    let xs: Slice<StringView> = &arr;
    arr[1] = "gamma";
    return xs[0].byte_len() + xs[1].byte_len();
}
""",
                    {"E0202"},
                ),
                (
                    "07_copy_elem_keeps_inner_text_borrowed_mut",
                    """module main;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    var s = String::from("abc");
    let arr: StringView[2] = [s.view(), "zz"];
    let xs: Slice<StringView> = &arr;
    let first: StringView = xs[0];
    s.push_str("d");
    return first.byte_len();
}
""",
                    {"E0202", "E0204"},
                ),
                (
                    "07_copy_elem_keeps_inner_text_borrowed_drop",
                    """module main;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    var arr: StringView[2] = ["seed", "zz"];
    {
        let s = String::from("abc");
        arr[0] = s.view();
    }
    let xs: Slice<StringView> = &arr;
    let first: StringView = xs[0];
    return first.byte_len();
}
""",
                    {"E0202", "E0204"},
                ),
            )
            for name, code, codes in neg_cases:
                with self.subTest(neg=name):
                    self._assert_check_err(name, code, codes=codes)

            # Positive: direct Slice<StringView> patterns (both owners alive, empty, static,
            # distinct-owner branch join, and last-use release).
            direct_ok = self._assert_check_ok(
                "07_direct_slice_stringview_ok",
                """module main;
import std::slice;
import std::string::String;
import std::string::StringView;

fn total_bytes(xs: Slice<StringView>): usize {
    var sum: usize = 0;
    for (var i: usize = 0; i < xs.len(); i += 1) {
        sum += xs[i].byte_len();
    }
    return sum;
}

fn pick_first(c: bool, a: Slice<StringView>, b: Slice<StringView>): StringView {
    if (c) {
        return a[0];
    }
    return b[0];
}

fn main(): i32 {
    // Empty slice and static text literals
    let empty: Slice<StringView> = slice::empty();
    assert(total_bytes(empty) == 0);
    let statics: StringView[2] = ["hi", "agni"];
    assert(total_bytes(&statics) == 6);

    // Distinct-owner branch join + both owners alive + last-use release
    var s1 = String::from("alpha");
    var s2 = String::from("omega!");
    {
        var a1: StringView[2] = [s1.view(), "one"];
        var a2: StringView[2] = [s2.view(), "two"];
        let chosen_a = pick_first(true, &a1, &a2);
        let chosen_b = pick_first(false, &a1, &a2);
        let len_a = chosen_a.byte_len() + total_bytes(&a1);
        let len_b = chosen_b.byte_len() + total_bytes(&a2);
        assert(len_a == 13);
        assert(len_b == 15);
    }

    // After last use of chosen slices and descriptor arrays, text buffers may mutate freely
    s1.push_str("!!");
    s2.push_str("?");
    let a1_after: StringView[2] = [s1.view(), "three"];
    let a2_after: StringView[2] = [s2.view(), "two"];
    assert(s1.len() == 7);
    assert(s2.len() == 7);
    assert(total_bytes(&a1_after) == 12);
    assert(a2_after[0].byte_len() == 7);
    return 0;
}
""",
            )
            self._build_and_run(direct_ok, release=False)

            # Positive: single-owner indexed ref struct (1-level borrow, &IndexedNames methods,
            # sub-slicing, and returning IndexedNames with zero copying).
            indexed_ok = self._assert_check_ok(
                "07_indexed_names_ok",
                """module main;
import std::string::String;
import std::string::StringView;

struct NameSpan {
    start: usize;
    end: usize;
}

ref struct IndexedNames {
    text: StringView;
    spans: Slice<NameSpan>;
}

fn IndexedNames.count(): usize {
    return self.spans.len();
}

fn IndexedNames.name_at(i: usize): StringView from self {
    let sp = self.spans[i];
    return self.text.slice(sp.start, sp.end);
}

fn IndexedNames.sub(lo: usize, hi: usize): IndexedNames from self {
    return IndexedNames {
        text: self.text,
        spans: self.spans[lo..hi],
    };
}

fn make_indexed(text: StringView, spans: Slice<NameSpan>): IndexedNames {
    return IndexedNames {
        text: text,
        spans: spans,
    };
}

fn same_text(a: StringView, b: StringView): bool {
    return a.byte_len() == b.byte_len() && a.starts_with(b);
}

fn main(): i32 {
    let buf = String::from("alpha,beta,gamma");
    let spans: NameSpan[3] = [
        NameSpan { start: 0, end: 5 },
        NameSpan { start: 6, end: 10 },
        NameSpan { start: 11, end: 16 },
    ];
    let names = make_indexed(buf.view(), &spans);
    assert(names.count() == 3);
    assert(same_text(names.name_at(0), "alpha"));
    assert(same_text(names.name_at(1), "beta"));
    assert(same_text(names.name_at(2), "gamma"));

    let tail = names.sub(1, 3);
    assert(tail.count() == 2);
    assert(same_text(tail.name_at(0), "beta"));
    assert(same_text(tail.name_at(1), "gamma"));
    return 0;
}
""",
            )
            self._build_and_run(indexed_ok, release=False)
            self._build_and_run(indexed_ok, release=True)

        def test_10a_to_10c_frame_graph_callback_trials(self) -> None:
            # 10A: Owned callback `own FnOnce(&mut FrameCtx): void`
            owned_cb_ok = self._assert_check_ok(
                "10a_owned_fnonce_ok",
                """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;

static DROPS: Atomic<u32> = Atomic::new(0);

struct PassId {
    id: u32;
}

drop fn PassId(self: &mut PassId) {
    DROPS.fetch_add_wrapping(1);
}

struct FrameCtx {
    sum: u32;
    ran: u32;
}

struct PassOwned {
    culled: bool;
    cb: own FnOnce(&mut FrameCtx): void;
}

fn static_bump(ctx: &mut FrameCtx) {
    ctx.sum += 100;
    ctx.ran += 1;
}

fn add_owned_pass(passes: &mut ArrayList<PassOwned>, raw_id: u32, culled: bool) {
    let pid = PassId { id: raw_id };
    let cb: own FnOnce(&mut FrameCtx): void = new fn [move pid](ctx: &mut FrameCtx): void {
        ctx.sum += pid.id;
        ctx.ran += 1;
    };
    passes.push(PassOwned { culled: culled, cb: move cb });
}

fn add_static_pass(passes: &mut ArrayList<PassOwned>, culled: bool) {
    let cb: own FnOnce(&mut FrameCtx): void = new fn(ctx: &mut FrameCtx): void {
        static_bump(ctx);
    };
    passes.push(PassOwned { culled: culled, cb: move cb });
}

fn run_frame(passes: &mut ArrayList<PassOwned>, ctx: &mut FrameCtx) {
    while (true) {
        if let p = passes.pop() {
            if (!p.culled) {
                let f = move p.cb;
                f(ctx);
            }
            // Culled pass drops without calling; captured PassId must still drop once.
        } else {
            break;
        }
    }
}

fn main(): i32 {
    let d0 = DROPS.load();
    var passes = ArrayList<PassOwned>::new();
    var ctx = FrameCtx { sum: 0, ran: 0 };

    // Normal + culled + static pass
    add_owned_pass(&mut passes, 10, false);
    add_owned_pass(&mut passes, 20, true);
    add_owned_pass(&mut passes, 30, false);
    add_static_pass(&mut passes, false);
    run_frame(&mut passes, &mut ctx);
    assert(ctx.ran == 3);
    assert(ctx.sum == 140);
    assert(DROPS.load() - d0 == 3);

    // Cancelled / reset: clear without executing any callbacks
    add_owned_pass(&mut passes, 7, false);
    add_owned_pass(&mut passes, 9, false);
    passes.clear();
    assert(passes.len() == 0);
    assert(ctx.ran == 3);
    assert(DROPS.load() - d0 == 5);
    return 0;
}
""",
            )
            self._build_and_run(owned_cb_ok, release=False)

            # 10A negative: borrowing a capture inside `new fn` must be rejected
            self._assert_check_err(
                "10a_new_fn_borrow_capture_err",
                """module main;
struct FrameCtx {
    sum: u32;
}
fn make_bad(x: &u32): own FnOnce(&mut FrameCtx): void {
    return new fn(ctx: &mut FrameCtx): void {
        ctx.sum += *x;
    };
}
fn main() {}
""",
                codes={"E0102", "E0207"},
            )

            # 10B: Pass data + capture-free fn pointer + short &mut FrameCtx borrow
            data_fn_ok = self._assert_check_ok(
                "10b_pass_data_fn_ptr_ok",
                """module main;
import std::collection::ArrayList;

struct FrameCtx {
    slots: u32[4];
    executed: u32;
}

struct Pass {
    source: u32;
    dest: u32;
    scale: u32;
    culled: bool;
    run: fn(&mut FrameCtx, u32, u32, u32): void;
}

struct Graph {
    passes: ArrayList<Pass>;
}

fn draw(ctx: &mut FrameCtx, source: u32, dest: u32, scale: u32) {
    ctx.slots[dest as usize] = ctx.slots[source as usize] * scale;
    ctx.executed += 1;
}

fn helper(graph: &mut Graph, source: u32, dest: u32, scale: u32, culled: bool) {
    graph.passes.push(Pass {
        source: source,
        dest: dest,
        scale: scale,
        culled: culled,
        run: draw,
    });
}

fn execute_graph(graph: &mut Graph, ctx: &mut FrameCtx) {
    for (var i: usize = 0; i < graph.passes.len(); i += 1) {
        let p = &graph.passes[i];
        if (!p.culled) {
            let f = p.run;
            f(ctx, p.source, p.dest, p.scale);
        }
    }
}

fn main(): i32 {
    var graph = Graph { passes: ArrayList<Pass>::new() };
    var ctx = FrameCtx { slots: [2, 0, 0, 0], executed: 0 };

    // Warmup frame
    helper(&mut graph, 0, 1, 3, false);
    helper(&mut graph, 1, 2, 4, false);
    helper(&mut graph, 2, 3, 5, true);
    execute_graph(&mut graph, &mut ctx);
    assert(ctx.slots[1] == 6);
    assert(ctx.slots[2] == 24);
    assert(ctx.slots[3] == 0);
    assert(ctx.executed == 2);
    let warm_cap = graph.passes.capacity();
    assert(warm_cap >= 3);

    // Subsequent frames reuse capacity (0 new allocations after warmup)
    for (var frame: u32 = 0; frame < 5; frame += 1) {
        graph.passes.clear();
        ctx.slots[0] = frame + 1;
        ctx.slots[3] = 0;
        ctx.executed = 0;
        helper(&mut graph, 0, 1, 2, false);
        helper(&mut graph, 1, 2, 3, false);
        execute_graph(&mut graph, &mut ctx);
        assert(ctx.slots[2] == (frame + 1) * 6);
        assert(ctx.executed == 2);
        assert(graph.passes.capacity() == warm_cap);
    }

    // Reset lifecycle
    graph.passes.clear();
    assert(graph.passes.len() == 0);
    assert(graph.passes.capacity() == warm_cap);
    return 0;
}
""",
            )
            self._build_and_run(data_fn_ok, release=False)
            self._build_and_run(data_fn_ok, release=True)

            # 10C positive: inline owner-local borrowing closure (`a_owner_makes_closure` shape)
            borrow_local_ok = self._assert_check_ok(
                "10c_owner_makes_closure_ok",
                """module main;

fn apply(cb: &Fn(&mut u32): void, acc: &mut u32) {
    cb(acc);
}

fn main(): i32 {
    let bias: u32 = 7;
    var acc: u32 = 5;
    let cb = fn(out: &mut u32) {
        *out += bias;
    };
    let view: &Fn(&mut u32): void = &cb;
    apply(view, &mut acc);
    assert(acc == 12);
    return 0;
}
""",
            )
            self._build_and_run(borrow_local_ok, release=False)

            # 10C negative: helper storing closure borrowing param into `graph: &mut Graph` (`c_fr197_helper_arena` shape)
            self._assert_check_err(
                "10c_fr197_helper_arena_err",
                """module main;
import std::memory::AllocRef;
import std::memory::arena::{Arena, ArenaList};

fn register_pass(arena: &Arena, graph: &mut ArenaList<&Fn(&mut u32): void>, scale: &u32) {
    let cb = arena.create(fn [move scale](out: &mut u32) {
        *out += *scale;
    });
    graph.push(move cb);
}

fn main() {}
""",
                codes={"E0204"},
            )

        def test_11a_to_11c_module_cycles_and_method_placement(self) -> None:
            # 11A: Acyclic 3-module split (query_input -> query -> world, plus main)
            base = "m11a"
            self._write(
                f"{base}/query_input.agni",
                """module query_input;

pub struct QuerySpec {
    pub factor: u32;
}

pub fn make_spec(f: u32): QuerySpec {
    return QuerySpec { factor: f };
}
""",
            )
            query_path = self._write(
                f"{base}/query.agni",
                """module query;
import query_input;

pub fn eval_query(base: u32, spec: &query_input::QuerySpec): u32 {
    return base * spec.factor;
}
""",
            )
            self._write(
                f"{base}/world.agni",
                """module world;
import query_input;
import query;

pub struct World {
    pub seed: u32;
}

pub ref struct Prepared {
    pub val: &u32;
    pub spec: query_input::QuerySpec;
}

pub fn World.prepare(factor: u32): Prepared from self {
    return Prepared {
        val: &self.seed,
        spec: query_input::make_spec(factor),
    };
}

pub fn run_prepared(p: &Prepared): u32 {
    return query::eval_query(*p.val, &p.spec);
}
""",
            )
            main_path = self._write(
                f"{base}/main.agni",
                """module main;
import world;

fn main(): i32 {
    let w = world::World { seed: 6 };
    let p = w.prepare(7);
    assert(world::run_prepared(&p) == 42);
    return 0;
}
""",
            )
            warm_cache = self.tmp / "m11a-cache"
            self._build_and_run(main_path, release=False, suffix="_v1", cache_dir=warm_cache)

            # Warm rebuild after editing query.agni body (passes)
            query_path.write_text(
                """module query;
import query_input;

pub fn eval_query(base: u32, spec: &query_input::QuerySpec): u32 {
    return base * spec.factor + 1;
}
""",
                encoding="utf-8",
            )
            main_path.write_text(
                """module main;
import world;

fn main(): i32 {
    let w = world::World { seed: 6 };
    let p = w.prepare(7);
    assert(world::run_prepared(&p) == 43);
    return 0;
}
""",
                encoding="utf-8",
            )
            self._build_and_run(main_path, release=False, suffix="_v2", cache_dir=warm_cache)

            # Warm check after changing exported type in query_input.agni (catches mismatch)
            self._write(
                f"{base}/query_input.agni",
                """module query_input;
import std::string::StringView;

pub struct QuerySpec {
    pub factor: StringView;
}

pub fn make_spec(f: u32): QuerySpec {
    return QuerySpec { factor: "changed" };
}
""",
            )
            res, data = self._check_json(main_path, "--cache-root", str(warm_cache))
            self._assert_diags("m11a_exported_type_change", res, data)

            # 11B: Direct 2-module import cycle (a <-> b) rejected with E0901
            cyc = "m11b"
            self._write(
                f"{cyc}/a.agni",
                """module a;
import b;
pub fn fa(): i32 { return b::fb(); }
""",
            )
            self._write(
                f"{cyc}/b.agni",
                """module b;
import a;
pub fn fb(): i32 { return a::fa(); }
""",
            )
            cyc_main = self._write(
                f"{cyc}/main.agni",
                """module main;
import a;
fn main(): i32 { return a::fa(); }
""",
            )
            res, data = self._check_json(cyc_main)
            self._assert_diags("11b_direct_import_cycle", res, data, codes={"E0901"})

            # 11C negative: out-of-module inherent method rejected
            m11c_bad = "m11c_bad"
            self._write(
                f"{m11c_bad}/other.agni",
                """module other;
pub struct Thing {
    pub v: u32;
}
""",
            )
            bad_main = self._write(
                f"{m11c_bad}/main.agni",
                """module main;
import other;

pub fn other::Thing.extra(): u32 {
    return self.v + 1;
}

fn main(): i32 {
    let t = other::Thing { v: 1 };
    assert(t.extra() == 2);
    return 0;
}
""",
            )
            res, data = self._check_json(bad_main)
            self._assert_diags("11c_foreign_inherent_method", res, data, codes={"E0003", "E0415", "E0102"})

            # 11C positive: legal statement interface conformance in interface's module
            m11c_ok = "m11c_ok"
            self._write(
                f"{m11c_ok}/other.agni",
                """module other;
pub struct Thing {
    pub v: u32;
}
""",
            )
            ok_main = self._write(
                f"{m11c_ok}/main.agni",
                """module main;
import other;

pub interface LocalIface {
    fn extra(): u32;
}

other::Thing impl LocalIface;

pub fn other::Thing.extra(): u32 {
    return self.v + 10;
}

fn call_iface<T: LocalIface>(x: &T): u32 {
    return x.extra();
}

fn main(): i32 {
    let t = other::Thing { v: 32 };
    assert(t.extra() == 42);
    assert(call_iface(&t) == 42);
    return 0;
}
""",
            )
            self._build_and_run(ok_main, release=False)

        def test_15a_to_15d_returned_view_input_dependency(self) -> None:
            # 15A + 15B: scalar-by-value extraction & explicit `from a` narrowing
            pos_src = self._assert_check_ok(
                "15ab_returned_view_ok",
                """module main;
import std::string::StringView;

struct Item {
    code: u32;
    count: u32;
}

// 15A: scalar by value -> returned static StringView has no borrow on Item
fn label_for(code: u32): StringView {
    if (code == 1) {
        return "one";
    }
    return "other";
}

// 15B: explicit `from a` narrowing (FR-383 control)
fn pick(a: &u32, b: &u32): &u32 from a {
    discard b;
    return a;
}

fn main(): i32 {
    // 15A: mutate original struct immediately while returned StringView is still live
    var item = Item { code: 1, count: 10 };
    let label = label_for(item.code);
    item.code = 2;
    item.count = 99;
    assert(label.byte_len() == 3 && label.starts_with("one"));
    assert(item.code == 2 && item.count == 99);

    // 15B: mutate b while returned &u32 (from a) is still live
    let a: u32 = 42;
    var b: u32 = 1;
    let r = pick(&a, &b);
    b = 9;
    assert(*r == 42);
    assert(b == 9);
    return 0;
}
""",
            )
            self._build_and_run(pos_src, release=False)

            # 15C: conservative union without `from` keeps `b` borrowed
            self._assert_check_err(
                "15c_default_union_keeps_b_borrowed",
                """module main;

fn pick_default(a: &u32, b: &u32): &u32 {
    return a;
}

fn main(): u32 {
    let a: u32 = 10;
    var b: u32 = 20;
    let r = pick_default(&a, &b);
    b = 30;
    return *r;
}
""",
                codes={"E0202"},
            )

            # 15D: method without `from` defaults to `self`
            self._assert_check_err(
                "15d_method_default_self_borrow",
                """module main;

struct Holder {
    val: u32;
}

fn Holder.peek(other: &u32): &u32 {
    discard other;
    return &self.val;
}

fn main(): u32 {
    var h = Holder { val: 7 };
    let other: u32 = 9;
    let r = h.peek(&other);
    h.val = 12;
    return *r;
}
""",
                codes={"E0202"},
            )

        def test_16a_to_16c_lending_function_pointers(self) -> None:
            # 16A/16B: direct match enum-tag dispatch returning &u32 + generic static dispatch
            pos_src = self._assert_check_ok(
                "16ab_enum_and_generic_dispatch_ok",
                """module main;

struct BoxVal {
    x: u32;
    y: u32;
}

enum Field {
    x,
    y,
}

fn pick_field(b: &BoxVal, which: Field): &u32 from b {
    return match which {
        .x => &b.x,
        .y => &b.y,
    };
}

interface Getter {
    fn get(b: &BoxVal): &u32 from b;
}

struct GetX: Getter {}
struct GetY: Getter {}

fn GetX.get(b: &BoxVal): &u32 from b {
    return &b.x;
}

fn GetY.get(b: &BoxVal): &u32 from b {
    return &b.y;
}

fn fetch_generic<G: Getter>(g: &G, b: &BoxVal): &u32 from b {
    return g.get(b);
}

fn main(): i32 {
    let b = BoxVal { x: 11, y: 31 };
    let rx = pick_field(&b, Field::x);
    let ry = pick_field(&b, Field::y);
    assert(*rx + *ry == 42);

    let gx = GetX {};
    let gy = GetY {};
    let grx = fetch_generic(&gx, &b);
    let gry = fetch_generic(&gy, &b);
    assert(*grx == 11 && *gry == 31);
    return 0;
}
""",
            )
            self._build_and_run(pos_src, release=False)

            # 16C: lending function pointer type `fn(&Box): &u32` rejected cleanly
            self._assert_check_err(
                "16c_lending_fn_ptr_err",
                """module main;

struct BoxVal {
    x: u32;
}

type LendingFn = fn(&BoxVal): &u32;

fn main() {}
""",
                codes={"E0901", "E0102"},
            )

    return [("KilnBatch6BorrowTests", KilnBatch6BorrowTests)]


def _section_const_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set E (FR-464, FR-90, FR-94, FR-92, FR-697)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6ConstTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-const-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _check_manifest_json(
            self,
            manifest: Path,
            *extra: str,
        ) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", "--manifest-path", str(manifest), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_json(
            self,
            src: Path,
            exe: Path,
            cache_dir: Path,
            *extra: str,
        ) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(
                ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra]
            )
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
            cache_dir: Path | None = None,
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            cache = cache_dir or (self.tmp / f"cache-{mode}")
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        @staticmethod
        def _diag_text(diag: dict) -> str:
            parts: list[str] = []
            for key in ("message", "help", "note"):
                val = diag.get(key)
                if isinstance(val, str):
                    parts.append(val)
            for key in ("notes", "helps", "hints", "suggestions"):
                items = diag.get(key)
                if isinstance(items, list):
                    for item in items:
                        if isinstance(item, str):
                            parts.append(item)
                        elif isinstance(item, dict):
                            for sub in ("message", "text", "replacement"):
                                if isinstance(item.get(sub), str):
                                    parts.append(item[sub])
            for rel in diag.get("related") or []:
                if isinstance(rel, dict) and isinstance(rel.get("message"), str):
                    parts.append(rel["message"])
            return "\n".join(parts)

        def _assert_check_ok(self, name: str, code: str) -> Path:
            src = self._write(f"{name}.agni", code)
            res, _ = self._check_json(src)
            self.assertEqual(
                res.returncode,
                0,
                msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
            )
            return src

        def _assert_diags(
            self,
            label: str,
            res: subprocess.CompletedProcess[str],
            data: dict,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            self.assertNotEqual(
                res.returncode,
                0,
                msg=f"{label} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
            )
            diags = data.get("diagnostics") or []
            self.assertTrue(diags, msg=f"{label} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
            got_codes = {d.get("code") for d in diags if d.get("code")}
            if codes is not None:
                self.assertTrue(
                    got_codes & codes,
                    msg=f"{label}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
                )
                matching = [d for d in diags if d.get("code") in codes]
            else:
                matching = diags
            combined = "\n".join(
                part
                for d in matching
                for part in (
                    d.get("message", ""),
                    " ".join(
                        n if isinstance(n, str) else (n.get("message", "") if isinstance(n, dict) else "")
                        for n in (d.get("notes") or [])
                    ),
                    " ".join(
                        r.get("message", "") for r in (d.get("related") or []) if isinstance(r, dict)
                    ),
                    self._diag_text(d),
                )
                if part
            )
            for needle in contains:
                self.assertIn(needle, combined, msg=f"{label}: missing {needle!r} in:\n{combined}")
            combined_lower = combined.lower()
            for bad in forbid_ci:
                self.assertNotIn(bad.lower(), combined_lower, msg=f"{label}: unexpected {bad!r} in:\n{combined}")
            return matching

        def _assert_check_err(
            self,
            name: str,
            code: str,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            src = self._write(f"{name}.agni", code)
            res, data = self._check_json(src)
            return self._assert_diags(
                f"check:{name}",
                res,
                data,
                codes=codes,
                contains=contains,
                forbid_ci=forbid_ci,
            )

        def _assert_build_err(
            self,
            name: str,
            src: Path,
            *,
            release: bool = False,
            cache_dir: Path | None = None,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{name}_{mode}{EXE}"
            cache = cache_dir or (self.tmp / f"cache-{name}-{mode}")
            extra = ("--release",) if release else ()
            res, data = self._build_json(src, exe, cache, *extra)
            return self._assert_diags(
                f"build({mode}):{name}",
                res,
                data,
                codes=codes,
                contains=contains,
                forbid_ci=forbid_ci,
            )

        # --- Topic 04 / FR-464: Empty collection defaults prototype boundary (04A-04D) ---

        def test_04_empty_collection_defaults_prototype_boundary(self) -> None:
            # 04A/04B: explicit factory creating independent empty ArrayList<String> and String,
            # plus ZST, aligned (@layout::align(32)), and destructor-bearing element ArrayLists
            # matching direct ArrayList::new() capacity/growth/drop behavior in Debug and Release.
            code_ok = """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::string::String;

static DROPS: Atomic<u32> = Atomic::new(0);

struct Unit {}

@layout::align(32)
struct Aligned {
    v: u64;
}

struct DropElem {
    id: i32;
}
drop fn DropElem(self: &mut DropElem) {
    DROPS.fetch_add_wrapping(1);
}

struct Item {
    tags: ArrayList<String>;
    title: String;
    units: ArrayList<Unit>;
    aligned: ArrayList<Aligned>;
    tracked: ArrayList<DropElem>;
}

fn Item::new(): Item {
    return Item {
        tags: ArrayList<String>::new(),
        title: String::new(),
        units: ArrayList<Unit>::new(),
        aligned: ArrayList<Aligned>::new(),
        tracked: ArrayList<DropElem>::new(),
    };
}

fn main() {
    var a = Item::new();
    let b = Item::new();
    var direct_units = ArrayList<Unit>::new();
    var direct_aligned = ArrayList<Aligned>::new();
    var direct_tracked = ArrayList<DropElem>::new();

    assert(a.tags.len() == 0 && a.tags.capacity() == 0);
    assert(a.title.len() == 0 && a.title.capacity() == 0);
    assert(b.tags.len() == 0 && b.tags.capacity() == 0);
    assert(b.title.len() == 0 && b.title.capacity() == 0);
    assert(a.units.capacity() == direct_units.capacity());
    assert(a.aligned.capacity() == direct_aligned.capacity());
    assert(a.tracked.capacity() == direct_tracked.capacity());

    a.tags.push(String::from("one"));
    a.title.push_str("hello");
    assert(a.tags.len() == 1 && a.tags.capacity() > 0);
    assert(a.title.len() == 5 && a.title.capacity() > 0);
    assert(b.tags.len() == 0 && b.tags.capacity() == 0);
    assert(b.title.len() == 0 && b.title.capacity() == 0);

    var i: usize = 0;
    while (i < 10) {
        a.units.push(Unit {});
        direct_units.push(Unit {});
        a.aligned.push(Aligned { v: i as u64 });
        direct_aligned.push(Aligned { v: i as u64 });
        i += 1;
    }
    assert(a.units.len() == direct_units.len());
    assert(a.units.capacity() == direct_units.capacity());
    assert(a.aligned.len() == direct_aligned.len());
    assert(a.aligned.capacity() == direct_aligned.capacity());
    assert(a.aligned.as_slice()[9].v == 9);

    let before = DROPS.load();
    {
        var item_drops = Item::new();
        item_drops.tracked.push(DropElem { id: 1 });
        item_drops.tracked.push(DropElem { id: 2 });
        item_drops.tracked.push(DropElem { id: 3 });
        assert(item_drops.tracked.len() == 3);
        assert(item_drops.tracked.capacity() > 0);
    }
    let item_drop_delta = DROPS.load() - before;

    let before_direct = DROPS.load();
    {
        direct_tracked.push(DropElem { id: 1 });
        direct_tracked.push(DropElem { id: 2 });
        direct_tracked.push(DropElem { id: 3 });
        assert(direct_tracked.len() == 3);
        assert(direct_tracked.capacity() > 0);
    }
    assert(item_drop_delta == 3);
    assert(direct_tracked.len() == 3);
    assert(DROPS.load() == before_direct);
}
"""
            src_ok = self._assert_check_ok("t04_factory_ok", code_ok)
            self._build_and_run(src_ok, release=False)
            self._build_and_run(src_ok, release=True)

            # 04C: reject collection constructor calls as struct field defaults.
            for label, decl in (
                (
                    "arraylist_default",
                    """import std::collection::ArrayList;
import std::string::String;
struct Bad {
    tags: ArrayList<String> = ArrayList<String>::new();
}
""",
                ),
                (
                    "string_default",
                    """import std::string::String;
struct Bad {
    title: String = String::new();
}
""",
                ),
                (
                    "hashmap_default",
                    """import std::collection::hash_map::Map as HashMap;
struct Bad {
    map: HashMap<u32, u32> = HashMap<u32, u32>::new();
}
""",
                ),
            ):
                self._assert_check_err(
                    f"t04c_{label}",
                    f"module main;\n{decl}fn main() {{}}\n",
                    forbid_ci=("internal error", "assertion failed", "panic"),
                )

            # 04D: inline empty record parameter default remains rejected (Topic 12 survives).
            self._assert_check_err(
                "t04d_inline_empty_param_default",
                """module main;
struct Limits {
    max: u32 = 1;
}
fn open(x: Limits = {}) {
    discard x;
}
fn main() {}
""",
            )

        # --- Topic 06.1 / FR-90: Wire schema validation and incremental invalidation ---

        def test_06a_wire_schema_validation_and_incremental(self) -> None:
            # b1_bound_ok: concrete scalar bound associated constant
            code_scalar = """module main;
interface Wire {
    const MAX_BITS: u64;
}
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

fn check<T: Wire>() {
    static_assert(T::MAX_BITS <= 112, "packet exceeds its wire budget");
}

fn main() {
    check<u32>();
}
"""
            src_scalar = self._assert_check_ok("t06a_b1_bound_ok", code_scalar)
            self._build_and_run(src_scalar, release=False)

            wire_prelude = """import std::meta;

interface Wire {
    const MAX_BITS: u64;
}
bool impl Wire;
const bool::MAX_BITS: u64 = 1;
u16 impl Wire;
const u16::MAX_BITS: u64 = 16;
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

const fn record_max_bits<T: meta::Record>(): u64 {
    var bits: u64 = 0;
    const for <F: Wire> (_f in meta::fields<T>()) {
        bits += F::MAX_BITS;
    }
    return bits;
}

fn check<T: meta::Record>() {
    static_assert(record_max_bits<T>() <= 112, "packet exceeds its wire budget");
}
"""
            # Exact 112-bit nested record: Header (u16, 16) + 3 x u32 (96) = 112 bits -> PASSES.
            code_112 = f"""module main;
    {wire_prelude}
    struct Header: Wire {{
        tag: u16;
    }}
    const Header::MAX_BITS: u64 = 16;

    struct Packet112 {{
        hdr: Header;
        a: u32;
        b: u32;
        c: u32;
    }}

    fn main() {{
        check<Packet112>();
    }}
    """
            src_112 = self._assert_check_ok("t06a_packet_112_ok", code_112)
            self._build_and_run(src_112, release=False)

            # Adding bool (1 bit) -> 113 bits -> FAILS with E0835 identifying instantiation.
            code_113 = f"""module main;
    {wire_prelude}
    struct Header: Wire {{
        tag: u16;
    }}
    const Header::MAX_BITS: u64 = 16;

    struct Packet113 {{
        hdr: Header;
        a: u32;
        b: u32;
        c: u32;
        flag: bool;
    }}

    fn main() {{
        check<Packet113>();
    }}
    """
            self._assert_check_err(
                "t06a_packet_113_err",
                code_113,
                codes={"E0835"},
                contains=("Packet113",),
            )

            # Direct static_assert(F::MAX_BITS <= 32, "field too wide") inside const for.
            def _direct_field_assert(extra_field: str) -> str:
                return f"""module main;
    import std::meta;

    interface Wire {{
        const MAX_BITS: u64;
    }}
    u16 impl Wire;
    const u16::MAX_BITS: u64 = 16;
    u32 impl Wire;
    const u32::MAX_BITS: u64 = 32;
    u64 impl Wire;
    const u64::MAX_BITS: u64 = 64;

    fn check_fields<T: meta::Record>() {{
        const for <F: Wire> (_f in meta::fields<T>()) {{
            static_assert(F::MAX_BITS <= 32, "field too wide");
        }}
    }}

    struct Rec {{
        tag: u16;
        val: u32;
        {extra_field}
    }}

    fn main() {{
        check_fields<Rec>();
    }}
    """

            src_fields_ok = self._assert_check_ok("t06a_const_for_field_ok", _direct_field_assert(""))
            self._build_and_run(src_fields_ok, release=False)
            self._assert_check_err(
                "t06a_const_for_field_err",
                _direct_field_assert("wide: u64;"),
                codes={"E0835"},
                contains=("field too wide",),
            )

            # Overflowing repeated field: count * bound exceeding u64::MAX -> E0835 in Debug and Release.
            code_overflow = """module main;
interface Wire {
    const MAX_BITS: u64;
}
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

const fn repeated_bits(count: u64, unit_bits: u64): u64 {
    return count * unit_bits;
}

fn check_repeated<T: Wire, const COUNT: u64>() {
    static_assert(repeated_bits(COUNT, T::MAX_BITS) <= 112, "repeated field exceeds budget");
}

fn main() {
    check_repeated<u32, 1000000000000000000>();
}
"""
            src_overflow = self._write("t06a_overflow.agni", code_overflow)
            self._assert_build_err("t06a_overflow", src_overflow, release=False, codes={"E0835"})
            self._assert_build_err("t06a_overflow", src_overflow, release=True, codes={"E0835"})

            # w5_set_in_const_for check-vs-build parity.
            def _set_code(bad_extra_field: str) -> str:
                return f"""module main;
    {wire_prelude}
    struct Good {{
        tag: u16;
        a: u32;
        b: u32;
        c: u32;
    }}

    struct Bad {{
        tag: u16;
        a: u32;
        b: u32;
        c: u32;
        {bad_extra_field}
    }}

    struct Set {{
        good: Good;
        bad: Bad;
    }}

    fn create<S: meta::Record>() {{
        const for <M: meta::Record> (_m in meta::fields<S>()) {{
            check<M>();
        }}
    }}

    fn main() {{
        create<Set>();
    }}
    """

            src_set_bad = self._write("t06a_w5_set_bad.agni", _set_code("flag: bool;"))
            res_chk, data_chk = self._check_json(src_set_bad)
            self._assert_diags("w5_set_bad:check", res_chk, data_chk, codes={"E0835"})
            self._assert_build_err("t06a_w5_set_bad", src_set_bad, release=False, codes={"E0835"})

            src_set_ok = self._assert_check_ok("t06a_w5_set_ok", _set_code(""))
            self._build_and_run(src_set_ok, release=False)

            # Incremental warm-build invalidation across modules.
            inc_cache = self.tmp / "inc-wire-cache"
            schema_path = self._write(
                "inc_wire/schema.agni",
                """module schema;

pub interface Wire {
    const MAX_BITS: u64;
}

u16 impl Wire;
const u16::MAX_BITS: u64 = 16;
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

pub struct Field: Wire {
    pub v: u32;
}
pub const Field::MAX_BITS: u64 = 32;
""",
            )
            inc_main = self._write(
                "inc_wire/main.agni",
                """module main;
import std::meta;
import schema;

const fn record_max_bits<T: meta::Record>(): u64 {
    var bits: u64 = 0;
    const for <F: schema::Wire> (_f in meta::fields<T>()) {
        bits += F::MAX_BITS;
    }
    return bits;
}

fn check<T: meta::Record>() {
    static_assert(record_max_bits<T>() <= 112, "packet exceeds its wire budget");
}

struct Packet {
    tag: u16;
    f: schema::Field;
    a: u32;
    b: u32;
}

fn main() {
    check<Packet>();
}
""",
            )
            res_clean_chk, _ = self._check_json(inc_main, "--cache-root", str(inc_cache))
            self.assertEqual(
                res_clean_chk.returncode,
                0,
                msg=f"incremental clean check failed:\n{res_clean_chk.stdout}\n{res_clean_chk.stderr}",
            )
            self._build_and_run(inc_main, release=False, suffix="_inc_clean", cache_dir=inc_cache)

            # Edit MAX_BITS 32 -> 33 => 113 bits -> warm check and warm build MUST fail with E0835.
            orig_schema = schema_path.read_text(encoding="utf-8")
            schema_path.write_text(
                orig_schema.replace("= 32;\n", "= 33;\n")
                if "pub const Field::MAX_BITS: u64 = 32;" not in orig_schema
                else orig_schema.replace(
                    "pub const Field::MAX_BITS: u64 = 32;",
                    "pub const Field::MAX_BITS: u64 = 33;",
                ),
                encoding="utf-8",
            )
            res_warm_chk, data_warm_chk = self._check_json(inc_main, "--cache-root", str(inc_cache))
            self._assert_diags("inc_wire_warm_check", res_warm_chk, data_warm_chk, codes={"E0835"})
            self._assert_build_err(
                "inc_wire_warm_build",
                inc_main,
                release=False,
                cache_dir=inc_cache,
                codes={"E0835"},
            )

            # Restore 32 -> warm build PASSES again.
            schema_path.write_text(orig_schema, encoding="utf-8")
            self._build_and_run(inc_main, release=False, suffix="_inc_restored", cache_dir=inc_cache)

        # --- Topic 06.2 / FR-94: Checked wire enum conversion ---

        def test_06b_checked_wire_enum_conversion(self) -> None:
            code_ok = """module main;

interface WireEnum {
    fn Self::decode_raw(raw: u8): Self?;
    fn Self::decode_checked(raw: u8): Self? {
        return Self::decode_raw(raw);
    }
}

enum Kind: u8 impl WireEnum {
    alpha = 1,
    beta = 10,
}

fn Kind::decode_raw(raw: u8): Kind? {
    return Kind::from_raw(raw);
}

enum SignedKind: i8 {
    neg = -5,
    pos = 7,
}

fn decode_via_iface<T: WireEnum>(raw: u8): T? {
    return T::decode_checked(raw);
}

fn main() {
    let k1 = decode_via_iface<Kind>(1);
    let k10 = decode_via_iface<Kind>(10);
    let k0 = decode_via_iface<Kind>(0);
    let k2 = decode_via_iface<Kind>(2);

    if let v = k1 {
        assert(v == Kind::alpha);
    } else {
        assert(false);
    }
    if let v = k10 {
        assert(v == Kind::beta);
    } else {
        assert(false);
    }
    assert(k0 == null);
    assert(k2 == null);

    let s_neg = SignedKind::from_raw(-5);
    let s_pos = SignedKind::from_raw(7);
    let s_zero = SignedKind::from_raw(0);
    let s_m1 = SignedKind::from_raw(-1);

    if let v = s_neg {
        assert(v == SignedKind::neg);
    } else {
        assert(false);
    }
    if let v = s_pos {
        assert(v == SignedKind::pos);
    } else {
        assert(false);
    }
    assert(s_zero == null);
    assert(s_m1 == null);
}
"""
            src_ok = self._assert_check_ok("t06b_wire_enum_ok", code_ok)
            self._build_and_run(src_ok, release=False)

            # Negative checks: payload enum and unbacked enum cannot fabricate unchecked raw conversion.
            self._assert_check_err(
                "t06b_payload_enum_from_raw",
                """module main;
enum Payload {
    num { v: u8 },
    empty,
}
fn main() {
    let p = Payload::from_raw(1);
    discard p;
}
""",
            )
            self._assert_check_err(
                "t06b_unbacked_enum_from_raw",
                """module main;
enum Plain {
    a,
    b,
}
fn main() {
    let p = Plain::from_raw(0);
    discard p;
}
""",
            )
            self._assert_check_err(
                "t06b_unchecked_cast_to_backed_enum",
                """module main;
enum Kind: u8 {
    alpha = 1,
    beta = 10,
}
fn main() {
    let k = 1 as Kind;
    discard k;
}
""",
            )

        # --- Topic 06.3 / FR-92: Fixed-array wire wrapper ---

        def test_06c_fixed_array_wire_wrapper(self) -> None:
            code_ok = """module main;

interface Wire {
    const MAX_BITS: u64;
}

struct Vec3Wire: Wire {
    v: f32[3];
}
const Vec3Wire::MAX_BITS: u64 = 96;

fn encoded_array_bits<T: Wire, const N: u64>(): u64 {
    static_assert(T::MAX_BITS * N <= 1024, "encoded array exceeds wire budget");
    return T::MAX_BITS * N;
}

fn main() {
    let w = Vec3Wire { v: [1.0, 2.0, 3.0] };
    assert(w.v[0] == 1.0 && w.v[2] == 3.0);
    assert(encoded_array_bits<Vec3Wire, 1>() == 96);
    assert(encoded_array_bits<Vec3Wire, 4>() == 384);
}
"""
            src_ok = self._assert_check_ok("t06c_vec3_wire_ok", code_ok)
            self._build_and_run(src_ok, release=False)

            code_over = """module main;

interface Wire {
    const MAX_BITS: u64;
}

struct Vec3Wire: Wire {
    v: f32[3];
}
const Vec3Wire::MAX_BITS: u64 = 96;

fn encoded_array_bits<T: Wire, const N: u64>(): u64 {
    static_assert(T::MAX_BITS * N <= 1024, "encoded array exceeds wire budget");
    return T::MAX_BITS * N;
}

fn main() {
    discard encoded_array_bits<Vec3Wire, 11>();
}
"""
            self._assert_check_err("t06c_vec3_wire_over", code_over, codes={"E0835"})

        # --- Re-export vs same-name submodule (submodule wins non-pub imports) ---

        def test_fr697_reexport_vs_same_name_submodule(self) -> None:
            ws = self.tmp / "fr697_ws"
            app = ws / "app"
            dep = app / "dep"
            dep2 = app / "dep2"

            self._write(
                "fr697_ws/app/dep/agni.toml",
                '[package]\nname = "dep"\nversion = "0.1.0"\n',
            )
            self._write(
                "fr697_ws/app/dep/src/lib.agni",
                "module lib;\npub import reach::reach;\n",
            )
            self._write(
                "fr697_ws/app/dep/src/reach.agni",
                "module reach;\npub fn reach(): i32 { return 1; }\npub fn helper(): i32 { return 2; }\n",
            )

            self._write(
                "fr697_ws/app/dep2/agni.toml",
                '[package]\nname = "dep2"\nversion = "0.1.0"\n',
            )
            self._write(
                "fr697_ws/app/dep2/src/lib.agni",
                "module lib;\n",
            )
            self._write(
                "fr697_ws/app/dep2/src/sub.agni",
                "module sub;\npub fn val(): i32 { return 7; }\n",
            )

            manifest = self._write(
                "fr697_ws/app/agni.toml",
                '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n\n'
                '[dependencies]\ndep = { path = "dep" }\ndep2 = { path = "dep2" }\n',
            )
            main_path = self._write("fr697_ws/app/src/main.agni", "module main;\nfn main() {}\n")

            fetch = self._run(["fetch", "--manifest-path", str(manifest)], cwd=app)
            self.assertEqual(
                fetch.returncode,
                0,
                msg=f"agni fetch failed:\n{fetch.stdout}\n{fetch.stderr}",
            )

            cases = (
                (
                    "grouped_and_explicit_member",
                    """module main;
import dep::{reach};
import dep::reach::helper;

fn main() {
    assert(reach::reach() == 1 && helper() == 2);
}
""",
                ),
                (
                    "submodule_member_calls",
                    """module main;
import dep::reach;

fn main() {
    assert(reach::reach() == 1 && reach::helper() == 2);
}
""",
                ),
                (
                    "unexported_submodule_import",
                    """module main;
import dep2::sub;

fn main() {
    assert(sub::val() == 7);
}
""",
                ),
            )

            for label, main_code in cases:
                main_path.parent.mkdir(parents=True, exist_ok=True)
                main_path.write_text(main_code, encoding="utf-8")

                chk, _ = self._check_manifest_json(manifest)
                self.assertEqual(
                    chk.returncode,
                    0,
                    msg=f"{label} check failed:\n{chk.stdout}\n{chk.stderr}",
                )

                exe = self.tmp / f"fr697_{label}{EXE}"
                bld = self._run(["build", "--manifest-path", str(manifest), "-o", str(exe)])
                self.assertEqual(
                    bld.returncode,
                    0,
                    msg=f"{label} build failed:\n{bld.stdout}\n{bld.stderr}",
                )

                run = subprocess.run(
                    [str(exe)],
                    cwd=self.tmp,
                    env=self.env,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=60,
                )
                self.assertEqual(
                    run.returncode,
                    0,
                    msg=f"{label} run exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
                )

            main_path.write_text(
                "module main;\nimport dep::reach;\nfn main() { assert(reach() == 1); }\n",
                encoding="utf-8",
            )
            chk_neg, data_neg = self._check_manifest_json(manifest)
            report_neg = (
                json.loads(data_neg["compiler_report_json"])
                if isinstance(data_neg.get("compiler_report_json"), str)
                else data_neg
            )
            self._assert_diags("plain_call_refused_as_module", chk_neg, report_neg, codes={"E0100"})

        # --- Submodule vs same-name parent export import resolution ---

        def _run_import_case(
            self,
            name: str,
            files: dict[str, str],
            *,
            run_binary: bool = True,
            expect_err_codes: set[str] | None = None,
        ) -> None:
            base = f"submod_import/{name}"
            self._write(
                f"{base}/agni.toml",
                '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            )
            main_path: Path | None = None
            for rel, code in files.items():
                written = self._write(f"{base}/src/{rel}.agni", code)
                if rel == "main":
                    main_path = written
            assert main_path is not None

            chk, data = self._check_json(main_path)
            if expect_err_codes is not None:
                self._assert_diags(name, chk, data, codes=expect_err_codes)
                return
            self.assertEqual(
                chk.returncode,
                0,
                msg=f"{name} check failed:\n{chk.stdout}\n{chk.stderr}\n{data}",
            )
            if run_binary:
                self._build_and_run(
                    main_path,
                    release=False,
                    suffix=f"_{name}",
                    cache_dir=self.tmp / f"cache_{name}",
                )

        def test_submodule_vs_parent_export_imports(self) -> None:
            parent = "module kdf;\npub fn mix(x: i32): i32 { return x; }\n"
            child = (
                "module kdf::mix;\n"
                "pub fn mix(x: i32): i32 { return x + 1; }\n"
                "pub fn other(x: i32): i32 { return x + 2; }\n"
            )
            reexport = "module kdf;\npub import kdf::deep::mix;\n"
            deep = "module kdf::deep;\npub fn mix(x: i32): i32 { return x + 5; }\n"
            typed = (
                "module kdf;\n"
                "pub struct mix: Copy { v: i32; }\n"
                "pub fn mix::two(x: i32): i32 { return x + 7; }\n"
            )
            child_two = "module kdf::mix;\npub fn two(x: i32): i32 { return x + 1; }\n"

            cases: tuple[tuple[str, dict[str, str], bool, set[str] | None], ...] = (
                (
                    "std_alias",
                    {
                        "main": (
                            "module main;\n"
                            "import std::crypto::kdf::pbkdf2 as kdf_pbkdf2;\n"
                            "fn main() { let f = kdf_pbkdf2::pbkdf2; discard f; }\n"
                        ),
                    },
                    False,
                    None,
                ),
                (
                    "std_no_alias",
                    {
                        "main": (
                            "module main;\n"
                            "import std::crypto::kdf::pbkdf2;\n"
                            "fn main() { let f = pbkdf2::pbkdf2; discard f; }\n"
                        ),
                    },
                    False,
                    None,
                ),
                (
                    "child_alias",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k::mix(1) == 2); }\n"
                        ),
                        "kdf": parent,
                        "kdf/mix": child,
                    },
                    True,
                    None,
                ),
                (
                    "child_alias_other",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k::other(1) == 3); }\n"
                        ),
                        "kdf": parent,
                        "kdf/mix": child,
                    },
                    True,
                    None,
                ),
                (
                    "child_alias_function",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k(1) == 1); }\n"
                        ),
                        "kdf": parent,
                        "kdf/mix": child,
                    },
                    False,
                    {"E0100"},
                ),
                (
                    "child_no_alias",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::mix(1) == 2); }\n"
                        ),
                        "kdf": parent,
                        "kdf/mix": child,
                    },
                    True,
                    None,
                ),
                (
                    "child_no_function",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k::mix(1) == 2); }\n"
                        ),
                        "kdf": "module kdf;\npub fn no(x: i32): i32 { return x; }\n",
                        "kdf/mix": child,
                    },
                    True,
                    None,
                ),
                (
                    "both_uses",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k::mix(1) == 2 && k(1) == 1); }\n"
                        ),
                        "kdf": parent,
                        "kdf/mix": child,
                    },
                    False,
                    {"E0100"},
                ),
                (
                    "reexport_path",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::mix(1) == 2); }\n"
                        ),
                        "kdf": reexport,
                        "kdf/deep": deep,
                        "kdf/mix": child,
                    },
                    True,
                    None,
                ),
                (
                    "reexport_plain",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix(1) == 6); }\n"
                        ),
                        "kdf": reexport,
                        "kdf/deep": deep,
                        "kdf/mix": child,
                    },
                    False,
                    {"E0100"},
                ),
                (
                    "type_or_module",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two(1) == 2); }\n"
                        ),
                        "kdf": typed,
                        "kdf/mix": child_two,
                    },
                    True,
                    None,
                ),
            )

            for name, files, run_binary, expect_err_codes in cases:
                with self.subTest(case=name):
                    self._run_import_case(
                        name,
                        files,
                        run_binary=run_binary,
                        expect_err_codes=expect_err_codes,
                    )

        def test_submodule_vs_parent_export_edge_cases(self) -> None:
            cases: tuple[tuple[str, dict[str, str]], ...] = (
                (
                    "type_or_module_reexport",
                    {
                        "other": (
                            "module other;\n"
                            "pub struct mix: Copy { v: i32; }\n"
                            "pub fn mix::two(x: i32): i32 { return x + 7; }\n"
                        ),
                        "kdf": "module kdf;\npub import other::mix;\n",
                        "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 1; }\n",
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two(1) == 2); }\n"
                        ),
                    },
                ),
                (
                    "const_collision_submodule",
                    {
                        "kdf": "module kdf;\npub const mix: i32 = 99;\n",
                        "kdf/mix": "module kdf::mix;\npub fn two(): i32 { return 2; }\n",
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two() == 2); }\n"
                        ),
                    },
                ),
                (
                    "parent_imports_child_no_cycle",
                    {
                        "kdf": (
                            "module kdf;\n"
                            "import kdf::mix as sub;\n"
                            "pub fn mix(x: i32): i32 { return sub::helper(x); }\n"
                        ),
                        "kdf/mix": (
                            "module kdf::mix;\n"
                            "pub fn mix(x: i32): i32 { return x + 1; }\n"
                            "pub fn helper(x: i32): i32 { return x + 10; }\n"
                        ),
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k::mix(1) == 2); }\n"
                        ),
                    },
                ),
                (
                    "child_imports_parent_no_cycle",
                    {
                        "kdf": (
                            "module kdf;\n"
                            "pub fn mix(x: i32): i32 { return x + 10; }\n"
                            "pub fn base(): i32 { return 5; }\n"
                        ),
                        "kdf/mix": (
                            "module kdf::mix;\n"
                            "import kdf;\n"
                            "pub fn mix(x: i32): i32 { return kdf::base() + x; }\n"
                        ),
                        "main": (
                            "module main;\n"
                            "import kdf::mix as k;\n"
                            "fn main() { assert(k::mix(1) == 6); }\n"
                        ),
                    },
                ),
                (
                    "pub_import_parent_type_still_reexports",
                    {
                        "kdf": "module kdf;\npub struct mix: Copy { pub v: i32; }\n",
                        "kdf/mix": "module kdf::mix;\npub fn helper(): i32 { return 0; }\n",
                        "facade": "module facade;\npub import kdf::mix;\n",
                        "main": (
                            "module main;\n"
                            "import facade::mix;\n"
                            "fn main() { let m = mix { v: 3 }; assert(m.v == 3); }\n"
                        ),
                    },
                ),
                (
                    "imported_const_and_static_field_access",
                    {
                        "dep": (
                            "module dep;\n"
                            "pub struct Pt: Copy { pub x: i32; }\n"
                            "pub const ORIGIN: Pt = Pt { x: 7 };\n"
                            "pub static SHARED: Pt = Pt { x: 9 };\n"
                        ),
                        "main": (
                            "module main;\n"
                            "import dep::ORIGIN;\n"
                            "import dep::SHARED;\n"
                            "fn main() {\n"
                            "    assert(ORIGIN.x == 7 && dep::ORIGIN.x == 7 && SHARED.x == 9 && dep::SHARED.x == 9);\n"
                            "}\n"
                        ),
                    },
                ),
                (
                    "facade_reexport_back_alias",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two(1) == 3); }\n"
                        ),
                        "kdf": "module kdf;\npub import other::mix;\n",
                        "other": (
                            "module other;\n"
                            "import kdf::mix as m;\n"
                            "pub fn mix(x: i32): i32 { return x + 9; }\n"
                        ),
                        "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                    },
                ),
                (
                    "facade_reexport_back_child",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two(1) == 3); }\n"
                        ),
                        "kdf": "module kdf;\npub import other::mix;\n",
                        "other": (
                            "module other;\n"
                            "import kdf::mix;\n"
                            "pub fn mix(x: i32): i32 { return x + 9; }\n"
                        ),
                        "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                    },
                ),
                (
                    "facade_reexport_back_parent",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two(1) == 3); }\n"
                        ),
                        "kdf": "module kdf;\npub import other::mix;\n",
                        "other": (
                            "module other;\n"
                            "import kdf;\n"
                            "pub fn mix(x: i32): i32 { return x + 9; }\n"
                        ),
                        "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                    },
                ),
                (
                    "facade_reexport_back_main",
                    {
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() { assert(mix::two(1) == 3); }\n"
                        ),
                        "kdf": "module kdf;\npub import other::mix;\n",
                        "other": (
                            "module other;\n"
                            "import main;\n"
                            "pub fn mix(x: i32): i32 { return x + 9; }\n"
                        ),
                        "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                    },
                ),
            )

            for name, files in cases:
                with self.subTest(case=name):
                    self._run_import_case(name, files, run_binary=True)

            # Verify parent `pub const mix` is not dual-bound into imported symbols.
            with self.subTest(case="const_collision_match_not_dual_bound"):
                self._run_import_case(
                    "const_collision_match_not_dual_bound",
                    {
                        "kdf": "module kdf;\npub const mix: i32 = 99;\n",
                        "kdf/mix": "module kdf::mix;\npub fn two(): i32 { return 2; }\n",
                        "main": (
                            "module main;\n"
                            "import kdf::mix;\n"
                            "fn main() {\n"
                            "    let x: i32 = 1;\n"
                            "    match x {\n"
                            "        mix => { assert(mix == 1); }\n"
                            "    };\n"
                            "}\n"
                        ),
                    },
                    run_binary=False,
                    expect_err_codes={"E0100"},
                )

            # Real import cycles are still rejected with E0901.
            with self.subTest(case="two_module_cycle"):
                self._run_import_case(
                    "two_module_cycle",
                    {
                        "main": "module main;\nimport a;\nfn main() { assert(a::f() == 1); }\n",
                        "a": "module a;\nimport b;\npub fn f(): i32 { return b::g(); }\n",
                        "b": "module b;\nimport a;\npub fn g(): i32 { return 2; }\n",
                    },
                    run_binary=False,
                    expect_err_codes={"E0901"},
                )

    return [("KilnBatch6ConstTests", KilnBatch6ConstTests)]


def _section_equality_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set B (Topic 02: 02A-02E, Topic 14: 14A-14D)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6EqTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-eq-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(self, src: Path, expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
            exe = self.tmp / f"{src.stem}{EXE}"
            build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
            self.assertEqual(build.returncode, 0, msg=f"build failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(run.returncode, expect_exit, msg=f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
            return run

        # --- 02A: Optional Eq truth table and Option.contains ---

        def test_02a_optional_eq_truth_table_and_contains(self) -> None:
            src = self._write(
                "t02a_truth_table.agni",
                """module main;
import std::option;

struct NoEq {
    x: u32;
}

fn main(): i32 {
    let missing: u32? = null;
    let other_missing: u32? = null;
    let zero: u32? = 0;
    let zero2: u32? = 0;
    let one: u32? = 1;

    // 4-row truth table for == and !=
    if (!(missing == other_missing)) { return 1; }
    if (missing != other_missing) { return 2; }
    if (missing == one) { return 3; }
    if (!(missing != one)) { return 4; }
    if (one == missing) { return 5; }
    if (!(one != missing)) { return 6; }
    if (!(zero == zero2)) { return 7; }
    if (zero != zero2) { return 8; }
    if (zero == one) { return 9; }
    if (!(zero != one)) { return 10; }

    // 0 vs null
    if (zero == missing) { return 11; }
    if (!(zero != missing)) { return 12; }
    if (missing == zero) { return 13; }
    if (!(missing != zero)) { return 14; }
    if (zero == null) { return 15; }
    if (!(zero != null)) { return 16; }
    if (!(missing == null)) { return 17; }
    if (missing != null) { return 18; }

    // Non-comparable struct still allows == null and null != a
    let a: NoEq? = NoEq { x: 7 };
    let b: NoEq? = null;
    if (a == null) { return 19; }
    if (!(null != a)) { return 20; }
    if (null == a) { return 21; }
    if (!(a != null)) { return 22; }
    if (!(b == null)) { return 23; }
    if (null != b) { return 24; }
    if (!(null == b)) { return 25; }
    if (b != null) { return 26; }

    // Option.contains(&val)
    let v0: u32 = 0;
    let v1: u32 = 1;
    if (!zero.contains(&v0)) { return 27; }
    if (zero.contains(&v1)) { return 28; }
    if (missing.contains(&v0)) { return 29; }
    if (missing.contains(&v1)) { return 30; }
    if (!one.contains(&v1)) { return 31; }
    if (one.contains(&v0)) { return 32; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 02B: Call counts, owning payloads (borrowed), evaluation order ---

        def test_02b_optional_eq_call_counts_owning_and_eval_order(self) -> None:
            src = self._write(
                "t02b_counts_owning_order.agni",
                """module main;
import std::cell::Cell;
import std::collection::ArrayList;
import std::ops;
import std::option;
import std::string::String;

thread_local static CALLS: Cell<u32> = Cell::new(0);
thread_local static LOG: Cell<u32> = Cell::new(0);

struct Counted: ops::Eq {
    v: u32;
}

fn Counted.eq(other: &Self): bool {
    CALLS.set(CALLS.get() + 1);
    return self.v == other.v;
}

fn make_opt<T>(val: T, present: bool, tag: u32): T? {
    LOG.set(LOG.get() * 10 + tag);
    if (present) {
        return val;
    }
    return null;
}

fn main(): i32 {
    let none_a: Counted? = null;
    let none_b: Counted? = null;
    let c1: Counted? = Counted { v: 1 };
    let c1b: Counted? = Counted { v: 1 };
    let c2: Counted? = Counted { v: 2 };

    // Call counts: 0 / 0 / 0 / 1 across the 4 truth-table rows
    CALLS.set(0);
    if (!(none_a == none_b)) { return 1; }
    if (CALLS.get() != 0) { return 2; }

    CALLS.set(0);
    if (none_a == c1) { return 3; }
    if (CALLS.get() != 0) { return 4; }

    CALLS.set(0);
    if (c1 == none_a) { return 5; }
    if (CALLS.get() != 0) { return 6; }

    CALLS.set(0);
    if (!(c1 == c1b)) { return 7; }
    if (CALLS.get() != 1) { return 8; }

    CALLS.set(0);
    if (c1 == c2) { return 9; }
    if (CALLS.get() != 1) { return 10; }

    CALLS.set(0);
    if (!(c1 != c2)) { return 11; }
    if (CALLS.get() != 1) { return 12; }

    // Owning (non-Copy) payload: String?
    let s1: String? = String::from("alpha");
    let s2: String? = String::from("alpha");
    let s3: String? = String::from("beta");
    let smiss: String? = null;
    let needle = String::from("alpha");

    if (!(s1 == s2)) { return 13; }
    if (s1 != s2) { return 14; }
    if (s1 == s3) { return 15; }
    if (!(s1 != s3)) { return 16; }
    if (s1 == smiss) { return 17; }
    if (!(smiss == smiss)) { return 18; }
    if (!s1.contains(&needle)) { return 19; }
    if (s3.contains(&needle)) { return 20; }
    if (smiss.contains(&needle)) { return 21; }

    // Still usable afterwards (borrowed, not moved)
    if let v = &s1 {
        if (v.len() != 5) { return 22; }
    } else {
        return 23;
    }
    if let v = &s2 {
        if (v.view() != "alpha") { return 24; }
    } else {
        return 25;
    }
    if let v = &s3 {
        if (v.view() != "beta") { return 26; }
    } else {
        return 27;
    }
    if (needle.len() != 5) { return 28; }

    // Owning (non-Copy) payload: ArrayList<u32>?
    var a1 = ArrayList<u32>::new();
    a1.push(10);
    a1.push(20);
    var a2 = ArrayList<u32>::new();
    a2.push(10);
    a2.push(20);
    var a3 = ArrayList<u32>::new();
    a3.push(10);
    var target = ArrayList<u32>::new();
    target.push(10);
    target.push(20);

    let oa1: ArrayList<u32>? = move a1;
    let oa2: ArrayList<u32>? = move a2;
    let oa3: ArrayList<u32>? = move a3;
    let om: ArrayList<u32>? = null;
    if (!(oa1 == oa2)) { return 29; }
    if (oa1 == oa3) { return 30; }
    if (!(oa1 != oa3)) { return 31; }
    if (oa1 == om) { return 32; }
    if (!oa1.contains(&target)) { return 33; }
    if (oa3.contains(&target)) { return 34; }
    if let lv = &oa1 {
        if (lv.len() != 2) { return 35; }
    } else {
        return 36;
    }

    // Eval order: left before right, BOTH execute even when left returns null
    let u1: u32 = 5;
    let u2: u32 = 5;
    LOG.set(0);
    if (make_opt(u1, false, 1) == make_opt(u2, true, 2)) { return 37; }
    if (LOG.get() != 12) { return 38; }

    LOG.set(0);
    if (make_opt(u1, false, 3) != make_opt(u2, false, 4)) { return 39; }
    if (LOG.get() != 34) { return 40; }

    let cv1 = Counted { v: 9 };
    let cv2 = Counted { v: 9 };
    LOG.set(0);
    CALLS.set(0);
    if (make_opt(cv1, false, 5) == make_opt(cv2, true, 6)) { return 41; }
    if (LOG.get() != 56) { return 42; }
    if (CALLS.get() != 0) { return 43; }

    LOG.set(0);
    CALLS.set(0);
    if (!(make_opt(cv1, true, 7) == make_opt(cv2, true, 8))) { return 44; }
    if (LOG.get() != 78) { return 45; }
    if (CALLS.get() != 1) { return 46; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 02C: Derived, generic, direct .eq, cross-module, and negative ---

        def test_02c_optional_eq_derived_generic_direct_and_invalidation(self) -> None:
            self._write(
                "impact_mod.agni",
                """module impact_mod;
import std::ops;

pub struct Id: ops::Eq, Copy {
    pub v: u32;
}

pub struct Impact: ops::Eq {
    pub id: Id?;
}
""",
            )
            pos = self._write(
                "t02c_pos.agni",
                """module main;
import impact_mod::{Id, Impact};
import std::ops;

fn same<T: ops::Eq>(a: &T, b: &T): bool {
    return *a == *b;
}

fn main(): i32 {
    let a = Impact { id: Id { v: 42 } };
    let b = Impact { id: Id { v: 42 } };
    let c = Impact { id: Id { v: 99 } };
    let n1 = Impact { id: null };
    let n2 = Impact { id: null };

    if (!(a == b)) { return 1; }
    if (a != b) { return 2; }
    if (a == c) { return 3; }
    if (!(a != c)) { return 4; }
    if (a == n1) { return 5; }
    if (!(n1 == n2)) { return 6; }

    // Direct .eq(&b)
    if (!a.eq(&b)) { return 7; }
    if (a.eq(&c)) { return 8; }
    if (a.eq(&n1)) { return 9; }
    if (!n1.eq(&n2)) { return 10; }

    // Generic bound T: ops::Eq
    if (!same(&a, &b)) { return 11; }
    if (same(&a, &c)) { return 12; }
    if (same(&a, &n1)) { return 13; }
    if (!same(&n1, &n2)) { return 14; }

    return 0;
}
""",
            )
            self._build_and_run(pos)

            bad = self._write(
                "t02c_bad_derive.agni",
                """module main;
import std::ops;

struct NoEq {
    pub x: u32;
}

struct BadImpact: ops::Eq {
    pub id: NoEq?;
}

fn main(): i32 {
    let a = BadImpact { id: null };
    let b = BadImpact { id: null };
    return if (a == b) { 0 } else { 1 };
}
""",
            )
            res, _ = self._check_json(bad)
            self.assertNotEqual(res.returncode, 0, msg="deriving ops::Eq with NoEq? field must be rejected")

        # --- 02D: Mixed opt/raw, unconstrained generic, borrowed StringView?, NaN ---

        def test_02d_optional_eq_mixed_nan_borrowed_unconstrained(self) -> None:
            for name, expr in [
                ("opt_eq_raw", "opt == raw"),
                ("raw_eq_opt", "raw == opt"),
            ]:
                with self.subTest(case=name):
                    src = self._write(
                        f"t02d_{name}.agni",
                        f"""module main;
    fn main(): i32 {{
        let opt: u32? = 1;
        let raw: u32 = 1;
        return if ({expr}) {{ 0 }} else {{ 1 }};
    }}
    """,
                    )
                    res, data = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")
                    e0102 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0102"]
                    self.assertTrue(e0102, msg=f"{name} expected E0102, got: {data}")
                    combined = (res.stdout + res.stderr).lower()
                    self.assertTrue(
                        "contains" in combined or "if let" in combined,
                        msg=f"{name} expected contains/if let guidance, got:\n{res.stdout}\n{res.stderr}",
                    )
                    self.assertNotIn("?? 0", combined, msg=f"{name} must not suggest ?? 0:\n{res.stdout}\n{res.stderr}")

            unconstrained = self._write(
                "t02d_unconstrained.agni",
                """module main;
fn f<T>(a: T?, b: T?): bool {
    return a == b;
}
fn main(): i32 {
    let x: u32? = 1;
    let y: u32? = 1;
    return if (f(x, y)) { 0 } else { 1 };
}
""",
            )
            res_u, _ = self._check_json(unconstrained)
            self.assertNotEqual(res_u.returncode, 0, msg="unconstrained generic T? == T? must be rejected")

            pos = self._write(
                "t02d_borrowed_and_nan.agni",
                """module main;
import std::ops;
import std::string::StringView;

fn main(): i32 {
    // Borrowed payload StringView?
    let sv1: StringView? = "hello";
    let sv2: StringView? = "hello";
    let sv3: StringView? = "world";
    let sv_none: StringView? = null;
    if (!(sv1 == sv2)) { return 1; }
    if (sv1 != sv2) { return 2; }
    if (sv1 == sv3) { return 3; }
    if (!(sv1 != sv3)) { return 4; }
    if (sv1 == sv_none) { return 5; }
    if (!(sv_none == sv_none)) { return 6; }

    // f64? NaN semantics
    let zero: f64 = 0.0;
    let nan: f64 = zero / zero;
    let nan_opt: f64? = nan;
    let null_opt: f64? = null;
    if (nan_opt == nan_opt) { return 7; }
    if (!(nan_opt != nan_opt)) { return 8; }
    if (!(null_opt == null_opt)) { return 9; }
    if (null_opt != null_opt) { return 10; }
    if (nan_opt == null_opt) { return 11; }
    if (!(nan_opt != null_opt)) { return 12; }

    return 0;
}
""",
            )
            self._build_and_run(pos)

        # --- 02E: Optional Eq works identically with and without `import std::option;` ---

        def test_02e_optional_eq_without_and_with_std_option_import(self) -> None:
            for label, imp in [("without_import", ""), ("with_import", "import std::option;\n")]:
                with self.subTest(case=label):
                    src = self._write(
                        f"t02e_{label}.agni",
                        f"""module main;
    import std::ops;
    {imp}
    fn main(): i32 {{
        let a: u32? = 7;
        let b: u32? = 7;
        let c: u32? = 8;
        let n: u32? = null;
        if (!(a == b)) {{ return 1; }}
        if (a != b) {{ return 2; }}
        if (a == c) {{ return 3; }}
        if (!(a != c)) {{ return 4; }}
        if (a == n) {{ return 5; }}
        if (!(n == n)) {{ return 6; }}
        return 0;
    }}
    """,
                    )
                    self._build_and_run(src)

        # --- 14A: Legacy Slice.eq method compatibility ---

        def test_14a_slice_legacy_eq_method_compatibility(self) -> None:
            src = self._write(
                "t14a_legacy_slice_eq.agni",
                """module main;
import std::ops;
import std::slice;
import std::string::StringView;

struct Item: ops::Eq {
    id: u32;
}

fn slice_eq_helper<ref T: ops::Eq>(a: Slice<T>, b: Slice<T>): bool {
    return a.eq(b);
}

fn main(): i32 {
    let arr1: u32[3] = [1, 2, 3];
    let arr2: u32[3] = [1, 2, 3];
    let arr3: u32[3] = [1, 2, 4];
    let s1: Slice<u32> = &arr1;
    let s2: Slice<u32> = &arr2;
    let s3: Slice<u32> = &arr3;

    // Slice<u32>.eq
    if (!s1.eq(s2)) { return 1; }
    if (s1.eq(s3)) { return 2; }
    if (s1.eq(s1[0..2])) { return 3; }

    // Fixed-array auto-view arr.eq(s)
    if (!arr1.eq(s2)) { return 4; }
    if (arr1.eq(s3)) { return 5; }

    // Slice<StringView>.eq
    let names1: StringView[2] = ["alpha", "beta"];
    let names2: StringView[2] = ["alpha", "beta"];
    let names3: StringView[2] = ["alpha", "gamma"];
    let ns1: Slice<StringView> = &names1;
    let ns2: Slice<StringView> = &names2;
    let ns3: Slice<StringView> = &names3;
    if (!ns1.eq(ns2)) { return 6; }
    if (ns1.eq(ns3)) { return 7; }

    // Custom ops::Eq struct slice
    let items1: Item[2] = [Item { id: 1 }, Item { id: 2 }];
    let items2: Item[2] = [Item { id: 1 }, Item { id: 2 }];
    let items3: Item[2] = [Item { id: 1 }, Item { id: 9 }];
    let is1: Slice<Item> = &items1;
    let is2: Slice<Item> = &items2;
    let is3: Slice<Item> = &items3;
    if (!is1.eq(is2)) { return 8; }
    if (is1.eq(is3)) { return 9; }

    // Generic helper
    if (!slice_eq_helper(s1, s2)) { return 10; }
    if (slice_eq_helper(s1, s3)) { return 11; }
    if (!slice_eq_helper(is1, is2)) { return 12; }
    if (slice_eq_helper(ns1, ns3)) { return 13; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 14B: Slice == / != operator, empty slices, generic, derived ref struct ---

        def test_14b_slice_eq_operator_generic_and_derived(self) -> None:
            src = self._write(
                "t14b_slice_op_generic_derived.agni",
                """module main;
import std::ops;
import std::slice;

ref struct SpanHolder: ops::Eq {
    items: Slice<u32>;
}

fn same_op<ref T: ops::Eq>(a: &T, b: &T): bool {
    return *a == *b;
}

fn same_eq<ref T: ops::Eq>(a: &T, b: &T): bool {
    return a.eq(b);
}

fn main(): i32 {
    let a: u32[3] = [10, 20, 30];
    let b: u32[3] = [10, 20, 30];
    let c: u32[3] = [10, 20, 31];
    let s1: Slice<u32> = &a;
    let s2: Slice<u32> = &b;
    let s3: Slice<u32> = &c;

    if (!(s1 == s2)) { return 1; }
    if (s1 != s2) { return 2; }
    if (s1 == s3) { return 3; }
    if (!(s1 != s3)) { return 4; }

    // Empty slices
    let empty_arr: u32[0] = [];
    let empty_slice: Slice<u32> = &empty_arr;
    let empty_s2: Slice<u32> = slice::empty();
    if (!(empty_slice == empty_s2)) { return 5; }
    if (!(slice::empty<u32>() == empty_slice)) { return 5; }
    if (empty_slice != empty_s2) { return 6; }
    let empty_s: Slice<u32> = slice::empty();
    if (!(empty_s == empty_slice)) { return 7; }
    if (empty_s == s1) { return 8; }

    // Generic <ref T: ops::Eq> with both == and .eq
    if (!same_op(&s1, &s2)) { return 9; }
    if (same_op(&s1, &s3)) { return 10; }
    if (!same_eq(&s1, &s2)) { return 11; }
    if (same_eq(&s1, &s3)) { return 12; }

    // ref struct deriving ops::Eq with Slice<u32> field
    let h1 = SpanHolder { items: s1 };
    let h2 = SpanHolder { items: s2 };
    let h3 = SpanHolder { items: s3 };
    if (!(h1 == h2)) { return 13; }
    if (h1 != h2) { return 14; }
    if (h1 == h3) { return 15; }
    if (!(h1 != h3)) { return 16; }
    if (!h1.eq(&h2)) { return 17; }
    if (h1.eq(&h3)) { return 18; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 14C: Short-circuit order, element comparison counts, and NaN ---

        def test_14c_slice_eq_order_counts_and_nan(self) -> None:
            src = self._write(
                "t14c_counts_and_nan.agni",
                """module main;
import std::cell::Cell;
import std::ops;
import std::slice;

thread_local static CALLS: Cell<u32> = Cell::new(0);

struct Counted: ops::Eq {
    v: u32;
}

fn Counted.eq(other: &Self): bool {
    CALLS.set(CALLS.get() + 1);
    return self.v == other.v;
}

fn main(): i32 {
    let a2: Counted[2] = [Counted { v: 1 }, Counted { v: 2 }];
    let a3: Counted[3] = [Counted { v: 1 }, Counted { v: 2 }, Counted { v: 3 }];
    let b3_first: Counted[3] = [Counted { v: 9 }, Counted { v: 2 }, Counted { v: 3 }];
    let b3_last: Counted[3] = [Counted { v: 1 }, Counted { v: 2 }, Counted { v: 9 }];
    let b3_same: Counted[3] = [Counted { v: 1 }, Counted { v: 2 }, Counted { v: 3 }];

    let s2: Slice<Counted> = &a2;
    let s3: Slice<Counted> = &a3;
    let sf: Slice<Counted> = &b3_first;
    let sl: Slice<Counted> = &b3_last;
    let ss: Slice<Counted> = &b3_same;

    // Length mismatch -> 0 element comparisons
    CALLS.set(0);
    if (s2 == s3) { return 1; }
    if (CALLS.get() != 0) { return 2; }

    // First-element mismatch -> 1 element comparison
    CALLS.set(0);
    if (s3 == sf) { return 3; }
    if (CALLS.get() != 1) { return 4; }

    // Last-element mismatch -> N element comparisons (3)
    CALLS.set(0);
    if (s3 == sl) { return 5; }
    if (CALLS.get() != 3) { return 6; }

    // Equal -> N element comparisons (3)
    CALLS.set(0);
    if (!(s3 == ss)) { return 7; }
    if (CALLS.get() != 3) { return 8; }

    // Same-storage slice containing NaN
    let z: f64 = 0.0;
    let nan: f64 = z / z;
    let fs: f64[2] = [1.0, nan];
    let fslice: Slice<f64> = &fs;
    if (fslice == fslice) { return 9; }
    if (!(fslice != fslice)) { return 10; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 14D: Slice equality negatives ---

        def test_14d_slice_eq_negatives(self) -> None:
            cases = [
                (
                    "mismatched_elem_types",
                    """module main;
import std::slice;
fn main(): i32 {
    let a: u32[2] = [1, 2];
    let b: i32[2] = [1, 2];
    let sa: Slice<u32> = &a;
    let sb: Slice<i32> = &b;
    return if (sa == sb) { 0 } else { 1 };
}
""",
                ),
                (
                    "non_eq_elem",
                    """module main;
import std::slice;
struct NoEq { x: u32; }
fn main(): i32 {
    let a: NoEq[1] = [NoEq { x: 1 }];
    let b: NoEq[1] = [NoEq { x: 1 }];
    let sa: Slice<NoEq> = &a;
    let sb: Slice<NoEq> = &b;
    return if (sa == sb) { 0 } else { 1 };
}
""",
                ),
                (
                    "slice_mut_eq",
                    """module main;
import std::slice;
fn main(): i32 {
    var a: u32[2] = [1, 2];
    var b: u32[2] = [1, 2];
    let sa: SliceMut<u32> = &mut a;
    let sb: SliceMut<u32> = &mut b;
    return if (sa == sb) { 0 } else { 1 };
}
""",
                ),
            ]
            for name, code in cases:
                with self.subTest(case=name):
                    src = self._write(f"t14d_{name}.agni", code)
                    res, _ = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")

    return [("KilnBatch6EqTests", KilnBatch6EqTests)]


def _section_guard_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set C.1 (Topic 01: 01A-01D, FR-344/FR-325)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6GuardTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-guard-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        # --- 01A: Call counts, payload kinds, let/var annotations, void return, contextual typing ---

        def test_01a_call_counts_and_payload_kinds(self) -> None:
            src = self._write(
                "t01a_call_counts_payloads.agni",
                """module main;
import std::cell::Cell;
import std::collection::ArrayList;
import std::option;
import std::string::String;
import std::string::StringView;

thread_local static SRC_CALLS: Cell<u32> = Cell::new(0);
thread_local static RET_CALLS: Cell<u32> = Cell::new(0);
thread_local static VOID_HIT: Cell<u32> = Cell::new(0);

struct Point {
    x: u32;
    y: u32;
}

fn reset_counts() {
    SRC_CALLS.set(0);
    RET_CALLS.set(0);
}

fn source_u32(present: bool, val: u32): u32? {
    SRC_CALLS.set(SRC_CALLS.get() + 1);
    if (present) {
        return val;
    }
    return null;
}

fn fallback_u32(val: u32): u32 {
    RET_CALLS.set(RET_CALLS.get() + 1);
    return val;
}

fn source_sv(present: bool): StringView? {
    SRC_CALLS.set(SRC_CALLS.get() + 1);
    if (present) {
        return "hello";
    }
    return null;
}

fn source_ref(p: &u32, present: bool): &u32? from p {
    SRC_CALLS.set(SRC_CALLS.get() + 1);
    if (present) {
        return p;
    }
    return null;
}

fn source_string(present: bool): String? {
    SRC_CALLS.set(SRC_CALLS.get() + 1);
    if (present) {
        return String::from("owned");
    }
    return null;
}

fn source_list(present: bool): ArrayList<u32>? {
    SRC_CALLS.set(SRC_CALLS.get() + 1);
    if (present) {
        var list = ArrayList<u32>::new();
        list.push(11);
        list.push(22);
        return move list;
    }
    return null;
}

fn get_opt_or_init(present: bool): Point? {
    if (present) {
        return Point { x: 3, y: 4 };
    }
    return null;
}

fn typed_none<T>(): T? {
    return null;
}

fn check_let_untyped(present: bool): u32 {
    let x = source_u32(present, 42) ?? return fallback_u32(7);
    return x;
}

fn check_let_typed(present: bool): u32 {
    let x: u32 = source_u32(present, 43) ?? return fallback_u32(8);
    return x;
}

fn check_var_untyped(present: bool): u32 {
    var x = source_u32(present, 44) ?? return fallback_u32(9);
    x += 1;
    return x;
}

fn check_var_typed(present: bool): u32 {
    var x: u32 = source_u32(present, 45) ?? return fallback_u32(10);
    x += 2;
    return x;
}

fn check_sv(present: bool): u32 {
    let s = source_sv(present) ?? return fallback_u32(99);
    return s.byte_len() as u32;
}

fn check_ref(target: &u32, present: bool): u32 {
    let r: &u32 = source_ref(target, present) ?? return fallback_u32(88);
    return *r;
}

fn check_string(present: bool): u32 {
    let s = source_string(present) ?? return fallback_u32(77);
    return s.len() as u32;
}

fn check_list(present: bool): u32 {
    let list: ArrayList<u32> = source_list(present) ?? return fallback_u32(66);
    return list.len() as u32;
}

fn check_void(present: bool) {
    let x = source_u32(present, 12) ?? return;
    VOID_HIT.set(x);
}

fn check_return_coalesce(present: bool, a: u32?, b: u32): u32 {
    let x = source_u32(present, 50) ?? return a ?? b;
    return x;
}

fn check_paren_lhs(a: u32?, b: u32?): u32 {
    let pick = a != null;
    let x = (if (pick) { a } else { b }) ?? return fallback_u32(31);
    return x;
}

fn check_contextual_point(present: bool) {
    let p: Point = get_opt_or_init(present) ?? return;
    VOID_HIT.set(p.x + p.y);
}

fn check_contextual_generic() {
    let p: Point = typed_none() ?? return;
    VOID_HIT.set(p.x);
}

fn check_opt_target(opt: u32?): u32? {
    let x: u32? = opt ?? return null;
    return x;
}

fn check_prior_binding(present: bool): u32 {
    let base: u32 = 10;
    let x = source_u32(present, 25) ?? return base + 1;
    return x + base;
}

fn main(): i32 {
    // Call counts: 1/0 on present, 1/1 on absent across let/var, typed/untyped
    reset_counts();
    if (check_let_untyped(true) != 42) { return 1; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 2; }
    reset_counts();
    if (check_let_untyped(false) != 7) { return 3; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 4; }

    reset_counts();
    if (check_let_typed(true) != 43) { return 5; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 6; }
    reset_counts();
    if (check_let_typed(false) != 8) { return 7; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 8; }

    reset_counts();
    if (check_var_untyped(true) != 45) { return 9; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 10; }
    reset_counts();
    if (check_var_untyped(false) != 9) { return 11; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 12; }

    reset_counts();
    if (check_var_typed(true) != 47) { return 13; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 14; }
    reset_counts();
    if (check_var_typed(false) != 10) { return 15; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 16; }

    // Borrowed payload: StringView?
    reset_counts();
    if (check_sv(true) != 5) { return 17; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 18; }
    reset_counts();
    if (check_sv(false) != 99) { return 19; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 20; }

    // Borrowed payload: &u32?
    let target: u32 = 123;
    reset_counts();
    if (check_ref(&target, true) != 123) { return 21; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 22; }
    reset_counts();
    if (check_ref(&target, false) != 88) { return 23; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 24; }

    // Move-only payload: String?
    reset_counts();
    if (check_string(true) != 5) { return 25; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 26; }
    reset_counts();
    if (check_string(false) != 77) { return 27; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 28; }

    // Move-only payload: ArrayList<u32>?
    reset_counts();
    if (check_list(true) != 2) { return 29; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 0) { return 30; }
    reset_counts();
    if (check_list(false) != 66) { return 31; }
    if (SRC_CALLS.get() != 1 || RET_CALLS.get() != 1) { return 32; }

    // Void bare return;
    VOID_HIT.set(0);
    check_void(true);
    if (VOID_HIT.get() != 12) { return 33; }
    VOID_HIT.set(0);
    check_void(false);
    if (VOID_HIT.get() != 0) { return 34; }

    // return a ?? b; inside return operand
    if (check_return_coalesce(true, 1, 2) != 50) { return 35; }
    if (check_return_coalesce(false, 19, 2) != 19) { return 36; }
    if (check_return_coalesce(false, null, 23) != 23) { return 37; }

    // Parenthesized (a ?? b) ?? return 0;
    if (check_paren_lhs(5, 6) != 5) { return 38; }
    if (check_paren_lhs(null, 6) != 6) { return 39; }
    if (check_paren_lhs(null, null) != 31) { return 40; }

    // Contextual typing via annotation
    VOID_HIT.set(0);
    check_contextual_point(true);
    if (VOID_HIT.get() != 7) { return 41; }
    VOID_HIT.set(0);
    check_contextual_point(false);
    if (VOID_HIT.get() != 0) { return 42; }
    VOID_HIT.set(0);
    check_contextual_generic();
    if (VOID_HIT.get() != 0) { return 43; }

    // Prior binding visibility in exit expression
    reset_counts();
    if (check_prior_binding(true) != 35) { return 44; }
    if (check_prior_binding(false) != 11) { return 45; }

    // Typed optional target must unwrap opt (not Present-wrap to u32??)
    if (check_opt_target(null) != null) { return 46; }
    if let v = check_opt_target(17) {
        if (v != 17) { return 47; }
    } else {
        return 48;
    }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 01B: Nested loops, defer LIFO & destructor counts, closures ---

        def test_01b_nested_loops_defer_destructors_and_closures(self) -> None:
            src = self._write(
                "t01b_loops_defer_closures.agni",
                """module main;
import std::cell::Cell;

thread_local static TRACE: Cell<u32> = Cell::new(0);
thread_local static DROPS: Cell<u32> = Cell::new(0);

struct Tracker {
    tag: u32;
}

drop fn Tracker(self: &mut Tracker) {
    DROPS.set(DROPS.get() + 1);
    TRACE.set(TRACE.get() * 10 + self.tag);
}

fn push_trace(tag: u32) {
    TRACE.set(TRACE.get() * 10 + tag);
}

fn maybe_cell(i: u32, j: u32): u32? {
    if (j == 2) {
        return null;
    }
    return i * 10 + j;
}

fn maybe_even(i: u32): u32? {
    if (i % 2 != 0) {
        return null;
    }
    return i;
}

fn maybe_tracker(present: bool): Tracker? {
    if (present) {
        return Tracker { tag: 3 };
    }
    return null;
}

fn test_defer_and_drop(present: bool): u32 {
    let t1 = Tracker { tag: 1 };
    defer push_trace(2);
    let t3 = maybe_tracker(present) ?? return 99;
    defer push_trace(4);
    discard t1.tag;
    return t3.tag;
}

fn test_nested_while_break(): u32 {
    var outer: u32 = 0;
    var acc: u32 = 0;
    while (outer < 3) {
        var inner: u32 = 0;
        while (inner < 4) {
            let v = maybe_cell(outer, inner) ?? break;
            acc += v;
            inner += 1;
        }
        outer += 1;
    }
    // outer=0: j=0(0)+j=1(1)=1; outer=1: 10+11=21; outer=2: 20+21=41 -> total 63
    return acc;
}

fn test_nested_for_break_and_continue(): u32 {
    var acc: u32 = 0;
    for (outer in 0..3) {
        for (inner in 0..4) {
            let v = maybe_cell(outer as u32, inner as u32) ?? break;
            acc += v;
        }
    }
    var even_sum: u32 = 0;
    for (i in 0..6) {
        let e = maybe_even(i as u32) ?? continue;
        even_sum += e;
    }
    // acc = 63, even_sum = 0 + 2 + 4 = 6
    return acc * 10 + even_sum;
}

fn test_while_continue_step(): u32 {
    var i: u32 = 0;
    var sum: u32 = 0;
    while (i < 6) {
        let cur = i;
        i += 1;
        let e = maybe_even(cur) ?? continue;
        sum += e;
    }
    return sum;
}

fn test_closure_return_inside_loop(): u32 {
    var total: u32 = 0;
    var i: u32 = 0;
    while (i < 3) {
        let f = fn (opt: u32?): u32 {
            let v = opt ?? return 99;
            return v;
        };
        if (i == 1) {
            total += f(null);
        } else {
            total += f(i + 1);
        }
        i += 1;
    }
    // i=0 -> 1, i=1 -> 99 (returns from closure only!), i=2 -> 3 -> 103
    return total;
}

fn main(): i32 {
    // Nested loops: break exits innermost only; continue advances step/header
    if (test_nested_while_break() != 63) { return 1; }
    if (test_nested_for_break_and_continue() != 636) { return 2; }
    if (test_while_continue_step() != 6) { return 3; }

    // defer LIFO + destructor counts on present exit:
    // reverse declaration order: defer(4), t3(3), defer(2), t1(1) -> 4321, DROPS=2
    TRACE.set(0);
    DROPS.set(0);
    if (test_defer_and_drop(true) != 3) { return 4; }
    if (DROPS.get() != 2) { return 5; }
    if (TRACE.get() != 4321) { return 6; }

    // defer LIFO + destructor counts on absent exit:
    // reverse declaration order up to guard: defer(2), t1(1) -> 21, DROPS=1
    TRACE.set(0);
    DROPS.set(0);
    if (test_defer_and_drop(false) != 99) { return 7; }
    if (DROPS.get() != 1) { return 8; }
    if (TRACE.get() != 21) { return 9; }

    // Closure inside outer loop: ?? return returns from closure, not outer fn
    if (test_closure_return_inside_loop() != 103) { return 10; }

    return 0;
}
""",
            )
            self._build_and_run(src)

            closure_break = self._write(
                "t01b_closure_break_rejected.agni",
                """module main;
fn main(): i32 {
    var i: u32 = 0;
    while (i < 2) {
        let f = fn (opt: u32?): u32 {
            let v = opt ?? break;
            return v;
        };
        discard f(null);
        i += 1;
    }
    return 0;
}
""",
            )
            res, _ = self._check_json(closure_break)
            self.assertNotEqual(res.returncode, 0, msg="?? break inside closure must be rejected")

        # --- 01C: Rejections and normal right-associative coalescing preserved ---

        def test_01c_rejections_and_normal_coalescing_preserved(self) -> None:
            reject_cases = [
                (
                    "exit_in_call_arg",
                    """module main;
fn foo(x: u32): u32 { return x; }
fn f(opt: u32?): u32 { return foo(opt ?? return 0); }
fn main(): i32 { return f(1) as i32; }
""",
                ),
                (
                    "chain_before_exit",
                    """module main;
fn f(a: u32?, b: u32?): u32 {
    let v = a ?? b ?? return 0;
    return v;
}
fn main(): i32 { return f(1, 2) as i32; }
""",
                ),
                (
                    "assignment_target",
                    """module main;
fn f(opt: u32?): u32 {
    var x: u32 = 0;
    x = opt ?? return 0;
    return x;
}
fn main(): i32 { return f(1) as i32; }
""",
                ),
                (
                    "async_let",
                    """module main;
async fn f(opt: u32?): u32 {
    async let x = opt ?? return 0;
    return await x;
}
fn main(): i32 { return 0; }
""",
                ),
                (
                    "break_outside_loop",
                    """module main;
fn f(opt: u32?): u32 {
    let v = opt ?? break;
    return v;
}
fn main(): i32 { return f(1) as i32; }
""",
                ),
                (
                    "continue_outside_loop",
                    """module main;
fn f(opt: u32?): u32 {
    let v = opt ?? continue;
    return v;
}
fn main(): i32 { return f(1) as i32; }
""",
                ),
                (
                    "mismatched_return_type",
                    """module main;
fn f(opt: u32?): u32 {
    let v = opt ?? return "bad";
    return v;
}
fn main(): i32 { return f(1) as i32; }
""",
                ),
                (
                    "missing_return_value",
                    """module main;
fn f(opt: u32?): u32 {
    let v = opt ?? return;
    return v;
}
fn main(): i32 { return f(1) as i32; }
""",
                ),
                (
                    "untyped_null_source",
                    """module main;
fn f(): u32 {
    let v = null ?? return 0;
    return v;
}
fn main(): i32 { return f() as i32; }
""",
                ),
                (
                    "non_optional_source_typed",
                    """module main;
fn f(): u32 {
    let v: u32 = 5 ?? return 0;
    return v;
}
fn main(): i32 { return f() as i32; }
""",
                ),
                (
                    "non_optional_source",
                    """module main;
fn f(): u32 {
    let v = 5 ?? return 0;
    return v;
}
fn main(): i32 { return f() as i32; }
""",
                ),
                (
                    "self_reference_in_exit",
                    """module main;
fn f(opt: u32?): u32 {
    let v = opt ?? return v;
    return v;
}
fn main(): i32 { return f(1) as i32; }
""",
                ),
            ]
            for name, code in reject_cases:
                with self.subTest(case=name):
                    src = self._write(f"t01c_reject_{name}.agni", code)
                    res, _ = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")

            coalesce = self._write(
                "t01c_normal_coalesce.agni",
                """module main;
import std::cell::Cell;

thread_local static LOG: Cell<u32> = Cell::new(0);

fn step(tag: u32, val: u32?): u32? {
    LOG.set(LOG.get() * 10 + tag);
    return val;
}

fn pick(a: u32?, b: u32?, c: u32): u32 {
    let v = step(1, a) ?? step(2, b) ?? c;
    return v;
}

fn main(): i32 {
    LOG.set(0);
    if (pick(11, 22, 33) != 11) { return 1; }
    if (LOG.get() != 1) { return 2; }

    LOG.set(0);
    if (pick(null, 22, 33) != 22) { return 3; }
    if (LOG.get() != 12) { return 4; }

    LOG.set(0);
    if (pick(null, null, 33) != 33) { return 5; }
    if (LOG.get() != 12) { return 6; }

    // Normal right-associative chaining: a ?? b ?? c
    let a: u32? = null;
    let b: u32? = 42;
    let c: u32 = 99;
    let v = a ?? b ?? c;
    if (v != 42) { return 7; }

    let a2: u32? = null;
    let b2: u32? = null;
    let v2 = a2 ?? b2 ?? c;
    if (v2 != 99) { return 8; }

    return 0;
}
""",
            )
            self._build_and_run(coalesce)

        # --- 01D: Parity with if-let (Debug & Release), borrow soundness, formatter round-trip ---

        def test_01d_parity_with_if_let_borrow_and_formatter(self) -> None:
            parity = self._write(
                "t01d_parity.agni",
                """module main;
import std::cell::Cell;

thread_local static TRACE: Cell<u32> = Cell::new(0);
thread_local static DROPS: Cell<u32> = Cell::new(0);

struct Tracked {
    tag: u32;
}

drop fn Tracked(self: &mut Tracked) {
    DROPS.set(DROPS.get() + 1);
    TRACE.set(TRACE.get() * 10 + self.tag);
}

fn push_trace(tag: u32) {
    TRACE.set(TRACE.get() * 10 + tag);
}

fn make_tracked(present: bool): Tracked? {
    if (present) {
        return Tracked { tag: 5 };
    }
    return null;
}

fn via_guard(present: bool): u32 {
    let a = Tracked { tag: 1 };
    defer push_trace(2);
    let b = make_tracked(present) ?? return 77;
    defer push_trace(3);
    discard a.tag;
    return b.tag + 10;
}

fn via_if_let(present: bool): u32 {
    let a = Tracked { tag: 1 };
    defer push_trace(2);
    if let b = make_tracked(present) {
        defer push_trace(3);
        discard a.tag;
        return b.tag + 10;
    } else {
        return 77;
    }
}

fn main(): i32 {
    TRACE.set(0);
    DROPS.set(0);
    let g1 = via_guard(true);
    let gt1 = TRACE.get();
    let gd1 = DROPS.get();

    TRACE.set(0);
    DROPS.set(0);
    let i1 = via_if_let(true);
    let it1 = TRACE.get();
    let id1 = DROPS.get();

    if (g1 != i1 || gt1 != it1 || gd1 != id1) { return 1; }

    TRACE.set(0);
    DROPS.set(0);
    let g0 = via_guard(false);
    let gt0 = TRACE.get();
    let gd0 = DROPS.get();

    TRACE.set(0);
    DROPS.set(0);
    let i0 = via_if_let(false);
    let it0 = TRACE.get();
    let id0 = DROPS.get();

    if (g0 != i0 || gt0 != it0 || gd0 != id0) { return 2; }
    return 0;
}
""",
            )
            self._build_and_run(parity, release=False)
            self._build_and_run(parity, release=True)

            # Borrow soundness: mutating owner before last use of borrowed guard payload
            borrow_inval = self._write(
                "t01d_borrow_inval.agni",
                """module main;
import std::collection::ArrayList;

fn get_slice(owner: &ArrayList<u32>): Slice<u32>? from owner {
    if (owner.len() == 0) {
        return null;
    }
    return owner.as_slice();
}

fn bad(): i32 {
    var owner = ArrayList<u32>::new();
    owner.push(1);
    let s = get_slice(&owner) ?? return 0;
    owner.push(9);
    return s.len() as i32;
}

fn main(): i32 {
    return bad();
}
""",
            )
            res_b, _ = self._check_json(borrow_inval)
            self.assertNotEqual(
                res_b.returncode,
                0,
                msg="mutating owner before last use of borrowed guard binding must be rejected",
            )

            # Move before ?? continue inside a loop must be caught (E0203)
            loop_move = self._write(
                "t01d_loop_move_continue.agni",
                """module main;
import std::string::String;

fn maybe_val(flag: bool): u32? {
    if (flag) {
        return 1;
    }
    return null;
}

fn bad(flag: bool): u32 {
    var owned = String::from("hello");
    var i: u32 = 0;
    while (i < 2) {
        i += 1;
        let taken = move owned;
        let v = maybe_val(flag) ?? continue;
        owned = move taken;
        discard v;
    }
    return owned.len() as u32;
}

fn main(): i32 {
    return bad(false) as i32;
}
""",
            )
            res_m, data_m = self._check_json(loop_move)
            self.assertNotEqual(res_m.returncode, 0, msg="move before ?? continue must be rejected")
            codes_m = {d.get("code") for d in data_m.get("diagnostics", [])}
            self.assertIn("E0203", codes_m, msg=f"expected E0203, got: {data_m}")

            # Formatter round-trip across all guard forms
            fmt_src = self._write(
                "t01d_fmt_guard.agni",
                """module main;
import std::cell::Cell;

thread_local static OUT: Cell<u32> = Cell::new(0);

fn guard_ret_val(opt: u32?): u32 {
    let x=opt??return 0;
    return x+1;
}

fn guard_ret_void(opt: u32?) {
    var s: u32=opt??return;
    s+=10;
    OUT.set(s);
}

fn pick_opt(drop_it: bool, val: u32): u32? {
    if (drop_it) {
        return null;
    }
    return val;
}

fn guard_loop(flag: bool): u32 {
    var sum: u32 = 0;
    for (i in 0..4) {
        let v=pick_opt(flag && i == 2, i as u32)??continue;
        sum+=v;
    }
    var j: u32 = 0;
    while (j < 4) {
        let w=pick_opt(j == 2, j)??break;
        sum+=w;
        j+=1;
    }
    return sum;
}

fn main(): i32 {
    if (guard_ret_val(5) != 6) { return 1; }
    if (guard_ret_val(null) != 0) { return 2; }
    OUT.set(0);
    guard_ret_void(3);
    if (OUT.get() != 13) { return 3; }
    OUT.set(0);
    guard_ret_void(null);
    if (OUT.get() != 0) { return 4; }
    // continue skips i=2 -> 0+1+3=4; break stops at j=2 -> 0+1=1 -> total 5
    if (guard_loop(true) != 5) { return 5; }
    return 0;
}
""",
            )
            # Compile & run before formatting
            self._build_and_run(fmt_src, suffix="_pre_fmt")

            # Format pass 1
            fmt1 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
            after_p1 = fmt_src.read_text(encoding="utf-8")

            # Format pass 2 (must be a no-op)
            fmt2 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
            after_p2 = fmt_src.read_text(encoding="utf-8")
            self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

            # fmt --check must return 0
            fmt_check = self._run(["fmt", "--check", str(fmt_src)])
            self.assertEqual(
                fmt_check.returncode,
                0,
                msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
            )

            # Formatted output compiles & runs identically
            self._build_and_run(fmt_src, suffix="_post_fmt")

    return [("KilnBatch6GuardTests", KilnBatch6GuardTests)]


def _section_cross_feature_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Cross-interaction integration tests for Kiln Batch 6 Change Set G (X1-X10 + cache fail-closed)."""

    import json
    import os
    from pathlib import Path
    import struct
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6IntegrationTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-integration-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(
            self,
            args: list[str],
            cwd: Path | None = None,
            env: dict[str, str] | None = None,
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=env if env is not None else self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(
            self,
            src: Path,
            *extra: str,
            env: dict[str, str] | None = None,
        ) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra], env=env)
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_json(
            self,
            src: Path,
            exe: Path,
            cache_dir: Path,
            *extra: str,
            env: dict[str, str] | None = None,
        ) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(
                ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra],
                env=env,
            )
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
            cache_dir: Path | None = None,
            env: dict[str, str] | None = None,
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            cache = cache_dir or (self.tmp / f"cache-{mode}")
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
            if release:
                args.append("--release")
            build = self._run(args, env=env)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=env if env is not None else self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        @staticmethod
        def _diag_text(diag: dict) -> str:
            parts: list[str] = []
            for key in ("message", "help", "note"):
                val = diag.get(key)
                if isinstance(val, str):
                    parts.append(val)
            for key in ("notes", "helps", "hints", "suggestions"):
                items = diag.get(key)
                if isinstance(items, list):
                    for item in items:
                        if isinstance(item, str):
                            parts.append(item)
                        elif isinstance(item, dict):
                            for sub in ("message", "text", "replacement"):
                                if isinstance(item.get(sub), str):
                                    parts.append(item[sub])
            for rel in diag.get("related") or []:
                if isinstance(rel, dict) and isinstance(rel.get("message"), str):
                    parts.append(rel["message"])
            return "\n".join(parts)

        def _assert_check_ok(self, name: str, code: str) -> Path:
            src = self._write(f"{name}.agni", code)
            res, _ = self._check_json(src)
            self.assertEqual(
                res.returncode,
                0,
                msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
            )
            return src

        def _assert_diags(
            self,
            label: str,
            res: subprocess.CompletedProcess[str],
            data: dict,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            self.assertNotEqual(
                res.returncode,
                0,
                msg=f"{label} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
            )
            diags = data.get("diagnostics") or []
            self.assertTrue(diags, msg=f"{label} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
            got_codes = {d.get("code") for d in diags if d.get("code")}
            if codes is not None:
                self.assertTrue(
                    got_codes & codes,
                    msg=f"{label}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
                )
                matching = [d for d in diags if d.get("code") in codes]
            else:
                matching = diags
            combined = "\n".join(self._diag_text(d) for d in matching)
            for needle in contains:
                self.assertIn(needle, combined, msg=f"{label}: missing {needle!r} in:\n{combined}")
            combined_lower = combined.lower()
            for bad in forbid_ci:
                self.assertNotIn(bad.lower(), combined_lower, msg=f"{label}: unexpected {bad!r} in:\n{combined}")
            return matching

        def _assert_check_err(
            self,
            name: str,
            code: str,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            src = self._write(f"{name}.agni", code)
            res, data = self._check_json(src)
            return self._assert_diags(
                f"check:{name}",
                res,
                data,
                codes=codes,
                contains=contains,
                forbid_ci=forbid_ci,
            )

        def _assert_build_err(
            self,
            name: str,
            src: Path,
            *,
            release: bool = False,
            cache_dir: Path | None = None,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{name}_{mode}{EXE}"
            cache = cache_dir or (self.tmp / f"cache-{name}-{mode}")
            extra = ("--release",) if release else ()
            res, data = self._build_json(src, exe, cache, *extra)
            return self._assert_diags(
                f"build({mode}):{name}",
                res,
                data,
                codes=codes,
                contains=contains,
                forbid_ci=forbid_ci,
            )

        # --- X1 (01 + 07): Guard binding + StringView? borrow ---

        def test_x1_guard_binding_optional_view_borrow(self) -> None:
            ok_src = self._assert_check_ok(
                "x1_guard_view_ok",
                """module main;
import std::string::String;
import std::string::StringView;

fn read_or_zero(present: bool): u32 {
    var s = String::from("hello");
    let opt_view: StringView? = if (present) { s.view() } else { null };
    let v = opt_view ?? return 0;
    let n = v.byte_len() as u32;
    s.push_str("!");
    assert(s.len() == 6);
    return n;
}

fn main(): i32 {
    assert(read_or_zero(false) == 0);
    assert(read_or_zero(true) == 5);
    return 0;
}
""",
            )
            self._build_and_run(ok_src, release=False)
            self._build_and_run(ok_src, release=True)

            self._assert_check_err(
                "x1_guard_view_mut_while_live",
                """module main;
import std::string::String;
import std::string::StringView;

fn bad(present: bool): u32 {
    var s = String::from("hello");
    let opt_view: StringView? = if (present) { s.view() } else { null };
    let v = opt_view ?? return 0;
    s.push_str("!");
    return v.byte_len() as u32;
}

fn main(): i32 {
    return bad(true) as i32;
}
""",
                codes={"E0202"},
            )

        # --- X2 (02 + 07): Defaulted optional fields on struct / ref struct with ops::Eq ---

        def test_x2_defaulted_optional_field_eq_and_contains(self) -> None:
            src = self._assert_check_ok(
                "x2_event_optional_eq",
                """module main;
import std::ops;
import std::option;
import std::string::String;
import std::string::StringView;

struct Header: ops::Eq {
    id: u32? = null;
}

ref struct Event: ops::Eq {
    id: u32? = null;
    view: StringView? = null;
}

fn main(): i32 {
    let h_empty = Header {};
    let h_empty2 = Header { id: null };
    let h_one = Header { id: 7 };
    let target_id: u32 = 7;

    if (!(h_empty == h_empty2)) { return 1; }
    if (h_empty != h_empty2) { return 2; }
    if (h_empty == h_one) { return 3; }
    if (!(h_empty != h_one)) { return 4; }
    if (h_empty.id.contains(&target_id)) { return 5; }
    if (!h_one.id.contains(&target_id)) { return 6; }

    let s1 = String::from("ping");
    let s2 = String::from("ping");
    let s3 = String::from("pong");
    let target_sv: StringView = "ping";

    let e_empty = Event {};
    let e_empty2 = Event { id: null, view: null };
    let e_id_only = Event { id: 7, .. };
    let e_view_only = Event { view: s1.view(), .. };
    let e_view1 = Event { id: 7, view: s1.view() };
    let e_view2 = Event { id: 7, view: s2.view() };
    let e_view3 = Event { id: 7, view: s3.view() };

    if (!(e_empty == e_empty2)) { return 7; }
    if (e_empty != e_empty2) { return 8; }
    if (e_empty == e_id_only) { return 9; }
    if (!(e_empty != e_id_only)) { return 10; }
    if (e_id_only == e_view1) { return 11; }
    if (e_view_only == e_view1) { return 12; }
    if (!(e_view1 == e_view2)) { return 13; }
    if (e_view1 != e_view2) { return 14; }
    if (e_view1 == e_view3) { return 15; }
    if (!(e_view1 != e_view3)) { return 16; }
    if (e_empty.id.contains(&target_id)) { return 17; }
    if (e_empty.view.contains(&target_sv)) { return 18; }
    if (e_id_only.view.contains(&target_sv)) { return 19; }
    if (!e_view1.view.contains(&target_sv)) { return 20; }
    if (e_view3.view.contains(&target_sv)) { return 21; }

    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        # --- X3 (02 + 14): Option<Slice<u32>> equality in Debug & Release ---

        def test_x3_optional_slice_eq_debug_and_release(self) -> None:
            src = self._assert_check_ok(
                "x3_opt_slice_eq",
                """module main;
import std::option;
import std::slice;

fn main(): i32 {
    let none_a: Slice<u32>? = null;
    let none_b: Slice<u32>? = null;
    let empty_raw: u32[0] = [];
    let empty_slice: Slice<u32> = &empty_raw;
    let empty_a: Slice<u32>? = slice::empty<u32>();
    let empty_b: Slice<u32>? = empty_slice;

    let a1_raw: u32[2] = [1, 2];
    let a2_raw: u32[2] = [1, 2];
    let a3_raw: u32[2] = [1, 3];
    let s1_view: Slice<u32> = &a1_raw;
    let s2_view: Slice<u32> = &a2_raw;
    let s3_view: Slice<u32> = &a3_raw;
    let s1: Slice<u32>? = s1_view;
    let s2: Slice<u32>? = s2_view;
    let s3: Slice<u32>? = s3_view;

    if (!(none_a == none_b)) { return 1; }
    if (none_a != none_b) { return 2; }
    if (!(none_a != empty_a)) { return 3; }
    if (none_a == empty_a) { return 4; }
    if (!(empty_a != null)) { return 5; }
    if (empty_a == null) { return 6; }
    if (!(null != empty_a)) { return 7; }
    if (!(empty_a == empty_b)) { return 8; }
    if (empty_a != empty_b) { return 9; }
    if (!(s1 == s2)) { return 10; }
    if (s1 != s2) { return 11; }
    if (!(s1 != s3)) { return 12; }
    if (s1 == s3) { return 13; }
    if (s1 == empty_a) { return 14; }
    if (s1 == none_a) { return 15; }

    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        # --- X4 (03 + 04): Non-Copy ArrayList<String> struct rejected in copy-update ---

        def test_x4_non_copy_arraylist_copy_update_rejected(self) -> None:
            self._assert_check_err(
                "x4_non_copy_update",
                """module main;
import std::collection::ArrayList;
import std::string::String;

struct Order {
    price: u32;
    tags: ArrayList<String>;
}

fn Order::new(price: u32): Order {
    return Order {
        price,
        tags: ArrayList<String>::new(),
    };
}

fn main(): i32 {
    let base = Order::new(10);
    let updated = Order { price: 1, ..base };
    return updated.price as i32;
}
""",
                codes={"E0102"},
                forbid_ci=("internal error", "assertion failed", "panic"),
            )

        # --- X5 (03 + 17): Unnamed record update in if branch rejected cleanly ---

        def test_x5_unnamed_record_update_in_if_branch_rejected(self) -> None:
            cases = (
                (
                    "x5_unnamed_update_if_braced",
                    """module main;

struct Pt {
    x: u32;
    y: u32;
}

fn choose(flag: bool, base: Pt): Pt {
    return if (flag) { { x: 1, ..base } } else { base };
}

fn main(): i32 {
    let p = Pt { x: 0, y: 2 };
    return choose(true, p).x as i32;
}
""",
                ),
                (
                    "x5_unnamed_update_if_direct",
                    """module main;

struct Pt {
    x: u32;
    y: u32;
}

fn choose(flag: bool, base: Pt): Pt {
    return if (flag) { x: 1, ..base } else { base };
}

fn main(): i32 {
    let p = Pt { x: 0, y: 2 };
    return choose(true, p).x as i32;
}
""",
                ),
            )
            for name, code in cases:
                with self.subTest(case=name):
                    self._assert_check_err(
                        name,
                        code,
                        forbid_ci=("internal error", "assertion failed", "panic", "anonymous record"),
                    )

        # --- X6 (05 + 10 + 18.1): Disjoint capture of &(Executor + Share) while sibling mutates ---

        def test_x6_disjoint_capture_share_exec_sibling_mut(self) -> None:
            src = self._assert_check_ok(
                "x6_disjoint_share_exec",
                """module main;

interface Executor {
    fn run(x: i32): i32;
}

struct Good: Executor {
    base: i32;
}

fn Good.run(x: i32): i32 {
    return self.base + x;
}

ref struct State {
    exec: &(Executor + Share);
    count: u32;
}

fn require_share<ref T: Share>(x: T) {
    discard move x;
}

fn require_transfer<ref T: Transfer>(x: T) {
    discard move x;
}

fn main(): i32 {
    let good = Good { base: 10 };
    var state = State { exec: &good, count: 0 };
    let task = fn(): i32 {
        require_share(state.exec);
        require_transfer(state.exec);
        return state.exec.run(5);
    };
    require_share(state.exec);
    require_transfer(state.exec);
    state.count += 1;
    state.count += 4;
    if (task() != 15) { return 1; }
    if (state.count != 5) { return 2; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        # --- X7 (06 + 11): Acyclic multi-module wire schema invalidation ---

        def test_x7_multimodule_wire_schema_incremental_invalidation(self) -> None:
            inc_cache = self.tmp / "x7-inc-cache"
            clean_err_cache = self.tmp / "x7-clean-err-cache"

            wire_defs = self._write(
                "x7_wire/wire_defs.agni",
                """module wire_defs;

pub interface Wire {
    const MAX_BITS: u64;
}

u16 impl Wire;
const u16::MAX_BITS: u64 = 16;
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

pub struct Field: Wire {
    pub v: u32;
}
pub const Field::MAX_BITS: u64 = 32;
""",
            )
            self._write(
                "x7_wire/packet.agni",
                """module packet;
import std::meta;
import wire_defs;

pub struct Packet {
    pub tag: u16;
    pub f: wire_defs::Field;
    pub a: u32;
    pub b: u32;
}

pub const fn record_max_bits<T: meta::Record>(): u64 {
    var bits: u64 = 0;
    const for <F: wire_defs::Wire> (_f in meta::fields<T>()) {
        bits += F::MAX_BITS;
    }
    return bits;
}

pub fn validate_packet<T: meta::Record>() {
    static_assert(record_max_bits<T>() <= 112, "packet exceeds its wire budget");
}
""",
            )
            main_src = self._write(
                "x7_wire/main.agni",
                """module main;
import packet;

fn main() {
    packet::validate_packet<packet::Packet>();
}
""",
            )

            # Clean check & build pass at 112 bits (16 + 32 + 32 + 32).
            res_clean_chk, _ = self._check_json(main_src, "--cache-root", str(inc_cache))
            self.assertEqual(
                res_clean_chk.returncode,
                0,
                msg=f"x7 clean check failed:\n{res_clean_chk.stdout}\n{res_clean_chk.stderr}",
            )
            self._build_and_run(main_src, release=False, suffix="_clean", cache_dir=inc_cache)

            # Edit MAX_BITS 32 -> 33 => 113 bits -> warm check, warm build, clean build all fail E0835.
            orig_wire = wire_defs.read_text(encoding="utf-8")
            wire_defs.write_text(
                orig_wire.replace(
                    "pub const Field::MAX_BITS: u64 = 32;",
                    "pub const Field::MAX_BITS: u64 = 33;",
                ),
                encoding="utf-8",
            )
            res_warm_chk, data_warm_chk = self._check_json(main_src, "--cache-root", str(inc_cache))
            warm_chk_diags = self._assert_diags("x7_warm_check", res_warm_chk, data_warm_chk, codes={"E0835"})
            warm_bld_diags = self._assert_build_err(
                "x7_warm_build",
                main_src,
                release=False,
                cache_dir=inc_cache,
                codes={"E0835"},
            )
            clean_bld_diags = self._assert_build_err(
                "x7_clean_build_33",
                main_src,
                release=False,
                cache_dir=clean_err_cache,
                codes={"E0835"},
            )
            self.assertEqual(
                [(d.get("code"), d.get("message")) for d in warm_chk_diags],
                [(d.get("code"), d.get("message")) for d in clean_bld_diags],
            )
            self.assertEqual(
                [(d.get("code"), d.get("message")) for d in warm_bld_diags],
                [(d.get("code"), d.get("message")) for d in clean_bld_diags],
            )

            # Restore 32 -> warm build passes again.
            wire_defs.write_text(orig_wire, encoding="utf-8")
            self._build_and_run(main_src, release=False, suffix="_restored", cache_dir=inc_cache)

        # --- X8 (07 + 15 + 16): Returned view routed through option, union, generic id, enum match ---

        def test_x8_returned_view_loan_survives_option_union_id_match(self) -> None:
            common = """import std::string::String;
import std::string::StringView;

enum Which {
    primary,
    secondary,
}

fn id<ref T>(x: T): T from x {
    return move x;
}

fn pick_union(a: StringView, b: StringView, which: Which): StringView? {
    let chosen: StringView = match which {
        .primary => id(a),
        .secondary => id(b),
    };
    return chosen;
}
"""
            ok_src = self._assert_check_ok(
                "x8_view_loan_ok",
                f"""module main;
    {common}
    fn main(): i32 {{
        let s1 = String::from("alpha");
        let s2 = String::from("beta");
        let opt = pick_union(s1.view(), s2.view(), Which::primary);
        let v = opt ?? return 1;
        assert(v.byte_len() == 5 && v.starts_with("alpha"));
        return 0;
    }}
    """,
            )
            self._build_and_run(ok_src, release=False)

            # Mutating primary source while returned view live -> E0202
            self._assert_check_err(
                "x8_view_loan_mut_primary",
                f"""module main;
    {common}
    fn main(): i32 {{
        var s1 = String::from("alpha");
        let s2 = String::from("beta");
        let opt = pick_union(s1.view(), s2.view(), Which::primary);
        let v = opt ?? return 1;
        s1.push_str("!");
        return v.byte_len() as i32;
    }}
    """,
                codes={"E0202"},
            )

            # Mutating secondary (conservative union) source while returned view live -> E0202
            self._assert_check_err(
                "x8_view_loan_mut_secondary",
                f"""module main;
    {common}
    fn main(): i32 {{
        let s1 = String::from("alpha");
        var s2 = String::from("beta");
        let opt = pick_union(s1.view(), s2.view(), Which::primary);
        let v = opt ?? return 1;
        s2.push_str("!");
        return v.byte_len() as i32;
    }}
    """,
                codes={"E0202"},
            )

        # --- X9 (04 + 12): Parameter default rejections + const DEFAULT_CFG allowed ---

        def test_x9_param_defaults_collection_and_record(self) -> None:
            self._assert_check_err(
                "x9_reject_arraylist_param_default",
                """module main;
import std::collection::ArrayList;

fn f(xs: ArrayList<u32> = ArrayList<u32>::new()) {
    discard xs;
}

fn main() {}
""",
                forbid_ci=("internal error", "assertion failed", "panic"),
            )

            self._assert_check_err(
                "x9_reject_empty_record_param_default",
                """module main;

struct Cfg {
    retries: u32 = 3;
}

fn g(c: Cfg = {}) {
    discard c;
}

fn main() {}
""",
                forbid_ci=("internal error", "assertion failed", "panic"),
            )

            ok_src = self._assert_check_ok(
                "x9_const_default_cfg_ok",
                """module main;

struct Cfg {
    retries: u32 = 3;
    timeout: u32 = 250;
}

const DEFAULT_CFG: Cfg = {};

fn h(c: Cfg = DEFAULT_CFG): u32 {
    return c.retries + c.timeout;
}

fn main(): i32 {
    assert(h() == 253);
    let custom = Cfg { retries: 10, .. };
    assert(h(custom) == 260);
    return 0;
}
""",
            )
            self._build_and_run(ok_src, release=False)
            self._build_and_run(ok_src, release=True)

        # --- X10 (01 + 08): Guard return match + cleanup + double-format idempotence ---

        def test_x10_guard_return_match_cleanup_and_fmt(self) -> None:
            src = self._assert_check_ok(
                "x10_guard_return_match",
                """module main;
import std::cell::Cell;
import std::string::StringView;

thread_local static DROPS: Cell<u32> = Cell::new(0);

struct Guard {
    id: u32;
}

drop fn Guard(self: &mut Guard) {
    DROPS.set(DROPS.get() + 1);
}

fn hit_and(hits: &mut u32, value: u32): u32 {
    *hits += 1;
    return value;
}

fn eval_guard(opt: u32?, kind: StringView, hits: &mut u32): u32 {
    let owned = Guard { id: 1 };
    let v = opt ?? return match kind {
        "A" => hit_and(hits, 10),
        "B" => hit_and(hits, 20),
        _ => 30,
    };
    return v + owned.id;
}

fn main(): i32 {
    var hits: u32 = 0;

    DROPS.set(0);
    if (eval_guard(41, "A", &mut hits) != 42) { return 1; }
    if (hits != 0) { return 2; }
    if (DROPS.get() != 1) { return 3; }

    hits = 0;
    DROPS.set(0);
    if (eval_guard(null, "A", &mut hits) != 10) { return 4; }
    if (hits != 1) { return 5; }
    if (DROPS.get() != 1) { return 6; }

    hits = 0;
    DROPS.set(0);
    if (eval_guard(null, "B", &mut hits) != 20) { return 7; }
    if (hits != 1) { return 8; }
    if (DROPS.get() != 1) { return 9; }

    hits = 0;
    DROPS.set(0);
    if (eval_guard(null, "Z", &mut hits) != 30) { return 10; }
    if (hits != 0) { return 11; }
    if (DROPS.get() != 1) { return 12; }

    return 0;
}
""",
            )
            self._build_and_run(src, release=False, suffix="_pre_fmt")

            fmt1 = self._run(["fmt", str(src)])
            self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
            after_p1 = src.read_text(encoding="utf-8")

            fmt2 = self._run(["fmt", str(src)])
            self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
            after_p2 = src.read_text(encoding="utf-8")
            self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

            fmt_check = self._run(["fmt", "--check", str(src)])
            self.assertEqual(
                fmt_check.returncode,
                0,
                msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
            )

            self._build_and_run(src, release=False, suffix="_post_fmt")

        # --- Cache fail-closed: stale v23 std cache header rejected & recompiled cleanly ---

        def test_cache_fail_closed_stale_v23_header(self) -> None:
            fresh_std_cache = self.tmp / "fresh-std-cache"
            fresh_env = dict(self.env, AGNI_STD_CACHE=str(fresh_std_cache))
            src = self._write(
                "cache_probe.agni",
                """module main;
import std::string::String;

fn main(): i32 {
    let s = String::from("ok");
    return if (s.len() == 2) { 0 } else { 1 };
}
""",
            )

            # Warm fresh std cache via clean build & run.
            self._build_and_run(
                src,
                release=False,
                suffix="_warm",
                cache_dir=self.tmp / "cache-probe-1",
                env=fresh_env,
            )

            # Plant a stale v23 `.agnistd` file in the fresh AGNI_STD_CACHE directory.
            stale_header = b"AGMD01\x00\x00" + struct.pack("<II", 23, 0) + (b"\x00" * 32) + b"stale"
            stale_agnistd = fresh_std_cache / "stale_v23.agnistd"
            stale_agnistd.write_bytes(stale_header)

            # Also downgrade any generated snapshot/*.agnimod file header to version 23.
            snap_files = sorted((fresh_std_cache / "snapshot").glob("*.agnimod"))
            self.assertTrue(snap_files, msg=f"expected snapshot .agnimod file under {fresh_std_cache}")
            for snap in snap_files:
                raw = bytearray(snap.read_bytes())
                self.assertGreaterEqual(len(raw), 48, msg=f"unexpected short snapshot: {snap}")
                self.assertEqual(bytes(raw[:8]), b"AGMD01\x00\x00", msg=f"unexpected snapshot magic: {snap}")
                orig_ver = struct.unpack_from("<I", raw, 8)[0]
                self.assertGreater(orig_ver, 23, msg=f"expected snapshot version > 23, got {orig_ver}")
                struct.pack_into("<I", raw, 8, 23)
                snap.write_bytes(bytes(raw))

            # Rebuild with a fresh project cache so std cache load is exercised directly.
            res_chk, _ = self._check_json(src, env=fresh_env)
            self.assertEqual(
                res_chk.returncode,
                0,
                msg=f"check with stale v23 cache must fail closed and succeed:\n{res_chk.stdout}\n{res_chk.stderr}",
            )
            self._build_and_run(
                src,
                release=False,
                suffix="_after_v23",
                cache_dir=self.tmp / "cache-probe-2",
                env=fresh_env,
            )

            # Ensure snapshot files were rewritten with a current version (> 23).
            for snap in snap_files:
                rebuilt = snap.read_bytes()
                self.assertEqual(rebuilt[:8], b"AGMD01\x00\x00")
                rebuilt_ver = struct.unpack_from("<I", rebuilt, 8)[0]
                self.assertGreater(rebuilt_ver, 23, msg=f"snapshot {snap} still has stale version {rebuilt_ver}")

    return [("KilnBatch6IntegrationTests", KilnBatch6IntegrationTests)]


def _section_pattern_and_types_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set A (07A, 09A-C, 12A-C, 13A-C, 17A-D, 18A-B, Batch 5 controls)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    def _apply_edits(path: Path, edits: list[dict]) -> str:
        raw = path.read_bytes()
        for edit in sorted(edits, key=lambda e: (e["start_byte"], e["end_byte"]), reverse=True):
            start = edit["start_byte"]
            end = edit["end_byte"]
            raw = raw[:start] + edit["replacement"].encode("utf-8") + raw[end:]
        return raw.decode("utf-8")


    class KilnBatch6SetATests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-set-a-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(self, src: Path, expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
            exe = self.tmp / f"{src.stem}{EXE}"
            build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
            self.assertEqual(build.returncode, 0, msg=f"build failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(run.returncode, expect_exit, msg=f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
            return run

        # --- 07A: Optional borrowed views / null defaults ---

        def test_07a_optional_borrowed_views_positive_and_cross_module(self) -> None:
            self._write(
                "texmod.agni",
                """module texmod;
pub ref struct Texels: Copy {
    pub bytes: Slice<u8>;
}
pub ref struct Maps {
    pub color: Texels? = null;
    pub raw: Slice<u8>? = null;
}
pub fn tex_len(t: Texels? = null): usize {
    if let v = t { return v.bytes.len(); }
    return 0;
}
pub fn slice_len(s: Slice<u8>? = null): usize {
    if let v = s { return v.len(); }
    return 0;
}
pub fn explicit_only(s: Slice<u8>?): usize {
    if let v = s { return v.len(); }
    return 0;
}
""",
            )
            src = self._write(
                "opt_view_main.agni",
                """module main;
import texmod::{Texels, Maps, tex_len, slice_len, explicit_only};

ref struct LocalMaps {
    color: Texels? = null;
    raw: Slice<u8>? = null;
}

fn local_tex(t: Texels? = null): usize {
    if let v = t { return v.bytes.len(); }
    return 0;
}

fn local_slice(s: Slice<u8>? = null): usize {
    if let v = s { return v.len(); }
    return 0;
}

fn main(): i32 {
    if (explicit_only(null) != 0) { return 1; }
    if (local_tex() != 0) { return 2; }
    if (local_slice() != 0) { return 3; }
    if (tex_len() != 0) { return 4; }
    if (slice_len() != 0) { return 5; }
    let data: u8[3] = [1, 2, 3];
    let t = Texels { bytes: &data };
    if (local_tex(t) != 3) { return 6; }
    if (local_slice(&data) != 3) { return 7; }
    if (tex_len(t) != 3) { return 8; }
    if (slice_len(&data) != 3) { return 9; }
    if (tex_len(null) != 0) { return 10; }
    if (slice_len(null) != 0) { return 11; }
    let omitted = Maps { .. };
    let explicit = Maps { color: null, raw: null };
    if (omitted.color != null || omitted.raw != null) { return 12; }
    if (explicit.color != null || explicit.raw != null) { return 13; }
    var lm = LocalMaps { .. };
    if (lm.color != null || lm.raw != null) { return 14; }
    lm.color = t;
    lm.raw = &data;
    if let c = lm.color {
        if (c.bytes.len() != 3) { return 15; }
    } else {
        return 16;
    }
    return 0;
}
""",
            )
            self._build_and_run(src)

            unused_src = self._write(
                "opt_view_unused.agni",
                """module main;
ref struct Texels { bytes: Slice<u8>; }
ref struct UnusedMaps { color: Texels? = null; raw: Slice<u8>? = null; }
fn helper(s: Slice<u8>? = null): usize {
    if let v = s { return v.len(); }
    return 0;
}
fn main(): i32 {
    let data: u8[2] = [9, 8];
    return if (helper(&data) == 2) { 0 } else { 1 };
}
""",
            )
            self._build_and_run(unused_src)

        def test_07a_owner_invalidation_and_negatives(self) -> None:
            inval = self._write(
                "opt_view_inval.agni",
                """module main;
import std::collection::ArrayList;

fn main(): i32 {
    var owner = ArrayList<u8>::new();
    owner.push(1);
    var view: Slice<u8>? = owner.as_slice();
    owner.push(2);
    if let v = view {
        return v.len() as i32;
    }
    return 0;
}
""",
            )
            res, _ = self._check_json(inval)
            self.assertNotEqual(res.returncode, 0, msg="owner mutation while optional view live must be rejected")

            non_opt = self._write(
                "opt_view_non_opt.agni",
                """module main;
fn f(s: Slice<u8>): usize { return s.len(); }
fn main(): usize { return f(null); }
""",
            )
            res2, _ = self._check_json(non_opt)
            self.assertNotEqual(res2.returncode, 0)

            global_ref = self._write(
                "opt_view_global.agni",
                """module main;
static BAD: Slice<u8> = null;
fn main(): i32 { return BAD.len() as i32; }
""",
            )
            res3, _ = self._check_json(global_ref)
            self.assertNotEqual(res3.returncode, 0)

        # --- 09A-C: Empty slice literal diagnostics and machine-applicable fixes ---

        def test_09a_empty_slice_machine_applicable_fixes(self) -> None:
            cases = [
                (
                    "ret_plain",
                    "module main;\nimport std::slice;\nfn f(): Slice<u32> { return []; }\nfn main(): usize { return f().len(); }\n",
                ),
                (
                    "ret_borrow",
                    "module main;\nimport std::slice;\nfn f(): Slice<u32> { return &[]; }\nfn main(): usize { return f().len(); }\n",
                ),
                (
                    "call_arg_plain",
                    "module main;\nimport std::slice;\nfn take(s: Slice<u32>): usize { return s.len(); }\nfn main(): usize { return take([]); }\n",
                ),
                (
                    "call_arg_borrow",
                    "module main;\nimport std::slice;\nfn take(s: Slice<u32>): usize { return s.len(); }\nfn main(): usize { return take(&[]); }\n",
                ),
                (
                    "type_alias",
                    "module main;\nimport std::slice;\ntype U32s = Slice<u32>;\nfn take(s: U32s): usize { return s.len(); }\nfn main(): usize { return take(&[]); }\n",
                ),
                (
                    "struct_field",
                    "module main;\nimport std::slice;\nref struct Bag { items: Slice<u32>; }\nfn main(): usize { let b = Bag { items: &[] }; return b.items.len(); }\n",
                ),
                (
                    "nested_call",
                    "module main;\nimport std::slice;\nfn inner(s: Slice<u32>): usize { return s.len(); }\nfn outer(n: usize): usize { return n; }\nfn main(): usize { return outer(inner(&[])); }\n",
                ),
            ]
            for name, code in cases:
                with self.subTest(case=name):
                    src = self._write(f"s09_{name}.agni", code)
                    res, data = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} should fail check")
                    e0102 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0102"]
                    self.assertEqual(len(e0102), 1, msg=f"{name} expected single E0102, got: {data}")
                    fixes = e0102[0].get("fixes", [])
                    self.assertTrue(fixes, msg=f"{name} expected fix: {e0102[0]}")
                    self.assertEqual(fixes[0].get("applicability"), "machine_applicable", msg=fixes[0])
                    edits = fixes[0].get("edits", [])
                    self.assertTrue(edits, msg=fixes[0])
                    self.assertEqual(edits[0].get("replacement"), "slice::empty()", msg=edits[0])
                    fixed_code = _apply_edits(src, edits)
                    self.assertNotIn("&slice::empty()", fixed_code, msg=fixed_code)
                    fixed_path = self._write(f"s09_{name}_fixed.agni", fixed_code)
                    check_fixed, data_fixed = self._check_json(fixed_path)
                    self.assertEqual(check_fixed.returncode, 0, msg=f"{name} fixed failed:\n{fixed_code}\n{data_fixed}")

        def test_09b_c_no_invalid_fix_and_fixed_zero_array(self) -> None:
            no_import = self._write(
                "s09_no_import.agni",
                "module main;\nfn f(): Slice<u32> { return &[]; }\nfn main(): usize { return f().len(); }\n",
            )
            res, data = self._check_json(no_import)
            self.assertNotEqual(res.returncode, 0)
            for d in data.get("diagnostics", []):
                self.assertFalse(d.get("fixes"), msg=f"missing std::slice must not emit invalid fix: {d}")

            shadowed = self._write(
                "s09_shadowed.agni",
                """module main;
import std::slice;
fn f(slice: i32): Slice<u32> {
    discard slice;
    return &[];
}
fn main(): usize { return f(1).len(); }
""",
            )
            res2, data2 = self._check_json(shadowed)
            self.assertNotEqual(res2.returncode, 0)
            for d in data2.get("diagnostics", []):
                self.assertFalse(d.get("fixes"), msg=f"shadowed slice must not emit invalid fix: {d}")

            mut_slice = self._write(
                "s09_mut.agni",
                """module main;
import std::slice;
fn take_mut(s: SliceMut<u32>): usize { return s.len(); }
fn main(): usize { return take_mut(&mut []); }
""",
            )
            res3, data3 = self._check_json(mut_slice)
            self.assertNotEqual(res3.returncode, 0)
            combined = res3.stdout + res3.stderr
            self.assertIn("mut", combined.lower())
            for d in data3.get("diagnostics", []):
                for fix in d.get("fixes", []):
                    for edit in fix.get("edits", []):
                        self.assertNotEqual(edit.get("replacement"), "slice::empty()", msg=d)

            zero_arr = self._write(
                "s09_zero_arr.agni",
                """module main;
fn main(): i32 {
    let a: u32[0] = [];
    discard a;
    return 0;
}
""",
            )
            self._build_and_run(zero_arr)

        # --- 12A-C: Parameter defaults ---

        def test_12a_c_named_const_defaults_and_rejections(self) -> None:
            self._write(
                "limits_mod.agni",
                """module limits_mod;
pub struct Limits: Copy {
    pub cap: i32;
}
pub const DEFAULT_LIMITS: Limits = Limits { cap: 7 };
pub fn read_cap(limits: Limits = DEFAULT_LIMITS): i32 {
    return limits.cap;
}
""",
            )
            pos = self._write(
                "s12_pos.agni",
                """module main;
import limits_mod::{Limits, DEFAULT_LIMITS, read_cap};

const LOCAL_DEFAULT: Limits = Limits { cap: 11 };

fn local_cap(limits: Limits = LOCAL_DEFAULT): i32 {
    return limits.cap;
}

fn call_fp(fp: fn(Limits): i32, l: Limits): i32 {
    return fp(l);
}

fn main(): i32 {
    if (read_cap() != 7) { return 1; }
    if (read_cap(Limits { cap: 3 }) != 3) { return 2; }
    if (local_cap() != 11) { return 3; }
    if (local_cap(DEFAULT_LIMITS) != 7) { return 4; }
    if (call_fp(read_cap, Limits { cap: 5 }) != 5) { return 5; }
    return 0;
}
""",
            )
            self._build_and_run(pos)

            bad_inline = self._write(
                "s12_inline.agni",
                """module main;
struct Limits { cap: i32 = 1; }
fn f(limits: Limits = {}): i32 { return limits.cap; }
fn main(): i32 { return f(); }
""",
            )
            res, data = self._check_json(bad_inline)
            self.assertNotEqual(res.returncode, 0)
            msg_all = res.stdout + res.stderr
            self.assertIn("E0003", msg_all)
            self.assertIn("const", msg_all.lower(), msg=f"expected named-const hint: {data}")

            bad_ctor = self._write(
                "s12_ctor.agni",
                """module main;
struct Limits { cap: i32; }
fn make(): Limits { return Limits { cap: 1 }; }
fn f(limits: Limits = make()): i32 { return limits.cap; }
fn main(): i32 { return f(); }
""",
            )
            res2, _ = self._check_json(bad_ctor)
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("E0003", res2.stdout + res2.stderr)

            bad_fp = self._write(
                "s12_fp_arity.agni",
                """module main;
fn f(x: i32 = 1): i32 { return x; }
fn call_zero(fp: fn(): i32): i32 { return fp(); }
fn main(): i32 { return call_zero(f); }
""",
            )
            res3, _ = self._check_json(bad_fp)
            self.assertNotEqual(res3.returncode, 0)

        # --- 13A-C: Interpolation reference deref diagnostics and fix-its ---

        def test_13a_deref_machine_applicable_fixes(self) -> None:
            cases = [
                (
                    "u32_param",
                    "module main;\nimport std::io;\nfn show(v: &u32) { discard io::println($\"{v}\"); }\nfn main() { let n: u32 = 42; show(&n); }\n",
                    "42",
                ),
                (
                    "f64_param",
                    "module main;\nimport std::io;\nfn show(v: &f64) { discard io::println($\"{v}\"); }\nfn main() { let n: f64 = 2.5; show(&n); }\n",
                    "2.5",
                ),
                (
                    "u32_hex_param",
                    "module main;\nimport std::io;\nfn show(v: &u32) { discard io::println($\"{v:x}\"); }\nfn main() { let n: u32 = 255; show(&n); }\n",
                    "ff",
                ),
                (
                    "u32_hex_loop",
                    "module main;\nimport std::io;\nfn main() { let xs: u32[1] = [255]; for (item in &xs) { discard io::println($\"{item:x}\"); } }\n",
                    "ff",
                ),
            ]
            for name, code, expected in cases:
                with self.subTest(case=name):
                    src = self._write(f"s13_{name}.agni", code)
                    res, data = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} should fail check")
                    e0102 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0102"]
                    self.assertTrue(e0102, msg=f"{name} expected E0102: {data}")
                    fixes = e0102[0].get("fixes", [])
                    self.assertTrue(fixes, msg=f"{name} expected fix: {e0102[0]}")
                    self.assertEqual(fixes[0].get("applicability"), "machine_applicable", msg=fixes[0])
                    edits = fixes[0].get("edits", [])
                    self.assertTrue(edits and edits[0].get("replacement", "").startswith("*"), msg=edits)
                    fixed_path = self._write(f"s13_{name}_fixed.agni", _apply_edits(src, edits))
                    run = self._build_and_run(fixed_path)
                    self.assertIn(expected, run.stdout)

        def test_13b_c_no_invalid_fixes_and_describe_i128_preserved(self) -> None:
            dbl_ref = self._write(
                "s13_dbl.agni",
                'module main;\nimport std::string::String;\nfn f(v: &&u32): String { return String::format($"{v}"); }\n',
            )
            res, data = self._check_json(dbl_ref)
            self.assertNotEqual(res.returncode, 0)
            for d in data.get("diagnostics", []):
                for fix in d.get("fixes", []):
                    for edit in fix.get("edits", []):
                        rep = edit.get("replacement", "")
                        self.assertFalse(rep.startswith("*") and not rep.startswith("**"), msg=f"1-star fix on &&u32: {d}")

            f64_hex = self._write(
                "s13_f64_hex.agni",
                'module main;\nimport std::string::String;\nfn f(v: &f64): String { return String::format($"{v:x}"); }\n',
            )
            res2, data2 = self._check_json(f64_hex)
            self.assertNotEqual(res2.returncode, 0)
            for d in data2.get("diagnostics", []):
                self.assertFalse(d.get("fixes"), msg=f"&f64 with :x must not emit invalid fix: {d}")

            preserved = self._write(
                "s13_preserved.agni",
                """module main;
import std::fmt;
import std::io;
import std::string::StringView;

struct Tag: fmt::Describe { n: i32; }
fn Tag.description(): StringView {
    return "tag=5";
}

fn main(): i32 {
    let t = Tag { n: 5 };
    let big: i128 = 1234567890123456789012345;
    discard io::println($"{t}:{big}");
    return 0;
}
""",
            )
            run = self._build_and_run(preserved)
            self.assertIn("tag=5:1234567890123456789012345", run.stdout)

        # --- 17A-D: Unnamed record literals ---

        def test_17a_d_unnamed_record_literals_and_diagnostics(self) -> None:
            pos = self._write(
                "s17_pos.agni",
                """module main;
struct Point { x: i32; y: i32; }
fn sum(p: Point): i32 { return p.x + p.y; }
fn main(): i32 {
    let p: Point = { x: 2, y: 5 };
    if (p.x + p.y != 7) { return 1; }
    if (sum({ x: 3, y: 4 }) != 7) { return 2; }
    return 0;
}
""",
            )
            self._build_and_run(pos)

            stmt_pos = self._write(
                "s17_stmt.agni",
                """module main;
fn main() {
    let enabled = true;
    if (enabled) { x: 1, y: 2 }
}
""",
            )
            res, _ = self._check_json(stmt_pos)
            self.assertNotEqual(res.returncode, 0)
            combined = res.stdout + res.stderr
            self.assertIn("E0913", combined)
            self.assertIn("block", combined.lower())
            self.assertIn("type name", combined.lower())

            generic_arg = self._write(
                "s17_generic.agni",
                """module main;
struct Point { x: i32; y: i32; }
fn id<T>(v: T): T { return v; }
fn main() {
    let p = id({ x: 1, y: 2 });
    discard p;
}
""",
            )
            res2, _ = self._check_json(generic_arg)
            self.assertNotEqual(res2.returncode, 0)
            combined2 = res2.stdout + res2.stderr
            self.assertIn("E0102", combined2)
            self.assertIn("TypeName", combined2)

            # Stability regardless of import order for two identical-field structs.
            self._write("s17_m1.agni", "module s17_m1;\npub struct A { pub x: i32; pub y: i32; }\n")
            self._write("s17_m2.agni", "module s17_m2;\npub struct B { pub x: i32; pub y: i32; }\n")
            for idx, imports in enumerate(
                [
                    "import s17_m1::A;\nimport s17_m2::B;\n",
                    "import s17_m2::B;\nimport s17_m1::A;\n",
                ]
            ):
                src = self._write(
                    f"s17_order_{idx}.agni",
                    f"""module main;
    {imports}
    fn id<T>(v: T): T {{ return v; }}
    fn main() {{
        let p = id({{ x: 1, y: 2 }});
        discard p;
    }}
    """,
                )
                ro, _ = self._check_json(src)
                self.assertNotEqual(ro.returncode, 0, msg=f"order {idx} must stay rejected")
                self.assertIn("E0102", ro.stdout + ro.stderr)

        # --- 18A: Precise closure capture ---

        def test_18a_precise_closure_capture(self) -> None:
            pos = self._write(
                "s18a_pos.agni",
                """module main;
struct State { read_only: i32; counter: i32; }
fn run<F: Fn()>(f: &F) { f(); }
fn main(): i32 {
    var st = State { read_only: 10, counter: 0 };
    let r = fn(): i32 => st.read_only;
    st.counter += 5;
    if (r() + st.counter != 15) { return 1; }
    return 0;
}
""",
            )
            self._build_and_run(pos)

            conflict = self._write(
                "s18a_conflict.agni",
                """module main;
struct State { read_only: i32; counter: i32; }
fn main(): i32 {
    var st = State { read_only: 10, counter: 0 };
    let r = fn(): i32 => st.read_only;
    st.read_only += 1;
    return r();
}
""",
            )
            res, _ = self._check_json(conflict)
            self.assertNotEqual(res.returncode, 0, msg="conflicting write to captured field must be rejected")

            move_field = self._write(
                "s18a_move.agni",
                """module main;
import std::string::String;
struct Pair { label: String; count: i32; }
fn main(): i32 {
    var p = Pair { label: String::from("ok"), count: 1 };
    let get_len = fn(): usize => p.label.len();
    p.count += 2;
    return if (get_len() == 2 && p.count == 3) { 0 } else { 1 };
}
""",
            )
            self._build_and_run(move_field)

            non_share = self._write(
                "s18a_non_share.agni",
                """module main;
import std::cell::Cell;
struct Boxed { ro: i32; cell: Cell<i32>; }
fn main(): i32 {
    var b = Boxed { ro: 4, cell: Cell::new(1) };
    let get_ro = fn(): i32 => b.ro;
    b.cell.set(9);
    return if (get_ro() == 4 && b.cell.get() == 9) { 0 } else { 1 };
}
""",
            )
            self._build_and_run(non_share)

        # --- 18B: Package-owned @build::embed & @build::embed_text ---

        def test_18b_package_embed_and_out_of_root_refusal(self) -> None:
            pkg = self.tmp / "embed_pkg"
            (pkg / "src").mkdir(parents=True)
            (pkg / "assets").mkdir(parents=True)
            (pkg / "agni.toml").write_text('[package]\nname = "embed_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
            data_file = pkg / "assets" / "msg.txt"
            data_file.write_text("alpha", encoding="utf-8")
            (pkg / "src" / "main.agni").write_text(
                """module main;
import std::io;
import std::string::StringView;
const RAW: Slice<u8> = @build::embed("../assets/msg.txt");
const TXT: StringView = @build::embed_text("../assets/msg.txt");
fn main(): i32 {
    if (RAW.len() != TXT.byte_len()) { return 1; }
    discard io::println($"{TXT}");
    return 0;
}
""",
                encoding="utf-8",
            )
            r1 = self._run(["run", "--manifest-path", str(pkg / "agni.toml")])
            self.assertEqual(r1.returncode, 0, msg=f"embed run 1 failed:\n{r1.stdout}\n{r1.stderr}")
            self.assertIn("alpha", r1.stdout)

            data_file.write_text("beta!", encoding="utf-8")
            r2 = self._run(["run", "--manifest-path", str(pkg / "agni.toml")])
            self.assertEqual(r2.returncode, 0, msg=f"embed run 2 failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("beta!", r2.stdout)

            (self.tmp / "outside.txt").write_text("secret", encoding="utf-8")
            bad_pkg = self.tmp / "bad_embed_pkg"
            (bad_pkg / "src").mkdir(parents=True)
            (bad_pkg / "agni.toml").write_text('[package]\nname = "bad_embed_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
            (bad_pkg / "src" / "main.agni").write_text(
                """module main;
const BAD: Slice<u8> = @build::embed("../../outside.txt");
fn main(): i32 { return BAD.len() as i32; }
""",
                encoding="utf-8",
            )
            r_bad = self._run(["check", "--manifest-path", str(bad_pkg / "agni.toml")])
            self.assertNotEqual(r_bad.returncode, 0)
            combined = r_bad.stdout + r_bad.stderr
            self.assertIn("E0890", combined)
            self.assertIn("package that owns the file", combined)

        # --- Batch 5 controls ---

        def test_batch5_controls(self) -> None:
            src = self._write(
                "b5_controls.agni",
                """module main;
import std::slice;
import std::string::String;
import std::string::StringView;

enum Event { none, key { code: i32, mods: i32 } }

fn ignore_two(_: i32, _: i32): i32 { return 1; }

fn first_ref(a: &i32, b: &i32): &i32 from a {
    discard b;
    return a;
}

fn main(): i32 {
    // FR-324/394
    let ev = Event::key { code: 13, mods: 1 };
    let code = match ev {
        .key { code, .. } => code,
        .none => 0,
    };
    if (code != 13) { return 1; }

    // FR-507
    let names: StringView[2] = ["alpha", "beta"];
    let view: Slice<StringView> = &names;
    let needle: StringView = "beta";
    if (!view.contains(&needle)) { return 2; }

    // FR-509
    let big: i128 = -170141183460469231731687303715884105727 - 1;
    let s = String::format($"{big}");
    if (s.view() != "-170141183460469231731687303715884105728") { return 3; }

    // FR-512
    if (ignore_two(1, 2) != 1) { return 4; }

    // FR-518
    var acc: i32 = 0;
    for ((a, b) in [(1, 2), (3, 4)]) { acc += *a + *b; }
    if (acc != 10) { return 5; }

    // FR-527
    let pair: (i32, i32)? = (3, 4);
    var sum: i32 = 0;
    if let (x, z) = pair { sum = x + z; }
    if (sum != 7) { return 6; }

    // FR-383
    let x: i32 = 7;
    let y: i32 = 9;
    if (*first_ref(&x, &y) != 7) { return 7; }

    return 0;
}
""",
            )
            self._build_and_run(src)

            # FR-402: collision line
            coll = self._write(
                "b5_fr402.agni",
                "module main;\nstruct S { foo: i32; }\nfn S.foo(): i32 { return self.foo; }\n",
            )
            res, _ = self._check_json(coll)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("foo", res.stdout + res.stderr)

    return [("KilnBatch6SetATests", KilnBatch6SetATests)]


def _section_share_capability_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set D (Topic 05 / FR-28: `&(Interface + Share)`)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    COMMON_IFACE = r'''interface Executor {
    fn run(x: i32): i32;
}

struct Good: Executor {
    base: i32;
}
fn Good.run(x: i32): i32 {
    return self.base + x;
}

struct Good2: Executor {
    scale: i32;
}
fn Good2.run(x: i32): i32 {
    return self.scale * x;
}

fn require_share<ref T: Share>(x: T) {
    discard move x;
}
fn require_transfer<ref T: Transfer>(x: T) {
    discard move x;
}
fn require_reload_safe<ref T: ReloadSafe>() {}
fn require_transfer_val<T: Transfer>(x: T) {
    discard move x;
}
fn id<ref T>(x: T): T from x {
    return move x;
}
'''


    class KilnBatch6ShareTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-share-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_json(
            self,
            src: Path,
            exe: Path,
            cache_dir: Path,
            *extra: str,
        ) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(
                ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra]
            )
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        @staticmethod
        def _diag_text(diag: dict) -> str:
            parts: list[str] = []
            for key in ("message", "help", "note"):
                val = diag.get(key)
                if isinstance(val, str):
                    parts.append(val)
            for key in ("notes", "helps", "hints", "suggestions"):
                items = diag.get(key)
                if isinstance(items, list):
                    for item in items:
                        if isinstance(item, str):
                            parts.append(item)
                        elif isinstance(item, dict):
                            for sub in ("message", "text", "replacement"):
                                if isinstance(item.get(sub), str):
                                    parts.append(item[sub])
            for rel in diag.get("related") or []:
                if isinstance(rel, dict) and isinstance(rel.get("message"), str):
                    parts.append(rel["message"])
            return "\n".join(parts)

        def _assert_check_ok(self, name: str, code: str) -> None:
            src = self._write(f"{name}.agni", code)
            res, data = self._check_json(src)
            self.assertEqual(
                res.returncode,
                0,
                msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
            )

        def _assert_check_err(
            self,
            name: str,
            code: str,
            *,
            codes: set[str] | None = None,
            contains: tuple[str, ...] = (),
            forbid_ci: tuple[str, ...] = (),
        ) -> list[dict]:
            src = self._write(f"{name}.agni", code)
            res, data = self._check_json(src)
            self.assertNotEqual(
                res.returncode,
                0,
                msg=f"{name} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
            )
            diags = data.get("diagnostics") or []
            self.assertTrue(diags, msg=f"{name} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
            got_codes = {d.get("code") for d in diags if d.get("code")}
            if codes is not None:
                self.assertTrue(
                    got_codes & codes,
                    msg=f"{name}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
                )
                matching = [d for d in diags if d.get("code") in codes]
            else:
                matching = diags
            combined = "\n".join(self._diag_text(d) for d in matching)
            for needle in contains:
                self.assertIn(needle, combined, msg=f"{name}: missing {needle!r} in:\n{combined}")
            combined_lower = combined.lower()
            for bad in forbid_ci:
                self.assertNotIn(bad.lower(), combined_lower, msg=f"{name}: unexpected {bad!r} in:\n{combined}")
            return matching

        # --- 05A: Concrete shareability & non-transferable referent ---

        def test_05a_concrete_shareability_and_non_transferable_referent(self) -> None:
            # Good (Share + Transfer) coerces to &(Executor + Share), satisfies Share + Transfer
            self._assert_check_ok(
                "t05a_good_share_transfer",
                f"""module main;
    {COMMON_IFACE}
    fn main(): i32 {{
        let good = Good {{ base: 10 }};
        let q: &(Executor + Share) = &good;
        require_share(q);
        require_transfer(q);
        return q.run(5);
    }}
    """,
            )

            # &(Executor + Share) is NOT ReloadSafe
            self._assert_check_err(
                "t05a_good_not_reload_safe",
                f"""module main;
    {COMMON_IFACE}
    fn main(): i32 {{
        require_reload_safe<&(Executor + Share)>();
        return 0;
    }}
    """,
                codes={"E0863", "E0864"},
                contains=("ReloadSafe",),
            )

            # BadPtr (holds optional raw pointer u8*?) rejected with E0863 naming BadPtr/raw and NOT suggesting unsafe
            self._assert_check_err(
                "t05a_bad_ptr",
                f"""module main;
    {COMMON_IFACE}
    struct BadPtr: Executor {{
        raw: u8*?;
    }}
    fn BadPtr.run(x: i32): i32 {{
        return x;
    }}
    fn main(): i32 {{
        let bad = BadPtr {{ raw: null }};
        let q: &(Executor + Share) = &bad;
        return q.run(1);
    }}
    """,
                codes={"E0863"},
                contains=("BadPtr",),
                forbid_ci=("unsafe",),
            )

            # BadOptOut (explicit impl not Share) rejected with E0863 naming BadOptOut and NOT suggesting unsafe
            self._assert_check_err(
                "t05a_bad_optout",
                f"""module main;
    {COMMON_IFACE}
    struct BadOptOut: Executor {{
        v: i32;
    }}
    BadOptOut impl not Share;
    fn BadOptOut.run(x: i32): i32 {{
        return self.v + x;
    }}
    fn main(): i32 {{
        let bad = BadOptOut {{ v: 7 }};
        let q: &(Executor + Share) = &bad;
        return q.run(1);
    }}
    """,
                codes={"E0863"},
                contains=("BadOptOut",),
                forbid_ci=("unsafe",),
            )

            # SharedOnly (Share, NOT Transfer): value itself fails Transfer, &(Executor + Share) passes both
            self._assert_check_ok(
                "t05a_shared_only_ref_passes",
                f"""module main;
    {COMMON_IFACE}
    struct SharedOnly: Executor {{
        v: i32;
    }}
    SharedOnly impl not Transfer;
    fn SharedOnly.run(x: i32): i32 {{
        return self.v + x;
    }}
    fn main(): i32 {{
        let s = SharedOnly {{ v: 20 }};
        let q: &(Executor + Share) = &s;
        require_share(q);
        require_transfer(q);
        return q.run(2);
    }}
    """,
            )
            self._assert_check_err(
                "t05a_shared_only_val_fails_transfer",
                f"""module main;
    {COMMON_IFACE}
    struct SharedOnly: Executor {{
        v: i32;
    }}
    SharedOnly impl not Transfer;
    fn SharedOnly.run(x: i32): i32 {{
        return self.v + x;
    }}
    fn main(): i32 {{
        let s = SharedOnly {{ v: 20 }};
        require_transfer_val(s);
        return 0;
    }}
    """,
                codes={"E0863"},
                contains=("Transfer",),
            )

        # --- 05B: Propagation, generics, fields, optionals, branches, imports, variance & syntax ---

        def test_05b_propagation_generics_fields_optionals_branches_imports_variance_and_syntax(self) -> None:
            # Generic qualify<E: Executor + Share> passes and runs
            gen_src = self._write(
                "t05b_generic_qualify.agni",
                f"""module main;
    {COMMON_IFACE}
    fn qualify<E: Executor + Share>(e: &E): &(Executor + Share) from e {{
        return e;
    }}
    fn main(): i32 {{
        let g = Good {{ base: 10 }};
        let q = qualify(&g);
        require_share(q);
        require_transfer(q);
        let q2 = id<&(Executor + Share)>(&g);
        if (q.run(5) != 15) {{ return 1; }}
        if (q2.run(7) != 17) {{ return 2; }}
        return 0;
    }}
    """,
            )
            self._build_and_run(gen_src)

            # Unconstrained generic fn bad_qualify<E: Executor> fails E0863
            self._assert_check_err(
                "t05b_bad_qualify",
                f"""module main;
    {COMMON_IFACE}
    fn bad_qualify<E: Executor>(e: &E): &(Executor + Share) from e {{
        return e;
    }}
    fn main(): i32 {{
        let g = Good {{ base: 1 }};
        return bad_qualify(&g).run(1);
    }}
    """,
                codes={"E0863"},
                contains=("Share",),
            )

            # ParallelHandle, optional &(Executor + Share)?, Wrap<&(Executor + Share)>
            self._assert_check_ok(
                "t05b_fields_and_optionals_ok",
                f"""module main;
    {COMMON_IFACE}
    ref struct ParallelHandle {{
        executor: &(Executor + Share);
    }}
    ref struct Wrap<ref T> {{
        item: T?;
    }}
    fn main(): i32 {{
        let g = Good {{ base: 4 }};
        let q: &(Executor + Share) = &g;
        let h = ParallelHandle {{ executor: q }};
        require_share(h);
        require_transfer(h);

        let opt: &(Executor + Share)? = q;
        require_share(opt);
        require_transfer(opt);

        let w = Wrap<&(Executor + Share)> {{ item: q }};
        require_share(w);
        require_transfer(w);
        return 0;
    }}
    """,
            )

            # ReloadSafe fails for ParallelHandle, &(Executor + Share)?, and Wrap<&(Executor + Share)>
            for label, ty_expr in (
                ("parallel_handle", "ParallelHandle"),
                ("optional", "&(Executor + Share)?"),
                ("wrap", "Wrap<&(Executor + Share)>"),
            ):
                with self.subTest(reload_safe_reject=label):
                    self._assert_check_err(
                        f"t05b_reload_safe_{label}",
                        f"""module main;
    {COMMON_IFACE}
    ref struct ParallelHandle {{
        executor: &(Executor + Share);
    }}
    ref struct Wrap<ref T> {{
        item: T?;
    }}
    fn main(): i32 {{
        require_reload_safe<{ty_expr}>();
        return 0;
    }}
    """,
                        codes={"E0863", "E0864"},
                        contains=("ReloadSafe",),
                    )

            # Wrap<&Executor> fails Share and Transfer with E0863 mentioning Share
            for bound_name, helper in (("share", "require_share"), ("transfer", "require_transfer")):
                with self.subTest(wrap_plain=bound_name):
                    self._assert_check_err(
                        f"t05b_wrap_plain_{bound_name}",
                        f"""module main;
    {COMMON_IFACE}
    ref struct Wrap<ref T> {{
        item: T?;
    }}
    fn main(): i32 {{
        let g = Good {{ base: 4 }};
        let p: &Executor = &g;
        let w = Wrap<&Executor> {{ item: p }};
        {helper}(w);
        return 0;
    }}
    """,
                        codes={"E0863"},
                        contains=("Share",),
                    )

            # Forgetting &(Executor + Share) -> &Executor succeeds; upgrade back fails E0863
            self._assert_check_ok(
                "t05b_forget_ok",
                f"""module main;
    {COMMON_IFACE}
    fn main(): i32 {{
        let g = Good {{ base: 3 }};
        let q: &(Executor + Share) = &g;
        let p: &Executor = q;
        return p.run(4);
    }}
    """,
            )
            self._assert_check_err(
                "t05b_upgrade_fail",
                f"""module main;
    {COMMON_IFACE}
    fn main(): i32 {{
        let g = Good {{ base: 3 }};
        let q: &(Executor + Share) = &g;
        let p: &Executor = q;
        let q2: &(Executor + Share) = p;
        return q2.run(4);
    }}
    """,
                codes={"E0863"},
                contains=("Share",),
            )

            # Branch joins
            self._assert_check_ok(
                "t05b_branch_joins_ok",
                f"""module main;
    {COMMON_IFACE}
    fn expected_qual_concrete(cond: bool): i32 {{
        let a = Good {{ base: 2 }};
        let b = Good2 {{ scale: 3 }};
        let chosen: &(Executor + Share) = if (cond) {{ &a }} else {{ &b }};
        require_share(chosen);
        return chosen.run(4);
    }}
    fn expected_plain_mixed(cond: bool): i32 {{
        let a = Good {{ base: 2 }};
        let b = Good2 {{ scale: 3 }};
        let q: &(Executor + Share) = &a;
        let p: &Executor = &b;
        let chosen: &Executor = if (cond) {{ q }} else {{ p }};
        return chosen.run(4);
    }}
    fn unhinted_mixed(cond: bool): i32 {{
        let a = Good {{ base: 2 }};
        let b = Good2 {{ scale: 3 }};
        let q: &(Executor + Share) = &a;
        let p: &Executor = &b;
        let chosen = if (cond) {{ q }} else {{ p }};
        return chosen.run(4);
    }}
    fn unhinted_both_qual(cond: bool): i32 {{
        let a = Good {{ base: 2 }};
        let b = Good2 {{ scale: 3 }};
        let q1: &(Executor + Share) = &a;
        let q2: &(Executor + Share) = &b;
        let chosen = if (cond) {{ q1 }} else {{ q2 }};
        require_share(chosen);
        return chosen.run(4);
    }}
    fn main(): i32 {{
        return expected_qual_concrete(true) + expected_plain_mixed(false) + unhinted_mixed(true) + unhinted_both_qual(false);
    }}
    """,
            )

            self._assert_check_err(
                "t05b_branch_expected_qual_mixed_fail",
                f"""module main;
    {COMMON_IFACE}
    fn bad(cond: bool): i32 {{
        let a = Good {{ base: 2 }};
        let b = Good2 {{ scale: 3 }};
        let q: &(Executor + Share) = &a;
        let p: &Executor = &b;
        let chosen: &(Executor + Share) = if (cond) {{ q }} else {{ p }};
        return chosen.run(4);
    }}
    fn main(): i32 {{ return bad(true); }}
    """,
                codes={"E0863"},
                contains=("Share",),
            )

            self._assert_check_err(
                "t05b_branch_unhinted_mixed_not_share",
                f"""module main;
    {COMMON_IFACE}
    fn bad(cond: bool): i32 {{
        let a = Good {{ base: 2 }};
        let b = Good2 {{ scale: 3 }};
        let q: &(Executor + Share) = &a;
        let p: &Executor = &b;
        let chosen = if (cond) {{ q }} else {{ p }};
        require_share(chosen);
        return chosen.run(4);
    }}
    fn main(): i32 {{ return bad(true); }}
    """,
                codes={"E0863"},
                contains=("Share",),
            )

            # Mutable storage variance
            self._assert_check_err(
                "t05b_slot_assign_plain_fail",
                f"""module main;
    {COMMON_IFACE}
    fn main(): i32 {{
        let a = Good {{ base: 1 }};
        let b = Good2 {{ scale: 2 }};
        var slot: &(Executor + Share) = &a;
        let p: &Executor = &b;
        slot = p;
        return slot.run(1);
    }}
    """,
                codes={"E0863"},
                contains=("Share",),
            )
            self._assert_check_err(
                "t05b_slot_mut_ref_invariance_fail",
                f"""module main;
    {COMMON_IFACE}
    fn take_mut_plain(p: &mut &Executor) {{
        discard p;
    }}
    fn main(): i32 {{
        let a = Good {{ base: 1 }};
        var slot: &(Executor + Share) = &a;
        take_mut_plain(&mut slot);
        return slot.run(1);
    }}
    """,
            )

            # Qualified path across modules &(other::Executor + Share)
            self._write(
                "other.agni",
                """module other;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct RemoteGood: Executor {
    pub delta: i32;
}
pub fn RemoteGood.run(x: i32): i32 {
    return self.delta + x;
}
""",
            )
            self._assert_check_ok(
                "t05b_qualified_cross_module",
                """module main;
import other;
fn require_share<ref T: Share>(x: T) { discard move x; }
fn main(): i32 {
    let r = other::RemoteGood { delta: 10 };
    let q: &(other::Executor + Share) = &r;
    require_share(q);
    return q.run(5);
}
""",
            )

            # Multi-module warm rebuild invalidation: Share -> non-Share must fail warm rebuild
            inv_dir = self.tmp / "inv_pkg"
            inv_dir.mkdir(parents=True, exist_ok=True)
            dep_file = inv_dir / "dep.agni"
            main_file = inv_dir / "main.agni"
            cache_dir = inv_dir / "cache"
            exe = inv_dir / f"inv_main{EXE}"

            dep_file.write_text(
                """module dep;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct DepExec: Executor {
    pub v: i32;
}
pub fn DepExec.run(x: i32): i32 {
    return self.v + x;
}
""",
                encoding="utf-8",
            )
            main_file.write_text(
                """module main;
import dep::{Executor, DepExec};
fn main(): i32 {
    let d = DepExec { v: 7 };
    let q: &(Executor + Share) = &d;
    return q.run(3) - 10;
}
""",
                encoding="utf-8",
            )
            r_ok, _ = self._build_json(main_file, exe, cache_dir)
            self.assertEqual(r_ok.returncode, 0, msg=f"initial build failed:\n{r_ok.stdout}\n{r_ok.stderr}")

            dep_file.write_text(
                """module dep;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct DepExec: Executor {
    pub v: i32;
}
DepExec impl not Share;
pub fn DepExec.run(x: i32): i32 {
    return self.v + x;
}
""",
                encoding="utf-8",
            )
            r_bad, d_bad = self._build_json(main_file, exe, cache_dir)
            self.assertNotEqual(r_bad.returncode, 0, msg="warm rebuild must reject DepExec after impl not Share")
            codes_bad = {d.get("code") for d in d_bad.get("diagnostics") or []}
            self.assertIn("E0863", codes_bad, msg=f"expected E0863 on warm rebuild, got:\n{d_bad}")

            # Syntax / formation rejections
            syntax_rejects = [
                ("mut_ref", "fn f(x: &mut (Executor + Share)) {}"),
                ("own_ref", "fn f(x: own (Executor + Share)) {}"),
                ("bare", "fn f(x: (Executor + Share)) {}"),
                ("reversed_order", "fn f(x: &(Share + Executor)) {}"),
                ("transfer_instead", "fn f(x: &(Executor + Transfer)) {}"),
                ("dup_share", "fn f(x: &(Executor + Share + Share)) {}"),
                ("nested_dup_share", "fn f(x: &((Executor + Share) + Share)) {}"),
                ("share_and_transfer", "fn f(x: &(Executor + Share + Transfer)) {}"),
                ("non_iface_u32", "fn f(x: &(u32 + Share)) {}"),
                ("non_iface_fn", "fn f(x: &(Fn(): u32 + Share)) {}"),
            ]
            for label, decl in syntax_rejects:
                with self.subTest(syntax_reject=label):
                    self._assert_check_err(
                        f"t05b_syntax_{label}",
                        f"""module main;
    {COMMON_IFACE}
    {decl}
    fn main(): i32 {{ return 0; }}
    """,
                    )

            # Arithmetic comparison with parenthesized `+` must not mis-parse as type arguments
            self._assert_check_ok(
                "t05b_arith_cmp_not_type_args",
                """module main;
fn f(x: bool, y: bool): i32 {
    if (x && y) { return 1; }
    return 0;
}
fn main(): i32 {
    let a: i32 = 1;
    let b: i32 = 2;
    let c: i32 = 3;
    let d: i32 = 4;
    let e: i32 = 5;
    return f(a < (b + c), d > (e));
}
""",
            )

        # --- 05C: Lifetime & concurrency soundness ---

        def test_05c_lifetime_and_concurrency_soundness(self) -> None:
            # Returning &(Executor + Share) borrowing local object fails E0204
            self._assert_check_err(
                "t05c_return_local_escape",
                f"""module main;
    {COMMON_IFACE}
    fn escape(): &(Executor + Share) {{
        let local = Good {{ base: 9 }};
        return &local;
    }}
    fn main(): i32 {{
        return escape().run(1);
    }}
    """,
                codes={"E0204"},
            )

            # Plain &Executor fails require_share and require_transfer with E0863 mentioning Share
            for helper in ("require_share", "require_transfer"):
                with self.subTest(plain_executor=helper):
                    self._assert_check_err(
                        f"t05c_plain_{helper}",
                        f"""module main;
    {COMMON_IFACE}
    fn main(): i32 {{
        let g = Good {{ base: 1 }};
        let p: &Executor = &g;
        {helper}(p);
        return 0;
    }}
    """,
                        codes={"E0863"},
                        contains=("Share",),
                    )

            # Escaping unscoped thread::start capturing &(Executor + Share) fails borrow/owned-closure check
            res_thread, data_thread = self._check_json(
                self._write(
                    "t05c_escape_thread_start.agni",
                    f"""module main;
    import std::thread;
    {COMMON_IFACE}
    fn main(): i32 {{
        let g = Good {{ base: 5 }};
        let h: &(Executor + Share) = &g;
        let t = thread::start(fn [move h](): i32 {{
            return h.run(1);
        }});
        return t.join().unwrap_or(0);
    }}
    """,
                )
            )
            self.assertNotEqual(res_thread.returncode, 0, msg="escaping thread::start capturing &(Executor + Share) must fail")
            thread_diags = data_thread.get("diagnostics") or []
            self.assertTrue(thread_diags, msg=f"expected diagnostics for escaping thread::start, got: {data_thread}")
            thread_codes = {d.get("code") for d in thread_diags if d.get("code")}
            self.assertNotEqual(
                thread_codes,
                {"E0863"},
                msg=f"expected borrow/owned-closure rejection (not just E0863), got: {data_thread}",
            )

            # Boxed escaping closure `new fn [move h]()` capturing &(Executor + Share) fails borrow/owned-closure check
            res_box, data_box = self._check_json(
                self._write(
                    "t05c_escape_boxed_closure.agni",
                    f"""module main;
    {COMMON_IFACE}
    fn make_task(h: &(Executor + Share)): own FnOnce(): i32 {{
        return new fn [move h](): i32 {{
            return h.run(1);
        }};
    }}
    fn main(): i32 {{
        let g = Good {{ base: 5 }};
        let h: &(Executor + Share) = &g;
        let f = make_task(h);
        return f();
    }}
    """,
                )
            )
            self.assertNotEqual(res_box.returncode, 0, msg="boxed closure capturing &(Executor + Share) must fail")
            box_diags = data_box.get("diagnostics") or []
            self.assertTrue(box_diags, msg=f"expected diagnostics for boxed closure escape, got: {data_box}")
            box_codes = {d.get("code") for d in box_diags if d.get("code")}
            self.assertNotEqual(
                box_codes,
                {"E0863"},
                msg=f"expected borrow/owned-closure rejection (not just E0863), got: {data_box}",
            )

        # --- 05D: Layout parity, Debug+Release execution, double-format idempotence ---

        def test_05d_layout_parity_debug_release_and_formatter_idempotence(self) -> None:
            exec_src = self._write(
                "t05d_exec.agni",
                f"""module main;
    import std::memory;
    {COMMON_IFACE}
    ref struct ParallelHandle {{
        executor: &(Executor + Share);
    }}
    ref struct Wrap<ref T> {{
        item: T?;
    }}
    fn qualify<E: Executor + Share>(e: &E): &(Executor + Share) from e {{
        return e;
    }}
    fn main(): i32 {{
        // Layout parity with plain &Executor
        if (memory::size_of<&(Executor + Share)>() != memory::size_of<&Executor>()) {{ return 1; }}
        if (memory::align_of<&(Executor + Share)>() != memory::align_of<&Executor>()) {{ return 2; }}

        let g1 = Good {{ base: 10 }};
        let g2 = Good2 {{ scale: 3 }};

        // Plain &Executor dynamic dispatch
        let p1: &Executor = &g1;
        let p2: &Executor = &g2;
        if (p1.run(5) != 15) {{ return 3; }}
        if (p2.run(5) != 15) {{ return 4; }}

        // Qualified &(Executor + Share) dynamic dispatch
        let q1: &(Executor + Share) = &g1;
        let q2: &(Executor + Share) = &g2;
        if (q1.run(7) != 17) {{ return 5; }}
        if (q2.run(7) != 21) {{ return 6; }}

        // Generic qualify + explicit type argument id
        let gq1 = qualify(&g1);
        let gq2 = qualify(&g2);
        if (gq1.run(4) != 14) {{ return 7; }}
        if (gq2.run(4) != 12) {{ return 8; }}
        let eid = id<&(Executor + Share)>(&g1);
        if (eid.run(9) != 19) {{ return 9; }}

        // Struct field
        let h = ParallelHandle {{ executor: q2 }};
        if (h.executor.run(6) != 18) {{ return 10; }}

        // Optional & generic Wrap
        let opt: &(Executor + Share)? = q1;
        if let ex = opt {{
            if (ex.run(1) != 11) {{ return 11; }}
        }} else {{
            return 12;
        }}
        let w = Wrap<&(Executor + Share)> {{ item: q2 }};
        if let ex = w.item {{
            if (ex.run(2) != 6) {{ return 13; }}
        }} else {{
            return 14;
        }}

        // Branch join & forget
        let flag = true;
        let chosen: &(Executor + Share) = if (flag) {{ q1 }} else {{ q2 }};
        if (chosen.run(3) != 13) {{ return 15; }}
        let forgotten: &Executor = chosen;
        if (forgotten.run(3) != 13) {{ return 16; }}

        return 0;
    }}
    """,
            )
            self._build_and_run(exec_src, release=False)
            self._build_and_run(exec_src, release=True)

            # Formatter double-pass idempotence
            self._write(
                "fmtmod.agni",
                """module fmtmod;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct ModGood: Executor {
    pub k: i32;
}
pub fn ModGood.run(x: i32): i32 {
    return self.k + x;
}
""",
            )
            fmt_src = self._write(
                "t05d_fmt_share.agni",
                """module main;
import fmtmod;

interface Executor {
    fn run(x: i32): i32;
}
struct LocalGood: Executor {
    k: i32;
}
fn LocalGood.run(x: i32): i32 {
    return self.k + x;
}

fn id<ref T>(x: T): T from x{return move x;}

fn use_local(e:&(Executor+Share)):&(Executor+Share) from e{
return e;
}

fn use_mod(e:&(fmtmod::Executor+Share)):&(fmtmod::Executor+Share) from e{
return e;
}

fn main():i32{
let g=LocalGood{k:10};
let mg=fmtmod::ModGood{k:20};
let a:&(Executor + Share)=&g;
let b=use_local(a);
let c=id<&(Executor+Share)>(&g);
let d:&(fmtmod::Executor + Share)=&mg;
let e=use_mod(d);
if(b.run(1)!=11){return 1;}
if(c.run(2)!=12){return 2;}
if(e.run(3)!=23){return 3;}
return 0;
}
""",
            )
            self._build_and_run(fmt_src, suffix="_pre_fmt")

            fmt1 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
            after_p1 = fmt_src.read_text(encoding="utf-8")
            self.assertIn("&(Executor + Share)", after_p1)
            self.assertIn("&(fmtmod::Executor + Share)", after_p1)
            self.assertIn("id<&(Executor + Share)>(&g)", after_p1)

            fmt2 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
            after_p2 = fmt_src.read_text(encoding="utf-8")
            self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

            fmt_check = self._run(["fmt", "--check", str(fmt_src)])
            self.assertEqual(
                fmt_check.returncode,
                0,
                msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
            )

            self._build_and_run(fmt_src, suffix="_post_fmt")

    return [("KilnBatch6ShareTests", KilnBatch6ShareTests)]


def _section_text_match_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set C.3 (Topic 08: 08A-08D, FR-355)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6TextMatchTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-text-match-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        @staticmethod
        def _diag_lines(diag: dict) -> set[int]:
            lines: set[int] = set()
            primary = diag.get("primary_span") or {}
            if isinstance(primary.get("start_line"), int):
                lines.add(primary["start_line"])
            for rel in diag.get("related") or []:
                span = rel.get("span") or {}
                if isinstance(span.get("start_line"), int):
                    lines.add(span["start_line"])
            return lines

        # --- 08A: Literals, Unicode, escapes, raw, embedded NUL, case sensitivity, zero std ---

        def test_08a_text_match_literals_unicode_escapes_nul_zero_std(self) -> None:
            code = r'''module main;
import std::string::StringView;

fn classify_value(kind: StringView): i32 {
    return match kind {
        "" => 1,
        "café" => 2,
        "日本語" => 3,
        "\n" => 4,
        "a\tb" => 5,
        """raw\npath""" => 6,
        "raw\npath" => 7,
        "a\0b" => 8,
        "a\0c" => 9,
        "a" => 10,
        "SCALAR" => 11,
        "scalar" => 12,
        _ => 99,
    };
}

fn classify_stmt(kind: StringView): i32 {
    var out: i32 = -1;
    match kind {
        "" => { out = 101; }
        "café" => { out = 102; }
        "日本語" => { out = 103; }
        "\n" => { out = 104; }
        "a\tb" => { out = 105; }
        """raw\npath""" => { out = 106; }
        "raw\npath" => { out = 107; }
        "a\0b" => { out = 108; }
        "a\0c" => { out = 109; }
        "a" => { out = 110; }
        "SCALAR" => { out = 111; }
        "scalar" => { out = 112; }
        _ => { out = 199; }
    }
    return out;
}

fn main(): i32 {
    // Value match across empty, Unicode UTF-8, escapes, raw literal, embedded NUL, case, wildcard
    if (classify_value("") != 1) { return 1; }
    if (classify_value("café") != 2) { return 2; }
    if (classify_value("日本語") != 3) { return 3; }
    if (classify_value("\n") != 4) { return 4; }
    if (classify_value("a\tb") != 5) { return 5; }
    if (classify_value("""raw\npath""") != 6) { return 6; }
    if (classify_value("raw\npath") != 7) { return 7; }
    if (classify_value("a\0b") != 8) { return 8; }
    if (classify_value("a\0c") != 9) { return 9; }
    if (classify_value("a") != 10) { return 10; }
    if (classify_value("SCALAR") != 11) { return 11; }
    if (classify_value("scalar") != 12) { return 12; }
    if (classify_value("Scalar") != 99) { return 13; }
    if (classify_value("unmatched") != 99) { return 14; }
    if (classify_value("\0") != 99) { return 15; }
    if (classify_value("a\0") != 99) { return 16; }

    // Statement match parity
    if (classify_stmt("") != 101) { return 21; }
    if (classify_stmt("café") != 102) { return 22; }
    if (classify_stmt("日本語") != 103) { return 23; }
    if (classify_stmt("\n") != 104) { return 24; }
    if (classify_stmt("a\tb") != 105) { return 25; }
    if (classify_stmt("""raw\npath""") != 106) { return 26; }
    if (classify_stmt("raw\npath") != 107) { return 27; }
    if (classify_stmt("a\0b") != 108) { return 28; }
    if (classify_stmt("a\0c") != 109) { return 29; }
    if (classify_stmt("a") != 110) { return 30; }
    if (classify_stmt("SCALAR") != 111) { return 31; }
    if (classify_stmt("scalar") != 112) { return 32; }
    if (classify_stmt("missing") != 199) { return 33; }

    return 0;
}
'''
            self.assertNotIn("std::ops", code)
            self.assertNotIn("std::string::String;", code)
            src = self._write("t08a_text_match_zero_std.agni", code)
            self._build_and_run(src)

        # --- 08B: Subject once, winning arm only, moves, leaving arms, borrowed StringView ---

        def test_08b_subject_once_winning_arm_only_moves_and_leaving(self) -> None:
            src = self._write(
                "t08b_semantics.agni",
                r'''module main;
import std::cell::Cell;
import std::string::String;
import std::string::StringView;

thread_local static SUBJ_CALLS: Cell<u32> = Cell::new(0);
thread_local static ARM_0: Cell<u32> = Cell::new(0);
thread_local static ARM_1: Cell<u32> = Cell::new(0);
thread_local static ARM_2: Cell<u32> = Cell::new(0);
thread_local static ARM_DEF: Cell<u32> = Cell::new(0);
thread_local static DEFER_HITS: Cell<u32> = Cell::new(0);

fn reset() {
    SUBJ_CALLS.set(0);
    ARM_0.set(0);
    ARM_1.set(0);
    ARM_2.set(0);
    ARM_DEF.set(0);
    DEFER_HITS.set(0);
}

fn next_subject(s: StringView): StringView {
    SUBJ_CALLS.set(SUBJ_CALLS.get() + 1);
    return s;
}

fn hit_0(v: u32): u32 {
    ARM_0.set(ARM_0.get() + 1);
    return v;
}

fn hit_1(v: u32): u32 {
    ARM_1.set(ARM_1.get() + 1);
    return v;
}

fn hit_2(v: u32): u32 {
    ARM_2.set(ARM_2.get() + 1);
    return v;
}

fn hit_def(v: u32): u32 {
    ARM_DEF.set(ARM_DEF.get() + 1);
    return v;
}

fn eval_value(s: StringView): u32 {
    return match next_subject(s) {
        "zero" => hit_0(10),
        "one" => hit_1(20),
        "two" => hit_2(30),
        _ => hit_def(90),
    };
}

fn eval_stmt(s: StringView): u32 {
    var out: u32 = 0;
    match next_subject(s) {
        "zero" => { out = hit_0(11); }
        "one" => { out = hit_1(21); }
        "two" => { out = hit_2(31); }
        _ => { out = hit_def(91); }
    }
    return out;
}

fn consume_string(s: String): u32 {
    return s.len() as u32;
}

fn move_in_one_arm(kind: StringView): u32 {
    let owned = String::from("payload");
    return match kind {
        "take" => consume_string(move owned),
        _ => 3,
    };
}

fn leave_from_value_match(kind: StringView): u32 {
    defer DEFER_HITS.set(DEFER_HITS.get() + 1);
    let x: u32 = match kind {
        "early" => { return 77; }
        "keep" => 12,
        _ => 1,
    };
    return x + 1;
}

fn loop_leave_value_match(): u32 {
    var sum: u32 = 0;
    for (i in 0..5) {
        let key: StringView = match i {
            0 => "add",
            1 => "skip",
            2 => "add2",
            3 => "stop",
            _ => "add",
        };
        let delta: u32 = match key {
            "add" => 10,
            "add2" => 20,
            "skip" => 0,
            "stop" => { return sum; }
            _ => 0,
        };
        sum += delta;
    }
    return sum;
}

fn loop_leave_stmt_match(): u32 {
    var sum: u32 = 0;
    var i: u32 = 0;
    while (i < 5) {
        let cur = i;
        i += 1;
        let key: StringView = match cur {
            0 => "one",
            1 => "skip",
            2 => "two",
            3 => "stop",
            _ => "one",
        };
        match key {
            "one" => { sum += 100; }
            "two" => { sum += 200; }
            "skip" => { continue; }
            "stop" => { break; }
            _ => {}
        }
    }
    return sum;
}

fn pick_borrowed(owner: &String, tag: StringView): StringView from owner {
    return match tag {
        "self" => owner.view(),
        "fixed" => "ok",
        _ => owner.view(),
    };
}

fn main(): i32 {
    // Subject evaluated once & only winning arm executes (value match)
    reset();
    if (eval_value("zero") != 10) { return 1; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 1 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 0) {
        return 2;
    }

    reset();
    if (eval_value("one") != 20) { return 3; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 1 || ARM_2.get() != 0 || ARM_DEF.get() != 0) {
        return 4;
    }

    reset();
    if (eval_value("two") != 30) { return 5; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 1 || ARM_DEF.get() != 0) {
        return 6;
    }

    reset();
    if (eval_value("miss") != 90) { return 7; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 1) {
        return 8;
    }

    // Subject evaluated once & only winning arm executes (statement match)
    reset();
    if (eval_stmt("zero") != 11) { return 9; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 1 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 0) {
        return 10;
    }

    reset();
    if (eval_stmt("two") != 31) { return 11; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 1 || ARM_DEF.get() != 0) {
        return 12;
    }

    reset();
    if (eval_stmt("miss") != 91) { return 13; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 1) {
        return 14;
    }

    // Moving non-Copy String in one arm (valid when not used after)
    if (move_in_one_arm("take") != 7) { return 15; }
    if (move_in_one_arm("other") != 3) { return 16; }

    // Leaving arms: return (runs defer), continue, break in value & statement matches
    reset();
    if (leave_from_value_match("early") != 77) { return 17; }
    if (DEFER_HITS.get() != 1) { return 18; }
    if (leave_from_value_match("keep") != 13) { return 19; }
    if (DEFER_HITS.get() != 2) { return 20; }

    if (loop_leave_value_match() != 30) { return 21; }
    if (loop_leave_stmt_match() != 300) { return 22; }

    // Valid borrowed StringView returned from arm preserves owner loan
    let owner = String::from("hello");
    let v1 = pick_borrowed(&owner, "self");
    if (v1.byte_len() != 5) { return 23; }
    let v2 = pick_borrowed(&owner, "fixed");
    if (v2.byte_len() != 2) { return 24; }

    return 0;
}
''',
            )
            self._build_and_run(src)

            # Conditional move in one arm followed by use after match must be rejected
            use_after_move = self._write(
                "t08b_use_after_move.agni",
                r'''module main;
import std::string::String;
import std::string::StringView;

fn consume_string(s: String): u32 {
    return s.len() as u32;
}

fn bad(kind: StringView): u32 {
    let owned = String::from("payload");
    let code = match kind {
        "take" => consume_string(move owned),
        _ => 0,
    };
    return code + (owned.len() as u32);
}

fn main(): i32 {
    return bad("other") as i32;
}
''',
            )
            res_m, data_m = self._check_json(use_after_move)
            self.assertNotEqual(res_m.returncode, 0, msg="use after move in text match arm must be rejected")
            self.assertTrue(data_m.get("diagnostics"), msg=f"expected diagnostics, got: {data_m}")

            # Mutating owner before last use of borrowed StringView from text match arm must be rejected
            owner_mut = self._write(
                "t08b_borrow_mut_after_match.agni",
                r'''module main;
import std::string::String;
import std::string::StringView;

fn bad(tag: StringView): i32 {
    var owner = String::from("alpha");
    let v = match tag {
        "self" => owner.view(),
        _ => "fallback",
    };
    owner.push_str("!");
    return v.byte_len() as i32;
}

fn main(): i32 {
    return bad("self");
}
''',
            )
            res_b, data_b = self._check_json(owner_mut)
            self.assertNotEqual(res_b.returncode, 0, msg="mutating owner while borrowed StringView live must be rejected")
            self.assertTrue(data_b.get("diagnostics"), msg=f"expected diagnostics, got: {data_b}")

        # --- 08C: Rejections (duplicates E0311 w/ both spans, missing _ E0310, unsupported forms, borrow escape) ---

        def test_08c_rejections_duplicates_missing_wildcard_borrow(self) -> None:
            # 1. Duplicate literals -> E0311 citing BOTH arm spans
            dup_cases = [
                (
                    "exact_dup",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "SCALAR" => 1,
        "SCALAR" => 2,
        _ => 0,
    };
}
fn main(): i32 { return f("SCALAR"); }
''',
                ),
                (
                    "raw_vs_plain",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        """a""" => 1,
        "a" => 2,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "unicode_escape_vs_plain",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "\u{41}" => 1,
        "A" => 2,
        _ => 0,
    };
}
fn main(): i32 { return f("A"); }
''',
                ),
            ]
            for name, code in dup_cases:
                with self.subTest(dup_case=name):
                    arm_lines = [idx for idx, line in enumerate(code.splitlines(), 1) if "=> 1," in line or "=> 2," in line]
                    self.assertEqual(len(arm_lines), 2)
                    src = self._write(f"t08c_dup_{name}.agni", code)
                    res, data = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")
                    e0311 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0311"]
                    self.assertTrue(e0311, msg=f"{name}: expected E0311, got: {data}")
                    cited = self._diag_lines(e0311[0])
                    self.assertIn(arm_lines[0], cited, msg=f"{name}: missing first span line {arm_lines[0]} in {e0311[0]}")
                    self.assertIn(arm_lines[1], cited, msg=f"{name}: missing second span line {arm_lines[1]} in {e0311[0]}")

            # 2. Missing final wildcard -> E0310
            missing_wc = self._write(
                "t08c_missing_wildcard.agni",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "alpha" => 1,
        "beta" => 2,
    };
}
fn main(): i32 { return f("alpha"); }
''',
            )
            res_mw, data_mw = self._check_json(missing_wc)
            self.assertNotEqual(res_mw.returncode, 0, msg="missing wildcard must be rejected")
            codes_mw = {d.get("code") for d in data_mw.get("diagnostics", [])}
            self.assertIn("E0310", codes_mw, msg=f"expected E0310, got: {data_mw}")

            # 3. Duplicate wildcard and arm after wildcard -> E0311
            wc_cases = [
                (
                    "dup_wildcard",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" => 1,
        _ => 2,
        _ => 3,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "arm_after_wildcard",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" => 1,
        _ => 2,
        "b" => 3,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
            ]
            for name, code in wc_cases:
                with self.subTest(wc_case=name):
                    src = self._write(f"t08c_{name}.agni", code)
                    res, data = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")
                    codes = {d.get("code") for d in data.get("diagnostics", [])}
                    self.assertIn("E0311", codes, msg=f"{name}: expected E0311, got: {data}")

            # 4. Unsupported subjects & unsupported pattern forms
            reject_cases = [
                (
                    "subject_string",
                    r'''module main;
import std::string::String;
fn f(s: String): i32 {
    return match s {
        "a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f(String::from("a")); }
''',
                ),
                (
                    "subject_ref_sv",
                    r'''module main;
import std::string::StringView;
fn f(s: &StringView): i32 {
    return match s {
        "a" => 1,
        _ => 0,
    };
}
fn main(): i32 {
    let v: StringView = "a";
    return f(&v);
}
''',
                ),
                (
                    "subject_u32_text_arm",
                    r'''module main;
fn f(n: u32): i32 {
    return match n {
        "a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f(1); }
''',
                ),
                (
                    "pattern_guard",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" if true => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "pattern_or_wildcard",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" | _ => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "pattern_range",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a".."z" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "pattern_interpolated",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        $"a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "pattern_byte_string",
                    r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        b"a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
                ),
                (
                    "borrow_escape_local_string",
                    r'''module main;
import std::string::String;
import std::string::StringView;
fn escape(tag: StringView): StringView {
    let local = String::from("temporary");
    return match tag {
        "hit" => local.view(),
        _ => local.view(),
    };
}
fn main(): i32 {
    return escape("hit").byte_len() as i32;
}
''',
                ),
            ]
            for name, code in reject_cases:
                with self.subTest(reject_case=name):
                    src = self._write(f"t08c_reject_{name}.agni", code)
                    res, _ = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")

        # --- 08D: Scale 3 / 16 / 64 (Debug & Release) and formatter round-trip ---

        def test_08d_scale_3_16_64_debug_release_and_formatter(self) -> None:
            def make_match_fn(n: int) -> str:
                arms = "\n".join(f'        "prefix_{i:03d}" => {i + 1},' for i in range(n))
                return f"""fn dispatch_{n}(s: StringView): u32 {{
        return match s {{
    {arms}
            _ => 9999,
        }};
    }}"""

            scale_src = self._write(
                "t08d_scale.agni",
                f"""module main;
    import std::string::String;
    import std::string::StringView;

    fn digit_str(d: u32): StringView {{
        return match d {{
            0 => "0",
            1 => "1",
            2 => "2",
            3 => "3",
            4 => "4",
            5 => "5",
            6 => "6",
            7 => "7",
            8 => "8",
            9 => "9",
            _ => "x",
        }};
    }}

    fn make_key(n: u32): String {{
        var s = String::from("prefix_");
        s.push_str(digit_str((n / 100) % 10));
        s.push_str(digit_str((n / 10) % 10));
        s.push_str(digit_str(n % 10));
        return move s;
    }}

    {make_match_fn(3)}

    {make_match_fn(16)}

    {make_match_fn(64)}

    fn main(): i32 {{
        // N = 3: first, middle, last, common-prefix miss
        let k0 = make_key(0);
        let k1 = make_key(1);
        let k2 = make_key(2);
        let kmiss = make_key(999);
        if (dispatch_3(k0.view()) != 1) {{ return 1; }}
        if (dispatch_3(k1.view()) != 2) {{ return 2; }}
        if (dispatch_3(k2.view()) != 3) {{ return 3; }}
        if (dispatch_3(kmiss.view()) != 9999) {{ return 4; }}

        // N = 16: first, middle (8), last (15), common-prefix miss
        let k8 = make_key(8);
        let k15 = make_key(15);
        if (dispatch_16(k0.view()) != 1) {{ return 11; }}
        if (dispatch_16(k8.view()) != 9) {{ return 12; }}
        if (dispatch_16(k15.view()) != 16) {{ return 13; }}
        if (dispatch_16(kmiss.view()) != 9999) {{ return 14; }}

        // N = 64: first, middle (32), last (63), common-prefix miss
        let k32 = make_key(32);
        let k63 = make_key(63);
        if (dispatch_64(k0.view()) != 1) {{ return 21; }}
        if (dispatch_64(k32.view()) != 33) {{ return 22; }}
        if (dispatch_64(k63.view()) != 64) {{ return 23; }}
        if (dispatch_64(kmiss.view()) != 9999) {{ return 24; }}

        // Sweep every arm of N = 64 dynamically
        for (i in 0..64) {{
            let k = make_key(i as u32);
            if (dispatch_64(k.view()) != (i as u32) + 1) {{ return 30; }}
        }}

        return 0;
    }}
    """,
            )
            self._build_and_run(scale_src, release=False)
            self._build_and_run(scale_src, release=True)

            # Formatter round-trip with ordinary, raw, and empty text match arms
            fmt_src = self._write(
                "t08d_fmt_text_match.agni",
                r'''module main;
import std::string::StringView;

fn fmt_val(kind: StringView): i32 {
return match kind{
""=>1,
"alpha"=>2,
"""raw\nval"""=>3,
_=>9,
};
}

fn fmt_stmt(kind: StringView): i32 {
var out: i32=0;
match kind{
""=>{out=10;}
"beta"=>{out=20;}
"""raw\tval"""=>{out=30;}
_=>{out=90;}
}
return out;
}

fn main(): i32 {
if(fmt_val("")!=1){return 1;}
if(fmt_val("alpha")!=2){return 2;}
if(fmt_val("""raw\nval""")!=3){return 3;}
if(fmt_val("other")!=9){return 4;}
if(fmt_stmt("")!=10){return 5;}
if(fmt_stmt("beta")!=20){return 6;}
if(fmt_stmt("""raw\tval""")!=30){return 7;}
if(fmt_stmt("other")!=90){return 8;}
return 0;
}
''',
            )
            self._build_and_run(fmt_src, suffix="_pre_fmt")

            fmt1 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
            after_p1 = fmt_src.read_text(encoding="utf-8")

            fmt2 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
            after_p2 = fmt_src.read_text(encoding="utf-8")
            self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

            fmt_check = self._run(["fmt", "--check", str(fmt_src)])
            self.assertEqual(
                fmt_check.returncode,
                0,
                msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
            )

            self._build_and_run(fmt_src, suffix="_post_fmt")

    return [("KilnBatch6TextMatchTests", KilnBatch6TextMatchTests)]


def _section_update_syntax_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 6 Change Set C.2 (Topic 03: 03A-03D, FR-274)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        exe = f"agni{EXE}"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class KilnBatch6UpdateTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch6-update-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(
            self,
            src: Path,
            *,
            release: bool = False,
            expect_exit: int = 0,
            suffix: str = "",
        ) -> subprocess.CompletedProcess[str]:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(
                build.returncode,
                0,
                msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                expect_exit,
                msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
            return run

        # --- 03A: Basics, defaults, source reuse, generics, shorthand, full-override base eval, alias, const, closure ---

        def test_03a_copy_update_basics_generics_shorthand_const(self) -> None:
            src = self._write(
                "t03a_basics.agni",
                """module main;
import std::cell::Cell;

thread_local static BASE_CALLS: Cell<u32> = Cell::new(0);

struct Settings {
    tickets: u32 = 1;
    timeout: u32 = 100;
}

type MySettings = Settings;

struct Pair<T> {
    first: T;
    second: T;
}

const BASE: Settings = Settings { tickets: 5, timeout: 400 };
const UPDATED: Settings = Settings { tickets: 9, ..BASE };
const ALIASED_CONST: MySettings = MySettings { timeout: 700, ..UPDATED };

fn get_base(): Settings {
    BASE_CALLS.set(BASE_CALLS.get() + 1);
    return Settings { tickets: 11, timeout: 222 };
}

fn apply<F: Fn(): Settings>(f: F): Settings {
    return f();
}

fn main(): i32 {
    // Base wins over declared field defaults; source remains untouched and reusable.
    let base = Settings { timeout: 250, .. };
    if (base.tickets != 1 || base.timeout != 250) { return 1; }

    let two = Settings { tickets: 2, ..base };
    if (two.tickets != 2 || two.timeout != 250) { return 2; }
    if (base.tickets != 1 || base.timeout != 250) { return 3; }

    let three = Settings { timeout: 350, ..base };
    if (three.tickets != 1 || three.timeout != 350) { return 4; }
    if (base.tickets != 1 || base.timeout != 250) { return 5; }

    // Generic struct instantiation.
    let p = Pair<u32> { first: 3, second: 7 };
    let p2 = Pair<u32> { first: 9, ..p };
    if (p2.first != 9 || p2.second != 7) { return 6; }
    if (p.first != 3 || p.second != 7) { return 7; }

    // Field shorthand.
    let tickets: u32 = 4;
    let short = Settings { tickets, ..base };
    if (short.tickets != 4 || short.timeout != 250) { return 8; }

    // All fields overridden still evaluates ..get_base() exactly once.
    BASE_CALLS.set(0);
    let full = Settings { tickets: 31, timeout: 32, ..get_base() };
    if (full.tickets != 31 || full.timeout != 32) { return 9; }
    if (BASE_CALLS.get() != 1) { return 10; }

    // Transparent type alias.
    let a: MySettings = MySettings { tickets: 8, ..base };
    if (a.tickets != 8 || a.timeout != 250) { return 11; }
    let b = Settings { timeout: 99, ..a };
    if (b.tickets != 8 || b.timeout != 99) { return 12; }

    // Constant evaluation.
    if (BASE.tickets != 5 || BASE.timeout != 400) { return 13; }
    if (UPDATED.tickets != 9 || UPDATED.timeout != 400) { return 14; }
    if (ALIASED_CONST.tickets != 9 || ALIASED_CONST.timeout != 700) { return 15; }

    // Closure capturing base inside copy-update literal.
    let captured = apply(fn(): Settings {
        return Settings { tickets: 3, ..base };
    });
    if (captured.tickets != 3 || captured.timeout != 250) { return 16; }
    if (base.tickets != 1 || base.timeout != 250) { return 17; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 03B: Evaluation order, destination self-aliasing, early try exit ---

        def test_03b_eval_order_self_aliasing_and_try_exit(self) -> None:
            src = self._write(
                "t03b_order_alias_try.agni",
                """module main;
import std::cell::Cell;

thread_local static LOG: Cell<u32> = Cell::new(0);

struct Settings {
    tickets: u32 = 1;
    timeout: u32 = 100;
}

struct Ordered {
    a: u32;
    b: u32;
    c: u32;
}

enum Err {
    boom,
}

fn step(tag: u32, val: u32): u32 {
    LOG.set(LOG.get() * 10 + tag);
    return val;
}

fn get_base(tag: u32): Ordered {
    LOG.set(LOG.get() * 10 + tag);
    return Ordered { a: 10, b: 20, c: 30 };
}

fn fail_first(): u32 fails Err {
    LOG.set(LOG.get() * 10 + 1);
    return err(.boom);
}

fn ok_first(): u32 fails Err {
    LOG.set(LOG.get() * 10 + 1);
    return ok(9);
}

fn record_base(): Settings {
    LOG.set(LOG.get() * 10 + 2);
    return Settings { tickets: 7, timeout: 77 };
}

fn try_override_fail(): Settings fails Err {
    let s = Settings { tickets: try fail_first(), ..record_base() };
    return ok(s);
}

fn try_override_ok(): Settings fails Err {
    let s = Settings { tickets: try ok_first(), ..record_base() };
    return ok(s);
}

fn main(): i32 {
    // Strict evaluation order: overrides left-to-right, then base, before assignment.
    LOG.set(0);
    var dst = Ordered { a: 1, b: 2, c: 3 };
    dst = Ordered { a: step(1, dst.c), b: step(2, dst.a), ..get_base(3) };
    if (LOG.get() != 123) { return 1; }
    if (dst.a != 3 || dst.b != 1 || dst.c != 30) { return 2; }

    // Destination self-aliasing swaps cleanly without clobbering source fields.
    var s = Settings { tickets: 11, timeout: 22 };
    s = Settings { tickets: s.timeout, timeout: s.tickets, ..s };
    if (s.tickets != 22 || s.timeout != 11) { return 3; }

    // Self-aliasing where an unmentioned field is copied from ..t.
    var t = Ordered { a: 4, b: 5, c: 6 };
    t = Ordered { a: t.b, b: t.c, ..t };
    if (t.a != 5 || t.b != 6 || t.c != 6) { return 4; }

    // Early try exit in override must NOT evaluate ..record_base().
    LOG.set(0);
    match try_override_fail() {
        ok(_) => { return 5; }
        err(_) => {}
    }
    if (LOG.get() != 1) { return 6; }

    // Control: when override succeeds, ..record_base() runs once after override.
    LOG.set(0);
    match try_override_ok() {
        ok(res) => {
            if (res.tickets != 9 || res.timeout != 77) { return 7; }
        }
        err(_) => { return 8; }
    }
    if (LOG.get() != 12) { return 9; }

    return 0;
}
""",
            )
            self._build_and_run(src)

        # --- 03C: Rejections and Batch 5 enum payload pattern control ---

        def test_03c_rejections_and_controls(self) -> None:
            # Private field across modules cannot be copied via update literal.
            self._write(
                "cross_mod/secret.agni",
                """module secret;

pub struct Secret: Copy {
    pub a: u32;
    hidden: u32;
}

pub fn make_secret(): Secret {
    return Secret { a: 1, hidden: 2 };
}
""",
            )
            cross_main = self._write(
                "cross_mod/main.agni",
                """module main;
import secret;
import secret::Secret;

fn main(): i32 {
    let s = secret::make_secret();
    let t = Secret { a: 9, ..s };
    return t.a as i32;
}
""",
            )
            res_cross, _ = self._check_json(cross_main)
            self.assertNotEqual(res_cross.returncode, 0, msg="cross-module private field copy-update must be rejected")

            reject_cases = [
                (
                    "unnamed_update_literal",
                    """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s: Settings = { tickets: 2, ..base };
    return s.tickets as i32;
}
""",
                ),
                (
                    "missing_required_field_bare_dots",
                    """module main;
struct Req { required_a: u32; opt_b: u32 = 10; }
fn main(): i32 {
    let r = Req { opt_b: 20, .. };
    return r.opt_b as i32;
}
""",
                ),
                (
                    "mismatched_generic_instantiation",
                    """module main;
struct Pair<T> { first: T; second: T; }
fn main(): i32 {
    let pair_u32 = Pair<u32> { first: 1, second: 2 };
    let bad = Pair<i32> { first: 1, ..pair_u32 };
    return bad.first;
}
""",
                ),
                (
                    "non_copy_string_field",
                    """module main;
import std::string::String;
struct Owned { name: String; tag: u32; }
fn main(): i32 {
    let o = Owned { name: String::from("a"), tag: 1 };
    let p = Owned { tag: 2, ..o };
    return p.tag as i32;
}
""",
                ),
                (
                    "struct_with_drop",
                    """module main;
struct Tracked { a: u32; b: u32; }
drop fn Tracked(self: &mut Tracked) {
    discard self.a;
}
fn main(): i32 {
    let t = Tracked { a: 1, b: 2 };
    let u = Tracked { a: 3, ..t };
    return u.a as i32;
}
""",
                ),
                (
                    "ref_struct_borrowed_field",
                    """module main;
ref struct Borrowed { data: Slice<u8>; tag: u32; }
fn bad(b: Borrowed): u32 {
    let c = Borrowed { tag: 2, ..b };
    return c.tag;
}
fn main(): i32 {
    return 0;
}
""",
                ),
                (
                    "c_struct",
                    """module main;
c struct CRec { a: u32; b: u32; }
fn main(): i32 {
    let r = CRec { a: 1, b: 2 };
    let s = CRec { a: 3, ..r };
    return s.a as i32;
}
""",
                ),
                (
                    "c_union",
                    """module main;
c union CUni { a: u32; b: f32; }
fn main(): i32 {
    let u = CUni { a: 1 };
    let v = CUni { a: 2, ..u };
    return v.a as i32;
}
""",
                ),
                (
                    "packed_struct",
                    """module main;
@layout::packed
struct Packed { a: u8; b: u32; }
fn main(): i32 {
    let p = Packed { a: 1, b: 2 };
    let q = Packed { a: 3, ..p };
    return q.a as i32;
}
""",
                ),
                (
                    "bitfield_struct",
                    """module main;
c struct BitRec {
    @layout::bits(4) a: u8;
    @layout::bits(4) b: u8;
}
fn main(): i32 {
    let r = BitRec { a: 1, b: 2 };
    let s = BitRec { a: 3, ..r };
    return s.a as i32;
}
""",
                ),
                (
                    "base_only_no_explicit_field",
                    """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { ..base };
    return s.tickets as i32;
}
""",
                ),
                (
                    "field_after_tail",
                    """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { tickets: 1, ..base, timeout: 2 };
    return s.tickets as i32;
}
""",
                ),
                (
                    "two_tails",
                    """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let b1 = Settings { tickets: 1, timeout: 10 };
    let b2 = Settings { tickets: 2, timeout: 20 };
    let s = Settings { tickets: 1, ..b1, ..b2 };
    return s.tickets as i32;
}
""",
                ),
                (
                    "explicit_move_base",
                    """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { tickets: 1, ..move base };
    return s.tickets as i32;
}
""",
                ),
                (
                    "duplicate_explicit_field",
                    """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { tickets: 1, tickets: 2, ..base };
    return s.tickets as i32;
}
""",
                ),
            ]
            for name, code in reject_cases:
                with self.subTest(case=name):
                    src = self._write(f"t03c_reject_{name}.agni", code)
                    res, _ = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")

            # Batch 5 control: enum payload pattern `.key { code, .. }` still compiles and runs.
            ctrl = self._write(
                "t03c_enum_pattern_control.agni",
                """module main;

enum Event {
    none,
    key { code: u32, mods: u32 },
}

fn extract_code(ev: Event): u32 {
    return match ev {
        .none => 0,
        .key { code, .. } => code,
    };
}

fn main(): i32 {
    let ev: Event = .key { code: 42, mods: 3 };
    if (extract_code(ev) != 42) { return 1; }
    if (extract_code(.none) != 0) { return 2; }
    return 0;
}
""",
            )
            self._build_and_run(ctrl)

        # --- 03D: Tiny, large, and fixed-array structs in Debug & Release + formatter round-trip ---

        def test_03d_sizes_arrays_release_and_formatter(self) -> None:
            sizes_src = self._write(
                "t03d_sizes_arrays.agni",
                """module main;

struct Tiny1 {
    v: u32;
}

struct Tiny2 {
    a: u32;
    b: u32;
}

struct Big16 {
    f0: u32;
    f1: u32;
    f2: u32;
    f3: u32;
    f4: u32;
    f5: u32;
    f6: u32;
    f7: u32;
    f8: u32;
    f9: u32;
    f10: u32;
    f11: u32;
    f12: u32;
    f13: u32;
    f14: u32;
    f15: u32;
}

struct WithArr {
    tag: u32;
    data: u32[8];
    tail: u32;
}

fn main(): i32 {
    // Tiny (1-2 fields)
    let t1 = Tiny1 { v: 10 };
    let t1u = Tiny1 { v: 20, ..t1 };
    if (t1u.v != 20 || t1.v != 10) { return 1; }

    let t2 = Tiny2 { a: 3, b: 4 };
    let t2u = Tiny2 { a: 30, ..t2 };
    if (t2u.a != 30 || t2u.b != 4 || t2.a != 3) { return 2; }

    // Large (16 fields)
    let big = Big16 {
        f0: 0, f1: 1, f2: 2, f3: 3,
        f4: 4, f5: 5, f6: 6, f7: 7,
        f8: 8, f9: 9, f10: 10, f11: 11,
        f12: 12, f13: 13, f14: 14, f15: 15,
    };
    let big_u = Big16 { f0: 100, f7: 700, f15: 1500, ..big };
    if (big_u.f0 != 100 || big_u.f1 != 1 || big_u.f2 != 2 || big_u.f3 != 3) { return 3; }
    if (big_u.f4 != 4 || big_u.f5 != 5 || big_u.f6 != 6 || big_u.f7 != 700) { return 4; }
    if (big_u.f8 != 8 || big_u.f9 != 9 || big_u.f10 != 10 || big_u.f11 != 11) { return 5; }
    if (big_u.f12 != 12 || big_u.f13 != 13 || big_u.f14 != 14 || big_u.f15 != 1500) { return 6; }
    if (big.f0 != 0 || big.f7 != 7 || big.f15 != 15) { return 7; }

    // Fixed-array-containing struct (u32[8])
    let wa = WithArr { tag: 1, data: [10, 20, 30, 40, 50, 60, 70, 80], tail: 99 };
    let wa_tag = WithArr { tag: 55, ..wa };
    if (wa_tag.tag != 55 || wa_tag.tail != 99) { return 8; }
    for (i in 0..8) {
        if (wa_tag.data[i] != ((i as u32) + 1) * 10) { return 9; }
    }
    let wa_arr = WithArr { data: [1, 2, 3, 4, 5, 6, 7, 8], ..wa };
    if (wa_arr.tag != 1 || wa_arr.tail != 99) { return 10; }
    for (i in 0..8) {
        if (wa_arr.data[i] != (i as u32) + 1) { return 11; }
    }
    if (wa.data[0] != 10 || wa.data[7] != 80) { return 12; }

    return 0;
}
""",
            )
            self._build_and_run(sizes_src, release=False)
            self._build_and_run(sizes_src, release=True)

            # Formatter round-trip on explicit and shorthand copy-update literals.
            fmt_src = self._write(
                "t03d_fmt_update.agni",
                """module main;

struct Settings {
    tickets: u32 = 1;
    timeout: u32 = 100;
}

fn main(): i32 {
    let base = Settings{timeout:250,..};
    let explicit = Settings{tickets:2,..base};
    if (explicit.tickets != 2 || explicit.timeout != 250) { return 1; }
    let tickets: u32 = 6;
    let shorthand = Settings{tickets,..base};
    if (shorthand.tickets != 6 || shorthand.timeout != 250) { return 2; }
    return 0;
}
""",
            )
            # Compile & run before formatting
            self._build_and_run(fmt_src, suffix="_pre_fmt")

            # Format pass 1
            fmt1 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
            after_p1 = fmt_src.read_text(encoding="utf-8")

            # Format pass 2 (must be idempotent)
            fmt2 = self._run(["fmt", str(fmt_src)])
            self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
            after_p2 = fmt_src.read_text(encoding="utf-8")
            self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

            # fmt --check must return 0
            fmt_check = self._run(["fmt", "--check", str(fmt_src)])
            self.assertEqual(
                fmt_check.returncode,
                0,
                msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
            )

            # Formatted output compiles & runs identically
            self._build_and_run(fmt_src, suffix="_post_fmt")

    return [("KilnBatch6UpdateTests", KilnBatch6UpdateTests)]


def _section_call_resolution_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 7 Lane 2 (FR-705 tuple-field call, FR-697 E0100 module-alias hint)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni


    EXE = ".exe" if os.name == "nt" else ""
    COMPILER = get_compiler()


    class KilnBatch7CallsTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch7-calls-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json", *extra])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(self, src: Path, mode: str = "debug", expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
            exe = self.tmp / f"{src.stem}-{mode}{EXE}"
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
            if mode == "release":
                args.append("--release")
            build = self._run(args)
            self.assertEqual(build.returncode, 0, msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(run.returncode, expect_exit, msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
            return run

        # --- FR-705: Tuple-field calls ---

        def test_fr705_exact_repro_debug_and_release(self) -> None:
            src = self._write(
                "fr705_repro.agni",
                """module main;
fn double(value: i32): i32 { return value * 2; }
fn main(): i32 {
    let pair: (i32, fn(i32): i32) = (1, double);
    return if (pair.1(2) == 4) { 0 } else { 1 };
}
""",
            )
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    self._build_and_run(src, mode=mode, expect_exit=0)

        def test_fr705_nested_autoderef_closures_and_generics(self) -> None:
            src = self._write(
                "fr705_variants.agni",
                """module main;
fn add_one(x: i32): i32 { return x + 1; }
fn triple(x: i32): i32 { return x * 3; }

fn make_pair<T>(tag: T, f: fn(i32): i32): (T, fn(i32): i32) {
    return (move tag, f);
}

fn call_fn_ref(pair: (i32, &Fn(i32): i32), x: i32): i32 {
    return pair.1(x);
}

fn call_fn_mut(pair: (i32, &mut FnMut(i32): i32), x: i32): i32 {
    return pair.1(x);
}

fn main(): i32 {
    let nested: (i32, (fn(i32): i32, i32)) = (10, (triple, 20));
    let a = nested.1.0(3); // 9

    let pair: (i32, fn(i32): i32) = (1, add_one);
    let r = &pair;
    var mut_pair: (i32, fn(i32): i32) = (2, triple);
    let mr = &mut mut_pair;
    let b = r.1(4);  // 5
    let c = mr.1(2); // 6

    let gp = make_pair<i32>(7, triple);
    let d = gp.1(2); // 6
    let e = make_pair<i32>(8, add_one).1(3); // 4

    let base: i32 = 10;
    let cl = fn(x: i32): i32 { return x + base; };
    let cl_pair = (0, cl);
    let f = cl_pair.1(5); // 15

    let g = call_fn_ref((0, &cl), 2); // 12

    var acc: i32 = 1;
    var mcl = fn(x: i32): i32 { acc = acc + x; return acc; };
    let h = call_fn_mut((0, &mut mcl), 4); // 5

    // 9 + 5 + 6 + 6 + 4 + 15 + 12 + 5 = 62
    return if (a + b + c + d + e + f + g + h == 62) { 0 } else { 1 };
}
""",
            )
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    self._build_and_run(src, mode=mode, expect_exit=0)

        def test_fr705_own_fn_tuple_field(self) -> None:
            src = self._write(
                "fr705_own_fn.agni",
                """module main;
fn make_owned(base: i32): own Fn(i32): i32 {
    return new fn [move base](x: i32): i32 => x + base;
}

fn main(): i32 {
    let pair: (i32, own Fn(i32): i32) = (1, make_owned(10));
    let out = pair.1(5);
    return if (out == 15) { 0 } else { 1 };
}
""",
            )
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    self._build_and_run(src, mode=mode, expect_exit=0)

        def test_fr705_negative_cases_and_c_fn_ptr(self) -> None:
            head = """module main;
export C fn c_double(x: c_int): c_int { return x * 2; }
fn inc(x: i32): i32 { return x + 1; }
"""
            cases = (
                (
                    "non_callable_i32",
                    "let pair: (i32, fn(i32): i32) = (1, inc); let x = pair.0(2);",
                    "E0102",
                    "tuple field '0' is not callable: its type is i32, not a function pointer",
                ),
                (
                    "optional_fn_ptr",
                    "let opt_fn: (fn(i32): i32)? = null; let x = (1, opt_fn).1(2);",
                    "E0102",
                    "unwrap it first",
                ),
                (
                    "out_of_range",
                    "let pair: (i32, fn(i32): i32) = (1, inc); let x = pair.5(2);",
                    "E0100",
                    "has no field '5'",
                ),
                (
                    "c_fn_ptr_outside_unsafe",
                    "let pair: (i32, extern C fn(c_int): c_int) = (1, c_double); let x = pair.1(2);",
                    "E0830",
                    "unsafe",
                ),
            )
            for label, body, code, snippet in cases:
                with self.subTest(case=label):
                    src = self._write(f"neg_{label}.agni", head + f"fn main() {{ {body} }}\n")
                    res, data = self._check_json(src)
                    self.assertNotEqual(res.returncode, 0, msg=f"{label}: expected failure")
                    diags = data.get("diagnostics", [])
                    self.assertTrue(diags, msg=f"{label}: no diagnostics:\n{res.stdout}\n{res.stderr}")
                    self.assertEqual(diags[0]["code"], code, msg=f"{label}: {diags}")
                    self.assertIn(snippet, diags[0]["message"], msg=f"{label}: {diags}")

            ok_c = self._write(
                "fr705_c_fn_ptr_unsafe.agni",
                head
                + """fn main(): i32 {
    let pair: (i32, extern C fn(c_int): c_int) = (1, c_double);
    unsafe {
        return if (pair.1(3) == 6) { 0 } else { 1 };
    }
}
""",
            )
            self._build_and_run(ok_c, mode="debug", expect_exit=0)

        # --- FR-697: E0100 module-alias hint ---

        def test_fr697_e0100_same_name_module_hint(self) -> None:
            self._write(
                "reach.agni",
                """module reach;
pub fn reach(): i32 { return 7; }
""",
            )
            main = self._write(
                "main_reach.agni",
                """module main;
import reach;
fn main(): i32 { return reach(); }
""",
            )
            res, data = self._check_json(main)
            self.assertNotEqual(res.returncode, 0)
            diags = data.get("diagnostics", [])
            self.assertTrue(diags, msg=f"no diagnostics:\n{res.stdout}\n{res.stderr}")
            self.assertEqual(diags[0]["code"], "E0100", msg=diags)
            self.assertIn("reach::reach", diags[0]["message"], msg=diags)
            self.assertIn("imported module", diags[0]["message"], msg=diags)

        def test_fr697_e0100_other_fn_module_hint(self) -> None:
            self._write(
                "util.agni",
                """module util;
pub fn helper(): i32 { return 1; }
""",
            )
            main = self._write(
                "main_util.agni",
                """module main;
import util;
fn main(): i32 { return util(); }
""",
            )
            res, data = self._check_json(main)
            self.assertNotEqual(res.returncode, 0)
            diags = data.get("diagnostics", [])
            self.assertTrue(diags, msg=f"no diagnostics:\n{res.stdout}\n{res.stderr}")
            self.assertEqual(diags[0]["code"], "E0100", msg=diags)
            self.assertIn("imported module", diags[0]["message"], msg=diags)
            self.assertIn("util::", diags[0]["message"], msg=diags)

        def test_fr697_method_call_matching_module_alias_no_hint(self) -> None:
            self._write(
                "reach_mod/reach.agni",
                """module reach;
pub fn reach(): i32 { return 7; }
""",
            )
            main = self._write(
                "reach_mod/main_method.agni",
                """module main;
import reach;
struct S { v: i32; }
fn main(): i32 {
    let x = S { v: 1 };
    return x.reach();
}
""",
            )
            res, data = self._check_json(main)
            self.assertNotEqual(res.returncode, 0)
            diags = data.get("diagnostics", [])
            self.assertTrue(diags, msg=f"no diagnostics:\n{res.stdout}\n{res.stderr}")
            self.assertEqual(diags[0]["code"], "E0100", msg=diags)
            self.assertNotIn("imported module", diags[0]["message"], msg=diags)

    return [("KilnBatch7CallsTests", KilnBatch7CallsTests)]


def _section_iflet_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 7 Lane 3 (FR-595: inline `if let` expressions)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni


    EXE = ".exe" if os.name == "nt" else ""
    AGNI = get_compiler()


    class KilnBatch7IfLetTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch7-iflet-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, name: str, code: str) -> Path:
            path = self.tmp / name
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str]) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AGNI), *args],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path) -> tuple[subprocess.CompletedProcess[str], dict]:
            res = self._run(["check", str(src), "--format", "json"])
            data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
            return res, data

        def _build_and_run(self, src: Path, *, release: bool = False, expect_exit: int = 0) -> None:
            mode = "rel" if release else "dbg"
            exe = self.tmp / f"{src.stem}_{mode}{EXE}"
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
            if release:
                args.append("--release")
            build = self._run(args)
            self.assertEqual(build.returncode, 0, f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run(
                [str(exe)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(run.returncode, expect_exit, f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}")

        def test_fr595_repro(self) -> None:
            src = self._write(
                "fr595_repro.agni",
                """module main;
struct Row { since: f64; gone: f64; }
fn twice(value: f64): f64 { return value * 2.0; }
fn row(at: f64?): Row {
    return {
        since: twice(1.0),
        gone: if let ended = at { twice(ended) } else { -1.0 }
    };
}
fn main(): i32 {
    let a = row(3.0);
    let b = row(null);
    if (a.since != 2.0 || a.gone != 6.0) { return 1; }
    if (b.since != 2.0 || b.gone != -1.0) { return 2; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_left_to_right_eval_order(self) -> None:
            src = self._write(
                "eval_order.agni",
                """module main;
struct Log { count: usize; items: i32[4]; }
struct Triple { a: i32; b: i32; c: i32; }

fn push_log(log: &mut Log, tag: i32): void {
    log.items[log.count] = tag;
    log.count = log.count + 1;
}

fn record(log: &mut Log, tag: i32): i32 {
    push_log(log, tag);
    return tag;
}

fn scrut(log: &mut Log, present: bool): i32? {
    push_log(log, 2);
    if (present) {
        return 20;
    }
    return null;
}

fn build(log: &mut Log, present: bool): Triple {
    return {
        a: record(log, 1),
        b: if let v = scrut(log, present) { record(log, 3) + v } else { record(log, 4) },
        c: record(log, 5)
    };
}

fn main(): i32 {
    var log1 = Log { count: 0, items: [0, 0, 0, 0] };
    let t1 = build(&mut log1, true);
    if (t1.a != 1 || t1.b != 23 || t1.c != 5) { return 1; }
    if (log1.count != 4 || log1.items[0] != 1 || log1.items[1] != 2 || log1.items[2] != 3 || log1.items[3] != 5) {
        return 2;
    }

    var log2 = Log { count: 0, items: [0, 0, 0, 0] };
    let t2 = build(&mut log2, false);
    if (t2.a != 1 || t2.b != 4 || t2.c != 5) { return 3; }
    if (log2.count != 4 || log2.items[0] != 1 || log2.items[1] != 2 || log2.items[2] != 4 || log2.items[3] != 5) {
        return 4;
    }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_multiple_fields_and_call_args(self) -> None:
            src = self._write(
                "multi_and_args.agni",
                """module main;
struct Pair { x: i32; y: i32; z: i32; }
fn twice(v: i32): i32 { return v * 2; }
fn take(a: i32, b: i32, c: i32): i32 { return a * 100 + b * 10 + c; }

fn make(p: i32?, q: i32?): Pair {
    return {
        x: twice(1),
        y: if let a = p { a + 1 } else { 0 },
        z: if let b = q { b + 2 } else { 9 }
    };
}

fn main(): i32 {
    let p = make(3, null);
    if (p.x != 2 || p.y != 4 || p.z != 9) { return 1; }
    let opt: i32? = 5;
    let none: i32? = null;
    if (take(twice(1), if let x = opt { x } else { 0 }, if let y = none { y } else { 7 }) != 257) {
        return 2;
    }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_owned_string_move_and_cleanup(self) -> None:
            src = self._write(
                "owned_string.agni",
                """module main;
import std::string::String;

struct Entry { head: String; tail: String; dropped_len: i32; }

fn maybe(present: bool): String? {
    if (present) {
        return String::from("hello");
    }
    return null;
}

fn build(present: bool): Entry {
    return {
        head: String::from("head"),
        tail: if let s = maybe(present) { move s } else { String::from("fallback") },
        dropped_len: if let ignored = maybe(present) { ignored.len() as i32 } else { -1 }
    };
}

fn main(): i32 {
    let a = build(true);
    if (a.head.view() != "head" || a.tail.view() != "hello" || a.dropped_len != 5) { return 1; }
    let b = build(false);
    if (b.head.view() != "head" || b.tail.view() != "fallback" || b.dropped_len != -1) { return 2; }
    let none_s: String? = null;
    let c: String = if let s = move none_s { move s } else { String::from("nil") };
    if (c.view() != "nil") { return 3; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_borrowed_optional_scrutinees(self) -> None:
            src = self._write(
                "borrowed_opt.agni",
                """module main;
import std::string::String;

struct Summary { tag: i32; size: i32; bumped: i32; }

fn tag_call(): i32 { return 7; }

fn inspect(text: &(String?), counter: &mut (i32?)): Summary {
    return {
        tag: tag_call(),
        size: if let s = text { s.len() as i32 } else { 0 },
        bumped: if let n = counter {
            *n = *n + 10;
            *n
        } else {
            -1
        }
    };
}

fn main(): i32 {
    let s: String? = String::from("abcd");
    var c: i32? = 5;
    let r1 = inspect(&s, &mut c);
    if (r1.tag != 7 || r1.size != 4 || r1.bumped != 15) { return 1; }
    if let v = c {
        if (v != 15) { return 2; }
    } else {
        return 3;
    }

    let empty: String? = null;
    var none: i32? = null;
    let r2 = inspect(&empty, &mut none);
    if (r2.tag != 7 || r2.size != 0 || r2.bumped != -1) { return 4; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_conflicting_borrow_rejected_e0202(self) -> None:
            src = self._write(
                "borrow_conflict.agni",
                """module main;
ref struct Pair { a: &mut i32; b: i32; }
fn bad(x: &mut i32, opt: &(i32?)): i32 {
    let p = Pair {
        a: &mut *x,
        b: if let v = opt { *x + *v } else { 0 }
    };
    return p.b;
}
fn main(): i32 { return 0; }
""",
            )
            res, data = self._check_json(src)
            self.assertNotEqual(res.returncode, 0, f"expected E0202 failure:\n{res.stdout}\n{res.stderr}")
            codes = [d.get("code") for d in data.get("diagnostics", [])]
            self.assertIn("E0202", codes, f"expected E0202 in {data}")

        def test_statement_form_and_guard_bindings(self) -> None:
            src = self._write(
                "stmt_and_guard.agni",
                """module main;
fn with_return(opt: i32?): i32 {
    let v = if let x = opt { x + 1 } else { return 42; };
    return v;
}

fn with_guard(opt: i32?): i32 {
    let v = opt ?? return 99;
    return v + 10;
}

fn with_loop_break_continue(): i32 {
    var total = 0;
    var i = 0;
    while (i < 5) {
        let opt: i32? = if (i == 2) { null } else if (i == 4) { 100 } else { i + 1 };
        let add = if let x = opt {
            if (x == 100) {
                break;
            }
            x
        } else {
            i = i + 1;
            continue;
        };
        total = total + add;
        i = i + 1;
    }
    return total;
}

fn main(): i32 {
    if (with_return(4) != 5 || with_return(null) != 42) { return 1; }
    if (with_guard(7) != 17 || with_guard(null) != 99) { return 2; }
    if (with_loop_break_continue() != 7) { return 3; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_borrow_escape_and_else_reuse(self) -> None:
            src = self._write(
                "borrow_escape.agni",
                """module main;
fn pick(opt: &(i32?), fallback: &i32): &i32 {
    let r: &i32 = if let x = opt { x } else { fallback };
    return r;
}

fn reuse_else(opt: i32?): i32 {
    return if let x = opt {
        x + 1
    } else {
        let out = if (opt == null) { 7 } else { 9 };
        out
    };
}

fn main(): i32 {
    let a: i32? = 12;
    let b: i32? = null;
    let fb: i32 = 34;
    if (*pick(&a, &fb) != 12) { return 1; }
    if (*pick(&b, &fb) != 34) { return 2; }
    if (reuse_else(a) != 13 || reuse_else(b) != 7) { return 3; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_present_local_and_field_move(self) -> None:
            src = self._write(
                "present_move.agni",
                """module main;
import std::string::String;

struct Boxed { opt: String?; }
struct Out { tag: i32; text: String; }

fn tag_call(): i32 { return 3; }

fn unwrap_local(): Out {
    let local_opt: String? = String::from("local");
    return {
        tag: tag_call(),
        text: if let s = move local_opt { move s } else { String::from("none") }
    };
}

fn unwrap_field(present: bool): Out {
    var b = Boxed { opt: if (present) { String::from("field") } else { null } };
    return {
        tag: tag_call(),
        text: if let s = move b.opt { move s } else { String::from("empty") }
    };
}

fn main(): i32 {
    let r1 = unwrap_local();
    if (r1.tag != 3 || r1.text.view() != "local") { return 1; }
    let r2 = unwrap_field(true);
    if (r2.tag != 3 || r2.text.view() != "field") { return 2; }
    let r3 = unwrap_field(false);
    if (r3.tag != 3 || r3.text.view() != "empty") { return 3; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_else_if_let_chain_and_never_arm(self) -> None:
            src = self._write(
                "chain_and_never.agni",
                """module main;
struct Pair { tag: i32; val: i32; }

fn stop(): never { while (true) {} }
fn tag_call(): i32 { return 5; }

fn chain(p: i32?, q: i32?): Pair {
    return {
        tag: tag_call(),
        val: if let a = p { a } else if let b = q { b * 2 } else { -1 }
    };
}

fn with_never(opt: i32?): i32 {
    return if let x = opt { x } else { stop() };
}

fn with_always_null_return(): i32 {
    let dead: i32? = null;
    let v = if let x = dead { x } else { return 11; };
    return v;
}

fn main(): i32 {
    let c1 = chain(4, 9);
    let c2 = chain(null, 9);
    let c3 = chain(null, null);
    if (c1.tag != 5 || c1.val != 4) { return 1; }
    if (c2.tag != 5 || c2.val != 18) { return 2; }
    if (c3.tag != 5 || c3.val != -1) { return 3; }
    if (with_never(21) != 21) { return 4; }
    if (with_always_null_return() != 11) { return 5; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_const_fn_inline_if_let(self) -> None:
            src = self._write(
                "const_if_let.agni",
                """module main;
struct Row { since: i32; gone: i32; }
const fn twice(v: i32): i32 { return v * 2; }
const fn make_row(at: i32?): Row {
    return {
        since: twice(3),
        gone: if let ended = at { twice(ended) } else { -1 }
    };
}
const fn check_zero(): i32 {
    let opt: i32? = 0;
    return if let v = opt { v } else { 99 };
}
const R_SOME: Row = make_row(5);
const R_NONE: Row = make_row(null);
const R_ZERO: i32 = check_zero();

fn main(): i32 {
    if (R_SOME.since != 6 || R_SOME.gone != 10) { return 1; }
    if (R_NONE.since != 6 || R_NONE.gone != -1) { return 2; }
    if (R_ZERO != 0) { return 3; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

        def test_async_fn_if_let(self) -> None:
            src = self._write(
                "async_if_let.agni",
                """module main;
import std::string::String;
import std::task;

struct Row { since: i32; gone: i32; }

fn twice(v: i32): i32 { return v * 2; }

fn maybe_text(present: bool): String? {
    if (present) {
        return String::from("ok");
    }
    return null;
}

async fn async_len(s: String): i32 {
    return s.len() as i32;
}

async fn run_inline(at: i32?): Row {
    return {
        since: twice(2),
        gone: if let ended = at { twice(ended) } else { -1 }
    };
}

async fn run_await_in_arm(present: bool): i32 {
    let out = if let s = maybe_text(present) {
        await async_len(move s)
    } else {
        -5
    };
    return out;
}

fn main(): i32 {
    let r1 = task::block_on(run_inline(6));
    let r2 = task::block_on(run_inline(null));
    if (r1.since != 4 || r1.gone != 12) { return 1; }
    if (r2.since != 4 || r2.gone != -1) { return 2; }
    if (task::block_on(run_await_in_arm(true)) != 2) { return 3; }
    if (task::block_on(run_await_in_arm(false)) != -5) { return 4; }
    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)


        def test_scrutinee_temporaries_drop_before_arms(self) -> None:
            src = self._write(
                "scrutinee_temp_drop.agni",
                """module main;
import std::atomic::Atomic;
import std::sync::Mutex;

static DROPS: Atomic<i32> = Atomic<i32>::new(0);

struct Guard {
    val: i32?;
}

drop fn Guard(self: &mut Guard) {
    DROPS.store(DROPS.load() + 1);
}

fn make_guard(val: i32?): Guard {
    return { val: val };
}

struct Row {
    before: i32;
    result: i32;
}

fn check_return(val: i32?): i32 {
    return if let v = make_guard(val).val {
        let d = DROPS.load();
        d * 100 + v
    } else {
        let d = DROPS.load();
        d * 100 + 99
    };
}

struct Cell {
    n: i32?;
}

fn bump(cell: &Mutex<Cell>, by: i32): i32 {
    var held = cell.lock();
    held.get_mut().n = by;
    return by;
}

fn main(): i32 {
    // 1. let binding: both then and else arms see guard already dropped.
    DROPS.store(0);
    let a = if let v = make_guard(5).val { DROPS.load() * 10 + v } else { -1 };
    if (a != 15 || DROPS.load() != 1) { return 1; }

    let b = if let v = make_guard(null).val { v } else { DROPS.load() * 10 + 7 };
    if (b != 27 || DROPS.load() != 2) { return 2; }

    // 2. assignment: both arms see guard dropped before arm body.
    var c: i32 = 0;
    c = if let v = make_guard(4).val { DROPS.load() * 10 + v } else { -1 };
    if (c != 34 || DROPS.load() != 3) { return 3; }

    c = if let v = make_guard(null).val { v } else { DROPS.load() * 10 + 8 };
    if (c != 48 || DROPS.load() != 4) { return 4; }

    // 3. return expression: both arms see guard dropped before arm body.
    if (check_return(6) != 506 || DROPS.load() != 5) { return 5; }
    if (check_return(null) != 699 || DROPS.load() != 6) { return 6; }

    // 4. struct literal field after earlier call field (outer temp stays live; scrutinee temp drops before arm).
    let r1 = Row {
        before: make_guard(1).val ?? 0,
        result: if let v = make_guard(3).val { DROPS.load() * 10 + v } else { -1 }
    };
    // Before r1 ends: outer guard from `before` still alive (6 -> 7 when scrutinee guard drops), then 8 after r1.
    if (r1.before != 1 || r1.result != 73 || DROPS.load() != 8) { return 7; }

    let r2 = Row {
        before: make_guard(2).val ?? 0,
        result: if let v = make_guard(null).val { v } else { DROPS.load() * 10 + 9 }
    };
    if (r2.before != 2 || r2.result != 99 || DROPS.load() != 10) { return 8; }

    // 5. Kiln SEQ 32 Mutex repro (then arm and else arm must not deadlock).
    let cell = Mutex::new(Cell { n: 5 });
    let n1 = if let v = cell.lock().get().n { bump(&cell, v + 1) } else { 0 };
    if (n1 != 6 || (cell.lock().get().n ?? 0) != 6) { return 9; }

    let empty = Mutex::new(Cell { n: null });
    let n2 = if let v = empty.lock().get().n { v } else { bump(&empty, 42) };
    if (n2 != 42 || (empty.lock().get().n ?? 0) != 42) { return 10; }

    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)


        def test_borrowing_payload_and_mixed_if_scrutinee_temp_drops(self) -> None:
            src = self._write(
                "borrowing_and_mixed_if.agni",
                """module main;
import std::atomic::Atomic;
import std::sync::Mutex;

static GUARD_DROPS: Atomic<i32> = Atomic<i32>::new(0);

struct Guard {
    val: i32;
}

drop fn Guard(self: &mut Guard) {
    GUARD_DROPS.store(GUARD_DROPS.load() + 1);
}

fn make_guard(val: i32): Guard {
    return { val: val };
}

struct Cell {
    n: i32;
}

struct Row {
    key: i32;
    value: i32;
}

fn find(rows: &Row[2], key: &i32): (&Row)? from rows {
    if (rows[0].key == *key) {
        return &rows[0];
    }
    return null;
}

fn bump(cell: &Mutex<Cell>, by: i32): i32 {
    var held = cell.lock();
    held.get_mut().n = by;
    return by;
}

fn none(): i32? {
    return null;
}

fn some(v: i32): i32? {
    return v;
}

fn pick_ref_with_guard(rows: &Row[2], g: &Guard): (&Row)? from rows {
    if (rows[0].key == g.val) {
        return &rows[0];
    }
    return null;
}

fn read_row_after_drop(r: &Row): i32 {
    return GUARD_DROPS.load() * 100 + r.value;
}

fn main(): i32 {
    // 1. Kiln SEQ 33 case 1: bound payload borrows from `rows`, lock guard is search key -> drops BEFORE then arm.
    let cell1 = Mutex::new(Cell { n: 5 });
    let rows: Row[2] = [Row { key: 5, value: 6 }, Row { key: 7, value: 8 }];
    let n1 = if let row = find(&rows, &cell1.lock().get().n) { bump(&cell1, row.value) } else { 0 };
    if (n1 != 6 || cell1.lock().get().n != 6) { return 1; }

    // 2. Borrowing payload + borrowing result: search-key guard drops BEFORE arm (not double-dropped at statement end).
    let fallback = Row { key: 0, value: 99 };
    GUARD_DROPS.store(0);
    let r1 = read_row_after_drop(if let row = pick_ref_with_guard(&rows, &make_guard(5)) { row } else { &fallback });
    if (r1 != 106 || GUARD_DROPS.load() != 1) { return 2; }

    GUARD_DROPS.store(0);
    let r2 = read_row_after_drop(if let row = pick_ref_with_guard(&rows, &make_guard(999)) { row } else { &fallback });
    if (r2 != 199 || GUARD_DROPS.load() != 1) { return 3; }

    // 3. Kiln SEQ 33 case 2: `if let .. else if (cond)` -> cond guard drops BEFORE arm.
    let cell2 = Mutex::new(Cell { n: 5 });
    let n2 = if let v = none() { v } else if (cell2.lock().get().n == 5) { bump(&cell2, 7) } else { 0 };
    if (n2 != 7 || cell2.lock().get().n != 7) { return 4; }

    // 4. Reverse mix: `if (cond) .. else if let ..` -> cond guard drops BEFORE arm.
    let cell3 = Mutex::new(Cell { n: 5 });
    let n3 = if (cell3.lock().get().n == 5) { bump(&cell3, 8) } else if let v = some(1) { v } else { 0 };
    if (n3 != 8 || cell3.lock().get().n != 8) { return 5; }

    // 5. Nested plain `if (cond)` inside an `if let` arm -> cond guard drops BEFORE inner arm.
    let cell4 = Mutex::new(Cell { n: 5 });
    let n4 = if let base = some(10) {
        let inner = if (cell4.lock().get().n == 5) { bump(&cell4, base + 2) } else { 0 };
        inner
    } else {
        -1
    };
    if (n4 != 12 || cell4.lock().get().n != 12) { return 6; }

    // 6. Plain value `if (cond)` inside struct literal field after earlier call field.
    let cell5 = Mutex::new(Cell { n: 5 });
    GUARD_DROPS.store(0);
    let pair = Row {
        key: make_guard(1).val,
        value: if (cell5.lock().get().n == 5) { bump(&cell5, 13) } else { 0 }
    };
    if (pair.key != 1 || pair.value != 13 || cell5.lock().get().n != 13 || GUARD_DROPS.load() != 1) { return 7; }

    return 0;
}
""",
            )
            self._build_and_run(src, release=False)
            self._build_and_run(src, release=True)

    return [("KilnBatch7IfLetTests", KilnBatch7IfLetTests)]


def _section_loan_drop_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Kiln Batch 7 FR-769: temporary ref struct loan lifetime in generic functions."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni


    EXE = ".exe" if os.name == "nt" else ""
    COMPILER = get_compiler()


    class KilnBatch7LoanDropTests(unittest.TestCase):
        def setUp(self) -> None:
            td = tempfile.TemporaryDirectory(prefix="kiln-batch7-loan-drop-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            )

        def _write(self, rel: str, code: str) -> Path:
            path = self.tmp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=cwd or self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def _check_json(self, src: Path) -> dict:
            proc = self._run(["check", str(src), "--format", "json"])
            return {
                "returncode": proc.returncode,
                "stdout": proc.stdout,
                "stderr": proc.stderr,
                "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
            }

        def _build_and_run(self, code: str, release: bool = False) -> subprocess.CompletedProcess[str]:
            src = self._write("main.agni", code)
            out = self.tmp / f"prog_{'rel' if release else 'dbg'}{EXE}"
            args = ["build", str(src), "-o", str(out), "--cache-root", str(self.tmp / "cache")]
            if release:
                args.append("--release")
            res = self._run(args)
            self.assertEqual(res.returncode, 0, msg=f"build failed:\n{res.stdout}\n{res.stderr}")
            return subprocess.run(
                [str(out)],
                cwd=self.tmp,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=60,
            )

        def test_fr769_generic_edits_temp_lifetime(self) -> None:
            code = """\
module main;

struct Host<T> { net: T; }
ref struct Edits<T> { net: &mut T; }
mut fn Host.edits(): Edits<T> { return { net: &mut self.net }; }
mut fn Edits.step() {}
mut fn Host.run() {
    self.edits().step();
    self.edits().step();
}

fn main(): i32 {
    var h = Host<u32> { net: 7 };
    h.run();
    assert(h.net == 7);
    return 0;
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_generic_ref_struct_refs_slices_nested_no_drop(self) -> None:
            code = """\
module main;

struct State<T> { val: T; other: T; items: u32[3]; }
ref struct Inner<T> { ro: &T; view: Slice<u32>; }
ref struct Outer<T> { rw: &mut T; inner: Inner<T>; }

mut fn State.outer(): Outer<T> {
    return Outer<T> {
        rw: &mut self.val,
        inner: Inner<T> { ro: &self.other, view: &self.items },
    };
}
mut fn Outer.step() {}
mut fn State.run() {
    self.outer().step();
    self.outer().step();
}

fn main(): i32 {
    var s = State<u32> { val: 42, other: 7, items: [1, 2, 3] };
    s.run();
    assert(s.val == 42);
    return 0;
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_generic_ref_struct_owned_param_plus_mut_ref_no_drop(self) -> None:
            code = """\
module main;

struct Owned { v: u32; }
drop fn Owned(self: &mut Owned) {}

ref struct OwnedEdit<T> { item: T; a: &mut u32; }
mut fn OwnedEdit.step() { *self.a += 1; }
fn make_edit<T>(item: T, a: &mut u32): OwnedEdit<T> from a {
    return OwnedEdit<T> { item: move item, a: move a };
}
fn run_owned<T>(a: T, b: T): u32 {
    var n: u32 = 0;
    make_edit<T>(move a, &mut n).step();
    make_edit<T>(move b, &mut n).step();
    return n;
}

fn main(): i32 {
    let r = run_owned<Owned>(Owned { v: 1 }, Owned { v: 2 });
    assert(r == 2);
    return 0;
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_negative_generic_ref_struct_with_drop_fn(self) -> None:
            src = self._write(
                "neg_drop.agni",
                """\
module main;

struct Host<T> { net: T; }
ref struct Guard<T> { net: &mut T; }
drop fn Guard(self: &mut Guard<T>) {}
mut fn Host.guard(): Guard<T> { return { net: &mut self.net }; }
mut fn Guard.step() {}
mut fn Host.run() {
    self.guard().step();
    self.guard().step();
}

fn main() {}
""",
            )
            res = self._check_json(src)
            self.assertNotEqual(res["returncode"], 0)
            self.assertIn("E0202", res["stdout"] + res["stderr"])

        def test_negative_generic_ref_struct_non_copy_ref_param(self) -> None:
            src = self._write(
                "neg_ref_param.agni",
                """\
module main;

ref struct Wrap<ref T> { inner: T; a: &mut u32; }
mut fn Wrap.step() {}
fn run<ref T>(t: T) {
    var n: u32 = 1;
    let w = Wrap<T> { inner: move t, a: &mut n };
    discard *w.a;
    n = 2;
}

fn main() {}
""",
            )
            res = self._check_json(src)
            self.assertNotEqual(res["returncode"], 0)
            self.assertIn("E0202", res["stdout"] + res["stderr"])

        def test_positive_generic_ref_struct_copy_ref_param(self) -> None:
            code = """\
module main;

ref struct CopyHost<ref T: Copy> { t: T; n: u32; }
ref struct CopyWrap<ref T: Copy> { inner: T; a: &mut u32; }
mut fn CopyHost.wrap(): CopyWrap<T> { return CopyWrap<T> { inner: self.t, a: &mut self.n }; }
mut fn CopyWrap.step() { *self.a += 1; }
mut fn CopyHost.run() {
    self.wrap().step();
    self.wrap().step();
}

fn main(): i32 {
    let x: u32 = 10;
    var h = CopyHost<&u32> { t: &x, n: 0 };
    h.run();
    assert(h.n == 2);
    return 0;
}
"""
            for release in (False, True):
                with self.subTest(release=release):
                    run = self._build_and_run(code, release=release)
                    self.assertEqual(run.returncode, 0, msg=run.stderr)

        def test_negative_generic_ref_struct_wrapping_drop_fn(self) -> None:
            src = self._write(
                "neg_outer_drop.agni",
                """\
module main;

struct Host<T> { net: T; }
ref struct Guard<T> { net: &mut T; }
drop fn Guard(self: &mut Guard<T>) {}
ref struct Outer<T> { g: Guard<T>; }
mut fn Host.outer(): Outer<T> { return { g: Guard<T> { net: &mut self.net } }; }
mut fn Outer.step() {}
mut fn Host.run() {
    self.outer().step();
    self.outer().step();
}

fn main() {}
""",
            )
            res = self._check_json(src)
            self.assertNotEqual(res["returncode"], 0)
            self.assertIn("E0202", res["stdout"] + res["stderr"])

        def test_negative_generic_async_op_borrowing(self) -> None:
            src = self._write(
                "neg_async_borrow.agni",
                """\
module main;
import std::task;

async fn touch<T>(x: &mut T, counter: &mut u32) {}
fn run<T>(x: &mut T) {
    var n: u32 = 1;
    let op = touch<T>(x, &mut n);
    n = 2;
}

fn main() {}
""",
            )
            res = self._check_json(src)
            self.assertNotEqual(res["returncode"], 0)
            self.assertIn("E0202", res["stdout"] + res["stderr"])

        def test_negative_generic_ref_enum_wrapping_drop_fn(self) -> None:
            src = self._write(
                "neg_ref_enum_drop.agni",
                """\
module main;

struct Host<T> { net: T; }
ref struct Guard<T> { net: &mut T; }
drop fn Guard(self: &mut Guard<T>) {}
ref enum Choice<T> { hold { g: Guard<T> }, none }
mut fn Host.run() {
    let c = Choice<T>::hold { g: Guard<T> { net: &mut self.net } };
    discard &self.net;
}

fn main() {}
""",
            )
            res = self._check_json(src)
            self.assertNotEqual(res["returncode"], 0)
            self.assertIn("E0202", res["stdout"] + res["stderr"])

        def test_negative_generic_ref_enum_non_copy_ref_param(self) -> None:
            src = self._write(
                "neg_ref_enum_param.agni",
                """\
module main;

ref enum WrapEnum<ref T> { hold { inner: T, a: &mut u32 }, none }
fn run<ref T>(t: T) {
    var n: u32 = 1;
    let e = WrapEnum<T>::hold { inner: move t, a: &mut n };
    n = 2;
}

fn main() {}
""",
            )
            res = self._check_json(src)
            self.assertNotEqual(res["returncode"], 0)
            self.assertIn("E0202", res["stdout"] + res["stderr"])

    return [("KilnBatch7LoanDropTests", KilnBatch7LoanDropTests)]


def _section_const_eval_s3_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Wave 2A Lane L4 Packet S3 (CR-043..CR-050)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest

    COMPILER = get_compiler()
    EXE = ".exe" if os.name == "nt" else ""

    class ConstEvalS3RegressionTests(unittest.TestCase):
        def setUp(self) -> None:
            work = tempfile.TemporaryDirectory(prefix="const-eval-s3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_COLOR="never",
            )

        def _write(self, name: str, code: str) -> Path:
            path = self.root / name
            path.write_text(code, encoding="utf-8")
            return path

        def _run(self, args: list[str]) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _check_json(self, src: Path) -> tuple[int, str]:
            res = self._run(["check", str(src), "--format", "json"])
            if res.stdout.strip().startswith("{"):
                data = json.loads(res.stdout)
                return res.returncode, json.dumps(data)
            return res.returncode, res.stdout + res.stderr

        def _build_and_run(self, name: str, code: str) -> None:
            src = self._write(f"{name}.agni", code)
            out = self.root / f"{name}{EXE}"
            build = self._run(["build", str(src), "-o", str(out)])
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(out)], cwd=self.root, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

        def test_cr045_const_eval_int_to_f32_matches_runtime_bits(self) -> None:
            self._build_and_run(
                "cr045_f32_bits",
                """\
module main;
import std::math;

const fn to_f32_u64(x: u64): f32 { return x as f32; }
const fn to_f32_i64(x: i64): f32 { return x as f32; }

const PROBE_U64: u64 = 0x8000_0080_0000_0001; // 2^63 + 2^39 + 1
const TIE_EVEN_U64: u64 = 0x8000_0080_0000_0000; // 2^63 + 2^39
const TIE_ODD_U64: u64 = 0x8000_0180_0000_0000; // 2^63 + 2^40 + 2^39
const C_PROBE: f32 = to_f32_u64(PROBE_U64);
const C_TIE_EVEN: f32 = to_f32_u64(TIE_EVEN_U64);
const C_TIE_ODD: f32 = to_f32_u64(TIE_ODD_U64);
const C_U64_MAX: f32 = to_f32_u64(18446744073709551615);
const C_I64_MAX: f32 = to_f32_i64(9223372036854775807);
const C_I64_MIN: f32 = to_f32_i64(-9223372036854775808);

fn main() {
    let r_probe = to_f32_u64(PROBE_U64);
    assert(C_PROBE.to_bits() == 0x5F00_0001, "const probe must not double-round");
    assert(C_PROBE.to_bits() == r_probe.to_bits(), "const and runtime probe must match");
    assert(C_TIE_EVEN.to_bits() == 0x5F00_0000, "tie even down");
    assert(C_TIE_ODD.to_bits() == 0x5F00_0002, "tie odd up");
    assert(C_U64_MAX.to_bits() == 0x5F80_0000, "u64 max");
    assert(C_I64_MAX.to_bits() == 0x5F00_0000, "i64 max");
    assert(C_I64_MIN.to_bits() == 0xDF00_0000, "i64 min");
}
""",
            )

        def test_cr049_enum_from_raw_and_distinct_repr_reject_non_const_operand(self) -> None:
            bad_enum = self._write(
                "cr049_bad_enum.agni",
                """\
module main;

enum Tag: u8 { A = 1, B = 2 }
fn runtime_tag(): u8 { return 1; }
const fn bad(): Tag? { return Tag::from_raw(runtime_tag()); }
fn main() {}
""",
            )
            rc, out = self._check_json(bad_enum)
            self.assertNotEqual(rc, 0)
            self.assertIn("E0901", out)

            ok_enum = self._write(
                "cr049_ok_enum.agni",
                """\
module main;

enum Tag: u8 { A = 1, B = 2 }
distinct Id: u8;
const fn good(): Tag? { return Tag::from_raw(1); }
const fn good_raw(): u8 { return Tag::A.raw(); }
const fn good_repr(): u8 { return Id::from_repr(7).repr(); }
const C: bool = good() != null;
const R: u8 = good_raw();
const D: u8 = good_repr();
fn main() { assert(C && R == 1 && D == 7); }
""",
            )
            rc_ok, out_ok = self._check_json(ok_enum)
            self.assertEqual(rc_ok, 0, out_ok)

            bad_raw = self._write(
                "cr049_bad_raw.agni",
                """\
module main;

enum Tag: u8 { A = 1, B = 2 }
fn runtime_enum(): Tag { return Tag::A; }
const fn bad(): u8 { return runtime_enum().raw(); }
fn main() {}
""",
            )
            rc_raw, out_raw = self._check_json(bad_raw)
            self.assertNotEqual(rc_raw, 0)
            self.assertIn("E0901", out_raw)

            bad_repr = self._write(
                "cr049_bad_repr.agni",
                """\
module main;

distinct Id: u8;
fn runtime_id(): Id { return Id::from_repr(1); }
const fn bad(): u8 { return runtime_id().repr(); }
fn main() {}
""",
            )
            rc_r, out_r = self._check_json(bad_repr)
            self.assertNotEqual(rc_r, 0)
            self.assertIn("E0901", out_r)

        def test_cr047_generic_const_fn_array_repeat_lengths(self) -> None:
            self._build_and_run(
                "cr047_repeat",
                """\
module main;

const fn zeros<const N: usize>(): u8[N] { return [0; N]; }

const Z0: u8[0] = zeros<0>();
const Z1: u8[1] = zeros<1>();
const Z4: u8[4] = zeros<4>();

fn main() {
    assert(Z0.len() == 0);
    assert(Z1.len() == 1 && Z1[0] == 0);
    assert(Z4.len() == 4 && Z4[0] == 0 && Z4[3] == 0);
}
""",
            )

        def test_cr048_field_loop_does_not_override_generic_const_fn_type_arg(self) -> None:
            self._build_and_run(
                "cr048_shadow",
                """\
module main;
import std::meta;
import std::memory;

struct Small { a: u8; }

const fn width_of<T>(): usize { return memory::size_of<T>(); }

const fn check_shadow(): usize {
    var acc: usize = 0;
    const for <T: Copy>(_f in meta::fields<Small>()) {
        acc = acc + width_of<u64>() * 10 + memory::size_of<T>();
    }
    return acc;
}

const W: usize = check_shadow();

fn main() {
    assert(W == 81);
}
""",
            )

    return [("ConstEvalS3RegressionTests", ConstEvalS3RegressionTests)]


def _section_lowering_w2b_l3_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Wave 2B Lane 3 (CR-284, CR-293, CR-294, CR-303)."""

    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest

    COMPILER = get_compiler()

    class LoweringW2BL3RegressionTests(unittest.TestCase):
        def setUp(self) -> None:
            work = tempfile.TemporaryDirectory(prefix="w2b-l3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def _build_and_run(
            self,
            name: str,
            source: str,
            extra_flags: list[str] | None = None,
            expected_exit: int = 0,
        ) -> subprocess.CompletedProcess[str]:
            src = self.root / f"{name}.agni"
            out = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            cmd = [
                str(COMPILER),
                "build",
                str(src),
                "-o",
                str(out),
                "--cache-root",
                str(self.root / "cache"),
            ]
            if extra_flags:
                cmd.extend(extra_flags)
            build = subprocess.run(
                cmd,
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(out)], cwd=self.root, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, expected_exit, run.stdout + run.stderr)
            return run

        def test_cr284_recursive_and_mutual_slice_full_debug_info(self) -> None:
            self._build_and_run(
                "cr284_recursive_slices",
                """\
module main;

ref enum Node {
    leaf { value: i32 },
    branch { children: Slice<Node> },
}

ref enum Alpha {
    done { id: i32 },
    next { betas: Slice<Beta> },
}

ref enum Beta {
    done { id: i32 },
    next { alphas: Slice<Alpha> },
}

fn inspect(node: Node, alpha: Alpha): i32 {
    let a = match node {
        .leaf { value } => value,
        .branch { children } => children.len() as i32,
    };
    let b = match alpha {
        .done { id } => id,
        .next { betas } => betas.len() as i32,
    };
    return a + b;
}

fn main() {
    let node: Node = .leaf { value: 10 };
    let alpha: Alpha = .done { id: 32 };
    assert(inspect(node, alpha) == 42);
}
""",
                extra_flags=["--debug=full"],
            )

        def test_cr293_half_overflow_midpoint_matches_const_eval(self) -> None:
            self._build_and_run(
                "cr293_half_midpoint_pass",
                """\
module main;
import std::hint;
import std::math;
import std::memory;

fn bits_f16(x: f16): u16 {
    return memory::bitcast<u16>(x);
}

fn bits_bf16(x: bf16): u16 {
    return memory::bitcast<u16>(x);
}

fn main() {
    let r_max = hint::black_box(65504.0) as f16;
    let r_mid_below = hint::black_box(65505.0) as f16;
    let r_just_below = hint::black_box(65519.5) as f16;
    let r_neg_mid_below = hint::black_box(-65505.0) as f16;
    let r_neg_just_below = hint::black_box(-65519.5) as f16;
    assert(bits_f16(r_max) == 0x7BFF);
    assert(bits_f16(r_mid_below) == 0x7BFF);
    assert(bits_f16(r_just_below) == 0x7BFF);
    assert(bits_f16(r_neg_mid_below) == 0xFBFF);
    assert(bits_f16(r_neg_just_below) == 0xFBFF);

    let r_bf_below = hint::black_box(f64::from_bits(0x47EF_EFFF_FFFF_FFFF)) as bf16;
    let r_bf_below32 = hint::black_box(f32::from_bits(0x7F7F_7FFF)) as bf16;
    let r_bf_neg_below = hint::black_box(f64::from_bits(0xC7EF_EFFF_FFFF_FFFF)) as bf16;
    assert(bits_bf16(r_bf_below) == 0x7F7F);
    assert(bits_bf16(r_bf_below32) == 0x7F7F);
    assert(bits_bf16(r_bf_neg_below) == 0xFF7F);
}
""",
            )
            for label, expr in (
                ("pos_f16_mid", "hint::black_box(65520.0) as f16"),
                ("neg_f16_mid", "hint::black_box(-65520.0) as f16"),
                ("pos_bf16_mid", "hint::black_box(f64::from_bits(0x47EF_F000_0000_0000)) as bf16"),
                ("neg_bf16_mid", "hint::black_box(f64::from_bits(0xC7EF_F000_0000_0000)) as bf16"),
            ):
                src = self.root / f"cr293_trap_{label}.agni"
                out = self.root / (f"cr293_trap_{label}.exe" if os.name == "nt" else f"cr293_trap_{label}")
                src.write_text(
                    f"module main;\nimport std::hint;\nimport std::math;\nfn main() {{ let _v = {expr}; }}\n",
                    encoding="utf-8",
                )
                build = subprocess.run(
                    [str(COMPILER), "build", str(src), "-o", str(out), "--cache-root", str(self.root / "cache")],
                    cwd=self.root,
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(build.returncode, 0, (label, build.stdout + build.stderr))
                run = subprocess.run([str(out)], cwd=self.root, capture_output=True, text=True, timeout=60)
                self.assertNotEqual(run.returncode, 0, (label, "expected P0004 trap"))
                self.assertIn("P0004", run.stdout + run.stderr, (label, run.stdout + run.stderr))

        def test_cr303_wide_int_to_bf16_no_double_rounding(self) -> None:
            self._build_and_run(
                "cr303_bf16_wide_int",
                """\
module main;
import std::hint;
import std::memory;

fn bits_bf16(x: bf16): u16 {
    return memory::bitcast<u16>(x);
}

const U64_ABOVE: u64 = 0x8080_0000_0000_0001;
const U64_TIE_EVEN: u64 = 0x8080_0000_0000_0000;
const U64_TIE_ODD: u64 = 0x8180_0000_0000_0000;
const I64_ABOVE: i64 = 0x4080_0000_0000_0001;
const I64_NEG_ABOVE: i64 = -0x4080_0000_0000_0001;
const I64_MIN: i64 = -9223372036854775808;
const U64_MAX: u64 = 0xFFFF_FFFF_FFFF_FFFF;
const ONE_U128: u128 = 1;
const ONE_I128: i128 = 1;
const U128_ABOVE: u128 = (ONE_U128 << 127) + (ONE_U128 << 119) + 1;
const U128_TIE_EVEN: u128 = (ONE_U128 << 127) + (ONE_U128 << 119);
const I128_NEG_ABOVE: i128 = -((ONE_I128 << 126) + (ONE_I128 << 118) + 1);

const C_U64_ABOVE: bf16 = U64_ABOVE as bf16;
const C_U64_TIE_EVEN: bf16 = U64_TIE_EVEN as bf16;
const C_U64_TIE_ODD: bf16 = U64_TIE_ODD as bf16;
const C_I64_ABOVE: bf16 = I64_ABOVE as bf16;
const C_I64_NEG_ABOVE: bf16 = I64_NEG_ABOVE as bf16;
const C_I64_MIN: bf16 = I64_MIN as bf16;
const C_U64_MAX: bf16 = U64_MAX as bf16;
const C_U128_ABOVE: bf16 = U128_ABOVE as bf16;
const C_U128_TIE_EVEN: bf16 = U128_TIE_EVEN as bf16;
const C_I128_NEG_ABOVE: bf16 = I128_NEG_ABOVE as bf16;

fn main() {
    let r_u64_above = hint::black_box(U64_ABOVE) as bf16;
    let r_u64_tie_even = hint::black_box(U64_TIE_EVEN) as bf16;
    let r_u64_tie_odd = hint::black_box(U64_TIE_ODD) as bf16;
    assert(bits_bf16(r_u64_above) == 0x5F01);
    assert(bits_bf16(r_u64_above) == bits_bf16(C_U64_ABOVE));
    assert(bits_bf16(r_u64_tie_even) == 0x5F00);
    assert(bits_bf16(r_u64_tie_even) == bits_bf16(C_U64_TIE_EVEN));
    assert(bits_bf16(r_u64_tie_odd) == 0x5F02);
    assert(bits_bf16(r_u64_tie_odd) == bits_bf16(C_U64_TIE_ODD));

    let r_i64_above = hint::black_box(I64_ABOVE) as bf16;
    let r_i64_neg_above = hint::black_box(I64_NEG_ABOVE) as bf16;
    let r_i64_min = hint::black_box(I64_MIN) as bf16;
    let r_u64_max = hint::black_box(U64_MAX) as bf16;
    assert(bits_bf16(r_i64_above) == 0x5E81);
    assert(bits_bf16(r_i64_above) == bits_bf16(C_I64_ABOVE));
    assert(bits_bf16(r_i64_neg_above) == 0xDE81);
    assert(bits_bf16(r_i64_neg_above) == bits_bf16(C_I64_NEG_ABOVE));
    assert(bits_bf16(r_i64_min) == 0xDF00);
    assert(bits_bf16(r_i64_min) == bits_bf16(C_I64_MIN));
    assert(bits_bf16(r_u64_max) == 0x5F80);
    assert(bits_bf16(r_u64_max) == bits_bf16(C_U64_MAX));

    let r_u128_above = hint::black_box(U128_ABOVE) as bf16;
    let r_u128_tie_even = hint::black_box(U128_TIE_EVEN) as bf16;
    let r_i128_neg_above = hint::black_box(I128_NEG_ABOVE) as bf16;
    assert(bits_bf16(r_u128_above) == 0x7F01);
    assert(bits_bf16(r_u128_above) == bits_bf16(C_U128_ABOVE));
    assert(bits_bf16(r_u128_tie_even) == 0x7F00);
    assert(bits_bf16(r_u128_tie_even) == bits_bf16(C_U128_TIE_EVEN));
    assert(bits_bf16(r_i128_neg_above) == 0xFE81);
    assert(bits_bf16(r_i128_neg_above) == bits_bf16(C_I128_NEG_ABOVE));
}
""",
            )

        def test_cr294_bf16_simd_mul_add_single_rounding(self) -> None:
            self._build_and_run(
                "cr294_bf16_mul_add",
                """\
module main;
import std::hint;
import std::memory;

fn bf16_of(bits: u16): bf16 {
    return memory::bitcast<bf16>(bits);
}

fn bits_of(x: bf16): u16 {
    return memory::bitcast<u16>(x);
}

@codegen::noinline
fn fma_bf16x4(a: Simd<bf16, 4>, b: Simd<bf16, 4>, c: Simd<bf16, 4>): Simd<bf16, 4> {
    return a.mul_add(b, c);
}

fn main() {
    // Lane 0: 1.5 * (1 + 2^-7) - 2^-55 < midpoint 0x3FC1.8 -> 0x3FC1 (not 0x3FC2)
    // Lane 1: (1 + 2^-6) * (1 + 2^-2) + 2^-55 > midpoint 0x3FA2.8 -> 0x3FA3 (not 0x3FA2)
    // Lane 2: (7 * 2^60) * (73 * 2^59) - 1.0 < overflow midpoint -> 0x7F7F (not +inf)
    // Lane 3: (7 * 2^60) * (73 * 2^59) + 1.0 > overflow midpoint -> 0x7F80 (+inf)
    let a: Simd<bf16, 4> = [
        hint::black_box(bf16_of(0x3FC0)),
        hint::black_box(bf16_of(0x3F82)),
        hint::black_box(bf16_of(0x5EE0)),
        hint::black_box(bf16_of(0x5EE0)),
    ];
    let b: Simd<bf16, 4> = [
        hint::black_box(bf16_of(0x3F81)),
        hint::black_box(bf16_of(0x3FA0)),
        hint::black_box(bf16_of(0x6012)),
        hint::black_box(bf16_of(0x6012)),
    ];
    let c: Simd<bf16, 4> = [
        hint::black_box(bf16_of(0xA400)),
        hint::black_box(bf16_of(0x2400)),
        hint::black_box(bf16_of(0xBF80)),
        hint::black_box(bf16_of(0x3F80)),
    ];
    let r = fma_bf16x4(a, b, c).to_array();
    assert(bits_of(r[0]) == 0x3FC1);
    assert(bits_of(r[1]) == 0x3FA3);
    assert(bits_of(r[2]) == 0x7F7F);
    assert(bits_of(r[3]) == 0x7F80);
}
""",
            )

    return [("LoweringW2BL3RegressionTests", LoweringW2BL3RegressionTests)]


for _factory in (
    _section_doc_regressions,
    _section_syntax_and_types_a,
    _section_const_and_tests,
    _section_syntax_and_types_b,
    _section_borrow_regressions_a,
    _section_syntax_const_regressions,
    _section_stdlib_regressions_a,
    _section_codegen_simd_regressions,
    _section_sema_syntax_regressions,
    _section_stdlib_regressions_b,
    _section_lint_regressions,
    _section_llvm_fmt_regressions,
    _section_sema_regressions,
    _section_language_regressions_a,
    _section_language_regressions_b,
    _section_borrow_regressions_b,
    _section_const_regressions,
    _section_equality_regressions,
    _section_guard_regressions,
    _section_cross_feature_regressions,
    _section_pattern_and_types_regressions,
    _section_share_capability_regressions,
    _section_text_match_regressions,
    _section_update_syntax_regressions,
    _section_call_resolution_regressions,
    _section_iflet_regressions,
    _section_loan_drop_regressions,
    _section_const_eval_s3_regressions,
    _section_lowering_w2b_l3_regressions,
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

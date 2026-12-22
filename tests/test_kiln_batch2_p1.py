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


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build", "build-release", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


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


if __name__ == "__main__":
    unittest.main()

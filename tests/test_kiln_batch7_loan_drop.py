"""Regression tests for Kiln Batch 7 FR-769: temporary ref struct loan lifetime in generic functions."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agni_tool import unittest_agni


EXE = ".exe" if os.name == "nt" else ""
COMPILER = unittest_agni()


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


if __name__ == "__main__":
    unittest.main()

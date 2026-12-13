"""L-DX.7 Part 1 + L7.2 Part 1 stdlib tests: Iterator defaults and Deref/DerefMut."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"


def _resolve_compiler():
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        candidate = Path(sys.argv.pop(1)).resolve(strict=True)
        # Accept optional second work_dir positional arg used by CTest runner.
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            sys.argv.pop(1)
        return candidate
    for rel in ("build-release/clynxc.exe", "build/clynxc.exe", "build-release/clynxc", "build/clynxc"):
        p = ROOT / rel
        if p.exists():
            return p
    raise RuntimeError("clynxc executable not found; pass path as argv[1]")


class Ldx7L72StdlibTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="ldx7_l72_")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            CLYNX_DAEMON="off",
            CLYNX_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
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

    def run_ok(self, source, expected_exit=0):
        path = self.root / "main.cx"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("run", str(path), "--std-root", str(STD_ROOT))
        self.assertEqual(
            res.returncode,
            expected_exit,
            (res.returncode, res.stdout, res.stderr, source),
        )

    def check_reject(self, source, code):
        path = self.root / "main.cx"
        path.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            str(path),
            "--std-root",
            str(STD_ROOT),
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
        )
        self.assertNotEqual(res.returncode, 0, ("expected reject", res.stdout, source))
        report = json.loads(res.stdout)
        errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(errors, report)
        self.assertIn(code, {d["code"] for d in errors}, report)

    def test_iterator_default_methods_user_defined(self):
        self.run_ok(
            """module test;
import std::iter;
import std::slice;

struct Countdown impl iter::Iterator {
    cur: i32;
}
type Countdown.Item = i32;
fn Countdown.next(self: &mut Self): i32? {
    if (self.cur <= 0) { return null; }
    let v = self.cur;
    self.cur -= 1;
    return v;
}

ref struct SliceRefIter impl iter::Iterator {
    s: Slice<i32>;
    idx: usize;
}
type SliceRefIter.Item = &i32;
fn SliceRefIter.next(self: &mut Self): &i32? from self.s {
    if (self.idx >= self.s.len()) { return null; }
    let p = &self.s[self.idx];
    self.idx += 1;
    return p;
}

fn main(): i32 {
    var a = Countdown { cur: 5 };
    if (a.count() != 5) { return 1; }
    if (a.count() != 0) { return 2; }

    var b = Countdown { cur: 6 };
    if let second = b.nth(2) {
        if (second != 4) { return 3; }
    } else { return 4; }
    if (b.count() != 3) { return 5; }
    if (b.nth(0) != null) { return 6; }

    let arr: i32[4] = [10, 20, 30, 40];
    var sv1 = SliceRefIter { s: arr[0..4], idx: 0 };
    if (sv1.count() != 4) { return 7; }

    var sv2 = SliceRefIter { s: arr[0..4], idx: 0 };
    if let r = sv2.nth(2) {
        if (*r != 30) { return 8; }
    } else { return 9; }
    if (sv2.count() != 1) { return 10; }
    return 0;
}
"""
        )

    def test_iterator_fluent_and_stdlib_defaults(self):
        self.run_ok(
            """module test;
import std::iter;
import std::slice;

fn main(): i32 {
    var r = iter::range(10, 15);
    if let mid = r.nth(2) {
        if (mid != 12) { return 1; }
    } else { return 2; }
    if (r.count() != 2) { return 3; }

    var o = iter::once<i32>(77);
    if let v = o.nth(0) {
        if (v != 77) { return 4; }
    } else { return 5; }
    if (o.count() != 0) { return 6; }

    let arr: i32[5] = [1, 2, 3, 4, 5];
    let total = iter::from(arr[0..5].iter())
        .filter(fn(x: &&i32): bool => **x % 2 == 1)
        .map(fn(x: &i32): i32 => *x * 10)
        .take(2)
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (total != 40) { return 7; }

    var seen = 0;
    iter::from(iter::range(1, 5)).skip(1).for_each(fn(u: usize) { seen += u as i32; });
    if (seen != 9) { return 8; }

    if (!iter::from(iter::range(0, 4)).any(fn(u: usize): bool => u == 3)) { return 9; }
    if (!iter::from(iter::range(2, 5)).all(fn(u: usize): bool => u >= 2)) { return 10; }
    if let found = iter::from(iter::range(5, 9)).find(fn(u: &usize): bool => *u == 7) {
        if (found != 7) { return 11; }
    } else { return 12; }

    let chained = iter::from(iter::once<i32>(1)).chain(iter::once<i32>(2)).count();
    if (chained != 2) { return 13; }

    let zipped = iter::from(iter::range(1, 3))
        .zip(iter::range(10, 12))
        .enumerate()
        .fold(0 as usize, fn(acc: usize, e: (usize, (usize, usize))): usize => acc + e.0 + e.1.0 + e.1.1);
    if (zipped != 25) { return 14; }

    if let tail = iter::from(iter::range(3, 7)).last() {
        if (tail != 6) { return 15; }
    } else { return 16; }
    return 0;
}
"""
        )

    def test_deref_and_deref_mut_stdlib_and_user(self):
        self.run_ok(
            """module test;
import std::ops;
import std::memory::cleansing;
import std::memory::testing;
import std::memory::core;

struct BoxWrap<T> impl ops::Deref, ops::DerefMut {
    val: T;
}
type BoxWrap.ops::Deref.Target = T;
type BoxWrap.ops::DerefMut.Target = T;

fn BoxWrap.deref(self: &Self): &T from self {
    return &self.val;
}

fn BoxWrap.deref_mut(self: &mut Self): &mut T from self {
    return &mut self.val;
}

fn read_target<ref D: ops::Deref>(box_ref: &D): &D.Target from box_ref {
    return box_ref.deref();
}

fn bump_target<ref D: ops::DerefMut>(box_ref: &mut D): &mut D.Target from box_ref {
    return box_ref.deref_mut();
}

fn main(): i32 {
    var b = BoxWrap<i32> { val: 41 };
    if (*read_target<BoxWrap<i32>>(&b) != 41) { return 1; }
    *bump_target<BoxWrap<i32>>(&mut b) += 1;
    if (*b.deref() != 42) { return 2; }

    var r = ops::Reverse<i32> { value: 9 };
    if (*read_target<ops::Reverse<i32>>(&r) != 9) { return 3; }
    *bump_target<ops::Reverse<i32>>(&mut r) = 19;
    if (*r.deref() != 19) { return 4; }

    var ca = cleansing::Cleansing<testing::Counting<core::Heap>>.new(
        testing::Counting<core::Heap>.new(core::Heap {})
    );
    if (ca.deref().live_blocks() != 0) { return 5; }
    discard ca.deref().deref();

    var fa = testing::Failing<testing::Counting<core::Heap>>.new(
        testing::Counting<core::Heap>.new(core::Heap {}),
        2
    );
    if (fa.deref().live_blocks() != 0) { return 6; }
    return 0;
}
"""
        )

    def test_deref_negative_borrow_and_mutex_optout(self):
        self.check_reject(
            """module test;
import std::ops;

struct BoxWrap<T> impl ops::Deref {
    val: T;
}
type BoxWrap.ops::Deref.Target = T;
fn BoxWrap.deref(self: &Self): &T from self { return &self.val; }

fn main(): i32 {
    var b = BoxWrap<i32> { val: 10 };
    let r = b.deref();
    b.val = 20;
    return *r;
}
""",
            "E0202",
        )

        self.check_reject(
            """module test;
import std::ops;
import std::iter;
import std::slice;

ref struct SliceRefIter impl iter::Iterator {
    s: Slice<i32>;
    idx: usize;
}
type SliceRefIter.Item = &i32;
fn SliceRefIter.next(self: &mut Self): &i32? from self.s {
    if (self.idx >= self.s.len()) { return null; }
    let p = &self.s[self.idx];
    self.idx += 1;
    return p;
}

fn main(): i32 {
    var arr: i32[2] = [1, 2];
    var it = SliceRefIter { s: arr[0..2], idx: 0 };
    if let r = it.nth(0) {
        arr[1] = 99;
        return *r;
    }
    return 0;
}
""",
            "E0202",
        )

        self.check_reject(
            """module test;
import std::ops;
import std::sync::mutex;

fn use_deref<ref D: ops::Deref>(d: &D): &D.Target from d {
    return d.deref();
}

fn main(): i32 {
    let m = mutex::Mutex<i32>.new(5);
    discard use_deref(&m);
    return 0;
}
""",
            "E0414",
        )

        self.check_reject(
            """module test;
import std::ops;
import std::memory::cleansing;
import std::memory::core;

fn use_deref_mut<ref D: ops::DerefMut>(d: &mut D): &mut D.Target from d {
    return d.deref_mut();
}

fn main(): i32 {
    var ca = cleansing::Cleansing<core::Heap>.new(core::Heap {});
    discard use_deref_mut(&mut ca);
    return 0;
}
""",
            "E0414",
        )

        self.check_reject(
            """module test;
import std::ops;
import std::memory::testing;
import std::memory::core;

fn use_deref_mut<ref D: ops::DerefMut>(d: &mut D): &mut D.Target from d {
    return d.deref_mut();
}

fn main(): i32 {
    var fa = testing::Failing<core::Heap>.new(core::Heap {}, 1);
    discard use_deref_mut(&mut fa);
    return 0;
}
""",
            "E0414",
        )

        self.check_reject(
            """module test;
import std::ops;
import std::memory::testing;
import std::memory::core;

fn use_deref_mut<ref D: ops::DerefMut>(d: &mut D): &mut D.Target from d {
    return d.deref_mut();
}

fn main(): i32 {
    var cnt = testing::Counting<core::Heap>.new(core::Heap {});
    discard use_deref_mut(&mut cnt);
    return 0;
}
""",
            "E0414",
        )


if __name__ == "__main__":
    COMPILER = _resolve_compiler()
    unittest.main()

"""L-DX.7 Part 2 tests: exclusive `for` over &mut/SliceMut views and Iterator default methods."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        candidate = Path(sys.argv.pop(1)).resolve(strict=True)
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            sys.argv.pop(1)
        return candidate
    for rel in ("build-release/clynxc.exe", "build/clynxc.exe", "build-release/clynxc", "build/clynxc"):
        candidate = ROOT / rel
        if candidate.is_file():
            return candidate
    raise RuntimeError("clynxc executable not found; pass path as argv[1]")


COMPILER = _resolve_compiler()


class Ldx7ExclusiveForTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="ldx7-")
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

    def run_ok(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
        self.assertEqual(res.returncode, expected_exit, (name, res.returncode, res.stdout, res.stderr))

    def check_reject(self, name: str, source: str, code: str):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            str(src),
            "--std-root",
            str(STD_ROOT),
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = {d["code"] for d in report["diagnostics"] if d["severity"] == "error"}
        self.assertIn(code, codes, (name, report))

    def test_exclusive_for_over_slice_mut_and_mut_refs(self):
        self.run_ok(
            "exclusive_views_mutate",
            """module test;
import std::collection::ArrayList;

fn bump_slice_mut(px: SliceMut<i32>) {
    for (p in px) {
        *p += 1;
    }
}

fn bump_list_ref(list: &mut ArrayList<i32>) {
    for (item in list) {
        *item *= 3;
    }
}

fn bump_enumerated(px: SliceMut<i32>) {
    for ((i, p) in px.enumerate()) {
        *p += i as i32;
    }
}

fn main(): i32 {
    var xs = ArrayList<i32>.new();
    for (i in 0..4) {
        xs.push(i + 1); // [1, 2, 3, 4]
    }
    for (x in xs.as_mut_slice()) {
        *x *= 2; // [2, 4, 6, 8]
    }
    bump_slice_mut(xs.as_mut_slice()); // [3, 5, 7, 9]
    bump_list_ref(&mut xs); // [9, 15, 21, 27]
    bump_enumerated(xs.as_mut_slice()); // [9, 16, 23, 30]

    var arr: i32[3] = [10, 20, 30];
    let arr_mut: &mut i32[3] = &mut arr;
    for (v in arr_mut) {
        *v -= 5;
    }

    var sum = 0;
    for (x in xs.as_slice()) {
        sum += *x;
    }
    for (v in arr) {
        sum += *v;
    }
    // (9 + 16 + 23 + 30) + (5 + 15 + 25) = 78 + 45 = 123
    return if (sum == 123) { 0 } else { 1 };
}
""",
        )

    def test_shared_for_still_rejects_writes(self):
        self.check_reject(
            "shared_slice_rejects_write",
            """module test;
fn main(): i32 {
    var arr: i32[3] = [1, 2, 3];
    let view: Slice<i32> = &arr[..];
    for (x in view) {
        *x = 9;
    }
    return 0;
}
""",
            "E0104",
        )
        self.check_reject(
            "shared_array_rejects_write",
            """module test;
fn main(): i32 {
    var arr: i32[3] = [1, 2, 3];
    for (x in arr) {
        *x += 1;
    }
    return 0;
}
""",
            "E0104",
        )
        self.check_reject(
            "as_slice_rejects_write",
            """module test;
import std::collection::ArrayList;
fn main(): i32 {
    var xs = ArrayList<i32>.new();
    xs.push(1);
    for (x in xs.as_slice()) {
        *x = 2;
    }
    return 0;
}
""",
            "E0104",
        )
        self.check_reject(
            "shared_slice_rejects_as_mut_ptr",
            """module test;
fn main(): i32 {
    let arr: i32[3] = [1, 2, 3];
    let view: Slice<i32> = &arr[..];
    let _p = view.as_mut_ptr();
    return 0;
}
""",
            "E0102",
        )
        self.check_reject(
            "as_slice_rejects_as_mut_ptr",
            """module test;
import std::collection::ArrayList;
fn main(): i32 {
    var xs = ArrayList<i32>.new();
    xs.push(1);
    let _p = xs.as_slice().as_mut_ptr();
    return 0;
}
""",
            "E0102",
        )

    def test_iterator_generic_and_lending_default_methods_directly(self):
        self.run_ok(
            "iterator_direct_defaults",
            """module test;
import std::iter;
import std::ops;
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

struct CopyCounter impl iter::Iterator {
    cur: i32;
    limit: i32;
}
type CopyCounter.Item = i32;
fn CopyCounter.next(self: &mut Self): i32? {
    if (self.cur >= self.limit) { return null; }
    let v = self.cur;
    self.cur += 1;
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

fn cmp_i32(a: &i32, b: &i32): ops::Ordering {
    if (*a < *b) { return ops::Ordering.less; }
    if (*a > *b) { return ops::Ordering.greater; }
    return ops::Ordering.equal;
}

fn main(): i32 {
    // Direct generic defaults on non-Copy user Iterator (no iter::from needed)
    let folded = (Countdown { cur: 6 })
        .filter(fn(x: &i32): bool => *x % 2 == 0)   // 6, 4, 2
        .map(fn(x: i32): i32 => x * 10)             // 60, 40, 20
        .take(2)                                    // 60, 40
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (folded != 100) { return 1; }

    // Copy Iterator default methods (tests Copy settlement + move forwarding)
    let copy_sum = (CopyCounter { cur: 1, limit: 6 })
        .skip(1)                                    // 2, 3, 4, 5
        .step_by(2)                                 // 2, 4
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (copy_sum != 6) { return 2; }

    if (!(CopyCounter { cur: 0, limit: 4 }).any(fn(x: i32): bool => x == 3)) { return 3; }
    if (!(CopyCounter { cur: 2, limit: 5 }).all(fn(x: i32): bool => x >= 2)) { return 4; }
    if let pos = (CopyCounter { cur: 10, limit: 15 }).position(fn(x: i32): bool => x == 13) {
        if (pos != 3) { return 5; }
    } else { return 6; }

    if let found = (Countdown { cur: 5 }).find(fn(x: &i32): bool => *x == 2) {
        if (found != 2) { return 7; }
    } else { return 8; }

    if let tail = (Countdown { cur: 5 }).last() {
        if (tail != 1) { return 9; }
    } else { return 10; }

    if let red = (Countdown { cur: 4 }).reduce(fn(a: i32, b: i32): i32 => a + b) {
        if (red != 10) { return 11; }
    } else { return 12; }

    var seen = 0;
    (Countdown { cur: 4 }).take_while(fn(x: &i32): bool => *x > 1).for_each(fn(x: i32) {
        seen += x; // 4 + 3 + 2 = 9
    });
    if (seen != 9) { return 13; }

    let zipped = (CopyCounter { cur: 1, limit: 3 })
        .zip(CopyCounter { cur: 10, limit: 12 })
        .enumerate()
        .fold(0, fn(acc: i32, e: (usize, (i32, i32))): i32 => acc + e.0 as i32 + e.1.0 + e.1.1);
    if (zipped != 25) { return 14; } // (0+1+10) + (1+2+11) = 25

    if let mn = (Countdown { cur: 5 }).min_by(cmp_i32) {
        if (mn != 1) { return 15; }
    } else { return 16; }
    if let mx = (Countdown { cur: 5 }).max_by_key(fn(x: &i32): i32 => *x * 2) {
        if (mx != 5) { return 17; }
    } else { return 18; }

    let fm = (CopyCounter { cur: 0, limit: 4 })
        .filter_map(fn(x: i32): i32? => if (x % 2 == 0) { x + 10 } else { null })
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (fm != 22) { return 19; }

    let sw = (CopyCounter { cur: 1, limit: 6 })
        .skip_while(fn(x: &i32): bool => *x < 4)
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (sw != 9) { return 20; }

    // Borrow-carrying ref-struct iterator direct default chaining
    let arr: i32[4] = [10, 20, 30, 40];
    let rsum = (SliceRefIter { s: arr[0..4], idx: 0 })
        .filter(fn(p: &&i32): bool => **p >= 20)
        .map(fn(p: &i32): i32 => *p)
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (rsum != 90) { return 21; }

    return 0;
}
""",
        )

        # Borrow safety preserved through lending Iterator default methods
        self.check_reject(
            "lending_default_borrow_conflict",
            """module test;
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
    var arr: i32[3] = [1, 2, 3];
    var chained = (SliceRefIter { s: arr[0..3], idx: 0 }).take(2);
    arr[0] = 99;
    discard chained.count();
    return 0;
}
""",
            "E0202",
        )


if __name__ == "__main__":
    unittest.main()

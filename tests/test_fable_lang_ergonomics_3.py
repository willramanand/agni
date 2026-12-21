"""Regression tests for Fable Ergonomics Batch 3: P1-5 view coercion & P1-10 void thread spawn."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class FableErgonomicsBatch3Tests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="fable-b3-")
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

    def check_err(self, source, code):
        path = self.root / "bad.agni"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
        self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

    def build_and_run_modes(self, source, expected_exit=0):
        for release in (False, True):
            with self.subTest(release=release):
                src = self.root / "main.agni"
                tag = "rel" if release else "dbg"
                exe = self.root / (f"main_{tag}.exe" if os.name == "nt" else f"main_{tag}")
                src.write_text(source, encoding="utf-8")
                args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")]
                if release:
                    args.append("--release")
                res = self.invoke(*args)
                self.assertEqual(res.returncode, 0, (release, res.stdout, res.stderr))
                run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, expected_exit, (release, run.stdout, run.stderr))

    def test_p1_5_view_coercions_and_borrow_safety(self):
        self.build_and_run_modes(
            """module main;
import std::collection::array_list::ArrayList;
import std::string::String;
import std::string::StringView;

fn view_len(v: StringView): usize {
    return v.bytes().len();
}

fn pass_through_view(s: &String): StringView {
    return s;
}

fn sum_i32(xs: Slice<i32>): i32 {
    var acc: i32 = 0;
    var i: usize = 0;
    while (i < xs.len()) {
        acc += xs[i];
        i += 1;
    }
    return acc;
}

fn bump_all(xs: SliceMut<i32>, delta: i32) {
    var i: usize = 0;
    while (i < xs.len()) {
        xs[i] = xs[i] + delta;
        i += 1;
    }
}

fn generic_slice_len<T>(xs: Slice<T>): usize {
    return xs.len();
}

fn generic_set_first<T: Copy>(xs: SliceMut<T>, val: T) {
    if (xs.len() > 0) {
        xs[0] = val;
    }
}

fn generic_roundtrip<T: Copy>(seed: T): usize {
    var list = ArrayList<T>::new();
    list.push(seed);
    list.push(seed);
    return generic_slice_len(&list);
}

fn main(): i32 {
    var s = String::from("hello");
    if (view_len(&s) != 5) { return 1; }
    let pv: StringView = pass_through_view(&s);
    if (pv != "hello") { return 2; }
    let mv: StringView = &mut s;
    if (mv.bytes().len() != 5) { return 3; }

    var xs = ArrayList<i32>::new();
    xs.push(10);
    xs.push(20);
    xs.push(30);
    if (sum_i32(&xs) != 60) { return 4; }
    if (generic_slice_len(&xs) != 3) { return 5; }
    bump_all(&mut xs, 1);
    if (sum_i32(&mut xs) != 63) { return 6; }
    generic_set_first(&mut xs, 100);
    if (sum_i32(&xs) != 152) { return 7; }
    if (generic_roundtrip<i32>(9) != 2) { return 8; }
    return 0;
}
"""
        )

        # Borrow safety: mutating String while coerced StringView is live must fail E0202.
        self.check_err(
            """module main;
import std::string::String;
import std::string::StringView;
fn main(): i32 {
    var s = String::from("hi");
    let v: StringView = &s;
    s.push('!');
    return v.bytes().len() as i32;
}
""",
            "E0202",
        )

        # Borrow safety: mutating ArrayList while coerced Slice<T> is live must fail E0202.
        self.check_err(
            """module main;
import std::collection::array_list::ArrayList;
fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.push(1);
    let sl: Slice<i32> = &xs;
    xs.push(2);
    return sl[0];
}
""",
            "E0202",
        )

        # Borrow safety: accessing ArrayList while coerced SliceMut<T> is live must fail E0202.
        self.check_err(
            """module main;
import std::collection::array_list::ArrayList;
fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.push(1);
    let mut_sl: SliceMut<i32> = &mut xs;
    xs.push(2);
    mut_sl[0] = 9;
    return 0;
}
""",
            "E0202",
        )

        # Mutability safety: shared &ArrayList<T> cannot coerce to SliceMut<T>.
        self.check_err(
            """module main;
import std::collection::array_list::ArrayList;
fn main(): i32 {
    let xs = ArrayList<i32>::new();
    let mut_sl: SliceMut<i32> = &xs;
    discard mut_sl;
    return 0;
}
""",
            "E0102",
        )

    def test_p1_10_void_thread_spawn(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::sync::arc::AtomicShared;
import std::thread;

fn main(): i32 {
    let total = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    let t1 = total.clone();
    let t2 = total.clone();
    let t3 = total.clone();

    let h1 = thread::spawn_void(fn [move t1]() {
        discard t1.get().fetch_add_wrapping(10);
    });
    let h2 = thread::start_void(fn [move t2]() {
        discard t2.get().fetch_add_wrapping(20);
    });
    match thread::Builder::new().name("void-worker").start_void(fn [move t3]() {
        discard t3.get().fetch_add_wrapping(12);
    }) {
        ok(h3) => {
            (move h3).join();
        },
        err(_) => { return 1; },
    }
    (move h1).join();
    (move h2).join();

    // Verify detached VoidJoinHandle drops cleanly without joining.
    let detached = thread::spawn_void(fn () {});
    discard move detached;

    if (total.get().load() != 42) { return 2; }
    return 0;
}
"""
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()

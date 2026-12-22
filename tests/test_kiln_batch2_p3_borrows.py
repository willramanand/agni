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


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()

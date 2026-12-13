"""L7.3 tests: contextual closure typing, generic U inference, LD-032 strictness, B3, and bare FnMut sugar."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "clynxc.exe" if os.name == "nt" else "clynxc"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class L73ClosureTypingTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l73-")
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

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.cx"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return run

    def check_reject(self, name: str, source: str, expected_codes):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
        return codes, report

    def test_all_immediate_contexts(self):
        source = """module main;

struct Holder {
    mapper: fn(i32): i32;
}

fn apply_bound<F: Fn(i32): i32>(x: i32, f: F): i32 {
    return f(x);
}

fn apply_mut_bound<F: FnMut(i32): i32>(x: i32, var f: F): i32 {
    return f(x) + f(x);
}

fn apply_once_bound<F: FnOnce(i32): i32>(x: i32, f: F): i32 {
    return f(x);
}

fn apply_dyn_ref(x: i32, f: &Fn(i32): i32): i32 {
    return f(x);
}

fn apply_fn_ptr(x: i32, f: fn(i32): i32): i32 {
    return f(x);
}

fn apply_owned(x: i32, f: own FnOnce(i32): i32): i32 {
    return f(x);
}

fn make_returned(bias: i32): own FnOnce(i32): i32 {
    return new fn [move bias](x) => x + bias;
}

fn make_returned_ptr(): fn(i32): i32 {
    return fn(x) {
        return x * 3;
    };
}

fn generic_pass<T>(x: T, f: fn(T): T): T {
    return f(move x);
}

fn main(): i32 {
    let offset: i32 = 10;
    var acc: i32 = 1;

    // 1. Generic Fn / FnMut / FnOnce bounds (both => and block body, capturing & non-capturing).
    assert(apply_bound(5, fn(x) => x + offset) == 15, "Fn bound");
    assert(apply_mut_bound(4, fn(x) {
        acc += x;
        return acc;
    }) == 14, "FnMut bound block");
    let boxed_in = 7;
    assert(apply_once_bound(3, fn [move boxed_in](x) => x + boxed_in) == 10, "FnOnce bound");

    // 2. &Fn reference context.
    assert(apply_dyn_ref(6, &fn(x) => x + offset) == 16, "arg &Fn");

    // 3. own Fn / own FnOnce via new fn [move ...].
    let k: i32 = 20;
    let owned_cb: own Fn(i32): i32 = new fn [move k](x) => x + k;
    assert(owned_cb(2) == 22, "typed let own Fn");
    let k2: i32 = 12;
    assert(apply_owned(5, new fn [move k2](x) => x + k2) == 17, "inline own FnOnce");
    assert(apply_owned(5, make_returned(30)) == 35, "return own FnOnce");

    // 4. fn(...) pointer context (typed let, arg, struct field, return).
    let fp: fn(i32): i32 = fn(x) => x + 1;
    assert(fp(9) == 10, "typed let fn ptr");
    assert(apply_fn_ptr(8, fn(x) { return x + 2; }) == 10, "arg fn ptr block");
    let h = Holder { mapper: fn(x) => x * 2 };
    assert((h.mapper)(7) == 14, "struct field");
    let ret_fp = make_returned_ptr();
    assert(ret_fp(4) == 12, "return fn ptr");

    // 5. Generic enclosing fn parameter filled into untyped closure parameter.
    assert(generic_pass(21, fn(x) => x + 1) == 22, "generic_pass");
    return 0;
}
"""
        self.build_and_run("immediate_contexts", source, expected_exit=0)

    def test_generic_u_inferred_for_iter_map_and_result_map_err(self):
        source = """module main;
import std::iter;
import std::result;
import std::slice;

enum LowErr {
    io { code: i32 },
}

enum HighErr {
    wrapped { tag: i32, cause: LowErr },
}

fn step(fail: bool): i32 fails LowErr {
    if (fail) {
        return err(LowErr.io { code: 42 });
    }
    return ok(10);
}

fn map_wrap(fail: bool): i32 fails HighErr {
    let v = try step(fail).map_err(fn(e) => HighErr.wrapped { tag: 7, cause: e });
    return ok(v + 5);
}

fn main(): i32 {
    // Result.map_err: parameter `e` inferred as LowErr, return `E2` inferred as HighErr from `=>`.
    assert(map_wrap(false).unwrap_or(0) == 15, "map_err ok");
    match map_wrap(true) {
        ok(_) => { assert(false, "expected err"); },
        err(e) => {
            match e {
                .wrapped { tag, cause } => {
                    assert(tag == 7, "tag");
                    match cause {
                        .io { code } => { assert(code == 42, "code"); },
                    }
                },
            }
        },
    }

    // Iter.map: parameter `x` inferred as &i32 from SliceIter, `U` inferred as i64 from `=>`.
    let arr: i32[3] = [1, 2, 3];
    var sum: i64 = 0;
    var mapped = iter::from(arr[0..3].iter()).map(fn(x) => (*x as i64) * 10);
    while (true) {
        if let v = mapped.next() {
            sum += v;
        } else {
            break;
        }
    }
    assert(sum == 60, "iter map U=i64");
    return 0;
}
"""
        self.build_and_run("generic_u_map", source, expected_exit=0)

    def test_bare_fn_anonymous_bound_sugar(self):
        source = """module main;

fn apply_twice(x: i32, f: Fn(i32): i32): i32 {
    return f(f(x));
}

fn accum(n: i32, var f: FnMut(i32): i32): i32 {
    var i: i32 = 0;
    var total: i32 = 0;
    while (i < n) {
        total += f(i);
        i += 1;
    }
    return total;
}

fn consume_with<T>(x: T, f: FnOnce(T): i32): i32 {
    return f(move x);
}

struct Acc {
    base: i32;
}

fn Acc.run(self: &Self, var f: FnMut(i32): i32): i32 {
    return f(self.base);
}

fn main(): i32 {
    let bump: i32 = 3;
    assert(apply_twice(5, fn(x) => x + bump) == 11, "bare Fn sugar");

    var running: i32 = 0;
    let total = accum(4, fn(i) {
        running += i + 1;
        return running;
    });
    // i=0 -> 1, i=1 -> 3, i=2 -> 6, i=3 -> 10 => 20
    assert(total == 20, "bare FnMut sugar");

    let owned_v: i32 = 17;
    assert(consume_with<i32>(5, fn [move owned_v](x) => x + owned_v) == 22, "explicit T with bare FnOnce");

    let a = Acc { base: 9 };
    var mult: i32 = 2;
    assert(a.run(fn(v) {
        mult += 1;
        return v * mult;
    }) == 27, "method bare FnMut sugar");
    return 0;
}
"""
        self.build_and_run("bare_fn_sugar", source, expected_exit=0)

    def test_ld032_missing_context_never_consults_later_calls_and_b3(self):
        # 1. Missing immediate context rejects untyped params immediately (even when later calls exist).
        self.check_reject(
            "later_call_not_consulted",
            """module main;

fn main() {
    let f = fn(x) => x + 1;
    let y: i32 = f(10);
    discard y;
}
""",
            {"E0102"},
        )

        # 2. Missing context with capturing untyped param rejects at the literal.
        self.check_reject(
            "missing_context_capturing",
            """module main;

fn main() {
    let k: i32 = 1;
    let f = fn(x) => x + k;
    discard f(2);
}
""",
            {"E0102"},
        )

        # 3. Locally typed parameters without immediate context infer `=>` return type.
        self.build_and_run(
            "local_typed_infers_expr",
            """module main;

fn main(): i32 {
    let f = fn(x: i32) => x + 2;
    assert(f(40) == 42, "inferred i32 result");
    return 0;
}
""",
            expected_exit=0,
        )

        # 4. B3 regression: reject silent void fallback when `=>` expression returns non-void into `fn()`.
        self.check_reject(
            "b3_reject_silent_void_untyped",
            """module main;

fn main() {
    let f: fn(i32) = fn(x) => x + 1;
    f(1);
}
""",
            {"E0102"},
        )

        # 5. B3 regression: `=>` returning void into value-requiring generic `U` fails cleanly.
        self.check_reject(
            "b3_reject_void_generic_u",
            """module main;
import std::result;

enum Err { e }
fn noop(_: Err) {}
fn produce(): i32 fails Err { return err(.e); }

fn main() {
    discard produce().map_err(fn(e) => noop(e));
}
""",
            {"E0102"},
        )

    def test_review_round1_regressions(self):
        # 1. `fn(x): R {}` with omitted param and explicit `: R` checks body cleanly,
        # and nested closure inside bare `Fn` parameter inherits synthetic `$Fn*` generic.
        self.build_and_run(
            "block_explicit_ret_and_nested_bare_fn",
            """module main;

fn wrap_apply(x: i32, f: Fn(i32): i32): i32 {
    let forward = fn(y: i32): i32 => f(y);
    return forward(x) + f(x + 1);
}

fn call_block(x: i32, f: fn(i32): i32): i32 => f(x);

fn take_ref<F: Fn(&i32): &i32>(f: F, v: &i32): &i32 from v => f(v);

fn main(): i32 {
    let a = call_block(10, fn(x): i32 { return x * 2; });
    assert(a == 20, "fn(x): R block with filled param");
    let k: i32 = 5;
    assert(wrap_apply(3, fn(n) => n + k) == 17, "nested closure capturing bare Fn param");
    let v: i32 = 42;
    let r = take_ref(fn(p) { discard k; return p; }, &v);
    assert(*r == 42, "block closure omitting : R with borrow_source");
    return 0;
}
""",
            expected_exit=0,
        )

        # 2. Block closure `fn(x): i32 {}` omitting body return must be caught by body() check.
        self.check_reject(
            "block_omitted_param_body_checked",
            """module main;
fn call_block(x: i32, f: fn(i32): i32): i32 => f(x);
fn main() {
    discard call_block(1, fn(x): i32 {});
}
""",
            {"E0108"},
        )

        # 3. Block closure omitting `: R` into `&mut i32` result from `&i32` input validates borrow_source.
        self.check_reject(
            "block_omitted_ret_borrow_exclusive_reject",
            """module main;
fn take_mut<F: Fn(&i32): &mut i32>(f: F, x: &mut i32): &mut i32 from x => f(x);
fn main() {
    let k: i32 = 1;
    var v: i32 = 1;
    discard take_mut(fn(p) { discard k; return p; }, &mut v);
}
""",
            {"E0201", "E0203", "E0204"},
        )



if __name__ == "__main__":
    if len(sys.argv) > 1:
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()

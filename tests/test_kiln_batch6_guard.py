"""Regression tests for Kiln Batch 6 Change Set C.1 (Topic 01: 01A-01D, FR-344/FR-325)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _default_compiler() -> Path:
    exe = f"agni{EXE}"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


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


if __name__ == "__main__":
    unittest.main()

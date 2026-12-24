"""Regression tests for Kiln Batch 7 Lane 3 (FR-595: inline `if let` expressions)."""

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
AGNI = unittest_agni()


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


    def test_borrowing_payload_and_result_scrutinee_temp_drops(self) -> None:
        src = self._write(
            "borrowing_scrutinee_temp.agni",
            """module main;
import std::atomic::Atomic;

static EVENTS: Atomic<i32> = Atomic<i32>::new(0);
static GUARD_DROPS: Atomic<i32> = Atomic<i32>::new(0);

fn log_event(code: i32) {
    EVENTS.store(EVENTS.load() * 10 + code);
}

struct Guard {
    tag: i32;
}

drop fn Guard(self: &mut Guard) {
    GUARD_DROPS.store(GUARD_DROPS.load() + 1);
    log_event(2);
}

struct Owner {
    val: i32?;
}

ref struct View {
    p: &i32;
}

drop fn View(self: &mut View) {
    if (*self.p > 0) {
        log_event(1);
    }
}

fn make_guard(): Guard {
    return { tag: 1 };
}

fn borrow_with_guard(owner: &Owner, g: Guard): View? from owner {
    discard move g;
    if let p = &owner.val {
        return View { p: p };
    }
    return null;
}

fn pick_ref_with_guard(owner: &Owner, g: &Guard): (&i32)? from owner {
    discard g;
    if let p = &owner.val {
        return p;
    }
    return null;
}

fn fail_now(): i32 fails i32 {
    return err(7);
}

fn try_in_then(owner: &Owner): i32 fails i32 {
    let x = if let v = borrow_with_guard(owner, make_guard()) {
        try fail_now() + *v.p
    } else {
        // Else arm must see Guard already dropped before entering arm.
        let d = GUARD_DROPS.load();
        d * 10 + 5
    };
    return ok(x);
}

fn use_ref(r: &i32): i32 {
    return GUARD_DROPS.load() * 100 + *r;
}

fn main(): i32 {
    // 1. Borrowing payload + try early-return: View drops (1) strictly BEFORE scrutinee Guard drops (2).
    let some_owner = Owner { val: 9 };
    let none_owner = Owner { val: null };
    EVENTS.store(0);
    GUARD_DROPS.store(0);
    match try_in_then(&some_owner) {
        ok(_) => { return 1; },
        err(e) => {
            if (e != 7) { return 2; }
        },
    }
    if (GUARD_DROPS.load() != 1) { return 3; }

    // 2. Borrowing payload + else arm: Guard drops BEFORE else arm body runs, and no double-drop.
    EVENTS.store(0);
    GUARD_DROPS.store(0);
    match try_in_then(&none_owner) {
        ok(v) => {
            if (v != 15) { return 4; }
        },
        err(_) => { return 5; },
    }
    if (EVENTS.load() != 2 || GUARD_DROPS.load() != 1) { return 6; }

    // 3. Borrowing payload + borrowing result with scrutinee temp (&make_guard()):
    // then arm keeps scrutinee Guard live through use_ref (drops once at statement end);
    // else arm drops scrutinee Guard before else arm and does NOT double-drop at statement end.
    let fallback: i32 = 88;
    GUARD_DROPS.store(0);
    let r1 = use_ref(if let p = pick_ref_with_guard(&some_owner, &make_guard()) { p } else { &fallback });
    if (r1 != 9 || GUARD_DROPS.load() != 1) { return 7; }

    GUARD_DROPS.store(0);
    let r2 = use_ref(if let p = pick_ref_with_guard(&none_owner, &make_guard()) { p } else { &fallback });
    if (r2 != 188 || GUARD_DROPS.load() != 1) { return 8; }

    // 4. Borrowing payload + try early-return with live scrutinee temporary (&make_guard()):
    // View (k_Symbol) must drop (1) strictly BEFORE scrutinee Guard drops (2) on `try` unwind!
    EVENTS.store(0);
    GUARD_DROPS.store(0);
    let r3 = try_live_guard(&some_owner);
    match r3 {
        ok(_) => { return 9; },
        err(e) => {
            if (e != 7) { return 10; }
        },
    }
    if (EVENTS.load() != 12 || GUARD_DROPS.load() != 1) { return 11; }

    return 0;
}

fn borrow_ref_guard(owner: &Owner, g: &Guard): View? from owner {
    discard g;
    if let p = &owner.val {
        return View { p: p };
    }
    return null;
}

fn try_live_guard(owner: &Owner): i32 fails i32 {
    let x = if let v = borrow_ref_guard(owner, &make_guard()) {
        try fail_now() + *v.p
    } else {
        0
    };
    return ok(x);
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)


if __name__ == "__main__":
    unittest.main()

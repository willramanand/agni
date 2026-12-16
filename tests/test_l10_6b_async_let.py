"""L10.6b tests: `async let` child tasks (borrowing, concurrent polling, drain, abrupt drop, diagnostics, fmt)."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_bin(name: str) -> Path:
    exe = f"{name}.exe" if os.name == "nt" else name
    if build_dir := os.environ.get("CRUX_BUILD_DIR"):
        return (Path(build_dir) / exe).resolve()
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_bin("agnic")
CLI = _default_bin("agni")


PRELUDE = """module main;
import std::atomic::Atomic;
import std::io::error::IoError;
import std::result;
import std::sync::AtomicShared;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

fn push_digit(log: &AtomicShared<Atomic<u64>>, digit: u64): void {
    let a = log.get();
    let prev = a.load_explicit(.acquire);
    a.store_explicit(prev * 10 + digit, .release);
}

struct Guard {
    value: i32;
}

@task::not_across_await
struct NoAwait {
    id: i32;
}

struct TrackedRes {
    id: u64;
    log: AtomicShared<Atomic<u64>>;
}

drop fn TrackedRes(self: &mut TrackedRes) {
    push_digit(&self.log, self.id);
}

struct MultiPollOp impl Operation {
    step: u32;
    polls_needed: u32;
    value: i32;
    polls: AtomicShared<Atomic<u32>>?;
    log: AtomicShared<Atomic<u64>>?;
    digit: u64;
    cancelled_seen: AtomicShared<Atomic<bool>>?;
}
type MultiPollOp.Output = i32;

fn MultiPollOp.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    if let p = &self.polls {
        let a = p.get();
        a.store_explicit(a.load_explicit(.acquire) + 1, .release);
    }
    if (cx.is_cancelled()) {
        if let seen = &self.cancelled_seen {
            seen.get().store_explicit(true, .release);
        }
        if (self.digit != 0) {
            if let l = &self.log {
                push_digit(l, self.digit);
            }
        }
        return Poll<i32>.ready { value: -1 };
    }
    self.step += 1;
    if (self.step < self.polls_needed) {
        cx.waker().wake();
        return Poll<i32>.pending;
    }
    if (self.digit != 0) {
        if let l = &self.log {
            push_digit(l, self.digit);
        }
    }
    return Poll<i32>.ready { value: self.value };
}

struct ReadyTrackedOp impl Operation {
    res_id: u64;
    drop_id: u64;
    step: u32;
    polls_needed: u32;
    log: AtomicShared<Atomic<u64>>;
}
type ReadyTrackedOp.Output = TrackedRes;

fn ReadyTrackedOp.poll(self: &mut Self, cx: &mut Cx): Poll<TrackedRes> {
    self.step += 1;
    if (!cx.is_cancelled() && self.step < self.polls_needed) {
        cx.waker().wake();
        return Poll<TrackedRes>.pending;
    }
    return Poll<TrackedRes>.ready {
        value: TrackedRes { id: self.res_id, log: self.log.clone() },
    };
}

drop fn ReadyTrackedOp(self: &mut ReadyTrackedOp) {
    if (self.drop_id != 0) {
        push_digit(&self.log, self.drop_id);
    }
}

async fn yield_once(): i32 {
    return await MultiPollOp {
        step: 0,
        polls_needed: 2,
        value: 0,
        polls: null,
        log: null,
        digit: 0,
        cancelled_seen: null,
    };
}

async fn add_mut(target: &mut i32, delta: i32): i32 {
    discard await yield_once();
    *target = *target + delta;
    return *target;
}

async fn read_ref(target: &i32): i32 {
    discard await yield_once();
    return *target;
}

struct PairOut {
    a: i64;
    b: i64;
}

linear struct LinearOut {
    v: i32;
}

async fn make_linear(): LinearOut {
    discard await yield_once();
    return LinearOut { v: 7 };
}

struct PendingDrainOp impl Operation {
    step: u32;
    polls_needed: u32;
    cancelled_polls: u32;
    log: AtomicShared<Atomic<u64>>;
    digit: u64;
}
type PendingDrainOp.Output = i32;

fn PendingDrainOp.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    self.step += 1;
    if (cx.is_cancelled()) {
        self.cancelled_polls += 1;
        // Require multiple drain polls after cancellation so parent suspends across drain.
        if (self.cancelled_polls < 3) {
            cx.waker().wake();
            return Poll<i32>.pending;
        }
        push_digit(&self.log, self.digit);
        return Poll<i32>.ready { value: -1 };
    }
    cx.waker().wake();
    return Poll<i32>.pending;
}

fn may_fail(bad: bool): i32 fails IoError {
    if (bad) {
        return err(IoError { kind: .other, code: 1 });
    }
    return ok(10);
}
"""


class L106bAsyncLetTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_6b-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
            CRUX_FMT_ENGINE="cxx",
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

    def check_reject(self, name: str, source: str, expected_code: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertIn(expected_code, codes, (name, report))
        return report

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        for mode in ("debug", "release"):
            exe = self.root / (f"{name}_{mode}.exe" if os.name == "nt" else f"{name}_{mode}")
            flags = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / f"cache-{mode}")]
            if mode == "release":
                flags.append("--release")
            res = self.invoke(*flags)
            self.assertEqual(res.returncode, 0, (name, mode, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, mode, run.stdout, run.stderr))

    def test_disjoint_borrows_concurrent_progress_and_fast_take(self):
        src = PRELUDE + """
async fn branch_consume(take_left: bool): i32 {
    async let v: i32 = MultiPollOp {
        step: 0,
        polls_needed: 1,
        value: 7,
        polls: null,
        log: null,
        digit: 0,
        cancelled_seen: null,
    };
    if (take_left) {
        return (await v) + 1;
    } else {
        return (await v) + 2;
    }
}

async fn run_all(): i32 {
    var x: i32 = 1;
    var y: i32 = 2;
    let fast_polls = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let bg_polls = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));

    // Ready on eager poll #1 -> await fast must not poll a second time.
    async let fast = MultiPollOp {
        step: 0,
        polls_needed: 1,
        value: 100,
        polls: fast_polls.clone(),
        log: null,
        digit: 0,
        cancelled_seen: null,
    };
    if (fast_polls.get().load_explicit(.acquire) != 1) {
        return 11;
    }

    // Disjoint mutable borrows + concurrent advancement across sibling awaits.
    async let a = add_mut(&mut x, 10);
    async let b = add_mut(&mut y, 20);
    async let bg = MultiPollOp {
        step: 0,
        polls_needed: 4,
        value: 9,
        polls: bg_polls.clone(),
        log: null,
        digit: 0,
        cancelled_seen: null,
    };
    // Eager poll #1 already ran when `bg` launched.
    if (bg_polls.get().load_explicit(.acquire) != 1) {
        return 12;
    }

    let va = await a;
    let vb = await b;
    let vf = await fast;
    if (fast_polls.get().load_explicit(.acquire) != 1) {
        return 13;
    }
    // `bg` advanced concurrently when `await a` resumed (`b` also finished then, so `await b` took fast-take).
    if (bg_polls.get().load_explicit(.acquire) != 2) {
        return 14;
    }
    // Another unrelated await suspends and resumes, advancing `bg` again (`step` 3 and 4).
    discard await yield_once();
    if (bg_polls.get().load_explicit(.acquire) < 3) {
        return 15;
    }
    let vbg = await bg;
    let br = await branch_consume(true);
    let br2 = await branch_consume(false);
    if (x != 11 || y != 22 || va != 11 || vb != 22 || vf != 100 || vbg != 9 || br != 8 || br2 != 9) {
        return 16;
    }
    return 0;
}

fn main(): i32 {
    return task::block_on(run_all());
}
"""
        self.build_and_run("async_let_ok", src, 0)

    def test_scope_exit_early_return_try_continue_cancels_and_drains(self):
        src = PRELUDE + """
async fn normal_and_defer(log: AtomicShared<Atomic<u64>>, seen: AtomicShared<Atomic<bool>>): i32 {
    defer await MultiPollOp {
        step: 0,
        polls_needed: 2,
        value: 0,
        polls: null,
        log: log.clone(),
        digit: 9,
        cancelled_seen: null,
    };
    {
        async let unawaited_bg = MultiPollOp {
            step: 0,
            polls_needed: 5,
            value: 0,
            polls: null,
            log: log.clone(),
            digit: 1,
            cancelled_seen: seen.clone(),
        };
        // Complete immediately (state == 2 Ready) with cleanup output -> must drop on scope exit once.
        async let unawaited_ready = ReadyTrackedOp {
            res_id: 2,
            drop_id: 3,
            step: 0,
            polls_needed: 1,
            log: log.clone(),
        };
        let _keep = await yield_once();
    }
    // After inner scope closes: ReadyTrackedOp child dropped at poll #1 (3), then LIFO exit:
    // unawaited_ready Ready output drops (2), then unawaited_bg cancelled+drained (1).
    // Note: eager poll #1 also ran on inner yield_once -> ReadyTrackedOp child dropped immediately (3).
    // Now on function return, outer defer runs (9).
    return 0;
}

async fn early_return_drain(log: AtomicShared<Atomic<u64>>, seen: AtomicShared<Atomic<bool>>): i32 {
    async let first = MultiPollOp {
        step: 0,
        polls_needed: 5,
        value: 0,
        polls: null,
        log: log.clone(),
        digit: 1,
        cancelled_seen: seen.clone(),
    };
    async let second = MultiPollOp {
        step: 0,
        polls_needed: 5,
        value: 0,
        polls: null,
        log: log.clone(),
        digit: 2,
        cancelled_seen: null,
    };
    return 42;
}

async fn try_error_drain(log: AtomicShared<Atomic<u64>>, seen: AtomicShared<Atomic<bool>>): i32 fails IoError {
    async let a = MultiPollOp {
        step: 0,
        polls_needed: 5,
        value: 0,
        polls: null,
        log: log.clone(),
        digit: 4,
        cancelled_seen: seen.clone(),
    };
    let _x = try may_fail(true);
    let _a = await a;
    return ok(1);
}

async fn loop_continue_drain(log: AtomicShared<Atomic<u64>>): i32 {
    var i: i32 = 0;
    while (i < 2) {
        i += 1;
        async let iter_bg = MultiPollOp {
            step: 0,
            polls_needed: 5,
            value: 0,
            polls: null,
            log: log.clone(),
            digit: i as u64,
            cancelled_seen: null,
        };
        if (i == 1) {
            continue;
        }
        discard await yield_once();
    }
    return 0;
}

async fn return_preserved_across_drain_suspend(log: AtomicShared<Atomic<u64>>): PairOut {
    async let slow_bg = PendingDrainOp {
        step: 0,
        polls_needed: 5,
        cancelled_polls: 0,
        log: log.clone(),
        digit: 7,
    };
    return PairOut { a: 123456789, b: 987654321 };
}

fn main(): i32 {
    let log1 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let seen1 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    discard task::block_on(normal_and_defer(log1.clone(), seen1.clone()));
    if (!seen1.get().load_explicit(.acquire)) {
        return 21;
    }
    if (log1.get().load_explicit(.acquire) != 3219) {
        return 22;
    }

    let log2 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let seen2 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let r2 = task::block_on(early_return_drain(log2.clone(), seen2.clone()));
    if (r2 != 42 || !seen2.get().load_explicit(.acquire) || log2.get().load_explicit(.acquire) != 21) {
        return 23;
    }

    let log3 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let seen3 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let r3 = task::block_on(try_error_drain(log3.clone(), seen3.clone()));
    var r3_ok = false;
    match r3 {
        ok(_) => { r3_ok = true; },
        err(_) => {},
    }
    if (r3_ok || !seen3.get().load_explicit(.acquire) || log3.get().load_explicit(.acquire) != 4) {
        return 24;
    }

    let log4 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    discard task::block_on(loop_continue_drain(log4.clone()));
    if (log4.get().load_explicit(.acquire) != 12) {
        return 25;
    }

    let log5 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let p = task::block_on(return_preserved_across_drain_suspend(log5.clone()));
    if (p.a != 123456789 || p.b != 987654321 || log5.get().load_explicit(.acquire) != 7) {
        return 26;
    }
    return 0;
}
"""
        self.build_and_run("async_let_drains", src, 0)

    def test_abrupt_drop_cleans_running_and_ready_slots_once(self):
        src = PRELUDE + """
async fn parent_with_children(log: AtomicShared<Atomic<u64>>): i32 {
    // Still Running (state == 1): child slot must drop synchronously on abrupt frame drop.
    async let running = ReadyTrackedOp {
        res_id: 9,
        drop_id: 1,
        step: 0,
        polls_needed: 5,
        log: log.clone(),
    };
    // Already Ready (state == 2): child dropped at poll #1 (2), cached result drops on frame drop (3).
    async let ready_cached = ReadyTrackedOp {
        res_id: 3,
        drop_id: 2,
        step: 0,
        polls_needed: 1,
        log: log.clone(),
    };
    discard await yield_once();
    return 0;
}

fn main(): i32 {
    let log = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    {
        var op = parent_with_children(log.clone());
        let w = task::Waker.noop();
        var cx = task::Cx.from_waker(&w);
        discard op.poll(&mut cx);
        // `op` goes out of scope abruptly without draining:
        // eager poll #1 of `ready_cached` dropped its child (2).
        // Abrupt reverse drop of async_slots drops `ready_cached` result (3), then `running` child (1).
    }
    if (log.get().load_explicit(.acquire) != 231) {
        return 31;
    }
    return 0;
}
"""
        self.build_and_run("async_let_abrupt_drop", src, 0)

    def test_borrow_conflicts_rejected(self):
        self.check_reject(
            "e0202_conflicting_async_let",
            PRELUDE
            + """
async fn bad(): i32 {
    var x: i32 = 1;
    async let a = add_mut(&mut x, 1);
    async let b = add_mut(&mut x, 2);
    return (await a) + (await b);
}
""",
            "E0202",
        )
        self.check_reject(
            "e0202_write_while_active",
            PRELUDE
            + """
async fn bad(): i32 {
    var x: i32 = 1;
    async let a = read_ref(&x);
    x = 5;
    return await a;
}
""",
            "E0202",
        )
        # Disjoint / ended loan after `await a` must succeed.
        src_ok = PRELUDE + """
async fn good(): i32 {
    var x: i32 = 1;
    async let a = read_ref(&x);
    let first = await a;
    x = 5;
    return first + x;
}

fn main(): i32 {
    if (task::block_on(good()) == 6) {
        return 0;
    }
    return 1;
}
"""
        self.build_and_run("async_let_loan_ends_at_await", src_ok, 0)

    def test_semantic_rejections(self):
        self.check_reject(
            "e0920_sync_fn",
            PRELUDE
            + """
fn bad(): void {
    async let a = yield_once();
}
""",
            "E0920",
        )
        self.check_reject(
            "e0920_gen_fn",
            PRELUDE
            + """
gen fn bad(): i32 {
    async let a = yield_once();
    yield 1;
}
""",
            "E0901",
        )
        self.check_reject(
            "e0921_non_op",
            PRELUDE
            + """
async fn bad(): i32 {
    async let a = 42;
    return 0;
}
""",
            "E0921",
        )
        self.check_reject(
            "e0201_double_await",
            PRELUDE
            + """
async fn bad(): i32 {
    async let a = yield_once();
    let x = await a;
    let y = await a;
    return x + y;
}
""",
            "E0201",
        )
        self.check_reject(
            "e0102_direct_read",
            PRELUDE
            + """
async fn bad(): i32 {
    async let a = yield_once();
    let b = move a;
    return 0;
}
""",
            "E0102",
        )
        self.check_reject(
            "e0102_borrow_async_let",
            PRELUDE
            + """
async fn bad(): i32 {
    async let a = yield_once();
    let p = &a;
    return await a;
}
""",
            "E0102",
        )
        self.check_reject(
            "e0102_bad_annotation",
            PRELUDE
            + """
async fn bad(): i32 {
    async let a: bool = yield_once();
    return 0;
}
""",
            "E0102",
        )
        self.check_reject(
            "e0003_async_var",
            PRELUDE
            + """
async fn bad(): i32 {
    async var a = yield_once();
    return 0;
}
""",
            "E0003",
        )
        self.check_reject(
            "e0003_for_init",
            PRELUDE
            + """
async fn bad(): i32 {
    for (async let a = yield_once(); false; ) {}
    return 0;
}
""",
            "E0003",
        )
        self.check_reject(
            "e0901_inside_defer",
            PRELUDE
            + """
async fn bad(): i32 {
    defer {
        async let a = yield_once();
    }
    return 0;
}
""",
            "E0901",
        )
        self.check_reject(
            "e0923_not_across_await",
            PRELUDE
            + """
async fn bad(): i32 {
    let g = NoAwait { id: 1 };
    async let a = yield_once();
    return g.id;
}
""",
            "E0923",
        )
        self.check_reject(
            "e0208_linear_output",
            PRELUDE
            + """
async fn bad(): i32 {
    async let a = make_linear();
    return 0;
}
""",
            "E0208",
        )

    def test_zero_extra_allocs_async_let(self):
        src = PRELUDE + """
async fn child_work(base: &i32, delta: i32): i32 {
    return await MultiPollOp {
        step: 0,
        polls_needed: 3,
        value: *base + delta,
        polls: null,
        log: null,
        digit: 0,
        cancelled_seen: null,
    };
}

async fn run_inline_children(): i32 {
    let base: i32 = 10;
    async let a = child_work(&base, 1);
    async let b = child_work(&base, 2);
    async let c = child_work(&base, 9);
    return (await a) + (await b) + (await c);
}

fn main(): i32 {
    let total = task::block_on(run_inline_children());
    return if (total == 42) { 0 } else { 1 };
}
"""
        src_path = self.root / "zero_allocs.agni"
        src_path.write_text(src, encoding="utf-8")
        for mode in ("debug", "release"):
            exe = self.root / (
                f"zero_allocs_{mode}.exe" if os.name == "nt" else f"zero_allocs_{mode}"
            )
            flags = [
                "build",
                str(src_path),
                "-o",
                str(exe),
                "--trace-resources",
                "--cache-root",
                str(self.root / f"cache-zero-alloc-{mode}"),
            ]
            if mode == "release":
                flags.append("--release")
            res = self.invoke(*flags)
            self.assertEqual(res.returncode, 0, (mode, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, (mode, run.stdout, run.stderr))
            allocs = [line for line in run.stderr.splitlines() if line.startswith("crux.alloc")]
            self.assertEqual(allocs, [], (mode, run.stderr))
            self.assertIn("crux.drop main.child_work$op", run.stderr, (mode, run.stderr))

    def test_formatter_preserves_async_let(self):
        src = self.root / "fmt_sample.agni"
        text = """module main;
import std::task;

async fn one(): i32 {
    return 1;
}

async fn run(): i32 {
    async let a = one();
    async let b: i32 = one();
    return (await a) + (await b);
}
"""
        src.write_text(text, encoding="utf-8")
        res = subprocess.run(
            [str(CLI), "fmt", "--check", str(src)],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))


if __name__ == "__main__":
    unittest.main()

"""L10.8 Part 1 tests: `defer await` execution across normal/error/cancel exits, LIFO order, abrupt drop, and rejections."""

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
import std::sync::AtomicShared;
import std::sync::mutex::Mutex;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::time;
import std::time::Duration;

fn push_digit(log: &AtomicShared<Atomic<u64>>, digit: u64): void {
    let a = log.get();
    let prev = a.load_explicit(.acquire);
    a.store_explicit(prev * 10 + digit, .release);
}

struct PushMultiPoll impl Operation {
    step: u32;
    polls_needed: u32;
    code: u64;
    log: AtomicShared<Atomic<u64>>;
    cancelled_seen: AtomicShared<Atomic<bool>>?;
}
type PushMultiPoll.Output = i32;

fn PushMultiPoll.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        if let seen = &self.cancelled_seen {
            seen.get().store_explicit(true, .release);
        }
        return Poll<i32>.ready { value: -1 };
    }
    self.step += 1;
    if (self.step < self.polls_needed) {
        cx.waker().wake();
        return Poll<i32>.pending;
    }
    push_digit(&self.log, self.code);
    return Poll<i32>.ready { value: self.code as i32 };
}

struct TrackedOp impl Operation {
    step: u32;
    id: u64;
    drop_id: u64;
    log: AtomicShared<Atomic<u64>>?;
    abort_on_cancel: bool;
}
type TrackedOp.Output = i32;

fn TrackedOp.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (self.abort_on_cancel && cx.is_cancelled()) {
        return Poll<i32>.ready { value: -1 };
    }
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<i32>.pending;
    }
    if (self.id != 0) {
        if let l = &self.log {
            push_digit(l, self.id);
        }
    }
    return Poll<i32>.ready { value: self.id as i32 };
}

drop fn TrackedOp(self: &mut TrackedOp) {
    if (self.drop_id != 0) {
        if let l = &self.log {
            push_digit(l, self.drop_id);
        }
    }
}

struct Tracked {
    id: u64;
    log: AtomicShared<Atomic<u64>>;
}

drop fn Tracked(self: &mut Tracked) {
    push_digit(&self.log, self.id);
}

async fn log_step(code: u64, log: AtomicShared<Atomic<u64>>): i32 {
    return await PushMultiPoll {
        step: 0,
        polls_needed: 3,
        code: code,
        log: move log,
        cancelled_seen: null,
    };
}

async fn log_step_checked(
    code: u64,
    log: AtomicShared<Atomic<u64>>,
    cancelled_seen: AtomicShared<Atomic<bool>>,
): i32 {
    return await PushMultiPoll {
        step: 0,
        polls_needed: 3,
        code: code,
        log: move log,
        cancelled_seen: move cancelled_seen,
    };
}

async fn log_fallible(code: u64, log: AtomicShared<Atomic<u64>>): i32 fails IoError {
    let v = await PushMultiPoll {
        step: 0,
        polls_needed: 2,
        code: code,
        log: move log,
        cancelled_seen: null,
    };
    return ok(v);
}

async fn yield_once(): i32 {
    return await TrackedOp {
        step: 0,
        id: 0,
        drop_id: 0,
        log: null,
        abort_on_cancel: false,
    };
}

fn may_fail(bad: bool): i32 fails IoError {
    if (bad) {
        return err(IoError { kind: .other, code: 7 });
    }
    return ok(10);
}
"""


class L108DeferAwaitTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_8-")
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

    def test_normal_error_scoped_loop_and_lifo_order(self):
        src = PRELUDE + """
async fn with_exits(
    mode: i32,
    val: AtomicShared<Atomic<i32>>,
    log: AtomicShared<Atomic<u64>>,
): i32 fails IoError {
    let a = Tracked { id: 1, log: log.clone() };
    defer await log_step(2, log.clone());
    let b = Tracked { id: 3, log: log.clone() };
    defer discard await log_fallible(4, log.clone());
    {
        let c = Tracked { id: 5, log: log.clone() };
        defer await log_step(6, log.clone());
        if (mode == 1) {
            val.get().store_explicit(77, .release);
            let ret = val.get().load_explicit(.acquire);
            return ok(ret); // return value captured before defers mutate val
        }
        if (mode == 2) {
            discard try may_fail(true);
        }
        discard await yield_once();
    } // block exit: drop c (5) -> defer await (6)
    defer {
        let prev_v = val.get().load_explicit(.acquire);
        val.get().store_explicit(prev_v + 100, .release);
        push_digit(&log, 7);
    }
    var i = 0;
    while (i < 2) {
        i += 1;
        defer await log_step(8, log.clone());
        if (i == 1) {
            continue;
        }
    }
    val.get().store_explicit(42, .release);
    let ret = val.get().load_explicit(.acquire);
    return ok(ret);
}

fn main(): i32 {
    // Mode 1: early return inside inner block -> LIFO: 6 (inner defer await), 5 (c), 4 (defer discard await), 3 (b), 2 (defer await), 1 (a)
    let log1 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let val1 = AtomicShared<Atomic<i32>>.new(Atomic<i32>.new(0));
    let r1 = task::block_on(with_exits(1, val1.clone(), log1.clone()));
    match r1 {
        ok(v) => { if (v != 77) { return 1; } },
        err(_) => { return 2; },
    }
    if (log1.get().load_explicit(.acquire) != 654321) { return 3; }

    // Mode 2: try failure -> same LIFO 654321
    let log2 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let val2 = AtomicShared<Atomic<i32>>.new(Atomic<i32>.new(0));
    let r2 = task::block_on(with_exits(2, val2.clone(), log2.clone()));
    match r2 {
        ok(_) => { return 4; },
        err(_) => {},
    }
    if (log2.get().load_explicit(.acquire) != 654321) { return 5; }

    // Mode 0: inner block (6, 5), 2 loop passes (8, 8), then normal return: 7 (sync defer, adds 100 to val0 AFTER return expr read), 4, 3, 2, 1
    let log0 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let val0 = AtomicShared<Atomic<i32>>.new(Atomic<i32>.new(0));
    let r0 = task::block_on(with_exits(0, val0.clone(), log0.clone()));
    match r0 {
        ok(v) => { if (v != 42) { return 6; } },
        err(_) => { return 7; },
    }
    if (val0.get().load_explicit(.acquire) != 142) { return 8; }
    if (log0.get().load_explicit(.acquire) != 658874321) { return 9; }
    return 0;
}
"""
        self.build_and_run("normal_error_scoped_loop", src, expected_exit=0)

    def test_shielded_across_cancel_and_timeout(self):
        src = PRELUDE + """
struct PendingWaiter impl Operation {
    polls: u32;
    cancel_on_poll: u32;
    canceller: Canceller;
}
type PendingWaiter.Output = Result<i32, IoError>;

fn PendingWaiter.poll(self: &mut Self, cx: &mut Cx): Poll<Result<i32, IoError>> {
    if let r = cx.reason() {
        return Poll<Result<i32, IoError>>.ready { value: err(r.to_io_error()) };
    }
    self.polls += 1;
    if (self.polls == self.cancel_on_poll) {
        self.canceller.cancel();
    }
    if (self.polls < 4) {
        cx.waker().wake();
        return Poll<Result<i32, IoError>>.pending;
    }
    return Poll<Result<i32, IoError>>.ready { value: ok(0) };
}

async fn cancelled_task(
    canceller: Canceller,
    log: AtomicShared<Atomic<u64>>,
    saw_cancel_in_defer: AtomicShared<Atomic<bool>>,
): i32 fails IoError {
    // Wait until outer scope cancels; defer await must run shielded and finish 3 polls!
    defer await log_step_checked(9, move log, move saw_cancel_in_defer);
    discard try await PendingWaiter { polls: 0, cancel_on_poll: 2, canceller: move canceller };
    return ok(1);
}

async fn scoped_shield_restores_outer_cancel(
    canceller: Canceller,
    log: AtomicShared<Atomic<u64>>,
    saw_in_defer: AtomicShared<Atomic<bool>>,
    saw_after_block: AtomicShared<Atomic<bool>>,
): i32 fails IoError {
    {
        defer await log_step_checked(5, move log, move saw_in_defer);
        canceller.cancel();
    }
    // Outer cancellation must be visible again once scoped defer await finishes!
    match await task::checkpoint() {
        ok() => {},
        err(_) => {
            saw_after_block.get().store_explicit(true, .release);
            return ok(10);
        },
    }
    return ok(0);
}

struct SpinSlowly impl Operation {
    polls: u32;
    log: AtomicShared<Atomic<u64>>;
    saw_cancel: AtomicShared<Atomic<bool>>;
}
type SpinSlowly.Output = i32;

fn SpinSlowly.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        self.saw_cancel.get().store_explicit(true, .release);
    }
    self.polls += 1;
    if (self.polls < 3) {
        cx.waker().wake();
        return Poll<i32>.pending;
    }
    push_digit(&self.log, 4);
    return Poll<i32>.ready { value: 1 };
}

async fn expired_timeout_cleanup(
    log: AtomicShared<Atomic<u64>>,
    saw_cancel: AtomicShared<Atomic<bool>>,
): i32 {
    defer await SpinSlowly { polls: 0, log: move log, saw_cancel: move saw_cancel };
    // Burn past the short 1ms outer timeout before hitting exit.
    let start = time::Instant.now();
    while (time::Instant.now().duration_since(start) < Duration.from_millis(5)) {}
    discard await task::checkpoint();
    return 1;
}

fn main(): i32 {
    // 1. CancelScope triggers mid-task -> try exits -> defer await runs shielded to completion!
    let log2 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let saw_cancel2 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let cs = CancelScope.new();
    let scope2 = cs.scope();
    let res2 = task::block_on_ctx(
        &scope2,
        cancelled_task(cs.canceller(), log2.clone(), saw_cancel2.clone()),
    );
    match res2 {
        ok(_) => { return 1; },
        err(e) => {
            match e.kind {
                .cancelled => {},
                _ => { return 2; },
            }
        },
    }
    if (saw_cancel2.get().load_explicit(.acquire)) { return 3; }
    if (log2.get().load_explicit(.acquire) != 9) { return 4; }

    // 2. Scoped `{ defer await }` restores outer cancellation afterwards
    let log3 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let saw_in3 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let saw_after3 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let cs3 = CancelScope.new();
    let scope3 = cs3.scope();
    let res3 = task::block_on_ctx(
        &scope3,
        scoped_shield_restores_outer_cancel(
            cs3.canceller(),
            log3.clone(),
            saw_in3.clone(),
            saw_after3.clone(),
        ),
    );
    match res3 {
        ok(v) => { if (v != 10) { return 5; } },
        err(_) => { return 6; },
    }
    if (saw_in3.get().load_explicit(.acquire) || !saw_after3.get().load_explicit(.acquire) ||
        log3.get().load_explicit(.acquire) != 5) {
        return 7;
    }

    // 3. Outer timeout already expired when entering defer await -> still completes shielded!
    let log4 = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    let saw_cancel4 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let res4 = task::block_on(
        task::timeout(
            Duration.from_millis(1),
            expired_timeout_cleanup(log4.clone(), saw_cancel4.clone()),
        ),
    );
    match res4 {
        ok(v) => { if (v != 1) { return 8; } },
        err(_) => { return 9; },
    }
    if (saw_cancel4.get().load_explicit(.acquire) || log4.get().load_explicit(.acquire) != 4) {
        return 10;
    }
    return 0;
}
"""
        self.build_and_run("shielded_cancel_timeout", src, expected_exit=0)

    def test_abrupt_drop_skips_async_defer_and_drops_live_resources_once(self):
        src = PRELUDE + """
async fn two_phase(log: AtomicShared<Atomic<u64>>): i32 {
    let a = Tracked { id: 1, log: log.clone() };
    defer await log_step(9, log.clone()); // must NOT run synchronously on abrupt drop
    defer { push_digit(&log, 7); } // sync defer MUST run once
    let b = Tracked { id: 2, log: log.clone() };
    discard await TrackedOp {
        step: 0,
        id: 3,
        drop_id: 4,
        log: log.clone(),
        abort_on_cancel: false,
    };
    return 0;
}

async fn drop_mid_defer_await(log: AtomicShared<Atomic<u64>>): i32 {
    let a = Tracked { id: 1, log: log.clone() };
    defer await TrackedOp {
        step: 0,
        id: 9,
        drop_id: 5,
        log: log.clone(),
        abort_on_cancel: false,
    };
    return 0;
}

fn main(): i32 {
    let w = Waker.noop();
    var cx = Cx.from_waker(&w);

    // Case A: drop while suspended before defer await -> drops $awaiting (4), b (2), sync defer (7), a (1), skips async defer (9)
    let log_a = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    {
        var op = two_phase(log_a.clone());
        match op.poll(&mut cx) {
            .pending => {},
            .ready { value: _ } => { return 1; },
        }
    }
    if (log_a.get().load_explicit(.acquire) != 4271) { return 2; }

    // Case B: drop while suspended mid-way INSIDE defer await -> drops child TrackedOp (5) and a (1) once!
    let log_b = AtomicShared<Atomic<u64>>.new(Atomic<u64>.new(0));
    {
        var op2 = drop_mid_defer_await(log_b.clone());
        match op2.poll(&mut cx) {
            .pending => {},
            .ready { value: _ } => { return 3; },
        }
    }
    if (log_b.get().load_explicit(.acquire) != 51) { return 4; }
    return 0;
}
"""
        self.build_and_run("abrupt_drop", src, expected_exit=0)

    def test_rejections_and_formatter(self):
        # 1. Outside async fn -> E0920
        self.check_reject(
            "sync_fn_defer_await",
            PRELUDE + "fn bad(log: AtomicShared<Atomic<u64>>): void { defer await log_step(1, move log); }\nfn main(): i32 { return 0; }\n",
            "E0920",
        )
        self.check_reject(
            "gen_fn_defer_await",
            PRELUDE + "gen fn bad(log: AtomicShared<Atomic<u64>>): i32 { defer await log_step(1, move log); yield 1; }\nfn main(): i32 { return 0; }\n",
            "E0901",
        )
        # 2. Disallowed await forms in defer -> E0901
        self.check_reject(
            "defer_call_await",
            PRELUDE + "fn sink(v: i32): void {}\nasync fn bad(): void { defer sink(await yield_once()); }\nfn main(): i32 { return 0; }\n",
            "E0901",
        )
        self.check_reject(
            "defer_block_await",
            PRELUDE + "async fn bad(): void { defer { let x = await yield_once(); discard x; } }\nfn main(): i32 { return 0; }\n",
            "E0901",
        )
        self.check_reject(
            "defer_nested_await",
            PRELUDE + "async fn echo(v: i32): i32 { return v; }\nasync fn bad(): void { defer await echo(await yield_once()); }\nfn main(): i32 { return 0; }\n",
            "E0901",
        )
        # 3. @task::not_across_await guard held when defer await suspends -> E0923
        self.check_reject(
            "guard_across_defer_await",
            PRELUDE
            + """
async fn bad_guard(m: &Mutex<i32>): i32 {
    let g = m.lock();
    defer await yield_once();
    return *g.get();
}
fn main(): i32 { return 0; }
""",
            "E0923",
        )
        # 4. Formatter check on defer await (format then check idempotency)
        src = PRELUDE + """async fn fmt_ok(log: AtomicShared<Atomic<u64>>): void {
    defer await log_step(1, log.clone());
    defer discard await log_fallible(2, move log);
    discard await yield_once();
}
"""
        fp = self.root / "fmt_defer_await.agni"
        fmt = subprocess.run(
            [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(fp)],
            input=src,
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(fmt.returncode, 0, (fmt.stdout, fmt.stderr))
        self.assertIn("defer await log_step(1, log.clone());", fmt.stdout)
        self.assertIn("defer discard await log_fallible(2, move log);", fmt.stdout)
        chk = subprocess.run(
            [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(fp), "--check"],
            input=fmt.stdout,
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(chk.returncode, 0, (chk.stdout, chk.stderr))


if __name__ == "__main__":
    unittest.main()

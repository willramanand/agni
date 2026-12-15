"""L10.7 tests: ambient Cx.scope, child propagation, timeout, cancel_scope, shield, checkpoint, yield_now, linear traces."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def _default_compiler() -> Path:
    env_c = os.environ.get("AGNI_COMPILER") or os.environ.get("CAIRN_COMPILER")
    if env_c and Path(env_c).is_file():
        return Path(env_c).resolve()
    root = Path(__file__).resolve().parents[1]
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = root / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (root / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class L107CancellationTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_7-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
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

    def build_and_run_modes(self, source: str, modes=("debug", "release"), expected_exit: int = 0):
        src = self.root / "main.agni"
        src.write_text(source, encoding="utf-8")
        for mode in modes:
            with self.subTest(mode=mode):
                exe = self.root / (f"main_{mode}.exe" if os.name == "nt" else f"main_{mode}")
                flags = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / f"cache-{mode}")]
                if mode == "release":
                    flags.append("--release")
                res = self.invoke(*flags)
                self.assertEqual(res.returncode, 0, (mode, res.stdout, res.stderr))
                run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, expected_exit, (mode, run.stdout, run.stderr))

    def test_scope_hierarchy_propagation_and_cross_thread_wake(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::io::error::ErrorKind;
import std::io::error::IoError;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Scope;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::Duration;

struct ParkUntilCancelOp impl Operation {
    parked: AtomicShared<Atomic<bool>>;
    polls: AtomicShared<Atomic<u32>>;
}
type ParkUntilCancelOp.Output = Result<u32, IoError>;

fn is_cancelled(e: IoError): bool {
    return match (e.kind) {
        .cancelled => true,
        _ => false,
    };
}

fn ParkUntilCancelOp.poll(self: &mut Self, cx: &mut Cx): Poll<Result<u32, IoError>> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if let r = cx.reason() {
        return Poll<Result<u32, IoError>>.ready { value: err(r.to_io_error()) };
    }
    self.parked.get().store_explicit(true, .release);
    return Poll<Result<u32, IoError>>.pending;
}

async fn yield_until_cancelled(loops: &mut u32): void fails IoError {
    while (true) {
        let keep = await task::yield_now();
        if (!keep) {
            break;
        }
        *loops += 1;
    }
    try await task::checkpoint();
    return ok();
}

fn main(): void {
    // 1. Hierarchical propagation: parent -> child -> grandchild; child cancel does NOT cancel parent or sibling.
    {
        let root = CancelScope.new();
        let child_a = root.child();
        let child_b = root.child();
        let grand_a = child_a.child();
        let grand_a_scope = grand_a.scope();

        assert(!root.is_cancelled(), "root starts live");
        assert(!child_a.is_cancelled(), "child_a starts live");
        assert(!child_b.is_cancelled(), "child_b starts live");
        assert(!grand_a.is_cancelled(), "grand_a starts live");

        // Cancelling child_a cancels grand_a, NOT root or child_b.
        child_a.cancel();
        assert(child_a.is_cancelled(), "child_a cancelled");
        assert(grand_a.is_cancelled(), "grand_a cancelled via child_a");
        assert(grand_a_scope.is_cancelled(), "grand_a_scope observes cancel");
        assert(!root.is_cancelled(), "root stays live when child cancels");
        assert(!child_b.is_cancelled(), "sibling child_b stays live");

        // Dropping child_a already unlinks cleanly; cancelling root cancels child_b and a fresh child.
        let child_c = root.child();
        let tok_c = child_c.token();
        root.cancel();
        assert(root.is_cancelled(), "root cancelled");
        assert(child_b.is_cancelled(), "child_b cancelled from root");
        assert(child_c.is_cancelled(), "child_c cancelled from root");
        assert(tok_c.is_cancelled(), "tok_c observes root cancel");

        // Child created after parent is already cancelled starts cancelled immediately.
        let late = root.child();
        assert(late.is_cancelled(), "late child starts cancelled");
    }

    // 2. Dropping a parent CancelScope cancels its active children (unlink break + structured cancel).
    var leaked_child_scope = Scope.none();
    {
        let p = CancelScope.new();
        let ch = p.child();
        leaked_child_scope = ch.scope();
        assert(!leaked_child_scope.is_cancelled(), "child scope live before parent drop");
    }
    assert(leaked_child_scope.is_cancelled(), "dropping scope cancels it cleanly");

    // 3. Cross-thread Canceller wakes parked task::block_on_ctx without spinning.
    {
        let root = CancelScope.new();
        let child = root.child();
        let trig = child.canceller();
        let parked = AtomicShared.new(Atomic<bool>.new(false));
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let parked_w = parked.clone();
        let worker = thread::start(fn [move trig, move parked_w](): i32 {
            while (!parked_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration.from_millis(1));
            }
            thread::sleep(Duration.from_millis(15));
            trig.cancel();
            return 0;
        });
        let child_scope = child.scope();
        let res = task::block_on_ctx(&child_scope, ParkUntilCancelOp { parked: parked.clone(), polls: polls.clone() });
        discard (move worker).join();
        match (res) {
            ok(_) => { assert(false, "expected cancelled error"); },
            err(e) => { assert(is_cancelled(e), "expected ErrorKind.cancelled"); },
        }
        assert(polls.get().load_explicit(.acquire) <= 4, "block_on_ctx should park without spin");
        assert(!root.is_cancelled(), "cancelling child must not cancel root");
    }

    // 4. Cross-thread Canceller wakes OsReactor.block_on_ctx as well.
    {
        let root = CancelScope.new();
        let trig = root.canceller();
        let parked = AtomicShared.new(Atomic<bool>.new(false));
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let parked_w = parked.clone();
        let worker = thread::start(fn [move trig, move parked_w](): i32 {
            while (!parked_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration.from_millis(1));
            }
            thread::sleep(Duration.from_millis(15));
            trig.cancel();
            return 0;
        });
        var reactor = match (OsReactor.new()) {
            ok(r) => move r,
            err(_) => { assert(false, "OsReactor.new failed"); return; },
        };
        let rscope = root.scope();
        let run_res = reactor.block_on_ctx(&rscope, ParkUntilCancelOp { parked: parked.clone(), polls: polls.clone() });
        discard (move worker).join();
        match (run_res) {
            ok(inner) => {
                match (inner) {
                    ok(_) => { assert(false, "expected reactor cancel err"); },
                    err(e) => { assert(is_cancelled(e), "reactor ErrorKind.cancelled"); },
                }
            },
            err(_) => { assert(false, "reactor wait failed"); },
        }
        assert(polls.get().load_explicit(.acquire) <= 4, "OsReactor.block_on_ctx should park");
    }

    // 5. yield_now returns false once cancelled, and checkpoint fails immediately without yielding.
    {
        let scope = CancelScope.new();
        let trig = scope.canceller();
        let killer = thread::start(fn [move trig](): i32 {
            thread::sleep(Duration.from_millis(15));
            trig.cancel();
            return 0;
        });
        var loops: u32 = 0;
        let sc = scope.scope();
        let res = task::block_on_ctx(&sc, yield_until_cancelled(&mut loops));
        discard (move killer).join();
        match (res) {
            ok() => { assert(false, "yield_until_cancelled must fail"); },
            err(e) => { assert(is_cancelled(e), "expected cancelled after yield loop"); },
        }
    }
}
"""
        )

    def test_timeout_expired_deadlines_cancel_scope_and_drops(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::io::error::ErrorKind;
import std::io::error::IoError;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::timer;
import std::thread;
import std::time::Duration;

struct NeverTrackedOp impl Operation {
    drops: AtomicShared<Atomic<u32>>;
    polls: AtomicShared<Atomic<u32>>;
}
type NeverTrackedOp.Output = i32;

fn NeverTrackedOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return Poll<i32>.pending;
}

drop fn NeverTrackedOp(self: &mut NeverTrackedOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

struct ReadyTrackedOp impl Operation {
    drops: AtomicShared<Atomic<u32>>;
    polls: AtomicShared<Atomic<u32>>;
    val: i32;
}
type ReadyTrackedOp.Output = i32;

fn ReadyTrackedOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return Poll<i32>.ready { value: self.val };
}

drop fn ReadyTrackedOp(self: &mut ReadyTrackedOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

fn is_timed_out(e: IoError): bool {
    return match (e.kind) {
        .timed_out => true,
        _ => false,
    };
}

fn is_cancelled(e: IoError): bool {
    return match (e.kind) {
        .cancelled => true,
        _ => false,
    };
}

async fn cooperative_sleep_check(): i32 fails IoError {
    if let e = await timer::sleep(Duration.from_secs(5)) {
        return err(e);
    }
    return ok(1);
}

async fn narrowed_timeout_keeps_outer_live(): bool fails IoError {
    let drops = AtomicShared.new(Atomic<u32>.new(0));
    let polls = AtomicShared.new(Atomic<u32>.new(0));
    match (await task::timeout(Duration.from_millis(15), NeverTrackedOp { drops: drops.clone(), polls: polls.clone() })) {
        ok(_) => { return ok(false); },
        err(e) => {
            if (!is_timed_out(e)) { return ok(false); }
        },
    }
    assert(drops.get().load_explicit(.acquire) == 1, "timed out inner dropped once");
    try await task::checkpoint();
    return ok(true);
}

fn main(): void {
    // 1. Pre-expired deadline (0ms) rejects immediately and drops inner once.
    {
        let drops = AtomicShared.new(Atomic<u32>.new(0));
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let res = task::block_on(
            task::timeout(Duration.from_millis(0), ReadyTrackedOp { drops: drops.clone(), polls: polls.clone(), val: 99 })
        );
        match (res) {
            ok(_) => { assert(false, "expired deadline must return timed_out"); },
            err(e) => { assert(is_timed_out(e), "expected timed_out for ZERO deadline"); },
        }
        assert(polls.get().load_explicit(.acquire) == 0, "pre-expired ReadyOp should not start");
        assert(drops.get().load_explicit(.acquire) == 1, "pre-expired op released once");
    }

    // 2. Timeout before ReadyTrackedOp finishes returns ok and drops inner once.
    {
        let drops = AtomicShared.new(Atomic<u32>.new(0));
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let res = task::block_on(
            task::timeout(Duration.from_millis(500), ReadyTrackedOp { drops: drops.clone(), polls: polls.clone(), val: 77 })
        );
        match (res) {
            ok(v) => { assert(v == 77, "expected 77"); },
            err(_) => { assert(false, "fast op must succeed under 500ms timeout"); },
        }
        assert(drops.get().load_explicit(.acquire) == 1, "completed op released once");
    }

    // 3. Timeout bounding NeverTrackedOp aborts on expiry and drops inner once.
    {
        let drops = AtomicShared.new(Atomic<u32>.new(0));
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let res = task::block_on(
            task::timeout(Duration.from_millis(20), NeverTrackedOp { drops: drops.clone(), polls: polls.clone() })
        );
        match (res) {
            ok(_) => { assert(false, "NeverTrackedOp must time out"); },
            err(e) => { assert(is_timed_out(e), "expected timed_out"); },
        }
        assert(drops.get().load_explicit(.acquire) == 1, "aborted NeverTrackedOp released once");
    }

    // 4. Inner timeout expiry leaves outer scope uncancelled, plus nested timeout (outer shorter vs inner shorter).
    {
        let outer = CancelScope.new();
        let osc = outer.scope();
        match (task::block_on_ctx(&osc, narrowed_timeout_keeps_outer_live())) {
            ok(flag) => { assert(flag, "outer scope remained live"); },
            err(_) => { assert(false, "checkpoint should not fail after inner timeout"); },
        }

        let d_n = AtomicShared.new(Atomic<u32>.new(0));
        let p_n = AtomicShared.new(Atomic<u32>.new(0));
        let nested = task::block_on(
            task::timeout(
                Duration.from_millis(15),
                task::timeout(Duration.from_millis(500), NeverTrackedOp { drops: d_n.clone(), polls: p_n.clone() })
            )
        );
        match (nested) {
            ok(inner) => {
                discard move inner;
                assert(false, "outer 15ms timeout must win");
            },
            err(e) => { assert(is_timed_out(e), "expected outer timed_out"); },
        }
        assert(d_n.get().load_explicit(.acquire) == 1, "nested inner released once");
    }

    // 5. timer::sleep leaf obeys Cx.reason() under timeout and cancel_scope.
    {
        let res = task::block_on(task::timeout(Duration.from_millis(15), cooperative_sleep_check()));
        match (res) {
            ok(inner) => {
                match (inner) {
                    ok(_) => { assert(false, "sleep should time out"); },
                    err(e) => { assert(is_timed_out(e), "sleep leaf timed_out"); },
                }
            },
            err(e) => { assert(is_timed_out(e), "wrapper timed_out"); },
        }
    }

    // 6. task::cancel_scope(op) aborts NeverTrackedOp on cross-thread cancel and releases once.
    {
        let drops = AtomicShared.new(Atomic<u32>.new(0));
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let (scoped, cancel) = task::cancel_scope(NeverTrackedOp { drops: drops.clone(), polls: polls.clone() });
        let worker = thread::start(fn [move cancel](): i32 {
            thread::sleep(Duration.from_millis(20));
            cancel.cancel();
            return 0;
        });
        let res = task::block_on(move scoped);
        discard (move worker).join();
        match (res) {
            ok(_) => { assert(false, "cancel_scope must abort inner op"); },
            err(e) => { assert(is_cancelled(e), "expected cancelled from cancel_scope"); },
        }
        assert(drops.get().load_explicit(.acquire) == 1, "cancel_scope inner released once");
    }
}
"""
        )

    def test_shield_preserves_pending_cancel_on_exit(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::io::error::ErrorKind;
import std::io::error::IoError;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Scope;
import std::task::reactor::OsReactor;
import std::task::timer;
import std::thread;
import std::time::Duration;

fn is_cancelled(e: IoError): bool {
    return match (e.kind) {
        .cancelled => true,
        _ => false,
    };
}

fn is_timed_out(e: IoError): bool {
    return match (e.kind) {
        .timed_out => true,
        _ => false,
    };
}

async fn shielded_inner(c: Canceller, flag: AtomicShared<Atomic<bool>>): i32 {
    // Trigger outer cancellation RIGHT INSIDE the shielded block.
    c.cancel();
    // Inside shield, checkpoint, yield_now, and timer::sleep MUST NOT observe outer cancellation.
    match (await task::checkpoint()) {
        ok() => {},
        err(_) => { return -1; },
    }
    if (!await task::yield_now()) {
        return -2;
    }
    if (await timer::sleep(Duration.from_millis(15)) != null) {
        return -3;
    }
    flag.get().store_explicit(true, .release);
    return 42;
}

async fn shielded_cleanup_section(c: Canceller, ran_shielded: AtomicShared<Atomic<bool>>): i32 fails IoError {
    let inner_val = await task::shield(shielded_inner(c.clone(), ran_shielded.clone()));
    if (inner_val != 42) {
        return ok(-10);
    }
    // Critical L10.7 invariant: after shield exits, outer pending cancel MUST still be set!
    let still_yield_live = await task::yield_now();
    assert(!still_yield_live, "outer cancel preserved after shield exit");
    try await task::checkpoint();
    return ok(inner_val);
}

async fn shield_sleep_inner(flag: AtomicShared<Atomic<bool>>): i32 {
    discard await timer::sleep(Duration.from_millis(30));
    flag.get().store_explicit(true, .release);
    return 123;
}

async fn shield_vs_outer_timeout(ran: AtomicShared<Atomic<bool>>): i32 fails IoError {
    let val = await task::shield(shield_sleep_inner(ran.clone()));
    assert(val == 123, "shielded work completed past outer timeout");
    try await task::checkpoint();
    return ok(val);
}

async fn check_only(): i32 {
    match (await task::checkpoint()) {
        ok() => { return 11; },
        err(_) => { return -1; },
    }
}

async fn sleep_long(): i32 {
    discard await timer::sleep(Duration.from_secs(5));
    return 99;
}

struct CountedSleepOp impl Operation {
    polls: AtomicShared<Atomic<u32>>;
    inner: timer::Sleep;
}
type CountedSleepOp.Output = i32;

fn CountedSleepOp.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    match (self.inner.poll(cx)) {
        .ready { value: _ } => { return Poll<i32>.ready { value: 55 }; },
        .pending => { return Poll<i32>.pending; },
    }
}

struct SlowInitPollOp impl Operation {
    polls: AtomicShared<Atomic<u32>>;
    drops: AtomicShared<Atomic<u32>>;
}
type SlowInitPollOp.Output = i32;

fn SlowInitPollOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    thread::sleep(Duration.from_millis(20));
    return Poll<i32>.pending;
}

drop fn SlowInitPollOp(self: &mut SlowInitPollOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

struct CancelOnceShieldOp impl Operation {
    polls: AtomicShared<Atomic<u32>>;
    trigger: Canceller;
    fired: bool;
    inner: timer::Sleep;
}
type CancelOnceShieldOp.Output = i32;

fn CancelOnceShieldOp.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if (!self.fired) {
        self.fired = true;
        self.trigger.cancel();
    }
    match (self.inner.poll(cx)) {
        .ready { value: _ } => { return Poll<i32>.ready { value: 88 }; },
        .pending => { return Poll<i32>.pending; },
    }
}

fn main(): void {
    // 1. Pre-cancelled / mid-cancelled outer scope still lets shield run and exit with pending cancel preserved.
    {
        let cs = CancelScope.new();
        let c = cs.canceller();
        let sc = cs.scope();
        let flag = AtomicShared.new(Atomic<bool>.new(false));
        let res = task::block_on_ctx(&sc, shielded_cleanup_section(move c, flag.clone()));
        assert(flag.get().load_explicit(.acquire), "shielded section finished");
        match (res) {
            ok(_) => { assert(false, "post-shield checkpoint must observe outer cancel"); },
            err(e) => { assert(is_cancelled(e), "post-shield error must be cancelled"); },
        }
    }

    // 2. Outer timeout wraps shield: shield completes 30ms sleep un-aborted, post-shield sees .timed_out.
    {
        let flag = AtomicShared.new(Atomic<bool>.new(false));
        let res = task::block_on(task::timeout(Duration.from_millis(5), shield_vs_outer_timeout(flag.clone())));
        assert(flag.get().load_explicit(.acquire), "shield ran un-aborted under shorter outer timeout");
        match (res) {
            ok(inner) => {
                match (inner) {
                    ok(_) => { assert(false, "checkpoint after shield must see timed_out"); },
                    err(e) => { assert(is_timed_out(e), "expected timed_out"); },
                }
            },
            err(e) => { assert(is_timed_out(e), "expected timed_out"); },
        }
    }

    // 3. shield_for has its own deadline independent of outer cancel.
    {
        let outer = CancelScope.new();
        outer.cancel();
        let osc = outer.scope();
        let ok_res = task::block_on_ctx(&osc, task::shield_for(Duration.from_millis(200), check_only()));
        match (ok_res) {
            ok(v) => { assert(v == 11, "shield_for ignored outer cancel"); },
            err(_) => { assert(false, "shield_for within budget should succeed"); },
        }

        let slow_res = task::block_on_ctx(&osc, task::shield_for(Duration.from_millis(15), sleep_long()));
        match (slow_res) {
            ok(_) => { assert(false, "shield_for own deadline must expire"); },
            err(e) => { assert(is_timed_out(e), "shield_for timed_out"); },
        }
    }

    // 4. Regression: shield under ALREADY EXPIRED outer Scope.timeout(0ms) must sleep cleanly without spinning or deadlocking.
    {
        let expired_scope = Scope.timeout(Duration.from_millis(0));
        let p_block = AtomicShared.new(Atomic<u32>.new(0));
        let v_block = task::block_on_ctx(
            &expired_scope,
            task::shield(CountedSleepOp { polls: p_block.clone(), inner: timer::sleep(Duration.from_millis(20)) })
        );
        assert(v_block == 55, "block_on_ctx expired outer deadline shielded sleep finished");
        assert(p_block.get().load_explicit(.acquire) <= 4, "block_on_ctx shield must not busy-spin on expired deadline");

        let p_react = AtomicShared.new(Atomic<u32>.new(0));
        var reactor = match (OsReactor.new()) {
            ok(r) => move r,
            err(_) => { assert(false, "OsReactor.new failed"); return; },
        };
        let r_res = reactor.block_on_ctx(
            &expired_scope,
            task::shield(CountedSleepOp { polls: p_react.clone(), inner: timer::sleep(Duration.from_millis(20)) })
        );
        match (r_res) {
            ok(v) => { assert(v == 55, "reactor block_on_ctx expired outer deadline shielded sleep finished"); },
            err(_) => { assert(false, "reactor wait failed"); },
        }
        assert(p_react.get().load_explicit(.acquire) <= 4, "OsReactor shield must park cleanly on expired deadline");
    }

    // 5. Regression: already-cancelled CancelScoped wrapping shield must not spin re-arming hook_waker.
    {
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let dummy = CancelScope.new();
        let (scoped, sc_trig) = task::cancel_scope(
            task::shield(
                CancelOnceShieldOp {
                    polls: polls.clone(),
                    trigger: dummy.canceller(),
                    fired: false,
                    inner: timer::sleep(Duration.from_millis(20)),
                }
            )
        );
        sc_trig.cancel();
        let res = task::block_on(move scoped);
        match (res) {
            ok(v) => { assert(v == 88, "cancel_scope+shield finished without abort"); },
            err(_) => { assert(false, "shield inside cancelled CancelScoped must finish"); },
        }
        assert(polls.get().load_explicit(.acquire) <= 4, "cancelled CancelScoped+shield must not spin");
    }

    // 6. Regression: ShieldFor whose deadline expires INSIDE inner poll fails timed_out immediately without re-arming.
    {
        let polls = AtomicShared.new(Atomic<u32>.new(0));
        let drops = AtomicShared.new(Atomic<u32>.new(0));
        let res = task::block_on(
            task::shield_for(
                Duration.from_millis(5),
                SlowInitPollOp { polls: polls.clone(), drops: drops.clone() }
            )
        );
        match (res) {
            ok(_) => { assert(false, "ShieldFor expired during inner poll must return timed_out"); },
            err(e) => { assert(is_timed_out(e), "expected timed_out"); },
        }
        assert(polls.get().load_explicit(.acquire) == 1, "ShieldFor expired during poll #1 must not poll again");
        assert(drops.get().load_explicit(.acquire) == 1, "ShieldFor inner dropped once");
    }
}
"""
        )

    def test_live_linear_cancellation_traces_executor_and_context_bridge(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::context;
import std::io::error::ErrorKind;
import std::io::error::IoError;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::task::scope as task_scope;
import std::task::timer;
import std::thread;
import std::time::Duration;

fn is_cancelled(e: IoError): bool {
    return match (e.kind) {
        .cancelled => true,
        _ => false,
    };
}

struct TraceCounters {
    commits: Atomic<u32>;
    rollbacks: Atomic<u32>;
    drops: Atomic<u32>;
}

fn new_counters(): AtomicShared<TraceCounters> {
    return AtomicShared.new(TraceCounters {
        commits: Atomic<u32>.new(0),
        rollbacks: Atomic<u32>.new(0),
        drops: Atomic<u32>.new(0),
    });
}

linear struct LinearLease {
    id: u32;
    committed: bool;
    counts: AtomicShared<TraceCounters>;
}

fn LinearLease.commit(var self: LinearLease) {
    discard self.counts.get().commits.fetch_add_wrapping_explicit(1, .acq_rel);
    self.committed = true;
}

drop fn LinearLease(self: &mut LinearLease) {
    discard self.counts.get().drops.fetch_add_wrapping_explicit(1, .acq_rel);
    if (!self.committed) {
        discard self.counts.get().rollbacks.fetch_add_wrapping_explicit(1, .acq_rel);
    }
}

fn make_lease(id: u32, counts: AtomicShared<TraceCounters>): LinearLease {
    return LinearLease { id: id, committed: false, counts: move counts };
}

async fn consume_after_yield(l: LinearLease): i32 {
    discard await task::yield_now();
    (move l).commit();
    return 1;
}

struct ParkNeverOp impl task::Operation {
    ready_flag: AtomicShared<Atomic<bool>>;
}
type ParkNeverOp.Output = i32;

fn ParkNeverOp.poll(self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    self.ready_flag.get().store_explicit(true, .release);
    return task::Poll<i32>.pending;
}

async fn consume_after_mid_cancel(l: LinearLease, parked: AtomicShared<Atomic<bool>>): i32 {
    discard await task::yield_now();
    discard await ParkNeverOp { ready_flag: move parked };
    (move l).commit();
    return 1;
}

// Suspension 1, Suspension 2 after partial move of `first`, try-checkpoint exit, and normal commit.
async fn staged_linear_work(
    c: AtomicShared<TraceCounters>,
    cancel_at_step: u32,
    trigger: Canceller
): i32 fails IoError {
    var first = make_lease(1, c.clone());
    var second = make_lease(2, c.clone());

    // Suspension 1: both `first` and `second` are live.
    if (cancel_at_step == 1) {
        trigger.cancel();
    }
    try await task::yield_check();

    // Partial move: consume `first` before Suspension 2; only `second` stays live.
    (move first).commit();

    if (cancel_at_step == 2) {
        trigger.cancel();
    }
    // Suspension 2 (try await checkpoint / sleep).
    try await task::checkpoint();
    discard await timer::sleep(Duration.from_millis(5));
    if (cancel_at_step == 3) {
        trigger.cancel();
        try await task::checkpoint();
    }

    (move second).commit();
    return ok(7);
}

async fn sleep_forever_io(): i32 fails IoError {
    if let e = await timer::sleep(Duration.from_secs(5)) {
        return err(e);
    }
    return ok(1);
}

async fn sleep_forever_code(): u8 {
    if let e = await timer::sleep(Duration.from_secs(5)) {
        return match (e.kind) {
            .cancelled => 1,
            .timed_out => 2,
            _ => 3,
        };
    }
    return 0;
}

fn main(): void {
    // Trace 1: Dropped BEFORE polling (both direct drop and Duration.from_millis(0) timeout).
    {
        let c_param = new_counters();
        let op_param = consume_after_yield(make_lease(10, c_param.clone()));
        let expired = task::block_on(task::timeout(Duration.from_millis(0), move op_param));
        match (expired) {
            ok(_) => { assert(false, "expired linear op fails"); },
            err(_) => {},
        }
        assert(c_param.get().commits.load_explicit(.acquire) == 0, "unpolled param not committed");
        assert(c_param.get().rollbacks.load_explicit(.acquire) == 1, "unpolled param rolled back once");
        assert(c_param.get().drops.load_explicit(.acquire) == 1, "unpolled param dropped once");
    }

    // Trace 2: Cancel at suspension 1 -> both live linear values roll back once.
    {
        let c = new_counters();
        let cs = CancelScope.new();
        let sc = cs.scope();
        let res = task::block_on_ctx(&sc, staged_linear_work(c.clone(), 1, cs.canceller()));
        match (res) {
            ok(_) => { assert(false, "step 1 cancel must error"); },
            err(e) => { assert(is_cancelled(e), "step 1 ErrorKind.cancelled"); },
        }
        assert(c.get().commits.load_explicit(.acquire) == 0, "step 1 commits == 0");
        assert(c.get().rollbacks.load_explicit(.acquire) == 2, "step 1 rollbacks == 2");
        assert(c.get().drops.load_explicit(.acquire) == 2, "step 1 drops == 2");
    }

    // Trace 3: Partial move (`first` committed, then cancel before/at suspension 2) -> 1 commit, 1 rollback.
    {
        let c = new_counters();
        let cs = CancelScope.new();
        let sc = cs.scope();
        let res = task::block_on_ctx(&sc, staged_linear_work(c.clone(), 2, cs.canceller()));
        match (res) {
            ok(_) => { assert(false, "step 2 cancel must error"); },
            err(e) => { assert(is_cancelled(e), "step 2 ErrorKind.cancelled"); },
        }
        assert(c.get().commits.load_explicit(.acquire) == 1, "step 2 commits == 1");
        assert(c.get().rollbacks.load_explicit(.acquire) == 1, "step 2 rollbacks == 1");
        assert(c.get().drops.load_explicit(.acquire) == 2, "step 2 drops == 2");
    }

    // Trace 4: Try-exit cancel at suspension 3 -> same exact counts (1 commit, 1 rollback).
    {
        let c = new_counters();
        let cs = CancelScope.new();
        let sc = cs.scope();
        let res = task::block_on_ctx(&sc, staged_linear_work(c.clone(), 3, cs.canceller()));
        match (res) {
            ok(_) => { assert(false, "step 3 cancel fails"); },
            err(_) => {},
        }
        assert(c.get().commits.load_explicit(.acquire) == 1, "step 3 commits == 1");
        assert(c.get().rollbacks.load_explicit(.acquire) == 1, "step 3 rollbacks == 1");
        assert(c.get().drops.load_explicit(.acquire) == 2, "step 3 drops == 2");
    }

    // Trace 5: Normal completion -> 2 commits, 0 rollbacks; plus mid-suspension cancel_scope abort.
    {
        let c = new_counters();
        let cs = CancelScope.new();
        let sc = cs.scope();
        let res = task::block_on_ctx(&sc, staged_linear_work(c.clone(), 0, cs.canceller()));
        match (res) {
            ok(v) => { assert(v == 7, "normal exit returned 7"); },
            err(_) => { assert(false, "normal exit should succeed"); },
        }
        assert(c.get().commits.load_explicit(.acquire) == 2, "normal exit commits == 2");
        assert(c.get().rollbacks.load_explicit(.acquire) == 0, "normal exit rollbacks == 0");
        assert(c.get().drops.load_explicit(.acquire) == 2, "normal exit drops == 2");

        // Mid-suspension abort via cancel_scope firing while parked between suspension 1 and 2.
        let c_mid = new_counters();
        let parked = AtomicShared.new(Atomic<bool>.new(false));
        let parked_w = parked.clone();
        let (scoped, cancel) = task::cancel_scope(
            consume_after_mid_cancel(make_lease(9, c_mid.clone()), parked.clone())
        );
        let worker = thread::start(fn [move cancel, move parked_w](): i32 {
            while (!parked_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration.from_millis(1));
            }
            thread::sleep(Duration.from_millis(10));
            cancel.cancel();
            return 0;
        });
        let mid_res = task::block_on(move scoped);
        discard (move worker).join();
        match (mid_res) {
            ok(_) => { assert(false, "mid-flight cancel_scope must fail"); },
            err(e) => { assert(is_cancelled(e), "mid-flight ErrorKind.cancelled"); },
        }
        assert(c_mid.get().commits.load_explicit(.acquire) == 0, "mid-flight param not committed");
        assert(c_mid.get().rollbacks.load_explicit(.acquire) == 1, "mid-flight param rolled back once");
        assert(c_mid.get().drops.load_explicit(.acquire) == 1, "mid-flight param dropped once");
    }

    // Trace 6: LocalExecutor + OsReactor.run_local with Task.with_scope & std::context::Context bridge.
    {
        let cs = CancelScope.new();
        let trig = cs.canceller();
        var ex = LocalExecutor.new(4);
        var t = Task.with_scope(sleep_forever_code(), cs.scope());
        unsafe {
            assert(ex.spawn_slot(&mut t), "spawn_slot succeeded");
        }
        var reactor = match (OsReactor.new()) {
            ok(r) => move r,
            err(_) => { assert(false, "OsReactor.new failed"); return; },
        };
        let worker = thread::start(fn [move trig](): i32 {
            thread::sleep(Duration.from_millis(20));
            trig.cancel();
            return 0;
        });
        match (reactor.run_local(&mut ex)) {
            ok() => {},
            err(_) => { assert(false, "run_local completed"); },
        }
        discard (move worker).join();
        if let out = t.take() {
            assert(out == 1, "LocalExecutor ErrorKind.cancelled");
        } else {
            assert(false, "task output missing");
        }

        // Bridge std::context::CancelSource through std::task::scope::block_on_context + drop-before-cancel cycle check.
        let src = context::CancelSource.new();
        {
            var k: u32 = 0;
            while (k < 64) {
                let ephemeral = task_scope::from_context(&src.context());
                assert(!ephemeral.is_cancelled(), "bridged ephemeral starts live");
                k += 1;
            }
        }
        let ctx_c = src.canceller();
        let ctx_worker = thread::start(fn [move ctx_c](): i32 {
            thread::sleep(Duration.from_millis(20));
            ctx_c.cancel();
            return 0;
        });
        let bridged_res = task_scope::block_on_context(&src.context(), sleep_forever_io());
        discard (move ctx_worker).join();
        match (bridged_res) {
            ok(_) => { assert(false, "bridged context should cancel"); },
            err(e) => { assert(is_cancelled(e), "bridged ErrorKind.cancelled"); },
        }
    }
}
"""
        )

    def test_std_task_scope_cross_target_checks(self):
        stdlib_dir = Path(__file__).resolve().parents[1] / "stdlib" / "std"
        modules = [
            stdlib_dir / "task.agni",
            stdlib_dir / "task" / "scope.agni",
            stdlib_dir / "task" / "timer.agni",
            stdlib_dir / "task" / "local.agni",
            stdlib_dir / "task" / "reactor.agni",
        ]
        for target in ("windows-x64", "linux-x64"):
            env = dict(self.env, AGNI_STD_CACHE=str(self.root / f"std-cache-{target}"))
            for mod in modules:
                with self.subTest(target=target, module=mod.name):
                    res = subprocess.run(
                        [
                            str(COMPILER),
                            "check",
                            "-j",
                            "1",
                            "--target",
                            target,
                            str(mod),
                            "--cache-root",
                            str(self.root / f"cache-{target}"),
                        ],
                        cwd=self.root,
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertEqual(res.returncode, 0, (target, mod, res.stdout, res.stderr))


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main(verbosity=2)

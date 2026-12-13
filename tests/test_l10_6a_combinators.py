"""L10.6a / L-DX.9 tests: safe std::task join, join3, select, Either, fairness, drop/cancel, and LD-036 restrictions."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class L106aCombinatorTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_6a-")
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

    def build_and_run(self, source, expected_exit=0):
        src = self.root / "main.cx"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
        return run

    def check_fail(self, source, expected_code):
        src = self.root / "fail.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("check", "-j", "1", str(src), "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
        combined = res.stdout + res.stderr
        self.assertIn(expected_code, combined, combined)
        return combined

    def test_join_and_join3_completion_orders_drops_and_no_repoll(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::memory;
import std::string::String;
import std::sync::AtomicShared;
import std::task;
import std::task::Context;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct Trace {
    polls: Atomic<u32>;
    drops: Atomic<u32>;
    rem: Atomic<u32>;
    value: u32;
}

fn new_trace(rem: u32, value: u32): AtomicShared<Trace> {
    return AtomicShared<Trace>.new(Trace {
        polls: Atomic<u32>.new(0),
        drops: Atomic<u32>.new(0),
        rem: Atomic<u32>.new(rem),
        value: value,
    });
}

struct CountdownOp impl Operation {
    tr: AtomicShared<Trace>;
    completed: bool;
}
type CountdownOp.Output = u32;

fn CountdownOp.poll(self: &mut Self, cx: &mut Context): Poll<u32> {
    assert(!self.completed, "completed child polled again");
    let t = self.tr.get();
    discard t.polls.fetch_add_wrapping_explicit(1, .acq_rel);
    let left = t.rem.load_explicit(.acquire);
    if (left == 0) {
        self.completed = true;
        return Poll<u32>.ready { value: t.value };
    }
    t.rem.store_explicit(left - 1, .release);
    cx.waker().wake();
    return Poll<u32>.pending;
}

drop fn CountdownOp(self: &mut CountdownOp) {
    discard self.tr.get().drops.fetch_add_wrapping_explicit(1, .acq_rel);
}

struct StringOp impl Operation {
    drops: AtomicShared<Atomic<u32>>;
    polls: AtomicShared<Atomic<u32>>;
    rem: u32;
    text: String;
}
type StringOp.Output = String;

fn StringOp.poll(self: &mut Self, cx: &mut Context): Poll<String> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if (self.rem == 0) {
        return Poll<String>.ready { value: memory::replace(&mut self.text, String.from("")) };
    }
    self.rem = self.rem - 1;
    cx.waker().wake();
    return Poll<String>.pending;
}

drop fn StringOp(self: &mut StringOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

fn main(): void {
    // 1. Left finishes first (0 pending vs 3 pending): left dropped promptly, never repolled.
    let ta1 = new_trace(0, 11);
    let tb1 = new_trace(3, 22);
    let r1 = task::block_on(task::join(
        CountdownOp { tr: ta1.clone(), completed: false },
        CountdownOp { tr: tb1.clone(), completed: false },
    ));
    assert(r1.0 == 11 && r1.1 == 22, "join left-first values");
    assert(ta1.get().polls.load_explicit(.acquire) == 1, "left never repolled");
    assert(tb1.get().polls.load_explicit(.acquire) == 4, "right polled exact count");
    assert(ta1.get().drops.load_explicit(.acquire) == 1, "left dropped once");
    assert(tb1.get().drops.load_explicit(.acquire) == 1, "right dropped once");

    // 2. Right finishes first (3 pending vs 0 pending).
    let ta2 = new_trace(3, 33);
    let tb2 = new_trace(0, 44);
    let r2 = task::block_on(task::join(
        CountdownOp { tr: ta2.clone(), completed: false },
        CountdownOp { tr: tb2.clone(), completed: false },
    ));
    assert(r2.0 == 33 && r2.1 == 44, "join right-first values");
    assert(ta2.get().polls.load_explicit(.acquire) == 4, "left polled exact count");
    assert(tb2.get().polls.load_explicit(.acquire) == 1, "right never repolled");
    assert(ta2.get().drops.load_explicit(.acquire) == 1, "left dropped once");
    assert(tb2.get().drops.load_explicit(.acquire) == 1, "right dropped once");

    // 3. Non-Copy String outputs moved cleanly, exact single drops.
    let sd1 = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let sp1 = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let sd2 = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let sp2 = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let sr = task::block_on(task::join(
        StringOp { drops: sd1.clone(), polls: sp1.clone(), rem: 2, text: String.from("alpha") },
        StringOp { drops: sd2.clone(), polls: sp2.clone(), rem: 0, text: String.from("beta") },
    ));
    assert(sr.0 == "alpha" && sr.1 == "beta", "join String values");
    assert(sp1.get().load_explicit(.acquire) == 3, "string op 1 polls");
    assert(sp2.get().load_explicit(.acquire) == 1, "string op 2 never repolled");
    assert(sd1.get().load_explicit(.acquire) == 1, "string op 1 dropped once");
    assert(sd2.get().load_explicit(.acquire) == 1, "string op 2 dropped once");

    // 4. join3 across mixed completion order (2, 0, 4).
    let j1 = new_trace(2, 100);
    let j2 = new_trace(0, 200);
    let j3 = new_trace(4, 300);
    let r3 = task::block_on(task::join3(
        CountdownOp { tr: j1.clone(), completed: false },
        CountdownOp { tr: j2.clone(), completed: false },
        CountdownOp { tr: j3.clone(), completed: false },
    ));
    assert(r3.0 == 100 && r3.1 == 200 && r3.2 == 300, "join3 tuple");
    assert(j1.get().polls.load_explicit(.acquire) == 3, "j1 exact polls");
    assert(j2.get().polls.load_explicit(.acquire) == 1, "j2 never repolled");
    assert(j3.get().polls.load_explicit(.acquire) == 5, "j3 exact polls");
    assert(j1.get().drops.load_explicit(.acquire) == 1, "j1 drop once");
    assert(j2.get().drops.load_explicit(.acquire) == 1, "j2 drop once");
    assert(j3.get().drops.load_explicit(.acquire) == 1, "j3 drop once");

    // 5. Verify completed branch drops BEFORE slower sibling finishes.
    let fast = new_trace(0, 1);
    let slow = new_trace(2, 2);
    var joined = task::join(
        CountdownOp { tr: fast.clone(), completed: false },
        CountdownOp { tr: slow.clone(), completed: false },
    );
    let w = Waker.noop();
    {
        var cx = Context.from_waker(&w);
        match (joined.poll(&mut cx)) {
            .ready { value: _ } => { assert(false, "should still pend"); }
            .pending => {}
        }
    }
    assert(fast.get().drops.load_explicit(.acquire) == 1, "completed fast branch dropped immediately");
    assert(slow.get().drops.load_explicit(.acquire) == 0, "slow branch still alive");

    // Cancel remaining slow branch by dropping `joined` mid-flight.
    discard move joined;
    assert(fast.get().drops.load_explicit(.acquire) == 1, "fast not double-dropped on cancel");
    assert(slow.get().drops.load_explicit(.acquire) == 1, "slow dropped once on cancel");
}
"""
        )

    def test_select_either_loser_drop_and_midflight_cancel(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::task;
import std::task::Context;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct BranchState {
    polls: Atomic<u32>;
    drops: Atomic<u32>;
    rem: Atomic<u32>;
    val: u32;
}

fn new_branch_state(rem: u32, val: u32): AtomicShared<BranchState> {
    return AtomicShared<BranchState>.new(BranchState {
        polls: Atomic<u32>.new(0),
        drops: Atomic<u32>.new(0),
        rem: Atomic<u32>.new(rem),
        val: val,
    });
}

struct TimedBranch impl Operation {
    st: AtomicShared<BranchState>;
}
type TimedBranch.Output = u32;

fn TimedBranch.poll(self: &mut Self, cx: &mut Context): Poll<u32> {
    let s = self.st.get();
    discard s.polls.fetch_add_wrapping_explicit(1, .acq_rel);
    let left = s.rem.load_explicit(.acquire);
    if (left == 0) {
        return Poll<u32>.ready { value: s.val };
    }
    s.rem.store_explicit(left - 1, .release);
    cx.waker().wake();
    return Poll<u32>.pending;
}

drop fn TimedBranch(self: &mut TimedBranch) {
    discard self.st.get().drops.fetch_add_wrapping_explicit(1, .acq_rel);
}

fn main(): void {
    // 1. Left wins synchronously on poll 0; right is never polled and dropped immediately.
    let la = new_branch_state(0, 77);
    let rb = new_branch_state(5, 88);
    let out1 = task::block_on(task::select(
        TimedBranch { st: la.clone() },
        TimedBranch { st: rb.clone() },
    ));
    assert(out1.is_left() && !out1.is_right(), "left won");
    match (out1) {
        .left { value } => { assert(value == 77, "left value"); }
        .right { value: _ } => { assert(false, "expected left"); }
    }
    assert(la.get().polls.load_explicit(.acquire) == 1, "winner polled once");
    assert(rb.get().polls.load_explicit(.acquire) == 0, "loser not polled after left ready");
    assert(la.get().drops.load_explicit(.acquire) == 1, "winner dropped once");
    assert(rb.get().drops.load_explicit(.acquire) == 1, "loser cancelled/dropped once");

    // 2. Right wins after left pends.
    let la2 = new_branch_state(4, 10);
    let rb2 = new_branch_state(1, 20);
    let out2 = task::block_on(task::select(
        TimedBranch { st: la2.clone() },
        TimedBranch { st: rb2.clone() },
    ));
    assert(out2.is_right() && !out2.is_left(), "right won");
    match (out2) {
        .left { value: _ } => { assert(false, "expected right"); }
        .right { value } => { assert(value == 20, "right value"); }
    }
    assert(la2.get().drops.load_explicit(.acquire) == 1, "loser left dropped once");
    assert(rb2.get().drops.load_explicit(.acquire) == 1, "winner right dropped once");

    // 3. Direct poll: verify loser drops BEFORE poll returns, not later at caller exit.
    let la3 = new_branch_state(1, 5);
    let rb3 = new_branch_state(1, 6);
    var sel = task::select(
        TimedBranch { st: la3.clone() },
        TimedBranch { st: rb3.clone() },
    );
    let w = Waker.noop();
    {
        var cx1 = Context.from_waker(&w);
        match (sel.poll(&mut cx1)) {
            .ready { value: _ } => { assert(false, "expected pending on poll 0"); }
            .pending => {}
        }
    }
    assert(la3.get().drops.load_explicit(.acquire) == 0 && rb3.get().drops.load_explicit(.acquire) == 0, "both live");
    // Poll 1 rotates start to branch B -> B returns ready immediately, both A and B dropped inside poll!
    {
        var cx2 = Context.from_waker(&w);
        match (sel.poll(&mut cx2)) {
            .ready { value } => {
                match (value) {
                    .right { value: rv } => { assert(rv == 6, "rotated right won"); }
                    .left { value: _ } => { assert(false, "expected rotated right to win poll 1"); }
                }
            }
            .pending => { assert(false, "expected ready on poll 1"); }
        }
    }
    assert(la3.get().drops.load_explicit(.acquire) == 1, "loser dropped inside poll");
    assert(rb3.get().drops.load_explicit(.acquire) == 1, "winner dropped inside poll");
    discard move sel;
    assert(la3.get().drops.load_explicit(.acquire) == 1, "no double drop after ready");
    assert(rb3.get().drops.load_explicit(.acquire) == 1, "no double drop after ready");

    // 4. Mid-flight drop cancels both live branches once.
    let la4 = new_branch_state(5, 1);
    let rb4 = new_branch_state(5, 2);
    var sel_mid = task::select(
        TimedBranch { st: la4.clone() },
        TimedBranch { st: rb4.clone() },
    );
    {
        var cx3 = Context.from_waker(&w);
        match (sel_mid.poll(&mut cx3)) {
            .ready { value: _ } => { assert(false, "expected pending"); }
            .pending => {}
        }
    }
    discard move sel_mid;
    assert(la4.get().drops.load_explicit(.acquire) == 1, "mid-flight left drop");
    assert(rb4.get().drops.load_explicit(.acquire) == 1, "mid-flight right drop");
}
"""
        )

    def test_constantly_ready_peer_fairness_and_rotation(self):
        self.build_and_run(
            """module main;
import std::collection::ArrayList;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::task;
import std::task::Context;
import std::task::Operation;
import std::task::Poll;

struct LogOp impl Operation {
    id: u32;
    ready_after: u32;
    polls: u32;
    always_wake: bool;
    log: AtomicShared<Mutex<ArrayList<u32>>>;
}
type LogOp.Output = u32;

fn LogOp.poll(self: &mut Self, cx: &mut Context): Poll<u32> {
    {
        var g = self.log.get().lock();
        g.get_mut().push(self.id);
    }
    self.polls = self.polls + 1;
    if (self.polls >= self.ready_after) {
        return Poll<u32>.ready { value: self.id };
    }
    if (self.always_wake) {
        cx.waker().wake();
    }
    return Poll<u32>.pending;
}

fn main(): void {
    // Join3 rotating fairness across 3 polls when peers wake every tick.
    let log3 = AtomicShared<Mutex<ArrayList<u32>>>.new(Mutex<ArrayList<u32>>.new(ArrayList<u32>.new()));
    let res3 = task::block_on(task::join3(
        LogOp { id: 0, ready_after: 3, polls: 0, always_wake: true, log: log3.clone() },
        LogOp { id: 1, ready_after: 3, polls: 0, always_wake: true, log: log3.clone() },
        LogOp { id: 2, ready_after: 3, polls: 0, always_wake: false, log: log3.clone() },
    ));
    assert(res3.0 == 0 && res3.1 == 1 && res3.2 == 2, "join3 outputs");
    {
        let g = log3.get().lock();
        let entries = g.get();
        assert(entries.len() == 9, "3 polls x 3 branches = 9 log entries");
        // Poll 0: 0, 1, 2; Poll 1: 1, 2, 0; Poll 2: 2, 0, 1.
        assert(entries[0] == 0 && entries[1] == 1 && entries[2] == 2, "poll 0 order");
        assert(entries[3] == 1 && entries[4] == 2 && entries[5] == 0, "poll 1 order");
        assert(entries[6] == 2 && entries[7] == 0 && entries[8] == 1, "poll 2 order");
    }

    // Select alternating fairness: constantly waking left peer cannot starve right peer on poll 1.
    let logs = AtomicShared<Mutex<ArrayList<u32>>>.new(Mutex<ArrayList<u32>>.new(ArrayList<u32>.new()));
    let sel_res = task::block_on(task::select(
        LogOp { id: 10, ready_after: 2, polls: 0, always_wake: true, log: logs.clone() },
        LogOp { id: 20, ready_after: 2, polls: 0, always_wake: true, log: logs.clone() },
    ));
    match (sel_res) {
        .right { value } => { assert(value == 20, "right got first shot on poll 1"); }
        .left { value: _ } => { assert(false, "left starved right on poll 1"); }
    }
    {
        let g = logs.get().lock();
        let se = g.get();
        // Poll 0: [10, 20], Poll 1: [20] -> wins before 10 runs again.
        assert(se.len() == 3, "exact select poll count");
        assert(se[0] == 10 && se[1] == 20 && se[2] == 20, "alternating select order");
    }
}
"""
        )

    def test_local_non_transfer_and_param_borrowing(self):
        self.build_and_run(
            """module main;
import std::shared::Shared;
import std::task;

async fn read_param(p: &u32, add: u32): u32 {
    return *p + add;
}

@task::local
async fn local_shared(s: Shared<u32>, mul: u32): u32 {
    return *s.get() * mul;
}

@task::local
async fn parent_work(p: &u32, s: Shared<u32>): u32 {
    let j2 = await task::join(read_param(p, 3), local_shared(s.clone(), 2));
    let j3 = await task::join3(read_param(p, 1), read_param(p, 2), local_shared(s.clone(), 3));
    let sel = await task::select(read_param(p, 10), local_shared(move s, 4));
    var sel_val: u32 = 0;
    match (sel) {
        .left { value } => { sel_val = value; }
        .right { value } => { sel_val = value; }
    }
    return j2.0 + j2.1 + j3.0 + j3.1 + j3.2 + sel_val;
}

fn main(): void {
    let base: u32 = 10;
    let s = Shared<u32>.new(5);
    // j2 = (13, 10), j3 = (11, 12, 15), sel = left(20) -> 13+10+11+12+15+20 = 81.
    let total = task::block_on(parent_work(&base, move s));
    assert(total == 81, "local + param-borrowing combinators");
}
"""
        )

    def test_repoll_after_completion_panics(self):
        for kind, expr in [
            ("Join", "task::join(Ready { v: 1 }, Ready { v: 2 })"),
            ("Join3", "task::join3(Ready { v: 1 }, Ready { v: 2 }, Ready { v: 3 })"),
            ("Select", "task::select(Ready { v: 1 }, Ready { v: 2 })"),
        ]:
            with self.subTest(combinator=kind):
                src = self.root / f"repoll_{kind}.cx"
                exe = self.root / (f"repoll_{kind}.exe" if os.name == "nt" else f"repoll_{kind}")
                src.write_text(
                    f"""module main;
import std::task;
import std::task::Context;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct Ready impl Operation {{
    v: u32;
}}
type Ready.Output = u32;
fn Ready.poll(self: &mut Self, cx: &mut Context): Poll<u32> {{
    return Poll<u32>.ready {{ value: self.v }};
}}

fn main(): void {{
    var op = {expr};
    let w = Waker.noop();
    {{
        var cx1 = Context.from_waker(&w);
        match (op.poll(&mut cx1)) {{
            .ready {{ value: _ }} => {{}}
            .pending => {{ assert(false, "expected ready"); }}
        }}
    }}
    {{
        var cx2 = Context.from_waker(&w);
        discard op.poll(&mut cx2);
    }}
}}
""",
                    encoding="utf-8",
                )
                res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
                self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
                proc = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertNotEqual(proc.returncode, 0, f"{kind} repoll should abort")
                self.assertIn("polled after completion", proc.stdout + proc.stderr)

    def test_compile_fail_ld036_repeated_borrowed_select_and_mut_alias(self):
        # LD-036: repeated borrowed select(&mut a, &mut b) must be rejected (E0414).
        self.check_fail(
            """module main;
import std::task;
import std::task::Context;
import std::task::Operation;
import std::task::Poll;

struct Ready impl Operation {
    v: u32;
}
type Ready.Output = u32;
fn Ready.poll(self: &mut Self, cx: &mut Context): Poll<u32> {
    return Poll<u32>.ready { value: self.v };
}

fn main(): void {
    var a = Ready { v: 1 };
    var b = Ready { v: 2 };
    discard task::block_on(task::select(&mut a, &mut b));
}
""",
            "E0414",
        )

        # Sibling &mut aliasing across join(op(&mut x), op(&mut x)) must fail with E0202.
        self.check_fail(
            """module main;
import std::task;

async fn bump(p: &mut u32): u32 {
    *p = *p + 1;
    return *p;
}

async fn bad(x: &mut u32): u32 {
    let r = await task::join(bump(x), bump(x));
    return r.0 + r.1;
}

fn main(): void {
    var v: u32 = 0;
    discard task::block_on(bad(&mut v));
}
""",
            "E0202",
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()

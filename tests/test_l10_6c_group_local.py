"""L10.6c tests: structured Group<ref O>, ErasedOp/in_buffer/boxed, LocalExecutor O(ready) FIFO queue."""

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


class L106cGroupLocalTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_6c-")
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

    def check_fails_with(self, source: str, code: str, snippet_name: str):
        src = self.root / f"{snippet_name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            "-j",
            "1",
            "--no-daemon",
            str(src),
            "--cache-root",
            str(self.root / f"cache-{snippet_name}"),
        )
        self.assertNotEqual(res.returncode, 0, (snippet_name, res.stdout, res.stderr))
        combined = res.stdout + "\n" + res.stderr
        self.assertIn(code, combined, (snippet_name, combined))

    def test_group_spawn_move_backpressure_close_and_degraded_inline(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::erased;
import std::task::erased::BoxedOp;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::task::scope::Group;
import std::task::scope::Unobserved;
import std::task::timer;
import std::time::Duration;

struct ImmediateValueOp impl Operation {
    id: i32;
    drops: AtomicShared<Atomic<u32>>;
}
type ImmediateValueOp.Output = i32;

fn ImmediateValueOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.id };
}

drop fn ImmediateValueOp(self: &mut ImmediateValueOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

async fn delayed_child(id: i32, ms: u64, done_count: AtomicShared<Atomic<u32>>): i32 {
    if (ms > 0) {
        discard await timer::sleep(Duration.from_millis(ms));
    }
    discard done_count.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return id;
}

@task::local
async fn run_executor_group_suite(): i32 {
    // 1. Bounded capacity, try_spawn backpressure, outer move while slots active, out-of-order completion.
    var done_count = AtomicShared.new(Atomic<u32>.new(0));
    var g = Group<BoxedOp<i32>>.new(2);
    assert(g.capacity() == 2, "group capacity 2");
    assert(g.active() == 0, "group active starts 0");
    assert(g.len() == 0, "group len starts 0");

    match g.try_spawn(erased::boxed(delayed_child(10, 35, done_count.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "slot 0"); },
    }
    match g.try_spawn(erased::boxed(delayed_child(20, 5, done_count.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "slot 1"); },
    }
    assert(g.len() == 2, "group len full 2");

    // Full: try_spawn fails with the unaccepted op cleanly without starting or losing it.
    match g.try_spawn(erased::boxed(delayed_child(30, 1, done_count.clone()))) {
        ok() => { assert(false, "overflow try_spawn returns err(op)"); },
        err(overflow) => { discard move overflow; },
    }

    // Move Group across bindings while child tasks remain pinned in executor slot table.
    var g2 = move g;
    // Drain one slot via next(), then reuse the freed slot for the 3rd child.
    var sum: i32 = 0;
    var count: usize = 0;
    if let v0 = await g2.next() {
        sum += v0;
        count += 1;
    } else {
        assert(false, "expected first completion from g2");
    }
    match g2.try_spawn(erased::boxed(delayed_child(30, 1, done_count.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "reuse freed slot"); },
    }
    while (true) {
        if let v = await g2.next() {
            sum += v;
            count += 1;
        } else {
            break;
        }
    }
    assert(count == 3 && sum == 60, "all 3 children completed via next");
    assert(done_count.get().load_explicit(.acquire) == 3, "done_count == 3");

    let stats: Unobserved<i32> = task::block_on((move g2).close());
    assert(stats.count == 0 && stats.cancelled == 0, "close after draining reports zero unobserved");

    // 2. wait() drains all children and reports count, close() drains leftover unobserved outputs cleanly.
    var g3 = Group<BoxedOp<i32>>.new(3);
    match g3.try_spawn(erased::boxed(delayed_child(1, 5, done_count.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "g3 spawn 1"); },
    }
    match g3.try_spawn(erased::boxed(delayed_child(2, 10, done_count.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "g3 spawn 2"); },
    }
    let drained = await g3.wait();
    assert(drained == 2, "wait drained 2 completed outputs");
    let s3 = task::block_on((move g3).close());
    assert(s3.count == 0 && s3.cancelled == 0, "close after wait is empty");
    return 1;
}

async fn slow_cancel_child(cancelled_seen: AtomicShared<Atomic<bool>>): i32 {
    while (true) {
        if (!await task::yield_now()) {
            cancelled_seen.get().store_explicit(true, .release);
            return -1;
        }
    }
}

async fn drop_early_abort_helper(cancelled_seen: AtomicShared<Atomic<bool>>): i32 fails i32 {
    var g = Group<BoxedOp<i32>>.new(2);
    match g.try_spawn(erased::boxed(slow_cancel_child(move cancelled_seen))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "abort child spawned"); },
    }
    // Leaving via `return err(...)` drops linear `Group` implicitly on error path,
    // detaching `SpawnToken`s before tearing down slots.
    return err(42);
}

@task::local
async fn check_error_drop_and_ops(cancelled_seen: AtomicShared<Atomic<bool>>): i32 {
    match (await drop_early_abort_helper(move cancelled_seen)) {
        ok(_) => { assert(false, "expected err(42)"); },
        err(code) => { assert(code == 42, "got err(42)"); },
    }

    // Drop counter check for unstarted op returned from overflow try_spawn.
    let drops = AtomicShared.new(Atomic<u32>.new(0));
    var g_small = Group<ImmediateValueOp>.new(1);
    match g_small.try_spawn(ImmediateValueOp { id: 1, drops: drops.clone() }) {
        ok() => {},
        err(u) => { discard move u; assert(false, "fill 1"); },
    }
    match g_small.try_spawn(ImmediateValueOp { id: 2, drops: drops.clone() }) {
        ok() => { assert(false, "rejected 2nd"); },
        err(rej) => { discard move rej; },
    }
    assert(drops.get().load_explicit(.acquire) == 1, "rejected op dropped once");
    if let v = await g_small.next() {
        assert(v == 1, "slot 0 value == 1");
    } else {
        assert(false, "expected value 1");
    }
    discard task::block_on((move g_small).close());
    assert(drops.get().load_explicit(.acquire) == 2, "both ops dropped once");
    return 1;
}

fn main(): void {
    // Run under LocalExecutor + OsReactor (with LocalSpawner)
    var exec = LocalExecutor.new(32);
    let r_res = OsReactor.new();
    var reactor = match move r_res {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new failed"); return; },
    };
    var t1 = Task.new(run_executor_group_suite());
    let seen = AtomicShared.new(Atomic<bool>.new(false));
    var t2 = Task.new(check_error_drop_and_ops(move seen));
    unsafe {
        assert(exec.spawn_slot(&mut t1), "spawn t1");
        assert(exec.spawn_slot(&mut t2), "spawn t2");
    }
    match (reactor.run_local(&mut exec)) {
        ok() => {},
        err(_) => { assert(false, "run_local failed"); },
    }
    if let v1 = t1.take() { assert(v1 == 1, "t1 finished"); } else { assert(false, "t1 missing output"); }
    if let v2 = t2.take() { assert(v2 == 1, "t2 finished"); } else { assert(false, "t2 missing output"); }

    // Backpressure `spawn()` under `block_on`: cap=1 full with non-void child runs child 0 to completion,
    // refuses silent output eviction (`false`), then admits child 1 cleanly once `next()` frees slot 0.
    var done_bp = AtomicShared.new(Atomic<u32>.new(0));
    var g_bp = Group<BoxedOp<i32>>.new(1);
    match g_bp.try_spawn(erased::boxed(delayed_child(11, 5, done_bp.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "bp slot 0"); },
    }
    assert(!task::block_on(g_bp.spawn(erased::boxed(delayed_child(22, 5, done_bp.clone())))), "bp refuses silent drop once child 0 completed");
    assert(done_bp.get().load_explicit(.acquire) == 1, "child 0 completed during spawn wait");
    var bp_sum: i32 = 0;
    if let v1 = task::block_on(g_bp.next()) { bp_sum += v1; }
    assert(task::block_on(g_bp.spawn(erased::boxed(delayed_child(22, 5, done_bp.clone())))), "bp spawn succeeds once slot freed");
    if let v2 = task::block_on(g_bp.next()) { bp_sum += v2; }
    assert(bp_sum == 33, "bp outputs completed");
    discard task::block_on((move g_bp).close());
    assert(done_bp.get().load_explicit(.acquire) == 2, "bp done_count == 2");

    // 3. Unobserved outputs & active cancels counted cleanly by close()
    var done_unobs = AtomicShared.new(Atomic<u32>.new(0));
    var g4 = Group<BoxedOp<i32>>.new(2);
    match g4.try_spawn(erased::boxed(delayed_child(7, 1, done_unobs.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "g4 slot 0"); },
    }
    match g4.try_spawn(erased::boxed(delayed_child(8, 1, done_unobs.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "g4 slot 1"); },
    }
    let s4 = task::block_on((move g4).close());
    assert(s4.count == 2 && s4.cancelled == 2, "g4 close cancels both running slots and counts 2 unretrieved outputs");

    // 4. Closed-group detached GroupNext/GroupWait non-hang check
    var g_det = Group<BoxedOp<i32>>.new(2);
    var det_next = g_det.next();
    var det_wait = g_det.wait();
    discard task::block_on((move g_det).close());
    assert(task::block_on(move det_next) == null, "detached next on closed group returns null without hanging");
    assert(task::block_on(move det_wait) == 0, "detached wait on closed group returns 0 without hanging");

    // Degraded mode: `task::block_on` with NO Cx.spawner runs Group children cooperatively inline.
    var done_inline = AtomicShared.new(Atomic<u32>.new(0));
    var g_inline = Group<BoxedOp<i32>>.new(2);
    match g_inline.try_spawn(erased::boxed(delayed_child(100, 0, done_inline.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "inline 0"); },
    }
    match g_inline.try_spawn(erased::boxed(delayed_child(200, 0, done_inline.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "inline 1"); },
    }
    let got_a = task::block_on(g_inline.next());
    let got_b = task::block_on(g_inline.next());
    if let va = got_a {
        if let vb = got_b {
            assert((va == 100 && vb == 200) || (va == 200 && vb == 100), "inline next outputs");
        } else {
            assert(false, "missing inline output b");
        }
    } else {
        assert(false, "missing inline output a");
    }
    assert(task::block_on(g_inline.next()) == null, "inline exhausted");
    discard task::block_on((move g_inline).close());
    assert(done_inline.get().load_explicit(.acquire) == 2, "inline done_count == 2");
}
"""
        )

    def test_group_outer_cancel_nested_erased_and_join_results(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::collection::array_list::ArrayList;
import std::io::error::ErrorKind;
import std::io::error::IoError;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::erased;
import std::task::erased::ErasedOp;
import std::task::group;
import std::task::group::Group;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::task::timer;
import std::time::Duration;

async fn fail_fast_child(finished: AtomicShared<Atomic<u32>>): i32 fails IoError {
    discard await timer::sleep(Duration.from_millis(5));
    discard finished.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return err(IoError { kind: ErrorKind.permission_denied, code: 13 });
}

async fn cancellable_sibling(finished: AtomicShared<Atomic<u32>>): i32 fails IoError {
    var i: u32 = 0;
    while (i < 50) {
        if (!await task::yield_now()) {
            discard finished.get().fetch_add_wrapping_explicit(1, .acq_rel);
            return err(IoError { kind: ErrorKind.cancelled, code: 0 });
        }
        discard await timer::sleep(Duration.from_millis(5));
        i += 1;
    }
    discard finished.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return ok(99);
}

async fn simple_add(a: i32, b: i32): i32 {
    discard await task::yield_now();
    return a + b;
}

async fn wait_cancel_return(): i32 {
    while (true) {
        let keep = await task::yield_now();
        if (!keep) {
            break;
        }
    }
    return -7;
}

@task::local
async fn nested_inner_group_op(outer_factor: i32, inner_cancelled_ok: AtomicShared<Atomic<bool>>): i32 {
    var inner_g = Group<ErasedOp<i32>>.new(3);
    match inner_g.try_spawn(erased::boxed(simple_add(outer_factor, 1))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "inner spawn 1"); },
    }
    match inner_g.try_spawn(erased::boxed(simple_add(outer_factor, 2))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "inner spawn 2"); },
    }
    var total: i32 = 0;
    var cnt: usize = 0;
    while (true) {
        if let v = await inner_g.next() {
            total += v;
            cnt += 1;
        } else {
            break;
        }
    }
    assert(cnt == 2, "inner children length 2");
    discard task::block_on((move inner_g).close());

    // Inner explicit cancel must not cancel outer scope
    var iso_g = Group<ErasedOp<i32>>.new(1);
    match iso_g.try_spawn(erased::boxed(wait_cancel_return())) {
        ok() => {},
        err(u) => { discard move u; assert(false, "iso spawn"); },
    }
    iso_g.cancel();
    discard await iso_g.wait();
    discard task::block_on((move iso_g).close());
    assert(await task::yield_now(), "inner group cancel keeps outer scope alive");
    inner_cancelled_ok.get().store_explicit(true, .release);
    return total;
}

static ZST_DROPS: Atomic<u32> = Atomic.new(0);

struct ZstDropOp impl Operation {
}
type ZstDropOp.Output = i32;

fn ZstDropOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: 77 };
}

drop fn ZstDropOp(self: &mut ZstDropOp) {
    discard ZST_DROPS.fetch_add_wrapping_explicit(1, .acq_rel);
}

struct DroppedCustomOp impl Operation {
    drops: AtomicShared<Atomic<u32>>;
}
type DroppedCustomOp.Output = i32;

fn DroppedCustomOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.pending;
}

drop fn DroppedCustomOp(self: &mut DroppedCustomOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

async fn count_cancel_exit(counter: AtomicShared<Atomic<u32>>): i32 {
    while (true) {
        if (!await task::yield_now()) {
            discard counter.get().fetch_add_wrapping_explicit(1, .acq_rel);
            return -99;
        }
    }
}

@task::local
async fn run_timeout_group_op(children_cancelled: AtomicShared<Atomic<u32>>): i32 {
    var g = Group<ErasedOp<i32>>.new(2);
    match g.try_spawn(erased::boxed(count_cancel_exit(children_cancelled.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "to child 0"); },
    }
    match g.try_spawn(erased::boxed(count_cancel_exit(children_cancelled.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "to child 1"); },
    }
    // Wait until timeout cancels outer scope and propagates down to group children.
    while (true) {
        if let v = await g.next() {
            assert(v == -99, "timeout-cancelled child returns -99");
        } else {
            break;
        }
    }
    discard task::block_on((move g).close());
    return 0;
}

async fn cancel_after_20ms(trig: Canceller): i32 {
    discard await timer::sleep(Duration.from_millis(20));
    trig.cancel();
    return 1;
}

async fn suite(): i32 {
    // 1. ErasedOp.in_buffer zero-alloc storage + drop semantics
    let drop_hits = AtomicShared.new(Atomic<u32>.new(0));
    var buf = ArrayList<u8>.new();
    var bi: usize = 0;
    while (bi < 256) {
        buf.push(0);
        bi += 1;
    }
    {
        let op = erased::in_buffer(DroppedCustomOp { drops: drop_hits.clone() }, buf.as_mut_slice());
        discard move op;
    }
    assert(drop_hits.get().load_explicit(.acquire) == 1, "in_buffer runs inner destructor on drop");

    // 2. ZST operation erasure: never dropped on construct, dropped once on Poll.ready or ErasedOp drop
    ZST_DROPS.store_explicit(0, .release);
    {
        let z_drop = erased::boxed(ZstDropOp {});
        assert(ZST_DROPS.load_explicit(.acquire) == 0, "boxed ZST op not dropped on construct");
        discard move z_drop;
    }
    assert(ZST_DROPS.load_explicit(.acquire) == 1, "boxed ZST op dropped once when ErasedOp drops");
    {
        let z_in = erased::in_buffer(ZstDropOp {}, buf.as_mut_slice());
        assert(ZST_DROPS.load_explicit(.acquire) == 1, "in_buffer ZST op not dropped on construct");
        let zv = task::block_on(move z_in);
        assert(zv == 77, "ZST op produced expected output");
    }
    assert(ZST_DROPS.load_explicit(.acquire) == 2, "in_buffer ZST op dropped once on completion");
    return 1;
}

fn main(): void {
    var exec = LocalExecutor.new(32);
    let r_res = OsReactor.new();
    var reactor = match move r_res {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new failed"); return; },
    };

    let timed_cancelled = AtomicShared.new(Atomic<u32>.new(0));
    let outer_cs = CancelScope.new();
    var outer_group_task = Task.with_scope(run_timeout_group_op(timed_cancelled.clone()), outer_cs.scope());
    var cancel_timer_task = Task.new(cancel_after_20ms(outer_cs.canceller()));
    var root = Task.new(suite());
    unsafe {
        assert(exec.spawn_slot(&mut outer_group_task), "spawn outer_group_task");
        assert(exec.spawn_slot(&mut cancel_timer_task), "spawn cancel_timer_task");
        assert(exec.spawn_slot(&mut root), "spawn root");
    }
    match (reactor.run_local(&mut exec)) {
        ok() => {},
        err(_) => { assert(false, "run_local failed"); },
    }
    if let rv = root.take() { assert(rv == 1, "root completed"); } else { assert(false, "root missing"); }
    if let ct = cancel_timer_task.take() { assert(ct == 1, "cancel timer fired"); } else { assert(false, "cancel timer missing"); }
    if let og = outer_group_task.take() { assert(og == 0, "outer group drained"); } else { assert(false, "outer group missing"); }
    assert(timed_cancelled.get().load_explicit(.acquire) == 2, "outer cancel propagated to both group children");

    // join_results: first error cancels remaining siblings and awaits full drain before returning.
    let finished = AtomicShared.new(Atomic<u32>.new(0));
    var jg = Group<ErasedOp<Result<i32, IoError>>>.new(4);
    match jg.try_spawn(erased::boxed(fail_fast_child(finished.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "fail child"); },
    }
    match jg.try_spawn(erased::boxed(cancellable_sibling(finished.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "sib 1"); },
    }
    match jg.try_spawn(erased::boxed(cancellable_sibling(finished.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "sib 2"); },
    }
    match (reactor.block_on(group::join_results(move jg))) {
        ok(jres) => {
            match move jres {
                ok(_) => { assert(false, "join_results should fail with permission_denied"); },
                err(e) => {
                    match (e.kind) {
                        .permission_denied => {},
                        _ => { assert(false, "expected permission_denied as first error"); },
                    }
                },
            }
        },
        err(_) => { assert(false, "reactor.block_on join_results failed"); },
    }
    assert(finished.get().load_explicit(.acquire) == 3, "every sibling drained before join_results returned");

    // Nested Groups + collect_all
    let inner_ok = AtomicShared.new(Atomic<bool>.new(false));
    var outer_g = Group<ErasedOp<i32>>.new(2);
    match outer_g.try_spawn(erased::boxed(nested_inner_group_op(10, inner_ok.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "nested 1"); },
    }
    match outer_g.try_spawn(erased::boxed(nested_inner_group_op(20, inner_ok.clone()))) {
        ok() => {},
        err(u) => { discard move u; assert(false, "nested 2"); },
    }
    match (reactor.block_on(group::collect_all(move outer_g))) {
        ok(sums) => {
            assert(sums.len() == 2 && (sums[0] + sums[1]) == 66, "nested sums (23 + 43 == 66)");
        },
        err(_) => { assert(false, "reactor.block_on collect_all failed"); },
    }
    assert(inner_ok.get().load_explicit(.acquire), "inner cancel isolated from outer");
}
"""
        )

    def test_group_compile_fail_linear_and_borrowing(self):
        # 1. Forgotten linear Group rejected with E0208
        self.check_fails_with(
            """module main;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

struct ConstOp impl Operation {
    v: i32;
}
type ConstOp.Output = i32;
fn ConstOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.v };
}

fn main(): void {
    var g = Group<ConstOp>.new(2);
    discard g.try_spawn(ConstOp { v: 1 });
}
""",
            "E0208",
            "forgotten_linear_group",
        )

        # 2. Parent cannot mutate local borrowed mutably by child operation in live Group (E0202)
        self.check_fails_with(
            """module main;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

ref struct MutBorrowOp impl Operation {
    target: &mut i32;
}
type MutBorrowOp.Output = i32;
fn MutBorrowOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    *self.target += 1;
    return Poll<i32>.ready { value: *self.target };
}

fn main(): void {
    var x: i32 = 10;
    var g = Group<MutBorrowOp>.new(2);
    let op = MutBorrowOp { target: &mut x };
    discard g.try_spawn(move op);
    x = 99;
    discard task::block_on((move g).close());
}
""",
            "E0202",
            "mut_borrow_conflict_live_group",
        )

        # 3. Holding GroupClose keeps parent mutable loan active across intervening mutation (E0202)
        self.check_fails_with(
            """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

ref struct MutBorrowOp impl Operation {
    target: &mut i32;
}
type MutBorrowOp.Output = i32;
fn MutBorrowOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    *self.target += 1;
    return Poll<i32>.ready { value: *self.target };
}

fn main(): void {
    var x: i32 = 10;
    var g = Group<MutBorrowOp>.new(2);
    let op = MutBorrowOp { target: &mut x };
    discard g.try_spawn(move op);
    let closing = (move g).close();
    x = 99;
    discard task::block_on(move closing);
}
""",
            "E0202",
            "mut_borrow_conflict_group_close",
        )

        # 4. SpawnToken is !Transfer and cannot cross threads
        self.check_fails_with(
            """module main;
import std::task::SpawnToken;

fn need_transfer<T: Transfer>(_v: T): void {}

fn check_tok(tok: SpawnToken): void {
    need_transfer(move tok);
}

fn main(): void {
    discard check_tok;
}
""",
            "Transfer",
            "spawn_token_not_transfer",
        )

        # 5. GroupClose is !Transfer
        self.check_fails_with(
            """module main;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

struct ConstOp impl Operation {
    v: i32;
}
type ConstOp.Output = i32;
fn ConstOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.v };
}

fn need_transfer<T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>.new(2);
    let c = (move g).close();
    need_transfer(move c);
}
""",
            "Transfer",
            "group_close_not_transfer",
        )

        # 6. GroupNext is !Transfer
        self.check_fails_with(
            """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

struct ConstOp impl Operation {
    v: i32;
}
type ConstOp.Output = i32;
fn ConstOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.v };
}

fn need_transfer<T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>.new(2);
    let n = g.next();
    need_transfer(move n);
    discard task::block_on((move g).close());
}
""",
            "Transfer",
            "group_next_not_transfer",
        )

        # 7. GroupWait is !Transfer
        self.check_fails_with(
            """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

struct ConstOp impl Operation {
    v: i32;
}
type ConstOp.Output = i32;
fn ConstOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.v };
}

fn need_transfer<T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>.new(2);
    let w = g.wait();
    need_transfer(move w);
    discard task::block_on((move g).close());
}
""",
            "Transfer",
            "group_wait_not_transfer",
        )

        # 8. GroupSpawn is !Transfer
        self.check_fails_with(
            """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

struct ConstOp impl Operation {
    v: i32;
}
type ConstOp.Output = i32;
fn ConstOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.v };
}

fn need_transfer<ref T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>.new(2);
    let s = g.spawn(ConstOp { v: 1 });
    need_transfer(move s);
    discard task::block_on((move g).close());
}
""",
            "Transfer",
            "group_spawn_not_transfer",
        )

    def test_group_capacity_overflow_guard(self):
        src = self.root / "overflow_cap.agni"
        src.write_text(
            """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::group::Group;

struct ConstOp impl Operation {
    v: i32;
}
type ConstOp.Output = i32;
fn ConstOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.ready { value: self.v };
}

fn main(): void {
    let max_u: usize = ~0;
    var g = Group<ConstOp>.new(max_u);
    discard task::block_on((move g).close());
}
""",
            encoding="utf-8",
        )
        exe = self.root / ("overflow_cap.exe" if os.name == "nt" else "overflow_cap")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache-ov"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(run.returncode, 0, (run.stdout, run.stderr))
        combined = run.stdout + "\n" + run.stderr
        self.assertIn("slot capacity overflow", combined, combined)

    def test_local_executor_ready_queue_scaling_fairness_and_cross_thread_wakes(self):
        self.build_and_run_modes(
            """module main;
import std::atomic::Atomic;
import std::collection::array_list::ArrayList;
import std::memory::core as mem_core;
import std::sync::AtomicShared;
import std::task;
import std::task::CancelScope;
import std::task::Canceller;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::thread;
import std::time::Duration;
import std::time::Instant;

// Idle sleeper task: counts every poll; after first spawn poll it sleeps permanently without calling wake.
struct IdleSleeperOp impl Operation {
    polls: AtomicShared<Atomic<u64>>;
    completed: bool;
}
type IdleSleeperOp.Output = u64;

fn IdleSleeperOp.poll(self: &mut Self, _cx: &mut Cx): Poll<u64> {
    if (self.completed) {
        return Poll<u64>.ready { value: 0 };
    }
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return Poll<u64>.pending;
}

// FIFO & self-wake / cross-thread wake stress op
struct ChannelWorkerOp impl Operation {
    id: usize;
    waker_slot: AtomicShared<Atomic<usize>>;
    wake_ptr: usize;
    remaining_ticks: u64;
    polls_seen: AtomicShared<Atomic<u64>>;
    mid_poll_hook: bool;
    self_wake_count: u64;
}
type ChannelWorkerOp.Output = u64;

fn ChannelWorkerOp.poll(self: &mut Self, cx: &mut Cx): Poll<u64> {
    discard self.polls_seen.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if (self.wake_ptr != 0) {
        unsafe {
            let wp = mem_core::with_exposed_provenance<Waker?>(self.wake_ptr);
            if (*wp == null) {
                *wp = cx.waker().clone();
                self.waker_slot.get().store_explicit(1, .release);
            }
        }
    }
    if (self.mid_poll_hook && self.self_wake_count < 3) {
        // Waking own task DURING STATE_RUNNING must set STATE_RUNNING_WOKEN and trigger re-queue without losing wake.
        self.self_wake_count += 1;
        cx.waker().clone().wake();
        return Poll<u64>.pending;
    }
    if (self.mid_poll_hook && self.self_wake_count >= 3) {
        return Poll<u64>.ready { value: self.self_wake_count };
    }
    let done_so_far = self.polls_seen.get().load_explicit(.acquire);
    if (done_so_far >= self.remaining_ticks) {
        return Poll<u64>.ready { value: done_so_far };
    }
    return Poll<u64>.pending;
}

struct FifoMarkerOp impl Operation {
    tag: u64;
    seq_acc: AtomicShared<Atomic<u64>>;
    ready_to_finish: AtomicShared<Atomic<bool>>;
}
type FifoMarkerOp.Output = u64;

fn FifoMarkerOp.poll(self: &mut Self, _cx: &mut Cx): Poll<u64> {
    if (!self.ready_to_finish.get().load_explicit(.acquire)) {
        return Poll<u64>.pending;
    }
    // Encode poll order base-10: old*10 + tag
    while (true) {
        let cur = self.seq_acc.get().load_explicit(.acquire);
        let next = cur * 10 + self.tag;
        match self.seq_acc.get().compare_exchange_weak_explicit(cur, next, .acq_rel, .acquire) {
            ok(_) => { break; },
            err(_) => {},
        }
    }
    return Poll<u64>.ready { value: self.tag };
}

fn main(): void {
    // 1. O(ready) non-scanning verification: 1999 idle tasks + 1 active task
    {
        var exec = LocalExecutor.new(2048);
        let idle_polls = AtomicShared.new(Atomic<u64>.new(0));
        var idle_tasks = ArrayList<Task<IdleSleeperOp>>.new();
        idle_tasks.reserve(1999);
        var i: usize = 0;
        while (i < 1999) {
            idle_tasks.push_within_capacity(Task.new(IdleSleeperOp { polls: idle_polls.clone(), completed: false }));
            i += 1;
        }
        i = 0;
        while (i < 1999) {
            unsafe {
                assert(exec.spawn_slot(&mut idle_tasks[i]), "spawn idle task");
            }
            i += 1;
        }
        var active_polls = AtomicShared.new(Atomic<u64>.new(0));
        var hook_ready = AtomicShared.new(Atomic<usize>.new(0));
        var self_wake_task = Task.new(ChannelWorkerOp {
            id: 1999,
            waker_slot: move hook_ready,
            wake_ptr: 0,
            remaining_ticks: 0,
            polls_seen: active_polls.clone(),
            mid_poll_hook: true,
            self_wake_count: 0,
        });
        unsafe {
            assert(exec.spawn_slot(&mut self_wake_task), "spawn self-wake active task");
        }
        // First stall pass polls all 2000 tasks once; then 3 subsequent stall passes poll ONLY the woken active task!
        let pass0 = exec.run_until_stalled();
        assert(pass0 == 2000, "initial wave polls all 2000 spawned tasks");
        assert(idle_polls.get().load_explicit(.acquire) == 1999, "all 1999 idle tasks polled once");

        let pass1 = exec.run_until_stalled();
        let pass2 = exec.run_until_stalled();
        let pass3 = exec.run_until_stalled();
        assert(pass1 == 1 && pass2 == 1 && pass3 == 1, "O(ready): subsequent waves poll ONLY the 1 re-woken task");
        assert(exec.run_until_stalled() == 0, "stalled cleanly with 0 ready tasks");
        assert(idle_polls.get().load_explicit(.acquire) == 1999, "idle tasks still untouched (0 scans)");
        if let sw = self_wake_task.take() {
            assert(sw == 3, "STATE_RUNNING_WOKEN preserved all 3 self-wakes");
        } else {
            assert(false, "self_wake_task missing output");
        }
    }

    // 2. FIFO ordering and `run_polls(max_polls)` budget test
    {
        var exec = LocalExecutor.new(8);
        let seq = AtomicShared.new(Atomic<u64>.new(0));
        let ready = AtomicShared.new(Atomic<bool>.new(true));
        var t1 = Task.new(FifoMarkerOp { tag: 1, seq_acc: seq.clone(), ready_to_finish: ready.clone() });
        var t2 = Task.new(FifoMarkerOp { tag: 2, seq_acc: seq.clone(), ready_to_finish: ready.clone() });
        var t3 = Task.new(FifoMarkerOp { tag: 3, seq_acc: seq.clone(), ready_to_finish: ready.clone() });
        unsafe {
            assert(exec.spawn_slot(&mut t1), "fifo t1");
            assert(exec.spawn_slot(&mut t2), "fifo t2");
            assert(exec.spawn_slot(&mut t3), "fifo t3");
        }
        assert(exec.run_polls(2) == 2, "run_polls(2) runs 2");
        assert(seq.get().load_explicit(.acquire) == 12, "first two ran strictly in FIFO order [1, 2]");
        assert(exec.run_polls(1) == 1, "run_polls(1) runs 3rd");
        assert(seq.get().load_explicit(.acquire) == 123, "third ran strictly [1, 2, 3]");
    }

    // 3. Cross-thread Waker stress: producer threads burst concurrent wakeups across IDLE and RUNNING states
    {
        var exec = LocalExecutor.new(16);
        var slot0: Waker? = null;
        var slot1: Waker? = null;
        var slot2: Waker? = null;
        var slot3: Waker? = null;
        var flags = ArrayList<AtomicShared<Atomic<usize>>>.new();
        var counts = ArrayList<AtomicShared<Atomic<u64>>>.new();
        var tasks = ArrayList<Task<ChannelWorkerOp>>.new();
        var k: usize = 0;
        while (k < 4) {
            flags.push(AtomicShared.new(Atomic<usize>.new(0)));
            counts.push(AtomicShared.new(Atomic<u64>.new(0)));
            k += 1;
        }
        var a0: usize = 0;
        var a1: usize = 0;
        var a2: usize = 0;
        var a3: usize = 0;
        unsafe {
            a0 = (&raw mut slot0).expose_provenance();
            a1 = (&raw mut slot1).expose_provenance();
            a2 = (&raw mut slot2).expose_provenance();
            a3 = (&raw mut slot3).expose_provenance();
        }
        tasks.push(Task.new(ChannelWorkerOp { id: 0, waker_slot: flags[0].clone(), wake_ptr: a0, remaining_ticks: 25, polls_seen: counts[0].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        tasks.push(Task.new(ChannelWorkerOp { id: 1, waker_slot: flags[1].clone(), wake_ptr: a1, remaining_ticks: 25, polls_seen: counts[1].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        tasks.push(Task.new(ChannelWorkerOp { id: 2, waker_slot: flags[2].clone(), wake_ptr: a2, remaining_ticks: 25, polls_seen: counts[2].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        tasks.push(Task.new(ChannelWorkerOp { id: 3, waker_slot: flags[3].clone(), wake_ptr: a3, remaining_ticks: 25, polls_seen: counts[3].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        k = 0;
        while (k < 4) {
            unsafe { assert(exec.spawn_slot(&mut tasks[k]), "spawn stress worker"); }
            k += 1;
        }
        // Poll once to publish wakers cleanly
        assert(exec.run_until_stalled() == 4, "publish 4 wakers");
        k = 0;
        while (k < 4) {
            assert(flags[k].get().load_explicit(.acquire) == 1, "waker published");
            k += 1;
        }
        let w0 = mem_core::replace(&mut slot0, null);
        let w1 = mem_core::replace(&mut slot1, null);
        let w2 = mem_core::replace(&mut slot2, null);
        let w3 = mem_core::replace(&mut slot3, null);
        let stop_flag = AtomicShared.new(Atomic<bool>.new(false));
        let sf_a = stop_flag.clone();
        let sf_b = stop_flag.clone();

        let th_a = thread::start(fn [move w0, move w1, move sf_a](): i32 {
            var n: usize = 0;
            while (!sf_a.get().load_explicit(.acquire) && n < 2000) {
                if let a = &w0 { a.clone().wake(); }
                if let b = &w1 { b.clone().wake(); }
                n += 1;
                if (n % 20 == 0) {
                    thread::sleep(Duration.from_millis(1));
                }
            }
            discard move w0;
            discard move w1;
            return 0;
        });
        let th_b = thread::start(fn [move w2, move w3, move sf_b](): i32 {
            var n: usize = 0;
            while (!sf_b.get().load_explicit(.acquire) && n < 2000) {
                if let a = &w2 { a.clone().wake(); }
                if let b = &w3 { b.clone().wake(); }
                n += 1;
                if (n % 20 == 0) {
                    thread::sleep(Duration.from_millis(1));
                }
            }
            discard move w2;
            discard move w3;
            return 0;
        });

        // Drive executor on main thread concurrently with background cross-thread wakeups until all 4 reach 25 polls!
        let start = Instant.now();
        while (exec.len() > 0) {
            discard exec.run_for(Duration.from_millis(2));
            if (Instant.now().duration_since(start).as_millis() > 5000) {
                break;
            }
            if (exec.len() > 0) {
                thread::sleep(Duration.from_millis(1));
            }
        }
        stop_flag.get().store_explicit(true, .release);
        discard (move th_a).join();
        discard (move th_b).join();

        assert(exec.len() == 0, "all 4 cross-thread tasks finished cleanly with no lost wakes");
        k = 0;
        while (k < 4) {
            var res_opt: u64? = null;
            unsafe {
                res_opt = tasks[k].take_slot();
            }
            if let r = res_opt {
                assert(r >= 25, "task completed >= 25 polls");
            } else {
                assert(false, "missing task output (duplicate or lost completion)");
            }
            k += 1;
        }
    }
}
"""
        )

    def test_std_task_erased_group_local_cross_target_checks(self):
        stdlib_dir = Path(__file__).resolve().parents[1] / "stdlib" / "std"
        modules = [
            stdlib_dir / "task.agni",
            stdlib_dir / "task" / "erased.agni",
            stdlib_dir / "task" / "group.agni",
            stdlib_dir / "task" / "local.agni",
            stdlib_dir / "task" / "reactor.agni",
            stdlib_dir / "task" / "scope.agni",
        ]
        for target in ("windows-x64", "linux-x64", "macos-arm64"):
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

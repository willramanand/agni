"""L10.11b-d tests: blocking::Pool + async DNS, async channel + Notify, jobs::Handle as Operation, LocalExecutor.run_for budget, freestanding linkage."""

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


class L1011RuntimeTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_11-")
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

    def build_and_run(self, source: str, expected_exit: int = 0, release: bool = False):
        src = self.root / "main.cx"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")]
        if release:
            args.append("--release")
        res = self.invoke(*args)
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
        return run

    def test_blocking_pool_runs_on_distinct_worker_threads_and_abandons_safely(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::task;
import std::task::blocking;
import std::thread;
import std::time::Duration;

fn main(): i32 {
    let caller_tid = thread::current_id();
    let pool = blocking::Pool.new(2);
    if (pool.max_threads() != 2 || pool.active_threads() != 0) {
        return 1;
    }

    // Blocking task runs off the calling/polling thread and wakes block_on cleanly.
    let worker_tid = task::block_on(pool.run(fn(): thread::ThreadId {
        return thread::current_id();
    }));
    if (worker_tid == caller_tid) {
        return 2;
    }
    if (pool.active_threads() < 1 || pool.active_threads() > 2) {
        return 3;
    }

    // Multiple concurrent blocking ops never exceed max_threads (2).
    let a = pool.run(fn(): i32 { thread::sleep(Duration.from_millis(10)); return 10; });
    let b = pool.run(fn(): i32 { thread::sleep(Duration.from_millis(10)); return 20; });
    let c = pool.run(fn(): i32 { return 12; });
    let sum = task::block_on(task::join3(move a, move b, move c));
    if (sum.0 + sum.1 + sum.2 != 42) {
        return 4;
    }
    if (pool.active_threads() > 2) {
        return 5;
    }

    // Abandoning an unfinished BlockingOp drops cleanly without leak or UAF; Pool drop drains.
    let done = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let done_bg = done.clone();
    {
        let pool2 = blocking::Pool.new(1);
        let _dropped = pool2.run(fn [move done_bg](): i32 {
            thread::sleep(Duration.from_millis(15));
            discard done_bg.get().fetch_add_wrapping_explicit(1, .acq_rel);
            return 99;
        });
    }
    if (done.get().load_explicit(.acquire) != 1) {
        return 6;
    }

    // Burst jobs when idle_threads > 0 still spawn workers up to max_threads (Round 1).
    let pool3 = blocking::Pool.new(3);
    if (task::block_on(pool3.run(fn(): i32 { return 1; })) != 1) {
        return 7;
    }
    let gate3 = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    let g1 = gate3.clone();
    let g2 = gate3.clone();
    let g3 = gate3.clone();
    let j1 = pool3.run(fn [move g1](): i32 {
        discard g1.get().fetch_add_wrapping_explicit(1, .acq_rel);
        while (g1.get().load_explicit(.acquire) < 3) { thread::yield_now(); }
        return 10;
    });
    let j2 = pool3.run(fn [move g2](): i32 {
        discard g2.get().fetch_add_wrapping_explicit(1, .acq_rel);
        while (g2.get().load_explicit(.acquire) < 3) { thread::yield_now(); }
        return 20;
    });
    let j3 = pool3.run(fn [move g3](): i32 {
        discard g3.get().fetch_add_wrapping_explicit(1, .acq_rel);
        while (g3.get().load_explicit(.acquire) < 3) { thread::yield_now(); }
        return 30;
    });
    let burst = task::block_on(task::join3(move j1, move j2, move j3));
    if (burst.0 + burst.1 + burst.2 != 60 || pool3.active_threads() != 3) {
        return 8;
    }
    return 0;
}
""",
        )

        # Repolling completed BlockingOp must assert (P0009), never hang pending (Round 1).
        repoll_src = self.root / "repoll.cx"
        repoll_exe = self.root / ("repoll.exe" if os.name == "nt" else "repoll")
        repoll_src.write_text(
            """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Waker;
import std::task::blocking;

fn main(): i32 {
    let pool = blocking::Pool.new(1);
    var op = pool.run(fn(): i32 { return 7; });
    let wk = Waker.noop();
    var cx = Cx.from_waker(&wk);
    while (!op.poll(&mut cx).is_ready()) {}
    discard op.poll(&mut cx);
    return 0;
}
""",
            encoding="utf-8",
        )
        res = self.invoke("build", str(repoll_src), "-o", str(repoll_exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(repoll_exe)], cwd=self.root, capture_output=True, text=True, timeout=15)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("BlockingOp polled after completion", run.stdout + run.stderr)

    def test_dns_connect_host_leaves_polling_thread(self):
        self.build_and_run(
            """module main;
import std::context::Context;
import std::io::error as io_error;
import std::net::addr::SocketAddr;
import std::net::async_tcp::AsyncTcpStream;
import std::net::tcp::TcpListener;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::task::blocking;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::Duration;

fn noop_wake(_d: usize) {}
fn noop_clone(d: usize): usize { return d; }
fn noop_rel(_d: usize) {}

async fn connect_via_async(port: u16): Result<i32, io_error::IoError> {
    let ctx = Context.timeout(Duration.from_secs(5));
    let _stream = try await AsyncTcpStream.connect_host(&ctx, "127.0.0.1", port);
    return ok(0);
}

fn main(): i32 {
    var listener = match TcpListener.bind(SocketAddr.v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_e) => { return 1; },
    };
    let bound = match listener.local_addr() {
        ok(addr) => addr,
        err(_e) => { return 1; },
    };
    let port = bound.port;

    // Server thread accepts two client connections cleanly.
    let srv = thread::start(fn [move listener](): i32 {
        var i: i32 = 0;
        while (i < 2) {
            match listener.accept() {
                ok(_conn) => {},
                err(_e) => { return 1; },
            }
            i += 1;
        }
        return 0;
    });

    // Verify connect_host_on offloads DNS onto blocking pool without blocking the polling thread.
    let pool = blocking::Pool.new(1);
    let ctx = Context.timeout(Duration.from_secs(5));
    var op = AsyncTcpStream.connect_host_on(&ctx, &pool, "localhost", port);
    if (pool.active_threads() != 1) {
        return 2;
    }

    var reactor = match OsReactor.new() {
        ok(r) => move r,
        err(_e) => { return 3; },
    };
    // Run the DNS + connect op through OsReactor.block_on (proves async completion end-to-end).
    match reactor.block_on(move op) {
        ok(inner) => {
            match move inner {
                ok(_stream) => {},
                err(_e) => { return 4; },
            }
        },
        err(_e) => {
            return 4;
        },
    }

    // Verify standard connect_host async path succeeds cleanly too (DNS_POOL).
    match reactor.block_on(connect_via_async(port)) {
        ok(inner) => {
            match inner {
                ok(rc) => { if (rc != 0) { return 5; } },
                err(_e) => { return 5; },
            }
        },
        err(_e) => {
            return 5;
        },
    }
    if ((move srv).join() != 0) {
        return 6;
    }
    return 0;
}
""",
        )

    def test_channel_and_notify_wake_once_without_lost_or_spurious_wakes(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::task::WakerVtable;
import std::task::channel;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::notify::Notify;
import std::thread;
import std::time::Duration;

static WAKE_COUNT: Atomic<u32> = Atomic.new(0);

fn count_wake(_data: usize) {
    discard WAKE_COUNT.fetch_add_wrapping_explicit(1, .acq_rel);
}
fn count_clone(data: usize): usize { return data; }
fn count_release(_data: usize) {}

fn counting_waker(): Waker {
    unsafe {
        return Waker.from_raw(
            0,
            WakerVtable { wake: count_wake, clone: count_clone, release: count_release }
        );
    }
}

fn check_notify_single_wake(): i32 {
    let n = Notify.new();
    // 1. Permit before notified() -> immediately ready, zero lost wakes.
    n.notify_one();
    n.notify_one(); // saturates at 1 permit
    let wk = counting_waker();
    var cx = Cx.from_waker(&wk);
    var p1 = n.notified();
    if (!p1.poll(&mut cx).is_ready()) {
        return 10;
    }
    var p2 = n.notified();
    if (p2.poll(&mut cx).is_ready()) {
        return 11;
    }

    // 2. Registered waiter woken exactly once even across repeated notify_one().
    WAKE_COUNT.store_explicit(0, .release);
    n.notify_one();
    if (WAKE_COUNT.load_explicit(.acquire) != 1) {
        return 12;
    }
    n.notify_one(); // waiter already notified -> stores permit, does NOT double-wake p2!
    if (WAKE_COUNT.load_explicit(.acquire) != 1) {
        return 13;
    }
    if (!p2.poll(&mut cx).is_ready()) {
        return 14;
    }
    // Stored permit from second notify_one() wakes p3 immediately.
    var p3 = n.notified();
    if (!p3.poll(&mut cx).is_ready()) {
        return 15;
    }

    // 3. Dropped notified waiter forwards permit to next waiter.
    var d2 = n.notified();
    {
        var d1 = n.notified();
        if (d1.poll(&mut cx).is_ready() || d2.poll(&mut cx).is_ready()) {
            return 16;
        }
        WAKE_COUNT.store_explicit(0, .release);
        n.notify_one(); // marks d1 notified, wakes once
        if (WAKE_COUNT.load_explicit(.acquire) != 1) {
            return 17;
        }
    } // d1 dropped unconsumed -> forwards wake to d2 (1 more wake)
    if (WAKE_COUNT.load_explicit(.acquire) != 2) {
        return 18;
    }
    if (!d2.poll(&mut cx).is_ready()) {
        return 19;
    }

    // 4. notify_all wakes multiple waiters once each; dropping notify_all waiter stores no phantom permit (Round 1).
    var a = n.notified();
    {
        var b = n.notified();
        if (a.poll(&mut cx).is_ready() || b.poll(&mut cx).is_ready()) {
            return 20;
        }
        WAKE_COUNT.store_explicit(0, .release);
        n.notify_all();
        if (WAKE_COUNT.load_explicit(.acquire) != 2) {
            return 21;
        }
    } // b dropped without polling -> must NOT store a phantom permit!
    if (!a.poll(&mut cx).is_ready()) {
        return 22;
    }
    var phantom_check = n.notified();
    if (phantom_check.poll(&mut cx).is_ready()) {
        return 23;
    }
    return 0;
}

fn check_channel_single_wake(): i32 {
    let wk = counting_waker();
    var cx = Cx.from_waker(&wk);

    // 1. RecvOp pending then woken at most once across consecutive sends on unbounded channel.
    let uch = channel::unbounded<i32>();
    var urx = uch.receiver.recv();
    if (urx.poll(&mut cx).is_ready()) {
        return 30;
    }
    WAKE_COUNT.store_explicit(0, .release);
    match uch.sender.try_send(10) { ok() => {}, err(_e) => { return 31; } }
    match uch.sender.try_send(20) { ok() => {}, err(_e) => { return 32; } }
    if (WAKE_COUNT.load_explicit(.acquire) != 1) {
        return 33;
    }
    match urx.poll(&mut cx) {
        .ready { value: v } => {
            if ((v ?? 0) != 10) { return 34; }
        },
        .pending => { return 35; },
    }
    let second = match uch.receiver.try_recv() {
        ok(v) => v,
        err(_e) => { return 36; },
    };
    if (second != 20) {
        return 37;
    }

    // 2. Bounded backpressure: SendOp wakes once on space, receiver drop wakes pending SendOp with ChannelSendError.
    let ch = channel::bounded<i32>(1);
    var sop_closed = ch.sender.send(99);
    {
        let recv_end = move ch.receiver;
        match ch.sender.try_send(1) { ok() => {}, err(_e) => { return 38; } }
        var sop = ch.sender.send(2);
        if (sop.poll(&mut cx).is_ready()) {
            return 39;
        }
        WAKE_COUNT.store_explicit(0, .release);
        let got1 = match recv_end.try_recv() {
            ok(v) => v,
            err(_e) => { return 40; },
        };
        if (got1 != 1 || WAKE_COUNT.load_explicit(.acquire) != 1) {
            return 41;
        }
        match sop.poll(&mut cx) {
            .ready { value: err_opt } => {
                if (err_opt != null) { return 42; }
            },
            .pending => { return 43; },
        }
        if (sop_closed.poll(&mut cx).is_ready()) {
            return 44;
        }
        WAKE_COUNT.store_explicit(0, .release);
    } // recv_end drops -> wakes pending sop_closed once
    if (WAKE_COUNT.load_explicit(.acquire) != 1) {
        return 45;
    }
    match sop_closed.poll(&mut cx) {
        .ready { value: err_opt } => {
            if let e = move err_opt {
                if (e.value != 99) { return 46; }
            } else {
                return 47;
            }
        },
        .pending => { return 48; },
    }

    // 3. Cross-thread async pipeline: producer thread sends & notifies, block_on consumer collects.
    let pipe = channel::bounded<i32>(2);
    let tx = pipe.sender.clone();
    { let _unused_sender = move pipe.sender; }
    let n = Notify.new();
    let n_tx = n.clone();
    let prod = thread::start(fn [move tx, move n_tx](): i32 {
        var i: i32 = 1;
        while (i <= 4) {
            if let _bad = task::block_on(tx.send(i)) {
                return 1;
            }
            i += 1;
        }
        n_tx.notify_one();
        return 0;
    });
    var acc: i32 = 0;
    while (true) {
        if let v = task::block_on(pipe.receiver.recv()) {
            acc += v;
        } else {
            break;
        }
    }
    discard task::block_on(n.notified());
    if (acc != 10 || (move prod).join() != 0) {
        return 49;
    }

    // 4. SendOp keeps senders > 0 after Sender drops (Round 1: no false EOF).
    let ch_keep = channel::bounded<i32>(1);
    match ch_keep.sender.try_send(5) { ok() => {}, err(_e) => { return 50; } }
    var keep_op = ch_keep.sender.send(77);
    if (keep_op.poll(&mut cx).is_ready()) {
        return 51;
    }
    { let _drop_tx = move ch_keep.sender; }
    var rx_keep = ch_keep.receiver.recv();
    let v5 = match ch_keep.receiver.try_recv() { ok(v) => v, err(_e) => { return 52; } };
    if (v5 != 5) {
        return 53;
    }
    if (rx_keep.poll(&mut cx).is_ready()) {
        return 54; // must still be pending because keep_op holds a sender ref!
    }
    match keep_op.poll(&mut cx) {
        .ready { value: e } => { if (e != null) { return 55; } },
        .pending => { return 56; },
    }
    match rx_keep.poll(&mut cx) {
        .ready { value: v } => { if ((v ?? 0) != 77) { return 57; } },
        .pending => { return 58; },
    }
    var rx_eof = ch_keep.receiver.recv();
    match rx_eof.poll(&mut cx) {
        .ready { value: v } => { if (v != null) { return 59; } },
        .pending => { return 60; },
    }

    // 5. Dropping superseded RecvOp does not clear sibling RecvOp's waker (Round 1).
    let ch_sib = channel::unbounded<i32>();
    var rx_sib = ch_sib.receiver.recv();
    {
        var rx_old = ch_sib.receiver.recv();
        if (rx_old.poll(&mut cx).is_ready() || rx_sib.poll(&mut cx).is_ready()) {
            return 61;
        }
    } // rx_old drops cleanly without clearing rx_sib's waker!
    WAKE_COUNT.store_explicit(0, .release);
    match ch_sib.sender.try_send(88) { ok() => {}, err(_e) => { return 62; } }
    if (WAKE_COUNT.load_explicit(.acquire) != 1) {
        return 63;
    }
    match rx_sib.poll(&mut cx) {
        .ready { value: v } => { if ((v ?? 0) != 88) { return 64; } },
        .pending => { return 65; },
    }
    return 0;
}

fn main(): i32 {
    let r1 = check_notify_single_wake();
    if (r1 != 0) {
        return r1;
    }
    return check_channel_single_wake();
}
""",
        )

    def test_jobs_handle_as_operation_wakes_and_completes(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::jobs;
import std::sync::AtomicShared;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::task::WakerVtable;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::thread;
import std::time::Duration;

static JOB_WAKES: Atomic<u32> = Atomic.new(0);
static JOB_RELS: Atomic<u32> = Atomic.new(0);

fn on_job_wake(_d: usize) {
    discard JOB_WAKES.fetch_add_wrapping_explicit(1, .acq_rel);
}
fn on_job_clone(d: usize): usize { return d; }
fn on_job_rel(_d: usize) {
    discard JOB_RELS.fetch_add_wrapping_explicit(1, .acq_rel);
}

async fn double_job(s: &jobs::Scope): i32 {
    let h1 = s.start(fn(): i32 {
        thread::sleep(Duration.from_millis(8));
        return 19;
    });
    let h2 = s.start(fn(): i32 {
        return 23;
    });
    let a = await move h1;
    let b = await move h2;
    return a + b;
}

fn main(): i32 {
    let pool = jobs::Pool.new(2);
    let total = pool.scope(fn(s: &jobs::Scope): i32 {
        // 1. `await` directly on `jobs::Handle` inside an `async fn`.
        let v1 = task::block_on(double_job(s));
        if (v1 != 42) {
            return -1;
        }

        // 2. Verify custom Waker receives wake when Handle transitions from pending -> ready.
        let gate = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
        let gate_bg = gate.clone();
        var h = s.start(fn [move gate_bg](): i32 {
            while (gate_bg.get().load_explicit(.acquire) == 0) {
                thread::yield_now();
            }
            return 77;
        });
        var wk = Waker.noop();
        unsafe {
            wk = Waker.from_raw(0, WakerVtable { wake: on_job_wake, clone: on_job_clone, release: on_job_rel });
        }
        var cx = Cx.from_waker(&wk);
        JOB_WAKES.store_explicit(0, .release);
        if (h.poll(&mut cx).is_ready()) {
            return -2;
        }
        gate.get().store_explicit(1, .release);
        while (!h.poll(&mut cx).is_ready()) {
            thread::sleep(Duration.from_millis(1));
        }
        if (JOB_WAKES.load_explicit(.acquire) > 1) {
            return -3;
        }

        // 3. Spawn jobs::Handle inside LocalExecutor.
        var ex = LocalExecutor.new(2);
        var slot = Task<jobs::Handle<i32>>.new(s.start(fn(): i32 { return 55; }));
        unsafe {
            if (!ex.spawn_slot(&mut slot)) {
                return -4;
            }
        }
        while (ex.len() > 0) {
            discard ex.run_until_stalled();
            thread::sleep(Duration.from_millis(1));
        }
        if ((slot.take() ?? 0) != 55) {
            return -5;
        }

        // 4. Dropping Handle clears packet.waker under lock before job finishes (Round 1: zero UAF).
        let drop_gate = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
        let drop_gate_bg = drop_gate.clone();
        JOB_WAKES.store_explicit(0, .release);
        JOB_RELS.store_explicit(0, .release);
        {
            var h_drop = s.start(fn [move drop_gate_bg](): i32 {
                while (drop_gate_bg.get().load_explicit(.acquire) == 0) {
                    thread::yield_now();
                }
                return 88;
            });
            var drop_wk = Waker.noop();
            unsafe {
                drop_wk = Waker.from_raw(0, WakerVtable { wake: on_job_wake, clone: on_job_clone, release: on_job_rel });
            }
            var drop_cx = Cx.from_waker(&drop_wk);
            if (h_drop.poll(&mut drop_cx).is_ready()) {
                return -6;
            }
        } // h_drop drops: clears packet.waker -> JOB_RELS == 1 immediately (plus drop_wk drop = 2)!
        if (JOB_RELS.load_explicit(.acquire) < 2) {
            return -7;
        }
        drop_gate.get().store_explicit(1, .release);
        // Scope exits waiting on job; finish() must see packet.waker == null -> JOB_WAKES == 0.
        if (JOB_WAKES.load_explicit(.acquire) != 0) {
            return -8;
        }
        return 42;
    });
    if (JOB_WAKES.load_explicit(.acquire) != 0) {
        return 2;
    }
    return if (total == 42) { 0 } else { 1 };
}
""",
        )

    def test_local_executor_run_for_and_run_polls_bound_budget(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::thread;
import std::time::Duration;
import std::time::Instant;

struct YieldForever impl Operation {
    ticks: AtomicShared<Atomic<u32>>;
}
type YieldForever.Output = i32;

fn YieldForever.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    discard self.ticks.get().fetch_add_wrapping_explicit(1, .acq_rel);
    cx.waker().wake();
    return Poll<i32>.pending;
}

struct SlowTick impl Operation {
    ms: u64;
    ran: bool;
}
type SlowTick.Output = i32;

fn SlowTick.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    if (!self.ran) {
        self.ran = true;
        thread::sleep(Duration.from_millis(self.ms));
    }
    return Poll<i32>.ready { value: 1 };
}

struct NeverWoken impl Operation {
    dummy: u8;
}
type NeverWoken.Output = i32;

fn NeverWoken.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    return Poll<i32>.pending;
}

fn main(): i32 {
    // 1. Zero budget executes zero polls.
    var ex0 = LocalExecutor.new(2);
    let c0 = AtomicShared<Atomic<u32>>.new(Atomic<u32>.new(0));
    var t0 = Task<YieldForever>.new(YieldForever { ticks: c0.clone() });
    unsafe {
        if (!ex0.spawn_slot(&mut t0)) { return 1; }
    }
    if (ex0.run_for(Duration.from_millis(0)) != 0 || c0.get().load_explicit(.acquire) != 0) {
        return 2;
    }

    // 2. run_polls(3) stops strictly at 3 polls.
    let p = ex0.run_polls(3);
    if (p != 3 || c0.get().load_explicit(.acquire) != 3) {
        return 3;
    }

    // 3. Time budget bounds continuous self-waking loop.
    let started = Instant.now();
    let p_timed = ex0.run_for(Duration.from_millis(20));
    let elapsed = started.elapsed();
    if (p_timed == 0 || elapsed.as_millis() > 500) {
        return 4;
    }

    // 4. Slow queued tasks stop mid-pass once budget expires, then resume without starving tail slots.
    var ex_slow = LocalExecutor.new(4);
    var s1 = Task<SlowTick>.new(SlowTick { ms: 12, ran: false });
    var s2 = Task<SlowTick>.new(SlowTick { ms: 12, ran: false });
    var s3 = Task<SlowTick>.new(SlowTick { ms: 12, ran: false });
    var s4 = Task<SlowTick>.new(SlowTick { ms: 12, ran: false });
    unsafe {
        if (!ex_slow.spawn_slot(&mut s1) || !ex_slow.spawn_slot(&mut s2) ||
            !ex_slow.spawn_slot(&mut s3) || !ex_slow.spawn_slot(&mut s4)) {
            return 5;
        }
    }
    let batch1 = ex_slow.run_for(Duration.from_millis(10));
    if (batch1 == 0 || batch1 >= 4) {
        return 6;
    }
    let batch2 = ex_slow.run_for(Duration.from_secs(2));
    if (batch1 + batch2 != 4 || ex_slow.len() != 0) {
        return 7;
    }

    // 5. Stalled executor exits immediately instead of burning a long budget.
    var ex_idle = LocalExecutor.new(2);
    var idle_task = Task<NeverWoken>.new(NeverWoken { dummy: 0 });
    unsafe {
        if (!ex_idle.spawn_slot(&mut idle_task)) { return 8; }
    }
    let idle_t0 = Instant.now();
    let p_idle1 = ex_idle.run_for(Duration.from_millis(500));
    let p_idle2 = ex_idle.run_for(Duration.from_millis(500));
    if (p_idle1 != 1 || p_idle2 != 0 || idle_t0.elapsed().as_millis() > 250) {
        return 9;
    }
    return 0;
}
""",
        )

    def test_freestanding_task_and_local_executor_link_without_reactor_or_threads(self):
        src = self.root / "freestanding.cx"
        exe = self.root / ("freestanding.exe" if os.name == "nt" else "freestanding")
        src.write_text(
            """module main;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::time::Duration;

async fn count_step(): i32 {
    discard await task::yield_now();
    return 21;
}

fn main(): i32 {
    var ex = LocalExecutor.new(2);
    var t1 = Task.new(count_step());
    var t2 = Task.new(count_step());
    unsafe {
        if (!ex.spawn_slot(&mut t1) || !ex.spawn_slot(&mut t2)) {
            return 1;
        }
    }
    discard ex.run_for(Duration.from_millis(200));
    let a = t1.take() ?? 0;
    let b = t2.take() ?? 0;
    return a + b - 42;
}
""",
            encoding="utf-8",
        )
        cache_ll = self.root / "cache-ll"
        res = self.invoke(
            "build",
            str(src),
            "--backend=llvm",
            "--emit-llvm",
            "-o",
            str(exe),
            "--cache-root",
            str(cache_ll),
        )
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))
        ll_files = list(cache_ll.rglob("*.ll"))
        self.assertTrue(ll_files, "expected --emit-llvm output")
        all_ir = [p.read_text(encoding="utf-8", errors="replace") for p in ll_files]
        for forbidden in (
            "crux_std_task_reactor",
            "crux_fn_std.task.reactor",
            "crux_fn_std.thread$",
            "crux_fn_std.jobs$",
            "crux_fn_std.task.blocking$",
        ):
            self.assertFalse(
                any(forbidden in ir for ir in all_ir),
                f"unexpected linkage dependency {forbidden} in freestanding IR",
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)

"""M3-S11 Concurrency and Overload tests:
- std::task::semaphore (Semaphore, SemaphorePermit, AcquireOp, cancel handoff, max_waiters, close)
- std::task::channel (cancel-aware SendOp, reserve()/SendPermit, move-only sentinel ownership race)
- std::sync::wait (WaitableWord atomics, immediate return, timeout, Context cancel, notify_one/all)
- std::task::blocking (PoolConfig, Pool::with_config, bounded try_run admission & recovery)
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SEMAPHORE_SOURCE = """module s11_semaphore;
import std::atomic::Atomic;
import std::memory::core as memory_core;
import std::sync::arc::AtomicShared;
import std::task::semaphore::Semaphore;
import std::task::semaphore::SemaphoreError;
import std::task::semaphore::SemaphorePermit;
import std::task::waker::Waker;
import std::task::waker::WakerVtable;
import std::task;
import std::thread;

struct WakeCounter {
    count: Atomic<usize>;
}

fn wake_inc(data: usize) {
    /// SAFETY(sync): `data` points to a live `WakeCounter` owned by the test until join.
    unsafe {
        let ptr = memory_core::with_exposed_provenance<WakeCounter>(data);
        (*ptr).count.fetch_add_wrapping_explicit(1, .acq_rel);
    }
}

fn wake_clone(data: usize): usize {
    return data;
}

fn wake_release(_data: usize) {}

fn make_waker(counter: &WakeCounter): Waker {
    let vt = WakerVtable {
        wake: wake_inc,
        clone: wake_clone,
        release: wake_release,
    };
    /// SAFETY(sync): `counter` outlives every waker constructed from it in the same stack frame.
    unsafe {
        return Waker::from_raw((&raw *counter).expose_provenance(), vt);
    }
}

fn is_err_kind(r: Result<SemaphorePermit, SemaphoreError>, want: u8): bool {
    return match move r {
        ok(_) => false,
        err(e) => match e {
            .closed => want == 0,
            .cancelled => want == 1,
            .queue_full => want == 2,
        },
    };
}

fn main(): i32 {
    // 1. Saturate, cancel middle, grant head, cancel head BEFORE repoll -> forwards to tail!
    let sem = Semaphore::new(1);
    var p0 = sem.try_acquire();
    if (p0 == null) {
        return 1;
    }
    if (sem.try_acquire() != null) {
        return 2;
    }
    if (sem.available_permits() != 0) {
        return 3;
    }

    let c0 = WakeCounter { count: Atomic<usize>::new(0) };
    let c1 = WakeCounter { count: Atomic<usize>::new(0) };
    let c2 = WakeCounter { count: Atomic<usize>::new(0) };
    let w0 = make_waker(&c0);
    let w1 = make_waker(&c1);
    let w2 = make_waker(&c2);
    let cs0 = task::CancelScope::new();
    let cs1 = task::CancelScope::new();
    let cs2 = task::CancelScope::new();

    var op0 = sem.acquire();
    var op1 = sem.acquire();
    var op2 = sem.acquire();
    {
        var cx0 = task::Cx::with_scope(&w0, cs0.scope());
        var cx1 = task::Cx::with_scope(&w1, cs1.scope());
        var cx2 = task::Cx::with_scope(&w2, cs2.scope());
        match op0.poll(&mut cx0) {
            .pending => {},
            .ready { value } => { discard move value; return 4; },
        }
        match op1.poll(&mut cx1) {
            .pending => {},
            .ready { value } => { discard move value; return 5; },
        }
        match op2.poll(&mut cx2) {
            .pending => {},
            .ready { value } => { discard move value; return 6; },
        }
    }

    // Cancel middle waiter (op1).
    cs1.cancel();
    if (c1.count.load_explicit(.acquire) == 0) {
        return 7;
    }
    {
        var cx1 = task::Cx::with_scope(&w1, cs1.scope());
        match op1.poll(&mut cx1) {
            .pending => { return 8; },
            .ready { value } => {
                if (!is_err_kind(move value, 1)) {
                    return 9;
                }
            },
        }
    }

    // Release p0 -> grants permit to op0 (head) and wakes c0.
    p0 = null;
    if (c0.count.load_explicit(.acquire) == 0) {
        return 10;
    }
    if (sem.available_permits() != 0) {
        return 11;
    }

    // Cancel head waiter op0 BEFORE it re-polls -> must forward permit to op2 (tail)!
    cs0.cancel();
    {
        var cx0 = task::Cx::with_scope(&w0, cs0.scope());
        match op0.poll(&mut cx0) {
            .pending => { return 12; },
            .ready { value } => {
                if (!is_err_kind(move value, 1)) {
                    return 13;
                }
            },
        }
    }
    if (c2.count.load_explicit(.acquire) == 0) {
        return 14;
    }

    // op2 claims forwarded permit.
    var p2: SemaphorePermit? = null;
    {
        var cx2 = task::Cx::with_scope(&w2, cs2.scope());
        match op2.poll(&mut cx2) {
            .pending => { return 15; },
            .ready { value } => {
                match move value {
                    ok(perm) => { p2 = move perm; },
                    err(_) => { return 16; },
                }
            },
        }
    }
    p2 = null;
    if (sem.available_permits() != 1) {
        return 17;
    }

    // 2. Bounded max_waiters returns .queue_full.
    let bsem = Semaphore::with_max_waiters(1, 2);
    var bp = bsem.try_acquire();
    if (bp == null) {
        return 18;
    }
    let bc = WakeCounter { count: Atomic<usize>::new(0) };
    let bw = make_waker(&bc);
    var bop0 = bsem.acquire();
    var bop1 = bsem.acquire();
    var bop2 = bsem.acquire();
    {
        var bcx = task::Cx::from_waker(&bw);
        match bop0.poll(&mut bcx) {
            .pending => {},
            .ready { value } => { discard move value; return 19; },
        }
        match bop1.poll(&mut bcx) {
            .pending => {},
            .ready { value } => { discard move value; return 20; },
        }
        match bop2.poll(&mut bcx) {
            .pending => { return 21; },
            .ready { value } => {
                if (!is_err_kind(move value, 2)) {
                    return 22;
                }
            },
        }
    }

    // 3. Close wakes waiters with .closed and rejects new acquires.
    bsem.close();
    if (!bsem.is_closed()) {
        return 23;
    }
    if (bc.count.load_explicit(.acquire) < 2) {
        return 24;
    }
    {
        var bcx = task::Cx::from_waker(&bw);
        match bop0.poll(&mut bcx) {
            .pending => { return 25; },
            .ready { value } => {
                if (!is_err_kind(move value, 0)) {
                    return 26;
                }
            },
        }
        match bop1.poll(&mut bcx) {
            .pending => { return 27; },
            .ready { value } => {
                if (!is_err_kind(move value, 0)) {
                    return 28;
                }
            },
        }
    }
    if (bsem.try_acquire() != null) {
        return 29;
    }
    bp = null;
    if (bsem.available_permits() != 1) {
        return 30;
    }

    // 4. Multi-thread concurrent acquire/release conservation.
    let msem = Semaphore::new(3);
    let m1 = msem.clone();
    let m2 = msem.clone();
    let m3 = msem.clone();
    let h1 = thread::start(fn [move m1](): i32 {
        var i: usize = 0;
        while (i < 200) {
            if let p = m1.try_acquire() {
                i += 1;
                discard move p;
            }
        }
        return 0;
    });
    let h2 = thread::start(fn [move m2](): i32 {
        var i: usize = 0;
        while (i < 200) {
            if let p = m2.try_acquire() {
                i += 1;
                discard move p;
            }
        }
        return 0;
    });
    let h3 = thread::start(fn [move m3](): i32 {
        var i: usize = 0;
        while (i < 200) {
            if let p = m3.try_acquire() {
                i += 1;
                discard move p;
            }
        }
        return 0;
    });
    discard (move h1).join();
    discard (move h2).join();
    discard (move h3).join();
    if (msem.available_permits() != 3) {
        return 31;
    }

    return 0;
}
"""


CHANNEL_SOURCE = """module s11_channel;
import std::atomic::Atomic;
import std::memory::core as memory_core;
import std::sync::arc::AtomicShared;
import std::task::channel::ReserveError;
import std::task::channel::SendPermit;
import std::task::channel;
import std::task::waker::Waker;
import std::task::waker::WakerVtable;
import std::task;
import std::thread;

struct Counters {
    created: Atomic<usize>;
    drops: Atomic<usize>;
    observed: Atomic<usize>;
}

struct Sentinel: not Copy {
    id: u64;
    counters: AtomicShared<Counters>;
    active: bool;
}

fn new_sentinel(id: u64, counters: AtomicShared<Counters>): Sentinel {
    counters.get().created.fetch_add_wrapping_explicit(1, .acq_rel);
    return Sentinel { id: id, counters: move counters, active: true };
}

drop fn Sentinel(self: &mut Sentinel) {
    if (self.active) {
        self.active = false;
        self.counters.get().drops.fetch_add_wrapping_explicit(1, .acq_rel);
    }
}

struct WakeCounter {
    count: Atomic<usize>;
}

fn wake_inc(data: usize) {
    /// SAFETY(sync): `data` points to a live `WakeCounter` owned by the test.
    unsafe {
        let ptr = memory_core::with_exposed_provenance<WakeCounter>(data);
        (*ptr).count.fetch_add_wrapping_explicit(1, .acq_rel);
    }
}

fn wake_clone(data: usize): usize {
    return data;
}

fn wake_release(_data: usize) {}

fn make_waker(counter: &WakeCounter): Waker {
    let vt = WakerVtable {
        wake: wake_inc,
        clone: wake_clone,
        release: wake_release,
    };
    /// SAFETY(sync): `counter` outlives the returned waker in the same frame.
    unsafe {
        return Waker::from_raw((&raw *counter).expose_provenance(), vt);
    }
}

fn is_reserve_err(r: Result<SendPermit<Sentinel>, ReserveError>, want_cancelled: bool): bool {
    return match move r {
        ok(_) => false,
        err(e) => match e {
            .closed => !want_cancelled,
            .cancelled => want_cancelled,
        },
    };
}

fn main(): i32 {
    let counters = AtomicShared<Counters>::new(
        Counters {
            created: Atomic<usize>::new(0),
            drops: Atomic<usize>::new(0),
            observed: Atomic<usize>::new(0),
        }
    );

    // 1. Cancelled SendOp preserves move-only Sentinel ownership.
    {
        let ch = channel::bounded<Sentinel>(1);
        match ch.sender.try_send(Sentinel { id: 1, counters: counters.clone(), active: true }) {
            ok() => {},
            err(_) => { return 1; },
        }
        let wc = WakeCounter { count: Atomic<usize>::new(0) };
        let w = make_waker(&wc);
        let cs = task::CancelScope::new();
        var send_op = ch.sender.send(Sentinel { id: 2, counters: counters.clone(), active: true });
        {
            var cx = task::Cx::with_scope(&w, cs.scope());
            if (send_op.poll(&mut cx).is_ready()) {
                return 2;
            }
        }
        cs.cancel();
        if (wc.count.load_explicit(.acquire) == 0) {
            return 3;
        }
        {
            var cx = task::Cx::with_scope(&w, cs.scope());
            match send_op.poll(&mut cx) {
                .pending => { return 4; },
                .ready { value } => {
                    if let e = move value {
                        if (!e.cancelled || e.value.id != 2) {
                            return 5;
                        }
                        if (counters.get().drops.load_explicit(.acquire) != 0) {
                            return 6;
                        }
                        // e.value drops once right here!
                    } else {
                        return 7;
                    }
                },
            }
        }
        if (counters.get().drops.load_explicit(.acquire) != 1) {
            return 8;
        }
    }
    if (counters.get().drops.load_explicit(.acquire) != 2) {
        return 9;
    }

    // 2. reserve() / SendPermit occupies capacity, drop releases slot & wakes waiter.
    {
        let ch = channel::bounded<Sentinel>(1);
        let wc0 = WakeCounter { count: Atomic<usize>::new(0) };
        let wc1 = WakeCounter { count: Atomic<usize>::new(0) };
        let w0 = make_waker(&wc0);
        let w1 = make_waker(&wc1);
        var res0 = ch.sender.reserve();
        var permit_opt: SendPermit<Sentinel>? = null;
        {
            var cx0 = task::Cx::from_waker(&w0);
            match res0.poll(&mut cx0) {
                .pending => { return 10; },
                .ready { value } => {
                    match move value {
                        ok(p) => { permit_opt = move p; },
                        err(_) => { return 11; },
                    }
                },
            }
        }
        // Channel has 1 reserved slot -> try_send must fail as full (not disconnected).
        match ch.sender.try_send(Sentinel { id: 10, counters: counters.clone(), active: true }) {
            ok() => { return 12; },
            err(e) => {
                if (e.disconnected) {
                    return 13;
                }
            },
        }
        // Second reserve blocks.
        var res1 = ch.sender.reserve();
        {
            var cx1 = task::Cx::from_waker(&w1);
            match res1.poll(&mut cx1) {
                .pending => {},
                .ready { value } => { discard move value; return 14; },
            }
        }
        // Dropping unused permit frees slot and wakes res1!
        permit_opt = null;
        if (wc1.count.load_explicit(.acquire) == 0) {
            return 15;
        }
        var permit1: SendPermit<Sentinel>? = null;
        {
            var cx1 = task::Cx::from_waker(&w1);
            match res1.poll(&mut cx1) {
                .pending => { return 16; },
                .ready { value } => {
                    match move value {
                        ok(p) => { permit1 = move p; },
                        err(_) => { return 17; },
                    }
                },
            }
        }
        // Commit via permit1.send().
        if let p1 = move permit1 {
            match (move p1).send(Sentinel { id: 11, counters: counters.clone(), active: true }) {
                ok() => {},
                err(_) => { return 18; },
            }
        }
        match ch.receiver.try_recv() {
            ok(s) => {
                if (s.id != 11) {
                    return 19;
                }
            },
            err(_) => { return 20; },
        }
    }

    // 3. Close after reserve() returns Sentinel back from SendPermit.send().
    let drops_before_close_race = counters.get().drops.load_explicit(.acquire);
    {
        let ch = channel::bounded<Sentinel>(1);
        let wc = WakeCounter { count: Atomic<usize>::new(0) };
        let w = make_waker(&wc);
        var res = ch.sender.reserve();
        var permit: SendPermit<Sentinel>? = null;
        {
            var cx = task::Cx::from_waker(&w);
            match res.poll(&mut cx) {
                .pending => { return 21; },
                .ready { value } => {
                    match move value {
                        ok(p) => { permit = move p; },
                        err(_) => { return 22; },
                    }
                },
            }
        }
        // Drop receiver (close channel) before permit.send().
        discard move ch.receiver;
        if let p = move permit {
            match (move p).send(Sentinel { id: 99, counters: counters.clone(), active: true }) {
                ok() => { return 23; },
                err(e) => {
                    if (e.cancelled || e.value.id != 99) {
                        return 24;
                    }
                    if (counters.get().drops.load_explicit(.acquire) != drops_before_close_race) {
                        return 25;
                    }
                },
            }
        }
    }
    if (counters.get().drops.load_explicit(.acquire) != drops_before_close_race + 1) {
        return 26;
    }

    // 4. Cancelled ReserveOp returns .cancelled.
    {
        let ch = channel::bounded<Sentinel>(1);
        match ch.sender.try_send(Sentinel { id: 50, counters: counters.clone(), active: true }) {
            ok() => {},
            err(_) => { return 27; },
        }
        let wc = WakeCounter { count: Atomic<usize>::new(0) };
        let w = make_waker(&wc);
        let cs = task::CancelScope::new();
        var res = ch.sender.reserve();
        {
            var cx = task::Cx::with_scope(&w, cs.scope());
            match res.poll(&mut cx) {
                .pending => {},
                .ready { value } => { discard move value; return 28; },
            }
        }
        cs.cancel();
        {
            var cx = task::Cx::with_scope(&w, cs.scope());
            match res.poll(&mut cx) {
                .pending => { return 29; },
                .ready { value } => {
                    if (!is_reserve_err(move value, true)) {
                        return 30;
                    }
                },
            }
        }
    }

    // 5. Race close, reserve()/SendPermit, and cancel across threads with exact drop accounting.
    let race_counters = AtomicShared<Counters>::new(
        Counters {
            created: Atomic<usize>::new(0),
            drops: Atomic<usize>::new(0),
            observed: Atomic<usize>::new(0),
        }
    );
    let total_sent: usize = 200;
    let ch = channel::bounded<Sentinel>(4);
    let tx1 = ch.sender.clone();
    let tx2 = ch.sender.clone();
    let rx = move ch.receiver;
    discard move ch.sender;
    let rc1 = race_counters.clone();
    let rc2 = race_counters.clone();
    let rc_rx = race_counters.clone();

    let p1 = thread::start(fn [move tx1, move rc1](): i32 {
        let wc = WakeCounter { count: Atomic<usize>::new(0) };
        let w = make_waker(&wc);
        var i: usize = 0;
        while (i < 100) {
            let cs = task::CancelScope::new();
            var op = tx1.reserve();
            var cx = task::Cx::with_scope(&w, cs.scope());
            if ((i % 7) == 0) {
                cs.cancel();
            }
            match op.poll(&mut cx) {
                .pending => {
                    // Retry or cancel via drop; sentinel not created yet.
                },
                .ready { value } => {
                    match move value {
                        ok(permit) => {
                            let s = new_sentinel(i as u64, rc1.clone());
                            match (move permit).send(move s) {
                                ok() => {},
                                err(e) => { discard move e; },
                            }
                        },
                        err(_) => {},
                    }
                },
            }
            i += 1;
        }
        return 0;
    });

    let p2 = thread::start(fn [move tx2, move rc2](): i32 {
        let wc = WakeCounter { count: Atomic<usize>::new(0) };
        let w = make_waker(&wc);
        var i: usize = 0;
        while (i < 100) {
            let s = new_sentinel((1000 + i) as u64, rc2.clone());
            var op = tx2.send(move s);
            var cx = task::Cx::from_waker(&w);
            match op.poll(&mut cx) {
                .pending => {
                    // Drops op and its owned Sentinel once.
                    rc2.get().observed.fetch_add_wrapping_explicit(1, .acq_rel);
                },
                .ready { value } => {
                    if let e = move value {
                        rc2.get().observed.fetch_add_wrapping_explicit(1, .acq_rel);
                        discard move e;
                    } else {
                        rc2.get().observed.fetch_add_wrapping_explicit(1, .acq_rel);
                    }
                },
            }
            i += 1;
        }
        return 0;
    });

    let consumer = thread::start(fn [move rx, move rc_rx](): i32 {
        var got: usize = 0;
        while (got < 40) {
            match rx.try_recv() {
                ok(s) => {
                    got += 1;
                    discard move s;
                },
                err(e) => {
                    match e {
                        .disconnected => { break; },
                        .empty => { thread::yield_now(); },
                    }
                },
            }
        }
        // Close receiver early while producers race!
        discard move rx;
        discard move rc_rx;
        return 0;
    });

    discard (move p1).join();
    discard (move p2).join();
    discard (move consumer).join();
    discard total_sent;

    // Every created sentinel in race_counters must be dropped exactly once (zero leaks, zero double-drops).
    let rc_created = race_counters.get().created.load_explicit(.acquire);
    let rc_obs = race_counters.get().observed.load_explicit(.acquire);
    let rc_drops = race_counters.get().drops.load_explicit(.acquire);
    if (rc_obs != 100) {
        return 31;
    }
    if (rc_drops != rc_created) {
        return 32;
    }

    return 0;
}
"""


WAIT_SOURCE = """module s11_wait;
import std::atomic::Atomic;
import std::context::CancelSource;
import std::context::Context;
import std::sync::arc::AtomicShared;
import std::sync::wait::WaitableWord;
import std::thread;
import std::time::duration::Duration;

fn main(): i32 {
    let w = AtomicShared<WaitableWord>::new(WaitableWord::new(10));
    let wp = w.get();

    // 1. Atomic operations.
    if (wp.load(.acquire) != 10) {
        return 1;
    }
    wp.store(20, .release);
    if (wp.fetch_add(5, .acq_rel) != 20) {
        return 2;
    }
    if (wp.fetch_sub(3, .seq_cst) != 25) {
        return 3;
    }
    if (wp.load(.relaxed) != 22) {
        return 4;
    }
    match wp.compare_exchange(99, 100, .acq_rel, .acquire) {
        ok(_) => { return 5; },
        err(cur) => {
            if (cur != 22) {
                return 6;
            }
        },
    }
    match wp.compare_exchange(22, 0, .acq_rel, .acquire) {
        ok(old) => {
            if (old != 22) {
                return 7;
            }
        },
        err(_) => { return 8; },
    }

    // 2. Immediate return when value already changed.
    wp.wait_while_equal(99);
    if (!wp.wait_while_equal_timeout(99, Duration::from_millis(50))) {
        return 9;
    }
    let none_ctx = Context::none();
    if (!wp.wait_while_equal_ctx(99, &none_ctx)) {
        return 10;
    }

    // 3. Timeout expiry when value stays equal.
    if (wp.wait_while_equal_timeout(0, Duration::from_millis(25))) {
        return 11;
    }

    // 4. Already-cancelled Context returns false immediately.
    let done_src = CancelSource::new();
    let done_ctx = done_src.context();
    done_src.cancel();
    if (wp.wait_while_equal_ctx(0, &done_ctx)) {
        return 12;
    }

    // 5. Deadline-expired Context returns false.
    let deadline_ctx = Context::timeout(Duration::from_millis(25));
    if (wp.wait_while_equal_ctx(0, &deadline_ctx)) {
        return 13;
    }

    // 6. Live Context cancelled from another thread wakes wait_while_equal_ctx.
    let src = CancelSource::new();
    let ctx = src.context();
    let w_cancel = w.clone();
    let canceller = thread::start(fn [move src, move w_cancel](): i32 {
        thread::sleep(Duration::from_millis(20));
        src.cancel();
        discard move w_cancel;
        return 0;
    });
    if (wp.wait_while_equal_ctx(0, &ctx)) {
        return 14;
    }
    discard (move canceller).join();

    // 7. notify_one wakes waiter after value change.
    let w_one = w.clone();
    let setter = thread::start(fn [move w_one](): i32 {
        thread::sleep(Duration::from_millis(15));
        w_one.get().store(7, .release);
        w_one.get().notify_one();
        return 0;
    });
    if (!wp.wait_while_equal_timeout(0, Duration::from_secs(2))) {
        return 15;
    }
    discard (move setter).join();
    if (wp.load(.acquire) != 7) {
        return 16;
    }

    // 8. notify_all wakes multiple waiting threads.
    wp.store(0, .release);
    let woken = AtomicShared<Atomic<usize>>::new(Atomic<usize>::new(0));
    let wa = w.clone();
    let wb = w.clone();
    let wc = w.clone();
    let ka = woken.clone();
    let kb = woken.clone();
    let kc = woken.clone();
    let t1 = thread::start(fn [move wa, move ka](): i32 {
        wa.get().wait_while_equal(0);
        ka.get().fetch_add_wrapping_explicit(1, .acq_rel);
        return 0;
    });
    let t2 = thread::start(fn [move wb, move kb](): i32 {
        wb.get().wait_while_equal(0);
        kb.get().fetch_add_wrapping_explicit(1, .acq_rel);
        return 0;
    });
    let t3 = thread::start(fn [move wc, move kc](): i32 {
        wc.get().wait_while_equal(0);
        kc.get().fetch_add_wrapping_explicit(1, .acq_rel);
        return 0;
    });
    thread::sleep(Duration::from_millis(20));
    wp.store(42, .release);
    wp.notify_all();
    discard (move t1).join();
    discard (move t2).join();
    discard (move t3).join();
    if (woken.get().load_explicit(.acquire) != 3) {
        return 17;
    }

    return 0;
}
"""


BLOCKING_SOURCE = """module s11_blocking;
import std::atomic::Atomic;
import std::sync::arc::AtomicShared;
import std::sync::wait::WaitableWord;
import std::task::blocking::BlockingError;
import std::task::blocking::Pool;
import std::task::blocking::PoolConfig;
import std::task;
import std::time::duration::Duration;

fn is_busy(e: BlockingError): bool {
    return match e {
        .busy => true,
        .closed => false,
        .cancelled => false,
    };
}

fn main(): i32 {
    let cfg = PoolConfig {
        max_threads: 1,
        max_pending: 2,
        idle_timeout: Duration::from_secs(5),
    };
    let pool = Pool::with_config(cfg);
    if (pool.max_threads() != 1 || pool.max_pending() != 2) {
        return 1;
    }

    let entered = AtomicShared<WaitableWord>::new(WaitableWord::new(0));
    let gate = AtomicShared<WaitableWord>::new(WaitableWord::new(0));
    let e_worker = entered.clone();
    let g_worker = gate.clone();

    // Job 0 occupies the single worker thread.
    var op0 = match pool.try_run<i32>(fn [move e_worker, move g_worker](): i32 {
        e_worker.get().store(1, .release);
        e_worker.get().notify_all();
        g_worker.get().wait_while_equal(0);
        return 100;
    }) {
        ok(op) => move op,
        err(_) => { return 2; },
    };

    // Wait until worker is actively running job 0 so pending queue is empty.
    entered.get().wait_while_equal(0);

    // Jobs 1 and 2 fill pending queue up to max_pending (2).
    var op1 = match pool.try_run<i32>(fn(): i32 { return 101; }) {
        ok(op) => move op,
        err(_) => { return 3; },
    };
    var op2 = match pool.try_run<i32>(fn(): i32 { return 102; }) {
        ok(op) => move op,
        err(_) => { return 4; },
    };
    if (pool.pending_len() != 2) {
        return 5;
    }

    // Job 3 MUST be rejected immediately with .busy without blocking.
    match pool.try_run<i32>(fn(): i32 { return 103; }) {
        ok(_) => { return 6; },
        err(e) => {
            if (!is_busy(e)) {
                return 7;
            }
        },
    }

    // Release worker gate and drain all 3 jobs.
    gate.get().store(1, .release);
    gate.get().notify_all();

    let r0 = task::block_on(move op0);
    let r1 = task::block_on(move op1);
    let r2 = task::block_on(move op2);
    if (r0 != 100 || r1 != 101 || r2 != 102) {
        return 8;
    }
    if (pool.pending_len() != 0) {
        return 9;
    }

    // Admission resumes cleanly after draining.
    var op4 = match pool.try_run<i32>(fn(): i32 { return 104; }) {
        ok(op) => move op,
        err(_) => { return 10; },
    };
    if (task::block_on(move op4) != 104) {
        return 11;
    }

    // Legacy Pool::new + run remains compatible.
    let legacy = Pool::new(2);
    let r_leg = task::block_on(legacy.run<i32>(fn(): i32 { return 77; }));
    if (r_leg != 77) {
        return 12;
    }

    return 0;
}
"""


CASES = [
    ("semaphore", SEMAPHORE_SOURCE),
    ("channel", CHANNEL_SOURCE),
    ("waitable_word", WAIT_SOURCE),
    ("blocking_pool", BLOCKING_SOURCE),
]


def main(agni: Path) -> None:
    env = dict(os.environ, AGNI_DAEMON="off")
    with tempfile.TemporaryDirectory(prefix="agni_m3_s11_") as directory:
        root = Path(directory)
        for name, source_text in CASES:
            src = root / f"{name}.agni"
            exe = root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source_text, encoding="utf-8")
            subprocess.run(
                [str(agni), "build", str(src), "-o", str(exe)],
                cwd=root,
                check=True,
                timeout=240,
                env=env,
            )
            res = subprocess.run([str(exe)], cwd=root, timeout=60)
            if res.returncode != 0:
                raise SystemExit(f"M3-S11 case '{name}' failed with exit code {res.returncode}")
    print("M3-S11 concurrency tests passed: semaphore, channel, waitable_word, blocking_pool")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())

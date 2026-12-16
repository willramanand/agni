"""L10.2 tests: parking task::block_on, block_on_spin, block_on_with, unsupported leaves, freestanding linkage."""

import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class L102BlockOnTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_2-")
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

    def build_and_run(self, source, expected_exit=0):
        src = self.root / "main.agni"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
        return run

    def test_p11_500ms_park_polls_and_cpu_time(self):
        run = self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::io::stdio;
import std::memory;
import std::string::String;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::task::timer;
import std::thread;
import std::time::Duration;
import std::time::Instant;

@target::os("windows")
extern C fn GetCurrentThread(): usize;
@target::os("windows")
extern C fn GetThreadTimes(
    thread: usize,
    creation: u64*,
    exit: u64*,
    kernel: u64*,
    user: u64*
): i32;

@target::family("posix")
extern C fn clock_gettime(clock_id: c_int, tp: i64*): c_int;

fn current_thread_cpu_nanos(): u64 {
    @target::os("windows") {
        var c: u64 = 0;
        var e: u64 = 0;
        var k: u64 = 0;
        var u: u64 = 0;
        unsafe {
            discard GetThreadTimes(GetCurrentThread(), &raw mut c, &raw mut e, &raw mut k, &raw mut u);
        }
        return (k + u) * 100;
    }
    @target::family("posix") {
        var clk: c_int = 3; // Linux CLOCK_THREAD_CPUTIME_ID
        @target::os("macos") {
            clk = 16; // macOS CLOCK_THREAD_CPUTIME_ID
        }
        var ts: i64[2] = [0, 0];
        var rc: c_int = -1;
        unsafe {
            rc = clock_gettime(clk, &raw mut ts[0]);
        }
        if (rc != 0 || ts[0] < 0 || ts[1] < 0) {
            return 0;
        }
        return (ts[0] as u64) * 1000000000 + (ts[1] as u64);
    }
}

struct RemoteState {
    ready: Atomic<bool>;
    has_waker: Atomic<bool>;
    mu_ready: Mutex<Waker?>;
}

struct P11Op impl Operation {
    st: AtomicShared<RemoteState>;
    polls: AtomicShared<Atomic<u32>>;
}
type P11Op.Output = u32;

fn P11Op.poll(self: &mut Self, cx: &mut Cx): Poll<u32> {
    let count = self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel) + 1;
    let inner = self.st.get();
    if (inner.ready.load_explicit(.acquire)) {
        return Poll<u32>.ready { value: count };
    }
    if (!inner.has_waker.load_explicit(.acquire)) {
        var g = inner.mu_ready.lock();
        *g.get_mut() = cx.waker().clone();
        inner.has_waker.store_explicit(true, .release);
    }
    if (inner.ready.load_explicit(.acquire)) {
        return Poll<u32>.ready { value: count };
    }
    return Poll<u32>.pending;
}

fn push_u64(out: &mut ArrayList<u8>, v: u64) {
    if (v == 0) {
        out.push(48);
        return;
    }
    var rev = ArrayList<u8>.new();
    var n = v;
    while (n > 0) {
        let d = (n % 10) as u8;
        rev.push(48 + d);
        n = n / 10;
    }
    var i = rev.len();
    while (i > 0) {
        i -= 1;
        out.push(rev[i]);
    }
}

fn push_ascii(out: &mut ArrayList<u8>, s: std::string::StringView) {
    out.extend_from_slice(s.bytes());
}

fn main(): i32 {
    let polls_ctr = AtomicShared.new(Atomic<u32>.new(0));
    let st = AtomicShared.new(RemoteState {
        ready: Atomic.new(false),
        has_waker: Atomic.new(false),
        mu_ready: Mutex.new(null),
    });

    // Wait until armed then sleep 500 ms and wake
    let st_child = st.clone();
    let child = thread::start(fn [move st_child](): i32 {
        let inner = st_child.get();
        while (!inner.has_waker.load_explicit(.acquire)) {
            thread::sleep(Duration.from_millis(1));
        }
        thread::sleep(Duration.from_millis(500));
        inner.ready.store_explicit(true, .release);
        var w_opt: Waker? = null;
        {
            var g = inner.mu_ready.lock();
            w_opt = memory::replace(g.get_mut(), null);
        }
        if let w = move w_opt {
            w.wake();
        }
        return 0;
    });

    let t0 = Instant.now();
    let cpu0 = current_thread_cpu_nanos();
    let final_polls = task::block_on(P11Op { st: st.clone(), polls: polls_ctr.clone() });
    let cpu1 = current_thread_cpu_nanos();
    let wall_ms = t0.elapsed().as_millis();
    discard (move child).join();

    let cpu_ms = (cpu1 - cpu0) / 1000000;
    var s1 = ArrayList<u8>.new();
    push_ascii(&mut s1, "POLLS=");
    push_u64(&mut s1, final_polls as u64);
    push_ascii(&mut s1, " WALL_MS=");
    push_u64(&mut s1, wall_ms);
    push_ascii(&mut s1, " CPU_MS=");
    push_u64(&mut s1, cpu_ms);
    push_ascii(&mut s1, "\\n");
    discard stdio::stdout().write(s1.as_slice());

    if (final_polls > 3) { return 1; }
    if (wall_ms < 450) { return 2; }
    if (cpu_ms > 50) { return 3; }

    // Also check timed timer::sleep(200 ms) parks cleanly
    let ts0 = Instant.now();
    let scpu0 = current_thread_cpu_nanos();
    if (task::block_on(timer::sleep(Duration.from_millis(200))) != null) {
        return 4;
    }
    let scpu1 = current_thread_cpu_nanos();
    let swall = ts0.elapsed().as_millis();
    let scpu_ms = (scpu1 - scpu0) / 1000000;
    var s2 = ArrayList<u8>.new();
    push_ascii(&mut s2, "SLEEP_WALL_MS=");
    push_u64(&mut s2, swall);
    push_ascii(&mut s2, " SLEEP_CPU_MS=");
    push_u64(&mut s2, scpu_ms);
    push_ascii(&mut s2, "\\n");
    discard stdio::stdout().write(s2.as_slice());
    if (swall < 180 || scpu_ms > 50) { return 5; }

    return 0;
}
""",
            expected_exit=0,
        )
        print(run.stdout.strip())

    def test_stale_wake_pre_wake_spin_and_custom_park(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::memory;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Park;
import std::task::Poll;
import std::task::Waker;
import std::task::WakerVtable;
import std::thread;
import std::time::Duration;

// 1. Pre-park wake (already woken during poll 1, wakes immediately on poll 2)
struct PreWakeOp impl Operation {
    polls: u32;
}
type PreWakeOp.Output = u32;
fn PreWakeOp.poll(self: &mut Self, cx: &mut Cx): Poll<u32> {
    self.polls += 1;
    if (self.polls >= 2) {
        return Poll<u32>.ready { value: self.polls };
    }
    cx.waker().wake();
    return Poll<u32>.pending;
}

// 2. Capture waker and return immediately so wake() happens STALE after block_on returned
struct CaptureWakerOp impl Operation {
    slot: AtomicShared<Mutex<Waker?>>;
}
type CaptureWakerOp.Output = i32;
fn CaptureWakerOp.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    let mut_g = self.slot.get();
    var g = mut_g.lock();
    *g.get_mut() = cx.waker().clone();
    return Poll<i32>.ready { value: 77 };
}

// 3. Spin op for block_on_spin
struct SpinOp impl Operation {
    polls: u32;
}
type SpinOp.Output = u32;
fn SpinOp.poll(self: &mut Self, _cx: &mut Cx): Poll<u32> {
    self.polls += 1;
    if (self.polls >= 5) {
        return Poll<u32>.ready { value: self.polls };
    }
    return Poll<u32>.pending;
}

// 4. Custom Park for block_on_with
static CP_WAKE_COUNT: Atomic<u32> = Atomic.new(0);
static CP_NOTIFY: Atomic<bool> = Atomic.new(false);

fn cp_wake(_d: usize) {
    CP_NOTIFY.store_explicit(true, .release);
    discard CP_WAKE_COUNT.fetch_add_wrapping(1);
}
fn cp_clone(d: usize): usize { return d; }
fn cp_release(_d: usize) {}

struct CustomPark impl Park {
    parks: u32;
}
fn CustomPark.waker(self: &mut Self): Waker {
    var w = Waker.noop();
    unsafe {
        w = Waker.from_raw(1, WakerVtable { wake: cp_wake, clone: cp_clone, release: cp_release });
    }
    return w;
}
fn CustomPark.park(self: &mut Self) {
    self.parks += 1;
    // Simulate custom park waking on signal
    while (!CP_NOTIFY.load_explicit(.acquire)) {
        thread::sleep(Duration.from_millis(1));
    }
    CP_NOTIFY.store_explicit(false, .release);
}

struct ParkChildOp impl Operation {
    ready: AtomicShared<Atomic<bool>>;
    armed: AtomicShared<Atomic<bool>>;
    waker_mu: AtomicShared<Mutex<Waker?>>;
    polls: u32;
}
type ParkChildOp.Output = u32;
fn ParkChildOp.poll(self: &mut Self, cx: &mut Cx): Poll<u32> {
    self.polls += 1;
    if (self.ready.get().load_explicit(.acquire)) {
        return Poll<u32>.ready { value: self.polls };
    }
    if (!self.armed.get().load_explicit(.acquire)) {
        var g = self.waker_mu.get().lock();
        *g.get_mut() = cx.waker().clone();
        self.armed.get().store_explicit(true, .release);
    }
    return Poll<u32>.pending;
}

fn main(): i32 {
    // Pre-wake
    if (task::block_on(PreWakeOp { polls: 0 }) != 2) { return 1; }

    // Stale wake after block_on returns AND across slot reuse
    let cap_slot = AtomicShared.new(Mutex<Waker?>.new(null));
    if (task::block_on(CaptureWakerOp { slot: cap_slot.clone() }) != 77) { return 2; }
    var stale: Waker? = null;
    {
        var g = cap_slot.get().lock();
        stale = memory::replace(g.get_mut(), null);
    }
    if let sw = &stale {
        sw.wake();
    } else {
        return 3;
    }
    // Reuse slots 150 times and call stale waker repeatedly on another thread during a real wait
    var i: u32 = 0;
    while (i < 150) {
        if (task::block_on(PreWakeOp { polls: 0 }) != 2) { return 4; }
        if let sw = &stale {
            sw.wake();
        }
        i += 1;
    }
    discard move stale;

    // Explicit spin
    if (task::block_on_spin(SpinOp { polls: 0 }) != 5) { return 5; }

    // Custom Park via block_on_with
    let rdy = AtomicShared.new(Atomic<bool>.new(false));
    let arm = AtomicShared.new(Atomic<bool>.new(false));
    let wm = AtomicShared.new(Mutex<Waker?>.new(null));
    let r2 = rdy.clone();
    let a2 = arm.clone();
    let w2 = wm.clone();
    let child = thread::start(fn [move r2, move a2, move w2](): i32 {
        while (!a2.get().load_explicit(.acquire)) {
            thread::sleep(Duration.from_millis(1));
        }
        thread::sleep(Duration.from_millis(20));
        r2.get().store_explicit(true, .release);
        var wo: Waker? = null;
        {
            var g = w2.get().lock();
            wo = memory::replace(g.get_mut(), null);
        }
        if let w = move wo { w.wake(); }
        return 0;
    });
    var parker = CustomPark { parks: 0 };
    let res = task::block_on_with(&mut parker, ParkChildOp { ready: move rdy, armed: move arm, waker_mu: move wm, polls: 0 });
    discard (move child).join();
    if (res != 2 || parker.parks != 1 || CP_WAKE_COUNT.load() != 1) { return 6; }

    return 0;
}
""",
            expected_exit=0,
        )

    def test_unsupported_leaves_without_blocking(self):
        watch_dir = self.root / "watch"
        watch_dir.mkdir()
        watch_dir_lit = str(watch_dir).replace("\\", "\\\\")
        # Command.new takes a literal path and does not search PATH on POSIX.
        sleep = shutil.which("sleep") if os.name != "nt" else ""
        self.assertIsNotNone(sleep, "the POSIX process test requires sleep")
        sleep_lit = sleep.replace("\\", "\\\\").replace('"', '\"')
        self.build_and_run(
            f"""module main;
import std::fs::Watcher;
import std::fs::WatchOptions;
import std::io;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::udp::UdpOptions;
import std::net::udp::UdpSocket;
import std::os::SignalListener;
import std::process::Command;
import std::task;
import std::task::timer;
import std::time::Duration;
import std::time::Instant;

fn is_unsupported(k: io::ErrorKind): bool {{
    match k {{
        .unsupported => {{ return true; }},
        _ => {{ return false; }},
    }}
}}

fn main(): i32 {{
    let t0 = Instant.now();

    // 1. Sleep under block_on_spin (no timer hook) -> immediate .unsupported
    if let err_sleep = task::block_on_spin(timer::sleep(Duration.from_secs(5))) {{
        if (!is_unsupported(err_sleep.kind)) {{ return 1; }}
    }} else {{
        return 2;
    }}

    // 2. TcpListener.readable under block_on (no I/O reactor) -> immediate .unsupported
    let addr = SocketAddr.v4(127, 0, 0, 1, 0);
    var lst = match TcpListener.bind(addr) {{ ok(l) => move l, err(_) => {{ return 3; }} }};
    if let err_tcp = task::block_on(lst.readable()) {{
        if (!is_unsupported(err_tcp.kind)) {{ return 4; }}
    }} else {{
        return 5;
    }}

    // 3. UdpSocket.readable under block_on -> immediate .unsupported
    var udp = match UdpSocket.bind(SocketAddr.v4(127, 0, 0, 1, 0), UdpOptions.default()) {{ ok(u) => move u, err(_) => {{ return 6; }} }};
    if let err_udp = task::block_on(udp.readable()) {{
        if (!is_unsupported(err_udp.kind)) {{ return 7; }}
    }} else {{
        return 8;
    }}

    // 4. Watcher.changed under block_on -> immediate .unsupported
    var watcher = match Watcher.new("{watch_dir_lit}", WatchOptions.new()) {{ ok(w) => move w, err(_) => {{ return 9; }} }};
    match task::block_on(watcher.changed()) {{
        .error {{ error }} => {{
            if (!is_unsupported(error.kind)) {{ return 10; }}
        }},
        _ => {{ return 11; }},
    }}

    // 5. SignalListener.next under block_on -> immediate .unsupported
    match SignalListener.listen() {{
        ok(s) => {{
            var sig = move s;
            match task::block_on(sig.next()) {{
                .error {{ error }} => {{
                    if (!is_unsupported(error.kind)) {{ return 12; }}
                }},
                _ => {{ return 13; }},
            }}
        }},
        err(_) => {{}},
    }}

    // 6. Child.exited on long-lived child returns immediate .unsupported (never blocks synchronously)
    @target::os("windows") {{
        match Command.new("C:\\\\Windows\\\\System32\\\\PING.EXE").arg("-n").arg("6").arg("127.0.0.1").start() {{
            ok(proc) => {{
                var ch = move proc;
                match task::block_on(ch.exited()) {{
                    .error {{ error }} => {{
                        if (!is_unsupported(error.kind)) {{ return 14; }}
                    }},
                    .exited {{ status: _ }} => {{ return 15; }},
                }}
                discard ch.kill();
                discard ch.wait();
            }},
            err(_) => {{ return 16; }},
        }}
    }}
    @target::family("posix") {{
        match Command.new("{sleep_lit}").arg("5").start() {{
            ok(proc) => {{
                var ch = move proc;
                match task::block_on(ch.exited()) {{
                    .error {{ error }} => {{
                        if (!is_unsupported(error.kind)) {{ return 14; }}
                    }},
                    .exited {{ status: _ }} => {{ return 15; }},
                }}
                discard ch.kill();
                discard ch.wait();
            }},
            err(_) => {{ return 16; }},
        }}
    }}

    // Everything returned quickly without blocking on the 5s Sleep or sockets/watcher/signal
    if (t0.elapsed() > Duration.from_secs(3)) {{ return 16; }}
    return 0;
}}
""",
            expected_exit=0,
        )

    def test_freestanding_spin_and_with_ir_omits_reactor_and_threads(self):
        src = self.root / "spin_only.agni"
        ll = self.root / "spin_only.ll"
        exe = self.root / ("spin_only.exe" if os.name == "nt" else "spin_only")
        source = """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

struct ReadyOp impl Operation { n: u32; }
type ReadyOp.Output = u32;
fn ReadyOp.poll(self: &mut Self, _cx: &mut Cx): Poll<u32> {
    self.n += 1;
    if (self.n >= 3) { return Poll<u32>.ready { value: self.n }; }
    return Poll<u32>.pending;
}

fn main(): i32 {
    return (task::block_on_spin(ReadyOp { n: 0 }) - 3) as i32;
}
"""
        src.write_text(source, encoding="utf-8")
        cache_ll = self.root / "cache-ll"
        res = self.invoke("build", str(src), "--backend=llvm", "--emit-llvm", "-o", str(exe), "--cache-root", str(cache_ll))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))
        ll_files = list(cache_ll.rglob("*.ll"))
        self.assertTrue(ll_files, "expected --emit-llvm output")
        if ll_files:
            all_ir = [(p, p.read_text(encoding="utf-8", errors="replace")) for p in ll_files]
            self.assertFalse(any("crux_std_task_reactor" in ir or "crux_fn_std.task.reactor" in ir for _, ir in all_ir))
            self.assertFalse(any("crux_fn_std.thread$" in ir for _, ir in all_ir))
            spin_irs = [ir for _, ir in all_ir if "block_on_spin" in ir]
            self.assertTrue(spin_irs, "expected IR instantiating block_on_spin")
            for ir in spin_irs:
                self.assertNotIn("WaitOnAddress", ir)
                self.assertNotIn("WakeByAddressSingle", ir)
                self.assertNotIn("futex_park_wait", ir)
                self.assertNotIn("futex_park_wake", ir)

    def test_overflow_past_128_concurrent_block_on(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::memory;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::thread;
import std::time::Duration;

struct SharedWait {
    ready: Atomic<bool>;
    waker: Mutex<Waker?>;
}

struct OverflowOp impl Operation {
    st: AtomicShared<SharedWait>;
    parked: AtomicShared<Atomic<u32>>;
    armed: bool;
}
type OverflowOp.Output = u32;

fn OverflowOp.poll(self: &mut Self, cx: &mut Cx): Poll<u32> {
    let s = self.st.get();
    if (s.ready.load_explicit(.acquire)) {
        return Poll<u32>.ready { value: 1 };
    }
    if (!self.armed) {
        self.armed = true;
        {
            var g = s.waker.lock();
            *g.get_mut() = cx.waker().clone();
        }
        discard self.parked.get().fetch_add_wrapping_explicit(1, .acq_rel);
    }
    return Poll<u32>.pending;
}

fn main(): i32 {
    let n: usize = 132;
    let parked = AtomicShared.new(Atomic<u32>.new(0));
    var states = ArrayList<AtomicShared<SharedWait>>.new();
    var handles = ArrayList<thread::JoinHandle<u32>>.new();

    var i: usize = 0;
    while (i < n) {
        let st = AtomicShared.new(SharedWait {
            ready: Atomic.new(false),
            waker: Mutex.new(null),
        });
        let st_c = st.clone();
        let p_c = parked.clone();
        states.push(move st);
        let h = thread::start(fn [move st_c, move p_c](): u32 {
            return task::block_on(OverflowOp { st: move st_c, parked: move p_c, armed: false });
        });
        handles.push(move h);
        i += 1;
    }

    while (parked.get().load_explicit(.acquire) < (n as u32)) {
        thread::sleep(Duration.from_millis(1));
    }
    thread::sleep(Duration.from_millis(10));

    // Wake all 132 (including heap overflow slots >= 128) and also keep a stale clone from the last one
    var stale: Waker? = null;
    i = 0;
    while (i < n) {
        let st = states[i].get();
        st.ready.store_explicit(true, .release);
        var wo: Waker? = null;
        {
            var g = st.waker.lock();
            wo = memory::replace(g.get_mut(), null);
        }
        if let w = move wo {
            if (i + 1 == n) {
                stale = w.clone();
            }
            w.wake();
        }
        i += 1;
    }

    var sum: u32 = 0;
    while (!handles.is_empty()) {
        if let h = handles.pop() {
            sum += (move h).join();
        }
    }
    if (sum != (n as u32)) { return 1; }

    // Stale wake on freed-or-idle overflow slot after block_on exited must be safe no-op
    if let sw = &stale {
        sw.wake();
    }
    discard move stale;
    return 0;
}
""",
            expected_exit=0,
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()

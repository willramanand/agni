"""Async runtime, pinning, structured concurrency, cancellation, defer-await, and TLS close-notify integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_block_on() -> list[tuple[str, type[unittest.TestCase]]]:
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
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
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

struct P11Op: Operation {
    st: AtomicShared<RemoteState>;
    polls: AtomicShared<Atomic<u32>>;
}
type P11Op::Output = u32;

mut fn P11Op.poll(cx: &mut Cx): Poll<u32> {
    let count = self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel) + 1;
    let inner = self.st.get();
    if (inner.ready.load_explicit(.acquire)) {
        return Poll<u32>::ready { value: count };
    }
    if (!inner.has_waker.load_explicit(.acquire)) {
        var g = inner.mu_ready.lock();
        *g.get_mut() = cx.waker().clone();
        inner.has_waker.store_explicit(true, .release);
    }
    if (inner.ready.load_explicit(.acquire)) {
        return Poll<u32>::ready { value: count };
    }
    return Poll<u32>::pending;
}

fn push_u64(out: &mut ArrayList<u8>, v: u64) {
    if (v == 0) {
        out.push(48);
        return;
    }
    var rev = ArrayList<u8>::new();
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
    let polls_ctr = AtomicShared::new(Atomic<u32>::new(0));
    let st = AtomicShared::new(RemoteState {
        ready: Atomic::new(false),
        has_waker: Atomic::new(false),
        mu_ready: Mutex::new(null),
    });

    // Wait until armed then sleep 500 ms and wake
    let st_child = st.clone();
    let child = thread::start(fn [move st_child](): i32 {
        let inner = st_child.get();
        while (!inner.has_waker.load_explicit(.acquire)) {
            thread::sleep(Duration::from_millis(1));
        }
        thread::sleep(Duration::from_millis(500));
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

    let t0 = Instant::now();
    let cpu0 = current_thread_cpu_nanos();
    let final_polls = task::block_on(P11Op { st: st.clone(), polls: polls_ctr.clone() });
    let cpu1 = current_thread_cpu_nanos();
    let wall_ms = t0.elapsed().as_millis();
    discard (move child).join();

    let cpu_ms = (cpu1 - cpu0) / 1000000;
    var s1 = ArrayList<u8>::new();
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
    let ts0 = Instant::now();
    let scpu0 = current_thread_cpu_nanos();
    if (task::block_on(timer::sleep(Duration::from_millis(200))) != null) {
        return 4;
    }
    let scpu1 = current_thread_cpu_nanos();
    let swall = ts0.elapsed().as_millis();
    let scpu_ms = (scpu1 - scpu0) / 1000000;
    var s2 = ArrayList<u8>::new();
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
struct PreWakeOp: Operation {
    polls: u32;
}
type PreWakeOp::Output = u32;
mut fn PreWakeOp.poll(cx: &mut Cx): Poll<u32> {
    self.polls += 1;
    if (self.polls >= 2) {
        return Poll<u32>::ready { value: self.polls };
    }
    cx.waker().wake();
    return Poll<u32>::pending;
}

// 2. Capture waker and return immediately so wake() happens STALE after block_on returned
struct CaptureWakerOp: Operation {
    slot: AtomicShared<Mutex<Waker?>>;
}
type CaptureWakerOp::Output = i32;
mut fn CaptureWakerOp.poll(cx: &mut Cx): Poll<i32> {
    let mut_g = self.slot.get();
    var g = mut_g.lock();
    *g.get_mut() = cx.waker().clone();
    return Poll<i32>::ready { value: 77 };
}

// 3. Spin op for block_on_spin
struct SpinOp: Operation {
    polls: u32;
}
type SpinOp::Output = u32;
mut fn SpinOp.poll(_cx: &mut Cx): Poll<u32> {
    self.polls += 1;
    if (self.polls >= 5) {
        return Poll<u32>::ready { value: self.polls };
    }
    return Poll<u32>::pending;
}

// 4. Custom Park for block_on_with
static CP_WAKE_COUNT: Atomic<u32> = Atomic::new(0);
static CP_NOTIFY: Atomic<bool> = Atomic::new(false);

fn cp_wake(_d: usize) {
    CP_NOTIFY.store_explicit(true, .release);
    discard CP_WAKE_COUNT.fetch_add_wrapping(1);
}
fn cp_clone(d: usize): usize { return d; }
fn cp_release(_d: usize) {}

struct CustomPark: Park {
    parks: u32;
}
mut fn CustomPark.waker(): Waker {
    var w = Waker::noop();
    unsafe {
        w = Waker::from_raw(1, WakerVtable { wake: cp_wake, clone: cp_clone, release: cp_release });
    }
    return w;
}
mut fn CustomPark.park() {
    self.parks += 1;
    // Simulate custom park waking on signal
    while (!CP_NOTIFY.load_explicit(.acquire)) {
        thread::sleep(Duration::from_millis(1));
    }
    CP_NOTIFY.store_explicit(false, .release);
}

struct ParkChildOp: Operation {
    ready: AtomicShared<Atomic<bool>>;
    armed: AtomicShared<Atomic<bool>>;
    waker_mu: AtomicShared<Mutex<Waker?>>;
    polls: u32;
}
type ParkChildOp::Output = u32;
mut fn ParkChildOp.poll(cx: &mut Cx): Poll<u32> {
    self.polls += 1;
    if (self.ready.get().load_explicit(.acquire)) {
        return Poll<u32>::ready { value: self.polls };
    }
    if (!self.armed.get().load_explicit(.acquire)) {
        var g = self.waker_mu.get().lock();
        *g.get_mut() = cx.waker().clone();
        self.armed.get().store_explicit(true, .release);
    }
    return Poll<u32>::pending;
}

fn main(): i32 {
    // Pre-wake
    if (task::block_on(PreWakeOp { polls: 0 }) != 2) { return 1; }

    // Stale wake after block_on returns AND across slot reuse
    let cap_slot = AtomicShared::new(Mutex<Waker?>::new(null));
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
    let rdy = AtomicShared::new(Atomic<bool>::new(false));
    let arm = AtomicShared::new(Atomic<bool>::new(false));
    let wm = AtomicShared::new(Mutex<Waker?>::new(null));
    let r2 = rdy.clone();
    let a2 = arm.clone();
    let w2 = wm.clone();
    let child = thread::start(fn [move r2, move a2, move w2](): i32 {
        while (!a2.get().load_explicit(.acquire)) {
            thread::sleep(Duration::from_millis(1));
        }
        thread::sleep(Duration::from_millis(20));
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
        let t0 = Instant::now();

        // 1. Sleep under block_on_spin (no timer hook) -> immediate .unsupported
        if let err_sleep = task::block_on_spin(timer::sleep(Duration::from_secs(5))) {{
            if (!is_unsupported(err_sleep.kind)) {{ return 1; }}
        }} else {{
            return 2;
        }}

        // 2. TcpListener.readable under block_on (no I/O reactor) -> immediate .unsupported
        let addr = SocketAddr::v4(127, 0, 0, 1, 0);
        var lst = match TcpListener::bind(addr) {{ ok(l) => move l, err(_) => {{ return 3; }} }};
        if let err_tcp = task::block_on(lst.readable()) {{
            if (!is_unsupported(err_tcp.kind)) {{ return 4; }}
        }} else {{
            return 5;
        }}

        // 3. UdpSocket.readable under block_on -> immediate .unsupported
        var udp = match UdpSocket::bind(SocketAddr::v4(127, 0, 0, 1, 0), UdpOptions::default()) {{ ok(u) => move u, err(_) => {{ return 6; }} }};
        if let err_udp = task::block_on(udp.readable()) {{
            if (!is_unsupported(err_udp.kind)) {{ return 7; }}
        }} else {{
            return 8;
        }}

        // 4. Watcher.changed under block_on -> immediate .unsupported
        var watcher = match Watcher::new("{watch_dir_lit}", WatchOptions::new()) {{ ok(w) => move w, err(_) => {{ return 9; }} }};
        match task::block_on(watcher.changed()) {{
            .error {{ error }} => {{
                if (!is_unsupported(error.kind)) {{ return 10; }}
            }},
            _ => {{ return 11; }},
        }}

        // 5. SignalListener.next under block_on -> immediate .unsupported
        match SignalListener::listen() {{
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
            match Command::new("C:\\\\Windows\\\\System32\\\\PING.EXE").arg("-n").arg("6").arg("127.0.0.1").start() {{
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
            match Command::new("{sleep_lit}").arg("5").start() {{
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
        if (t0.elapsed() > Duration::from_secs(3)) {{ return 16; }}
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

struct ReadyOp: Operation { n: u32; }
type ReadyOp::Output = u32;
mut fn ReadyOp.poll(_cx: &mut Cx): Poll<u32> {
    self.n += 1;
    if (self.n >= 3) { return Poll<u32>::ready { value: self.n }; }
    return Poll<u32>::pending;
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
                self.assertFalse(any("crux_std_task_reactor" in ir or "agni_fn_std.task.reactor" in ir for _, ir in all_ir))
                self.assertFalse(any("agni_fn_std.thread$" in ir for _, ir in all_ir))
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

struct OverflowOp: Operation {
    st: AtomicShared<SharedWait>;
    parked: AtomicShared<Atomic<u32>>;
    armed: bool;
}
type OverflowOp::Output = u32;

mut fn OverflowOp.poll(cx: &mut Cx): Poll<u32> {
    let s = self.st.get();
    if (s.ready.load_explicit(.acquire)) {
        return Poll<u32>::ready { value: 1 };
    }
    if (!self.armed) {
        self.armed = true;
        {
            var g = s.waker.lock();
            *g.get_mut() = cx.waker().clone();
        }
        discard self.parked.get().fetch_add_wrapping_explicit(1, .acq_rel);
    }
    return Poll<u32>::pending;
}

fn main(): i32 {
    let n: usize = 132;
    let parked = AtomicShared::new(Atomic<u32>::new(0));
    var states = ArrayList<AtomicShared<SharedWait>>::new();
    var handles = ArrayList<thread::JoinHandle<u32>>::new();

    var i: usize = 0;
    while (i < n) {
        let st = AtomicShared::new(SharedWait {
            ready: Atomic::new(false),
            waker: Mutex::new(null),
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
        thread::sleep(Duration::from_millis(1));
    }
    thread::sleep(Duration::from_millis(10));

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

    return [("BlockOnTests", L102BlockOnTests)]


def _section_task_cx() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.3 tests: std::task::Cx rename, std::task::waker split, context::Context distinctness, cross-target stdlib checks."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STDLIB = ROOT / "stdlib" / "std"


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class L103TaskCxTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def build_and_run(self, source: str, expected_exit: int = 0):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
            return run

        def test_waker_split_delivery_and_cx_polling(self):
            self.build_and_run(
                """module main;
import std::atomic::Atomic;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::reactor::OsReactor;
import std::task::waker;
import std::task::waker::Waker;
import std::task::waker::WakerVtable;
import std::thread;

static WAKES: Atomic<u32> = Atomic::new(0);
static CLONES: Atomic<u32> = Atomic::new(0);
static RELEASES: Atomic<u32> = Atomic::new(0);

fn on_wake(data: usize) {
    discard WAKES.fetch_add_wrapping_explicit(data as u32, .acq_rel);
}
fn on_clone(data: usize): usize {
    discard CLONES.fetch_add_wrapping_explicit(1, .acq_rel);
    return data;
}
fn on_release(_data: usize) {
    discard RELEASES.fetch_add_wrapping_explicit(1, .acq_rel);
}

struct SplitOp: Operation {
    step: u32;
    held: waker::Waker?;
}
type SplitOp::Output = u32;

mut fn SplitOp.poll(cx: &mut Cx): Poll<u32> {
    self.step += 1;
    if (self.step == 1) {
        let cloned: task::Waker = cx.waker().clone();
        self.held = move cloned;
        cx.waker().wake();
        return Poll<u32>::pending;
    }
    self.held = null;
    return Poll<u32>::ready { value: self.step * 10 };
}

async fn double_poll(): u32 {
    return await SplitOp { step: 0, held: null };
}

struct GateOp: Operation {
    armed: bool;
}
type GateOp::Output = u32;

mut fn GateOp.poll(cx: &mut task::Cx): Poll<u32> {
    if (self.armed) {
        return Poll<u32>::ready { value: 7 };
    }
    self.armed = true;
    let w: Waker = cx.waker().clone();
    let t = thread::start(fn [move w](): i32 {
        w.wake();
        return 0;
    });
    discard (move t).join();
    return Poll<u32>::pending;
}

fn main(): i32 {
    {
        var raw = waker::Waker::noop();
        unsafe {
            raw = Waker::from_raw(
                3,
                WakerVtable { wake: on_wake, clone: on_clone, release: on_release }
            );
        }
        var op = SplitOp { step: 0, held: null };
        var cx = Cx::from_waker(&raw);
        match op.poll(&mut cx) {
            .pending => {},
            .ready { value: _ } => { return 1; }
        }
        match op.poll(&mut cx) {
            .ready { value } => {
                if (value != 20) { return 2; }
            }
            .pending => { return 3; }
        }
        if (WAKES.load_explicit(.acquire) != 3 || CLONES.load_explicit(.acquire) != 1 ||
            RELEASES.load_explicit(.acquire) != 1) {
            return 4;
        }
    }
    if (RELEASES.load_explicit(.acquire) != 2) {
        return 5;
    }
    if (task::block_on(double_poll()) != 20) {
        return 6;
    }
    match OsReactor::new() {
        ok(reactor) => {
            var r = move reactor;
            match r.block_on(GateOp { armed: false }) {
                ok(v) => {
                    if (v != 7) { return 7; }
                }
                err(_) => { return 8; }
            }
        }
        err(_) => { return 9; }
    }
    return 0;
}
""",
                expected_exit=0,
            )

        def test_cancellation_context_remains_distinct_from_task_cx(self):
            self.build_and_run(
                """module main;
import std::context::CancelSource;
import std::context::Context;
import std::context::Reason;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

struct CheckBoth: Operation {
    ctx: Context;
    stage: u32;
}
type CheckBoth::Output = bool;

fn inspect_cancel(ctx: &Context, _cx: &Cx): bool {
    return ctx.is_done();
}

mut fn CheckBoth.poll(cx: &mut Cx): Poll<bool> {
    if (inspect_cancel(&self.ctx, cx)) {
        if let r = self.ctx.reason() {
            return Poll<bool>::ready { value: r == Reason::cancelled };
        }
        return Poll<bool>::ready { value: false };
    }
    self.stage += 1;
    cx.waker().wake();
    return Poll<bool>::pending;
}

fn main(): i32 {
    let src = CancelSource::new();
    let ctx = src.context();
    src.cancel();
    var op = CheckBoth { ctx: move ctx, stage: 0 };
    if (!task::block_on(move op)) {
        return 1;
    }
    return 0;
}
""",
                expected_exit=0,
            )

            # Negative test: std::context::Context is rejected where task::Cx is required, and vice versa.
            bad = self.root / "bad_mismatch.agni"
            bad.write_text(
                """module main;
import std::context::Context;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

struct Bad: Operation {}
type Bad::Output = u32;
mut fn Bad.poll(_cx: &mut Context): Poll<u32> {
    return Poll<u32>::ready { value: 0 };
}
fn main(): i32 { return 0; }
""",
                encoding="utf-8",
            )
            res = self.invoke("check", "-j", "1", str(bad), "--cache-root", str(self.root / "cache"))
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))

            old_name = self.root / "old_name.agni"
            old_name.write_text(
                """module main;
import std::task::Context;
fn main(): i32 { return 0; }
""",
                encoding="utf-8",
            )
            old_res = self.invoke("check", "-j", "1", str(old_name), "--cache-root", str(self.root / "cache"))
            self.assertNotEqual(old_res.returncode, 0, (old_res.stdout, old_res.stderr))

        def test_stdlib_checks_across_windows_and_linux(self):
            modules = [
                STDLIB / "task.agni",
                STDLIB / "task" / "waker.agni",
                STDLIB / "task" / "poll.agni",
                STDLIB / "task" / "reactor.agni",
                STDLIB / "task" / "local.agni",
                STDLIB / "task" / "timer.agni",
                STDLIB / "context.agni",
                STDLIB / "net" / "async_tcp.agni",
                STDLIB / "net" / "async_tls.agni",
            ]
            for target in ("windows-x64", "linux-x64"):
                cache_dir = self.root / f"std-cache-{target}"
                env = dict(self.env, AGNI_STD_CACHE=str(cache_dir))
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

    return [("TaskCxTests", L103TaskCxTests)]


def _section_pin_parser() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.4 Part 2a tests: contextual `pin` parameter syntax, rejections, formatter, and doc signature."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_bin(name: str) -> Path:
        exe = f"{name}.exe" if os.name == "nt" else name
        cand = get_compiler().parent / exe
        if cand.is_file():
            return cand.resolve()
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / exe).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    CLI = _default_bin("agni")


    class L104PinParserTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_4_pin-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_FMT_ENGINE="cxx",
            )

        def check_ok(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = subprocess.run(
                [
                    str(CLI),
                    "check",
                    "-j",
                    "1",
                    str(src),
                    "--format",
                    "json",
                    "--cache-root",
                    str(self.root / "cache"),
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            return json.loads(res.stdout)

        def check_reject(self, name: str, source: str, expected_code: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = subprocess.run(
                [
                    str(CLI),
                    "check",
                    "-j",
                    "1",
                    str(src),
                    "--format",
                    "json",
                    "--cache-root",
                    str(self.root / "cache"),
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertIn(expected_code, codes, (name, report))
            return report

        def test_valid_pin_parameter_forms(self):
            src = """module pin_valid;

struct Task<T> {
    value: T;
}

struct Op {
    count: i32;
}

pub interface OperationStep {
    fn poll(pin self: &mut Self): i32;
}

pub struct ConcreteOp: OperationStep {
    count: i32;
}

pub fn ConcreteOp.poll(pin self: &mut Self): i32 {
    self.count += 1;
    return self.count;
}

pub struct InheritOp: OperationStep {
    count: i32;
}

pub mut fn InheritOp.poll(): i32 {
    self.count += 2;
    return self.count;
}

pub struct RebindOp {
    count: i32;
}

pub fn RebindOp.step_pin_var(pin var self: &mut Self): i32 {
    self.count += 1;
    return self.count;
}

pub fn RebindOp.step_var_pin(var pin self: &mut Self): i32 {
    self.count += 1;
    return self.count;
}

pub fn drive(
    pin slot: &mut Task<i32>,
    pin var second: &mut Op,
    var pin third: &mut Op,
): i32 {
    let cb = fn(pin x: &mut Op): i32 => x.count;
    return slot.value + cb(second) + third.count;
}

fn main(): i32 {
    return 0;
}
"""
            self.check_ok("valid_pin", src)

        def test_contextual_pin_identifiers_preserved(self):
            src = """module pin_contextual;

struct Op {
    value: i32;
}

struct PinBox {
    pin: i32;
}

pub fn pin(pin: i32): i32 {
    let local = pin;
    return local;
}

pub fn var_pin(var pin: i32): i32 {
    pin += 1;
    return pin;
}

pub fn pin_named_param(pin pin: &mut Op): i32 {
    return pin.value;
}

pub fn pin_var_named_param(pin var pin: &mut Op): i32 {
    return pin.value;
}

pub fn var_pin_named_param(var pin pin: &mut Op): i32 {
    return pin.value;
}

fn main(): i32 {
    let call_pin = pin(10);
    let pin = call_pin;
    var next_pin = pin;
    let b = PinBox { pin: next_pin };
    next_pin += b.pin;
    return var_pin(next_pin);
}
"""
            self.check_ok("contextual_pin", src)

        def test_invalid_pin_parameter_forms_rejected(self):
            cases = [
                ("non_mut_val", "module m;\nfn f(pin x: i32): void {}\n", "E0211"),
                ("non_mut_ref", "module m;\nstruct Op { v: i32; }\nfn f(pin x: &Op): void {}\n", "E0211"),
                ("non_mut_own", "module m;\nstruct Op { v: i32; }\nfn f(pin x: own Op): void {}\n", "E0211"),
                ("non_mut_tuple", "module m;\nfn f(pin x: (i32, i32)): void {}\n", "E0211"),
                ("non_mut_fn", "module m;\nfn f(pin x: fn(): void): void {}\n", "E0211"),
                ("non_mut_self_val", "module m;\nstruct S { v: i32; }\nfn S.f(pin self: Self): void {}\n", "E0211"),
                ("non_mut_self_ref", "module m;\nstruct S { v: i32; }\nfn S.f(pin self: &Self): void {}\n", "E0211"),
                ("dup_pin", "module m;\nfn f(pin pin x: &mut i32): void {}\n", "E0003"),
                ("dup_pin_var_pin", "module m;\nfn f(pin var pin x: &mut i32): void {}\n", "E0003"),
                ("dup_var_pin_pin", "module m;\nfn f(var pin pin x: &mut i32): void {}\n", "E0003"),
                ("pin_with_params", "module m;\nfn f(pin params x: Slice<i32>): void {}\n", "E0003"),
                ("params_with_pin", "module m;\nfn f(params pin x: Slice<i32>): void {}\n", "E0003"),
                ("extern_c_pin", "module m;\nextern C fn f(pin x: &mut i32): void;\n", "E0003"),
            ]
            for name, src, code in cases:
                self.check_reject(name, src, code)

        def test_formatter_roundtrip_preserves_pin(self):
            unformatted = """module pin_fmt;
struct Op{v:i32;}
pub interface Step{fn poll(pin self:&mut Self):i32;}
pub fn drive(pin slot:&mut Op,pin var a:&mut Op,var pin b:&mut Op,pin:i32):i32{
let cb=fn(pin x:&mut Op):i32=>x.v;
return cb(slot)+a.v+b.v+pin;
}
pub fn drive_var(var pin:i32):i32{pin+=1;return pin;}
pub fn same_name(pin pin:&mut Op):i32{return pin.v;}
"""
            filepath = self.root / "pin_fmt.agni"
            fmt1 = subprocess.run(
                [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(filepath)],
                input=unformatted,
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(fmt1.returncode, 0, (fmt1.stdout, fmt1.stderr))
            formatted = fmt1.stdout
            self.assertIn("fn poll(pin self: &mut Self): i32;", formatted)
            self.assertIn("pin slot: &mut Op", formatted)
            self.assertIn("pin var a: &mut Op", formatted)
            self.assertIn("var pin b: &mut Op", formatted)
            self.assertIn("pin: i32", formatted)
            self.assertIn("var pin: i32", formatted)
            self.assertIn("fn same_name(pin pin: &mut Op): i32", formatted)
            self.assertIn("fn(pin x: &mut Op): i32 => x.v", formatted)

            # Idempotent check + parser accepts formatted output.
            chk = subprocess.run(
                [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(filepath), "--check"],
                input=formatted,
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(chk.returncode, 0, (chk.stdout, chk.stderr))
            self.check_ok("pin_fmt_roundtrip", formatted)

        def test_doc_signature_printer_outputs_pin(self):
            src = """module pin_doc;

/// An operation handle.
pub struct Op {
    /// Step value.
    pub v: i32;
}

/// Step interface.
pub interface Step {
    /// Poll step.
    fn poll(pin self: &mut Self): i32;
}

/// Concrete step.
pub struct MyOp: Step {
    /// Step value.
    pub v: i32;
}

/// Concrete poll.
pub fn MyOp.poll(pin self: &mut Self): i32 {
    return self.v;
}

/// Drive with pinned slot and plain pin identifier.
pub fn drive(pin slot: &mut Op, pin: i32): i32 {
    return slot.v + pin;
}

/// Function named pin with parameter named pin.
pub fn pin(pin: i32): i32 {
    return pin;
}
"""
            src_path = self.root / "pin_doc.agni"
            doc_json = self.root / "pin_doc.json"
            src_path.write_text(src, encoding="utf-8")
            res = subprocess.run(
                [str(CLI), "doc", str(src_path), "--format", "json", "--out", str(doc_json)],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            doc = json.loads(doc_json.read_text(encoding="utf-8"))
            sigs = {item["id"]: item["signature"] for item in doc["modules"][0]["items"]}
            self.assertEqual(sigs["pin_doc::Step.poll"], "fn poll(pin self: &mut Self): i32")
            self.assertIn("(pin self: &mut Self)", sigs["pin_doc::MyOp.poll"])
            self.assertIn("(pin slot: &mut Op, pin: i32)", sigs["pin_doc::drive"])
            self.assertEqual(sigs["pin_doc::pin"], "pub fn pin(pin: i32): i32")

        def test_dual_interface_one_pin_one_non_pin(self):
            # Single impl method satisfying two interface requirements where one requires `pin`
            # and the other does not (both declaration/impl orders).
            src = """module dual_pin_ifaces;

pub interface WithPin {
    fn step(pin self: &mut Self): i32;
}

pub interface NoPin {
    mut fn step(): i32;
}

pub struct DualA: WithPin, NoPin {
    v: i32;
}

pub mut fn DualA.step(): i32 {
    self.v += 1;
    return self.v;
}

pub struct DualB: NoPin, WithPin {
    v: i32;
}

pub mut fn DualB.step(): i32 {
    self.v += 2;
    return self.v;
}

fn main(): i32 {
    var a = DualA { v: 1 };
    var b = DualB { v: 2 };
    return a.step() + b.step();
}
"""
            self.check_ok("dual_pin_ifaces", src)

    return [("PinParserTests", L104PinParserTests)]


def _section_pinning_matrix() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.4 Part 2b tests: >=25-case pinning soundness matrix (Rules P1-P5, E0211, Audit #19, stdlib, runtime)."""


    import json
    import os
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from frontend_probe import stage_probe  # noqa: E402

    EXE = ".exe" if os.name == "nt" else ""


    def _default_build_dir() -> Path:
        comp_dir = get_compiler().parent
        if (comp_dir / f"agni{EXE}").is_file():
            return comp_dir.resolve()
        env_dir = os.environ.get("AGNI_BUILD_DIR", "").strip()
        if env_dir:
            return Path(env_dir).resolve()
        for cand in ("build-release", "build", "build-debug"):
            p = ROOT / cand
            if (p / f"agni{EXE}").is_file():
                return p.resolve()
        return (ROOT / "build-release").resolve()


    BUILD_DIR = _default_build_dir()
    COMPILER = BUILD_DIR / f"agni{EXE}"

    COMMON_PRELUDE = """
import std::collection::array_list::ArrayList;
import std::memory::core as memory;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn fixed_op(v: i32): i32 {
    discard await timer::sleep(Duration::from_nanos(0));
    return v;
}

fn sink_op<O: task::Operation>(op: O) {
    discard move op;
}

fn swap_op(x: &mut (async fn(i32): i32), y: async fn(i32): i32) {
    discard y;
    discard x;
}
"""


    class L104PinningMatrixTests(unittest.TestCase):
        _probe_tmpdir: tempfile.TemporaryDirectory[str]
        _probe_exe: Path

        @classmethod
        def setUpClass(cls):
            cls._probe_tmpdir = tempfile.TemporaryDirectory(prefix="l10_4_pin_probe-")
            cls._probe_exe = stage_probe(Path(cls._probe_tmpdir.name), BUILD_DIR, "agni-pinning-probe")

        @classmethod
        def tearDownClass(cls):
            cls._probe_tmpdir.cleanup()

        def setUp(self):
            td = tempfile.TemporaryDirectory(prefix="l10_4_case-")
            self.addCleanup(td.cleanup)
            self.root = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_PKG_SNAPSHOT="off",
            )

        def run_pin_probe(self, name: str, source: str, audit: bool = False) -> tuple[int, dict]:
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            cmd = [str(self._probe_exe)]
            if audit:
                cmd.append("--audit")
            cmd.append(str(src))
            res = subprocess.run(cmd, cwd=self.root, env=self.env, capture_output=True, text=True, timeout=120)
            self.assertTrue(res.stdout.strip(), (name, res.returncode, res.stderr))
            data = json.loads(res.stdout.splitlines()[-1])
            return res.returncode, data

        def assert_pin_accept(self, name: str, source: str):
            rc, data = self.run_pin_probe(name, source)
            self.assertEqual(rc, 0, (name, data))
            self.assertEqual(data["error_count"], 0, (name, data))

        def assert_pin_reject(self, name: str, source: str, code: str = "E0211", msg_substr: str = ""):
            rc, data = self.run_pin_probe(name, source)
            self.assertNotEqual(rc, 0, (name, data))
            diags = [d for d in data["diagnostics"] if d["severity"] == "error"]
            codes = [d["code"] for d in diags]
            self.assertIn(code, codes, (name, data))
            if msg_substr:
                self.assertTrue(
                    any(msg_substr in d["message"] or msg_substr in d["notes"] for d in diags),
                    (name, msg_substr, diags),
                )

        def build_and_run_both(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            for tag, opt_flag in (("debug", "--opt-level=0"), ("release", "--opt-level=2")):
                exe = self.root / f"{name}_{tag}{EXE}"
                res = subprocess.run(
                    [
                        str(COMPILER),
                        "build",
                        "-j",
                        "1",
                        "--no-daemon",
                        opt_flag,
                        str(src),
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(self.root / f"cache_{tag}"),
                    ],
                    cwd=self.root,
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, (name, tag, res.stdout, res.stderr))
                run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
                self.assertEqual(run.returncode, expected_exit, (name, tag, run.stdout, run.stderr))

        def test_stdlib_pin_zero_errors_and_audit19(self):
            src = """module std_pin_audit;
import std::task;
import std::task::blocking;
import std::task::channel;
import std::task::erased;
import std::task::group;
import std::task::local;
import std::task::notify;
import std::task::timer;
import std::net::async_tcp;
import std::net::async_tls;
import std::sql::async_sql::driver;

fn main(): i32 {
    return 0;
}
"""
            rc, data = self.run_pin_probe("std_pin_audit", src, audit=True)
            self.assertEqual(rc, 0, data)
            self.assertEqual(data["error_count"], 0, data)
            # `Group` stores children in heap-allocated `GroupCore` slots; `loan_anchor: O?` is a
            # phantom D1023 borrow anchor and `g` must stay movable for `(move g).close()`.
            # `Task.take_slot` is `pub unsafe fn` intentionally paired with `unsafe spawn_slot`.
            allowed_anchors = {
                "std.task.group::Group.next",
                "std.task.group::Group.spawn",
                "std.task.group::Group.try_spawn",
                "std.task.group::Group.wait",
                "std.task.local::Task.take_slot",
            }
            bad = [
                entry
                for entry in data["audit"]
                if entry not in allowed_anchors
                and any(
                    prefix in entry
                    for prefix in (
                        "std.task::",
                        "std.task.local::",
                        "std.task.group::",
                        "std.task.erased::",
                        "std.net.async_",
                        "std.sql.async_sql.driver::",
                    )
                )
            ]
            self.assertEqual(bad, [], f"Audit #19 found un-pinned &mut self on Fixed/MaybeFixed op holders: {bad}")

        def test_case01_move_after_poll(self):
            src = """module c01;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard op.poll(&mut cx);
    let op2 = move op;
    discard move op2;
    return 0;
}
"""
            self.assert_pin_reject("c01", src, "E0211", "pinned")

        def test_case02_move_after_await_branch(self):
            src = """module c02;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

async fn run(cond: bool): i32 {
    var op = FixedLeaf { v: 7 };
    var out: i32 = 0;
    if (cond) {
        out = op.poll(&mut task::Cx::from_waker(&task::Waker::noop())).is_ready() ? 1 : 0;
    } else {
        let moved = move op;
        out = moved.v;
    }
    let op2 = move op;
    discard move op2;
    return out;
}
fn main(): i32 { return 0; }
"""
            # Note: use dedicated non-moved branch for pure pin-across-await check.
            src_clean = """module c02b;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn drive(cond: bool): i32 {
    var op = FixedLeaf { v: 7 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    if (cond) {
        discard op.poll(&mut cx);
    }
    let op2 = move op;
    return op2.v;
}
fn main(): i32 { return 0; }
"""
            self.assert_pin_reject("c02b", src_clean, "E0211", "pinned")

        def test_case02b_await_expr_place_and_rvalue(self):
            src = """module c02_await;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

async fn good_rvalue(): i32 {
    let x = await FixedLeaf { v: 9 };
    return x;
}
fn main(): i32 { return task::block_on(good_rvalue()) - 9; }
"""
            self.assert_pin_accept("c02_await", src)
            self.build_and_run_both("c02_await_run", src, 0)

        def test_case03_move_enclosing_struct(self):
            src = """module c03;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct Holder { op: FixedLeaf; }

fn main(): i32 {
    var h = Holder { op: FixedLeaf { v: 3 } };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard h.op.poll(&mut cx);
    let h2 = move h;
    discard move h2;
    return 0;
}
"""
            self.assert_pin_reject("c03", src, "E0211")

        def test_case04_move_enclosing_array(self):
            src = """module c04;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var ops: FixedLeaf[2] = [FixedLeaf { v: 1 }, FixedLeaf { v: 2 }];
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard ops[0].poll(&mut cx);
    let ops2 = move ops;
    discard move ops2;
    return 0;
}
"""
            self.assert_pin_reject("c04", src, "E0211")

        def test_case05_non_pin_mut_replace(self):
            src = """module c05;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard op.poll(&mut cx);
    discard memory::replace(&mut op, FixedLeaf { v: 2 });
    return 0;
}
"""
            self.assert_pin_reject("c05", src, "E0211", "non-pin")

        def test_case06_non_pin_user_helper(self):
            src = """module c06;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn swapper(x: &mut FixedLeaf) { discard move x; }

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard op.poll(&mut cx);
    swapper(&mut op);
    return 0;
}
"""
            self.assert_pin_reject("c06", src, "E0211", "non-pin parameter 'x'")

        def test_case07_proj_fixed_vs_nonfixed_accept(self):
            src = """module c07;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct Pair { op: FixedLeaf; n: i32; }

fn main(): i32 {
    var p = Pair { op: FixedLeaf { v: 10 }, n: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard p.op.poll(&mut cx);
    let old = memory::replace(&mut p.n, 5);
    return if (old == 1 && p.n == 5) { 0 } else { 1 };
}
"""
            self.assert_pin_accept("c07", src)
            self.build_and_run_both("c07_run", src, 0)

        def test_case08_proj_fixed_field_replace_reject(self):
            src = """module c08;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct Pair { op: FixedLeaf; n: i32; }

fn main(): i32 {
    var p = Pair { op: FixedLeaf { v: 10 }, n: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard p.op.poll(&mut cx);
    discard memory::replace(&mut p.op, FixedLeaf { v: 20 });
    return 0;
}
"""
            self.assert_pin_reject("c08", src, "E0211")

        def test_case09_match_if_let_inherits_pin(self):
            src = """module c09;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var s: FixedLeaf? = FixedLeaf { v: 5 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    if let op = &mut s {
        discard op.poll(&mut cx);
    }
    let moved = move s;
    discard move moved;
    return 0;
}
"""
            self.assert_pin_reject("c09", src, "E0211")

        def test_case10_nested_child_op_frame(self):
            src = """module c10;
import std::task;

@task::fixed
struct InnerOp: task::Operation { v: i32; }
type InnerOp::Output = i32;
fn InnerOp.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct OuterOp: task::Operation { inner: InnerOp; }
type OuterOp::Output = i32;
fn OuterOp.poll(pin self: &mut Self, cx: &mut task::Cx): task::Poll<i32> {
    return self.inner.poll(cx);
}

fn main(): i32 {
    var outer = OuterOp { inner: InnerOp { v: 4 } };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard outer.poll(&mut cx);
    let inner2 = move outer.inner;
    discard move inner2;
    return 0;
}
"""
            self.assert_pin_reject("c10", src, "E0211")

        def test_case11_generic_maybe_fixed_unpin_call(self):
            src = """module c11;
import std::memory::core as memory;
import std::task;

fn bad<O: task::Operation>(pin x: &mut O, replacement: O) {
    discard memory::replace(x, move replacement);
}

fn main(): i32 { return 0; }
"""
            self.assert_pin_reject("c11", src, "E0211")

        def test_case12_non_fixed_leaf_vs_task_slot(self):
            accept_src = """module c12_ok;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

fn main(): i32 {
    var s = timer::sleep(Duration::from_nanos(0));
    let s2 = move s;
    var exec = LocalExecutor::new(2);
    var slot = Task::new(move s2);
    if (!exec.spawn_in(&mut slot)) { return 1; }
    exec.run();
    discard slot.take();
    return 0;
}
"""
            reject_src = """module c12_bad;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

fn main(): i32 {
    var s = timer::sleep(Duration::from_nanos(0));
    let s2 = move s;
    var exec = LocalExecutor::new(2);
    var slot = Task::new(move s2);
    discard exec.spawn_in(&mut slot);
    let slot2 = move slot;
    discard move slot2;
    return 0;
}
"""
            self.assert_pin_accept("c12_ok", accept_src)
            self.build_and_run_both("c12_ok_run", accept_src, 0)
            self.assert_pin_reject("c12_bad", reject_src, "E0211")

        def test_case13_p1_vec_index_poll_rejected(self):
            src = """module c13;
import std::collection::array_list::ArrayList;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var list = ArrayList<FixedLeaf>::new();
    list.push(FixedLeaf { v: 1 });
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard list[0].poll(&mut cx);
    return 0;
}
"""
            self.assert_pin_reject("c13", src, "E0211", "non-tracked")

        def test_case14_p1_untracked_mut_ref_poll_rejected(self):
            src = """module c14;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn borrow_mut(x: &mut FixedLeaf): &mut FixedLeaf from x { return x; }

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let r = borrow_mut(&mut op);
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard r.poll(&mut cx);
    return 0;
}
"""
            self.assert_pin_reject("c14", src, "E0211", "non-tracked")

        def test_case15_p1_raw_ptr_unsafe_accept_vs_safe_reject(self):
            accept_src = """module c15_ok;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 42 };
    let raw_op = &raw mut op;
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    unsafe {
        match (*raw_op).poll(&mut cx) {
            .ready { value } => { return value - 42; },
            .pending => { return 1; },
        }
    }
}
"""
            reject_src = """module c15_bad;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct CellBox { op: FixedLeaf; }
mut fn CellBox.mut_op(): &mut FixedLeaf from self { return &mut self.op; }

fn main(): i32 {
    var box = CellBox { op: FixedLeaf { v: 1 } };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    let p = box.mut_op();
    discard p.poll(&mut cx);
    return 0;
}
"""
            self.assert_pin_accept("c15_ok", accept_src)
            self.build_and_run_both("c15_ok_run", accept_src, 0)
            self.assert_pin_reject("c15_bad", reject_src, "E0211", "non-tracked")

        def test_case16_p2_own_box_move_while_pinned_accept(self):
            src = """module c16;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var b: own FixedLeaf = new FixedLeaf { v: 15 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard (*b).poll(&mut cx);
    var b2 = move b;
    match (*b2).poll(&mut cx) {
        .ready { value } => { return value - 15; },
        .pending => { return 1; },
    }
}
"""
            self.assert_pin_accept("c16", src)
            self.build_and_run_both("c16_run", src, 0)

        def test_case17_p2_own_box_unbox_move_rejected(self):
            src = """module c17;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn steal(var b: own FixedLeaf): FixedLeaf {
    return move *b;
}

fn main(): i32 { return 0; }
"""
            self.assert_pin_reject("c17", src, "E0211", "own")

        def test_case18_p3_from_pin_param_return_launder(self):
            src = """module c18;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct Holder { op: FixedLeaf; }

fn get_op(pin h: &mut Holder): &mut FixedLeaf from h {
    return &mut h.op;
}

fn main(): i32 {
    var h = Holder { op: FixedLeaf { v: 1 } };
    let r = get_op(&mut h);
    discard memory::replace(r, FixedLeaf { v: 2 });
    return 0;
}
"""
            self.assert_pin_reject("c18", src, "E0211")

        def test_case19_p3_from_pin_param_nonfixed_accept(self):
            src = """module c19;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

struct Holder { op: FixedLeaf; count: i32; }

fn get_count(pin h: &mut Holder): &mut i32 from h {
    return &mut h.count;
}

fn main(): i32 {
    var h = Holder { op: FixedLeaf { v: 1 }, count: 3 };
    let prev = memory::replace(get_count(&mut h), 9);
    return if (prev == 3 && h.count == 9) { 0 } else { 1 };
}
"""
            self.assert_pin_accept("c19", src)
            self.build_and_run_both("c19_run", src, 0)

        def test_case20_p4_store_pin_ref_in_ref_struct(self):
            src = """module c20;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

ref struct Hold { r: &mut FixedLeaf; }

fn bad(pin op: &mut FixedLeaf): i32 {
    let h = Hold { r: move op };
    return h.r.v;
}

fn main(): i32 { return 0; }
"""
            self.assert_pin_reject("c20", src, "E0211", "store a pinned reference")

        def test_case21_p4_capture_pin_ref_in_closure(self):
            src_move = """module c21_move;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn bad_move(pin op: &mut FixedLeaf): i32 {
    let cb = fn [move op](): i32 => op.v;
    return cb();
}

fn main(): i32 { return 0; }
"""
            src_implicit = """module c21_imp;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard op.poll(&mut cx);
    var cb = fn (): i32 { op.v = 2; return op.v; };
    return cb();
}
"""
            self.assert_pin_reject("c21_move", src_move, "E0211", "pinned reference")
            self.assert_pin_reject("c21_imp", src_implicit, "E0211", "pinned reference")

        def test_case22_p4_generic_select_mut_refs(self):
            src = """module c22;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn pair_refs<ref A, ref B>(a: A, b: B): (A, B) from a, b {
    return (move a, move b);
}

fn main(): i32 {
    var a = FixedLeaf { v: 1 };
    var b = FixedLeaf { v: 2 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard a.poll(&mut cx);
    discard b.poll(&mut cx);
    let p = pair_refs(&mut a, &mut b);
    discard move p;
    return 0;
}
"""
            self.assert_pin_reject("c22", src, "E0211", "pinned reference")

        def test_case23_p5_fixed_impl_copy_rejected(self):
            src = """module c23;
import std::task;

@task::fixed
pub struct BadFixed: Copy {
    x: i32;
}

fn main(): i32 { return 0; }
"""
            self.assert_pin_reject("c23", src, "E0211", "Copy")

        def test_case24_branch_maybe_pinned_join(self):
            src = """module c24;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn pick(cond: bool): i32 {
    var op = FixedLeaf { v: 3 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    if (cond) {
        discard op.poll(&mut cx);
    }
    let op2 = move op;
    return op2.v;
}

fn main(): i32 { return pick(false); }
"""
            self.assert_pin_reject("c24", src, "E0211")

        def test_case25_overwrite_clears_pin_after_drop(self):
            src = """module c25;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 11 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard op.poll(&mut cx);
    op = FixedLeaf { v: 22 };
    let op2 = move op;
    return op2.v - 22;
}
"""
            self.assert_pin_accept("c25", src)
            self.build_and_run_both("c25_run", src, 0)

        def test_case26_spawn_in_safe_no_move_after(self):
            src = """module c26;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration::from_nanos(0));
    return 42;
}

fn main(): i32 {
    var exec = LocalExecutor::new(2);
    var slot = Task::new(work());
    discard exec.spawn_in(&mut slot);
    let moved = move slot;
    discard move moved;
    return 0;
}
"""
            self.assert_pin_reject("c26", src, "E0211")

        def test_case27_spawn_in_take_after_finish(self):
            src = """module c27;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration::from_nanos(0));
    return 77;
}

fn main(): i32 {
    var exec = LocalExecutor::new(2);
    var slot = Task::new(work());
    if (!exec.spawn_in(&mut slot)) { return 1; }
    exec.run();
    let v = slot.take() ?? 0;
    return if (v == 77) { 0 } else { 2 };
}
"""
            self.assert_pin_accept("c27", src)
            self.build_and_run_both("c27_run", src, 0)

        def test_case28_exec_move_ok_and_gen_keeps_e0209(self):
            accept_src = """module c28_ok;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration::from_nanos(0));
    return 33;
}

fn main(): i32 {
    var exec = LocalExecutor::new(2);
    var slot = Task::new(work());
    if (!exec.spawn_in(&mut slot)) { return 1; }
    var exec2 = move exec;
    exec2.run();
    return if ((slot.take() ?? 0) == 33) { 0 } else { 2 };
}
"""
            self.assert_pin_accept("c28_ok", accept_src)
            self.build_and_run_both("c28_ok_run", accept_src, 0)

            gen_src = self.root / "c28_gen.agni"
            gen_src.write_text(
                """module c28_gen;
import std::iter::Iterator;

gen fn bad_gen(): i32 {
    var x: i32 = 10;
    let r = &x;
    yield *r;
}
fn main(): i32 { return 0; }
""",
                encoding="utf-8",
            )
            res = subprocess.run(
                [str(COMPILER), "check", "-j", "1", "--no-daemon", str(gen_src), "--format", "json"],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            report = json.loads(res.stdout)
            codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertIn("E0901", codes, report)

        def test_case29_async_frame_self_ref_spawn_in_and_drop_move_rejected(self):
            accept_src = """module c29_ok;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn self_borrow_op(): i32 {
    var x: i32 = 19;
    let p = &x;
    discard await timer::sleep(Duration::from_nanos(0));
    return *p + 1;
}

fn main(): i32 {
    var exec = LocalExecutor::new(2);
    var slot = Task::new(self_borrow_op());
    if (!exec.spawn_in(&mut slot)) { return 1; }
    exec.run();
    return if ((slot.take() ?? 0) == 20) { 0 } else { 2 };
}
"""
            reject_src = """module c29_bad;
import std::memory::core as memory;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct PlainFixedLeaf: task::Operation {
    v: i32;
}
type PlainFixedLeaf::Output = i32;
fn PlainFixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}

fn main(): i32 {
    var op = PlainFixedLeaf { v: 19 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard op.poll(&mut cx);
    memory::forget(move op);
    return 0;
}
"""
            self.assert_pin_accept("c29_ok", accept_src)
            self.build_and_run_both("c29_ok_run", accept_src, 0)
            self.assert_pin_reject("c29_bad", reject_src, "E0211")


        def test_case30_unconstrained_generic_t_rejects_base_p2_p3(self):
            src_base = """module c30_base;
import std::memory::core as memory;

fn bad_replace<T>(pin x: &mut T, y: T) {
    discard memory::replace(x, move y);
}

fn main(): i32 { return 0; }
"""
            src_p2_unbox = """module c30_p2;
import std::task;

@task::fixed
struct FixedBox<T> { val: T; }

fn bad_unbox_fixed(var b: own FixedBox<i32>): FixedBox<i32> {
    return move *b;
}

fn main(): i32 { return 0; }
"""
            src_p2_move = """module c30_move;

struct BoxWrap<T> { v: T; }

fn pin_it<T>(pin _w: &mut BoxWrap<T>) {}

fn bad_generic_move<T>(var b: BoxWrap<T>): BoxWrap<T> {
    pin_it(&mut b);
    return move b;
}

fn main(): i32 { return 0; }
"""
            src_p3 = """module c30_p3;
import std::memory::core as memory;

struct BoxWrap<T> { v: T; }

fn get_inner<T>(pin w: &mut BoxWrap<T>): &mut T from w {
    return &mut w.v;
}

fn bad_launder<T>(pin w: &mut BoxWrap<T>, y: T) {
    let r = get_inner(w);
    discard memory::replace(r, move y);
}

fn main(): i32 { return 0; }
"""
            self.assert_pin_reject("c30_base", src_base, "E0211", "non-pin parameter")
            self.assert_pin_reject("c30_p2", src_p2_unbox, "E0211", "own")
            self.assert_pin_reject("c30_move", src_p2_move, "E0211", "pinned")
            self.assert_pin_reject("c30_p3", src_p3, "E0211", "non-pin parameter")

        def test_case31_agni_cli_rejects_e0211_end_to_end(self):
            bad_single = """module c31_bad;
import std::memory::core as memory;

@task::fixed
struct FixedBox { v: i32; }

fn bad_replace(pin x: &mut FixedBox, y: FixedBox) {
    discard memory::replace(x, move y);
}

fn main(): i32 { return 0; }
"""
            bad_src = self.root / "c31_bad.agni"
            bad_src.write_text(bad_single, encoding="utf-8")
            cache_dir = self.root / "c31_cache"

            chk = subprocess.run(
                [
                    str(COMPILER),
                    "check",
                    "-j",
                    "1",
                    "--no-daemon",
                    str(bad_src),
                    "--cache-root",
                    str(cache_dir),
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(chk.returncode, 0, (chk.stdout, chk.stderr))
            self.assertIn("E0211", chk.stdout + chk.stderr)

            bld = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    "-j",
                    "1",
                    "--no-daemon",
                    str(bad_src),
                    "-o",
                    str(self.root / f"c31_bad{EXE}"),
                    "--cache-root",
                    str(cache_dir),
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(bld.returncode, 0, (bld.stdout, bld.stderr))
            self.assertIn("E0211", bld.stdout + bld.stderr)

            # Imported module `E0211` must also surface cleanly through `agni check`.
            mod_dir = self.root / "c31_pkg"
            mod_dir.mkdir(exist_ok=True)
            (mod_dir / "helper.agni").write_text(
                """module helper;

@task::fixed
struct PinnedCell { x: i32; }

fn pin_once(pin _p: &mut PinnedCell) {}

pub fn bad_import(): i32 {
    var c = PinnedCell { x: 7 };
    pin_once(&mut c);
    let moved = move c;
    return moved.x;
}
""",
                encoding="utf-8",
            )
            root_mod = mod_dir / "main.agni"
            root_mod.write_text(
                """module main;
import helper;

fn main(): i32 {
    return helper::bad_import();
}
""",
                encoding="utf-8",
            )
            mod_chk = subprocess.run(
                [
                    str(COMPILER),
                    "check",
                    "-j",
                    "1",
                    "--no-daemon",
                    str(root_mod),
                    "--cache-root",
                    str(cache_dir),
                ],
                cwd=mod_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(mod_chk.returncode, 0, (mod_chk.stdout, mod_chk.stderr))
            self.assertIn("E0211", mod_chk.stdout + mod_chk.stderr)

        def test_case32_warm_snapshot_preserves_operation_poll_pinning(self):
            op_dir = self.root / "c32_warm_pin"
            op_dir.mkdir(exist_ok=True)
            op_src = op_dir / "main.agni"
            good_template = """module c32_warm_pin;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

@task::fixed
struct CustomOp: Operation {
    done: bool;
}

type CustomOp::Output = i32;

fn needs_pin(pin _op: &mut CustomOp) {}

fn CustomOp.poll(pin self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        return Poll::ready { value: -1 };
    }
    needs_pin(self);
    self.done = true;
    return Poll::ready { value: %VAL% };
}

fn main(): i32 {
    return 0;
}
"""
            cache_dir = self.root / "c32_cache"
            std_cache = self.root / "c32_std_cache"
            env = dict(self.env)
            env["AGNI_STD_CACHE"] = str(std_cache)
            env["AGNI_STD_SNAPSHOT"] = "on"

            op_src.write_text(good_template.replace("%VAL%", "42"), encoding="utf-8")
            cold_timings = op_dir / "cold_timings.json"
            cold = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    "-j",
                    "1",
                    "--no-daemon",
                    str(op_src),
                    "-o",
                    str(op_dir / f"c32_cold{EXE}"),
                    "--cache-root",
                    str(cache_dir),
                    "--timings",
                    str(cold_timings),
                ],
                cwd=op_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(cold.returncode, 0, (cold.stdout, cold.stderr))
            cold_counters = json.loads(cold_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(cold_counters["std_snapshot_hit"], 0, cold_counters)

            # Edit user source and run a warm build: std.agnimod must hydrate (std_snapshot_hit == 1)
            # while preserving Parameter::pinning on std::task::Operation.poll(pin self, ...).
            op_src.write_text(good_template.replace("%VAL%", "77"), encoding="utf-8")
            warm_timings = op_dir / "warm_timings.json"
            warm = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    "-j",
                    "1",
                    "--no-daemon",
                    str(op_src),
                    "-o",
                    str(op_dir / f"c32_warm{EXE}"),
                    "--cache-root",
                    str(cache_dir),
                    "--timings",
                    str(warm_timings),
                ],
                cwd=op_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(warm.returncode, 0, (warm.stdout, warm.stderr))
            warm_counters = json.loads(warm_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(warm_counters["std_snapshot_hit"], 1, warm_counters)

            # Negative warm check: overwriting/replacing pinned `self` inside `poll(pin self)` fails E0211.
            bad_src = op_dir / "bad.agni"
            bad_src.write_text(
                """module c32_warm_pin_bad;
import std::memory::core as memory;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

@task::fixed
struct CustomOp: Operation {
    done: bool;
}

type CustomOp::Output = i32;

fn CustomOp.poll(pin self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        return Poll::ready { value: -1 };
    }
    discard memory::replace(self, CustomOp { done: true });
    return Poll::ready { value: 99 };
}

fn main(): i32 {
    return 0;
}
""",
                encoding="utf-8",
            )
            bad = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    "-j",
                    "1",
                    "--no-daemon",
                    str(bad_src),
                    "-o",
                    str(op_dir / f"c32_bad{EXE}"),
                    "--cache-root",
                    str(cache_dir),
                ],
                cwd=op_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(bad.returncode, 0, (bad.stdout, bad.stderr))
            self.assertIn("E0211", bad.stdout + bad.stderr)

    return [("PinningMatrixTests", L104PinningMatrixTests)]


def _section_async_borrow_defer() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.5 tests: lifted E0209 in async fn, frame reverse drop order, and sync defer across await."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        cand = get_compiler()
        if cand.is_file():
            return cand.resolve()
        exe = "agni.exe" if os.name == "nt" else "agni"
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / exe).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()

    PRELUDE = """module main;
import std::sync::mutex::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct YieldOnce: Operation {
    step: u32;
    out: i32;
}
type YieldOnce::Output = i32;

mut fn YieldOnce.poll(cx: &mut Cx): Poll<i32> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    return Poll<i32>::ready { value: self.out };
}

struct TrackedYieldOnce: Operation {
    step: u32;
    id: u64;
    log: u64*;
}
type TrackedYieldOnce::Output = u64;

mut fn TrackedYieldOnce.poll(cx: &mut Cx): Poll<u64> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<u64>::pending;
    }
    return Poll<u64>::ready { value: self.id };
}

drop fn TrackedYieldOnce(self: &mut TrackedYieldOnce) {
    unsafe {
        *self.log = *self.log * 10 + self.id;
    }
}

struct Tracked {
    id: u64;
    log: u64*;
}

drop fn Tracked(self: &mut Tracked) {
    unsafe {
        *self.log = *self.log * 10 + self.id;
    }
}
"""


    class L105AsyncBorrowDeferTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_5-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_reject(self, name: str, source: str, expected_codes: list[str]):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, codes, report))
            return report

        def build_and_run(self, name: str, source: str, expected_exit: int = 42):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return run

        def test_lifted_e0209_borrows_across_await(self):
            src = (
                PRELUDE
                + """
ref struct BufRef {
    val: &i32;
    log: i32*;
}

drop fn BufRef(self: &mut BufRef) {
    unsafe {
        *self.log = *self.log * 10 + (*self.val);
    }
}

async fn child_read(p: &i32): i32 {
    let a = await YieldOnce { step: 0, out: 10 };
    return *p + a;
}

async fn sum_borrowed(log: i32*): i32 {
    var x = 5;
    let r = &x;
    let holder = BufRef { val: &x, log: log };
    let v1 = await YieldOnce { step: 0, out: 7 };
    var y = 12;
    let mr = &mut y;
    let v2 = await child_read(&x);
    *mr += *r + v1 + v2; // 12 + 5 + 7 + 15 = 39
    discard holder.val;
    return y;
}

async fn loop_view_across_await(): i32 {
    let xs: i32[3] = [10, 20, 12];
    var total = 0;
    for (p in xs) {
        let bonus = await YieldOnce { step: 0, out: 0 };
        total += *p + bonus;
    }
    return total;
}

fn main(): i32 {
    var log = 0;
    let a = task::block_on(sum_borrowed(&raw mut log));
    if (a != 39 || log != 5) { return 1; }
    let b = task::block_on(loop_view_across_await());
    if (b != 42) { return 2; }
    return 42;
}
"""
            )
            self.build_and_run("borrows_across_await", src, expected_exit=42)

        def test_frame_drop_order_normal_error_and_cancellation(self):
            src = (
                PRELUDE
                + """
enum Err { fail, }
fn may_fail(flag: bool): i32 fails Err {
    if (flag) { return err(.fail); }
    return ok(100);
}

async fn phased(mode: i32, p: Tracked, log: u64*): u64 fails Err {
    let t1 = Tracked { id: 1, log: log };
    {
        let t2 = Tracked { id: 2, log: log };
        let r1 = await TrackedYieldOnce { step: 0, id: 7, log: log };
        if (mode == 1) {
            return ok(r1);
        }
        if (mode == 2) {
            discard try may_fail(true);
        }
        let t3 = Tracked { id: 3, log: log };
        discard t3.id;
    }
    let t4 = Tracked { id: 4, log: log };
    let r2 = await TrackedYieldOnce { step: 0, id: 8, log: log };
    discard t4.id;
    discard t1.id;
    discard p.id;
    return ok(r2);
}

fn main(): i32 {
    let w = Waker::noop();
    var cx = Cx::from_waker(&w);

    // 1. Dropped unpolled (state 0): only parameter p (9) drops.
    var log0: u64 = 0;
    {
        let fut = phased(0, Tracked { id: 9, log: &raw mut log0 }, &raw mut log0);
        discard move fut;
    }
    if (log0 != 9) { return 1; }

    // 2. Cancelled at await #1: active awaited child (7) -> t2 (2) -> t1 (1) -> p (9).
    var log1: u64 = 0;
    {
        var fut = phased(0, Tracked { id: 9, log: &raw mut log1 }, &raw mut log1);
        discard fut.poll(&mut cx);
    }
    if (log1 != 7219) { return 2; }

    // 3. Cancelled at await #2 (after inner block closed): inner [t3(3), t2(2)] already dropped,
    //    then awaits #2 drops [8, t4(4), t1(1), p(9)] (and #1 dropped 7 on ready).
    var log2: u64 = 0;
    {
        var fut = phased(0, Tracked { id: 9, log: &raw mut log2 }, &raw mut log2);
        discard fut.poll(&mut cx); // pending at #1
        discard fut.poll(&mut cx); // #1 ready (drops 7), inner closes (drops 3, 2), pending at #2
    }
    if (log2 != 7328419) { return 3; }

    // 4. Early return at mode == 1: t2 (2) -> t1 (1) -> p (9), already dropped child 7 at ready.
    var log3: u64 = 0;
    let r_early = match task::block_on(phased(1, Tracked { id: 9, log: &raw mut log3 }, &raw mut log3)) {
        ok(v) => v,
        err(_) => 0,
    };
    if (r_early != 7 || log3 != 7219) { return 4; }

    // 5. Try error exit at mode == 2: drops t2 (2) -> t1 (1) -> p (9), no double drop on fut scope exit.
    var log4: u64 = 0;
    let r_err = match task::block_on(phased(2, Tracked { id: 9, log: &raw mut log4 }, &raw mut log4)) {
        ok(_) => 0,
        err(_) => 42,
    };
    if (r_err != 42 || log4 != 7219) { return 5; }

    // 6. Full completion: #1 ready (7) -> inner (3, 2) -> #2 ready (8) -> outer (4, 1, 9).
    var log5: u64 = 0;
    let r_ok = match task::block_on(phased(0, Tracked { id: 9, log: &raw mut log5 }, &raw mut log5)) {
        ok(v) => v,
        err(_) => 0,
    };
    if (r_ok != 8 || log5 != 7328419) { return 6; }

    return 42;
}
"""
            )
            self.build_and_run("frame_drop_order", src, expected_exit=42)

        def test_sync_defer_across_await_all_exits_and_cancellation(self):
            src = (
                PRELUDE
                + """
enum Err { bad, }
fn maybe_fail(b: bool): i32 fails Err {
    if (b) { return err(.bad); }
    return ok(10);
}

struct Buf {
    val: u64;
    log: u64*;
}
mut fn Buf.flush() {
    unsafe {
        *self.log = *self.log * 100 + self.val;
    }
}

async fn workflow(mode: i32, log: u64*): u64 fails Err {
    var b = Buf { val: 11, log: log };
    let t1 = Tracked { id: 1, log: log };
    defer {
        assert(b.val >= 11);
        b.flush();
    }
    defer {
        let inner = Tracked { id: 5, log: log };
        defer unsafe { *log = *log * 10 + 6; }
        discard inner.id;
    }
    b.val = 12;
    let a = await TrackedYieldOnce { step: 0, id: 7, log: log };
    b.val = 13;
    {
        defer unsafe { *log = *log * 10 + 4; }
        if (mode == 3) {
            discard await TrackedYieldOnce { step: 0, id: 8, log: log };
        }
    }
    if (mode == 1) {
        b.val = 14;
        return ok(b.val + a);
    }
    if (mode == 2) {
        b.val = 15;
        discard try maybe_fail(true);
    }
    let t2 = Tracked { id: 2, log: log };
    defer unsafe { *log = *log * 10 + 3; }
    b.val = 16;
    discard await TrackedYieldOnce { step: 0, id: 9, log: log };
    b.val = 17;
    discard t2.id;
    discard t1.id;
    return ok(b.val);
}

fn main(): i32 {
    let w = Waker::noop();
    var cx = Cx::from_waker(&w);

    // 1. Drop before poll: 0 defers run.
    var log0: u64 = 0;
    {
        let fut = workflow(0, &raw mut log0);
        discard move fut;
    }
    if (log0 != 0) { return 1; }

    // 2. Cancelled at await #1 (7):
    //    reverse order: child(7) -> inner defer { inner(5), defer(6) => 65 } -> b.flush()(12) -> t1(1)
    //    Result: (((((7 * 10 + 6) * 10 + 5) * 100 + 12) * 10 + 1)) = 765121
    var log1: u64 = 0;
    {
        var fut = workflow(0, &raw mut log1);
        discard fut.poll(&mut cx);
    }
    if (log1 != 765121) { return 2; }

    // 3. Cancelled inside inner block at await (8) with mode==3:
    //    #1 ready dropped 7; now suspended at 8:
    //    reverse order: child(8) -> block defer(4) -> outer defer(6, 5) -> b.flush(13) -> t1(1)
    //    Log: 7 -> 8 -> 4 -> 6 -> 5 -> 13 -> 1 = 78465131
    var log2: u64 = 0;
    {
        var fut = workflow(3, &raw mut log2);
        discard fut.poll(&mut cx); // pending at 7
        discard fut.poll(&mut cx); // ready 7, pending at 8
    }
    if (log2 != 78465131) { return 3; }

    // 4. Cancelled at await #2 (9) after inner block closed (mode==0):
    //    #1 ready dropped 7; inner block closed (defer 4); suspended at 9:
    //    reverse order: child(9) -> defer(3) -> t2(2) -> defer(6, 5) -> b.flush(16) -> t1(1)
    //    Log: 7 -> 4 -> 9 -> 3 -> 2 -> 6 -> 5 -> 16 -> 1 = 7493265161
    var log3: u64 = 0;
    {
        var fut = workflow(0, &raw mut log3);
        discard fut.poll(&mut cx); // pending at 7
        discard fut.poll(&mut cx); // ready 7, inner block defer 4, pending at 9
    }
    if (log3 != 7493265161) { return 4; }

    // 5. Early return (mode==1): 7 -> 4 -> 6 -> 5 -> 14 -> 1 = 7465141, ret = 14 + 7 = 21.
    var log4: u64 = 0;
    let r1 = match task::block_on(workflow(1, &raw mut log4)) {
        ok(v) => v,
        err(_) => 0,
    };
    if (r1 != 21 || log4 != 7465141) { return 5; }

    // 6. Try error exit (mode==2): 7 -> 4 -> 6 -> 5 -> 15 -> 1 = 7465151.
    var log5: u64 = 0;
    let r2 = match task::block_on(workflow(2, &raw mut log5)) {
        ok(_) => 0,
        err(_) => 42,
    };
    if (r2 != 42 || log5 != 7465151) { return 6; }

    // 7. Full completion (mode==0): 7 -> 4 -> 9 -> 3 -> 2 -> 6 -> 5 -> 17 -> 1 = 7493265171, ret = 17.
    var log6: u64 = 0;
    let r3 = match task::block_on(workflow(0, &raw mut log6)) {
        ok(v) => v,
        err(_) => 0,
    };
    if (r3 != 17 || log6 != 7493265171) { return 7; }

    return 42;
}
"""
            )
            self.build_and_run("defer_across_await", src, expected_exit=42)

        def test_preserved_rejections_gen_guards_pinning_and_defer_move(self):
            # 1. Retired gen fn reports E0901.
            self.check_reject(
                "gen_retired_e0901",
                "module t; import std::iter;\n"
                "gen fn bad(): i32 { var x = 1; let r = &x; yield 1; yield *r; }\n"
                "fn main() {}\n",
                ["E0901"],
            )
            # 2. MutexGuard across await still keeps E0923.
            self.check_reject(
                "guard_keeps_e0923",
                PRELUDE
                + """
async fn bad(m: &Mutex<i32>): i32 {
    let g = m.lock();
    let v = await YieldOnce { step: 0, out: 1 };
    return *g.get() + v;
}
fn main() {}
""",
                ["E0923"],
            )
            # 3. Escaping reference to inner async frame local across await still rejects E0204.
            self.check_reject(
                "dangling_return_e0204",
                PRELUDE
                + """
async fn bad(): i32 {
    var base = 0;
    var r = &base;
    {
        var x = 1;
        r = &x;
    }
    let v = await YieldOnce { step: 0, out: 2 };
    return *r + v;
}
fn main() {}
""",
                ["E0204"],
            )
            # 4. Mutating local while borrowed across await rejects E0202.
            self.check_reject(
                "borrow_conflict_across_await",
                PRELUDE
                + """
async fn bad(): i32 {
    var x = 1;
    let r = &x;
    discard await YieldOnce { step: 0, out: 2 };
    x = 3;
    return *r;
}
fn main() {}
""",
                ["E0202"],
            )
            # 5. Cancellation at await with moved value used in defer rejects E0201/E0203.
            self.check_reject(
                "cancel_edge_defer_use_after_move",
                PRELUDE
                + """
struct BoxItem { v: i32; }
drop fn BoxItem(self: &mut BoxItem) {}
fn inspect(b: &BoxItem) {}
async fn bad(): i32 {
    var b = BoxItem { v: 1 };
    defer { inspect(&b); }
    discard move b;
    let v = await YieldOnce { step: 0, out: 2 };
    b = BoxItem { v: 3 };
    return v + b.v;
}
fn main() {}
""",
                ["E0201", "E0203"],
            )
            # 5b. Nested await inside match arm statement (`if` inside arm body) triggers defer cancel edge.
            self.check_reject(
                "cancel_edge_nested_match_arm_defer_use_after_move",
                PRELUDE
                + """
struct BoxItem { v: i32; }
drop fn BoxItem(self: &mut BoxItem) {}
fn inspect(b: &BoxItem) {}
async fn bad(tag: i32): i32 {
    var b = BoxItem { v: 1 };
    defer { inspect(&b); }
    discard move b;
    match (tag) {
        1 => {
            if (true) {
                let y = await YieldOnce { step: 0, out: 2 };
                discard y;
            }
        }
        _ => {}
    }
    let r = match (tag) {
        1 => if (true) { await YieldOnce { step: 0, out: 2 } } else { 0 },
        _ => 1,
    };
    b = BoxItem { v: 3 };
    return r + b.v;
}
fn main() {}
""",
                ["E0201", "E0203"],
            )
            # 6. `defer await` inside async fn still rejected until L10.8.
            self.check_reject(
                "defer_await_still_e0901",
                PRELUDE
                + """
async fn bad(): i32 {
    defer { discard await YieldOnce { step: 0, out: 1 }; }
    return 0;
}
fn main() {}
""",
                ["E0901"],
            )

    return [("AsyncBorrowDeferTests", L105AsyncBorrowDeferTests)]


def _section_combinators() -> list[tuple[str, type[unittest.TestCase]]]:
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
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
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

        def check_fail(self, source, expected_code):
            src = self.root / "fail.agni"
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
import std::task::Cx;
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
    return AtomicShared<Trace>::new(Trace {
        polls: Atomic<u32>::new(0),
        drops: Atomic<u32>::new(0),
        rem: Atomic<u32>::new(rem),
        value: value,
    });
}

struct CountdownOp: Operation {
    tr: AtomicShared<Trace>;
    completed: bool;
}
type CountdownOp::Output = u32;

mut fn CountdownOp.poll(cx: &mut Cx): Poll<u32> {
    assert(!self.completed, "completed child polled again");
    let t = self.tr.get();
    discard t.polls.fetch_add_wrapping_explicit(1, .acq_rel);
    let left = t.rem.load_explicit(.acquire);
    if (left == 0) {
        self.completed = true;
        return Poll<u32>::ready { value: t.value };
    }
    t.rem.store_explicit(left - 1, .release);
    cx.waker().wake();
    return Poll<u32>::pending;
}

drop fn CountdownOp(self: &mut CountdownOp) {
    discard self.tr.get().drops.fetch_add_wrapping_explicit(1, .acq_rel);
}

struct StringOp: Operation {
    drops: AtomicShared<Atomic<u32>>;
    polls: AtomicShared<Atomic<u32>>;
    rem: u32;
    text: String;
}
type StringOp::Output = String;

mut fn StringOp.poll(cx: &mut Cx): Poll<String> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if (self.rem == 0) {
        return Poll<String>::ready { value: memory::replace(&mut self.text, String::from("")) };
    }
    self.rem = self.rem - 1;
    cx.waker().wake();
    return Poll<String>::pending;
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
    let sd1 = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    let sp1 = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    let sd2 = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    let sp2 = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    let sr = task::block_on(task::join(
        StringOp { drops: sd1.clone(), polls: sp1.clone(), rem: 2, text: String::from("alpha") },
        StringOp { drops: sd2.clone(), polls: sp2.clone(), rem: 0, text: String::from("beta") },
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
    let w = Waker::noop();
    {
        var cx = Cx::from_waker(&w);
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
import std::task::Cx;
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
    return AtomicShared<BranchState>::new(BranchState {
        polls: Atomic<u32>::new(0),
        drops: Atomic<u32>::new(0),
        rem: Atomic<u32>::new(rem),
        val: val,
    });
}

struct TimedBranch: Operation {
    st: AtomicShared<BranchState>;
}
type TimedBranch::Output = u32;

mut fn TimedBranch.poll(cx: &mut Cx): Poll<u32> {
    let s = self.st.get();
    discard s.polls.fetch_add_wrapping_explicit(1, .acq_rel);
    let left = s.rem.load_explicit(.acquire);
    if (left == 0) {
        return Poll<u32>::ready { value: s.val };
    }
    s.rem.store_explicit(left - 1, .release);
    cx.waker().wake();
    return Poll<u32>::pending;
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
    let w = Waker::noop();
    {
        var cx1 = Cx::from_waker(&w);
        match (sel.poll(&mut cx1)) {
            .ready { value: _ } => { assert(false, "expected pending on poll 0"); }
            .pending => {}
        }
    }
    assert(la3.get().drops.load_explicit(.acquire) == 0 && rb3.get().drops.load_explicit(.acquire) == 0, "both live");
    // Poll 1 rotates start to branch B -> B returns ready immediately, both A and B dropped inside poll!
    {
        var cx2 = Cx::from_waker(&w);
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
        var cx3 = Cx::from_waker(&w);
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
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

struct LogOp: Operation {
    id: u32;
    ready_after: u32;
    polls: u32;
    always_wake: bool;
    log: AtomicShared<Mutex<ArrayList<u32>>>;
}
type LogOp::Output = u32;

mut fn LogOp.poll(cx: &mut Cx): Poll<u32> {
    {
        var g = self.log.get().lock();
        g.get_mut().push(self.id);
    }
    self.polls = self.polls + 1;
    if (self.polls >= self.ready_after) {
        return Poll<u32>::ready { value: self.id };
    }
    if (self.always_wake) {
        cx.waker().wake();
    }
    return Poll<u32>::pending;
}

fn main(): void {
    // Join3 rotating fairness across 3 polls when peers wake every tick.
    let log3 = AtomicShared<Mutex<ArrayList<u32>>>::new(Mutex<ArrayList<u32>>::new(ArrayList<u32>::new()));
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
    let logs = AtomicShared<Mutex<ArrayList<u32>>>::new(Mutex<ArrayList<u32>>::new(ArrayList<u32>::new()));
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
    let s = Shared<u32>::new(5);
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
                    src = self.root / f"repoll_{kind}.agni"
                    exe = self.root / (f"repoll_{kind}.exe" if os.name == "nt" else f"repoll_{kind}")
                    src.write_text(
                        f"""module main;
    import std::task;
    import std::task::Cx;
    import std::task::Operation;
    import std::task::Poll;
    import std::task::Waker;

    struct Ready: Operation {{
        v: u32;
    }}
    type Ready::Output = u32;
    mut fn Ready.poll(cx: &mut Cx): Poll<u32> {{
        return Poll<u32>::ready {{ value: self.v }};
    }}

    fn main(): void {{
        var op = {expr};
        let w = Waker::noop();
        {{
            var cx1 = Cx::from_waker(&w);
            match (op.poll(&mut cx1)) {{
                .ready {{ value: _ }} => {{}}
                .pending => {{ assert(false, "expected ready"); }}
            }}
        }}
        {{
            var cx2 = Cx::from_waker(&w);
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
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

struct Ready: Operation {
    v: u32;
}
type Ready::Output = u32;
mut fn Ready.poll(cx: &mut Cx): Poll<u32> {
    return Poll<u32>::ready { value: self.v };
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

    return [("CombinatorTests", L106aCombinatorTests)]


def _section_async_let() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.6b tests: `async let` child tasks (borrowing, concurrent polling, drain, abrupt drop, diagnostics, fmt)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_bin(name: str) -> Path:
        exe = f"{name}.exe" if os.name == "nt" else name
        cand = get_compiler().parent / exe
        if cand.is_file():
            return cand.resolve()
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / exe).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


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

struct MultiPollOp: Operation {
    step: u32;
    polls_needed: u32;
    value: i32;
    polls: AtomicShared<Atomic<u32>>?;
    log: AtomicShared<Atomic<u64>>?;
    digit: u64;
    cancelled_seen: AtomicShared<Atomic<bool>>?;
}
type MultiPollOp::Output = i32;

mut fn MultiPollOp.poll(cx: &mut Cx): Poll<i32> {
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
        return Poll<i32>::ready { value: -1 };
    }
    self.step += 1;
    if (self.step < self.polls_needed) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    if (self.digit != 0) {
        if let l = &self.log {
            push_digit(l, self.digit);
        }
    }
    return Poll<i32>::ready { value: self.value };
}

struct ReadyTrackedOp: Operation {
    res_id: u64;
    drop_id: u64;
    step: u32;
    polls_needed: u32;
    log: AtomicShared<Atomic<u64>>;
}
type ReadyTrackedOp::Output = TrackedRes;

mut fn ReadyTrackedOp.poll(cx: &mut Cx): Poll<TrackedRes> {
    self.step += 1;
    if (!cx.is_cancelled() && self.step < self.polls_needed) {
        cx.waker().wake();
        return Poll<TrackedRes>::pending;
    }
    return Poll<TrackedRes>::ready {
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

struct PendingDrainOp: Operation {
    step: u32;
    polls_needed: u32;
    cancelled_polls: u32;
    log: AtomicShared<Atomic<u64>>;
    digit: u64;
}
type PendingDrainOp::Output = i32;

mut fn PendingDrainOp.poll(cx: &mut Cx): Poll<i32> {
    self.step += 1;
    if (cx.is_cancelled()) {
        self.cancelled_polls += 1;
        // Require multiple drain polls after cancellation so parent suspends across drain.
        if (self.cancelled_polls < 3) {
            cx.waker().wake();
            return Poll<i32>::pending;
        }
        push_digit(&self.log, self.digit);
        return Poll<i32>::ready { value: -1 };
    }
    cx.waker().wake();
    return Poll<i32>::pending;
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
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
                AGNI_FMT_ENGINE="cxx",
            )

        def invoke(self, *args):
            return subprocess.run(
                [str(CLI), *args],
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
    let fast_polls = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    let bg_polls = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));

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
    let log1 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let seen1 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    discard task::block_on(normal_and_defer(log1.clone(), seen1.clone()));
    if (!seen1.get().load_explicit(.acquire)) {
        return 21;
    }
    if (log1.get().load_explicit(.acquire) != 3219) {
        return 22;
    }

    let log2 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let seen2 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let r2 = task::block_on(early_return_drain(log2.clone(), seen2.clone()));
    if (r2 != 42 || !seen2.get().load_explicit(.acquire) || log2.get().load_explicit(.acquire) != 21) {
        return 23;
    }

    let log3 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let seen3 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let r3 = task::block_on(try_error_drain(log3.clone(), seen3.clone()));
    var r3_ok = false;
    match r3 {
        ok(_) => { r3_ok = true; },
        err(_) => {},
    }
    if (r3_ok || !seen3.get().load_explicit(.acquire) || log3.get().load_explicit(.acquire) != 4) {
        return 24;
    }

    let log4 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    discard task::block_on(loop_continue_drain(log4.clone()));
    if (log4.get().load_explicit(.acquire) != 12) {
        return 25;
    }

    let log5 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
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
    let log = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    {
        var op = parent_with_children(log.clone());
        let w = task::Waker::noop();
        var cx = task::Cx::from_waker(&w);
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
                allocs = [line for line in run.stderr.splitlines() if line.startswith("agni.alloc")]
                self.assertEqual(allocs, [], (mode, run.stderr))
                self.assertIn("agni.drop main.child_work$op", run.stderr, (mode, run.stderr))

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

    return [("AsyncLetTests", L106bAsyncLetTests)]


def _section_group_local() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.6c tests: structured Group<ref O>, ErasedOp/in_buffer/boxed, LocalExecutor O(ready) FIFO queue."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    def _default_compiler() -> Path:
        env_c = os.environ.get("AGNI_CLI")
        if env_c and Path(env_c).is_file():
            return Path(env_c).resolve()
        root = _AGNI_REPO_ROOT
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = root / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (root / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class L106cGroupLocalTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_6c-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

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

struct ImmediateValueOp: Operation {
    id: i32;
    drops: AtomicShared<Atomic<u32>>;
}
type ImmediateValueOp::Output = i32;

mut fn ImmediateValueOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.id };
}

drop fn ImmediateValueOp(self: &mut ImmediateValueOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

async fn delayed_child(id: i32, ms: u64, done_count: AtomicShared<Atomic<u32>>): i32 {
    if (ms > 0) {
        discard await timer::sleep(Duration::from_millis(ms));
    }
    discard done_count.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return id;
}

@task::local
async fn run_executor_group_suite(): i32 {
    // 1. Bounded capacity, try_spawn backpressure, outer move while slots active, out-of-order completion.
    var done_count = AtomicShared::new(Atomic<u32>::new(0));
    var g = Group<BoxedOp<i32>>::new(2);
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
    var g3 = Group<BoxedOp<i32>>::new(3);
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
    var g = Group<BoxedOp<i32>>::new(2);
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
    let drops = AtomicShared::new(Atomic<u32>::new(0));
    var g_small = Group<ImmediateValueOp>::new(1);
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
    var exec = LocalExecutor::new(32);
    let r_res = OsReactor::new();
    var reactor = match move r_res {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new failed"); return; },
    };
    var t1 = Task::new(run_executor_group_suite());
    let seen = AtomicShared::new(Atomic<bool>::new(false));
    var t2 = Task::new(check_error_drop_and_ops(move seen));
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
    var done_bp = AtomicShared::new(Atomic<u32>::new(0));
    var g_bp = Group<BoxedOp<i32>>::new(1);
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
    var done_unobs = AtomicShared::new(Atomic<u32>::new(0));
    var g4 = Group<BoxedOp<i32>>::new(2);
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
    var g_det = Group<BoxedOp<i32>>::new(2);
    var det_next = g_det.next();
    var det_wait = g_det.wait();
    discard task::block_on((move g_det).close());
    assert(task::block_on(move det_next) == null, "detached next on closed group returns null without hanging");
    assert(task::block_on(move det_wait) == 0, "detached wait on closed group returns 0 without hanging");

    // Degraded mode: `task::block_on` with NO Cx.spawner runs Group children cooperatively inline.
    var done_inline = AtomicShared::new(Atomic<u32>::new(0));
    var g_inline = Group<BoxedOp<i32>>::new(2);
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
    discard await timer::sleep(Duration::from_millis(5));
    discard finished.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return err(IoError { kind: ErrorKind::permission_denied, code: 13 });
}

async fn cancellable_sibling(finished: AtomicShared<Atomic<u32>>): i32 fails IoError {
    var i: u32 = 0;
    while (i < 50) {
        if (!await task::yield_now()) {
            discard finished.get().fetch_add_wrapping_explicit(1, .acq_rel);
            return err(IoError { kind: ErrorKind::cancelled, code: 0 });
        }
        discard await timer::sleep(Duration::from_millis(5));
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
    var inner_g = Group<ErasedOp<i32>>::new(3);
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
    var iso_g = Group<ErasedOp<i32>>::new(1);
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

static ZST_DROPS: Atomic<u32> = Atomic::new(0);

struct ZstDropOp: Operation {
}
type ZstDropOp::Output = i32;

mut fn ZstDropOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: 77 };
}

drop fn ZstDropOp(self: &mut ZstDropOp) {
    discard ZST_DROPS.fetch_add_wrapping_explicit(1, .acq_rel);
}

struct DroppedCustomOp: Operation {
    drops: AtomicShared<Atomic<u32>>;
}
type DroppedCustomOp::Output = i32;

mut fn DroppedCustomOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::pending;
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
    var g = Group<ErasedOp<i32>>::new(2);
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
    discard await timer::sleep(Duration::from_millis(20));
    trig.cancel();
    return 1;
}

async fn suite(): i32 {
    // 1. ErasedOp.in_buffer zero-alloc storage + drop semantics
    let drop_hits = AtomicShared::new(Atomic<u32>::new(0));
    var buf = ArrayList<u8>::new();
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
    var exec = LocalExecutor::new(32);
    let r_res = OsReactor::new();
    var reactor = match move r_res {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new failed"); return; },
    };

    let timed_cancelled = AtomicShared::new(Atomic<u32>::new(0));
    let outer_cs = CancelScope::new();
    var outer_group_task = Task::with_scope(run_timeout_group_op(timed_cancelled.clone()), outer_cs.scope());
    var cancel_timer_task = Task::new(cancel_after_20ms(outer_cs.canceller()));
    var root = Task::new(suite());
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
    let finished = AtomicShared::new(Atomic<u32>::new(0));
    var jg = Group<ErasedOp<Result<i32, IoError>>>::new(4);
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
    let inner_ok = AtomicShared::new(Atomic<bool>::new(false));
    var outer_g = Group<ErasedOp<i32>>::new(2);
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

struct ConstOp: Operation {
    v: i32;
}
type ConstOp::Output = i32;
mut fn ConstOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.v };
}

fn main(): void {
    var g = Group<ConstOp>::new(2);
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

ref struct MutBorrowOp: Operation {
    target: &mut i32;
}
type MutBorrowOp::Output = i32;
mut fn MutBorrowOp.poll(_cx: &mut Cx): Poll<i32> {
    *self.target += 1;
    return Poll<i32>::ready { value: *self.target };
}

fn main(): void {
    var x: i32 = 10;
    var g = Group<MutBorrowOp>::new(2);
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

ref struct MutBorrowOp: Operation {
    target: &mut i32;
}
type MutBorrowOp::Output = i32;
mut fn MutBorrowOp.poll(_cx: &mut Cx): Poll<i32> {
    *self.target += 1;
    return Poll<i32>::ready { value: *self.target };
}

fn main(): void {
    var x: i32 = 10;
    var g = Group<MutBorrowOp>::new(2);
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

struct ConstOp: Operation {
    v: i32;
}
type ConstOp::Output = i32;
mut fn ConstOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.v };
}

fn need_transfer<T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>::new(2);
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

struct ConstOp: Operation {
    v: i32;
}
type ConstOp::Output = i32;
mut fn ConstOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.v };
}

fn need_transfer<T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>::new(2);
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

struct ConstOp: Operation {
    v: i32;
}
type ConstOp::Output = i32;
mut fn ConstOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.v };
}

fn need_transfer<T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>::new(2);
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

struct ConstOp: Operation {
    v: i32;
}
type ConstOp::Output = i32;
mut fn ConstOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.v };
}

fn need_transfer<ref T: Transfer>(_v: T): void {}

fn main(): void {
    var g = Group<ConstOp>::new(2);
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

struct ConstOp: Operation {
    v: i32;
}
type ConstOp::Output = i32;
mut fn ConstOp.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::ready { value: self.v };
}

fn main(): void {
    let max_u: usize = ~0;
    var g = Group<ConstOp>::new(max_u);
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
struct IdleSleeperOp: Operation {
    polls: AtomicShared<Atomic<u64>>;
    completed: bool;
}
type IdleSleeperOp::Output = u64;

mut fn IdleSleeperOp.poll(_cx: &mut Cx): Poll<u64> {
    if (self.completed) {
        return Poll<u64>::ready { value: 0 };
    }
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return Poll<u64>::pending;
}

// FIFO & self-wake / cross-thread wake stress op
struct ChannelWorkerOp: Operation {
    id: usize;
    waker_slot: AtomicShared<Atomic<usize>>;
    wake_ptr: usize;
    remaining_ticks: u64;
    polls_seen: AtomicShared<Atomic<u64>>;
    mid_poll_hook: bool;
    self_wake_count: u64;
}
type ChannelWorkerOp::Output = u64;

mut fn ChannelWorkerOp.poll(cx: &mut Cx): Poll<u64> {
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
        return Poll<u64>::pending;
    }
    if (self.mid_poll_hook && self.self_wake_count >= 3) {
        return Poll<u64>::ready { value: self.self_wake_count };
    }
    let done_so_far = self.polls_seen.get().load_explicit(.acquire);
    if (done_so_far >= self.remaining_ticks) {
        return Poll<u64>::ready { value: done_so_far };
    }
    return Poll<u64>::pending;
}

struct FifoMarkerOp: Operation {
    tag: u64;
    seq_acc: AtomicShared<Atomic<u64>>;
    ready_to_finish: AtomicShared<Atomic<bool>>;
}
type FifoMarkerOp::Output = u64;

mut fn FifoMarkerOp.poll(_cx: &mut Cx): Poll<u64> {
    if (!self.ready_to_finish.get().load_explicit(.acquire)) {
        return Poll<u64>::pending;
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
    return Poll<u64>::ready { value: self.tag };
}

fn main(): void {
    // 1. O(ready) non-scanning verification: 1999 idle tasks + 1 active task
    {
        var exec = LocalExecutor::new(2048);
        let idle_polls = AtomicShared::new(Atomic<u64>::new(0));
        var idle_tasks = ArrayList<Task<IdleSleeperOp>>::new();
        idle_tasks.reserve(1999);
        var i: usize = 0;
        while (i < 1999) {
            idle_tasks.push_within_capacity(Task::new(IdleSleeperOp { polls: idle_polls.clone(), completed: false }));
            i += 1;
        }
        i = 0;
        while (i < 1999) {
            unsafe {
                assert(exec.spawn_slot(&mut idle_tasks[i]), "spawn idle task");
            }
            i += 1;
        }
        var active_polls = AtomicShared::new(Atomic<u64>::new(0));
        var hook_ready = AtomicShared::new(Atomic<usize>::new(0));
        var self_wake_task = Task::new(ChannelWorkerOp {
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
        var exec = LocalExecutor::new(8);
        let seq = AtomicShared::new(Atomic<u64>::new(0));
        let ready = AtomicShared::new(Atomic<bool>::new(true));
        var t1 = Task::new(FifoMarkerOp { tag: 1, seq_acc: seq.clone(), ready_to_finish: ready.clone() });
        var t2 = Task::new(FifoMarkerOp { tag: 2, seq_acc: seq.clone(), ready_to_finish: ready.clone() });
        var t3 = Task::new(FifoMarkerOp { tag: 3, seq_acc: seq.clone(), ready_to_finish: ready.clone() });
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
        var exec = LocalExecutor::new(16);
        var slot0: Waker? = null;
        var slot1: Waker? = null;
        var slot2: Waker? = null;
        var slot3: Waker? = null;
        var flags = ArrayList<AtomicShared<Atomic<usize>>>::new();
        var counts = ArrayList<AtomicShared<Atomic<u64>>>::new();
        var tasks = ArrayList<Task<ChannelWorkerOp>>::new();
        var k: usize = 0;
        while (k < 4) {
            flags.push(AtomicShared::new(Atomic<usize>::new(0)));
            counts.push(AtomicShared::new(Atomic<u64>::new(0)));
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
        tasks.push(Task::new(ChannelWorkerOp { id: 0, waker_slot: flags[0].clone(), wake_ptr: a0, remaining_ticks: 25, polls_seen: counts[0].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        tasks.push(Task::new(ChannelWorkerOp { id: 1, waker_slot: flags[1].clone(), wake_ptr: a1, remaining_ticks: 25, polls_seen: counts[1].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        tasks.push(Task::new(ChannelWorkerOp { id: 2, waker_slot: flags[2].clone(), wake_ptr: a2, remaining_ticks: 25, polls_seen: counts[2].clone(), mid_poll_hook: false, self_wake_count: 0 }));
        tasks.push(Task::new(ChannelWorkerOp { id: 3, waker_slot: flags[3].clone(), wake_ptr: a3, remaining_ticks: 25, polls_seen: counts[3].clone(), mid_poll_hook: false, self_wake_count: 0 }));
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
        let stop_flag = AtomicShared::new(Atomic<bool>::new(false));
        let sf_a = stop_flag.clone();
        let sf_b = stop_flag.clone();

        let th_a = thread::start(fn [move w0, move w1, move sf_a](): i32 {
            var n: usize = 0;
            while (!sf_a.get().load_explicit(.acquire) && n < 2000) {
                if let a = &w0 { a.clone().wake(); }
                if let b = &w1 { b.clone().wake(); }
                n += 1;
                if (n % 20 == 0) {
                    thread::sleep(Duration::from_millis(1));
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
                    thread::sleep(Duration::from_millis(1));
                }
            }
            discard move w2;
            discard move w3;
            return 0;
        });

        // Drive executor on main thread concurrently with background cross-thread wakeups until all 4 reach 25 polls!
        let start = Instant::now();
        while (exec.len() > 0) {
            discard exec.run_for(Duration::from_millis(2));
            if (Instant::now().duration_since(start).as_millis() > 5000) {
                break;
            }
            if (exec.len() > 0) {
                thread::sleep(Duration::from_millis(1));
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
            stdlib_dir = _AGNI_REPO_ROOT / "stdlib" / "std"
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

    return [("GroupLocalTests", L106cGroupLocalTests)]


def _section_cancellation() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.7 tests: ambient Cx.scope, child propagation, timeout, cancel_scope, shield, checkpoint, yield_now, linear traces."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    def _default_compiler() -> Path:
        env_c = os.environ.get("AGNI_CLI")
        if env_c and Path(env_c).is_file():
            return Path(env_c).resolve()
        root = _AGNI_REPO_ROOT
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = root / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (root / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class L107CancellationTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_7-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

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

struct ParkUntilCancelOp: Operation {
    parked: AtomicShared<Atomic<bool>>;
    polls: AtomicShared<Atomic<u32>>;
}
type ParkUntilCancelOp::Output = Result<u32, IoError>;

fn is_cancelled(e: IoError): bool {
    return match (e.kind) {
        .cancelled => true,
        _ => false,
    };
}

mut fn ParkUntilCancelOp.poll(cx: &mut Cx): Poll<Result<u32, IoError>> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if let r = cx.reason() {
        return Poll<Result<u32, IoError>>::ready { value: err(r.to_io_error()) };
    }
    self.parked.get().store_explicit(true, .release);
    return Poll<Result<u32, IoError>>::pending;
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
        let root = CancelScope::new();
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
    var leaked_child_scope = Scope::none();
    {
        let p = CancelScope::new();
        let ch = p.child();
        leaked_child_scope = ch.scope();
        assert(!leaked_child_scope.is_cancelled(), "child scope live before parent drop");
    }
    assert(leaked_child_scope.is_cancelled(), "dropping scope cancels it cleanly");

    // 3. Cross-thread Canceller wakes parked task::block_on_ctx without spinning.
    {
        let root = CancelScope::new();
        let child = root.child();
        let trig = child.canceller();
        let parked = AtomicShared::new(Atomic<bool>::new(false));
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let parked_w = parked.clone();
        let worker = thread::start(fn [move trig, move parked_w](): i32 {
            while (!parked_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration::from_millis(1));
            }
            thread::sleep(Duration::from_millis(15));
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
        let root = CancelScope::new();
        let trig = root.canceller();
        let parked = AtomicShared::new(Atomic<bool>::new(false));
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let parked_w = parked.clone();
        let worker = thread::start(fn [move trig, move parked_w](): i32 {
            while (!parked_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration::from_millis(1));
            }
            thread::sleep(Duration::from_millis(15));
            trig.cancel();
            return 0;
        });
        var reactor = match (OsReactor::new()) {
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
        let scope = CancelScope::new();
        let trig = scope.canceller();
        let killer = thread::start(fn [move trig](): i32 {
            thread::sleep(Duration::from_millis(15));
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

struct NeverTrackedOp: Operation {
    drops: AtomicShared<Atomic<u32>>;
    polls: AtomicShared<Atomic<u32>>;
}
type NeverTrackedOp::Output = i32;

mut fn NeverTrackedOp.poll(_cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return Poll<i32>::pending;
}

drop fn NeverTrackedOp(self: &mut NeverTrackedOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

struct ReadyTrackedOp: Operation {
    drops: AtomicShared<Atomic<u32>>;
    polls: AtomicShared<Atomic<u32>>;
    val: i32;
}
type ReadyTrackedOp::Output = i32;

mut fn ReadyTrackedOp.poll(_cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    return Poll<i32>::ready { value: self.val };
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
    if let e = await timer::sleep(Duration::from_secs(5)) {
        return err(e);
    }
    return ok(1);
}

async fn narrowed_timeout_keeps_outer_live(): bool fails IoError {
    let drops = AtomicShared::new(Atomic<u32>::new(0));
    let polls = AtomicShared::new(Atomic<u32>::new(0));
    match (await task::timeout(Duration::from_millis(15), NeverTrackedOp { drops: drops.clone(), polls: polls.clone() })) {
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
        let drops = AtomicShared::new(Atomic<u32>::new(0));
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let res = task::block_on(
            task::timeout(Duration::from_millis(0), ReadyTrackedOp { drops: drops.clone(), polls: polls.clone(), val: 99 })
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
        let drops = AtomicShared::new(Atomic<u32>::new(0));
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let res = task::block_on(
            task::timeout(Duration::from_millis(500), ReadyTrackedOp { drops: drops.clone(), polls: polls.clone(), val: 77 })
        );
        match (res) {
            ok(v) => { assert(v == 77, "expected 77"); },
            err(_) => { assert(false, "fast op must succeed under 500ms timeout"); },
        }
        assert(drops.get().load_explicit(.acquire) == 1, "completed op released once");
    }

    // 3. Timeout bounding NeverTrackedOp aborts on expiry and drops inner once.
    {
        let drops = AtomicShared::new(Atomic<u32>::new(0));
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let res = task::block_on(
            task::timeout(Duration::from_millis(20), NeverTrackedOp { drops: drops.clone(), polls: polls.clone() })
        );
        match (res) {
            ok(_) => { assert(false, "NeverTrackedOp must time out"); },
            err(e) => { assert(is_timed_out(e), "expected timed_out"); },
        }
        assert(drops.get().load_explicit(.acquire) == 1, "aborted NeverTrackedOp released once");
    }

    // 4. Inner timeout expiry leaves outer scope uncancelled, plus nested timeout (outer shorter vs inner shorter).
    {
        let outer = CancelScope::new();
        let osc = outer.scope();
        match (task::block_on_ctx(&osc, narrowed_timeout_keeps_outer_live())) {
            ok(flag) => { assert(flag, "outer scope remained live"); },
            err(_) => { assert(false, "checkpoint should not fail after inner timeout"); },
        }

        let d_n = AtomicShared::new(Atomic<u32>::new(0));
        let p_n = AtomicShared::new(Atomic<u32>::new(0));
        let nested = task::block_on(
            task::timeout(
                Duration::from_millis(15),
                task::timeout(Duration::from_millis(500), NeverTrackedOp { drops: d_n.clone(), polls: p_n.clone() })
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
        let res = task::block_on(task::timeout(Duration::from_millis(15), cooperative_sleep_check()));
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
        let drops = AtomicShared::new(Atomic<u32>::new(0));
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let (scoped, cancel) = task::cancel_scope(NeverTrackedOp { drops: drops.clone(), polls: polls.clone() });
        let worker = thread::start(fn [move cancel](): i32 {
            thread::sleep(Duration::from_millis(20));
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
    if (await timer::sleep(Duration::from_millis(15)) != null) {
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
    discard await timer::sleep(Duration::from_millis(30));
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
    discard await timer::sleep(Duration::from_secs(5));
    return 99;
}

struct CountedSleepOp: Operation {
    polls: AtomicShared<Atomic<u32>>;
    inner: timer::Sleep;
}
type CountedSleepOp::Output = i32;

mut fn CountedSleepOp.poll(cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    match (self.inner.poll(cx)) {
        .ready { value: _ } => { return Poll<i32>::ready { value: 55 }; },
        .pending => { return Poll<i32>::pending; },
    }
}

struct SlowInitPollOp: Operation {
    polls: AtomicShared<Atomic<u32>>;
    drops: AtomicShared<Atomic<u32>>;
}
type SlowInitPollOp::Output = i32;

mut fn SlowInitPollOp.poll(_cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    thread::sleep(Duration::from_millis(20));
    return Poll<i32>::pending;
}

drop fn SlowInitPollOp(self: &mut SlowInitPollOp) {
    discard self.drops.get().fetch_add_wrapping_explicit(1, .acq_rel);
}

struct CancelOnceShieldOp: Operation {
    polls: AtomicShared<Atomic<u32>>;
    trigger: Canceller;
    fired: bool;
    inner: timer::Sleep;
}
type CancelOnceShieldOp::Output = i32;

mut fn CancelOnceShieldOp.poll(cx: &mut Cx): Poll<i32> {
    discard self.polls.get().fetch_add_wrapping_explicit(1, .acq_rel);
    if (!self.fired) {
        self.fired = true;
        self.trigger.cancel();
    }
    match (self.inner.poll(cx)) {
        .ready { value: _ } => { return Poll<i32>::ready { value: 88 }; },
        .pending => { return Poll<i32>::pending; },
    }
}

fn main(): void {
    // 1. Pre-cancelled / mid-cancelled outer scope still lets shield run and exit with pending cancel preserved.
    {
        let cs = CancelScope::new();
        let c = cs.canceller();
        let sc = cs.scope();
        let flag = AtomicShared::new(Atomic<bool>::new(false));
        let res = task::block_on_ctx(&sc, shielded_cleanup_section(move c, flag.clone()));
        assert(flag.get().load_explicit(.acquire), "shielded section finished");
        match (res) {
            ok(_) => { assert(false, "post-shield checkpoint must observe outer cancel"); },
            err(e) => { assert(is_cancelled(e), "post-shield error must be cancelled"); },
        }
    }

    // 2. Outer timeout wraps shield: shield completes 30ms sleep un-aborted, post-shield sees .timed_out.
    {
        let flag = AtomicShared::new(Atomic<bool>::new(false));
        let res = task::block_on(task::timeout(Duration::from_millis(5), shield_vs_outer_timeout(flag.clone())));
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
        let outer = CancelScope::new();
        outer.cancel();
        let osc = outer.scope();
        let ok_res = task::block_on_ctx(&osc, task::shield_for(Duration::from_millis(200), check_only()));
        match (ok_res) {
            ok(v) => { assert(v == 11, "shield_for ignored outer cancel"); },
            err(_) => { assert(false, "shield_for within budget should succeed"); },
        }

        let slow_res = task::block_on_ctx(&osc, task::shield_for(Duration::from_millis(15), sleep_long()));
        match (slow_res) {
            ok(_) => { assert(false, "shield_for own deadline must expire"); },
            err(e) => { assert(is_timed_out(e), "shield_for timed_out"); },
        }
    }

    // 4. Regression: shield under ALREADY EXPIRED outer Scope::timeout(0ms) must sleep cleanly without spinning or deadlocking.
    {
        let expired_scope = Scope::timeout(Duration::from_millis(0));
        let p_block = AtomicShared::new(Atomic<u32>::new(0));
        let v_block = task::block_on_ctx(
            &expired_scope,
            task::shield(CountedSleepOp { polls: p_block.clone(), inner: timer::sleep(Duration::from_millis(20)) })
        );
        assert(v_block == 55, "block_on_ctx expired outer deadline shielded sleep finished");
        assert(p_block.get().load_explicit(.acquire) <= 4, "block_on_ctx shield must not busy-spin on expired deadline");

        let p_react = AtomicShared::new(Atomic<u32>::new(0));
        var reactor = match (OsReactor::new()) {
            ok(r) => move r,
            err(_) => { assert(false, "OsReactor.new failed"); return; },
        };
        let r_res = reactor.block_on_ctx(
            &expired_scope,
            task::shield(CountedSleepOp { polls: p_react.clone(), inner: timer::sleep(Duration::from_millis(20)) })
        );
        match (r_res) {
            ok(v) => { assert(v == 55, "reactor block_on_ctx expired outer deadline shielded sleep finished"); },
            err(_) => { assert(false, "reactor wait failed"); },
        }
        assert(p_react.get().load_explicit(.acquire) <= 4, "OsReactor shield must park cleanly on expired deadline");
    }

    // 5. Regression: already-cancelled CancelScoped wrapping shield must not spin re-arming hook_waker.
    {
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let dummy = CancelScope::new();
        let (scoped, sc_trig) = task::cancel_scope(
            task::shield(
                CancelOnceShieldOp {
                    polls: polls.clone(),
                    trigger: dummy.canceller(),
                    fired: false,
                    inner: timer::sleep(Duration::from_millis(20)),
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
        let polls = AtomicShared::new(Atomic<u32>::new(0));
        let drops = AtomicShared::new(Atomic<u32>::new(0));
        let res = task::block_on(
            task::shield_for(
                Duration::from_millis(5),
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
    return AtomicShared::new(TraceCounters {
        commits: Atomic<u32>::new(0),
        rollbacks: Atomic<u32>::new(0),
        drops: Atomic<u32>::new(0),
    });
}

linear struct LinearLease {
    id: u32;
    committed: bool;
    counts: AtomicShared<TraceCounters>;
}

move fn LinearLease.commit() {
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

struct ParkNeverOp: task::Operation {
    ready_flag: AtomicShared<Atomic<bool>>;
}
type ParkNeverOp::Output = i32;

mut fn ParkNeverOp.poll(_cx: &mut task::Cx): task::Poll<i32> {
    self.ready_flag.get().store_explicit(true, .release);
    return task::Poll<i32>::pending;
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
    discard await timer::sleep(Duration::from_millis(5));
    if (cancel_at_step == 3) {
        trigger.cancel();
        try await task::checkpoint();
    }

    (move second).commit();
    return ok(7);
}

async fn sleep_forever_io(): i32 fails IoError {
    if let e = await timer::sleep(Duration::from_secs(5)) {
        return err(e);
    }
    return ok(1);
}

async fn sleep_forever_code(): u8 {
    if let e = await timer::sleep(Duration::from_secs(5)) {
        return match (e.kind) {
            .cancelled => 1,
            .timed_out => 2,
            _ => 3,
        };
    }
    return 0;
}

fn main(): void {
    // Trace 1: Dropped BEFORE polling (both direct drop and Duration::from_millis(0) timeout).
    {
        let c_param = new_counters();
        let op_param = consume_after_yield(make_lease(10, c_param.clone()));
        let expired = task::block_on(task::timeout(Duration::from_millis(0), move op_param));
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
        let cs = CancelScope::new();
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
        let cs = CancelScope::new();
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
        let cs = CancelScope::new();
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
        let cs = CancelScope::new();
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
        let parked = AtomicShared::new(Atomic<bool>::new(false));
        let parked_w = parked.clone();
        let (scoped, cancel) = task::cancel_scope(
            consume_after_mid_cancel(make_lease(9, c_mid.clone()), parked.clone())
        );
        let worker = thread::start(fn [move cancel, move parked_w](): i32 {
            while (!parked_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration::from_millis(1));
            }
            thread::sleep(Duration::from_millis(10));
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
        let cs = CancelScope::new();
        let trig = cs.canceller();
        var ex = LocalExecutor::new(4);
        var t = Task::with_scope(sleep_forever_code(), cs.scope());
        unsafe {
            assert(ex.spawn_slot(&mut t), "spawn_slot succeeded");
        }
        var reactor = match (OsReactor::new()) {
            ok(r) => move r,
            err(_) => { assert(false, "OsReactor.new failed"); return; },
        };
        let worker = thread::start(fn [move trig](): i32 {
            thread::sleep(Duration::from_millis(20));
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
        let src = context::CancelSource::new();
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
            thread::sleep(Duration::from_millis(20));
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
            stdlib_dir = _AGNI_REPO_ROOT / "stdlib" / "std"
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

    return [("CancellationTests", L107CancellationTests)]


def _section_defer_await() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.8 Part 1 tests: `defer await` execution across normal/error/cancel exits, LIFO order, abrupt drop, and rejections."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_bin(name: str) -> Path:
        exe = f"{name}.exe" if os.name == "nt" else name
        cand = get_compiler().parent / exe
        if cand.is_file():
            return cand.resolve()
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / exe).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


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

struct PushMultiPoll: Operation {
    step: u32;
    polls_needed: u32;
    code: u64;
    log: AtomicShared<Atomic<u64>>;
    cancelled_seen: AtomicShared<Atomic<bool>>?;
}
type PushMultiPoll::Output = i32;

mut fn PushMultiPoll.poll(cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        if let seen = &self.cancelled_seen {
            seen.get().store_explicit(true, .release);
        }
        return Poll<i32>::ready { value: -1 };
    }
    self.step += 1;
    if (self.step < self.polls_needed) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    push_digit(&self.log, self.code);
    return Poll<i32>::ready { value: self.code as i32 };
}

struct TrackedOp: Operation {
    step: u32;
    id: u64;
    drop_id: u64;
    log: AtomicShared<Atomic<u64>>?;
    abort_on_cancel: bool;
}
type TrackedOp::Output = i32;

mut fn TrackedOp.poll(cx: &mut Cx): Poll<i32> {
    if (self.abort_on_cancel && cx.is_cancelled()) {
        return Poll<i32>::ready { value: -1 };
    }
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    if (self.id != 0) {
        if let l = &self.log {
            push_digit(l, self.id);
        }
    }
    return Poll<i32>::ready { value: self.id as i32 };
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
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
                AGNI_FMT_ENGINE="cxx",
            )

        def invoke(self, *args):
            return subprocess.run(
                [str(CLI), *args],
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
    let log1 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let val1 = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    let r1 = task::block_on(with_exits(1, val1.clone(), log1.clone()));
    match r1 {
        ok(v) => { if (v != 77) { return 1; } },
        err(_) => { return 2; },
    }
    if (log1.get().load_explicit(.acquire) != 654321) { return 3; }

    // Mode 2: try failure -> same LIFO 654321
    let log2 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let val2 = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    let r2 = task::block_on(with_exits(2, val2.clone(), log2.clone()));
    match r2 {
        ok(_) => { return 4; },
        err(_) => {},
    }
    if (log2.get().load_explicit(.acquire) != 654321) { return 5; }

    // Mode 0: inner block (6, 5), 2 loop passes (8, 8), then normal return: 7 (sync defer, adds 100 to val0 AFTER return expr read), 4, 3, 2, 1
    let log0 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let val0 = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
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
struct PendingWaiter: Operation {
    polls: u32;
    cancel_on_poll: u32;
    canceller: Canceller;
}
type PendingWaiter::Output = Result<i32, IoError>;

mut fn PendingWaiter.poll(cx: &mut Cx): Poll<Result<i32, IoError>> {
    if let r = cx.reason() {
        return Poll<Result<i32, IoError>>::ready { value: err(r.to_io_error()) };
    }
    self.polls += 1;
    if (self.polls == self.cancel_on_poll) {
        self.canceller.cancel();
    }
    if (self.polls < 4) {
        cx.waker().wake();
        return Poll<Result<i32, IoError>>::pending;
    }
    return Poll<Result<i32, IoError>>::ready { value: ok(0) };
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

struct SpinSlowly: Operation {
    polls: u32;
    log: AtomicShared<Atomic<u64>>;
    saw_cancel: AtomicShared<Atomic<bool>>;
}
type SpinSlowly::Output = i32;

mut fn SpinSlowly.poll(cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        self.saw_cancel.get().store_explicit(true, .release);
    }
    self.polls += 1;
    if (self.polls < 3) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    push_digit(&self.log, 4);
    return Poll<i32>::ready { value: 1 };
}

async fn expired_timeout_cleanup(
    log: AtomicShared<Atomic<u64>>,
    saw_cancel: AtomicShared<Atomic<bool>>,
): i32 {
    defer await SpinSlowly { polls: 0, log: move log, saw_cancel: move saw_cancel };
    // Burn past the short 1ms outer timeout before hitting exit.
    let start = time::Instant::now();
    while (time::Instant::now().duration_since(start) < Duration::from_millis(5)) {}
    discard await task::checkpoint();
    return 1;
}

fn main(): i32 {
    // 1. CancelScope triggers mid-task -> try exits -> defer await runs shielded to completion!
    let log2 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let saw_cancel2 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let cs = CancelScope::new();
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
    let log3 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let saw_in3 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let saw_after3 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let cs3 = CancelScope::new();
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
    let log4 = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    let saw_cancel4 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let res4 = task::block_on(
        task::timeout(
            Duration::from_millis(1),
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
    let w = Waker::noop();
    var cx = Cx::from_waker(&w);

    // Case A: drop while suspended before defer await -> drops $awaiting (4), b (2), sync defer (7), a (1), skips async defer (9)
    let log_a = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
    {
        var op = two_phase(log_a.clone());
        match op.poll(&mut cx) {
            .pending => {},
            .ready { value: _ } => { return 1; },
        }
    }
    if (log_a.get().load_explicit(.acquire) != 4271) { return 2; }

    // Case B: drop while suspended mid-way INSIDE defer await -> drops child TrackedOp (5) and a (1) once!
    let log_b = AtomicShared<Atomic<u64>>::new(Atomic<u64>::new(0));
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

    return [("DeferAwaitTests", L108DeferAwaitTests)]


def _section_tls_close_notify() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.8 Part 2 tests: `AsyncTlsStream.close_notify` under `defer await` and shielded `shield_for` grace."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        if env := os.environ.get("AGNI_CLI", "").strip():
            return Path(env).resolve(strict=True)
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        raise RuntimeError("agni executable not found")


    def _find_vendor_stage(compiler: Path) -> Path | None:
        candidates: list[Path] = []
        if env := os.environ.get("AGNI_INTERNAL_VENDOR_ROOT", "").strip():
            candidates.append(Path(env).expanduser().resolve())
        candidates.extend([
            compiler.parent / "vendor-stage",
            compiler.parent.parent / "vendor-stage",
            ROOT / "build-release" / "vendor-stage",
        ])
        if len(ROOT.parents) > 1:
            candidates.append(ROOT.parents[1] / "cairn" / "build-release" / "vendor-stage")
        for cand in candidates:
            if (cand / "aws-lc" / "DEPS").is_file() or (cand / "aws-lc").is_dir():
                return cand
        return None


    COMPILER = get_compiler()
    VENDOR_STAGE = _find_vendor_stage(COMPILER)
    HAS_AWS_LC = VENDOR_STAGE is not None


    TLS_PRELUDE = """module main;
import std::collection::ArrayList;
import std::io::error as io;
import std::memory::core as memory;
import std::memory::core::InteriorMut;
import std::net::async_tcp::AsyncRead;
import std::net::async_tcp::AsyncWrite;
import std::net::async_tls::AsyncTlsStream;
import std::net::tls;
import std::shared::Shared;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::task;
import std::task::CancelScope;
import std::time::Duration;

struct PipeCore {
    c2s: ArrayList<u8>;
    c2s_pos: usize;
    s2c: ArrayList<u8>;
    s2c_pos: usize;
    c_closed: bool;
    s_closed: bool;
    stall_c_write: bool;
    c_clear_write_calls: usize;
    c_write_bytes_total: usize;
    c_read_waker: task::Waker?;
    s_read_waker: task::Waker?;
    c_write_waker: task::Waker?;
    s_write_waker: task::Waker?;
}

fn PipeCore::new(): Shared<InteriorMut<PipeCore>> {
    return Shared::new(
        InteriorMut::new(
            PipeCore {
                c2s: ArrayList<u8>::new(),
                c2s_pos: 0,
                s2c: ArrayList<u8>::new(),
                s2c_pos: 0,
                c_closed: false,
                s_closed: false,
                stall_c_write: false,
                c_clear_write_calls: 0,
                c_write_bytes_total: 0,
                c_read_waker: null,
                s_read_waker: null,
                c_write_waker: null,
                s_write_waker: null,
            }
        )
    );
}

struct PipeStream: AsyncRead, AsyncWrite {
    core: Shared<InteriorMut<PipeCore>>;
    is_client: bool;
}

fn wake_opt(wk: &mut (task::Waker?)) {
    if let w = memory::replace<task::Waker?>(wk, null) {
        w.wake();
    }
}

fn compact_if_empty(buf: &mut ArrayList<u8>, pos: &mut usize) {
    if (*pos >= buf.len()) {
        buf.clear();
        *pos = 0;
    }
}

pub mut fn PipeStream::AsyncRead.poll_read(
    cx: &mut task::Cx,
    buf: SliceMut<u8>
): task::Poll<Result<usize, io::IoError>> {
    if (buf.len() == 0) {
        return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
    }
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            let avail = (*c).s2c.len() - (*c).s2c_pos;
            if (avail == 0) {
                if ((*c).s_closed) {
                    return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
                }
                (*c).c_read_waker = cx.waker().clone();
                return task::Poll<Result<usize, io::IoError>>::pending;
            }
            var take = avail;
            if (take > buf.len()) { take = buf.len(); }
            var i: usize = 0;
            while (i < take) {
                buf[i] = (*c).s2c[(*c).s2c_pos + i];
                i += 1;
            }
            (*c).s2c_pos += take;
            compact_if_empty(&mut (*c).s2c, &mut (*c).s2c_pos);
            wake_opt(&mut (*c).s_write_waker);
            return task::Poll<Result<usize, io::IoError>>::ready { value: ok(take) };
        } else {
            let avail = (*c).c2s.len() - (*c).c2s_pos;
            if (avail == 0) {
                if ((*c).c_closed) {
                    return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
                }
                (*c).s_read_waker = cx.waker().clone();
                return task::Poll<Result<usize, io::IoError>>::pending;
            }
            var take = avail;
            if (take > buf.len()) { take = buf.len(); }
            var i: usize = 0;
            while (i < take) {
                buf[i] = (*c).c2s[(*c).c2s_pos + i];
                i += 1;
            }
            (*c).c2s_pos += take;
            compact_if_empty(&mut (*c).c2s, &mut (*c).c2s_pos);
            wake_opt(&mut (*c).c_write_waker);
            return task::Poll<Result<usize, io::IoError>>::ready { value: ok(take) };
        }
    }
}

pub mut fn PipeStream::AsyncRead.clear_read_watch() {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_read_waker = null;
        } else {
            (*c).s_read_waker = null;
        }
    }
}

pub mut fn PipeStream::AsyncWrite.poll_write(
    cx: &mut task::Cx,
    bytes: Slice<u8>
): task::Poll<Result<usize, io::IoError>> {
    if (bytes.len() == 0) {
        return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
    }
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            if ((*c).stall_c_write) {
                (*c).c_write_waker = cx.waker().clone();
                return task::Poll<Result<usize, io::IoError>>::pending;
            }
            if ((*c).c_closed) {
                return task::Poll<Result<usize, io::IoError>>::ready {
                    value: err(io::IoError { kind: .broken_pipe, code: 0 }),
                };
            }
            var i: usize = 0;
            while (i < bytes.len()) {
                (*c).c2s.push(bytes[i]);
                i += 1;
            }
            (*c).c_write_bytes_total += bytes.len();
            wake_opt(&mut (*c).s_read_waker);
            return task::Poll<Result<usize, io::IoError>>::ready { value: ok(bytes.len()) };
        } else {
            if ((*c).s_closed) {
                return task::Poll<Result<usize, io::IoError>>::ready {
                    value: err(io::IoError { kind: .broken_pipe, code: 0 }),
                };
            }
            var i: usize = 0;
            while (i < bytes.len()) {
                (*c).s2c.push(bytes[i]);
                i += 1;
            }
            wake_opt(&mut (*c).c_read_waker);
            return task::Poll<Result<usize, io::IoError>>::ready { value: ok(bytes.len()) };
        }
    }
}

pub mut fn PipeStream::AsyncWrite.poll_flush(_cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>::ready { value: null };
}

pub mut fn PipeStream::AsyncWrite.poll_shutdown(_cx: &mut task::Cx): task::Poll<io::IoError?> {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_closed = true;
            wake_opt(&mut (*c).s_read_waker);
        } else {
            (*c).s_closed = true;
            wake_opt(&mut (*c).c_read_waker);
        }
    }
    return task::Poll<io::IoError?>::ready { value: null };
}

pub mut fn PipeStream::AsyncWrite.clear_write_watch() {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_write_waker = null;
            (*c).c_clear_write_calls += 1;
        } else {
            (*c).s_write_waker = null;
        }
    }
}

struct TlsCtxPair {
    srv: tls::ServerContext;
    cli: tls::ClientContext;
}

fn make_tls_pair(): TlsCtxPair? {
    let names: StringView[1] = ["localhost"];
    let id = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) {
        ok(v) => move v,
        err(_) => { return null; },
    };
    let pin = id.cert_hash();
    let srv_ctx = match tls::ServerContext::new(tls::ServerConfig::new(move id)) {
        ok(c) => move c,
        err(_) => { return null; },
    };
    let cli_ctx = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::pinned_one(pin))) {
        ok(c) => move c,
        err(_) => { return null; },
    };
    return TlsCtxPair { srv: move srv_ctx, cli: move cli_ctx };
}
"""


    class L108TlsCloseNotifyTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_8_tls-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            if VENDOR_STAGE is not None:
                self.env["AGNI_INTERNAL_VENDOR_ROOT"] = str(VENDOR_STAGE)
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=180,
            )

        def check_targets(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            for target in ("windows-x64", "linux-x64"):
                res = self.invoke(
                    "check",
                    str(src),
                    "--target",
                    target,
                    "--std-root",
                    str(STD_ROOT),
                    "--cache-root",
                    str(self.root / f"cache-{target}"),
                )
                self.assertEqual(res.returncode, 0, (name, target, res.stdout, res.stderr))

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            for mode in ("debug", "release"):
                exe = self.root / (f"{name}_{mode}.exe" if os.name == "nt" else f"{name}_{mode}")
                flags = [
                    "build",
                    str(src),
                    "--std-root",
                    str(STD_ROOT),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(self.root / f"cache-{mode}"),
                ]
                if mode == "release":
                    flags.append("--release")
                res = self.invoke(*flags)
                self.assertEqual(res.returncode, 0, (name, mode, res.stdout, res.stderr))
                run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, expected_exit, (name, mode, run.stdout, run.stderr))

        def test_cross_target_windows_and_linux(self):
            src = self.root / "cross_check.agni"
            src.write_text(
                """module main;
import std::io::error as io;
import std::net::async_tcp::AsyncRead;
import std::net::async_tcp::AsyncWrite;
import std::net::async_tls::AsyncTlsStream;
import std::net::tls;
import std::task;
import std::time::Duration;

struct DummyStream: AsyncRead, AsyncWrite { x: i32; }
mut fn DummyStream.poll_read(_cx: &mut task::Cx, _buf: SliceMut<u8>): task::Poll<Result<usize, io::IoError>> {
    return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
}
mut fn DummyStream.clear_read_watch() {}
mut fn DummyStream.poll_write(_cx: &mut task::Cx, bytes: Slice<u8>): task::Poll<Result<usize, io::IoError>> {
    return task::Poll<Result<usize, io::IoError>>::ready { value: ok(bytes.len()) };
}
mut fn DummyStream.poll_flush(_cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>::ready { value: null };
}
mut fn DummyStream.poll_shutdown(_cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>::ready { value: null };
}
mut fn DummyStream.clear_write_watch() {}

async fn handler_default(stream: &mut AsyncTlsStream<DummyStream>): i32 fails tls::TlsError {
    defer discard await stream.close_notify();
    discard await stream.flush();
    return ok(1);
}

async fn handler_grace(stream: &mut AsyncTlsStream<DummyStream>): i32 fails tls::TlsError {
    defer discard await stream.close_notify_with_grace(Duration::from_millis(50));
    discard await stream.flush();
    return ok(2);
}

fn main(): i32 {
    return 0;
}
""",
                encoding="utf-8",
            )
            for target in ("windows-x64", "linux-x64"):
                res = self.invoke(
                    "check",
                    str(src),
                    "--target",
                    target,
                    "--std-root",
                    str(STD_ROOT),
                    "--cache-root",
                    str(self.root / f"cache-{target}"),
                )
                self.assertEqual(res.returncode, 0, (target, res.stdout, res.stderr))

        def test_graceful_and_cancel_shielded_close_notify(self):
            src = TLS_PRELUDE + """
async fn client_early_exit(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
): i32 fails tls::TlsError {
    var cli = try await AsyncTlsStream<PipeStream>::connect(ctx, "localhost", move pipe);
    defer discard await cli.close_notify();
    let msg: u8[5] = [104, 101, 108, 108, 111]; // "hello"
    match await cli.write_all(&msg[..]) {
        ok() => {},
        err(e) => { return err(tls::TlsError { kind: .io, io_kind: e.kind, detail: String::from("io") }); },
    }
    return ok(10);
}

async fn client_cancelled_shielded(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
    canceller: task::Canceller,
): i32 fails tls::TlsError {
    var cli = try await AsyncTlsStream<PipeStream>::connect(ctx, "localhost", move pipe);
    defer discard await cli.close_notify_with_grace(Duration::from_millis(500));
    let msg: u8[4] = [112, 105, 110, 103]; // "ping"
    match await cli.write_all(&msg[..]) {
        ok() => {},
        err(e) => { return err(tls::TlsError { kind: .io, io_kind: e.kind, detail: String::from("io") }); },
    }
    canceller.cancel();
    match await task::checkpoint() {
        ok() => {},
        err(e) => { return err(tls::TlsError { kind: .io, io_kind: e.kind, detail: String::from("io") }); },
    }
    return ok(0);
}

async fn server_expect_clean_eof(
    ctx: &tls::ServerContext,
    pipe: PipeStream,
    expected_len: usize,
    first_byte: u8,
): i32 {
    var srv = match await AsyncTlsStream<PipeStream>::accept(ctx, move pipe) {
        ok(s) => move s,
        err(_) => { return 20; },
    };
    var buf: u8[64] = [0; 64];
    var total: usize = 0;
    while (total < expected_len) {
        match await srv.read((&mut buf)[total..64]) {
            ok(n) => {
                if (n == 0) { return 21; }
                total += n;
            },
            err(_) => { return 22; },
        }
    }
    if (total != expected_len || buf[0] != first_byte) { return 23; }
    // Peer must have delivered TLS close_notify: next read returns ok(0), NOT err(.unexpected_eof)!
    match await srv.read(&mut buf[..]) {
        ok(n) => {
            if (n != 0) { return 24; }
        },
        err(_) => { return 25; },
    }
    return 0;
}

async fn run_client_early_exit(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
): i32 {
    match await client_early_exit(ctx, move pipe) {
        ok(v) => { return v; },
        err(_) => { return -1; },
    }
}

async fn run_client_cancelled_shielded(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
    canceller: task::Canceller,
): i32 {
    match await client_cancelled_shielded(ctx, move pipe, move canceller) {
        ok(_) => { return 3; },
        err(e) => {
            if let k = e.io_kind {
                match k {
                    .cancelled => { return 0; },
                    _ => { return 4; },
                }
            }
            return 5;
        },
    }
}

@task::local
async fn run_case_a(pair: &TlsCtxPair): i32 {
    let core = PipeCore::new();
    let cli_pipe = PipeStream { core: core.clone(), is_client: true };
    let srv_pipe = PipeStream { core: core.clone(), is_client: false };
    let (cr, sr) = await task::join(
        run_client_early_exit(&pair.cli, move cli_pipe),
        server_expect_clean_eof(&pair.srv, move srv_pipe, 5, 104),
    );
    if (cr != 10) { return 1; }
    if (sr != 0) { return 100 + sr; }
    return 0;
}

@task::local
async fn run_case_b(pair: &TlsCtxPair, canceller: task::Canceller): i32 {
    let core = PipeCore::new();
    let cli_pipe = PipeStream { core: core.clone(), is_client: true };
    let srv_pipe = PipeStream { core: core.clone(), is_client: false };
    // Run the server task under `task::shield` so cancelling the client's scope doesn't abort
    // `srv.read` via G3.5 cancel-safe reads before the client's shielded `close_notify` lands.
    let (cr, sr) = await task::join(
        run_client_cancelled_shielded(&pair.cli, move cli_pipe, move canceller),
        task::shield(server_expect_clean_eof(&pair.srv, move srv_pipe, 4, 112)),
    );
    if (cr != 0) { return cr; }
    if (sr != 0) { return 200 + sr; }
    return 0;
}

fn main(): i32 {
    if let pair = make_tls_pair() {
        let a = task::block_on(run_case_a(&pair));
        if (a != 0) { return a; }
        let cs = CancelScope::new();
        let scope = cs.scope();
        let b = task::block_on_ctx(&scope, run_case_b(&pair, cs.canceller()));
        if (b != 0) { return b; }
        return 0;
    }
    return 90;
}
"""
            self.check_targets("graceful_and_cancel_shielded", src)
            if HAS_AWS_LC:
                print(f"[L10.8] running real aws-lc runtime test (vendor-stage={VENDOR_STAGE})")
                self.build_and_run("graceful_and_cancel_shielded", src, expected_exit=0)
            elif os.environ.get("AGNI_REQUIRE_VENDOR") == "1":
                self.fail("AGNI_REQUIRE_VENDOR=1 set, but aws-lc vendor-stage was not found")
            else:
                print("[L10.8] aws-lc vendor-stage absent; real aws-lc runtime skipped (loopback mock covers state machine)")

        def test_grace_timeout_and_abrupt_drop(self):
            src = TLS_PRELUDE + """
struct HandshakeStreams {
    cli: AsyncTlsStream<PipeStream>;
    srv: AsyncTlsStream<PipeStream>;
}

async fn connect_opt(ctx: &tls::ClientContext, pipe: PipeStream): AsyncTlsStream<PipeStream>? {
    match await AsyncTlsStream<PipeStream>::connect(ctx, "localhost", move pipe) {
        ok(s) => { return move s; },
        err(_) => { return null; },
    }
}

async fn accept_opt(ctx: &tls::ServerContext, pipe: PipeStream): AsyncTlsStream<PipeStream>? {
    match await AsyncTlsStream<PipeStream>::accept(ctx, move pipe) {
        ok(s) => { return move s; },
        err(_) => { return null; },
    }
}

fn setup_handshake_pair(pair: &TlsCtxPair, core: Shared<InteriorMut<PipeCore>>): HandshakeStreams? {
    let cli_pipe = PipeStream { core: core.clone(), is_client: true };
    let srv_pipe = PipeStream { core: core.clone(), is_client: false };
    let (cr, sr) = task::block_on(
        task::join(
            connect_opt(&pair.cli, move cli_pipe),
            accept_opt(&pair.srv, move srv_pipe),
        )
    );
    if let c = move cr {
        if let s = move sr {
            return HandshakeStreams { cli: move c, srv: move s };
        }
        return null;
    }
    discard move sr;
    return null;
}

@task::local
async fn run_grace_timeout(
    cli_in: AsyncTlsStream<PipeStream>,
    core: Shared<InteriorMut<PipeCore>>,
    canceller: task::Canceller,
): i32 {
    var cli = move cli_in;
    // Simulate unresponsive peer whose socket stops accepting bytes; outer scope is ALSO cancelled.
    unsafe {
        let p = core.get().get_ptr();
        (*p).stall_c_write = true;
    }
    canceller.cancel();
    let res = await cli.close_notify_with_grace(Duration::from_millis(40));
    match move res {
        ok() => { return 32; },
        err(e) => {
            if let k = e.io_kind {
                match k {
                    .timed_out => {},
                    _ => { return 33; },
                }
            } else {
                return 34;
            }
        },
    }
    var clears: usize = 0;
    unsafe {
        let p = core.get().get_ptr();
        clears = (*p).c_clear_write_calls;
    }
    if (clears == 0) { return 35; }
    return 0;
}

async fn parked_client_with_defer(cli_in: AsyncTlsStream<PipeStream>): i32 {
    var cli = move cli_in;
    defer discard await cli.close_notify();
    var buf: u8[8] = [0; 8];
    discard await cli.read(&mut buf[..]);
    return 0;
}

fn test_grace_timeout(pair: &TlsCtxPair): i32 {
    let core = PipeCore::new();
    if let hs = setup_handshake_pair(pair, core.clone()) {
        let cs = CancelScope::new();
        let scope = cs.scope();
        let rc = task::block_on_ctx(&scope, run_grace_timeout(move hs.cli, move core, cs.canceller()));
        discard move hs.srv;
        return rc;
    }
    return 30;
}

fn test_abrupt_drop(pair: &TlsCtxPair): i32 {
    let core = PipeCore::new();
    if let hs = setup_handshake_pair(pair, core.clone()) {
        var bytes_before: usize = 0;
        unsafe {
            let p = core.get().get_ptr();
            bytes_before = (*p).c_write_bytes_total;
        }
        let w = task::Waker::noop();
        var cx = task::Cx::from_waker(&w);
        {
            var op = parked_client_with_defer(move hs.cli);
            match op.poll(&mut cx) {
                .pending => {},
                .ready { value: _ } => { discard move hs.srv; return 40; },
            }
            // Drop `op` abruptly mid-read: defer await MUST NOT run synchronously!
        }
        var bytes_after: usize = 0;
        unsafe {
            let p = core.get().get_ptr();
            bytes_after = (*p).c_write_bytes_total;
        }
        discard move hs.srv;
        if (bytes_after != bytes_before) { return 41; }
        return 0;
    }
    return 31;
}

fn main(): i32 {
    if let pair = make_tls_pair() {
        let c = test_grace_timeout(&pair);
        if (c != 0) { return c; }
        let d = test_abrupt_drop(&pair);
        if (d != 0) { return d; }
        return 0;
    }
    return 90;
}
"""
            self.check_targets("grace_timeout_and_abrupt_drop", src)
            if HAS_AWS_LC:
                print(f"[L10.8] running real aws-lc grace timeout runtime test (vendor-stage={VENDOR_STAGE})")
                self.build_and_run("grace_timeout_and_abrupt_drop", src, expected_exit=0)
            elif os.environ.get("AGNI_REQUIRE_VENDOR") == "1":
                self.fail("AGNI_REQUIRE_VENDOR=1 set, but aws-lc vendor-stage was not found")
            else:
                print("[L10.8] aws-lc vendor-stage absent; real aws-lc grace timeout runtime skipped (loopback mock covers state machine)")

        def test_loopback_shielded_close_state_machine_runtime(self):
            # Runnable in debug + release with zero external vendor libs: mirrors AsyncTlsStream's
            # `TlsCloseOutcome` + `TlsCloseNotifyOp` + `task::shield_for` + `clear_watches` over PipeStream.
            src = """module main;
import std::collection::ArrayList;
import std::io::error as io;
import std::memory::core as memory;
import std::memory::core::InteriorMut;
import std::net::async_tcp::AsyncRead;
import std::net::async_tcp::AsyncWrite;
import std::shared::Shared;
import std::task;
import std::task::CancelScope;
import std::time::Duration;

const CLOSE_NOTIFY_TAG: u8 = 254;

struct PipeCore {
    c2s: ArrayList<u8>;
    c2s_pos: usize;
    c_closed: bool;
    stall_c_write: bool;
    c_clear_write_calls: usize;
    c_clear_read_calls: usize;
    c_read_waker: task::Waker?;
    s_read_waker: task::Waker?;
    c_write_waker: task::Waker?;
}

fn PipeCore::new(): Shared<InteriorMut<PipeCore>> {
    return Shared::new(
        InteriorMut::new(
            PipeCore {
                c2s: ArrayList<u8>::new(),
                c2s_pos: 0,
                c_closed: false,
                stall_c_write: false,
                c_clear_write_calls: 0,
                c_clear_read_calls: 0,
                c_read_waker: null,
                s_read_waker: null,
                c_write_waker: null,
            }
        )
    );
}

struct PipeStream: AsyncRead, AsyncWrite {
    core: Shared<InteriorMut<PipeCore>>;
    is_client: bool;
}

fn wake_opt(wk: &mut (task::Waker?)) {
    if let w = memory::replace<task::Waker?>(wk, null) {
        w.wake();
    }
}

pub mut fn PipeStream::AsyncRead.poll_read(
    cx: &mut task::Cx,
    buf: SliceMut<u8>
): task::Poll<Result<usize, io::IoError>> {
    if (buf.len() == 0) {
        return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
    }
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_read_waker = cx.waker().clone();
            return task::Poll<Result<usize, io::IoError>>::pending;
        }
        let avail = (*c).c2s.len() - (*c).c2s_pos;
        if (avail == 0) {
            if ((*c).c_closed) {
                return task::Poll<Result<usize, io::IoError>>::ready { value: ok(0) };
            }
            (*c).s_read_waker = cx.waker().clone();
            return task::Poll<Result<usize, io::IoError>>::pending;
        }
        var take = avail;
        if (take > buf.len()) { take = buf.len(); }
        var i: usize = 0;
        while (i < take) {
            buf[i] = (*c).c2s[(*c).c2s_pos + i];
            i += 1;
        }
        (*c).c2s_pos += take;
        return task::Poll<Result<usize, io::IoError>>::ready { value: ok(take) };
    }
}

pub mut fn PipeStream::AsyncRead.clear_read_watch() {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_read_waker = null;
            (*c).c_clear_read_calls += 1;
        } else {
            (*c).s_read_waker = null;
        }
    }
}

pub mut fn PipeStream::AsyncWrite.poll_write(
    cx: &mut task::Cx,
    bytes: Slice<u8>
): task::Poll<Result<usize, io::IoError>> {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client && (*c).stall_c_write) {
            (*c).c_write_waker = cx.waker().clone();
            return task::Poll<Result<usize, io::IoError>>::pending;
        }
        var i: usize = 0;
        while (i < bytes.len()) {
            (*c).c2s.push(bytes[i]);
            i += 1;
        }
        wake_opt(&mut (*c).s_read_waker);
        return task::Poll<Result<usize, io::IoError>>::ready { value: ok(bytes.len()) };
    }
}

pub mut fn PipeStream::AsyncWrite.poll_flush(_cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>::ready { value: null };
}

pub mut fn PipeStream::AsyncWrite.poll_shutdown(_cx: &mut task::Cx): task::Poll<io::IoError?> {
    unsafe {
        let c = self.core.get().get_ptr();
        (*c).c_closed = true;
        wake_opt(&mut (*c).s_read_waker);
    }
    return task::Poll<io::IoError?>::ready { value: null };
}

pub mut fn PipeStream::AsyncWrite.clear_write_watch() {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_write_waker = null;
            (*c).c_clear_write_calls += 1;
        }
    }
}

struct MockTlsStream<S: AsyncRead + AsyncWrite> {
    inner: S;
    notify_sent: bool;
    yield_once_before_write: bool;
    out_step: u8;
    close_done: bool;
    close_err: io::IoError?;
}

fn MockTlsStream::new(inner: S, yield_once: bool): Self {
    return MockTlsStream<S> {
        inner: move inner,
        notify_sent: false,
        yield_once_before_write: yield_once,
        out_step: 0,
        close_done: false,
        close_err: null,
    };
}

mut fn MockTlsStream.clear_watches() {
    self.inner.clear_read_watch();
    self.inner.clear_write_watch();
}

ref struct MockCloseOp<S: AsyncRead + AsyncWrite>: task::Operation {
    stream: &mut MockTlsStream<S>;
    pending: bool;
}

type MockCloseOp::Output = bool;

drop fn MockCloseOp(self: &mut MockCloseOp<S>) {
    if (self.pending) {
        self.stream.clear_watches();
        self.pending = false;
    }
}

mut fn MockCloseOp.poll(cx: &mut task::Cx): task::Poll<bool> {
    if (self.stream.yield_once_before_write && self.stream.out_step == 0) {
        self.stream.out_step = 1;
        self.pending = true;
        cx.waker().wake();
        return task::Poll<bool>::pending;
    }
    if (!self.stream.notify_sent) {
        let alert: u8[1] = [CLOSE_NOTIFY_TAG];
        match self.stream.inner.poll_write(cx, &alert[..]) {
            .pending => {
                self.pending = true;
                return task::Poll<bool>::pending;
            },
            .ready { value } => {
                match value {
                    ok(_) => { self.stream.notify_sent = true; },
                    err(e) => {
                        self.stream.close_err = e;
                        self.stream.close_done = true;
                        self.pending = false;
                        return task::Poll<bool>::ready { value: true };
                    },
                }
            },
        }
    }
    match self.stream.inner.poll_flush(cx) {
        .pending => {
            self.pending = true;
            return task::Poll<bool>::pending;
        },
        .ready { value } => {
            self.stream.close_err = value;
            self.stream.close_done = true;
            self.pending = false;
            return task::Poll<bool>::ready { value: true };
        },
    }
}

fn make_close_op<S: AsyncRead + AsyncWrite>(
    s: &mut MockTlsStream<S>,
): MockCloseOp<S> from s {
    return MockCloseOp<S> { stream: move s, pending: false };
}

async mut fn MockTlsStream.close_notify_with_grace(grace: Duration): void fails io::IoError {
    self.close_done = false;
    self.close_err = null;
    discard await task::shield_for(grace, make_close_op<S>(self));
    if (!self.close_done) {
        self.clear_watches();
        return err(io::IoError { kind: .timed_out, code: 0 });
    }
    if let e = self.close_err {
        return err(e);
    }
    return ok();
}

async fn client_early_exit(s_in: MockTlsStream<PipeStream>): i32 {
    var s = move s_in;
    defer discard await s.close_notify_with_grace(Duration::from_millis(200));
    discard await task::yield_now();
    return 7;
}

async fn client_cancelled_shielded(s_in: MockTlsStream<PipeStream>, canceller: task::Canceller): i32 fails io::IoError {
    var s = move s_in;
    defer discard await s.close_notify_with_grace(Duration::from_millis(500));
    canceller.cancel();
    discard try await task::checkpoint();
    return ok(0);
}

@task::local
async fn client_stalled_timeout(
    s_in: MockTlsStream<PipeStream>,
    core: Shared<InteriorMut<PipeCore>>,
    canceller: task::Canceller,
): i32 {
    var s = move s_in;
    unsafe {
        let p = core.get().get_ptr();
        (*p).stall_c_write = true;
    }
    canceller.cancel();
    match await s.close_notify_with_grace(Duration::from_millis(35)) {
        ok() => { return 21; },
        err(e) => {
            match e.kind {
                .timed_out => {},
                _ => { return 22; },
            }
        },
    }
    var clears: usize = 0;
    unsafe {
        let p = core.get().get_ptr();
        clears = (*p).c_clear_write_calls;
    }
    if (clears == 0) { return 23; }
    return 0;
}

async fn client_parked_read(s_in: MockTlsStream<PipeStream>): i32 {
    var s = move s_in;
    defer discard await s.close_notify_with_grace(Duration::from_millis(200));
    var buf: u8[4] = [0; 4];
    var op = task::yield_now();
    discard await move op;
    discard &mut buf;
    let w = task::Waker::noop();
    var lcx = task::Cx::from_waker(&w);
    match s.inner.poll_read(&mut lcx, &mut buf[..]) {
        .pending => {
            discard await task::checkpoint();
        },
        .ready { value } => { discard value; },
    }
    return 0;
}

fn core_c2s_len_and_last(core: &Shared<InteriorMut<PipeCore>>): (usize, u8) {
    unsafe {
        let p = core.get().get_ptr();
        let n = (*p).c2s.len();
        let last = if (n > 0) { (*p).c2s[n - 1] } else { 0 };
        return (n, last);
    }
}

fn main(): i32 {
    // 1. Early return runs defer discard await close_notify cleanly
    let c1 = PipeCore::new();
    let r1 = task::block_on(client_early_exit(MockTlsStream<PipeStream>::new(PipeStream { core: c1.clone(), is_client: true }, true)));
    if (r1 != 7) { return 1; }
    let (n1, last1) = core_c2s_len_and_last(&c1);
    if (n1 != 1 || last1 != CLOSE_NOTIFY_TAG) { return 2; }

    // 2. Cancelled outer scope still runs defer discard await close_notify_with_grace shielded!
    let c2 = PipeCore::new();
    let cs2 = CancelScope::new();
    let scope2 = cs2.scope();
    let r2 = task::block_on_ctx(
        &scope2,
        client_cancelled_shielded(MockTlsStream<PipeStream>::new(PipeStream { core: c2.clone(), is_client: true }, true), cs2.canceller()),
    );
    match r2 {
        ok(_) => { return 3; },
        err(e) => {
            match e.kind {
                .cancelled => {},
                _ => { return 4; },
            }
        },
    }
    let (n2, last2) = core_c2s_len_and_last(&c2);
    if (n2 != 1 || last2 != CLOSE_NOTIFY_TAG) { return 5; }

    // 3. Stalled write under cancelled outer scope triggers shield_for 35ms timeout + clear_watches()
    let c3 = PipeCore::new();
    let cs3 = CancelScope::new();
    let scope3 = cs3.scope();
    let r3 = task::block_on_ctx(
        &scope3,
        client_stalled_timeout(
            MockTlsStream<PipeStream>::new(PipeStream { core: c3.clone(), is_client: true }, false),
            c3.clone(),
            cs3.canceller(),
        ),
    );
    if (r3 != 0) { return r3; }
    let (n3, _) = core_c2s_len_and_last(&c3);
    if (n3 != 0) { return 24; }

    // 4. Abrupt drop before exit skips defer await (no CLOSE_NOTIFY sent)
    let c4 = PipeCore::new();
    let w4 = task::Waker::noop();
    var cx4 = task::Cx::from_waker(&w4);
    {
        var op4 = client_parked_read(MockTlsStream<PipeStream>::new(PipeStream { core: c4.clone(), is_client: true }, false));
        match op4.poll(&mut cx4) {
            .pending => {},
            .ready { value: _ } => { return 30; },
        }
    }
    let (n4, _) = core_c2s_len_and_last(&c4);
    if (n4 != 0) { return 31; }

    // 5. Moving close_notify future across frames BEFORE first poll stays valid and completes
    let c5 = PipeCore::new();
    var s5 = MockTlsStream<PipeStream>::new(PipeStream { core: c5.clone(), is_client: true }, true);
    let w5 = task::Waker::noop();
    var cx5 = task::Cx::from_waker(&w5);
    {
        var op5a = s5.close_notify_with_grace(Duration::from_millis(200));
        var op5b = move op5a;
        match op5b.poll(&mut cx5) {
            .pending => {},
            .ready { value } => { discard value; return 32; },
        }
        match op5b.poll(&mut cx5) {
            .pending => { return 33; },
            .ready { value } => {
                match value {
                    ok() => {},
                    err(_) => { return 34; },
                }
            },
        }
    }
    let (n5, last5) = core_c2s_len_and_last(&c5);
    if (n5 != 1 || last5 != CLOSE_NOTIFY_TAG) { return 35; }
    return 0;
}
"""
            self.build_and_run("loopback_shielded_close_state_machine", src, expected_exit=0)

            # Moving a suspended `Operation` AFTER first poll must be rejected by pinning (`E0211`).
            bad_src = src.replace(
                "        var op5b = move op5a;\n        match op5b.poll(&mut cx5) {\n            .pending => {},\n            .ready { value } => { discard value; return 32; },\n        }",
                "        match op5a.poll(&mut cx5) {\n            .pending => {},\n            .ready { value } => { discard value; return 32; },\n        }\n        var op5b = move op5a;",
            )
            self.assertNotEqual(bad_src, src)
            bad_path = self.root / "loopback_shielded_close_move_after_poll.agni"
            bad_path.write_text(bad_src, encoding="utf-8")
            res = self.invoke(
                "check",
                str(bad_path),
                "--std-root",
                str(STD_ROOT),
                "--cache-root",
                str(self.root / "cache-pin-reject"),
            )
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            self.assertIn("E0211", res.stdout + res.stderr)

    return [("TlsCloseNotifyTests", L108TlsCloseNotifyTests)]


def _section_not_across_await() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.9 tests: @task::not_across_await -> E0923 on MutexGuard, RwLock guards, MainThread, wrappers."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    PRELUDE = """module main;
import std::sync::mutex::Mutex;
import std::sync::mutex::MutexGuard;
import std::sync::rwlock::RwLock;
import std::sync::rwlock::RwLockReadGuard;
import std::sync::rwlock::RwLockWriteGuard;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::thread::MainThread;

struct ReadyOnce: Operation {
    step: u32;
}
type ReadyOnce::Output = u32;

mut fn ReadyOnce.poll(cx: &mut Cx): Poll<u32> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<u32>::pending;
    }
    return Poll<u32>::ready { value: 1 };
}
"""


    class L109NotAcrossAwaitTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_9-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_reject(self, name: str, source: str, expected_code: str = "E0923"):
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
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return run

        def test_p13_mutex_guard_across_await_rejected(self):
            # p13: MutexGuard across await (with or without explicit use after await, and even under @task::local).
            for prefix, tag in (("", "default"), ("@task::local\n", "local")):
                src = (
                    PRELUDE
                    + f"""
    {prefix}async fn p13_bad(m: &Mutex<i32>): u32 {{
        let g = m.lock();
        let v = await ReadyOnce {{ step: 0 }};
        return (*g.get() as u32) + v;
    }}
    fn main(): i32 {{ return 0; }}
    """
                )
                rep = self.check_reject(f"p13_{tag}", src, "E0923")
                msg = rep["diagnostics"][0]["message"]
                self.assertIn("not_across_await", msg, msg)

            # Even when unused after await (drop runs at scope exit after suspension).
            implicit_drop = (
                PRELUDE
                + """
async fn p13_implicit_drop(m: &Mutex<i32>): u32 {
    let g = m.lock();
    return await ReadyOnce { step: 0 };
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("p13_implicit_drop", implicit_drop, "E0923")

        def test_rwlock_guards_and_main_thread_across_await_rejected(self):
            rw_read = (
                PRELUDE
                + """
async fn bad_read(rw: &RwLock<i32>): u32 {
    let r = rw.read();
    let x = await ReadyOnce { step: 0 };
    return (*r.get() as u32) + x;
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("rw_read", rw_read, "E0923")

            rw_write = (
                PRELUDE
                + """
async fn bad_write(rw: &RwLock<i32>): u32 {
    var w = rw.write();
    let x = await ReadyOnce { step: 0 };
    *w.get_mut() += x as i32;
    return x;
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("rw_write", rw_write, "E0923")

            main_thread_param = (
                PRELUDE
                + """
async fn bad_main_thread(mt: MainThread<i32>): u32 {
    let x = await ReadyOnce { step: 0 };
    return x + mt.with(fn (v: &mut i32): u32 => *v as u32);
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("main_thread_param", main_thread_param, "E0923")

        def test_wrapper_fields_enums_user_types_and_conditional_drop_rejected(self):
            # Field wrapper & enum payload containing @task::not_across_await guard.
            struct_wrap = (
                PRELUDE
                + """
ref struct GuardBox {
    g: MutexGuard<i32>;
}
async fn bad_box(m: &Mutex<i32>): u32 {
    let box = GuardBox { g: m.lock() };
    let x = await ReadyOnce { step: 0 };
    return (*box.g.get() as u32) + x;
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("struct_wrap", struct_wrap, "E0923")

            enum_wrap = (
                PRELUDE
                + """
ref enum GuardChoice {
    empty,
    held { g: RwLockReadGuard<i32> },
}
async fn bad_enum(rw: &RwLock<i32>): u32 {
    let c = GuardChoice::held { g: rw.read() };
    let x = await ReadyOnce { step: 0 };
    match move c {
        .empty => { return x; }
        .held { g } => { return (*g.get() as u32) + x; }
    }
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("enum_wrap", enum_wrap, "E0923")

            # User-defined @task::not_across_await struct / enum + target validation on fn.
            user_types = (
                PRELUDE
                + """
@task::not_across_await
struct CustomToken {
    id: u32;
}
async fn bad_custom(): u32 {
    let tok = CustomToken { id: 9 };
    let x = await ReadyOnce { step: 0 };
    return tok.id + x;
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("user_struct", user_types, "E0923")

            bad_target = (
                PRELUDE
                + """
@task::not_across_await
fn invalid_target() {}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("bad_target", bad_target, "E0801")

            # Conditional move before await leaves guard potentially live -> still E0923.
            cond_move = (
                PRELUDE
                + """
async fn cond_drop(m: &Mutex<i32>, flag: bool): u32 {
    let g = m.lock();
    if (flag) {
        discard move g;
    }
    return await ReadyOnce { step: 0 };
}
fn main(): i32 { return 0; }
"""
            )
            self.check_reject("cond_drop", cond_move, "E0923")

            # Reassigned guard after straight-line move and short-circuit && / || / ?? RHS moves -> E0923.
            sc_helpers = """
fn consume_guard(g: MutexGuard<i32>): bool {
    return *g.get() >= 0;
}
fn consume_opt(g: MutexGuard<i32>): i32? {
    return *g.get();
}
"""
            for case_name, body in (
                (
                    "reassign_after_move",
                    """
async fn case_fn(m: &Mutex<i32>): u32 {
    var g = m.lock();
    discard move g;
    g = m.lock();
    return await ReadyOnce { step: 0 };
}
""",
                ),
                (
                    "cond_reassign_after_move",
                    """
async fn case_fn(m: &Mutex<i32>, flag: bool): u32 {
    var g = m.lock();
    discard move g;
    if (flag) {
        g = m.lock();
    }
    return await ReadyOnce { step: 0 };
}
""",
                ),
                (
                    "short_circuit_and",
                    """
async fn case_fn(m: &Mutex<i32>, flag: bool): u32 {
    let g = m.lock();
    if (flag && consume_guard(move g)) {
        return 0;
    }
    return await ReadyOnce { step: 0 };
}
""",
                ),
                (
                    "short_circuit_or",
                    """
async fn case_fn(m: &Mutex<i32>, flag: bool): u32 {
    let g = m.lock();
    if (flag || consume_guard(move g)) {
        return 0;
    }
    return await ReadyOnce { step: 0 };
}
""",
                ),
                (
                    "short_circuit_coalesce",
                    """
async fn case_fn(m: &Mutex<i32>, opt: i32?): u32 {
    let g = m.lock();
    let v = opt ?? (consume_opt(move g) ?? 0);
    return (v as u32) + await ReadyOnce { step: 0 };
}
""",
                ),
            ):
                self.check_reject(case_name, PRELUDE + sc_helpers + body + "fn main(): i32 { return 0; }\n", "E0923")

        def test_dropped_before_await_positive_controls(self):
            src = (
                PRELUDE
                + """
fn unlock_explicit(g: MutexGuard<i32>): i32 {
    return *g.get();
}

async fn scoped_before_await(m: &Mutex<i32>, rw: &RwLock<i32>): i32 {
    var acc: i32 = 0;
    {
        var wg = rw.write();
        *wg.get_mut() += 3;
    }
    let g = m.lock();
    acc += unlock_explicit(move g);
    let step1 = await ReadyOnce { step: 0 };
    let rg = rw.read();
    acc += *rg.get() + (step1 as i32);
    return acc;
}

async fn sync_only_lock(m: &Mutex<i32>): i32 {
    let g = m.lock();
    return *g.get();
}

fn main(): i32 {
    let m = Mutex<i32>::new(10);
    let rw = RwLock<i32>::new(4);
    let r = task::block_on(scoped_before_await(&m, &rw));
    if (r != 18) {
        return 1;
    }
    if (task::block_on(sync_only_lock(&m)) != 10) {
        return 2;
    }
    return 0;
}
"""
            )
            self.build_and_run("dropped_before_await_ok", src, expected_exit=0)

    return [("NotAcrossAwaitTests", L109NotAcrossAwaitTests)]


def _section_async_parser() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.10 Part 1 tests: parser, formatter (Agni + C++), and E0901/E0003 diagnostics."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_bin(name: str) -> Path:
        exe = f"{name}.exe" if os.name == "nt" else name
        cand = get_compiler().parent / exe
        if cand.is_file():
            return cand.resolve()
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / exe).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    CLI = _default_bin("agni")


    class L1010ParserTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_10_parser-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.base_env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )

        def fmt(self, source: str, engine: str, name: str = "sample.agni", check: bool = False):
            env = dict(self.base_env, AGNI_FMT_ENGINE=engine)
            cmd = [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(self.root / name)]
            if check:
                cmd.append("--check")
            return subprocess.run(
                cmd,
                input=source,
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )

        def check_json(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = subprocess.run(
                [
                    str(CLI),
                    "check",
                    "-j",
                    "1",
                    str(src),
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                    "--cache-root",
                    str(self.root / "cache"),
                ],
                cwd=self.root,
                env=self.base_env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            return res.returncode, json.loads(res.stdout), res.stderr

        def assert_fmt_both_engines_roundtrip(self, name: str, raw: str, expected_substrings: list[str]):
            res_cxx = self.fmt(raw, "cxx", f"{name}.agni")
            self.assertEqual(res_cxx.returncode, 0, (name, "cxx", res_cxx.stdout, res_cxx.stderr))
            res_agni = self.fmt(raw, "agni", f"{name}.agni")
            self.assertEqual(res_agni.returncode, 0, (name, "agni", res_agni.stdout, res_agni.stderr))
            self.assertEqual(res_cxx.stdout, res_agni.stdout, (name, res_cxx.stdout, res_agni.stdout))
            for needle in expected_substrings:
                self.assertIn(needle, res_cxx.stdout, (name, needle, res_cxx.stdout))
            for engine in ("cxx", "agni"):
                chk = self.fmt(res_cxx.stdout, engine, f"{name}.agni", check=True)
                self.assertEqual(chk.returncode, 0, (name, engine, chk.stdout, chk.stderr))

        def test_positive_async_interface_hm_op_closures_and_main_format(self):
            src = """module l10_10_ok;
pub struct Holder<T>{pub item:T;}
pub interface Handler{
async fn handle(req:i32):i32;
async unsafe mut fn step(x:i32):i32{return x+1;}
unsafe async fn step2(x:i32):i32;
fn inspect(op:Self::handle::Op):i32;
}
pub fn project_op<H:Handler>(a:H::handle::Op,b:Holder<H::handle::Op?>):i32{return 0;}
pub async fn main():i32{
let base:i32=7;
let c1=async fn(x:i32):i32=>x+1;
let c2=async fn[move base](x:i32):i32{return base+x;};
let c3=new async fn[move base](x:i32):i32{return base+x;};
return 0;
}
"""
            self.assert_fmt_both_engines_roundtrip(
                "l10_10_ok",
                src,
                [
                    "async fn handle(req: i32): i32;",
                    "async unsafe mut fn step(x: i32): i32 {",
                    "unsafe async fn step2(x: i32): i32;",
                    "fn inspect(op: Self::handle::Op): i32;",
                    "pub fn project_op<H: Handler>(a: H::handle::Op, b: Holder<H::handle::Op?>): i32 {",
                    "pub async fn main(): i32 {",
                    "let c1 = async fn(x: i32): i32 => x + 1;",
                    "let c2 = async fn [move base](x: i32): i32 {",
                    "let c3 = new async fn [move base](x: i32): i32 {",
                ],
            )

        def test_positive_async_fn_main_void_format(self):
            src = "module m;async fn main():void{}\n"
            self.assert_fmt_both_engines_roundtrip(
                "async_main_void",
                src,
                ["async fn main(): void {"],
            )

        def test_negative_pipe_closures_and_arrow_returns_rejected(self):
            cases = [
                ("async_pipe_closure", "module m;\nfn main(): void {\n    let f = async |x| { x };\n}\n", "E0003"),
                ("async_empty_pipe", "module m;\nfn main(): void {\n    let f = async || { 1 };\n}\n", "E0003"),
                ("arrow_iface_async", "module m;\npub interface H {\n    async fn handle(self: &Self) -> i32;\n}\n", "E0003"),
                ("arrow_async_main", "module m;\nasync fn main() -> i32 {\n    return 0;\n}\n", "E0003"),
                ("non_param_dot_op", "module m;\nfn f(x: Foo.bar.Op): void {}\n", "E0003"),
                ("qualified_self_dot_op", "module m;\ninterface H {\n    fn f(x: Self::bar.Op): void;\n}\n", "E0003"),
                ("param_dot_non_op", "module m;\npub interface H {\n    fn m(self: &Self): i32;\n}\nfn f<T: H>(x: T.m.Wrong): void {}\n", "E0003"),
                ("extra_dot_after_op", "module m;\npub interface H {\n    fn m(self: &Self): i32;\n}\nfn f<T: H>(x: T.m.Op.More): void {}\n", "E0003"),
            ]
            for name, src, expected_code in cases:
                with self.subTest(name=name):
                    rc, report, _ = self.check_json(name, src)
                    self.assertNotEqual(rc, 0, (name, report))
                    codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
                    self.assertIn(expected_code, codes, (name, report))
                    for engine in ("cxx", "agni"):
                        fmt_res = self.fmt(src, engine, f"{name}.agni")
                        self.assertNotEqual(fmt_res.returncode, 0, (name, engine, fmt_res.stdout))

        def test_deferred_e0901_preserved_for_async_gen(self):
            # LD-030: `async gen` stays unsupported (E0901) everywhere.
            deferred = [
                ("async_gen_decl", "module m;\nasync gen fn stream(): i32 { yield 1; return; }\nfn main(): void {}\n", "E0901"),
                ("async_gen_iface", "module m;\ninterface S { async gen fn next(self: &Self): i32; }\nfn main(): void {}\n", "E0901"),
                ("async_gen_closure", "module m;\nfn main(): void { let s = async gen fn(): i32 { yield 1; return; }; }\n", "E0901"),
            ]
            for name, src, expected_code in deferred:
                with self.subTest(name=name):
                    rc, report, _ = self.check_json(name, src)
                    self.assertNotEqual(rc, 0, (name, report))
                    codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
                    self.assertIn(expected_code, codes, (name, report))

            accepted = [
                ("async_iface_check", "module m;\nimport std::task;\npub interface H { async fn handle(): i32; }\nfn main(): void {}\n"),
                ("async_closure_check", "module m;\nimport std::task;\nfn main(): void { let f = async fn(x: i32): i32 => x + 1; discard f; }\n"),
                ("async_main_check", "module m;\nasync fn main(): i32 { return 0; }\n"),
            ]
            for name, src in accepted:
                with self.subTest(name=name):
                    rc, report, _ = self.check_json(name, src)
                    self.assertEqual(rc, 0, (name, report))

    return [("ParserTests", L1010ParserTests)]


def _section_async_ergonomics() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.10 Part 2 tests: lending Fn/FnMut, async fn interfaces, async closures, boxed recursion, async fn main."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class L1010AsyncErgonomicsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_10_erg-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_json(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check",
                "-j",
                "1",
                str(src),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                "--cache-root",
                str(self.root / "cache"),
            )
            return res.returncode, json.loads(res.stdout), res.stderr

        def check_reject(self, name: str, source: str, expected_code: str, expected_sub: str | None = None):
            rc, report, _ = self.check_json(name, source)
            self.assertNotEqual(rc, 0, (name, report))
            errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
            codes = [d["code"] for d in errors]
            self.assertIn(expected_code, codes, (name, report))
            if expected_sub is not None:
                def has_text(d):
                    texts = [d["message"]] + [r["message"] for r in d.get("related", [])]
                    return any(expected_sub.lower() in t.lower() for t in texts)
                self.assertTrue(
                    any(has_text(d) for d in errors if d["code"] == expected_code),
                    (name, expected_sub, errors),
                )
            return report

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.returncode, run.stdout, run.stderr))
            return run

        def test_lending_fn_and_fnmut_concrete_and_generic(self):
            # 1. Concrete and generic lending FnMut sequential reuse works end-to-end.
            self.build_and_run(
                "lending_fnmut_ok",
                """module main;
import std::task;

fn bump_twice<F: FnMut(): &mut i32 from self>(var f: F): i32 {
    let p1 = f();
    *p1 += 10;
    let p2 = f();
    *p2 += 20;
    return *f();
}

async fn run_lending<ref O: task::Operation, F: FnMut(): O from self>(var f: F): (O::Output, O::Output) {
    let a = await f();
    let b = await f();
    return (move a, move b);
}

fn main(): i32 {
    var total: i32 = 1;
    var c = fn(): &mut i32 from self { return &mut total; };
    let r = c();
    *r += 4;
    let seq = bump_twice(move c);
    if (seq != 35 || total != 35) { return 1; }

    var async_acc: i32 = 10;
    var ac = async fn(): i32 {
        async_acc += 5;
        return async_acc;
    };
    let ar = task::block_on(run_lending(move ac));
    if (ar.0 + ar.1 != 35 || async_acc != 20) { return 2; }
    return 0;
}
""",
                expected_exit=0,
            )

            # 2. Overlapping mutable calls on a concrete or generic lending FnMut reject with E0202.
            self.check_reject(
                "lending_concrete_overlap",
                """module main;
fn main(): void {
    var x: i32 = 1;
    var f = fn(): &mut i32 from self { return &mut x; };
    let a = f();
    let b = f();
    *a = 2;
    *b = 3;
}
""",
                "E0202",
            )
            self.check_reject(
                "lending_generic_overlap",
                """module main;
fn use<F: FnMut(): &mut i32 from self>(var f: F): void {
    let a = f();
    let b = f();
    *a = 2;
    *b = 3;
}
fn main(): void {}
""",
                "E0202",
            )
            self.check_reject(
                "lending_async_generic_overlap",
                """module main;
import std::task;
async fn use<ref O: task::Operation, F: FnMut(): O from self>(var f: F): (O::Output, O::Output) {
    let op1 = f();
    let op2 = f();
    return (await op1, await op2);
}
fn main(): void {}
""",
                "E0202",
            )

            # 3. Non-lending Fn/FnMut refuses $env-borrowing closures; `from self` requires borrowed return.
            self.check_reject(
                "non_lending_refuses_from_self_closure",
                """module main;
fn apply<F: Fn(): &i32>(f: F): i32 { discard f; return 0; }
fn main(): void {
    let n: i32 = 7;
    discard apply(fn(): &i32 from self => &n);
}
""",
                "E0414",
                "from self",
            )
            self.check_reject(
                "non_lending_refuses_capture",
                """module main;
fn apply<F: Fn(): &i32>(f: F): i32 { discard f; return 0; }
fn main(): void {
    let n: i32 = 7;
    discard apply(fn() => &n);
}
""",
                "E0204",
            )
            self.check_reject(
                "lending_owned_return_reject",
                """module main;
fn bad<F: Fn(): i32 from self>(f: F): i32 => f();
fn main(): void {}
""",
                "E0204",
            )
            self.check_reject(
                "lending_fnonce_generic_reject",
                """module main;
fn bad<F: FnOnce(): &i32 from self>(f: F): i32 { discard f; return 0; }
fn main(): void {}
""",
                "E0204",
                "FnOnce",
            )
            self.check_reject(
                "lending_fnonce_sugar_reject",
                """module main;
fn bad(f: FnOnce(): &i32 from self): i32 { discard f; return 0; }
fn main(): void {}
""",
                "E0204",
                "FnOnce",
            )

        def test_async_fn_in_interfaces(self):
            # 1. Static H.m.Op dispatch, default async fn bodies, generic struct impl, borrowed arg, ErasedOp.
            self.build_and_run(
                "async_iface_ok",
                """module main;
import std::task;
import std::task::erased;

pub interface Stepper {
    async mut fn step(delta: i32): i32;
    async mut fn double_step(delta: i32): i32 {
        let a = await self.step(delta);
        let b = await self.step(delta);
        return a + b;
    }
}

pub interface Reader {
    async fn read_add(v: &i32): i32;
}

pub struct Counter: Stepper, Reader {
    pub value: i32;
}

pub async mut fn Counter.step(delta: i32): i32 {
    self.value += delta;
    return self.value;
}

pub async fn Counter.read_add(v: &i32): i32 {
    return self.value + *v;
}

pub struct BoxedVal<T>: Stepper {
    pub base: i32;
    pub tag: T;
}

pub async mut fn BoxedVal.step(delta: i32): i32 {
    self.base += delta;
    return self.base;
}

async fn run_twice<H: Stepper>(h: &mut H, d: i32): i32 {
    return await h.double_step(d);
}

@task::local async fn run_erased<H: Reader>(h: &H, v: &i32): i32 {
    return await erased::boxed(h.read_add(v));
}

fn main(): i32 {
    var c = Counter { value: 10 };
    let s1 = task::block_on(run_twice(&mut c, 3));
    if (s1 != 29 || c.value != 16) { return 1; }

    var b = BoxedVal<i32> { base: 5, tag: 99 };
    let s2 = task::block_on(run_twice(&mut b, 4));
    if (s2 != 22 || b.base != 13) { return 2; }

    let x: i32 = 4;
    let r = task::block_on(run_erased(&c, &x));
    if (r != 20) { return 3; }
    return 0;
}
""",
                expected_exit=0,
            )

            # 2. Borrow tracking across H.m.Op prevents mutating borrowed argument (direct ref and
            # unresolved ref struct) before await finishes.
            self.check_reject(
                "async_iface_borrow_overlap",
                """module main;
import std::task;
interface Reader {
    async fn read_val(v: &i32): i32;
}
async fn bad<H: Reader>(h: &H): i32 {
    var x: i32 = 1;
    let op = h.read_val(&x);
    x = 2;
    return await op;
}
fn main(): void {}
""",
                "E0202",
            )
            self.check_reject(
                "async_iface_ref_struct_borrow_overlap",
                """module main;
import std::task;
interface UseHandle {
    async fn peek(h: Handle): i32;
}
ref struct Handle {
    r: &i32;
}
async fn bad<H: UseHandle>(svc: &H): i32 {
    var x: i32 = 1;
    let op = svc.peek(Handle { r: &x });
    x = 2;
    return await op;
}
fn main(): void {}
""",
                "E0202",
            )

            # 3. Object-safety refusal on &I when calling an async fn requirement -> E0421; sync/async mismatch -> E0413.
            self.check_reject(
                "async_iface_dyn_refusal",
                """module main;
import std::task;
interface Svc {
    async fn ping(): i32;
}
async fn call_dyn(s: &Svc): i32 { return await s.ping(); }
fn main(): void {}
""",
                "E0421",
                "async fn",
            )
            self.check_reject(
                "async_iface_sync_mismatch",
                """module main;
import std::task;
interface Svc {
    async fn ping(): i32;
}
struct Impl: Svc {}
fn Impl.ping(): i32 { return 1; }
fn main(): void {}
""",
                "E0413",
            )

        def test_async_closures(self):
            self.build_and_run(
                "async_closures_ok",
                """module main;
import std::task;

async fn inc(x: i32): i32 => x + 1;

fn main(): i32 {
    let block = async fn(x: i32): i32 {
        let a = await inc(x);
        return a + 10;
    };
    let arrow = async fn(x: i32) => await inc(x) * 2;
    if (task::block_on(block(5)) != 16) { return 1; }
    if (task::block_on(arrow(5)) != 12) { return 2; }

    var acc: i32 = 3;
    var mut_cap = async fn(): i32 {
        acc += 2;
        return acc;
    };
    let c1 = task::block_on(mut_cap());
    let c2 = task::block_on(mut_cap());
    if (c1 != 5 || c2 != 7 || acc != 7) { return 3; }

    let base: i32 = 40;
    let moved = async fn [move base](d: i32): i32 => base + d;
    let boxed_cl = new async fn [move base](d: i32): i32 => base - d;
    if (task::block_on(moved(2)) != 42) { return 4; }
    if (task::block_on(boxed_cl(2)) != 38) { return 5; }

    let k: i32 = 11;
    let ref_take = async fn(p: &i32): i32 => *p + 3;
    if (task::block_on(ref_take(&k)) != 14) { return 6; }
    return 0;
}
""",
                expected_exit=0,
            )

            # Overlapping calls on FnMut async closure rejected with E0202.
            self.check_reject(
                "async_closure_overlap",
                """module main;
import std::task;
async fn main(): i32 {
    var acc: i32 = 0;
    var f = async fn(): i32 { acc += 1; return acc; };
    let op1 = f();
    let op2 = f();
    return await op1 + await op2;
}
""",
                "E0202",
            )

            # async gen closures stay E0901.
            self.check_reject(
                "async_gen_closure_reject",
                """module main;
fn main(): void {
    let s = async gen fn(): i32 { yield 1; return; };
    discard s;
}
""",
                "E0901",
            )

        def test_erased_boxed_recursion_and_unboxed_recursion_e0901(self):
            self.build_and_run(
                "async_boxed_recursion",
                """module main;
import std::task;
import std::task::erased;

@task::local async fn sum_down(n: i32): i32 {
    if (n <= 0) {
        return 0;
    }
    return n + await erased::boxed(sum_down(n - 1));
}

@task::local async fn main(): i32 {
    let got = await sum_down(6);
    if (got != 21) { return 1; }
    return 0;
}
""",
                expected_exit=0,
            )

            self.check_reject(
                "async_unboxed_recursion_e0901",
                """module main;
import std::task;
async fn rec(n: i32): i32 {
    if (n <= 0) { return 0; }
    return n + await rec(n - 1);
}
fn main(): void {}
""",
                "E0901",
                "task::Operation",
            )

        def test_async_fn_main_variants(self):
            # void without explicit `import std::task;`
            self.build_and_run(
                "async_main_void",
                """module main;
async fn helper(): i32 => 7;
async fn main(): void {
    let v = await helper();
    discard v;
}
""",
                expected_exit=0,
            )

            # i32 return exit code
            self.build_and_run(
                "async_main_i32",
                """module main;
async fn helper(): i32 => 42;
async fn main(): i32 {
    return await helper();
}
""",
                expected_exit=42,
            )

            # u8 return exit code
            self.build_and_run(
                "async_main_u8",
                """module main;
async fn main(): u8 {
    return 7;
}
""",
                expected_exit=7,
            )

            # failing async main ok and err (with owned error implementing fmt::Describe)
            self.build_and_run(
                "async_main_fails_ok",
                """module main;
import std::fmt;
import std::string::StringView;
pub enum AppErr: fmt::Describe { Boom }
pub fn AppErr.description(): StringView => "async-boom";
async fn main(): i32 fails AppErr {
    return ok(9);
}
""",
                expected_exit=9,
            )
            run_err = self.build_and_run(
                "async_main_fails_err",
                """module main;
import std::fmt;
import std::string::StringView;
pub enum AppErr: fmt::Describe { Boom }
pub fn AppErr.description(): StringView => "async-boom";
async fn main(): void fails AppErr {
    return err(AppErr::Boom);
}
""",
                expected_exit=1,
            )
            self.assertIn("error: async-boom", run_err.stderr)

            # async gen fn main -> E0901
            self.check_reject(
                "async_gen_main_reject",
                """module main;
async gen fn main(): i32 { yield 1; return; }
""",
                "E0901",
            )

    return [("AsyncErgonomicsTests", L1010AsyncErgonomicsTests)]


def _section_async_runtime() -> list[tuple[str, type[unittest.TestCase]]]:
    """L10.11b-d tests: blocking::Pool + async DNS, async channel + Notify, jobs::Handle as Operation, LocalExecutor.run_for budget, freestanding linkage."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = Path(os.environ["AGNI_CLI"]).resolve() if "AGNI_CLI" in os.environ else _default_compiler()


    class L1011RuntimeTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l10_11-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )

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
            src = self.root / "main.agni"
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
    let pool = blocking::Pool::new(2);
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
    let a = pool.run(fn(): i32 { thread::sleep(Duration::from_millis(10)); return 10; });
    let b = pool.run(fn(): i32 { thread::sleep(Duration::from_millis(10)); return 20; });
    let c = pool.run(fn(): i32 { return 12; });
    let sum = task::block_on(task::join3(move a, move b, move c));
    if (sum.0 + sum.1 + sum.2 != 42) {
        return 4;
    }
    if (pool.active_threads() > 2) {
        return 5;
    }

    // Abandoning an unfinished BlockingOp drops cleanly without leak or UAF; Pool drop drains.
    let done = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    let done_bg = done.clone();
    {
        let pool2 = blocking::Pool::new(1);
        let _dropped = pool2.run(fn [move done_bg](): i32 {
            thread::sleep(Duration::from_millis(15));
            discard done_bg.get().fetch_add_wrapping_explicit(1, .acq_rel);
            return 99;
        });
    }
    if (done.get().load_explicit(.acquire) != 1) {
        return 6;
    }

    // Burst jobs when idle_threads > 0 still spawn workers up to max_threads (Round 1).
    let pool3 = blocking::Pool::new(3);
    if (task::block_on(pool3.run(fn(): i32 { return 1; })) != 1) {
        return 7;
    }
    let gate3 = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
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
            repoll_src = self.root / "repoll.agni"
            repoll_exe = self.root / ("repoll.exe" if os.name == "nt" else "repoll")
            repoll_src.write_text(
                """module main;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Waker;
import std::task::blocking;

fn main(): i32 {
    let pool = blocking::Pool::new(1);
    var op = pool.run(fn(): i32 { return 7; });
    let wk = Waker::noop();
    var cx = Cx::from_waker(&wk);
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
    let ctx = Context::timeout(Duration::from_secs(5));
    let _stream = try await AsyncTcpStream::connect_host(&ctx, "127.0.0.1", port);
    return ok(0);
}

fn main(): i32 {
    var listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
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
    let pool = blocking::Pool::new(1);
    let ctx = Context::timeout(Duration::from_secs(5));
    var op = AsyncTcpStream::connect_host_on(&ctx, &pool, "localhost", port);
    if (pool.active_threads() != 1) {
        return 2;
    }

    var reactor = match OsReactor::new() {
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

static WAKE_COUNT: Atomic<u32> = Atomic::new(0);

fn count_wake(_data: usize) {
    discard WAKE_COUNT.fetch_add_wrapping_explicit(1, .acq_rel);
}
fn count_clone(data: usize): usize { return data; }
fn count_release(_data: usize) {}

fn counting_waker(): Waker {
    unsafe {
        return Waker::from_raw(
            0,
            WakerVtable { wake: count_wake, clone: count_clone, release: count_release }
        );
    }
}

fn check_notify_single_wake(): i32 {
    let n = Notify::new();
    // 1. Permit before notified() -> immediately ready, zero lost wakes.
    n.notify_one();
    n.notify_one(); // saturates at 1 permit
    let wk = counting_waker();
    var cx = Cx::from_waker(&wk);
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
    var cx = Cx::from_waker(&wk);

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
    let n = Notify::new();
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
import std::sync::AtomicShared;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;
import std::task::WakerVtable;
import std::task::blocking;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::thread;
import std::time::Duration;

static JOB_WAKES: Atomic<u32> = Atomic::new(0);
static JOB_RELS: Atomic<u32> = Atomic::new(0);

fn on_job_wake(_d: usize) {
    discard JOB_WAKES.fetch_add_wrapping_explicit(1, .acq_rel);
}
fn on_job_clone(d: usize): usize { return d; }
fn on_job_rel(_d: usize) {
    discard JOB_RELS.fetch_add_wrapping_explicit(1, .acq_rel);
}

async fn double_job(pool: &blocking::Pool): i32 {
    let h1 = pool.run(fn(): i32 {
        thread::sleep(Duration::from_millis(8));
        return 19;
    });
    let h2 = pool.run(fn(): i32 {
        return 23;
    });
    let a = await move h1;
    let b = await move h2;
    return a + b;
}

fn main(): i32 {
    var total: i32 = 0;
    {
        let pool = blocking::Pool::new(2);
        // 1. `await` directly on `blocking::BlockingOp` inside an `async fn`.
        let v1 = task::block_on(double_job(&pool));
        if (v1 != 42) {
            return -1;
        }

        // 2. Verify custom Waker receives wake when BlockingOp transitions from pending -> ready.
        let gate = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
        let gate_bg = gate.clone();
        var h = pool.run(fn [move gate_bg](): i32 {
            while (gate_bg.get().load_explicit(.acquire) == 0) {
                thread::yield_now();
            }
            return 77;
        });
        var wk = Waker::noop();
        unsafe {
            wk = Waker::from_raw(0, WakerVtable { wake: on_job_wake, clone: on_job_clone, release: on_job_rel });
        }
        var cx = Cx::from_waker(&wk);
        JOB_WAKES.store_explicit(0, .release);
        if (h.poll(&mut cx).is_ready()) {
            return -2;
        }
        gate.get().store_explicit(1, .release);
        while (!h.poll(&mut cx).is_ready()) {
            thread::sleep(Duration::from_millis(1));
        }
        if (JOB_WAKES.load_explicit(.acquire) > 1) {
            return -3;
        }

        // 3. Spawn blocking::BlockingOp inside LocalExecutor.
        var ex = LocalExecutor::new(2);
        var slot = Task<blocking::BlockingOp<i32>>::new(pool.run(fn(): i32 { return 55; }));
        unsafe {
            if (!ex.spawn_slot(&mut slot)) {
                return -4;
            }
        }
        while (ex.len() > 0) {
            discard ex.run_until_stalled();
            thread::sleep(Duration::from_millis(1));
        }
        if ((slot.take() ?? 0) != 55) {
            return -5;
        }

        // 4. Dropping BlockingOp clears packet.waker under lock before job finishes (zero UAF).
        let drop_gate = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
        let drop_gate_bg = drop_gate.clone();
        JOB_WAKES.store_explicit(0, .release);
        JOB_RELS.store_explicit(0, .release);
        {
            var h_drop = pool.run(fn [move drop_gate_bg](): i32 {
                while (drop_gate_bg.get().load_explicit(.acquire) == 0) {
                    thread::yield_now();
                }
                return 88;
            });
            var drop_wk = Waker::noop();
            unsafe {
                drop_wk = Waker::from_raw(0, WakerVtable { wake: on_job_wake, clone: on_job_clone, release: on_job_rel });
            }
            var drop_cx = Cx::from_waker(&drop_wk);
            if (h_drop.poll(&mut drop_cx).is_ready()) {
                return -6;
            }
        } // h_drop drops: clears packet.waker -> JOB_RELS >= 2 immediately!
        if (JOB_RELS.load_explicit(.acquire) < 2) {
            return -7;
        }
        drop_gate.get().store_explicit(1, .release);
        total = 42;
    } // pool drops & joins worker threads before inspecting final JOB_WAKES.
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

struct YieldForever: Operation {
    ticks: AtomicShared<Atomic<u32>>;
}
type YieldForever::Output = i32;

mut fn YieldForever.poll(cx: &mut Cx): Poll<i32> {
    discard self.ticks.get().fetch_add_wrapping_explicit(1, .acq_rel);
    cx.waker().wake();
    return Poll<i32>::pending;
}

struct SlowTick: Operation {
    ms: u64;
    ran: bool;
}
type SlowTick::Output = i32;

mut fn SlowTick.poll(_cx: &mut Cx): Poll<i32> {
    if (!self.ran) {
        self.ran = true;
        thread::sleep(Duration::from_millis(self.ms));
    }
    return Poll<i32>::ready { value: 1 };
}

struct NeverWoken: Operation {
    dummy: u8;
}
type NeverWoken::Output = i32;

mut fn NeverWoken.poll(_cx: &mut Cx): Poll<i32> {
    return Poll<i32>::pending;
}

fn main(): i32 {
    // 1. Zero budget executes zero polls.
    var ex0 = LocalExecutor::new(2);
    let c0 = AtomicShared<Atomic<u32>>::new(Atomic<u32>::new(0));
    var t0 = Task<YieldForever>::new(YieldForever { ticks: c0.clone() });
    unsafe {
        if (!ex0.spawn_slot(&mut t0)) { return 1; }
    }
    if (ex0.run_for(Duration::from_millis(0)) != 0 || c0.get().load_explicit(.acquire) != 0) {
        return 2;
    }

    // 2. run_polls(3) stops strictly at 3 polls.
    let p = ex0.run_polls(3);
    if (p != 3 || c0.get().load_explicit(.acquire) != 3) {
        return 3;
    }

    // 3. Time budget bounds continuous self-waking loop.
    let started = Instant::now();
    let p_timed = ex0.run_for(Duration::from_millis(20));
    let elapsed = started.elapsed();
    if (p_timed == 0 || elapsed.as_millis() > 500) {
        return 4;
    }

    // 4. Slow queued tasks stop mid-pass once budget expires, then resume without starving tail slots.
    var ex_slow = LocalExecutor::new(4);
    var s1 = Task<SlowTick>::new(SlowTick { ms: 12, ran: false });
    var s2 = Task<SlowTick>::new(SlowTick { ms: 12, ran: false });
    var s3 = Task<SlowTick>::new(SlowTick { ms: 12, ran: false });
    var s4 = Task<SlowTick>::new(SlowTick { ms: 12, ran: false });
    unsafe {
        if (!ex_slow.spawn_slot(&mut s1) || !ex_slow.spawn_slot(&mut s2) ||
            !ex_slow.spawn_slot(&mut s3) || !ex_slow.spawn_slot(&mut s4)) {
            return 5;
        }
    }
    let batch1 = ex_slow.run_for(Duration::from_millis(10));
    if (batch1 == 0 || batch1 >= 4) {
        return 6;
    }
    let batch2 = ex_slow.run_for(Duration::from_secs(2));
    if (batch1 + batch2 != 4 || ex_slow.len() != 0) {
        return 7;
    }

    // 5. Stalled executor exits immediately instead of burning a long budget.
    var ex_idle = LocalExecutor::new(2);
    var idle_task = Task<NeverWoken>::new(NeverWoken { dummy: 0 });
    unsafe {
        if (!ex_idle.spawn_slot(&mut idle_task)) { return 8; }
    }
    let idle_t0 = Instant::now();
    let p_idle1 = ex_idle.run_for(Duration::from_millis(500));
    let p_idle2 = ex_idle.run_for(Duration::from_millis(500));
    if (p_idle1 != 1 || p_idle2 != 0 || idle_t0.elapsed().as_millis() > 250) {
        return 9;
    }
    return 0;
}
""",
            )

        def test_freestanding_task_and_local_executor_link_without_reactor_or_threads(self):
            src = self.root / "freestanding.agni"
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
    var ex = LocalExecutor::new(2);
    var t1 = Task::new(count_step());
    var t2 = Task::new(count_step());
    unsafe {
        if (!ex.spawn_slot(&mut t1) || !ex.spawn_slot(&mut t2)) {
            return 1;
        }
    }
    discard ex.run_for(Duration::from_millis(200));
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
                "agni_fn_std.task.reactor",
                "agni_fn_std.thread$",
                "agni_fn_std.jobs$",
                "agni_fn_std.task.blocking$",
            ):
                self.assertFalse(
                    any(forbidden in ir for ir in all_ir),
                    f"unexpected linkage dependency {forbidden} in freestanding IR",
                )

    return [("RuntimeTests", L1011RuntimeTests)]


def _section_w2a_l3_async_fixes() -> list[tuple[str, type[unittest.TestCase]]]:
    """Wave 2A Lane L3 regression tests: CR-005, CR-006, CR-007, CR-008, U-001."""

    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest

    COMPILER = get_compiler()

    PRELUDE = """module main;
import std::ops::Index;
import std::ops::IndexMut;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct YieldOnce: Operation {
    step: u32;
    out: i32;
}
type YieldOnce::Output = i32;

mut fn YieldOnce.poll(cx: &mut Cx): Poll<i32> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    return Poll<i32>::ready { value: self.out };
}
"""

    class W2AL3AsyncFixTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="w2a_l3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def build_and_run(self, name, source, expected_exit=0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / f"cache-{name}"))
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
            return run

        def check_reject(self, name, source, expected_codes, expected_substrings=()):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(src), "--cache-root", str(self.root / f"cache-{name}"))
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            combined = (res.stdout or "") + "\n" + (res.stderr or "")
            self.assertTrue(
                any(code in combined for code in expected_codes),
                f"expected one of {expected_codes} in output:\n{combined}",
            )
            for sub in expected_substrings:
                self.assertIn(sub, combined, f"expected substring {sub!r} in output:\n{combined}")

        def test_cr005_match_scrutinee_awaiting_if(self):
            # CR-005: An awaiting `if` inside a `match` scrutinee must snapshot earlier
            # mutable operands in source order before the arms run.
            src = PRELUDE + """
async fn compute(cond: bool): i32 {
    var x: i32 = 10;
    let res = x + match (if (cond) { x = 99; await YieldOnce { step: 0, out: 32 } } else { 5 }) {
        32 => 100,
        _ => 5,
    };
    return res;
}
fn main(): i32 {
    let a = task::block_on(compute(true));
    let b = task::block_on(compute(false));
    if (a != 110 || b != 15) { return 1; }
    return 0;
}
"""
            self.build_and_run("cr005_match_scrutinee", src, expected_exit=0)

        def test_cr006_discard_guarded_await_drops_before_next_await(self):
            # CR-006: Discarding a `@task::not_across_await` guarded await result drops it
            # exactly once before the next suspension point (including when cancelled there).
            src = PRELUDE + """
@task::not_across_await
struct Guard {
    drops: i32*;
}
drop fn Guard(self: &mut Guard) {
    unsafe {
        *self.drops += 1;
    }
}
struct YieldGuard: Operation {
    step: u32;
    drops: i32*;
}
type YieldGuard::Output = Guard;
mut fn YieldGuard.poll(cx: &mut Cx): Poll<Guard> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<Guard>::pending;
    }
    return Poll<Guard>::ready { value: Guard { drops: self.drops } };
}
async fn run_seq(drops: i32*): i32 {
    discard await YieldGuard { step: 0, drops: drops };
    let v = await YieldOnce { step: 0, out: 7 };
    var seen: i32 = 0;
    unsafe { seen = *drops; }
    if (seen != 1) { return -1; }
    return v;
}
fn main(): i32 {
    var d1: i32 = 0;
    let out = task::block_on(run_seq(&raw mut d1));
    if (out != 7 || d1 != 1) { return 1; }
    var d2: i32 = 0;
    let w = Waker::noop();
    var cx = Cx::from_waker(&w);
    {
        var fut = run_seq(&raw mut d2);
        discard fut.poll(&mut cx); // pending at YieldGuard
        discard fut.poll(&mut cx); // ready YieldGuard (dropped once), pending at YieldOnce
    }
    if (d2 != 1) { return 2; }
    return 0;
}
"""
            self.build_and_run("cr006_discard_guard", src, expected_exit=0)

        def test_cr007_defer_move_guard_across_await_rejected(self):
            # CR-007: Registering `defer { consume(g); }` must NOT erase `g` from guard tracking.
            src = PRELUDE + """
@task::not_across_await
struct Guard {
    id: i32;
}
fn consume(g: Guard) {
    discard g.id;
}
async fn bad(): i32 {
    var g = Guard { id: 1 };
    defer { consume(move g); }
    return await YieldOnce { step: 0, out: 2 };
}
fn main() {}
"""
            self.check_reject("cr007_defer_move_guard", src, ["E0923"])

        def test_cr008_recursive_async_via_tuple_and_enum_rejected(self):
            # CR-008: Recursive `async fn` through tuple and enum payloads must be rejected.
            src_tuple = PRELUDE + """
async fn rec_tuple(n: i32): i32 {
    if (n == 0) { return 0; }
    let pair = (n, rec_tuple(n - 1));
    let v = await YieldOnce { step: 0, out: 1 };
    discard move pair;
    return v;
}
fn main() {}
"""
            self.check_reject("cr008_tuple", src_tuple, ["E0901"], ("recursive",))
            src_enum = PRELUDE + """
enum Holder<T> {
    Wrap { inner: T },
}
async fn rec_enum(n: i32): i32 {
    if (n == 0) { return 0; }
    let h = Holder::Wrap { inner: rec_enum(n - 1) };
    let v = await YieldOnce { step: 0, out: 1 };
    discard move h;
    return v;
}
fn main() {}
"""
            self.check_reject("cr008_enum", src_enum, ["E0901"], ("recursive",))

        def test_u001_operands_first_await_receiver_after_call_rejected(self):
            # U-001: `arr[await idx()][side_effect()].touch()` sets `m_OperandsFirst = true` on `index_mut`,
            # so `side_effect()` runs before `&mut arr[await idx()]` and must be refused instead of reordered.
            src = PRELUDE + """
struct Slot {
    v: i32;
}
mut fn Slot.touch() {
    self.v += 1;
}
struct Map: Index, IndexMut {
    items: Slot[2];
}
type Map::Output = Slot;
fn Map.index(i: usize): &Slot from self { return &self.items[i]; }
mut fn Map.index_mut(i: usize): &mut Slot from self { return &mut self.items[i]; }
fn side_effect(): usize { return 1; }
async fn bad(): i32 {
    var arr: Map[2] = [
        Map { items: [Slot { v: 1 }, Slot { v: 2 }] },
        Map { items: [Slot { v: 3 }, Slot { v: 4 }] },
    ];
    arr[(await YieldOnce { step: 0, out: 0 }) as usize][side_effect()].touch();
    return arr[0].items[1].v;
}
fn main() {}
"""
            self.check_reject("u001_operands_first", src, ["E0901"], ("after a call",))

        def test_cr291_indexed_place_await_evaluates_index_once(self):
            # CR-291: awaiting an indexed place `ops[next_idx()]` must evaluate `next_idx()` once
            # before the first poll and reuse the saved index across resumptions.
            src = PRELUDE + """
struct CountingOp: Operation {
    step: u32;
    id: i32;
}
type CountingOp::Output = i32;
mut fn CountingOp.poll(cx: &mut Cx): Poll<i32> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    return Poll<i32>::ready { value: self.id * 10 + (self.step as i32) };
}
fn next_idx(calls: i32*): usize {
    unsafe {
        let cur = *calls;
        *calls = cur + 1;
        if (cur == 0) { return 0; }
        return 1;
    }
}
async fn poll_selected(calls: i32*): i32 {
    var ops: CountingOp[2] = [
        CountingOp { step: 0, id: 3 },
        CountingOp { step: 0, id: 9 },
    ];
    return await ops[next_idx(calls)];
}
async fn poll_selected_discard(calls: i32*): i32 {
    var ops: CountingOp[2] = [
        CountingOp { step: 0, id: 4 },
        CountingOp { step: 0, id: 8 },
    ];
    discard await ops[next_idx(calls)];
    return 1;
}
struct OpHolder {
    ops: CountingOp[2];
}
async fn poll_holder_indexed(calls: i32*): i32 {
    var holder = OpHolder {
        ops: [
            CountingOp { step: 0, id: 5 },
            CountingOp { step: 0, id: 7 },
        ],
    };
    return await holder.ops[next_idx(calls)];
}
fn main(): i32 {
    var calls: i32 = 0;
    let out = task::block_on(poll_selected(&raw mut calls));
    if (calls != 1) { return 1; }
    if (out != 32) { return 2; }
    var calls2: i32 = 0;
    let out2 = task::block_on(poll_selected_discard(&raw mut calls2));
    if (calls2 != 1) { return 3; }
    if (out2 != 1) { return 4; }
    var calls3: i32 = 0;
    let out3 = task::block_on(poll_holder_indexed(&raw mut calls3));
    if (calls3 != 1) { return 5; }
    if (out3 != 52) { return 6; }
    return 0;
}
"""
            self.build_and_run("cr291_indexed_place", src, expected_exit=0)

    return [("W2AL3AsyncFixTests", W2AL3AsyncFixTests)]


for _factory in (
    _section_block_on,
    _section_task_cx,
    _section_pin_parser,
    _section_pinning_matrix,
    _section_async_borrow_defer,
    _section_combinators,
    _section_async_let,
    _section_group_local,
    _section_cancellation,
    _section_defer_await,
    _section_tls_close_notify,
    _section_not_across_await,
    _section_async_parser,
    _section_async_ergonomics,
    _section_async_runtime,
    _section_w2a_l3_async_fixes,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()

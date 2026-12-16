"""L10.5 tests: lifted E0209 in async fn, frame reverse drop order, and sync defer across await."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    if build_dir := os.environ.get("CRUX_BUILD_DIR"):
        return (Path(build_dir) / exe).resolve()
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()

PRELUDE = """module main;
import std::sync::mutex::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct YieldOnce impl Operation {
    step: u32;
    out: i32;
}
type YieldOnce.Output = i32;

fn YieldOnce.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<i32>.pending;
    }
    return Poll<i32>.ready { value: self.out };
}

struct TrackedYieldOnce impl Operation {
    step: u32;
    id: u64;
    log: u64*;
}
type TrackedYieldOnce.Output = u64;

fn TrackedYieldOnce.poll(self: &mut Self, cx: &mut Cx): Poll<u64> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<u64>.pending;
    }
    return Poll<u64>.ready { value: self.id };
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
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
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
    let w = Waker.noop();
    var cx = Cx.from_waker(&w);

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
fn Buf.flush(self: &mut Buf) {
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
    let w = Waker.noop();
    var cx = Cx.from_waker(&w);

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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

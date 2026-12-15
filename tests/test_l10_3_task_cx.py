"""L10.3 tests: std::task::Cx rename, std::task::waker split, context::Context distinctness, cross-target stdlib checks."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STDLIB = ROOT / "stdlib" / "std"


def _default_compiler() -> Path:
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class L103TaskCxTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_3-")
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

static WAKES: Atomic<u32> = Atomic.new(0);
static CLONES: Atomic<u32> = Atomic.new(0);
static RELEASES: Atomic<u32> = Atomic.new(0);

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

struct SplitOp impl Operation {
    step: u32;
    held: waker::Waker?;
}
type SplitOp.Output = u32;

fn SplitOp.poll(self: &mut Self, cx: &mut Cx): Poll<u32> {
    self.step += 1;
    if (self.step == 1) {
        let cloned: task::Waker = cx.waker().clone();
        self.held = move cloned;
        cx.waker().wake();
        return Poll<u32>.pending;
    }
    self.held = null;
    return Poll<u32>.ready { value: self.step * 10 };
}

async fn double_poll(): u32 {
    return await SplitOp { step: 0, held: null };
}

struct GateOp impl Operation {
    armed: bool;
}
type GateOp.Output = u32;

fn GateOp.poll(self: &mut Self, cx: &mut task::Cx): Poll<u32> {
    if (self.armed) {
        return Poll<u32>.ready { value: 7 };
    }
    self.armed = true;
    let w: Waker = cx.waker().clone();
    let t = thread::start(fn [move w](): i32 {
        w.wake();
        return 0;
    });
    discard (move t).join();
    return Poll<u32>.pending;
}

fn main(): i32 {
    {
        var raw = waker::Waker.noop();
        unsafe {
            raw = Waker.from_raw(
                3,
                WakerVtable { wake: on_wake, clone: on_clone, release: on_release }
            );
        }
        var op = SplitOp { step: 0, held: null };
        var cx = Cx.from_waker(&raw);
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
    match OsReactor.new() {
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

struct CheckBoth impl Operation {
    ctx: Context;
    stage: u32;
}
type CheckBoth.Output = bool;

fn inspect_cancel(ctx: &Context, _cx: &Cx): bool {
    return ctx.is_done();
}

fn CheckBoth.poll(self: &mut Self, cx: &mut Cx): Poll<bool> {
    if (inspect_cancel(&self.ctx, cx)) {
        if let r = self.ctx.reason() {
            return Poll<bool>.ready { value: r == Reason.cancelled };
        }
        return Poll<bool>.ready { value: false };
    }
    self.stage += 1;
    cx.waker().wake();
    return Poll<bool>.pending;
}

fn main(): i32 {
    let src = CancelSource.new();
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

struct Bad impl Operation {}
type Bad.Output = u32;
fn Bad.poll(self: &mut Self, _cx: &mut Context): Poll<u32> {
    return Poll<u32>.ready { value: 0 };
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


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main(verbosity=2)

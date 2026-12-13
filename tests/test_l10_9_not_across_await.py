"""L10.9 tests: @task::not_across_await -> E0923 on MutexGuard, RwLock guards, MainThread, wrappers."""

import json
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

struct ReadyOnce impl Operation {
    step: u32;
}
type ReadyOnce.Output = u32;

fn ReadyOnce.poll(self: &mut Self, cx: &mut Cx): Poll<u32> {
    self.step += 1;
    if (self.step == 1) {
        cx.waker().wake();
        return Poll<u32>.pending;
    }
    return Poll<u32>.ready { value: 1 };
}
"""


class L109NotAcrossAwaitTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_9-")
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

    def check_reject(self, name: str, source: str, expected_code: str = "E0923"):
        src = self.root / f"{name}.cx"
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
        src = self.root / f"{name}.cx"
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
    let c = GuardChoice.held { g: rw.read() };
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
    let m = Mutex<i32>.new(10);
    let rw = RwLock<i32>.new(4);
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


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main(verbosity=2)

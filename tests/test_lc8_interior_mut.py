"""LC8 regression tests: InteriorMut/Cell is Transfer iff contents Transfer (never Share),
explicit `impl not Transfer` on thread-affine stdlib types, and deleted sync `impl unsafe Transfer`."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class Lc8InteriorMutTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="lc8-")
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

    def check_src(self, name: str, source: str, extra_args=(), extra_env=None):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        env = dict(self.env)
        if extra_env:
            env.update(extra_env)
        res = subprocess.run(
            [
                str(COMPILER),
                "check",
                str(src),
                "--no-daemon",
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                *extra_args,
            ],
            cwd=self.root,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        return res, json.loads(res.stdout)

    def build_and_run(self, name: str, source: str, expected_rc: int = 42):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = subprocess.run(
            [
                str(COMPILER),
                "build",
                str(src),
                "-o",
                str(exe),
                "--no-daemon",
                "--format",
                "json",
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_rc, run.stderr)

    def test_interior_mut_conditional_transfer_and_never_share(self):
        # InteriorMut<T> and Cell<T> are Transfer iff T is Transfer, and never Share.
        ok_src = """module main;
import std::cell::Cell;
import std::memory::InteriorMut;
import std::thread;

struct GenericBox<T> {
    inner: InteriorMut<T>;
}

fn need_transfer<T: Transfer>(x: T) {
    discard move x;
}

fn pass_generic_transfer<T: Transfer>(b: GenericBox<T>) {
    need_transfer(move b);
}

fn main() {
    need_transfer(InteriorMut<i32>::new(1));
    need_transfer(Cell::new(2));
    let b = GenericBox<Cell<i32>> { inner: InteriorMut<Cell<i32>>::new(Cell::new(3)) };
    pass_generic_transfer(move b);
}
"""
        res, data = self.check_src("cond_transfer_ok", ok_src)
        self.assertEqual(res.returncode, 0, data)

        # Native thread handoff + return of Cell<i32>.
        run_src = """module main;
import std::cell::Cell;
import std::thread;

fn main(): i32 {
    let c = Cell::new(20);
    let h = thread::start(fn [move c](): Cell<i32> {
        c.set(c.get() + 22);
        return move c;
    });
    let out = (move h).join();
    return out.get();
}
"""
        self.build_and_run("cell_thread_handoff", run_src, 42)

        # Non-Transfer inside InteriorMut / Cell / GenericBox is rejected; Share is always rejected.
        rejects = [
            (
                "interior_mut_non_transfer",
                """module main;
import std::memory::InteriorMut;
import std::shared::Shared;
fn need_transfer<T: Transfer>(x: T) { discard move x; }
fn main() { need_transfer(InteriorMut<Shared<i32>>::new(Shared::new(1))); }
""",
            ),
            (
                "cell_non_transfer",
                """module main;
import std::cell::Cell;
import std::shared::Shared;
fn need_transfer<T: Transfer>(x: T) { discard move x; }
fn main() { need_transfer(Cell::new(Shared::new(1))); }
""",
            ),
            (
                "generic_box_non_transfer",
                """module main;
import std::memory::InteriorMut;
import std::shared::Shared;
struct GenericBox<T> { inner: InteriorMut<T>; }
fn need_transfer<T: Transfer>(x: T) { discard move x; }
fn main() { need_transfer(GenericBox<Shared<i32>> { inner: InteriorMut<Shared<i32>>::new(Shared::new(1)) }); }
""",
            ),
            (
                "interior_mut_never_share",
                """module main;
import std::memory::InteriorMut;
fn need_share<T: Share>(x: &T) {}
fn main() { let m = InteriorMut<i32>::new(1); need_share(&m); }
""",
            ),
            (
                "cell_never_share",
                """module main;
import std::cell::Cell;
fn need_share<T: Share>(x: &T) {}
fn main() { let c = Cell::new(1); need_share(&c); }
""",
            ),
        ]
        for label, src in rejects:
            with self.subTest(reject=label):
                r, d = self.check_src(label, src)
                self.assertEqual(r.returncode, 1, d)
                self.assertIn("E0863", [x["code"] for x in d.get("diagnostics", [])], d)

    def test_thread_affine_opt_outs_remain_non_transfer(self):
        # MainThread, OsReactor, RwLockReadGuard, RwLockWriteGuard, and StdoutLock must reject Transfer.
        cases = [
            (
                "main_thread",
                """module main;
import std::thread;
import std::thread::MainThread;
fn main() {
    let m = MainThread::new(1);
    let h = thread::start(fn [move m](): i32 { return 0; });
    (move h).join();
}
""",
                "Transfer",
            ),
            (
                "os_reactor",
                """module main;
import std::task::reactor::OsReactor;
fn need_transfer<T: Transfer>() {}
fn main() { need_transfer<OsReactor>(); }
""",
                "Transfer",
            ),
            (
                "rwlock_read_guard",
                """module main;
import std::sync::RwLock;
import std::thread;
fn main() {
    let l = RwLock::new(1);
    thread::scope(fn(s: &thread::Scope) {
        let g = l.read();
        let a = s.start(fn [move g](): i32 { return *g.get(); });
        (move a).join();
    });
}
""",
                None,
            ),
            (
                "rwlock_write_guard",
                """module main;
import std::sync::RwLock;
import std::thread;
fn main() {
    let l = RwLock::new(1);
    thread::scope(fn(s: &thread::Scope) {
        let g = l.write();
        let a = s.start(fn [move g](): i32 { return *g.get(); });
        (move a).join();
    });
}
""",
                None,
            ),
            (
                "stdout_lock",
                """module main;
import std::io;
fn need_transfer<T: Transfer>() {}
fn main() { need_transfer<io::StdoutLock>(); }
""",
                "StdoutLock",
            ),
            (
                "local_executor_non_transfer",
                """module main;
import std::task::local::LocalExecutor;
fn need_transfer<T: Transfer>() {}
fn main() { need_transfer<LocalExecutor>(); }
""",
                "LocalExecutor",
            ),
            (
                "local_executor_non_share",
                """module main;
import std::task::local::LocalExecutor;
fn need_share<T: Share>() {}
fn main() { need_share<LocalExecutor>(); }
""",
                "LocalExecutor",
            ),
        ]
        for label, src, needle in cases:
            with self.subTest(affine=label):
                r, d = self.check_src(label, src)
                self.assertEqual(r.returncode, 1, d)
                diags = d.get("diagnostics", [])
                self.assertIn("E0863", [x["code"] for x in diags], d)
                if needle:
                    self.assertTrue(any(needle in x["message"] for x in diags), d)

    def test_sync_structural_transfer_after_deleting_unsafe_overrides(self):
        # Mutex<T>, Once<T>, RwLock<T> deleted `impl unsafe Transfer` and now infer Transfer structurally.
        for rel in ("sync/mutex.agni", "sync/once.agni", "sync/rwlock.agni", "task/reactor.agni"):
            text = (ROOT / "stdlib" / "std" / rel).read_text(encoding="utf-8")
            self.assertNotIn("unsafe Transfer", text, rel)

        ok_src = """module main;
import std::cell::Cell;
import std::sync::{Mutex, Once, RwLock};
fn need_transfer<T: Transfer>() {}
fn main() {
    need_transfer<Mutex<i32>>();
    need_transfer<Mutex<Cell<i32>>>();
    need_transfer<Once<i32>>();
    need_transfer<Once<Cell<i32>>>();
    need_transfer<RwLock<i32>>();
    need_transfer<RwLock<Cell<i32>>>();
}
"""
        r, d = self.check_src("sync_transfer_ok", ok_src, extra_args=("--lint",))
        self.assertEqual(r.returncode, 0, d)
        self.assertEqual(d.get("diagnostics", []), [], d)

        # Redundant `impl unsafe Transfer` on concrete InteriorMut wrapper emits W0930.
        red_src = """module main;
import std::memory::InteriorMut;
/// SAFETY(owner): holds Transfer InteriorMut<i32>.
struct Boxed { v: InteriorMut<i32>; }
/// SAFETY(owner): redundant after LC8.
Boxed impl unsafe Transfer;
fn main() {}
"""
        r_red, d_red = self.check_src("redundant_transfer", red_src, extra_args=("--lint",))
        self.assertEqual(r_red.returncode, 0, d_red)
        w930 = [x for x in d_red.get("diagnostics", []) if x["code"] == "W0930"]
        self.assertTrue(w930, d_red)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()

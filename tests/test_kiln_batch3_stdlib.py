"""Regression tests for Kiln Batch 3 stdlib items 4 and 24.

Covers:
- Item 4 (FR-240): `std::fs::File` OS-released advisory locks (`lock`, `lock_shared`, `try_lock`,
  `try_lock_shared`, `unlock`) and `OpenOptions.lock_exclusive` (fails `ErrorKind::busy`).
- Item 24 (FR-185): `std::cell::RefCell<T>`, `Ref<T>`, and `RefMut<T>` runtime-checked lending cell
  with `Deref`/`DerefMut`, RAII drop release, `Shared<RefCell<T>>`, `with`/`with_mut`/`replace`/
  `swap`/`into_inner`/`get_mut`, and panic on borrow conflict.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

AGNI: Path = Path()


class KilnBatch3Stdlib(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni-kiln-b3-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def _env(self):
        return dict(
            os.environ,
            NO_COLOR="1",
            AGNI_DAEMON="off",
            AGNI_JOBS="1",
            AGNI_BUILD_JOBS="1",
            AGNI_FRONTEND_THREADS="1",
        )

    def _compile(
        self, source: str, name: str, *flags: str
    ) -> tuple[subprocess.CompletedProcess[str], Path]:
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        proc = subprocess.run(
            [str(AGNI), "build", str(src), "-o", str(exe), *flags],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=120,
        )
        return proc, exe

    def _run(
        self, source: str, name: str, *flags: str, expect_exit: int = 0
    ) -> subprocess.CompletedProcess[str]:
        build_proc, exe = self._compile(source, name, *flags)
        self.assertEqual(
            build_proc.returncode,
            0,
            f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}",
        )
        run_proc = subprocess.run(
            [str(exe)],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.assertEqual(
            run_proc.returncode,
            expect_exit,
            f"run output:\n{run_proc.stdout}\n{run_proc.stderr}",
        )
        return run_proc

    def test_item4_fr240_file_locks_and_lock_exclusive(self):
        src = """module main;
import std::fs::{File, OpenOptions};
import std::io::error::{ErrorKind, IoError};

fn run_checks(): i32 fails IoError {
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;

    let f1 = try File::open_with("world.lock", &opts);
    let f2 = try File::open_with("world.lock", &opts);
    let f3 = try File::open_with("world.lock", &opts);

    // Exclusive lock blocks second handle's try_lock / try_lock_shared and OpenOptions.lock_exclusive.
    try f1.lock();
    if (try f2.try_lock()) {
        return ok(1);
    }
    if (try f2.try_lock_shared()) {
        return ok(2);
    }
    var excl = OpenOptions::new();
    excl.read = true;
    excl.write = true;
    excl.create = true;
    excl.lock_exclusive = true;
    match File::open_with("world.lock", &excl) {
        ok(_f) => {
            return ok(3);
        },
        err(e) => {
            match e.kind {
                .busy => {},
                _ => {
                    return ok(4);
                },
            }
        },
    }

    // Unlock lets second handle acquire exclusive lock.
    try f1.unlock();
    if (!(try f2.try_lock())) {
        return ok(5);
    }
    if (try f1.try_lock()) {
        return ok(6);
    }
    try f2.unlock();

    // Shared locks coexist, while exclusive try_lock fails.
    try f1.lock_shared();
    if (!(try f2.try_lock_shared())) {
        return ok(7);
    }
    if (try f3.try_lock()) {
        return ok(8);
    }
    try f1.unlock();
    if (try f3.try_lock()) {
        return ok(9);
    }
    try f2.unlock();
    if (!(try f3.try_lock())) {
        return ok(10);
    }
    try f3.unlock();

    // OpenOptions.lock_exclusive acquires lock when free and drops release it.
    {
        let _held = try File::open_with("world.lock", &excl);
        if (try f1.try_lock()) {
            return ok(11);
        }
    }
    if (!(try f1.try_lock())) {
        return ok(12);
    }
    try f1.unlock();
    return ok(0);
}

fn main(): i32 {
    return match run_checks() {
        ok(code) => code,
        err(_e) => 99,
    };
}
"""
        self._run(src, "fr240_file_locks")

    def test_item4_fr240_os_releases_lock_on_child_crash(self):
        holder_src = """module main;
import std::fs::{File, OpenOptions};
import std::io;
import std::io::error::IoError;

fn hold(): i32 fails IoError {
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;
    opts.lock_exclusive = true;
    let _f = try File::open_with("crash.lock", &opts);
    discard io::println("LOCKED");
    discard io::stdout().flush();
    var buf: u8[8] = [0; 8];
    let _n = try io::stdin().read(&mut buf);
    return ok(0);
}

fn main(): i32 {
    return match hold() {
        ok(code) => code,
        err(_e) => 1,
    };
}
"""
        probe_src = """module main;
import std::fs::{File, OpenOptions};
import std::io::error::IoError;

fn probe(): i32 fails IoError {
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;
    let f = try File::open_with("crash.lock", &opts);
    if (try f.try_lock()) {
        try f.unlock();
        return ok(0);
    }
    return ok(10);
}

fn main(): i32 {
    return match probe() {
        ok(code) => code,
        err(_e) => 20,
    };
}
"""
        holder_build, holder_exe = self._compile(holder_src, "fr240_holder")
        self.assertEqual(
            holder_build.returncode,
            0,
            f"holder build failed:\n{holder_build.stdout}\n{holder_build.stderr}",
        )
        probe_build, probe_exe = self._compile(probe_src, "fr240_probe")
        self.assertEqual(
            probe_build.returncode,
            0,
            f"probe build failed:\n{probe_build.stdout}\n{probe_build.stderr}",
        )

        child = subprocess.Popen(
            [str(holder_exe)],
            cwd=self.root,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=self._env(),
        )
        try:
            assert child.stdout is not None
            line = child.stdout.readline().strip()
            self.assertEqual(line, "LOCKED")

            # While child holds the lock, probe must see contention (exit 10).
            while_held = subprocess.run(
                [str(probe_exe)],
                cwd=self.root,
                text=True,
                capture_output=True,
                env=self._env(),
                stdin=subprocess.DEVNULL,
                timeout=30,
            )
            self.assertEqual(while_held.returncode, 10)
        finally:
            child.kill()
            child.wait(timeout=15)
            if child.stdin is not None:
                child.stdin.close()
            if child.stdout is not None:
                child.stdout.close()
            if child.stderr is not None:
                child.stderr.close()

        # After abrupt child termination, OS must have released the lock (exit 0).
        after_kill = subprocess.run(
            [str(probe_exe)],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=30,
        )
        self.assertEqual(after_kill.returncode, 0)

    def test_item24_fr185_refcell_semantics(self):
        src = """module main;
import std::cell::RefCell;
import std::collection::ArrayList;
import std::shared::Shared;

fn main(): i32 {
    // Shared<RefCell<ArrayList<u32>>> (FR-185 pattern).
    let state = Shared::new(RefCell::new(ArrayList<u32>::new()));
    let other = state.clone();
    {
        var w1 = state.get().borrow_mut();
        w1.push(1);
    }
    {
        var w2 = other.get().borrow_mut();
        w2.push(2);
    }
    other.get().with_mut(fn(list: &mut ArrayList<u32>) {
        list.push(3);
    });
    assert(state.get().with(fn(list: &ArrayList<u32>): usize {
        return list.len();
    }) == 3, "len after pushes");

    // Multiple shared borrows coexist; borrow_mut_if_free returns null until all drop.
    {
        let r1 = state.get().borrow();
        let r2 = other.get().borrow();
        assert(r1.len() == 3, "deref r1");
        assert(r2.deref()[0] == 1 && r2.get()[1] == 2 && r1.deref()[2] == 3, "shared reads");
        assert(state.get().borrow_mut_if_free() == null, "borrow_mut_if_free blocked by shared borrows");
    }

    // Exclusive borrow blocks both borrow_if_free and borrow_mut_if_free until dropped.
    {
        var w = state.get().borrow_mut();
        w.push(4);
        w.deref_mut()[0] = 10;
        assert(other.get().borrow_if_free() == null, "borrow_if_free blocked by RefMut");
        assert(other.get().borrow_mut_if_free() == null, "borrow_mut_if_free blocked by RefMut");
        assert(w.get().len() == 4, "RefMut get");
        assert(w.get_mut()[0] == 10, "RefMut get_mut");
    }
    assert(state.get().borrow_if_free() != null, "shared borrow succeeds after RefMut drop");

    // replace, swap (including self-swap no-op), get_mut, and into_inner on linear T.
    var list_cell = RefCell::new(ArrayList<u32>::new());
    list_cell.get_mut().push(7);
    var replacement = ArrayList<u32>::new();
    replacement.push(9);
    replacement.push(8);
    let old = list_cell.replace(move replacement);
    assert(old.len() == 1 && old[0] == 7, "replace returns old");
    {
        let r = list_cell.borrow();
        assert(r.len() == 2, "replace stores new");
    }

    let c1 = RefCell::new(100);
    let c2 = RefCell::new(200);
    c1.swap(&c1);
    assert(c1.with(fn(v: &i32): bool { return *v == 100; }), "self-swap no-op");
    c1.swap(&c2);
    assert(c1.with(fn(v: &i32): bool { return *v == 200; }), "swap exchanges c1");
    assert(c2.with(fn(v: &i32): bool { return *v == 100; }), "swap exchanges c2");
    assert((move c1).into_inner() == 200, "copy into_inner");

    let unwrapped = (move list_cell).into_inner();
    assert(unwrapped.len() == 2 && unwrapped[0] == 9 && unwrapped[1] == 8, "linear into_inner");
    return 0;
}
"""
        self._run(src, "fr185_refcell_ok")

    def test_item24_fr185_refcell_panics_on_conflict(self):
        double_mut = """module main;
import std::cell::RefCell;

fn main(): i32 {
    let cell = RefCell::new(1);
    let _a = cell.borrow_mut();
    let _b = cell.borrow_mut();
    return 0;
}
"""
        build_proc, exe = self._compile(double_mut, "fr185_double_mut")
        self.assertEqual(
            build_proc.returncode,
            0,
            f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}",
        )
        run_proc = subprocess.run(
            [str(exe)],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.assertNotEqual(run_proc.returncode, 0, "expected panic on double borrow_mut")
        self.assertIn("already borrowed", run_proc.stderr)

        borrow_during_mut = """module main;
import std::cell::RefCell;

fn main(): i32 {
    let cell = RefCell::new(1);
    let _a = cell.borrow_mut();
    let _b = cell.borrow();
    return 0;
}
"""
        build_proc2, exe2 = self._compile(borrow_during_mut, "fr185_borrow_during_mut")
        self.assertEqual(
            build_proc2.returncode,
            0,
            f"build failed:\n{build_proc2.stdout}\n{build_proc2.stderr}",
        )
        run_proc2 = subprocess.run(
            [str(exe2)],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.assertNotEqual(run_proc2.returncode, 0, "expected panic on borrow during borrow_mut")
        self.assertIn("already mutably borrowed", run_proc2.stderr)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        AGNI = Path(sys.argv.pop(1)).resolve()
    elif "AGNI_COMPILER" in os.environ:
        AGNI = Path(os.environ["AGNI_COMPILER"]).resolve()
    else:
        raise SystemExit("usage: test_kiln_batch3_stdlib.py <path-to-agni>")
    unittest.main()

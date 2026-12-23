"""Regression tests for Kiln Batch 4 sema items (FR-308, FR-317, FR-307, FR-318)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _default_compiler() -> Path:
    exe = f"agni{EXE}"
    for build_dir in ("build", "build-release", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch4SemaTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch4-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
        )

    def _write_main(self, code: str) -> Path:
        path = self.tmp / "main.agni"
        path.write_text(code, encoding="utf-8")
        return path

    def _run_check(self, src: Path, *extra: str) -> dict:
        proc = subprocess.run(
            [str(COMPILER), "check", str(src), "--format", "json", *extra],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        return {
            "returncode": proc.returncode,
            "stdout": proc.stdout,
            "stderr": proc.stderr,
            "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
        }

    def _build_and_run(self, src: Path) -> subprocess.CompletedProcess:
        exe = self.tmp / f"out{EXE}"
        build = subprocess.run(
            [str(COMPILER), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertEqual(build.returncode, 0, msg=build.stdout + build.stderr)
        return subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)

    def _assert_diag(self, result: dict, code: str) -> list[dict]:
        self.assertNotEqual(result["returncode"], 0, msg=result["stdout"] + result["stderr"])
        diags = result["data"].get("diagnostics", [])
        matching = [d for d in diags if d.get("code") == code]
        self.assertTrue(matching, msg=f"expected {code} in {diags}")
        return matching

    def test_fr308_closure_derefmut_field_assign(self) -> None:
        src = self._write_main(
            """module main;
import std::ops;

struct Score {
    landed: i32;
}

struct Pair {
    a: i32;
    b: i32;
}

ref struct Guard: ops::Deref, ops::DerefMut {
    value: &mut Score;
}
type Guard::Target = Score;

fn Guard.deref(): &Score {
    return &*self.value;
}

mut fn Guard.deref_mut(): &mut Score {
    return &mut *self.value;
}

fn each<F: FnMut()>(f: F) {
    var cb = move f;
    cb();
    cb();
    cb();
}

fn main() {
    var score = Score { landed: 0 };
    {
        var guard = Guard { value: &mut score };
        let mine = &mut guard;
        mine.landed += 1;
        each(fn() { mine.landed += 1; });
    }
    assert(score.landed == 4, "deref_mut field assign inside closure");

    var total = 0;
    {
        var guard = Guard { value: &mut score };
        let shared: &Guard = &guard;
        each(fn() { total += shared.landed; });
    }
    assert(total == 12, "shared deref field read inside closure");

    var pair = Pair { a: 1, b: 10 };
    {
        var bump_a = fn() { pair.a += 1; };
        pair.b += 5;
        bump_a();
    }
    assert(pair.a == 2 && pair.b == 15, "disjoint field capture preserved");
}
"""
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_fr317_chained_call_on_temporary_guard(self) -> None:
        src = self._write_main(
            """module main;
import std::cell::RefCell;
import std::collection::ArrayList;
import std::sync::Mutex;

struct Score {
    landed: i32;
}

fn main() {
    let c = RefCell::new(ArrayList<u32>::new());
    c.borrow_mut().push(1);
    assert(c.borrow().len() == 1, "borrow_mut released before borrow");
    c.borrow_mut().push(2);
    assert(c.borrow().len() == 2, "second borrow_mut released before borrow");

    let m = Mutex::new(ArrayList<u32>::new());
    m.lock().push(42);
    assert(m.lock().len() == 1, "mutex temporary guard released");

    let s = RefCell::new(Score { landed: 0 });
    s.borrow_mut().landed += 3;
    assert(s.borrow().landed == 3, "field mutation through temporary guard");
    let first: u32 = c.borrow()[0];
    assert(first == 1, "index through temporary guard");
    let arr = RefCell::new([10, 20, 30]);
    assert(arr.borrow()[0..2][0] == 10 && arr.borrow()[0..2][1] == 20, "slice through temporary guard");
}
"""
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_fr307_closure_field_capture_e0863_note(self) -> None:
        src = self._write_main(
            """module main;

/// Raw pointer is never dereferenced across threads.
struct RawHolder: unsafe Share {
    p: const u8*;
}

fn need_share<T: Share>(v: T) {
    discard move v;
}

fn main() {
    let x: u8 = 7;
    let h = RawHolder { p: &raw x };
    need_share(fn() {
        discard h.p;
    });
}
"""
        )
        res = self._run_check(src, "--diagnostics-version", "1.2")
        matching = self._assert_diag(res, "E0863")
        combined = "\n".join(
            [d.get("message", "") for d in matching]
            + [n for d in matching for n in d.get("notes", [])]
        )
        self.assertIn("h.p", combined)
        self.assertIn("let whole = &h;", combined)
        self.assertIn("fn [move h]", combined)

        human = subprocess.run(
            [str(COMPILER), "check", str(src)],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertNotEqual(human.returncode, 0)
        self.assertIn("E0863", human.stderr)
        self.assertIn("let whole = &h;", human.stderr)

    def test_fr318_e0412_associated_type_double_colon(self) -> None:
        src = self._write_main(
            """module main;
import std::ops;

struct Score {
    landed: i32;
}

ref struct Guard: ops::Deref {
    value: &Score;
}

fn Guard.deref(): &Score {
    return self.value;
}

fn main() {}
"""
        )
        res = self._run_check(src)
        matching = self._assert_diag(res, "E0412")
        msg = matching[0].get("message", "")
        self.assertIn("type Guard::Target = ..;", msg)
        self.assertNotIn("type Guard.Target = ..;", msg)


if __name__ == "__main__":
    unittest.main()

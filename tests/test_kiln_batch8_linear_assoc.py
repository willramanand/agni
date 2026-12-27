"""Regression tests for FR-886 (linear associated types rejected with E0126)."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agni_tool import unittest_agni


EXE = ".exe" if os.name == "nt" else ""
AGNI = unittest_agni()


class KilnBatch8LinearAssocTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch8-linear-assoc-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
        )

    def _write(self, name: str, code: str) -> Path:
        path = self.tmp / name
        path.write_text(code, encoding="utf-8")
        return path

    def _run(self, args: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _expect_check_e0126(self, src: Path, *snippets: str) -> None:
        res = self._run(["check", str(src), "--cache-root", str(self.tmp / "cache-check")])
        combined = f"{res.stdout}\n{res.stderr}"
        self.assertNotEqual(res.returncode, 0, f"check unexpectedly passed for {src.name}:\n{combined}")
        self.assertEqual(combined.count("E0126"), 1, f"expected exactly one E0126 for {src.name}:\n{combined}")
        self.assertNotIn("E9000", combined, f"unexpected ICE E9000 for {src.name}:\n{combined}")
        for snippet in snippets:
            self.assertIn(snippet, combined, f"missing {snippet!r} for {src.name}:\n{combined}")

    def test_direct_linear_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "direct_linear_assoc.agni",
            """module main;

linear struct Handle {
    id: i32;
}

fn Handle.close(self) {
    let Handle { id } = move self;
    discard id;
}

interface Program {
    type View;
    fn make(): Self::View;
}

struct Game: Program {
    x: i32;
}

type Game::View = Handle;

fn Game.make(): Handle {
    return Handle { id: self.x };
}

fn run<P: Program>(p: &P) {
    let _v = p.make();
}

fn main(): i32 {
    let g = Game { x: 1 };
    run(&g);
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program", "Handle")

    def test_transitive_linear_wrapper_rejected_in_check(self) -> None:
        src = self._write(
            "transitive_linear_assoc.agni",
            """module main;

linear struct Handle {
    id: i32;
}

struct Wrap {
    h: Handle;
}

interface Program {
    type View;
    fn make(): Self::View;
}

struct Game: Program {
    x: i32;
}

type Game::View = Wrap;

fn Game.make(): Wrap {
    return Wrap { h: Handle { id: self.x } };
}

fn run<P: Program>(p: &P) {
    let _v = p.make();
}

fn main(): i32 {
    let g = Game { x: 1 };
    run(&g);
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program", "Wrap")

    def test_optional_linear_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "optional_linear_assoc.agni",
            """module main;

linear struct Handle {
    id: i32;
}

interface Program {
    type View;
    fn make(): Self::View;
}

struct Game: Program {
    x: i32;
}

type Game::View = Handle?;

fn Game.make(): Handle? {
    return Handle { id: self.x };
}

fn run<P: Program>(p: &P) {
    let _v = p.make();
}

fn main(): i32 {
    let g = Game { x: 1 };
    run(&g);
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_generic_linear_param_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "generic_linear_param_assoc.agni",
            """module main;

interface Program {
    type View;
}

struct Wrap<linear T>: Program {
    v: T;
}

type Wrap::View = T;

fn main(): i32 {
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_generic_linear_inner_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "generic_linear_inner_assoc.agni",
            """module main;

interface Program {
    type View;
}

struct Inner<linear U> {
    u: U;
}

struct Wrap<linear T>: Program {
    v: T;
}

type Wrap::View = Inner<T>;

fn main(): i32 {
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_result_linear_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "result_linear_assoc.agni",
            """module main;

linear struct Handle {
    id: i32;
}

interface Program {
    type View;
}

struct Game: Program {
    x: i32;
}

type Game::View = Result<Handle, i32>;

fn main(): i32 {
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_tuple_linear_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "tuple_linear_assoc.agni",
            """module main;

linear struct Handle {
    id: i32;
}

interface Program {
    type View;
}

struct Game: Program {
    x: i32;
}

type Game::View = (Handle, i32);

fn main(): i32 {
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_array_linear_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "array_linear_assoc.agni",
            """module main;

linear struct Handle {
    id: i32;
}

interface Program {
    type View;
}

struct Game: Program {
    x: i32;
}

type Game::View = Handle[1];

fn main(): i32 {
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_conditional_conformance_linear_assoc_rejected_in_check(self) -> None:
        src = self._write(
            "conditional_linear_assoc.agni",
            """module main;

interface Tag {}

linear struct Handle: Tag {
    id: i32;
}

interface Program {
    type View;
}

struct Box<linear T> {
    v: T;
}

Box<T: Tag> impl Program;
type Box::View = T;

fn main(): i32 {
    return 0;
}
""",
        )
        self._expect_check_e0126(src, "View", "Program")

    def test_nonlinear_generic_assoc_control(self) -> None:
        src = self._write(
            "nonlinear_generic_assoc_control.agni",
            """module main;

interface Tag {}

interface Program {
    type View;
    fn get(): Self::View;
}

struct Box<T: Copy> {
    v: T;
}

Box<T: Tag> impl Program;
type Box::View = T;

struct Item: Tag {
    n: i32;
}

fn Box.get(): T {
    return self.v;
}

fn run<P: Program>(p: &P): P::View {
    return p.get();
}

fn main(): i32 {
    let b = Box<Item> { v: Item { n: 7 } };
    let v = run(&b);
    if (v.n != 7) { return 1; }
    return 0;
}
""",
        )
        check = self._run(["check", str(src), "--cache-root", str(self.tmp / "cache-check")])
        self.assertEqual(check.returncode, 0, f"check failed:\n{check.stdout}\n{check.stderr}")
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache-build")])
        self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, 0, f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")

    def test_array_list_linear_index_control(self) -> None:
        src = self._write(
            "array_list_linear_index_control.agni",
            """module main;
import std::collection::ArrayList;

linear struct Handle {
    id: i32;
}

move fn Handle.close(): i32 {
    let Handle { id } = move self;
    return id;
}

fn main(): i32 {
    var xs = ArrayList<Handle>::new();
    xs.push(Handle { id: 19 });
    let first = &xs[0];
    let seen = first.id;
    var total = 0;
    while (true) {
        if let h = xs.pop() {
            total += (move h).close();
        } else {
            break;
        }
    }
    (move xs).destroy_empty();
    if (seen != 19 || total != 19) { return 1; }
    return 0;
}
""",
        )
        check = self._run(["check", str(src), "--cache-root", str(self.tmp / "cache-check")])
        self.assertEqual(check.returncode, 0, f"check failed:\n{check.stdout}\n{check.stderr}")
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache-build")])
        self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, 0, f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")

    def test_nonlinear_assoc_control(self) -> None:
        src = self._write(
            "nonlinear_assoc_control.agni",
            """module main;

struct ViewData {
    v: i32;
}

interface Program {
    type View;
    fn make(): Self::View;
}

struct Game: Program {
    x: i32;
}

type Game::View = ViewData;

fn Game.make(): ViewData {
    return ViewData { v: self.x };
}

fn run<P: Program>(p: &P): P::View {
    return p.make();
}

fn main(): i32 {
    let g = Game { x: 42 };
    let v = run(&g);
    if (v.v != 42) { return 1; }
    return 0;
}
""",
        )
        check = self._run(["check", str(src), "--cache-root", str(self.tmp / "cache-check")])
        self.assertEqual(check.returncode, 0, f"check failed:\n{check.stdout}\n{check.stderr}")
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache-build")])
        self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, 0, f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")


if __name__ == "__main__":
    unittest.main()

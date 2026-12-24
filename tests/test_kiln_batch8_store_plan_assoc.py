"""Regression tests for FR-888 (owned associated type projections in StorePlan)."""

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


class KilnBatch8StorePlanAssocTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch8-store-plan-assoc-")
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

    def _build_and_run(self, src: Path) -> subprocess.CompletedProcess[str]:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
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
        return run

    def _expect_fail(self, src: Path, code: str) -> None:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
        output = f"{build.stdout}\n{build.stderr}"
        self.assertNotEqual(build.returncode, 0, f"build unexpectedly succeeded:\n{output}")
        self.assertIn(code, output, f"expected {code} in:\n{output}")
        self.assertNotIn("E9000", output, f"unexpected ICE E9000 in:\n{output}")

    def test_owned_assoc_projection_in_generic_param_allowed(self) -> None:
        src = self._write(
            "owned_assoc_store_plan.agni",
            """module main;

struct Gpu<B> {
    value: B;
}

interface Program<linear V> {
    type Api;
    mut fn open(gpu: &mut Gpu<Self::Api>): V;
    mut fn step(view: &mut V);
    fn Self::close(view: V);
}

linear struct Card {
    value: i32;
}

ref struct Game: Program<Card> {
    count: &i32;
}

type Game::Api = i32;

mut fn Game.open(gpu: &mut Gpu<i32>): Card {
    gpu.value = gpu.value + *self.count;
    return Card { value: gpu.value };
}

mut fn Game.step(view: &mut Card) {
    view.value = view.value + 1;
}

fn Game::close(view: Card) {
    let Card { value } = move view;
    assert(value == 8);
}

fn play<linear V, ref P: Program<V>>(gpu: &mut Gpu<P::Api>, program: &mut P) {
    var view = program.open(gpu);
    program.step(&mut view);
    P::close(move view);
}

fn main() {
    let delta: i32 = 3;
    var gpu = Gpu<i32> { value: 4 };
    var game = Game { count: &delta };
    play<Card, Game>(&mut gpu, &mut game);
    assert(gpu.value == 7);
}
""",
        )
        self._build_and_run(src)

    def test_direct_owned_assoc_projection_ref_arg_allowed(self) -> None:
        src = self._write(
            "direct_owned_assoc_ref.agni",
            """module main;

interface Program {
    type Api;
    mut fn bump(api: &mut Self::Api);
}

ref struct Game: Program {
    count: &i32;
}

type Game::Api = i32;

mut fn Game.bump(api: &mut i32) {
    *api = *api + *self.count;
}

fn run_step<ref P: Program>(api: &mut P::Api, program: &mut P) {
    program.bump(api);
}

fn main() {
    let delta: i32 = 5;
    var api: i32 = 2;
    var game = Game { count: &delta };
    run_step<Game>(&mut api, &mut game);
    assert(api == 7);
}
""",
        )
        self._build_and_run(src)

    def test_ref_assoc_projection_still_enforces_e0204(self) -> None:
        src = self._write(
            "ref_assoc_e0204.agni",
            """module main;

ref struct Gpu<ref B> {
    value: B;
}

interface Program {
    ref type Api;
    mut fn open(gpu: &mut Gpu<Self::Api>);
}

ref struct Game: Program {
    count: &i32;
}

type Game::Api = &i32;

mut fn Game.open(gpu: &mut Gpu<&i32>) {}

fn play<ref P: Program>(gpu: &mut Gpu<P::Api>, program: &mut P) {
    program.open(gpu);
}

fn main() {
    let a: i32 = 1;
    let b: i32 = 2;
    var gpu = Gpu<&i32> { value: &a };
    var game = Game { count: &b };
    play<Game>(&mut gpu, &mut game);
}
""",
        )
        self._expect_fail(src, "E0204")

    def test_direct_ref_param_wrapper_still_enforces_e0204(self) -> None:
        src = self._write(
            "direct_ref_param_e0204.agni",
            """module main;

ref struct Wrap<ref B> {
    item: B;
}

ref struct Holder {
    count: &i32;
}

fn stash<ref P>(src: &mut Wrap<P>, dst: &mut P) {}

fn main() {
    let a: i32 = 1;
    let b: i32 = 2;
    var wrap = Wrap<Holder> { item: Holder { count: &a } };
    var holder = Holder { count: &b };
    stash<Holder>(&mut wrap, &mut holder);
}
""",
        )
        self._expect_fail(src, "E0204")

    def test_conditional_impl_preserves_ref_for_assoc_ownership_e0204(self) -> None:
        src = self._write(
            "cond_impl_ref_assoc_e0204.agni",
            """module main;

interface Tag {}
interface Program {
    type Api;
}

ref struct Box<ref T> {
    value: T;
}

Box<T: Tag> impl Program;
type Box::Api = T;

fn main() {}
""",
        )
        self._expect_fail(src, "E0204")


if __name__ == "__main__":
    unittest.main()

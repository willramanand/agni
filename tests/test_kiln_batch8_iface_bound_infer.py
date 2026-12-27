"""Regression tests for FR-885 (inferring unbound type params from interface bounds on bound params)."""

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


class KilnBatch8IfaceBoundInferTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch8-iface-bound-infer-")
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

    def _expect_fail(self, src: Path, code: str) -> str:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
        output = f"{build.stdout}\n{build.stderr}"
        self.assertNotEqual(build.returncode, 0, f"build unexpectedly succeeded:\n{output}")
        self.assertIn(code, output, f"expected {code} in:\n{output}")
        self.assertNotIn("E9000", output, f"unexpected ICE E9000 in:\n{output}")
        return output

    def test_fr885_repro_infers_view_from_program_bound(self) -> None:
        src = self._write(
            "fr885_repro.agni",
            """module main;

interface Program<V> {
    mut fn open(): V;
}

struct View {
    value: i32;
}

struct Counter: Program<View> {}

mut fn Counter.open(): View {
    return View { value: 1 };
}

fn play<V, P: Program<V>>(program: &mut P) {
    discard program.open();
}

fn main() {
    var game = Counter {};
    play(&mut game);
}
""",
        )
        self._build_and_run(src)

    def test_infers_linear_view_from_program_bound(self) -> None:
        src = self._write(
            "fr885_linear.agni",
            """module main;

interface Program<linear V> {
    mut fn open(): V;
    fn Self::close(view: V);
}

linear struct Card {
    value: i32;
}

struct Counter: Program<Card> {}

mut fn Counter.open(): Card {
    return Card { value: 42 };
}

fn Counter::close(view: Card) {
    let Card { value } = move view;
    assert(value == 42);
}

fn play<linear V, P: Program<V>>(program: &mut P) {
    let view = program.open();
    P::close(move view);
}

fn main() {
    var game = Counter {};
    play(&mut game);
}
""",
        )
        self._build_and_run(src)

    def test_multi_arg_interface_infers_one_or_both(self) -> None:
        src = self._write(
            "fr885_multi_arg.agni",
            """module main;

interface Map<K, V> {
    fn get(key: K): V;
}

struct IntMap: Map<i32, bool> {}

fn IntMap.get(key: i32): bool {
    return key == 7;
}

fn check_both<K, V, P: Map<K, V>>(m: &P) {
    discard m;
}

fn check_val<V, P: Map<i32, V>>(m: &P): V {
    return m.get(7);
}

interface Tag<K, V> {}
struct MultiTag: Tag<i32, bool>, Tag<u32, i32> {}

fn only_i32_val<V, P: Tag<i32, V>>(t: &P) {
    discard t;
}

fn main() {
    let m = IntMap {};
    check_both(&m);
    assert(check_val(&m));

    let t = MultiTag {};
    only_i32_val(&t);
}
""",
        )
        self._build_and_run(src)

    def test_generic_implementing_struct(self) -> None:
        src = self._write(
            "fr885_generic_struct.agni",
            """module main;

interface Program<V> {
    mut fn open(): V;
}

struct Wrapper<T: Copy>: Program<T> {
    value: T;
}

mut fn Wrapper.open(): T {
    return self.value;
}

fn play<V, P: Program<V>>(program: &mut P): V {
    return program.open();
}

fn main() {
    var w = Wrapper<i32> { value: 99 };
    assert(play(&mut w) == 99);
}
""",
        )
        self._build_and_run(src)

    def test_ambiguous_conformances_report_e0102_naming_candidates(self) -> None:
        src = self._write(
            "fr885_ambiguous.agni",
            """module main;

interface Program<V> {}

struct ViewA {
    value: i32;
}

struct ViewB {
    value: i32;
}

struct Counter: Program<ViewA>, Program<ViewB> {}

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var game = Counter {};
    play(&mut game);
}
""",
        )
        output = self._expect_fail(src, "E0102")
        self.assertIn("Program<", output)
        self.assertIn("ViewA", output)
        self.assertIn("ViewB", output)

        explicit_src = self._write(
            "fr885_ambiguous_explicit.agni",
            """module main;

interface Program<V> {}

struct ViewA {
    value: i32;
}

struct ViewB {
    value: i32;
}

struct Counter: Program<ViewA>, Program<ViewB> {}

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var game = Counter {};
    play<ViewA, Counter>(&mut game);
}
""",
        )
        self._build_and_run(explicit_src)

    def test_non_conforming_type_fails_without_crash(self) -> None:
        src = self._write(
            "fr885_non_conforming.agni",
            """module main;

interface Program<V> {}

struct View {
    value: i32;
}

struct Other {}

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var other = Other {};
    play(&mut other);
}
""",
        )
        self._expect_fail(src, "E0102")

        explicit_src = self._write(
            "fr885_non_conforming_explicit.agni",
            """module main;

interface Program<V> {}

struct View {
    value: i32;
}

struct Other {}

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var other = Other {};
    play<View, Other>(&mut other);
}
""",
        )
        self._expect_fail(explicit_src, "E0414")

    def test_conditional_conformance_filters_unsatisfied_candidate(self) -> None:
        ok_src = self._write(
            "fr885_conditional_ok.agni",
            """module main;

interface Tag {}
interface Program<V> {}

struct Good: Tag {}
struct Wrap<T> {
    value: T;
}

Wrap<T: Tag> impl Program<T>;

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var w = Wrap<Good> { value: Good {} };
    play(&mut w);
}
""",
        )
        self._build_and_run(ok_src)

        bad_src = self._write(
            "fr885_conditional_bad.agni",
            """module main;

interface Tag {}
interface Program<V> {}

struct Bad {}
struct Wrap<T> {
    value: T;
}

Wrap<T: Tag> impl Program<T>;

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var w = Wrap<Bad> { value: Bad {} };
    play(&mut w);
}
""",
        )
        self._expect_fail(bad_src, "E0102")

    def test_super_interface_conformance_infers_param(self) -> None:
        src = self._write(
            "fr885_super_interface.agni",
            """module main;

interface Program<V> {
    mut fn open(): V;
}

interface SubProgram<V>: Program<V> {}

struct View {
    value: i32;
}

struct Counter: SubProgram<View> {}

mut fn Counter.open(): View {
    return View { value: 7 };
}

fn play<V, P: Program<V>>(program: &mut P) {
    discard program.open();
}

fn main() {
    var game = Counter {};
    play(&mut game);
}
""",
        )
        self._build_and_run(src)

    def test_chained_multi_pass_inference(self) -> None:
        src = self._write(
            "fr885_chained.agni",
            """module main;

interface Foo<A> {}
interface Bar<B> {}

struct Alpha {}
struct Beta: Foo<Alpha> {}
struct Gamma: Bar<Beta> {}

fn chain<A, B: Foo<A>, C: Bar<B>>(c: &C) {
    discard c;
}

fn main() {
    let g = Gamma {};
    chain(&g);
}
""",
        )
        self._build_and_run(src)

    def test_inferred_linear_type_rejected_by_non_linear_param(self) -> None:
        src = self._write(
            "fr885_linear_reject.agni",
            """module main;

interface Program<linear V> {}

linear struct Card {
    value: i32;
}

struct Counter: Program<Card> {}

fn play<V, P: Program<V>>(program: &mut P) {
    discard move program;
}

fn main() {
    var game = Counter {};
    play(&mut game);
}
""",
        )
        self._expect_fail(src, "E0126")


if __name__ == "__main__":
    unittest.main()

"""Regression tests for FR-889 (generic calls wrapping concrete calls beside untyped number literals)."""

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


class KilnBatch8GenericLiteralBinopTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch8-generic-lit-")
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

    def test_generic_call_with_concrete_arg_beside_literal(self) -> None:
        src = self._write(
            "generic_literal_binop.agni",
            """module main;

fn same<T>(v: T): T { return move v; }
fn same_ref<ref T>(v: T): T { return move v; }
fn some<T>(v: T?): T {
    if let x = move v { return move x; }
    while (true) {}
}
fn half_u64(n: u64): u64 { return n; }
fn half_u8(n: u8): u8 { return n; }
fn half_u32(n: u32): u32 { return n; }
fn half_i64(n: i64): i64 { return n; }
fn half_f32(n: f32): f32 { return n; }
fn opt_u64(n: u64): u64? { return n; }

struct Box {}
fn Box.same<T>(v: T): T { return move v; }
struct Wrap<T> { val: T; }
fn make_wrap<T>(v: T): Wrap<T> { return Wrap<T> { val: move v }; }
fn unwrap<T>(w: Wrap<T>): T { return move w.val; }
fn wrap_u64(n: u64): Wrap<u64> { return Wrap<u64> { val: n }; }
fn ptr_fn(p: const u64*): const u64* { return p; }

fn main() {
    assert(same(half_u64(4)) == 4);
    assert(same(half_u8(4)) == 4);
    assert(same(half_u32(4000000000)) == 4000000000);
    assert(same(half_i64(4)) == 4);
    assert(same(half_f32(4)) == 4);

    // Literal on LHS.
    assert(4 == same(half_u64(4)));
    assert(4000000000 == same(half_u32(4000000000)));

    // Ordering and arithmetic.
    assert(same(half_u64(4)) < 5);
    assert(same(half_u64(4)) + 1 == 5);
    assert(same(half_u32(4)) + 1 == 5);

    // Optional wrapper generic.
    assert(some(opt_u64(4)) == 4);

    // <ref T> returning borrowed and owned values.
    let x: u64 = 4;
    assert(*same_ref(&x) == 4);
    assert(same_ref(half_u64(4)) == 4);

    // Method call generic.
    let b = Box {};
    assert(b.same(half_u64(4)) == 4);

    // Pointer compare through generic calls.
    let pv: u64 = 4;
    let p: const u64* = &raw pv;
    assert(same(ptr_fn(p)) == same(ptr_fn(p)));

    // Preserved untyped-literal inference.
    assert(same(2) == 2.0);
    assert(same(same(2)) == 2.0);
    assert(2.0 == same(2));
    assert(1 + 2 == 3.0);
    assert(same(1 + 2) == 3.0);
    assert(same(4) == 4);
    assert(same(unwrap(wrap_u64(4))) == 4);
}
""",
        )
        self._build_and_run(src)

    def test_mismatched_call_types_emit_e0102(self) -> None:
        src = self._write(
            "generic_literal_mismatch.agni",
            """module main;
fn same<T>(v: T): T { return move v; }
fn half_u64(n: u64): u64 { return n; }
fn other_u32(): u32 { return 4; }
fn main() {
    assert(same(half_u64(4)) == other_u32());
}
""",
        )
        self._expect_fail(src, "E0102")

    def test_mismatched_unhinted_calls_emit_e0102(self) -> None:
        src = self._write(
            "generic_unhinted_pair_mismatch.agni",
            """module main;
fn same<T>(v: T): T { return move v; }
fn half_u64(n: u64): u64 { return n; }
fn other_i32(): i32 { return 4; }
fn main() {
    assert(same(half_u64(4)) == same(other_i32()));
}
""",
        )
        self._expect_fail(src, "E0102")

    def test_parametric_wrap_vs_literal_emits_e0102(self) -> None:
        src = self._write(
            "generic_wrap_literal.agni",
            """module main;
struct Wrap<T> { val: T; }
fn make_wrap<T>(v: T): Wrap<T> { return Wrap<T> { val: move v }; }
fn main() {
    assert(make_wrap(4) == 4);
}
""",
        )
        self._expect_fail(src, "E0102")

    def test_pointer_vs_literal_emits_e0102(self) -> None:
        src = self._write(
            "generic_ptr_literal.agni",
            """module main;
fn same<T>(v: T): T { return move v; }
fn ptr_fn(p: const u64*): const u64* { return p; }
fn main() {
    let pv: u64 = 4;
    let p: const u64* = &raw pv;
    assert(same(ptr_fn(p)) == 4);
}
""",
        )
        self._expect_fail(src, "E0102")

    def test_non_numeric_and_ref_vs_literal_emit_e0102(self) -> None:
        src_struct = self._write(
            "generic_struct_literal.agni",
            """module main;
struct Tag {}
fn same<T>(v: T): T { return move v; }
fn make_tag(): Tag { return Tag {}; }
fn main() {
    assert(same(make_tag()) == 4);
}
""",
        )
        self._expect_fail(src_struct, "E0102")

        src_struct_lhs = self._write(
            "generic_struct_literal_lhs.agni",
            """module main;
struct Tag {}
fn same<T>(v: T): T { return move v; }
fn make_tag(): Tag { return Tag {}; }
fn main() {
    assert(4 == same(make_tag()));
}
""",
        )
        self._expect_fail(src_struct_lhs, "E0102")

        src_ref = self._write(
            "generic_ref_literal.agni",
            """module main;
fn same_ref<ref T>(v: T): T { return move v; }
fn main() {
    let x: u64 = 4;
    assert(same_ref(&x) == 4);
}
""",
        )
        self._expect_fail(src_ref, "E0102")


if __name__ == "__main__":
    unittest.main()

"""Regression tests for Kiln Batch 5 items (compiler bugs 1-12, tests 21, wishlist wins)."""

import json
import os
from pathlib import Path
import shutil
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


class KilnBatch5Tests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch5-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
        )

    def _write(self, rel: str, code: str) -> Path:
        path = self.tmp / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(code, encoding="utf-8")
        return path

    def _check(self, src: Path, *extra: str) -> dict:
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

    def _build_and_run(self, src: Path, expect_exit: int = 0) -> subprocess.CompletedProcess:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = subprocess.run(
            [str(COMPILER), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=60,
        )
        self.assertEqual(run.returncode, expect_exit, f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
        return run

    def test_fr437_static_atomic_array_writable(self) -> None:
        src = self._write(
            "fr437.agni",
            """module main;
import std::atomic::Atomic;
static COUNTS: Atomic<i64>[2] = [Atomic::new(1), Atomic::new(2)];
fn main(): i32 {
    COUNTS[0].store_explicit(7, .relaxed);
    return (COUNTS[0].load_explicit(.relaxed) - 7) as i32;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr350_incremental_second_debug_build(self) -> None:
        pkg = self.tmp / "fr350"
        (pkg / "src").mkdir(parents=True)
        (pkg / "agni.toml").write_text(
            '[package]\nname = "fr350"\nversion = "0.1.0"\n', encoding="utf-8"
        )
        (pkg / "src" / "main.agni").write_text(
            """module main;
import std::collection::ArrayList;
import std::io;
fn least(numbers: &mut ArrayList<i64>): i64 {
    numbers.as_mut_slice().sort_unstable_by_key(fn(number) => *number);
    return numbers[0];
}
fn main() {
    var n = ArrayList<i64>::new();
    n.push(2);
    n.push(1);
    let found = least(&mut n);
    discard io::println($"{found}");
}
""",
            encoding="utf-8",
        )
        r1 = subprocess.run(
            [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertEqual(r1.returncode, 0, f"run 1 failed:\n{r1.stdout}\n{r1.stderr}")
        self.assertIn("1", r1.stdout)
        shutil.rmtree(pkg / ".agni" / "build" / "dev", ignore_errors=True)
        r2 = subprocess.run(
            [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertEqual(r2.returncode, 0, f"run 2 failed:\n{r2.stdout}\n{r2.stderr}")
        self.assertIn("1", r2.stdout)

    def test_fr463_const_for_temp_drop_in_dead_branch(self) -> None:
        self._write(
            "note.agni",
            """module note;
import std::meta;
@meta::annotation("struct")
pub struct OneOf: Copy {}
""",
        )
        src = self._write(
            "fr463.agni",
            """module main;
import note;
import std::meta;
import std::string::String;
pub struct Faults { texts: String; }
mut fn Faults.add(text: String) { self.texts.push_str(move text); }
pub interface Shape {
    fn Self::is_optional(): bool { return false; }
    fn Self::describe(faults: &mut Faults) {
        let is_choice = meta::of<Self>().has<note::OneOf>();
        const for <F: Shape>(field in meta::fields<Self>()) {
            if (is_choice && (field.has_default() || !F::is_optional())) {
                faults.add(String::format($"the field {field.name()}"));
            }
        }
    }
}
i32 impl Shape;
pub fn i32::describe(faults: &mut Faults) { faults.add(String::from("number")); }
fn describe<T: Shape>(faults: &mut Faults) { T::describe(faults); }
struct Plain: Shape { a: i32; b: i32 = 3; }
fn main(): i32 {
    var faults = Faults { texts: String::new() };
    describe<Plain>(&mut faults);
    return faults.texts.len() as i32;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr447_bitnot_inverts_before_widening(self) -> None:
        bad = self._write(
            "fr447_implicit.agni",
            """module main;
struct Column { free: u64; }
fn inverted(low: u32, high: u32): Column {
    return { free: ~(low | high) };
}
fn main(): i32 {
    return if (inverted(0, 0).free == 0) { 1 } else { 0 };
}
""",
        )
        res = self._check(bad)
        self.assertNotEqual(res["returncode"], 0, "implicit widening of unsigned ~ must fail")
        combined = res["stdout"] + res["stderr"]
        self.assertIn("E0102", combined)
        self.assertIn("cannot implicitly widen bitwise complement", combined)
        self.assertIn("as u64", combined)

        ok = self._write(
            "fr447_explicit.agni",
            """module main;
struct Column { free: u64; }
fn inverted_narrow(low: u32, high: u32): Column {
    return { free: (~(low | high)) as u64 };
}
fn inverted_wide(low: u32, high: u32): Column {
    return { free: ~((low | high) as u64) };
}
fn main(): i32 {
    let narrow = inverted_narrow(0, 0);
    if (narrow.free != 0x0000_0000_FFFF_FFFF) { return 1; }
    let wide = inverted_wide(0, 0);
    if (wide.free != 0xFFFF_FFFF_FFFF_FFFF) { return 2; }
    let all_ones: u64 = ~0;
    if (all_ones != 0xFFFF_FFFF_FFFF_FFFF) { return 3; }
    return 0;
}
""",
        )
        ok_check = self._check(ok)
        self.assertEqual(ok_check["returncode"], 0, f"check failed:\n{ok_check['stdout']}\n{ok_check['stderr']}")
        self.assertEqual(
            ok_check["data"].get("diagnostics", []),
            [],
            f"unexpected diagnostics:\n{ok_check['stdout']}\n{ok_check['stderr']}",
        )
        self.assertEqual(
            ok_check["data"].get("warnings", []),
            [],
            f"unexpected warnings:\n{ok_check['stdout']}\n{ok_check['stderr']}",
        )
        self._build_and_run(ok, expect_exit=0)

    def test_fr427_442_377_fn_bound_result_typing(self) -> None:
        src = self._write(
            "fr427.agni",
            """module main;
enum Kind: u8 { solid, air }
fn first<F: FnMut(u32): u64?>(var giver_of: F): u64? {
    let giver: u64? = giver_of(1);
    return giver;
}
fn is_solid<F: Fn(i32): Kind>(kinds: &F): bool {
    return kinds(1) == .solid;
}
fn main(): i32 {
    let g = first(fn(x: u32): u64? => (x as u64) + 5);
    let f = fn(x: i32): Kind => if (x > 0) { Kind::solid } else { Kind::air };
    if (!is_solid(&f)) { return 1; }
    return if ((g ?? 0) == 6) { 0 } else { 2 };
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr372_closure_assign_through_derefmut_guard_field(self) -> None:
        src = self._write(
            "fr372.agni",
            """module main;
import std::ops;
struct Score { landed: i32; }
ref struct Guard: ops::Deref, ops::DerefMut {
    target: &mut Score;
}
type Guard::Target = Score;
fn Guard.deref(): &Score { return self.target; }
mut fn Guard.deref_mut(): &mut Score { return &mut *self.target; }
ref struct Res { score: Guard; }
fn each<F: FnMut()>(var f: F) { f(); }
fn tick(my: &mut Res) {
    each(fn() { my.score.landed += 1; });
}
fn main(): i32 {
    var s = Score { landed: 41 };
    var r = Res { score: Guard { target: &mut s } };
    tick(&mut r);
    return s.landed - 42;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr551_fmt_file_const_match_arm(self) -> None:
        src = self._write(
            "fr551.agni",
            """module main;
const AIR: u32 = 0;
fn is_open(value: u32): bool {
    return match value {
        AIR => true,
        _ => false,
    };
}
""",
        )
        res = subprocess.run(
            [str(COMPILER), "fmt", "--check", str(src)],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=60,
        )
        self.assertNotIn("F0001", res.stderr + res.stdout, f"fmt refused const match arm:\n{res.stdout}\n{res.stderr}")
        self.assertIn(res.returncode, (0, 1))

    def test_fr482_cast_followed_by_less_than(self) -> None:
        src = self._write(
            "fr482.agni",
            """module main;
fn cmp(x: u32, y: i32): bool { return x as i32 < y; }
fn main(): i32 { return if (cmp(3, 5) && !(cmp(7, 5))) { 0 } else { 1 }; }
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr532_operator_with_if_rhs(self) -> None:
        src = self._write(
            "fr532.agni",
            """module main;
import std::ops;
struct Vec: ops::Mul<f64>, ops::Mul<Vec> { x: f64; }
type Vec::ops::Mul<f64>::Output = Vec;
type Vec::ops::Mul<Vec>::Output = Vec;
move fn Vec::ops::Mul<f64>.mul(s: f64): Vec { return Vec { x: self.x * s }; }
move fn Vec::ops::Mul<Vec>.mul(other: Vec): Vec { return Vec { x: self.x * other.x }; }
const FAST: f64 = 2.0;
const SLOW: f64 = 0.5;
fn main(): i32 {
    let d = Vec { x: 4.0 };
    let way = d * (if (true) { FAST } else { SLOW });
    return if (way.x == 8.0) { 0 } else { 1 };
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr508_concrete_interface_default_assoc_fn(self) -> None:
        src = self._write(
            "fr508.agni",
            """module main;
interface Blankable {
    fn Self::blank(): i32 { return 7; }
}
struct Manifest: Blankable { v: i32; }
fn main(): i32 {
    return Manifest::blank() - 7;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_fr519_result_expect_void_and_no_bogus_option_hint(self) -> None:
        src_ok = self._write(
            "fr519_ok.agni",
            """module main;
import std::result;
enum Err { bad }
fn work() fails Err { return ok(); }
fn main(): i32 {
    work().expect("should succeed");
    return 0;
}
""",
        )
        self._build_and_run(src_ok, expect_exit=0)

        src_bad = self._write(
            "fr519_bad.agni",
            """module main;
import std::option;
import std::result;
enum Err { bad }
fn work() fails Err { return ok(); }
fn main() { work().ok().expect("nope"); }
""",
        )
        res = self._check(src_bad)
        self.assertNotEqual(res["returncode"], 0)
        self.assertNotIn("import std::option", res["stdout"] + res["stderr"])

    def test_fr349_pub_import_prefers_exported_fn_over_submodule(self) -> None:
        pkg_a = self.tmp / "anim"
        (pkg_a / "src").mkdir(parents=True)
        (pkg_a / "agni.toml").write_text('[package]\nname = "anim"\nversion = "0.1.0"\n', encoding="utf-8")
        (pkg_a / "src" / "blend.agni").write_text(
            "module blend;\npub fn helper(): i32 { return 9; }\n", encoding="utf-8"
        )
        (pkg_a / "src" / "lib.agni").write_text(
            "module anim;\nimport blend as blend_mod;\npub fn blend(): i32 { return blend_mod::helper(); }\n",
            encoding="utf-8",
        )
        pkg_b = self.tmp / "app"
        (pkg_b / "src").mkdir(parents=True)
        (pkg_b / "agni.toml").write_text(
            f'[package]\nname = "app"\nversion = "0.1.0"\n[dependencies]\nanim = {{ path = "{pkg_a.as_posix()}" }}\n',
            encoding="utf-8",
        )
        (pkg_b / "src" / "lib.agni").write_text("module app;\npub import anim::{blend};\n", encoding="utf-8")
        pkg_c = self.tmp / "consumer"
        (pkg_c / "src").mkdir(parents=True)
        (pkg_c / "agni.toml").write_text(
            f'[package]\nname = "consumer"\nversion = "0.1.0"\n[dependencies]\napp = {{ path = "{pkg_b.as_posix()}" }}\n',
            encoding="utf-8",
        )
        (pkg_c / "src" / "main.agni").write_text(
            "module main;\nimport app::blend;\nfn main(): i32 { return blend() - 9; }\n",
            encoding="utf-8",
        )
        res = subprocess.run(
            [str(COMPILER), "run", "--manifest-path", str(pkg_c / "agni.toml")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, f"FR-349 failed:\n{res.stdout}\n{res.stderr}")

    def test_fr334_483_520_lazy_assert_and_failed_test_stdout(self) -> None:
        src = self._write(
            "fr334_pass.agni",
            """module main;
import std::atomic::Atomic;
import std::string::String;
static CALLS: Atomic<i64> = Atomic::new(0);
fn side_effect(): i64 { CALLS.store_explicit(1, .relaxed); return 1; }
fn main(): i32 {
    let got = 42;
    assert(got == 42, $"unexpected {side_effect()}");
    return CALLS.load_explicit(.relaxed) as i32;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

        pkg = self.tmp / "fr520"
        (pkg / "src").mkdir(parents=True)
        (pkg / "agni.toml").write_text('[package]\nname = "fr520"\nversion = "0.1.0"\n', encoding="utf-8")
        (pkg / "src" / "lib.agni").write_text(
            """module fr520;
import std::io;
import std::string::String;
test "fails_with_details" {
    discard io::println("measured_stdout=123");
    let got = 7;
    assert(got == 9, $"got={got}, want=9");
}
""",
            encoding="utf-8",
        )
        t = subprocess.run(
            [str(COMPILER), "test", "--manifest-path", str(pkg / "agni.toml")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertNotEqual(t.returncode, 0)
        combined = t.stdout + t.stderr
        self.assertIn("got=7, want=9", combined)
        self.assertIn("measured_stdout=123", combined)

    def test_fr633_x87_stack_no_tailcall_leak(self) -> None:
        self._write(
            "fr633_part.agni",
            """module fr633_part;

pub struct F32x3 { pub a: f32; pub b: f32; pub c: f32; }
pub struct F32x4 { pub a: f32; pub b: f32; pub c: f32; pub d: f32; }
pub struct F64x3 { pub a: f64; pub b: f64; pub c: f64; }

@codegen::noinline
pub fn mk_f32x3(x: f32): F32x3 { return { a: x, b: x + 1.0, c: x + 2.0 }; }
@codegen::noinline
pub fn first_f32x3(x: f32): f32 { return mk_f32x3(x).a; }

@codegen::noinline
pub fn mk_f32x4(x: f32): F32x4 { return { a: x, b: x + 1.0, c: x + 2.0, d: x + 3.0 }; }
@codegen::noinline
pub fn first_f32x4(x: f32): f32 { return mk_f32x4(x).a; }

@codegen::noinline
pub fn mk_f64x3(x: f64): F64x3 { return { a: x, b: x + 1.0, c: x + 2.0 }; }
@codegen::noinline
pub fn first_f64x3(x: f64): f64 { return mk_f64x3(x).a; }
""",
        )
        src = self._write(
            "fr633_main.agni",
            """module main;
import fr633_part::{first_f32x3, mk_f32x3, first_f32x4, mk_f32x4, first_f64x3, mk_f64x3};

fn main(): i32 {
    var s1: f32 = 0.0;
    for (_ in 0..16) { s1 += first_f32x3(1.0); }
    let r1 = mk_f32x3(1.0);
    if (r1.a != 1.0 || r1.b != 2.0 || r1.c != 3.0 || s1 != 16.0) { return 1; }

    var s2: f32 = 0.0;
    for (_ in 0..16) { s2 += first_f32x4(2.0); }
    let r2 = mk_f32x4(2.0);
    if (r2.a != 2.0 || r2.b != 3.0 || r2.c != 4.0 || r2.d != 5.0 || s2 != 32.0) { return 2; }

    var s3: f64 = 0.0;
    for (_ in 0..16) { s3 += first_f64x3(3.0); }
    let r3 = mk_f64x3(3.0);
    if (r3.a != 3.0 || r3.b != 4.0 || r3.c != 5.0 || s3 != 48.0) { return 3; }

    return 0;
}
""",
        )
        for level in (1, 2, 3):
            exe = self.tmp / f"fr633_o{level}{EXE}"
            build = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    str(src),
                    "--release",
                    f"--opt-level={level}",
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(self.tmp / f"cache_o{level}"),
                ],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(build.returncode, 0, f"O{level} build failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, env=self.env, timeout=60)
            self.assertEqual(run.returncode, 0, f"O{level} run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")

    def test_fr354_value_match_block_arm_with_discard_io(self) -> None:
        src = self._write(
            "fr354.agni",
            """module main;
import std::io;
fn choose(count: u32): i32 {
    let is_one = match count {
        1 => true,
        _ => {
            discard io::println("usage");
            return 2;
        },
    };
    return if is_one { 0 } else { 1 };
}
fn main(): i32 {
    if (choose(1) != 0) { return 1; }
    if (choose(2) != 2) { return 2; }
    return 0;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

    def test_wishlist_wins_and_diagnostics(self) -> None:
        # FR-394/324 (.hit { place, .. }), FR-507 (Slice<StringView>.contains),
        # FR-527 (if let (x, z) = opt_pair), FR-518 (array literal of tuples in for),
        # FR-509 (i128/u128 interpolation), FR-512 (two _ params), FR-462 (json Reader.token_offset)
        src = self._write(
            "wishlist_ok.agni",
            """module main;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::json;

enum Hit { miss, hit { place: i32, dist: i32 } }

fn ignore_two(_: i32, _: i32): i32 { return 1; }

fn main(): i32 {
    let h = Hit::hit { place: 5, dist: 9 };
    let p = match h {
        .hit { place, .. } => place,
        .miss => 0,
    };
    if (p != 5) { return 1; }

    let names: StringView[2] = ["alpha", "beta"];
    let view: Slice<StringView> = &names;
    let needle: StringView = "beta";
    if (!view.contains(&needle)) { return 2; }

    let pair: (i32, i32)? = (3, 4);
    var sum: i32 = 0;
    if let (x, z) = pair { sum = x + z; }
    if (sum != 7) { return 3; }

    var acc: i32 = 0;
    for ((a, b) in [(1, 2), (3, 4)]) { acc += *a + *b; }
    if (acc != 10) { return 4; }

    let big: i128 = -170141183460469231731687303715884105727 - 1;
    let s = String::format($"{big}");
    if (s.view() != "-170141183460469231731687303715884105728") { return 5; }

    if (ignore_two(1, 2) != 1) { return 6; }

    var r = json::Reader::from_str("  true");
    discard r.next();
    if (r.token_offset() != 2) { return 7; }

    return 0;
}
""",
        )
        self._build_and_run(src, expect_exit=0)

        # Diagnostics: FR-484 (Slice.eq), FR-359 (slice::empty), FR-517 (* deref), FR-402 (field name + line)
        diag_slice = self._check(
            self._write(
                "d_slice.agni",
                "module main;\nfn f(a: Slice<u8>, b: Slice<u8>): bool { return a == b; }\n",
            )
        )
        self.assertIn("eq", diag_slice["stdout"] + diag_slice["stderr"])

        diag_empty = self._check(
            self._write("d_empty.agni", "module main;\nfn f(): Slice<u8> { return []; }\n")
        )
        self.assertIn("slice::empty", diag_empty["stdout"] + diag_empty["stderr"])

        diag_deref = self._check(
            self._write(
                "d_deref.agni",
                'module main;\nimport std::string::String;\nfn f(c: &i32): String { return String::format($"{c}"); }\n',
            )
        )
        self.assertIn("*", diag_deref["stdout"] + diag_deref["stderr"])

        diag_collide = self._check(
            self._write(
                "d_collide.agni",
                "module main;\nstruct S { foo: i32; }\nfn S.foo(): i32 { return self.foo; }\n",
            )
        )
        self.assertIn("foo", diag_collide["stdout"] + diag_collide["stderr"])


if __name__ == "__main__":
    unittest.main()

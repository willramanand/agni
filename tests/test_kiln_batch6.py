"""Regression tests for Kiln Batch 6 items (FR-669 f16/bf16 interpolation, FR-529 enum Clone, FR-733 bitnot shift literal width)."""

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
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch6Tests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-")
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

    def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def _check_json(self, src: Path) -> dict:
        proc = self._run(["check", str(src), "--format", "json"])
        return {
            "returncode": proc.returncode,
            "stdout": proc.stdout,
            "stderr": proc.stderr,
            "data": json.loads(proc.stdout) if proc.stdout.strip().startswith("{") else {},
        }

    def _build_and_run(self, code: str, release: bool = False) -> subprocess.CompletedProcess[str]:
        src = self._write("main.agni", code)
        out = self.tmp / f"prog{EXE}"
        args = ["build", str(src), "-o", str(out), "--cache-root", str(self.tmp / "cache")]
        if release:
            args.append("--release")
        res = self._run(args)
        self.assertEqual(res.returncode, 0, msg=f"build failed:\n{res.stdout}\n{res.stderr}")
        return subprocess.run(
            [str(out)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def test_fr669_f16_bf16_interpolation(self) -> None:
        code = """\
module main;

import std::io;
import std::string::String;

fn main() {
    let half: f16 = 1.5;
    let bf: bf16 = 2.5 as bf16;
    discard io::println($"{half}");
    discard io::println($"{half:F2}");
    discard io::println($"{bf}");
    discard io::println($"{bf:F1}");
    let s = String::format($"h={half:F2},b={bf:F1}");
    assert(s.view() == "h=1.50,b=2.5");
}
"""
        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=run.stderr)
                lines = [ln.strip() for ln in run.stdout.splitlines()]
                self.assertEqual(lines, ["1.5", "1.50", "2.5", "2.5"])

    def test_fr669_f16_invalid_specifier_rejected(self) -> None:
        src = self._write(
            "bad.agni",
            """\
module main;
import std::io;
fn main() {
    let half: f16 = 1.5;
    discard io::println($"{half:X}");
}
""",
        )
        res = self._run(["check", str(src)])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("E0125", res.stdout + res.stderr)

    def test_fr529_clone_backing_int_enum_and_struct(self) -> None:
        code = """\
module main;

import std::ops;

pub enum Kind: u8 impl ops::Eq, ops::Clone, Copy {
    first,
    second,
}

struct Rule: ops::Clone {
    pub kind: Kind;
}

fn main() {
    let rule = Rule { kind: .first };
    assert(rule.clone().kind == .first);
    let second = Kind::second;
    assert(second.clone() == .second);
}
"""
        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=run.stderr)

    def test_fr529_clone_fieldless_and_payload_enums(self) -> None:
        code = """\
module main;

import std::ops;
import std::string::String;

enum Color: ops::Eq, ops::Clone {
    red,
    green,
    blue,
}

enum Msg: ops::Eq, ops::Clone {
    empty,
    num { v: i32 },
    text { s: String },
    pair { a: String, b: i32 },
}

fn main() {
    let c = Color::green;
    assert(c.clone() == Color::green);

    let m0 = Msg::empty;
    assert(m0.clone() == Msg::empty);

    let m1 = Msg::num { v: 42 };
    assert(m1.clone() == Msg::num { v: 42 });

    let m2 = Msg::text { s: String::from("hello") };
    let m2_copy = m2.clone();
    assert(m2_copy == m2);

    let m3 = Msg::pair { a: String::from("world"), b: 7 };
    let m3_copy = m3.clone();
    assert(m3_copy == m3);
}
"""
        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=run.stderr)

    def test_fr529_clone_enum_with_non_clone_payload_rejected(self) -> None:
        src = self._write(
            "bad_clone.agni",
            """\
module main;

import std::ops;

struct NoClone {
    pub x: i32;
}

enum Bad: ops::Clone {
    a { v: NoClone },
    b,
}

fn main() {
    let x = Bad::b;
    let _ = x.clone();
}
""",
        )
        res = self._run(["check", str(src)])
        self.assertNotEqual(res.returncode, 0)
        self.assertNotIn("E9000", res.stdout + res.stderr)

    def test_fr646_if_let_value_with_continue_and_break(self) -> None:
        code = """\
module main;

enum Form {
    slope { up: bool },
    flat,
    stop,
}

fn count(forms: Slice<Form>): i32 {
    var total: i32 = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            continue;
        };
        total += if (is_up) { 1 } else { 0 };
    }
    return total;
}

fn count_until_stop(forms: Slice<Form>): i32 {
    var total: i32 = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            break;
        };
        total += if (is_up) { 2 } else { 1 };
    }
    return total;
}

fn main() {
    let forms: Form[4] = [.slope { up: true }, .flat, .slope { up: false }, .stop];
    assert(count(forms[..]) == 1);
    let forms2: Form[3] = [.slope { up: true }, .slope { up: false }, .stop];
    assert(count_until_stop(forms2[..]) == 3);
}
"""
        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=run.stderr)

    def test_fr646_borrow_soundness_move_before_continue_or_break(self) -> None:
        cont_src = self._write(
            "move_before_continue.agni",
            """\
module main;

import std::string::String;

enum Form {
    slope { up: bool },
    flat,
}

fn consume(s: String): usize => s.len();

fn bad(forms: Slice<Form>): usize {
    var s = String::from("hi");
    var n: usize = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            n += consume(move s);
            continue;
        };
        if (is_up) {
            n += s.len();
        }
    }
    return n;
}

fn main() {}
""",
        )
        res = self._run(["check", str(cont_src)])
        self.assertNotEqual(res.returncode, 0, msg="move before continue must be rejected")
        self.assertIn("E0203", res.stdout + res.stderr)

        brk_src = self._write(
            "move_before_break.agni",
            """\
module main;

import std::string::String;

enum Form {
    slope { up: bool },
    flat,
}

fn consume(s: String): usize => s.len();

fn bad(forms: Slice<Form>): usize {
    var s = String::from("hi");
    var n: usize = 0;
    for (form in forms) {
        let is_up = if let .slope { up } = *form {
            up
        } else {
            n += consume(move s);
            break;
        };
        if (is_up) { n += 1; }
    }
    return n + s.len();
}

fn main() {}
""",
        )
        res2 = self._run(["check", str(brk_src)])
        self.assertNotEqual(res2.returncode, 0, msg="move before break must be rejected after loop")
        self.assertIn("E0203", res2.stdout + res2.stderr)

    def test_fr466_borrowed_empty_array_slice_hint(self) -> None:
        src = self._write(
            "empty_slice_arg.agni",
            """\
module main;

fn count(needs: Slice<u32>): usize {
    return needs.len();
}

fn main(): i32 {
    return if (count(&[]) == 0) { 0 } else { 1 };
}
""",
        )
        res = self._run(["check", str(src)])
        self.assertNotEqual(res.returncode, 0)
        combined = res.stdout + res.stderr
        self.assertIn("E0102", combined)
        self.assertIn("slice::empty()", combined)

    def test_fr733_bitnot_shift_literal_width_and_explicit_widen(self) -> None:
        code = """\
module main;

@codegen::noinline
fn without(bits: u64, bit: u32): u64 {
    return bits & ~(1 << bit);
}

@codegen::noinline
fn without_rev(bits: u64, bit: u32): u64 {
    return ~(1 << bit) & bits;
}

@codegen::noinline
fn clear_low3(bits: u64): u64 {
    return bits & ~3;
}

@codegen::noinline
fn pick_bit(bits: u64, bit: u32): u64 {
    return bits & (1 << bit);
}

@codegen::noinline
fn without_i64(bits: i64, bit: u32): i64 {
    return bits & ~(1 << bit);
}

@codegen::noinline
fn without_i64_rev(bits: i64, bit: u32): i64 {
    return ~(1 << bit) & bits;
}

@codegen::noinline
fn clear_low3_i64(bits: i64): i64 {
    return bits & ~3;
}

@codegen::noinline
fn pick_bit_i64(bits: i64, bit: u32): i64 {
    return bits & (1 << bit);
}

@codegen::noinline
fn pair128(hi: u64, lo: u64): u128 {
    return ((hi as u128) << 64) | (lo as u128);
}

@codegen::noinline
fn without_u128(bits: u128, bit: u32): u128 {
    return bits & ~(1 << bit);
}

@codegen::noinline
fn without_u128_rev(bits: u128, bit: u32): u128 {
    return ~(1 << bit) & bits;
}

@codegen::noinline
fn clear_low3_u128(bits: u128): u128 {
    return bits & ~3;
}

@codegen::noinline
fn pick_bit_u128(bits: u128, bit: u32): u128 {
    return bits & (1 << bit);
}

@codegen::noinline
fn nested_shl(bits: u64, bit: u32): u64 {
    return bits & ~((1 << bit) << 1);
}

@codegen::noinline
fn nested_add(bits: u64, bit: u32): u64 {
    return bits & ~(1 << (bit + 1));
}

@codegen::noinline
fn nested_shr(bits: u64, bit: u32): u64 {
    return bits & ~((1 << bit) >> 1);
}

@codegen::noinline
fn nested_or(bits: u64, bit: u32): u64 {
    return bits & ~((1 << bit) | 3);
}

@codegen::noinline
fn neg_shift(bit: u32): i64 {
    let neg64: i64 = -(1 << bit);
    return neg64;
}

@codegen::noinline
fn neg_wrap_shift(bit: u32): i64 {
    let neg64: i64 = -%(1 << bit);
    return neg64;
}

@codegen::noinline
fn add_neg_shift(x_i64: i64, bit: u32): i64 {
    return x_i64 + -(1 << bit);
}

@codegen::noinline
fn inv_neg_shift(bit: u32): i64 {
    let inv_neg: i64 = ~(-(1 << bit));
    return inv_neg;
}

@codegen::noinline
fn explicit_widen_preserve(wide: u64, narrow: u32): u64 {
    return wide & ~(narrow as u64);
}

@codegen::noinline
fn explicit_widen_clear_upper(wide: u64, narrow: u32): u64 {
    return wide & ((~narrow) as u64);
}

@codegen::noinline
fn signed_widen_implicit(wide_i64: i64, narrow_i32: i32): i64 {
    return wide_i64 & ~narrow_i32;
}

@codegen::noinline
fn pack_unit_compat(bits: u32, slot: u32, unit: u32): u32 {
    let shift = slot * 2;
    let mask = 3 << shift;
    return (bits & ~mask) | ((unit & 3) << shift);
}

fn signed_widen_explicit(wide_i64: i64, narrow_i32: i32): i64 {
    return wide_i64 & ~(narrow_i32 as i64);
}

fn main() {
    let all64: u64 = 0xFFFF_FFFF_FFFF_FFFF;
    assert(without(all64, 0) == 0xFFFF_FFFF_FFFF_FFFE);
    assert(without(all64, 1) == 0xFFFF_FFFF_FFFF_FFFD);
    assert(without(all64, 31) == 0xFFFF_FFFF_7FFF_FFFF);
    assert(without(all64, 32) == 0xFFFF_FFFE_FFFF_FFFF);
    assert(without(all64, 63) == 0x7FFF_FFFF_FFFF_FFFF);
    assert(without_rev(all64, 0) == 0xFFFF_FFFF_FFFF_FFFE);
    assert(without_rev(all64, 1) == 0xFFFF_FFFF_FFFF_FFFD);
    assert(without_rev(all64, 31) == 0xFFFF_FFFF_7FFF_FFFF);
    assert(without_rev(all64, 32) == 0xFFFF_FFFE_FFFF_FFFF);
    assert(without_rev(all64, 63) == 0x7FFF_FFFF_FFFF_FFFF);
    assert(clear_low3(all64) == 0xFFFF_FFFF_FFFF_FFFC);
    assert(pick_bit(all64, 0) == 0x0000_0000_0000_0001);
    assert(pick_bit(all64, 1) == 0x0000_0000_0000_0002);
    assert(pick_bit(all64, 31) == 0x0000_0000_8000_0000);
    assert(pick_bit(all64, 32) == 0x0000_0001_0000_0000);
    assert(pick_bit(all64, 63) == 0x8000_0000_0000_0000);

    let all_i64: i64 = -1;
    assert(without_i64(all_i64, 0) == -2);
    assert(without_i64(all_i64, 1) == -3);
    assert(without_i64(all_i64, 31) == -2147483649);
    assert(without_i64(all_i64, 40) == -1099511627777);
    assert(without_i64(all_i64, 62) == -4611686018427387905);
    assert(without_i64_rev(all_i64, 0) == -2);
    assert(without_i64_rev(all_i64, 40) == -1099511627777);
    assert(without_i64_rev(all_i64, 62) == -4611686018427387905);
    assert(clear_low3_i64(all_i64) == -4);
    assert(pick_bit_i64(all_i64, 31) == 2147483648);
    assert(pick_bit_i64(all_i64, 40) == 1099511627776);
    assert(pick_bit_i64(all_i64, 62) == 4611686018427387904);

    let all128: u128 = pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF);
    assert(without_u128(all128, 0) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFE));
    assert(without_u128(all128, 1) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFD));
    assert(without_u128(all128, 31) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_7FFF_FFFF));
    assert(without_u128(all128, 32) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFE_FFFF_FFFF));
    assert(without_u128(all128, 63) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0x7FFF_FFFF_FFFF_FFFF));
    assert(without_u128(all128, 64) == pair128(0xFFFF_FFFF_FFFF_FFFE, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128(all128, 65) == pair128(0xFFFF_FFFF_FFFF_FFFD, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128(all128, 127) == pair128(0x7FFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128_rev(all128, 64) == pair128(0xFFFF_FFFF_FFFF_FFFE, 0xFFFF_FFFF_FFFF_FFFF));
    assert(without_u128_rev(all128, 127) == pair128(0x7FFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF));
    assert(clear_low3_u128(all128) == pair128(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFC));
    assert(pick_bit_u128(all128, 64) == pair128(0x0000_0000_0000_0001, 0x0000_0000_0000_0000));
    assert(pick_bit_u128(all128, 127) == pair128(0x8000_0000_0000_0000, 0x0000_0000_0000_0000));

    assert(nested_shl(all64, 32) == 0xFFFF_FFFD_FFFF_FFFF);
    assert(nested_add(all64, 32) == 0xFFFF_FFFD_FFFF_FFFF);
    assert(nested_shr(all64, 32) == 0xFFFF_FFFF_7FFF_FFFF);
    assert(nested_or(all64, 32) == 0xFFFF_FFFE_FFFF_FFFC);
    assert(neg_shift(40) == -1099511627776);
    assert(neg_wrap_shift(40) == -1099511627776);
    assert(add_neg_shift(1099511627780, 40) == 4);
    assert(inv_neg_shift(40) == 1099511627775);

    assert(explicit_widen_preserve(all64, 0x0000_000F) == 0xFFFF_FFFF_FFFF_FFF0);
    assert(explicit_widen_clear_upper(all64, 0x0000_000F) == 0x0000_0000_FFFF_FFF0);

    assert(signed_widen_implicit(all_i64, 15) == -16);
    assert(signed_widen_implicit(all_i64, 15) == signed_widen_explicit(all_i64, 15));
    assert(signed_widen_implicit(all_i64, -16) == 15);
    assert(signed_widen_implicit(all_i64, -16) == signed_widen_explicit(all_i64, -16));
    assert(pack_unit_compat(0x0000_000F, 1, 2) == 0x0000_000B);
}
"""
        ok_src = self._write("fr733_ok.agni", code)
        ok_check = self._check_json(ok_src)
        self.assertEqual(ok_check["returncode"], 0, msg=f"check failed:\n{ok_check['stdout']}\n{ok_check['stderr']}")
        self.assertEqual(
            ok_check["data"].get("diagnostics", []),
            [],
            msg=f"unexpected diagnostics:\n{ok_check['stdout']}\n{ok_check['stderr']}",
        )
        self.assertEqual(
            ok_check["data"].get("warnings", []),
            [],
            msg=f"unexpected warnings:\n{ok_check['stdout']}\n{ok_check['stderr']}",
        )

        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=f"stdout={run.stdout}\nstderr={run.stderr}")

        rejected_cases = [
            (
                "wide_and_not_narrow_u32",
                "fn f(wide: u64, narrow_u32: u32): u64 { return wide & ~narrow_u32; }\n",
            ),
            (
                "not_narrow_u32_and_wide",
                "fn f(wide: u64, narrow_u32: u32): u64 { return ~narrow_u32 & wide; }\n",
            ),
            (
                "bits_and_not_narrow_u32_shl",
                "fn f(bits: u64, narrow_u32: u32, bit: u32): u64 { return bits & ~(narrow_u32 << bit); }\n",
            ),
            (
                "let_u64_not_narrow_u32",
                "fn f(narrow_u32: u32): u64 { let x: u64 = ~narrow_u32; return x; }\n",
            ),
            (
                "let_i64_not_narrow_u32",
                "fn f(narrow_u32: u32): i64 { let x: i64 = ~narrow_u32; return x; }\n",
            ),
            (
                "let_u128_not_narrow_u64",
                "fn f(narrow_u64: u64): u128 { let x: u128 = ~narrow_u64; return x; }\n",
            ),
            (
                "let_u64_not_0_as_u32",
                "fn f(): u64 { let x: u64 = ~(0 as u32); return x; }\n",
            ),
        ]
        for name, body in rejected_cases:
            with self.subTest(rejected=name):
                bad = self._write(f"fr733_bad_{name}.agni", f"module main;\n{body}fn main() {{}}\n")
                res = self._check_json(bad)
                self.assertNotEqual(res["returncode"], 0, msg=f"{name} must be rejected")
                combined = res["stdout"] + res["stderr"]
                self.assertIn("E0102", combined, msg=f"{name}: {combined}")
                self.assertIn("cannot implicitly widen bitwise complement", combined, msg=f"{name}: {combined}")

    def test_fr733_all_integer_widths_and_contexts(self) -> None:
        code = """module main;

@codegen::noinline
fn check_u8(n: u32): bool {
    let a: u8 = ~(1 << n);
    let b: u8 = ~((1 as u8) << n);
    return a == b;
}

@codegen::noinline
fn check_i8(n: u32): bool {
    let a: i8 = ~(1 << n);
    let b: i8 = ~((1 as i8) << n);
    return a == b;
}

@codegen::noinline
fn check_u16(n: u32): bool {
    let a: u16 = ~(1 << n);
    let b: u16 = ~((1 as u16) << n);
    return a == b;
}

@codegen::noinline
fn check_i16(n: u32): bool {
    let a: i16 = ~(1 << n);
    let b: i16 = ~((1 as i16) << n);
    return a == b;
}

@codegen::noinline
fn check_u32(n: u32): bool {
    let a: u32 = ~(1 << n);
    let b: u32 = ~((1 as u32) << n);
    return a == b;
}

@codegen::noinline
fn check_i32(n: u32): bool {
    let a: i32 = ~(1 << n);
    let b: i32 = ~((1 as i32) << n);
    return a == b;
}

@codegen::noinline
fn check_u64(n: u32): bool {
    let a: u64 = ~(1 << n);
    let b: u64 = ~((1 as u64) << n);
    return a == b;
}

@codegen::noinline
fn check_i64(n: u32): bool {
    let a: i64 = ~(1 << n);
    let b: i64 = ~((1 as i64) << n);
    return a == b;
}

@codegen::noinline
fn check_u128(n: u32): bool {
    let a: u128 = ~(1 << n);
    let b: u128 = ~((1 as u128) << n);
    return a == b;
}

@codegen::noinline
fn check_i128(n: u32): bool {
    let a: i128 = ~(1 << n);
    let b: i128 = ~((1 as i128) << n);
    return a == b;
}

@codegen::noinline
fn take_u64(v: u64): u64 {
    return v;
}

@codegen::noinline
fn take_i64(v: i64): i64 {
    return v;
}

@codegen::noinline
fn check_contexts(flag: bool, m: u32): bool {
    let if_u64: u64 = if (flag) { ~(1 << m) } else { 0 };
    let if_i64: i64 = if (flag) { ~(1 << m) } else { 0 };
    let call_u64: u64 = take_u64(~(1 << m));
    let call_i64: i64 = take_i64(~(1 << m));
    let sub1_u64: u64 = ~((1 << m) - 1);
    let sub1_ref: u64 = ~(((1 as u64) << m) - 1);
    let inv0_u64: u64 = ~(~0 << m);
    let inv0_ref: u64 = ~((~(0 as u64)) << m);
    let sub1_i64: i64 = ~((1 << m) - 1);
    let sub1_i64_ref: i64 = ~(((1 as i64) << m) - 1);
    let inv0_i64: i64 = ~(~0 << m);
    let inv0_i64_ref: i64 = ~((~(0 as i64)) << m);
    return if_u64 == ~((1 as u64) << m) &&
        if_i64 == ~((1 as i64) << m) &&
        call_u64 == ~((1 as u64) << m) &&
        call_i64 == ~((1 as i64) << m) &&
        sub1_u64 == sub1_ref &&
        inv0_u64 == inv0_ref &&
        sub1_i64 == sub1_i64_ref &&
        inv0_i64 == inv0_i64_ref;
}

fn main() {
    var n: u32 = 0;
    while (n < 8) {
        assert(check_u8(n));
        assert(check_i8(n));
        n += 1;
    }
    n = 0;
    while (n < 16) {
        assert(check_u16(n));
        assert(check_i16(n));
        n += 1;
    }
    n = 0;
    while (n < 32) {
        assert(check_u32(n));
        assert(check_i32(n));
        n += 1;
    }
    n = 0;
    while (n < 64) {
        assert(check_u64(n));
        assert(check_i64(n));
        n += 1;
    }
    n = 0;
    while (n < 128) {
        assert(check_u128(n));
        assert(check_i128(n));
        n += 1;
    }

    let neg1: i64 = ~(1 << (1 as u32));
    assert(neg1 == -3);
    let neg2: i64 = ~(1 << (2 as u32));
    assert(neg2 == -5);

    assert(check_contexts(true, 1));
    assert(check_contexts(true, 31));
    assert(check_contexts(true, 32));
    assert(check_contexts(true, 40));
    assert(check_contexts(true, 62));
}
"""
        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=f"stdout={run.stdout}\nstderr={run.stderr}")

        for name, body in (
            ("not_u8_to_u64", "fn f(b: u8): u64 { return ~b; }\n"),
            ("not_u16_to_u64", "fn f(b: u16): u64 { return ~b; }\n"),
            ("not_u32_to_u64", "fn f(b: u32): u64 { return ~b; }\n"),
            ("not_u8_to_u32", "fn f(b: u8): u32 { return ~b; }\n"),
        ):
            with self.subTest(rejected=name):
                bad = self._write(f"fr733_widen_{name}.agni", f"module main;\n{body}fn main() {{}}\n")
                res = self._check_json(bad)
                self.assertNotEqual(res["returncode"], 0, msg=f"{name} must be rejected")
                combined = res["stdout"] + res["stderr"]
                self.assertIn("E0102", combined, msg=f"{name}: {combined}")
                self.assertIn("cannot implicitly widen bitwise complement", combined, msg=f"{name}: {combined}")

    def test_seq17_shift_let_direct_equivalence_and_same_width_and(self) -> None:
        code = """\
module main;

import std::math;
import std::string::String;

@codegen::noinline
fn take_u64(v: u64): u64 {
    return v;
}

@codegen::noinline
fn take_i64(v: i64): i64 {
    return v;
}

@codegen::noinline
fn take_u8(v: u8): u8 {
    return v;
}

@codegen::noinline
fn take_usize(v: usize): usize {
    return v;
}

@codegen::noinline
fn work_compare(bit: u64) {
    let one = 1 << bit;
    assert((one > 0) == ((1 << bit) > 0));
    assert((one > 0) == true);
    assert((one > 5) == ((1 << bit) > 5));
    assert((one > 5) == true);
    assert((one == (1 as u64) << bit) && ((1 << bit) == (1 as u64) << bit));
}

@codegen::noinline
fn work_cast(bit: u8) {
    let inv = ~(1 << bit);
    assert((inv as i64) == 223);
    assert((~(1 << bit) as i64) == 223);
    assert((inv as u64) == 223);
    assert((~(1 << bit) as u64) == 223);
}

@codegen::noinline
fn work_method(bit: u64) {
    let one = 1 << bit;
    assert(one.count_ones() == 1 && (1 << bit).count_ones() == 1);
}

@codegen::noinline
fn work_convert(bit: u32) {
    let one = 1 << bit;
    assert(one.saturating_to_u8() == 32 && (1 << bit).saturating_to_u8() == 32);
}

@codegen::noinline
fn work_interp(bit: u64, bit_u8: u8) {
    let one = 1 << bit;
    let s_let = String::format($"let {one}");
    let s_direct = String::format($"direct {1 << bit}");
    assert(s_let.view() == "let 1099511627776");
    assert(s_direct.view() == "direct 1099511627776");

    let inv = ~(1 << bit_u8);
    let s_inv_let = String::format($"inv {inv}");
    let s_inv_direct = String::format($"inv {~(1 << bit_u8)}");
    assert(s_inv_let.view() == "inv 223");
    assert(s_inv_direct.view() == "inv 223");
    assert(s_inv_let.view() == s_inv_direct.view());
}

@codegen::noinline
fn work_call_args(bit_u64: u64, bit_u32: u32, bit_u8: u8) {
    let s_u64: u64 = 1 << bit_u64;
    let inv_u64: u64 = ~(1 << bit_u64);
    assert(take_u64(1 << bit_u64) == take_u64(s_u64));
    assert(take_u64(1 << bit_u64) == ((1 as u64) << bit_u64));
    assert(take_u64(~(1 << bit_u64)) == take_u64(inv_u64));
    assert(take_u64(~(1 << bit_u64)) == ~((1 as u64) << bit_u64));

    let s_i64: i64 = 1 << bit_u32;
    let inv_i64: i64 = ~(1 << bit_u32);
    assert(take_i64(1 << bit_u32) == take_i64(s_i64));
    assert(take_i64(1 << bit_u32) == 1099511627776);
    assert(take_i64(~(1 << bit_u32)) == take_i64(inv_i64));
    assert(take_i64(~(1 << bit_u32)) == -1099511627777);

    let s_u8: u8 = 1 << bit_u8;
    let inv_u8: u8 = ~(1 << bit_u8);
    assert(take_u8(1 << bit_u8) == take_u8(s_u8));
    assert(take_u8(1 << bit_u8) == 32);
    assert(take_u8(~(1 << bit_u8)) == take_u8(inv_u8));
    assert(take_u8(~(1 << bit_u8)) == 223);
}

@codegen::noinline
fn work_explicit_and_mixed(link: u32, mask: u32, wide: u64, b1: u8, b2: u8) {
    assert(take_usize((link & ~mask) as usize) == 8);
    assert(take_usize(link & ~(mask as usize)) == 8);
    assert(take_u64((b1 & ~b2) as u64) == 8);
    let mix: u64 = ~(mask | wide);
    assert(mix == ~((mask as u64) | wide));
}

@codegen::noinline
fn work_seq18_wider_peer(flags: u8, small: u8, bit_u32: u32, bit_u64: u64, bit_i32: i32) {
    let cleared = flags ^ ~(1 << bit_u32);
    assert(cleared == 4294967162);
    let high_bit = (1 as u8) | (1 << (9 as u32));
    assert(high_bit == 513);
    let high_bit_right = (1 << bit_u64) | (1 as u8);
    assert(high_bit_right == 1099511627777);
    let sum = small + (1 << (7 as u32));
    assert(sum == 328);
    let minus = flags | -(1 << bit_i32);
    assert(minus == -27);
    let lit = flags ^ ~4;
    assert(lit == 94);
    let twice_let = flags ^ ~(1 << (5 as u64));
    let twice_direct: u64 = flags ^ ~(1 << (5 as u64));
    assert(take_u64(twice_let) == twice_direct);
    assert(twice_direct == 18446744073709551482);
    let lo8: u8 = 0x08;
    assert((lo8 | ~(1 << (3 as u32))) == 0xFFFF_FFFF);
}

@codegen::noinline
fn work_seq19_signed_not_shift(flags_i32: i32, flags_i8: i8, bit_u32: u32, bit_u64: u64, bit_i32: i32) {
    let a: i64 = ~(flags_i32 | 1 << bit_u32);
    let b: i64 = ~(1 << bit_u32 | flags_i32);
    let c: i64 = ~(flags_i32 | (1 << bit_u32));
    let d: i64 = ~(flags_i32 ^ 1 << bit_u32);
    let e: i64 = ~(flags_i32 + (1 << bit_u32));
    let f: i64 = -(flags_i32 | 1 << bit_u32);
    assert(a == -2147483650);
    assert(b == -2147483650);
    assert(c == -2147483650);
    assert(d == -2147483650);
    assert(e == -2147483650);
    assert(f == -2147483649);

    let hi_a: i64 = ~(flags_i32 | 1 << (40 as u32));
    let hi_b: i64 = ~(1 << (40 as u32) | flags_i32);
    let hi_c: i64 = ~(flags_i32 | 1 << bit_u64);
    let hi_d: i64 = ~(1 << bit_u64 | flags_i32);
    assert(hi_a == -1099511627778);
    assert(hi_b == -1099511627778);
    assert(hi_c == -1099511627778);
    assert(hi_d == -1099511627778);

    let s8_a: i64 = ~(flags_i8 | 1 << (7 as u32));
    let s8_b: i64 = ~(1 << (7 as u32) | flags_i8);
    let s8_c: i64 = ~(flags_i8 | 1 << bit_i32);
    let s8_hi: i64 = ~(flags_i8 | 1 << bit_u64);
    assert(s8_a == -130);
    assert(s8_b == -130);
    assert(s8_c == -130);
    assert(s8_hi == -1099511627778);
}

fn main() {
    work_compare(31);
    work_compare(40);
    work_cast(5);
    work_method(5);
    work_method(40);
    work_convert(5);
    work_interp(40, 5);
    work_call_args(40, 40, 5);
    work_explicit_and_mixed(13, 5, 0x0000_0001_0000_0000, 13, 5);
    work_seq18_wider_peer(0xA5, 200, 5, 40, 5);
    work_seq19_signed_not_shift(1, 1, 31, 40, 7);
}
"""
        for release in (False, True):
            with self.subTest(release=release):
                run = self._build_and_run(code, release=release)
                self.assertEqual(run.returncode, 0, msg=f"stdout={run.stdout}\nstderr={run.stderr}")

        rejected_cases = [
            (
                "u32_or_not_mask",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(link: u32, mask: u32): usize { return take_usize(link | ~mask); }\n",
            ),
            (
                "u32_xor_not_mask",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(link: u32, mask: u32): usize { return take_usize(link ^ ~mask); }\n",
            ),
            (
                "both_sides_not",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(link: u32, mask: u32): usize { return take_usize(~link & ~mask); }\n",
            ),
            (
                "other_side_contains_not",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(link: u32, other: u32, mask: u32): usize { return take_usize((link | ~other) & ~mask); }\n",
            ),
            (
                "other_side_if_contains_not",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(flag: bool, link: u32, other: u32, mask: u32): usize {\n"
                "    return take_usize((if (flag) { ~link } else { other }) & ~mask);\n"
                "}\n",
            ),
            (
                "bare_not_mask",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(mask: u32): usize { return take_usize(~mask); }\n",
            ),
            (
                "mismatched_u32_u16",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(link_u32: u32, mask_u16: u16): usize { return take_usize(link_u32 & ~mask_u16); }\n",
            ),
            (
                "mixed_u64_u32",
                "fn f(wide_u64: u64, mask_u32: u32): u64 { return wide_u64 & ~mask_u32; }\n",
            ),
            (
                "same_width_u32_and_not_into_usize",
                "fn take_usize(v: usize): usize { return v; }\n"
                "fn f(link: u32, mask: u32): usize { return take_usize(link & ~mask); }\n",
            ),
            (
                "narrower_u8_and_not_u16_into_u64",
                "fn f(p8: u8, p16: u16): u64 { return p8 & ~p16; }\n",
            ),
            (
                "shift_widened_u8_by_u32_count",
                "fn f(flags: u8, bit: u32): u32 { return ~(flags << bit); }\n",
            ),
            (
                "shift_widened_u8_let_no_place",
                "fn f(flags: u8, bit: u32): u32 { let x = ~(flags << bit); return x; }\n",
            ),
            (
                "u32_or_shift_in_u64_lhs",
                "fn f(flags: u32, bit: u32): u64 { return ~(flags | 1 << bit); }\n",
            ),
            (
                "u32_or_shift_in_u64_rhs",
                "fn f(flags: u32, bit: u32): u64 { return ~(1 << bit | flags); }\n",
            ),
            (
                "u8_or_neg1_in_i64",
                "fn f(b: u8): i64 { return ~(b | -1); }\n",
            ),
            (
                "null_coalesce_u8_in_u64",
                "fn f(b: u8): u64 { return ~(null ?? b); }\n",
            ),
        ]
        for name, body in rejected_cases:
            with self.subTest(rejected=name):
                bad = self._write(f"seq17_bad_{name}.agni", f"module main;\n{body}fn main() {{}}\n")
                res = self._check_json(bad)
                self.assertNotEqual(res["returncode"], 0, msg=f"{name} must be rejected")
                combined = res["stdout"] + res["stderr"]
                self.assertIn("E0102", combined, msg=f"{name}: {combined}")
                self.assertIn("cannot implicitly widen bitwise complement", combined, msg=f"{name}: {combined}")


if __name__ == "__main__":
    unittest.main()

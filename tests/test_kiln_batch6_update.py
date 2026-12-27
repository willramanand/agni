"""Regression tests for Kiln Batch 6 Change Set C.2 (Topic 03: 03A-03D, FR-274)."""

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


class KilnBatch6UpdateTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-update-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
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
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(["check", str(src), "--format", "json", *extra])
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_and_run(
        self,
        src: Path,
        *,
        release: bool = False,
        expect_exit: int = 0,
        suffix: str = "",
    ) -> subprocess.CompletedProcess[str]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
        if release:
            args.append("--release")
        build = self._run(args)
        self.assertEqual(
            build.returncode,
            0,
            msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
        )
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
        self.assertEqual(
            run.returncode,
            expect_exit,
            msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
        )
        return run

    # --- 03A: Basics, defaults, source reuse, generics, shorthand, full-override base eval, alias, const, closure ---

    def test_03a_copy_update_basics_generics_shorthand_const(self) -> None:
        src = self._write(
            "t03a_basics.agni",
            """module main;
import std::cell::Cell;

thread_local static BASE_CALLS: Cell<u32> = Cell::new(0);

struct Settings {
    tickets: u32 = 1;
    timeout: u32 = 100;
}

type MySettings = Settings;

struct Pair<T> {
    first: T;
    second: T;
}

const BASE: Settings = Settings { tickets: 5, timeout: 400 };
const UPDATED: Settings = Settings { tickets: 9, ..BASE };
const ALIASED_CONST: MySettings = MySettings { timeout: 700, ..UPDATED };

fn get_base(): Settings {
    BASE_CALLS.set(BASE_CALLS.get() + 1);
    return Settings { tickets: 11, timeout: 222 };
}

fn apply<F: Fn(): Settings>(f: F): Settings {
    return f();
}

fn main(): i32 {
    // Base wins over declared field defaults; source remains untouched and reusable.
    let base = Settings { timeout: 250, .. };
    if (base.tickets != 1 || base.timeout != 250) { return 1; }

    let two = Settings { tickets: 2, ..base };
    if (two.tickets != 2 || two.timeout != 250) { return 2; }
    if (base.tickets != 1 || base.timeout != 250) { return 3; }

    let three = Settings { timeout: 350, ..base };
    if (three.tickets != 1 || three.timeout != 350) { return 4; }
    if (base.tickets != 1 || base.timeout != 250) { return 5; }

    // Generic struct instantiation.
    let p = Pair<u32> { first: 3, second: 7 };
    let p2 = Pair<u32> { first: 9, ..p };
    if (p2.first != 9 || p2.second != 7) { return 6; }
    if (p.first != 3 || p.second != 7) { return 7; }

    // Field shorthand.
    let tickets: u32 = 4;
    let short = Settings { tickets, ..base };
    if (short.tickets != 4 || short.timeout != 250) { return 8; }

    // All fields overridden still evaluates ..get_base() exactly once.
    BASE_CALLS.set(0);
    let full = Settings { tickets: 31, timeout: 32, ..get_base() };
    if (full.tickets != 31 || full.timeout != 32) { return 9; }
    if (BASE_CALLS.get() != 1) { return 10; }

    // Transparent type alias.
    let a: MySettings = MySettings { tickets: 8, ..base };
    if (a.tickets != 8 || a.timeout != 250) { return 11; }
    let b = Settings { timeout: 99, ..a };
    if (b.tickets != 8 || b.timeout != 99) { return 12; }

    // Constant evaluation.
    if (BASE.tickets != 5 || BASE.timeout != 400) { return 13; }
    if (UPDATED.tickets != 9 || UPDATED.timeout != 400) { return 14; }
    if (ALIASED_CONST.tickets != 9 || ALIASED_CONST.timeout != 700) { return 15; }

    // Closure capturing base inside copy-update literal.
    let captured = apply(fn(): Settings {
        return Settings { tickets: 3, ..base };
    });
    if (captured.tickets != 3 || captured.timeout != 250) { return 16; }
    if (base.tickets != 1 || base.timeout != 250) { return 17; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 03B: Evaluation order, destination self-aliasing, early try exit ---

    def test_03b_eval_order_self_aliasing_and_try_exit(self) -> None:
        src = self._write(
            "t03b_order_alias_try.agni",
            """module main;
import std::cell::Cell;

thread_local static LOG: Cell<u32> = Cell::new(0);

struct Settings {
    tickets: u32 = 1;
    timeout: u32 = 100;
}

struct Ordered {
    a: u32;
    b: u32;
    c: u32;
}

enum Err {
    boom,
}

fn step(tag: u32, val: u32): u32 {
    LOG.set(LOG.get() * 10 + tag);
    return val;
}

fn get_base(tag: u32): Ordered {
    LOG.set(LOG.get() * 10 + tag);
    return Ordered { a: 10, b: 20, c: 30 };
}

fn fail_first(): u32 fails Err {
    LOG.set(LOG.get() * 10 + 1);
    return err(.boom);
}

fn ok_first(): u32 fails Err {
    LOG.set(LOG.get() * 10 + 1);
    return ok(9);
}

fn record_base(): Settings {
    LOG.set(LOG.get() * 10 + 2);
    return Settings { tickets: 7, timeout: 77 };
}

fn try_override_fail(): Settings fails Err {
    let s = Settings { tickets: try fail_first(), ..record_base() };
    return ok(s);
}

fn try_override_ok(): Settings fails Err {
    let s = Settings { tickets: try ok_first(), ..record_base() };
    return ok(s);
}

fn main(): i32 {
    // Strict evaluation order: overrides left-to-right, then base, before assignment.
    LOG.set(0);
    var dst = Ordered { a: 1, b: 2, c: 3 };
    dst = Ordered { a: step(1, dst.c), b: step(2, dst.a), ..get_base(3) };
    if (LOG.get() != 123) { return 1; }
    if (dst.a != 3 || dst.b != 1 || dst.c != 30) { return 2; }

    // Destination self-aliasing swaps cleanly without clobbering source fields.
    var s = Settings { tickets: 11, timeout: 22 };
    s = Settings { tickets: s.timeout, timeout: s.tickets, ..s };
    if (s.tickets != 22 || s.timeout != 11) { return 3; }

    // Self-aliasing where an unmentioned field is copied from ..t.
    var t = Ordered { a: 4, b: 5, c: 6 };
    t = Ordered { a: t.b, b: t.c, ..t };
    if (t.a != 5 || t.b != 6 || t.c != 6) { return 4; }

    // Early try exit in override must NOT evaluate ..record_base().
    LOG.set(0);
    match try_override_fail() {
        ok(_) => { return 5; }
        err(_) => {}
    }
    if (LOG.get() != 1) { return 6; }

    // Control: when override succeeds, ..record_base() runs once after override.
    LOG.set(0);
    match try_override_ok() {
        ok(res) => {
            if (res.tickets != 9 || res.timeout != 77) { return 7; }
        }
        err(_) => { return 8; }
    }
    if (LOG.get() != 12) { return 9; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 03C: Rejections and Batch 5 enum payload pattern control ---

    def test_03c_rejections_and_controls(self) -> None:
        # Private field across modules cannot be copied via update literal.
        self._write(
            "cross_mod/secret.agni",
            """module secret;

pub struct Secret: Copy {
    pub a: u32;
    hidden: u32;
}

pub fn make_secret(): Secret {
    return Secret { a: 1, hidden: 2 };
}
""",
        )
        cross_main = self._write(
            "cross_mod/main.agni",
            """module main;
import secret;
import secret::Secret;

fn main(): i32 {
    let s = secret::make_secret();
    let t = Secret { a: 9, ..s };
    return t.a as i32;
}
""",
        )
        res_cross, _ = self._check_json(cross_main)
        self.assertNotEqual(res_cross.returncode, 0, msg="cross-module private field copy-update must be rejected")

        reject_cases = [
            (
                "unnamed_update_literal",
                """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s: Settings = { tickets: 2, ..base };
    return s.tickets as i32;
}
""",
            ),
            (
                "missing_required_field_bare_dots",
                """module main;
struct Req { required_a: u32; opt_b: u32 = 10; }
fn main(): i32 {
    let r = Req { opt_b: 20, .. };
    return r.opt_b as i32;
}
""",
            ),
            (
                "mismatched_generic_instantiation",
                """module main;
struct Pair<T> { first: T; second: T; }
fn main(): i32 {
    let pair_u32 = Pair<u32> { first: 1, second: 2 };
    let bad = Pair<i32> { first: 1, ..pair_u32 };
    return bad.first;
}
""",
            ),
            (
                "non_copy_string_field",
                """module main;
import std::string::String;
struct Owned { name: String; tag: u32; }
fn main(): i32 {
    let o = Owned { name: String::from("a"), tag: 1 };
    let p = Owned { tag: 2, ..o };
    return p.tag as i32;
}
""",
            ),
            (
                "struct_with_drop",
                """module main;
struct Tracked { a: u32; b: u32; }
drop fn Tracked(self: &mut Tracked) {
    discard self.a;
}
fn main(): i32 {
    let t = Tracked { a: 1, b: 2 };
    let u = Tracked { a: 3, ..t };
    return u.a as i32;
}
""",
            ),
            (
                "ref_struct_borrowed_field",
                """module main;
ref struct Borrowed { data: Slice<u8>; tag: u32; }
fn bad(b: Borrowed): u32 {
    let c = Borrowed { tag: 2, ..b };
    return c.tag;
}
fn main(): i32 {
    return 0;
}
""",
            ),
            (
                "c_struct",
                """module main;
c struct CRec { a: u32; b: u32; }
fn main(): i32 {
    let r = CRec { a: 1, b: 2 };
    let s = CRec { a: 3, ..r };
    return s.a as i32;
}
""",
            ),
            (
                "c_union",
                """module main;
c union CUni { a: u32; b: f32; }
fn main(): i32 {
    let u = CUni { a: 1 };
    let v = CUni { a: 2, ..u };
    return v.a as i32;
}
""",
            ),
            (
                "packed_struct",
                """module main;
@layout::packed
struct Packed { a: u8; b: u32; }
fn main(): i32 {
    let p = Packed { a: 1, b: 2 };
    let q = Packed { a: 3, ..p };
    return q.a as i32;
}
""",
            ),
            (
                "bitfield_struct",
                """module main;
c struct BitRec {
    @layout::bits(4) a: u8;
    @layout::bits(4) b: u8;
}
fn main(): i32 {
    let r = BitRec { a: 1, b: 2 };
    let s = BitRec { a: 3, ..r };
    return s.a as i32;
}
""",
            ),
            (
                "base_only_no_explicit_field",
                """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { ..base };
    return s.tickets as i32;
}
""",
            ),
            (
                "field_after_tail",
                """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { tickets: 1, ..base, timeout: 2 };
    return s.tickets as i32;
}
""",
            ),
            (
                "two_tails",
                """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let b1 = Settings { tickets: 1, timeout: 10 };
    let b2 = Settings { tickets: 2, timeout: 20 };
    let s = Settings { tickets: 1, ..b1, ..b2 };
    return s.tickets as i32;
}
""",
            ),
            (
                "explicit_move_base",
                """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { tickets: 1, ..move base };
    return s.tickets as i32;
}
""",
            ),
            (
                "duplicate_explicit_field",
                """module main;
struct Settings { tickets: u32 = 1; timeout: u32 = 100; }
fn main(): i32 {
    let base = Settings { timeout: 200, .. };
    let s = Settings { tickets: 1, tickets: 2, ..base };
    return s.tickets as i32;
}
""",
            ),
        ]
        for name, code in reject_cases:
            with self.subTest(case=name):
                src = self._write(f"t03c_reject_{name}.agni", code)
                res, _ = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")

        # Batch 5 control: enum payload pattern `.key { code, .. }` still compiles and runs.
        ctrl = self._write(
            "t03c_enum_pattern_control.agni",
            """module main;

enum Event {
    none,
    key { code: u32, mods: u32 },
}

fn extract_code(ev: Event): u32 {
    return match ev {
        .none => 0,
        .key { code, .. } => code,
    };
}

fn main(): i32 {
    let ev: Event = .key { code: 42, mods: 3 };
    if (extract_code(ev) != 42) { return 1; }
    if (extract_code(.none) != 0) { return 2; }
    return 0;
}
""",
        )
        self._build_and_run(ctrl)

    # --- 03D: Tiny, large, and fixed-array structs in Debug & Release + formatter round-trip ---

    def test_03d_sizes_arrays_release_and_formatter(self) -> None:
        sizes_src = self._write(
            "t03d_sizes_arrays.agni",
            """module main;

struct Tiny1 {
    v: u32;
}

struct Tiny2 {
    a: u32;
    b: u32;
}

struct Big16 {
    f0: u32;
    f1: u32;
    f2: u32;
    f3: u32;
    f4: u32;
    f5: u32;
    f6: u32;
    f7: u32;
    f8: u32;
    f9: u32;
    f10: u32;
    f11: u32;
    f12: u32;
    f13: u32;
    f14: u32;
    f15: u32;
}

struct WithArr {
    tag: u32;
    data: u32[8];
    tail: u32;
}

fn main(): i32 {
    // Tiny (1-2 fields)
    let t1 = Tiny1 { v: 10 };
    let t1u = Tiny1 { v: 20, ..t1 };
    if (t1u.v != 20 || t1.v != 10) { return 1; }

    let t2 = Tiny2 { a: 3, b: 4 };
    let t2u = Tiny2 { a: 30, ..t2 };
    if (t2u.a != 30 || t2u.b != 4 || t2.a != 3) { return 2; }

    // Large (16 fields)
    let big = Big16 {
        f0: 0, f1: 1, f2: 2, f3: 3,
        f4: 4, f5: 5, f6: 6, f7: 7,
        f8: 8, f9: 9, f10: 10, f11: 11,
        f12: 12, f13: 13, f14: 14, f15: 15,
    };
    let big_u = Big16 { f0: 100, f7: 700, f15: 1500, ..big };
    if (big_u.f0 != 100 || big_u.f1 != 1 || big_u.f2 != 2 || big_u.f3 != 3) { return 3; }
    if (big_u.f4 != 4 || big_u.f5 != 5 || big_u.f6 != 6 || big_u.f7 != 700) { return 4; }
    if (big_u.f8 != 8 || big_u.f9 != 9 || big_u.f10 != 10 || big_u.f11 != 11) { return 5; }
    if (big_u.f12 != 12 || big_u.f13 != 13 || big_u.f14 != 14 || big_u.f15 != 1500) { return 6; }
    if (big.f0 != 0 || big.f7 != 7 || big.f15 != 15) { return 7; }

    // Fixed-array-containing struct (u32[8])
    let wa = WithArr { tag: 1, data: [10, 20, 30, 40, 50, 60, 70, 80], tail: 99 };
    let wa_tag = WithArr { tag: 55, ..wa };
    if (wa_tag.tag != 55 || wa_tag.tail != 99) { return 8; }
    for (i in 0..8) {
        if (wa_tag.data[i] != ((i as u32) + 1) * 10) { return 9; }
    }
    let wa_arr = WithArr { data: [1, 2, 3, 4, 5, 6, 7, 8], ..wa };
    if (wa_arr.tag != 1 || wa_arr.tail != 99) { return 10; }
    for (i in 0..8) {
        if (wa_arr.data[i] != (i as u32) + 1) { return 11; }
    }
    if (wa.data[0] != 10 || wa.data[7] != 80) { return 12; }

    return 0;
}
""",
        )
        self._build_and_run(sizes_src, release=False)
        self._build_and_run(sizes_src, release=True)

        # Formatter round-trip on explicit and shorthand copy-update literals.
        fmt_src = self._write(
            "t03d_fmt_update.agni",
            """module main;

struct Settings {
    tickets: u32 = 1;
    timeout: u32 = 100;
}

fn main(): i32 {
    let base = Settings{timeout:250,..};
    let explicit = Settings{tickets:2,..base};
    if (explicit.tickets != 2 || explicit.timeout != 250) { return 1; }
    let tickets: u32 = 6;
    let shorthand = Settings{tickets,..base};
    if (shorthand.tickets != 6 || shorthand.timeout != 250) { return 2; }
    return 0;
}
""",
        )
        # Compile & run before formatting
        self._build_and_run(fmt_src, suffix="_pre_fmt")

        # Format pass 1
        fmt1 = self._run(["fmt", str(fmt_src)])
        self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
        after_p1 = fmt_src.read_text(encoding="utf-8")

        # Format pass 2 (must be idempotent)
        fmt2 = self._run(["fmt", str(fmt_src)])
        self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
        after_p2 = fmt_src.read_text(encoding="utf-8")
        self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

        # fmt --check must return 0
        fmt_check = self._run(["fmt", "--check", str(fmt_src)])
        self.assertEqual(
            fmt_check.returncode,
            0,
            msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
        )

        # Formatted output compiles & runs identically
        self._build_and_run(fmt_src, suffix="_post_fmt")


if __name__ == "__main__":
    unittest.main()

"""Regression tests for Kiln Batch 6 Change Set C.3 (Topic 08: 08A-08D, FR-355)."""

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


class KilnBatch6TextMatchTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-text-match-")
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

    @staticmethod
    def _diag_lines(diag: dict) -> set[int]:
        lines: set[int] = set()
        primary = diag.get("primary_span") or {}
        if isinstance(primary.get("start_line"), int):
            lines.add(primary["start_line"])
        for rel in diag.get("related") or []:
            span = rel.get("span") or {}
            if isinstance(span.get("start_line"), int):
                lines.add(span["start_line"])
        return lines

    # --- 08A: Literals, Unicode, escapes, raw, embedded NUL, case sensitivity, zero std ---

    def test_08a_text_match_literals_unicode_escapes_nul_zero_std(self) -> None:
        code = r'''module main;
import std::string::StringView;

fn classify_value(kind: StringView): i32 {
    return match kind {
        "" => 1,
        "café" => 2,
        "日本語" => 3,
        "\n" => 4,
        "a\tb" => 5,
        """raw\npath""" => 6,
        "raw\npath" => 7,
        "a\0b" => 8,
        "a\0c" => 9,
        "a" => 10,
        "SCALAR" => 11,
        "scalar" => 12,
        _ => 99,
    };
}

fn classify_stmt(kind: StringView): i32 {
    var out: i32 = -1;
    match kind {
        "" => { out = 101; }
        "café" => { out = 102; }
        "日本語" => { out = 103; }
        "\n" => { out = 104; }
        "a\tb" => { out = 105; }
        """raw\npath""" => { out = 106; }
        "raw\npath" => { out = 107; }
        "a\0b" => { out = 108; }
        "a\0c" => { out = 109; }
        "a" => { out = 110; }
        "SCALAR" => { out = 111; }
        "scalar" => { out = 112; }
        _ => { out = 199; }
    }
    return out;
}

fn main(): i32 {
    // Value match across empty, Unicode UTF-8, escapes, raw literal, embedded NUL, case, wildcard
    if (classify_value("") != 1) { return 1; }
    if (classify_value("café") != 2) { return 2; }
    if (classify_value("日本語") != 3) { return 3; }
    if (classify_value("\n") != 4) { return 4; }
    if (classify_value("a\tb") != 5) { return 5; }
    if (classify_value("""raw\npath""") != 6) { return 6; }
    if (classify_value("raw\npath") != 7) { return 7; }
    if (classify_value("a\0b") != 8) { return 8; }
    if (classify_value("a\0c") != 9) { return 9; }
    if (classify_value("a") != 10) { return 10; }
    if (classify_value("SCALAR") != 11) { return 11; }
    if (classify_value("scalar") != 12) { return 12; }
    if (classify_value("Scalar") != 99) { return 13; }
    if (classify_value("unmatched") != 99) { return 14; }
    if (classify_value("\0") != 99) { return 15; }
    if (classify_value("a\0") != 99) { return 16; }

    // Statement match parity
    if (classify_stmt("") != 101) { return 21; }
    if (classify_stmt("café") != 102) { return 22; }
    if (classify_stmt("日本語") != 103) { return 23; }
    if (classify_stmt("\n") != 104) { return 24; }
    if (classify_stmt("a\tb") != 105) { return 25; }
    if (classify_stmt("""raw\npath""") != 106) { return 26; }
    if (classify_stmt("raw\npath") != 107) { return 27; }
    if (classify_stmt("a\0b") != 108) { return 28; }
    if (classify_stmt("a\0c") != 109) { return 29; }
    if (classify_stmt("a") != 110) { return 30; }
    if (classify_stmt("SCALAR") != 111) { return 31; }
    if (classify_stmt("scalar") != 112) { return 32; }
    if (classify_stmt("missing") != 199) { return 33; }

    return 0;
}
'''
        self.assertNotIn("std::ops", code)
        self.assertNotIn("std::string::String;", code)
        src = self._write("t08a_text_match_zero_std.agni", code)
        self._build_and_run(src)

    # --- 08B: Subject once, winning arm only, moves, leaving arms, borrowed StringView ---

    def test_08b_subject_once_winning_arm_only_moves_and_leaving(self) -> None:
        src = self._write(
            "t08b_semantics.agni",
            r'''module main;
import std::cell::Cell;
import std::string::String;
import std::string::StringView;

thread_local static SUBJ_CALLS: Cell<u32> = Cell::new(0);
thread_local static ARM_0: Cell<u32> = Cell::new(0);
thread_local static ARM_1: Cell<u32> = Cell::new(0);
thread_local static ARM_2: Cell<u32> = Cell::new(0);
thread_local static ARM_DEF: Cell<u32> = Cell::new(0);
thread_local static DEFER_HITS: Cell<u32> = Cell::new(0);

fn reset() {
    SUBJ_CALLS.set(0);
    ARM_0.set(0);
    ARM_1.set(0);
    ARM_2.set(0);
    ARM_DEF.set(0);
    DEFER_HITS.set(0);
}

fn next_subject(s: StringView): StringView {
    SUBJ_CALLS.set(SUBJ_CALLS.get() + 1);
    return s;
}

fn hit_0(v: u32): u32 {
    ARM_0.set(ARM_0.get() + 1);
    return v;
}

fn hit_1(v: u32): u32 {
    ARM_1.set(ARM_1.get() + 1);
    return v;
}

fn hit_2(v: u32): u32 {
    ARM_2.set(ARM_2.get() + 1);
    return v;
}

fn hit_def(v: u32): u32 {
    ARM_DEF.set(ARM_DEF.get() + 1);
    return v;
}

fn eval_value(s: StringView): u32 {
    return match next_subject(s) {
        "zero" => hit_0(10),
        "one" => hit_1(20),
        "two" => hit_2(30),
        _ => hit_def(90),
    };
}

fn eval_stmt(s: StringView): u32 {
    var out: u32 = 0;
    match next_subject(s) {
        "zero" => { out = hit_0(11); }
        "one" => { out = hit_1(21); }
        "two" => { out = hit_2(31); }
        _ => { out = hit_def(91); }
    }
    return out;
}

fn consume_string(s: String): u32 {
    return s.len() as u32;
}

fn move_in_one_arm(kind: StringView): u32 {
    let owned = String::from("payload");
    return match kind {
        "take" => consume_string(move owned),
        _ => 3,
    };
}

fn leave_from_value_match(kind: StringView): u32 {
    defer DEFER_HITS.set(DEFER_HITS.get() + 1);
    let x: u32 = match kind {
        "early" => { return 77; }
        "keep" => 12,
        _ => 1,
    };
    return x + 1;
}

fn loop_leave_value_match(): u32 {
    var sum: u32 = 0;
    for (i in 0..5) {
        let key: StringView = match i {
            0 => "add",
            1 => "skip",
            2 => "add2",
            3 => "stop",
            _ => "add",
        };
        let delta: u32 = match key {
            "add" => 10,
            "add2" => 20,
            "skip" => 0,
            "stop" => { return sum; }
            _ => 0,
        };
        sum += delta;
    }
    return sum;
}

fn loop_leave_stmt_match(): u32 {
    var sum: u32 = 0;
    var i: u32 = 0;
    while (i < 5) {
        let cur = i;
        i += 1;
        let key: StringView = match cur {
            0 => "one",
            1 => "skip",
            2 => "two",
            3 => "stop",
            _ => "one",
        };
        match key {
            "one" => { sum += 100; }
            "two" => { sum += 200; }
            "skip" => { continue; }
            "stop" => { break; }
            _ => {}
        }
    }
    return sum;
}

fn pick_borrowed(owner: &String, tag: StringView): StringView from owner {
    return match tag {
        "self" => owner.view(),
        "fixed" => "ok",
        _ => owner.view(),
    };
}

fn main(): i32 {
    // Subject evaluated once & only winning arm executes (value match)
    reset();
    if (eval_value("zero") != 10) { return 1; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 1 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 0) {
        return 2;
    }

    reset();
    if (eval_value("one") != 20) { return 3; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 1 || ARM_2.get() != 0 || ARM_DEF.get() != 0) {
        return 4;
    }

    reset();
    if (eval_value("two") != 30) { return 5; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 1 || ARM_DEF.get() != 0) {
        return 6;
    }

    reset();
    if (eval_value("miss") != 90) { return 7; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 1) {
        return 8;
    }

    // Subject evaluated once & only winning arm executes (statement match)
    reset();
    if (eval_stmt("zero") != 11) { return 9; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 1 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 0) {
        return 10;
    }

    reset();
    if (eval_stmt("two") != 31) { return 11; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 1 || ARM_DEF.get() != 0) {
        return 12;
    }

    reset();
    if (eval_stmt("miss") != 91) { return 13; }
    if (SUBJ_CALLS.get() != 1 || ARM_0.get() != 0 || ARM_1.get() != 0 || ARM_2.get() != 0 || ARM_DEF.get() != 1) {
        return 14;
    }

    // Moving non-Copy String in one arm (valid when not used after)
    if (move_in_one_arm("take") != 7) { return 15; }
    if (move_in_one_arm("other") != 3) { return 16; }

    // Leaving arms: return (runs defer), continue, break in value & statement matches
    reset();
    if (leave_from_value_match("early") != 77) { return 17; }
    if (DEFER_HITS.get() != 1) { return 18; }
    if (leave_from_value_match("keep") != 13) { return 19; }
    if (DEFER_HITS.get() != 2) { return 20; }

    if (loop_leave_value_match() != 30) { return 21; }
    if (loop_leave_stmt_match() != 300) { return 22; }

    // Valid borrowed StringView returned from arm preserves owner loan
    let owner = String::from("hello");
    let v1 = pick_borrowed(&owner, "self");
    if (v1.byte_len() != 5) { return 23; }
    let v2 = pick_borrowed(&owner, "fixed");
    if (v2.byte_len() != 2) { return 24; }

    return 0;
}
''',
        )
        self._build_and_run(src)

        # Conditional move in one arm followed by use after match must be rejected
        use_after_move = self._write(
            "t08b_use_after_move.agni",
            r'''module main;
import std::string::String;
import std::string::StringView;

fn consume_string(s: String): u32 {
    return s.len() as u32;
}

fn bad(kind: StringView): u32 {
    let owned = String::from("payload");
    let code = match kind {
        "take" => consume_string(move owned),
        _ => 0,
    };
    return code + (owned.len() as u32);
}

fn main(): i32 {
    return bad("other") as i32;
}
''',
        )
        res_m, data_m = self._check_json(use_after_move)
        self.assertNotEqual(res_m.returncode, 0, msg="use after move in text match arm must be rejected")
        self.assertTrue(data_m.get("diagnostics"), msg=f"expected diagnostics, got: {data_m}")

        # Mutating owner before last use of borrowed StringView from text match arm must be rejected
        owner_mut = self._write(
            "t08b_borrow_mut_after_match.agni",
            r'''module main;
import std::string::String;
import std::string::StringView;

fn bad(tag: StringView): i32 {
    var owner = String::from("alpha");
    let v = match tag {
        "self" => owner.view(),
        _ => "fallback",
    };
    owner.push_str("!");
    return v.byte_len() as i32;
}

fn main(): i32 {
    return bad("self");
}
''',
        )
        res_b, data_b = self._check_json(owner_mut)
        self.assertNotEqual(res_b.returncode, 0, msg="mutating owner while borrowed StringView live must be rejected")
        self.assertTrue(data_b.get("diagnostics"), msg=f"expected diagnostics, got: {data_b}")

    # --- 08C: Rejections (duplicates E0311 w/ both spans, missing _ E0310, unsupported forms, borrow escape) ---

    def test_08c_rejections_duplicates_missing_wildcard_borrow(self) -> None:
        # 1. Duplicate literals -> E0311 citing BOTH arm spans
        dup_cases = [
            (
                "exact_dup",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "SCALAR" => 1,
        "SCALAR" => 2,
        _ => 0,
    };
}
fn main(): i32 { return f("SCALAR"); }
''',
            ),
            (
                "raw_vs_plain",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        """a""" => 1,
        "a" => 2,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "unicode_escape_vs_plain",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "\u{41}" => 1,
        "A" => 2,
        _ => 0,
    };
}
fn main(): i32 { return f("A"); }
''',
            ),
        ]
        for name, code in dup_cases:
            with self.subTest(dup_case=name):
                arm_lines = [idx for idx, line in enumerate(code.splitlines(), 1) if "=> 1," in line or "=> 2," in line]
                self.assertEqual(len(arm_lines), 2)
                src = self._write(f"t08c_dup_{name}.agni", code)
                res, data = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")
                e0311 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0311"]
                self.assertTrue(e0311, msg=f"{name}: expected E0311, got: {data}")
                cited = self._diag_lines(e0311[0])
                self.assertIn(arm_lines[0], cited, msg=f"{name}: missing first span line {arm_lines[0]} in {e0311[0]}")
                self.assertIn(arm_lines[1], cited, msg=f"{name}: missing second span line {arm_lines[1]} in {e0311[0]}")

        # 2. Missing final wildcard -> E0310
        missing_wc = self._write(
            "t08c_missing_wildcard.agni",
            r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "alpha" => 1,
        "beta" => 2,
    };
}
fn main(): i32 { return f("alpha"); }
''',
        )
        res_mw, data_mw = self._check_json(missing_wc)
        self.assertNotEqual(res_mw.returncode, 0, msg="missing wildcard must be rejected")
        codes_mw = {d.get("code") for d in data_mw.get("diagnostics", [])}
        self.assertIn("E0310", codes_mw, msg=f"expected E0310, got: {data_mw}")

        # 3. Duplicate wildcard and arm after wildcard -> E0311
        wc_cases = [
            (
                "dup_wildcard",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" => 1,
        _ => 2,
        _ => 3,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "arm_after_wildcard",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" => 1,
        _ => 2,
        "b" => 3,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
        ]
        for name, code in wc_cases:
            with self.subTest(wc_case=name):
                src = self._write(f"t08c_{name}.agni", code)
                res, data = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")
                codes = {d.get("code") for d in data.get("diagnostics", [])}
                self.assertIn("E0311", codes, msg=f"{name}: expected E0311, got: {data}")

        # 4. Unsupported subjects & unsupported pattern forms
        reject_cases = [
            (
                "subject_string",
                r'''module main;
import std::string::String;
fn f(s: String): i32 {
    return match s {
        "a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f(String::from("a")); }
''',
            ),
            (
                "subject_ref_sv",
                r'''module main;
import std::string::StringView;
fn f(s: &StringView): i32 {
    return match s {
        "a" => 1,
        _ => 0,
    };
}
fn main(): i32 {
    let v: StringView = "a";
    return f(&v);
}
''',
            ),
            (
                "subject_u32_text_arm",
                r'''module main;
fn f(n: u32): i32 {
    return match n {
        "a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f(1); }
''',
            ),
            (
                "pattern_guard",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" if true => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "pattern_or",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a" | "b" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "pattern_range",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        "a".."z" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "pattern_interpolated",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        $"a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "pattern_byte_string",
                r'''module main;
import std::string::StringView;
fn f(s: StringView): i32 {
    return match s {
        b"a" => 1,
        _ => 0,
    };
}
fn main(): i32 { return f("a"); }
''',
            ),
            (
                "borrow_escape_local_string",
                r'''module main;
import std::string::String;
import std::string::StringView;
fn escape(tag: StringView): StringView {
    let local = String::from("temporary");
    return match tag {
        "hit" => local.view(),
        _ => local.view(),
    };
}
fn main(): i32 {
    return escape("hit").byte_len() as i32;
}
''',
            ),
        ]
        for name, code in reject_cases:
            with self.subTest(reject_case=name):
                src = self._write(f"t08c_reject_{name}.agni", code)
                res, _ = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")

    # --- 08D: Scale 3 / 16 / 64 (Debug & Release) and formatter round-trip ---

    def test_08d_scale_3_16_64_debug_release_and_formatter(self) -> None:
        def make_match_fn(n: int) -> str:
            arms = "\n".join(f'        "prefix_{i:03d}" => {i + 1},' for i in range(n))
            return f"""fn dispatch_{n}(s: StringView): u32 {{
    return match s {{
{arms}
        _ => 9999,
    }};
}}"""

        scale_src = self._write(
            "t08d_scale.agni",
            f"""module main;
import std::string::String;
import std::string::StringView;

fn digit_str(d: u32): StringView {{
    return match d {{
        0 => "0",
        1 => "1",
        2 => "2",
        3 => "3",
        4 => "4",
        5 => "5",
        6 => "6",
        7 => "7",
        8 => "8",
        9 => "9",
        _ => "x",
    }};
}}

fn make_key(n: u32): String {{
    var s = String::from("prefix_");
    s.push_str(digit_str((n / 100) % 10));
    s.push_str(digit_str((n / 10) % 10));
    s.push_str(digit_str(n % 10));
    return move s;
}}

{make_match_fn(3)}

{make_match_fn(16)}

{make_match_fn(64)}

fn main(): i32 {{
    // N = 3: first, middle, last, common-prefix miss
    let k0 = make_key(0);
    let k1 = make_key(1);
    let k2 = make_key(2);
    let kmiss = make_key(999);
    if (dispatch_3(k0.view()) != 1) {{ return 1; }}
    if (dispatch_3(k1.view()) != 2) {{ return 2; }}
    if (dispatch_3(k2.view()) != 3) {{ return 3; }}
    if (dispatch_3(kmiss.view()) != 9999) {{ return 4; }}

    // N = 16: first, middle (8), last (15), common-prefix miss
    let k8 = make_key(8);
    let k15 = make_key(15);
    if (dispatch_16(k0.view()) != 1) {{ return 11; }}
    if (dispatch_16(k8.view()) != 9) {{ return 12; }}
    if (dispatch_16(k15.view()) != 16) {{ return 13; }}
    if (dispatch_16(kmiss.view()) != 9999) {{ return 14; }}

    // N = 64: first, middle (32), last (63), common-prefix miss
    let k32 = make_key(32);
    let k63 = make_key(63);
    if (dispatch_64(k0.view()) != 1) {{ return 21; }}
    if (dispatch_64(k32.view()) != 33) {{ return 22; }}
    if (dispatch_64(k63.view()) != 64) {{ return 23; }}
    if (dispatch_64(kmiss.view()) != 9999) {{ return 24; }}

    // Sweep every arm of N = 64 dynamically
    for (i in 0..64) {{
        let k = make_key(i as u32);
        if (dispatch_64(k.view()) != (i as u32) + 1) {{ return 30; }}
    }}

    return 0;
}}
""",
        )
        self._build_and_run(scale_src, release=False)
        self._build_and_run(scale_src, release=True)

        # Formatter round-trip with ordinary, raw, and empty text match arms
        fmt_src = self._write(
            "t08d_fmt_text_match.agni",
            r'''module main;
import std::string::StringView;

fn fmt_val(kind: StringView): i32 {
return match kind{
""=>1,
"alpha"=>2,
"""raw\nval"""=>3,
_=>9,
};
}

fn fmt_stmt(kind: StringView): i32 {
var out: i32=0;
match kind{
""=>{out=10;}
"beta"=>{out=20;}
"""raw\tval"""=>{out=30;}
_=>{out=90;}
}
return out;
}

fn main(): i32 {
if(fmt_val("")!=1){return 1;}
if(fmt_val("alpha")!=2){return 2;}
if(fmt_val("""raw\nval""")!=3){return 3;}
if(fmt_val("other")!=9){return 4;}
if(fmt_stmt("")!=10){return 5;}
if(fmt_stmt("beta")!=20){return 6;}
if(fmt_stmt("""raw\tval""")!=30){return 7;}
if(fmt_stmt("other")!=90){return 8;}
return 0;
}
''',
        )
        self._build_and_run(fmt_src, suffix="_pre_fmt")

        fmt1 = self._run(["fmt", str(fmt_src)])
        self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
        after_p1 = fmt_src.read_text(encoding="utf-8")

        fmt2 = self._run(["fmt", str(fmt_src)])
        self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
        after_p2 = fmt_src.read_text(encoding="utf-8")
        self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

        fmt_check = self._run(["fmt", "--check", str(fmt_src)])
        self.assertEqual(
            fmt_check.returncode,
            0,
            msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
        )

        self._build_and_run(fmt_src, suffix="_post_fmt")


if __name__ == "__main__":
    unittest.main()

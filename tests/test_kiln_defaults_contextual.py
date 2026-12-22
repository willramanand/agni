"""Kiln compiler regression tests: Item 5 (struct const defaults) & Item 6 (&.name() contextual calls)."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

AGNI_EXE = Path(sys.argv[1]).resolve()
WORK_ROOT = Path(sys.argv[2]).resolve()
WORK_ROOT.mkdir(parents=True, exist_ok=True)
ENV_BASE = {
    "AGNI_DAEMON": "off",
    "AGNI_COLOR": "never",
    "AGNI_DIAGNOSTIC_STYLE": "plain",
    "AGNI_STD_CACHE": "off",
}


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
    merged.update(ENV_BASE)
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
    )
    if expected is not None:
        assert proc.returncode == expected, (
            f"{Path(exe).name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


class KilnDefaultsAndContextualTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-kiln-56-", dir=str(WORK_ROOT)))
        self.cache = self.tmp / "cache"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def write_file(self, rel, text):
        p = self.tmp / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
        return p

    def check_ok(self, src, extra=()):
        return run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=0,
        )

    def check_fail(self, src, extra=(), code=None, contains=None):
        proc = run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=1,
        )
        if code is not None:
            self.assertIn(f"error {code}:", proc.stderr)
        if contains is not None:
            self.assertIn(contains, proc.stderr)
        return proc

    def build_and_run(self, src, extra=(), expected_rc=0, suffix=""):
        exe = self.tmp / (src.stem + suffix + (".exe" if os.name == "nt" else ""))
        run_cmd(
            AGNI_EXE,
            "build",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            "-o",
            exe,
            *extra,
            expected=0,
        )
        return run_cmd(exe, cwd=self.tmp, expected=expected_rc)

    # ------------------------------------------------------------------
    # Item 5: struct / composite constant as parameter default
    # ------------------------------------------------------------------
    def test_item5_exact_repro(self):
        src = self.write_file(
            "fr5_exact.agni",
            """module main;

struct Options {
    scale: i32 = 1;
}

const DEFAULTS: Options = {};

fn area(size: i32, options: Options = DEFAULTS): i32 {
    return size * options.scale;
}

fn main(): i32 {
    return area(3) - 3;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_item5_explicit_nested_optional_assoc_and_override(self):
        src = self.write_file(
            "fr5_rich.agni",
            """module main;

struct Inner {
    bias: i32 = 7;
}

struct Options {
    scale: i32 = 2;
    inner: Inner = {};
}

const EXPLICIT: Options = Options { scale: 4, inner: Inner { bias: 5 } };
const CHAINED: Options = EXPLICIT;
const DEFAULT_NESTED: Options = {};

fn score_explicit(size: i32, options: Options = EXPLICIT): i32 {
    return size * options.scale + options.inner.bias;
}

fn score_chained(size: i32, options: Options = CHAINED): i32 {
    return size * options.scale + options.inner.bias;
}

fn score_nested(size: i32, options: Options = DEFAULT_NESTED): i32 {
    return size * options.scale + options.inner.bias;
}

fn score_opt(size: i32, options: Options? = EXPLICIT): i32 {
    if let o = options {
        return size * o.scale + o.inner.bias;
    }
    return 0;
}

fn score_shadow(size: i32, options: Options = EXPLICIT): i32 {
    return size * options.scale + options.inner.bias;
}

fn main(): i32 {
    let EXPLICIT = 999;
    if (EXPLICIT != 999) { return 1; }
    if (score_explicit(3) != 17) { return 2; }
    if (score_chained(3) != 17) { return 3; }
    if (score_nested(3) != 13) { return 4; }
    if (score_opt(3) != 17) { return 5; }
    if (score_opt(3, null) != 0) { return 6; }
    if (score_shadow(3) != 17) { return 9; }
    if (score_explicit(3, Options { scale: 10, inner: Inner { bias: 1 } }) != 31) { return 10; }
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_item5_cross_module_pub_const_default(self):
        self.write_file(
            "cfg.agni",
            """module cfg;

pub struct Options {
    pub scale: i32 = 3;
}

pub const DEFAULTS: Options = {};
""",
        )
        src = self.write_file(
            "fr5_cross_mod.agni",
            """module main;

import cfg;

fn area(size: i32, options: cfg::Options = cfg::DEFAULTS): i32 {
    return size * options.scale;
}

fn main(): i32 {
    if (area(4) != 12) { return 1; }
    if (area(4, cfg::Options { scale: 5 }) != 20) { return 2; }
    return 0;
}
""",
        )
        self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

    def test_item5_reject_wrong_type_call_and_param_ref(self):
        wrong_src = self.write_file(
            "fr5_wrong_type.agni",
            """module main;

struct Options {
    scale: i32 = 1;
}

struct Other {
    scale: i32 = 2;
}

const OTHER_DEFAULT: Other = {};

fn area(size: i32, options: Options = OTHER_DEFAULT): i32 {
    return size * options.scale;
}

fn main(): i32 {
    return area(3);
}
""",
        )
        self.check_fail(wrong_src, code="E0102")

        call_src = self.write_file(
            "fr5_non_const_call.agni",
            """module main;

struct Options {
    scale: i32 = 1;
}

fn make_opts(): Options {
    return {};
}

fn area(size: i32, options: Options = make_opts()): i32 {
    return size * options.scale;
}

fn main(): i32 {
    return area(3);
}
""",
        )
        self.check_fail(call_src, code="E0003")

        param_src = self.write_file(
            "fr5_param_ref.agni",
            """module main;

struct Options {
    scale: i32 = 1;
}

fn area(a: Options, b: Options = a): i32 {
    return a.scale + b.scale;
}

fn main(): i32 {
    return area(Options { scale: 2 });
}
""",
        )
        self.check_fail(param_src, code="E0102")

    # ------------------------------------------------------------------
    # Item 6: &.name() borrowed contextual call
    # ------------------------------------------------------------------
    def test_item6_exact_repro(self):
        src = self.write_file(
            "fr6_exact.agni",
            """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

fn area(size: i32, options: &Options): i32 {
    return size * options.scale;
}

fn main(): i32 {
    let named: Options = .doubled();
    let first = area(3, &named);
    let second = area(3, &.doubled());
    return first - second;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_item6_generic_owner_let_opt_and_peer_inference(self):
        src = self.write_file(
            "fr6_rich.agni",
            """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

struct Box<T> {
    value: T;
}

fn Box::create(value: T): Box<T> {
    return { value: move value };
}

fn read_box(b: &Box<i32>): i32 {
    return b.value;
}

fn same<T>(a: &T, b: &T): i32 {
    discard a;
    discard b;
    return 1;
}

fn take_opt_ref(o: (&Options)?): i32 {
    if let r = o {
        return r.scale;
    }
    return 0;
}

fn read_opt(r: &Options): i32 {
    return r.scale;
}

fn main(): i32 {
    if (read_opt(&.doubled()) != 2) { return 1; }
    if (read_box(&.create(42)) != 42) { return 2; }
    let named: Options = .doubled();
    if (same(&named, &.doubled()) != 1) { return 3; }
    if (same(&.doubled(), &named) != 1) { return 4; }
    if (take_opt_ref(&.doubled()) != 2) { return 5; }
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_item6_reject_untyped_and_mut_borrow(self):
        untyped_src = self.write_file(
            "fr6_untyped.agni",
            """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

fn main(): i32 {
    let r = &.doubled();
    return r.scale;
}
""",
        )
        self.check_fail(untyped_src, code="E0102", contains="cannot resolve contextual call")

        mut_src = self.write_file(
            "fr6_mut_borrow.agni",
            """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

fn main(): i32 {
    let r: &mut Options = &mut .doubled();
    return r.scale;
}
""",
        )
        self.check_fail(mut_src, code="E0102")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

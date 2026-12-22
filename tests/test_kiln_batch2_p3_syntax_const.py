"""Regression tests for Kiln Batch 2 items 19 (FR-47/52), 20 (FR-55), and 22 (FR-91)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build", "build-release", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch2P3SyntaxConstTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-batch2-p3-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def invoke(self, *args, cwd: Path | None = None):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
        )
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return src, res, run

    def check_reject(self, name: str, source: str, expected_code: str, expected_text: str = ""):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        matching = [
            d
            for d in report["diagnostics"]
            if d["severity"] == "error" and d["code"] == expected_code
        ]
        self.assertTrue(matching, (name, expected_code, report))
        if expected_text:
            self.assertTrue(
                any(expected_text in d["message"] for d in matching),
                (name, expected_text, matching),
            )

    def assert_fmt_clean(self, src: Path):
        fmt = self.invoke("fmt", str(src), "--check")
        self.assertEqual(fmt.returncode, 0, (src.name, fmt.stdout, fmt.stderr))

    def test_fr47_generic_fn_name_before_brace(self):
        source = """module main;

struct Cell<T> {
    value: T;
}

fn make<T>(): fn(T): void {
    return keep<T>;
}

fn keep<T>(_value: T) {}

fn pick<T>(): fn(T): void {
    let chosen: Cell<fn(T): void> = { value: keep<T> };
    return chosen.value;
}

fn main() {
    let f = pick<u32>();
    let g = make<u32>();
    f(1);
    g(2);
}
"""
        src, _, _ = self.build_and_run("fr47_generic_name_before_brace", source)
        self.assert_fmt_clean(src)

    def test_fr52_generic_function_before_brace(self):
        source = """module main;

struct Header {
    size: usize;
    free: fn(u8*);
}

fn drop_value<T: Owned>(_memory: u8*) {}

fn header<T: Owned>(): Header {
    return { size: 4, free: drop_value<T> };
}

fn main() {
    assert(header<u32>().size == 4);
}
"""
        src, _, _ = self.build_and_run("fr52_generic_function_before_brace", source)
        self.assert_fmt_clean(src)

    def test_fr47_generic_fn_tail_before_brace(self):
        source = """module main;

fn first<T>(_v: T) {}

fn second<T>(_v: T) {}

fn choose<T>(flag: bool): fn(T): void {
    return if (flag) { first<T> } else { second<T> };
}

fn main() {
    let a = choose<u32>(true);
    let b = choose<u32>(false);
    a(1);
    b(2);
}
"""
        src, _, _ = self.build_and_run("fr47_generic_fn_tail_before_brace", source)
        self.assert_fmt_clean(src)

    def test_fr55_generic_struct_field_default(self):
        source = """module main;

import std::string::StringView;

struct Request<K> {
    key: K;
    priority: i32 = 0;
}

ref struct Multi<K> {
    key: K;
    priority: i32 = 0;
    flag: bool = true;
    arr: u32[4] = [0; 4];
    name: StringView = "x";
}

fn main() {
    let request: Request<u32> = { key: 1 };
    assert(request.priority == 0);
    let multi: Multi<u32> = { key: 7 };
    assert(multi.key == 7 && multi.priority == 0 && multi.flag && multi.arr[3] == 0);
    assert(multi.name.byte_len() == 1 && multi.name.byte(0) == b'x');
}
"""
        src, _, _ = self.build_and_run("fr55_generic_struct_field_default", source)
        self.assert_fmt_clean(src)

    def test_fr55_generic_dependent_field_default_rejected(self):
        self.check_reject(
            "fr55_bad_type_param",
            """module main;

struct Bad<T> {
    value: T = 0;
}

fn main() {}
""",
            "E0901",
            "generic parameters",
        )
        self.check_reject(
            "fr55_bad_const_array",
            """module main;

struct Bad<const N: usize> {
    arr: u32[N] = [0; N];
}

fn main() {}
""",
            "E0901",
            "generic parameters",
        )
        self.check_reject(
            "fr55_bad_const_value",
            """module main;

struct Bad<const N: i32> {
    count: i32 = N;
}

fn main() {}
""",
            "E0901",
            "generic parameters",
        )

    def test_fr91_static_assert_const_parameter_pass(self):
        source = """module main;

struct Angle<const BITS: u32> {
    code: u32;
}

fn Angle.bits(): u32 {
    static_assert(BITS <= 16, "at most 16 bits");
    return BITS;
}

struct Signed<const N: i32> {
    tag: i32;
}

fn Signed.check(): i32 {
    static_assert(N < 0, "must be negative");
    return N;
}

fn check_fn<const LIMIT: u32>(): u32 {
    static_assert(LIMIT <= 4, "limit exceeded");
    return LIMIT;
}

fn main() {
    let angle = Angle<8> { code: 3 };
    assert(angle.bits() == 8 && angle.code == 3);
    let neg = Signed<-5> { tag: 1 };
    assert(neg.check() == -5 && neg.tag == 1);
    assert(check_fn<4>() == 4);
}
"""
        self.build_and_run("fr91_static_assert_const_parameter_pass", source)

    def test_fr91_static_assert_const_parameter_fail(self):
        self.check_reject(
            "fr91_angle_too_wide",
            """module main;

struct Angle<const BITS: u32> {
    code: u32;
}

fn Angle.bits(): u32 {
    static_assert(BITS <= 16, "at most 16 bits");
    return BITS;
}

fn main() {
    let angle = Angle<32> { code: 3 };
    assert(angle.bits() == 32);
}
""",
            "E0835",
            "at most 16 bits",
        )
        self.check_reject(
            "fr91_signed_fail",
            """module main;

struct Signed<const N: i32> {
    tag: i32;
}

fn Signed.check(): i32 {
    static_assert(N < 0, "must be negative");
    return N;
}

fn main() {
    let pos = Signed<5> { tag: 1 };
    assert(pos.check() == 5);
}
""",
            "E0835",
            "must be negative",
        )
        self.check_reject(
            "fr91_fn_const_param_fail",
            """module main;

fn check_fn<const LIMIT: u32>(): u32 {
    static_assert(LIMIT <= 4, "limit exceeded");
    return LIMIT;
}

fn main() {
    assert(check_fn<8>() == 8);
}
""",
            "E0835",
            "limit exceeded",
        )


if __name__ == "__main__":
    unittest.main()

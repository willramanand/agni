"""Regression tests for Kiln Batch 3 sema/syntax items (6, 7, 12, 13, 14, 15, 18, 19)."""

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
    for build_dir in ("build", "build-release", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch3SemaSyntaxTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch3-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
        )

    def _write_files(self, files: dict[str, str]) -> Path:
        root = self.tmp / "proj"
        root.mkdir(parents=True, exist_ok=True)
        entry = None
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
            if rel == "main.agni":
                entry = path
        assert entry is not None
        return entry

    def _run_check(self, src: Path) -> dict:
        proc = subprocess.run(
            [str(COMPILER), "check", str(src), "--format", "json"],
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

    def _build_and_run(self, src: Path) -> subprocess.CompletedProcess:
        exe = self.tmp / f"out{EXE}"
        build = subprocess.run(
            [str(COMPILER), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=120,
        )
        self.assertEqual(build.returncode, 0, msg=build.stdout + build.stderr)
        return subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)

    def _assert_diag(self, result: dict, code: str, substring: str | None = None) -> None:
        self.assertNotEqual(result["returncode"], 0, msg=result["stdout"] + result["stderr"])
        diags = result["data"].get("diagnostics", [])
        matching = [d for d in diags if d.get("code") == code]
        self.assertTrue(matching, msg=f"expected {code} in {diags}")
        if substring is not None:
            self.assertTrue(
                any(substring in d.get("message", "") for d in matching),
                msg=f"expected {substring!r} in {matching}",
            )

    def test_item6_for_in_constant_array(self) -> None:
        src = self._write_files(
            {
                "vals.agni": "module vals;\npub const NUMS: u32[3] = [10, 20, 12];\n",
                "main.agni": """module main;
import vals;
import vals::NUMS;
import std::string;
import std::string::StringView;

const LOCAL: u32[3] = [1, 2, 3];
const NAMES: StringView[2] = ["alpha", "beta"];

fn main(): i32 {
    var sum: u32 = 0;
    for (x in LOCAL) {
        sum += *x;
    }
    for (x in vals::NUMS) {
        sum += *x;
    }
    for (x in NUMS) {
        sum += *x;
    }
    var bytes: usize = 0;
    for (name in NAMES) {
        bytes += name.byte_len();
    }
    if (sum != 90 || bytes != 9) {
        return 1;
    }
    return 0;
}
""",
            }
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_item7_struct_bound_parent_interface(self) -> None:
        src = self._write_files(
            {
                "main.agni": """module main;

interface Carry {
    fn size(): usize;
}

interface Dial: Carry {
    fn dial(): usize;
}

struct Server<T: Carry> {
    road: T;
}

struct Host<A: Dial> {
    server: Server<A>;
}

struct Line: Dial {}

fn Line.size(): usize {
    return 1;
}

fn Line.dial(): usize {
    return 2;
}

fn main(): i32 {
    let host = Host<Line> { server: Server<Line> { road: Line {} } };
    if (host.server.road.dial() != 2 || host.server.road.size() != 1) {
        return 1;
    }
    return 0;
}
"""
            }
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_item12_field_default_const_fn(self) -> None:
        src = self._write_files(
            {
                "main.agni": """module main;

import std::time as t;
import std::time::Duration;

struct Vec3 {
    pub x: i32;
    pub y: i32;
    pub z: i32;
}

pub const fn Vec3::zero(): Vec3 {
    return Vec3 { x: 0, y: 0, z: 0 };
}

type LocalVec3 = Vec3;

struct Options {
    pub wait: Duration = Duration::from_millis(20);
    pub aliased_wait: t::Duration = t::Duration::from_millis(20);
    pub secs: Duration = Duration::from_secs(2);
    pub micros: Duration = Duration::from_micros(500);
    pub nanos: Duration = Duration::from_nanos(75);
    pub origin: Vec3 = Vec3::zero();
    pub local_alias_origin: LocalVec3 = LocalVec3::zero();
}

fn main(): i32 {
    let options = Options {};
    if (options.wait != Duration::from_millis(20)) { return 1; }
    if (options.aliased_wait != Duration::from_millis(20)) { return 6; }
    if (options.secs != Duration::from_secs(2)) { return 2; }
    if (options.micros != Duration::from_micros(500)) { return 3; }
    if (options.nanos != Duration::from_nanos(75)) { return 4; }
    if (options.origin.x != 0 || options.origin.y != 0 || options.origin.z != 0) { return 5; }
    if (options.local_alias_origin.x != 0) { return 7; }
    return 0;
}
"""
            }
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_item13_named_constant_match_patterns(self) -> None:
        src = self._write_files(
            {
                "codes.agni": """module codes;
pub const EXT_ONE: i32 = 10;
pub const EXT_TWO: i32 = 20;
pub const EXT_LO: i32 = 30;
pub const EXT_HI: i32 = 40;
""",
                "main.agni": """module main;
import codes;
import codes as c;
import codes::EXT_ONE;

const ZERO: i32 = 0;
const ONE: i32 = 1;
const TWO: i32 = 2;
const LO: i32 = 3;
const HI: i32 = 5;
const YES: bool = true;

enum Color {
    red,
    blue,
}

fn classify(x: i32): i32 {
    return match x {
        ZERO => 100,
        ONE | TWO => 101,
        LO..=HI => 102,
        codes::EXT_ONE => 103,
        codes::EXT_TWO | 21 => 104,
        codes::EXT_LO..codes::EXT_HI => 105,
        _ => 199,
    };
}

fn classify_aliased(x: i32): i32 {
    return match x {
        c::EXT_ONE => 10,
        c::EXT_TWO | 21 => 20,
        c::EXT_LO..c::EXT_HI => 30,
        _ => 40,
    };
}

fn tuple_check(pair: (i32, i32)): i32 {
    return match pair {
        (ONE, rest) => rest + 10,
        (EXT_ONE, rest) => rest + 20,
        (c::EXT_TWO, rest) => rest + 30,
        (other, rest) => other + rest,
    };
}

fn bool_check(b: bool): i32 {
    return match b {
        YES => 1,
        false => 0,
    };
}

fn bool_alt_check(b: bool): i32 {
    return match b {
        YES | false => 1,
    };
}

fn enum_check(c: Color): i32 {
    return match c {
        Color::red => 1,
        Color::blue => 2,
    };
}

fn main(): i32 {
    if (classify(0) != 100) { return 1; }
    if (classify(2) != 101) { return 2; }
    if (classify(4) != 102) { return 3; }
    if (classify(10) != 103) { return 4; }
    if (classify(20) != 104 || classify(21) != 104) { return 5; }
    if (classify(35) != 105 || classify(40) != 199) { return 6; }
    if (classify_aliased(10) != 10 || classify_aliased(21) != 20 || classify_aliased(35) != 30) { return 12; }
    if (tuple_check((1, 5)) != 15) { return 7; }
    if (tuple_check((10, 5)) != 25) { return 8; }
    if (tuple_check((20, 5)) != 35) { return 13; }
    if (tuple_check((7, 3)) != 10) { return 9; }
    if (bool_check(true) != 1 || bool_check(false) != 0) { return 10; }
    if (bool_alt_check(true) != 1 || bool_alt_check(false) != 1) { return 14; }
    if (enum_check(Color::red) != 1 || enum_check(Color::blue) != 2) { return 11; }
    return 0;
}
""",
            }
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_item13_non_const_local_rejected(self) -> None:
        src = self._write_files(
            {
                "main.agni": """module main;
fn main() {
    let local: i32 = 1;
    let x: i32 = 1;
    let _y = match x {
        local => 1,
        _ => 2,
    };
}
"""
            }
        )
        self._assert_diag(self._run_check(src), "E0102", "constant")

    def test_item14_const_string_view_array_cross_module(self) -> None:
        src = self._write_files(
            {
                "labels.agni": """module labels;
import std::string::StringView;
pub const NAMES: StringView[2] = ["one", "three"];
""",
                "main.agni": """module main;
import labels;
import std::string;
import std::string::StringView;

const GREETING: StringView = "hi";
const ALL: StringView[2] = [GREETING, "world"];

fn main(): i32 {
    if (labels::NAMES[0].byte_len() != 3 || labels::NAMES[1].byte_len() != 5) { return 1; }
    if (ALL[0].byte_len() != 2 || ALL[1].byte_len() != 5) { return 2; }
    return 0;
}
""",
            }
        )
        run = self._build_and_run(src)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

    def test_item14_rejects_ref_struct_borrow_const(self) -> None:
        src = self._write_files(
            {
                "main.agni": """module main;
ref struct Holder {
    r: &i32;
}
const X: i32 = 1;
const BAD: Holder[1] = [Holder { r: &X }];
fn main() {}
"""
            }
        )
        self._assert_diag(self._run_check(src), "E0207")

    def test_item15_optional_compare_diagnostic(self) -> None:
        for expr in ("a == b", "b == a", "a != b"):
            with self.subTest(expr=expr):
                src = self._write_files(
                    {
                        "main.agni": f"""module main;
fn main() {{
    let a: u32? = 1;
    let b: u32 = 1;
    let _c = {expr};
}}
"""
                    }
                )
                self._assert_diag(self._run_check(src), "E0102", "cannot compare optional")

    def test_item18_reserved_word_identifier_diagnostic(self) -> None:
        src = self._write_files(
            {
                "main.agni": """module main;
fn main() {
    let type = 1;
}
"""
            }
        )
        self._assert_diag(self._run_check(src), "E0003", "expected identifier, found reserved keyword 'type'")

    def test_item19_primitive_type_import_hint(self) -> None:
        src_missing = self._write_files(
            {
                "main.agni": """module main;
fn main() {
    let nan = f32::from_bits(0x7FC0_0000);
    assert(nan != nan);
}
"""
            }
        )
        self._assert_diag(self._run_check(src_missing), "E0110", "import std::math;")

        src_present = self._write_files(
            {
                "main.agni": """module main;
import std::math;
fn main() {
    let nan = f32::from_bits(0x7FC0_0000);
    assert(nan != nan);
}
"""
            }
        )
        run = self._build_and_run(src_present)
        self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)

        for typ, hint in (
            ("Option", "import std::option;"),
            ("Result", "import std::result;"),
            ("StringView", "import std::string;"),
            ("Slice", "import std::slice;"),
        ):
            with self.subTest(typ=typ):
                src = self._write_files(
                    {
                        "main.agni": f"""module main;
fn main() {{
    let _x = {typ}::unknown_fn();
}}
"""
                    }
                )
                self._assert_diag(self._run_check(src), "E0110", hint)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

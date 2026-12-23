"""Regression tests for Kiln Batch 6 items (FR-669 f16/bf16 interpolation, FR-529 enum Clone)."""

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


if __name__ == "__main__":
    unittest.main()

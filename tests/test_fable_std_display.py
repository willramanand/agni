"""Fable Stdlib P0-5 regression tests: writer-based fmt::Display into Buffer and String."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg = Path(sys.argv[1])
        if arg.is_file():
            sys.argv.pop(1)
            return arg.resolve()
    for key in ("CLYNX_COMPILER", "CRUX_BIN"):
        if raw := os.environ.get(key, "").strip():
            cand = Path(raw).expanduser().resolve()
            if cand.is_file():
                return cand
    for rel in (
        REPO / "build-release" / f"clynxc{EXE}",
        REPO / "build" / f"clynxc{EXE}",
        REPO / "build-debug" / f"clynxc{EXE}",
    ):
        if rel.is_file():
            return rel.resolve()
    raise RuntimeError("clynxc binary not found")


CLYNXC = _resolve_compiler()


def run_clynxc(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["CLYNX_STDLIB_DIR"] = str(REPO / "stdlib")
    env["CLYNX_STD_CACHE"] = "off"
    env.pop("CLYNX_DAEMON", None)
    return subprocess.run(
        [str(CLYNXC), *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )


def build_and_run_cx(source: str, tmpdir: Path, name: str, mode: str) -> int:
    src = tmpdir / f"{name}_{mode}.cx"
    exe = tmpdir / f"{name}_{mode}{EXE}"
    src.write_text(source, encoding="utf-8")
    args = ["build", str(src), "-o", str(exe), "--cache-root", str(tmpdir / "cache")]
    if mode == "release":
        args.append("--release")
    res = run_clynxc(args, tmpdir)
    if res.returncode != 0:
        raise AssertionError(f"clynxc {mode} build failed for {name}:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run(
        [str(exe)],
        cwd=tmpdir,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if run.returncode != 0:
        raise AssertionError(
            f"{name} ({mode}) exited {run.returncode}:\nstdout={run.stdout}\nstderr={run.stderr}"
        )
    return run.returncode


class FableStdDisplayTests(unittest.TestCase):
    def run_both_modes(self, source: str, name: str) -> None:
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                with tempfile.TemporaryDirectory() as tmp:
                    self.assertEqual(build_and_run_cx(source, Path(tmp), name, mode), 0)

    def test_01_display_into_buffer_and_string(self) -> None:
        """fmt::Display writes directly into fmt::Buffer (with rollback) and String with zero heap intermediary."""
        code = r'''module main;

import std::cell::Cell;
import std::fmt;
import std::fmt::Buffer;
import std::fmt::Display;
import std::fmt::Formatter;
import std::string::String;
import std::string::StringView;

pub struct Endpoint impl Display {
    pub host: String;
    pub port: u16;
    pub tls: bool;
}

pub fn Endpoint.fmt(self: &Self, out: &mut Formatter): bool {
    return match out.try_write($"{self.host}:{self.port,1} tls={self.tls}") {
        ok() => true,
        err(_) => false,
    };
}

pub struct BigRepeat impl Display {
    pub count: usize;
}

pub fn BigRepeat.fmt(self: &Self, out: &mut Formatter): bool {
    var i: usize = 0;
    while (i < self.count) {
        if (!out.write_str("0123456789")) {
            return false;
        }
        i += 1;
    }
    return true;
}

pub ref struct CountedShortCircuit impl Display {
    pub attempts: &Cell<i32>;
}

pub fn CountedShortCircuit.fmt(self: &Self, out: &mut Formatter): bool {
    self.attempts.set(self.attempts.get() + 1);
    if (!out.write_str("1234567890")) {
        return false;
    }
    self.attempts.set(self.attempts.get() + 1);
    return out.write_str("after");
}

fn format_into_string<T: Display>(item: &T, dst: &mut String): bool {
    var sink = fn(text: StringView): bool {
        return dst.fmt_literal(text);
    };
    return fmt::display_to(item, &mut sink);
}

fn main(): i32 {
    let ep = Endpoint { host: String.from("api.local"), port: 8443, tls: true };

    // 1. Direct Display into fmt::Buffer (zero heap allocation).
    var raw: u8[32] = [0; 32];
    var buf = Buffer.over(&mut raw);
    match buf.try_display(&ep) {
        ok() => {},
        err(_) => { return 1; },
    }
    let expected = "api.local:8443 tls=true";
    if (buf.as_bytes().len() != expected.byte_len()) { return 2; }
    var idx: usize = 0;
    while (idx < expected.byte_len()) {
        if (buf.as_bytes()[idx] != expected.bytes()[idx]) { return 3; }
        idx += 1;
    }

    // 2. Overflow atomically preserves previous Buffer contents and short-circuits Formatter.
    var tiny: u8[8] = [0; 8];
    var small_buf = Buffer.over(&mut tiny);
    match small_buf.try_write($"ok") { ok() => {}, err(_) => { return 4; } }
    match small_buf.try_display(&ep) {
        ok() => { return 5; },
        err(_) => {},
    }
    if (small_buf.len() != 2) { return 6; }

    // Verify Formatter.write_str short-circuits immediately on Buffer overflow (`attempts == 1`):
    let attempts = Cell.new(0);
    let sc = CountedShortCircuit { attempts: &attempts };
    match small_buf.try_display(&sc) {
        ok() => { return 12; },
        err(_) => {},
    }
    if (small_buf.len() != 2 || attempts.get() != 1) { return 13; }

    // 3. Direct Display into String (unbounded > 4 KiB, zero stack buffer intermediary).
    var s = String.new();
    if (!format_into_string(&ep, &mut s)) { return 7; }
    if (s != expected) { return 8; }

    var big_s = String.new();
    let big = BigRepeat { count: 500 };
    if (!format_into_string(&big, &mut big_s)) { return 9; }
    if (big_s.len() != 5000) { return 10; }

    // 4. Built-in primitive Display impls.
    var p_s = String.new();
    let n: i64 = -77;
    if (!format_into_string(&n, &mut p_s) || p_s != "-77") { return 11; }

    return 0;
}
'''
        self.run_both_modes(code, "p0_5_display")


if __name__ == "__main__":
    unittest.main()

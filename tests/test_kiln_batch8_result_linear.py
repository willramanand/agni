"""Kiln batch 8 tests (FR-887): non-dropping Result adapters admit linear T."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class KilnBatch8ResultLinearTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-b8-result-linear-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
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
        return res, run

    def check_reject(self, name: str, source: str, expected_codes):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
        return codes, report

    def test_fr887_map_err_repro(self):
        source = """module main;
import std::result;

linear struct Handle { value: i32; }
move fn Handle.close() { let Handle { value: _ } = move self; }
fn open(): Handle fails i32 { return ok({ value: 1 }); }
fn wrapped(): Handle fails bool { return open().map_err(fn(cause: i32): bool => cause > 0); }
fn main() { if let ok(handle) = wrapped() { (move handle).close(); } }
"""
        self.build_and_run("fr887_repro", source, expected_exit=0)

    def test_non_dropping_result_adapters_with_linear_t(self):
        source = """module main;
import std::result;

linear struct Handle { value: i32; }
move fn Handle.close() { let Handle { value: _ } = move self; }
move fn Handle.into_value(): i32 {
    let Handle { value } = move self;
    return value;
}

fn open_ok(v: i32): Handle fails i32 { return ok({ value: v }); }
fn open_err(code: i32): Handle fails i32 { return err(code); }

fn main(): i32 {
    // is_ok / is_err / expect
    let r_ok = open_ok(10);
    assert(r_ok.is_ok(), "is_ok");
    assert(!r_ok.is_err(), "!is_err");
    let h_exp = (move r_ok).expect("should be ok");
    assert((move h_exp).into_value() == 10, "expect ok");

    // is_ok / is_err / ok on err
    let r_err = open_err(2);
    assert(!r_err.is_ok(), "!is_ok");
    assert(r_err.is_err(), "is_err");
    if let h = (move r_err).ok() {
        (move h).close();
        assert(false, "expected null");
    }

    // ok on ok
    if let h = open_ok(11).ok() {
        assert((move h).into_value() == 11, "ok value");
    } else {
        assert(false, "expected some");
    }

    // unwrap_or_else
    let h_uoe = open_ok(7).unwrap_or_else(fn(cause: i32): Handle => Handle { value: cause });
    assert((move h_uoe).into_value() == 7, "unwrap_or_else ok");
    let h_uoe_err = open_err(9).unwrap_or_else(fn(cause: i32): Handle => Handle { value: cause });
    assert((move h_uoe_err).into_value() == 9, "unwrap_or_else err");

    // or_err
    if let ok(h) = open_ok(3).or_err(false) {
        assert((move h).into_value() == 3, "or_err ok");
    } else {
        assert(false, "expected ok");
    }
    match (open_err(1).or_err(true)) {
        ok(h) => { (move h).close(); assert(false, "expected err"); },
        err(flag) => { assert(flag, "or_err err"); },
    }

    // or_else
    if let ok(h) = open_ok(4).or_else(fn(cause: i32): Handle fails bool => ok(Handle { value: cause })) {
        assert((move h).into_value() == 4, "or_else ok");
    } else {
        assert(false, "expected ok");
    }
    if let ok(h) = open_err(5).or_else(fn(cause: i32): Handle fails bool => ok(Handle { value: cause + 1 })) {
        assert((move h).into_value() == 6, "or_else recovered");
    } else {
        assert(false, "expected recovered ok");
    }

    // map_err on err branch
    match (open_err(5).map_err(fn(cause: i32): bool => cause > 0)) {
        ok(h) => { (move h).close(); assert(false, "expected err"); },
        err(flag) => { assert(flag, "map_err err"); },
    }

    // map / and_then
    match (open_ok(12).map(fn(h: Handle): i32 => (move h).into_value() * 2)) {
        ok(v) => { assert(v == 24, "map ok"); },
        err(_) => { assert(false, "expected ok"); },
    }
    match (open_ok(13).and_then(fn(h: Handle): i32 fails i32 => ok((move h).into_value() + 1))) {
        ok(v) => { assert(v == 14, "and_then ok"); },
        err(_) => { assert(false, "expected ok"); },
    }

    return 0;
}
"""
        self.build_and_run("adapters_linear_ok", source, expected_exit=0)

    def test_dropping_result_adapters_reject_linear_t(self):
        err_source = """module main;
import std::result;

linear struct Handle { value: i32; }
move fn Handle.close() { let Handle { value: _ } = move self; }
fn open(): Handle fails i32 { return ok({ value: 1 }); }
fn main() {
    if let e = open().err() {
        discard e;
    }
}
"""
        self.check_reject("err_drops_linear", err_source, {"E0126"})

        unwrap_or_source = """module main;
import std::result;

linear struct Handle { value: i32; }
move fn Handle.close() { let Handle { value: _ } = move self; }
fn open(): Handle fails i32 { return ok({ value: 1 }); }
fn main() {
    let h = open().unwrap_or(Handle { value: 0 });
    (move h).close();
}
"""
        self.check_reject("unwrap_or_drops_linear", unwrap_or_source, {"E0126"})

        temp_borrow_source = """module main;
import std::result;

linear struct Handle { value: i32; }
move fn Handle.close() { let Handle { value: _ } = move self; }
fn open(): Handle fails i32 { return ok({ value: 1 }); }
fn main() {
    discard open().is_ok();
}
"""
        self.check_reject("temp_is_ok_drops_linear", temp_borrow_source, {"E0208", "E0301"})

    def test_borrowed_t_map_err_still_works(self):
        source = """module main;
import std::result;

fn borrow_ok(x: &i32): &i32 fails i32 { return ok(x); }

fn main(): i32 {
    let n: i32 = 42;
    let r = borrow_ok(&n).map_err(fn(cause: i32): bool => cause > 0);
    match (r) {
        ok(p) => { return *p; },
        err(_) => { return 0; },
    }
}
"""
        self.build_and_run("borrowed_map_err", source, expected_exit=42)


if __name__ == "__main__":
    unittest.main()

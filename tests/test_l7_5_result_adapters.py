"""L7.5 tests: Result as a sealed std owner with cause-preserving, zero-allocation adapters."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class L75ResultAdaptersTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l75-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def build_and_run(self, name: str, source: str, expected_exit: int = 0, extra_args=()):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"), *extra_args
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

    def test_all_result_adapters_and_try_map_err_chains(self):
        source = """module main;
import std::result;

enum LowErr {
    io { code: i32 },
    eof,
}

enum MidErr {
    parse { line: i32, cause: LowErr },
    empty,
}

enum TopErr {
    wrapped wraps MidErr,
    mapped { tag: i32, cause: MidErr },
    fallback,
}

fn read_step(flag: i32): i32 fails LowErr {
    if (flag == 1) {
        return err(LowErr.io { code: 42 });
    }
    if (flag == 2) {
        return err(LowErr.eof);
    }
    return ok(flag + 10);
}

fn parse_step(flag: i32): i32 fails MidErr {
    let v = try read_step(flag).map_err(fn(e: LowErr) => MidErr.parse { line: 7, cause: e });
    return ok(v * 2);
}

fn wrapped_top(flag: i32): i32 fails TopErr {
    // Exact `wraps` semantics remain unchanged alongside `std::result`.
    let v = try parse_step(flag);
    return ok(v + 1);
}

fn mapped_top(flag: i32): i32 fails TopErr {
    let v = try parse_step(flag).map_err(fn(m: MidErr) => TopErr.mapped { tag: 99, cause: m });
    return ok(v + 3);
}

fn or_err_top(flag: i32): i32 fails TopErr {
    let v = try read_step(flag).or_err(TopErr.fallback);
    return ok(v + 5);
}

fn compute_with_capture(flag: i32, bias: i32): i32 {
    return read_step(flag).unwrap_or_else(fn(e: LowErr): i32 {
        match e {
            .io { code } => { return code + bias; }
            .eof => { return bias; }
        }
    });
}

fn main(): i32 {
    // 1. is_ok / is_err do not consume the Result.
    let r_ok = read_step(5);
    assert(r_ok.is_ok(), "expected ok");
    assert(!r_ok.is_err(), "expected not err");
    assert(r_ok.unwrap_or(0) == 15, "unwrap_or ok");

    let r_err = read_step(1);
    assert(!r_err.is_ok(), "expected not ok");
    assert(r_err.is_err(), "expected err");
    assert(r_err.unwrap_or(77) == 77, "unwrap_or err");

    // 2. ok() / err() convert to Option.
    if let v = read_step(3).ok() {
        assert(v == 13, "ok() some");
    } else {
        assert(false, "ok() expected some");
    }
    assert(read_step(1).ok() == null, "ok() on err should be null");
    assert(read_step(3).err() == null, "err() on ok should be null");
    if let e = read_step(1).err() {
        match e {
            .io { code } => { assert(code == 42, "err() code"); }
            .eof => { assert(false, "err() wrong variant"); }
        }
    } else {
        assert(false, "err() expected some");
    }

    // 3. unwrap_or_else passes error payload to closure.
    assert(compute_with_capture(5, 100) == 15, "unwrap_or_else ok");
    assert(compute_with_capture(1, 100) == 142, "unwrap_or_else io");
    assert(compute_with_capture(2, 100) == 100, "unwrap_or_else eof");

    // 4. try + map_err chains preserve causes across two layers.
    match mapped_top(1) {
        ok(_) => { assert(false, "expected err"); },
        err(e) => {
            match e {
                .mapped { tag, cause } => {
                    assert(tag == 99, "mapped tag");
                    match cause {
                        .parse { line, cause } => {
                            assert(line == 7, "parse line");
                            match cause {
                                .io { code } => { assert(code == 42, "inner io code"); }
                                .eof => { assert(false, "inner expected io"); }
                            }
                        }
                        .empty => { assert(false, "expected parse"); }
                    }
                }
                _ => { assert(false, "expected mapped"); }
            }
        },
    }
    assert(mapped_top(5).unwrap_or(-1) == 33, "mapped_top ok");

    // 5. wraps exact semantics unchanged.
    match wrapped_top(2) {
        ok(_) => { assert(false, "expected wrapped err"); },
        err(e) => {
            match e {
                .wrapped { cause } => {
                    match cause {
                        .parse { line, cause } => {
                            assert(line == 7, "wrapped line");
                            match cause {
                                .eof => {}
                                .io { code } => { discard code; assert(false, "expected eof"); }
                            }
                        }
                        .empty => { assert(false, "expected parse"); }
                    }
                }
                _ => { assert(false, "expected wrapped"); }
            }
        },
    }
    assert(wrapped_top(5).unwrap_or(-1) == 31, "wrapped_top ok");

    // 6. or_err replaces error with explicit fallback error without allocation.
    assert(or_err_top(5).unwrap_or(-1) == 20, "or_err ok");
    match or_err_top(1) {
        ok(_) => { assert(false, "expected fallback"); },
        err(e) => {
            match e {
                .fallback => {}
                _ => { assert(false, "expected fallback variant"); }
            }
        },
    }
    return 0;
}
"""
        self.build_and_run("adapters_ok", source, expected_exit=0)

    def test_zero_hidden_allocation_in_emitted_ir(self):
        source = """module main;
import std::result;

enum Inner {
    bad { code: i32 },
}

enum Outer {
    wrapped { cause: Inner },
    fixed,
}

fn step(fail: bool): i32 fails Inner {
    if (fail) {
        return err(Inner.bad { code: 9 });
    }
    return ok(11);
}

pub fn chain_map_err(fail: bool): i32 fails Outer {
    let v = try step(fail).map_err(fn(e: Inner) => Outer.wrapped { cause: e });
    return ok(v + 1);
}

pub fn chain_or_err(fail: bool): i32 fails Outer {
    let v = try step(fail).or_err(Outer.fixed);
    return ok(v + 2);
}

fn main(): i32 {
    let a = chain_map_err(false).unwrap_or(0);
    let b = chain_or_err(true).unwrap_or(5);
    assert(a == 12 && b == 5, "zero alloc chain values");
    return 0;
}
"""
        self.build_and_run("zero_alloc", source, expected_exit=0, extra_args=("--emit-llvm",))
        cache_dir = self.root / "cache"
        ll_files = list(cache_dir.rglob("*.ll"))
        self.assertTrue(ll_files, ("expected emitted LLVM IR in cache", list(cache_dir.rglob("*"))))
        ir_text = "\n".join(p.read_text(encoding="utf-8", errors="ignore") for p in ll_files)
        self.assertIn("Result.map_err", ir_text)
        self.assertIn("Result.or_err", ir_text)
        self.assertIn("Result.unwrap_or", ir_text)
        self.assertIsNone(
            re.search(r"call[^\n]*@crux_allocate", ir_text),
            "Result adapters must not call crux_allocate",
        )

    def test_result_owner_is_sealed_and_hints_std_result(self):
        # 1. Calling Result adapter without `import std::result;` gives import hint in E0102.
        _, report = self.check_reject(
            "missing_import",
            """module main;

enum E { fail }
fn produce(): i32 fails E { return ok(1); }

fn main(): i32 {
    return produce().unwrap_or(0);
}
""",
            {"E0102"},
        )
        rendered = json.dumps(report)
        self.assertIn("std::result", rendered)

        # 2. User modules cannot define inherent methods on sealed built-in `Result` (E0415).
        self.check_reject(
            "user_sealed_result_forbidden",
            """module main;

fn Result.custom(self: &Self): bool {
    return true;
}

fn main() {}
""",
            {"E0415"},
        )

    def test_no_allocating_context_method(self):
        # LD-016: Result does not provide a generic allocating `.context("...")` method.
        self.check_reject(
            "no_context_method",
            """module main;
import std::result;

enum E { fail }
fn produce(): i32 fails E { return err(.fail); }

fn main() {
    discard produce().context("msg");
}
""",
            {"E0102"},
        )


if __name__ == "__main__":
    if len(sys.argv) > 1:
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()

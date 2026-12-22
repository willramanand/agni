"""Regression tests for Kiln compiler items 3, 4, and 7."""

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
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnCompilerItemsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-items-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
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
        return report

    def test_item4_is_ok_and_is_err_on_void_fails(self):
        source = """module main;
import std::result;

enum Err { boom }

fn f(fail: bool): void fails Err {
    if (fail) {
        return err(Err::boom);
    }
    return ok();
}

fn check_ok<T, E>(r: &Result<T, E>): bool {
    match (r) {
        ok(_) => {
            return true;
        }
        err(_) => {
            return false;
        }
    }
}

fn main(): i32 {
    let r_ok = f(false);
    let r_err = f(true);
    let ok1 = r_ok.is_ok();
    let err1 = r_ok.is_err();
    let ok2 = r_err.is_ok();
    let err2 = r_err.is_err();
    let gen_ok = check_ok(&r_ok);
    let gen_err = check_ok(&r_err);
    let err_opt_ok = (move r_ok).err() == null;
    let err_opt_err = (move r_err).err() != null;
    let r_ok2 = f(false);
    let temp_ok = r_ok2.is_ok();
    discard r_ok2;
    let r_err2 = f(true);
    let temp_err = r_err2.is_err();
    discard r_err2;
    if (ok1 && !err1 && !ok2 && err2 && gen_ok && !gen_err && err_opt_ok && err_opt_err && temp_ok && temp_err) {
        return 0;
    }
    return 1;
}
"""
        self.build_and_run("item4_void_is_ok_is_err", source, expected_exit=0)

    def test_item4_generic_bind_ok_still_rejects_void(self):
        source = """module main;

enum Err { boom }

fn bind_ok<T, E>(r: &Result<T, E>): bool {
    match (r) {
        ok(v) => {
            discard v;
            return true;
        }
        err(_) => {
            return false;
        }
    }
}

fn main(): i32 {
    let r: Result<void, Err> = ok();
    if (bind_ok(&r)) {
        return 0;
    }
    return 1;
}
"""
        self.check_reject(
            "item4_bind_ok_void_rejected",
            source,
            "E0102",
            "requires a value type",
        )

    def test_item3_map_err_and_or_err_on_void_fails(self):
        source = """module main;
import std::result;

enum Low { bad }
enum High { wrapped { cause: Low }, fallback }

fn f(fail: bool): void fails Low {
    if (fail) {
        return err(Low::bad);
    }
    return ok();
}

fn main(): i32 {
    let a = f(false).map_err(fn(e: Low): High => High::wrapped { cause: e });
    let b = f(true).map_err(fn(e: Low): High => High::wrapped { cause: e });
    let c = f(false).or_err(High::fallback);
    let d = f(true).or_err(High::fallback);
    let ok_all = a.is_ok() && b.is_err() && c.is_ok() && d.is_err();
    let a_err = (move a).err() == null;
    let b_err = (move b).err() != null;
    let c_err = (move c).err() == null;
    let d_err = (move d).err() != null;
    let err_all = a_err && b_err && c_err && d_err;
    if (ok_all && err_all) {
        return 0;
    }
    return 1;
}
"""
        self.build_and_run("item3_void_map_err_or_err", source, expected_exit=0)

    def test_item7_fn_pointer_returning_borrow_rejected_and_match_workaround(self):
        bad_bare = """module main;

fn first(x: &i32): &i32 { return x; }

fn main() {
    let f: fn(&i32): &i32 = first;
}
"""
        self.check_reject(
            "item7_bare_fn_ptr_borrow",
            bad_bare,
            "E0901",
            "a function pointer returning a borrow is not implemented",
        )

        bad_map_err = """module main;
import std::result;

ref struct InnerErr { code: &i32; }
ref struct WrappedErr { cause: &i32; }

fn wrap(e: InnerErr): WrappedErr from e {
    return WrappedErr { cause: e.code };
}

fn fail_with(x: &i32): i32 fails InnerErr from x {
    return err(InnerErr { code: x });
}

fn main(): i32 {
    let code = 7;
    let r = fail_with(&code).map_err(wrap);
    return if (r.is_err()) { 0 } else { 1 };
}
"""
        self.check_reject(
            "item7_map_err_named_fn_borrow",
            bad_map_err,
            "E0901",
            "a function pointer returning a borrow is not implemented",
        )

        workaround = """module main;

ref struct InnerErr { code: &i32; }
ref struct WrappedErr { cause: &i32; }

fn wrap(e: InnerErr): WrappedErr from e {
    return WrappedErr { cause: e.code };
}

fn fail_with(x: &i32): i32 fails InnerErr from x {
    return err(InnerErr { code: x });
}

fn map_borrowed(x: &i32): i32 fails WrappedErr from x {
    match (fail_with(x)) {
        ok(v) => { return ok(v); }
        err(e) => { return err(wrap(e)); }
    }
}

fn main(): i32 {
    let code = 7;
    match (map_borrowed(&code)) {
        ok(_) => { return 0; }
        err(w) => {
            let p: &i32 = w.cause;
            return *p;
        }
    }
}
"""
        self.build_and_run("item7_match_workaround", workaround, expected_exit=7)


if __name__ == "__main__":
    unittest.main()

"""Regression tests for Kiln Batch 7 Lane 2 (FR-705 tuple-field call, FR-697 E0100 module-alias hint)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agni_tool import unittest_agni


EXE = ".exe" if os.name == "nt" else ""
COMPILER = unittest_agni()


class KilnBatch7CallsTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch7-calls-")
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

    def _build_and_run(self, src: Path, mode: str = "debug", expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
        exe = self.tmp / f"{src.stem}-{mode}{EXE}"
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
        if mode == "release":
            args.append("--release")
        build = self._run(args)
        self.assertEqual(build.returncode, 0, msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}")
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
        self.assertEqual(run.returncode, expect_exit, msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
        return run

    # --- FR-705: Tuple-field calls ---

    def test_fr705_exact_repro_debug_and_release(self) -> None:
        src = self._write(
            "fr705_repro.agni",
            """module main;
fn double(value: i32): i32 { return value * 2; }
fn main(): i32 {
    let pair: (i32, fn(i32): i32) = (1, double);
    return if (pair.1(2) == 4) { 0 } else { 1 };
}
""",
        )
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self._build_and_run(src, mode=mode, expect_exit=0)

    def test_fr705_nested_autoderef_closures_and_generics(self) -> None:
        src = self._write(
            "fr705_variants.agni",
            """module main;
fn add_one(x: i32): i32 { return x + 1; }
fn triple(x: i32): i32 { return x * 3; }

fn make_pair<T>(tag: T, f: fn(i32): i32): (T, fn(i32): i32) {
    return (move tag, f);
}

fn call_fn_ref(pair: (i32, &Fn(i32): i32), x: i32): i32 {
    return pair.1(x);
}

fn call_fn_mut(pair: (i32, &mut FnMut(i32): i32), x: i32): i32 {
    return pair.1(x);
}

fn main(): i32 {
    let nested: (i32, (fn(i32): i32, i32)) = (10, (triple, 20));
    let a = nested.1.0(3); // 9

    let pair: (i32, fn(i32): i32) = (1, add_one);
    let r = &pair;
    var mut_pair: (i32, fn(i32): i32) = (2, triple);
    let mr = &mut mut_pair;
    let b = r.1(4);  // 5
    let c = mr.1(2); // 6

    let gp = make_pair<i32>(7, triple);
    let d = gp.1(2); // 6
    let e = make_pair<i32>(8, add_one).1(3); // 4

    let base: i32 = 10;
    let cl = fn(x: i32): i32 { return x + base; };
    let cl_pair = (0, cl);
    let f = cl_pair.1(5); // 15

    let g = call_fn_ref((0, &cl), 2); // 12

    var acc: i32 = 1;
    var mcl = fn(x: i32): i32 { acc = acc + x; return acc; };
    let h = call_fn_mut((0, &mut mcl), 4); // 5

    // 9 + 5 + 6 + 6 + 4 + 15 + 12 + 5 = 62
    return if (a + b + c + d + e + f + g + h == 62) { 0 } else { 1 };
}
""",
        )
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self._build_and_run(src, mode=mode, expect_exit=0)

    def test_fr705_own_fn_tuple_field(self) -> None:
        src = self._write(
            "fr705_own_fn.agni",
            """module main;
fn make_owned(base: i32): own Fn(i32): i32 {
    return new fn [move base](x: i32): i32 => x + base;
}

fn main(): i32 {
    let pair: (i32, own Fn(i32): i32) = (1, make_owned(10));
    let out = pair.1(5);
    return if (out == 15) { 0 } else { 1 };
}
""",
        )
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self._build_and_run(src, mode=mode, expect_exit=0)

    def test_fr705_negative_cases_and_c_fn_ptr(self) -> None:
        head = """module main;
export C fn c_double(x: c_int): c_int { return x * 2; }
fn inc(x: i32): i32 { return x + 1; }
"""
        cases = (
            (
                "non_callable_i32",
                "let pair: (i32, fn(i32): i32) = (1, inc); let x = pair.0(2);",
                "E0102",
                "tuple field '0' is not callable: its type is i32, not a function pointer",
            ),
            (
                "optional_fn_ptr",
                "let opt_fn: (fn(i32): i32)? = null; let x = (1, opt_fn).1(2);",
                "E0102",
                "unwrap it first",
            ),
            (
                "out_of_range",
                "let pair: (i32, fn(i32): i32) = (1, inc); let x = pair.5(2);",
                "E0100",
                "has no field '5'",
            ),
            (
                "c_fn_ptr_outside_unsafe",
                "let pair: (i32, extern C fn(c_int): c_int) = (1, c_double); let x = pair.1(2);",
                "E0830",
                "unsafe",
            ),
        )
        for label, body, code, snippet in cases:
            with self.subTest(case=label):
                src = self._write(f"neg_{label}.agni", head + f"fn main() {{ {body} }}\n")
                res, data = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{label}: expected failure")
                diags = data.get("diagnostics", [])
                self.assertTrue(diags, msg=f"{label}: no diagnostics:\n{res.stdout}\n{res.stderr}")
                self.assertEqual(diags[0]["code"], code, msg=f"{label}: {diags}")
                self.assertIn(snippet, diags[0]["message"], msg=f"{label}: {diags}")

        ok_c = self._write(
            "fr705_c_fn_ptr_unsafe.agni",
            head
            + """fn main(): i32 {
    let pair: (i32, extern C fn(c_int): c_int) = (1, c_double);
    unsafe {
        return if (pair.1(3) == 6) { 0 } else { 1 };
    }
}
""",
        )
        self._build_and_run(ok_c, mode="debug", expect_exit=0)

    # --- FR-697: E0100 module-alias hint ---

    def test_fr697_e0100_same_name_module_hint(self) -> None:
        self._write(
            "reach.agni",
            """module reach;
pub fn reach(): i32 { return 7; }
""",
        )
        main = self._write(
            "main_reach.agni",
            """module main;
import reach;
fn main(): i32 { return reach(); }
""",
        )
        res, data = self._check_json(main)
        self.assertNotEqual(res.returncode, 0)
        diags = data.get("diagnostics", [])
        self.assertTrue(diags, msg=f"no diagnostics:\n{res.stdout}\n{res.stderr}")
        self.assertEqual(diags[0]["code"], "E0100", msg=diags)
        self.assertIn("reach::reach", diags[0]["message"], msg=diags)
        self.assertIn("imported module", diags[0]["message"], msg=diags)

    def test_fr697_e0100_other_fn_module_hint(self) -> None:
        self._write(
            "util.agni",
            """module util;
pub fn helper(): i32 { return 1; }
""",
        )
        main = self._write(
            "main_util.agni",
            """module main;
import util;
fn main(): i32 { return util(); }
""",
        )
        res, data = self._check_json(main)
        self.assertNotEqual(res.returncode, 0)
        diags = data.get("diagnostics", [])
        self.assertTrue(diags, msg=f"no diagnostics:\n{res.stdout}\n{res.stderr}")
        self.assertEqual(diags[0]["code"], "E0100", msg=diags)
        self.assertIn("imported module", diags[0]["message"], msg=diags)
        self.assertIn("util::", diags[0]["message"], msg=diags)

    def test_fr697_method_call_matching_module_alias_no_hint(self) -> None:
        self._write(
            "reach_mod/reach.agni",
            """module reach;
pub fn reach(): i32 { return 7; }
""",
        )
        main = self._write(
            "reach_mod/main_method.agni",
            """module main;
import reach;
struct S { v: i32; }
fn main(): i32 {
    let x = S { v: 1 };
    return x.reach();
}
""",
        )
        res, data = self._check_json(main)
        self.assertNotEqual(res.returncode, 0)
        diags = data.get("diagnostics", [])
        self.assertTrue(diags, msg=f"no diagnostics:\n{res.stdout}\n{res.stderr}")
        self.assertEqual(diags[0]["code"], "E0100", msg=diags)
        self.assertNotIn("imported module", diags[0]["message"], msg=diags)


if __name__ == "__main__":
    unittest.main()

"""Tests for L7.10 Part 1: callable hygiene lints (W0934 stricter bound, W0935 redundant ref on Fn)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
sys.path.insert(0, str(TESTS))  # CTest runs with isolated Python (-I).
from schema_check import validate

SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None, env_var: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    if env_var and os.environ.get(env_var):
        return Path(os.environ[env_var]).resolve()
    for cand in (
        ROOT / "build-release" / f"{name}{EXE}",
        ROOT / "build" / f"{name}{EXE}",
        ROOT / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError(f"{name} binary not found")


CLYNX_EXE = find_bin(
    "clynx",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
    "CLYNX_CLI",
)
CLYNXC_EXE = find_bin(
    "clynxc",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
    "CLYNX_COMPILER",
)
WORK_ROOT = (
    Path(sys.argv.pop(1)).resolve()
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
    else None
)


def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=180):
    merged = dict(os.environ)
    merged["CLYNX_DAEMON"] = "off"
    merged["CLYNX_COLOR"] = "never"
    merged.setdefault("CLYNX_STD_CACHE", str((cwd or ROOT) / ".std-cache"))
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if expected is not None and proc.returncode != expected:
        raise AssertionError(
            f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


class L710CallableHygieneTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        self._tmp = tempfile.TemporaryDirectory(
            prefix="l7-10-", dir=str(WORK_ROOT) if WORK_ROOT else None
        )
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def check_12(self, name: str, source: str):
        p = self.tmp / f"{name}.cx"
        p.write_text(source, encoding="utf-8")
        res = run_cmd(
            CLYNXC_EXE,
            "check",
            p,
            "--lint",
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
            cwd=self.tmp,
        )
        report = json.loads(res.stdout)
        validate(report, SCHEMA_1_2)
        return report["diagnostics"]

    def test_excess_callable_bound_positive_and_negative_cases(self):
        src = (
            "module main;\n"
            "struct Box { val: i32; }\n"
            "fn call_fn_once<F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
            "    return f(x);\n"
            "}\n"
            "fn call_mut_once<F: FnMut(i32): i32>(var f: F, x: i32): i32 {\n"
            "    return f(x);\n"
            "}\n"
            "fn branch_once<F: Fn(i32): i32>(cond: bool, f: F): i32 {\n"
            "    if (cond) { return f(1); }\n"
            "    return f(2);\n"
            "}\n"
            "fn loop_var_fn<F: Fn(i32): i32>(var f: F, n: i32): i32 {\n"
            "    var s = 0;\n"
            "    for (i in 0..n) { s += f(i); }\n"
            "    return s;\n"
            "}\n"
            "fn mut_ref_twice<F: Fn(i32): i32>(f: &mut F): i32 {\n"
            "    return f(1) + f(2);\n"
            "}\n"
            "fn sugar_once(f: Fn(i32): i32): i32 {\n"
            "    return f(5);\n"
            "}\n"
            "fn seq_nonvar_fn<F: Fn(i32): i32>(f: F): i32 {\n"
            "    return f(1) + f(2);\n"
            "}\n"
            "fn match_guard_multi<F: Fn(i32): i32>(var f: F, k: i32): i32 {\n"
            "    match k {\n"
            "        1 if f(1) > 10 => { return 10; },\n"
            "        2 if f(2) > 20 => { return 20; },\n"
            "        _ => { return 0; },\n"
            "    }\n"
            "}\n"
            "fn match_guard_fallthrough<F: Fn(i32): i32>(var f: F, k: i32): i32 {\n"
            "    match k {\n"
            "        1 if f(1) > 10 => { return 10; },\n"
            "        _ => { return f(2); },\n"
            "    }\n"
            "}\n"
            "fn match_arms_once<F: Fn(i32): i32>(f: F, k: i32): i32 {\n"
            "    match k {\n"
            "        1 => { return f(1); },\n"
            "        _ => { return f(2); },\n"
            "    }\n"
            "}\n"
            "fn ok_once<F: FnOnce(i32): i32>(f: F): i32 {\n"
            "    return f(1);\n"
            "}\n"
            "fn ok_mut_ref_once<F: FnMut(i32): i32>(f: &mut F): i32 {\n"
            "    return f(1);\n"
            "}\n"
            "fn ok_shared_ref<F: Fn(i32): i32>(f: &F): i32 {\n"
            "    return f(1);\n"
            "}\n"
            "fn ok_share_bound<F: Fn(i32): i32 + Share>(f: F): i32 {\n"
            "    return f(1);\n"
            "}\n"
            "fn helper_shared<F: Fn(i32): i32>(f: &F): i32 {\n"
            "    return f(2);\n"
            "}\n"
            "fn ok_aliased_shared<F: Fn(i32): i32>(f: F): i32 {\n"
            "    return helper_shared(&f);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var cb1 = fn(x: i32): i32 => x + 1;\n"
            "    var cb2 = fn(x: i32): i32 => x + 2;\n"
            "    let a = call_fn_once(cb1, 1) + call_fn_once(cb2, 2);\n"
            "    let b = call_mut_once(cb1, 1) + branch_once(true, cb1) + loop_var_fn(cb1, 3);\n"
            "    let c = mut_ref_twice(&mut cb1) + sugar_once(cb1) + seq_nonvar_fn(cb1)\n"
            "        + match_guard_multi(cb1, 1) + match_guard_fallthrough(cb1, 1) + match_arms_once(cb1, 1);\n"
            "    let d = ok_once(cb1) + ok_mut_ref_once(&mut cb1) + ok_shared_ref(&cb1)\n"
            "        + ok_share_bound(cb1) + ok_aliased_shared(cb1);\n"
            "    let bx = Box { val: a + b + c + d };\n"
            "    return bx.val;\n"
            "}\n"
        )
        diags = self.check_12("excess", src)
        w934 = [d for d in diags if d["code"] == "W0934"]
        lines = sorted(d["primary_span"]["start_line"] for d in w934)
        # Positive sites only:
        # line 3: call_fn_once (Fn -> FnOnce, has fix)
        # line 6: call_mut_once (FnMut -> FnOnce, has fix)
        # line 9: branch_once (Fn -> FnOnce, has fix)
        # line 13: loop_var_fn (Fn -> FnMut, has fix)
        # line 18: mut_ref_twice (Fn -> FnMut, has fix)
        # line 21: sugar_once (Fn -> FnOnce, has fix)
        # line 24: seq_nonvar_fn (Fn -> FnMut, advisory note only - no unsafe single-token fix)
        # line 27: match_guard_multi (accumulated guard calls -> FnMut, has fix)
        # line 34: match_guard_fallthrough (prior guard + arm body -> FnMut, has fix)
        # line 40: match_arms_once (disjoint unguarded arms -> FnOnce, has fix)
        self.assertEqual(lines, [3, 6, 9, 13, 18, 21, 24, 27, 34, 40], msg=json.dumps(w934, indent=2))
        by_line = {d["primary_span"]["start_line"]: d for d in w934}
        for d in w934:
            self.assertEqual(d["rule"], "callable.stricter-bound")
            self.assertEqual(d["kind"], "proven")
        self.assertEqual(by_line[3]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
        self.assertEqual(by_line[6]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
        self.assertEqual(by_line[9]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
        self.assertEqual(by_line[13]["fixes"][0]["edits"][0]["replacement"], "FnMut")
        self.assertEqual(by_line[18]["fixes"][0]["edits"][0]["replacement"], "FnMut")
        self.assertEqual(by_line[21]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
        self.assertEqual(by_line[24]["fixes"], [])
        self.assertIn("var f", by_line[24]["notes"][0])
        self.assertEqual(by_line[27]["fixes"][0]["edits"][0]["replacement"], "FnMut")
        self.assertEqual(by_line[34]["fixes"][0]["edits"][0]["replacement"], "FnMut")
        self.assertEqual(by_line[40]["fixes"][0]["edits"][0]["replacement"], "FnOnce")

    def test_redundant_ref_on_fn_bounds_keeps_required_transfer_and_non_fn_ref(self):
        src = (
            "module main;\n"
            "ref struct BoxedRef<ref T> { f: T; }\n"
            "ref enum EitherFn<ref T> { Ready { f: T }, Empty }\n"
            "struct Runner { bias: i32; }\n"
            "fn Runner.invoke<ref F: Fn(): i32>(self: &Self, f: F): i32 {\n"
            "    return self.bias + f();\n"
            "}\n"
            "fn bad_ref<ref F: Fn(i32): i32>(f: F): i32 {\n"
            "    return f(3);\n"
            "}\n"
            "fn ok_transfer_ref<ref F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
            "    return f();\n"
            "}\n"
            "fn ok_plain_ref<ref T>(x: T): T {\n"
            "    return x;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let r = Runner { bias: 1 };\n"
            "    let cb0 = fn(): i32 => 4;\n"
            "    let cb1 = fn(x: i32): i32 => x + 1;\n"
            "    let k = 9;\n"
            "    let w = BoxedRef<&i32> { f: &k };\n"
            "    let e = EitherFn<&i32>.Empty;\n"
            "    discard move e;\n"
            "    let ptr = ok_plain_ref<&i32>(&k);\n"
            "    return *ptr + *w.f + r.invoke(cb0) + bad_ref(cb1) + ok_transfer_ref(cb0);\n"
            "}\n"
        )
        diags = self.check_12("red_ref", src)
        w935 = [d for d in diags if d["code"] == "W0935"]
        lines = sorted(d["primary_span"]["start_line"] for d in w935)
        # Positive: lines 5 (Runner.invoke), 8 (bad_ref) — function/method generics only.
        # Negative: lines 2/3 (struct/enum generics must NOT be flagged),
        #           line 11 (ok_transfer_ref needs ref because + Transfer cancels implied ref),
        #           line 14 (ok_plain_ref has no Fn bound).
        self.assertEqual(lines, [5, 8], msg=json.dumps(w935, indent=2))
        for d in w935:
            self.assertEqual(d["rule"], "callable.redundant-ref")
            self.assertEqual(d["kind"], "proven")
            self.assertEqual(len(d["fixes"]), 1)
            self.assertEqual(d["fixes"][0]["applicability"], "machine_applicable")
            self.assertEqual(d["fixes"][0]["edits"][0]["replacement"], "")

    def test_clynx_fix_applies_both_hygiene_fixes_cleanly(self):
        app = self.tmp / "hygiene_app"
        run_cmd(CLYNX_EXE, "new", app, "--offline", cwd=self.tmp)
        manifest = app / "clynx.toml"
        main_cx = app / "src" / "main.cx"
        initial = (
            "module main;\n"
            "fn apply_once<ref F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
            "    return f(x);\n"
            "}\n"
            "fn apply_loop<ref F: Fn(i32): i32>(var f: F, n: i32): i32 {\n"
            "    var s = 0;\n"
            "    for (i in 0..n) { s += f(i); }\n"
            "    return s;\n"
            "}\n"
            "fn keep_transfer<ref F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
            "    return f();\n"
            "}\n"
            "fn keep_shared<F: Fn(i32): i32>(f: &F): i32 {\n"
            "    return f(2);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var cb = fn(x: i32): i32 => x + 1;\n"
            "    let cb0 = fn(): i32 => 5;\n"
            "    return apply_once(cb, 1) + apply_loop(cb, 3) + keep_transfer(cb0) + keep_shared(&cb);\n"
            "}\n"
        )
        main_cx.write_text(initial, encoding="utf-8")

        applied = json.loads(
            run_cmd(
                CLYNX_EXE,
                "fix",
                "--migrate",
                "all",
                "--apply",
                "--manifest-path",
                manifest,
                "--offline",
                "--format",
                "json",
                cwd=self.tmp,
            ).stdout
        )
        self.assertFalse(applied["dry_run"])
        self.assertTrue(applied["verified_empty_second_diff"])
        self.assertEqual(applied["applied_fixes"], 4)

        expected = (
            "module main;\n"
            "fn apply_once<F: FnOnce(i32): i32>(f: F, x: i32): i32 {\n"
            "    return f(x);\n"
            "}\n"
            "fn apply_loop<F: FnMut(i32): i32>(var f: F, n: i32): i32 {\n"
            "    var s = 0;\n"
            "    for (i in 0..n) { s += f(i); }\n"
            "    return s;\n"
            "}\n"
            "fn keep_transfer<ref F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
            "    return f();\n"
            "}\n"
            "fn keep_shared<F: Fn(i32): i32>(f: &F): i32 {\n"
            "    return f(2);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var cb = fn(x: i32): i32 => x + 1;\n"
            "    let cb0 = fn(): i32 => 5;\n"
            "    return apply_once(cb, 1) + apply_loop(cb, 3) + keep_transfer(cb0) + keep_shared(&cb);\n"
            "}\n"
        )
        self.assertEqual(main_cx.read_text(encoding="utf-8"), expected)

        recheck = json.loads(
            run_cmd(
                CLYNXC_EXE,
                "check",
                main_cx,
                "--lint",
                "--deny-warnings",
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                cwd=self.tmp,
            ).stdout
        )
        self.assertEqual(recheck["diagnostics"], [])

    def test_std_iter_and_collections_clean_under_w0935(self):
        for rel in ("stdlib/std/iter.cx", "stdlib/std/collection/array_list.cx"):
            with self.subTest(std_file=rel):
                res = run_cmd(
                    CLYNXC_EXE,
                    "check",
                    ROOT / rel,
                    "--lint",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                    cwd=self.tmp,
                )
                report = json.loads(res.stdout)
                validate(report, SCHEMA_1_2)
                w935 = [d for d in report["diagnostics"] if d["code"] == "W0935"]
                self.assertEqual(w935, [], json.dumps(w935, indent=2))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

"""Tests for L-OWN.7 Part 2: union default for >= 2 borrowed inputs and caller diagnostics."""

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
from schema_check import validate  # noqa: E402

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


CLYNXC = find_bin(
    "clynxc",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
    "CLYNX_COMPILER",
)
WORK_ROOT = (
    Path(sys.argv.pop(1)).resolve()
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
    else None
)


class LOwn7UnionDefaultTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        self._tmp = tempfile.TemporaryDirectory(
            prefix="l-own-7-union-", dir=str(WORK_ROOT) if WORK_ROOT else None
        )
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def check_json(self, name: str, source: str, expected_rc: int = 0) -> dict:
        path = self.tmp / f"{name}.cx"
        path.write_text(source, encoding="utf-8")
        proc = subprocess.run(
            [str(CLYNXC), "check", str(path), "--format", "json", "--diagnostics-version", "1.2"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=60,
        )
        self.assertEqual(
            proc.returncode,
            expected_rc,
            f"{name}: rc={proc.returncode} (expected {expected_rc})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        report = json.loads(proc.stdout)
        validate(report, SCHEMA_1_2, SCHEMA_1_2)
        return report

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.tmp / f"{name}.cx"
        exe = self.tmp / f"{name}{EXE}"
        src.write_text(source, encoding="utf-8")
        build = subprocess.run(
            [str(CLYNXC), "build", str(src), "-o", str(exe)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )
        self.assertEqual(
            build.returncode,
            0,
            f"build {name} failed:\nSTDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}",
        )
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual(
            run.returncode,
            expected_exit,
            f"run {name} exited {run.returncode} (expected {expected_exit})\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
        )

    def test_p10_union_default_and_narrowing_runtime(self):
        source = """module p10_union;

ref struct RefErr { msg: &i32; }
struct BoxPair { value: i32; }
struct Tag { code: i32; }

fn pick(a: &i32, b: &i32, flag: bool): &i32 {
    if (flag) { return a; }
    return b;
}

fn pick_narrow(a: &i32, b: &i32): &i32 from b {
    return b;
}

fn pick_mut(a: &i32, b: &mut i32): &mut i32 {
    discard a;
    return b;
}

fn fail_ref(x: &i32): i32 fails RefErr from x {
    return err(RefErr { msg: x });
}

fn try_union(a: &i32, b: &i32, branch: i32): i32 fails RefErr {
    if (branch == 1) {
        let v = try fail_ref(a);
        return ok(v);
    }
    if (branch == 2) {
        let v = try fail_ref(b);
        return ok(v);
    }
    return ok(*a + *b);
}

fn try_narrow(a: &i32, b: &i32, fail_on_b: bool): i32 fails RefErr from b {
    if (fail_on_b) {
        let v = try fail_ref(b);
        return ok(v);
    }
    return ok(*a + *b);
}

fn BoxPair.keep_self(self: &Self, other: &i32): &i32 {
    discard other;
    return &self.value;
}

fn Tag.pick_non_borrowed_self(self: Self, a: &i32, b: &i32, flag: bool): &i32 {
    discard self;
    if (flag) { return a; }
    return b;
}

fn main(): i32 {
    var x = 10;
    var y = 32;
    let r1 = pick(&x, &y, true);
    let r2 = pick(&x, &y, false);
    if (*r1 + *r2 != 42) { return 1; }

    // Narrowing `from b` releases `a` while the returned reference lives.
    let rn = pick_narrow(&x, &y);
    x = 100;
    if (*rn != 32 || x != 100) { return 2; }

    var m = 20;
    let rm = pick_mut(&x, &mut m);
    *rm += 22;
    if (m != 42) { return 3; }

    // Result / `?` union default keeps both `a` and `b` allowed as error origins, and `from b` releases `a`.
    var p = 7;
    var q = 9;
    let t1 = match try_union(&p, &q, 1) { ok(v) => v, err(e) => *e.msg, };
    let t2 = match try_union(&p, &q, 2) { ok(v) => v, err(e) => *e.msg, };
    let res_n = try_narrow(&p, &q, true);
    p = 11;
    let t3 = match res_n { ok(v) => v, err(e) => *e.msg, };
    if (t1 != 7 || t2 != 9 || t3 != 9 || p != 11) { return 4; }

    // Receiver method with borrowed `self` still defaults to `self`, releasing `other`.
    let bp = BoxPair { value: 15 };
    var other = 5;
    let bs = bp.keep_self(&other);
    other = 8;
    if (*bs + other != 23) { return 5; }

    // Receiver method whose `self` has no borrows defaults to union of borrowed args.
    let tag = Tag { code: 0 };
    if (*tag.pick_non_borrowed_self(&p, &other, false) != 8) { return 6; }

    // Multi-input closures with explicit borrowed result type or contextual callable type default to union.
    let k = 1;
    let cls = fn(u: &i32, v: &i32): &i32 => if k == 1 { u } else { v };
    if (*cls(&p, &other) != 11) { return 7; }

    return 42;
}
"""
        self.build_and_run("p10_union", source, expected_exit=42)

    def test_caller_conflict_diagnostic_and_narrowing_note(self):
        # Conflict on first borrowed arg `a` suggests `from b`.
        report_a = self.check_json(
            "conflict_a",
            "module t;\n"
            "fn pick(a: &i32, b: &i32, flag: bool): &i32 {\n"
            "  if (flag) { return a; }\n"
            "  return b;\n"
            "}\n"
            "fn main() {\n"
            "  var x = 1;\n"
            "  var y = 2;\n"
            "  let r = pick(&x, &y, true);\n"
            "  x = 3;\n"
            "  discard r;\n"
            "}\n",
            expected_rc=1,
        )
        d, = report_a["diagnostics"]
        self.assertEqual(d["code"], "E0202")
        notes = " ".join(d["notes"])
        self.assertIn("result may borrow 'a' and 'b' (default: every borrowed input); write `from b` on `pick` to narrow", notes)
        self.assertTrue(any(o["role"] == "contract" for o in d["origin"]))

        # Conflict on second borrowed arg `b` suggests `from a`.
        report_b = self.check_json(
            "conflict_b",
            "module t;\n"
            "fn pick(a: &i32, b: &i32, flag: bool): &i32 {\n"
            "  if (flag) { return a; }\n"
            "  return b;\n"
            "}\n"
            "fn main() {\n"
            "  var x = 1;\n"
            "  var y = 2;\n"
            "  let r = pick(&x, &y, true);\n"
            "  y = 4;\n"
            "  discard r;\n"
            "}\n",
            expected_rc=1,
        )
        d2, = report_b["diagnostics"]
        self.assertEqual(d2["code"], "E0202")
        self.assertIn("result may borrow 'a' and 'b' (default: every borrowed input); write `from a` on `pick` to narrow", " ".join(d2["notes"]))

        # Three borrowed inputs suggest `from b, c` when `a` conflicts.
        report_3 = self.check_json(
            "conflict_3",
            "module t;\n"
            "fn pick3(a: &i32, b: &i32, c: &i32, k: i32): &i32 {\n"
            "  if (k == 0) { return a; }\n"
            "  if (k == 1) { return b; }\n"
            "  return c;\n"
            "}\n"
            "fn main() {\n"
            "  var x = 1; var y = 2; var z = 3;\n"
            "  let r = pick3(&x, &y, &z, 0);\n"
            "  x = 9;\n"
            "  discard r;\n"
            "}\n",
            expected_rc=1,
        )
        d3, = report_3["diagnostics"]
        self.assertEqual(d3["code"], "E0202")
        self.assertIn("result may borrow 'a', 'b' and 'c' (default: every borrowed input); write `from b, c` on `pick3` to narrow", " ".join(d3["notes"]))

        # Defaulted `fails` Result keeps both inputs borrowed in caller and emits narrowing note.
        report_try = self.check_json(
            "conflict_try_caller",
            "module t;\n"
            "ref struct RefErr { msg: &i32; }\n"
            "fn fail_ref(x: &i32): i32 fails RefErr from x { return err(RefErr { msg: x }); }\n"
            "fn try_union(a: &i32, b: &i32): i32 fails RefErr {\n"
            "  let v = try fail_ref(a);\n"
            "  return ok(v + *b);\n"
            "}\n"
            "fn main() {\n"
            "  var x = 1; var y = 2;\n"
            "  let res = try_union(&x, &y);\n"
            "  y = 5;\n"
            "  match res { ok(_) => {}, err(_) => {}, }\n"
            "}\n",
            expected_rc=1,
        )
        dt, = report_try["diagnostics"]
        self.assertEqual(dt["code"], "E0202")
        self.assertIn("result may borrow 'a' and 'b' (default: every borrowed input); write `from a` on `try_union` to narrow", " ".join(dt["notes"]))

    def test_false_narrowing_local_escape_and_receiver_rejections(self):
        cases = [
            (
                "false_narrow_return",
                "module t; fn bad(a: &i32, b: &i32): &i32 from a { return b; } fn main() {}\n",
                "E0204",
            ),
            (
                "false_narrow_try",
                "module t;\n"
                "ref struct RefErr { msg: &i32; }\n"
                "fn fail_ref(x: &i32): i32 fails RefErr from x { return err(RefErr { msg: x }); }\n"
                "fn bad(a: &i32, b: &i32): i32 fails RefErr from a {\n"
                "  let v = try fail_ref(b);\n"
                "  return ok(v);\n"
                "}\nfn main() {}\n",
                "E0204",
            ),
            (
                "union_local_escape_return",
                "module t; fn bad(a: &i32, b: &i32): &i32 { discard a; discard b; let loc = 1; return &loc; } fn main() {}\n",
                "E0204",
            ),
            (
                "union_local_escape_try",
                "module t;\n"
                "ref struct RefErr { msg: &i32; }\n"
                "fn fail_ref(x: &i32): i32 fails RefErr from x { return err(RefErr { msg: x }); }\n"
                "fn bad(a: &i32, b: &i32): i32 fails RefErr {\n"
                "  discard a; discard b; let loc = 1;\n"
                "  let v = try fail_ref(&loc);\n"
                "  return ok(v);\n"
                "}\nfn main() {}\n",
                "E0204",
            ),
            (
                "receiver_still_defaults_to_self",
                "module t;\n"
                "struct S { x: i32; }\n"
                "fn S.bad(self: &Self, other: &i32): &i32 { return other; }\n"
                "fn main() {}\n",
                "E0204",
            ),
            (
                "closure_union_and_false_narrow",
                "module t; fn main() { let k = 1; let f = fn(x: &i32, y: &i32): &i32 from x => if k == 1 { y } else { y }; discard f; }\n",
                "E0204",
            ),
            (
                "union_mut_without_exclusive_input",
                "module t; fn bad(a: &i32, b: &i32): &mut i32 { discard a; discard b; return bad(a, b); } fn main() {}\n",
                "E0204",
            ),
        ]
        for name, src, code in cases:
            with self.subTest(name=name):
                report = self.check_json(name, src, expected_rc=1)
                self.assertIn(code, [d["code"] for d in report["diagnostics"]], report)

    def test_interface_requirement_and_closure_union_borrow_live(self):
        report_ctx_cls = self.check_json(
            "contextual_closure_union",
            "module t;\n"
            "fn apply<F: Fn(&i32, &i32): &i32>(f: F): i32 {\n"
            "  var x = 10; var y = 20;\n"
            "  let r = f(&x, &y);\n"
            "  return *r;\n"
            "}\n"
            "fn main(): i32 { let k = 1; return apply(fn(x: &i32, y: &i32) => if k == 1 { x } else { y }); }\n",
            expected_rc=0,
        )
        self.assertEqual(report_ctx_cls["diagnostics"], [])

        report_cls = self.check_json(
            "closure_keeps_both_borrowed",
            "module t;\n"
            "fn main() {\n"
            "  var x = 1; var y = 2; let k = 1;\n"
            "  let cls = fn(a: &i32, b: &i32): &i32 => if k == 1 { a } else { a };\n"
            "  let r = cls(&x, &y);\n"
            "  y = 4;\n"
            "  discard r;\n"
            "}\n",
            expected_rc=1,
        )
        self.assertEqual([d["code"] for d in report_cls["diagnostics"]], ["E0202"])

        report_iface = self.check_json(
            "interface_requirement_union",
            "module t;\n"
            "interface Picker {\n"
            "  fn choose(self: Self, a: &i32, b: &i32): &i32;\n"
            "}\n"
            "struct Impl impl Picker {}\n"
            "fn Impl.choose(self: Self, a: &i32, b: &i32): &i32 { discard self; discard a; return b; }\n"
            "fn call_it<P: Picker>(p: P): i32 {\n"
            "  var x = 1; var y = 2;\n"
            "  let r = (move p).choose(&x, &y);\n"
            "  x = 5;\n"
            "  return *r;\n"
            "}\n"
            "fn main(): i32 { return call_it<Impl>(Impl {}); }\n",
            expected_rc=1,
        )
        self.assertEqual([d["code"] for d in report_iface["diagnostics"]], ["E0202"])


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

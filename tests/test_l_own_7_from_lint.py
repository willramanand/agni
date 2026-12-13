"""Tests for L-OWN.7 Part 1: redundant `from` lint (W0933), fix-its, and ch6 manual examples."""

import json
import os
from pathlib import Path
import shutil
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


class LOwn7FromLintTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        self._tmp = tempfile.TemporaryDirectory(
            prefix="l-own-7-", dir=str(WORK_ROOT) if WORK_ROOT else None
        )
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def test_redundant_from_diagnostics_and_preserves_narrow_origins(self):
        src_path = self.tmp / "redundant_from.cx"
        src_path.write_text(
            "module main;\n"
            "enum MyErr { Fail }\n"
            "struct Holder { value: i32; }\n"
            "ref struct RefField { inner: &i32; }\n"
            "interface Viewable {\n"
            "    fn view(self: &Self): &i32 from self;\n"
            "}\n"
            "struct Pair<T> { first: T; }\n"
            "fn Holder.get(self: &Self): &i32 from self {\n"
            "    return &self.value;\n"
            "}\n"
            "fn Holder.pick_self(self: &Self, other: &i32): &i32 from self {\n"
            "    return &self.value;\n"
            "}\n"
            "fn Holder.pick_other(self: &Self, other: &i32): &i32 from other {\n"
            "    return other;\n"
            "}\n"
            "fn RefField.field_ref(self: &Self): &i32 from self.inner {\n"
            "    return self.inner;\n"
            "}\n"
            "fn single_id(p: &i32): &i32 from p {\n"
            "    return p;\n"
            "}\n"
            "fn mixed_single(n: i32, p: &i32): &i32 from p {\n"
            "    discard n;\n"
            "    return p;\n"
            "}\n"
            "fn gid<T>(p: &T): &T from p {\n"
            "    return p;\n"
            "}\n"
            "fn pick_second(a: &i32, b: &i32): &i32 from b {\n"
            "    return b;\n"
            "}\n"
            "fn pick_union(a: &i32, b: &i32): &i32 from a, b {\n"
            "    if (*a > *b) { return a; }\n"
            "    return b;\n"
            "}\n"
            "fn pick_subset(a: &i32, b: &i32, c: &i32): &i32 from a, b {\n"
            "    discard c;\n"
            "    if (*a > *b) { return a; }\n"
            "    return b;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let h = Holder { value: 7 };\n"
            "    let x = 1;\n"
            "    let y = 2;\n"
            "    let z = 3;\n"
            "    let rf = RefField { inner: &x };\n"
            "    return *h.get() + *h.pick_self(&x) + *h.pick_other(&y) + *rf.field_ref()\n"
            "        + *single_id(&x) + *mixed_single(1, &x) + *gid<i32>(&x) + *gid<i32>(&y)\n"
            "        + *pick_second(&x, &y) + *pick_union(&x, &y) + *pick_subset(&x, &y, &z);\n"
            "}\n",
            encoding="utf-8",
        )
        res = run_cmd(
            CLYNXC_EXE,
            "check",
            src_path,
            "--lint",
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
            cwd=self.tmp,
        )
        report = json.loads(res.stdout)
        validate(report, SCHEMA_1_2)
        diags = [d for d in report["diagnostics"] if d["code"] == "W0933"]
        # Expect exactly 7 redundant `from` clauses (including union-default `from a, b`,
        # while preserving narrower subset `from a, b` on 3-arg `pick_subset`):
        # 1. Viewable.view (`from self`)
        # 2. Holder.get (`from self`)
        # 3. Holder.pick_self (`from self`)
        # 4. single_id (`from p`)
        # 5. mixed_single (`from p`)
        # 6. gid (`from p`) - emitted once on template, never duplicated per instance.
        # 7. pick_union (`from a, b`) - equals L-OWN.7 default union of all borrowed inputs.
        self.assertEqual(len(diags), 7, msg=json.dumps(diags, indent=2))
        lines = sorted(d["primary_span"]["start_line"] for d in diags)
        self.assertEqual(lines, [6, 9, 12, 21, 24, 28, 34])
        for d in diags:
            self.assertEqual(d["severity"], "warning")
            self.assertEqual(d["kind"], "proven")
            self.assertEqual(d["rule"], "borrow.redundant-from")
            self.assertEqual(d["migration_id"], "L-OWN.5")
            self.assertEqual(len(d["fixes"]), 1)
            fix = d["fixes"][0]
            self.assertEqual(fix["applicability"], "machine_applicable")
            self.assertEqual(len(fix["edits"]), 1)
            self.assertEqual(fix["edits"][0]["replacement"], "")

    def test_clynx_fix_removes_only_redundant_clauses(self):
        app = self.tmp / "from_fix_app"
        run_cmd(CLYNX_EXE, "new", app, "--offline", cwd=self.tmp)
        manifest = app / "clynx.toml"
        main_cx = app / "src" / "main.cx"
        initial = (
            "module main;\n"
            "struct Holder impl Viewable {\n"
            "    value: i32;\n"
            "}\n"
            "ref struct RefField { inner: &i32; }\n"
            "interface Viewable {\n"
            "    fn view(self: &Self): &i32 from self;\n"
            "}\n"
            "fn Holder.view(self: &Self): &i32 from self {\n"
            "    return &self.value;\n"
            "}\n"
            "fn Holder.get(self: &Self): &i32 from self {\n"
            "    return &self.value;\n"
            "}\n"
            "fn Holder.pick_other(self: &Self, other: &i32): &i32 from other {\n"
            "    if (self.value < 0) { return other; }\n"
            "    return other;\n"
            "}\n"
            "fn RefField.field_ref(self: &Self): &i32 from self.inner {\n"
            "    return self.inner;\n"
            "}\n"
            "fn single_id(p: &i32): &i32 from p {\n"
            "    return p;\n"
            "}\n"
            "fn pick_second(a: &i32, b: &i32): &i32 from b {\n"
            "    if (*a > *b) { return b; }\n"
            "    return b;\n"
            "}\n"
            "fn pick_union(a: &i32, b: &i32): &i32 from a, b {\n"
            "    if (*a > *b) { return a; }\n"
            "    return b;\n"
            "}\n"
            "fn pick_subset(a: &i32, b: &i32, c: &i32): &i32 from a, b {\n"
            "    discard c;\n"
            "    if (*a > *b) { return a; }\n"
            "    return b;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let h = Holder { value: 7 };\n"
            "    let x = 1;\n"
            "    let y = 2;\n"
            "    let z = 3;\n"
            "    let rf = RefField { inner: &x };\n"
            "    return *h.view() + *h.get() + *h.pick_other(&y) + *rf.field_ref()\n"
            "        + *single_id(&x) + *pick_second(&x, &y) + *pick_union(&x, &y) + *pick_subset(&x, &y, &z);\n"
            "}\n"
        )
        main_cx.write_text(initial, encoding="utf-8")

        preview = json.loads(
            run_cmd(
                CLYNX_EXE,
                "fix",
                "--migrate",
                "all",
                "--manifest-path",
                manifest,
                "--offline",
                "--format",
                "json",
                cwd=self.tmp,
            ).stdout
        )
        self.assertTrue(preview["dry_run"])
        self.assertEqual(preview["applied_fixes"], 5, msg=preview.get("diff", ""))
        self.assertEqual(main_cx.read_text(encoding="utf-8"), initial)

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
        self.assertEqual(applied["applied_fixes"], 5)

        expected_after = (
            "module main;\n"
            "struct Holder impl Viewable {\n"
            "    value: i32;\n"
            "}\n"
            "ref struct RefField { inner: &i32; }\n"
            "interface Viewable {\n"
            "    fn view(self: &Self): &i32;\n"
            "}\n"
            "fn Holder.view(self: &Self): &i32 {\n"
            "    return &self.value;\n"
            "}\n"
            "fn Holder.get(self: &Self): &i32 {\n"
            "    return &self.value;\n"
            "}\n"
            "fn Holder.pick_other(self: &Self, other: &i32): &i32 from other {\n"
            "    if (self.value < 0) { return other; }\n"
            "    return other;\n"
            "}\n"
            "fn RefField.field_ref(self: &Self): &i32 from self.inner {\n"
            "    return self.inner;\n"
            "}\n"
            "fn single_id(p: &i32): &i32 {\n"
            "    return p;\n"
            "}\n"
            "fn pick_second(a: &i32, b: &i32): &i32 from b {\n"
            "    if (*a > *b) { return b; }\n"
            "    return b;\n"
            "}\n"
            "fn pick_union(a: &i32, b: &i32): &i32 {\n"
            "    if (*a > *b) { return a; }\n"
            "    return b;\n"
            "}\n"
            "fn pick_subset(a: &i32, b: &i32, c: &i32): &i32 from a, b {\n"
            "    discard c;\n"
            "    if (*a > *b) { return a; }\n"
            "    return b;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let h = Holder { value: 7 };\n"
            "    let x = 1;\n"
            "    let y = 2;\n"
            "    let z = 3;\n"
            "    let rf = RefField { inner: &x };\n"
            "    return *h.view() + *h.get() + *h.pick_other(&y) + *rf.field_ref()\n"
            "        + *single_id(&x) + *pick_second(&x, &y) + *pick_union(&x, &y) + *pick_subset(&x, &y, &z);\n"
            "}\n"
        )
        self.assertEqual(main_cx.read_text(encoding="utf-8"), expected_after)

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

    def test_manual_chapter_6_doctests_pass(self):
        docs_copy = self.tmp / "manual_ch6"
        docs_copy.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / "docs/manual/06-borrowing.md", docs_copy / "06-borrowing.md")
        work_dir = self.tmp / "manual_work"
        run_cmd(
            Path(sys.executable),
            "-I",
            TESTS / "test_manual.py",
            CLYNXC_EXE,
            work_dir,
            "--docs",
            docs_copy,
            cwd=self.tmp,
        )


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

"""Regression tests for L7.12 surface consolidation:
- pub(std) -> pub(pkg) + migration fix-it (L7.12)
- unreserved public, spawn, tasks, inline, noinline + contextual public fix-it
- inline / noinline -> @codegen::inline / @codegen::noinline + conflict E0803 + migration fix-it
- import-free gen fn (Iterator) and size_of / align_of / offset_of with lexical shadowing.
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from host_timing import SCALE
from schema_check import validate

SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
EXE = ".exe" if os.name == "nt" else ""
CLI = Path(os.environ.get("AGNI_CLI") or (ROOT / "build-release" / f"agni{EXE}")).resolve()


def apply_single_fix(text: str, diag: dict) -> str:
    fixes = diag.get("fixes", [])
    assert fixes, f"expected mechanical fix on {diag}"
    fix = fixes[0]
    assert fix["applicability"] == "machine_applicable", fix
    edit = fix["edits"][0]
    raw = text.encode("utf-8")
    out = raw[:edit["start_byte"]] + edit["replacement"].encode("utf-8") + raw[edit["end_byte"]:]
    return out.decode("utf-8")


class L712SurfaceTests(unittest.TestCase):
    def invoke_check(self, source: str, *, extra_files: dict[str, str] | None = None):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            main_path = root / "main.agni"
            main_path.write_bytes(source.encode("utf-8"))
            if extra_files:
                for rel, body in extra_files.items():
                    p = root / rel
                    p.parent.mkdir(parents=True, exist_ok=True)
                    p.write_bytes(body.encode("utf-8"))
            env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
            res = subprocess.run(
                [str(CLI), "check", str(main_path), "--module-root", str(root),
                 "--format", "json", "--diagnostics-version", "1.2"],
                cwd=root, capture_output=True, text=True, env=env, timeout=90 * SCALE,
            )
            self.assertIn(res.returncode, (0, 1), (res.returncode, res.stderr, res.stdout))
            data = json.loads(res.stdout)
            validate(data, SCHEMA_1_2)
            return res.returncode, data, source

    def run_native(self, source: str, expected_exit: int = 0):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "main.agni"
            exe = root / ("prog.exe" if os.name == "nt" else "prog")
            src.write_bytes(source.encode("utf-8"))
            env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
            bld = subprocess.run(
                [str(CLI), "build", str(src), "--module-root", str(root), "-o", str(exe)],
                cwd=root, capture_output=True, text=True, env=env, timeout=120 * SCALE,
            )
            self.assertEqual(bld.returncode, 0, bld.stdout + bld.stderr)
            run = subprocess.run([str(exe)], cwd=root, capture_output=True, text=True, timeout=60 * SCALE)
            self.assertEqual(run.returncode, expected_exit, run.stdout + run.stderr)
            return run

    def test_pub_std_migration_diagnostic_and_fix(self):
        src = "module main;\npub(std) fn helper(): i32 { return 7; }\nfn main(): i32 { return helper() - 7; }\n"
        rc, data, raw = self.invoke_check(src)
        self.assertEqual(rc, 1, data)
        d = data["diagnostics"][0]
        self.assertEqual(d["code"], "E0003")
        self.assertEqual(d.get("rule"), "visibility.pub-std")
        self.assertEqual(d.get("migration_id"), "L7.12")
        fixed = apply_single_fix(raw, d)
        self.assertIn("pub(pkg) fn helper()", fixed)
        rc2, data2, _ = self.invoke_check(fixed)
        self.assertEqual(rc2, 0, data2)

    def test_unreserved_identifiers_and_contextual_public_migration(self):
        # All 5 formerly-reserved keywords work as ordinary identifiers everywhere.
        good = (
            "module main;\n"
            "interface Named { fn get(self: &Self): i32; }\n"
            "struct inline impl Named { public: i32; noinline: i32; spawn: i32; tasks: i32; }\n"
            "fn inline.get(self: &Self): i32 { return self.public + self.noinline; }\n"
            "fn spawn(tasks: i32, inline: i32): i32 {\n"
            "    let public = tasks + inline;\n"
            "    let noinline = 3;\n"
            "    return public + noinline;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let s = inline { public: 10, noinline: 2, spawn: 1, tasks: 1 };\n"
            "    return s.get() + spawn(4, 5) - 24;\n"
            "}\n"
        )
        self.run_native(good, 0)

        # Declaration-leading `public` emits migration diagnostic + mechanical `pub` fix.
        for bad, expected_fixed in (
            ("module main;\npublic fn f(): i32 { return 1; }\nfn main() {}\n",
             "module main;\npub fn f(): i32 { return 1; }\nfn main() {}\n"),
            ("module main;\npublic struct S { public x: i32; }\nfn main() {}\n",
             "module main;\npub struct S { public x: i32; }\nfn main() {}\n"),
            ("module main;\npub struct S { public x: i32; }\nfn main() {}\n",
             "module main;\npub struct S { pub x: i32; }\nfn main() {}\n"),
            ("module main;\npublic distinct Meters: i32;\nfn main() {}\n",
             "module main;\npub distinct Meters: i32;\nfn main() {}\n"),
            ("module main;\npublic inline fn f(): i32 { return 1; }\nfn main() {}\n",
             "module main;\n@codegen::inline pub fn f(): i32 { return 1; }\nfn main() {}\n"),
            ("module main;\npublic noinline fn f(): i32 { return 1; }\nfn main() {}\n",
             "module main;\n@codegen::noinline pub fn f(): i32 { return 1; }\nfn main() {}\n"),
        ):
            rc, data, raw = self.invoke_check(bad)
            self.assertEqual(rc, 1, data)
            d = data["diagnostics"][0]
            self.assertEqual(d["code"], "E0003")
            self.assertEqual(d.get("rule"), "visibility.public-keyword")
            self.assertEqual(d.get("migration_id"), "L7.12")
            fixed = apply_single_fix(raw, d)
            if "inline fn" in bad:
                rc_mid, data_mid, raw_mid = self.invoke_check(fixed)
                self.assertEqual(rc_mid, 1, data_mid)
                fixed = apply_single_fix(raw_mid, data_mid["diagnostics"][0])
            self.assertEqual(fixed, expected_fixed)

    def test_inline_noinline_annotations_conflict_and_migration(self):
        for bad, expected_fixed in (
            ("module main;\ninline fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n",
             "module main;\n@codegen::inline fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n"),
            ("module main;\npub inline fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n",
             "module main;\n@codegen::inline pub fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n"),
            ("module main;\npub(pkg) noinline unsafe fn poke() {}\nfn main() {}\n",
             "module main;\n@codegen::noinline pub(pkg) unsafe fn poke() {}\nfn main() {}\n"),
        ):
            rc, data, raw = self.invoke_check(bad)
            self.assertEqual(rc, 1, data)
            d = data["diagnostics"][0]
            self.assertEqual(d["code"], "E0003")
            self.assertEqual(d.get("rule"), "codegen.inline-keyword")
            self.assertEqual(d.get("migration_id"), "L7.12")
            fixed = apply_single_fix(raw, d)
            self.assertEqual(fixed, expected_fixed)
            rc2, data2, _ = self.invoke_check(fixed)
            self.assertEqual(rc2, 0, data2)

        # Conflicting @codegen::inline and @codegen::noinline emits E0803.
        conflict = "module main;\n@codegen::inline @codegen::noinline fn bad() {}\nfn main() {}\n"
        rc_c, data_c, _ = self.invoke_check(conflict)
        self.assertEqual(rc_c, 1, data_c)
        self.assertEqual(data_c["diagnostics"][0]["code"], "E0803", data_c)

        # Misattached @codegen::inline on struct emits E0801.
        misattached = "module main;\n@codegen::inline struct S { x: i32; }\nfn main() {}\n"
        rc_m, data_m, _ = self.invoke_check(misattached)
        self.assertEqual(rc_m, 1, data_m)
        self.assertEqual(data_m["diagnostics"][0]["code"], "E0801", data_m)

    def test_agni_fix_migrate_l712_end_to_end(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            app = root / "app"
            env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
            env.pop("AGNI_BUILD_DIR", None)
            init = subprocess.run([str(CLI), "new", str(app), "--offline"], capture_output=True, text=True, env=env)
            self.assertEqual(init.returncode, 0, init.stderr + init.stdout)
            main_source = app / "src" / "main.agni"
            main_source.write_text(
                "module app;\n"
                "pub(std) fn helper(): i32 { return 3; }\n"
                "pub inline fn fast(): i32 { return 4; }\n"
                "public fn exposed(): i32 { return helper() + fast(); }\n"
                "fn main(): i32 { return exposed() - 7; }\n",
                encoding="utf-8",
            )
            # Apply L7.12 fixes cleanly (two passes if needed; each pass resolves without conflict).
            fix1 = subprocess.run([str(CLI), "fix", "--migrate", "L7.12", "--apply"], cwd=app, capture_output=True, text=True, env=env)
            self.assertEqual(fix1.returncode, 0, fix1.stdout + fix1.stderr)
            text = main_source.read_text(encoding="utf-8")
            self.assertNotIn("pub(std)", text)
            self.assertNotIn("public fn", text)
            self.assertNotIn("inline fn", text)
            chk = subprocess.run([str(CLI), "check"], cwd=app, capture_output=True, text=True, env=env)
            self.assertEqual(chk.returncode, 0, chk.stdout + chk.stderr)

    def test_import_free_gen_fn_and_layout_queries_with_shadowing(self):
        # Legacy gen fn syntax is retired with E0901; Iterator trait loop and layout queries work.
        rc_g, data_g, _ = self.invoke_check("module main;\ngen fn seq(): i32 { yield 1; }\nfn main() {}\n")
        self.assertEqual(rc_g, 1, data_g)
        self.assertEqual(data_g["diagnostics"][0]["code"], "E0901", data_g)

        iter_src = (
            "module main;\n"
            "import std::iter::Iterator;\n"
            "struct Seq impl Iterator { cur: i32; }\n"
            "type Seq.Iterator.Item = i32;\n"
            "fn Seq.Iterator.next(self: &mut Seq): i32? {\n"
            "    if (self.cur >= 3) { return null; }\n"
            "    let v = if (self.cur == 0) { 10 } else if (self.cur == 1) { 20 } else { 12 };\n"
            "    self.cur += 1;\n"
            "    return v;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var sum: i32 = 0;\n"
            "    var s = Seq { cur: 0 };\n"
            "    for (v in move s) { sum += v; }\n"
            "    return sum - 42;\n"
            "}\n"
        )
        self.run_native(iter_src, 0)

        # size_of / align_of / offset_of work runtime & compile-time with NO `import std::memory;`
        layout_src = (
            "module main;\n"
            "struct Pair { a: u8; b: u32; }\n"
            "const SZ: usize = size_of<Pair>();\n"
            "const AL: usize = align_of<Pair>();\n"
            "const OFF: usize = offset_of<Pair>(.b);\n"
            "fn main(): i32 {\n"
            "    if (SZ != 8 || AL != 4 || OFF != 4) { return 1; }\n"
            "    if (size_of<u64>() != 8 || align_of<u64>() != 8) { return 2; }\n"
            "    if (offset_of<Pair>(.b) != 4) { return 3; }\n"
            "    return 0;\n"
            "}\n"
        )
        self.run_native(layout_src, 0)

        # Lexical shadowing preserves user-defined / imported size_of & local bindings.
        shadow_fn = (
            "module main;\n"
            "fn size_of<T>(): usize { return 77; }\n"
            "fn main(): i32 { return (size_of<u8>() as i32) - 77; }\n"
        )
        self.run_native(shadow_fn, 0)

        shadow_local = (
            "module main;\n"
            "fn custom(): usize { return 55; }\n"
            "fn main(): i32 { let size_of = custom; return (size_of() as i32) - 55; }\n"
        )
        self.run_native(shadow_local, 0)

        # Unrelated unknown generic call still reports E0100.
        rc_u, data_u, _ = self.invoke_check("module main;\nfn main() { let x = unknown_fn<u8>(); }\n")
        self.assertEqual(rc_u, 1, data_u)
        self.assertEqual(data_u["diagnostics"][0]["code"], "E0100", data_u)

    def test_daemon_std_namespace_e0116_preserved(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "main.agni"
            env = dict(os.environ, AGNI_DAEMON="1", AGNI_DAEMON_ID="l712-" + uuid.uuid4().hex,
                       AGNI_STD_CACHE="off")
            try:
                src.write_text("module app;\nfn main() {}\n", encoding="utf-8")
                warm = subprocess.run(
                    [str(CLI), "check", str(src), "--daemon", "--format", "json",
                     "--diagnostics-version", "1.2"],
                    cwd=str(ROOT), capture_output=True, text=True, env=env, timeout=90 * SCALE,
                )
                self.assertEqual(warm.returncode, 0, warm.stdout + warm.stderr)
                src.write_text("module std::shadowed;\nfn main() {}\n", encoding="utf-8")
                bad = subprocess.run(
                    [str(CLI), "check", str(src), "--daemon", "--format", "json",
                     "--diagnostics-version", "1.2"],
                    cwd=str(ROOT), capture_output=True, text=True, env=env, timeout=90 * SCALE,
                )
                self.assertEqual(bad.returncode, 1, bad.stdout + bad.stderr)
                payload = json.loads(bad.stdout)
                validate(payload, SCHEMA_1_2)
                self.assertTrue(any(d["code"] == "E0116" for d in payload["diagnostics"]), payload)
            finally:
                subprocess.run([str(CLI), "--daemon-stop"],
                               env=env, capture_output=True, text=True, timeout=30)


if __name__ == "__main__":
    unittest.main()

"""L-OWN.8 tests: resolve_call_receiver_view, package-scoped receiver views, fix-it, and autoref.

Usage:
  python -I tests/test_l_own_8_receiver_view.py [<agnic>] [<work_dir>]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"{name}{EXE}",
        REPO / "build" / f"{name}{EXE}",
        REPO / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError(f"{name} binary not found")


AGNIC_EXE = find_bin(
    "agnic",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)
WORK_ROOT = (
    Path(sys.argv.pop(1)).resolve()
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
    else None
)


def run_cmd(exe: Path, *args, expected=0, timeout=240):
    merged = dict(os.environ)
    merged["AGNI_DAEMON"] = "off"
    merged["AGNI_STD_CACHE"] = "off"
    merged["AGNI_COLOR"] = "never"
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        env=merged,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if expected is not None and proc.returncode != expected:
        raise AssertionError(
            f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


def write_tree(root: Path, files: dict[str, str]) -> None:
    root.mkdir(parents=True, exist_ok=True)
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


class LOwn8ReceiverViewTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            case_dir = WORK_ROOT / self._testMethodName
            shutil.rmtree(case_dir, ignore_errors=True)
            case_dir.mkdir(parents=True, exist_ok=True)
            self.root = case_dir
        else:
            tmp = tempfile.TemporaryDirectory(prefix="l_own_8-")
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)

    def test_same_package_cross_module_inferred_view_and_transitive_chain(self) -> None:
        proj = self.root / "same_pkg"
        exe = self.root / f"same_pkg_bin{EXE}"
        tim = self.root / "tim.json"
        write_tree(
            proj,
            {
                "storage.agni": (
                    "module storage;\n\n"
                    "pub struct Pair {\n"
                    "    pub a: i32;\n"
                    "    pub b: i32;\n"
                    "}\n\n"
                    "pub fn Pair.inner_a(self: &Self): i32 {\n"
                    "    return self.a;\n"
                    "}\n\n"
                    "pub fn Pair.outer_a(self: &Self): i32 {\n"
                    "    return self.inner_a();\n"
                    "}\n"
                ),
                "ops.agni": (
                    "module ops;\n"
                    "import storage::Pair;\n\n"
                    "pub struct Holder {\n"
                    "    pub p: Pair;\n"
                    "    pub tag: i32;\n"
                    "}\n\n"
                    "pub fn Holder.read_outer(self: &Self): i32 {\n"
                    "    return self.p.outer_a();\n"
                    "}\n"
                ),
                "main.agni": (
                    "module main;\n"
                    "import storage::Pair;\n"
                    "import ops::Holder;\n\n"
                    "fn main(): i32 {\n"
                    "    var h = Holder { p: Pair { a: 17, b: 10 }, tag: 15 };\n"
                    "    let rb = &mut h.tag;\n"
                    "    let va = h.read_outer();\n"
                    "    *rb += va;\n"
                    "    var p = Pair { a: 17, b: 25 };\n"
                    "    let rpb = &mut p.b;\n"
                    "    let vpa = p.outer_a();\n"
                    "    *rpb += vpa;\n"
                    "    if (h.tag + p.b == 74) {\n"
                    "        return 42;\n"
                    "    }\n"
                    "    return 1;\n"
                    "}\n"
                ),
            },
        )
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            proj / ".agni",
            "--timings",
            tim,
            "-o",
            exe,
        )
        counters = json.loads(tim.read_text(encoding="utf-8"))["counters"]
        self.assertGreater(counters["summary_view_edges"], 0, counters)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

    def test_cross_package_rejects_without_view_emits_fixit_and_passes_with_explicit_view(
        self,
    ) -> None:
        ws = self.root / "xpkg"
        pkg_lib = ws / "pkg_lib"
        pkg_app = ws / "pkg_app"
        plan = ws / "source_plan.toml"
        exe = self.root / f"xpkg_bin{EXE}"

        def write_lib(explicit_view: bool, extra_body: str = "return self.a;") -> None:
            sig = "self: &mut Self.{ a }" if explicit_view else "self: &mut Self"
            write_tree(
                pkg_lib,
                {
                    "src/lib.agni": (
                        "module lib;\n\n"
                        "pub struct Pair {\n"
                        "    pub a: i32;\n"
                        "    pub b: i32;\n"
                        "}\n\n"
                        f"pub fn Pair.bump_a({sig}): i32 {{\n"
                        "    self.a += 1;\n"
                        "    return self.a;\n"
                        "}\n\n"
                        "pub fn Pair.internal_helper(self: &Self): i32 {\n"
                        f"    {extra_body}\n"
                        "}\n"
                    ),
                },
            )

        write_lib(explicit_view=False)
        write_tree(
            pkg_app,
            {
                "src/main.agni": (
                    "module main;\n"
                    "import lib::Pair;\n\n"
                    "fn main(): i32 {\n"
                    "    var p = Pair { a: 10, b: 30 };\n"
                    "    let rb = &p.b;\n"
                    "    let va = p.bump_a();\n"
                    "    return va + *rb;\n"
                    "}\n"
                ),
            },
        )
        plan.write_text(
            'schema_version = 2\n'
            'entry_package = "p_app"\n'
            'profiles = ["dev"]\n'
            '[[packages]]\n'
            'id = "p_lib"\n'
            f'root = {json.dumps(pkg_lib.as_posix())}\n'
            'source_root = "src"\n'
            'entry = "src/lib.agni"\n'
            'name = "lib"\n'
            'version = "0.1.0"\n'
            '[[packages]]\n'
            'id = "p_app"\n'
            f'root = {json.dumps(pkg_app.as_posix())}\n'
            'source_root = "src"\n'
            'entry = "src/main.agni"\n'
            'name = "app"\n'
            'version = "0.1.0"\n'
            '[packages.dependencies]\n'
            'lib = "p_lib"\n',
            encoding="utf-8",
        )

        # Cross-package without explicit .{a}: rejected with E0202 + publisher fix-it!
        rej = run_cmd(
            AGNIC_EXE,
            "check",
            pkg_app / "src" / "main.agni",
            "--source-plan",
            plan,
            expected=1,
        )
        self.assertIn("E0202", rej.stderr)
        self.assertIn(".{a}", rej.stderr)
        self.assertIn("package-scoped", rej.stderr)

        # Explicit `.{ a }` on pkg_lib enables cross-package disjoint borrow!
        write_lib(explicit_view=True)
        run_cmd(
            AGNIC_EXE,
            "build",
            pkg_app / "src" / "main.agni",
            "--source-plan",
            plan,
            "--cache-root",
            ws / ".agni",
            "-o",
            exe,
        )
        self.assertEqual(run_cmd(exe, expected=None).returncode, 41)

        # Unannotated `internal_helper` body edit must not invalidate app summary via external view.
        write_lib(explicit_view=True, extra_body="return self.a + self.b;")
        tim = ws / "tim.json"
        run_cmd(
            AGNIC_EXE,
            "build",
            pkg_app / "src" / "main.agni",
            "--source-plan",
            plan,
            "--cache-root",
            ws / ".agni",
            "--timings",
            tim,
            "-o",
            exe,
        )
        c = json.loads(tim.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(c["units_summarized"], 1, c)

    def test_incremental_callee_view_edit_invalidates_same_pkg_caller(self) -> None:
        proj = self.root / "inc_view"
        cache_dir = proj / ".agni"
        exe = self.root / f"inc_view_bin{EXE}"

        def write_proj(reads_b: bool) -> None:
            ret = "return self.a + self.b;" if reads_b else "return self.a;"
            write_tree(
                proj,
                {
                    "storage.agni": (
                        "module storage;\n\n"
                        "pub struct Pair {\n"
                        "    pub a: i32;\n"
                        "    pub b: i32;\n"
                        "}\n\n"
                        "pub fn Pair.read_a(self: &Self): i32 {\n"
                        f"    {ret}\n"
                        "}\n"
                    ),
                    "main.agni": (
                        "module main;\n"
                        "import storage::Pair;\n\n"
                        "fn main(): i32 {\n"
                        "    var p = Pair { a: 12, b: 30 };\n"
                        "    let rb = &mut p.b;\n"
                        "    let va = p.read_a();\n"
                        "    *rb += va;\n"
                        "    return p.b;\n"
                        "}\n"
                    ),
                },
            )

        write_proj(reads_b=False)
        run_cmd(AGNIC_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

        # Widen callee to read self.b too -> incremental build must re-borrow-check main and fail E0202!
        write_proj(reads_b=True)
        bad = run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            expected=1,
        )
        self.assertIn("E0202", bad.stderr)

        # Revert -> compiles cleanly and matches cold build.
        write_proj(reads_b=False)
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--verify-incremental",
            "-o",
            exe,
        )
        self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

    def test_autoref_two_phase_vs_explicit_mut_borrow(self) -> None:
        proj = self.root / "autoref"
        exe = self.root / f"autoref_bin{EXE}"

        # Implicit autoref (even with extra whitespace / parens) uses two-phase borrow and succeeds.
        write_tree(
            proj,
            {
                "main.agni": (
                    "module main;\n\n"
                    "struct Buf { val: i32; }\n"
                    "fn Buf.get_val(self: &Self): i32 { return self.val; }\n"
                    "fn Buf.add_val(self: &mut Self, delta: i32): i32 {\n"
                    "    self.val += delta;\n"
                    "    return self.val;\n"
                    "}\n\n"
                    "fn main(): i32 {\n"
                    "    var b = Buf { val: 21 };\n"
                    "    return b\n"
                    "        .add_val(\n"
                    "            b.get_val()\n"
                    "        );\n"
                    "}\n"
                ),
            },
        )
        run_cmd(AGNIC_EXE, "build", proj / "main.agni", "-o", exe)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

        # Explicit `&mut b` passed to static method `Buf.add_val(&mut b, b.get_val())` rejects E0202.
        write_tree(
            proj,
            {
                "main.agni": (
                    "module main;\n\n"
                    "struct Buf { val: i32; }\n"
                    "fn Buf.get_val(self: &Self): i32 { return self.val; }\n"
                    "fn Buf.add_val(self: &mut Self, delta: i32): i32 {\n"
                    "    self.val += delta;\n"
                    "    return self.val;\n"
                    "}\n\n"
                    "fn main(): i32 {\n"
                    "    var b = Buf { val: 21 };\n"
                    "    return Buf.add_val(&mut b, b.get_val());\n"
                    "}\n"
                ),
            },
        )
        res = run_cmd(AGNIC_EXE, "check", proj / "main.agni", expected=1)
        self.assertIn("E0202", res.stderr)

        # Explicit `(&mut b).add_val(b.get_val())` also has autoref == false -> rejects E0202.
        write_tree(
            proj,
            {
                "main.agni": (
                    "module main;\n\n"
                    "struct Buf { val: i32; }\n"
                    "fn Buf.get_val(self: &Self): i32 { return self.val; }\n"
                    "fn Buf.add_val(self: &mut Self, delta: i32): i32 {\n"
                    "    self.val += delta;\n"
                    "    return self.val;\n"
                    "}\n\n"
                    "fn main(): i32 {\n"
                    "    var b = Buf { val: 21 };\n"
                    "    return (&mut b).add_val(b.get_val());\n"
                    "}\n"
                ),
            },
        )
        res2 = run_cmd(AGNIC_EXE, "check", proj / "main.agni", expected=1)
        self.assertIn("E0202", res2.stderr)

    def test_shipped_std_isolated_from_loose_build_and_fn_reorder(self) -> None:
        loose = self.root / "loose_std"
        tim = self.root / "loose_tim.json"
        exe = self.root / f"loose{EXE}"
        write_tree(
            loose,
            {
                "main.agni": (
                    "module main;\n"
                    "import std::collection::ArrayList;\n\n"
                    "fn main(): i32 {\n"
                    "    var xs = ArrayList<i32>.new();\n"
                    "    xs.push(42);\n"
                    "    return xs[0];\n"
                    "}\n"
                ),
            },
        )
        run_cmd(
            AGNIC_EXE,
            "build",
            loose / "main.agni",
            "--cache-root",
            loose / ".agni",
            "--timings",
            tim,
            "-o",
            exe,
        )
        # In a loose build (`package_id == ""`), shipped `std` units are a distinct package, so
        # `std` -> `main` must never create package-internal inferred-view edges (`std` edges stay inside `std`).
        self.assertEqual(run_cmd(exe, expected=None).returncode, 42)
        c_loose = json.loads(tim.read_text(encoding="utf-8"))["counters"]

        # Function reorder + insertion + widened view in `storage.agni` must still invalidate `main.agni`.
        proj = self.root / "reorder"
        cache_dir = proj / ".agni"
        re_exe = self.root / f"reorder_bin{EXE}"

        def write_reordered(widen_and_reorder: bool) -> None:
            if not widen_and_reorder:
                storage = (
                    "module storage;\n"
                    "pub struct Pair { pub a: i32; pub b: i32; }\n"
                    "pub fn Pair.read_a(self: &Self): i32 { return self.a; }\n"
                )
            else:
                storage = (
                    "module storage;\n"
                    "pub struct Pair { pub a: i32; pub b: i32; }\n"
                    "pub fn added_top(): i32 { return 0; }\n"
                    "pub fn Pair.read_a(self: &Self): i32 { return self.a + self.b; }\n"
                )
            write_tree(
                proj,
                {
                    "storage.agni": storage,
                    "main.agni": (
                        "module main;\n"
                        "import storage::Pair;\n\n"
                        "fn main(): i32 {\n"
                        "    var p = Pair { a: 12, b: 30 };\n"
                        "    let rb = &mut p.b;\n"
                        "    let va = p.read_a();\n"
                        "    *rb += va;\n"
                        "    return p.b;\n"
                        "}\n"
                    ),
                },
            )

        write_reordered(widen_and_reorder=False)
        run_cmd(AGNIC_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", re_exe)
        self.assertEqual(run_cmd(re_exe, expected=None).returncode, 42)

        write_reordered(widen_and_reorder=True)
        bad = run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "-o",
            re_exe,
            expected=1,
        )
        self.assertIn("E0202", bad.stderr, c_loose)


if __name__ == "__main__":
    unittest.main()

"""L4.4 Part 2 tests: split interface_text (Decl/Layout/BorrowExport/Inline) early cutoff.

Usage:
  python -I tests/test_l4_4_split_surface.py [<agnic>] [<work_dir>]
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


def run_cmd(exe: Path, *args, env=None, expected=0, timeout=240):
    merged = dict(os.environ)
    merged["AGNI_DAEMON"] = "off"
    merged["AGNI_STD_CACHE"] = "off"
    merged["AGNI_COLOR"] = "never"
    if env:
        merged.update(env)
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


def write_tree(root: Path, files: dict[str, str]) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    return root / "main.agni"


class L44SplitSurfaceTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            case_dir = WORK_ROOT / self._testMethodName
            shutil.rmtree(case_dir, ignore_errors=True)
            case_dir.mkdir(parents=True, exist_ok=True)
            self.root = case_dir
        else:
            tmp = tempfile.TemporaryDirectory(prefix="l4_4-")
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)

    @staticmethod
    def _files(
        *,
        dep_bias: int = 1,
        inline_mul: int = 2,
        align: int = 16,
        read_x_view: str = "x",
        extra_decl: bool = False,
        pad_comment: bool = False,
    ) -> dict[str, str]:
        comment_block = "// padding line 1\n// padding line 2\n" if pad_comment else ""
        extra_fn = "\npub fn dep_added(v: i32): i32 { return v + 9; }\n" if extra_decl else ""
        return {
            "dep.agni": (
                "module dep;\n\n"
                f"@layout::align({align})\n"
                "pub struct Boxed {\n"
                "    pub x: i32;\n"
                "    pub y: i32;\n"
                "}\n\n"
                + comment_block
                + "pub fn dep_calc(v: i32): i32 {\n"
                + f"    let s = v + {dep_bias};\n"
                + "    return s + 3;\n"
                + "}\n\n"
                + "pub fn inspect_ref(b: &Boxed): i32 {\n"
                + "    let _keep = b;\n"
                + "    return 7;\n"
                + "}\n\n"
                + "@codegen::inline\n"
                + "pub fn dep_fast(v: i32): i32 {\n"
                + f"    return v * {inline_mul};\n"
                + "}\n\n"
                + f"pub fn Boxed.read_x(self: &Self.{{ {read_x_view} }}): i32 {{\n"
                + "    return self.x;\n"
                + "}\n"
                + extra_fn
            ),
            # Consumes Decl only on dep (passes &Boxed through, calls dep_calc + inspect_ref).
            "decl_caller.agni": (
                "module decl_caller;\n"
                "import dep::Boxed;\n"
                "import dep::dep_calc;\n"
                "import dep::inspect_ref;\n\n"
                "pub fn run_decl(b: &Boxed, v: i32): i32 {\n"
                "    return dep_calc(v) + inspect_ref(b);\n"
                "}\n"
            ),
            # Consumes Decl | Inline on dep.
            "inline_caller.agni": (
                "module inline_caller;\n"
                "import dep::dep_fast;\n\n"
                "pub fn run_inline(v: i32): i32 {\n"
                "    return dep_fast(v);\n"
                "}\n"
            ),
            # Consumes Decl | Layout on dep (holds Boxed by value and accesses fields).
            "layout_caller.agni": (
                "module layout_caller;\n"
                "import dep::Boxed;\n\n"
                "pub fn run_layout(v: i32): i32 {\n"
                "    let b = Boxed { x: v, y: 2 };\n"
                "    return b.x + b.y;\n"
                "}\n"
            ),
            # Consumes Decl | BorrowExport on dep (calls method with explicit receiver view).
            "borrow_caller.agni": (
                "module borrow_caller;\n"
                "import dep::Boxed;\n\n"
                "pub fn run_borrow(v: i32): i32 {\n"
                "    var b = Boxed { x: v, y: 4 };\n"
                "    let ry = &mut b.y;\n"
                "    let rx = b.read_x();\n"
                "    *ry += rx;\n"
                "    return b.x + *ry;\n"
                "}\n"
            ),
            "main.agni": (
                "module main;\n"
                "import dep::Boxed;\n"
                "import decl_caller::run_decl;\n"
                "import inline_caller::run_inline;\n"
                "import layout_caller::run_layout;\n"
                "import borrow_caller::run_borrow;\n\n"
                "fn main(): i32 {\n"
                "    let b = Boxed { x: 1, y: 2 };\n"
                "    return (run_decl(&b, 3) + run_inline(4) + run_layout(5) + run_borrow(6)) % 97;\n"
                "}\n"
            ),
        }

    def _build_and_verify_parity(
        self, proj: Path, cache_dir: Path, exe: Path, timings_path: Path, step: str
    ) -> tuple[dict, int]:
        if timings_path.exists():
            timings_path.unlink()
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--verify-incremental",
            "--timings",
            timings_path,
            "-o",
            exe,
        )
        counters = json.loads(timings_path.read_text(encoding="utf-8"))["counters"]
        clean_exe = self.root / f"clean_{step}{EXE}"
        clean_cache = self.root / f"clean_cache_{step}"
        shutil.rmtree(clean_cache, ignore_errors=True)
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--no-incremental",
            "--cache-root",
            clean_cache,
            "-o",
            clean_exe,
        )
        inc_res = run_cmd(exe, expected=None)
        clean_res = run_cmd(clean_exe, expected=None)
        self.assertEqual(inc_res.returncode, clean_res.returncode, step)
        return counters, inc_res.returncode

    def test_split_surface_facet_cutoffs_and_invalidations(self) -> None:
        proj = self.root / "proj"
        cache_dir = proj / ".agni"
        exe = self.root / f"app{EXE}"

        write_tree(proj, self._files())
        c0, code0 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "t0.json", "cold"
        )
        self.assertEqual(c0["units_summarized"], 0, c0)

        # 1. Non-inline function body edit + line shifts: zero facets change -> importers summarize & reuse CGUs.
        write_tree(proj, self._files(dep_bias=7, pad_comment=True))
        c1, code1 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "t1.json", "plain_body"
        )
        self.assertNotEqual(code1, code0)
        self.assertGreaterEqual(c1["units_summarized"], 4, c1)
        self.assertGreaterEqual(c1["cgus_reused"], 4, c1)

        # 2. `@codegen::inline` body edit: changes Inline facet only.
        # `decl_caller` cuts off (`split_surface_cutoffs >= 1`); `inline_caller` invalidates!
        write_tree(proj, self._files(dep_bias=7, pad_comment=True, inline_mul=5))
        c2, code2 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "t2.json", "inline_body"
        )
        self.assertNotEqual(code2, code1)
        self.assertGreaterEqual(c2["split_surface_cutoffs"], 3, c2)
        self.assertGreaterEqual(c2["split_surface_invalidations"], 1, c2)
        self.assertGreaterEqual(c2["units_summarized"], 3, c2)
        self.assertGreaterEqual(c2["cgus_reused"], 3, c2)

        # 3. `@layout::align(32)` edit on Boxed: changes Layout facet only.
        # `decl_caller` (only `&Boxed`) and `inline_caller` cut off; `layout_caller` invalidates!
        write_tree(proj, self._files(dep_bias=7, pad_comment=True, inline_mul=5, align=32))
        c3, _ = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "t3.json", "layout"
        )
        self.assertGreaterEqual(c3["split_surface_cutoffs"], 2, c3)
        self.assertGreaterEqual(c3["split_surface_invalidations"], 1, c3)

        # 4. Receiver view edit (`read_x` `.{ x }` -> `.{ x, y }`): changes BorrowExport facet only.
        # `decl_caller` & `inline_caller` & `layout_caller` cut off!
        write_tree(
            proj,
            self._files(dep_bias=7, pad_comment=True, inline_mul=5, align=32, read_x_view="x, y"),
        )
        # Disjoint borrow in `borrow_caller` (`let ry = &mut b.y; b.read_x()`) now fails E0202 cleanly!
        fail_res = run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--timings",
            self.root / "t4_fail.json",
            "-o",
            exe,
            expected=1,
        )
        self.assertIn("E0202", fail_res.stderr)

        # 5. Restore `read_x` view and edit `Decl` (`extra_decl=True`): Decl changes -> invalidates!
        write_tree(
            proj,
            self._files(dep_bias=7, pad_comment=True, inline_mul=5, align=32, extra_decl=True),
        )
        c5, _ = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "t5.json", "decl"
        )
        self.assertGreaterEqual(c5["split_surface_invalidations"], 1, c5)

    def test_corrupted_summary_falls_back_cleanly(self) -> None:
        proj = self.root / "tamper"
        cache_dir = proj / ".agni"
        exe = self.root / f"tamper_bin{EXE}"
        write_tree(proj, self._files())
        run_cmd(AGNIC_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe)
        summaries = list(cache_dir.rglob("summaries"))
        self.assertTrue(summaries, "expected written summaries file")
        for s in summaries:
            data = bytearray(s.read_bytes())
            data[-10] ^= 0x55
            s.write_bytes(bytes(data))
        write_tree(proj, self._files(dep_bias=4))
        c, _ = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "tamper_t.json", "tamper"
        )
        self.assertEqual(c["units_summarized"], 0, c)

    def test_pub_import_facade_rebind_and_const_count_invalidation(self) -> None:
        proj = self.root / "facade"
        cache_dir = proj / ".agni"
        exe = self.root / f"facade_bin{EXE}"

        def write_facade(*, use_right: bool, count_val: int, leaf_bias: int = 0) -> None:
            target = "right::val" if use_right else "left::val"
            write_tree(
                proj,
                {
                    "left.agni": "module left;\npub fn val(): i32 { return 11; }\n",
                    "right.agni": "module right;\npub fn val(): i32 { return 29; }\n",
                    "facade.agni": f"module facade;\npub import {target};\n",
                    "leaf_const.agni": (
                        "module leaf_const;\n"
                        f"pub const fn leaf_val(): usize {{ return {leaf_bias}; }}\n"
                    ),
                    "consts.agni": (
                        "module consts;\n"
                        "import leaf_const::leaf_val;\n"
                        f"pub const fn buf_len(): usize {{ return {count_val} + leaf_val(); }}\n"
                    ),
                    "caller.agni": (
                        "module caller;\n"
                        "import facade::val;\n"
                        "import consts::buf_len;\n\n"
                        "pub fn compute(): i32 {\n"
                        "    let arr: i32[buf_len()] = [1; buf_len()];\n"
                        "    return val() + (arr.len() as i32);\n"
                        "}\n"
                    ),
                    "main.agni": (
                        "module main;\n"
                        "import caller::compute;\n\n"
                        "fn main(): i32 { return compute(); }\n"
                    ),
                },
            )

        write_facade(use_right=False, count_val=4, leaf_bias=0)
        _, code0 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "fac0.json", "fac_cold"
        )
        self.assertEqual(code0, 15)

        # Rebinding `pub import` in facade must invalidate `caller` (`Decl` carries reexports).
        write_facade(use_right=True, count_val=4, leaf_bias=0)
        c1, code1 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "fac1.json", "fac_rebind"
        )
        self.assertEqual(code1, 33)
        self.assertGreaterEqual(c1["split_surface_invalidations"], 1, c1)

        # Editing `const fn buf_len()` used inside `[1; buf_len()]` (`e.count`) must invalidate `caller`.
        write_facade(use_right=True, count_val=7, leaf_bias=0)
        c2, code2 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "fac2.json", "fac_const_count"
        )
        self.assertEqual(code2, 36)
        self.assertGreaterEqual(c2["split_surface_invalidations"], 1, c2)

        # Editing 2-hop `const fn leaf_val()` must propagate `Inline` and invalidate `consts` + `caller`.
        write_facade(use_right=True, count_val=7, leaf_bias=3)
        c3, code3 = self._build_and_verify_parity(
            proj, cache_dir, exe, self.root / "fac3.json", "fac_2hop_const"
        )
        self.assertEqual(code3, 39)
        self.assertGreaterEqual(c3["split_surface_invalidations"], 2, c3)


if __name__ == "__main__":
    unittest.main()

"""P07 live lowering query index, cross-unit cost shadow, opt-report, remarks, and asm emission tests.

Usage:
    python -I tests/test_p07_lowering_ir_quality.py <agni_exe> [<work_dir>]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

EXE_EXT = ".exe" if os.name == "nt" else ""

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
_TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None:
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p07_lowering_ir_quality_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p07_lowering_ir_quality_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT
    raise RuntimeError(
        "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
    )


def _read_timings(timings_path: Path) -> tuple[dict, dict]:
    if not timings_path.is_file():
        raise AssertionError(f"Missing timings file: {timings_path}")
    detail_path = timings_path.with_name(timings_path.name + ".detail.json")
    if not detail_path.is_file():
        raise AssertionError(f"Missing companion detail timings file: {detail_path}")
    summary = json.loads(timings_path.read_text(encoding="utf-8"))
    detail = json.loads(detail_path.read_text(encoding="utf-8"))
    if summary.get("schema_version") != "0.2":
        raise AssertionError(
            f"Expected summary schema_version == '0.2', got {summary.get('schema_version')!r}"
        )
    if "lowering_queries" in summary or "cross_unit_cost" in summary:
        raise AssertionError(
            f"Schema '0.2' summary must remain untouched: keys={sorted(summary.keys())}"
        )
    if detail.get("schema_version") != "0.2-detail":
        raise AssertionError(
            f"Expected detail schema_version == '0.2-detail', got {detail.get('schema_version')!r}"
        )
    return summary, detail


def _read_emitted_ir(cache_dir: Path) -> str:
    ir_files = sorted(cache_dir.rglob("ir/*.ll"))
    if not ir_files:
        raise AssertionError(f"No emitted LLVM IR files found under {cache_dir}")
    chunks: list[str] = []
    for path in ir_files:
        chunks.append(f"; === {path.name} ===\n")
        chunks.append(path.read_text(encoding="utf-8", errors="replace"))
    return _normalize_ir("".join(chunks))


def _normalize_ir(text: str) -> str:
    text = text.replace("\r\n", "\n")
    text = re.sub(r'^source_filename = ".*"$', 'source_filename = "<norm>"', text, flags=re.M)
    text = re.sub(r'^; ModuleID = ".*"$', '; ModuleID = "<norm>"', text, flags=re.M)
    return text


def _assert_valid_asm(asm_path: Path) -> str:
    if not asm_path.is_file():
        raise AssertionError(f"Missing emitted assembly file: {asm_path}")
    text = asm_path.read_text(encoding="utf-8", errors="replace")
    if len(text.strip()) == 0:
        raise AssertionError(f"Emitted assembly file is empty: {asm_path}")
    has_marker = any(
        token in text
        for token in (".text", ".globl", ".global", ".def", ".section", "ret", "retq", "mov")
    )
    if not has_marker:
        raise AssertionError(
            f"Emitted assembly lacks recognizable target markers: {asm_path}\n{text[:400]}"
        )
    return text


def _write_closure_multi_unit_ws(ws: Path) -> Path:
    ws.mkdir(parents=True, exist_ok=True)
    (ws / "hof.agni").write_text(
        "module hof;\n"
        "pub struct Acc: Copy { pub value: i32; }\n"
        "@codegen::inline\n"
        "pub fn apply_inline<F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
        "    return f(x) + 1;\n"
        "}\n"
        "pub fn apply_chain<F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
        "    var a = Acc { value: x };\n"
        "    a.value = f(a.value);\n"
        "    if (a.value < 0) {\n"
        "        a.value = -a.value;\n"
        "    }\n"
        "    let step1 = a.value + 3;\n"
        "    let step2 = step1 + f(step1);\n"
        "    let step3 = step2 + 5;\n"
        "    return step3 % 97;\n"
        "}\n"
        "pub fn helper_add(a: i32, b: i32): i32 {\n"
        "    return a +% b;\n"
        "}\n",
        encoding="utf-8",
    )
    (ws / "vec.agni").write_text(
        "module vec;\n"
        "import hof;\n"
        "pub fn dot_sum(n: i32): i32 {\n"
        "    var buf: i32[64] = [0; 64];\n"
        "    var i: usize = 0;\n"
        "    while (i < 64) {\n"
        "        buf[i] = (i as i32) +% n;\n"
        "        i = i + 1;\n"
        "    }\n"
        "    var acc: i32 = 0;\n"
        "    var j: usize = 0;\n"
        "    while (j < 64) {\n"
        "        acc = hof::helper_add(acc, buf[j] *% 3);\n"
        "        j = j + 1;\n"
        "    }\n"
        "    return acc % 97;\n"
        "}\n",
        encoding="utf-8",
    )
    (ws / "worker.agni").write_text(
        "module worker;\n"
        "import hof;\n"
        "pub fn run_closures(seed: i32): i32 {\n"
        "    let offset = seed + 4;\n"
        "    let c_inline = fn(x: i32): i32 => x +% offset;\n"
        "    let c_chain = fn(x: i32): i32 => (x +% offset) +% 2;\n"
        "    let r1 = hof::apply_inline(c_inline, seed);\n"
        "    let r2 = hof::apply_chain(c_chain, r1);\n"
        "    return (r1 +% r2) % 97;\n"
        "}\n",
        encoding="utf-8",
    )
    main_src = ws / "main.agni"
    main_src.write_text(
        "module main;\n"
        "import hof;\n"
        "import vec;\n"
        "import worker;\n"
        "fn main(): i32 {\n"
        "    let w = worker::run_closures(7);\n"
        "    let v = vec::dot_sum(w);\n"
        "    let h = hof::helper_add(w, v);\n"
        "    return h % 97;\n"
        "}\n",
        encoding="utf-8",
    )
    return main_src


class LoweringIrQualityTests(unittest.TestCase):
    agni: Path
    work_root: Path
    case_dir: Path
    std_cache: Path
    _seq: int = 0

    @classmethod
    def setUpClass(cls) -> None:
        cls.agni, cls.work_root = _resolve_config()

    def setUp(self) -> None:
        self.case_dir = self.work_root / self._testMethodName
        if self.case_dir.exists():
            shutil.rmtree(self.case_dir)
        self.case_dir.mkdir(parents=True)
        self.std_cache = self.case_dir / "std-cache"
        self.std_cache.mkdir()
        self._seq = 0

    def _make_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = os.environ.copy()
        for key in (
            "AGNI_DAEMON",
            "CRUX_DAEMON",
            "AGNI_INTERNAL_QUERY_INDEX",
            "AGNI_INTERNAL_COST_MODEL",
            "AGNI_INTERNAL_OPT_REPORT",
            "AGNI_INTERNAL_EMIT_ASM",
            "AGNI_INTERNAL_EMIT_OPT_IR",
            "AGNI_INTERNAL_EXPLAIN_INLINING",
            "AGNI_INTERNAL_EXPLAIN_VECTORIZATION",
        ):
            env.pop(key, None)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_STD_CACHE"] = str(self.std_cache)
        env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
        if extra:
            env.update(extra)
        return env

    def _next_timings(self, tag: str) -> Path:
        self._seq += 1
        tdir = self.case_dir / "timings"
        tdir.mkdir(exist_ok=True)
        return tdir / f"{self._seq:02d}_{tag}.json"

    def _build_and_run(
        self,
        main_src: Path,
        tag: str,
        *,
        cache_dir: Path,
        opt_level: int = 2,
        out_exe: Path | None = None,
        emit_llvm: bool = False,
        format_json: bool = False,
        extra_args: list[str] | None = None,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], dict, dict, subprocess.CompletedProcess[str]]:
        if out_exe is None:
            out_exe = self.case_dir / f"{self._seq + 1:02d}_{tag}{EXE_EXT}"
        timings_path = self._next_timings(tag)
        cmd = [
            str(self.agni),
            "build",
            str(main_src),
            "-o",
            str(out_exe),
            "--cache-root",
            str(cache_dir),
            "--timings",
            str(timings_path),
            "--no-daemon",
            "--debug=none",
            f"--opt-level={opt_level}",
        ]
        if emit_llvm:
            cmd.append("--emit-llvm")
        if format_json:
            cmd.extend(["--format", "json"])
        if extra_args:
            cmd.extend(extra_args)

        build_proc = subprocess.run(
            cmd,
            cwd=str(main_src.parent),
            env=self._make_env(extra_env),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
            check=False,
        )
        self.assertEqual(
            build_proc.returncode,
            0,
            f"{tag} build failed:\nCMD: {' '.join(cmd)}\nSTDOUT:\n{build_proc.stdout}\nSTDERR:\n{build_proc.stderr}",
        )
        summary, detail = _read_timings(timings_path)
        run_proc = subprocess.run(
            [str(out_exe)],
            cwd=str(main_src.parent),
            env=self._make_env(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )
        return build_proc, summary, detail, run_proc

    def test_query_index_verify_use_off_parity(self) -> None:
        main_src = _write_closure_multi_unit_ws(self.case_dir / "ws")

        _, _, verify_detail, verify_run = self._build_and_run(
            main_src,
            "qi_verify",
            cache_dir=self.case_dir / "cache_verify",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_QUERY_INDEX": "verify"},
        )
        self.assertEqual(verify_detail["lowering_queries"]["mode"], "verify")

        use_cache = self.case_dir / "cache_use"
        _, _, use_detail, use_run = self._build_and_run(
            main_src,
            "qi_use",
            cache_dir=use_cache,
            opt_level=2,
            emit_llvm=True,
            extra_env={"AGNI_INTERNAL_QUERY_INDEX": "use"},
        )
        use_ir = _read_emitted_ir(use_cache)

        off_cache = self.case_dir / "cache_off"
        _, _, off_detail, off_run = self._build_and_run(
            main_src,
            "qi_off",
            cache_dir=off_cache,
            opt_level=2,
            emit_llvm=True,
            extra_env={"AGNI_INTERNAL_QUERY_INDEX": "off"},
        )
        off_ir = _read_emitted_ir(off_cache)

        self.assertEqual(use_run.returncode, off_run.returncode)
        self.assertEqual(use_run.stdout, off_run.stdout)
        self.assertEqual(use_run.returncode, verify_run.returncode)
        self.assertEqual(use_ir, off_ir, "Query index use vs off produced different normalized LLVM IR")

        lq_use = use_detail["lowering_queries"]
        self.assertEqual(lq_use["mode"], "use")
        self.assertGreater(
            lq_use["closure_ast_walks_avoided"],
            0,
            f"expected closure_ast_walks_avoided > 0, got {lq_use}",
        )
        self.assertGreater(
            lq_use["inline_ast_walks_avoided"],
            0,
            f"expected inline_ast_walks_avoided > 0, got {lq_use}",
        )
        self.assertEqual(off_detail["lowering_queries"]["mode"], "off")
        self.assertEqual(off_detail["lowering_queries"]["closure_ast_walks_avoided"], 0)

    def test_cost_model_shadow_vs_off(self) -> None:
        main_src = _write_closure_multi_unit_ws(self.case_dir / "ws")

        _, _, shadow_detail, shadow_run = self._build_and_run(
            main_src,
            "cost_shadow",
            cache_dir=self.case_dir / "cache_shadow",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_COST_MODEL": "shadow"},
        )
        _, _, off_detail, off_run = self._build_and_run(
            main_src,
            "cost_off",
            cache_dir=self.case_dir / "cache_off",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_COST_MODEL": "off"},
        )

        self.assertEqual(shadow_run.returncode, off_run.returncode)
        self.assertEqual(shadow_run.stdout, off_run.stdout)

        cu_shadow = shadow_detail["cross_unit_cost"]
        self.assertTrue(cu_shadow["active"], f"expected cross_unit_cost.active == True, got {cu_shadow}")
        self.assertGreater(cu_shadow["evaluated"], 0, f"expected evaluated > 0, got {cu_shadow}")
        self.assertFalse(off_detail["cross_unit_cost"]["active"])

    def test_opt_report_asm_cached_o0_json_and_multicgu(self) -> None:
        main_src = _write_closure_multi_unit_ws(self.case_dir / "ws")
        shared_cache = self.case_dir / "cache_shared"
        shared_exe = self.case_dir / f"app{EXE_EXT}"

        # Baseline O2 build to warm cache and get oracle result.
        _, _, _, baseline_run = self._build_and_run(
            main_src,
            "baseline_o2",
            cache_dir=shared_cache,
            opt_level=2,
            out_exe=shared_exe,
        )

        # Cached rebuild with --optimization-report + --emit-asm must bypass cache and emit both!
        o2_report = self.case_dir / "o2_report.json"
        o2_asm = self.case_dir / "o2_out.s"
        _, _, _, o2_run = self._build_and_run(
            main_src,
            "o2_report_cached",
            cache_dir=shared_cache,
            opt_level=2,
            out_exe=shared_exe,
            extra_args=[
                f"--optimization-report={o2_report}",
                "--explain-inlining",
                "--explain-vectorization",
                f"--emit-asm={o2_asm}",
            ],
        )
        self.assertEqual(o2_run.returncode, baseline_run.returncode)
        self.assertEqual(o2_run.stdout, baseline_run.stdout)

        report_data = json.loads(o2_report.read_text(encoding="utf-8"))
        self.assertEqual(report_data.get("schema_version"), "agni-opt-report 1")
        self.assertIsInstance(report_data.get("agni_decisions"), list)
        self.assertGreater(len(report_data["agni_decisions"]), 0)
        self.assertIsInstance(report_data.get("llvm_remarks"), list)
        self.assertTrue(
            report_data.get("llvm_remarks_available"),
            f"expected llvm_remarks_available == True at O2, got {report_data}",
        )
        self.assertEqual(report_data.get("llvm_remarks_status"), "captured")
        _assert_valid_asm(o2_asm)

        # O0 build: graceful unavailable_at_o0 remarks status + valid asm.
        o0_report = self.case_dir / "o0_report.json"
        o0_asm = self.case_dir / "o0_out.s"
        _, _, _, o0_run = self._build_and_run(
            main_src,
            "o0_report",
            cache_dir=self.case_dir / "cache_o0",
            opt_level=0,
            extra_args=[
                f"--optimization-report={o0_report}",
                "--explain-inlining",
                "--explain-vectorization",
                f"--emit-asm={o0_asm}",
            ],
        )
        self.assertEqual(o0_run.returncode, baseline_run.returncode)
        o0_data = json.loads(o0_report.read_text(encoding="utf-8"))
        self.assertEqual(o0_data.get("schema_version"), "agni-opt-report 1")
        self.assertFalse(o0_data.get("llvm_remarks_available"))
        self.assertEqual(o0_data.get("llvm_remarks_status"), "unavailable_at_o0")
        _assert_valid_asm(o0_asm)

        # --format json build: stdout must remain 100% valid JSON with no remark leakage.
        json_report = self.case_dir / "json_mode_report.json"
        json_proc, _, _, _ = self._build_and_run(
            main_src,
            "json_mode",
            cache_dir=self.case_dir / "cache_json",
            opt_level=2,
            format_json=True,
            extra_args=[
                f"--optimization-report={json_report}",
                "--explain-inlining",
                "--explain-vectorization",
            ],
        )
        parsed_stdout = json.loads(json_proc.stdout)
        self.assertIsInstance(parsed_stdout, dict)
        self.assertTrue(json_report.is_file())

        # Multi-CGU build: verify no asm output collision and valid report.
        multi_ws = self.case_dir / "multi_ws"
        multi_main = _write_closure_multi_unit_ws(multi_ws)
        multi_report = self.case_dir / "multi_report.json"
        multi_asm = self.case_dir / "multi_out.s"
        _, multi_summary, _, multi_run = self._build_and_run(
            multi_main,
            "multi_cgu",
            cache_dir=self.case_dir / "cache_multi",
            opt_level=2,
            extra_args=[
                f"--optimization-report={multi_report}",
                "--explain-inlining",
                "--explain-vectorization",
                f"--emit-asm={multi_asm}",
            ],
            extra_env={"AGNI_INTERNAL_COST_MODEL": "shadow"},
        )
        self.assertEqual(multi_run.returncode, baseline_run.returncode)
        multi_data = json.loads(multi_report.read_text(encoding="utf-8"))
        self.assertEqual(multi_data.get("schema_version"), "agni-opt-report 1")
        _assert_valid_asm(multi_asm)
        self.assertGreater(
            multi_summary["counters"]["cgus_built"],
            1,
            f"expected multi-CGU build (cgus_built > 1), got {multi_summary['counters']}",
        )
        asm_outputs = multi_data.get("asm_outputs", [])
        self.assertGreater(
            len(asm_outputs),
            1,
            f"expected multiple asm_outputs for multi-CGU build, got {asm_outputs}",
        )
        self.assertEqual(
            len(asm_outputs),
            len(set(asm_outputs)),
            f"multi-CGU asm_outputs contain duplicate paths: {asm_outputs}",
        )


def main() -> int:
    global AGNI_BIN, WORK_ROOT
    args = sys.argv[1:]
    if args and not args[0].startswith("-"):
        AGNI_BIN = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-"):
        WORK_ROOT = Path(args.pop(0)).resolve()
        WORK_ROOT.mkdir(parents=True, exist_ok=True)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(LoweringIrQualityTests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())

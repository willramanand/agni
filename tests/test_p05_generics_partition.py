"""P05 live generics monomorphization, partition, delta CGU keys, and body-sharing tests.

Usage:
    python -I tests/test_p05_generics_partition.py <agni_exe> [<work_dir>]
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

EXE_EXT = ".exe" if os.name == "nt" else ""

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
_TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None:
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p05_generics_partition_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p05_generics_partition_")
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
        raise AssertionError(f"Missing detail timings file: {detail_path}")
    summary = json.loads(timings_path.read_text(encoding="utf-8"))
    detail = json.loads(detail_path.read_text(encoding="utf-8"))
    return summary, detail


def _generics_stats(detail: dict) -> dict:
    stats = detail.get("generics")
    if isinstance(stats, dict):
        return stats
    raise AssertionError(
        f"0.2-detail missing generics object: keys={sorted(detail.keys())} generics={stats!r}"
    )


def _find_delta_files(cache_root: Path) -> list[Path]:
    if not cache_root.is_dir():
        return []
    return sorted(p for p in cache_root.rglob("cgu-key-delta.v1") if p.is_file())


class GenericsPartitionLiveTests(unittest.TestCase):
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
            "AGNI_NO_INCREMENTAL",
            "AGNI_INTERNAL_CGU_KEY_DELTA",
            "AGNI_INTERNAL_GENERIC_BODY_SHARING",
            "AGNI_INTERNAL_VERIFY_DEMAND_GRAPH",
            "AGNI_INTERNAL_PARTITION_MEMO",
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
        out_exe: Path | None = None,
        debug: str = "none",
        jobs: int | None = None,
        no_incremental: bool = False,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[dict, dict, int]:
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
            f"--debug={debug}",
        ]
        if jobs is not None:
            cmd.extend(["-j", str(jobs)])
        if no_incremental:
            cmd.append("--no-incremental")

        proc = subprocess.run(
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
            proc.returncode,
            0,
            f"{tag} build failed:\nCMD: {' '.join(cmd)}\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        summary, detail = _read_timings(timings_path)

        run = subprocess.run(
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
        return summary, detail, run.returncode

    def test_duplicate_request_single_materialization_and_detail_telemetry(self) -> None:
        ws = self.case_dir / "ws"
        ws.mkdir()

        (ws / "gen.agni").write_text(
            "module gen;\n"
            "pub struct Box<T: Copy>: Copy { val: T; }\n"
            "pub fn box_add<T: Copy>(x: T, acc: i32): i32 {\n"
            "    let b = Box<T> { val: x };\n"
            "    discard b;\n"
            "    return acc + 2;\n"
            "}\n",
            encoding="utf-8",
        )

        imports = []
        terms = []
        for m in range(4):
            calls = " + ".join(f"gen::box_add<i32>({k}, x)" for k in range(5))
            (ws / f"m{m}.agni").write_text(
                f"module m{m};\n"
                "import gen;\n"
                f"pub fn run_{m}(x: i32): i32 {{\n"
                f"    return ({calls}) % 53;\n"
                "}\n",
                encoding="utf-8",
            )
            imports.append(f"import m{m};")
            terms.append(f"m{m}::run_{m}({m + 1})")

        main_src = ws / "main.agni"
        main_src.write_text(
            "module main;\n"
            + "\n".join(imports)
            + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 97; }}\n",
            encoding="utf-8",
        )

        inc_cache = self.case_dir / "cache_inc"
        oracle_cache = self.case_dir / "cache_oracle"
        fresh_inst_env = {"AGNI_INTERNAL_PARTITION_MEMO": "off"}
        summary, detail, exit_inc = self._build_and_run(
            main_src, "dup_inc", cache_dir=inc_cache, extra_env=fresh_inst_env
        )
        oracle_summary, _, exit_oracle = self._build_and_run(
            main_src,
            "dup_oracle",
            cache_dir=oracle_cache,
            no_incremental=True,
            extra_env=fresh_inst_env,
        )

        self.assertEqual(exit_inc, exit_oracle)
        gen = _generics_stats(detail)
        self.assertEqual(
            summary["counters"]["user_instances_created"],
            1,
            f"expected exactly 1 user generic instance for box_add<i32>, got {summary['counters']}",
        )
        self.assertEqual(
            gen["unique_identities"],
            1,
            f"expected unique_identities == 1, got {gen}",
        )
        self.assertEqual(
            summary["counters"]["instances_created"],
            oracle_summary["counters"]["instances_created"],
        )
        self.assertGreater(
            gen["same_request_dedup_hits"],
            0,
            f"expected same_request_dedup_hits > 0, got {gen}",
        )
        self.assertGreater(
            gen["substitution_cache_hits"],
            0,
            f"expected substitution_cache_hits > 0, got {gen}",
        )
        self.assertTrue(
            isinstance(gen.get("top_fan_out"), list) and len(gen["top_fan_out"]) > 0,
            f"expected non-empty top_fan_out, got {gen}",
        )

    def test_delta_cgu_keys_verify_and_invalidation(self) -> None:
        ws = self.case_dir / "ws"
        ws.mkdir()

        (ws / "gen.agni").write_text(
            "module gen;\n"
            "pub struct Wrap<T: Copy>: Copy { v: T; }\n"
            "pub fn wrap_score<T: Copy>(x: T, bias: i32): i32 {\n"
            "    let w = Wrap<T> { v: x };\n"
            "    discard w;\n"
            "    return bias + 1;\n"
            "}\n",
            encoding="utf-8",
        )

        def write_mod(idx: int, priv_val: int) -> None:
            (ws / f"m{idx}.agni").write_text(
                f"module m{idx};\n"
                "import gen;\n"
                f"fn priv_helper(): i32 {{ return {priv_val}; }}\n"
                f"pub fn step_{idx}(x: i32): i32 {{\n"
                f"    return gen::wrap_score<i32>(x, priv_helper() + {idx + 1});\n"
                "}\n",
                encoding="utf-8",
            )

        imports = []
        terms = []
        for idx in range(10):
            write_mod(idx, idx + 1)
            imports.append(f"import m{idx};")
            terms.append(f"m{idx}::step_{idx}({idx})")

        main_src = ws / "main.agni"
        main_src.write_text(
            "module main;\n"
            + "\n".join(imports)
            + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 97; }}\n",
            encoding="utf-8",
        )

        cache_dir = self.case_dir / "cache"
        delta_exe = self.case_dir / f"delta_app{EXE_EXT}"
        verify_env = {"AGNI_INTERNAL_CGU_KEY_DELTA": "verify"}

        # 1. Cold build populates cgu-key-delta.v1.
        _, _, exit_cold = self._build_and_run(
            main_src,
            "delta_cold",
            cache_dir=cache_dir,
            out_exe=delta_exe,
            debug="none",
            extra_env=verify_env,
        )
        delta_files = _find_delta_files(cache_dir)
        self.assertTrue(delta_files, f"expected cgu-key-delta.v1 under {cache_dir}")

        # 2. Private-body edit in 1 of 10 modules under verify mode.
        write_mod(0, 17)
        s_edit, d_edit, exit_edit = self._build_and_run(
            main_src,
            "delta_edit",
            cache_dir=cache_dir,
            out_exe=delta_exe,
            debug="none",
            extra_env=verify_env,
        )
        self.assertNotEqual(exit_edit, exit_cold)
        g_edit = _generics_stats(d_edit)
        self.assertGreaterEqual(
            g_edit["keys_delta_reused"],
            8,
            f"expected >=8 delta-reused CGU keys on 1-module private edit, got {g_edit}",
        )
        self.assertLessEqual(
            s_edit["counters"]["partition_keys_recomputed"],
            2,
            f"expected <=2 recomputed CGU keys on 1-module private edit, got {s_edit['counters']}",
        )

        # 3. Debug-level switch (--debug=lines) invalidates delta reuse safely.
        s_dbg, d_dbg, exit_dbg = self._build_and_run(
            main_src,
            "delta_debug_lines",
            cache_dir=cache_dir,
            out_exe=delta_exe,
            debug="lines",
            extra_env=verify_env,
        )
        self.assertEqual(exit_dbg, exit_edit)
        g_dbg = _generics_stats(d_dbg)
        self.assertEqual(
            g_dbg["keys_delta_reused"],
            0,
            f"expected 0 reused keys after debug-level switch, got {g_dbg}",
        )
        self.assertGreaterEqual(
            s_dbg["counters"]["partition_keys_recomputed"],
            8,
            f"expected full key recompute after debug-level switch, got {s_dbg['counters']}",
        )

        # 4. Restore --debug=none, then corrupt cgu-key-delta.v1 and verify safe fallback.
        self._build_and_run(
            main_src,
            "delta_reseed",
            cache_dir=cache_dir,
            out_exe=delta_exe,
            debug="none",
            extra_env=verify_env,
        )
        delta_files = _find_delta_files(cache_dir)
        self.assertTrue(delta_files, "missing cgu-key-delta.v1 before corruption test")
        for df in delta_files:
            raw = bytearray(df.read_bytes())
            self.assertGreater(len(raw), 4)
            raw[len(raw) // 2] ^= 0x55
            df.write_bytes(bytes(raw))

        write_mod(0, 29)
        s_corrupt, d_corrupt, exit_corrupt = self._build_and_run(
            main_src,
            "delta_corrupt",
            cache_dir=cache_dir,
            out_exe=delta_exe,
            debug="none",
            extra_env=verify_env,
        )
        self.assertNotEqual(exit_corrupt, exit_edit)
        g_corrupt = _generics_stats(d_corrupt)
        self.assertEqual(
            g_corrupt["keys_delta_reused"],
            0,
            f"expected 0 reused keys on corrupt delta cache, got {g_corrupt}",
        )
        self.assertGreaterEqual(
            s_corrupt["counters"]["partition_keys_recomputed"],
            8,
            f"expected full key recompute on corrupt delta cache, got {s_corrupt['counters']}",
        )

        # 5. Rollback switch AGNI_INTERNAL_CGU_KEY_DELTA=off recomputes all keys cleanly.
        write_mod(0, 31)
        s_off, d_off, exit_off = self._build_and_run(
            main_src,
            "delta_off",
            cache_dir=cache_dir,
            out_exe=delta_exe,
            debug="none",
            extra_env={"AGNI_INTERNAL_CGU_KEY_DELTA": "off"},
        )
        self.assertNotEqual(exit_off, exit_corrupt)
        g_off = _generics_stats(d_off)
        self.assertEqual(
            g_off["keys_delta_reused"],
            0,
            f"expected 0 reused keys when AGNI_INTERNAL_CGU_KEY_DELTA=off, got {g_off}",
        )
        self.assertGreaterEqual(
            s_off["counters"]["partition_keys_recomputed"],
            8,
            f"expected full key recompute when AGNI_INTERNAL_CGU_KEY_DELTA=off, got {s_off['counters']}",
        )

    def test_new_instance_edit_and_undo_with_demand_verify(self) -> None:
        ws = self.case_dir / "ws"
        ws.mkdir()

        (ws / "gen.agni").write_text(
            "module gen;\n"
            "pub struct Box<T: Copy>: Copy { val: T; }\n"
            "pub fn box_add<T: Copy>(x: T, acc: i32): i32 {\n"
            "    let b = Box<T> { val: x };\n"
            "    discard b;\n"
            "    return acc + 3;\n"
            "}\n",
            encoding="utf-8",
        )

        main_src = ws / "main.agni"
        base_main = (
            "module main;\n"
            "import gen;\n"
            "fn main(): i32 {\n"
            "    return gen::box_add<i32>(1, 4);\n"
            "}\n"
        )
        added_main = (
            "module main;\n"
            "import gen;\n"
            "fn main(): i32 {\n"
            "    return gen::box_add<i32>(1, 4) + gen::box_add<i64>(2 as i64, 5);\n"
            "}\n"
        )

        cache_dir = self.case_dir / "cache"
        demand_exe = self.case_dir / f"demand_app{EXE_EXT}"
        verify_env = {"AGNI_INTERNAL_VERIFY_DEMAND_GRAPH": "1"}

        main_src.write_text(base_main, encoding="utf-8")
        s_base, _, exit_base = self._build_and_run(
            main_src,
            "demand_base",
            cache_dir=cache_dir,
            out_exe=demand_exe,
            extra_env=verify_env,
        )
        base_instances = s_base["counters"]["instances_created"]

        main_src.write_text(added_main, encoding="utf-8")
        s_added, _, exit_added = self._build_and_run(
            main_src,
            "demand_added",
            cache_dir=cache_dir,
            out_exe=demand_exe,
            extra_env=verify_env,
        )
        added_instances = s_added["counters"]["instances_created"]
        oracle_added, _, oracle_exit_added = self._build_and_run(
            main_src,
            "demand_added_oracle",
            cache_dir=self.case_dir / "cache_oracle_added",
            no_incremental=True,
            extra_env=verify_env,
        )

        self.assertEqual(exit_added, oracle_exit_added)
        self.assertNotEqual(exit_added, exit_base)
        self.assertEqual(added_instances, oracle_added["counters"]["instances_created"])
        self.assertGreater(added_instances, base_instances)

        main_src.write_text(base_main, encoding="utf-8")
        s_undo, _, exit_undo = self._build_and_run(
            main_src,
            "demand_undo",
            cache_dir=cache_dir,
            out_exe=demand_exe,
            extra_env=verify_env,
        )
        self.assertEqual(exit_undo, exit_base)
        self.assertEqual(s_undo["counters"]["instances_created"], base_instances)

    def test_spindle_like_systems_and_job_determinism(self) -> None:
        ws = self.case_dir / "ws"
        ws.mkdir()

        comp_defs = "\n".join(
            f"pub struct Comp{i}: Copy {{ pub v{i}: i32; }}" for i in range(5)
        )
        (ws / "ecs.agni").write_text(
            "module ecs;\n"
            f"{comp_defs}\n"
            "pub struct Slot<T: Copy>: Copy { value: T; id: i32; }\n"
            "pub fn run_sys<T: Copy>(item: T, id: i32): i32 {\n"
            "    let s = Slot<T> { value: item, id: id };\n"
            "    discard s;\n"
            "    return id + 1;\n"
            "}\n",
            encoding="utf-8",
        )

        imports = []
        terms = []
        for idx in range(10):
            comp_idx = 0 if idx < 5 else (idx - 5)
            init_expr = f"ecs::Comp{comp_idx} {{ v{comp_idx}: {idx + 1} }}"
            (ws / f"sys_{idx}.agni").write_text(
                f"module sys_{idx};\n"
                "import ecs;\n"
                f"pub fn tick_{idx}(base: i32): i32 {{\n"
                f"    return ecs::run_sys<ecs::Comp{comp_idx}>({init_expr}, base + {idx});\n"
                "}\n",
                encoding="utf-8",
            )
            imports.append(f"import sys_{idx};")
            terms.append(f"sys_{idx}::tick_{idx}({idx + 1})")

        main_src = ws / "main.agni"
        main_src.write_text(
            "module main;\n"
            + "\n".join(imports)
            + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 97; }}\n",
            encoding="utf-8",
        )

        s_j1, _, exit_j1 = self._build_and_run(
            main_src,
            "ecs_j1",
            cache_dir=self.case_dir / "cache_j1",
            jobs=1,
            no_incremental=True,
        )
        s_j4, _, exit_j4 = self._build_and_run(
            main_src,
            "ecs_j4",
            cache_dir=self.case_dir / "cache_j4",
            jobs=4,
            no_incremental=True,
        )

        self.assertEqual(exit_j1, exit_j4)
        self.assertEqual(
            s_j1["counters"]["instances_created"],
            s_j4["counters"]["instances_created"],
        )
        self.assertEqual(s_j1["counters"]["instances"], s_j4["counters"]["instances"])
        self.assertEqual(s_j1["counters"]["user_instances_created"], 5)

    def test_body_sharing_guarded_observe_and_negative_d15(self) -> None:
        ws = self.case_dir / "ws"
        ws.mkdir()

        main_src = ws / "main.agni"
        main_src.write_text(
            "module main;\n"
            "fn phantom_val<T>(x: i32): i32 { return x + 7; }\n"
            "fn use_val<T>(x: T): T { return x; }\n"
            "fn main(): i32 {\n"
            "    let a = phantom_val<i32>(1);\n"
            "    let b = phantom_val<u64>(2);\n"
            "    let c = use_val<i32>(3);\n"
            "    let d = use_val<u32>(4 as u32) as i32;\n"
            "    return (a + b + c + d) % 97;\n"
            "}\n",
            encoding="utf-8",
        )

        obs_env = {"AGNI_INTERNAL_GENERIC_BODY_SHARING": "observe"}
        _, d_none, exit_none = self._build_and_run(
            main_src,
            "share_none",
            cache_dir=self.case_dir / "cache_none",
            debug="none",
            no_incremental=True,
            extra_env=obs_env,
        )
        _, d_lines, exit_lines = self._build_and_run(
            main_src,
            "share_lines",
            cache_dir=self.case_dir / "cache_lines",
            debug="lines",
            no_incremental=True,
            extra_env=obs_env,
        )

        self.assertEqual(exit_none, exit_lines)
        g_none = _generics_stats(d_none)
        g_lines = _generics_stats(d_lines)
        self.assertGreaterEqual(
            g_none["body_sharing_eligible"],
            2,
            f"expected body_sharing_eligible >= 2 under debug=none, got {g_none}",
        )
        self.assertGreaterEqual(
            g_none["body_sharing_shared"],
            1,
            f"expected body_sharing_shared >= 1 under debug=none, got {g_none}",
        )
        self.assertEqual(
            g_lines["body_sharing_shared"],
            0,
            f"expected body_sharing_shared == 0 under debug=lines (Drill 15), got {g_lines}",
        )


def _pop_cli_config() -> list[str]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    args = sys.argv[1:]
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        AGNI_BIN = Path(args[0]).resolve(strict=True)
        args = args[1:]
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args[0]).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
            args = args[1:]
    return [sys.argv[0], *args]


if __name__ == "__main__":
    unittest.main(argv=_pop_cli_config())

"""End-to-end verification of I02 opt-in incremental build function/object reuse."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))
BASE_AGNI = Path(os.environ.get("AGNI_BASE_BIN", REPO_ROOT / "build-i01-base" / ("agni.exe" if sys.platform == "win32" else "agni")))


def _write_multi_unit_fixture(root: Path, mod_count: int = 10, delta: int = 1) -> Path:
    src = root / "src"
    src.mkdir(parents=True, exist_ok=True)
    (root / "agni.toml").write_text(
        '[package]\nname = "i02_fixture"\nversion = "0.1.0"\n',
        encoding="utf-8",
    )
    imports = []
    calls = []
    for i in range(mod_count):
        val = delta if i == 0 else (i + 1)
        lines = [f"module m{i:02d};\n"]
        for k in range(5):
            lines.append(f"fn leaf_{k}(x: i32): i32 {{ let t = x + {val + k}; return t * 2; }}")
        lines.append(
            "pub fn eval(x: i32): i32 {\n"
            "    return leaf_0(x) + leaf_1(x) + leaf_2(x) + leaf_3(x) + leaf_4(x);\n"
            "}\n"
        )
        (src / f"m{i:02d}.agni").write_text("\n".join(lines), encoding="utf-8")
        imports.append(f"import m{i:02d};")
        calls.append(f"    total = total + m{i:02d}::eval({i});")
    main_src = (
        "module main;\n"
        "import std::io::stdio as io;\n"
        + "\n".join(imports)
        + "\n\npub fn main(): i32 {\n"
        "    var total: i32 = 0;\n"
        + "\n".join(calls)
        + '\n    discard io::println($"I02_OK:{total}");\n'
        "    return 0;\n"
        "}\n"
    )
    (src / "main.agni").write_text(main_src, encoding="utf-8")
    return root


def _edit_m00_private_leaf(root: Path, delta: int) -> None:
    lines = ["module m00;\n"]
    for k in range(5):
        lines.append(f"fn leaf_{k}(x: i32): i32 {{ let t = x + {delta + k}; return t * 2; }}")
    lines.append(
        "pub fn eval(x: i32): i32 {\n"
        "    return leaf_0(x) + leaf_1(x) + leaf_2(x) + leaf_3(x) + leaf_4(x);\n"
        "}\n"
    )
    (root / "src" / "m00.agni").write_text("\n".join(lines), encoding="utf-8")


def _run_build(
    agni: Path,
    proj: Path,
    cache_dir: Path,
    out_bin: Path,
    timings_path: Path,
    extra_env: dict[str, str] | None = None,
    extra_args: list[str] | None = None,
) -> tuple[subprocess.CompletedProcess[str], dict, dict]:
    env = dict(os.environ)
    env["AGNI_NO_DAEMON"] = "1"
    env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
    for k in (
        "AGNI_INTERNAL_BUILD_FN_REUSE",
        "AGNI_INTERNAL_SUMMARIES",
        "AGNI_INTERNAL_BUILD_REUSE_FAULT",
        "AGNI_INTERNAL_FN_REUSE",
    ):
        env.pop(k, None)
    if extra_env:
        env.update(extra_env)
    cmd = [
        str(agni),
        "build",
        str(proj / "src" / "main.agni"),
        "--module-root",
        str(proj / "src"),
        "--cache-root",
        str(cache_dir),
        "--timings",
        str(timings_path),
        "-o",
        str(out_bin),
    ]
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=120)
    timings = json.loads(timings_path.read_text(encoding="utf-8")) if timings_path.is_file() else {}
    detail_path = Path(str(timings_path) + ".detail.json")
    detail = json.loads(detail_path.read_text(encoding="utf-8")) if detail_path.is_file() else {}
    return proc, timings, detail


def _run_exe(exe: Path) -> str:
    proc = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    if proc.returncode != 0:
        raise AssertionError(f"exe failed rc={proc.returncode}: {proc.stderr}")
    return proc.stdout.strip()


class BuildReuseTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i02-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_observe_verify_use_and_body_check_reduction(self) -> None:
        proj = _write_multi_unit_fixture(self.tmp / "proj", mod_count=10, delta=1)
        cache_dir = self.tmp / "cache"
        exe = self.tmp / ("app.exe" if sys.platform == "win32" else "app")
        t_path = self.tmp / "timings.json"

        # 1. Fresh reference (--no-incremental) for delta=7
        _edit_m00_private_leaf(proj, 7)
        proc_ref, _, _ = _run_build(CAND_AGNI, proj, self.tmp / "ref-cache", exe, t_path, extra_args=["--no-incremental"])
        self.assertEqual(proc_ref.returncode, 0, proc_ref.stderr)
        expected_out = _run_exe(exe)
        self.assertTrue(expected_out.startswith("I02_OK:"), expected_out)

        # Reset to delta=1 and run baseline build with AGNI_INTERNAL_BUILD_FN_REUSE=use & SUMMARIES=off
        _edit_m00_private_leaf(proj, 1)
        proc0, _, _ = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={"AGNI_INTERNAL_BUILD_FN_REUSE": "use", "AGNI_INTERNAL_SUMMARIES": "off"},
        )
        self.assertEqual(proc0.returncode, 0, proc0.stderr)
        out1 = _run_exe(exe)
        self.assertNotEqual(out1, expected_out)

        # Verify build-demand.v1 was persisted
        demand_files = list((cache_dir / "build-demand-1").rglob("build-demand.v1"))
        self.assertEqual(len(demand_files), 1, f"expected 1 build-demand.v1, got {demand_files}")

        # Snapshot baseline cache so every mode runs from the exact same cache_dir path!
        cache_backup = self.tmp / "cache-backup"
        shutil.copytree(cache_dir, cache_backup)

        def restore_cache() -> None:
            shutil.rmtree(cache_dir, ignore_errors=True)
            shutil.copytree(cache_backup, cache_dir)

        # 2. Eager baseline (off, SUMMARIES=off) on delta=7
        restore_cache()
        _edit_m00_private_leaf(proj, 7)
        proc_eager, t_eager, _ = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={"AGNI_INTERNAL_BUILD_FN_REUSE": "off", "AGNI_INTERNAL_SUMMARIES": "off"},
        )
        self.assertEqual(proc_eager.returncode, 0, proc_eager.stderr)
        eager_bodies = int(t_eager["counters"].get("user_bodies_checked", t_eager["counters"]["bodies_checked"]))
        self.assertGreaterEqual(eager_bodies, 50)

        # 3. Observe mode on delta=7
        restore_cache()
        proc_obs, t_obs, d_obs = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={"AGNI_INTERNAL_BUILD_FN_REUSE": "observe", "AGNI_INTERNAL_SUMMARIES": "off"},
        )
        self.assertEqual(proc_obs.returncode, 0, proc_obs.stderr)
        bfr_obs = d_obs["build_fn_reuse"]
        self.assertEqual(bfr_obs["mode"], "observe")
        self.assertGreaterEqual(bfr_obs["predicted_skips"], 45)
        self.assertEqual(bfr_obs["adopted_skips"], 0)
        self.assertEqual(bfr_obs["observe_overpredicted"], 0)
        self.assertEqual(bfr_obs["observe_actual_hits"], bfr_obs["predicted_skips"])

        # 4. Verify mode on delta=7
        restore_cache()
        proc_ver, _, d_ver = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={"AGNI_INTERNAL_BUILD_FN_REUSE": "verify", "AGNI_INTERNAL_SUMMARIES": "off"},
        )
        self.assertEqual(proc_ver.returncode, 0, proc_ver.stderr)
        self.assertEqual(d_ver["build_fn_reuse"]["mode"], "verify")
        self.assertEqual(_run_exe(exe), expected_out)

        # 5. Use mode on delta=7: MUST achieve >= 30% fewer bodies_checked AND real CGU reuse!
        restore_cache()
        proc_use, t_use, d_use = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={"AGNI_INTERNAL_BUILD_FN_REUSE": "use", "AGNI_INTERNAL_SUMMARIES": "off"},
        )
        self.assertEqual(proc_use.returncode, 0, proc_use.stderr)
        use_bodies = int(t_use["counters"].get("user_bodies_checked", t_use["counters"]["bodies_checked"]))
        cgus_reused = int(t_use["counters"]["cgus_reused"])
        bfr_use = d_use["build_fn_reuse"]
        self.assertEqual(bfr_use["mode"], "use")
        self.assertGreaterEqual(bfr_use["adopted_skips"], 45)
        self.assertGreaterEqual(cgus_reused, 9)
        reduction = (eager_bodies - use_bodies) / eager_bodies
        self.assertGreaterEqual(
            reduction,
            0.30,
            f"expected >=30% fewer bodies_checked, got eager={eager_bodies} use={use_bodies} ({reduction:.1%})",
        )
        self.assertEqual(_run_exe(exe), expected_out)

        # 6. Drill D05: object disappears between plan and acquisition -> SummaryStale retry -> exact output!
        restore_cache()
        proc_d05, t_d05, d_d05 = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={
                "AGNI_INTERNAL_BUILD_FN_REUSE": "use",
                "AGNI_INTERNAL_SUMMARIES": "off",
                "AGNI_INTERNAL_BUILD_REUSE_FAULT": "drop-object",
            },
        )
        self.assertEqual(proc_d05.returncode, 0, proc_d05.stderr)
        self.assertGreaterEqual(int(d_d05.get("retry_count", 0)), 1, f"expected retry_count>=1: {d_d05}")
        self.assertEqual(_run_exe(exe), expected_out)

        # 7. Drill D02: corrupt build-demand.v1 -> safe fallback -> exact output!
        restore_cache()
        for df in (cache_dir / "build-demand-1").rglob("build-demand.v1"):
            df.write_text("corrupted-truncated-header\n", encoding="utf-8")
        proc_d02, _, d_d02 = _run_build(
            CAND_AGNI, proj, cache_dir, exe, t_path,
            extra_env={"AGNI_INTERNAL_BUILD_FN_REUSE": "use", "AGNI_INTERNAL_SUMMARIES": "off"},
        )
        self.assertEqual(proc_d02.returncode, 0, proc_d02.stderr)
        self.assertEqual(d_d02["build_fn_reuse"]["adopted_skips"], 0)
        self.assertEqual(_run_exe(exe), expected_out)

    def test_old_new_old_new_rollback_and_default_summaries_coexistence(self) -> None:
        if not BASE_AGNI.is_file():
            self.skipTest(f"baseline compiler missing: {BASE_AGNI}")
        proj = _write_multi_unit_fixture(self.tmp / "rb", mod_count=6, delta=1)
        shared_cache = self.tmp / "shared-cache"
        exe = self.tmp / ("rb.exe" if sys.platform == "win32" else "rb")
        t_path = self.tmp / "rb-timings.json"

        seq = [
            (BASE_AGNI, 2, {}),
            (CAND_AGNI, 3, {"AGNI_INTERNAL_BUILD_FN_REUSE": "use"}),
            (CAND_AGNI, 4, {"AGNI_INTERNAL_BUILD_FN_REUSE": "off"}),
            (BASE_AGNI, 5, {}),
            (CAND_AGNI, 6, {"AGNI_INTERNAL_BUILD_FN_REUSE": "use"}),
        ]
        for compiler, delta, env in seq:
            _edit_m00_private_leaf(proj, delta)
            proc, _, _ = _run_build(compiler, proj, shared_cache, exe, t_path, extra_env=env)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            got = _run_exe(exe)
            # Compare against fresh --no-incremental build
            ref_exe = self.tmp / ("rb-ref.exe" if sys.platform == "win32" else "rb-ref")
            proc_ref, _, _ = _run_build(BASE_AGNI, proj, self.tmp / f"ref-{delta}", ref_exe, t_path, extra_args=["--no-incremental"])
            self.assertEqual(proc_ref.returncode, 0, proc_ref.stderr)
            self.assertEqual(got, _run_exe(ref_exe))


if __name__ == "__main__":
    unittest.main(verbosity=2)

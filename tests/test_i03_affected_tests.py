"""End-to-end verification of I03 native C++ affected-test selection (`agni test --affected`)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


def _run_agni(cwd: Path, args: list[str], extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["AGNI_NO_DAEMON"] = "1"
    if extra_env:
        env.update(extra_env)
    return subprocess.run([str(CAND_AGNI), *args], cwd=str(cwd), capture_output=True, text=True, env=env, timeout=120)


def _create_warp_pilot(root: Path) -> Path:
    (root / "src").mkdir(parents=True, exist_ok=True)
    (root / "tests").mkdir(parents=True, exist_ok=True)
    (root / "fixtures").mkdir(parents=True, exist_ok=True)
    (root / "agni.toml").write_text('[package]\nname = "warp_pilot"\nversion = "0.1.0"\n', encoding="utf-8")
    (root / "fixtures" / "sample.txt").write_text("v1\n", encoding="utf-8")
    (root / "src" / "mapper.agni").write_text(
        "module mapper;\n"
        "pub fn scale(x: i32): i32 { return x * 2; }\n"
        'test "mapper unit" {\n'
        "    assert(scale(3) == 6);\n"
        "}\n",
        encoding="utf-8",
    )
    (root / "src" / "cli_helper.agni").write_text(
        "module cli_helper;\n"
        "pub fn flag_value(): i32 { return 7; }\n"
        'test "cli unit" {\n'
        "    assert(flag_value() == 7);\n"
        "}\n",
        encoding="utf-8",
    )
    (root / "src" / "lib.agni").write_text(
        "module lib;\n"
        "pub fn version_tag(): i32 { return 1; }\n",
        encoding="utf-8",
    )
    (root / "tests" / "mapper_int.agni").write_text(
        "module mapper_int;\n"
        "import warp_pilot::mapper;\n"
        "fn main(): i32 {\n"
        "    if (mapper::scale(4) != 8) { return 1; }\n"
        "    return 0;\n"
        "}\n",
        encoding="utf-8",
    )
    (root / "tests" / "cli_int.agni").write_text(
        "module cli_int;\n"
        "import warp_pilot::cli_helper;\n"
        "fn main(): i32 {\n"
        "    if (cli_helper::flag_value() != 7) { return 1; }\n"
        "    return 0;\n"
        "}\n",
        encoding="utf-8",
    )
    return root


class AffectedTestsIntegration(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i03-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_warp_mapper_selection_explain_report_and_planted_fault_recall(self) -> None:
        proj = _create_warp_pilot(self.tmp / "warp")

        # 1. Baseline full green run creates .agni/test-impact-graph.v1
        p0 = _run_agni(proj, ["test"])
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        self.assertTrue((proj / ".agni" / "test-impact-graph.v1").is_file())

        # 2. No changes -> affected selects 0 tests
        rep0 = self.tmp / "rep0.json"
        p_none = _run_agni(proj, ["test", "--affected", "--list", "--json", "--impact-report", str(rep0)])
        self.assertEqual(p_none.returncode, 0, p_none.stderr)
        listed0 = json.loads(p_none.stdout)
        self.assertEqual(listed0["selection_reason"], "affected_no_changes")
        self.assertEqual(len(listed0["tests"]), 0)
        self.assertEqual(len(listed0["programs"]), 0)

        # 3. Private body edit to src/mapper.agni (unchanged signature) -> selects ONLY mapper unit + mapper_int!
        (proj / "src" / "mapper.agni").write_text(
            "module mapper;\n"
            "pub fn scale(x: i32): i32 { let y = x; return y * 2; }\n"
            'test "mapper unit" {\n'
            "    assert(scale(3) == 6);\n"
            "}\n",
            encoding="utf-8",
        )
        rep1 = self.tmp / "rep1.json"
        p_aff = _run_agni(proj, ["test", "--affected", "--list", "--json", "--explain-affected", "--impact-report", str(rep1)])
        self.assertEqual(p_aff.returncode, 0, p_aff.stderr)
        listed1 = json.loads(p_aff.stdout)
        self.assertEqual(listed1["selection_reason"], "affected_graph_selected")
        unit_ids = [t["id"] for t in listed1["tests"]]
        prog_ids = [p["id"] for p in listed1["programs"]]
        self.assertEqual(unit_ids, ["unit::mapper::mapper unit"])
        self.assertEqual(prog_ids, ["program::tests/mapper_int.agni"])
        rep_data = json.loads(rep1.read_text(encoding="utf-8"))
        self.assertEqual(rep_data["schema"], "agni-test-impact-report/1")
        self.assertFalse(rep_data["fallback_full"])
        self.assertEqual(rep_data["selected_count"], 2)
        self.assertEqual(rep_data["excluded_count"], 2)

        # 4. Planted fault in src/mapper.agni -> --affected MUST catch the failure (100% recall)!
        (proj / "src" / "mapper.agni").write_text(
            "module mapper;\n"
            "pub fn scale(x: i32): i32 { return x * 3; }\n"
            'test "mapper unit" {\n'
            "    assert(scale(3) == 6);\n"
            "}\n",
            encoding="utf-8",
        )
        p_fail = _run_agni(proj, ["test", "--affected", "--explain-affected"])
        self.assertNotEqual(p_fail.returncode, 0, "planted mapper bug must fail under --affected")
        self.assertIn("[affected]", p_fail.stderr)
        self.assertIn("unit::mapper::mapper unit", p_fail.stderr)

        # 5. Manifest edit (agni.toml) -> must trigger full conservative fallback!
        (proj / "agni.toml").write_text('[package]\nname = "warp_pilot"\nversion = "0.1.1"\n', encoding="utf-8")
        rep_man = self.tmp / "rep_man.json"
        p_man = _run_agni(proj, ["test", "--affected", "--list", "--json", "--impact-report", str(rep_man)])
        self.assertEqual(p_man.returncode, 0, p_man.stderr)
        rep_man_data = json.loads(rep_man.read_text(encoding="utf-8"))
        self.assertTrue(rep_man_data["fallback_full"])
        self.assertTrue(
            rep_man_data["fallback_reason"].startswith("global_trigger:"),
            rep_man_data["fallback_reason"],
        )

    def test_sparse_100_test_pilot_selects_under_20_percent(self) -> None:
        proj = self.tmp / "sparse100"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "sparse100"\nversion = "0.1.0"\n', encoding="utf-8")
        imports = []
        for i in range(25):
            lines = [f"module m{i:02d};", f"pub fn val(x: i32): i32 {{ return x + {i}; }}"]
            for k in range(4):
                lines.append(f'test "t{i:02d}_{k}" {{ assert(val({k}) == {k + i}); }}')
            (proj / "src" / f"m{i:02d}.agni").write_text("\n".join(lines) + "\n", encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn root_id(): i32 { return 0; }\n", encoding="utf-8")

        p0 = _run_agni(proj, ["test"])
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)

        # Edit ONLY m03.agni (4 of 100 tests affected = 4% <= 20% target)
        (proj / "src" / "m03.agni").write_text(
            "module m03;\n"
            "pub fn val(x: i32): i32 { let y = x; return y + 3; }\n"
            + "\n".join(f'test "t03_{k}" {{ assert(val({k}) == {k + 3}); }}' for k in range(4))
            + "\n",
            encoding="utf-8",
        )
        rep = self.tmp / "sparse_rep.json"
        p1 = _run_agni(proj, ["test", "--affected", "--impact-report", str(rep)])
        self.assertEqual(p1.returncode, 0, p1.stdout + p1.stderr)
        data = json.loads(rep.read_text(encoding="utf-8"))
        self.assertFalse(data["fallback_full"])
        self.assertEqual(data["total_inventory"], 100)
        self.assertEqual(data["selected_count"], 4)
        self.assertLessEqual(data["selected_count"] / data["total_inventory"], 0.20)

    def test_cr080_fail_fast_persists_unit_and_preserves_unrun_integration(self) -> None:
        proj = self.tmp / "cr080"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cr080"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text(
            'module lib;\ntest "u_fail" { assert(1 == 2); }\n',
            encoding="utf-8",
        )
        (proj / "tests" / "i_fail.agni").write_text(
            "module i_fail;\nfn main(): i32 { return 1; }\n",
            encoding="utf-8",
        )
        # Seed both failures in the ledger.
        p_all = _run_agni(proj, ["test"])
        self.assertNotEqual(p_all.returncode, 0)
        # Run fail-fast: stops at unit failure before integration program runs.
        p_ff = _run_agni(proj, ["test", "--fail-fast"])
        self.assertNotEqual(p_ff.returncode, 0)
        # Both unit failure AND older unrun integration failure must remain selectable.
        p_list = _run_agni(proj, ["test", "--failed", "--list", "--json"])
        self.assertEqual(p_list.returncode, 0, p_list.stderr)
        listed = json.loads(p_list.stdout)
        self.assertIn("unit::lib::u_fail", [t["id"] for t in listed["tests"]])
        self.assertIn("program::tests/i_fail.agni", [p["id"] for p in listed["programs"]])

    def test_cr081_and_cr083_timings_excluded_from_baseline_and_watch(self) -> None:
        proj = self.tmp / "cr081_083"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cr081_083"\nversion = "0.1.0"\n', encoding="utf-8")
        src = proj / "src" / "lib.agni"
        src.write_text('module lib;\ntest "ok_t" { assert(1 == 1); }\n', encoding="utf-8")
        timings = proj / "timings.json"

        # Writing timings inside workspace must still publish a clean green baseline.
        p0 = _run_agni(proj, ["test", "--timings", str(timings)])
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        self.assertTrue(timings.is_file())
        p_aff = _run_agni(proj, ["test", "--affected", "--list", "--json", "--timings", str(timings)])
        self.assertEqual(p_aff.returncode, 0, p_aff.stderr)
        self.assertEqual(json.loads(p_aff.stdout)["selection_reason"], "affected_no_changes")

        # Watch mode must ignore its own timings output and still restart when a neighbor source changes.
        env = dict(os.environ)
        env["AGNI_NO_DAEMON"] = "1"
        env["AGNI_WATCH_MAX_CYCLES"] = "2"
        proc = subprocess.Popen(
            [str(CAND_AGNI), "test", "--watch", "--timings", str(timings)],
            cwd=str(proj),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )

        def _touch_source() -> None:
            time.sleep(1.5)
            src.write_text('module lib;\ntest "ok_t" { assert(2 == 2); }\n', encoding="utf-8")

        t = threading.Thread(target=_touch_source, daemon=True)
        t.start()
        out, err = proc.communicate(timeout=120)
        t.join(timeout=5)
        self.assertEqual(proc.returncode, 0, out + err)
        self.assertIn("[watch gen=1]", err)
        self.assertIn("[watch gen=2]", err)

    def test_cr084_bundled_vs_standalone_env_args(self) -> None:
        proj = self.tmp / "cr084"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cr084"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn v(): i32 { return 1; }\n", encoding="utf-8")
        (proj / "tests" / "check_args.agni").write_text(
            "module check_args;\n"
            "import std::env;\n"
            "import std::io;\n"
            "fn main(): i32 {\n"
            "    let argv = env::args();\n"
            "    discard io::println($\"argc={argv.len()}\");\n"
            "    if (argv.len() > 0) {\n"
            "        discard io::println($\"arg0={argv[0].to_string_lossy()}\");\n"
            "    }\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        (proj / "tests" / "plain_peer.agni").write_text(
            "module plain_peer;\nfn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        p_def = _run_agni(proj, ["test", "--json"])
        self.assertEqual(p_def.returncode, 0, p_def.stdout + p_def.stderr)
        p_sep = _run_agni(proj, ["test", "--json"], extra_env={"AGNI_SEPARATE_TEST_BINS": "1"})
        self.assertEqual(p_sep.returncode, 0, p_sep.stdout + p_sep.stderr)
        def_tests = {t["path"]: t["stdout"] for t in json.loads(p_def.stdout)["tests"]}
        sep_tests = {t["path"]: t["stdout"] for t in json.loads(p_sep.stdout)["tests"]}
        self.assertNotIn("--agni-run-prog=", def_tests["tests/check_args.agni"])
        self.assertEqual(def_tests["tests/check_args.agni"], sep_tests["tests/check_args.agni"])

    def test_cr085_injected_marker_fails(self) -> None:
        cases = {
            "out_of_order": 'discard io::println("agni-test-begin 99");',
            "duplicate_begin": 'discard io::println("agni-test-begin 0");',
            "stray_end": 'discard io::println("agni-test-end 99");',
            "malformed_begin": 'discard io::println("agni-test-begin abc");',
        }
        for name, stmt in cases.items():
            with self.subTest(case=name):
                proj = self.tmp / f"cr085_{name}"
                (proj / "src").mkdir(parents=True, exist_ok=True)
                (proj / "agni.toml").write_text(f'[package]\nname = "cr085_{name}"\nversion = "0.1.0"\n', encoding="utf-8")
                (proj / "src" / "lib.agni").write_text(
                    "module lib;\n"
                    "import std::io;\n"
                    f'test "{name}" {{ {stmt} }}\n',
                    encoding="utf-8",
                )
                p = _run_agni(proj, ["test"])
                self.assertNotEqual(p.returncode, 0, f"marker case {name} must not pass cleanly: {p.stdout}\n{p.stderr}")

    def test_cr086_complete_empty_discovery_clears_stale_unit_id(self) -> None:
        proj = self.tmp / "cr086"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cr086"\nversion = "0.1.0"\n', encoding="utf-8")
        src = proj / "src" / "lib.agni"
        src.write_text('module lib;\ntest "gone_later" { assert(1 == 2); }\n', encoding="utf-8")
        p_fail = _run_agni(proj, ["test"])
        self.assertNotEqual(p_fail.returncode, 0)

        # Filtered run must keep stale failing unit ID.
        p_filt = _run_agni(proj, ["test", "no_such_match"])
        self.assertNotEqual(p_filt.returncode, 0)
        p_still = _run_agni(proj, ["test", "--failed", "--list", "--json"])
        self.assertEqual(p_still.returncode, 0, p_still.stderr)
        self.assertIn("unit::lib::gone_later", [t["id"] for t in json.loads(p_still.stdout)["tests"]])

        # Remove the last failing unit test completely: complete empty discovery clears stale ID.
        src.write_text("module lib;\npub fn ok(): i32 { return 1; }\n", encoding="utf-8")
        p_run = _run_agni(proj, ["test", "--failed"])
        self.assertEqual(p_run.returncode, 0, p_run.stdout + p_run.stderr)
        p_after = _run_agni(proj, ["test", "--failed", "--list", "--json"])
        self.assertEqual(p_after.returncode, 0, p_after.stderr)
        self.assertEqual(json.loads(p_after.stdout)["tests"], [])

    def test_cr087_empty_dir_vs_discovery_error(self) -> None:
        proj_ok = self.tmp / "cr087_ok"
        (proj_ok / "src").mkdir(parents=True, exist_ok=True)
        (proj_ok / "tests").mkdir(parents=True, exist_ok=True)
        (proj_ok / "agni.toml").write_text('[package]\nname = "cr087_ok"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj_ok / "src" / "lib.agni").write_text('module lib;\ntest "t" { assert(true); }\n', encoding="utf-8")
        p_ok = _run_agni(proj_ok, ["test"])
        self.assertEqual(p_ok.returncode, 0, p_ok.stdout + p_ok.stderr)

        proj_bad = self.tmp / "cr087_bad"
        (proj_bad / "src").mkdir(parents=True, exist_ok=True)
        (proj_bad / "agni.toml").write_text('[package]\nname = "cr087_bad"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj_bad / "src" / "lib.agni").write_text('module lib;\ntest "t" { assert(true); }\n', encoding="utf-8")
        # Regular file where tests/ directory is expected forces a discovery error.
        (proj_bad / "tests").write_text("not a directory\n", encoding="utf-8")
        p_bad = _run_agni(proj_bad, ["test"])
        self.assertNotEqual(p_bad.returncode, 0)
        self.assertFalse((proj_bad / ".agni" / "test-affected-baseline.v1").is_file())

    def test_cr088_nonzero_exit_after_complete_markers_and_skip_preserved(self) -> None:
        proj_skip = self.tmp / "cr088_skip"
        (proj_skip / "src").mkdir(parents=True, exist_ok=True)
        (proj_skip / "agni.toml").write_text('[package]\nname = "cr088_skip"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj_skip / "src" / "lib.agni").write_text(
            "module lib;\n"
            "import std::test::skip;\n"
            'test "skipped_case" { skip("intentional"); }\n',
            encoding="utf-8",
        )
        p_skip = _run_agni(proj_skip, ["test", "--json"])
        self.assertEqual(p_skip.returncode, 0, p_skip.stdout + p_skip.stderr)
        cases = json.loads(p_skip.stdout)["test_cases"]
        self.assertEqual(len(cases), 1)
        self.assertEqual(cases[0]["status"], "skipped")

        # Real nonzero teardown via C atexit handler after all end markers complete.
        proj_teardown = self.tmp / "cr088_teardown"
        (proj_teardown / "src").mkdir(parents=True, exist_ok=True)
        (proj_teardown / "csrc").mkdir(parents=True, exist_ok=True)
        (proj_teardown / "agni.toml").write_text(
            '[package]\nname = "cr088_teardown"\nversion = "0.1.0"\n\n'
            '[c-source.teardown]\n'
            'path = "csrc"\n'
            'files = ["td.c"]\n'
            'headers = ["td.h"]\n'
            'module = "teardown"\n',
            encoding="utf-8",
        )
        (proj_teardown / "csrc" / "td.h").write_text(
            "void register_teardown_fail(void);\n",
            encoding="utf-8",
        )
        (proj_teardown / "csrc" / "td.c").write_text(
            "#include <stdio.h>\n"
            "#include <stdlib.h>\n"
            '#include "td.h"\n'
            "static void td_fail(void) {\n"
            '    fputs("teardown boom\\n", stderr);\n'
            "    fflush(stderr);\n"
            "    _Exit(7);\n"
            "}\n"
            "void register_teardown_fail(void) { atexit(td_fail); }\n",
            encoding="utf-8",
        )
        (proj_teardown / "src" / "lib.agni").write_text(
            "module lib;\n"
            "import teardown;\n"
            'test "passes_before_teardown" {\n'
            "    unsafe { teardown::register_teardown_fail(); }\n"
            "    assert(1 == 1);\n"
            "}\n",
            encoding="utf-8",
        )
        p_td = _run_agni(proj_teardown, ["test"])
        self.assertNotEqual(p_td.returncode, 0, "nonzero exit after end markers must fail the batch")
        self.assertIn("teardown boom", p_td.stderr)
        self.assertIn("code 7", p_td.stderr)

    def test_cr089_active_features_in_baseline_identity(self) -> None:
        proj = self.tmp / "cr089"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text(
            '[package]\nname = "cr089"\nversion = "0.1.0"\n\n'
            "[features]\n"
            "default = []\n"
            "alpha = []\n"
            "beta = []\n",
            encoding="utf-8",
        )
        (proj / "src" / "lib.agni").write_text('module lib;\ntest "ok" { assert(true); }\n', encoding="utf-8")

        p0 = _run_agni(proj, ["test", "--features", "alpha,beta"])
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)

        # Identical feature set in different order reuses baseline.
        p_same = _run_agni(proj, ["test", "--affected", "--list", "--json", "--features", "beta,alpha"])
        self.assertEqual(p_same.returncode, 0, p_same.stderr)
        self.assertEqual(json.loads(p_same.stdout)["selection_reason"], "affected_no_changes")

        # Toggling one enabled feature with unchanged sources forces fresh selection.
        p_diff = _run_agni(proj, ["test", "--affected", "--list", "--json", "--features", "alpha"])
        self.assertEqual(p_diff.returncode, 0, p_diff.stderr)
        self.assertEqual(json.loads(p_diff.stdout)["selection_reason"], "affected_fallback_no_baseline")

    def test_cr090_watch_reloads_manifest_features(self) -> None:
        proj = self.tmp / "cr090"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        manifest = proj / "agni.toml"
        manifest.write_text(
            '[package]\nname = "cr090"\nversion = "0.1.0"\n\n'
            "[features]\n"
            "default = []\n"
            "extra = []\n",
            encoding="utf-8",
        )
        (proj / "src" / "lib.agni").write_text(
            "module lib;\n"
            'test "only_extra" {\n'
            '    @build::feature("extra") { assert(1 == 2); }\n'
            "    assert(true);\n"
            "}\n",
            encoding="utf-8",
        )
        env = dict(os.environ)
        env["AGNI_NO_DAEMON"] = "1"
        env["AGNI_WATCH_MAX_CYCLES"] = "2"
        proc = subprocess.Popen(
            [str(CAND_AGNI), "test", "--watch"],
            cwd=str(proj),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
        )
        lines: list[str] = []
        mutated = False
        assert proc.stdout is not None
        deadline = time.monotonic() + 120.0
        for line in proc.stdout:
            lines.append(line)
            if not mutated and "test result: ok." in line:
                mutated = True
                manifest.write_text(
                    '[package]\nname = "cr090"\nversion = "0.1.0"\n\n'
                    "[features]\n"
                    'default = ["extra"]\n'
                    "extra = []\n",
                    encoding="utf-8",
                )
            if time.monotonic() > deadline:
                proc.kill()
                break
        proc.stdout.close()
        proc.wait(timeout=30)
        combined = "".join(lines)
        self.assertTrue(mutated, f"first watch cycle never completed cleanly:\n{combined}")
        # Second cycle reloaded default=["extra"] and ran failing only_extra test.
        self.assertNotEqual(proc.returncode, 0, combined)
        self.assertIn("only_extra", combined)

    def test_cr091_truncated_sidecar_is_rejected_and_relisted(self) -> None:
        proj = self.tmp / "cr091"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cr091"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text(
            'module lib;\ntest "alpha" { assert(true); }\ntest "beta" { assert(true); }\n',
            encoding="utf-8",
        )
        p0 = _run_agni(proj, ["test"])
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        sidecars = list((proj / ".agni" / "build").rglob("*.agni-test-list.v1"))
        self.assertTrue(sidecars, "expected discovery sidecar")
        sc = sidecars[0]
        # Truncate sidecar mid-line; next run must reject it and relist both tests.
        text = sc.read_text(encoding="utf-8")
        sc.write_text(text[:-1], encoding="utf-8")
        p1 = _run_agni(proj, ["test", "--list", "--json"])
        self.assertEqual(p1.returncode, 0, p1.stderr)
        listed = [t["id"] for t in json.loads(p1.stdout)["tests"]]
        self.assertEqual(listed, ["unit::lib::alpha", "unit::lib::beta"])

    def test_cr092_changed_nested_fixture_selects_consumer(self) -> None:
        proj = self.tmp / "cr092"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests" / "fixtures").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cr092"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn v(): i32 { return 1; }\n", encoding="utf-8")
        nested = proj / "tests" / "fixtures" / "nested.agni"
        nested.write_text("module nested;\npub fn k(): i32 { return 1; }\n", encoding="utf-8")
        (proj / "tests" / "consumer.agni").write_text(
            'module consumer;\nfn main(): i32 {\n    let _txt = @build::embed_text("fixtures/nested.agni");\n    return 0;\n}\n',
            encoding="utf-8",
        )
        (proj / "tests" / "other.agni").write_text("module other;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

        p0 = _run_agni(proj, ["test"])
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)

        # Case 1: WITH prior impact graph.
        nested.write_text("module nested;\npub fn k(): i32 { return 2; }\n", encoding="utf-8")
        p_graph = _run_agni(proj, ["test", "--affected", "--list", "--json"])
        self.assertEqual(p_graph.returncode, 0, p_graph.stderr)
        g_progs = [p["id"] for p in json.loads(p_graph.stdout)["programs"]]
        self.assertIn("program::tests/consumer.agni", g_progs)

        # Case 2: WITHOUT prior impact graph (fallback selection path).
        (proj / ".agni" / "test-impact-graph.v1").unlink()
        p_fb = _run_agni(proj, ["test", "--affected", "--list", "--json"])
        self.assertEqual(p_fb.returncode, 0, p_fb.stderr)
        fb_progs = [p["id"] for p in json.loads(p_fb.stdout)["programs"]]
        self.assertIn("program::tests/consumer.agni", fb_progs)

    def test_cr093_self_name_dep_alias_warns_consistently(self) -> None:
        dep = self.tmp / "cr093_dep"
        (dep / "src").mkdir(parents=True, exist_ok=True)
        (dep / "agni.toml").write_text('[package]\nname = "other_dep"\nversion = "0.1.0"\n', encoding="utf-8")
        (dep / "src" / "lib.agni").write_text("module lib;\npub fn who(): i32 { return 42; }\n", encoding="utf-8")

        proj = self.tmp / "cr093_app"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text(
            '[package]\nname = "dup"\nversion = "0.1.0"\n\n'
            f'[dependencies]\ndup = {{ path = "{dep.as_posix()}" }}\n',
            encoding="utf-8",
        )
        (proj / "src" / "lib.agni").write_text(
            "module lib;\nimport dup;\npub fn from_src(): i32 { return dup::who(); }\n",
            encoding="utf-8",
        )
        (proj / "tests" / "check_dup.agni").write_text(
            "module check_dup;\nimport dup;\nfn main(): i32 { if (dup::who() != 42) { return 1; } return 0; }\n",
            encoding="utf-8",
        )
        p = _run_agni(proj, ["test"])
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("shadowed by dependency alias", p.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)

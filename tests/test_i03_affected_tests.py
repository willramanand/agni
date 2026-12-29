"""End-to-end verification of I03 native C++ affected-test selection (`agni test --affected`)."""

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


def _run_agni(cwd: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["AGNI_NO_DAEMON"] = "1"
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


if __name__ == "__main__":
    unittest.main(verbosity=2)

"""End-to-end verification of I07 dependency access reporting, diffing, and warm-cache policy enforcement (Drills D06 & D11)."""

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


class AccessPolicyCliTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i07-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_access_report_diff_and_warm_cache_policy_enforcement_d06_d11(self) -> None:
        proj = self.tmp / "app"
        dep = self.tmp / "helper_dep"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (dep / "src").mkdir(parents=True, exist_ok=True)

        (dep / "agni.toml").write_text('[package]\nname = "helper_dep"\nversion = "0.1.0"\n', encoding="utf-8")
        (dep / "src" / "lib.agni").write_text(
            "module helper_dep;\n"
            "import std::io::stdio as io;\n"
            "pub fn greet(): i32 {\n"
            '    discard io::println("DEP_HI");\n'
            "    return 42;\n"
            "}\n",
            encoding="utf-8",
        )

        (proj / "agni.toml").write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\n\n'
            '[dependencies]\nhelper_dep = { path = "../helper_dep" }\n',
            encoding="utf-8",
        )
        (proj / "src" / "main.agni").write_text(
            "module main;\n"
            "import helper_dep;\n"
            "fn main(): i32 {\n"
            "    let _v = helper_dep::greet();\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )

        # 0. Prepare path dependencies (`agni fetch`)
        p_fetch = _run_agni(proj, ["fetch"])
        self.assertEqual(p_fetch.returncode, 0, p_fetch.stdout + p_fetch.stderr)

        # 1. `agni access --format json` reports transitive `stdio` from helper_dep!
        p_acc = _run_agni(proj, ["access", "--format", "json"])
        self.assertEqual(p_acc.returncode, 0, p_acc.stdout + p_acc.stderr)
        rep1 = json.loads(p_acc.stdout)
        self.assertEqual(rep1["schema"], "agni-access-report/1")
        app_pkg = next(v for v in rep1["packages"].values() if v["name"] == "app")
        self.assertIn("stdio", app_pkg["transitive_runtime"])
        prev_json_path = self.tmp / "prev_access.json"
        prev_json_path.write_text(p_acc.stdout, encoding="utf-8")

        # 2. Build and run cleanly (warms no-op build cache + check cache!)
        p_build1 = _run_agni(proj, ["build"])
        self.assertEqual(p_build1.returncode, 0, p_build1.stdout + p_build1.stderr)
        p_run1 = _run_agni(proj, ["run"])
        self.assertEqual(p_run1.returncode, 0, p_run1.stdout + p_run1.stderr)
        self.assertIn("DEP_HI", p_run1.stdout)
        p_chk1 = _run_agni(proj, ["check"])
        self.assertEqual(p_chk1.returncode, 0, p_chk1.stdout + p_chk1.stderr)

        # 3. Drill D06 & D11: Policy-only edit adding enforcing `agni-access.toml` denying `stdio`
        #    MUST reject warm cached `build`, `run`, AND `check` BEFORE returning cached success or launching binary!
        (proj / "agni-access.toml").write_text(
            'version = 1\nmode = "enforce"\ndefault = "deny"\nunknown = "deny"\n',
            encoding="utf-8",
        )
        p_build_denied = _run_agni(proj, ["build"])
        self.assertNotEqual(p_build_denied.returncode, 0, "warm build must be rejected by enforcing policy")
        self.assertIn("PKG0951", p_build_denied.stderr)
        self.assertIn("stdio", p_build_denied.stderr)

        p_run_denied = _run_agni(proj, ["run"])
        self.assertNotEqual(p_run_denied.returncode, 0, "warm run must be rejected BEFORE launching binary")
        self.assertNotIn("DEP_HI", p_run_denied.stdout)
        self.assertIn("PKG0951", p_run_denied.stderr)

        p_chk_denied = _run_agni(proj, ["check"])
        self.assertNotEqual(p_chk_denied.returncode, 0, "warm check must be rejected by enforcing policy")
        self.assertIn("PKG0951", p_chk_denied.stderr)

        # 4. Granting exact path `via = ["helper_dep"]` for `stdio` restores build + run!
        (proj / "agni-access.toml").write_text(
            'version = 1\nmode = "enforce"\ndefault = "deny"\nunknown = "deny"\n\n'
            '[[grant]]\nmember = "app"\nvia = ["helper_dep"]\npackage = "helper_dep"\nscope = "runtime"\nallow = ["stdio"]\n',
            encoding="utf-8",
        )
        p_run_ok = _run_agni(proj, ["run"])
        self.assertEqual(p_run_ok.returncode, 0, p_run_ok.stdout + p_run_ok.stderr)
        self.assertIn("DEP_HI", p_run_ok.stdout)

        # 5. Private body edit adding `std::env::var_str` inside helper_dep -> `agni access --diff` detects new `env.read`
        #    AND enforcing build immediately rejects it!
        (dep / "src" / "lib.agni").write_text(
            "module helper_dep;\n"
            "import std::io::stdio as io;\n"
            "import std::env;\n"
            "pub fn greet(): i32 {\n"
            '    discard env::var_str("USER");\n'
            '    discard io::println("DEP_HI");\n'
            "    return 42;\n"
            "}\n",
            encoding="utf-8",
        )
        p_diff = _run_agni(proj, ["access", "--format", "json", "--diff", str(prev_json_path)])
        self.assertEqual(p_diff.returncode, 0, p_diff.stderr)
        diff_data = json.loads(p_diff.stdout)
        self.assertEqual(diff_data["schema"], "agni-access-diff/1")
        added_any = any("env.read" in cats for cats in diff_data["added_runtime"].values())
        self.assertTrue(added_any, f"expected env.read in added_runtime: {diff_data}")

        p_build_priv_denied = _run_agni(proj, ["build"])
        self.assertNotEqual(p_build_priv_denied.returncode, 0, "private-body new env.read must fail enforcing build")
        self.assertIn("env.read", p_build_priv_denied.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)

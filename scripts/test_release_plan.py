"""Unit tests and a temporary Git history for the automated release policy."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("plan", Path(__file__).with_name("release_plan.py"))
plan = importlib.util.module_from_spec(spec)
spec.loader.exec_module(plan)


class Policy(unittest.TestCase):
    def test_cmake_inputs(self):
        for name in ("Toolchain", "CompilerTargets", "Runtime", "ToolTargets", "FormatterBootstrap", "Install"):
            self.assertTrue(plan.releasable([f"cmake/{name}.cmake"]), name)
        self.assertFalse(plan.releasable(["cmake/tests/Unit.cmake", "cmake/Quality.cmake"]))

    def test_versions(self):
        self.assertEqual(plan.next_version("0.3.9", ["fix: draw"]), "0.3.10")
        self.assertEqual(plan.next_version("0.3.9", ["feat(ui): click"]), "0.4.0")
        self.assertEqual(plan.next_version("0.3.9", ["api!: change"]), "0.4.0")
        self.assertEqual(plan.next_version("1.3.9", ["BREAKING CHANGE: fields"]), "2.0.0")
        for invalid in ["v1", "1.0.0+build", "00.2.0", "1.0.0\nship=true", "0.2.x"]:
            with self.assertRaises(ValueError):
                plan.checked(invalid)

    def test_log(self):
        entry = plan.entry("0.3.0", [("a" * 40, "@team [link](bad) <details>")])
        self.assertNotIn("@team", entry)
        self.assertNotIn("<details>", entry)
        self.assertNotIn("[link]", entry)

    def test_cycle(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / plan.SOURCE.relative_to(plan.ROOT)
            log = root / "CHANGELOG.md"
            source.parent.mkdir(parents=True, exist_ok=True)
            source.write_text("project(Agni VERSION 0.3.0 LANGUAGES CXX)\n", encoding="utf-8")
            env = {k: v for k, v in os.environ.items()
                   if not k.startswith("GIT_") and k != "GITHUB_OUTPUT"}

            def run(*args):
                subprocess.run(["git", *args], cwd=root, env=env, check=True,
                               stdout=subprocess.DEVNULL)

            def commit(subject):
                run("add", "-A")
                run("commit", "-m", subject)

            def bump(version, agni):
                source.write_text(source.read_text().replace("0.3.0", version))

            run("init", "-q")
            run("config", "user.name", "Release fixture")
            run("config", "user.email", "fixture@example.org")
            with patch.dict(os.environ, env, clear=True), patch.multiple(
                    plan, ROOT=root, SOURCE=source, CHANGELOG=log, bump=bump), patch.object(plan, "emit") as emit:
                args = plan.argparse.Namespace(initial_base=None, verify=None, notes=None, agni=None)
                log.write_text("# Changelog\n\n## 0.3.0\n\n- Earlier change\n")
                commit("initial")
                plan.prepare(args)
                emit.assert_called_with("0.3.0")
                run("tag", plan.PREFIX + "0.3.0")
                (root / "README.md").write_text("Docs")
                commit("docs: explain")
                plan.prepare(args)
                emit.assert_called_with(None)
                item = root / "src/main.cpp"
                item.parent.mkdir(parents=True, exist_ok=True)
                item.write_text("change")
                commit("feat: visible change")
                plan.prepare(args)
                emit.assert_called_with("0.4.0")
                self.assertIn("visible change", plan.notes("0.4.0"))
                self.assertNotIn("Earlier change", plan.notes("0.4.0"))
                commit("chore(release): 0.4.0")
                plan.prepare(args)
                emit.assert_called_with("0.4.0")
                args.verify = plan.PREFIX + "0.3.0"
                with self.assertRaises(ValueError):
                    plan.prepare(args)


if __name__ == "__main__":
    unittest.main()

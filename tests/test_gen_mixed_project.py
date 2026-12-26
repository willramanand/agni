"""Tests for scripts/gen_mixed_project.py.

Runs deterministically without requiring a compiler binary. When `AGNI_BIN` is set in the
environment (or passed as the first positional CLI arg), also runs live `agni check`,
`agni build --timings`, runtime exit-code verification, and invalid-edit rejection.

Usage:
    python -I -m unittest tests/test_gen_mixed_project.py
    python -I tests/test_gen_mixed_project.py path/to/agni.exe
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "scripts" / "gen_mixed_project.py"
EDITS = ("none", "private-body", "public", "new-instance", "invalid", "warning")


def _resolve_agni_bin() -> Path | None:
    env = os.environ.get("AGNI_BIN")
    if env:
        candidate = Path(env).resolve()
        return candidate if candidate.is_file() else None
    return None


AGNI_BIN: Path | None = _resolve_agni_bin()


def _run_gen(out: Path, edit: str = "none", salt: int = 1) -> dict:
    proc = subprocess.run(
        [sys.executable, "-I", str(GENERATOR), "--out", str(out), "--edit", edit, "--salt", str(salt)],
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(f"generator failed ({proc.returncode}): {proc.stdout}\n{proc.stderr}")
    return json.loads(proc.stdout)


def _snapshot_tree(root: Path) -> dict[str, bytes]:
    return {
        p.relative_to(root).as_posix(): p.read_bytes()
        for p in sorted(root.rglob("*"))
        if p.is_file() and ".agni" not in p.parts
    }


def _find_built_exe(root: Path) -> Path:
    build_dir = root / ".agni" / "build"
    exes = sorted(p for p in build_dir.rglob("*") if p.is_file() and (p.suffix == ".exe" or os.access(p, os.X_OK)))
    for p in exes:
        if p.stem == "mixed_fixture":
            return p
    if not exes:
        raise AssertionError(f"no executable found under {build_dir}")
    return exes[0]


class MixedProjectGeneratorTests(unittest.TestCase):
    def test_determinism_across_runs(self):
        with tempfile.TemporaryDirectory() as td:
            a = Path(td) / "a"
            b = Path(td) / "b"
            meta_a = _run_gen(a, edit="none", salt=1)
            meta_b = _run_gen(b, edit="none", salt=1)
            self.assertEqual(meta_a["format_version"], 1)
            self.assertEqual(meta_a["digest"], meta_b["digest"])
            self.assertEqual(meta_a["expected_exit"], meta_b["expected_exit"])
            self.assertIsInstance(meta_a["expected_exit"], int)
            self.assertEqual(meta_a["changed"], 6)
            self.assertEqual(_snapshot_tree(a), _snapshot_tree(b))

    def test_all_edit_modes_distinct_and_reversible(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "proj"
            base = _run_gen(root, edit="none", salt=1)
            base_tree = _snapshot_tree(root)
            seen_digests: dict[str, str] = {"none": base["digest"]}

            for edit in EDITS[1:]:
                with self.subTest(edit=edit):
                    edited_s1 = _run_gen(root, edit=edit, salt=1)
                    self.assertNotEqual(edited_s1["digest"], base["digest"], f"{edit} salt=1 matched base")
                    self.assertIsInstance(edited_s1["changed"], list)
                    self.assertTrue(
                        any(p.endswith(".agni") for p in edited_s1["changed"]),
                        f"{edit} salt=1 changed no .agni file: {edited_s1['changed']}",
                    )
                    restored_s1 = _run_gen(root, edit="none", salt=1)
                    self.assertEqual(restored_s1["digest"], base["digest"])
                    self.assertEqual(_snapshot_tree(root), base_tree)

                    edited = _run_gen(root, edit=edit, salt=3)
                    self.assertNotIn(edited["digest"], seen_digests.values(), f"{edit} collided")
                    seen_digests[edit] = edited["digest"]
                    self.assertIsInstance(edited["changed"], list)
                    self.assertTrue(
                        any(p.endswith(".agni") for p in edited["changed"]),
                        f"{edit} salt=3 changed no .agni file: {edited['changed']}",
                    )
                    if edit == "invalid":
                        self.assertIsNone(edited["expected_exit"])
                    else:
                        self.assertIsInstance(edited["expected_exit"], int)
                        self.assertTrue(0 <= edited["expected_exit"] < 97)
                    if edit == "warning":
                        self.assertEqual(edited["expected_exit"], base["expected_exit"])

                    restored = _run_gen(root, edit="none", salt=1)
                    self.assertEqual(restored["digest"], base["digest"])
                    self.assertEqual(restored["expected_exit"], base["expected_exit"])
                    self.assertEqual(_snapshot_tree(root), base_tree)

    def test_salt_varies_salted_edits(self):
        with tempfile.TemporaryDirectory() as td:
            for edit in ("private-body", "public", "new-instance"):
                with self.subTest(edit=edit):
                    a = Path(td) / f"{edit}_1"
                    b = Path(td) / f"{edit}_2"
                    m1 = _run_gen(a, edit=edit, salt=1)
                    m2 = _run_gen(b, edit=edit, salt=4)
                    self.assertNotEqual(m1["digest"], m2["digest"])
                    self.assertNotEqual(m1["expected_exit"], m2["expected_exit"])

    def test_live_agni_check_build_and_edits(self):
        if AGNI_BIN is None:
            self.skipTest("AGNI_BIN not provided")
        assert AGNI_BIN is not None
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "proj"
            manifest = root / "agni.toml"
            base_instances = None

            for edit, salt in (
                ("none", 1),
                ("private-body", 3),
                ("public", 3),
                ("new-instance", 3),
                ("warning", 1),
            ):
                with self.subTest(edit=edit):
                    meta = _run_gen(root, edit=edit, salt=salt)
                    check = subprocess.run(
                        [str(AGNI_BIN), "check", "--manifest-path", str(manifest), "--no-daemon", "--no-incremental"],
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertEqual(check.returncode, 0, check.stdout + check.stderr)

                    timings = Path(td) / f"timings_{edit}.json"
                    build = subprocess.run(
                        [
                            str(AGNI_BIN),
                            "build",
                            "--manifest-path",
                            str(manifest),
                            "--no-daemon",
                            "--no-incremental",
                            "--timings",
                            str(timings),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=180,
                    )
                    self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                    counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
                    self.assertGreater(counters["instances_created"], 0, counters)
                    self.assertGreater(counters["user_instances_created"], 0, counters)
                    if edit == "none":
                        base_instances = counters["user_instances_created"]
                    elif edit == "new-instance":
                        assert base_instances is not None
                        self.assertGreater(counters["user_instances_created"], base_instances)

                    exe = _find_built_exe(root)
                    run = subprocess.run([str(exe)], capture_output=True, timeout=60)
                    self.assertEqual(run.returncode, meta["expected_exit"])

                    if edit == "warning":
                        lint = subprocess.run(
                            [str(AGNI_BIN), "lint", "--manifest-path", str(manifest)],
                            capture_output=True,
                            text=True,
                            timeout=120,
                        )
                        self.assertIn("W0927", lint.stdout + lint.stderr)

            meta_inv = _run_gen(root, edit="invalid", salt=1)
            self.assertIsNone(meta_inv["expected_exit"])
            inv = subprocess.run(
                [str(AGNI_BIN), "check", "--manifest-path", str(manifest), "--no-daemon", "--no-incremental"],
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(inv.returncode, 0, inv.stdout + inv.stderr)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        AGNI_BIN = Path(sys.argv.pop(1)).resolve()
    unittest.main()

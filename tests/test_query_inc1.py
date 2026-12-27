"""Increment 1 tests for `agni guide`, `agni examples`, `agni explain --format json`, and agent bundle."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from work_dir import work_dir

BUNDLE_DIR = ROOT / "data" / "agents"
GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
EXPECTED_SCHEMA = "1.0"
AGNI: Path
WORK: Path


def snapshot_tree(root: Path) -> dict[str, tuple[bytes, int]]:
    snap: dict[str, tuple[bytes, int]] = {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if path.is_file():
            st = path.stat()
            snap[rel] = (path.read_bytes(), st.st_mtime_ns)
        else:
            snap[rel + "/"] = (b"", 0)
    return snap


class QueryInc1Tests(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory(dir=WORK)
        self.addCleanup(temp.cleanup)
        self.cwd = Path(temp.name).resolve()

    def invoke(
        self,
        *args: str | Path,
        cwd: Path | None = None,
        extra_env: dict[str, str | None] | None = None,
        status: int = 0,
    ) -> subprocess.CompletedProcess[str]:
        env = dict(
            os.environ,
            NO_COLOR="1",
            AGNI_DAEMON="off",
            AGNI_STD_CACHE="off",
            AGNI_JOBS="1",
            AGNI_BUILD_JOBS="1",
            AGNI_FRONTEND_THREADS="1",
            AGNI_AGENT_BUNDLE_DIR=str(BUNDLE_DIR),
        )
        if extra_env:
            for key, value in extra_env.items():
                if value is None:
                    env.pop(key, None)
                else:
                    env[key] = value
        result = subprocess.run(
            [str(AGNI), *(str(a) for a in args)],
            cwd=cwd or self.cwd,
            env=env,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )
        self.assertEqual(
            result.returncode,
            status,
            f"args={args!r} rc={result.returncode}\nstdout={result.stdout[:1200]}\nstderr={result.stderr[:1200]}",
        )
        return result

    def assert_envelope(self, doc: dict[str, object], command: str, status: str) -> None:
        self.assertEqual(doc.get("schema_version"), EXPECTED_SCHEMA)
        self.assertEqual(doc.get("command"), command)
        self.assertEqual(doc.get("status"), status)
        toolchain = doc.get("toolchain")
        self.assertIsInstance(toolchain, dict)
        assert isinstance(toolchain, dict)
        self.assertIsInstance(toolchain.get("version"), str)
        self.assertTrue(toolchain["version"])
        self.assertIsInstance(toolchain.get("build_id"), str)
        self.assertIsInstance(doc.get("selection"), dict)
        self.assertIsInstance(doc.get("warnings"), list)

    def invoke_json(
        self,
        *args: str | Path,
        command: str,
        expect_status: str = "ok",
        exit_code: int = 0,
        cwd: Path | None = None,
        extra_env: dict[str, str | None] | None = None,
    ) -> dict[str, object]:
        result = self.invoke(*args, cwd=cwd, extra_env=extra_env, status=exit_code)
        doc = json.loads(result.stdout)
        self.assertIsInstance(doc, dict)
        self.assert_envelope(doc, command, expect_status)
        return doc

    def test_guide_root_and_topics(self) -> None:
        text_res = self.invoke("guide", status=0)
        lines = text_res.stdout.splitlines()
        self.assertTrue(lines, "expected non-empty root guide")
        self.assertLessEqual(len(lines), 30, f"root guide exceeded 30 lines ({len(lines)})")

        root_doc = self.invoke_json("guide", "--format", "json", command="guide")
        data = root_doc["data"]
        self.assertIsInstance(data, dict)
        assert isinstance(data, dict)
        self.assertEqual(data.get("kind"), "root")
        self.assertIsInstance(data.get("rules"), list)
        self.assertIsInstance(data.get("topics"), list)

        topic_doc = self.invoke_json("guide", "borrowing", "--format", "json", command="guide")
        alias_doc = self.invoke_json("guide", "lifetimes", "--format", "json", command="guide")
        topic_data = dict(topic_doc["data"])
        alias_data = dict(alias_doc["data"])
        self.assertEqual(topic_data.get("kind"), "topic")
        self.assertEqual(topic_data.get("id"), "borrowing")
        self.assertEqual(alias_data.pop("resolved_from", None), "lifetimes")
        self.assertEqual(alias_data, topic_data, "alias `lifetimes` must resolve to `borrowing`")

        topic_text = self.invoke("guide", "borrowing", status=0).stdout
        self.assertTrue(topic_text.strip())

    def test_guide_template_agents_no_writes(self) -> None:
        before = snapshot_tree(self.cwd)
        res = self.invoke("guide", "--template", "agents", status=0)
        self.assertTrue(res.stdout.startswith("# Working in this Agni project\n"))
        self.assertIn("agni capabilities --format json", res.stdout)
        self.assertIn("agni guide TOPIC", res.stdout)
        self.assertIn("agni examples TOPIC", res.stdout)
        self.assertEqual(snapshot_tree(self.cwd), before)

    def test_guide_errors_and_language_selection(self) -> None:
        unknown = self.invoke_json(
            "guide",
            "no-such-topic-xyz",
            "--format",
            "json",
            command="guide",
            expect_status="error",
            exit_code=1,
        )
        err = unknown["error"]
        self.assertIsInstance(err, dict)
        assert isinstance(err, dict)
        self.assertEqual(err.get("code"), "not_found")
        self.assertIsInstance(err.get("candidates"), list)

        legacy = self.invoke_json("guide", "--language", "legacy", "--format", "json", command="guide")
        ed2026 = self.invoke_json("guide", "--language", "2026", "--format", "json", command="guide")
        self.assertEqual(legacy["selection"]["language"], "legacy")
        self.assertEqual(ed2026["selection"]["language"], "2026")

        bad_flag = self.invoke_json(
            "guide",
            "--bogus-flag",
            "--format",
            "json",
            command="guide",
            expect_status="error",
            exit_code=2,
        )
        self.assertEqual(bad_flag["error"]["code"], "invalid_arguments")

    def test_examples_pagination_and_negative_filter(self) -> None:
        page0 = self.invoke_json("examples", "--limit", "2", "--offset", "0", "--format", "json", command="examples")
        d0 = page0["data"]
        self.assertIsInstance(d0, dict)
        assert isinstance(d0, dict)
        self.assertEqual(d0["offset"], 0)
        self.assertLessEqual(d0["returned"], 2)
        self.assertGreaterEqual(d0["total"], d0["returned"])
        items0 = d0["items"]
        self.assertEqual(len(items0), d0["returned"])
        for item in items0:
            self.assertNotEqual(
                item.get("verification_mode"),
                "expected_rejection",
                f"negative example leaked by default: {item.get('id')}",
            )

        if d0["total"] > 2:
            self.assertEqual(d0["next_offset"], 2)
            page1 = self.invoke_json(
                "examples", "--limit", "2", "--offset", "2", "--format", "json", command="examples"
            )
            self.assertEqual(page1["data"]["offset"], 2)
            ids0 = {item["id"] for item in items0}
            ids1 = {item["id"] for item in page1["data"]["items"]}
            self.assertFalse(ids0 & ids1, f"overlapping pages: {ids0 & ids1}")

        all_pos = self.invoke_json("examples", "--limit", "50", "--format", "json", command="examples")
        all_with_neg = self.invoke_json(
            "examples", "--negative", "--limit", "50", "--format", "json", command="examples"
        )
        self.assertTrue(
            all(item.get("verification_mode") != "expected_rejection" for item in all_pos["data"]["items"]),
            "default listing must hide negative examples",
        )
        self.assertTrue(
            any(item.get("verification_mode") == "expected_rejection" for item in all_with_neg["data"]["items"]),
            "--negative listing must include negative examples",
        )
        self.assertGreater(all_with_neg["data"]["total"], all_pos["data"]["total"])

    def test_examples_by_id_and_errors(self) -> None:
        doc = self.invoke_json("examples", "--id", "modules/reexports", "--format", "json", command="examples")
        example = doc["data"]
        self.assertIsInstance(example, dict)
        assert isinstance(example, dict)
        self.assertEqual(example.get("id"), "modules/reexports")
        files = example.get("files")
        self.assertIsInstance(files, list)
        assert isinstance(files, list)
        self.assertGreaterEqual(len(files), 2, "modules/reexports must return multiple grouped files")
        for entry in files:
            self.assertIsInstance(entry.get("name"), str)
            self.assertIsInstance(entry.get("content"), str)
            self.assertTrue(entry["content"])

        unknown = self.invoke_json(
            "examples",
            "--id",
            "does-not-exist/nope",
            "--format",
            "json",
            command="examples",
            expect_status="error",
            exit_code=1,
        )
        self.assertEqual(unknown["error"]["code"], "not_found")

        bad_flag = self.invoke_json(
            "examples",
            "--bogus-flag",
            "--format",
            "json",
            command="examples",
            expect_status="error",
            exit_code=2,
        )
        self.assertEqual(bad_flag["error"]["code"], "invalid_arguments")

    def test_explain_json_and_plain_preserved(self) -> None:
        doc = self.invoke_json("explain", "E0202", "--format", "json", command="explain")
        data = doc["data"]
        self.assertIsInstance(data, dict)
        assert isinstance(data, dict)
        self.assertEqual(data.get("code"), "E0202")
        self.assertIsInstance(data.get("guide_topics"), list)
        self.assertIsInstance(data.get("example_ids"), list)
        self.assertIsInstance(data.get("references"), list)

        missing = self.invoke_json(
            "explain",
            "E9999",
            "--format",
            "json",
            command="explain",
            expect_status="error",
            exit_code=1,
        )
        self.assertEqual(missing["error"]["code"], "not_found")

        bad_args = self.invoke_json(
            "explain",
            "--format",
            "json",
            command="explain",
            expect_status="error",
            exit_code=2,
        )
        self.assertEqual(bad_args["error"]["code"], "invalid_arguments")

        plain = self.invoke("explain", "E0202", status=0)
        self.assertIn("E0202", plain.stdout)
        self.assertFalse(plain.stdout.lstrip().startswith("{"), "plain explain output must remain text")

    def test_bundle_env_missing_and_corrupt(self) -> None:
        missing_dir = self.cwd / "nonexistent-bundle-dir"
        missing_doc = self.invoke_json(
            "guide",
            "--format",
            "json",
            command="guide",
            expect_status="error",
            exit_code=1,
            extra_env={"AGNI_AGENT_BUNDLE_DIR": str(missing_dir)},
        )
        self.assertEqual(missing_doc["error"]["code"], "bundle_missing")

        bad_schema_dir = self.cwd / "bad-schema-bundle"
        bad_schema_dir.mkdir()
        (bad_schema_dir / "bundle.json").write_text('{"schema_version":"999.0"}\n', encoding="utf-8")
        (bad_schema_dir / "guide.json").write_text("{not valid json", encoding="utf-8")
        bad_schema_doc = self.invoke_json(
            "guide",
            "--format",
            "json",
            command="guide",
            expect_status="error",
            exit_code=1,
            extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_schema_dir)},
        )
        self.assertEqual(bad_schema_doc["error"]["code"], "index_mismatch")

        tampered_dir = self.cwd / "tampered-bundle"
        tampered_dir.mkdir()
        (tampered_dir / "bundle.json").write_bytes((BUNDLE_DIR / "bundle.json").read_bytes())
        (tampered_dir / "guide.json").write_text('{"tampered":true}\n', encoding="utf-8")
        tampered_doc = self.invoke_json(
            "guide",
            "--format",
            "json",
            command="guide",
            expect_status="error",
            exit_code=1,
            extra_env={"AGNI_AGENT_BUNDLE_DIR": str(tampered_dir)},
        )
        self.assertEqual(tampered_doc["error"]["code"], "index_mismatch")

    def test_bundle_check_and_compile_run_2026_examples(self) -> None:
        check_res = subprocess.run(
            [sys.executable, str(GEN_BUNDLE), "--check"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )
        self.assertEqual(
            check_res.returncode,
            0,
            f"gen_agent_bundle.py --check failed\nstdout={check_res.stdout}\nstderr={check_res.stderr}",
        )

        examples_path = BUNDLE_DIR / "examples.json"
        payload = json.loads(examples_path.read_text(encoding="utf-8"))
        entries = payload["examples"]
        self.assertTrue(entries, "data/agents/examples.json must contain examples")

        checked = 0
        for idx, example in enumerate(entries):
            if example.get("language_mode") != "2026":
                continue
            checked += 1
            ex_id = example["id"]
            work = self.cwd / f"ex_{idx}"
            work.mkdir()
            files = example["files"]
            self.assertTrue(files, f"example {ex_id} has no files")
            entry_path: Path | None = None
            declared_entry = example.get("entry_file")
            for f in files:
                rel = Path(f["name"])
                self.assertFalse(rel.is_absolute(), f"{ex_id}: absolute path {rel}")
                dest = (work / rel).resolve()
                self.assertTrue(dest.is_relative_to(work.resolve()), f"{ex_id}: path escapes temp dir: {rel}")
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_text(f["content"], encoding="utf-8", newline="\n")
                if declared_entry and rel.as_posix() == Path(declared_entry).as_posix():
                    entry_path = dest
            if entry_path is None:
                entry_path = work / files[-1]["name"]

            mode = example["verification_mode"]
            expected = str(example["expected_result"])
            if mode == "expected_rejection":
                res = self.invoke(
                    "check",
                    entry_path,
                    "--language",
                    "2026",
                    "--module-root",
                    work,
                    "--format",
                    "json",
                    cwd=work,
                    status=1,
                )
                self.assertTrue(expected.startswith("error:"), f"{ex_id}: bad expected_result {expected}")
                want_code = expected.split(":", 1)[1]
                report = json.loads(res.stdout)
                codes = [d["code"] for d in report.get("diagnostics", [])]
                self.assertIn(want_code, codes, f"{ex_id}: expected {want_code}, got {codes}")
            elif mode == "checked":
                self.assertEqual(expected, "clean_check", f"{ex_id}: unexpected result {expected}")
                check_res_ex = self.invoke(
                    "check",
                    entry_path,
                    "--language",
                    "2026",
                    "--module-root",
                    work,
                    "--cache-root",
                    self.cwd / "cache",
                    "--format",
                    "json",
                    cwd=work,
                    status=0,
                )
                check_doc = json.loads(check_res_ex.stdout)
                errors = [d for d in check_doc.get("diagnostics", []) if d.get("severity") == "error"]
                self.assertEqual(errors, [], f"{ex_id}: unexpected check errors {errors}")
            elif mode == "executed":
                self.assertTrue(expected.startswith("exit:"), f"{ex_id}: bad expected_result {expected}")
                expect_exit = int(expected.split(":", 1)[1])
                exe = work / ("prog.exe" if os.name == "nt" else "prog")
                build_res = self.invoke(
                    "build",
                    entry_path,
                    "--language",
                    "2026",
                    "--module-root",
                    work,
                    "--cache-root",
                    self.cwd / "cache",
                    "-o",
                    exe,
                    "--format",
                    "json",
                    cwd=work,
                    status=0,
                )
                build_doc = json.loads(build_res.stdout)
                errors = [d for d in build_doc.get("diagnostics", []) if d.get("severity") == "error"]
                self.assertEqual(errors, [], f"{ex_id}: unexpected build errors {errors}")
                run_res = subprocess.run(
                    [str(exe)],
                    cwd=work,
                    stdin=subprocess.DEVNULL,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(
                    run_res.returncode,
                    expect_exit,
                    f"{ex_id}: expected exit {expect_exit}, got {run_res.returncode}\n"
                    f"stdout={run_res.stdout}\nstderr={run_res.stderr}",
                )
            else:
                self.fail(f"{ex_id}: unknown verification_mode {mode}")
        self.assertGreater(checked, 0, "expected at least one 2026 example in data/agents/examples.json")

    def test_read_only_isolation(self) -> None:
        proj = self.cwd / "ro-project"
        (proj / "src").mkdir(parents=True)
        (proj / "agni.toml").write_text(
            '[package]\nname = "ro"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        (proj / "agni.lock").write_text("schema_version = 1\n", encoding="utf-8")
        (proj / "src" / "main.agni").write_text(
            "module main;\nfn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        before = snapshot_tree(proj)
        self.invoke("guide", cwd=proj, status=0)
        self.invoke("guide", "--template", "agents", cwd=proj, status=0)
        self.invoke_json("guide", "borrowing", "--format", "json", command="guide", cwd=proj)
        self.invoke_json("examples", "--limit", "5", "--format", "json", command="examples", cwd=proj)
        self.invoke_json("examples", "--id", "modules/reexports", "--format", "json", command="examples", cwd=proj)
        self.invoke_json("explain", "E0202", "--format", "json", command="explain", cwd=proj)
        self.assertEqual(snapshot_tree(proj), before, "query commands must not mutate project directory")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit("usage: test_query_inc1.py <agni_exe> <work_dir>")
    AGNI = Path(sys.argv[1]).resolve()
    WORK = work_dir(sys.argv[2])
    sys.argv = [sys.argv[0], *sys.argv[3:]]
    unittest.main()

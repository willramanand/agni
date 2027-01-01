"""Agent query engine integration suite: guide, examples, explain, api, search, context, and consumer matrix."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()

"""Increment 3 tests for `agni context`, project/dependency `api`/`search`, lock isolation, and freshness."""


import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = REPO_ROOT
sys.path.insert(0, str(ROOT / "tests"))
from work_dir import work_dir

GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
QUERY_SCHEMA_PATH = ROOT / "docs" / "schemas" / "query-v1.schema.json"
QUERY_SCHEMA = json.loads(QUERY_SCHEMA_PATH.read_text(encoding="utf-8"))
EXPECTED_SCHEMA = "1.0"

_WIN_ABS_RE = re.compile(r"^[A-Za-z]:[\\/]")

_SCHEMA_ANNOTATIONS = {"$schema", "$id", "title", "description", "$defs"}
_SCHEMA_SUPPORTED = {
    "$ref",
    "type",
    "const",
    "enum",
    "required",
    "dependentRequired",
    "properties",
    "additionalProperties",
    "items",
    "minItems",
    "minimum",
    "minLength",
    "pattern",
    "allOf",
    "oneOf",
    "anyOf",
    "if",
    "then",
    "else",
}


def _json_equal(a: object, b: object) -> bool:
    if type(a) is bool or type(b) is bool:
        return type(a) is type(b) and a == b
    if type(a) in (int, float) and type(b) in (int, float):
        return a == b
    if type(a) is not type(b):
        return False
    if isinstance(a, list):
        assert isinstance(b, list)
        return len(a) == len(b) and all(_json_equal(x, y) for x, y in zip(a, b))
    if isinstance(a, dict):
        assert isinstance(b, dict)
        return a.keys() == b.keys() and all(_json_equal(a[k], b[k]) for k in a)
    return a == b


def _matches_type(instance: object, expected: str) -> bool:
    if expected == "object":
        return type(instance) is dict
    if expected == "array":
        return type(instance) is list
    if expected == "string":
        return type(instance) is str
    if expected == "integer":
        return type(instance) is int
    if expected == "number":
        return type(instance) in (int, float)
    if expected == "boolean":
        return type(instance) is bool
    if expected == "null":
        return instance is None
    raise AssertionError(f"unknown JSON Schema type: {expected!r}")


def _resolve_ref(ref: str, root: dict[str, object]) -> dict[str, object]:
    if not ref.startswith("#/"):
        raise AssertionError(f"unsupported $ref: {ref!r}")
    target: object = root
    for part in ref[2:].split("/"):
        key = part.replace("~1", "/").replace("~0", "~")
        assert isinstance(target, dict) and key in target, f"unresolvable $ref: {ref!r}"
        target = target[key]
    assert isinstance(target, dict), f"$ref target is not an object: {ref!r}"
    return target


def _is_valid_query_schema(instance: object, schema: dict[str, object], root: dict[str, object]) -> bool:
    try:
        validate_query_schema(instance, schema, root)
        return True
    except AssertionError:
        return False


def validate_query_schema(
    instance: object,
    schema: dict[str, object],
    root: dict[str, object] | None = None,
    path: str = "$",
) -> None:
    if root is None:
        root = schema
    unknown = set(schema.keys()) - _SCHEMA_ANNOTATIONS - _SCHEMA_SUPPORTED
    assert not unknown, f"{path}: unknown schema constraint(s): {sorted(unknown)!r}"

    if "$ref" in schema:
        ref = schema["$ref"]
        assert isinstance(ref, str), f"{path}: $ref must be string"
        validate_query_schema(instance, _resolve_ref(ref, root), root, path)

    if "const" in schema:
        assert _json_equal(instance, schema["const"]), f"{path}: expected const {schema['const']!r}, got {instance!r}"

    if "enum" in schema:
        enum_vals = schema["enum"]
        assert isinstance(enum_vals, list), f"{path}: enum must be list"
        assert any(_json_equal(instance, v) for v in enum_vals), (
            f"{path}: value {instance!r} not in enum {enum_vals!r}"
        )

    if "type" in schema:
        expected_type = schema["type"]
        if isinstance(expected_type, str):
            assert _matches_type(instance, expected_type), (
                f"{path}: expected type {expected_type!r}, got {type(instance).__name__}"
            )
        elif isinstance(expected_type, list):
            assert all(isinstance(t, str) for t in expected_type), f"{path}: type list entries must be strings"
            assert any(_matches_type(instance, t) for t in expected_type), (
                f"{path}: expected type in {expected_type!r}, got {type(instance).__name__}"
            )
        else:
            raise AssertionError(f"{path}: invalid type schema {expected_type!r}")

    if isinstance(instance, dict):
        required = schema.get("required", [])
        assert isinstance(required, list)
        missing = [k for k in required if k not in instance]
        assert not missing, f"{path}: missing required key(s): {missing!r}"

        dep_req = schema.get("dependentRequired", {})
        assert isinstance(dep_req, dict)
        for field, req_keys in dep_req.items():
            if field in instance:
                missing_dep = [k for k in req_keys if k not in instance]
                assert not missing_dep, f"{path}: missing dependentRequired key(s) for {field!r}: {missing_dep!r}"

        properties = schema.get("properties", {})
        assert isinstance(properties, dict)
        for key, prop_schema in properties.items():
            if key in instance:
                assert isinstance(prop_schema, dict)
                validate_query_schema(instance[key], prop_schema, root, f"{path}.{key}")

        if "additionalProperties" in schema:
            additional = schema["additionalProperties"]
            extra_keys = sorted(k for k in instance.keys() if k not in properties)
            if additional is False:
                assert not extra_keys, f"{path}: unexpected additionalProperties: {extra_keys!r}"
            elif isinstance(additional, dict):
                for key in extra_keys:
                    validate_query_schema(instance[key], additional, root, f"{path}.{key}")
            elif additional is not True:
                raise AssertionError(f"{path}: invalid additionalProperties {additional!r}")

    if isinstance(instance, list):
        min_items = schema.get("minItems", 0)
        assert isinstance(min_items, int)
        assert len(instance) >= min_items, f"{path}: len {len(instance)} < minItems {min_items}"
        if "items" in schema:
            item_schema = schema["items"]
            assert isinstance(item_schema, dict)
            for idx, item in enumerate(instance):
                validate_query_schema(item, item_schema, root, f"{path}[{idx}]")

    if isinstance(instance, str):
        min_len = schema.get("minLength", 0)
        assert isinstance(min_len, int)
        assert len(instance) >= min_len, f"{path}: len {len(instance)} < minLength {min_len}"
        if "pattern" in schema:
            pattern = schema["pattern"]
            assert isinstance(pattern, str)
            assert re.search(pattern, instance), f"{path}: {instance!r} does not match pattern {pattern!r}"

    if type(instance) in (int, float) and "minimum" in schema:
        minimum = schema["minimum"]
        assert type(minimum) in (int, float)
        assert instance >= minimum, f"{path}: {instance!r} < minimum {minimum!r}"

    if "allOf" in schema:
        branches = schema["allOf"]
        assert isinstance(branches, list)
        for idx, sub in enumerate(branches):
            assert isinstance(sub, dict)
            validate_query_schema(instance, sub, root, f"{path}<allOf[{idx}]>")

    if "anyOf" in schema:
        branches = schema["anyOf"]
        assert isinstance(branches, list)
        assert any(isinstance(sub, dict) and _is_valid_query_schema(instance, sub, root) for sub in branches), (
            f"{path}: matched none of anyOf branches"
        )

    if "oneOf" in schema:
        branches = schema["oneOf"]
        assert isinstance(branches, list)
        errors: list[str] = []
        matches = 0
        for idx, sub in enumerate(branches):
            assert isinstance(sub, dict)
            try:
                validate_query_schema(instance, sub, root, f"{path}<oneOf[{idx}]>")
                matches += 1
            except AssertionError as exc:
                errors.append(str(exc))
        assert matches == 1, f"{path}: expected exactly 1 oneOf match, got {matches}; errors={errors!r}"

    if "if" in schema:
        cond = schema["if"]
        assert isinstance(cond, dict)
        if _is_valid_query_schema(instance, cond, root):
            if "then" in schema:
                then_schema = schema["then"]
                assert isinstance(then_schema, dict)
                validate_query_schema(instance, then_schema, root, f"{path}<then>")
        elif "else" in schema:
            else_schema = schema["else"]
            assert isinstance(else_schema, dict)
            validate_query_schema(instance, else_schema, root, f"{path}<else>")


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


def has_ancestor_manifest(path: Path) -> bool:
    cur = path.resolve()
    while True:
        if (cur / "agni.toml").is_file():
            return True
        if cur.parent == cur:
            return False
        cur = cur.parent


def collect_strings(value: object) -> list[str]:
    out: list[str] = []
    if isinstance(value, str):
        out.append(value)
    elif isinstance(value, list):
        for item in value:
            out.extend(collect_strings(item))
    elif isinstance(value, dict):
        for item in value.values():
            out.extend(collect_strings(item))
    return out


def symbol_path(item: dict[str, object]) -> str:
    for key in ("path", "id"):
        value = item.get(key)
        if isinstance(value, str) and value:
            return value
    return ""



AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_query_guide_examples() -> list[tuple[str, type[unittest.TestCase]]]:
    """Increment 1 tests for `agni guide`, `agni examples`, `agni explain --format json`, and agent bundle."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from work_dir import work_dir

    BUNDLE_DIR = ROOT / "data" / "agents"
    GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
    EXPECTED_SCHEMA = "1.0"
    AGNI: Path = get_compiler()
    WORK: Path = get_work_dir()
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

    return [("QueryGuideExamplesTests", QueryInc1Tests)]


def _section_query_api_search() -> list[tuple[str, type[unittest.TestCase]]]:
    """Increment 2 tests for `agni api`, `agni search`, stdlib index emission, and capabilities."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from work_dir import work_dir

    BUNDLE_DIR = ROOT / "data" / "agents"
    GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
    EXPECTED_SCHEMA = "1.0"
    AGNI: Path = get_compiler()
    WORK: Path = get_work_dir()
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


    def symbol_id(item: dict[str, object]) -> str:
        for key in ("path", "id"):
            value = item.get(key)
            if isinstance(value, str) and value:
                return value
        return ""


    def symbol_definition(item: dict[str, object]) -> str:
        value = item.get("definition")
        if isinstance(value, str):
            return value
        return ""


    class QueryInc2Tests(unittest.TestCase):
        shared_bundle_tmp: tempfile.TemporaryDirectory[str]
        shared_bundle_dir: Path

        @classmethod
        def setUpClass(cls) -> None:
            cls.shared_bundle_tmp = tempfile.TemporaryDirectory(dir=WORK)
            cls.shared_bundle_dir = Path(cls.shared_bundle_tmp.name).resolve()
            res = subprocess.run(
                [sys.executable, "-IB", str(GEN_BUNDLE), "--out", str(cls.shared_bundle_dir), "--agni-bin", str(AGNI)],
                cwd=ROOT,
                env=dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off"),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=120,
            )
            if res.returncode != 0:
                raise RuntimeError(f"gen_agent_bundle --agni-bin failed:\n{res.stdout}\n{res.stderr}")

        @classmethod
        def tearDownClass(cls) -> None:
            cls.shared_bundle_tmp.cleanup()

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
                AGNI_AGENT_BUNDLE_DIR=str(self.shared_bundle_dir),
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

        def check_program(self, filename: str, source: str) -> None:
            work = self.cwd / ("chk-" + Path(filename).stem)
            work.mkdir(parents=True, exist_ok=True)
            entry = work / filename
            entry.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check",
                entry,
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
            doc = json.loads(res.stdout)
            errors = [d for d in doc.get("diagnostics", []) if d.get("severity") == "error"]
            self.assertEqual(errors, [], f"unexpected check errors for {filename}: {errors}")

        # (a) ArrayList regression (Handoff v2 §5 & Q02)
        def test_array_list_regression(self) -> None:
            new_doc = self.invoke_json(
                "api", "std::collection::ArrayList::new", "--format", "json", command="api"
            )
            new_data = new_doc["data"]
            self.assertIsInstance(new_data, dict)
            assert isinstance(new_data, dict)
            self.assertEqual(new_data.get("kind"), "associated_fn")
            self.assertIsNone(new_data.get("receiver"))
            self.assertEqual(new_data.get("imports"), ["import std::collection::ArrayList;"])

            try_push_doc = self.invoke_json(
                "api", "std::collection::ArrayList.try_push", "--format", "json", command="api"
            )
            tp = try_push_doc["data"]
            self.assertIsInstance(tp, dict)
            assert isinstance(tp, dict)
            receiver = tp.get("receiver")
            self.assertIsInstance(receiver, dict)
            assert isinstance(receiver, dict)
            self.assertEqual(receiver.get("mode"), "exclusive_borrow")
            tp_arity = tp.get("arity")
            self.assertIsInstance(tp_arity, dict)
            assert isinstance(tp_arity, dict)
            self.assertEqual(tp_arity.get("required_direct"), 1)
            self.assertEqual(tp_arity.get("full"), 1)
            params = tp.get("parameters")
            self.assertIsInstance(params, list)
            assert isinstance(params, list)
            self.assertGreaterEqual(len(params), 1)
            self.assertEqual(params[0].get("transfer"), "depends_on_type")
            tp_fails = tp.get("fails")
            self.assertIsInstance(tp_fails, str)
            assert isinstance(tp_fails, str)
            self.assertTrue(
                tp_fails == "AllocError" or tp_fails.endswith("::AllocError"),
                f"unexpected fails type: {tp_fails!r}",
            )
            self.assertEqual(tp.get("imports"), ["import std::collection::ArrayList;"])
            self.assertEqual(tp.get("definition"), "std::collection::array_list::ArrayList.try_push")

            push_doc = self.invoke_json(
                "api", "std::collection::ArrayList.push", "--format", "json", command="api"
            )
            push_data = push_doc["data"]
            self.assertIsInstance(push_data, dict)
            assert isinstance(push_data, dict)
            self.assertIn("fails", push_data)
            self.assertIsNone(push_data.get("fails"))
            arity = push_data.get("arity")
            self.assertIsInstance(arity, dict)
            assert isinstance(arity, dict)
            self.assertEqual(arity.get("full"), 1)

            # Verify suggested import compiles cleanly in an external consumer.
            consumer = "\n".join(
                [
                    "module consumer;",
                    new_data["imports"][0],
                    "import std::memory::AllocError;",
                    "fn fill(): i32 fails AllocError {",
                    "    var xs = ArrayList<i32>::new();",
                    "    try xs.try_push(1);",
                    "    xs.push(2);",
                    "    return ok(xs.len() as i32);",
                    "}",
                    "fn main(): i32 {",
                    "    return match fill() {",
                    "        ok(n) => n,",
                    "        err(_e) => 1,",
                    "    };",
                    "}",
                    "",
                ]
            )
            self.check_program("consumer.agni", consumer)

        # (b) Facade re-export deduplication & privacy filtering
        def test_reexport_deduplication_and_privacy(self) -> None:
            facade_doc = self.invoke_json(
                "api", "std::collection::ArrayList", "--format", "json", command="api"
            )
            leaf_doc = self.invoke_json(
                "api", "std::collection::array_list::ArrayList", "--format", "json", command="api"
            )
            f_data = facade_doc["data"]
            l_data = leaf_doc["data"]
            assert isinstance(f_data, dict) and isinstance(l_data, dict)
            self.assertEqual(f_data.get("definition"), l_data.get("definition"))
            self.assertEqual(f_data.get("id"), l_data.get("id"))

            search_doc = self.invoke_json(
                "search", "ArrayList", "--limit", "50", "--format", "json", command="search"
            )
            s_data = search_doc["data"]
            assert isinstance(s_data, dict)
            items = s_data.get("items")
            self.assertIsInstance(items, list)
            assert isinstance(items, list)
            exact_matches = [
                it for it in items if isinstance(it, dict) and symbol_id(it) == "std::collection::ArrayList"
            ]
            self.assertEqual(len(exact_matches), 1, f"expected single deduplicated ArrayList, got {exact_matches!r}")
            defs = [symbol_definition(it) for it in items if isinstance(it, dict)]
            self.assertEqual(len(defs), len(set(defs)), f"duplicate definitions in search results: {defs!r}")

            # Private stdlib helpers must not be exposed by `api` or `search`.
            for private_sym in (
                "std::collection::array_list::dangling",
                "std::collection::array_list::block_layout",
                "std::fs::invalid",
                "std::fs::check_path",
            ):
                err_doc = self.invoke_json(
                    "api",
                    private_sym,
                    "--format",
                    "json",
                    command="api",
                    expect_status="error",
                    exit_code=1,
                )
                err = err_doc.get("error")
                self.assertIsInstance(err, dict)
                assert isinstance(err, dict)
                self.assertEqual(err.get("code"), "not_found")

            priv_search = self.invoke_json(
                "search", "check_path", "--module", "std::fs", "--format", "json", command="search"
            )
            priv_items = priv_search["data"]["items"]  # type: ignore[index]
            self.assertFalse(
                any(
                    isinstance(it, dict) and symbol_definition(it).endswith("::check_path")
                    for it in priv_items
                ),
                f"private helper leaked in search: {priv_items!r}",
            )

        # (c) std::fs::read_to_string & std::fs::read_file
        def test_fs_read_helpers(self) -> None:
            for sym in ("std::fs::read_to_string", "std::fs::read_file"):
                doc = self.invoke_json("api", sym, "--format", "json", command="api")
                data = doc["data"]
                self.assertIsInstance(data, dict)
                assert isinstance(data, dict)
                imports = data.get("imports")
                self.assertIsInstance(imports, list)
                assert isinstance(imports, list)
                self.assertTrue(
                    any(imp in (f"import {sym};", "import std::fs;") for imp in imports),
                    f"{sym}: unexpected imports {imports!r}",
                )
                self.assertTrue(data.get("signature"), f"{sym}: missing signature")
                self.assertTrue(data.get("fails"), f"{sym}: expected fails error type")

        # (d) Ranking corpus, zero hits, ambiguity, typo suggestions, pagination
        def test_search_ranking_errors_and_pagination(self) -> None:
            r1 = self.invoke_json(
                "search", "read file", "--module", "std::fs", "--format", "json", command="search"
            )
            r1_ids = [symbol_id(it) for it in r1["data"]["items"][:3]]  # type: ignore[index]
            self.assertIn("std::fs::read_file", r1_ids, f"top 3={r1_ids!r}")

            r2 = self.invoke_json("search", "read text file", "--format", "json", command="search")
            r2_ids = [symbol_id(it) for it in r2["data"]["items"][:3]]  # type: ignore[index]
            self.assertIn("std::fs::read_to_string", r2_ids, f"top 3={r2_ids!r}")

            r3 = self.invoke_json("search", "ArrayList try_push", "--format", "json", command="search")
            r3_items = r3["data"]["items"]  # type: ignore[index]
            self.assertGreaterEqual(len(r3_items), 1)
            self.assertEqual(symbol_id(r3_items[0]), "std::collection::ArrayList.try_push")

            # Zero hits returns ok with empty items.
            empty = self.invoke_json(
                "search", "zzzxxyyynonexistent999", "--format", "json", command="search"
            )
            e_data = empty["data"]
            assert isinstance(e_data, dict)
            self.assertEqual(e_data.get("items"), [])
            self.assertEqual(e_data.get("total"), 0)

            # Ambiguity.
            amb = self.invoke_json(
                "api", "new", "--format", "json", command="api", expect_status="error", exit_code=1
            )
            amb_err = amb.get("error")
            self.assertIsInstance(amb_err, dict)
            assert isinstance(amb_err, dict)
            self.assertEqual(amb_err.get("code"), "ambiguous")
            candidates = amb_err.get("candidates")
            self.assertIsInstance(candidates, list)
            assert isinstance(candidates, list)
            self.assertGreaterEqual(len(candidates), 2)

            # Typo returns not_found with suggestions and never fabricates a declaration.
            typo = self.invoke_json(
                "api",
                "std::collection::ArrayList.try_pussh",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
            )
            self.assertIsNone(typo.get("data"))
            typo_err = typo.get("error")
            self.assertIsInstance(typo_err, dict)
            assert isinstance(typo_err, dict)
            self.assertEqual(typo_err.get("code"), "not_found")
            typo_cands = typo_err.get("candidates") or []
            self.assertTrue(
                any("try_push" in c for c in typo_cands),
                f"expected try_push in suggestions, got {typo_cands!r}",
            )

            # Pagination slices are disjoint and next_offset is consistent.
            p1 = self.invoke_json(
                "search", "read", "--limit", "3", "--offset", "0", "--format", "json", command="search"
            )["data"]
            p2 = self.invoke_json(
                "search", "read", "--limit", "3", "--offset", "3", "--format", "json", command="search"
            )["data"]
            assert isinstance(p1, dict) and isinstance(p2, dict)
            self.assertLessEqual(p1["returned"], 3)
            self.assertLessEqual(p2["returned"], 3)
            self.assertEqual(p1["returned"], len(p1["items"]))
            self.assertEqual(p2["returned"], len(p2["items"]))
            if p1["total"] > 3:
                self.assertEqual(p1["next_offset"], 3)
            else:
                self.assertIsNone(p1["next_offset"])
            ids1 = {symbol_id(it) for it in p1["items"]}
            ids2 = {symbol_id(it) for it in p2["items"]}
            self.assertEqual(ids1 & ids2, set(), f"pagination overlap: {ids1 & ids2!r}")

        # (e) Primitive methods & builtins
        def test_primitive_method_lookup_and_compile(self) -> None:
            doc = self.invoke_json("api", "std::string::StringView.parse", "--format", "json", command="api")
            data = doc["data"]
            self.assertIsInstance(data, dict)
            assert isinstance(data, dict)
            imports = data.get("imports")
            self.assertIsInstance(imports, list)
            assert isinstance(imports, list)
            self.assertEqual(imports, ["import std::string;"])

            consumer = "\n".join(
                [
                    "module prim_consumer;",
                    *imports,
                    "fn main(): i32 {",
                    '    let parsed = "42".parse<u32>();',
                    "    return match parsed {",
                    "        ok(v) => v as i32,",
                    "        err(_e) => 1,",
                    "    };",
                    "}",
                    "",
                ]
            )
            self.check_program("prim_consumer.agni", consumer)

        # (f) Parameter defaults with live mutation + private delegation field filtering
        def test_defaults_live_update_and_private_delegation(self) -> None:
            fixture = self.cwd / "defaults_fixture.agni"
            source_tpl = (
                "module defaults_fixture;\n"
                "const MAX_SCORE: i32 = {limit};\n"
                "pub fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {{\n"
                "    return value >= low && value <= high;\n"
                "}}\n"
                "fn main(): i32 {{ return 0; }}\n"
            )
            fixture.write_text(source_tpl.format(limit=100), encoding="utf-8")

            def query_default_resolved(param: dict[str, object]) -> object:
                dflt = param.get("default")
                if isinstance(dflt, dict):
                    for key in ("value_text", "resolved", "resolved_value"):
                        if key in dflt:
                            return dflt.get(key)
                return dflt

            doc1 = self.invoke_json(
                "api",
                "in_range",
                "--source-file",
                fixture,
                "--format",
                "json",
                command="api",
            )
            d1 = doc1["data"]
            assert isinstance(d1, dict)
            d1_arity = d1.get("arity")
            self.assertIsInstance(d1_arity, dict)
            assert isinstance(d1_arity, dict)
            self.assertEqual(d1_arity.get("required_direct"), 1)
            self.assertEqual(d1_arity.get("full"), 3)
            params1 = d1["parameters"]
            assert isinstance(params1, list) and len(params1) == 3
            self.assertIn("0", json.dumps(params1[1].get("default")))
            self.assertIn("MAX_SCORE", json.dumps(params1[2].get("default")))
            self.assertEqual(str(query_default_resolved(params1[2])), "100")

            # Mutate only MAX_SCORE and re-query immediately.
            fixture.write_text(source_tpl.format(limit=250), encoding="utf-8")
            doc2 = self.invoke_json(
                "api",
                "in_range",
                "--source-file",
                fixture,
                "--format",
                "json",
                command="api",
            )
            params2 = doc2["data"]["parameters"]  # type: ignore[index]
            self.assertEqual(str(query_default_resolved(params2[2])), "250")

            # Private delegated field name must not be leaked.
            deleg_fixture = self.cwd / "deleg_fixture.agni"
            deleg_fixture.write_text(
                "\n".join(
                    [
                        "module deleg_fixture;",
                        "pub interface Greet {",
                        "    fn hello(): i32;",
                        "}",
                        "pub struct Inner: Greet {",
                        "    x: i32;",
                        "}",
                        "pub fn Inner.hello(): i32 {",
                        "    return self.x;",
                        "}",
                        "pub struct Outer: Greet(inner) {",
                        "    inner: Inner;",
                        "}",
                        "fn main(): i32 { return 0; }",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            deleg_doc = self.invoke_json(
                "api",
                "Outer.hello",
                "--source-file",
                deleg_fixture,
                "--format",
                "json",
                command="api",
            )
            dd = deleg_doc["data"]
            assert isinstance(dd, dict)
            dispatch = dd.get("dispatch")
            self.assertIsInstance(dispatch, dict)
            assert isinstance(dispatch, dict)
            self.assertEqual(dispatch.get("origin"), "delegated")
            self.assertIsNone(dispatch.get("delegated_via"))

        # (g) --emit-std-index determinism & stdlib module coverage
        def test_emit_std_index_coverage_and_determinism(self) -> None:
            out1 = self.cwd / "idx1"
            out2 = self.cwd / "idx2"
            self.invoke("api", "--emit-std-index", "--out-dir", out1, status=0)
            self.invoke("api", "--emit-std-index", "--out-dir", out2, status=0)

            idx1 = out1 / "std-index.json"
            cov1 = out1 / "std-coverage.json"
            idx2 = out2 / "std-index.json"
            cov2 = out2 / "std-coverage.json"
            self.assertTrue(idx1.is_file())
            self.assertTrue(cov1.is_file())
            self.assertEqual(idx1.read_bytes(), idx2.read_bytes(), "std-index.json must be deterministic")
            self.assertEqual(cov1.read_bytes(), cov2.read_bytes(), "std-coverage.json must be deterministic")

            cov_doc = json.loads(cov1.read_text(encoding="utf-8"))
            self.assertIsInstance(cov_doc, dict)
            cov_text = json.dumps(cov_doc)
            self.assertIn("std::collection", cov_text)
            self.assertIn("std::fs", cov_text)

            std_modules = [
                p for p in (ROOT / "stdlib" / "std").rglob("*.agni") if p.is_file()
            ]
            self.assertGreater(len(std_modules), 0)
            modules_entry = cov_doc.get("modules") or cov_doc.get("total_modules") or cov_doc.get("files")
            if isinstance(modules_entry, list):
                self.assertGreaterEqual(len(modules_entry), len(std_modules))
            elif isinstance(modules_entry, int):
                self.assertGreaterEqual(modules_entry, len(std_modules))

        # (h) capabilities lists `api` and `search`
        def test_capabilities_lists_api_and_search(self) -> None:
            res = self.invoke("capabilities", "--format", "json", status=0)
            doc = json.loads(res.stdout)
            cli = doc.get("cli") or {}
            commands = cli.get("commands") if isinstance(cli, dict) else None
            if commands is None:
                commands = doc.get("commands", [])
            self.assertIn("api", commands)
            self.assertIn("search", commands)

    return [("QueryApiSearchTests", QueryInc2Tests)]


def _section_query_context() -> list[tuple[str, type[unittest.TestCase]]]:
    """Increment 3 tests for `agni context`, project/dependency `api`/`search`, lock isolation, and freshness."""


    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from work_dir import work_dir

    GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
    QUERY_SCHEMA_PATH = ROOT / "docs" / "schemas" / "query-v1.schema.json"
    QUERY_SCHEMA = json.loads(QUERY_SCHEMA_PATH.read_text(encoding="utf-8"))
    EXPECTED_SCHEMA = "1.0"
    AGNI: Path = get_compiler()
    WORK: Path = get_work_dir()
    _WIN_ABS_RE = re.compile(r"^[A-Za-z]:[\\/]")

    _SCHEMA_ANNOTATIONS = {"$schema", "$id", "title", "description", "$defs"}
    _SCHEMA_SUPPORTED = {
        "$ref",
        "type",
        "const",
        "enum",
        "required",
        "dependentRequired",
        "properties",
        "additionalProperties",
        "items",
        "minItems",
        "minimum",
        "minLength",
        "pattern",
        "allOf",
        "oneOf",
        "anyOf",
        "if",
        "then",
        "else",
    }


    def _json_equal(a: object, b: object) -> bool:
        if type(a) is bool or type(b) is bool:
            return type(a) is type(b) and a == b
        if type(a) in (int, float) and type(b) in (int, float):
            return a == b
        if type(a) is not type(b):
            return False
        if isinstance(a, list):
            assert isinstance(b, list)
            return len(a) == len(b) and all(_json_equal(x, y) for x, y in zip(a, b))
        if isinstance(a, dict):
            assert isinstance(b, dict)
            return a.keys() == b.keys() and all(_json_equal(a[k], b[k]) for k in a)
        return a == b


    def _matches_type(instance: object, expected: str) -> bool:
        if expected == "object":
            return type(instance) is dict
        if expected == "array":
            return type(instance) is list
        if expected == "string":
            return type(instance) is str
        if expected == "integer":
            return type(instance) is int
        if expected == "number":
            return type(instance) in (int, float)
        if expected == "boolean":
            return type(instance) is bool
        if expected == "null":
            return instance is None
        raise AssertionError(f"unknown JSON Schema type: {expected!r}")


    def _resolve_ref(ref: str, root: dict[str, object]) -> dict[str, object]:
        if not ref.startswith("#/"):
            raise AssertionError(f"unsupported $ref: {ref!r}")
        target: object = root
        for part in ref[2:].split("/"):
            key = part.replace("~1", "/").replace("~0", "~")
            assert isinstance(target, dict) and key in target, f"unresolvable $ref: {ref!r}"
            target = target[key]
        assert isinstance(target, dict), f"$ref target is not an object: {ref!r}"
        return target


    def _is_valid_query_schema(instance: object, schema: dict[str, object], root: dict[str, object]) -> bool:
        try:
            validate_query_schema(instance, schema, root)
            return True
        except AssertionError:
            return False


    def validate_query_schema(
        instance: object,
        schema: dict[str, object],
        root: dict[str, object] | None = None,
        path: str = "$",
    ) -> None:
        if root is None:
            root = schema
        unknown = set(schema.keys()) - _SCHEMA_ANNOTATIONS - _SCHEMA_SUPPORTED
        assert not unknown, f"{path}: unknown schema constraint(s): {sorted(unknown)!r}"

        if "$ref" in schema:
            ref = schema["$ref"]
            assert isinstance(ref, str), f"{path}: $ref must be string"
            validate_query_schema(instance, _resolve_ref(ref, root), root, path)

        if "const" in schema:
            assert _json_equal(instance, schema["const"]), f"{path}: expected const {schema['const']!r}, got {instance!r}"

        if "enum" in schema:
            enum_vals = schema["enum"]
            assert isinstance(enum_vals, list), f"{path}: enum must be list"
            assert any(_json_equal(instance, v) for v in enum_vals), (
                f"{path}: value {instance!r} not in enum {enum_vals!r}"
            )

        if "type" in schema:
            expected_type = schema["type"]
            if isinstance(expected_type, str):
                assert _matches_type(instance, expected_type), (
                    f"{path}: expected type {expected_type!r}, got {type(instance).__name__}"
                )
            elif isinstance(expected_type, list):
                assert all(isinstance(t, str) for t in expected_type), f"{path}: type list entries must be strings"
                assert any(_matches_type(instance, t) for t in expected_type), (
                    f"{path}: expected type in {expected_type!r}, got {type(instance).__name__}"
                )
            else:
                raise AssertionError(f"{path}: invalid type schema {expected_type!r}")

        if isinstance(instance, dict):
            required = schema.get("required", [])
            assert isinstance(required, list)
            missing = [k for k in required if k not in instance]
            assert not missing, f"{path}: missing required key(s): {missing!r}"

            dep_req = schema.get("dependentRequired", {})
            assert isinstance(dep_req, dict)
            for field, req_keys in dep_req.items():
                if field in instance:
                    missing_dep = [k for k in req_keys if k not in instance]
                    assert not missing_dep, f"{path}: missing dependentRequired key(s) for {field!r}: {missing_dep!r}"

            properties = schema.get("properties", {})
            assert isinstance(properties, dict)
            for key, prop_schema in properties.items():
                if key in instance:
                    assert isinstance(prop_schema, dict)
                    validate_query_schema(instance[key], prop_schema, root, f"{path}.{key}")

            if "additionalProperties" in schema:
                additional = schema["additionalProperties"]
                extra_keys = sorted(k for k in instance.keys() if k not in properties)
                if additional is False:
                    assert not extra_keys, f"{path}: unexpected additionalProperties: {extra_keys!r}"
                elif isinstance(additional, dict):
                    for key in extra_keys:
                        validate_query_schema(instance[key], additional, root, f"{path}.{key}")
                elif additional is not True:
                    raise AssertionError(f"{path}: invalid additionalProperties {additional!r}")

        if isinstance(instance, list):
            min_items = schema.get("minItems", 0)
            assert isinstance(min_items, int)
            assert len(instance) >= min_items, f"{path}: len {len(instance)} < minItems {min_items}"
            if "items" in schema:
                item_schema = schema["items"]
                assert isinstance(item_schema, dict)
                for idx, item in enumerate(instance):
                    validate_query_schema(item, item_schema, root, f"{path}[{idx}]")

        if isinstance(instance, str):
            min_len = schema.get("minLength", 0)
            assert isinstance(min_len, int)
            assert len(instance) >= min_len, f"{path}: len {len(instance)} < minLength {min_len}"
            if "pattern" in schema:
                pattern = schema["pattern"]
                assert isinstance(pattern, str)
                assert re.search(pattern, instance), f"{path}: {instance!r} does not match pattern {pattern!r}"

        if type(instance) in (int, float) and "minimum" in schema:
            minimum = schema["minimum"]
            assert type(minimum) in (int, float)
            assert instance >= minimum, f"{path}: {instance!r} < minimum {minimum!r}"

        if "allOf" in schema:
            branches = schema["allOf"]
            assert isinstance(branches, list)
            for idx, sub in enumerate(branches):
                assert isinstance(sub, dict)
                validate_query_schema(instance, sub, root, f"{path}<allOf[{idx}]>")

        if "anyOf" in schema:
            branches = schema["anyOf"]
            assert isinstance(branches, list)
            assert any(isinstance(sub, dict) and _is_valid_query_schema(instance, sub, root) for sub in branches), (
                f"{path}: matched none of anyOf branches"
            )

        if "oneOf" in schema:
            branches = schema["oneOf"]
            assert isinstance(branches, list)
            errors: list[str] = []
            matches = 0
            for idx, sub in enumerate(branches):
                assert isinstance(sub, dict)
                try:
                    validate_query_schema(instance, sub, root, f"{path}<oneOf[{idx}]>")
                    matches += 1
                except AssertionError as exc:
                    errors.append(str(exc))
            assert matches == 1, f"{path}: expected exactly 1 oneOf match, got {matches}; errors={errors!r}"

        if "if" in schema:
            cond = schema["if"]
            assert isinstance(cond, dict)
            if _is_valid_query_schema(instance, cond, root):
                if "then" in schema:
                    then_schema = schema["then"]
                    assert isinstance(then_schema, dict)
                    validate_query_schema(instance, then_schema, root, f"{path}<then>")
            elif "else" in schema:
                else_schema = schema["else"]
                assert isinstance(else_schema, dict)
                validate_query_schema(instance, else_schema, root, f"{path}<else>")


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


    def has_ancestor_manifest(path: Path) -> bool:
        cur = path.resolve()
        while True:
            if (cur / "agni.toml").is_file():
                return True
            if cur.parent == cur:
                return False
            cur = cur.parent


    def collect_strings(value: object) -> list[str]:
        out: list[str] = []
        if isinstance(value, str):
            out.append(value)
        elif isinstance(value, list):
            for item in value:
                out.extend(collect_strings(item))
        elif isinstance(value, dict):
            for item in value.values():
                out.extend(collect_strings(item))
        return out


    def symbol_path(item: dict[str, object]) -> str:
        for key in ("path", "id"):
            value = item.get(key)
            if isinstance(value, str) and value:
                return value
        return ""


    class QueryInc3Tests(unittest.TestCase):
        shared_bundle_tmp: tempfile.TemporaryDirectory[str]
        shared_bundle_dir: Path

        @classmethod
        def setUpClass(cls) -> None:
            cls.shared_bundle_tmp = tempfile.TemporaryDirectory(dir=WORK)
            cls.shared_bundle_dir = Path(cls.shared_bundle_tmp.name).resolve()
            res = subprocess.run(
                [sys.executable, "-IB", str(GEN_BUNDLE), "--out", str(cls.shared_bundle_dir), "--agni-bin", str(AGNI)],
                cwd=ROOT,
                env=dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off"),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=120,
            )
            if res.returncode != 0:
                raise RuntimeError(f"gen_agent_bundle --agni-bin failed:\n{res.stdout}\n{res.stderr}")

        @classmethod
        def tearDownClass(cls) -> None:
            cls.shared_bundle_tmp.cleanup()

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
                AGNI_AGENT_BUNDLE_DIR=str(self.shared_bundle_dir),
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
            validate_query_schema(doc, QUERY_SCHEMA)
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

        def assert_no_host_paths(self, value: object, forbidden_roots: list[Path]) -> None:
            forbidden = set()
            for root in forbidden_roots:
                resolved = root.resolve()
                forbidden.add(str(resolved).lower())
                forbidden.add(resolved.as_posix().lower())
            for text in collect_strings(value):
                low = text.lower()
                for root_str in forbidden:
                    self.assertNotIn(root_str, low, f"absolute host path leaked: {text!r}")
                self.assertIsNone(_WIN_ABS_RE.match(text), f"Windows absolute path leaked: {text!r}")
                self.assertFalse(
                    text.startswith("/") and len(text) > 1,
                    f"POSIX absolute path leaked: {text!r}",
                )

        def create_app_and_util(
            self,
            base: Path,
            *,
            alias: str = "util_alias",
            app_language: str | None = None,
            util_lib_src: str | None = None,
            app_main_src: str | None = None,
            fetch: bool = True,
        ) -> tuple[Path, Path]:
            util_dir = base / "util"
            (util_dir / "src").mkdir(parents=True, exist_ok=True)
            (util_dir / "agni.toml").write_text(
                "\n".join(
                    [
                        "[package]",
                        'name = "real_util"',
                        'version = "0.1.0"',
                        'entry = "src/lib.agni"',
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            default_util_src = "\n".join(
                [
                    "module real_util;",
                    "import std::string;",
                    "import std::string::StringView;",
                    "const LIMIT: i32 = 10;",
                    "pub const MAGIC: i32 = 42;",
                    "/// Old doc",
                    "pub fn greet(name: StringView): i32 {",
                    "    return name.byte_len() as i32;",
                    "}",
                    "pub fn bounded(x: i32 = LIMIT): i32 {",
                    "    return x;",
                    "}",
                    "fn secret_helper(): i32 {",
                    "    return 99;",
                    "}",
                    "",
                ]
            )
            (util_dir / "src" / "lib.agni").write_text(util_lib_src or default_util_src, encoding="utf-8")

            app_dir = base / "app"
            (app_dir / "src").mkdir(parents=True, exist_ok=True)
            pkg_lines = [
                "[package]",
                'name = "app"',
                'version = "0.1.0"',
                'entry = "src/main.agni"',
            ]
            if app_language is not None:
                pkg_lines.append(f'language = "{app_language}"')
            (app_dir / "agni.toml").write_text(
                "\n".join(
                    [
                        *pkg_lines,
                        "",
                        "[dependencies]",
                        f'{alias} = {{ path = "../util" }}',
                        "",
                        "[features]",
                        "default = []",
                        "extra = []",
                        "",
                        "[profile.fast]",
                        'inherits = "release"',
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            default_app_src = "\n".join(
                [
                    "module app;",
                    f"import {alias}::greet;",
                    "pub fn app_pub_fn(): i32 {",
                    '    return greet("hi") as i32;',
                    "}",
                    '@build::feature("extra")',
                    "pub fn extra_fn(): i32 {",
                    "    return 7;",
                    "}",
                    "fn main(): i32 {",
                    "    return app_pub_fn();",
                    "}",
                    "",
                ]
            )
            (app_dir / "src" / "main.agni").write_text(app_main_src or default_app_src, encoding="utf-8")

            if fetch:
                self.invoke("fetch", "--manifest-path", app_dir / "agni.toml", cwd=app_dir, status=0)
            return app_dir, util_dir

        # (1) Outside any project
        def test_context_outside_project(self) -> None:
            base_parent = None if has_ancestor_manifest(WORK) else WORK
            with tempfile.TemporaryDirectory(dir=base_parent) as tmp:
                empty_dir = Path(tmp).resolve()
                self.assertFalse(has_ancestor_manifest(empty_dir))
                doc = self.invoke_json("context", "--format", "json", command="context", cwd=empty_dir)
                data = doc["data"]
                assert isinstance(data, dict)
                self.assertIsNone(data.get("project"))
                self.assertIsNone(data.get("workspace"))
                self.assertEqual(data.get("dependencies"), [])
                self.assertIsNone(data.get("verification"))
                tc = data.get("toolchain")
                self.assertIsInstance(tc, dict)
                assert isinstance(tc, dict)
                self.assertIn("context", tc.get("query_commands", []))
                sel = data.get("selection")
                self.assertIsInstance(sel, dict)
                assert isinstance(sel, dict)
                self.assertIn(sel.get("language"), ("2026", "legacy"))
                self.assertTrue(sel.get("target"))

        # (2) Virtual workspace root
        def test_virtual_workspace_root_and_member_selection(self) -> None:
            ws = self.cwd / "workspace"
            for member in ("alpha", "beta"):
                (ws / member / "src").mkdir(parents=True, exist_ok=True)
                (ws / member / "agni.toml").write_text(
                    "\n".join(
                        [
                            "[package]",
                            f'name = "{member}"',
                            'version = "0.1.0"',
                            'entry = "src/main.agni"',
                            "",
                        ]
                    ),
                    encoding="utf-8",
                )
                (ws / member / "src" / "main.agni").write_text(
                    f"module {member};\nfn main(): i32 {{ return 0; }}\n",
                    encoding="utf-8",
                )
            (ws / "agni.toml").write_text(
                "\n".join(
                    [
                        "[workspace]",
                        'members = ["alpha", "beta"]',
                        "",
                    ]
                ),
                encoding="utf-8",
            )

            root_doc = self.invoke_json(
                "context", "--format", "json", command="context", expect_status="partial", cwd=ws
            )
            root_data = root_doc["data"]
            assert isinstance(root_data, dict)
            self.assertIsNone(root_data.get("project"))
            self.assertTrue(root_data["selection"]["selection_required"])  # type: ignore[index]
            ws_obj = root_data.get("workspace")
            self.assertIsInstance(ws_obj, dict)
            assert isinstance(ws_obj, dict)
            member_paths = [
                m.get("manifest_path") for m in ws_obj.get("members", []) if isinstance(m, dict)
            ]
            self.assertIn("alpha/agni.toml", member_paths)
            self.assertIn("beta/agni.toml", member_paths)
            self.assertFalse(
                any(m.get("selected") for m in ws_obj.get("members", []) if isinstance(m, dict)),
                "virtual workspace must not guess a member",
            )
            self.assert_no_host_paths(ws_obj, [ws])

            # Unfetched member reports partial with PKG0007 without creating agni.lock.
            unfetched_doc = self.invoke_json(
                "context",
                "--manifest-path",
                "alpha/agni.toml",
                "--format",
                "json",
                command="context",
                expect_status="partial",
                cwd=ws,
            )
            self.assertFalse((ws / "agni.lock").exists())
            self.assertEqual(unfetched_doc["data"]["project"]["name"], "alpha")  # type: ignore[index]
            self.assertEqual(unfetched_doc["data"]["project"]["manifest_path"], "alpha/agni.toml")  # type: ignore[index]
            self.assertEqual(unfetched_doc["data"]["workspace"]["manifest_path"], "agni.toml")  # type: ignore[index]

            # After explicit fetch, selecting the member yields status="ok".
            self.invoke("fetch", "--manifest-path", ws / "alpha" / "agni.toml", cwd=ws, status=0)
            member_doc = self.invoke_json(
                "context",
                "--manifest-path",
                "alpha/agni.toml",
                "--format",
                "json",
                command="context",
                cwd=ws,
            )
            m_data = member_doc["data"]
            assert isinstance(m_data, dict)
            self.assertEqual(m_data["project"]["name"], "alpha")  # type: ignore[index]
            self.assertEqual(m_data["project"]["manifest_path"], "alpha/agni.toml")  # type: ignore[index]
            self.assertEqual(m_data["workspace"]["manifest_path"], "agni.toml")  # type: ignore[index]
            self.assertFalse(m_data["selection"]["selection_required"])  # type: ignore[index]

        # (3) Single package with renamed local path dep + snapshot isolation
        def test_single_package_dependency_alias_and_snapshot_isolation(self) -> None:
            ws = self.cwd / "proj"
            app_dir, util_dir = self.create_app_and_util(ws)
            agent_sentinel = "AGNI_TEST_AGENT_SENTINEL_9417"
            env_sentinel = "AGNI_TEST_ENV_SECRET_8821"
            (app_dir / "AGENTS.md").write_text(f"# Instructions\n{agent_sentinel}\n", encoding="utf-8")
            (app_dir / ".env").write_text(f"API_SECRET={env_sentinel}\n", encoding="utf-8")
            snap_before = snapshot_tree(ws)

            ctx_res = self.invoke("context", "--format", "json", cwd=app_dir, status=0)
            ctx_doc = json.loads(ctx_res.stdout)
            self.assertIsInstance(ctx_doc, dict)
            self.assert_envelope(ctx_doc, "context", "ok")
            self.assertNotIn(agent_sentinel, ctx_res.stdout)
            self.assertNotIn(agent_sentinel, ctx_res.stderr)
            self.assertNotIn(env_sentinel, ctx_res.stdout)
            self.assertNotIn(env_sentinel, ctx_res.stderr)
            ctx_text_res = self.invoke("context", "--format", "text", cwd=app_dir, status=0)
            self.assertNotIn(agent_sentinel, ctx_text_res.stdout)
            self.assertNotIn(agent_sentinel, ctx_text_res.stderr)
            self.assertNotIn(env_sentinel, ctx_text_res.stdout)
            self.assertNotIn(env_sentinel, ctx_text_res.stderr)
            data = ctx_doc["data"]
            assert isinstance(data, dict)
            self.assertEqual(data["project"]["name"], "app")  # type: ignore[index]
            self.assertEqual(data["selection"]["language"], "2026")  # type: ignore[index]
            self.assertEqual(data["workspace"]["lock_state"], "valid")  # type: ignore[index]
            self.assertIn("AGENTS.md", data["workspace"].get("instruction_paths", []))  # type: ignore[index]
            deps = data["dependencies"]
            assert isinstance(deps, list)
            alias_deps = [d for d in deps if isinstance(d, dict) and d.get("alias") == "util_alias"]
            self.assertEqual(len(alias_deps), 1, f"expected util_alias in {deps!r}")
            self.assertEqual(alias_deps[0].get("source_kind"), "path")
            self.assertEqual(alias_deps[0].get("availability"), "available")
            ver = data["verification"]
            assert isinstance(ver, dict)
            self.assertIsInstance(ver.get("check_argv"), list)
            self.assertTrue(ver["check_argv"])
            self.assert_no_host_paths(data["project"], [ws, app_dir, util_dir])
            self.assert_no_host_paths(data["workspace"], [ws, app_dir, util_dir])
            self.assert_no_host_paths(data["dependencies"], [ws, app_dir, util_dir])

            # Bare relative filename --manifest-path agni.toml (empty parent_path).
            bare_doc = self.invoke_json(
                "context", "--manifest-path", "agni.toml", "--format", "json", command="context", cwd=app_dir
            )
            bare_data = bare_doc["data"]
            assert isinstance(bare_data, dict)
            self.assertEqual(bare_data["project"]["name"], "app")  # type: ignore[index]
            self.assertEqual(bare_data["project"]["manifest_path"], "agni.toml")  # type: ignore[index]
            self.assertEqual(bare_doc["selection"]["manifest_path"], "agni.toml")  # type: ignore[index]
            self.assert_no_host_paths(bare_data["project"], [ws, app_dir, util_dir])
            self.assert_no_host_paths(bare_data["workspace"], [ws, app_dir, util_dir])
            self.assert_no_host_paths(bare_data["dependencies"], [ws, app_dir, util_dir])

            # Explicit --language 2026 appears in verification.check_argv.
            lang_doc = self.invoke_json(
                "context", "--language", "2026", "--format", "json", command="context", cwd=app_dir
            )
            lang_argv = lang_doc["data"]["verification"]["check_argv"]  # type: ignore[index]
            self.assertIsInstance(lang_argv, list)
            lang_idx = lang_argv.index("--language")
            self.assertEqual(lang_argv[lang_idx + 1], "2026")

            # --release, --all-features, and --locked flags.
            rel_doc = self.invoke_json(
                "context", "--release", "--format", "json", command="context", cwd=app_dir
            )
            self.assertEqual(rel_doc["data"]["selection"].get("profile"), "release")  # type: ignore[index]
            rel_argv = rel_doc["data"]["verification"]["check_argv"]  # type: ignore[index]
            self.assertTrue(
                "--release" in rel_argv
                or any(rel_argv[i : i + 2] == ["--profile", "release"] for i in range(len(rel_argv) - 1)),
                f"expected --release or --profile release in check_argv: {rel_argv!r}",
            )

            all_feat_ctx = self.invoke_json(
                "context", "--all-features", "--format", "json", command="context", cwd=app_dir
            )
            self.assertIn("--all-features", all_feat_ctx["data"]["verification"]["check_argv"])  # type: ignore[index]
            all_feat_api = self.invoke_json(
                "api", "--scope", "project", "--all-features", "extra_fn", "--format", "json", command="api", cwd=app_dir
            )
            self.assertEqual(all_feat_api["data"]["name"], "extra_fn")  # type: ignore[index]

            locked_doc = self.invoke_json(
                "context", "--locked", "--format", "json", command="context", cwd=app_dir
            )
            self.assertIn("--locked", locked_doc["data"]["verification"]["check_argv"])  # type: ignore[index]

            # Profile inheritance chain.
            prof_doc = self.invoke_json(
                "context", "--profile", "fast", "--format", "json", command="context", cwd=app_dir
            )
            prof_sel = prof_doc["data"]["selection"]  # type: ignore[index]
            self.assertEqual(prof_sel.get("profile"), "fast")
            self.assertIn("release", prof_sel.get("profile_chain", []))

            # Cross-target disables test_argv with a reason.
            cross_target = "linux-x64" if os.name == "nt" else "windows-x64"
            cross_doc = self.invoke_json(
                "context", "--target", cross_target, "--format", "json", command="context", cwd=app_dir
            )
            cross_ver = cross_doc["data"]["verification"]  # type: ignore[index]
            self.assertIsNone(cross_ver.get("test_argv"))
            self.assertTrue(cross_ver.get("test_unavailable_reason"))

            # `api` and `search` with --dependency util_alias.
            api_doc = self.invoke_json(
                "api", "--dependency", "util_alias", "greet", "--format", "json", command="api", cwd=app_dir
            )
            sym = api_doc["data"]
            assert isinstance(sym, dict)
            self.assertEqual(sym.get("path"), "util_alias::greet")
            imports = sym.get("imports")
            self.assertIsInstance(imports, list)
            assert isinstance(imports, list)
            self.assertTrue(
                any("util_alias" in imp for imp in imports),
                f"expected util_alias in suggested imports: {imports!r}",
            )

            search_doc = self.invoke_json(
                "search", "--dependency", "util_alias", "greet", "--format", "json", command="search", cwd=app_dir
            )
            hits = search_doc["data"]["items"]  # type: ignore[index]
            dep_hits = [h for h in hits if isinstance(h, dict) and symbol_path(h) == "util_alias::greet"]
            self.assertTrue(dep_hits, f"expected util_alias::greet in search hits: {hits!r}")
            dep_next = dep_hits[0]["next_argv"]
            self.assertIsInstance(dep_next, list)
            self.assertGreaterEqual(len(dep_next), 3)
            self.assertEqual(dep_next[0], "agni")
            dep_flag_idx = dep_next.index("--dependency")
            self.assertEqual(dep_next[dep_flag_idx + 1], "util_alias")
            self.invoke(*dep_next[1:], cwd=app_dir, status=0)

            # Private dependency symbol is not exposed.
            priv_doc = self.invoke_json(
                "api",
                "--dependency",
                "util_alias",
                "secret_helper",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(priv_doc["error"]["code"], "not_found")  # type: ignore[index]

            # Project scope returns app's public function and next_argv carries --scope project.
            proj_api = self.invoke_json(
                "api", "--scope", "project", "app_pub_fn", "--format", "json", command="api", cwd=app_dir
            )
            self.assertEqual(proj_api["data"]["name"], "app_pub_fn")  # type: ignore[index]

            proj_search = self.invoke_json(
                "search", "--scope", "project", "app_pub_fn", "--format", "json", command="search", cwd=app_dir
            )
            proj_hits = [
                h
                for h in proj_search["data"]["items"]  # type: ignore[index]
                if isinstance(h, dict) and symbol_path(h).endswith("app_pub_fn")
            ]
            self.assertTrue(proj_hits, f"expected app_pub_fn in project search hits: {proj_search['data']!r}")
            proj_next = proj_hits[0]["next_argv"]
            self.assertIsInstance(proj_next, list)
            self.assertGreaterEqual(len(proj_next), 3)
            self.assertEqual(proj_next[0], "agni")
            scope_flag_idx = proj_next.index("--scope")
            self.assertEqual(proj_next[scope_flag_idx + 1], "project")
            self.invoke(*proj_next[1:], cwd=app_dir, status=0)

            # --scope project must NEVER return symbols defined in dependency util.
            proj_greet_search = self.invoke_json(
                "search", "--scope", "project", "greet", "--format", "json", command="search", cwd=app_dir
            )
            leaked_hits = [
                h
                for h in proj_greet_search["data"]["items"]  # type: ignore[index]
                if isinstance(h, dict)
                and (
                    symbol_path(h).split("::")[-1] == "greet"
                    or h.get("package") in ("real_util", "util_alias")
                )
            ]
            self.assertEqual(leaked_hits, [], f"dependency symbol leaked into --scope project: {leaked_hits!r}")
            proj_greet_err = self.invoke_json(
                "api",
                "--scope",
                "project",
                "greet",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(proj_greet_err["error"]["code"], "not_found")  # type: ignore[index]

            # Std query inside a project emits a relative POSIX selection.manifest_path.
            std_api = self.invoke_json(
                "api", "--scope", "std", "std::fs::read_to_string", "--format", "json", command="api", cwd=app_dir
            )
            std_manifest = std_api["selection"].get("manifest_path")  # type: ignore[index]
            self.assertIsInstance(std_manifest, str)
            assert isinstance(std_manifest, str)
            self.assertTrue(std_manifest)
            self.assertNotIn("\\", std_manifest)
            self.assert_no_host_paths(std_manifest, [ws, app_dir, util_dir])

            # Snapshot isolation: zero bytes/mtimes changed in the workspace tree.
            snap_after = snapshot_tree(ws)
            self.assertEqual(snap_before, snap_after, "read-only queries modified workspace tree")

            # Compile-check an external consumer using the exact suggested import.
            consumer_dir = self.cwd / "consumer"
            (consumer_dir / "src").mkdir(parents=True, exist_ok=True)
            (consumer_dir / "agni.toml").write_text(
                "\n".join(
                    [
                        "[package]",
                        'name = "consumer"',
                        'version = "0.1.0"',
                        'entry = "src/main.agni"',
                        "",
                        "[dependencies]",
                        f'util_alias = {{ path = "{util_dir.as_posix()}" }}',
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            (consumer_dir / "src" / "main.agni").write_text(
                "\n".join(
                    [
                        "module consumer;",
                        imports[0],
                        "fn main(): i32 {",
                        '    return greet("ok");',
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.invoke("fetch", "--manifest-path", consumer_dir / "agni.toml", cwd=consumer_dir, status=0)
            chk = self.invoke(
                "check", "--manifest-path", consumer_dir / "agni.toml", "--locked", "--offline", "--format", "json",
                cwd=consumer_dir,
                status=0,
            )
            chk_doc = json.loads(chk.stdout)
            self.assertTrue(chk_doc.get("ok", True), f"consumer check failed: {chk_doc}")

            # Explicit language = "legacy" in manifest.
            leg_ws = self.cwd / "legacy_proj"
            leg_app, _ = self.create_app_and_util(leg_ws, app_language="legacy")
            leg_doc = self.invoke_json("context", "--format", "json", command="context", cwd=leg_app)
            leg_sel = leg_doc["data"]["selection"]  # type: ignore[index]
            self.assertEqual(leg_sel.get("language"), "legacy")
            self.assertEqual(leg_sel.get("language_source"), "manifest")

        # (4) Broken application source
        def test_broken_app_source_still_serves_context_and_deps(self) -> None:
            ws = self.cwd / "broken"
            app_dir, _ = self.create_app_and_util(ws)
            (app_dir / "src" / "main.agni").write_text("fn main( { broken\n", encoding="utf-8")

            ctx_doc = self.invoke_json("context", "--format", "json", command="context", cwd=app_dir)
            data = ctx_doc["data"]
            assert isinstance(data, dict)
            self.assertEqual(data["project"]["name"], "app")  # type: ignore[index]
            self.assertEqual(data["workspace"]["lock_state"], "valid")  # type: ignore[index]
            self.assertTrue(data["dependencies"])

            dep_doc = self.invoke_json(
                "api", "--dependency", "util_alias", "greet", "--format", "json", command="api", cwd=app_dir
            )
            self.assertEqual(dep_doc["data"]["path"], "util_alias::greet")  # type: ignore[index]

            proj_err = self.invoke_json(
                "api",
                "--scope",
                "project",
                "app_pub_fn",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(proj_err["error"]["code"], "project_error")  # type: ignore[index]

        # (5) Missing / stale agni.lock without rewriting
        def test_missing_and_stale_lock_read_only(self) -> None:
            ws = self.cwd / "lock_test"
            app_dir, _ = self.create_app_and_util(ws)
            lock_file = app_dir / "agni.lock"
            self.assertTrue(lock_file.is_file())

            # Missing lockfile.
            lock_file.unlink()
            snap_missing_before = snapshot_tree(ws)
            miss_doc = self.invoke_json(
                "context", "--format", "json", command="context", expect_status="partial", cwd=app_dir
            )
            miss_data = miss_doc["data"]
            assert isinstance(miss_data, dict)
            self.assertEqual(miss_data["workspace"]["lock_state"], "missing")  # type: ignore[index]
            self.assertGreaterEqual(len(miss_doc["warnings"]), 1)  # type: ignore[arg-type]
            self.assertTrue(miss_data.get("missing_scopes"))
            self.assertFalse(lock_file.exists(), "agni context must not create agni.lock")

            # --locked returns error / exit 1 when agni.lock is missing.
            locked_err = self.invoke_json(
                "context",
                "--locked",
                "--format",
                "json",
                command="context",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertIsInstance(locked_err.get("error"), dict)
            self.assertFalse(lock_file.exists(), "agni context --locked must not create agni.lock")

            # Unqualified api --scope all on missing symbol returns incomplete_scope when agni.lock is missing.
            incomp_err = self.invoke_json(
                "api",
                "--scope",
                "all",
                "missing_sym_xyz",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(incomp_err["error"]["code"], "incomplete_scope")  # type: ignore[index]
            self.assertFalse(lock_file.exists(), "agni api must not create agni.lock")
            self.assertEqual(snap_missing_before, snapshot_tree(ws))

            # Stale lockfile (regenerate, then mutate manifest without fetching).
            self.invoke("fetch", "--manifest-path", app_dir / "agni.toml", cwd=app_dir, status=0)
            manifest_path = app_dir / "agni.toml"
            manifest_text = manifest_path.read_text(encoding="utf-8")
            manifest_path.write_text(
                manifest_text.replace('version = "0.1.0"', 'version = "0.2.0"'),
                encoding="utf-8",
            )
            snap_stale_before = snapshot_tree(ws)
            stale_doc = self.invoke_json(
                "context", "--format", "json", command="context", expect_status="partial", cwd=app_dir
            )
            stale_data = stale_doc["data"]
            assert isinstance(stale_data, dict)
            self.assertIn(stale_data["workspace"]["lock_state"], ("stale", "missing"))  # type: ignore[index]
            self.assertGreaterEqual(len(stale_doc["warnings"]), 1)  # type: ignore[arg-type]
            self.assertTrue(stale_data.get("missing_scopes"))
            self.assertEqual(snap_stale_before, snapshot_tree(ws))

        # (6) Freshness invalidation (Handoff v2 §6 & Q08)
        def test_freshness_invalidation_all_cases(self) -> None:
            ws = self.cwd / "fresh"
            app_dir, util_dir = self.create_app_and_util(ws)
            util_lib = util_dir / "src" / "lib.agni"
            app_manifest = app_dir / "agni.toml"
            app_main = app_dir / "src" / "main.agni"

            # Baseline checks.
            base_greet = self.invoke_json(
                "api", "--dependency", "util_alias", "greet", "--format", "json", command="api", cwd=app_dir
            )["data"]
            assert isinstance(base_greet, dict)
            self.assertIn("i32", base_greet.get("signature", ""))
            self.assertEqual(base_greet.get("summary"), "Old doc")

            # (a) Equal-length signature edit (i32 -> u32)
            src = util_lib.read_text(encoding="utf-8")
            src_a = src.replace(
                "pub fn greet(name: StringView): i32 {\n    return name.byte_len() as i32;",
                "pub fn greet(name: StringView): u32 {\n    return name.byte_len() as u32;",
            )
            self.assertEqual(len(src), len(src_a))
            util_lib.write_text(src_a, encoding="utf-8")
            after_a = self.invoke_json(
                "api", "--dependency", "util_alias", "greet", "--format", "json", command="api", cwd=app_dir
            )["data"]
            assert isinstance(after_a, dict)
            self.assertEqual(after_a.get("return_type"), "u32")

            # (b) Equal-length doc comment edit only
            src_b = src_a.replace("/// Old doc", "/// New doc")
            self.assertEqual(len(src_a), len(src_b))
            util_lib.write_text(src_b, encoding="utf-8")
            after_b = self.invoke_json(
                "api", "--dependency", "util_alias", "greet", "--format", "json", command="api", cwd=app_dir
            )["data"]
            assert isinstance(after_b, dict)
            self.assertEqual(after_b.get("summary"), "New doc")

            # (c) Equal-length constant default edit (10 -> 99)
            src_c = src_b.replace("const LIMIT: i32 = 10;", "const LIMIT: i32 = 99;")
            self.assertEqual(len(src_b), len(src_c))
            util_lib.write_text(src_c, encoding="utf-8")
            after_c = self.invoke_json(
                "api", "--dependency", "util_alias", "bounded", "--format", "json", command="api", cwd=app_dir
            )["data"]
            assert isinstance(after_c, dict)
            params_c = after_c.get("parameters")
            assert isinstance(params_c, list) and len(params_c) == 1
            dflt_c = params_c[0].get("default")
            assert isinstance(dflt_c, dict)
            self.assertEqual(str(dflt_c.get("value_text")), "99")

            # (d) Public re-export added
            (util_dir / "src" / "sub.agni").write_text(
                "module sub;\npub fn sub_fn(): i32 { return 7; }\n",
                encoding="utf-8",
            )
            src_d = src_c.replace(
                "import std::string::StringView;\n",
                "import std::string::StringView;\npub import sub::sub_fn;\n",
            )
            util_lib.write_text(src_d, encoding="utf-8")
            after_d = self.invoke_json(
                "api", "--dependency", "util_alias", "sub_fn", "--format", "json", command="api", cwd=app_dir
            )["data"]
            assert isinstance(after_d, dict)
            self.assertEqual(after_d.get("name"), "sub_fn")

            # (e) Dependency alias renamed in app/agni.toml (+ fetch)
            app_manifest.write_text(
                app_manifest.read_text(encoding="utf-8").replace("util_alias =", "renamed_util ="),
                encoding="utf-8",
            )
            app_main.write_text(
                app_main.read_text(encoding="utf-8").replace("import util_alias::greet;", "import renamed_util::greet;"),
                encoding="utf-8",
            )
            self.invoke("fetch", "--manifest-path", app_manifest, cwd=app_dir, status=0)
            new_alias_doc = self.invoke_json(
                "api", "--dependency", "renamed_util", "greet", "--format", "json", command="api", cwd=app_dir
            )
            self.assertEqual(new_alias_doc["data"]["path"], "renamed_util::greet")  # type: ignore[index]
            old_alias_err = self.invoke_json(
                "api",
                "--dependency",
                "util_alias",
                "greet",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(old_alias_err["error"]["code"], "not_found")  # type: ignore[index]

            # (f) Feature flag toggled: extra_fn absent without --features extra, present with it
            no_feat = self.invoke_json(
                "api",
                "--scope",
                "project",
                "extra_fn",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(no_feat["error"]["code"], "not_found")  # type: ignore[index]
            with_feat = self.invoke_json(
                "api",
                "--scope",
                "project",
                "--features",
                "extra",
                "extra_fn",
                "--format",
                "json",
                command="api",
                cwd=app_dir,
            )
            self.assertEqual(with_feat["data"]["name"], "extra_fn")  # type: ignore[index]

        # (7) Invalid explicit --manifest-path never falls back to cwd manifest
        def test_invalid_manifest_path_no_fallback(self) -> None:
            ws = self.cwd / "bad_manifest"
            app_dir, _ = self.create_app_and_util(ws)
            err_doc = self.invoke_json(
                "context",
                "--manifest-path",
                "nonexistent/agni.toml",
                "--format",
                "json",
                command="context",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertIsNone(err_doc.get("data"))
            self.assertIsInstance(err_doc.get("error"), dict)

        # (8) Capabilities includes `context`
        def test_capabilities_lists_context(self) -> None:
            res = self.invoke("capabilities", "--format", "json", status=0)
            doc = json.loads(res.stdout)
            cli = doc.get("cli") or {}
            commands = cli.get("commands") if isinstance(cli, dict) else None
            if commands is None:
                commands = doc.get("commands", [])
            self.assertIn("context", commands)

    return [("QueryContextTests", QueryInc3Tests)]


def _section_query_consumer_matrix() -> list[tuple[str, type[unittest.TestCase]]]:
    """Increment 4 Lane 4: Q01-Q10 mandatory consumer matrix for Agni agent query commands."""


    import hashlib
    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from work_dir import work_dir

    GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
    STDLIB_DIR = ROOT / "stdlib"
    AGENTS_DATA_DIR = ROOT / "data" / "agents"
    AGNI: Path = get_compiler()
    WORK: Path = get_work_dir()
    def _sha256_bytes(data: bytes) -> str:
        return hashlib.sha256(data).hexdigest()


    def _stripped_env(extra: dict[str, str | None] | None = None) -> dict[str, str]:
        # Keep only minimal OS loader variables; omit Python, git, and repo checkout paths.
        env: dict[str, str] = {
            "NO_COLOR": "1",
            "AGNI_DAEMON": "off",
            "AGNI_STD_CACHE": "off",
            "AGNI_JOBS": "1",
            "AGNI_BUILD_JOBS": "1",
            "AGNI_FRONTEND_THREADS": "1",
        }
        if os.name == "nt":
            sysroot = os.environ.get("SystemRoot") or os.environ.get("WINDIR") or r"C:\Windows"
            env["SystemRoot"] = sysroot
            env["WINDIR"] = sysroot
            env["PATH"] = str(Path(sysroot) / "System32")
        else:
            env["PATH"] = ""
        if extra:
            for key, value in extra.items():
                if value is None:
                    env.pop(key, None)
                else:
                    env[key] = value
        return env


    def _stage_relocated_install(dest_root: Path, agni_exe: Path, bundle_src: Path) -> Path:
        bin_dir = dest_root / "bin"
        std_dest = dest_root / "share" / "agni" / "stdlib"
        agents_dest = dest_root / "share" / "agni" / "agents"
        bin_dir.mkdir(parents=True, exist_ok=True)
        std_dest.mkdir(parents=True, exist_ok=True)
        agents_dest.mkdir(parents=True, exist_ok=True)

        exe_name = "agni.exe" if agni_exe.suffix.lower() == ".exe" else "agni"
        relocated_exe = bin_dir / exe_name
        shutil.copy2(agni_exe, relocated_exe)

        for src_file in STDLIB_DIR.rglob("*.agni"):
            rel = src_file.relative_to(STDLIB_DIR)
            target = std_dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_file, target)

        for json_file in bundle_src.glob("*.json"):
            shutil.copy2(json_file, agents_dest / json_file.name)

        return relocated_exe


    def _write_pkg(
        pkg_dir: Path,
        *,
        name: str,
        entry: str = "src/main.agni",
        language: str | None = None,
        deps: dict[str, str] | None = None,
        features: dict[str, list[str]] | None = None,
        main_src: str | None = None,
    ) -> Path:
        entry_path = pkg_dir / entry
        entry_path.parent.mkdir(parents=True, exist_ok=True)
        lines = [
            "[package]",
            f'name = "{name}"',
            'version = "0.1.0"',
            f'entry = "{entry}"',
        ]
        if language is not None:
            lines.append(f'language = "{language}"')
        if deps:
            lines.append("")
            lines.append("[dependencies]")
            for alias, rel_path in deps.items():
                lines.append(f'{alias} = {{ path = "{rel_path}" }}')
        if features:
            lines.append("")
            lines.append("[features]")
            for feat, items in features.items():
                rendered = ", ".join(f'"{it}"' for it in items)
                lines.append(f"{feat} = [{rendered}]")
        lines.append("")
        (pkg_dir / "agni.toml").write_text("\n".join(lines), encoding="utf-8")
        if main_src is not None:
            entry_path.write_text(main_src, encoding="utf-8")
        elif not entry_path.exists():
            entry_path.write_text(f"module {name};\nfn main(): i32 {{ return 0; }}\n", encoding="utf-8")
        return pkg_dir


    class QueryQ01Q10Tests(unittest.TestCase):
        shared_bundle_tmp: tempfile.TemporaryDirectory[str]
        shared_bundle_dir: Path

        @classmethod
        def setUpClass(cls) -> None:
            cls.shared_bundle_tmp = tempfile.TemporaryDirectory(dir=WORK)
            cls.shared_bundle_dir = Path(cls.shared_bundle_tmp.name).resolve()
            res = subprocess.run(
                [sys.executable, "-IB", str(GEN_BUNDLE), "--out", str(cls.shared_bundle_dir), "--agni-bin", str(AGNI)],
                cwd=ROOT,
                env=dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off"),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=120,
            )
            if res.returncode != 0:
                raise RuntimeError(f"gen_agent_bundle --agni-bin failed:\n{res.stdout}\n{res.stderr}")

        @classmethod
        def tearDownClass(cls) -> None:
            cls.shared_bundle_tmp.cleanup()

        def setUp(self) -> None:
            temp = tempfile.TemporaryDirectory(dir=WORK)
            self.addCleanup(temp.cleanup)
            self.cwd = Path(temp.name).resolve()

        def invoke(
            self,
            *args: str | Path,
            exe: Path | None = None,
            cwd: Path | None = None,
            env: dict[str, str] | None = None,
            extra_env: dict[str, str | None] | None = None,
            status: int = 0,
        ) -> subprocess.CompletedProcess[str]:
            if env is None:
                run_env = dict(
                    os.environ,
                    NO_COLOR="1",
                    AGNI_DAEMON="off",
                    AGNI_STD_CACHE="off",
                    AGNI_JOBS="1",
                    AGNI_BUILD_JOBS="1",
                    AGNI_FRONTEND_THREADS="1",
                    AGNI_AGENT_BUNDLE_DIR=str(self.shared_bundle_dir),
                )
            else:
                run_env = dict(env)
            if extra_env:
                for key, value in extra_env.items():
                    if value is None:
                        run_env.pop(key, None)
                    else:
                        run_env[key] = value
            result = subprocess.run(
                [str(exe or AGNI), *(str(a) for a in args)],
                cwd=cwd or self.cwd,
                env=run_env,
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
            validate_query_schema(doc, QUERY_SCHEMA)
            self.assertEqual(doc.get("schema_version"), EXPECTED_SCHEMA)
            self.assertEqual(doc.get("command"), command)
            self.assertEqual(doc.get("status"), status)

        def invoke_json(
            self,
            *args: str | Path,
            command: str,
            expect_status: str = "ok",
            exit_code: int = 0,
            exe: Path | None = None,
            cwd: Path | None = None,
            env: dict[str, str] | None = None,
            extra_env: dict[str, str | None] | None = None,
        ) -> dict[str, object]:
            result = self.invoke(*args, exe=exe, cwd=cwd, env=env, extra_env=extra_env, status=exit_code)
            doc = json.loads(result.stdout)
            self.assertIsInstance(doc, dict)
            self.assert_envelope(doc, command, expect_status)
            return doc

        def build_and_run(self, work: Path, entry: Path, *, language: str = "2026", expect_exit: int = 0) -> None:
            exe = work / ("prog.exe" if os.name == "nt" else "prog")
            build_res = self.invoke(
                "build",
                entry,
                "--language",
                language,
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
            report = json.loads(build_res.stdout)
            errors = [d for d in report.get("diagnostics", []) if d.get("severity") == "error"]
            self.assertEqual(errors, [], f"unexpected build errors: {errors}")
            run_res = subprocess.run(
                [str(exe)],
                cwd=work,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=60,
            )
            self.assertEqual(
                run_res.returncode,
                expect_exit,
                f"expected exit {expect_exit}, got {run_res.returncode}\nstdout={run_res.stdout}\nstderr={run_res.stderr}",
            )

        def check_expect_error(self, work: Path, entry: Path, *, language: str = "2026") -> list[dict[str, object]]:
            res = self.invoke(
                "check",
                entry,
                "--language",
                language,
                "--module-root",
                work,
                "--cache-root",
                self.cwd / "cache",
                "--format",
                "json",
                cwd=work,
                status=1,
            )
            report = json.loads(res.stdout)
            errors = [d for d in report.get("diagnostics", []) if d.get("severity") == "error"]
            self.assertTrue(errors, f"expected check error for {entry.name}, got none: {report}")
            return errors

        def assert_no_host_leaks(self, value: object, forbidden_roots: list[Path]) -> None:
            forbidden = set()
            for root in forbidden_roots:
                resolved = root.resolve()
                forbidden.add(str(resolved).lower())
                forbidden.add(resolved.as_posix().lower())
            for text in collect_strings(value):
                low = text.lower()
                for root_str in forbidden:
                    self.assertNotIn(root_str, low, f"host path leaked in output: {text!r}")

        # Q01: Language mode selection across standalone file, default pkg, explicit legacy pkg, and overrides.
        def test_q01_language_mode_selection(self) -> None:
            # Standalone file (no manifest) defaults to 2026.
            base_parent = None if has_ancestor_manifest(WORK) else WORK
            with tempfile.TemporaryDirectory(dir=base_parent) as tmp:
                standalone_dir = Path(tmp).resolve()
                standalone_file = standalone_dir / "solo.agni"
                standalone_file.write_text(
                    "module solo;\npub fn helper(): i32 { return 0; }\nfn main(): i32 { return helper(); }\n",
                    encoding="utf-8",
                )
                solo_ctx = self.invoke_json("context", "--format", "json", command="context", cwd=standalone_dir)
                self.assertEqual(solo_ctx["selection"]["language"], "2026")  # type: ignore[index]
                solo_api = self.invoke_json(
                    "api", "--source-file", standalone_file, "helper", "--format", "json", command="api", cwd=standalone_dir
                )
                self.assertEqual(solo_api["selection"]["language"], "2026")  # type: ignore[index]

            # Package with no override defaults to 2026.
            default_pkg = _write_pkg(self.cwd / "pkg_default", name="pkg_default")
            def_ctx = self.invoke_json("context", "--format", "json", command="context", cwd=default_pkg)
            self.assertEqual(def_ctx["selection"]["language"], "2026")  # type: ignore[index]

            # Package with explicit language = "legacy".
            legacy_pkg = _write_pkg(self.cwd / "pkg_legacy", name="pkg_legacy", language="legacy")
            leg_ctx = self.invoke_json("context", "--format", "json", command="context", cwd=legacy_pkg)
            self.assertEqual(leg_ctx["selection"]["language"], "legacy")  # type: ignore[index]
            self.assertEqual(leg_ctx["selection"]["language_source"], "manifest")  # type: ignore[index]

            # Wrong-mode examples never appear under legacy; switching mode changes results.
            leg_ex = self.invoke_json(
                "examples", "--topic", "generics", "--format", "json", command="examples", cwd=legacy_pkg
            )
            self.assertEqual(leg_ex["selection"]["language"], "legacy")  # type: ignore[index]
            self.assertEqual(leg_ex["data"]["total"], 0)  # type: ignore[index]
            self.assertEqual(leg_ex["data"]["items"], [])  # type: ignore[index]

            # Explicit --language 2026 overrides legacy manifest.
            override_2026 = self.invoke_json(
                "examples",
                "--topic",
                "generics",
                "--language",
                "2026",
                "--format",
                "json",
                command="examples",
                cwd=legacy_pkg,
            )
            self.assertEqual(override_2026["selection"]["language"], "2026")  # type: ignore[index]
            self.assertGreater(override_2026["data"]["total"], 0)  # type: ignore[index]
            for item in override_2026["data"]["items"]:  # type: ignore[index]
                self.assertEqual(item["language_mode"], "2026")

            # Explicit --language legacy overrides default 2026 package.
            override_leg = self.invoke_json(
                "examples",
                "--topic",
                "generics",
                "--language",
                "legacy",
                "--format",
                "json",
                command="examples",
                cwd=default_pkg,
            )
            self.assertEqual(override_leg["selection"]["language"], "legacy")  # type: ignore[index]
            self.assertEqual(override_leg["data"]["total"], 0)  # type: ignore[index]

            # Guide mode switch changes language_mode in payload.
            g_leg = self.invoke_json("guide", "generics", "--language", "legacy", "--format", "json", command="guide")
            g_2026 = self.invoke_json("guide", "generics", "--language", "2026", "--format", "json", command="guide")
            self.assertEqual(g_leg["data"]["language_mode"], "legacy")  # type: ignore[index]
            self.assertEqual(g_2026["data"]["language_mode"], "2026")  # type: ignore[index]
            self.assertNotEqual(g_leg["data"]["language_mode"], g_2026["data"]["language_mode"])  # type: ignore[index]

        # Q02: ArrayList::new, ArrayList.try_push, ArrayList.push + compile & run consumer.
        def test_q02_arraylist_signatures_and_consumer(self) -> None:
            new_doc = self.invoke_json("api", "std::collection::ArrayList::new", "--format", "json", command="api")
            new_data = new_doc["data"]
            assert isinstance(new_data, dict)
            self.assertEqual(new_data["kind"], "associated_fn")
            self.assertIsNone(new_data["receiver"])
            self.assertEqual(new_data["imports"], ["import std::collection::ArrayList;"])

            tp_doc = self.invoke_json("api", "std::collection::ArrayList.try_push", "--format", "json", command="api")
            tp = tp_doc["data"]
            assert isinstance(tp, dict)
            self.assertEqual(tp["imports"], ["import std::collection::ArrayList;"])
            self.assertEqual(tp["receiver"]["mode"], "exclusive_borrow")  # type: ignore[index]
            self.assertEqual(tp["arity"]["required_direct"], 1)  # type: ignore[index]
            self.assertEqual(tp["arity"]["full"], 1)  # type: ignore[index]
            self.assertTrue(
                isinstance(tp["fails"], str) and (tp["fails"] == "AllocError" or tp["fails"].endswith("::AllocError")),
                f"unexpected fails contract: {tp['fails']!r}",
            )

            push_doc = self.invoke_json("api", "std::collection::ArrayList.push", "--format", "json", command="api")
            push = push_doc["data"]
            assert isinstance(push, dict)
            self.assertEqual(push["imports"], ["import std::collection::ArrayList;"])
            self.assertEqual(push["receiver"]["mode"], "exclusive_borrow")  # type: ignore[index]
            self.assertEqual(push["arity"]["required_direct"], 1)  # type: ignore[index]
            self.assertEqual(push["arity"]["full"], 1)  # type: ignore[index]
            self.assertIsNone(push["fails"])

            work = self.cwd / "q02_consumer"
            work.mkdir()
            entry = work / "main.agni"
            entry.write_text(
                "\n".join(
                    [
                        "module q02_consumer;",
                        new_data["imports"][0],
                        "import std::memory::AllocError;",
                        "fn populate(): i32 fails AllocError {",
                        "    var xs = ArrayList<i32>::new();",
                        "    try xs.try_push(10);",
                        "    xs.push(32);",
                        "    return ok(xs.len() as i32);",
                        "}",
                        "fn main(): i32 {",
                        "    return match populate() {",
                        "        ok(n) => if (n == 2) { 0 } else { 1 },",
                        "        err(_e) => 2,",
                        "    };",
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.build_and_run(work, entry, expect_exit=0)

        # Q03: Shared, mutable, consuming, field-view, pinned, borrowed-return, and drop destructor.
        def test_q03_receivers_views_pin_drop(self) -> None:
            work = self.cwd / "q03_receivers"
            work.mkdir()
            fixture = work / "receivers.agni"
            fixture.write_text(
                "\n".join(
                    [
                        "module q03_receivers;",
                        "pub struct Buffer {",
                        "    data: i32;",
                        "    count: i32;",
                        "}",
                        "pub fn Buffer.get(): i32 {",
                        "    return self.data;",
                        "}",
                        "pub mut fn Buffer.set(val: i32) {",
                        "    self.data = val;",
                        "}",
                        "pub move fn Buffer.into_data(): i32 {",
                        "    return self.data;",
                        "}",
                        "pub fn Buffer.borrow_data(): &i32 from self {",
                        "    return &self.data;",
                        "}",
                        "pub fn Buffer.pin_bump(pin self: &mut Buffer, delta: i32) {",
                        "    self.count += delta;",
                        "}",
                        "pub fn Buffer.step(self: &mut Buffer.{count, &data}) {",
                        "    self.count += self.data;",
                        "}",
                        "drop fn Buffer(self: &mut Buffer) {",
                        "    self.count = 0;",
                        "}",
                        "fn main(): i32 {",
                        "    var b = Buffer { data: 5, count: 1 };",
                        "    b.set(7);",
                        "    b.pin_bump(2);",
                        "    b.step();",
                        "    let view = b.borrow_data();",
                        "    if (*view != 7) { return 1; }",
                        "    let moved = (move b).into_data();",
                        "    if (moved != 7) { return 2; }",
                        "    return 0;",
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.build_and_run(work, fixture, expect_exit=0)

            def query(sym: str) -> dict[str, object]:
                doc = self.invoke_json("api", sym, "--source-file", fixture, "--format", "json", command="api")
                data = doc["data"]
                assert isinstance(data, dict)
                return data

            shared = query("Buffer.get")
            self.assertEqual(shared["receiver"]["mode"], "shared_borrow")  # type: ignore[index]
            self.assertEqual(shared["arity"]["full"], 0)  # type: ignore[index]
            self.assertEqual(shared["parameters"], [])

            mutable = query("Buffer.set")
            self.assertEqual(mutable["receiver"]["mode"], "exclusive_borrow")  # type: ignore[index]
            self.assertEqual(mutable["arity"]["full"], 1)  # type: ignore[index]
            self.assertEqual(len(mutable["parameters"]), 1)  # type: ignore[arg-type]
            self.assertNotEqual(mutable["parameters"][0]["name"], "self")  # type: ignore[index]

            consuming = query("Buffer.into_data")
            self.assertEqual(consuming["receiver"]["mode"], "by_value")  # type: ignore[index]
            self.assertEqual(consuming["arity"]["full"], 0)  # type: ignore[index]
            self.assertEqual(consuming["parameters"], [])

            borrowed_ret = query("Buffer.borrow_data")
            self.assertEqual(borrowed_ret["receiver"]["mode"], "shared_borrow")  # type: ignore[index]
            self.assertEqual(borrowed_ret["from"], ["self"])
            self.assertEqual(borrowed_ret["parameters"], [])

            pinned = query("Buffer.pin_bump")
            self.assertEqual(pinned["receiver"]["mode"], "exclusive_borrow")  # type: ignore[index]
            self.assertTrue(pinned["receiver"]["pinned"])  # type: ignore[index]
            self.assertEqual(pinned["arity"]["full"], 1)  # type: ignore[index]
            self.assertEqual(pinned["parameters"][0]["name"], "delta")  # type: ignore[index]

            field_view = query("Buffer.step")
            self.assertEqual(field_view["receiver"]["mode"], "field_view")  # type: ignore[index]
            self.assertTrue(field_view["receiver"]["field_view"])  # type: ignore[index]
            self.assertEqual(field_view["arity"]["full"], 0)  # type: ignore[index]
            self.assertEqual(field_view["parameters"], [])

            dtor = query("Buffer.drop")
            self.assertEqual(dtor["kind"], "destructor")
            self.assertEqual(dtor["receiver"]["mode"], "exclusive_borrow")  # type: ignore[index]
            self.assertEqual(dtor["parameters"], [])

        # Q04: Default arguments, direct vs indirect calls, forbidden interface default, live const edit.
        def test_q04_default_arguments_and_indirect_call(self) -> None:
            work = self.cwd / "q04_defaults"
            work.mkdir()
            tpl = "\n".join(
                [
                    "module q04_defaults;",
                    "const MAX_SCORE: i32 = {limit};",
                    "pub fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {{",
                    "    return value >= low && value <= high;",
                    "}}",
                    "fn main(): i32 {{",
                    "    if (!in_range(50)) {{ return 1; }}",
                    "    let check: fn(i32, i32, i32): bool = in_range;",
                    "    if (!check(50, 0, MAX_SCORE)) {{ return 2; }}",
                    "    if (check(50, 60, MAX_SCORE)) {{ return 3; }}",
                    "    return 0;",
                    "}}",
                    "",
                ]
            )
            fixture = work / "defaults.agni"
            fixture.write_text(tpl.format(limit=100), encoding="utf-8")

            doc1 = self.invoke_json("api", "in_range", "--source-file", fixture, "--format", "json", command="api")
            d1 = doc1["data"]
            assert isinstance(d1, dict)
            self.assertEqual(d1["arity"]["required_direct"], 1)  # type: ignore[index]
            self.assertEqual(d1["arity"]["full"], 3)  # type: ignore[index]
            p1 = d1["parameters"]
            assert isinstance(p1, list) and len(p1) == 3
            self.assertIsNone(p1[0]["default"])
            self.assertEqual(p1[1]["default"]["value_text"], "0")
            self.assertEqual(p1[2]["default"]["value_text"], "100")

            # Direct 1-arg and indirect 3-arg compile and run.
            self.build_and_run(work, fixture, expect_exit=0)

            # Indirect 1-arg call must fail check.
            bad_indirect = work / "bad_indirect.agni"
            bad_indirect.write_text(
                "\n".join(
                    [
                        "module bad_indirect;",
                        "fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;",
                        "fn main(): i32 {",
                        "    let check: fn(i32, i32, i32): bool = in_range;",
                        "    if (!check(50)) { return 1; }",
                        "    return 0;",
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.check_expect_error(work, bad_indirect)

            # Interface default parameter must be rejected by compiler.
            bad_iface = work / "bad_iface.agni"
            bad_iface.write_text(
                "\n".join(
                    [
                        "module bad_iface;",
                        "interface Drawable {",
                        "    fn draw(scale: f32 = 1.0);",
                        "}",
                        "fn main(): i32 { return 0; }",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.check_expect_error(work, bad_iface)

            # Editing MAX_SCORE immediately updates `api` output.
            fixture.write_text(tpl.format(limit=250), encoding="utf-8")
            doc2 = self.invoke_json("api", "in_range", "--source-file", fixture, "--format", "json", command="api")
            p2 = doc2["data"]["parameters"]  # type: ignore[index]
            self.assertEqual(p2[2]["default"]["value_text"], "250")

        # Q05: Handwritten impl, interface default, delegated member (private inner hidden), and ambiguity.
        def test_q05_impl_default_delegated_and_conflict(self) -> None:
            work = self.cwd / "q05_dispatch"
            work.mkdir()
            fixture = work / "dispatch.agni"
            fixture.write_text(
                "\n".join(
                    [
                        "module q05_dispatch;",
                        "pub interface Greet {",
                        "    fn hello(): i32;",
                        "    fn twice(): i32 => self.hello() + self.hello();",
                        "}",
                        "pub struct Inner: Greet {",
                        "    secret_val: i32;",
                        "}",
                        "pub fn Inner.hello(): i32 {",
                        "    return self.secret_val;",
                        "}",
                        "pub struct Outer: Greet(secret_inner) {",
                        "    secret_inner: Inner;",
                        "}",
                        "fn main(): i32 {",
                        "    let o = Outer { secret_inner: Inner { secret_val: 21 } };",
                        "    return if (o.hello() == 21 && o.twice() == 42) { 0 } else { 1 };",
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.build_and_run(work, fixture, expect_exit=0)

            handwritten = self.invoke_json("api", "Inner.hello", "--source-file", fixture, "--format", "json", command="api")
            hw = handwritten["data"]
            assert isinstance(hw, dict)
            self.assertEqual(hw["dispatch"]["origin"], "interface_impl")  # type: ignore[index]

            iface_default = self.invoke_json(
                "api", "Greet.twice", "--source-file", fixture, "--format", "json", command="api"
            )
            idflt = iface_default["data"]
            assert isinstance(idflt, dict)
            self.assertIn(idflt["dispatch"]["origin"], ("interface_default", "default"))  # type: ignore[index]

            delegated = self.invoke_json("api", "Outer.hello", "--source-file", fixture, "--format", "json", command="api")
            dg = delegated["data"]
            assert isinstance(dg, dict)
            self.assertEqual(dg["dispatch"]["origin"], "delegated")  # type: ignore[index]
            self.assertIsNone(dg["dispatch"]["delegated_via"])  # type: ignore[index]
            self.assertNotIn("secret_inner", json.dumps(dg))

            # Ambiguous unqualified lookup must return typed `ambiguous` error (exit 1) and never guess.
            amb = self.invoke_json(
                "api",
                "hello",
                "--source-file",
                fixture,
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
            )
            self.assertIsNone(amb["data"])
            self.assertEqual(amb["error"]["code"], "ambiguous")  # type: ignore[index]
            cands = amb["error"]["candidates"]  # type: ignore[index]
            self.assertGreaterEqual(len(cands), 2)

        # Q06: Generic function (explicit vs inferred args) and contextual factory (known vs unknown owner).
        def test_q06_generic_calls_and_contextual_factory(self) -> None:
            work = self.cwd / "q06_generics"
            work.mkdir()
            fixture = work / "generics.agni"
            fixture.write_text(
                "\n".join(
                    [
                        "module q06_generics;",
                        "pub fn identity<T>(x: T): T {",
                        "    return x;",
                        "}",
                        "pub struct Token {",
                        "    value: i32;",
                        "}",
                        "pub fn Token::create(value: i32): Token {",
                        "    return Token { value };",
                        "}",
                        "pub struct Holder {",
                        "    tok: Token;",
                        "}",
                        "fn main(): i32 {",
                        "    let a = identity<i32>(10);",
                        "    let b = identity(32);",
                        "    let h = Holder { tok: .create(a + b) };",
                        "    return if (h.tok.value == 42) { 0 } else { 1 };",
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.build_and_run(work, fixture, expect_exit=0)

            id_doc = self.invoke_json("api", "identity", "--source-file", fixture, "--format", "json", command="api")
            id_data = id_doc["data"]
            assert isinstance(id_data, dict)
            self.assertEqual(id_data["generics"], ["T"])
            self.assertEqual(id_data["arity"]["full"], 1)  # type: ignore[index]

            # Contextual factory without an expected owner type must fail check.
            unknown_owner = work / "unknown_owner.agni"
            unknown_owner.write_text(
                "\n".join(
                    [
                        "module unknown_owner;",
                        "struct Token { value: i32; }",
                        "fn Token::create(value: i32): Token => Token { value };",
                        "fn main(): i32 {",
                        "    let t = .create(42);",
                        "    return t.value;",
                        "}",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            self.check_expect_error(work, unknown_owner)

        # Q07: Closures and generic placeholders per mode (2026 vs legacy) + explicit closure compile/run.
        def test_q07_closures_and_placeholders_per_mode(self) -> None:
            g_2026 = self.invoke_json("guide", "generics", "--language", "2026", "--format", "json", command="guide")
            g_leg = self.invoke_json("guide", "generics", "--language", "legacy", "--format", "json", command="guide")
            self.assertEqual(g_2026["data"]["language_mode"], "2026")  # type: ignore[index]
            self.assertEqual(g_leg["data"]["language_mode"], "legacy")  # type: ignore[index]
            self.assertTrue(g_2026["data"].get("mode_note"))  # type: ignore[index]
            self.assertTrue(g_leg["data"].get("mode_note"))  # type: ignore[index]

            ex_2026 = self.invoke_json(
                "examples", "--topic", "generics", "--language", "2026", "--format", "json", command="examples"
            )
            ex_leg = self.invoke_json(
                "examples", "--topic", "generics", "--language", "legacy", "--format", "json", command="examples"
            )
            self.assertGreater(ex_2026["data"]["total"], 0)  # type: ignore[index]
            self.assertEqual(ex_leg["data"]["total"], 0)  # type: ignore[index]
            ids_2026 = [it["id"] for it in ex_2026["data"]["items"]]  # type: ignore[index]
            self.assertIn("closures/fn-bounds", ids_2026)

            closure_doc = self.invoke_json(
                "examples", "--id", "closures/fn-bounds", "--language", "2026", "--format", "json", command="examples"
            )
            work = self.cwd / "q07_closures"
            work.mkdir()
            files = closure_doc["data"]["files"]  # type: ignore[index]
            for f in files:
                dest = work / f["name"]
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_text(f["content"], encoding="utf-8")
            entry = work / closure_doc["data"]["entry_file"]  # type: ignore[index]
            expected_result = str(closure_doc["data"]["expected_result"])  # type: ignore[index]
            expect_exit = int(expected_result.split(":", 1)[1]) if expected_result.startswith("exit:") else 0
            self.build_and_run(work, entry, language="2026", expect_exit=expect_exit)

        # Q08: Independent freshness invalidation for const, alias, doc, re-export, --target, and --features.
        def test_q08_freshness_invalidation_matrix(self) -> None:
            ws = self.cwd / "q08_fresh"
            util_src_tpl = "\n".join(
                [
                    "module util;",
                    "{extra_import}",
                    "const LIMIT: i32 = {limit};",
                    "/// {doc}",
                    "pub fn val(x: i32 = LIMIT): i32 {{",
                    "    return x;",
                    "}}",
                    "",
                ]
            )
            util_dir = _write_pkg(
                ws / "util",
                name="util",
                entry="src/lib.agni",
                main_src=util_src_tpl.format(limit=10, extra_import="", doc="Doc alpha"),
            )
            app_dir = _write_pkg(
                ws / "app",
                name="app",
                deps={"dep_a": "../util"},
                features={"default": [], "feat_x": []},
                main_src="\n".join(
                    [
                        "module app;",
                        "import dep_a::val;",
                        '@build::feature("feat_x")',
                        "pub fn gated(): i32 { return 7; }",
                        "fn main(): i32 { return val(); }",
                        "",
                    ]
                ),
            )
            self.invoke("fetch", "--manifest-path", app_dir / "agni.toml", cwd=app_dir, status=0)

            # (1) Named constant only
            before_const = self.invoke_json(
                "api", "--dependency", "dep_a", "val", "--format", "json", command="api", cwd=app_dir
            )["data"]
            self.assertEqual(before_const["parameters"][0]["default"]["value_text"], "10")  # type: ignore[index]
            (util_dir / "src" / "lib.agni").write_text(
                util_src_tpl.format(limit=77, extra_import="", doc="Doc alpha"), encoding="utf-8"
            )
            after_const = self.invoke_json(
                "api", "--dependency", "dep_a", "val", "--format", "json", command="api", cwd=app_dir
            )["data"]
            self.assertEqual(after_const["parameters"][0]["default"]["value_text"], "77")  # type: ignore[index]

            # (2) Doc comment only
            self.assertEqual(after_const["summary"], "Doc alpha")  # type: ignore[index]
            (util_dir / "src" / "lib.agni").write_text(
                util_src_tpl.format(limit=77, extra_import="", doc="Doc bravo"), encoding="utf-8"
            )
            after_doc = self.invoke_json(
                "api", "--dependency", "dep_a", "val", "--format", "json", command="api", cwd=app_dir
            )["data"]
            self.assertEqual(after_doc["summary"], "Doc bravo")  # type: ignore[index]

            # (3) Public re-export only
            (util_dir / "src" / "reexp.agni").write_text("module reexp;\npub fn reexp_fn(): i32 { return 3; }\n", encoding="utf-8")
            (util_dir / "src" / "lib.agni").write_text(
                util_src_tpl.format(limit=77, extra_import="pub import reexp::reexp_fn;", doc="Doc bravo"),
                encoding="utf-8",
            )
            after_reexp = self.invoke_json(
                "api", "--dependency", "dep_a", "reexp_fn", "--format", "json", command="api", cwd=app_dir
            )["data"]
            self.assertEqual(after_reexp["name"], "reexp_fn")  # type: ignore[index]

            # (4) Dependency alias only
            (app_dir / "agni.toml").write_text(
                (app_dir / "agni.toml").read_text(encoding="utf-8").replace("dep_a =", "dep_b ="),
                encoding="utf-8",
            )
            (app_dir / "src" / "main.agni").write_text(
                (app_dir / "src" / "main.agni").read_text(encoding="utf-8").replace("dep_a::", "dep_b::"),
                encoding="utf-8",
            )
            self.invoke("fetch", "--manifest-path", app_dir / "agni.toml", cwd=app_dir, status=0)
            alias_new = self.invoke_json(
                "api", "--dependency", "dep_b", "val", "--format", "json", command="api", cwd=app_dir
            )
            self.assertEqual(alias_new["data"]["path"], "dep_b::val")  # type: ignore[index]
            alias_old = self.invoke_json(
                "api",
                "--dependency",
                "dep_a",
                "val",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(alias_old["error"]["code"], "not_found")  # type: ignore[index]

            # (5) --target change updates selection and invalidates test_argv for cross-target.
            host_target = "windows-x64" if os.name == "nt" else "linux-x64"
            cross_target = "linux-x64" if os.name == "nt" else "windows-x64"
            host_ctx = self.invoke_json(
                "context", "--target", host_target, "--format", "json", command="context", cwd=app_dir
            )
            cross_ctx = self.invoke_json(
                "context", "--target", cross_target, "--format", "json", command="context", cwd=app_dir
            )
            self.assertEqual(host_ctx["selection"]["target"], host_target)  # type: ignore[index]
            self.assertEqual(cross_ctx["selection"]["target"], cross_target)  # type: ignore[index]
            self.assertIsNone(cross_ctx["data"]["verification"]["test_argv"])  # type: ignore[index]

            # (6) --features toggle
            no_feat = self.invoke_json(
                "api",
                "--scope",
                "project",
                "gated",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=app_dir,
            )
            self.assertEqual(no_feat["error"]["code"], "not_found")  # type: ignore[index]
            with_feat = self.invoke_json(
                "api",
                "--scope",
                "project",
                "--features",
                "feat_x",
                "gated",
                "--format",
                "json",
                command="api",
                cwd=app_dir,
            )
            self.assertEqual(with_feat["data"]["name"], "gated")  # type: ignore[index]

        # Q09: Relocated install offline, stripped PATH, broken workspace, zero writes, zero host leaks.
        def test_q09_relocated_install_offline_readonly(self) -> None:
            with tempfile.TemporaryDirectory() as install_tmp, tempfile.TemporaryDirectory() as run_tmp:
                install_root = Path(install_tmp).resolve()
                run_root = Path(run_tmp).resolve()
                relocated_exe = _stage_relocated_install(install_root, AGNI, self.shared_bundle_dir)

                _write_pkg(
                    run_root / "dep_ro",
                    name="dep_ro",
                    entry="src/lib.agni",
                    main_src="module dep_ro;\npub fn one(): i32 { return 1; }\n",
                )
                broken_ws = _write_pkg(
                    run_root / "broken_ws",
                    name="broken_ws",
                    deps={"dep_ro": "../dep_ro"},
                    main_src="fn main( { broken\n",
                )
                # No agni.lock created: broken workspace + missing lockfile.

                install_snap_before = snapshot_tree(install_root)
                ws_snap_before = snapshot_tree(run_root)
                env = _stripped_env()
                forbidden = [ROOT, install_root, run_root]

                g_doc = self.invoke_json("guide", "--format", "json", command="guide", exe=relocated_exe, cwd=run_root, env=env)
                self.assert_no_host_leaks(g_doc, forbidden)

                ex_doc = self.invoke_json(
                    "examples", "--limit", "5", "--format", "json", command="examples", exe=relocated_exe, cwd=run_root, env=env
                )
                self.assert_no_host_leaks(ex_doc, forbidden)

                exp_doc = self.invoke_json(
                    "explain", "E0202", "--format", "json", command="explain", exe=relocated_exe, cwd=run_root, env=env
                )
                self.assertEqual(exp_doc["data"]["code"], "E0202")  # type: ignore[index]
                self.assert_no_host_leaks(exp_doc, forbidden)

                api_doc = self.invoke_json(
                    "api",
                    "std::fs::read_to_string",
                    "--format",
                    "json",
                    command="api",
                    exe=relocated_exe,
                    cwd=run_root,
                    env=env,
                )
                self.assertEqual(api_doc["data"]["path"], "std::fs::read_to_string")  # type: ignore[index]
                self.assert_no_host_leaks(api_doc, forbidden)

                search_doc = self.invoke_json(
                    "search",
                    "read text file",
                    "--format",
                    "json",
                    command="search",
                    exe=relocated_exe,
                    cwd=run_root,
                    env=env,
                )
                self.assertTrue(search_doc["data"]["items"])  # type: ignore[index]
                self.assert_no_host_leaks(search_doc, forbidden)

                ctx_doc = self.invoke_json(
                    "context",
                    "--format",
                    "json",
                    command="context",
                    expect_status="partial",
                    exe=relocated_exe,
                    cwd=broken_ws,
                    env=env,
                )
                self.assertEqual(ctx_doc["data"]["workspace"]["lock_state"], "missing")  # type: ignore[index]
                self.assertFalse((broken_ws / "agni.lock").exists())
                self.assert_no_host_leaks(ctx_doc, forbidden)

                self.assertEqual(install_snap_before, snapshot_tree(install_root), "relocated install was mutated")
                self.assertEqual(ws_snap_before, snapshot_tree(run_root), "read-only queries mutated workspace")

        # Q10: Incompatible/tampered bundles + `agni new --agents` onboarding checks.
        def test_q10_incompatible_bundle_and_onboarding(self) -> None:
            # (a) Wrong schema_version in bundle.json -> index_mismatch (exit 1).
            bad_ver = self.cwd / "bad_ver_bundle"
            bad_ver.mkdir()
            (bad_ver / "bundle.json").write_text(
                json.dumps({"schema_version": "999.0", "generator_version": 1, "files": {}}),
                encoding="utf-8",
            )
            ver_err = self.invoke_json(
                "guide",
                "--format",
                "json",
                command="guide",
                expect_status="error",
                exit_code=1,
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_ver)},
            )
            self.assertEqual(ver_err["error"]["code"], "index_mismatch")  # type: ignore[index]

            # (b) Tampered guide.json (sha256 mismatch) -> index_mismatch (exit 1).
            bad_sha = self.cwd / "bad_sha_bundle"
            bad_sha.mkdir()
            shutil.copy2(AGENTS_DATA_DIR / "bundle.json", bad_sha / "bundle.json")
            (bad_sha / "guide.json").write_text('{"corrupt":true}\n', encoding="utf-8")
            sha_err = self.invoke_json(
                "guide",
                "--format",
                "json",
                command="guide",
                expect_status="error",
                exit_code=1,
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_sha)},
            )
            self.assertEqual(sha_err["error"]["code"], "index_mismatch")  # type: ignore[index]

            # (c) Missing referenced file in bundle dir -> bundle_missing (exit 1).
            missing_file = self.cwd / "missing_file_bundle"
            missing_file.mkdir()
            shutil.copy2(AGENTS_DATA_DIR / "bundle.json", missing_file / "bundle.json")
            miss_err = self.invoke_json(
                "guide",
                "--format",
                "json",
                command="guide",
                expect_status="error",
                exit_code=1,
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(missing_file)},
            )
            self.assertEqual(miss_err["error"]["code"], "bundle_missing")  # type: ignore[index]

            # (d) Corrupted std-index.json with valid bundle manifest sha256 -> index_mismatch (exit 1).
            bad_idx = self.cwd / "bad_std_index_bundle"
            bad_idx.mkdir()
            bad_idx_bytes = b'{"invalid_std_index": true}\n'
            (bad_idx / "std-index.json").write_bytes(bad_idx_bytes)
            (bad_idx / "bundle.json").write_text(
                json.dumps(
                    {
                        "schema_version": EXPECTED_SCHEMA,
                        "generator_version": 1,
                        "files": {
                            "std-index.json": {
                                "bytes": len(bad_idx_bytes),
                                "sha256": _sha256_bytes(bad_idx_bytes),
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            idx_err = self.invoke_json(
                "api",
                "std::fs::read_to_string",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_idx)},
            )
            self.assertEqual(idx_err["error"]["code"], "index_mismatch")  # type: ignore[index]

            # (e) With incompatible bundle, `agni explain E0202`, `explain --format json`, and `doc --format json` still work.
            exp_text = self.invoke(
                "explain", "E0202", extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_ver)}, status=0
            )
            self.assertIn("E0202", exp_text.stdout)
            exp_json = self.invoke_json(
                "explain",
                "E0202",
                "--format",
                "json",
                command="explain",
                expect_status="partial",
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_ver)},
            )
            self.assertEqual(exp_json["data"]["code"], "E0202")  # type: ignore[index]
            self.assertGreaterEqual(len(exp_json["warnings"]), 1)  # type: ignore[arg-type]

            doc_sample = self.cwd / "doc_sample.agni"
            doc_sample.write_text("module doc_sample;\n/// Sample doc.\npub fn f(): i32 { return 1; }\n", encoding="utf-8")
            doc_res = self.invoke(
                "doc",
                doc_sample,
                "--format",
                "json",
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_ver)},
                status=0,
            )
            doc_payload = json.loads(doc_res.stdout)
            self.assertIsInstance(doc_payload, dict)

            # (f) Onboarding: `agni guide --template agents` byte-identical to `agni new --agents` (bin & --lib).
            tmpl_raw = subprocess.run(
                [str(AGNI), "guide", "--template", "agents"],
                cwd=self.cwd,
                env=dict(
                    os.environ,
                    NO_COLOR="1",
                    AGNI_DAEMON="off",
                    AGNI_STD_CACHE="off",
                    AGNI_AGENT_BUNDLE_DIR=str(self.shared_bundle_dir),
                ),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=60,
            )
            self.assertEqual(tmpl_raw.returncode, 0)
            template_bytes = tmpl_raw.stdout.replace(b"\r\n", b"\n")
            self.assertTrue(template_bytes)

            bin_dir = self.cwd / "new_bin_agents"
            self.invoke("new", bin_dir, "--agents", status=0)
            self.assertEqual((bin_dir / "AGENTS.md").read_bytes().replace(b"\r\n", b"\n"), template_bytes)

            lib_dir = self.cwd / "new_lib_agents"
            self.invoke("new", lib_dir, "--lib", "--agents", status=0)
            self.assertEqual((lib_dir / "AGENTS.md").read_bytes().replace(b"\r\n", b"\n"), template_bytes)

            plain_dir = self.cwd / "new_plain"
            self.invoke("new", plain_dir, status=0)
            self.assertFalse((plain_dir / "AGENTS.md").exists(), "default `agni new` must not create AGENTS.md")

            # Re-running `agni new` on existing directory fails without mutating existing files.
            before_existing = snapshot_tree(bin_dir)
            self.invoke("new", bin_dir, "--agents", status=1)
            self.assertEqual(before_existing, snapshot_tree(bin_dir))

            before_plain = snapshot_tree(plain_dir)
            self.invoke("new", plain_dir, status=1)
            self.assertEqual(before_plain, snapshot_tree(plain_dir))

        def test_wave4_a5_regressions(self) -> None:
            # CR-234: `More:` line preserves `--full` across paginated `agni api` text output.
            full_page = self.invoke("api", "std::fs::File", "--full", "--limit", "1", "--offset", "0", status=0)
            more_lines = [line for line in full_page.stdout.splitlines() if line.startswith("More: ")]
            self.assertTrue(more_lines, f"expected More: pagination line in output:\n{full_page.stdout}")
            self.assertIn("--full", more_lines[0])
            self.assertIn("--offset 1", more_lines[0])
            self.assertIn("--limit 1", more_lines[0])

            # CR-235: `incomplete_scope` for `--scope all` must not suggest already-searched scopes.
            outside_dir = self.cwd / "outside_cr235"
            outside_dir.mkdir(parents=True, exist_ok=True)
            incomp_all = self.invoke_json(
                "api",
                "--scope",
                "all",
                "missing_sym_cr235",
                "--format",
                "json",
                command="api",
                expect_status="error",
                exit_code=1,
                cwd=outside_dir,
            )
            self.assertEqual(incomp_all["error"]["code"], "incomplete_scope")  # type: ignore[index]
            self.assertNotIn("next_argv", incomp_all["error"])  # type: ignore[operator]
            self.assertNotIn("--scope std", incomp_all["error"]["message"])  # type: ignore[index]
            self.assertNotIn("--scope project", incomp_all["error"]["message"])  # type: ignore[index]

            # CR-239: Verification commands keep `--manifest-path` relative to caller cwd when targeting sibling/member.
            pkg_a = self.cwd / "cr239_pkg_a"
            pkg_b = self.cwd / "cr239_pkg_b"
            for pkg_dir, pkg_name in ((pkg_a, "pkga"), (pkg_b, "pkgb")):
                (pkg_dir / "src").mkdir(parents=True, exist_ok=True)
                (pkg_dir / "agni.toml").write_text(
                    f'[package]\nname = "{pkg_name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                    encoding="utf-8",
                )
                (pkg_dir / "src" / "main.agni").write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

            sib_ctx = self.invoke_json(
                "context",
                "--manifest-path",
                "../cr239_pkg_b/agni.toml",
                "--format",
                "json",
                command="context",
                cwd=pkg_a,
            )
            sib_ver = sib_ctx["data"]["verification"]  # type: ignore[index]
            self.assertEqual(sib_ver["check_argv"], ["agni", "check", "--manifest-path", "../cr239_pkg_b/agni.toml"])
            self.assertEqual(sib_ver["test_argv"], ["agni", "test", "--manifest-path", "../cr239_pkg_b/agni.toml"])

            ws_root = self.cwd / "cr239_ws"
            ws_member = ws_root / "member_b"
            (ws_member / "src").mkdir(parents=True, exist_ok=True)
            (ws_root / "agni.toml").write_text('[workspace]\nmembers = ["member_b"]\n', encoding="utf-8")
            (ws_member / "agni.toml").write_text(
                '[package]\nname = "member_b"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                encoding="utf-8",
            )
            (ws_member / "src" / "main.agni").write_text(
                "module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8"
            )
            mem_ctx = self.invoke_json(
                "context",
                "--manifest-path",
                "../cr239_ws/member_b/agni.toml",
                "--format",
                "json",
                command="context",
                cwd=pkg_a,
            )
            mem_ver = mem_ctx["data"]["verification"]  # type: ignore[index]
            self.assertEqual(
                mem_ver["check_argv"], ["agni", "check", "--manifest-path", "../cr239_ws/member_b/agni.toml"]
            )
            self.assertEqual(
                mem_ver["test_argv"], ["agni", "test", "--manifest-path", "../cr239_ws/member_b/agni.toml"]
            )

            # CR-243: Valid empty explain_links.json returns status="ok" with no warnings; missing file returns partial+warning.
            empty_bundle = self.cwd / "cr243_empty_bundle"
            empty_bundle.mkdir(parents=True, exist_ok=True)
            empty_bytes = b"{}\n"
            (empty_bundle / "explain_links.json").write_bytes(empty_bytes)
            (empty_bundle / "bundle.json").write_text(
                json.dumps(
                    {
                        "schema_version": EXPECTED_SCHEMA,
                        "generator_version": 1,
                        "files": {
                            "explain_links.json": {
                                "bytes": len(empty_bytes),
                                "sha256": _sha256_bytes(empty_bytes),
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            ok_exp = self.invoke_json(
                "explain",
                "E0202",
                "--format",
                "json",
                command="explain",
                expect_status="ok",
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(empty_bundle)},
            )
            self.assertEqual(ok_exp["warnings"], [])
            self.assertEqual(ok_exp["data"]["guide_topics"], [])  # type: ignore[index]
            self.assertEqual(ok_exp["data"]["example_ids"], [])  # type: ignore[index]

            miss_bundle = self.cwd / "cr243_missing_bundle"
            miss_bundle.mkdir(parents=True, exist_ok=True)
            shutil.copy2(empty_bundle / "bundle.json", miss_bundle / "bundle.json")
            degraded_exp = self.invoke_json(
                "explain",
                "E0202",
                "--format",
                "json",
                command="explain",
                expect_status="partial",
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(miss_bundle)},
            )
            self.assertGreaterEqual(len(degraded_exp["warnings"]), 1)  # type: ignore[arg-type]
            self.assertEqual(degraded_exp["data"]["guide_topics"], [])  # type: ignore[index]
            self.assertEqual(degraded_exp["data"]["example_ids"], [])  # type: ignore[index]

            # CR-244: Truncated explain JSON error echoes remain valid UTF-8 across 2-, 3-, and 4-byte boundaries.
            for label, bad_code in (
                ("2byte", "a" * 15 + "\u00e9xyz"),
                ("3byte", "a" * 14 + "\u20acxyz"),
                ("4byte", "a" * 13 + "\U0001f600xyz"),
            ):
                with self.subTest(utf8_case=label):
                    raw = subprocess.run(
                        [str(AGNI), "explain", bad_code, "--format", "json"],
                        cwd=self.cwd,
                        env=dict(
                            os.environ,
                            NO_COLOR="1",
                            AGNI_DAEMON="off",
                            AGNI_STD_CACHE="off",
                            AGNI_AGENT_BUNDLE_DIR=str(self.shared_bundle_dir),
                        ),
                        stdin=subprocess.DEVNULL,
                        capture_output=True,
                        timeout=60,
                    )
                    self.assertEqual(raw.returncode, 1)
                    decoded = raw.stdout.decode("utf-8", errors="strict")
                    doc = json.loads(decoded)
                    self.assert_envelope(doc, "explain", "error")
                    self.assertEqual(doc["error"]["code"], "not_found")
                    self.assertIn("...", doc["error"]["message"])
                    self.assertNotIn("\ufffd", doc["error"]["message"])

            # CR-245: Module-qualified Owner::member / Owner.member scoring honors the requested module qualifier.
            qual_proj = self.cwd / "cr245_proj"
            (qual_proj / "src").mkdir(parents=True, exist_ok=True)
            (qual_proj / "agni.toml").write_text(
                '[package]\nname = "cr245"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
                encoding="utf-8",
            )
            (qual_proj / "src" / "alpha.agni").write_text(
                "\n".join(
                    [
                        "module alpha;",
                        "pub struct Builder {",
                        "    v: i32;",
                        "}",
                        "pub fn Builder::build(): i32 { return 1; }",
                        "pub fn Builder.run(): i32 { return self.v; }",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            (qual_proj / "src" / "beta.agni").write_text(
                "\n".join(
                    [
                        "module beta;",
                        "pub struct Builder {",
                        "    v: i32;",
                        "}",
                        "pub fn Builder::build(): i32 { return 2; }",
                        "pub fn Builder.run(): i32 { return self.v; }",
                        "",
                    ]
                ),
                encoding="utf-8",
            )
            (qual_proj / "src" / "lib.agni").write_text(
                "module lib;\nimport alpha;\nimport beta;\n",
                encoding="utf-8",
            )
            for query, expected_mod, expected_reason in (
                ("alpha::Builder.build", "alpha", "exact_path"),
                ("beta::Builder.build", "beta", "exact_path"),
                ("alpha::Builder::run", "alpha", "owner_and_member"),
                ("beta::Builder::run", "beta", "owner_and_member"),
            ):
                with self.subTest(qualified_query=query):
                    res = self.invoke_json(
                        "search",
                        "--scope",
                        "project",
                        query,
                        "--format",
                        "json",
                        command="search",
                        cwd=qual_proj,
                    )
                    items = res["data"]["items"]  # type: ignore[index]
                    self.assertTrue(items, f"expected hits for {query}")
                    self.assertEqual(
                        items[0]["module"],
                        expected_mod,
                        f"{query}: expected top hit in {expected_mod}, got {items[0]!r}",
                    )
                    self.assertEqual(items[0]["match_reason"], expected_reason)
                    for other in items[1:]:
                        if other["module"] in ("alpha", "beta") and other["module"] != expected_mod:
                            self.assertNotEqual(other["match_reason"], "owner_and_member")

            unqual = self.invoke_json(
                "search",
                "--scope",
                "project",
                "Builder::build",
                "--format",
                "json",
                command="search",
                cwd=qual_proj,
            )
            unqual_items = unqual["data"]["items"]  # type: ignore[index]
            unqual_modules = {item["module"] for item in unqual_items}
            self.assertTrue({"alpha", "beta"}.issubset(unqual_modules), f"got {unqual_items!r}")

            # Shared shell-token splitter (no command execution) matching QueryJson::FormatArgvTokenForShell.
            def split_display_argv(line: str) -> list[str]:
                tokens: list[str] = []
                i = 0
                n = len(line)
                while i < n:
                    while i < n and line[i] == " ":
                        i += 1
                    if i >= n:
                        break
                    buf: list[str] = []
                    if line[i] == "'":
                        i += 1
                        while i < n:
                            if line[i] == "'":
                                if os.name == "nt" and i + 1 < n and line[i + 1] == "'":
                                    buf.append("'")
                                    i += 2
                                    continue
                                if os.name != "nt" and line[i : i + 4] == "'\\''":
                                    buf.append("'")
                                    i += 4
                                    continue
                                i += 1
                                break
                            buf.append(line[i])
                            i += 1
                    else:
                        while i < n and line[i] != " ":
                            buf.append(line[i])
                            i += 1
                    tokens.append("".join(buf))
                return tokens

            # CR-236 & CR-238: Context and Search share shell-safe rendering for paths with spaces, $, backtick, Unicode.
            special_dir_name = "mem $a `b` (c)" if os.name == "nt" else "mem $a `b` \u20ac"
            special_ws = self.cwd / "cr236_ws"
            special_member = special_ws / special_dir_name
            (special_member / "src").mkdir(parents=True, exist_ok=True)
            (special_ws / "agni.toml").write_text(
                f'[workspace]\nmembers = ["{special_dir_name}"]\n',
                encoding="utf-8",
            )
            (special_member / "agni.toml").write_text(
                '[package]\nname = "special"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                encoding="utf-8",
            )
            (special_member / "src" / "main.agni").write_text(
                "module main;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            special_manifest_rel = f"{special_dir_name}/agni.toml"

            ctx_special_json = self.invoke_json(
                "context", "--format", "json", command="context", expect_status="partial", cwd=special_ws
            )
            self.assertEqual(
                ctx_special_json["data"]["workspace"]["members"][0]["manifest_path"],  # type: ignore[index]
                special_manifest_rel,
            )
            ctx_special_text = self.invoke("context", cwd=special_ws, status=0)
            select_lines = [
                line.strip() for line in ctx_special_text.stdout.splitlines() if "Select a member: " in line
            ]
            self.assertTrue(select_lines, ctx_special_text.stdout)
            select_cmd = select_lines[0].split("Select a member: ", 1)[1]
            self.assertEqual(
                split_display_argv(select_cmd),
                ["agni", "context", "--manifest-path", special_manifest_rel],
            )
            self.assertIn("'" + special_manifest_rel + "'", select_cmd)

            ctx_member_text = self.invoke(
                "context", "--manifest-path", special_manifest_rel, cwd=special_ws, status=0
            )
            check_lines = [line.strip() for line in ctx_member_text.stdout.splitlines() if line.strip().startswith("check: ")]
            self.assertTrue(check_lines, ctx_member_text.stdout)
            ctx_check_argv = split_display_argv(check_lines[0].split("check: ", 1)[1])
            ctx_mp_idx = ctx_check_argv.index("--manifest-path")
            self.assertEqual(ctx_check_argv[ctx_mp_idx + 1], special_manifest_rel)

            search_special_text = self.invoke(
                "search",
                "--scope",
                "std",
                "read file",
                "--limit",
                "1",
                "--manifest-path",
                special_manifest_rel,
                cwd=special_ws,
                status=0,
            )
            search_next_lines = [line for line in search_special_text.stdout.splitlines() if line.startswith("Next: ")]
            search_more_lines = [line for line in search_special_text.stdout.splitlines() if line.startswith("More: ")]
            self.assertTrue(search_next_lines, search_special_text.stdout)
            self.assertTrue(search_more_lines, search_special_text.stdout)
            search_next_argv = split_display_argv(search_next_lines[0].split("Next: ", 1)[1])
            search_more_argv = split_display_argv(search_more_lines[0].split("More: ", 1)[1])
            self.assertEqual(search_next_argv[search_next_argv.index("--manifest-path") + 1], special_manifest_rel)
            self.assertEqual(search_more_argv[search_more_argv.index("--manifest-path") + 1], special_manifest_rel)
            self.assertEqual(search_more_argv[0:3], ["agni", "search", "read file"])
            self.assertIn("'" + special_manifest_rel + "'", search_next_lines[0])
            self.assertIn("'" + special_manifest_rel + "'", search_more_lines[0])
            self.assertIn("'read file'", search_more_lines[0])

            # CR-240 & CR-241: Examples pagination and Guide retry preserve language/target/manifest selection.
            cross_target = "linux-x64" if os.name == "nt" else "windows-x64"
            leg_pkg = self.cwd / "cr241_legacy_pkg"
            (leg_pkg / "src").mkdir(parents=True, exist_ok=True)
            (leg_pkg / "agni.toml").write_text(
                '[package]\nname = "cr241legacy"\nversion = "0.1.0"\nentry = "src/main.agni"\nlanguage = "legacy"\n',
                encoding="utf-8",
            )
            (leg_pkg / "src" / "main.agni").write_text(
                "module main;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )

            ex_page0_text = self.invoke(
                "examples",
                "--language",
                "2026",
                "--target",
                cross_target,
                "--manifest-path",
                "../cr241_legacy_pkg/agni.toml",
                "--limit",
                "1",
                cwd=pkg_a,
                status=0,
            )
            ex_more_lines = [line for line in ex_page0_text.stdout.splitlines() if line.startswith("More: ")]
            self.assertTrue(ex_more_lines, ex_page0_text.stdout)
            ex_more_argv = split_display_argv(ex_more_lines[0].split("More: ", 1)[1])
            self.assertEqual(ex_more_argv[ex_more_argv.index("--language") + 1], "2026")
            self.assertEqual(ex_more_argv[ex_more_argv.index("--target") + 1], cross_target)
            self.assertEqual(ex_more_argv[ex_more_argv.index("--manifest-path") + 1], "../cr241_legacy_pkg/agni.toml")

            # Follow the More: selection flags in JSON and confirm stream matches original offset=1.
            ex_stream = self.invoke_json(
                "examples",
                "--language",
                "2026",
                "--target",
                cross_target,
                "--manifest-path",
                "../cr241_legacy_pkg/agni.toml",
                "--limit",
                "2",
                "--format",
                "json",
                command="examples",
                cwd=pkg_a,
            )
            ex_follow = self.invoke_json(
                *ex_more_argv[1:],
                "--format",
                "json",
                command="examples",
                cwd=pkg_a,
            )
            self.assertEqual(
                ex_follow["data"]["items"][0]["id"],  # type: ignore[index]
                ex_stream["data"]["items"][1]["id"],  # type: ignore[index]
            )

            guide_retry = self.invoke_json(
                "guide",
                "borrowin",
                "--target",
                cross_target,
                "--manifest-path",
                "../cr241_legacy_pkg/agni.toml",
                "--format",
                "json",
                command="guide",
                expect_status="error",
                exit_code=1,
                cwd=pkg_a,
            )
            self.assertEqual(guide_retry["error"]["code"], "not_found")  # type: ignore[index]
            guide_next = guide_retry["error"].get("next_argv")  # type: ignore[index]
            self.assertIsInstance(guide_next, list)
            assert isinstance(guide_next, list)
            self.assertEqual(guide_next[guide_next.index("--language") + 1], "legacy")
            self.assertEqual(guide_next[guide_next.index("--target") + 1], cross_target)
            self.assertEqual(guide_next[guide_next.index("--manifest-path") + 1], "../cr241_legacy_pkg/agni.toml")

            # CR-242: Multiword topic survives pagination as a single shell-quoted argument.
            multi_bundle = self.cwd / "cr242_bundle"
            shutil.copytree(self.shared_bundle_dir, multi_bundle)
            multi_topic = "error handling"
            ex_data = json.loads((multi_bundle / "examples.json").read_text(encoding="utf-8"))
            ex_items = ex_data["examples"] if isinstance(ex_data, dict) and "examples" in ex_data else ex_data["items"]
            pos_items = [
                item
                for item in ex_items
                if item.get("language_mode") == "2026" and item.get("verification_mode") != "expected_rejection"
            ]
            self.assertGreaterEqual(len(pos_items), 2)
            for item in pos_items[:2]:
                topics = list(item.get("topics", []))
                if multi_topic not in topics:
                    topics.append(multi_topic)
                item["topics"] = topics
            multi_ex_bytes = (json.dumps(ex_data) + "\n").encode("utf-8")
            (multi_bundle / "examples.json").write_bytes(multi_ex_bytes)
            bman = json.loads((multi_bundle / "bundle.json").read_text(encoding="utf-8"))
            bman["files"]["examples.json"] = {
                "bytes": len(multi_ex_bytes),
                "sha256": _sha256_bytes(multi_ex_bytes),
            }
            (multi_bundle / "bundle.json").write_text(json.dumps(bman) + "\n", encoding="utf-8")

            multi_text = self.invoke(
                "examples",
                multi_topic,
                "--limit",
                "1",
                extra_env={"AGNI_AGENT_BUNDLE_DIR": str(multi_bundle)},
                status=0,
            )
            multi_more = [line for line in multi_text.stdout.splitlines() if line.startswith("More: ")]
            self.assertTrue(multi_more, multi_text.stdout)
            multi_argv = split_display_argv(multi_more[0].split("More: ", 1)[1])
            self.assertIn("--topic", multi_argv)
            self.assertEqual(multi_argv[multi_argv.index("--topic") + 1], multi_topic)
            self.assertIn("'" + multi_topic + "'", multi_more[0])

    return [("QueryConsumerMatrixTests", QueryQ01Q10Tests)]


for _factory in (
    _section_query_guide_examples,
    _section_query_api_search,
    _section_query_context,
    _section_query_consumer_matrix,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()

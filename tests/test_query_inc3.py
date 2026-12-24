"""Increment 3 tests for `agni context`, project/dependency `api`/`search`, lock isolation, and freshness."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from work_dir import work_dir

GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
QUERY_SCHEMA_PATH = ROOT / "docs" / "schemas" / "query-v1.schema.json"
QUERY_SCHEMA = json.loads(QUERY_SCHEMA_PATH.read_text(encoding="utf-8"))
EXPECTED_SCHEMA = "1.0"
AGNI: Path
WORK: Path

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


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit("usage: test_query_inc3.py <agni_exe> <work_dir>")
    AGNI = Path(sys.argv[1]).resolve()
    WORK = work_dir(sys.argv[2])
    sys.argv = [sys.argv[0], *sys.argv[3:]]
    unittest.main()

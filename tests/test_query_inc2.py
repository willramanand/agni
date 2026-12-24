"""Increment 2 tests for `agni api`, `agni search`, stdlib index emission, and capabilities."""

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


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit("usage: test_query_inc2.py <agni_exe> <work_dir>")
    AGNI = Path(sys.argv[1]).resolve()
    WORK = work_dir(sys.argv[2])
    sys.argv = [sys.argv[0], *sys.argv[3:]]
    unittest.main()

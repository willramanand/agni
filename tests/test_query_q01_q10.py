"""Increment 4 Lane 4: Q01-Q10 mandatory consumer matrix for Agni agent query commands."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from test_query_inc3 import (
    EXPECTED_SCHEMA,
    QUERY_SCHEMA,
    collect_strings,
    has_ancestor_manifest,
    snapshot_tree,
    validate_query_schema,
)
from work_dir import work_dir

GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
STDLIB_DIR = ROOT / "stdlib"
AGENTS_DATA_DIR = ROOT / "data" / "agents"
AGNI: Path
WORK: Path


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
            extra_env={"AGNI_AGENT_BUNDLE_DIR": str(bad_ver)},
        )
        self.assertEqual(exp_json["data"]["code"], "E0202")  # type: ignore[index]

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


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit("usage: test_query_q01_q10.py <agni_exe> <work_dir>")
    AGNI = Path(sys.argv[1]).resolve()
    WORK = work_dir(sys.argv[2])
    sys.argv = [sys.argv[0], *sys.argv[3:]]
    unittest.main()

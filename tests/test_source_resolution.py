"""Compiler and LSP acceptance tests for canonical source resolution.

python -IB test_source_resolution.py AGNI NEW_OUTPUT --tests PATH_TO_CAIRN_TESTS
"""
import argparse
import tempfile
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys
import unittest

MODULE = "module shapes::geometry;\npub fn answer(): i32 { return 42; }\n"
MAIN = "module main;\nimport shapes::geometry;\nfn main(): i32 { return geometry::answer(); }\n"
SYMBOL = "module main;\nimport shapes::geometry::answer;\nfn main(): i32 { return answer(); }\n"
MANIFEST = '[package]\nname = "demo"\nversion = "0.1.0"\n'


def put(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode())
    return path


def save(path, data):
    put(path, json.dumps(data, indent=2, ensure_ascii=False) + "\n")


class Resolution(unittest.TestCase):
    def setUp(self):
        self.root = OUT / self._testMethodName
        self.root.mkdir()
        self.serial = 0

    def write(self, files):
        for path, body in files.items():
            put(self.root / path, body)

    def check(self, jobs, *, failure=None, dependencies=(), plan=False):
        self.serial += 1
        log = self.root / f"{self.serial:02}-j{jobs}"
        log.mkdir()
        dep = log / "check.d"
        args = [str(TOOL), "check", "app/src/main.agni" if plan else "main.agni",
                "--format", "json", "-j", str(jobs)]
        if plan:
            args.extend(["--source-plan", "plan.toml"])
        if dependencies:
            args.extend(["--emit-deps", str(dep)])
        save(log / "inputs.json", {
            "command": args, "expected_error": failure, "expected_deps": dependencies,
            "files": {p.relative_to(self.root).as_posix(): p.read_text(encoding="utf8")
                      for p in sorted(self.root.rglob("*")) if p.suffix in (".agni", ".cx", ".toml")}})
        proc = subprocess.run(args, cwd=self.root, capture_output=True, timeout=120)
        (log / "stdout.json").write_bytes(proc.stdout)
        (log / "stderr.txt").write_bytes(proc.stderr)
        put(log / "exit.txt", f"{proc.returncode}\n")
        self.assertTrue(0 <= proc.returncode < 0x80000000, proc)
        self.assertNotIn(b"\x1b", proc.stdout)
        envelope = json.loads(proc.stdout)
        self.assertEqual(proc.returncode == 0, failure is None, proc)
        self.assertEqual(envelope["status"] == "success", failure is None, envelope)
        if failure:
            self.assertIn(failure, [d["code"] for d in envelope["diagnostics"]], envelope)
        else:
            self.assertEqual(envelope["checks"]["ownership"], "passed")
        if dependencies:
            paths = dep.read_text(encoding="utf8").replace("\\", "/")
            for path in dependencies:
                self.assertIn(path, paths)
            self.assertNotIn(".cx", paths)

    def variants(self, **kwargs):
        for jobs in (1, 4):
            with self.subTest(jobs=jobs):
                self.check(jobs, **kwargs)

    def test_flat_legacy_only(self):
        self.write({"main.agni": MAIN.replace("shapes::", ""),
                    "geometry.cx": MODULE.replace("shapes::", "")})
        self.variants(failure="E0110")

    def test_nested_legacy_only(self):
        self.write({"main.agni": MAIN, "shapes/geometry.cx": MODULE})
        self.variants(failure="E0110")

    def test_parent_symbol_legacy_only(self):
        self.write({"main.agni": SYMBOL, "shapes/geometry.cx": MODULE})
        self.variants(failure="E0110")

    def test_canonical_nested_wins(self):
        self.write({"main.agni": MAIN, "shapes/geometry.agni": MODULE,
                    "shapes/geometry.cx": "module unrelated;\n"})
        self.variants(dependencies=["shapes/geometry.agni"])

    def test_declared_module_mismatch_stops(self):
        self.write({"main.agni": MAIN, "shapes/geometry.agni": "module unrelated;\n",
                    "shapes/geometry.cx": MODULE})
        self.variants(failure="E0112")

    def test_parent_symbol_when_only_deeper_legacy_file_exists(self):
        self.write({"main.agni": SYMBOL, "shapes/geometry.agni": MODULE,
                    "shapes/geometry/answer.cx": "module shapes::geometry::answer;\n"})
        self.variants(dependencies=["shapes/geometry.agni"])

    def test_deeper_canonical_module_precedes_parent_symbol(self):
        self.write({"main.agni": SYMBOL.replace("return answer()", "return answer::number()"),
                    "shapes/geometry.agni": MODULE,
                    "shapes/geometry/answer.agni":
                        "module shapes::geometry::answer;\npub fn number(): i32 { return 42; }\n"})
        self.variants(dependencies=["shapes/geometry/answer.agni"])

    def test_canonical_reexport(self):
        self.write({"main.agni": SYMBOL.replace("shapes::geometry", "facade"),
                    "facade.agni": "module facade;\npub import shapes::geometry::answer;\n",
                    "shapes/geometry.agni": MODULE, "shapes/geometry/answer.cx": "module wrong;\n"})
        self.variants(dependencies=["shapes/geometry.agni"])

    def test_legacy_reexport_fails(self):
        self.write({"main.agni": SYMBOL.replace("shapes::geometry", "facade"),
                    "facade.agni": "module facade;\npub import shapes::geometry::answer;\n",
                    "shapes/geometry.cx": MODULE})
        self.variants(failure="E0110")

    def test_reserved_root(self):
        self.write({"main.agni": "module main;\nimport std::uuid::Uuid;\n"
                    "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                    "std/uuid.cx": "module std::uuid;\n"})
        self.variants()
        self.write({"std/uuid.agni": "module std::uuid;\n"})
        self.variants(failure="E0116")

    def test_alias_conflict_only_for_canonical_sources(self):
        self.write({
            "plan.toml": 'schema_version=2\nentry_package="app"\n'
                         '[[packages]]\nid="app"\nroot="app"\nentry="src/main.agni"\n'
                         'dependencies={geometry="common"}\n'
                         '[[packages]]\nid="common"\nroot="common"\nentry="src/lib.agni"\n',
            "app/src/main.agni": MAIN.replace("shapes::", ""),
            "app/src/geometry.cx": MODULE.replace("shapes::", ""),
            "common/src/lib.agni": MODULE.replace("shapes::geometry", "lib"),
        })
        self.variants(plan=True)
        self.write({"app/src/geometry.agni": MODULE.replace("shapes::", "")})
        self.variants(plan=True, failure="E0113")

    def test_remove_and_restore_same_path(self):
        self.write({"main.agni": MAIN, "shapes/geometry.agni": MODULE, "shapes/geometry.cx": MODULE})
        self.check(4, dependencies=["shapes/geometry.agni"])
        (self.root / "shapes/geometry.agni").unlink()
        self.check(4, failure="E0110")
        self.write({"shapes/geometry.agni": MODULE})
        self.check(4, dependencies=["shapes/geometry.agni"])


class Editor(unittest.TestCase):
    def setUp(self):
        self.root = OUT / self._testMethodName
        self.root.mkdir()
        self.client = lsp.Client(self.root, tool=TOOL)
        self.addCleanup(self.client.close)
        self.trace = []
        self.addCleanup(save, self.root / "trace.json", self.trace)

    def tearDown(self):
        self.assertEqual(self.client.stop(), 0)
        stderr = (self.root / "server-stderr.txt").read_text(errors="replace")
        self.assertNotRegex(stderr, r"ERROR: AddressSanitizer|WARNING: ThreadSanitizer|runtime error:")

    def start(self, **kwargs):
        self.client.initialize(options={"agni": {"testing": True}}, **kwargs)

    def open(self, path, text):
        self.client.notify("textDocument/didOpen", {"textDocument": {
            "uri": lsp.uri(path), "languageId": "agni", "version": 1, "text": text}})

    def edit(self, path, version, text):
        self.client.notify("textDocument/didChange", {
            "textDocument": {"uri": lsp.uri(path), "version": version},
            "contentChanges": [{"text": text}]})

    def diagnostics(self, path, version, expected=None):
        event = self.client.diagnostics(path, version)
        self.trace.append(event)
        if expected:
            self.assertIn(expected, [d["code"] for d in lsp.errors(event)], event)
        else:
            self.assertEqual(event["diagnostics"], [], event)

    def test_watchers(self):
        self.start(extra={"capabilities": {"workspace": {
            "didChangeWatchedFiles": {"dynamicRegistration": True}}}})
        message = self.client.wait(lambda msg: msg.get("method") == "client/registerCapability")
        self.trace.append(message)
        self.client.send({"jsonrpc": "2.0", "id": message["id"], "result": None})
        registration, = message["params"]["registrations"]
        self.assertEqual(registration["method"], "workspace/didChangeWatchedFiles")
        self.assertEqual([w["globPattern"] for w in registration["registerOptions"]["watchers"]],
                         ["**/*.agni", "**/agni.toml", "**/agni.lock", "**/agni-lint.toml",
                          "**/agni-fmt.toml", "**/docs/manual/13-diagnostics.md"])

    def test_overlay_lookup(self):
        main = put(self.root / "main.agni", MAIN)
        nested = self.root / "shapes"
        nested.mkdir()
        self.start()
        # A client can send arbitrary open buffers. An old suffix cannot satisfy an import.
        self.open(nested / "geometry.cx", MODULE)
        self.open(main, MAIN)
        with self.subTest(source="legacy overlay only"):
            self.diagnostics(main, 1, "E0110")
        self.open(nested / "geometry.agni", MODULE)
        self.edit(main, 2, MAIN + "\n")
        self.diagnostics(main, 2)
        self.client.notify("textDocument/didClose", {"textDocument": {
            "uri": lsp.uri(nested / "geometry.agni")}})
        self.edit(main, 3, MAIN + "\n\n")
        self.diagnostics(main, 3, "E0110")

    def test_workspace_ignores_old_manifest_and_sources(self):
        put(self.root / "crux.toml", "[package\n")
        main = put(self.root / "main.agni", MAIN)
        put(self.root / "shapes/geometry.agni", MODULE)
        put(self.root / "retired.cx", "module retired;\npub fn old_only(): i32 { return 0; }\n")
        self.start(folders=[self.root])
        self.open(main, MAIN)
        with self.subTest(check="no project-context diagnostic"):
            self.diagnostics(main, 1)
        symbols = self.client.result("workspace/symbol", {"query": ""})
        self.trace.append(symbols)
        names = {item["name"] for item in symbols}
        self.assertIn("answer", names)
        self.assertNotIn("old_only", names)

    def test_canonical_manifest_still_detected(self):
        put(self.root / "agni.toml", "[package\n")
        main = put(self.root / "main.agni", "module main;\nfn main() {}\n")
        self.start()
        self.open(main, main.read_text(encoding="utf8"))
        event = self.client.diagnostics(main, 1)
        self.trace.append(event)
        self.assertIn("project-context", [d["code"] for d in event["diagnostics"]])

    def test_graph_cache_stamps(self):
        put(self.root / "agni.toml", MANIFEST)
        lib = put(self.root / "src/lib.agni", "module lib;\npub fn answer(): i32 { return 1; }\n")
        text = lib.read_text(encoding="utf8")
        self.start()
        self.open(lib, text)
        for version, change, count in (
                (1, None, 1), (2, "src/main.cx", 1), (3, "crux.lock", 1),
                (4, "crux.toml", 1), (5, "src/main.agni", 2)):
            if change:
                put(self.root / change, "module main;\nfn main() {}\n")
                self.edit(lib, version, text + "\n" * version)
            with self.subTest(change=change):
                self.diagnostics(lib, version)
                stats = self.client.result("agni/stats", {})
                self.trace.append(stats)
                self.assertEqual(stats["project_resolutions"], count)

    def test_watched_removal_ignores_legacy_sibling(self):
        main = put(self.root / "main.agni", MAIN)
        source = put(self.root / "shapes/geometry.agni", MODULE)
        put(self.root / "shapes/geometry.cx", MODULE)
        self.start()
        self.open(main, MAIN)
        self.diagnostics(main, 1)
        source.unlink()
        self.client.notify("workspace/didChangeWatchedFiles", {
            "changes": [{"uri": lsp.uri(source), "type": 3}]})
        self.diagnostics(main, 1, "E0110")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agni", type=Path)
    parser.add_argument("output", type=Path, nargs="?")
    parser.add_argument("--tests", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--layer", choices=("all", "compiler", "lsp"), default="all")
    args = parser.parse_args()
    TOOL = args.agni.resolve(strict=True)
    scratch = tempfile.TemporaryDirectory(prefix="agni-sources-") if not args.output else None
    OUT = args.output.resolve() if args.output else Path(scratch.name) / "results"
    if args.layer != "compiler":
        sys.path.insert(0, str(args.tests.resolve(strict=True)))
        import test_lsp as lsp
    OUT.mkdir(parents=True, exist_ok=False)
    suites = {"compiler": Resolution, "lsp": Editor}
    selected = suites.values() if args.layer == "all" else [suites[args.layer]]
    tests = unittest.TestSuite(unittest.defaultTestLoader.loadTestsFromTestCase(c) for c in selected)
    with (OUT / "tests.txt").open("w", encoding="utf8") as report:
        result = unittest.TextTestRunner(stream=report, verbosity=2).run(tests)
    summary = {"tool": str(TOOL), "sha256": sha256(TOOL.read_bytes()).hexdigest(),
               "suite": sha256(Path(__file__).read_bytes()).hexdigest(),
               "tests": result.testsRun, "layer": args.layer, "success": result.wasSuccessful(),
               "failures": [str(t) for t, _ in result.failures],
               "errors": [str(t) for t, _ in result.errors]}
    save(OUT / "result.json", summary)
    print(json.dumps(summary))
    sys.exit(0 if result.wasSuccessful() else 1)

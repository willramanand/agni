"""Editor manifests agree on the grammar name (R3b.7b).

Zed compiles the grammar named by an `[grammars.<name>]` table in editors/zed/extension.toml and
looks for the C symbol `tree_sitter_<name>`; each languages/*/config.toml picks its grammar by
that name, and `[language_servers.<name>]` serves the language listed there. A mismatch (02ce471:
`[grammars.agni]` vs grammar "crux") makes the dev-extension install fail at wasm link time, long
after any repository check. The grammar `rev` must also know every node the Zed queries use
(scripts/check_zed_grammar_pin.py). Pure stdlib + git, no npm or Zed needed.
Usage: test_editor_manifests.py [unittest args]"""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[1]
GRAMMAR = ROOT / "editors" / "tree-sitter-agni"
ZED = ROOT / "editors" / "zed"


def toml(path):
    with open(path, "rb") as file:
        return tomllib.load(file)


class EditorManifestTests(unittest.TestCase):
    def grammar_name(self):
        js = re.search(r"grammar\(\{\s*name:\s*'([^']+)'", (GRAMMAR / "grammar.js").read_text(encoding="utf-8"))
        self.assertIsNotNone(js, "grammar.js: no `name:` in grammar({...})")
        name = js.group(1)
        generated = json.loads((GRAMMAR / "src" / "grammar.json").read_text(encoding="utf-8"))
        self.assertEqual(generated["name"], name, "src/grammar.json is stale: regenerate the parser")
        cli = json.loads((GRAMMAR / "tree-sitter.json").read_text(encoding="utf-8"))
        self.assertEqual([g["name"] for g in cli["grammars"]], [name], "tree-sitter.json grammars")
        parser = (GRAMMAR / "src" / "parser.c").read_text(encoding="utf-8", errors="replace")
        self.assertRegex(parser, rf"\btree_sitter_{re.escape(name)}\s*\(", "parser.c export")
        return name

    def test_canonical_editor_names_and_files(self):
        self.assertEqual(self.grammar_name(), "agni")
        grammar = json.loads((GRAMMAR / "tree-sitter.json").read_text(encoding="utf-8"))["grammars"][0]
        self.assertEqual(grammar["scope"], "source.agni")
        self.assertEqual(grammar["file-types"], ["agni"])
        self.assertEqual(grammar["injection-regex"], "^agni$")
        self.assertEqual(toml(ZED / "extension.toml")["id"], "agni")
        config = toml(ZED / "languages" / "agni" / "config.toml")
        self.assertEqual(config["path_suffixes"], ["agni"])
        self.assertEqual(config["code_fence_block_name"], "agni")

        vscode = ROOT / "editors" / "vscode"
        package = json.loads((vscode / "package.json").read_text(encoding="utf-8"))
        self.assertEqual(package["publisher"] + "." + package["name"], "agni.agni")
        contributions = package["contributes"]
        language, = contributions["languages"]
        self.assertEqual(language["id"], "agni")
        self.assertEqual(language["extensions"], [".agni"])
        self.assertEqual(language["aliases"], ["Agni", "agni"])
        self.assertEqual(set(contributions["configurationDefaults"]), {"[agni]"})
        properties = contributions["configuration"]["properties"]
        self.assertEqual(properties["agni.server.path"]["default"], "agni")
        registration, = contributions["grammars"]
        self.assertEqual(registration["language"], language["id"])
        self.assertEqual(registration["scopeName"], grammar["scope"])
        textmate = json.loads((vscode / registration["path"]).read_text(encoding="utf-8"))
        self.assertEqual(textmate["scopeName"], grammar["scope"])
        self.assertEqual(textmate["fileTypes"], ["agni"])
        includes = (vscode / ".vscodeignore").read_text(encoding="utf-8").splitlines()
        self.assertIn("!" + registration["path"].removeprefix("./"), includes)

    def test_zed_pin_validator_rejects_unknown_tokens(self):
        # Query validation must still fail after the grammar directory move.
        script = ROOT / "scripts" / "check_zed_grammar_pin.py"
        with tempfile.TemporaryDirectory(prefix="zed-query-") as temp:
            bad = Path(temp) / "bad.scm"
            bad.write_text('"+%=" @operator\n"__missing_operator__" @operator\n', encoding="utf-8")
            result = subprocess.run([sys.executable, "-I", str(script), "--queries", str(bad)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr[-2000:])
            self.assertIn('unknown anonymous token `"__missing_operator__"`', result.stderr)
            self.assertNotIn('unknown anonymous token `"+%="`', result.stderr)

    def test_zed_extension_names_the_tree_sitter_grammar(self):
        name = self.grammar_name()
        extension = toml(ZED / "extension.toml")
        self.assertEqual(list(extension.get("grammars", {})), [name], "[grammars.<name>] in extension.toml")
        self.assertEqual(Path(extension["grammars"][name]["path"]).as_posix(), "editors/tree-sitter-agni")
        self.assertEqual(list(extension.get("language_servers", {})), [name],
                         "[language_servers.<name>] in extension.toml")

    def test_zed_languages_use_the_extension_grammar_and_server(self):
        name = self.grammar_name()
        extension = toml(ZED / "extension.toml")
        configs = sorted((ZED / "languages").glob("*/config.toml"))
        self.assertTrue(configs, "no editors/zed/languages/*/config.toml")
        served = {language for server in extension.get("language_servers", {}).values()
                  for language in server.get("languages", [])}
        for path in configs:
            with self.subTest(config=path.parent.name):
                config = toml(path)
                self.assertEqual(config.get("grammar"), name, "config.toml grammar")
                self.assertIn(config.get("grammar"), extension.get("grammars", {}))
                self.assertIn(config.get("name"), served, "no language server lists this language")

    def test_zed_grammar_pin_covers_the_zed_queries(self):
        # Zed loads the queries from the tree but the grammar at extension.toml `rev`; a query
        # node the pin lacks (beca845 vs `+%=`) makes Zed drop the language.
        script = ROOT / "scripts" / "check_zed_grammar_pin.py"
        result = subprocess.run([sys.executable, "-I", str(script)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])

    def test_zed_grammar_pin_check_rejects_a_stale_rev(self):
        # beca845 predates the canonical grammar directory and cannot supply its parser.
        script = ROOT / "scripts" / "check_zed_grammar_pin.py"
        result = subprocess.run([sys.executable, "-I", str(script), "--rev", "beca84512c021978a1687bc3f2ea248df553b612"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr[-2000:])
        self.assertIn('has no editors/tree-sitter-agni/src/node-types.json', result.stderr)

    def test_zed_grammar_pin_check_in_a_copy_without_git(self):
        # The WSL gate mirror has no .git (G4 failed 0053f62e): wsl_mirror.py --git-dir names the
        # repository in .crux-git-dir. Without it the check fails loudly; with it a stale rev is still red.
        git_dir = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--path-format=absolute", "--git-dir"],
                                 capture_output=True, text=True)
        if git_dir.returncode != 0:  # this tree is itself the mirror: use its marker
            git_dir_text = (ROOT / ".crux-git-dir").read_text(encoding="utf-8").strip()
        else:
            git_dir_text = git_dir.stdout.strip()
        with tempfile.TemporaryDirectory(prefix="zed-pin-") as temp:
            copy = Path(temp)
            shutil.copytree(ZED, copy / "editors" / "zed")
            (copy / "editors" / "tree-sitter-agni" / "src").mkdir(parents=True)
            shutil.copy(GRAMMAR / "src" / "node-types.json", copy / "editors" / "tree-sitter-agni" / "src")
            (copy / "scripts").mkdir()
            script = copy / "scripts" / "check_zed_grammar_pin.py"
            shutil.copy(ROOT / "scripts" / "check_zed_grammar_pin.py", script)

            def run(*extra):
                return subprocess.run([sys.executable, "-I", str(script), *extra], capture_output=True, text=True)

            result = run()
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn(".crux-git-dir", result.stderr)
            (copy / ".crux-git-dir").write_text(git_dir_text + "\n", encoding="utf-8")
            result = run()
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])
            result = run("--rev", "beca84512c021978a1687bc3f2ea248df553b612")
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr[-2000:])
            self.assertIn('has no editors/tree-sitter-agni/src/node-types.json', result.stderr)

    def test_zed_runnables_tag_has_tasks(self):
        # D265: runnables.scm tags `fn main` as agni-main; tasks.json must offer run + test for it.
        agni = ZED / "languages" / "agni"
        query = (agni / "runnables.scm").read_text(encoding="utf-8")
        self.assertIn("(#set! tag agni-main)", query)
        tasks = json.loads((agni / "tasks.json").read_text(encoding="utf-8"))
        tagged = {tuple(task["args"]) for task in tasks if "agni-main" in task.get("tags", [])}
        self.assertEqual(tagged, {("run",), ("test",)})
        self.assertIn("@agni_test_name", query)
        self.assertIn("(#set! tag agni-test)", query)
        named = [task["args"] for task in tasks if "agni-test" in task.get("tags", [])]
        self.assertEqual(named, [["test", "$ZED_CUSTOM_agni_test_name"]])
        for task in tasks:
            self.assertEqual(task["command"], "agni")

    def test_vscode_run_lens_targets(self):
        # D265: the code lens target finder (editors/vscode/src/runnables.ts) under plain node.
        node = shutil.which("node")
        if not node:
            self.skipTest("node not on PATH")
        version = subprocess.run([node, "--version"], capture_output=True, text=True).stdout.strip()
        if tuple(int(p) for p in version.lstrip("v").split(".")[:2]) < (23, 6):
            self.skipTest(f"node {version} cannot strip TypeScript types")
        vscode = ROOT / "editors" / "vscode"
        result = subprocess.run([node, "--no-warnings", "test/check-runnables.mjs"], cwd=vscode,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])


if __name__ == "__main__":
    unittest.main(verbosity=2)

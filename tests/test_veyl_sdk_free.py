"""Project and editor behavior with no Veyl SDK, including deliberate opt-in."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

AGNI = Path(sys.argv.pop(1)).resolve()
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_lsp as rpc  # noqa: E402

PACKAGE = '[package]\nname = "hello"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
UI = '\n[veyl]\nproject = "ui/veyl.json"\nmodule = "ui"\n'
MAIN = "module main;\nfn answer(): i32 { return 42; }\nfn main(): i32 { return answer(); }\n"


class SdkFree(unittest.TestCase):
    def setUp(self):
        project = tempfile.TemporaryDirectory(prefix="agni without sdk ")
        self.addCleanup(project.cleanup)
        self.root = Path(project.name)
        self.cache = self.root / ".agni/veyl"
        self.env = dict(AGNI_VEYL_SDK=str(self.root / "absent SDK"), AGNI_DAEMON="off", AGNI_STD_CACHE="off",
                        AGNI_JOBS="1", AGNI_BUILD_JOBS="1", AGNI_FRONTEND_THREADS="1")
        self.write("agni.toml", PACKAGE)
        self.write("src/main.agni", MAIN)
        self.write("ui/veyl.json", '{"uiVersion":2,"components":[]}')

    def write(self, name, value):
        file = self.root / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(value, encoding="utf-8")

    def invoke(self, *args, error=None):
        proc = subprocess.run([AGNI, *args, "--offline"], env={**os.environ, **self.env}, cwd=self.root,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
        self.assertEqual(proc.returncode == 0, error is None, proc.stdout)
        if error:
            self.assertIn(error, proc.stdout)
        self.assertFalse(self.cache.exists())
        return proc.stdout

    def test_ordinary_project_and_warm_build(self):
        self.invoke("check")
        for _ in range(2):
            self.invoke("build")
            binary = self.root / ".agni/build/dev" / ("hello.exe" if os.name == "nt" else "hello")
            self.assertEqual(subprocess.run([binary], cwd=self.root, timeout=15).returncode, 42)

    def test_explicit_opt_in(self):
        self.write("agni.toml", PACKAGE + UI)
        for command in ("check", "build"):
            text = self.invoke(command, error="AGNI_VEYL_SDK")
            self.assertIn("PKG0002", text)

    def test_manifest_validation_precedes_sdk_lookup(self):
        for section, expected in (
                ('\n[veyl]\nproject = "missing.json"\n', "[veyl].project"),
                (UI + 'exec = "ignored"\n', "[veyl] accepts"),
                (UI + 'assets = "other"\n', "[veyl].assets"),
                (UI + 'models = "missing.toml"\n', "[veyl].models"),
                (UI.replace('module = "ui"', 'module = "veyl_types"'), "[veyl].module"),
                ('\n[veyl_extension]\nname = "other"\n', "unsupported manifest section")):
            with self.subTest(section=section):
                self.write("agni.toml", PACKAGE + section)
                self.assertNotIn("AGNI_VEYL_SDK", self.invoke("check", error=expected))

    def test_dependency_cannot_trigger_sdk(self):
        self.write("agni.toml", PACKAGE + '\n[dependencies]\nwidget = { path = "widget" }\n')
        self.write("widget/agni.toml", PACKAGE.replace("hello", "widget").replace("main.agni", "lib.agni") + UI)
        self.write("widget/src/lib.agni", "module lib;\npub fn answer(): i32 { return 42; }\n")
        self.assertNotIn("AGNI_VEYL_SDK", self.invoke("check", error="[veyl] is a root project build input"))

    def test_workspace_inputs_follow_the_entry_on_fresh_and_locked_resolves(self):
        self.write("agni.toml", PACKAGE + UI + '\n[workspace]\nmembers = ["member"]\n')
        self.write("member/agni.toml", PACKAGE.replace("hello", "member"))
        self.write("member/src/main.agni", MAIN)
        member = self.root / "member/agni.toml"
        self.invoke("fetch", "--manifest-path", member)
        lock = self.root / "agni.lock"
        pinned = lock.read_bytes()
        self.invoke("check", "--locked", "--manifest-path", member)
        self.invoke("check", "--locked", error="AGNI_VEYL_SDK")
        self.assertEqual(lock.read_bytes(), pinned)
        self.assertFalse((member.parent / ".agni/veyl").exists())

    def test_editor_queries_do_not_require_generation(self):
        for manifest in (PACKAGE, PACKAGE + UI):
            with self.subTest(manifest=manifest):
                self.write("agni.toml", manifest)
                client = rpc.Client(self.root, self.env, tool=AGNI)
                try:
                    client.initialize(folders=[self.root])
                    source = self.root / "src/main.agni"
                    client.open(source, MAIN)
                    self.assertFalse(rpc.errors(client.diagnostics(source)))
                    args = dict(textDocument={"uri": rpc.uri(source)},
                                position=rpc.position(MAIN, MAIN.rindex("answer") + 1, False))

                    def query(method, **extra):
                        return client.result("textDocument/" + method, {**args, **extra})

                    self.assertEqual(query("definition")["range"]["start"]["line"], 1)
                    self.assertIn("answer", query("hover")["contents"]["value"])
                    self.assertEqual(query("prepareRename")["placeholder"], "answer")
                    self.assertEqual(len(query("references", context={"includeDeclaration": True})), 2)
                    edits = query("rename", newName="sum")["documentChanges"]
                    self.assertEqual(sum(len(change["edits"]) for change in edits), 2)
                    self.assertFalse(self.cache.exists())
                finally:
                    client.stop()


if __name__ == "__main__":
    unittest.main()

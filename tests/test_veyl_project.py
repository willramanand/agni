"""Run with an installed Veyl SDK. Each test starts with a source-only Agni project."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

AGNI = Path(sys.argv.pop(1)).resolve()
SDK = os.environ.get("AGNI_VEYL_SDK")
EXE = ".exe" if os.name == "nt" else ""
RUNTIME = "veyl.dll" if os.name == "nt" else "libveyl.so"
MANIFEST = """[package]
name = "hello"
version = "0.1.0"
entry = "src/main.agni"

[veyl]
project = "ui/veyl.json"
module = "ui"
"""
SETTINGS = """@ui 2
@component sample.Settings
@import "./Types.uix" as types
@prop tabs: list<types.Tab>
@state selected: i64 = 0
@event navigated(id: i64, label: string)
<column>
    @foreach (tab in tabs; key = tab.id) {
        <button on:click={selected = tab.id; emit navigated(tab.id, tab.label)}>{tab.label}</button>
    }
    <text>{selected}</text>
</column>
"""
TYPES = """@ui 2
@module sample.types
@record Tab { id: i64; label: string }
"""
CLIENT = """module main;
import ui::{App, Settings, VeylError, load};
import std::io;

fn launch() fails VeylError {
    let app = try App.open_beside_exe();
    let window = try app.window_create(null);
    let bundle = try load(&app);
    let settings = try Settings.mount_from(&window, &bundle);
    try settings.set_selected(701);
    assert(try settings.get_selected() == 701);
    discard io::println("Settings ready");
    return ok();
}

fn main(): i32 {
    match launch() {
        ok() => { return 0; },
        err(_) => { return 1; },
    }
}
"""
MODELS = """module app::types;
import std::string::String;

pub enum UserRole: i32 impl Copy {
    viewer = 0,
    editor = 1,
    administrator = 2,
}

pub struct User {
    pub id: i64;
    pub name: String;
    pub email: String?;
    pub role: UserRole;
    private_note: String;
    pub(pkg) local_note: String;
}

pub fn user(email: String?): User {
    return User {
        id: 8, name: String.from("Rae"), email: move email, role: .editor,
        private_note: String.new(), local_note: String.new()
    };
}
"""
SELECT = """source = "src/app/types.agni"
module = "app.types"
generated = "ui"
enums = ["app::types::UserRole"]

[records]
"app::types::User" = ["id", "name", "email", "role"]
"""
PROFILE = """@component app.Profile
@import app::types::{User, UserRole}
@prop user: User
@state role: UserRole = UserRole.viewer
<text>{user.name}</text>
"""
NATIVE = """module main;
import ui::{App, Profile, Profile_Props, VeylError, load};
import app::types::{user, UserRole};
import std::io;

fn launch() fails VeylError {
    let app = try App.open_beside_exe();
    let window = try app.window_create(null);
    let bundle = try load(&app);
    let props = Profile_Props { user: user(null) };
    let profile = try Profile.mount_with(&window, &bundle, &props);
    let (data, _) = try profile.get_user(0);
    assert(data.id == 8 && data.email == null);
    let role = UserRole.editor;
    try profile.set_role(&role);
    assert(try profile.get_role() == UserRole.editor);
    discard io::println("Profile ready");
    return ok();
}

fn main(): i32 {
    match launch() {
        ok() => { return 0; },
        err(_) => { return 1; },
    }
}
"""

class VeylProject(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="agni ui ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cache = self.root / ".agni/veyl/dev"
        self.write("agni.toml", MANIFEST)
        self.write("src/main.agni", CLIENT)
        self.write("ui/veyl.json", '{"uiVersion":2,"components":["Types.uix","Settings.uix"]}')
        self.write("ui/Types.uix", TYPES)
        self.write("ui/Settings.uix", SETTINGS)

    def write(self, name, content):
        path = self.root / name
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text(content, encoding="utf8")

    def agni(self, *args, fail=None, sdk=SDK):
        env = dict(os.environ, AGNI_VEYL_SDK=str(sdk), AGNI_DAEMON="off",
                   AGNI_JOBS="1", AGNI_BUILD_JOBS="1", AGNI_FRONTEND_THREADS="1")
        proc = subprocess.run([AGNI, *args, "--offline"], cwd=self.root, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if fail:
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn(fail, proc.stdout)
        else:
            self.assertEqual(proc.returncode, 0, proc.stdout)
        return proc.stdout

    def current(self):
        return json.loads((self.cache / "current.json").read_text())

    def test_deploy_preflight_and_switch(self):
        app = self.root / ".agni/build/dev" / ("hello" + EXE)
        sidecar = Path(str(app) + ".uib")
        dist = self.root / "copied"
        copied = dist / app.name
        bundle = dist / sidecar.name
        args = ("build", "-j", "1", "--copy-to", str(dist), "--json")
        # A late conflict in the copy directory must not install even the local runtime.
        self.write(bundle, "mine")
        self.agni(*args, fail="PKG0003")
        self.assertEqual(bundle.read_bytes(), b"mine")
        for path in (app, sidecar, app.with_name(RUNTIME), copied, dist / RUNTIME):
            self.assertFalse(path.exists(), path)
        bundle.unlink()
        result = json.loads(self.agni(*args))
        self.assertTrue({copied, bundle, dist / RUNTIME}.issubset(
            map(Path, result["copied_artifacts"])))
        self.assertEqual(sidecar.read_bytes(), bundle.read_bytes())
        # Test a real change to both binary and assets, not just an unchanged no-op.
        self.write("src/main.agni", CLIENT.replace("Settings ready", "Updated settings"))
        self.write("ui/Settings.uix", SETTINGS + "<style>\ncolumn { background-color: #3366ffff; }\n</style>\n")
        self.write(bundle, "mine")
        before = {p: p.read_bytes() for p in (app, copied, sidecar, bundle)}
        self.agni(*args, fail="PKG0003")
        for path, data in before.items():
            self.assertEqual(path.read_bytes(), data, path)
        self.write("agni.toml", MANIFEST + 'assets = "embed"\n')
        result = json.loads(self.agni(*args))
        self.assertFalse(sidecar.exists())
        self.assertEqual(bundle.read_bytes(), b"mine")
        self.assertNotIn(bundle, list(map(Path, result["copied_artifacts"])))
        self.assertNotEqual(app.read_bytes(), before[app])

    def test_deploy_interrupted_stamp(self):
        args = ("build", "-j", "1")
        self.agni(*args)
        stamps = {path: path.read_bytes() for path in self.cache.parent.glob("deploy-*")}
        self.assertEqual(len(stamps), 2)
        # Interrupted immediately before or after replacing the output. The next
        # no-op must recover the committed digest from the actual bytes in either case.
        other = b"0" * 64
        for i, (path, digest) in enumerate(stamps.items()):
            path.write_bytes(other + b"\n" + digest if i else digest + b"\n" + other)
        self.agni(*args)
        for path, digest in stamps.items():
            self.assertEqual(path.read_bytes(), digest)
        self.write("ui/Settings.uix", SETTINGS + "<style>\ncolumn { background-color: #3366ffff; }\n</style>\n")
        self.agni(*args)
        self.assertEqual(sum(path.read_bytes() != d for path, d in stamps.items()), 1)

    def test_cached_profiles_and_consumer_invalidation(self):
        self.agni("fetch")
        self.agni("check", "--locked")
        first = self.current()
        symbols = self.cache / str(first["revision"]) / "symbols.json"
        before = symbols.read_bytes()
        self.write("src/main.agni", "// moved consumer sites\n" + CLIENT)
        self.agni("check", "--locked")
        self.assertEqual(first, self.current())
        self.assertNotEqual(before, symbols.read_bytes())
        consumer = self.root / "src/main.agni"
        hashes = json.loads(symbols.read_bytes())["sha256"]
        self.assertEqual(hashes[str(consumer.resolve())], hashlib.sha256(consumer.read_bytes()).hexdigest())
        self.agni("check", "--release", "--locked")
        release = self.cache.parent / "release/current.json"
        published = release.read_bytes()
        self.assertEqual(first, self.current())
        self.agni("check", "--locked")
        self.assertEqual(release.read_bytes(), published)
        self.assertEqual(first, self.current())

    def test_external_and_incremental(self):
        self.agni("fetch")
        self.agni("check", "--locked")
        first = self.current()
        generated = self.cache / str(first["sources"]) / "src/sample_settings.agni"
        original = generated.read_bytes()
        mtime = generated.stat().st_mtime_ns
        self.agni("build", "--locked", "-j", "1")
        self.assertIn("Settings ready", self.agni("run", "--locked", "-j", "1"))
        self.assertEqual(first, self.current())
        app = self.root / ".agni/build/dev" / ("hello" + EXE)
        sidecar = Path(str(app) + ".uib")
        self.assertTrue(app.with_name(RUNTIME).is_file())
        before = sidecar.read_bytes()
        self.write("ui/Settings.uix", SETTINGS + "<style>\ncolumn { background-color: #3366ffff; }\n</style>\n")
        self.agni("build", "--locked", "-j", "1")
        styled = self.current()
        self.assertNotEqual(styled["revision"], first["revision"])
        self.assertEqual(styled["sources"], first["sources"])
        symbols = self.cache / str(styled["revision"]) / "symbols.json"
        view = self.root / "ui/Settings.uix"
        hashes = json.loads(symbols.read_bytes())["sha256"]
        self.assertEqual(hashes[str(view.resolve())], hashlib.sha256(view.read_bytes()).hexdigest())
        self.assertFalse((self.cache / str(styled["revision"]) / "src").exists(),
                         "a CSS edit must skip wrapper emission, including transient copies")
        self.assertEqual(mtime, generated.stat().st_mtime_ns)
        self.assertNotEqual(before, sidecar.read_bytes())
        sidecar.unlink()
        self.agni("build", "--locked", "-j", "1")
        self.assertTrue(sidecar.is_file())
        self.assertEqual(self.current(), styled)
        self.write("ui/Types.uix", TYPES.replace("label: string", "label: Missing"))
        published = {p for p in self.cache.iterdir() if p.is_dir()}
        self.agni("check", fail="Types.uix:3:")
        self.assertEqual(published, {p for p in self.cache.iterdir() if p.is_dir()})
        self.assertEqual(styled, self.current())
        self.write("ui/Types.uix", TYPES)
        generated.write_bytes(b"broken wrapper")
        self.agni("check")
        repaired = self.current()
        self.assertEqual((self.cache / str(repaired["sources"]) / "src/sample_settings.agni").read_bytes(), original)
        self.write("ui/Settings.uix", SETTINGS.replace("navigated(", "changed("))
        self.agni("check")
        self.assertNotEqual(repaired["bindings"], self.current()["bindings"])

    def test_embedded_models(self):
        self.write("agni.toml", MANIFEST + 'assets = "embed"\nmodels = "models.toml"\n')
        self.write("ui/veyl.json", '{"uiVersion":2,"namespace":"app","sourceRoot":"src","components":["src/**/*.uix"]}')
        self.write("ui/src/Profile.uix", PROFILE)
        self.write("models.toml", SELECT)
        self.write("src/app/types.agni", MODELS)
        self.write("src/main.agni", NATIVE)
        self.assertIn("Profile ready", self.agni("run", "-j", "1"))
        first = self.current()
        self.assertFalse(list((self.root / ".agni/build/dev").glob("*.uib")))
        rev = self.cache / str(first["revision"])
        self.write("src/.agni/obsolete.agni", "unrelated cached output")
        self.write("src/.git/example.agni", "unrelated metadata")
        self.agni("check")
        self.assertEqual(first, self.current())
        self.assertNotIn("private_note", (rev / "models/types.uix").read_text())
        self.assertNotIn("pub struct User {", (rev / "src/veyl_types/app/types/user.agni").read_text())
        self.write("src/app/types.agni", MODELS.replace("administrator = 2", "administrator = 42"))
        self.agni("check")
        second = self.current()
        self.assertNotEqual(first["bindings"], second["bindings"])
        self.write("models.toml", SELECT.replace('"email"', '"private_note"'))
        self.agni("check", fail="private_note")
        self.assertEqual(second, self.current())

    def test_editor(self):
        # Use the existing stdio client including negotiated UTF-16 positions.
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import test_lsp as rpc

        self.agni("check")
        path = self.root / "src/main.agni"
        view = self.root / "ui/Settings.uix"
        # Only the preparation step has access to the SDK. A query can read the
        # published index, even when generation is no longer available.
        environment = {"AGNI_VEYL_SDK": str(self.root / "missing SDK"), "AGNI_DAEMON": "off"}
        client = rpc.Client(self.root, environment, tool=AGNI)
        self.addCleanup(client.stop)
        client.initialize(folders=[self.root])
        text = CLIENT  # Editors may present Windows files with LF only.
        client.open(path, text)
        self.assertFalse(rpc.errors(client.diagnostics(path)))
        args = dict(textDocument={"uri": rpc.uri(path)},
                    position=rpc.position(text, text.index("set_selected") + 6, False))

        def query(method, **extra):
            return client.result("textDocument/" + method, {**args, **extra})

        definition = query("definition")
        self.assertEqual(rpc.uri_key(definition["uri"]), rpc.uri_key(rpc.uri(view)))
        self.assertEqual(definition["range"]["start"]["line"], 4)
        self.assertIn("selected: i64", query("hover")["contents"]["value"])
        self.assertEqual(query("prepareRename")["placeholder"], "selected")
        refs = query("references", context={"includeDeclaration": True})
        self.assertEqual(len(refs), 5, refs)
        edits = query("rename", newName="active")["documentChanges"]
        self.assertEqual(len(edits), 2)
        self.assertEqual(sum(len(f["edits"]) for f in edits), 5)
        for change in edits:
            self.assertNotIn(".agni/veyl/", change["textDocument"]["uri"])
            for edit in change["edits"]:
                self.assertEqual(edit["newText"], "active")
                self.assertEqual(edit["range"]["end"]["character"] -
                                 edit["range"]["start"]["character"], len("selected"))
        rejected = client.request("textDocument/rename", {**args, "newName": "tabs"})
        self.assertIn("sibling", rejected["error"]["message"])
        self.write("ui/Settings.uix", "// changed\n" + SETTINGS)
        result = client.request("textDocument/rename", {**args, "newName": "chosen"})
        self.assertIn("error", result, result)

    def test_cached_editor_utf8_without_versioned_edits(self):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import test_lsp as rpc

        text = CLIENT.replace("try settings.set_selected", 'discard io::println("é"); try settings.set_selected')
        self.write("src/main.agni", text)
        self.agni("check")
        index = self.cache / str(self.current()["revision"]) / "symbols.json"
        before = {f: (f.read_bytes(), f.stat().st_mtime_ns) for f in (self.cache / "current.json", index)}
        environment = {"AGNI_VEYL_SDK": str(self.root / "missing SDK"), "AGNI_DAEMON": "off"}
        client = rpc.Client(self.root, environment, tool=AGNI)
        self.addCleanup(client.stop)
        client.initialize(encodings=["utf-8"], folders=[self.root], document_changes=False)
        path = self.root / "src/main.agni"
        client.open(path, text)
        self.assertFalse(rpc.errors(client.diagnostics(path)))
        cursor = rpc.position(text, text.index("set_selected") + 6, True)
        args = dict(textDocument={"uri": rpc.uri(path)}, position=cursor)
        rename = client.result("textDocument/rename", {**args, "newName": "active"})
        self.assertEqual(len(rename["changes"]), 2)
        self.assertEqual(sum(len(edits) for edits in rename["changes"].values()), 5)
        self.assertEqual(before, {f: (f.read_bytes(), f.stat().st_mtime_ns) for f in before})
        index.unlink()
        rejected = client.request("textDocument/rename", {**args, "newName": "other"})
        self.assertIn("index unavailable", rejected["error"]["message"])
        self.assertFalse(index.exists())

    def test_editor_refreshes_the_published_revision_and_respects_unsaved_files(self):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import test_lsp as rpc

        path = self.root / "src/main.agni"
        other = self.root / "src/another.agni"
        consumer = CLIENT.replace("module main;", "module another;")
        self.write(other, consumer)
        self.agni("check")
        first = self.current()
        environment = {"AGNI_VEYL_SDK": str(self.root / "missing SDK"), "AGNI_DAEMON": "off"}
        client = rpc.Client(self.root, environment, tool=AGNI)
        self.addCleanup(client.stop)
        client.initialize(folders=[self.root])
        client.open(path, CLIENT)
        self.assertFalse(rpc.errors(client.diagnostics(path)))
        args = dict(textDocument={"uri": rpc.uri(path)},
                    position=rpc.position(CLIENT, CLIENT.index("set_selected") + 6, False))

        def declaration_line():
            return client.result("textDocument/definition", args)["range"]["start"]["line"]

        self.assertEqual(declaration_line(), 4)
        self.write("ui/Settings.uix", SETTINGS.replace("@component", "// shifted\n@component"))
        self.agni("check")
        self.assertNotEqual(first["revision"], self.current()["revision"])
        client.notify("textDocument/didSave", {"textDocument": args["textDocument"]})
        self.assertEqual(declaration_line(), 5)
        client.open(other, "// unsaved changes\n" + consumer)
        rejected = client.request("textDocument/rename", {**args, "newName": "chosen"})
        self.assertIn("reference changed", rejected["error"]["message"])

    def test_typed_views(self):
        self.write("src/main.agni", CLIENT.replace(
            "import std::io;", "import std::io;\nimport ui::views::{Query, Order, MAX_PAGE_ROWS};"
        ).replace("try settings.set_selected(701);",
                  "assert(MAX_PAGE_ROWS > 0);\n    try settings.set_selected(701);"))
        self.agni("check")
        signature = self.current()["bindings"]
        self.agni("check")
        self.assertEqual(signature, self.current()["bindings"])

    def test_sdk_contract(self):
        import shutil
        sdk = self.root / "private SDK"
        shutil.copytree(SDK, sdk)
        marker = sdk / "VERSION"
        version, protocol, platform, compiler = marker.read_text().splitlines()
        self.assertEqual(protocol, "UIX SDK 2")
        for invalid in ["Veyl 0.2.0", "Veyl v0.3.1", "Veyl 0.3.0-rc.1", "Veyl junk"]:
            marker.write_text(f"{invalid}\n{protocol}\n{platform}\n{compiler}\n")
            self.agni("check", sdk=sdk, fail="incompatible Veyl SDK")
        for invalid in [f"{version}\nUIX SDK 3\n{platform}\n{compiler}\n",
                        f"{version}\n{protocol}\nOther\n{compiler}\n",
                        f"{version}\n{protocol}\n{platform}\nagni 0.1.0\n"]:
            marker.write_text(invalid)
            self.agni("check", sdk=sdk, fail="incompatible Veyl SDK")
        self.assertFalse(self.cache.exists())
        marker.write_text(f"Veyl 0.3.42\n{protocol}\n{platform}\n{compiler}\n")
        self.agni("check", sdk=sdk)
        self.assertEqual(self.current()["sdk_version"], "0.3.42")

    def test_opt_in_only(self):
        self.agni("check", sdk="missing", fail="AGNI_VEYL_SDK")
        self.write("agni.toml", MANIFEST + 'exec = "ignored"\n')
        self.agni("check", fail="[veyl] accepts")
        self.write("agni.toml", MANIFEST.split("[veyl]")[0])
        self.write("src/main.agni", "module main;\nfn main(): i32 { return 0; }\n")
        self.agni("check", sdk="missing")
        self.assertFalse(self.cache.exists())


if __name__ == "__main__":
    if not SDK:
        print("AGNI_VEYL_SDK is required for SDK integration tests")
        sys.exit(77)
    unittest.main()

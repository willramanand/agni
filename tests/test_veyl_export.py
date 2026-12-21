"""Run with Python -I test_veyl_export.py <agni>. Uses only temporary projects."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


AGNI = Path(sys.argv.pop(1)).resolve()
MODEL = """module app::types;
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
        id: 8, name: String::from("Rae"), email: move email, role: .editor,
        private_note: String::new(), local_note: String::new()
    };
}
"""
SELECTOR = '''source = "src/app/types.agni"
module = "app.types"
generated = "ui"
enums = ["app::types::UserRole"]

[records]
"app::types::User" = ["id", "name", "email", "role"]
'''
CONSUMER = """module main;
import app::types;
import veyl_models as project;
import std::string::String;

fn main(): i32 {
    let empty = types::user(null);
    assert(project::User_id(&empty) == 8);
    assert(project::User_name(&empty) == "Rae");
    assert(project::User_role(&empty) == 1);
    if let unwanted = project::User_email(&empty) { return 10; }
    let full = types::user(String::from("rae@example.test"));
    if let email = project::User_email(&full) {
        assert(email == "rae@example.test");
    } else { return 11; }
    if let unknown = project::UserRole_from_tag(3) { return 12; }
    if let role = project::UserRole_from_tag(2) {
        assert(project::UserRole_tag(&role) == 2);
        assert(role == types::UserRole::administrator);
    } else { return 13; }
    return 0;
}
"""


class Export(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.src = self.root / "src"
        self.model = self.src / "app" / "types.agni"
        self.model.parent.mkdir(parents=True)
        self.selector = self.root / "models.toml"
        self.out = self.root / "projection"
        self.model.write_text(MODEL, encoding="utf-8")
        self.selector.write_text(SELECTOR, encoding="utf-8")

    def invoke(self, *args, succeeds=True):
        result = subprocess.run([AGNI, *args, "--no-daemon", "--format", "json"],
                                cwd=self.root, capture_output=True, text=True, timeout=90)
        self.assertEqual(result.returncode == 0, succeeds, (args, result.stdout, result.stderr))
        report = json.loads(result.stdout)
        self.assertEqual(report["status"], "success" if succeeds else "error")
        return report["diagnostics"]

    def export(self, succeeds=True):
        return self.invoke("check", self.model, "--module-root", "src", "--veyl-export",
                           "models.toml", "--veyl-out", self.out, succeeds=succeeds)

    def reject(self, needle, token, path=None):
        diagnostics = self.export(False)
        d = next((d for d in diagnostics if needle in d["message"]), None)
        self.assertIsNotNone(d, diagnostics)
        span = d["primary_span"]
        path = path or self.model
        self.assertTrue(Path(span["file"]).samefile(path))
        self.assertIn(token.encode(), path.read_bytes()[span["start_byte"]:span["end_byte"]])
        self.assertFalse(self.out.exists())

    def test_export_provenance_and_runtime_adapter(self):
        self.export()
        generated = (self.out / "types.uix").read_bytes()
        self.assertIn(b"@ui 2\n@module app.types", generated)
        self.assertIn(b"email: string?", generated)
        self.assertIn(b"role: UserRole", generated)
        self.assertIn(b"administrator = 2", generated)
        for artifact in self.out.iterdir():
            self.assertNotIn(b"private_note", artifact.read_bytes())
            self.assertNotIn(b"local_note", artifact.read_bytes())
            self.assertNotIn(str(self.root).encode(), artifact.read_bytes())
        origins = json.loads((self.out / "types.origin.json").read_bytes())
        declarations = origins["declarations"]
        entries = {item["id"]: item for item in declarations}
        self.assertTrue(entries["app.types.User"]["partial"])
        self.assertTrue(entries["app.types.User.email"]["optional"])
        self.assertEqual(entries["app.types.User.role"]["type"], "app.types.UserRole")
        self.assertEqual(entries["app.types.UserRole.editor"]["tag"], 1)
        self.assertEqual(len(declarations), 9)
        self.assertEqual(len({item["id"] for item in declarations}), 9)
        for item in declarations:
            self.assertEqual(item["file"], "app/types.agni")
            self.assertTrue(item["id"].startswith("app.types."))
            name = item["id"].split(".")[-1].encode()
            self.assertEqual(name, generated[item["generatedStart"]:item["generatedEnd"]])
            self.assertIn(name, self.model.read_bytes()[item["start"]:item["end"]])
        (self.src / "veyl_models.agni").write_bytes((self.out / "veyl_models.agni").read_bytes())
        (self.src / "main.agni").write_text(CONSUMER, encoding="utf-8")
        binary = self.root / ("consumer.exe" if os.name == "nt" else "consumer")
        self.invoke("build", "src/main.agni", "--module-root", "src", "-o", binary)
        subprocess.run([binary], cwd=self.root, check=True, timeout=20)

    def test_cache_and_checked_tags(self):
        self.model.write_text("""module app::types;
pub enum UserRole: i32 { later = 4 + 3, earlier = -2, }
pub struct User { pub role: UserRole; pub id: i64; }
""", encoding="utf-8")
        select = SELECTOR.replace('"name", "email", ', '')
        self.selector.write_text(select, encoding="utf-8")
        self.export()
        files = list(self.out.iterdir())
        self.assertEqual(len(files), 3)
        snapshot = {p: (p.read_bytes(), p.stat().st_mtime_ns) for p in files}
        self.export()
        self.assertEqual(snapshot, {p: (p.read_bytes(), p.stat().st_mtime_ns) for p in files})
        schema = self.out / "types.uix"
        data = schema.read_bytes()
        self.assertLess(data.index(b"earlier = -2"), data.index(b"later = 7"))
        schema.unlink()
        self.export()
        self.assertEqual(schema.read_bytes(), data)
        self.selector.write_text(select.replace('"id", ', ''), encoding="utf-8")
        self.export()
        self.assertNotIn(b"id: i64", schema.read_bytes())
        self.model.write_text(self.model.read_text().replace("4 + 3", "4 + 4"), encoding="utf-8")
        self.export()
        self.assertIn(b"later = 8", schema.read_bytes())

    def test_unsafe_and_private_fields(self):
        self.selector.write_text(SELECTOR.replace('enums = ["app::types::UserRole"]', '')
                                 .replace('["id", "name", "email", "role"]', '["data"]'),
                                 encoding="utf-8")
        for field in ["pub data: i64*;", "pub data: fn(i64): bool;", "pub data: Child;",
                      "pub data: String;",
                      "pub data: u64;", "pub data: usize;", "pub data: i64??;",
                      "data: i64;", "pub(pkg) data: i64;"]:
            with self.subTest(field=field):
                self.model.write_text("module app::types; pub struct Child { pub x: i64; }\n"
                                      "pub struct String { pub value: i64; }\n"
                                      "pub struct User { " + field + " }\n", encoding="utf-8")
                if "??" in field:
                    self.reject("repeated optional suffixes", "??")
                else:
                    self.reject("User.data", "data")
        for visibility in ("", "pub(pkg) "):
            self.model.write_text("module app::types; " + visibility +
                                  "struct User { pub data: i64; }", encoding="utf-8")
            self.reject("public outside its package", "User")

    def test_closed_enum_requires_explicit_stable_tags(self):
        self.selector.write_text(SELECTOR.split("[records]")[0], encoding="utf-8")
        self.model.write_text("module app::types; pub enum UserRole: i32 { guest, owner = 20 }")
        self.reject("explicit", "guest")
        self.model.write_text("module app::types; pub enum UserRole: u64 { bad = 4294967296 }")
        self.reject("i32 backing", "UserRole")

    def test_transitive_generated_cycle_with_or_without_old_output(self):
        self.model.write_text("module app::types; import app::intermediate; pub struct User { pub id: i64; }")
        other = self.model.parent / "intermediate.agni"
        other.write_text("module app::intermediate; import ui::View;")
        path = "app::types -> app::intermediate -> ui::View -> app::types"
        self.reject(path, "ui::View", other)
        (self.src / "ui.agni").write_text("module ui; pub struct View { pub n: i64; }")
        self.reject(path, "ui::View", other)

    def test_selected_imports_and_optional_adapter(self):
        other = self.model.parent / "state.agni"
        other.write_text("module app::state; pub enum Mode: i32 { quiet = -20, busy = 60 }")
        self.model.write_text("module app::types; import app::state::Mode; "
                              "pub struct User { pub role: Mode?; pub flag: bool?; pub weight: f64; }")
        self.selector.write_text(SELECTOR.replace("app::types::UserRole", "app::state::Mode")
                                 .replace('"id", "name", "email", ', '"flag", "weight", '))
        self.export()
        self.invoke("check", self.out / "veyl_models.agni", "--module-root", "src")
        mapping = json.loads((self.out / "types.origin.json").read_bytes())
        record = next(item for item in mapping["declarations"] if item["id"] == "app.types.User")
        self.assertFalse(record["partial"])
        schema = (self.out / "types.uix").read_bytes()
        self.assertIn(b"role: Mode?", schema)
        self.assertIn(b"flag: bool?", schema)
        self.assertIn(b"weight: f64", schema)

    def test_export_flags_and_artifact_guards(self):
        common = ("check", self.model, "--module-root", "src")
        options = ("--veyl-export", self.selector, "--veyl-out", self.out)
        for flag in ("--veyl-export", "--veyl-out"):
            with self.subTest(flag=flag):
                diagnostics = self.invoke(*common, *options, flag, "extra", succeeds=False)
                self.assertIn(flag + " requires exactly one path", diagnostics[0]["message"])
        for name in ("types.uix", "types.origin.json", "veyl_models.agni"):
            with self.subTest(name=name):
                diagnostics = self.invoke(*common, *options, "--emit-deps", self.out / name,
                                          succeeds=False)
                self.assertIn("Veyl export conflicts with another file", diagnostics[0]["message"])
                self.assertFalse(self.out.exists())

    def test_strict_opt_in(self):
        self.invoke("check", self.model, "--module-root", "src", "--veyl-export", self.selector,
                    succeeds=False)
        self.invoke("build", self.model, "--module-root", "src", "--veyl-export", self.selector,
                    "--veyl-out", self.out, succeeds=False)
        for bad in [SELECTOR.replace('"id",', '"id", "id",'), 'junk = 1\n' + SELECTOR,
                    SELECTOR.replace("src/app/types.agni", "src/wrong.agni"),
                    SELECTOR.replace("app.types\"", "app.2bad\"")]:
            self.selector.write_text(bad, encoding="utf-8")
            self.assertIn("selector", self.export(False)[0]["message"])
            self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()

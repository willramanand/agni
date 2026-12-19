"""First-party checks must observe resolved local bindings and preserve source."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

AGNI = Path(sys.argv.pop(1)).resolve()
PROFILE = 'profile = "first-party"\n'
LIST = "import std::collection::ArrayList;\npub fn f(n: usize): usize { "
STRING = "import std::string::String;\npub fn f(s: &String): usize { "
CASES = [
    ("W0960", "unnecessary_mutability",
     "pub fn f(x: i32): i32 { var y = x; return y + 1; }",
     "pub fn f(x: i32): i32 { var y = x; y += 1; return y; }"),
    ("W0961", "redundant_binding",
     "pub fn f(x: i32): i32 { let answer = x; return answer; }",
     "pub fn f(x: i32): i32 { let answer = x; return answer + 1; }"),
    ("W0962", "constant_boolean_condition",
     "pub fn f(): i32 { if (false) { return 1; } return 0; }",
     "pub fn f(x: bool): i32 { if (x) { return 1; } return 0; }"),
    ("W0963", "identical_branch_bodies",
     "pub fn f(x: bool): i32 { if (x) { return 3; } else { return 3; } }",
     "pub fn f(x: bool): i32 { if (x) { return 3; } else { return 4; } }"),
    ("W0964", "shadowed_local",
     "pub fn f(x: i32): i32 { if (x > 0) { let x = 4; return x + 1; } return x; }",
     "pub fn f(x: i32): i32 { if (x > 0) { let y = 4; return y + 1; } return x; }"),
    ("W0965", "redundant_borrow",
     "pub fn f(x: i32): i32 { return *&x; }",
     "pub fn f(x: &i32): i32 { return *x; }"),
    ("W0966", "ambiguous_boolean_parameters",
     "pub fn f(log: bool, save: bool): bool { return log || save; }",
     "pub fn f(log: bool, id: i32, save: bool): bool { return log && id > 0 && save; }"),
    ("W0967", "allocation_in_loop",
     LIST + "while (n > 0) { var a = ArrayList<u8>.with_capacity(n); return a.len(); } return 0; }",
     LIST + "var a = ArrayList<u8>.with_capacity(n); return a.len(); }"),
    ("W0968", "unnecessary_clone",
     STRING + "return s.clone().len(); }", STRING + "return s.len(); }"),
]


class FirstParty(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.source = self.root / "src/main.agni"
        self.source.parent.mkdir()
        self.policy = self.root / "agni-lint.toml"
        (self.root / "agni.toml").write_text(
            '[package]\nname = "quality"\nversion = "0.1.0"\nentry = "src/main.agni"\n')

    def run_tool(self, *args, status=0):
        result = subprocess.run([AGNI, *args], cwd=self.root, capture_output=True, timeout=90,
                                env={**os.environ, "AGNI_DAEMON": "off"})
        self.assertEqual(result.returncode, status, (args, result.stdout[:1600], result.stderr[:400]))
        return result.stdout + result.stderr

    def check(self, code, body, policy, status=0):
        source = ("module main;\n// π\n" + body + "\nfn main(): i32 { return 0; }\n").encode()
        self.source.write_bytes(source)
        self.policy.write_text(policy, encoding="utf8")
        data = self.run_tool("check", self.source, "--lint", "--format", "json",
                             "--diagnostics-version", "1.2", status=status)
        self.assertEqual(source, self.source.read_bytes())
        diagnostics = json.loads(data)["diagnostics"]
        self.assertFalse([d for d in diagnostics if d["code"].startswith("E")], diagnostics)
        return [row for row in diagnostics if row["code"] == code]

    def test_levels_and_counterexamples(self):
        for code, name, body, other in CASES:
            with self.subTest(rule=name):
                for profile in ("recommended", "strict"):
                    self.assertEqual(self.check(code, body, f'profile = "{profile}"'), [])
                self.assertFalse(self.check(code, other, PROFILE))
                for level, severity in (("off", None), ("info", "note"), ("warn", "warning"),
                                        ("error", "error"), ("forbid", "error")):
                    cfg = PROFILE + f'[rules]\n"{name}" = "{level}"'
                    rows = self.check(code, body, cfg, int(severity == "error"))
                    self.assertEqual([row["severity"] for row in rows], [severity] if severity else [])
                    for row in rows:
                        self.assertEqual(row["fixes"], [])
                        span = row["primary_span"]
                        self.assertLess(span["start_byte"], span["end_byte"])

    def test_interpolation_references(self):
        body = """import std::io;
fn twice(n: i32): i32 { return n * 2; }
fn literal_only(): i32 { return 1; }
pub fn display() { discard io::println($"literal_only() {twice(2)}"); }"""
        for profile in (PROFILE, 'profile = "strict"'):
            rows = self.check("W0927", body, profile)
            self.assertEqual(len(rows), 1, rows)
            self.assertIn("literal_only", rows[0]["message"])

    def test_existing_findings_have_policy_controls(self):
        cases = [
            ("unused_private_declaration", "W0927", "fn never_called() {}"),
            ("redundant_conversion", "W0921", "pub fn id(x: i32): i32 { return x as i32; }"),
            ("unexplained_error_discard", "W0928",
             "enum E { gone, }\npub fn read(v: Result<i32, E>): i32 { match v { ok(x) => { return x; }, err(_) => {}, } return 0; }"),
        ]
        for name, code, body in cases:
            with self.subTest(rule=name):
                self.assertEqual(len(self.check(code, body, PROFILE)), 1)
                config = PROFILE + f'[rules]\n{name} = '
                self.assertFalse(self.check(code, body, config + '"off"'))
                rows = self.check(code, body, config + '"forbid"', 1)
                self.assertEqual([d["severity"] for d in rows], ["error"])

    def test_build_checks(self):
        self.policy.write_text(PROFILE)
        self.source.write_text("module main;\nfn main(): i32 { if (false) { return 1; } return 0; }\n")
        settings = json.loads(self.run_tool("lint", "--policy", "--json"))
        self.assertEqual(settings["profile"], "first-party")
        self.assertTrue(settings["build_checks"])
        for name in ("import.unused", "discard.needless", "move.redundant-return",
                     "identical_branch_bodies", "constant_boolean_condition"):
            self.assertEqual(settings["rules"][name]["level"], "error")
        initial = self.source.read_bytes()
        self.assertIn(b"F0002", self.run_tool("build", "--offline", status=1))
        self.assertEqual(initial, self.source.read_bytes())
        self.run_tool("fmt", self.source)
        clean = self.source.read_bytes()
        self.assertIn(b"W0962", self.run_tool("build", "--offline", status=1))
        self.assertEqual(clean, self.source.read_bytes())
        self.policy.write_text(PROFILE + '[rules]\nconstant_boolean_condition = "off"')
        self.run_tool("build", "--offline")
        self.assertEqual(clean, self.source.read_bytes())

    def test_scope_and_exceptions(self):
        code = "W0962"
        text = "pub fn f(): i32 {\n    // agni:allow(constant_boolean_condition) - test fixture\n    if (false) { return 1; }\n    return 0;\n}"
        self.assertFalse(self.check(code, text, PROFILE))
        locked = PROFILE + '[rules]\nconstant_boolean_condition = "forbid"'
        self.assertTrue(self.check(code, text, locked, 1))
        self.assertTrue(self.check("W0942", text, locked, 1))
        self.assertFalse(self.check(code, CASES[2][2], PROFILE + 'generated = ["src/main.agni"]'))
        self.assertFalse(self.check("W0960", "fn set(x: &mut i32) { *x = 1; }\npub fn f(): i32 { var x = 0; set(&mut x); return x; }", PROFILE))

    def test_style_examples(self):
        guide = Path(__file__).resolve().parents[1] / "docs/first-party-style.md"
        blocks = re.findall(r"(?ms)^\x60{3}agni\n(.*?)^\x60{3}", guide.read_text(encoding="utf8"))
        self.assertTrue(blocks)
        self.policy.write_text(PROFILE)
        for source in blocks:
            self.source.write_text(source, encoding="utf8")
            self.run_tool("check", self.source, "--lint")


if __name__ == "__main__":
    unittest.main()

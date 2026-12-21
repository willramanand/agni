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
LIST = "import std::collection::ArrayList;\n/// Sample.\npub fn f(n: usize): usize { "
STRING = "import std::string::String;\n/// Sample.\npub fn f(s: &String): usize { "
CASES = [
    ("W0960", "unnecessary_mutability",
     "/// Sample.\npub fn f(x: i32): i32 { var y = x; return y + 1; }",
     "/// Sample.\npub fn f(x: i32): i32 { var y = x; y += 1; return y; }"),
    ("W0961", "redundant_binding",
     "/// Sample.\npub fn f(x: i32): i32 { let answer = x; return answer; }",
     "/// Sample.\npub fn f(x: i32): i32 { let answer = x; return answer + 1; }"),
    ("W0962", "constant_boolean_condition",
     "/// Sample.\npub fn f(): i32 { if (false) { return 1; } return 0; }",
     "/// Sample.\npub fn f(x: bool): i32 { if (x) { return 1; } return 0; }"),
    ("W0963", "identical_branch_bodies",
     "/// Sample.\npub fn f(x: bool): i32 { if (x) { return 3; } else { return 3; } }",
     "/// Sample.\npub fn f(x: bool): i32 { if (x) { return 3; } else { return 4; } }"),
    ("W0964", "shadowed_local",
     "/// Sample.\npub fn f(x: i32): i32 { if (x > 0) { let x = 4; return x + 1; } return x; }",
     "/// Sample.\npub fn f(x: i32): i32 { if (x > 0) { let y = 4; return y + 1; } return x; }"),
    ("W0965", "redundant_borrow",
     "/// Sample.\npub fn f(x: i32): i32 { return *&x; }",
     "/// Sample.\npub fn f(x: &i32): i32 { return *x; }"),
    ("W0966", "ambiguous_boolean_parameters",
     "/// Sample.\npub fn f(log: bool, save: bool): bool { return log || save; }",
     "/// Sample.\npub fn f(log: bool, id: i32, save: bool): bool { return log && id > 0 && save; }"),
    ("W0967", "allocation_in_loop",
     LIST + "while (n > 0) { var a = ArrayList<u8>::with_capacity(n); return a.len(); } return 0; }",
     LIST + "var a = ArrayList<u8>::with_capacity(n); return a.len(); }"),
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

    def test_guarded_narrowing(self):
        cases = [
            ("u32", "if (x < 1 || x > 64) { return 0; } return x as u8;", 0),
            ("i32", "if (x >= 0 && x < 256) { return x as u8; } return 0;", 0),
            ("i32", "if (x < 0) { return 0; } if (255 < x) { return 1; } return x as u8;", 0),
            ("i32", "if (0 > x || 256 <= x) { return 0; } else { return x as u8; }", 0),
            ("i32", "if (x > 255) { return 0; } return x as u8;", 1),
            ("u32", "if (x > 256) { return 0; } return x as u8;", 1),
            ("u32", "if (x < 255) { return 0; } return x as u8;", 1),
            ("u32", "if (x < 255 || x > 259) { return x as u8; } return 0;", 1),
            ("u32", "if (x > 255) { x += 1; } return x as u8;", 1),
            ("u32", "if (x > 255) { return 0; } x = 300; return x as u8;", 1),
            ("u32", "if (x > 255) { return 0; } return y as u8;", 1),
            ("u32", "if (x <= 255) { x += 1; return x as u8; } return 0;", 1),
            ("u32", "if (x > 255) { return 0; } bump(&mut x); return x as u8;", 1),
            ("u32", "var z: u8 = 0; if (x > 255) { return 0; } z = x as u8; return z;", 0),
            ("u32", "if (y > 255) { return 0; } bump(&mut x); return y as u8;", 0),
            ("u32", "if (y > 255) { return 0; } if (x == 9) { return y as u8; } return 0;", 0),
            ("u32", "if (y <= 255) { x += 1; } return y as u8;", 1),
            ("u32", "assert(x <= 255); return x as u8;", 0),
            ("u32", "if (x <= 255 && y / 2 > 0) { return x as u8; } return 0;", 0),
            ("u32", "if (x <= 255 && (x as u8) > 0) { return 1; } return 0;", 0),
            ("u32", "if (x > 255 || (x as u8) == 0) { return 1; } return 0;", 0),
            ("u32", "if (x <= 255 || (x as u8) == 0) { return 1; } return 0;", 1),
            ("u32", "if (x / 2 <= 255) { return x as u8; } return 0;", 1),
            ("u32", "if (x <= 255 && (x as u8) > 0) { return 1; } return x as u8;", 1),
            ("u32", "assert(x <= 255); x = 256; return x as u8;", 1),
            ("u32", "if (x <= 255) { bump(&mut x); return x as u8; } return 0;", 1),
        ]
        for typ, body, count in cases:
            with self.subTest(body=body):
                code = ("fn bump(x: &mut u32) { *x = 300; }\n"
                        f"/// Sample.\npub fn sample(initial: {typ}, y: u32): u8 {{ var x = initial; {body} }}")
                self.assertEqual(len(self.check("W0925", code, PROFILE)), count)

    def test_named_guard_limits(self):
        for limit, count in [(255, 0), (256, 1)]:
            body = (f"const LIMIT: usize = {limit};\n"
                    "/// Sample.\npub fn sample(x: usize): u8 { if (x > LIMIT) { return 0; } "
                    "return x as u8; }")
            with self.subTest(limit=limit):
                self.assertEqual(len(self.check("W0925", body, PROFILE)), count)

    def test_dispatch_chain_preserves_inner_guard(self):
        constants = "".join(f"const K{i}: u32 = {i}; " for i in range(12))
        branches = "".join(f"if (tag == K{i}) {{ return 0; }} else " for i in range(12))
        for limit, count in [(3, 0), (256, 1)]:
            body = (constants + "\n/// Sample.\npub fn sample(tag: u32, n: u32): u8 { " + branches +
                    f"{{ if (n == 0 || n > {limit}) {{ return 0; }} return n as u8; }} }}")
            with self.subTest(limit=limit):
                self.assertEqual(len(self.check("W0925", body, PROFILE)), count)

    def test_range_bounds(self):
        for bounds, count in [("0..256", 0), ("0..=255", 0), ("0..=256", 1),
                              ("0..257", 1), ("0..n", 1)]:
            with self.subTest(bounds=bounds):
                body = ("/// Sample.\npub fn sample(n: usize): u8 { var result: u8 = 0; "
                        f"for (i in {bounds}) {{ result = i as u8; }} return result; }}")
                self.assertEqual(len(self.check("W0925", body, PROFILE)), count)

    def test_literal_representation_and_unsigned_operations(self):
        cases = [
            ("Closed::low.raw()", 0), ("Closed::high.raw()", 1),
            ("Flag::low.raw()", 0), ("Flag::high.raw()", 1), ("(move v).raw()", 1),
            ("(x % 8) * 8", 0), ("(x % 33) * 8", 1), ("48 + (x % 10)", 0),
            ("(x & 31) * 2", 0), ("(x & 128) * 2", 1),
        ]
        for expr, count in cases:
            with self.subTest(expr=expr):
                code = ("enum Closed: u32 { low = 1, high = 256, }\n"
                        "/// Sample flag.\npub c enum Flag: u32 { low = 1, high = 256, }\n"
                        f"/// Sample.\npub fn sample(x: u32, v: Flag): u8 {{ return ({expr}) as u8; }}")
                self.assertEqual(len(self.check("W0925", code, PROFILE)), count)

    def test_failure_helpers(self):
        for body, count in (('assert(false, "failed");', 0),
                            ('if (flag) { return; } assert(false);', 1),
                            ('if (flag) { assert(false); }', 1),
                            ('assert(flag);', 1)):
            with self.subTest(body=body):
                code = ("enum E { absent, }\n"
                        f"fn report(flag: bool) {{ {body} }}\n"
                        "/// Sample.\npub fn value(r: Result<i32, E>) { "
                        "match r { ok(_) => {}, err(_) => { report(true); }, } }")
                self.assertEqual(len(self.check("W0928", code, PROFILE)), count)

    def test_error_projection_and_explanation(self):
        cases = [
            ("bool", "ok(_) => true, err(_) => false,", 0),
            ("bool", "err(_) => true, ok(_) => false,", 0),
            ("bool", "ok(_) => false, err(_) => false,", 1),
            ("i32?", "ok(x) => x, err(_) => null,", 0),
            ("i32?", "ok(_) => null, err(_) => null,", 1),
            ("i32", "ok(x) => x, err(_) => 0,", 1),
            ("i32", "ok(x) => x, // cleanup\nerr(_) => 0,", 1),
            ("i32", "ok(x) => x,\n// Keep the surface absent. Rendering starts only after creation.\nerr(_) => 0,", 0),
            ("i32", "ok(x) => x,\n// TODO explain this branch.\nerr(_) => 0,", 1),
            ("i32", "ok(x) => x,\n// This unrelated paragraph precedes a blank line.\n\nerr(_) => 0,", 1),
        ]
        for typ, arms, count in cases:
            with self.subTest(arms=arms):
                code = ("enum E { absent, }\n"
                        f"/// Sample.\npub fn value(r: Result<i32, E>): {typ} {{ return match r {{ {arms} }}; }}")
                self.assertEqual(len(self.check("W0928", code, PROFILE)), count)
        for condition, count in (("false", 0), ("true", 1), ("flag", 1)):
            code = ("enum E { absent, }\n/// Sample.\npub fn value(r: Result<i32, E>, flag: bool) { "
                    "match r { ok(_) => {}, err(_) => { assert(" + condition + "); }, } }")
            self.assertEqual(len(self.check("W0928", code, PROFILE)), count)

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
/// Sample.
pub fn display() { discard io::println($"literal_only() {twice(2)}"); }"""
        for profile in (PROFILE, 'profile = "strict"'):
            rows = self.check("W0927", body, profile)
            self.assertEqual(len(rows), 1, rows)
            self.assertIn("literal_only", rows[0]["message"])

    def test_existing_findings_have_policy_controls(self):
        cases = [
            ("unused_private_declaration", "W0927", "fn never_called() {}", PROFILE),
            ("redundant_conversion", "W0921", "/// Sample.\npub fn id(x: i32): i32 { return x as i32; }", PROFILE),
            ("unexplained_error_discard", "W0928",
             "enum E { gone, }\n/// Sample.\npub fn read(v: Result<i32, E>): i32 { match v { ok(x) => { return x; }, err(_) => {}, } return 0; }",
             PROFILE + '[rules]\nunexplained_empty_error_arm = "off"\n'),
        ]
        for name, code, body, base in cases:
            with self.subTest(rule=name):
                self.assertEqual(len(self.check(code, body, base)), 1)
                config = base + ("" if "[rules]" in base else "[rules]\n") + f"{name} = "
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
        text = "/// Sample.\npub fn f(): i32 {\n    // agni:allow(constant_boolean_condition) - test fixture\n    if (false) { return 1; }\n    return 0;\n}"
        self.assertFalse(self.check(code, text, PROFILE))
        locked = PROFILE + '[rules]\nconstant_boolean_condition = "forbid"'
        self.assertTrue(self.check(code, text, locked, 1))
        self.assertTrue(self.check("W0942", text, locked, 1))
        self.assertFalse(self.check(code, CASES[2][2], PROFILE + 'generated = ["src/main.agni"]'))
        self.assertFalse(self.check("W0960", "fn set(x: &mut i32) { *x = 1; }\n/// Sample.\npub fn f(): i32 { var x = 0; set(&mut x); return x; }", PROFILE))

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

"""Exercise the checked AST lint rules via agni check FILE --lint, one clean project per case."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


AGNI = Path(sys.argv.pop(1)).resolve()
RECURSION = '''module main;
pub fn countdown(n: i32): i32 {
    if (n == 0) { return 0; }
    return countdown(n - 1);
}
pub fn generic<T>(n: i32, item: T): T {
    if (n == 0) { return item; }
    return generic<T>(n - 1, move item);
}
pub struct Count { value: i32; }
pub fn Count.down(self: &Count, n: i32): i32 {
    if (n == 0) { return self.value; }
    return self.down(n - 1);
}
pub fn qualified(n: i32): i32 {
    if (n == 0) { return n; }
    return main::qualified(n - 1);
}
pub fn even(n: i32): bool { if (n == 0) { return true; } return odd(n - 1); }
pub fn odd(n: i32): bool { if (n == 0) { return false; } return even(n - 1); }
pub fn indirect(n: i32): i32 {
    let f: fn(i32): i32 = indirect;
    return f(n);
}
pub fn shadow(n: i32): i32 {
    let shadow: fn(i32): i32 = countdown;
    return shadow(n);
}
fn main(): i32 { return countdown(0); }
'''
UNSAFE = '''module main;
unsafe fn raw() {}
pub fn f() {
    /// SAFETY(raw-rw): no operation touches memory.
    unsafe { raw(); }
}
fn main(): i32 { return 0; }
'''
MIXED = '''module main;
import std::math;
struct Owned { tag: i32; }
drop fn Owned(self: &mut Owned) {}
fn example(): Owned {
    let x = Owned { tag: 1 };
    // expected
    discard 3;
    // intentional
    return move x;
}
fn main(): i32 { let x = example(); return x.tag; }
'''


class ProjectRestrictions(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni lint restrictions ")
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name)
        (self.path / "agni.toml").write_text(
            '[package]\nname = "main"\nversion = "0.1.0"\n', encoding="utf-8")
        (self.path / "src").mkdir()

    def check(self, text, policy=None, *, status=0, lint=True, deny=False):
        file = self.path / "src/main.agni"
        file.write_bytes(text.encode())
        config = self.path / "agni-lint.toml"
        if policy is not None:
            config.write_bytes(policy.encode())
        else:
            config.unlink(missing_ok=True)
        args = [AGNI, "check", file, "--format", "json", "--diagnostics-version", "1.2"]
        if lint:
            args.append("--lint")
        if deny:
            args.append("--deny-warnings")
        out = subprocess.run(args, cwd=self.path, capture_output=True, timeout=60,
                             env=dict(os.environ, AGNI_DAEMON="off", AGNI_HOME=str(self.path / "home"),
                                      AGNI_BUILD_JOBS="1", AGNI_STD_CACHE="off"))
        self.assertEqual(out.returncode, status, (text, out.stdout, out.stderr))
        return json.loads(out.stdout)["diagnostics"]

    def test_recursive_identity(self):
        policy = '[rules]\n"recursion.direct" = "error"\n'
        self.assertFalse(self.check(RECURSION))
        self.assertFalse(self.check(RECURSION, 'profile = "strict"'))
        self.assertFalse(self.check(RECURSION, policy, lint=False))
        hits = self.check(RECURSION, policy, status=1)
        self.assertEqual([d["code"] for d in hits], ["W0940"] * 4, hits)
        calls = []
        for d in hits:
            self.assertEqual(d["severity"], "error")
            self.assertEqual(d["rule"], "recursion.direct")
            span = d["primary_span"]
            calls.append(RECURSION[span["start_byte"]:span["end_byte"]])
            self.assertFalse(d["fixes"])
        self.assertCountEqual(calls, ["countdown(n - 1)", "generic<T>(n - 1, move item)",
                                      "self.down(n - 1)", "main::qualified(n - 1)"])

    def test_explicit_block_only(self):
        policy = '[rules]\n"unsafe.explicit-block" = "warn"'
        self.assertFalse(self.check(UNSAFE))
        hits = self.check(UNSAFE, policy)
        self.assertEqual([d["code"] for d in hits], ["W0941"])
        span = hits[0]["primary_span"]
        self.assertEqual((span["start_line"], span["start_column"]), (5, 5))
        self.assertEqual(UNSAFE[span["start_byte"]:span["end_byte"]], "unsafe")
        self.assertEqual(hits[0]["rule"], "unsafe.explicit-block")
        self.assertEqual(hits[0]["severity"], "warning")
        self.check(UNSAFE, policy, deny=True, status=1)
        self.assertFalse(self.check(UNSAFE, policy.replace('"warn"', '"off"')))

    def test_existing_rules_and_fixes(self):
        for config in [None, 'profile = "recommended"']:
            self.assertEqual([d["code"] for d in self.check(MIXED, config)], ["W0922"])
        policy = 'profile = "strict"\n'
        rows = self.check(MIXED, policy, status=1)
        self.assertCountEqual([d["code"] for d in rows], ["W0922", "W0938", "W0939"])
        for d in rows:
            self.assertEqual(d["severity"], "error")
            self.assertTrue(d["fixes"], d)
        off = ('[rules]\n"import.unused" = "off"\n"discard.needless" = "off"\n'
               '"move.redundant-return" = "off"\n')
        self.assertFalse(self.check(MIXED.replace("expected", "").replace("intentional", ""), off))
        bad = MIXED.replace("discard 3;", "let y = move x;")
        self.assertIn("E0201", [d["code"] for d in self.check(bad, off, status=1)])

    def test_exact_exceptions(self):
        policy = 'profile = "strict"'
        text = MIXED.replace("import std::math;", "// agni:allow(import.unused) - visible example\nimport std::math;")
        text = text.replace("expected", "agni:allow(discard.needless) - record the evaluation")
        text = text.replace("intentional", "agni:allow(move.redundant-return) - show the transfer")
        self.assertFalse(self.check(text, policy))
        text = text.replace("discard 3;", "discard 3;\n    discard 4; // nolint")
        hits = self.check(text, policy, status=1)
        self.assertEqual([d["code"] for d in hits], ["W0938"])
        self.assertEqual(hits[0]["primary_span"]["start_byte"], text.index("discard 4"))
        # Adjacent different rules apply to one declaration. No reason is required at warn.
        source = """module main;
// agni:allow(recursion.direct)
// agni:allow(discard.needless)
pub fn count(n: i32): i32 {
    discard 1;
    return count(n);
}
fn main(): i32 { return 0; }
"""
        self.assertFalse(self.check(source, '[rules]\n"recursion.direct" = "warn"'))

    def test_invalid_even_without_finding(self):
        policy = 'profile = "strict"\n[rules]\n"recursion.direct" = "forbid"\n'
        for marker, message in [
                ("agni:allow(", "malformed"),
                ("agni:allow(discard.needless) -    ", "malformed"),
                ("agni:allow(discard.needless) extra", "malformed"),
                ("agni:allow(all)", "unknown"),
                ("agni:allow(W0922)", "unknown"),
                ("agni:allow(bogus.rule)", "unknown"),
                ("agni:allow(discard.needless)", "reason"),
                ("agni:allow(unsafe.explicit-block)", "stale"),
                ("agni:allow(discard.needless) - explain", "unused"),
                ("agni:allow(discard.needless) - explain\n", "stale"),
                ("agni:allow(recursion.direct) - bounded", "forbidden")]:
            with self.subTest(marker=marker):
                source = "module main;\n// " + marker + "\nfn main(): i32 { return 0; }\n"
                hits = self.check(source, policy, status=1)
                self.assertEqual([d["code"] for d in hits], ["W0942"], hits)
                self.assertEqual(hits[0]["primary_span"]["start_line"], 2)
                self.assertEqual(hits[0]["severity"], "error")
                self.assertIn(message, hits[0]["message"])
                if message == "forbidden":
                    self.assertIn("agni-lint.toml", hits[0]["message"])

    def test_migration_previews_do_not_grant_exceptions(self):
        policy = 'profile = "strict"'
        text = MIXED.replace("import std::math;\n", "")
        for code, rule, marker in [("W0938", "discard.needless", "expected"),
                                   ("W0939", "move.redundant-return", "intentional")]:
            with self.subTest(code=code):
                tagged = text.replace(marker, f"agni:allow({code}) - explain the operation")
                preview = f"// agni:allow({rule}) - explain the operation"
                self.assertFalse(self.check(tagged))
                rows = self.check(tagged, policy, status=1)
                self.assertCountEqual([d["code"] for d in rows], ["W0942", "W0938", "W0939"])
                directive = next(d for d in rows if d["code"] == "W0942")
                self.assertIn(preview, directive["message"])
                self.assertFalse(directive["fixes"])
                self.assertEqual((self.path / "src/main.agni").read_bytes(), tagged.encode())

                bare = tagged.replace("agni:allow", "allow")
                rows = self.check(bare, policy, status=1)
                self.assertCountEqual([d["code"] for d in rows], ["W0938", "W0939"])
                self.assertIn(preview, json.dumps(next(d for d in rows if d["code"] == code)))
                # An unsupplied reason must never be invented, even in a preview.
                rows = self.check(bare.replace(" - explain the operation", ""), policy, status=1)
                self.assertNotIn("// agni:allow(", json.dumps(rows))
                forbidden = policy + f'\n[rules]\n"{rule}" = "forbid"'
                rows = self.check(tagged, forbidden, status=1)
                self.assertNotIn(preview, json.dumps(rows))
                self.assertIn("forbidden", json.dumps(rows))

    def test_forbidden_prose_and_neighboring_statement(self):
        policy = '[rules]\n"recursion.direct" = "forbid"'
        text = """module main;
pub fn count(n: i32): i32 {
    // agni:allow(recursion.direct) - bounded
    return count(n); // expected, nolint
}
fn main(): i32 { return 0; }
"""
        hits = self.check(text, policy, status=1)
        self.assertCountEqual([d["code"] for d in hits], ["W0940", "W0942"])
        for d in hits:
            self.assertIn("agni-lint.toml", d["message"])
        policy = policy.replace('"forbid"', '"error"')
        self.assertFalse(self.check(text, policy))
        wrong = text.replace("return count(n);", "let v = n;\n    return count(v);")
        self.assertCountEqual([d["code"] for d in self.check(wrong, policy, status=1)], ["W0940", "W0942"])

    def test_quoted_and_comment_text(self):
        text = '''module main;
import std::string::StringView;
pub fn sample(): StringView {
    let _a: StringView = "// agni:allow(fake.rule)";
    // Example only: agni:allow(missing.rule)
    /* // agni:allow(missing.rule) */
    return """
        quoted " inside a raw block
        // agni:allow(missing.rule)
        """;
}
fn main(): i32 { return 0; }
'''
        self.assertFalse(self.check(text, 'profile = "strict"'))

    def test_unreachable_suffix(self):
        text = """module main;
pub fn call(n: i32): i32 {
    return 0;
    return call(n);
    unsafe {}
}
fn main(): i32 { return 0; }
"""
        policy = '[rules]\n"recursion.direct" = "error"\n"unsafe.explicit-block" = "error"'
        hits = self.check(text, policy, status=1)
        self.assertCountEqual([d["code"] for d in hits], ["W0926", "W0940", "W0941"])


if __name__ == "__main__":
    unittest.main()

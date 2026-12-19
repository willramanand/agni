"""Controls for contract coverage and advisory-only review thresholds."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import audit_first_party as audit


def scan(text):
    stats, rows = audit.inspect({"stdlib/lib.agni": text.encode()})
    return rows


class Audit(unittest.TestCase):
    def test_scope(self):
        source = """
// pub fn commented() { unsafe {} }
/// Multiline declarations belong to the owning method.
@target::os("linux")
pub fn Map<
    T: Hash + Eq,
    V
>.get(self: &Self, key: &T): &V? {
    let msg = "unsafe { pub fn stray() {} }";
    return null;
}
/// A constant constructor.
pub const fn Cell.new(value: T): Self { return Cell<T> { inner: value }; }
pub(pkg) fn narrow() {}
"""
        self.assertEqual(scan(source), [])

    def test_forward_declaration_is_not_a_definition(self):
        data = b"fn external();\nfn caller(data: [u8; 4]) { unsafe { external(); } }"
        stats, rows = audit.inspect({"stdlib/lib.agni": data})
        self.assertEqual(stats["functions"], 1)
        self.assertEqual([r.owner for r in rows], ["fn caller"])

    def test_regression_identity(self):
        first = "pub fn f() {\n    unsafe { call(); }\n}\n"
        rows = scan(first)
        self.assertEqual({r.rule for r in rows},
                         {"missing_public_documentation", "missing_unsafe_justification"})
        self.assertEqual(list(audit.regressions(scan("\n" + first), rows)), [])
        changed = first.replace("f()", "g()")
        self.assertEqual(len(list(audit.regressions(scan(changed), rows))), 2)
        more = first.replace("call(); }", "call(); }\n    unsafe { call(); }")
        self.assertEqual(len(list(audit.regressions(scan(more), rows))), 1)
        fixed = "/// Calls a checked foreign function.\n" + first.replace(
            "    unsafe", "    /// SAFETY(ffi): the native context remains owned until return\n    unsafe")
        self.assertEqual(scan(fixed), [])

    def test_actual_contract_changes(self):
        self.assertEqual(len(scan("pub enum State { ready, done, }")), 1)
        self.assertEqual(len(scan("fn f(){ match v { err(_) => {}, } }")), 1)
        self.assertFalse(scan("fn f(){ match v { err(_) => { // closed connection\n}, } }"))
        self.assertFalse(scan("/// Owner.\npub struct Engine {}"))
        data = {"stdlib/agni-lint.toml": b'generated = ["tables.agni"]',
                "stdlib/tables.agni": b"pub fn table() {}", "stdlib/code.agni": b"fn start() {}"}
        self.assertFalse(audit.inspect(data)[1])
        del data["stdlib/tables.agni"]
        with self.assertRaises(ValueError):
            audit.inspect(data)

    def test_advice_does_not_reject(self):
        rows = scan("/// Backend.\npub fn BadName(backend: u8, a: i32, b: i32, c: i32, d: i32, e: i32) {}")
        self.assertEqual({r.rule for r in rows},
                         {"raw_integer_discriminant", "inconsistent_api_naming", "parameter_count"})
        self.assertFalse(list(audit.regressions(rows, [])))

    def test_duplicate_literals_and_order(self):
        body = "\n".join(f'    out.append("entry_{i:02}");' for i in range(10))
        text = "fn first() {\n" + body + "\n}\nfn second() {\n" + body + "\n}\n"
        self.assertEqual([row.rule for row in scan(text)], ["duplicate_implementation"])
        self.assertFalse(scan(text.replace("entry_00", "entry_11", 1)))


if __name__ == "__main__":
    unittest.main()

"""Typed idiom diagnostics. Every replacement is compiled as ordinary user code."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(sys.argv.pop(1)).resolve()
# Code, rule, positive, near miss, preferred form, machine applicability.
A = [
    ("W0943", "len_zero",
     "import std::slice;\npub fn empty(xs: Slice<u8>): bool { return xs.is_empty(); }\npub fn f(xs: Slice<u8>): bool { return xs.len() == 0; }",
     "import std::slice;\npub fn empty(xs: Slice<u8>): bool { return xs.is_empty(); }\npub fn f(xs: Slice<u8>): bool { return xs.len() == 1; }",
     "import std::slice;\npub fn empty(xs: Slice<u8>): bool { return xs.is_empty(); }\npub fn f(xs: Slice<u8>): bool { return xs.is_empty(); }", True),
    ("W0944", "manual_null_default",
     "pub fn f(x: bool?): bool { if let b = x { return b; } return true; }",
     "pub fn f(x: bool?): bool { if let b = x { return !b; } return true; }",
     "pub fn f(x: bool?): bool { return x ?? true; }", False),
    ("W0945", "collapsible_if",
     "pub fn f(a: bool, b: bool): i32 { if (a) { if (b) { return 1; } } return 2; }",
     "pub fn f(a: bool, b: bool): i32 { if (a) { if (b) { return 1; } else { return 3; } } return 2; }",
     "pub fn f(a: bool, b: bool): i32 { if (a && b) { return 1; } return 2; }", False),
    ("W0946", "needless_bool_return",
     "pub fn f(a: bool): bool { if (a) { return true; } return false; }",
     "pub fn f(a: bool): bool { if (a) { return true; } return a; }",
     "pub fn f(a: bool): bool { return a; }", True),
    ("W0947", "duplicate_guard_body",
     "pub fn f(a: bool, b: bool): i32 { if (a) { return 1; } if (b) { return 1; } return 2; }",
     "pub fn f(a: bool, b: bool): i32 { if (a) { return 1; } if (b) { return 3; } return 2; }",
     "pub fn f(a: bool, b: bool): i32 { if (a || b) { return 1; } return 2; }", False),
    ("W0948", "branch_assignment",
     "pub fn f(a: bool): i32 { var n: i32 = 0; if (a) { n = 1; } else { n = 2; } return n; }",
     "pub fn f(a: bool): i32 { var n: i32 = 0; if (a) { n = 1; } return n; }",
     "pub fn f(a: bool): i32 { var n: i32 = 0; n = if (a) { 1 } else { 2 }; return n; }", False),
    ("W0949", "else_after_exit",
     "pub fn f(a: bool): i32 { if (a) { return 1; } else { return 2; } }",
     "pub fn f(a: bool): i32 { var n: i32 = 0; if (a) { n = 1; } else { return 2; } return n; }",
     "pub fn f(a: bool): i32 { if (a) { return 1; } return 2; }", False),
]

READ = "enum Err { bad, other }\nfn read(x: i32): i32 fails Err { if (x < 0) { return err(.bad); } return ok(x); }\n"
F = READ + "pub fn f(x: i32): i32 fails Err { "
OPT = "import std::option;\nenum Err { bad, other }\npub fn required(x: i32?): i32 fails Err { return x.ok_or(Err.bad); }\npub fn f(x: i32?): i32 fails Err { "
NEST = "enum Inner { a, b }\nenum Outer { some { item: Inner }, none }\npub fn f(x: Outer): i32 { "
B = [
    ("W0950", "manual_try",
     F + "let n = match read(x) { ok(v) => v, err(e) => { return err(e); }, }; return ok(n+1); }",
     F + "let n = match read(x) { ok(v) => v, err(_) => { return err(.other); }, }; return ok(n+1); }",
     F + "let n = try read(x); return ok(n+1); }", False),
    ("W0951", "redundant_result_rewrap",
     F + "return ok(try read(x)); }",
     F + "return ok((try read(x)) + 1); }",
     F + "return read(x); }", False),
    ("W0952", "manual_ok_or",
     OPT + "if let v = x { return ok(v); } return err(Err.bad); }",
     OPT + "if let v = x { return ok(v+1); } return err(Err.bad); }",
     OPT + "return x.ok_or(Err.bad); }", False),
    ("W0953", "nested_success_path",
     F + "match read(x) { ok(v) => { let y = v + 1; return ok(y); }, err(_) => { return err(.other); }, } }",
     F + "match read(x) { ok(v) => { return ok(v); }, err(_) => { return err(.other); }, } }",
     F + "let v = match read(x) { ok(n) => n, err(_) => { return err(.other); }, }; let y = v + 1; return ok(y); }", False),
    ("W0954", "collapsible_match",
     NEST + "return match x { .some { item } => match item { .a => 1, .b => 2, }, .none => 3, }; }",
     NEST + "return match x { .some { item } => match item { .a => 1, _ => 2, }, .none => 3, }; }",
     NEST + "return match x { .some { item: .a } => 1, .some { item: .b } => 2, .none => 3, }; }", False),
]

INDEX = "pub fn f(xs: Slice<i32>): i32 { var sum = 0; "
COUNT = "pub fn f(n: usize): usize { var sum: usize = 0; "
ITER = "import std::iter;\npub fn f(n: usize): usize { var it = iter::range(0,n); var sum: usize = 0; "
LIST = "import std::collection::ArrayList;\npub fn f(n: usize): usize { "
C = [
    ("W0955","manual_index_loop",
     INDEX+"for (i in 0..xs.len()) { sum += xs[i]; } return sum; }",
     INDEX+"for (i in 1..xs.len()) { sum += xs[i-1]; } return sum; }",
     INDEX+"for (x in xs) { sum += *x; } return sum; }",False),
    ("W0956","manual_while_range",
     COUNT+"var i: usize = 0; while (i < n) { sum += i; i += 1; } return sum; }",
     COUNT+"var i: usize = 0; while (i < n) { sum += i; i += 1; } return sum+i; }",
     COUNT+"for (i in 0..n) { sum += i; } return sum; }",False),
    ("W0957","manual_iterator_loop",
     ITER+"while (true) { let step = it.next(); if (step == null) { break; } sum += step ?? 0; } return sum; }",
     ITER+"while (true) { let step = it.next(); if (step == null) { break; } sum += (step ?? 0) + (step ?? 0); } return sum; }",
     ITER+"while let value = it.next() { sum += value; } return sum; }",False),
    ("W0958","reserve_after_new",
     LIST+"var xs = ArrayList<u8>.new(); xs.reserve(n); return xs.len(); }",
     LIST+"var xs = ArrayList<u8>.new(); xs.push(1); xs.reserve(n); return xs.len(); }",
     LIST+"var xs = ArrayList<u8>.with_capacity(n); return xs.len(); }",False),
]
FLAGS = "fn record(has_parse_or_missing: bool, has_validation: bool): bool { return has_parse_or_missing || has_validation; }\n"
D = [
    ("W0959", "adjacent_boolean_arguments",
     FLAGS+"pub fn f(): bool { return record(true, false); }",
     FLAGS+"pub fn f(x: bool): bool { return record(true, x); }",
     FLAGS+"pub fn f(): bool { let missing = true; let validation = false; return record(missing, validation); }",False),
]
CASES = A + B + C + D


EXPECTED_RANGES = {
    "W0943": "xs.len() == 0",
    "W0944": "if let b = x { return b; }",
    "W0945": "if (a) { if (b) { return 1; } }",
    "W0946": "if (a) { return true; } return false;",
    "W0947": "if (a) { return 1; }",
    "W0948": "if (a) { n = 1; } else { n = 2; }",
    "W0949": "{ return 2; }",
    "W0950": "match read(x) { ok(v) => v, err(e) => { return err(e); }, }",
    "W0951": "return ok(try read(x));",
    "W0952": "if let v = x { return ok(v); }",
    "W0953": "ok(v) => { let y = v + 1; return ok(y); },",
    "W0954": "match item { .a => 1, .b => 2, }",
    "W0955": "for (i in 0..xs.len()) { sum += xs[i]; }",
    "W0956": "while (i < n) { sum += i; i += 1; }",
    "W0957": "while (true) { let step = it.next(); if (step == null) { break; } sum += step ?? 0; }",
    "W0958": "ArrayList<u8>.new()",
    "W0959": "true, false"
}


class Idioms(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.source = self.root / "main.agni"

    def check(self, body, settings=None, expected=0, extra=()):
        raw = ("module main;\n// Unicode π\n" + body + "\nfn main(): i32 { return 0; }\n").encode()
        self.source.write_bytes(raw)
        config = self.root / "agni-lint.toml"
        if settings is None:
            if config.exists():
                config.unlink()
        else:
            config.write_text("[rules]\n" + "".join(f'"{n}" = "{s}"\n' for n,s in settings.items()), encoding="utf8")
        result = subprocess.run([TOOL, "check", self.source, "--lint", "--format", "json",
                                 "--diagnostics-version", "1.2", *extra],
                                capture_output=True, cwd=self.root, timeout=90, env={**os.environ, "AGNI_DAEMON":"off"})
        self.assertEqual(result.returncode, expected, (body, result.stdout[:1400], result.stderr[:300]))
        self.assertEqual(self.source.read_bytes(), raw)
        return json.loads(result.stdout)["diagnostics"]

    def test_forms(self):
        for code, name, positive, negative, preferred, fix in CASES:
            with self.subTest(rule=name):
                for form in (negative, preferred):
                    self.assertFalse([d for d in self.check(form, {name:"warn"}) if d["code"] == code], form)
                got = [d for d in self.check(positive, {name:"warn"}) if d["code"] == code]
                self.assertEqual(len(got), 1, positive)
                d = got[0]
                self.assertEqual(d["severity"], "warning")
                span = d["primary_span"]
                raw = self.source.read_bytes()
                expected = EXPECTED_RANGES[code].encode()
                self.assertEqual(raw[span["start_byte"]:span["end_byte"]], expected)
                self.assertEqual(span["start_byte"], raw.index(expected))
                self.assertIn(name, json.dumps(d))
                self.assertEqual(bool(d["fixes"]), fix)
                if fix:
                    raw = self.source.read_bytes()
                    for change in reversed(d["fixes"][0]["edits"]):
                        raw = raw[:change["start_byte"]] + change["replacement"].encode() + raw[change["end_byte"]:]
                    self.assertIn(preferred.encode(),raw)

    def test_length_proof_and_precedence(self):
        src = A[0][2]
        for expr in ("0 == xs.len()", "0 != xs.len()", "0 < xs.len()", "xs.len() > 0"):
            rows = self.check(src.replace("xs.len() == 0", expr))
            hits = [d for d in rows if d["code"] == "W0943"]
            self.assertEqual(len(hits), 1, expr)
            self.assertEqual(hits[0]["fixes"][0]["edits"][0]["replacement"],
                             "xs.is_empty()" if expr.startswith("0 ==") else "!xs.is_empty()")
        no_method = "pub fn f(xs: Slice<u8>): bool { return xs.len() == 0; }"
        fake = ("pub struct Other { n: i32; }\n"
                "pub fn Other.len(self: &Other): i32 { return self.n; }\n"
                "pub fn Other.is_empty(self: &Other): bool { return self.n < 0; }\n"
                "pub fn f(x: &Other): bool { return x.len() == 0; }")
        for text in (fake, no_method, src.replace("Slice<u8>): bool { return xs.len", "Slice<Slice<u8>>): bool { return xs.len")):
            self.assertFalse([d for d in self.check(text) if d["code"]=="W0943"])
        comment = src.replace("== 0", "== /* keep */ 0")
        rows = self.check(comment)
        self.assertEqual([d["fixes"] for d in rows if d["code"]=="W0943"], [[]])
        expr = "pub fn f(x: i32): bool { if (x > 2) { return false; } return true; }"
        rows = self.check(expr)
        self.assertEqual(next(d for d in rows if d["code"]=="W0946")["fixes"][0]["edits"][0]["replacement"],
                         "return !(x > 2);")

    def test_review_and_apply(self):
        write = self.source.write_bytes
        (self.root/"agni.toml").write_text('[package]\nname="demo"\nversion="0.1.0"\nentry="main.agni"\n')
        raw = ("module main;\r\n" + A[0][2].replace("\n","\r\n") +
               "\r\n// π untouched\r\n" + A[3][2].replace("fn f(", "fn g(") +
               "\r\nfn main(): i32 { return 0; }\r\n").encode()
        write(raw)
        def invoke(*args):
            result = subprocess.run([TOOL,*args],cwd=self.root,capture_output=True,timeout=90)
            self.assertEqual(result.returncode,0,(args,result.stdout[:700],result.stderr[:700]))
            return result
        invoke("fetch","--offline")
        args=("fix","--code","W0943,W0946")
        invoke(*args,"--dry-run")
        self.assertEqual(raw,self.source.read_bytes())
        invoke(*args)
        self.assertEqual(self.source.read_bytes(),raw.replace(b"xs.len() == 0",b"xs.is_empty()")
                         .replace(b"if (a) { return true; } return false;",b"return a;"))
        invoke("check")
        invoke("fmt")
        after=self.source.read_bytes()
        invoke(*args)
        self.assertEqual(self.source.read_bytes(),after)

    def test_result_boundaries(self):
        src = B[0][2]
        def has(body, name="manual_try", code="W0950"):
            return any(d["code"]==code for d in self.check(body, {name:"warn"}))
        wrapper = src.replace("pub fn f(x: i32): i32 fails Err",
                              "enum Outer { cause wraps Err, other }\npub fn f(x: i32): i32 fails Outer")
        wrapper = wrapper.replace("err(e);", "err(Outer.cause { cause: e });")
        self.assertTrue(has(wrapper))
        self.assertFalse(has(wrapper.replace("cause wraps Err", "cause { cause: Err }")))
        chain = wrapper.replace("enum Outer { cause wraps Err", "enum Mid { cause wraps Err }\nenum Outer { cause wraps Mid")
        self.assertFalse(has(chain.replace("cause: e", "cause: Mid.cause { cause: e }")))
        self.assertFalse(has(src.replace("return err(e);", "let logged = x + 1; return err(e);")))
        self.assertFalse(has(B[1][2].replace("fn f(x: i32): i32 fails","fn f(x: i32): i32? fails"),
                             "redundant_result_rewrap","W0951"))
        for body in ("let n = try read(x); return ok(n);", "return ok(try read(x));"):
            self.assertTrue(has(F+body+" }","redundant_result_rewrap","W0951"))
        self.assertFalse(has(OPT+"if let v = x { return ok(v); } let e = Err.bad; return err(e); }",
            "manual_ok_or","W0952"))

    def test_traversal_boundaries(self):
        def codes(body, settings=None):
            return [d["code"] for d in self.check(body,settings)]
        counting = INDEX+"for (var i: usize = 0; i < xs.len(); i += 1) { sum += xs[i]; } return sum; }"
        self.assertIn("W0955", codes(counting))
        self.assertNotIn("W0920", codes(counting))
        self.assertIn("W0920", codes(counting, {"manual_index_loop":"off"}))
        self.assertNotIn("W0955",codes(counting.replace("xs[i]", "xs[i+1]")))
        self.assertNotIn("W0956",codes(C[1][2].replace("sum += i;", "if (i == 2) { break; } sum += i;")))
        self.assertNotIn("W0956",codes(C[1][2].replace("i += 1;", "i += 2;")))
        self.assertNotIn("W0958",codes(C[3][2].replace("reserve(n)", "reserve(xs.len())")))
        reserve = C[3][2].replace("n: usize", "values: Slice<u8>").replace("reserve(n)", "reserve(values.len())")
        self.assertIn("W0958",codes(reserve))
        self.assertNotIn("W0958",codes(reserve.replace("new(); xs.reserve(", "with_capacity(")))
        header = ('import std::string;\nimport std::string::StringView;\n'
                  'pub fn f(xs: StringView): bool { var it = xs.split(","); ')
        work = 'let t = tok.trim_ascii(); if (t == "*") { return true; }'
        loop = 'while (true) { let step = it.next(); if (step == null) { break; } if let tok = step { '
        self.assertIn("W0957",codes(header+loop+work+' } } return false; }'))
        self.assertNotIn("W0957",codes(header+loop+'let second = it.next(); '+work+' } } return false; }'))
        self.assertNotIn("W0957",codes(header+'while let tok = it.next() { '+work+' } return false; }'))
        fallible = ("enum E { bad }\nstruct Reader { n: usize; }\n"
                    "fn Reader.next(self: &mut Self): usize? fails E { return ok(self.n); }\n"
                    "pub fn f(n: usize): usize fails E { var it = Reader { n: n }; var sum: usize = 0; "
                    "while (true) { let step = try it.next(); if (step == null) { break; } sum += step ?? 0; } return ok(sum); }")
        self.assertNotIn("W0957",codes(fallible))

    def test_flag_runs(self):
        def runs(body):
            return [d for d in self.check(body) if d["code"]=="W0959"]
        rows=runs(D[0][2])
        self.assertIn("has_parse_or_missing is true, has_validation is false",rows[0]["message"])
        grouped=("fn flags(a: bool, b: bool, c: bool, n: i32, d: bool, e: bool): bool { return a || b || c || n > 0 || d || e; }\n"
                 "pub fn f(): bool { return flags(true, false, true, 1, false, true); }")
        rows=runs(grouped)
        self.assertEqual(len(rows),2)
        raw=self.source.read_bytes()
        self.assertEqual([raw[s["start_byte"]:s["end_byte"]] for s in (d["primary_span"] for d in rows)],
                         [b"true, false, true", b"false, true"])
        wrapper=("fn flags(n: i32, a: bool, b: bool): bool { return n > 0 || a || b; }\n"
                 "pub fn f(n: i32): bool { return flags(n, true, false); }")
        self.assertFalse(runs(wrapper))
        foreign=("extern C fn flags(a: c_bool, b: c_bool): c_bool;\n"
                 "pub fn f(): bool { unsafe { return flags(true, false); } }")
        self.assertFalse(runs(foreign))

    def test_generic_is_reported_once(self):
        text = ("pub fn select<T>(v: T, a: bool): bool { if (a) { return true; } return false; }\n"
                "pub fn f(a: bool): bool { return select<i32>(42, a) && select<bool>(true, a); }")
        self.assertEqual([d["code"] for d in self.check(text) if d["code"]=="W0946"], ["W0946"])

    def test_priority_and_warnings(self):
        body = "pub fn f(x: bool): bool { if (x) { return true; } else { return false; } }"
        self.assertEqual([d["code"] for d in self.check(body,extra=("--deny-warnings",))],["W0946"])
        self.assertEqual([d["code"] for d in self.check(body,{"needless_bool_return":"off"})],["W0949"])
        self.assertIn("W0943",[d["code"] for d in self.check(A[0][2],expected=1,extra=("--deny-warnings",))])
        src = A[0][2].splitlines()
        codes=[d["code"] for d in self.check(src[0]+"\n"+src[2])]
        self.assertIn("W0922",codes)
        self.assertNotIn("W0943",codes)
        comment = body.replace("return true;", "return true; /* keep */")
        self.assertEqual(next(d for d in self.check(comment) if d["code"]=="W0946")["fixes"],[])

    def test_levels_and_exceptions(self):
        for code, name, source, _, _, _ in CASES:
            with self.subTest(rule=name):
                for level, severity, rc in [("off",None,0),("info","note",0),("warn","warning",0),
                                            ("error","error",1),("forbid","error",1)]:
                    selected = [d for d in self.check(source, {name:level}, rc) if d["code"] == code]
                    self.assertEqual([d["severity"] for d in selected], [severity] if severity else [])
                marker = "// agni:allow(" + name + ") - explicit teaching example\n"
                annotated = source.replace("pub fn f(", marker + "pub fn f(",1)
                self.assertFalse([d for d in self.check(annotated,{name:"error"}) if d["code"] == code])
                self.assertIn("W0942", [d["code"] for d in self.check(annotated,{name:"forbid"},1)])


if __name__ == "__main__":
    unittest.main()

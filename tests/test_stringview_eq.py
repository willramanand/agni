"""L7.1 StringView Eq / Order / Hash, String cross-type equality, and migrated stdlib callers."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class StringViewEqTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l71-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            CLYNX_DAEMON="off",
            CLYNX_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_ok(self, source):
        path = self.root / "main.cx"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (source, res.stdout, res.stderr))

    def build_and_run(self, source, expected_exit=0):
        src = self.root / "main.cx"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))

    def test_stringview_eq_order_hash_and_string_mixed(self):
        self.build_and_run(
            """module main;
import std::hash;
import std::ops;
import std::ops::Ordering;
import std::string::String;
import std::string::StringView;

fn generic_eq<ref T: ops::Eq>(a: &T, b: &T): bool {
    return *a == *b;
}

fn generic_lt<ref T: ops::Eq + ops::Order>(a: &T, b: &T): bool {
    return *a < *b;
}

fn generic_cmp<ref T: ops::Eq + ops::Order>(a: &T, b: &T): Ordering {
    return a.compare(b);
}

fn check_pair(a: StringView, b: StringView): bool {
    let eq = a == b;
    let ord = a.compare(&b);
    let rev = b.compare(&a);
    let agrees = (ord == Ordering.equal) == eq;
    let anti = if (ord == Ordering.less) {
        rev == Ordering.greater && generic_lt(&a, &b) && !generic_lt(&b, &a)
    } else if (ord == Ordering.greater) {
        rev == Ordering.less && generic_lt(&b, &a) && !generic_lt(&a, &b)
    } else {
        rev == Ordering.equal && !generic_lt(&a, &b) && !generic_lt(&b, &a)
    };
    let same_hash = if (eq) {
        hash::hash_one(11, 22, &a) == hash::hash_one(11, 22, &b)
    } else {
        true
    };
    return agrees && anti && generic_cmp(&a, &b) == ord && (generic_eq(&a, &b) == eq) && same_hash;
}

fn main(): i32 {
    // 1. Empty views & Strings
    let empty_v: StringView = "";
    let empty_s = String.new();
    let from_empty = String.from("");
    if (!(empty_v == "") || !(empty_s == empty_v) || !(empty_v == empty_s) || !(empty_s == from_empty)) {
        return 1;
    }
    if (empty_s != "" || "" != from_empty) {
        return 2;
    }
    if (!check_pair(empty_v, "")) { return 3; }
    if (hash::hash_one(7, 9, &empty_v) != hash::hash_one(7, 9, &empty_s)) { return 4; }

    // 2. Unequal prefixes & identical content
    let p1: StringView = "alpha";
    let p2: StringView = "alphabet";
    var dyn_alpha = String.from("alp");
    dyn_alpha.push_str("ha");
    if (!(p1 == dyn_alpha.view()) || !(dyn_alpha == p1) || !(p1 == dyn_alpha)) { return 10; }
    if (p1 == p2 || p2 == dyn_alpha || dyn_alpha == p2 || !(p2 != p1)) { return 11; }
    if (dyn_alpha != p1 || p1 != dyn_alpha) { return 12; }
    if (!check_pair(p1, dyn_alpha.view()) || !check_pair(p1, p2) || !check_pair(empty_v, p1)) {
        return 13;
    }
    if (p1.compare(&p2) != Ordering.less || p2.compare(&p1) != Ordering.greater) { return 14; }
    if (hash::hash_one(99, 123, &p1) != hash::hash_one(99, 123, &dyn_alpha)) { return 15; }
    if (hash::hash_one(99, 123, &p1) == hash::hash_one(99, 123, &p2)) { return 16; }

    // 3. Unicode scalars, UTF-8 byte order (unsigned: non-ASCII > ASCII), no normalization
    let pre = "caf\\u{00E9}";
    let dec = "cafe\\u{0301}";
    let s_pre = String.from("caf\\u{00E9}");
    let emoji1 = "\\u{1F600}";
    let emoji2 = "\\u{1F603}";
    let s_e1 = String.from("\\u{1F600}");
    if (!(pre == s_pre) || !(s_pre == pre) || pre == dec || s_pre == dec || dec == s_pre) {
        return 20;
    }
    if (!(emoji1 == s_e1) || !(s_e1 == emoji1) || emoji1 == emoji2 || emoji2 == s_e1) {
        return 21;
    }
    if (!check_pair(pre, s_pre.view()) || !check_pair(pre, dec) || !check_pair(emoji1, emoji2) || !check_pair("z", "\\u{00E9}")) {
        return 22;
    }
    if (hash::hash_one(5, 6, &pre) != hash::hash_one(5, 6, &s_pre)) { return 23; }
    if (hash::hash_one(5, 6, &emoji1) != hash::hash_one(5, 6, &s_e1)) { return 24; }
    if ("z".compare(&"\\u{00E9}") != Ordering.less || emoji1.compare(&emoji2) != Ordering.less) {
        return 25;
    }

    // 4. Embedded NUL byte sequence checks full byte range, not C-string termination
    let nul_a = "abc\\u{0000}x";
    let nul_b = "abc\\u{0000}y";
    if (nul_a == nul_b || !check_pair(nul_a, nul_b)) { return 30; }
    if (nul_a.compare(&nul_b) != Ordering.less) { return 31; }

    // 5. String Order agrees with StringView Order
    let s_a = String.from("alpha");
    let s_b = String.from("alphabet");
    if (!(s_a < s_b) || s_a.compare(&s_b) != p1.compare(&p2)) { return 40; }

    return 0;
}
""",
            expected_exit=0,
        )
        # 5. std::sql::table resolve_col typecheck (conn pulls vendored sqlite on link)
        self.check_ok(
            """module main;
import std::sql::table;
import std::sql::value as sql;
import std::string::String;

@sql::Table { name: "users" }
struct UserRow {
    @sql::PrimaryKey
    pub id: i64;
    @sql::Column { name: "display_name" }
    pub name: String;
}

fn main(): i32 {
    match table::select<UserRow>() {
        ok(q_init) => {
            var q = move q_init;
            match q.order_by("name", .asc) { ok() => {}, err(_) => { return 1; } }
            match q.order_by("display_name", .desc) { ok() => {}, err(_) => { return 2; } }
        },
        err(_) => { return 3; },
    }
    return 0;
}
"""
        )

    def test_migrated_same_sv_stdlib_callers(self):
        self.build_and_run(
            """module main;
import std::toml::typed as toml;
import std::json::typed as json;
import std::serial;
import std::sql::value as sql;
import std::string::String;
import std::string::StringView;
import std::validate;

@serial::DenyUnknown
struct Cfg impl toml::Decode, json::Decode {
    @toml::Rename { name: "port_num" }
    @json::Rename { name: "port_num" }
    pub port: i64;
    pub label: String;
}

@sql::Table { name: "users" }
struct UserRow {
    @sql::PrimaryKey
    pub id: i64;
    @sql::Column { name: "display_name" }
    pub name: String;
}

fn main(): i32 {
    // 1. toml::typed caller (wire_name == k after deleting same_sv)
    match toml::decode<Cfg>("port_num = 8080\\nlabel = \\"ok\\"\\n") {
        ok(c) => {
            if (c.port != 8080 || !(c.label == "ok")) { return 1; }
        },
        err(_) => { return 2; },
    }
    match toml::decode<Cfg>("port_num = 8080\\nextra = 1\\n") {
        ok(_) => { return 3; },
        err(_) => {},
    }

    // 2. json::typed caller (wire_name == key_sv after deleting same_sv)
    match json::decode<Cfg>("{\\"port_num\\":9090,\\"label\\":\\"hi\\"}") {
        ok(c) => {
            if (c.port != 9090 || !(c.label == "hi")) { return 4; }
        },
        err(_) => { return 5; },
    }

    // 3. sql::value Row.find_col + decode_row<UserRow> after deleting same_sv
    var row = sql::Row.new();
    row.push("id", sql::SqlValue.i64_val { v: 42 });
    row.push("display_name", sql::SqlValue.text_val { v: String.from("Ada") });
    if let cell = row.find_col("display_name") {
        match cell {
            .text_val { v } => {
                if (!(*v == "Ada")) { return 6; }
            },
            _ => { return 7; },
        }
    } else {
        return 8;
    }
    match sql::decode_row<UserRow>(&row) {
        ok(u) => {
            if (u.id != 42 || !(u.name == "Ada")) { return 9; }
        },
        err(_) => { return 10; },
    }

    // 4. std::validate ValidationIssue.eq + has_field + to_problem_json after deleting same_sv
    var errs = validate::ValidationErrors.new();
    errs.push("email", "bad format");
    errs.push("email", "required");
    errs.push("name", "too short");
    if (!errs.has_field("email") || errs.has_field("missing")) { return 11; }
    let a = validate::ValidationIssue { field: String.from("email"), message: String.from("required") };
    let b = validate::ValidationIssue { field: String.from("email"), message: String.from("required") };
    let c = validate::ValidationIssue { field: String.from("email"), message: String.from("other") };
    if (!(a == b) || a == c) { return 12; }
    let pj = errs.to_problem_json();
    if (!pj.view().contains("\\"email\\":[\\"bad format\\",\\"required\\"]")) { return 13; }

    return 0;
}
""",
            expected_exit=0,
        )
        # 5. std::sql::table resolve_col typecheck (conn pulls vendored sqlite on link)
        self.check_ok(
            """module main;
import std::sql::table;
import std::sql::value as sql;
import std::string::String;

@sql::Table { name: "users" }
struct UserRow {
    @sql::PrimaryKey
    pub id: i64;
    @sql::Column { name: "display_name" }
    pub name: String;
}

fn main(): i32 {
    match table::select<UserRow>() {
        ok(q_init) => {
            var q = move q_init;
            match q.order_by("name", .asc) { ok() => {}, err(_) => { return 1; } }
            match q.order_by("display_name", .desc) { ok() => {}, err(_) => { return 2; } }
        },
        err(_) => { return 3; },
    }
    return 0;
}
"""
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()

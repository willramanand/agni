"""G2.7 Data-Formats End-to-End Integration Tests (docs/architecture/data-formats.md §9)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_agnic() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        cand = Path(sys.argv[1])
        if cand.is_file():
            sys.argv.pop(1)
            return cand.resolve()
    env_val = os.environ.get("CRUX_BIN", "").strip()
    if env_val and Path(env_val).is_file():
        return Path(env_val).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"agnic{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("agnic binary not found")


AGNIC = find_agnic()


def base_env() -> dict[str, str]:
    env = os.environ.copy()
    env.setdefault("AGNI_STDLIB_DIR", str(REPO / "stdlib"))
    if "AGNI_INTERNAL_VENDOR_ROOT" not in env:
        for cand in (
            REPO / "build-release" / "vendor-stage",
            REPO.parent / "cairn" / "build-release" / "vendor-stage",
        ):
            if cand.is_dir():
                env["AGNI_INTERNAL_VENDOR_ROOT"] = str(cand)
                break
    env["AGNI_STD_CACHE"] = "off"
    env["AGNI_DAEMON"] = "off"
    env["AGNI_COLOR"] = "never"
    return env


def run_agnic(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AGNIC), *args],
        cwd=cwd,
        env=base_env(),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


def build_and_run_cx(code: str, tmp: Path, name: str = "prog") -> int:
    src = tmp / f"{name}.agni"
    exe = tmp / f"{name}{EXE}"
    src.write_text(code, encoding="utf-8")
    res = run_agnic(["build", str(src), "-o", str(exe)], tmp)
    if res.returncode != 0:
        raise AssertionError(f"agnic build failed for {name}:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run(
        [str(exe)],
        cwd=tmp,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )
    if run.returncode != 0:
        raise AssertionError(
            f"{name} exited {run.returncode}:\nstdout={run.stdout}\nstderr={run.stderr}"
        )
    return run.returncode


class G27DataFormatsTests(unittest.TestCase):
    def test_01_shared_struct_cross_format_roundtrip(self) -> None:
        """One struct using @serial::* + format overrides works across json, toml, xml, and csv."""
        code = r'''module main;

import std::csv;
import std::json;
import std::serial;
import std::string::String;
import std::toml;
import std::xml;

@xml::Root { name: "service" }
@serial::DenyUnknown
struct Service impl json::Decode, json::Encode, toml::Decode, toml::Encode, xml::Decode, xml::Encode, csv::Decode, csv::Encode {
    @xml::Attribute
    @csv::Column { name: "svc_id" }
    pub id: i32;

    @serial::Rename { name: "service_name" }
    @json::Rename { name: "jsonName" }
    @toml::Rename { name: "toml-name" }
    pub name: String;

    @serial::Default
    pub retries: i32;

    @serial::Skip
    pub runtime_pid: i32;

    @json::SkipIfNull
    pub note: String?;
}

fn main(): i32 {
    var svc = Service {
        id: 42,
        name: String.from("alpha"),
        retries: 3,
        runtime_pid: 999,
        note: null,
    };

    // JSON: @json::Rename beats @serial::Rename, @json::SkipIfNull omits `note`, @serial::Skip omits `runtime_pid`.
    let jtxt = match json::encode(&svc) { ok(s) => move s, err(_) => { return 10; } };
    if (jtxt.view().contains("runtime_pid") || jtxt.view().contains("note")) { return 11; }
    if (!jtxt.view().contains("\"jsonName\":\"alpha\"")) { return 12; }
    let jrt = match json::decode<Service>("{\"id\":42,\"jsonName\":\"alpha\"}") { ok(v) => move v, err(_) => { return 13; } };
    if (jrt.id != 42 || jrt.name != "alpha" || jrt.retries != 0 || jrt.runtime_pid != 0 || jrt.note != null) { return 14; }

    // TOML: @toml::Rename beats @serial::Rename, Option null omitted.
    let ttxt = match toml::encode(&svc) { ok(s) => move s, err(_) => { return 20; } };
    if (!ttxt.view().contains("toml-name = \"alpha\"") || ttxt.view().contains("runtime_pid")) { return 21; }
    let trt = match toml::decode<Service>("id = 42\ntoml-name = \"alpha\"\n") { ok(v) => move v, err(_) => { return 22; } };
    if (trt.id != 42 || trt.name != "alpha" || trt.retries != 0 || trt.runtime_pid != 0) { return 23; }

    // XML: @xml::Root("service"), @xml::Attribute("id"), @serial::Rename("service_name"), Option null omitted.
    let xtxt = match xml::encode(&svc) { ok(s) => move s, err(_) => { return 30; } };
    if (!xtxt.view().contains("<service id=\"42\">") || !xtxt.view().contains("<service_name>alpha</service_name>")) { return 31; }
    let xrt = match xml::decode<Service>("<service id=\"42\"><service_name>alpha</service_name></service>") { ok(v) => move v, err(_) => { return 32; } };
    if (xrt.id != 42 || xrt.name != "alpha" || xrt.retries != 0 || xrt.runtime_pid != 0 || xrt.note != null) { return 33; }

    // CSV: @csv::Column("svc_id") + @serial::Rename("service_name") + @serial::Default + @serial::Skip.
    var rows: Service[1] = [move svc];
    let ctxt = match csv::encode(&rows) { ok(s) => move s, err(_) => { return 40; } };
    if (!ctxt.view().contains("svc_id,service_name,retries,note")) { return 41; }
    let crt = match csv::decode<Service>("svc_id,service_name,note\r\n42,alpha,\r\n") { ok(v) => move v, err(_) => { return 42; } };
    if (crt.len() != 1 || crt[0].id != 42 || crt[0].name != "alpha" || crt[0].retries != 0 || crt[0].runtime_pid != 0 || crt[0].note != null) { return 43; }

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(build_and_run_cx(code, Path(tmp), "cross_format"), 0)

    def test_02_limits_error_class_and_document_identity(self) -> None:
        """Verify serial::Limits defaults, invalid_config on zero limits, ErrorClass totality, Document identity, and table-driven limits."""
        code = r'''module main;

import std::collection::array_list::ArrayList;
import std::csv;
import std::io::buffered::ByteWriter;
import std::io::stream::SliceReader;
import std::json;
import std::serial;
import std::string::String;
import std::toml;
import std::xml;

struct CsvRow impl csv::Decode {
    pub a: i32;
}

fn check_class(c: serial::ErrorClass): i32 {
    return match c {
        .syntax => 1,
        .limit => 2,
        .mapping => 3,
        .io => 4,
        .memory => 5,
        .config => 6,
        .write => 7,
    };
}

fn main(): i32 {
    // 1. Default Options + zero-limit invalid_config across all 4 formats.
    var j_opts = json::Options.default();
    if (!j_opts.limits.is_valid()) { return 1; }
    j_opts.limits.max_items = 0;
    match json::parse_with("[1]", &j_opts) {
        ok(_) => { return 2; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 3; } },
    }

    var t_opts = toml::Options.default();
    if (!t_opts.limits.is_valid()) { return 4; }
    t_opts.limits.max_number_bytes = 0;
    match toml::parse_with("a = 1", &t_opts) {
        ok(_) => { return 5; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 6; } },
    }

    var x_opts = xml::Options.default();
    if (!x_opts.limits.is_valid()) { return 7; }
    x_opts.limits.max_items = 0;
    match xml::parse_with("<a/>", &x_opts) {
        ok(_) => { return 8; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 9; } },
    }

    var c_opts = csv::Options.default();
    if (!c_opts.limits.is_valid()) { return 10; }
    c_opts.limits.max_number_bytes = 0;
    match csv::parse_with("a\n1\n", &c_opts) {
        ok(_) => { return 11; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 12; } },
    }

    // 2. ErrorClass totality spot-checks across formats.
    if (check_class(json::ErrorKind.unexpected_end.class()) != 1) { return 20; }
    if (check_class(json::ErrorKind.too_many_items.class()) != 2) { return 21; }
    if (check_class(json::ErrorKind.type_mismatch.class()) != 3) { return 22; }
    if (check_class(json::ErrorKind.missing_field.class()) != 3) { return 23; }
    if (check_class(json::ErrorKind.io_error.class()) != 4) { return 24; }
    if (check_class(json::ErrorKind.invalid_config.class()) != 6) { return 25; }
    if (check_class(json::ErrorKind.out_of_memory.class()) != 5) { return 26; }
    if (check_class(json::ErrorKind.non_finite_float.class()) != 7) { return 26; }

    if (check_class(toml::ErrorKind.number_too_long.class()) != 2) { return 27; }
    if (check_class(toml::ErrorKind.missing_field.class()) != 3) { return 28; }
    if (check_class(xml::ErrorKind.root_mismatch.class()) != 3) { return 29; }
    if (check_class(xml::ErrorKind.dtd_forbidden.class()) != 1) { return 30; }
    if (check_class(csv::ErrorKind.non_finite_float.class()) != 7) { return 31; }
    if (check_class(csv::ErrorKind.too_many_items.class()) != 2) { return 32; }

    // 3. Document parse -> to_string / write_document -> parse identity for all 4 formats.
    let jd1 = match json::parse("{\"k\":[1,true,null]}") { ok(d) => move d, err(_) => { return 40; } };
    let js1 = match jd1.to_string() { ok(s) => move s, err(_) => { return 41; } };
    if (js1 != "{\"k\":[1,true,null]}") { return 42; }

    let td1 = match toml::parse("a = 1\n[sec]\nb = \"x\"\n") { ok(d) => move d, err(_) => { return 43; } };
    let ts1 = match td1.to_string() { ok(s) => move s, err(_) => { return 44; } };
    let td2 = match toml::parse(ts1.view()) { ok(d) => move d, err(_) => { return 45; } };
    if let bv = td2.get_path("sec.b") {
        if ((bv.as_str() ?? "") != "x") { return 46; }
    } else { return 46; }

    let xd1 = match xml::parse("<root k=\"1\"><a>hi</a><![CDATA[raw]]></root>") { ok(d) => move d, err(_) => { return 47; } };
    let xs1 = match xd1.to_string() { ok(s) => move s, err(_) => { return 48; } };
    let xd2 = match xml::parse(xs1.view()) { ok(d) => move d, err(_) => { return 49; } };
    if (xd2.root().name() != "root" || (xd2.root().attr("k") ?? "") != "1") { return 50; }
    if let a_el = xd2.root().first_element("a") {
        let txt = match a_el.text() { ok(s) => move s, err(_) => { return 51; } };
        if (txt != "hi") { return 52; }
    } else { return 53; }

    let cd1 = match csv::parse("name,age\r\nAlice,30\r\nBob,25\r\n") { ok(d) => move d, err(_) => { return 54; } };
    if (cd1.headers == null || cd1.records.len() != 2) { return 55; }
    let cs1 = match cd1.to_string() { ok(s) => move s, err(_) => { return 56; } };
    var cbw = ByteWriter.new();
    match csv::write_document(&mut cbw, &cd1) { ok() => {}, err(_) => { return 57; } }
    if (cs1 != "name,age\r\nAlice,30\r\nBob,25\r\n") { return 58; }

    // 4. Table-driven shared Limits checks across JSON / TOML / XML / CSV.
    // 4a. max_items
    var j_mi = json::Options.default();
    j_mi.limits.max_items = 2;
    match json::parse_with("[1,2,3]", &j_mi) {
        ok(_) => { return 60; },
        err(e) => { if (e.kind != .too_many_items) { return 61; } },
    }
    var x_mi = xml::Options.default();
    x_mi.limits.max_items = 2;
    match xml::parse_with("<r><a/><b/></r>", &x_mi) {
        ok(_) => { return 62; },
        err(e) => { if (e.kind != .too_many_items) { return 63; } },
    }
    var c_mi = csv::Options.default();
    c_mi.limits.max_items = 1;
    match csv::parse_with("h\n1\n2\n", &c_mi) {
        ok(_) => { return 64; },
        err(e) => { if (e.kind != .too_many_items) { return 65; } },
    }

    // 4b. max_number_bytes
    var t_mn = toml::Options.default();
    t_mn.limits.max_number_bytes = 3;
    match toml::parse_with("x = 1234", &t_mn) {
        ok(_) => { return 66; },
        err(e) => { if (e.kind != .number_too_long) { return 67; } },
    }

    // 4c. xml::Reader.{skip_element, read_element_text} + Reader constructors
    var xr = xml::Reader<SliceReader>.from_str("<root><skip><a>nested</a></skip><val>hello</val></root>");
    match xr.next_event() {
        ok(k) => { if (k != .start_element) { return 71; } },
        err(_) => { return 70; },
    }
    match xr.next_event() {
        ok(k) => { if (k != .start_element) { return 73; } },
        err(_) => { return 72; },
    }
    match xr.skip_element() { ok() => {}, err(_) => { return 74; } }
    match xr.next_event() {
        ok(k) => { if (k != .start_element) { return 76; } },
        err(_) => { return 75; },
    }
    let vtxt = match xr.read_element_text() { ok(s) => move s, err(_) => { return 77; } };
    if (vtxt != "hello") { return 78; }

    // 4d. json::Reader.from_str / from_bytes + decode_reader + encode non_finite_float
    let jr_src = "{\"n\":7}";
    var jr = json::Reader.from_str(jr_src);
    discard json::Reader.from_bytes(jr_src.bytes());
    match json::decode_reader<json::JsonScalar>(&mut jr) {
        ok(_) => { return 79; },
        err(_) => {},
    }
    let inf: f64 = 1.0 / 0.0;
    match json::encode(&inf) {
        ok(_) => { return 80; },
        err(e) => { if (e.kind != .non_finite_float) { return 81; } },
    }

    // 4e. Regressions: cumulative JSON max_items, CSV max_input_bytes == 0 -> invalid_config,
    // and CSV fast-path unquoted/quoted max_input_bytes -> input_too_large.
    var j_nest = json::Options.default();
    j_nest.limits.max_items = 4;
    match json::decode_with<ArrayList<ArrayList<i32>>>("[[1,2],[3,4]]", &j_nest) {
        ok(_) => { return 82; },
        err(e) => { if (e.kind != .too_many_items) { return 83; } },
    }
    var c_zero = csv::Options.default();
    c_zero.limits.max_input_bytes = 0;
    match csv::parse_with("a\n1\n", &c_zero) {
        ok(_) => { return 84; },
        err(e) => { if (e.kind != .invalid_config) { return 85; } },
    }
    match csv::decode_with<CsvRow>("a\n1\n", &c_zero) {
        ok(_) => { return 86; },
        err(e) => { if (e.kind != .invalid_config) { return 87; } },
    }
    var c_in = csv::Options.default();
    c_in.limits.max_input_bytes = 8;
    match csv::parse_with("a,b\n123456789\n", &c_in) {
        ok(_) => { return 88; },
        err(e) => { if (e.kind != .input_too_large) { return 89; } },
    }
    match csv::parse_with("a\n\"123456789\"\n", &c_in) {
        ok(_) => { return 90; },
        err(e) => { if (e.kind != .input_too_large) { return 91; } },
    }

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(build_and_run_cx(code, Path(tmp), "limits_dom"), 0)

    def test_03_xml_typed_features_and_errors(self) -> None:
        """Verify @xml::{Root,Attribute,Text,Wrapper,Rename}, lists, INF/NaN, xmlns, enums, and typed error kinds."""
        code = r'''module main;

import std::collection::array_list::ArrayList;
import std::io::buffered::ByteWriter;
import std::io::stream::WriteRef;
import std::serial;
import std::string::String;
import std::string::StringView;
import std::xml;

@xml::Root { name: "entry" }
struct Entry impl xml::Decode, xml::Encode {
    @xml::Attribute
    pub id: i32;
    @xml::Attribute
    pub score: f64;
    pub label: String;
}

@xml::Root { name: "catalog" }
@serial::DenyUnknown
struct Catalog impl xml::Decode, xml::Encode {
    @xml::Attribute
    pub version: String;
    @xml::Rename { name: "entry" }
    pub entries: ArrayList<Entry>;
    @xml::Wrapper { name: "tags" }
    @xml::Rename { name: "tag" }
    @serial::Default
    pub tags: ArrayList<String>;
    @xml::Text
    @serial::Default
    pub summary: String;
}

@xml::Root { name: "box" }
struct OptTextBox impl xml::Decode {
    @xml::Text
    pub val: i32?;
}

@xml::Root { name: "box" }
struct OptStrBox impl xml::Decode {
    @xml::Text
    pub val: String?;
}

@xml::Root { name: "box" }
struct DefTextBox impl xml::Decode {
    @xml::Text
    @serial::Default
    pub n: i32;
}

enum Msg impl xml::Encode {
    @xml::Rename { name: "ok_unit" }
    ok_val,
    @serial::Rename { name: "detail" }
    with_id {
        @xml::Attribute pub code: i32,
        @xml::Text pub text: String,
    },
}
fn Msg.encode_xml_element(self: &Self, w: &mut xml::Writer<WriteRef>, elem_name: StringView) fails xml::Error {
    return xml::encode_enum(self, w, elem_name);
}

fn main(): i32 {
    let xml_in = "<catalog xmlns=\"urn:x\" xmlns:ns=\"urn:y\" version=\"1.0\">"
        + "<entry id=\"1\" score=\"INF\"><label>one</label></entry>"
        + "<entry id=\"2\" score=\"NaN\"><label>two</label></entry>"
        + "<tags><tag>t1</tag><tag>t2</tag></tags>"
        + "  Summary body  "
        + "</catalog>";
    let cat = match xml::decode<Catalog>(xml_in) { ok(c) => move c, err(_) => { return 10; } };
    if (cat.version != "1.0" || cat.entries.len() != 2 || cat.tags.len() != 2) { return 11; }
    if (cat.entries[0].id != 1 || !(cat.entries[0].score > 1e100)) { return 12; }
    if (cat.entries[1].score == cat.entries[1].score) { return 13; }
    if (cat.tags[0] != "t1" || cat.tags[1] != "t2" || cat.summary != "  Summary body  ") { return 14; }

    let enc = match xml::encode(&cat) { ok(s) => move s, err(_) => { return 15; } };
    if (!enc.view().contains("<tags><tag>t1</tag><tag>t2</tag></tags>")) { return 16; }

    // Error kinds: root_mismatch, duplicate_element, unknown_field, missing_field.
    match xml::decode<Catalog>("<wrong version=\"1.0\"/>") {
        ok(_) => { return 20; },
        err(e) => { if (e.kind != .root_mismatch) { return 21; } },
    }
    match xml::decode<Entry>("<entry id=\"1\" score=\"1.0\"><label>a</label><label>b</label></entry>") {
        ok(_) => { return 22; },
        err(e) => { if (e.kind != .duplicate_element) { return 23; } },
    }
    match xml::decode<Catalog>("<catalog version=\"1.0\" unknown=\"x\"/>") {
        ok(_) => { return 24; },
        err(e) => { if (e.kind != .unknown_field) { return 25; } },
    }
    match xml::decode<Entry>("<entry id=\"1\"><label>a</label></entry>") {
        ok(_) => { return 26; },
        err(e) => { if (e.kind != .missing_field) { return 27; } },
    }

    // Enum encode_enum unit + payload.
    let m1 = Msg.ok_val;
    let m2 = Msg.with_id { code: 7, text: String.from("hi") };
    var bw = ByteWriter.new();
    {
        var wr = xml::writer_to(&mut bw);
        match wr.start_element("msgs") { ok() => {}, err(_) => { return 30; } }
        match m1.encode_xml_element(&mut wr, "m1") { ok() => {}, err(_) => { return 31; } }
        match m2.encode_xml_element(&mut wr, "m2") { ok() => {}, err(_) => { return 32; } }
        match wr.end_element() { ok() => {}, err(_) => { return 33; } }
        match wr.finish() { ok() => {}, err(_) => { return 34; } }
    }
    match String.from_utf8((move bw).into_bytes()) {
        ok(s) => {
            if (!s.view().contains("<m1>ok_unit</m1>") || !s.view().contains("<m2><detail code=\"7\">hi</detail></m2>")) { return 35; }
        },
        err(_) => { return 36; },
    }

    // Empty element with @xml::Text Option<T> / @serial::Default yields null/default (not type_mismatch or Some("")).
    let ob1 = match xml::decode<OptTextBox>("<box/>") { ok(v) => v, err(_) => { return 40; } };
    if (ob1.val != null) { return 41; }
    let ob2 = match xml::decode<OptTextBox>("<box></box>") { ok(v) => v, err(_) => { return 42; } };
    if (ob2.val != null) { return 43; }
    let ob3 = match xml::decode<OptTextBox>("<box>42</box>") { ok(v) => v, err(_) => { return 44; } };
    if ((ob3.val ?? 0) != 42) { return 45; }
    let os1 = match xml::decode<OptStrBox>("<box></box>") { ok(v) => move v, err(_) => { return 46; } };
    if (os1.val != null) { return 47; }
    let db1 = match xml::decode<DefTextBox>("<box/>") { ok(v) => v, err(_) => { return 48; } };
    if (db1.n != 0) { return 49; }

    // Cumulative XML max_items across nested collections (entries=2 + tags=2 > max_items=3).
    var x_lim = xml::Options.default();
    x_lim.limits.max_items = 3;
    let xml_over = "<catalog version=\"1.0\">"
        + "<entry id=\"1\" score=\"1.0\"><label>a</label></entry>"
        + "<entry id=\"2\" score=\"2.0\"><label>b</label></entry>"
        + "<tags><tag>t1</tag><tag>t2</tag></tags>"
        + "</catalog>";
    match xml::decode_with<Catalog>(xml_over, &x_lim) {
        ok(_) => { return 50; },
        err(e) => { if (e.kind != .too_many_items) { return 51; } },
    }

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(build_and_run_cx(code, Path(tmp), "xml_typed"), 0)

    def test_04_p1_compile_fail_contracts(self) -> None:
        """Negative compile-time checks (P1 deferred static_assert + removed annotation names + private fields)."""
        bad_cases = [
            (
                "two_xml_text.agni",
                "module main;\nimport std::string::String;\nimport std::xml;\n"
                "struct Bad impl xml::Decode {\n"
                "    @xml::Text pub a: String;\n"
                "    @xml::Text pub b: String;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                "E0835",
                "at most one @xml::Text",
            ),
            (
                "attr_and_text_xml.agni",
                "module main;\nimport std::string::String;\nimport std::xml;\n"
                "struct BadCombo impl xml::Decode {\n"
                "    @xml::Attribute @xml::Text pub a: String;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                "E0835",
                "cannot combine @xml::Attribute, @xml::Text, or @xml::Wrapper",
            ),
            (
                "private_xml.agni",
                "module main;\nimport std::xml;\n"
                "pub struct Hidden impl xml::Decode { pub a: i32; secret: i32; }\n"
                "fn main(): i32 { return 0; }\n",
                "E0835",
                "every field pub",
            ),
            (
                "old_json_member.agni",
                "module main;\nimport std::json;\n"
                "struct Old { @json::Member { name: \"x\" } pub a: i32; }\n"
                "fn main() {}\n",
                "E0801",
                "",
            ),
            (
                "old_toml_skip.agni",
                "module main;\nimport std::toml;\n"
                "struct Old { @toml::Skip pub a: i32; }\n"
                "fn main() {}\n",
                "E0801",
                "",
            ),
            (
                "old_csv_skip.agni",
                "module main;\nimport std::csv;\n"
                "struct Old { @csv::Skip pub a: i32; }\n"
                "fn main() {}\n",
                "E0801",
                "",
            ),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            for fname, code, want_code, want_sub in bad_cases:
                with self.subTest(case=fname):
                    p = tdir / fname
                    p.write_text(code, encoding="utf-8")
                    res = run_agnic(["check", str(p), "--format", "json"], tdir)
                    self.assertNotEqual(res.returncode, 0, f"{fname} unexpectedly compiled")
                    data = json.loads(res.stdout)
                    diags = data.get("diagnostics", [])
                    self.assertTrue(
                        any(d.get("code") == want_code and want_sub in d.get("message", "") for d in diags),
                        f"{fname} expected {want_code} ({want_sub}), got: {diags}",
                    )

    def test_05_fuzz_harnesses_and_scenarios_compile(self) -> None:
        """All 5 data-format fuzz harnesses + s15_network_request check/build cleanly."""
        fuzz_targets = [
            REPO / "tests" / "fuzz" / "json" / "main.agni",
            REPO / "tests" / "fuzz" / "toml_std" / "main.agni",
            REPO / "tests" / "fuzz" / "xml" / "main.agni",
            REPO / "tests" / "fuzz" / "xml_typed" / "main.agni",
            REPO / "tests" / "fuzz" / "csv" / "main.agni",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            for target in fuzz_targets:
                with self.subTest(fuzz=target.parent.name):
                    exe = tdir / f"fuzz_{target.parent.name}{EXE}"
                    res = run_agnic(["build", str(target), "-o", str(exe)], tdir)
                    self.assertEqual(res.returncode, 0, f"{target} failed:\n{res.stdout}\n{res.stderr}")
            s15 = REPO / "tests" / "ergonomics" / "scenarios" / "s15_network_request" / "main.agni"
            res_s15 = run_agnic(["check", str(s15)], tdir)
            self.assertEqual(res_s15.returncode, 0, f"s15 failed:\n{res_s15.stdout}\n{res_s15.stderr}")

    def test_06_p0_4_declared_field_defaults(self) -> None:
        """P0-4: Declared struct field defaults populate missing keys across JSON, TOML, XML, and CSV."""
        common_types = r'''
import std::serial;
import std::string::String;

fn check_defaults(retries: u32, enabled: bool, offset: i32, rate: f64, zeroed: i32, name: &String): bool {
    return *name == "svc" && retries == 3 && enabled && offset == -5 && rate == 2.5 && zeroed == 0;
}

fn check_overrides(retries: u32, enabled: bool, offset: i32, rate: f64, zeroed: i32, name: &String): bool {
    return *name == "ovr" && retries == 7 && !enabled && offset == 12 && rate == 1.25 && zeroed == 99;
}
'''
        json_code = (
            "module main;\nimport std::json;\n" + common_types +
            r'''
struct Cfg impl json::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
fn main(): i32 {
    let j_def = match json::decode<Cfg>("{\"name\":\"svc\"}") { ok(v) => move v, err(_) => { return 1; } };
    if (!check_defaults(j_def.retries, j_def.enabled, j_def.offset, j_def.rate, j_def.zeroed, &j_def.name)) { return 2; }
    let j_ovr = match json::decode<Cfg>("{\"name\":\"ovr\",\"retries\":7,\"enabled\":false,\"offset\":12,\"rate\":1.25,\"zeroed\":99}") {
        ok(v) => move v, err(_) => { return 3; }
    };
    if (!check_overrides(j_ovr.retries, j_ovr.enabled, j_ovr.offset, j_ovr.rate, j_ovr.zeroed, &j_ovr.name)) { return 4; }
    match json::decode<Cfg>("{}") {
        ok(_) => { return 5; },
        err(e) => { if (e.kind != .missing_field) { return 6; } },
    }
    return 0;
}
'''
        )
        toml_code = (
            "module main;\nimport std::toml;\n" + common_types +
            r'''
struct Cfg impl toml::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
fn main(): i32 {
    let t_def = match toml::decode<Cfg>("name = \"svc\"\n") { ok(v) => move v, err(_) => { return 10; } };
    if (!check_defaults(t_def.retries, t_def.enabled, t_def.offset, t_def.rate, t_def.zeroed, &t_def.name)) { return 11; }
    let t_ovr = match toml::decode<Cfg>("name = \"ovr\"\nretries = 7\nenabled = false\noffset = 12\nrate = 1.25\nzeroed = 99\n") {
        ok(v) => move v, err(_) => { return 12; }
    };
    if (!check_overrides(t_ovr.retries, t_ovr.enabled, t_ovr.offset, t_ovr.rate, t_ovr.zeroed, &t_ovr.name)) { return 13; }
    match toml::decode<Cfg>("") {
        ok(_) => { return 14; },
        err(e) => { if (e.kind != .missing_field) { return 15; } },
    }
    return 0;
}
'''
        )
        xml_code = (
            "module main;\nimport std::xml;\n" + common_types +
            r'''
@xml::Root { name: "cfg" }
struct Cfg impl xml::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
@xml::Root { name: "note" }
struct TextCfg impl xml::Decode {
    @xml::Attribute
    pub id: i32;
    @xml::Text
    pub count: u32 = 9;
}
fn main(): i32 {
    let x_def = match xml::decode<Cfg>("<cfg><name>svc</name></cfg>") { ok(v) => move v, err(_) => { return 20; } };
    if (!check_defaults(x_def.retries, x_def.enabled, x_def.offset, x_def.rate, x_def.zeroed, &x_def.name)) { return 21; }
    let x_ovr = match xml::decode<Cfg>("<cfg><name>ovr</name><retries>7</retries><enabled>false</enabled><offset>12</offset><rate>1.25</rate><zeroed>99</zeroed></cfg>") {
        ok(v) => move v, err(_) => { return 22; }
    };
    if (!check_overrides(x_ovr.retries, x_ovr.enabled, x_ovr.offset, x_ovr.rate, x_ovr.zeroed, &x_ovr.name)) { return 23; }
    match xml::decode<Cfg>("<cfg/>") {
        ok(_) => { return 24; },
        err(e) => { if (e.kind != .missing_field) { return 25; } },
    }
    let xt_def = match xml::decode<TextCfg>("<note id=\"1\"/>") { ok(v) => v, err(_) => { return 26; } };
    if (xt_def.id != 1 || xt_def.count != 9) { return 27; }
    return 0;
}
'''
        )
        csv_code = (
            "module main;\nimport std::csv;\n" + common_types +
            r'''
struct Cfg impl csv::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
fn main(): i32 {
    let c_rows = match csv::decode<Cfg>("name\nsvc\n") { ok(v) => move v, err(_) => { return 30; } };
    if (c_rows.len() != 1 || !check_defaults(c_rows[0].retries, c_rows[0].enabled, c_rows[0].offset, c_rows[0].rate, c_rows[0].zeroed, &c_rows[0].name)) { return 31; }
    let c_ovr = match csv::decode<Cfg>("name,retries,enabled,offset,rate,zeroed\novr,7,false,12,1.25,99\n") {
        ok(v) => move v, err(_) => { return 32; }
    };
    if (c_ovr.len() != 1 || !check_overrides(c_ovr[0].retries, c_ovr[0].enabled, c_ovr[0].offset, c_ovr[0].rate, c_ovr[0].zeroed, &c_ovr[0].name)) { return 33; }
    match csv::decode<Cfg>("retries\n3\n") {
        ok(_) => { return 34; },
        err(e) => { if (e.kind != .missing_field) { return 35; } },
    }
    var pos_opts = csv::Options.no_headers();
    pos_opts.flexible_fields = true;
    let c_pos = match csv::decode_with<Cfg>("svc\n", &pos_opts) { ok(v) => move v, err(_) => { return 36; } };
    if (c_pos.len() != 1 || !check_defaults(c_pos[0].retries, c_pos[0].enabled, c_pos[0].offset, c_pos[0].rate, c_pos[0].zeroed, &c_pos[0].name)) { return 37; }
    return 0;
}
'''
        )
        for fmt_name, src in (("json", json_code), ("toml", toml_code), ("xml", xml_code), ("csv", csv_code)):
            with self.subTest(fmt=fmt_name):
                with tempfile.TemporaryDirectory() as tmp:
                    self.assertEqual(build_and_run_cx(src, Path(tmp), f"p0_4_{fmt_name}"), 0)


if __name__ == "__main__":
    unittest.main()

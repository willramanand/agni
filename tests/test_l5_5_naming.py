"""L5.5 stdlib naming sweep tests: rules 1-6 source invariants + runtime behavior verification."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
STD_DIR = REPO / "stdlib" / "std"
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    env_key = "AGNI_CLI"
    if env_val := os.environ.get(env_key):
        cand = Path(env_val)
        if cand.is_file():
            return cand.resolve()
    for cand in (
        REPO / "build-release" / f"{name}{EXE}",
        REPO / "build-debug" / f"{name}{EXE}",
        REPO / "build" / f"{name}{EXE}",
        REPO / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError(f"{name} binary not found")


AGNI_EXE = find_bin(
    "agni",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)


def strip_comments_and_strings(src: str) -> str:
    """Remove // line comments, /* */ comments, and string literals for token scanning."""
    out = []
    i = 0
    n = len(src)
    while i < n:
        ch = src[i]
        if ch == "/" and i + 1 < n and src[i + 1] == "/":
            nl = src.find("\n", i)
            if nl == -1:
                break
            out.append("\n")
            i = nl + 1
        elif ch == "/" and i + 1 < n and src[i + 1] == "*":
            end = src.find("*/", i + 2)
            if end == -1:
                break
            out.append(" ")
            i = end + 2
        elif ch == "'":
            j = i + 1
            while j < n:
                if src[j] == "\\" and j + 1 < n:
                    j += 2
                    continue
                if src[j] == "'":
                    j += 1
                    break
                j += 1
            out.append("''")
            i = j
        elif ch == '"':
            j = i + 1
            while j < n:
                if src[j] == "\\" and j + 1 < n:
                    j += 2
                    continue
                if src[j] == '"':
                    j += 1
                    break
                j += 1
            out.append('""')
            i = j
        else:
            out.append(ch)
            i += 1
    return "".join(out)


class SourceConventionTests(unittest.TestCase):
    def test_try_prefix_implies_fails_or_result(self):
        bad = []
        sig_re = re.compile(r"^pub\s+fn\s+(?:[A-Za-z0-9_<>,\s]+?\.)?(try_[A-Za-z0-9_]+)\b(.*)")
        for path in sorted(STD_DIR.rglob("*.agni")):
            lines = strip_comments_and_strings(path.read_text(encoding="utf-8")).splitlines()
            for lineno, raw in enumerate(lines, 1):
                s = raw.strip()
                m = sig_re.match(s)
                if not m:
                    continue
                sig = m.group(2)
                j = lineno
                while "{" not in sig and ";" not in sig and j < len(lines):
                    sig += " " + lines[j].strip()
                    j += 1
                header = sig.split("{", 1)[0]
                if "fails " not in header and "Result<" not in header:
                    # Non-blocking atomic/semaphore probes return bool or Option rather than a failure error.
                    rel_posix = path.as_posix()
                    if (m.group(1) == "try_reserve" and rel_posix.endswith("stdlib/std/memory/budget.agni")) or (
                        m.group(1) == "try_acquire" and rel_posix.endswith("stdlib/std/task/semaphore.agni")
                    ):
                        continue
                    bad.append(f"{path.relative_to(REPO)}:{lineno}: {m.group(1)}")
        self.assertEqual(bad, [], f"try_* functions without fails/Result: {bad}")

    def test_allocator_and_slot_naming_conventions(self):
        banned_in_std = re.compile(r"(?:\bfn\s+[^\(\{\n]*|\.|::)\b(new_in|empty_in|spawn_in)\b")
        hits = []
        for path in sorted(STD_DIR.rglob("*.agni")):
            code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(code.splitlines(), 1):
                if m := banned_in_std.search(line):
                    # L10.4 flow-pinned Task slot API mandates `LocalExecutor.spawn_in(pin slot)` alongside `unsafe spawn_slot`.
                    if m.group(1) == "spawn_in" and path.as_posix().endswith("stdlib/std/task/local.agni") and "LocalExecutor.spawn_in" in line:
                        continue
                    # M1-S02 root-scoped temp builders take a `&Root` directory handle, not an allocator.
                    if m.group(1) == "new_in" and path.as_posix().endswith("stdlib/std/fs/root.agni"):
                        continue
                    hits.append(f"{path.relative_to(REPO)}:{lineno}: {m.group(1)}")
        self.assertEqual(hits, [], f"Legacy allocator/slot names remain: {hits}")

        # Verify heap-default + _in pairs exist on public APIs
        expected_pairs = [
            (STD_DIR / "fs.agni", "read_file", "read_file_in"),
            (STD_DIR / "process" / "command.agni", "Command.output", "Command.output_in"),
            (STD_DIR / "string" / "utf16.agni", "to_wide_nul", "to_wide_nul_in"),
            (STD_DIR / "json" / "file.agni", "load_reader", "load_reader_in"),
            (STD_DIR / "json" / "file.agni", "load_file", "load_file_in"),
            (STD_DIR / "crypto" / "password.agni", "verify", "verify_in"),
            (STD_DIR / "crypto" / "saslprep.agni", "prepare", "prepare_in"),
            (STD_DIR / "string" / "unicode.agni", "try_normalize", "try_normalize_in"),
        ]
        for path, default_fn, alloc_fn in expected_pairs:
            code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
            self.assertIn(f"pub fn {default_fn}", code, f"missing {default_fn} in {path.name}")
            self.assertIn(f"pub fn {alloc_fn}", code, f"missing {alloc_fn} in {path.name}")

    def test_duration_time_fields_and_params(self):
        cookie_src = (STD_DIR / "http" / "cookie.agni").read_text(encoding="utf-8")
        message_src = (STD_DIR / "http" / "message.agni").read_text(encoding="utf-8")
        pool_src = (STD_DIR / "sql" / "pool.agni").read_text(encoding="utf-8")

        self.assertRegex(cookie_src, r"pub move fn SetCookie\.max_age\([^)]*:\s*Duration\)")
        self.assertRegex(message_src, r"pub fn alt_svc_value\([^)]*:\s*Duration\)")
        self.assertRegex(pool_src, r"pub sqlite_busy_timeout:\s*Duration;")
        self.assertNotIn("max_age_secs", message_src)
        self.assertNotIn("sqlite_busy_timeout_ms:", pool_src)

    def test_canonical_iterator_names(self):
        hash_map_src = strip_comments_and_strings((STD_DIR / "collection" / "hash_map.agni").read_text(encoding="utf-8"))
        frozen_src = strip_comments_and_strings((STD_DIR / "collection" / "frozen.agni").read_text(encoding="utf-8"))

        for expected in ("pub ref struct MapKeys<", "pub ref struct MapValues<", "pub ref struct MapValuesMut<"):
            self.assertIn(expected, hash_map_src)
        for old in ("pub ref struct Keys<", "pub ref struct Values<", "pub ref struct ValuesMut<"):
            self.assertNotIn(old, hash_map_src)

        for expected in ("pub ref struct FrozenMapKeys<", "pub ref struct FrozenMapValues<"):
            self.assertIn(expected, frozen_src)
        for old in ("pub ref struct FrozenKeys<", "pub ref struct FrozenValues<"):
            self.assertNotIn(old, frozen_src)

    def test_unique_domain_errors_and_describe(self):
        fmt_src = strip_comments_and_strings((STD_DIR / "fmt.agni").read_text(encoding="utf-8"))
        bare_errs = []
        err_names = {}
        missing_desc = []
        data_format_errors = {
            "stdlib/std/csv.agni",
            "stdlib/std/json/error.agni",
            "stdlib/std/toml/error.agni",
            "stdlib/std/xml/error.agni",
        }
        err_def_re = re.compile(r"^pub\s+(?:struct|enum|linear\s+struct)\s+([A-Za-z0-9_]*Error|FormatOverflow)\b(.*)")

        for path in sorted(STD_DIR.rglob("*.agni")):
            rel = path.relative_to(REPO).as_posix()
            txt = strip_comments_and_strings(path.read_text(encoding="utf-8"))
            lines = txt.splitlines()
            for lineno, raw in enumerate(lines, 1):
                s = raw.strip()
                if re.match(r"^pub\s+(?:struct|enum)\s+Error\b", s):
                    if rel not in data_format_errors:
                        bare_errs.append(f"{path.relative_to(REPO)}:{lineno}")
                m = err_def_re.match(s)
                if not m:
                    continue
                name = m.group(1)
                if name.endswith("Error") and not (name == "Error" and rel in data_format_errors):
                    err_names.setdefault(name, []).append(f"{path.relative_to(REPO)}:{lineno}")
                hdr = m.group(2)
                j = lineno
                while "{" not in hdr and j < len(lines):
                    hdr += " " + lines[j].strip()
                    j += 1
                hdr = hdr.split("{", 1)[0]
                if "Describe" not in hdr and f"{name} impl Describe" not in txt and f"{name} impl Describe" not in fmt_src:
                    missing_desc.append(f"{path.relative_to(REPO)}:{lineno}: {name}")

        self.assertEqual(bare_errs, [], f"Bare public Error types remain: {bare_errs}")
        dups = {k: v for k, v in err_names.items() if len(v) > 1}
        self.assertEqual(dups, {}, f"Duplicate public Error names across std: {dups}")
        self.assertEqual(missing_desc, [], f"Error types missing fmt::Describe: {missing_desc}")

    def test_encoder_to_variants_exist(self):
        checks = [
            (STD_DIR / "encoding" / "base64.agni", ("encode_nopad_to", "encode_url_to", "encode_url_nopad_to")),
            (STD_DIR / "encoding" / "pem.agni", ("encode_to",)),
            (STD_DIR / "csv.agni", ("write_records_to",)),
            (STD_DIR / "xml" / "writer.agni", ("write_to",)),
        ]
        for path, names in checks:
            src = strip_comments_and_strings(path.read_text(encoding="utf-8"))
            for fn_name in names:
                self.assertIn(f"pub fn {fn_name}", src, f"missing pub fn {fn_name} in {path.name}")


class RuntimeBehaviorTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l5_5-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def test_renamed_apis_and_encoders_compile_and_run(self):
        sample_file = (self.root / "sample.txt").as_posix()
        src_path = self.root / "main.agni"
        exe_path = self.root / f"main{EXE}"
        src_path.write_text(
            f"""module main;

import std::collection::ArrayList;
import std::collection::frozen::FrozenList;
import std::collection::frozen::FrozenMap;
import std::collection::frozen::FrozenMapKeys;
import std::collection::frozen::FrozenMapValues;
import std::collection::frozen::FrozenSet;
import std::collection::hash_map::Map;
import std::collection::hash_map::MapKeys;
import std::collection::hash_map::MapValues;
import std::collection::hash_map::MapValuesMut;
import std::collection::small_list::SmallList;
import std::encoding::base64;
import std::csv;
import std::encoding::pem;
import std::xml::event::Attr;
import std::xml::event::Event;
import std::xml::writer as xmlw;
import std::fmt::Buffer;
import std::fs;
import std::http::cookie::SetCookie;
import std::io::ByteWriter;
import std::io::error::ErrorKind;
import std::io::error::IoError;
import std::math;
import std::memory::alloc_ref::AllocRef;
import std::ops;
import std::random::os as os_rng;
import std::slice;
import std::string::String;
import std::string::utf16;
import std::sync::Mutex;
import std::sync::RwLock;
import std::time::clock::ManualClock;
import std::time::duration::Duration;
import std::time::instant::Instant;

fn main(): i32 {{
    // 1. try_ -> checked_* / *_if_free / ManualClock / os_rng
    let narrow_ok: u8? = (42 as i64).checked_to_u8();
    let narrow_bad: u8? = (300 as i64).checked_to_u8();
    assert((narrow_ok ?? 0) == 42, "checked_to_u8 in range");
    assert(narrow_bad == null, "checked_to_u8 overflow returns null");

    var arr: i32[3] = [10, 20, 30];
    if let pair = (&mut arr[..]).checked_get_two_mut(0, 2) {{
        *pair.first = 11;
        *pair.second = 33;
    }} else {{
        assert(false, "checked_get_two_mut distinct indices");
    }}
    assert(arr[0] == 11 && arr[2] == 33, "checked_get_two_mut updated elements");

    let mtx = Mutex<i32>::new(7);
    if let mg = mtx.lock_if_free() {{
        assert(*mg.get() == 7, "lock_if_free succeeded");
    }} else {{
        assert(false, "lock_if_free expected free lock");
    }}

    let rw = RwLock<i32>::new(99);
    if let rg = rw.read_if_free() {{
        assert(*rg.get() == 99, "read_if_free succeeded");
    }} else {{
        assert(false, "read_if_free expected guard");
    }}
    if let wg0 = rw.write_if_free() {{
        var wg = move wg0;
        *wg.get_mut() = 100;
    }} else {{
        assert(false, "write_if_free expected guard");
    }}

    var clk = ManualClock::zero();
    assert(clk.checked_advance(Duration::from_millis(50)), "ManualClock.checked_advance succeeded");

    var rng_buf: u8[16] = [0; 16];
    match os_rng::try_fill(&mut rng_buf) {{
        ok() => {{}},
        err(e) => {{
            var eb: u8[64] = [0; 64];
            var fbuf = Buffer::over(&mut eb);
            discard fbuf.try_write($"{{e}}");
            assert(fbuf.as_bytes().len() > 0, "RandomError formats via Describe");
        }},
    }}

    // 2. Allocator naming: SmallList.using, Frozen*.using, fs::read_file / read_file_in, utf16::to_wide_nul / _in
    var small = SmallList<i32, 4>::using(AllocRef::heap());
    small.push(1);
    assert(small.len() == 1, "SmallList.using works");

    let fl = FrozenList<i32>::using(AllocRef::heap());
    let fm = FrozenMap<String, i32>::using(AllocRef::heap());
    let fs_empty = FrozenSet<i32>::using(AllocRef::heap());
    assert(fl.len() == 0 && fm.len() == 0 && fs_empty.len() == 0, "Frozen*.using empty");

    match fs::write_file("{sample_file}", "abc".bytes()) {{
        ok() => {{}},
        err(_) => {{ assert(false, "write_file fixture failed"); }},
    }}
    match fs::read_file("{sample_file}") {{
        ok(bytes) => {{ assert(bytes.as_slice().eq("abc".bytes()), "read_file default heap"); }},
        err(_) => {{ assert(false, "read_file default heap failed"); }},
    }}
    match fs::read_file_in("{sample_file}", AllocRef::heap()) {{
        ok(bytes) => {{ assert(bytes.as_slice().eq("abc".bytes()), "read_file_in arena"); }},
        err(_) => {{ assert(false, "read_file_in arena failed"); }},
    }}

    match utf16::to_wide_nul("hi".bytes()) {{
        ok(wide_default) => {{ assert(wide_default.len() == 3, "utf16 to_wide_nul"); }},
        err(_) => {{ assert(false, "utf16 to_wide_nul failed"); }},
    }}
    match utf16::to_wide_nul_in("hi".bytes(), AllocRef::heap()) {{
        ok(wide_in) => {{ assert(wide_in.len() == 3, "utf16 to_wide_nul_in"); }},
        err(_) => {{ assert(false, "utf16 to_wide_nul_in failed"); }},
    }}

    // 3. Duration parameters
    let cookie = SetCookie::new("sid", "xyz").max_age(Duration::from_secs(60));
    match cookie.to_header_value() {{
        ok(hdr) => {{ assert(hdr.view().contains("Max-Age=60"), "SetCookie.max_age(Duration)"); }},
        err(_) => {{ assert(false, "SetCookie.to_header_value failed"); }},
    }}

    // 4. Iterator types
    var map = Map<i32, i32>::new();
    discard map.insert(1, 10);
    var mk: MapKeys<i32, i32> = map.keys();
    if let k = mk.next() {{
        assert(*k == 1, "MapKeys");
    }} else {{
        assert(false, "MapKeys expected entry");
    }}
    var mv: MapValues<i32, i32> = map.values();
    if let v = mv.next() {{
        assert(*v == 10, "MapValues");
    }} else {{
        assert(false, "MapValues expected entry");
    }}
    var mvm: MapValuesMut<i32, i32> = map.values_mut();
    assert(mvm.next() != null, "MapValuesMut");
    var fmk: FrozenMapKeys<String, i32> = fm.keys();
    assert(fmk.next() == null, "FrozenMapKeys");
    var fmv: FrozenMapValues<String, i32> = fm.values();
    assert(fmv.next() == null, "FrozenMapValues");

    // 5. Domain errors + Describe
    let io_e = IoError {{ kind: ErrorKind::not_found, code: 2 }};
    var desc_buf: u8[128] = [0; 128];
    var dbuf = Buffer::over(&mut desc_buf);
    discard dbuf.try_write($"{{io_e}}");
    assert(dbuf.as_bytes().len() > 0, "IoError Describe formatting");

    // 6. _to encoders
    var b64_long: u8[100] = [0xAB; 100];
    var b64_to_long = String::new();
    base64::encode_to(&mut b64_to_long, &b64_long);
    let b64_exp_long = base64::encode(&b64_long);
    assert(b64_to_long.view().bytes().eq(b64_exp_long.view().bytes()), "base64::encode_to >48B parity");

    var b64_np = String::new();
    base64::encode_nopad_to(&mut b64_np, "f".bytes());
    assert(b64_np.view().bytes().eq("Zg".bytes()), "base64::encode_nopad_to");

    var b64_u = String::new();
    base64::encode_url_to(&mut b64_u, "f".bytes());
    assert(b64_u.view().bytes().eq("Zg==".bytes()), "base64::encode_url_to");

    var b64_unp = String::new();
    base64::encode_url_nopad_to(&mut b64_unp, &b64_long);
    let b64_unp_exp = base64::encode_url_nopad(&b64_long);
    assert(b64_unp.view().bytes().eq(b64_unp_exp.view().bytes()), "base64::encode_url_nopad_to >48B parity");

    var pem_out = String::new();
    match pem::encode_to(&mut pem_out, "TEST", &b64_long) {{
        ok() => {{
            match pem::encode("TEST", &b64_long) {{
                ok(pem_exp) => {{
                    assert(pem_out.view().bytes().eq(pem_exp.view().bytes()), "pem::encode_to >48B parity");
                }},
                err(_) => {{ assert(false, "pem::encode failed"); }},
            }}
        }},
        err(_) => {{ assert(false, "pem::encode_to failed"); }},
    }}

    var csv_bw = ByteWriter::new();
    var csv_recs: ArrayList<csv::Record> = ArrayList<csv::Record>::new();
    match csv::write_records_to(csv_recs.as_slice(), &mut csv_bw) {{
        ok() => {{}},
        err(_) => {{ assert(false, "csv::write_records_to failed"); }},
    }}

    var xml_bw = ByteWriter::new();
    var xml_evs: ArrayList<Event> = ArrayList<Event>::new();
    xml_evs.push(Event::start_element {{
        name: String::from("root"),
        attributes: ArrayList<Attr>::new(),
    }});
    xml_evs.push(Event::end_element {{ name: String::from("root") }});
    match xmlw::write_to(xml_evs.as_slice(), &mut xml_bw) {{
        ok() => {{
            let xbytes = (move xml_bw).into_bytes();
            match xmlw::to_string(xml_evs.as_slice()) {{
                ok(expected) => {{
                    assert(xbytes.as_slice().eq(expected.view().bytes()), "xml::writer::write_to");
                }},
                err(_) => {{ assert(false, "xml::writer::to_string failed"); }},
            }}
        }},
        err(_) => {{ assert(false, "xml::writer::write_to failed"); }},
    }}

    return 0;
}}
""",
            encoding="utf-8",
        )
        build = subprocess.run(
            [str(AGNI_EXE), "build", str(src_path), "-o", str(exe_path), "--cache-root", str(self.root / "cache")],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(build.returncode, 0, (build.stdout, build.stderr))
        run = subprocess.run([str(exe_path)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))

    def test_duration_and_sql_options_typecheck(self):
        src_path = self.root / "check_opts.agni"
        src_path.write_text(
            """module main;

import std::http::message::alt_svc_value;
import std::sql::pool::PoolConfig;
import std::time::duration::Duration;

fn main() {
    let alt = alt_svc_value(8443, Duration::from_secs(120));
    discard move alt;

    var pcfg = PoolConfig::default();
    pcfg.sqlite_busy_timeout = Duration::from_secs(3);
    discard move pcfg;
}
""",
            encoding="utf-8",
        )
        res = subprocess.run(
            [str(AGNI_EXE), "check", "-j", "1", str(src_path), "--cache-root", str(self.root / "cache")],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))


if __name__ == "__main__":
    unittest.main()

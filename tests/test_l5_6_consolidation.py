"""L5.6 stdlib consolidation tests: stream BufRead/Flush, deleted wrappers, helper deduplication."""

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
FIXTURES_DIR = REPO / "tests" / "fixtures"
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    env_key = "CRUX_BIN" if name == "agnic" else f"CRUX_{name.upper()}_BIN"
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


AGNIC_EXE = find_bin(
    "agnic",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)


def strip_comments_and_strings(src: str) -> str:
    """Remove // line comments, /* */ comments, and "..." literals to scan code tokens."""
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


class SourceHygieneTests(unittest.TestCase):
    def test_deleted_public_wrappers_absent_from_stdlib_and_fixtures(self):
        forbidden = re.compile(r"\b(SqlCancel|AsyncIoResult|AsyncTlsResult|cancel_handle)\b")
        hits = []
        for root in (STD_DIR, FIXTURES_DIR):
            for path in sorted(root.rglob("*.agni")):
                code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
                for lineno, line in enumerate(code.splitlines(), 1):
                    if m := forbidden.search(line):
                        hits.append(f"{path.relative_to(REPO)}:{lineno}: {m.group(1)}")
        self.assertEqual(hits, [], f"Forbidden wrapper symbols remain: {hits}")

    def test_duplicate_private_helpers_eliminated(self):
        banned_defs = re.compile(
            r"^\s*(?:pub\s+)?fn\s+[A-Za-z0-9_]*\b("
            r"hex_val|hex_nibble|nibble_val|hex_lower|hex_digit_lower|"
            r"append_base64_into|base64_encode_bytes"
            r")\b"
        )
        hits = []
        for path in sorted(STD_DIR.rglob("*.agni")):
            rel = path.relative_to(REPO).as_posix()
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                if m := banned_defs.search(line):
                    hits.append(f"{rel}:{lineno}: {m.group(0).strip()}")
        self.assertEqual(hits, [], f"Duplicate helper definitions remain: {hits}")

    def test_canonical_stream_surfaces_present(self):
        bufread_files = []
        for path in sorted(STD_DIR.rglob("*.agni")):
            txt = path.read_text(encoding="utf-8")
            if re.search(r"^\s*pub\s+interface\s+BufRead\b", txt, re.M):
                bufread_files.append(path.relative_to(REPO).as_posix())
        self.assertEqual(bufread_files, ["stdlib/std/io/stream.agni"])

        fs_txt = (STD_DIR / "fs.agni").read_text(encoding="utf-8")
        self.assertRegex(fs_txt, r"pub\s+struct\s+File\s+impl\b[^\n]*\bFlush\b")
        self.assertRegex(fs_txt, r"pub\s+fn\s+File\.flush\b")
        self.assertTrue((REPO / "docs" / "architecture" / "std-consolidation-l5-6.md").is_file())

    def test_sql_query_control_deadline_and_drop_cleanup(self):
        ctl_txt = (STD_DIR / "sql" / "control.agni").read_text(encoding="utf-8")
        self.assertIn("ctl.downgrade()", ctl_txt)
        self.assertIn("weak.upgrade()", ctl_txt)
        self.assertRegex(ctl_txt, r"fn\s+QueryControl\.is_bound_cancelled\b[\s\S]*?c\.reason\(\)\s*!=\s*null")
        self.assertRegex(ctl_txt, r"r\s*==\s*\.deadline_exceeded[\s\S]*?self\.timed_out\.store\(1\)")

        conn_files = [
            STD_DIR / "sql" / "testing.agni",
        ]
        for path in conn_files:
            txt = path.read_text(encoding="utf-8")
            self.assertRegex(
                txt,
                r"drop\s+fn\s+FakeDriver\([^)]*\)\s*\{[\s\S]*?QueryControl\.clear_context\(",
                f"{path.relative_to(REPO)} drop fn missing QueryControl.clear_context",
            )


class RuntimeConsolidationTests(unittest.TestCase):
    def test_buffered_line_utf8_boundaries(self):
        fixture = FIXTURES_DIR / "io_buffered_lines.agni"
        for opt in (0, 2):
            with self.subTest(opt=opt), tempfile.TemporaryDirectory(prefix="io_lines_") as tmp:
                result = subprocess.run(
                    [AGNIC_EXE, "run", fixture, f"--opt-level={opt}", "--no-daemon",
                     "--cache-root", Path(tmp) / "cache"],
                    cwd=tmp,
                    env=dict(os.environ, AGNI_STD_CACHE="off", AGNI_COLOR="never"),
                    capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_end_to_end_consolidated_io_helpers_and_context_cancel(self):
        crux_src = r'''
module main;

import std::atomic::Atomic;
import std::collection::ArrayList;
import std::context::CancelSource;
import std::encoding::base64;
import std::encoding::hex;
import std::fs;
import std::io;
import std::io::BufRead;
import std::io::BufReader;
import std::io::Flush;
import std::io::SliceReader;
import std::io::Write;
import std::io::read_line;
import std::io::read_until;
import std::memory;
import std::memory::AllocError;
import std::memory::AllocRef;
import std::memory::Allocator;
import std::memory::Heap;
import std::memory::Layout;
import std::net::addr::SocketAddr;
import std::net::async_tcp::AsyncTcpStream;
import std::path::Path;
import std::string::String;
import std::string::StringView;
import std::string::ascii;
import std::sync::AtomicShared;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::Duration;

struct CountingHeap impl unsafe Allocator {
    count: Atomic<usize>;
}

fn CountingHeap.alloc(self: &Self, layout: Layout): u8* fails AllocError {
    discard self.count.fetch_add_wrapping(1);
    let h = Heap {};
    return h.alloc(layout);
}

unsafe fn CountingHeap.free(self: &Self, block: u8*, layout: Layout) {
    unsafe {
        let h = Heap {};
        h.free(block, layout);
    }
}

unsafe fn CountingHeap.realloc(self: &Self, block: u8*, old: Layout, new_size: usize): u8* fails AllocError {
    discard self.count.fetch_add_wrapping(1);
    unsafe {
        let h = Heap {};
        return h.realloc(block, old, new_size);
    }
}

fn write_and_flush_generic<ref W: Write + Flush>(w: &mut W, data: Slice<u8>): bool {
    match io::write_all(w, data) {
        ok() => {},
        err(_) => { return false; },
    }
    match w.flush() {
        ok() => { return true; },
        err(_) => { return false; },
    }
}

fn collect_lines_generic<ref R: BufRead>(r: &mut R): ArrayList<String> {
    var lines = ArrayList<String>.new();
    while (true) {
        var line = String.new();
        match read_line(r, &mut line) {
            ok(n) => {
                if (n == 0) {
                    break;
                }
                lines.push(move line);
            },
            err(_) => { break; },
        }
    }
    return move lines;
}

fn test_io_bufread_and_flush(): i32 {
    let payload = "alpha\nbeta\ngamma";
    let tmp_path = Path.from("__TMP_FILE__");
    {
        var f = match fs::File.create(&tmp_path) {
            ok(file) => move file,
            err(_) => { return 11; },
        };
        if (!write_and_flush_generic(&mut f, payload.bytes())) {
            return 12;
        }
        match f.flush() {
            ok() => {},
            err(_) => { return 13; },
        }
    }

    let counter = AtomicShared<CountingHeap>.new(CountingHeap { count: Atomic<usize>.new(0) });
    let alloc = AllocRef.shared(counter.clone());
    var rf = match fs::File.open(&tmp_path) {
        ok(file) => move file,
        err(_) => { return 14; },
    };
    var br = BufReader.with_capacity_in(4, move rf, move alloc);
    if (br.allocator().is_heap()) {
        return 15;
    }
    let file_lines = collect_lines_generic(&mut br);
    var rf2 = match fs::File.open(&tmp_path) {
        ok(file) => move file,
        err(_) => {
            discard fs::remove_file(&tmp_path);
            return 22;
        },
    };
    var br2 = BufReader.using(move rf2, AllocRef.heap());
    if (!br2.allocator().is_heap()) {
        discard fs::remove_file(&tmp_path);
        return 22;
    }
    var bytes2 = ArrayList<u8>.new();
    match br2.read_until(b'\n', &mut bytes2) {
        ok(n) => {
            if (n != 6 || bytes2.as_slice()[0] != b'a' || bytes2.as_slice()[5] != b'\n') {
                discard fs::remove_file(&tmp_path);
                return 23;
            }
        },
        err(_) => {
            discard fs::remove_file(&tmp_path);
            return 24;
        },
    }
    discard fs::remove_file(&tmp_path);
    if (counter.get().count.load() == 0) {
        return 16;
    }
    if (file_lines.len() != 3) {
        return 17;
    }
    if (file_lines[0].view() != "alpha\n" || file_lines[1].view() != "beta\n" || file_lines[2].view() != "gamma") {
        return 18;
    }

    var sr = SliceReader.new("one,two".bytes());
    var part = ArrayList<u8>.new();
    match read_until(&mut sr, b',', &mut part) {
        ok(n) => {
            if (n != 4) {
                return 19;
            }
        },
        err(_) => { return 20; },
    }
    let rem_lines = collect_lines_generic(&mut sr);
    if (rem_lines.len() != 1 || rem_lines[0].view() != "two") {
        return 21;
    }
    return 0;
}

fn test_canonical_ascii_hex_base64(): i32 {
    if (!ascii::is_ows(b' ') || !b'\t'.is_ascii_ows() || ascii::is_ows(b'x')) {
        return 30;
    }
    let ows_trimmed = ascii::trim_ows(" \t hi \t ".bytes());
    if (!ascii::bytes_eq_ignore_ascii_case(ows_trimmed, "HI".bytes())) {
        return 31;
    }
    let sv: StringView = "Content-Encoding: gzip";
    if (!sv.contains_ignore_ascii_case("ENCODING: GZIP") || sv.contains_ignore_ascii_case("deflate")) {
        return 32;
    }
    if let v = b'F'.hex_value() {
        if (v != 15) { return 33; }
    } else {
        return 33;
    }
    if ((0x3A as u8).to_hex_lower() != b'a' || (0x3A as u8).to_hex_upper() != b'A') {
        return 34;
    }
    if let parsed = ascii::parse_u64_strict("42069".bytes()) {
        if (parsed != 42069) { return 35; }
    } else {
        return 35;
    }
    if (ascii::parse_u64_strict("12x".bytes()) != null) {
        return 36;
    }

    var hex_bytes = ArrayList<u8>.new();
    let raw_hex1: u8[2] = [0x0F, 0xA0];
    let raw_hex2: u8[2] = [0xDE, 0xAD];
    hex::append_lower(&mut hex_bytes, raw_hex1[..]);
    var hex_str = String.new();
    hex::encode_to_string(&mut hex_str, raw_hex2[..]);
    if (hex_bytes.as_slice().len() != 4 || hex_bytes.as_slice()[0] != b'0' || hex_bytes.as_slice()[3] != b'0' || hex_str.view() != "dead") {
        return 37;
    }

    var b64_str = String.new();
    base64::encode_to(&mut b64_str, "hi!".bytes());
    var b64_bytes = ArrayList<u8>.new();
    base64::encode_bytes_to(&mut b64_bytes, "hi!".bytes());
    if (b64_str.view() != "aGkh" || b64_bytes.as_slice().len() != 4) {
        return 38;
    }
    return 0;
}

fn test_async_tcp_result_direct(): i32 {
    var rx = match OsReactor.new() {
        ok(r) => move r,
        err(_) => { return 60; },
    };
    let cs = CancelSource.new();
    cs.cancel();
    let ctx = cs.context();
    let addr = SocketAddr.v4(127, 0, 0, 1, 1);
    match rx.block_on(AsyncTcpStream.connect(&ctx, addr)) {
        ok(res) => {
            match move res {
                ok(_) => { return 61; },
                err(e) => {
                    match e.kind {
                        .cancelled => {},
                        _ => { return 62; },
                    }
                },
            }
        },
        err(_) => { return 63; },
    }
    return 0;
}

fn main(): i32 {
    let rc1 = test_io_bufread_and_flush();
    if (rc1 != 0) { return rc1; }
    let rc2 = test_canonical_ascii_hex_base64();
    if (rc2 != 0) { return rc2; }
    let rc4 = test_async_tcp_result_direct();
    if (rc4 != 0) { return rc4; }
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="l5_6_consol_") as tmp:
            tmp_path = Path(tmp)
            data_file = (tmp_path / "l56_data.txt").as_posix()
            src_path = tmp_path / "l5_6_test.agni"
            exe_path = tmp_path / f"l5_6_test{EXE}"
            src_path.write_text(crux_src.replace("__TMP_FILE__", data_file), encoding="utf-8")

            env = dict(os.environ)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = "off"
            env["AGNI_COLOR"] = "never"

            build = subprocess.run(
                [str(AGNIC_EXE), "build", str(src_path), "-o", str(exe_path)],
                cwd=str(REPO),
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=240,
            )
            self.assertEqual(
                build.returncode,
                0,
                f"agnic build failed:\nSTDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}",
            )
            run = subprocess.run(
                [str(exe_path)],
                cwd=str(REPO),
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(
                run.returncode,
                0,
                f"l5_6_test exited {run.returncode}\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
            )

    def test_sql_context_and_deleted_symbols_typecheck(self):
        pos_src = """
module main;

import std::context::CancelSource;
import std::context::Context;
import std::net::async_tcp::AsyncTcpStream;
import std::net::async_tls::TlsConnectOp;
import std::sql;
import std::sql::testing::FakeServer;
import std::time::Duration;

fn check_api(srv: &FakeServer) fails sql::SqlError {
    var conn = srv.connect();
    let cs = CancelSource.new();
    let ctx = cs.context();
    conn.set_context(&ctx);
    let empty: sql::SqlParam[0] = [];
    discard try conn.scalar<i64>("SELECT 1", &empty);
    conn.clear_context();
    let dl_ctx = Context.timeout(Duration.from_millis(5));
    conn.set_context(&dl_ctx);
    discard try conn.set_query_timeout(Duration.from_millis(10));
    return ok();
}

fn check_tls_type(_op: TlsConnectOp<AsyncTcpStream>?) {}

fn main(): i32 {
    return 0;
}
"""
        neg_cases = {
            "SqlCancel": "module main; import std::sql::SqlCancel; fn main(): i32 { return 0; }\n",
            "AsyncIoResult": "module main; import std::net::async_tcp::AsyncIoResult; fn main(): i32 { return 0; }\n",
            "AsyncTlsResult": "module main; import std::net::async_tls::AsyncTlsResult; fn main(): i32 { return 0; }\n",
            "cancel_handle": (
                "module main; import std::sql::testing::FakeServer; "
                "fn f(s: &FakeServer) fails std::sql::SqlError { "
                "var c = try s.connect(); discard c.cancel_handle(); return ok(); }\n"
                "fn main(): i32 { return 0; }\n"
            ),
        }
        env = dict(os.environ)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_STD_CACHE"] = "off"
        env["AGNI_COLOR"] = "never"

        with tempfile.TemporaryDirectory(prefix="l5_6_chk_") as tmp:
            tmp_path = Path(tmp)
            pos_path = tmp_path / "pos.agni"
            pos_path.write_text(pos_src, encoding="utf-8")
            res = subprocess.run(
                [str(AGNIC_EXE), "check", str(pos_path)],
                cwd=str(REPO),
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )
            self.assertEqual(
                res.returncode,
                0,
                f"positive typecheck failed:\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}",
            )

            for name, src in neg_cases.items():
                neg_path = tmp_path / f"neg_{name}.agni"
                neg_path.write_text(src, encoding="utf-8")
                nres = subprocess.run(
                    [str(AGNIC_EXE), "check", str(neg_path)],
                    cwd=str(REPO),
                    env=env,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=120,
                )
                self.assertNotEqual(
                    nres.returncode,
                    0,
                    f"deleted symbol {name} still accepted by agnic check",
                )



if __name__ == "__main__":
    unittest.main()

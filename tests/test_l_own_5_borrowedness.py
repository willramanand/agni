"""L-OWN.5 Part 1 tests: std::io owned/borrowed reader baseline + instance-level borrowedness prep."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"
L_OWN_5_ENABLED = os.environ.get("CAIRN_ENABLE_L_OWN_5") == "1"


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        candidate = Path(sys.argv.pop(1)).resolve(strict=True)
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            sys.argv.pop(1)
        return candidate
    for build_dir in ("build-release", "build", "build-debug"):
        exe = "clynxc.exe" if os.name == "nt" else "clynxc"
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    raise RuntimeError("clynxc executable not found")


COMPILER = _resolve_compiler()


class Lown5BorrowednessTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="lown5-")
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

    def run_ok(self, name: str, source: str):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))

    def check_reject(self, name: str, source: str, code: str):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            str(src),
            "--std-root",
            str(STD_ROOT),
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = {d["code"] for d in report["diagnostics"] if d["severity"] == "error"}
        self.assertIn(code, codes, (name, report))

    def test_owned_bufreader_and_borrowed_slice_readers_baseline(self):
        self.run_ok(
            "io_baseline",
            """module main;
import std::io;
import std::io::buffered::BufReader;
import std::io::error::IoError;
import std::io::stream::Read;
import std::io::stream::ReadRef;
import std::io::stream::SliceReader;
import std::shared::Shared;
import std::slice;
import std::string::String;

struct MemReader impl Read {
    data: u8[5];
    pos: usize;
}

fn MemReader.Read.read(self: &mut Self, buf: SliceMut<u8>): usize fails IoError {
    if (self.pos >= 5 || buf.len() == 0) {
        return ok(0);
    }
    var n = buf.len();
    let rem = 5 - self.pos;
    if (rem < n) { n = rem; }
    var i: usize = 0;
    while (i < n) {
        buf[i] = self.data[self.pos + i];
        i += 1;
    }
    self.pos += n;
    return ok(n);
}

struct OwnedWrapper {
    br: BufReader<MemReader>;
}

fn main(): i32 {
    // Owned BufReader<MemReader> fits inside owned structs & Shared today.
    var ow = OwnedWrapper { br: BufReader<MemReader>.with_capacity(4, MemReader { data: [104, 105, 10, 111, 107], pos: 0 }) };
    var line = String.new();
    match ow.br.read_line(&mut line) {
        ok(n) => { if (n != 3) { return 1; } },
        err(_) => { return 2; },
    }
    if (!slice::eq(line.as_bytes(), b"hi\\n")) { return 3; }

    let sh = Shared.new(BufReader<MemReader>.new(MemReader { data: [65, 66, 67, 68, 69], pos: 0 }));
    discard move sh;

    // Borrowed SliceReader and ReadRef work directly with BufRead / Read free functions.
    let raw: u8[4] = [111, 110, 101, 10];
    var sr = SliceReader.new(&raw[..]);
    var line2 = String.new();
    match io::read_line(&mut sr, &mut line2) {
        ok(n) => { if (n != 4) { return 4; } },
        err(_) => { return 5; },
    }
    if (!slice::eq(line2.as_bytes(), b"one\\n")) { return 6; }

    var mr = MemReader { data: [1, 2, 3, 4, 5], pos: 0 };
    var rr = ReadRef.new(&mut mr);
    var out: u8[3] = [0; 3];
    match io::read_exact(&mut rr, &mut out[..]) {
        ok() => {},
        err(_) => { return 7; },
    }
    if (out[0] != 1 || out[2] != 3) { return 8; }
    return 0;
}
""",
        )

    def test_current_declaration_level_borrow_boundaries(self):
        # Before L-OWN.5 instance-level contains_borrow() in checker.cpp, BufReader<R: Read>
        # lacks <ref R>, so passing SliceReader/ReadRef hits E0213, and non-ref structs holding
        # SliceReader or ref W<u32> hit E0207.
        self.check_reject(
            "bufreader_rejects_slicereader_before_lown5",
            """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;

fn main(): i32 {
    let raw: u8[2] = [1, 2];
    var br = BufReader<SliceReader>.new(SliceReader.new(&raw[..]));
    discard br.buffered();
    return 0;
}
""",
            "E0213",
        )
        self.check_reject(
            "non_ref_struct_rejects_slicereader",
            """module main;
import std::io::stream::SliceReader;

struct BadHolder {
    sr: SliceReader;
}

fn main(): i32 { return 0; }
""",
            "E0207",
        )
        self.check_reject(
            "ref_wrapper_still_rejected_with_owned_arg_before_lown5",
            """module main;
ref struct Wrap<ref T> {
    v: T;
}

struct BadOwned {
    w: Wrap<u32>;
}

fn main(): i32 { return 0; }
""",
            "E0207",
        )

    @unittest.skipUnless(
        L_OWN_5_ENABLED,
        "Requires L-OWN.5 instance-level contains_borrow() in src/checker.cpp + BufReader<ref R>",
    )
    def test_lown5_unified_bufreader_and_instance_borrowedness_part2(self):
        self.run_ok(
            "lown5_unified",
            """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;
import std::shared::Shared;
import std::string::String;

struct Wrap<ref T> {
    v: T;
}

struct OwnedHost {
    w: Wrap<u32>;
}

fn main(): i32 {
    let host = OwnedHost { w: Wrap<u32> { v: 42 } };
    let sh = Shared.new(Wrap<u32> { v: 7 });
    discard move sh;

    let raw: u8[3] = [97, 98, 10];
    var br = BufReader<SliceReader>.new(SliceReader.new(&raw[..]));
    var line = String.new();
    match br.read_line(&mut line) {
        ok(n) => { if (n != 3) { return 1; } },
        err(_) => { return 2; },
    }
    return if (host.w.v == 42) { 0 } else { 3 };
}
""",
        )
        self.check_reject(
            "lown5_borrowed_instance_still_rejected",
            """module main;
struct Wrap<ref T> {
    v: T;
}

struct BadHost {
    w: Wrap<&u32>;
}

fn main(): i32 { return 0; }
""",
            "E0207",
        )


if __name__ == "__main__":
    unittest.main()

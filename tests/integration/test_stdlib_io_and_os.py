"""Standard library bounded I/O, root/temp filesystem, process spawn, async file, text/time/path, and structured log redaction suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_bounded_io() -> list[tuple[str, type[unittest.TestCase]]]:
    """M1-S01 tests: std::io bounded readers, writers, strict collectors, and Stdin.read_line_limited."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    def _default_compiler() -> Path:
        if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
            return get_compiler()
        env_c = os.environ.get("AGNI_CLI")
        if env_c and Path(env_c).is_file():
            return Path(env_c).resolve()
        root = _AGNI_REPO_ROOT
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = root / build_dir / "bin" / exe
            if candidate.is_file():
                return candidate.resolve()
            candidate = root / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (root / "build-release" / "bin" / exe).resolve()


    REPO_ROOT = _AGNI_REPO_ROOT
    COMPILER = get_compiler()


    BOUNDED_TEST_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::io;
import std::io::BufRead;
import std::io::BufReader;
import std::io::BufWriter;
import std::io::ByteWriter;
import std::io::CopyLimitedError;
import std::io::ErrorKind;
import std::io::Flush;
import std::io::IoError;
import std::io::LimitedReader;
import std::io::LimitedWriter;
import std::io::Read;
import std::io::ReadRef;
import std::io::SliceReader;
import std::io::Write;
import std::memory::alloc_ref::AllocRef;
import std::memory::core::Heap;
import std::memory::testing::Counting;
import std::memory::testing::Failing;
import std::string::String;
import std::sync::AtomicShared;

fn kind_tag(k: ErrorKind): i32 {
    return match k {
        .limit_exceeded => 1,
        .invalid_data => 2,
        .invalid_input => 3,
        .out_of_memory => 4,
        .broken_pipe => 5,
        .write_zero => 6,
        .other => 7,
        .interrupted => 8,
        _ => 0,
    };
}

fn kind_eq(a: ErrorKind, b: ErrorKind): bool {
    return kind_tag(a) == kind_tag(b);
}

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

ref struct SpyReader: Read {
    data: Slice<u8>;
    pos: usize;
    max_chunk: usize;
    calls: usize;
    max_req: usize;
    interrupt_once: bool;
    fail_after: usize;
    fail_kind: ErrorKind;
    bogus_extra: bool;
}

fn SpyReader::new(data: Slice<u8>, max_chunk: usize): Self {
    return SpyReader {
        data: data,
        pos: 0,
        max_chunk: max_chunk,
        calls: 0,
        max_req: 0,
        interrupt_once: false,
        fail_after: 18446744073709551615,
        fail_kind: ErrorKind::broken_pipe,
        bogus_extra: false,
    };
}

mut fn SpyReader::Read.read(buf: SliceMut<u8>): usize fails IoError {
    self.calls += 1;
    if (buf.len() > self.max_req) {
        self.max_req = buf.len();
    }
    if (self.bogus_extra) {
        return ok(buf.len() + 1);
    }
    if (self.interrupt_once) {
        self.interrupt_once = false;
        return err(IoError { kind: ErrorKind::interrupted, code: 0 });
    }
    if (self.pos >= self.fail_after) {
        return err(IoError { kind: self.fail_kind, code: 0 });
    }
    if (self.pos >= self.data.len() || buf.len() == 0) {
        return ok(0);
    }
    var n = buf.len();
    let rem = self.data.len() - self.pos;
    if (rem < n) {
        n = rem;
    }
    if (self.max_chunk > 0 && n > self.max_chunk) {
        n = self.max_chunk;
    }
    var i: usize = 0;
    while (i < n) {
        buf[i] = self.data[self.pos + i];
        i += 1;
    }
    self.pos += n;
    return ok(n);
}

struct SpyWriter: Write, Flush {
    out: ArrayList<u8>;
    max_chunk: usize;
    calls: usize;
    flushes: usize;
    fail_after: usize;
    fail_kind: ErrorKind;
    interrupt_once: bool;
    return_zero: bool;
    bogus_extra: bool;
}

fn SpyWriter::new(max_chunk: usize): Self {
    return SpyWriter {
        out: ArrayList<u8>::new(),
        max_chunk: max_chunk,
        calls: 0,
        flushes: 0,
        fail_after: 18446744073709551615,
        fail_kind: ErrorKind::broken_pipe,
        interrupt_once: false,
        return_zero: false,
        bogus_extra: false,
    };
}

mut fn SpyWriter::Write.write(bytes: Slice<u8>): usize fails IoError {
    self.calls += 1;
    if (self.bogus_extra) {
        return ok(bytes.len() + 1);
    }
    if (self.interrupt_once) {
        self.interrupt_once = false;
        return err(IoError { kind: ErrorKind::interrupted, code: 0 });
    }
    if (self.return_zero) {
        return ok(0);
    }
    if (self.out.len() >= self.fail_after) {
        return err(IoError { kind: self.fail_kind, code: 0 });
    }
    var n = bytes.len();
    if (self.max_chunk > 0 && n > self.max_chunk) {
        n = self.max_chunk;
    }
    self.out.extend_from_slice(bytes[0..n]);
    return ok(n);
}

mut fn SpyWriter::Flush.flush() fails IoError {
    self.flushes += 1;
    return ok();
}

// Yields exact pre-specified chunks (for testing every UTF-8 split boundary).
ref struct ChunkedBufReader: BufRead {
    data: Slice<u8>;
    cuts: Slice<usize>;
    chunk_idx: usize;
    pos: usize;
    end: usize;
}

fn ChunkedBufReader::new(data: Slice<u8>, cuts: Slice<usize>): Self {
    return ChunkedBufReader {
        data: data,
        cuts: cuts,
        chunk_idx: 0,
        pos: 0,
        end: 0,
    };
}

mut fn ChunkedBufReader.fill_buf(): Slice<u8> fails IoError {
    if (self.pos >= self.end) {
        if (self.end >= self.data.len()) {
            return ok(self.data[self.data.len()..self.data.len()]);
        }
        self.pos = self.end;
        if (self.chunk_idx < self.cuts.len()) {
            let next_end = self.cuts[self.chunk_idx];
            self.chunk_idx += 1;
            self.end = if (next_end <= self.data.len()) { next_end } else { self.data.len() };
        } else {
            self.end = self.data.len();
        }
    }
    return ok(self.data[self.pos..self.end]);
}

mut fn ChunkedBufReader.consume(amt: usize) {
    let avail = self.end - self.pos;
    if (amt >= avail) {
        self.pos = self.end;
    } else {
        self.pos += amt;
    }
}

fn test_limited_reader(): i32 {
    // 1. max_bytes = 0 never calls inner.read
    var spy0 = SpyReader::new("abcdef".bytes(), 0);
    var lr0 = LimitedReader::new(spy0, 0);
    var buf: u8[16] = [0; 16];
    let n0 = match lr0.read(&mut buf) {
        ok(n) => n,
        err(_) => { return 1; },
    };
    if (n0 != 0 || lr0.remaining() != 0 || lr0.bytes_read() != 0 || lr0.limit() != 0) {
        return 2;
    }
    if (lr0.get_ref().calls != 0) {
        return 3;
    }

    // 2. Prefix take semantics + never requests > remaining()
    var lr = LimitedReader::new(SpyReader::new("0123456789".bytes(), 3), 5);
    let n1 = match lr.read(&mut buf) {
        ok(n) => n,
        err(_) => { return 4; },
    };
    if (n1 != 3 || lr.bytes_read() != 3 || lr.remaining() != 2 || lr.get_ref().max_req != 5) {
        return 5;
    }
    if (!bytes_eq(buf[0..3], "012".bytes())) {
        return 6;
    }
    let n2 = match lr.read(&mut buf[0..10]) {
        ok(n) => n,
        err(_) => { return 7; },
    };
    if (n2 != 2 || lr.bytes_read() != 5 || lr.remaining() != 0) {
        return 8;
    }
    if (!bytes_eq(buf[0..2], "34".bytes())) {
        return 9;
    }
    let calls_at_limit = lr.get_ref().calls;
    let n3 = match lr.read(&mut buf) {
        ok(n) => n,
        err(_) => { return 10; },
    };
    if (n3 != 0 || lr.get_ref().calls != calls_at_limit) {
        return 11;
    }

    // 3. set_limit raising and lowering below bytes_read
    lr.set_limit(8);
    if (lr.limit() != 8 || lr.remaining() != 3) {
        return 12;
    }
    let n4 = match lr.read(&mut buf) {
        ok(n) => n,
        err(_) => { return 13; },
    };
    if (n4 != 3 || lr.bytes_read() != 8 || lr.remaining() != 0) {
        return 14;
    }
    if (!bytes_eq(buf[0..3], "567".bytes())) {
        return 15;
    }
    lr.set_limit(2);
    if (lr.limit() != 2 || lr.remaining() != 0 || lr.bytes_read() != 8) {
        return 16;
    }
    let back = (move lr).into_inner();
    if (back.pos != 8) {
        return 17;
    }

    // 4. Borrowed ReadRef
    var raw_inner = SliceReader::new("hello!".bytes());
    var rref = ReadRef::new(&mut raw_inner);
    var lrr = LimitedReader::new(move rref, 4);
    var out = ArrayList<u8>::new();
    let got = match io::read_to_end(&mut lrr, &mut out) {
        ok(n) => n,
        err(_) => { return 18; },
    };
    if (got != 4 || !bytes_eq(out.as_slice(), "hell".bytes())) {
        return 19;
    }
    if (!bytes_eq(raw_inner.remaining(), "o!".bytes())) {
        return 20;
    }

    // 5. BufRead forwarding on LimitedReader<BufReader<SliceReader>>
    var lbr = LimitedReader::new(BufReader::with_capacity(4, SliceReader::new("abcdefgh".bytes())), 3);
    let fb1 = match lbr.fill_buf() {
        ok(s) => s,
        err(_) => { return 21; },
    };
    if (!bytes_eq(fb1, "abc".bytes())) {
        return 22;
    }
    lbr.consume(2);
    if (lbr.remaining() != 1 || lbr.bytes_read() != 2) {
        return 23;
    }
    let fb2 = match lbr.fill_buf() {
        ok(s) => s,
        err(_) => { return 24; },
    };
    if (!bytes_eq(fb2, "c".bytes())) {
        return 25;
    }
    lbr.consume(5); // clamped to remaining() == 1
    if (lbr.remaining() != 0 || lbr.bytes_read() != 3) {
        return 26;
    }
    let fb3 = match lbr.fill_buf() {
        ok(s) => s,
        err(_) => { return 27; },
    };
    if (fb3.len() != 0) {
        return 28;
    }
    var inner_br = (move lbr).into_inner();
    var rest = ArrayList<u8>::new();
    let rest_n = match io::read_to_end(&mut inner_br, &mut rest) {
        ok(n) => n,
        err(_) => { return 29; },
    };
    if (rest_n != 5 || !bytes_eq(rest.as_slice(), "defgh".bytes())) {
        return 30;
    }

    // 6. Misbehaving reader returning n > requested
    var bad_r = SpyReader::new("abc".bytes(), 0);
    bad_r.bogus_extra = true;
    var bad_lr = LimitedReader::new(bad_r, 5);
    match bad_lr.read(&mut buf[0..2]) {
        ok(_) => { return 31; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::other)) {
                return 32;
            }
        },
    }

    // 7. Error does not charge bytes_read
    var err_r = SpyReader::new("abc".bytes(), 0);
    err_r.interrupt_once = true;
    var err_lr = LimitedReader::new(err_r, 5);
    match err_lr.read(&mut buf[0..3]) {
        ok(_) => { return 33; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::interrupted) || err_lr.bytes_read() != 0 || err_lr.remaining() != 5) {
                return 34;
            }
        },
    }
    return 0;
}

fn test_limited_writer(): i32 {
    // 1. max_bytes = 0 allows empty write, rejects 1-byte write before forwarding
    var lw0 = LimitedWriter::new(SpyWriter::new(0), 0);
    match lw0.write("".bytes()) {
        ok(n) => { if (n != 0) { return 40; } },
        err(_) => { return 41; },
    }
    let calls_before = lw0.get_ref().calls;
    match lw0.write("a".bytes()) {
        ok(_) => { return 42; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || lw0.get_ref().calls != calls_before) {
                return 43;
            }
        },
    }

    // 2. Short writes charge only actual returned count
    var lw = LimitedWriter::new(SpyWriter::new(2), 5);
    let w1 = match lw.write("abcd".bytes()) {
        ok(n) => n,
        err(_) => { return 44; },
    };
    if (w1 != 2 || lw.bytes_written() != 2 || lw.remaining() != 3) {
        return 45;
    }
    // Single write of 4 > remaining 3 rejected before calling inner.write
    let calls_mid = lw.get_ref().calls;
    match lw.write("wxyz".bytes()) {
        ok(_) => { return 46; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || lw.get_ref().calls != calls_mid) {
                return 47;
            }
        },
    }
    let w2 = match lw.write("cde".bytes()) {
        ok(n) => n,
        err(_) => { return 48; },
    };
    if (w2 != 2 || lw.bytes_written() != 4 || lw.remaining() != 1) {
        return 49;
    }
    let w3 = match lw.write("e".bytes()) {
        ok(n) => n,
        err(_) => { return 50; },
    };
    if (w3 != 1 || lw.bytes_written() != 5 || lw.remaining() != 0) {
        return 51;
    }
    match lw.flush() {
        ok() => {},
        err(_) => { return 52; },
    }
    if (lw.get_ref().flushes != 1) {
        return 53;
    }
    let back_w = (move lw).into_inner();
    if (!bytes_eq(back_w.out.as_slice(), "abcde".bytes())) {
        return 54;
    }

    // 3. Misbehaving writer returning n > requested
    var bad_w = SpyWriter::new(0);
    bad_w.bogus_extra = true;
    var bad_lw = LimitedWriter::new(move bad_w, 10);
    match bad_lw.write("ab".bytes()) {
        ok(_) => { return 55; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::other) || bad_lw.bytes_written() != 0) {
                return 56;
            }
        },
    }

    // 4. Linear writer wrapping BufWriter<ByteWriter>
    var bw_lim = LimitedWriter::new(BufWriter::new(ByteWriter::new()), 5);
    var bw_ok = false;
    match bw_lim.write("hello".bytes()) {
        ok(n) => {
            bw_ok = n == 5;
        },
        err(_) => {
            bw_ok = false;
        },
    }
    let inner_bw = (move bw_lim).into_inner();
    match (move inner_bw).finish() {
        ok(final_bw) => {
            if (!bw_ok) {
                return 57;
            }
            if (!bytes_eq(final_bw.as_bytes(), "hello".bytes())) {
                return 60;
            }
        },
        err(fe) => {
            discard (move fe).abort();
            return 59;
        },
    }
    return 0;
}

fn test_read_to_end_limited(): i32 {
    // 1. max_bytes = 0
    var empty_r = SliceReader::new("".bytes());
    var out = ArrayList<u8>::new();
    match io::read_to_end_limited(&mut empty_r, &mut out, 0) {
        ok(n) => { if (n != 0 || out.len() != 0) { return 70; } },
        err(_) => { return 71; },
    }
    var one_r = SliceReader::new("x".bytes());
    out.extend_from_slice("PRE".bytes());
    match io::read_to_end_limited(&mut one_r, &mut out, 0) {
        ok(_) => { return 72; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(out.as_slice(), "PRE".bytes())) {
                return 73;
            }
        },
    }

    // 2. Boundaries N-1, N, N+1 with pre-existing out contents
    var r_ok1 = SliceReader::new("abcd".bytes());
    out.clear();
    out.extend_from_slice("KEEP:".bytes());
    match io::read_to_end_limited(&mut r_ok1, &mut out, 5) {
        ok(n) => {
            if (n != 4 || !bytes_eq(out.as_slice(), "KEEP:abcd".bytes())) {
                return 74;
            }
        },
        err(_) => { return 75; },
    }
    var r_ok2 = SliceReader::new("abcde".bytes());
    out.clear();
    out.extend_from_slice("KEEP:".bytes());
    match io::read_to_end_limited(&mut r_ok2, &mut out, 5) {
        ok(n) => {
            if (n != 5 || !bytes_eq(out.as_slice(), "KEEP:abcde".bytes())) {
                return 76;
            }
        },
        err(_) => { return 77; },
    }
    var r_over = SpyReader::new("abcdefghij".bytes(), 0);
    out.clear();
    out.extend_from_slice("KEEP:".bytes());
    match io::read_to_end_limited(&mut r_over, &mut out, 5) {
        ok(_) => { return 78; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(out.as_slice(), "KEEP:".bytes())) {
                return 79;
            }
            // Exact boundary probe: reads at most max_bytes + 1 = 6 bytes!
            if (r_over.pos != 6) {
                return 80;
            }
        },
    }

    // 3. Exact 8192-byte boundary (reads at most 8193 bytes)
    var big = ArrayList<u8>::new();
    var i: usize = 0;
    while (i < 8200) {
        big.push(0x41);
        i += 1;
    }
    var r_exact_chunk = SpyReader::new(big.as_slice(), 0);
    out.clear();
    match io::read_to_end_limited(&mut r_exact_chunk, &mut out, 8192) {
        ok(_) => { return 81; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || out.len() != 0 || r_exact_chunk.pos != 8193) {
                return 82;
            }
        },
    }

    // 4. Mid-stream interrupted retry + fatal read error restores out
    var r_retry = SpyReader::new("hello".bytes(), 2);
    r_retry.interrupt_once = true;
    out.clear();
    out.extend_from_slice("Z".bytes());
    match io::read_to_end_limited(&mut r_retry, &mut out, 10) {
        ok(n) => {
            if (n != 5 || !bytes_eq(out.as_slice(), "Zhello".bytes())) {
                return 83;
            }
        },
        err(_) => { return 84; },
    }
    var r_err = SpyReader::new("abcdef".bytes(), 2);
    r_err.fail_after = 2;
    r_err.fail_kind = ErrorKind::broken_pipe;
    out.clear();
    out.extend_from_slice("Z".bytes());
    match io::read_to_end_limited(&mut r_err, &mut out, 10) {
        ok(_) => { return 85; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::broken_pipe) || !bytes_eq(out.as_slice(), "Z".bytes())) {
                return 86;
            }
        },
    }

    // 5. Huge max_bytes (1 GiB) on 10-byte stream must NOT speculatively allocate!
    let counter = AtomicShared::new(Counting::new(Heap {}));
    var cout = ArrayList<u8>::using(AllocRef::shared(counter.clone()));
    var small_r = SliceReader::new("0123456789".bytes());
    let gig: usize = 1024 * 1024 * 1024;
    match io::read_to_end_limited(&mut small_r, &mut cout, gig) {
        ok(n) => {
            if (n != 10 || !bytes_eq(cout.as_slice(), "0123456789".bytes())) {
                return 87;
            }
        },
        err(_) => { return 88; },
    }
    if (counter.get().peak_bytes() >= 4096) {
        return 89;
    }

    // 6. Allocation failure via Failing restores out length & contents
    let fail_alloc = AtomicShared::new(Failing::new(Heap {}, 1));
    var fout = ArrayList<u8>::using(AllocRef::shared(fail_alloc.clone()));
    fout.extend_from_slice("OK".bytes()); // alloc #0
    var r_oom = SliceReader::new("0123456789abcdef".bytes());
    match io::read_to_end_limited(&mut r_oom, &mut fout, 100) {
        ok(_) => { return 90; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::out_of_memory) || !bytes_eq(fout.as_slice(), "OK".bytes())) {
                return 91;
            }
        },
    }
    return 0;
}

fn test_read_until_limited(): i32 {
    var out = ArrayList<u8>::new();

    // 1. max_bytes = 0
    var r0 = BufReader::with_capacity(4, SliceReader::new("".bytes()));
    match io::read_until_limited(&mut r0, 0x0A, &mut out, 0) {
        ok(n) => { if (n != 0) { return 100; } },
        err(_) => { return 101; },
    }
    var r0_nl = BufReader::with_capacity(4, SliceReader::new("\nabc".bytes()));
    out.extend_from_slice("P".bytes());
    match io::read_until_limited(&mut r0_nl, 0x0A, &mut out, 0) {
        ok(_) => { return 102; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(out.as_slice(), "P".bytes())) {
                return 103;
            }
        },
    }
    var rem0 = ArrayList<u8>::new();
    discard match io::read_to_end(&mut r0_nl, &mut rem0) { ok(n) => n, err(_) => { return 104; } };
    if (!bytes_eq(rem0.as_slice(), "\nabc".bytes())) {
        return 105;
    }

    // 2. Exact frame followed by second frame (unread bytes intact)
    var r_frames = BufReader::with_capacity(4, SliceReader::new("abc\nDEF\n".bytes()));
    out.clear();
    out.extend_from_slice(">".bytes());
    match io::read_until_limited(&mut r_frames, 0x0A, &mut out, 4) {
        ok(n) => {
            if (n != 4 || !bytes_eq(out.as_slice(), ">abc\n".bytes())) {
                return 106;
            }
        },
        err(_) => { return 107; },
    }
    out.clear();
    match io::read_until_limited(&mut r_frames, 0x0A, &mut out, 4) {
        ok(n) => {
            if (n != 4 || !bytes_eq(out.as_slice(), "DEF\n".bytes())) {
                return 108;
            }
        },
        err(_) => { return 109; },
    }

    // 3. EOF-terminated exact N and N+1
    var r_eof = BufReader::with_capacity(2, SliceReader::new("abcd".bytes()));
    out.clear();
    match io::read_until_limited(&mut r_eof, 0x0A, &mut out, 4) {
        ok(n) => {
            if (n != 4 || !bytes_eq(out.as_slice(), "abcd".bytes())) {
                return 110;
            }
        },
        err(_) => { return 111; },
    }
    var r_over = BufReader::with_capacity(2, SliceReader::new("abcdef\nNEXT".bytes()));
    out.clear();
    out.extend_from_slice("KEEP".bytes());
    match io::read_until_limited(&mut r_over, 0x0A, &mut out, 4) {
        ok(_) => { return 112; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(out.as_slice(), "KEEP".bytes())) {
                return 113;
            }
        },
    }
    // Did NOT skip past the delimiter into NEXT
    var left_over = ArrayList<u8>::new();
    discard match io::read_to_end(&mut r_over, &mut left_over) { ok(n) => n, err(_) => { return 114; } };
    if (left_over.len() < 4 || !bytes_eq(left_over.as_slice()[left_over.len() - 4..], "NEXT".bytes())) {
        return 115;
    }

    // 4. Allocation failure restores out
    let fail_alloc = AtomicShared::new(Failing::new(Heap {}, 1));
    var fout = ArrayList<u8>::using(AllocRef::shared(fail_alloc.clone()));
    fout.extend_from_slice("H".bytes()); // alloc #0
    var r_oom = BufReader::with_capacity(32, SliceReader::new("0123456789abcdef\n".bytes()));
    match io::read_until_limited(&mut r_oom, 0x0A, &mut fout, 100) {
        ok(_) => { return 116; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::out_of_memory) || !bytes_eq(fout.as_slice(), "H".bytes())) {
                return 117;
            }
        },
    }
    return 0;
}

fn check_utf8_split(data: Slice<u8>, cuts: Slice<usize>, expected: Slice<u8>, max_bytes: usize): bool {
    var r = ChunkedBufReader::new(data, cuts);
    var s = String::new();
    s.push_str("P:");
    match io::read_line_limited(&mut r, &mut s, max_bytes) {
        ok(n) => {
            if (n != data.len()) {
                return false;
            }
            if (!bytes_eq(s.as_bytes()[0..2], "P:".bytes())) {
                return false;
            }
            return bytes_eq(s.as_bytes()[2..], expected);
        },
        err(_) => {
            return false;
        },
    }
}

fn test_read_line_limited(): i32 {
    var s = String::new();

    // 1. Exact frame + second frame intact
    var r_frames = BufReader::with_capacity(3, SliceReader::new("hi\nbye\n".bytes()));
    s.push_str("0:");
    match io::read_line_limited(&mut r_frames, &mut s, 3) {
        ok(n) => {
            if (n != 3 || !bytes_eq(s.as_bytes(), "0:hi\n".bytes())) {
                return 120;
            }
        },
        err(_) => { return 121; },
    }
    s.clear();
    match io::read_line_limited(&mut r_frames, &mut s, 4) {
        ok(n) => {
            if (n != 4 || !bytes_eq(s.as_bytes(), "bye\n".bytes())) {
                return 122;
            }
        },
        err(_) => { return 123; },
    }

    // 2. max_bytes = 0
    var r0 = BufReader::with_capacity(4, SliceReader::new("".bytes()));
    s.clear();
    match io::read_line_limited(&mut r0, &mut s, 0) {
        ok(n) => { if (n != 0) { return 124; } },
        err(_) => { return 125; },
    }
    var r0_nl = BufReader::with_capacity(4, SliceReader::new("\n".bytes()));
    s.push_str("KEEP");
    match io::read_line_limited(&mut r0_nl, &mut s, 0) {
        ok(_) => { return 126; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(s.as_bytes(), "KEEP".bytes())) {
                return 127;
            }
        },
    }

    // 3. Every split boundary of 4-byte UTF-8 scalar U+1F600 (F0 9F 98 80) + '\n'
    let emoji_line: u8[5] = [0xF0, 0x9F, 0x98, 0x80, 0x0A];
    let c0: usize[0] = [];
    let c1: usize[1] = [1];
    let c2: usize[1] = [2];
    let c3: usize[1] = [3];
    let c4: usize[1] = [4];
    let c12: usize[2] = [1, 2];
    let c13: usize[2] = [1, 3];
    let c23: usize[2] = [2, 3];
    let c123: usize[3] = [1, 2, 3];
    let c1234: usize[4] = [1, 2, 3, 4];
    if (!check_utf8_split(&emoji_line, &c0, &emoji_line, 5)) { return 128; }
    if (!check_utf8_split(&emoji_line, &c1, &emoji_line, 5)) { return 129; }
    if (!check_utf8_split(&emoji_line, &c2, &emoji_line, 5)) { return 130; }
    if (!check_utf8_split(&emoji_line, &c3, &emoji_line, 5)) { return 131; }
    if (!check_utf8_split(&emoji_line, &c4, &emoji_line, 5)) { return 132; }
    if (!check_utf8_split(&emoji_line, &c12, &emoji_line, 5)) { return 133; }
    if (!check_utf8_split(&emoji_line, &c13, &emoji_line, 5)) { return 134; }
    if (!check_utf8_split(&emoji_line, &c23, &emoji_line, 5)) { return 135; }
    if (!check_utf8_split(&emoji_line, &c123, &emoji_line, 5)) { return 136; }
    if (!check_utf8_split(&emoji_line, &c1234, &emoji_line, 5)) { return 137; }

    // 4. Limit cutting mid-4-byte scalar returns limit_exceeded (NOT invalid_data)
    var r_mid = ChunkedBufReader::new(&emoji_line, &c1234);
    s.clear();
    s.push_str("OK");
    match io::read_line_limited(&mut r_mid, &mut s, 2) {
        ok(_) => { return 138; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(s.as_bytes(), "OK".bytes())) {
                return 139;
            }
        },
    }
    var r_mid4 = BufReader::with_capacity(2, SliceReader::new(&emoji_line));
    s.clear();
    s.push_str("OK");
    match io::read_line_limited(&mut r_mid4, &mut s, 4) {
        ok(_) => { return 140; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::limit_exceeded) || !bytes_eq(s.as_bytes(), "OK".bytes())) {
                return 141;
            }
        },
    }

    // 5. Truncated 4-byte scalar at EOF within max_bytes -> invalid_data
    let trunc_utf8: u8[3] = [0xF0, 0x9F, 0x98];
    var r_trunc = BufReader::with_capacity(2, SliceReader::new(&trunc_utf8));
    s.clear();
    s.push_str("SAFE");
    match io::read_line_limited(&mut r_trunc, &mut s, 10) {
        ok(_) => { return 142; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::invalid_data) || !bytes_eq(s.as_bytes(), "SAFE".bytes())) {
                return 143;
            }
        },
    }

    // 6. Invalid UTF-8 sequences restore out
    let bad_split: u8[3] = [0xF0, 0x9F, 0x0A];
    var r_bad1 = ChunkedBufReader::new(&bad_split, &c2);
    s.clear();
    s.push_str("SAFE");
    match io::read_line_limited(&mut r_bad1, &mut s, 10) {
        ok(_) => { return 144; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::invalid_data) || !bytes_eq(s.as_bytes(), "SAFE".bytes())) {
                return 145;
            }
        },
    }
    let bad_stray: u8[4] = [0x61, 0xFF, 0x62, 0x0A];
    var r_bad2 = BufReader::with_capacity(4, SliceReader::new(&bad_stray));
    s.clear();
    s.push_str("SAFE");
    match io::read_line_limited(&mut r_bad2, &mut s, 10) {
        ok(_) => { return 146; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::invalid_data) || !bytes_eq(s.as_bytes(), "SAFE".bytes())) {
                return 147;
            }
        },
    }

    // 7. Allocation failure via Failing restores out
    let fail_alloc = AtomicShared::new(Failing::new(Heap {}, 1));
    var fs = String::using(AllocRef::shared(fail_alloc.clone()));
    fs.push_str("HI"); // alloc #0
    var r_oom = BufReader::with_capacity(32, SliceReader::new("0123456789abcdef\n".bytes()));
    match io::read_line_limited(&mut r_oom, &mut fs, 100) {
        ok(_) => { return 148; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::out_of_memory) || !bytes_eq(fs.as_bytes(), "HI".bytes())) {
                return 149;
            }
        },
    }
    return 0;
}

fn test_copy_limited(): i32 {
    // 1. max_bytes = 0
    var r0 = SliceReader::new("".bytes());
    var w0 = SpyWriter::new(0);
    match io::copy_limited(&mut r0, &mut w0, 0) {
        ok(n) => { if (n != 0 || w0.calls != 0) { return 160; } },
        err(_) => { return 161; },
    }
    var r0_non = SliceReader::new("x".bytes());
    var w0_non = SpyWriter::new(0);
    match io::copy_limited(&mut r0_non, &mut w0_non, 0) {
        ok(_) => { return 162; },
        err(ce) => {
            if (!kind_eq(ce.error.kind, ErrorKind::limit_exceeded) || ce.bytes_copied != 0 || w0_non.calls != 0) {
                return 163;
            }
            if (ce.description().byte_len() == 0) {
                return 164;
            }
        },
    }

    // 2. N-1, N, N+1; never writes (max_bytes + 1)-th byte
    var r_exact = SliceReader::new("12345".bytes());
    var w_exact = SpyWriter::new(2);
    match io::copy_limited(&mut r_exact, &mut w_exact, 5) {
        ok(n) => {
            if (n != 5 || !bytes_eq(w_exact.out.as_slice(), "12345".bytes())) {
                return 165;
            }
        },
        err(_) => { return 166; },
    }
    var r_over = SliceReader::new("123456".bytes());
    var w_over = SpyWriter::new(2);
    match io::copy_limited(&mut r_over, &mut w_over, 5) {
        ok(_) => { return 167; },
        err(ce) => {
            if (!kind_eq(ce.error.kind, ErrorKind::limit_exceeded) || ce.bytes_copied != 5) {
                return 168;
            }
            if (!bytes_eq(w_over.out.as_slice(), "12345".bytes())) {
                return 169;
            }
        },
    }

    // 3. Mid-stream write error reports exact committed bytes_copied after short write
    var r_werr = SliceReader::new("0123456789".bytes());
    var w_err = SpyWriter::new(3);
    w_err.fail_after = 3;
    w_err.fail_kind = ErrorKind::broken_pipe;
    var small_buf: u8[8] = [0; 8];
    match io::copy_limited_with_buf(&mut r_werr, &mut w_err, &mut small_buf, 100) {
        ok(_) => { return 170; },
        err(ce) => {
            if (!kind_eq(ce.error.kind, ErrorKind::broken_pipe) || ce.bytes_copied != 3) {
                return 171;
            }
            if (!bytes_eq(w_err.out.as_slice(), "012".bytes())) {
                return 172;
            }
        },
    }

    // 4. Mid-stream read error reports exact committed bytes_copied
    var r_rerr = SpyReader::new("0123456789".bytes(), 4);
    r_rerr.fail_after = 4;
    r_rerr.fail_kind = ErrorKind::broken_pipe;
    var w_rerr = SpyWriter::new(0);
    match io::copy_limited(&mut r_rerr, &mut w_rerr, 100) {
        ok(_) => { return 173; },
        err(ce) => {
            if (!kind_eq(ce.error.kind, ErrorKind::broken_pipe) || ce.bytes_copied != 4) {
                return 174;
            }
        },
    }

    // 5. Empty scratch buffer fails invalid_input
    var r_eb = SliceReader::new("abc".bytes());
    var w_eb = SpyWriter::new(0);
    var empty_buf: u8[0] = [];
    match io::copy_limited_with_buf(&mut r_eb, &mut w_eb, &mut empty_buf, 10) {
        ok(_) => { return 175; },
        err(ce) => {
            if (!kind_eq(ce.error.kind, ErrorKind::invalid_input) || ce.bytes_copied != 0) {
                return 176;
            }
        },
    }

    // 6. write_zero and interrupted retry
    var r_intr = SpyReader::new("hello".bytes(), 2);
    r_intr.interrupt_once = true;
    var w_intr = SpyWriter::new(2);
    w_intr.interrupt_once = true;
    match io::copy_limited(&mut r_intr, &mut w_intr, 5) {
        ok(n) => {
            if (n != 5 || !bytes_eq(w_intr.out.as_slice(), "hello".bytes())) {
                return 177;
            }
        },
        err(_) => { return 178; },
    }
    var r_wz = SliceReader::new("abc".bytes());
    var w_wz = SpyWriter::new(0);
    w_wz.return_zero = true;
    match io::copy_limited(&mut r_wz, &mut w_wz, 5) {
        ok(_) => { return 179; },
        err(ce) => {
            if (!kind_eq(ce.error.kind, ErrorKind::write_zero) || ce.bytes_copied != 0) {
                return 180;
            }
        },
    }
    return 0;
}

fn main(): i32 {
    var rc = test_limited_reader();
    if (rc != 0) { return rc; }
    rc = test_limited_writer();
    if (rc != 0) { return rc; }
    rc = test_read_to_end_limited();
    if (rc != 0) { return rc; }
    rc = test_read_until_limited();
    if (rc != 0) { return rc; }
    rc = test_read_line_limited();
    if (rc != 0) { return rc; }
    rc = test_copy_limited();
    if (rc != 0) { return rc; }
    return 0;
}
"""


    STDIN_TEST_SOURCE = r"""module main;

import std::io::ErrorKind;
import std::io::stdin;
import std::string::String;

fn main(): i32 {
    var s = String::new();
    s.push_str("PRE:");
    var si = stdin();
    // Mode selected by first byte? Use separate small checks via args-free protocol:
    // Case determined by running with different inputs.
    // Read line 1 with max_bytes = 5.
    match si.read_line_limited(&mut s, 5) {
        ok(n) => {
            if (n == 0) {
                return 10; // EOF
            }
            if (s.as_bytes()[0..4].len() != 4) {
                return 11;
            }
            if (s.view() == "PRE:abcd\n") {
                // Read line 2 to verify nothing past line 1 was consumed
                var s2 = String::new();
                match si.read_line_limited(&mut s2, 5) {
                    ok(n2) => {
                        if (n2 == 3 && s2.view() == "xy\n") {
                            return 0;
                        }
                        return 12;
                    },
                    err(_) => { return 13; },
                }
            }
            return 14;
        },
        err(e) => {
            if (s.view() != "PRE:") {
                return 20;
            }
            return match e.kind {
                .limit_exceeded => 2,
                .invalid_data => 3,
                _ => 21,
            };
        },
    }
}
"""


    class M1S01BoundedIoTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="m1_s01-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def _build(self, name: str, source: str, mode: str) -> Path:
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            exe = self.root / (f"{name}_{mode}.exe" if os.name == "nt" else f"{name}_{mode}")
            flags = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / f"cache-{mode}")]
            if mode == "release":
                flags.append("--release")
            res = subprocess.run(
                [str(COMPILER), *flags],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (name, mode, res.stdout, res.stderr))
            return exe

        def test_bounded_io_layer_purity(self):
            bounded = (REPO_ROOT / "stdlib" / "std" / "io" / "bounded.agni").read_text(encoding="utf-8")
            for forbidden in ("import std::net", "import std::fs", "import std::time"):
                self.assertNotIn(forbidden, bounded)

        def test_bounded_adapters_and_collectors(self):
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    exe = self._build("bounded_io", BOUNDED_TEST_SOURCE, mode)
                    run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                    self.assertEqual(run.returncode, 0, (mode, run.returncode, run.stdout, run.stderr))

        def test_stdin_read_line_limited(self):
            exe = self._build("stdin_limited", STDIN_TEST_SOURCE, "debug")
            cases = [
                (b"abcd\nxy\n", 0),      # exact fit + line 2 intact
                (b"", 10),               # EOF
                (b"abcdef\n", 2),        # limit_exceeded, out preserved
                (b"\xff\xfe\n", 3),      # invalid_data, out preserved
            ]
            for payload, expected_rc in cases:
                with self.subTest(payload=payload):
                    run = subprocess.run(
                        [str(exe)],
                        input=payload,
                        cwd=self.root,
                        capture_output=True,
                        timeout=30,
                    )
                    self.assertEqual(run.returncode, expected_rc, (payload, run.returncode, run.stdout, run.stderr))

    return [("M1S01BoundedIoTests", M1S01BoundedIoTests)]


def _section_root_temp_fs() -> list[tuple[str, type[unittest.TestCase]]]:
    """M1-S02 tests: fs::Root, strict relative validation, safe TempFile/TempDir, atomic durability, and fs::read_file_limited."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    def _default_compiler() -> Path:
        if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
            return get_compiler()
        env_c = os.environ.get("AGNI_CLI")
        if env_c and Path(env_c).is_file():
            return Path(env_c).resolve()
        root = _AGNI_REPO_ROOT
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = root / build_dir / "bin" / exe
            if candidate.is_file():
                return candidate.resolve()
            candidate = root / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (root / "build-release" / "bin" / exe).resolve()


    REPO_ROOT = _AGNI_REPO_ROOT
    COMPILER = get_compiler()


    MAIN_TEST_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::env;
import std::fs;
import std::fs::AtomicWriteError;
import std::fs::DirEntry;
import std::fs::File;
import std::fs::LinkPolicy;
import std::fs::OpenOptions;
import std::fs::Root;
import std::fs::RootOptions;
import std::fs::TempDir;
import std::fs::TempFile;
import std::fs::root as fs_root;
import std::fs::temp as fs_temp;
import std::io;
import std::io::ErrorKind;
import std::io::IoError;
import std::io::SeekFrom;
import std::memory::alloc_ref::AllocRef;
import std::path::Path;
import std::string::String;
import std::string::StringView;

fn kind_tag(k: ErrorKind): i32 {
    return match k {
        .permission_denied => 1,
        .not_found => 2,
        .unsupported => 3,
        .already_exists => 4,
        .limit_exceeded => 5,
        .is_a_directory => 6,
        .not_a_directory => 7,
        .invalid_data => 8,
        .invalid_input => 9,
        _ => 99,
    };
}

fn is_kind(e: IoError, expected: ErrorKind): bool {
    return kind_tag(e.kind) == kind_tag(expected);
}

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    for (i in 0..a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

fn check(cond: bool, code: i32) {
    if (!cond) {
        match io::println($"FAIL code={code}") { ok() => {}, err(_) => {} }
        assert(false, "M1-S02 test failure");
    }
}

fn assert_denied_open_file(root: &Root, rel: StringView, code: i32) {
    match root.open_file(rel) {
        ok(_f) => check(false, code),
        err(e) => {
            check(is_kind(e, ErrorKind::permission_denied), code);
            check(e.code == 0, code + 1000);
        },
    }
}

fn assert_denied_create_new(root: &Root, rel: StringView, code: i32) {
    match root.create_new(rel) {
        ok(_f) => check(false, code),
        err(e) => {
            check(is_kind(e, ErrorKind::permission_denied), code);
            check(e.code == 0, code + 1000);
        },
    }
}

fn assert_denied_persist(root: &Root, rel: StringView, code: i32) {
    let tf = match root.temp_file() {
        ok(t) => move t,
        err(_e) => {
            check(false, code);
            return;
        },
    };
    match (move tf).persist(rel, false) {
        ok(_f) => check(false, code),
        err(e) => {
            check(is_kind(e, ErrorKind::permission_denied), code);
            check(e.code == 0, code + 1000);
        },
    }
}

fn make_nul_str(): String {
    var b = ArrayList<u8>::new();
    b.extend_from_slice("foo".bytes());
    b.push(0);
    b.extend_from_slice("bar".bytes());
    return match String::from_utf8(move b) {
        ok(s) => s,
        err(_e) => String::from(""),
    };
}

fn run_tests(base_dir: StringView, link_file_name: StringView, link_dir_name: StringView, has_links: bool, link_dir_abs: StringView): i32 {
    // Verify re-exports through std::fs::root and std::fs::temp match std::fs.
    let _check_opts = RootOptions::new().with_link_policy(LinkPolicy::deny_links);
    check(_check_opts.link_policy == LinkPolicy::deny_links, 1);

    let root = match Root::open(base_dir) {
        ok(r) => move r,
        err(_e) => {
            return 2;
        },
    };
    check(root.link_policy() == LinkPolicy::deny_links, 3);

    // 1. Strict relative path validation (before any OS call -> permission_denied, code == 0).
    assert_denied_open_file(&root, "", 10);
    assert_denied_open_file(&root, "..", 11);
    assert_denied_open_file(&root, "../outside.txt", 12);
    assert_denied_open_file(&root, "a/../b", 13);
    assert_denied_open_file(&root, "a\\..\\b", 14);
    assert_denied_open_file(&root, "/etc/passwd", 15);
    assert_denied_open_file(&root, "\\windows\\system32", 16);
    assert_denied_open_file(&root, "C:\\Windows\\win.ini", 17);
    assert_denied_open_file(&root, "C:relative.txt", 18);
    assert_denied_open_file(&root, "\\\\?\\C:\\foo", 19);
    assert_denied_open_file(&root, "\\\\.\\pipe\\foo", 20);
    assert_denied_open_file(&root, ".", 21);
    assert_denied_open_file(&root, "sub/.", 22);
    let nul_path = make_nul_str();
    assert_denied_open_file(&root, nul_path.view(), 23);
    assert_denied_create_new(&root, "trailing/", 24);
    assert_denied_create_new(&root, "trailing\\", 25);

    // Distinct missing target -> not_found (NOT permission_denied).
    match root.open_file("definitely_missing.txt") {
        ok(_f) => { return 30; },
        err(e) => check(is_kind(e, ErrorKind::not_found), 31),
    }

    // 2. Basic Root directory & file operations.
    match root.create_dir("sub") {
        ok() => {},
        err(_e) => { return 40; },
    }
    match root.create_dir("sub/deep") {
        ok() => {},
        err(_e) => { return 41; },
    }
    {
        var f = match root.create_new("sub/deep/hello.txt") {
            ok(x) => move x,
            err(_e) => { return 42; },
        };
        match io::write_all(&mut f, "hello world".bytes()) {
            ok() => {},
            err(_e) => { return 43; },
        }
    }
    // create_new collision -> already_exists.
    match root.create_new("sub/deep/hello.txt") {
        ok(_f) => { return 44; },
        err(e) => check(is_kind(e, ErrorKind::already_exists), 45),
    }

    // open_dir narrowing & policy widening refusal.
    let sub_root = match root.open_dir("sub") {
        ok(r) => move r,
        err(_e) => { return 46; },
    };
    match sub_root.open_dir_with("deep", RootOptions::new().with_link_policy(LinkPolicy::allow_in_root_links)) {
        ok(_r) => { return 47; },
        err(e) => check(is_kind(e, ErrorKind::permission_denied), 48),
    }
    let data = match sub_root.read_file_limited("deep/hello.txt", 11) {
        ok(d) => move d,
        err(_e) => { return 49; },
    };
    check(bytes_eq(data.as_slice(), "hello world".bytes()), 50);

    // Narrowed root still denies escapes.
    assert_denied_open_file(&sub_root, "../sub/deep/hello.txt", 51);
    assert_denied_open_file(&sub_root, "..", 52);

    // open_file_with (append + truncate).
    var app_opts = OpenOptions::new();
    app_opts.read = true;
    app_opts.append = true;
    {
        var af = match sub_root.open_file_with("deep/hello.txt", app_opts) {
            ok(x) => move x,
            err(_e) => { return 53; },
        };
        match io::write_all(&mut af, "!".bytes()) {
            ok() => {},
            err(_e) => { return 54; },
        }
    }
    let appended = match sub_root.read_file_limited("deep/hello.txt", 12) {
        ok(d) => move d,
        err(_e) => { return 55; },
    };
    check(bytes_eq(appended.as_slice(), "hello world!".bytes()), 56);

    // metadata & read_dir (including root dot `.`).
    let meta = match root.metadata("sub/deep/hello.txt") {
        ok(m) => m,
        err(_e) => { return 57; },
    };
    check(meta.is_file() && meta.size == 12, 58);
    let root_meta = match root.metadata(".") {
        ok(m) => m,
        err(_e) => { return 59; },
    };
    check(root_meta.is_dir(), 60);
    let entries = match root.read_dir("sub/deep") {
        ok(es) => move es,
        err(_e) => { return 61; },
    };
    check(entries.len() == 1, 62);
    check(bytes_eq(entries[0].name.as_bytes(), "hello.txt".bytes()), 63);
    let root_entries = match root.read_dir(".") {
        ok(es) => move es,
        err(_e) => { return 64; },
    };
    check(root_entries.len() >= 1, 65);
    let root_entries_2 = match root.read_dir(".") {
        ok(es) => move es,
        err(_e) => { return 64; },
    };
    check(root_entries_2.len() == root_entries.len(), 65);

    // open_dir on a file -> not_a_directory.
    match root.open_dir("sub/deep/hello.txt") {
        ok(_r) => { return 66; },
        err(e) => check(is_kind(e, ErrorKind::not_a_directory), 67),
    }
    // open_file on a directory -> is_a_directory.
    match root.open_file("sub") {
        ok(_f) => { return 68; },
        err(e) => check(is_kind(e, ErrorKind::is_a_directory), 69),
    }
    // remove_file on a directory -> is_a_directory.
    match root.remove_file("sub") {
        ok() => { return 70; },
        err(e) => check(is_kind(e, ErrorKind::is_a_directory), 71),
    }

    // rename & remove_file within root.
    match root.rename("sub/deep/hello.txt", "sub/renamed.txt") {
        ok() => {},
        err(_e) => { return 72; },
    }
    match root.open_file("sub/deep/hello.txt") {
        ok(_f) => { return 73; },
        err(e) => check(is_kind(e, ErrorKind::not_found), 74),
    }
    match root.open_file("sub/renamed.txt") {
        ok(_f) => {},
        err(_e) => { return 75; },
    }

    // 3. read_file_limited boundaries (0, N-1, N, N+1) on fs & Root.
    match root.write_atomic("exact.txt", "0123456789".bytes()) {
        ok() => {},
        err(_e) => { return 80; },
    }
    match root.write_atomic("empty.txt", "".bytes()) {
        ok() => {},
        err(_e) => { return 81; },
    }
    let full_path = Path::from(base_dir).view().join("exact.txt");
    let empty_path = Path::from(base_dir).view().join("empty.txt");
    // 0-byte file with max_bytes=0 -> ok.
    let e0 = match fs::read_file_limited(empty_path.view(), 0) {
        ok(b) => move b,
        err(_e) => { return 82; },
    };
    check(e0.len() == 0, 83);
    // 10-byte file with max_bytes=0 -> limit_exceeded.
    match fs::read_file_limited(full_path.view(), 0) {
        ok(_b) => { return 84; },
        err(e) => check(is_kind(e, ErrorKind::limit_exceeded), 85),
    }
    // N-1 (9) -> limit_exceeded.
    match fs::read_file_limited(full_path.view(), 9) {
        ok(_b) => { return 86; },
        err(e) => check(is_kind(e, ErrorKind::limit_exceeded), 87),
    }
    // N (10) -> ok.
    let b10 = match fs::read_file_limited_in(full_path.view(), 10, AllocRef::heap()) {
        ok(b) => move b,
        err(_e) => { return 88; },
    };
    check(bytes_eq(b10.as_slice(), "0123456789".bytes()), 89);
    // N+1 (11) -> ok.
    let s11 = match fs::read_to_string_limited(full_path.view(), 11) {
        ok(s) => move s,
        err(_e) => { return 90; },
    };
    check(bytes_eq(s11.as_bytes(), "0123456789".bytes()), 91);
    // Root.read_file_limited N-1 -> limit_exceeded.
    match root.read_file_limited("exact.txt", 9) {
        ok(_b) => { return 92; },
        err(e) => check(is_kind(e, ErrorKind::limit_exceeded), 93),
    }

    // 4. write_atomic & write_atomic_durable.
    match root.write_atomic("exact.txt", "replaced!".bytes()) {
        ok() => {},
        err(_e) => { return 100; },
    }
    let rep = match root.read_file_limited("exact.txt", 32) {
        ok(b) => move b,
        err(_e) => { return 101; },
    };
    check(bytes_eq(rep.as_slice(), "replaced!".bytes()), 102);

    match root.write_atomic_durable("durable.txt", "durable-payload".bytes()) {
        ok() => {},
        err(_ae) => { return 103; },
    }
    let dur = match root.read_file_limited("durable.txt", 32) {
        ok(b) => move b,
        err(_e) => { return 104; },
    };
    check(bytes_eq(dur.as_slice(), "durable-payload".bytes()), 105);

    // Replace existing durable file.
    match root.write_atomic_durable("durable.txt", "durable-v2".bytes()) {
        ok() => {},
        err(_ae) => { return 106; },
    }
    let dur2 = match root.read_file_limited("durable.txt", 32) {
        ok(b) => move b,
        err(_e) => { return 107; },
    };
    check(bytes_eq(dur2.as_slice(), "durable-v2".bytes()), 108);

    // 5. Symlink / junction rejection under deny_links.
    if (has_links) {
        if (link_file_name.byte_len() > 0) {
            assert_denied_open_file(&root, link_file_name, 110);
            match root.metadata(link_file_name) {
                ok(_m) => { return 111; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 112),
            }
            match root.write_atomic(link_file_name, "nope".bytes()) {
                ok() => { return 113; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 114),
            }
            match root.remove_file(link_file_name) {
                ok() => { return 115; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 116),
            }
        }
        if (link_dir_name.byte_len() > 0) {
            match root.open_dir(link_dir_name) {
                ok(_r) => { return 117; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 118),
            }
            let through_link = Path::from(link_dir_name).view().join("secret.txt");
            match root.open_file(through_link.view()) {
                ok(_f) => { return 119; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 120),
            }
            // Opening a symlink/junction directly as Root fails permission_denied.
            match Root::open(link_dir_abs) {
                ok(_r) => { return 121; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 122),
            }
        }
    }

    // 6. TempFile: creation, drop cleanup, explicit close, persist(replace=false/true), persist_durable, escape refusal.
    let before_tf = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 130; },
    };
    {
        var dropped_tf = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 131; },
        };
        match io::write_all(dropped_tf.file_mut(), "ephemeral".bytes()) {
            ok() => {},
            err(_e) => { return 132; },
        }
    }
    let after_drop = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 133; },
    };
    check(after_drop == before_tf, 134);

    // Explicit close.
    let closed_tf = match root.temp_file() {
        ok(t) => move t,
        err(_e) => { return 135; },
    };
    match (move closed_tf).close() {
        ok() => {},
        err(_e) => { return 136; },
    }
    let after_close = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 137; },
    };
    check(after_close == before_tf, 138);

    // Escape refusal on persist.
    assert_denied_persist(&root, "../escape.txt", 139);
    assert_denied_persist(&root, "/abs_escape.txt", 140);
    assert_denied_persist(&root, "C:\\abs_escape.txt", 141);
    assert_denied_persist(&root, "", 142);

    // persist(replace=false) succeeds when absent.
    {
        var tf1 = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 143; },
        };
        match io::write_all(tf1.file_mut(), "first".bytes()) {
            ok() => {},
            err(_e) => { return 144; },
        }
        var pf1 = match (move tf1).persist("sub/persisted.txt", false) {
            ok(f) => move f,
            err(_e) => { return 145; },
        };
        match pf1.seek(SeekFrom::start { offset: 0 }) {
            ok(_p) => {},
            err(_e) => { return 146; },
        }
        var pbuf = ArrayList<u8>::new();
        match io::read_to_end(&mut pf1, &mut pbuf) {
            ok(_n) => {},
            err(_e) => { return 147; },
        }
        check(bytes_eq(pbuf.as_slice(), "first".bytes()), 148);
    }

    // persist(replace=false) fails already_exists when target exists and preserves old content.
    {
        var tf2 = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 149; },
        };
        match io::write_all(tf2.file_mut(), "collision".bytes()) {
            ok() => {},
            err(_e) => { return 150; },
        }
        match (move tf2).persist("sub/persisted.txt", false) {
            ok(_f) => { return 151; },
            err(e) => check(is_kind(e, ErrorKind::already_exists), 152),
        }
        let still_first = match root.read_file_limited("sub/persisted.txt", 32) {
            ok(b) => move b,
            err(_e) => { return 153; },
        };
        check(bytes_eq(still_first.as_slice(), "first".bytes()), 154);
    }

    // persist(replace=true) replaces target atomically.
    {
        var tf3 = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 155; },
        };
        match io::write_all(tf3.file_mut(), "second".bytes()) {
            ok() => {},
            err(_e) => { return 156; },
        }
        let _pf3 = match (move tf3).persist("sub/persisted.txt", true) {
            ok(f) => move f,
            err(_e) => { return 157; },
        };
        let now_second = match root.read_file_limited("sub/persisted.txt", 32) {
            ok(b) => move b,
            err(_e) => { return 158; },
        };
        check(bytes_eq(now_second.as_slice(), "second".bytes()), 159);
    }

    // persist_durable(replace=true).
    {
        var tf4 = match fs_temp::TempFile::new_in(&root) {
            ok(t) => move t,
            err(_e) => { return 160; },
        };
        match io::write_all(tf4.file_mut(), "third-durable".bytes()) {
            ok() => {},
            err(_e) => { return 161; },
        }
        let _pf4 = match (move tf4).persist_durable("sub/persisted.txt", true) {
            ok(f) => move f,
            err(_ae) => { return 162; },
        };
        let now_third = match root.read_file_limited("sub/persisted.txt", 32) {
            ok(b) => move b,
            err(_e) => { return 163; },
        };
        check(bytes_eq(now_third.as_slice(), "third-durable".bytes()), 164);
    }

    // Ambient TempFile::new() smoke.
    let amb_tf = match TempFile::new() {
        ok(t) => move t,
        err(_e) => { return 165; },
    };
    match (move amb_tf).close() {
        ok() => {},
        err(_e) => { return 166; },
    }

    // 7. TempDir: creation, nested write, open_root, close, drop cleanup.
    let before_td = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 170; },
    };
    {
        let td = match root.temp_dir() {
            ok(d) => move d,
            err(_e) => { return 171; },
        };
        check(td.path().as_bytes().len() > 0, 172);
        match td.as_root().create_dir("nested") {
            ok() => {},
            err(_e) => { return 173; },
        }
        match td.as_root().write_atomic("nested/item.txt", "inside".bytes()) {
            ok() => {},
            err(_e) => { return 174; },
        }
        let dup_r = match td.open_root() {
            ok(r) => move r,
            err(_e) => { return 175; },
        };
        let inside = match dup_r.read_file_limited("nested/item.txt", 16) {
            ok(b) => move b,
            err(_e) => { return 176; },
        };
        check(bytes_eq(inside.as_slice(), "inside".bytes()), 177);
    }
    let after_td_drop = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 178; },
    };
    check(after_td_drop == before_td, 179);

    // Explicit TempDir.close() via std::fs::temp re-export.
    let td2 = match fs_temp::TempDir::new_in(&root) {
        ok(d) => move d,
        err(_e) => { return 180; },
    };
    match td2.as_root().write_atomic("leaf.txt", "bye".bytes()) {
        ok() => {},
        err(_e) => { return 181; },
    }
    match (move td2).close() {
        ok() => {},
        err(_e) => { return 182; },
    }
    let after_td_close = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 183; },
    };
    check(after_td_close == before_td, 184);

    // Ambient TempDir::new() smoke.
    let amb_td = match TempDir::new() {
        ok(d) => move d,
        err(_e) => { return 185; },
    };
    match (move amb_td).close() {
        ok() => {},
        err(_e) => { return 186; },
    }

    // Verify no stale temp files remain in root.
    let final_entries = match root.read_dir(".") {
        ok(es) => move es,
        err(_e) => { return 190; },
    };
    for (i in 0..final_entries.len()) {
        let nb = final_entries[i].name.as_bytes();
        check(
            !(nb.len() >= 10 && bytes_eq(nb[0..10], ".agni-tmp-".bytes())),
            191
        );
        check(
            !(nb.len() >= 10 && bytes_eq(nb[0..10], ".agni-dir-".bytes())),
            192
        );
    }

    // Verify AtomicWriteError & fs_root::Root re-export types are usable directly.
    let _ae = AtomicWriteError {
        error: IoError { kind: ErrorKind::other, code: 0 },
        replaced: true,
    };
    check(_ae.replaced, 193);
    let _r2 = match fs_root::Root::open(base_dir) {
        ok(r) => move r,
        err(_e) => { return 194; },
    };
    check(_r2.link_policy() == LinkPolicy::deny_links, 195);

    return 0;
}

fn sv_from_bytes(b: Slice<u8>): StringView {
    /// SAFETY(test): test harness passes valid UTF-8 CLI arguments.
    unsafe {
        return StringView::from_utf8_unchecked(b);
    }
}

fn main(): i32 {
    let args = env::args();
    if (args.len() < 5) {
        return 250;
    }
    let base_dir = args[1].as_bytes();
    let link_file = args[2].as_bytes();
    let link_dir = args[3].as_bytes();
    let has_links = bytes_eq(args[4].as_bytes(), "1".bytes());
    let link_dir_abs = if (args.len() >= 6) {
        args[5].as_bytes()
    } else {
        "".bytes()
    };
    return run_tests(
        sv_from_bytes(base_dir),
        sv_from_bytes(link_file),
        sv_from_bytes(link_dir),
        has_links,
        sv_from_bytes(link_dir_abs)
    );
}
"""


    def _create_windows_junction(link_path: Path, target_path: Path) -> bool:
        proc = subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(link_path), str(target_path)],
            capture_output=True,
            text=True,
        )
        return proc.returncode == 0 and link_path.exists()


    class TestM1S02RootTemp(unittest.TestCase):
        def _build_and_run(self, source: str, run_args: list[str]) -> subprocess.CompletedProcess[str]:
            with tempfile.TemporaryDirectory(prefix="agni_m1_s02_build_") as tmp:
                tmp_path = Path(tmp)
                src = tmp_path / "main.agni"
                exe = tmp_path / ("main.exe" if os.name == "nt" else "main")
                src.write_text(source, encoding="utf-8")
                build = subprocess.run(
                    [str(COMPILER), "build", str(src), "-o", str(exe), "--no-daemon"],
                    cwd=str(REPO_ROOT),
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(
                    build.returncode,
                    0,
                    f"build failed:\nstdout:\n{build.stdout}\nstderr:\n{build.stderr}",
                )
                return subprocess.run(
                    [str(exe), *run_args],
                    cwd=str(REPO_ROOT),
                    capture_output=True,
                    text=True,
                    timeout=30,
                )

        def test_root_temp_limited_and_links(self) -> None:
            with tempfile.TemporaryDirectory(prefix="agni_m1_s02_root_") as root_tmp, tempfile.TemporaryDirectory(
                prefix="agni_m1_s02_outside_"
            ) as outside_tmp:
                root_path = Path(root_tmp)
                outside_path = Path(outside_tmp)
                secret_file = outside_path / "secret.txt"
                secret_file.write_text("TOP_SECRET", encoding="utf-8")

                link_file_name = ""
                link_dir_name = ""
                link_dir_abs = ""
                has_links = "0"

                link_file_path = root_path / "link_secret.txt"
                try:
                    os.symlink(str(secret_file), str(link_file_path))
                    link_file_name = "link_secret.txt"
                    has_links = "1"
                except OSError:
                    link_file_name = ""

                link_dir_path = root_path / "link_outside"
                try:
                    os.symlink(str(outside_path), str(link_dir_path), target_is_directory=True)
                    link_dir_name = "link_outside"
                    link_dir_abs = str(link_dir_path)
                    has_links = "1"
                except OSError:
                    if os.name == "nt" and _create_windows_junction(link_dir_path, outside_path):
                        link_dir_name = "link_outside"
                        link_dir_abs = str(link_dir_path)
                        has_links = "1"

                proc = self._build_and_run(
                    MAIN_TEST_SOURCE,
                    [str(root_path), link_file_name, link_dir_name, has_links, link_dir_abs],
                )
                self.assertEqual(
                    proc.returncode,
                    0,
                    f"test binary failed (rc={proc.returncode}):\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
                )
                # Confirm outside secret file was NEVER modified or deleted.
                self.assertTrue(secret_file.is_file())
                self.assertEqual(secret_file.read_text(encoding="utf-8"), "TOP_SECRET")
                self.assertEqual((root_path / "sub" / "persisted.txt").read_text(encoding="utf-8"), "third-durable")
                self.assertEqual((root_path / "durable.txt").read_text(encoding="utf-8"), "durable-v2")

        def test_no_temp_path_only_api(self) -> None:
            temp_agni = (REPO_ROOT / "stdlib" / "std" / "fs" / "temp.agni").read_text(encoding="utf-8")
            root_agni = (REPO_ROOT / "stdlib" / "std" / "fs" / "root.agni").read_text(encoding="utf-8")
            root_code_lines = "\n".join(
                line for line in root_agni.splitlines() if not line.lstrip().startswith("//")
            )
            self.assertNotIn("pub fn temp_path", temp_agni)
            self.assertNotIn("pub fn temp_path", root_code_lines)
            self.assertNotIn("pub fn make_temp_name", root_code_lines)
            self.assertNotIn("GetFinalPathNameByHandleW", root_code_lines)

    return [("TestM1S02RootTemp", TestM1S02RootTemp)]


def _section_process_async_file() -> list[tuple[str, type[unittest.TestCase]]]:
    """M3-S12 Bounded Subprocess Capture, Resource Limits / Job Objects, and AsyncFile tests:
- std::process::{CaptureLimits, CapturedOutput, OverflowPolicy, ResourceLimits}
- Command.output_with / Child.wait_with_output_limited (concurrent >64 KiB stdout+stderr,
  .terminate -> limit_exceeded, .drain_and_truncate -> exact totals & truncation flags,
  max_total_bytes cap, Context timeout -> timed_out, CancelSource -> cancelled)
- Command.with_resource_limits (Windows Job Objects: kill_on_drop, max_memory_bytes,
  max_active_processes; fail-closed .unsupported before spawn for unsupported limits)
- std::fs::async_file::{AsyncFile, OpenFileOp, ReadChunkOp, WriteOwnedOp, SyncFileOp, MetadataOp}
  (owned buffer transfers, concurrent read_at, write_owned/write_at, sync_all/sync_data,
  metadata, read_exact_buf, pre-cancel owned buffer return, drop/cancel teardown safety)
"""
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import time


    PROCESS_SOURCE = """module s12_process;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::env;
import std::fs;
import std::io::error::ErrorKind;
import std::process::CaptureLimits;
import std::process::Command;
import std::process::OverflowPolicy;
import std::process::ResourceLimits;
import std::string::String;
import std::string::StringView;
import std::thread;
import std::time::duration::Duration;

fn eq_kind(a: ErrorKind, b: ErrorKind): bool {
    let ai = match a {
        .limit_exceeded => 1,
        .timed_out => 2,
        .cancelled => 3,
        .unsupported => 4,
        .invalid_input => 5,
        _ => 0,
    };
    let bi = match b {
        .limit_exceeded => 1,
        .timed_out => 2,
        .cancelled => 3,
        .unsupported => 4,
        .invalid_input => 5,
        _ => 0,
    };
    return ai == bi && ai != 0;
}

fn env_str(name: StringView): String {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s;
            }
            return String::from("");
        },
        err(_) => {
            return String::from("");
        },
    }
}

fn all_byte(buf: Slice<u8>, b: u8): bool {
    for (i in 0..buf.len()) {
        if (buf[i] != b) {
            return false;
        }
    }
    return true;
}

fn main(): i32 {
    let py = env_str("AGNI_S12_PY");
    let dir = env_str("AGNI_S12_DIR");
    if (py.len() == 0 || dir.len() == 0) {
        return 1;
    }
    let ctx = Context::none();

    // 1. Concurrent >64 KiB stdout & stderr without pipe deadlock.
    {
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import sys; o=b'O'*4096; e=b'E'*4096; [ (sys.stdout.buffer.write(o), sys.stderr.buffer.write(e)) for _ in range(25) ]; sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let limits = CaptureLimits::new(131072, 131072);
        match cmd.output_with(&ctx, limits) {
            ok(out) => {
                if (!out.status.success()) { return 10; }
                if (out.stdout.len() != 102400 || out.stderr.len() != 102400) { return 11; }
                if (out.stdout_truncated || out.stderr_truncated) { return 12; }
                if (out.stdout_total_bytes != 102400 || out.stderr_total_bytes != 102400) { return 13; }
                if (!all_byte(out.stdout.as_slice(), b'O') || !all_byte(out.stderr.as_slice(), b'E')) { return 14; }
            },
            err(_) => { return 15; },
        }
    }

    // 2. .terminate mode kills runaway child and returns limit_exceeded.
    {
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import sys, time; [sys.stdout.buffer.write(b'X'*8192) or sys.stdout.buffer.flush() for _ in range(200)]; time.sleep(30)");
        let limits = CaptureLimits::new(4096, 4096)
            .with_overflow(.terminate)
            .with_kill_grace(Duration::from_secs(2));
        match cmd.output_with(&ctx, limits) {
            ok(_) => { return 20; },
            err(e) => {
                if (!eq_kind(e.kind, .limit_exceeded)) { return 21; }
            },
        }
    }

    // 3. .drain_and_truncate caps retained bytes, records full totals, exits 0 cleanly.
    {
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import sys; sys.stdout.buffer.write(b'A'*92160); sys.stderr.buffer.write(b'B'*81920); sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let limits = CaptureLimits::new(1024, 512)
            .with_overflow(.drain_and_truncate);
        match cmd.output_with(&ctx, limits) {
            ok(out) => {
                if (!out.status.success()) { return 30; }
                if (out.stdout.len() != 1024 || out.stderr.len() != 512) { return 31; }
                if (!out.stdout_truncated || !out.stderr_truncated) { return 32; }
                if (out.stdout_total_bytes != 92160 || out.stderr_total_bytes != 81920) { return 33; }
                if (!all_byte(out.stdout.as_slice(), b'A') || !all_byte(out.stderr.as_slice(), b'B')) { return 34; }
            },
            err(_) => { return 35; },
        }
    }

    // 4. Combined max_total_bytes cap in both .terminate and .drain_and_truncate.
    {
        var cmd1 = Command::new(&py)
            .arg("-c")
            .arg("import sys; sys.stdout.buffer.write(b'1'*4000); sys.stderr.buffer.write(b'2'*4000); sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let lim_term = CaptureLimits::new(10000, 10000).with_max_total_bytes(5000);
        match cmd1.output_with(&ctx, lim_term) {
            ok(_) => { return 40; },
            err(e) => {
                if (!eq_kind(e.kind, .limit_exceeded)) { return 41; }
            },
        }

        var cmd2 = Command::new(&py)
            .arg("-c")
            .arg("import sys; sys.stdout.buffer.write(b'1'*4000); sys.stderr.buffer.write(b'2'*4000); sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let lim_trunc = CaptureLimits::new(10000, 10000)
            .with_max_total_bytes(5000)
            .with_overflow(.drain_and_truncate);
        match cmd2.output_with(&ctx, lim_trunc) {
            ok(out) => {
                if (!out.status.success()) { return 42; }
                if (out.stdout.len() + out.stderr.len() != 5000) { return 43; }
                if (!out.stdout_truncated && !out.stderr_truncated) { return 44; }
                if (out.stdout_total_bytes != 4000 || out.stderr_total_bytes != 4000) { return 45; }
            },
            err(_) => { return 46; },
        }
    }

    // 5. Context::timeout kills sleeping child and returns timed_out.
    {
        var cmd = Command::new(&py).arg("-c").arg("import time; time.sleep(30)");
        let tctx = Context::timeout(Duration::from_millis(200));
        match cmd.output_with(&tctx, CaptureLimits::new(4096, 4096)) {
            ok(_) => { return 50; },
            err(e) => {
                if (!eq_kind(e.kind, .timed_out)) { return 51; }
            },
        }
    }

    // 6. CancelSource cancels sleeping child promptly and returns cancelled.
    {
        let src = CancelSource::new();
        let cctx = src.context();
        let canceller = src.canceller();
        let t = thread::start(
            fn [move canceller](): u8 {
                thread::sleep(Duration::from_millis(150));
                canceller.cancel();
                return 0;
            }
        );
        var cmd = Command::new(&py).arg("-c").arg("import time; time.sleep(30)");
        let res = cmd.output_with(&cctx, CaptureLimits::new(4096, 4096));
        discard (move t).join();
        match move res {
            ok(_) => { return 60; },
            err(e) => {
                if (!eq_kind(e.kind, .cancelled)) { return 61; }
            },
        }
    }

    // 7. ResourceLimits fail-closed before spawn for unsupported limits.
    {
        let sentinel = env_str("AGNI_S12_SENTINEL");
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import os; open(os.environ['AGNI_S12_SENTINEL'], 'w').write('bad')");
        let lim = ResourceLimits::none().with_max_open_files(64);
        discard cmd.with_resource_limits(lim);
        match cmd.start() {
            ok(_) => { return 70; },
            err(e) => {
                if (!eq_kind(e.kind, .unsupported)) { return 71; }
            },
        }
        match fs::exists(&sentinel) {
            ok(ex) => {
                if (ex) { return 72; }
            },
            err(_) => { return 73; },
        }

        var cmd_cpu = Command::new(&py).arg("-c").arg("pass");
        discard cmd_cpu.with_resource_limits(ResourceLimits::none().with_max_cpu_secs(5));
        match cmd_cpu.start() {
            ok(_) => { return 74; },
            err(e) => {
                if (!eq_kind(e.kind, .unsupported)) { return 75; }
            },
        }
    }

    // 8. Windows Job Object enforcement: memory + active process limit + kill_on_drop.
    @target::os("windows") {
        // Active process limit = 1 prevents spawning a grandchild.
        var cmd_job = Command::new(&py)
            .arg("-c")
            .arg("import subprocess, sys; exec('try:'+chr(10)+' subprocess.run([sys.executable, chr(45)+chr(99), chr(112)+chr(97)+chr(115)+chr(115)], check=True)'+chr(10)+' sys.exit(99)'+chr(10)+'except OSError:'+chr(10)+' sys.exit(0)')");
        let job_lim = ResourceLimits::none()
            .with_kill_on_drop(true)
            .with_max_memory_bytes(256 * 1024 * 1024)
            .with_max_active_processes(1);
        discard cmd_job.with_resource_limits(job_lim);
        match cmd_job.output_with(&ctx, CaptureLimits::new(4096, 4096)) {
            ok(out) => {
                if (!out.status.success()) { return 80; }
            },
            err(_) => { return 81; },
        }

        // kill_on_drop terminates a live sleeping child when Child is dropped.
        let pid_file = env_str("AGNI_S12_PIDFILE");
        {
            var cmd_kod = Command::new(&py)
                .arg("-c")
                .arg("import os, time; open(os.environ['AGNI_S12_PIDFILE'], 'w').write(str(os.getpid())); time.sleep(30)");
            discard cmd_kod.with_resource_limits(ResourceLimits::none().with_kill_on_drop(true));
            var child = match cmd_kod.start() {
                ok(c) => move c,
                err(_) => { return 82; },
            };
            // Wait briefly for child to write pid file before dropping Child.
            var wrote = false;
            for (var i: usize = 0; i < 100; i += 1) {
                match fs::exists(&pid_file) {
                    ok(ex) => {
                        if (ex) {
                            wrote = true;
                            break;
                        }
                    },
                    err(_) => {},
                }
                thread::sleep(Duration::from_millis(20));
            }
            if (!wrote) { return 83; }
            // Dropping `child` closes its Job Object with KILL_ON_JOB_CLOSE.
            discard move child;
        }
    }

    return 0;
}
"""


    ASYNC_FILE_SOURCE = """module s12_async_file;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::env;
import std::fs::async_file::AsyncFile;
import std::fs::options::OpenOptions;
import std::io::error::ErrorKind;
import std::string::String;
import std::string::StringView;
import std::sync::arc::AtomicShared;
import std::task::blocking::Pool;
import std::task;

fn env_str(name: StringView): String {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s;
            }
            return String::from("");
        },
        err(_) => {
            return String::from("");
        },
    }
}

fn fill_pattern(len: usize, base: u8): ArrayList<u8> {
    var out = ArrayList<u8>::new();
    for (i in 0..len) {
        out.push(((base as usize) + (i % 31)) as u8);
    }
    return out;
}

fn check_pattern(buf: Slice<u8>, start: usize, base: u8): bool {
    for (i in 0..buf.len()) {
        let want = ((base as usize) + ((start + i) % 31)) as u8;
        if (buf[i] != want) {
            return false;
        }
    }
    return true;
}

fn main(): i32 {
    let path = env_str("AGNI_S12_FILE");
    if (path.len() == 0) {
        return 1;
    }
    let pool = AtomicShared::new(Pool::new(4));

    // 1. Open read+write+create+truncate, owned write + sync_all + sync_data + metadata.
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;
    opts.truncate = true;
    let af = match task::block_on(AsyncFile::open_with(&pool, path.clone(), opts)) {
        ok(f) => move f,
        err(_) => { return 10; },
    };

    let payload = fill_pattern(8192, 7);
    let wr = match task::block_on(af.write_owned(move payload)) {
        ok(res) => move res,
        err(_) => { return 11; },
    };
    if (wr.bytes_written != 8192 || wr.buffer.len() != 8192) {
        return 12;
    }
    match task::block_on(af.sync_all()) {
        ok() => {},
        err(_) => { return 13; },
    }
    match task::block_on(af.sync_data()) {
        ok() => {},
        err(_) => { return 14; },
    }
    match task::block_on(af.metadata()) {
        ok(meta) => {
            if (meta.size != 8192) { return 15; }
        },
        err(_) => { return 16; },
    }

    // 2. Concurrent read_at across 4 offsets on the blocking pool.
    let f1 = af.clone();
    let f2 = af.clone();
    let f3 = af.clone();
    let f4 = af.clone();
    var r1 = f1.read_at(0, 1024);
    var r2 = f2.read_at(2048, 1024);
    var r3 = f3.read_at(4096, 1024);
    var r4 = f4.read_at(7168, 1024);

    match task::block_on(move r1) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 0, 7)) { return 20; } },
        err(_) => { return 21; },
    }
    match task::block_on(move r2) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 2048, 7)) { return 22; } },
        err(_) => { return 23; },
    }
    match task::block_on(move r3) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 4096, 7)) { return 24; } },
        err(_) => { return 25; },
    }
    match task::block_on(move r4) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 7168, 7)) { return 26; } },
        err(_) => { return 27; },
    }

    // 3. Positional write_at + read_at round-trip.
    let patch = fill_pattern(256, 42);
    match task::block_on(af.write_at(1000, move patch)) {
        ok(w) => {
            if (w.bytes_written != 256) { return 30; }
        },
        err(_) => { return 31; },
    }
    match task::block_on(af.read_at(1000, 256)) {
        ok(b) => {
            if (b.len() != 256 || !check_pattern(b.as_slice(), 0, 42)) { return 32; }
        },
        err(_) => { return 33; },
    }

    // 4. Open read-only + read_exact_buf + early EOF -> unexpected_eof.
    let ro = match task::block_on(AsyncFile::open(&pool, move path)) {
        ok(f) => move f,
        err(_) => { return 40; },
    };
    match task::block_on(ro.read_exact_buf(1000)) {
        ok(b) => {
            if (b.len() != 1000 || !check_pattern(b.as_slice(), 0, 7)) { return 41; }
        },
        err(_) => { return 42; },
    }
    match task::block_on(ro.read_exact_buf(9000)) {
        ok(_) => { return 43; },
        err(e) => {
            let is_eof = match e.kind {
                .unexpected_eof => true,
                _ => false,
            };
            if (!is_eof) { return 44; }
        },
    }

    // 5. Pre-cancelled write_owned_ctx returns owned buffer intact, indeterminate=false.
    let src = CancelSource::new();
    src.cancel();
    let cctx = src.context();
    let cancelled_buf = fill_pattern(128, 9);
    match task::block_on(af.write_owned_ctx(&cctx, move cancelled_buf)) {
        ok(_) => { return 50; },
        err(we) => {
            let is_c = match we.error.kind {
                .cancelled => true,
                _ => false,
            };
            if (!is_c || we.bytes_written != 0 || we.indeterminate) { return 51; }
            if let ret_buf = move we.buffer {
                if (ret_buf.len() != 128) { return 52; }
            } else {
                return 53;
            }
        },
    }

    // 6. Drop/cancel during active in-flight file I/O (zero UAF / zero crash).
    {
        let op_a = af.read_at(0, 4096);
        let op_b = af.read_at(1024, 4096);
        let op_c = af.read_at(2048, 4096);
        let op_d = af.write_at(4096, fill_pattern(2048, 13));
        discard move op_a;
        discard move op_b;
        discard move op_c;
        discard move op_d;
    }

    return 0;
}
"""


    def _pid_alive(pid: int) -> bool:
        if os.name == "nt":
            import ctypes

            PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
            STILL_ACTIVE = 259
            handle = ctypes.windll.kernel32.OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION, False, pid
            )
            if not handle:
                return False
            try:
                code = ctypes.c_ulong(0)
                if not ctypes.windll.kernel32.GetExitCodeProcess(
                    handle, ctypes.byref(code)
                ):
                    return False
                return code.value == STILL_ACTIVE
            finally:
                ctypes.windll.kernel32.CloseHandle(handle)
        else:
            try:
                os.kill(pid, 0)
                return True
            except OSError:
                return False


    def main(agni: Path) -> None:
        env_base = dict(os.environ, AGNI_DAEMON="off")
        with tempfile.TemporaryDirectory(prefix="agni_m3_s12_") as directory:
            root = Path(directory)

            # Build & run subprocess capture + resource limit suite.
            proc_src = root / "s12_process.agni"
            proc_exe = root / ("s12_process.exe" if os.name == "nt" else "s12_process")
            proc_src.write_text(PROCESS_SOURCE, encoding="utf-8")
            subprocess.run(
                [str(agni), "build", str(proc_src), "-o", str(proc_exe)],
                cwd=root,
                check=True,
                timeout=240,
                env=env_base,
            )
            proc_env = dict(
                env_base,
                AGNI_S12_PY=sys.executable,
                AGNI_S12_DIR=str(root),
                AGNI_S12_SENTINEL=str(root / "should_not_exist.txt"),
                AGNI_S12_PIDFILE=str(root / "kod_pid.txt"),
            )
            t0 = time.monotonic()
            res = subprocess.run([str(proc_exe)], cwd=root, timeout=30, env=proc_env)
            elapsed = time.monotonic() - t0
            if res.returncode != 0:
                raise SystemExit(
                    f"M3-S12 case 'process' failed with exit code {res.returncode}"
                )
            if elapsed > 15.0:
                raise SystemExit(
                    f"M3-S12 case 'process' took too long ({elapsed:.2f}s); child kill/timeout hung"
                )
            if os.name == "nt":
                pid_file = root / "kod_pid.txt"
                if not pid_file.exists():
                    raise SystemExit("M3-S12 kill_on_drop did not write child PID file")
                pid = int(pid_file.read_text(encoding="utf-8").strip())
                deadline = time.monotonic() + 3.0
                while time.monotonic() < deadline and _pid_alive(pid):
                    time.sleep(0.05)
                if _pid_alive(pid):
                    raise SystemExit(
                        f"M3-S12 kill_on_drop left child PID {pid} alive after Child drop"
                    )

            # Build & run AsyncFile suite.
            af_src = root / "s12_async_file.agni"
            af_exe = root / ("s12_async_file.exe" if os.name == "nt" else "s12_async_file")
            af_src.write_text(ASYNC_FILE_SOURCE, encoding="utf-8")
            subprocess.run(
                [str(agni), "build", str(af_src), "-o", str(af_exe)],
                cwd=root,
                check=True,
                timeout=240,
                env=env_base,
            )
            af_env = dict(env_base, AGNI_S12_FILE=str(root / "async_test.bin"))
            res_af = subprocess.run([str(af_exe)], cwd=root, timeout=30, env=af_env)
            if res_af.returncode != 0:
                raise SystemExit(
                    f"M3-S12 case 'async_file' failed with exit code {res_af.returncode}"
                )

        print("M3-S12 process + async_file tests passed")

    class _WrappedScriptTests(unittest.TestCase):
        def test_process_async_file(self) -> None:
            rc = main(get_compiler())
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("ProcessAsyncFileTests", _WrappedScriptTests)]


def _section_text_time_path() -> list[tuple[str, type[unittest.TestCase]]]:
    """M4-S15 tests: utf8::StreamDecoder, RFC 9636 TZif v4 & TzdbSource/tzdb_version, lossless Path roundtrip."""

    import os
    from pathlib import Path
    import struct
    import subprocess
    import sys
    import tempfile
    import unittest


    def _default_compiler() -> Path:
        if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
            return get_compiler()
        env_c = os.environ.get("AGNI_CLI")
        if env_c and Path(env_c).is_file():
            return Path(env_c).resolve()
        root = _AGNI_REPO_ROOT
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = root / build_dir / "bin" / exe
            if candidate.is_file():
                return candidate.resolve()
            candidate = root / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (root / "build-release" / "bin" / exe).resolve()


    COMPILER = get_compiler()


    def _build_tzif(
        version: bytes,
        transitions: list[tuple[int, int]],
        types: list[tuple[int, int, bytes]],
        leaps: list[tuple[int, int]] | None = None,
        posix_tz: str = "EST5EDT,M3.2.0,M11.1.0",
    ) -> bytes:
        """Builds a minimal RFC 8536 / RFC 9636 TZif v2/v3/v4 binary payload."""
        assert version in (b"2", b"3", b"4")
        leaps = leaps or []

        # Minimal slim v1 stub block (1 type, 1 NUL char, 0 transitions, 0 leaps).
        v1_header = b"TZif" + version + (b"\x00" * 15) + struct.pack(">6I", 0, 0, 0, 0, 1, 1)
        v1_body = struct.pack(">iBB", 0, 0, 0) + b"\x00"

        # Build abbreviation pool.
        chars = bytearray()
        abbr_offsets: list[int] = []
        for _, _, abbr in types:
            abbr_offsets.append(len(chars))
            chars.extend(abbr)
            chars.append(0)

        isutcnt = len(types)
        isstdcnt = len(types)
        h2 = b"TZif" + version + (b"\x00" * 15) + struct.pack(
            ">6I",
            isutcnt,
            isstdcnt,
            len(leaps),
            len(transitions),
            len(types),
            len(chars),
        )

        body = bytearray()
        for ts, _ in transitions:
            body.extend(struct.pack(">q", ts))
        for _, tidx in transitions:
            body.extend(struct.pack(">B", tidx))
        for (utoff, isdst, _), aoff in zip(types, abbr_offsets):
            body.extend(struct.pack(">iBB", utoff, isdst, aoff))
        body.extend(chars)
        for occur, corr in leaps:
            body.extend(struct.pack(">qi", occur, corr))
        body.extend(b"\x00" * isstdcnt)
        body.extend(b"\x00" * isutcnt)

        footer = b"\n" + posix_tz.encode("ascii") + b"\n"
        return v1_header + v1_body + h2 + bytes(body) + footer


    def _agni_byte_array(name: str, data: bytes) -> str:
        items = ", ".join(f"0x{b:02X}" for b in data)
        return f"let {name}: u8[{len(data)}] = [{items}];"


    STREAM_DECODER_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::string::utf8;

fn err_kind_id(k: utf8::Utf8ErrorKind): u8 {
    return match k {
        .stray_continuation => 0,
        .invalid_lead => 1,
        .overlong => 2,
        .surrogate => 3,
        .too_large => 4,
        .bad_continuation => 5,
        .truncated => 6,
    };
}

fn test_one_byte_chunks_all_widths() {
    // "A" (1B) + "é" (2B: C3 A9) + "€" (3B: E2 82 AC) + "😀" (4B: F0 9F 98 80) + "Z" (1B)
    let input: u8[11] = [0x41, 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80, 0x5A];
    let expected: u32[5] = [0x41, 0xE9, 0x20AC, 0x1F600, 0x5A];
    let expected_pending: usize[11] = [0, 1, 0, 1, 2, 0, 1, 2, 3, 0, 0];

    var dec = utf8::StreamDecoder::new();
    var out = ArrayList<u32>::new();
    assert(!dec.has_pending(), "fresh has_pending");
    assert(dec.pending_len() == 0, "fresh pending_len");
    assert(dec.total_bytes() == 0, "fresh total_bytes");

    for (i in 0..11) {
        let chunk = (&input)[i..(i + 1)];
        match dec.push_chunk(chunk, &mut out) {
            ok(n) => {
                if (expected_pending[i] == 0) {
                    assert(n == 1, "completed scalar count");
                } else {
                    assert(n == 0, "pending scalar count");
                }
            },
            err(_) => {
                assert(false, "valid 1-byte chunk rejected");
            },
        }
        assert(dec.pending_len() == expected_pending[i], "pending_len mismatch");
        assert(dec.has_pending() == (expected_pending[i] > 0), "has_pending mismatch");
        assert(dec.total_bytes() == i + 1, "total_bytes mismatch");
    }

    match dec.finish() {
        ok() => {},
        err(_) => {
            assert(false, "clean finish rejected");
        },
    }
    assert(out.len() == 5, "scalar count");
    for (i in 0..5) {
        assert(out[i] == expected[i], "scalar value mismatch");
    }

    // Same 1-byte split through push_utf8, with pre-existing bytes in `out`.
    var dec_b = utf8::StreamDecoder::new();
    var bytes_out = ArrayList<u8>::new();
    bytes_out.push(b'!');
    let expected_emitted_b: usize[11] = [1, 0, 2, 0, 0, 3, 0, 0, 0, 4, 1];
    for (i in 0..11) {
        let chunk = (&input)[i..(i + 1)];
        match dec_b.push_utf8(chunk, &mut bytes_out) {
            ok(n) => {
                assert(n == expected_emitted_b[i], "push_utf8 emitted delta mismatch");
            },
            err(_) => {
                assert(false, "valid push_utf8 chunk rejected");
            },
        }
    }
    match dec_b.finish() {
        ok() => {},
        err(_) => {
            assert(false, "push_utf8 clean finish rejected");
        },
    }
    assert(bytes_out.len() == 12, "bytes_out len");
    assert(bytes_out[0] == b'!', "prefix preserved");
    for (i in 0..11) {
        assert(bytes_out[i + 1] == input[i], "push_utf8 byte mismatch");
    }
}

fn test_empty_and_multibyte_chunks() {
    let part1: u8[3] = [0x61, 0xE2, 0x82];
    let empty: u8[0] = [];
    let part2: u8[3] = [0xAC, 0xF0, 0x9F];
    let part3: u8[3] = [0x98, 0x80, 0x62];

    var dec = utf8::StreamDecoder::new();
    var out = ArrayList<u32>::new();
    match dec.push_chunk((&part1)[0..3], &mut out) {
        ok(n) => { assert(n == 1, "part1 count"); },
        err(_) => { assert(false, "part1 err"); },
    }
    assert(dec.pending_len() == 2, "part1 pending");
    match dec.push_chunk((&empty)[0..0], &mut out) {
        ok(n) => { assert(n == 0, "empty count"); },
        err(_) => { assert(false, "empty err"); },
    }
    assert(dec.pending_len() == 2, "empty preserves pending");
    match dec.push_chunk((&part2)[0..3], &mut out) {
        ok(n) => { assert(n == 1, "part2 count"); },
        err(_) => { assert(false, "part2 err"); },
    }
    assert(dec.pending_len() == 2, "part2 pending");
    match dec.push_chunk((&part3)[0..3], &mut out) {
        ok(n) => { assert(n == 2, "part3 count"); },
        err(_) => { assert(false, "part3 err"); },
    }
    match dec.finish() {
        ok() => {},
        err(_) => { assert(false, "multichunk finish err"); },
    }
    assert(out.len() == 4, "total scalars");
    assert(out[0] == 0x61 && out[1] == 0x20AC && out[2] == 0x1F600 && out[3] == 0x62, "values");
}

fn assert_err_case(
    c1: Slice<u8>,
    c2: Slice<u8>,
    exp_offset: usize,
    exp_kind: utf8::Utf8ErrorKind,
    exp_subpart: usize,
) {
    var dec = utf8::StreamDecoder::new();
    var out = ArrayList<u32>::new();
    match dec.push_chunk(c1, &mut out) {
        ok(_) => {},
        err(e) => {
            assert(e.offset == exp_offset, "c1 err offset");
            assert(err_kind_id(e.kind) == err_kind_id(exp_kind), "c1 err kind");
            assert(dec.last_error_len() == exp_subpart, "c1 subpart len");
            return;
        },
    }
    match dec.push_chunk(c2, &mut out) {
        ok(_) => { assert(false, "expected malformed error"); },
        err(e) => {
            assert(e.offset == exp_offset, "c2 err offset");
            assert(err_kind_id(e.kind) == err_kind_id(exp_kind), "c2 err kind");
            assert(dec.last_error_len() == exp_subpart, "c2 subpart len");
        },
    }
}

fn test_malformed_and_truncated() {
    let empty: u8[0] = [];

    // Stray continuation at offset 2
    let stray: u8[3] = [b'a', b'b', 0x80];
    assert_err_case((&stray)[0..3], (&empty)[0..0], 2, .stray_continuation, 1);

    // Invalid lead 0xF5 at offset 1
    let inv: u8[2] = [b'x', 0xF5];
    assert_err_case((&inv)[0..2], (&empty)[0..0], 1, .invalid_lead, 1);

    // Overlong 2-byte lead 0xC0 0xAF at offset 1
    let ov2: u8[3] = [b'x', 0xC0, 0xAF];
    assert_err_case((&ov2)[0..3], (&empty)[0..0], 1, .overlong, 1);

    // Overlong 3-byte split across chunks: "ok" + [0xE0] then [0x80] -> immediate error at offset 2
    let ov3_a: u8[3] = [b'o', b'k', 0xE0];
    let ov3_b: u8[1] = [0x80];
    assert_err_case((&ov3_a)[0..3], (&ov3_b)[0..1], 2, .overlong, 1);

    // Surrogate split across chunks: [0xED] then [0xA0] -> immediate error at offset 0
    let sur_a: u8[1] = [0xED];
    let sur_b: u8[1] = [0xA0];
    assert_err_case((&sur_a)[0..1], (&sur_b)[0..1], 0, .surrogate, 1);

    // Out of range (> U+10FFFF) split: "!" + [0xF4] then [0x90] -> immediate error at offset 1
    let big_a: u8[2] = [b'!', 0xF4];
    let big_b: u8[1] = [0x90];
    assert_err_case((&big_a)[0..2], (&big_b)[0..1], 1, .too_large, 1);

    // Bad continuation with maximal subpart length 2: "a" + [0xE2, 0x82] then [0x20]
    let bc_a: u8[3] = [b'a', 0xE2, 0x82];
    let bc_b: u8[1] = [0x20];
    assert_err_case((&bc_a)[0..3], (&bc_b)[0..1], 1, .bad_continuation, 2);

    // Truncated 4-byte tail on finish(): "ab" + [0xF0, 0x9F, 0x98]
    let trunc: u8[5] = [b'a', b'b', 0xF0, 0x9F, 0x98];
    var dec = utf8::StreamDecoder::new();
    var out = ArrayList<u32>::new();
    match dec.push_chunk((&trunc)[0..5], &mut out) {
        ok(n) => { assert(n == 2, "trunc valid prefix"); },
        err(_) => { assert(false, "trunc should buffer, not fail before finish"); },
    }
    assert(dec.has_pending(), "trunc has_pending");
    assert(dec.pending_len() == 3, "trunc pending_len");
    match dec.finish() {
        ok() => { assert(false, "finish must reject truncated tail"); },
        err(e) => {
            assert(e.offset == 2, "finish trunc offset");
            assert(err_kind_id(e.kind) == err_kind_id(.truncated), "finish trunc kind");
            assert(dec.last_error_len() == 3, "finish trunc len");
        },
    }

    // reset() restores clean reusable state.
    dec.reset();
    assert(!dec.has_pending(), "reset has_pending");
    assert(dec.pending_len() == 0, "reset pending_len");
    assert(dec.total_bytes() == 0, "reset total_bytes");
    assert(dec.last_error_len() == 0, "reset last_error_len");
    let ok_tail: u8[2] = [0xC3, 0xA9];
    var out2 = ArrayList<u32>::new();
    match dec.push_chunk((&ok_tail)[0..2], &mut out2) {
        ok(n) => { assert(n == 1, "post-reset decode"); },
        err(_) => { assert(false, "post-reset error"); },
    }
    match dec.finish() {
        ok() => {},
        err(_) => { assert(false, "post-reset finish"); },
    }
    assert(out2[0] == 0xE9, "post-reset scalar");
}

fn main() {
    test_one_byte_chunks_all_widths();
    test_empty_and_multibyte_chunks();
    test_malformed_and_truncated();
}
"""


    def _make_time_source(
        v4_valid: bytes,
        v4_exp_only: bytes,
        v4_bad_mid: bytes,
        v4_bad_noninc: bytes,
        v3_bad_exp: bytes,
        v3_bad_zero: bytes,
    ) -> str:
        return f"""module main;

    import std::time::civil::LocalDateTime;
    import std::time::civil::UtcOffset;
    import std::time::system::SystemTime;
    import std::time::zone;
    import std::time::zone::TimeZone;
    import std::time::zone::TzdbSource;
    import std::time::zone::ZonedError;

    fn main() {{
        {_agni_byte_array("v4_valid", v4_valid)}
        {_agni_byte_array("v4_exp_only", v4_exp_only)}
        {_agni_byte_array("v4_bad_mid", v4_bad_mid)}
        {_agni_byte_array("v4_bad_noninc", v4_bad_noninc)}
        {_agni_byte_array("v3_bad_exp", v3_bad_exp)}
        {_agni_byte_array("v3_bad_zero", v3_bad_zero)}

        // tzdb_version() is honest: null when snapshot has no embedded version metadata.
        assert(zone::tzdb_version() == null, "tzdb_version should be null");

        // Valid TZif v4 with leap + v4 expiration record + POSIX footer.
        let tz_v4 = match TimeZone::from_tzif("Test/V4", (&v4_valid)[0..{len(v4_valid)}]) {{
            ok(z) => move z,
            err(_) => {{
                assert(false, "valid v4 tzif rejected");
                return;
            }},
        }};
        assert(tz_v4.source() == TzdbSource::custom_bytes, "from_tzif source");
        // 2024-01-15T12:00:00Z -> EST (-18000)
        let winter = SystemTime::from_unix_secs(1705320000, 0);
        assert(tz_v4.offset_at(winter).total_seconds() == -18000, "v4 winter offset");
        assert(!tz_v4.is_dst_at(winter), "v4 winter dst");
        assert(tz_v4.abbreviation_at(winter).view() == "EST", "v4 winter abbr");
        // 2024-07-15T12:00:00Z -> EDT (-14400)
        let summer = SystemTime::from_unix_secs(1721044800, 0);
        assert(tz_v4.offset_at(summer).total_seconds() == -14400, "v4 summer offset");
        assert(tz_v4.is_dst_at(summer), "v4 summer dst");
        assert(tz_v4.abbreviation_at(summer).view() == "EDT", "v4 summer abbr");

        // Valid TZif v4 with expiration-only single leap record (corr == 0).
        match TimeZone::from_tzif("Test/V4ExpOnly", (&v4_exp_only)[0..{len(v4_exp_only)}]) {{
            ok(z) => {{ assert(z.source() == TzdbSource::custom_bytes, "exp-only source"); }},
            err(_) => {{ assert(false, "valid v4 exp-only rejected"); }},
        }}

        // Invalid v4/v3 leap records must fail invalid_tzif.
        match TimeZone::from_tzif("Bad/Mid", (&v4_bad_mid)[0..{len(v4_bad_mid)}]) {{
            ok(_) => {{ assert(false, "v4 mid-table exp should fail"); }},
            err(e) => {{ assert(e == ZonedError::invalid_tzif, "v4 mid err"); }},
        }}
        match TimeZone::from_tzif("Bad/NonInc", (&v4_bad_noninc)[0..{len(v4_bad_noninc)}]) {{
            ok(_) => {{ assert(false, "v4 non-increasing exp should fail"); }},
            err(e) => {{ assert(e == ZonedError::invalid_tzif, "v4 noninc err"); }},
        }}
        match TimeZone::from_tzif("Bad/V3Exp", (&v3_bad_exp)[0..{len(v3_bad_exp)}]) {{
            ok(_) => {{ assert(false, "v3 trailing exp should fail"); }},
            err(e) => {{ assert(e == ZonedError::invalid_tzif, "v3 exp err"); }},
        }}
        match TimeZone::from_tzif("Bad/V3Zero", (&v3_bad_zero)[0..{len(v3_bad_zero)}]) {{
            ok(_) => {{ assert(false, "v3 zero corr should fail"); }},
            err(e) => {{ assert(e == ZonedError::invalid_tzif, "v3 zero err"); }},
        }}

        // Source checks.
        assert(TimeZone::utc().source() == TzdbSource::fixed_offset, "utc source");
        if let off = UtcOffset::from_hms(5, 30, 0) {{
            assert(TimeZone::fixed(off).source() == TzdbSource::fixed_offset, "fixed source");
        }} else {{
            assert(false, "UtcOffset::from_hms failed");
        }}
        match TimeZone::from_posix_tz("EST5EDT,M3.2.0,M11.1.0") {{
            ok(z) => {{ assert(z.source() == TzdbSource::custom_bytes, "posix source"); }},
            err(_) => {{ assert(false, "from_posix_tz failed"); }},
        }}
        match TimeZone::get("UTC") {{
            ok(z) => {{ assert(z.source() == TzdbSource::fixed_offset, "get UTC source"); }},
            err(_) => {{ assert(false, "get UTC failed"); }},
        }}
        let ny = match TimeZone::get("America/New_York") {{
            ok(z) => move z,
            err(_) => {{
                assert(false, "get America/New_York failed");
                return;
            }},
        }};
        assert(ny.source() == TzdbSource::embedded, "embedded source");

        // Unknown/traversal zone IDs must error (never silently fall back to UTC).
        match TimeZone::get("Mars/Olympus_Mons") {{
            ok(_) => {{ assert(false, "unknown zone must not succeed"); }},
            err(e) => {{ assert(e == ZonedError::unknown_zone, "unknown zone err"); }},
        }}
        match TimeZone::get("../etc/passwd") {{
            ok(_) => {{ assert(false, "traversal zone must fail"); }},
            err(e) => {{ assert(e == ZonedError::unknown_zone, "traversal zone err"); }},
        }}
        match TimeZone::get("") {{
            ok(_) => {{ assert(false, "empty zone must fail"); }},
            err(e) => {{ assert(e == ZonedError::unknown_zone, "empty zone err"); }},
        }}

        // DST spring-forward gap: 2024-03-10 02:30:00 in America/New_York.
        if let gap_local = LocalDateTime::from_ymd_hms(2024, 3, 10, 2, 30, 0, 0) {{
            match ny.resolve(gap_local, .reject) {{
                ok(_) => {{ assert(false, "gap reject must fail"); }},
                err(e) => {{ assert(e == ZonedError::nonexistent_local_time, "gap reject kind"); }},
            }}
            match ny.resolve(gap_local, .compatible) {{
                ok(zdt) => {{ assert(zdt.offset().total_seconds() == -14400, "gap compatible offset"); }},
                err(_) => {{ assert(false, "gap compatible failed"); }},
            }}
            match ny.resolve(gap_local, .earlier) {{
                ok(zdt) => {{ assert(zdt.offset().total_seconds() == -18000, "gap earlier offset"); }},
                err(_) => {{ assert(false, "gap earlier failed"); }},
            }}
        }} else {{
            assert(false, "gap local");
        }}

        // DST fall-back fold: 2024-11-03 01:30:00 in America/New_York.
        if let fold_local = LocalDateTime::from_ymd_hms(2024, 11, 3, 1, 30, 0, 0) {{
            match ny.resolve(fold_local, .reject) {{
                ok(_) => {{ assert(false, "fold reject must fail"); }},
                err(e) => {{ assert(e == ZonedError::ambiguous_local_time, "fold reject kind"); }},
            }}
            match ny.resolve(fold_local, .earlier) {{
                ok(zdt) => {{ assert(zdt.offset().total_seconds() == -14400, "fold earlier offset"); }},
                err(_) => {{ assert(false, "fold earlier failed"); }},
            }}
            match ny.resolve(fold_local, .later) {{
                ok(zdt) => {{ assert(zdt.offset().total_seconds() == -18000, "fold later offset"); }},
                err(_) => {{ assert(false, "fold later failed"); }},
            }}
        }} else {{
            assert(false, "fold local");
        }}
    }}
    """


    TZDIR_SOURCE = r"""module main;

import std::time::zone::TimeZone;
import std::time::zone::TzdbSource;

fn main() {
    match TimeZone::get("Custom/TestV4") {
        ok(z) => {
            assert(z.source() == TzdbSource::tzdir, "tzdir source");
            assert(z.id() == "Custom/TestV4", "tzdir id");
        },
        err(_) => {
            assert(false, "TZDIR Custom/TestV4 load failed");
        },
    }
}
"""


    PATH_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::ffi::OsStr;
import std::ffi::OsString;
import std::path::Path;
import std::path::PathView;

fn bytes_to_list(src: Slice<u8>): ArrayList<u8> {
    var list = ArrayList<u8>::with_capacity(src.len());
    for (b in src) {
        list.push(*b);
    }
    return list;
}

fn assert_slice_eq(a: Slice<u8>, b: Slice<u8>) {
    assert(a.len() == b.len(), "slice len mismatch");
    for (i in 0..a.len()) {
        assert(a[i] == b[i], "slice byte mismatch");
    }
}

fn main() {
    // 1. Valid UTF-8 path roundtrip.
    let utf8_raw: u8[8] = [b'd', b'i', b'r', b'/', 0xC3, 0xA9, b'.', b'x'];
    let os_ok = OsString::from_bytes(bytes_to_list((&utf8_raw)[0..8]));
    let p_ok = Path::from_os(move os_ok);
    if let sv = p_ok.to_str() {
        assert(sv == "dir/é.x", "valid to_str");
    } else {
        assert(false, "valid to_str returned null");
    }
    let pv_ok = p_ok.view();
    if let sv2 = pv_ok.to_str() {
        assert(sv2 == "dir/é.x", "valid view to_str");
    } else {
        assert(false, "valid view to_str returned null");
    }
    assert(p_ok.to_string_lossy().view() == "dir/é.x", "valid to_string_lossy");
    assert(pv_ok.to_string_lossy().view() == "dir/é.x", "valid view lossy");
    let os_back_ok = (move p_ok).into_os_string();
    assert_slice_eq(os_back_ok.as_bytes(), (&utf8_raw)[0..8]);

    // 2. Non-UTF-8 POSIX bytes roundtrip.
    let bad_raw: u8[8] = [b'/', b't', b'm', b'p', b'/', 0xFF, 0xFE, b'z'];
    let p_bad = Path::from_os(OsString::from_bytes(bytes_to_list((&bad_raw)[0..8])));
    let pv_bad = p_bad.view();
    assert(p_bad.to_str() == null, "bad Path.to_str must be null");
    assert(pv_bad.to_str() == null, "bad PathView.to_str must be null");
    let os_bad = pv_bad.as_os_str();
    let pv_from_os = PathView::from_os(os_bad);
    assert_slice_eq(pv_from_os.as_os_str().as_bytes(), (&bad_raw)[0..8]);
    assert(pv_from_os.to_str() == null, "from_os to_str null");
    assert(p_bad.to_string_lossy().view() == "/tmp/\u{FFFD}\u{FFFD}z", "bad lossy");
    assert(pv_from_os.to_string_lossy().view() == "/tmp/\u{FFFD}\u{FFFD}z", "bad view lossy");
    let os_back_bad = (move p_bad).into_os_string();
    assert_slice_eq(os_back_bad.as_bytes(), (&bad_raw)[0..8]);

    // 3. Lone WTF-8 surrogate roundtrip (Windows OsString encoding).
    let wtf8_raw: u8[5] = [b'a', 0xED, 0xA0, 0x80, b'b'];
    let os_wtf8 = OsStr::from_bytes((&wtf8_raw)[0..5]);
    let pv_wtf8 = PathView::from_os(os_wtf8);
    assert(pv_wtf8.to_str() == null, "wtf8 surrogate to_str null");
    assert_slice_eq(pv_wtf8.as_os_str().as_bytes(), (&wtf8_raw)[0..5]);
    assert(pv_wtf8.to_string_lossy().view() == "a\u{FFFD}\u{FFFD}\u{FFFD}b", "wtf8 lossy");
}
"""


    class M4S15TextTimePathTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="m4-s15-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )
            self.env.pop("CRUX_DAEMON", None)
            self.env.pop("TZDIR", None)

        def build_and_run(self, name: str, source: str, extra_env: dict[str, str] | None = None):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    str(src),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(self.root / "cache"),
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run_env = dict(self.env)
            if extra_env:
                run_env.update(extra_env)
            run = subprocess.run(
                [str(exe)],
                cwd=self.root,
                env=run_env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(run.returncode, 0, (name, run.stdout, run.stderr))

        def test_utf8_stream_decoder(self):
            self.build_and_run("stream_decoder", STREAM_DECODER_SOURCE)

        def test_tzif_v4_source_version_and_dst(self):
            # Transitions: 2024-03-10T07:00:00Z (EDT), 2024-11-03T06:00:00Z (EST)
            transitions = [(1710054000, 1), (1730613600, 0)]
            types = [(-18000, 0, b"EST"), (-14400, 1, b"EDT")]

            v4_valid = _build_tzif(
                b"4",
                transitions,
                types,
                leaps=[(1483228826, 27), (1767225627, 27)],
            )
            v4_exp_only = _build_tzif(
                b"4",
                transitions,
                types,
                leaps=[(1767225627, 0)],
            )
            v4_bad_mid = _build_tzif(
                b"4",
                transitions,
                types,
                leaps=[(1483228826, 27), (1600000000, 27), (1767225627, 28)],
            )
            v4_bad_noninc = _build_tzif(
                b"4",
                transitions,
                types,
                leaps=[(1483228826, 27), (1483228826, 27)],
            )
            v3_bad_exp = _build_tzif(
                b"3",
                transitions,
                types,
                leaps=[(1483228826, 27), (1767225627, 27)],
            )
            v3_bad_zero = _build_tzif(
                b"3",
                transitions,
                types,
                leaps=[(1767225627, 0)],
            )

            self.build_and_run(
                "tzif_v4_time",
                _make_time_source(
                    v4_valid,
                    v4_exp_only,
                    v4_bad_mid,
                    v4_bad_noninc,
                    v3_bad_exp,
                    v3_bad_zero,
                ),
            )

            tzdir = self.root / "tzdir"
            zone_file = tzdir / "Custom" / "TestV4"
            zone_file.parent.mkdir(parents=True, exist_ok=True)
            zone_file.write_bytes(v4_valid)
            self.build_and_run("tzdir_source", TZDIR_SOURCE, extra_env={"TZDIR": str(tzdir)})

        def test_path_lossless_os_roundtrip(self):
            self.build_and_run("path_roundtrip", PATH_SOURCE)

    return [("M4S15TextTimePathTests", M4S15TextTimePathTests)]


def _section_diag_and_redaction() -> list[tuple[str, type[unittest.TestCase]]]:
    """M4-S16 tests: sensitive-field redaction (std::log, std::diag) and deterministic test fixtures (std::test)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    def _default_compiler() -> Path:
        if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
            return get_compiler()
        env_c = os.environ.get("AGNI_CLI")
        if env_c and Path(env_c).is_file():
            return Path(env_c).resolve()
        root = _AGNI_REPO_ROOT
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = root / build_dir / "bin" / exe
            if candidate.is_file():
                return candidate.resolve()
            candidate = root / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (root / "build-release" / "bin" / exe).resolve()


    REPO_ROOT = _AGNI_REPO_ROOT
    COMPILER = get_compiler()


    DEFAULT_CANARIES = {
        "Password": "CANARY_PW_1001",
        "passwd": "CANARY_PASSWD_1002",
        "SECRET": "CANARY_SECRET_1003",
        "token": "CANARY_TOKEN_1004",
        "Authorization": "Bearer CANARY_AUTH_1005",
        "Proxy-Authorization": "Basic CANARY_PAUTH_1006",
        "cookie": "CANARY_COOKIE_1007",
        "Set-Cookie": "CANARY_SETCOOKIE_1008",
        "api_key": "CANARY_APIKEY_1009",
        "API-KEY": "CANARY_APIKEY2_1010",
        "X-Api-Key": "CANARY_XAPIKEY_1011",
        "private_key": "CANARY_PRIVKEY_1012",
        "access_token": "CANARY_ACCESSTOKEN_1013",
        "refresh_token": "CANARY_REFRESHTOKEN_1014",
    }


    LOG_REDACTION_SOURCE = r"""module main;

import std::io::stdio as stdio;
import std::log::Field;
import std::log::FieldSensitivity;
import std::log::JsonLogger;
import std::log::Level;
import std::log::LogBuffer;
import std::log::RedactionPolicy;
import std::string::StringView;

fn main(): i32 {
    let buf = LogBuffer::new();
    let logger = JsonLogger::to_writer(buf.clone(), Level::info);

    // 1. Default policy: explicit sensitive, redacted, direct struct literal, and all 14 default keys.
    let f_sens = Field::sensitive("custom_secret", "CANARY_EXPLICIT_SENSITIVE_9001");
    if (f_sens.value != "[REDACTED]" || f_sens.sensitivity != FieldSensitivity::sensitive) {
        return 1;
    }
    let f_red = Field::redacted("session_id");
    if (f_red.value != "[REDACTED]" || f_red.sensitivity != FieldSensitivity::sensitive) {
        return 2;
    }
    let f_direct = Field {
        key: "direct_secret",
        value: "CANARY_DIRECT_STRUCT_9002",
        sensitivity: FieldSensitivity::sensitive,
    };

    // Debug record filtered out by min_level.
    let dbg_fields: Field[1] = [Field::of("note", "SHOULD_NOT_APPEAR")];
    logger.debug("filtered", &dbg_fields);

    let fields: Field[18] = [
        Field::of("method", "GET"),
        f_sens,
        f_red,
        f_direct,
        Field::of("Password", "CANARY_PW_1001"),
        Field::of("passwd", "CANARY_PASSWD_1002"),
        Field::of("SECRET", "CANARY_SECRET_1003"),
        Field::of("token", "CANARY_TOKEN_1004"),
        Field::of("Authorization", "Bearer CANARY_AUTH_1005"),
        Field::of("Proxy-Authorization", "Basic CANARY_PAUTH_1006"),
        Field::of("cookie", "CANARY_COOKIE_1007"),
        Field::of("Set-Cookie", "CANARY_SETCOOKIE_1008"),
        Field::of("api_key", "CANARY_APIKEY_1009"),
        Field::of("API-KEY", "CANARY_APIKEY2_1010"),
        Field::of("X-Api-Key", "CANARY_XAPIKEY_1011"),
        Field::of("private_key", "CANARY_PRIVKEY_1012"),
        Field::of("access_token", "CANARY_ACCESSTOKEN_1013"),
        Field::of("refresh_token", "CANARY_REFRESHTOKEN_1014"),
    ];
    logger.info("default_check", &fields);

    // 2. Derived logger with explicit_only + custom redacted key shares sink without mutating original.
    let explicit = logger.with_redaction(
        RedactionPolicy::explicit_only().with_redacted_key("x-custom-secret")
    );
    let custom_fields: Field[4] = [
        Field::of("Authorization", "allowed_under_explicit_only"),
        Field::of("X-Custom-Secret", "CANARY_CUSTOM_KEY_9003"),
        Field::sensitive("pin", "CANARY_PIN_UNDER_EXPLICIT_9004"),
        Field::of("req_id", "abc-123"),
    ];
    explicit.warn("explicit_check", &custom_fields);

    // 3. Original logger still uses default redaction policy (immutable with_redaction).
    let fmt_fields: Field[2] = [
        Field::of("authorization", "CANARY_FORMAT_AUTH_9005"),
        Field::of("status", "500"),
    ];
    let formatted = logger.format_record(
        Level::error,
        "format_check",
        &fmt_fields
    );

    let out = buf.to_string();
    discard stdio::print(out.view());
    discard stdio::print(formatted.view());
    return 0;
}
"""


    DIAG_AND_TEST_FIXTURES_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::context::Reason;
import std::diag;
import std::diag::OwnedTag;
import std::diag::OwnedValue;
import std::diag::Tag;
import std::diag::Value;
import std::io;
import std::io::ErrorKind;
import std::io::IoError;
import std::string::String;
import std::test::ScriptedCancel;
import std::test::ShortReader;
import std::test::ShortWriter;

fn kind_eq(a: ErrorKind, b: ErrorKind): bool {
    let ta: i32 = match a {
        .interrupted => 1,
        .broken_pipe => 2,
        .cancelled => 3,
        _ => 0,
    };
    let tb: i32 = match b {
        .interrupted => 1,
        .broken_pipe => 2,
        .cancelled => 3,
        _ => 0,
    };
    return ta == tb;
}

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn test_diag_redaction(): i32 {
    let t = Tag::redacted("authorization");
    if (t.key != "authorization" || t.value != Value::from_str("[REDACTED]")) {
        return 1;
    }
    let ot = OwnedTag::redacted("api_key");
    if (ot.key.view() != "api_key" || ot.value != OwnedValue::str { value: String::from("[REDACTED]") }) {
        return 2;
    }
    if (!diag::is_sensitive_key("password") || !diag::is_sensitive_key("PASSWORD")) {
        return 3;
    }
    if (!diag::is_sensitive_key("Passwd") || !diag::is_sensitive_key("secret")) {
        return 4;
    }
    if (!diag::is_sensitive_key("Token") || !diag::is_sensitive_key("Authorization")) {
        return 5;
    }
    if (!diag::is_sensitive_key("proxy-authorization") || !diag::is_sensitive_key("COOKIE")) {
        return 6;
    }
    if (!diag::is_sensitive_key("set-cookie") || !diag::is_sensitive_key("api_key")) {
        return 7;
    }
    if (!diag::is_sensitive_key("api-key") || !diag::is_sensitive_key("X-API-KEY")) {
        return 8;
    }
    if (!diag::is_sensitive_key("private_key") || !diag::is_sensitive_key("access_token") || !diag::is_sensitive_key("REFRESH_TOKEN")) {
        return 9;
    }
    if (diag::is_sensitive_key("method") || diag::is_sensitive_key("status") || diag::is_sensitive_key("request_id") || diag::is_sensitive_key("token_count") || diag::is_sensitive_key("")) {
        return 10;
    }
    return 0;
}

fn test_short_reader(): i32 {
    // 1. Fixed 1-byte reads
    let payload = "hello".bytes();
    var r1 = ShortReader::new(payload, 1);
    var out = ArrayList<u8>::new();
    var buf: u8[8] = [0; 8];
    while (true) {
        match r1.read(&mut buf) {
            ok(n) => {
                if (n == 0) {
                    break;
                }
                if (n != 1) {
                    return 20;
                }
                out.extend_from_slice(buf[0..n]);
            },
            err(_) => { return 21; },
        }
    }
    if (!bytes_eq(out.as_slice(), payload)) {
        return 22;
    }
    if (r1.reads_performed() != 6 || r1.bytes_delivered() != 5 || r1.remaining() != 0) {
        return 23;
    }

    // 2. Scheduled chunks [2, 1, 3, 1], then unbounded remainder
    let sched: usize[4] = [2, 1, 3, 1];
    let data = "0123456789".bytes();
    var rs = ShortReader::with_schedule(data, &sched);
    var got_sizes: usize[5] = [0; 5];
    var total: usize = 0;
    var k: usize = 0;
    while (k < 5) {
        match rs.read(&mut buf) {
            ok(n) => {
                got_sizes[k] = n;
                total += n;
            },
            err(_) => { return 24; },
        }
        k += 1;
    }
    if (got_sizes[0] != 2 || got_sizes[1] != 1 || got_sizes[2] != 3 || got_sizes[3] != 1 || got_sizes[4] != 3) {
        return 25;
    }
    if (total != 10 || rs.reads_performed() != 5 || rs.bytes_delivered() != 10 || rs.remaining() != 0) {
        return 26;
    }

    // 3. Injected interrupted error retried transparently by read_exact
    var ri = ShortReader::new("abcdef".bytes(), 2).with_error_at(
        1,
        IoError { kind: ErrorKind::interrupted, code: 0 }
    );
    var exact_buf: u8[6] = [0; 6];
    match io::read_exact(&mut ri, &mut exact_buf) {
        ok() => {},
        err(_) => { return 27; },
    }
    if (!bytes_eq(&exact_buf, "abcdef".bytes()) || ri.reads_performed() != 4 || ri.bytes_delivered() != 6 || ri.remaining() != 0) {
        return 28;
    }

    // 4. Both transient interrupt (op 0) and terminal error (op 2)
    var rf = ShortReader::new("uvwxyz".bytes(), 2)
        .with_interrupt_at(0)
        .with_error_at(2, IoError { kind: ErrorKind::broken_pipe, code: 32 });
    match rf.read(&mut buf) {
        ok(_) => { return 29; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::interrupted)) {
                return 30;
            }
        },
    }
    match rf.read(&mut buf) {
        ok(n) => {
            if (n != 2 || !bytes_eq(buf[0..2], "uv".bytes())) {
                return 31;
            }
        },
        err(_) => { return 32; },
    }
    match rf.read(&mut buf) {
        ok(_) => { return 33; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::broken_pipe) || e.code != 32) {
                return 34;
            }
        },
    }
    if (rf.reads_performed() != 3 || rf.bytes_delivered() != 2 || rf.remaining() != 4) {
        return 35;
    }
    return 0;
}

fn test_short_writer(): i32 {
    // 1. Short writes + write_all + flush
    var w = ShortWriter::new(2);
    match io::write_all(&mut w, "abcdefg".bytes()) {
        ok() => {},
        err(_) => { return 40; },
    }
    match w.flush() {
        ok() => {},
        err(_) => { return 41; },
    }
    if (w.writes_performed() != 4 || w.flushes_performed() != 1) {
        return 42;
    }
    if (!bytes_eq(w.written_bytes(), "abcdefg".bytes())) {
        return 43;
    }

    // 2. Injected terminal error on write index 1 after accepting first chunk
    var wf = ShortWriter::new(3).with_error_at(
        1,
        IoError { kind: ErrorKind::broken_pipe, code: 32 }
    );
    match io::write_all(&mut wf, "hello world".bytes()) {
        ok() => { return 44; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::broken_pipe) || e.code != 32) {
                return 45;
            }
        },
    }
    if (wf.writes_performed() != 2 || !bytes_eq(wf.written_bytes(), "hel".bytes())) {
        return 46;
    }
    return 0;
}

fn test_scripted_cancel(): i32 {
    // 1. Immediate cancellation when cancel_after == 0
    let c0 = ScriptedCancel::new(0);
    if (!c0.ctx().is_done() || c0.steps() != 0 || c0.remaining_steps() != 0) {
        return 50;
    }
    if let r = c0.ctx().reason() {
        if (r != Reason::cancelled) {
            return 51;
        }
    } else {
        return 51;
    }

    // 2. Fires on exact 3rd step
    var c3 = ScriptedCancel::new(3);
    let ctx = c3.ctx();
    if (ctx.is_done() || c3.steps() != 0 || c3.remaining_steps() != 3) {
        return 52;
    }
    c3.step();
    if (ctx.is_done() || c3.steps() != 1 || c3.remaining_steps() != 2) {
        return 53;
    }
    c3.step();
    if (ctx.is_done() || c3.steps() != 2 || c3.remaining_steps() != 1) {
        return 54;
    }
    c3.step();
    if (!ctx.is_done() || c3.steps() != 3 || c3.remaining_steps() != 0) {
        return 55;
    }
    match ctx.check() {
        ok() => { return 56; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::cancelled)) {
                return 57;
            }
        },
    }
    c3.step();
    if (!ctx.is_done() || c3.steps() != 4 || c3.remaining_steps() != 0) {
        return 58;
    }
    return 0;
}

fn main(): i32 {
    let r1 = test_diag_redaction();
    if (r1 != 0) { return r1; }
    let r2 = test_short_reader();
    if (r2 != 0) { return r2; }
    let r3 = test_short_writer();
    if (r3 != 0) { return r3; }
    let r4 = test_scripted_cancel();
    if (r4 != 0) { return r4; }
    return 0;
}
"""


    class M4S16DiagTestFixtures(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="m4_s16-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def _build(self, name: str, source: str, mode: str) -> Path:
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            exe = self.root / (f"{name}_{mode}.exe" if os.name == "nt" else f"{name}_{mode}")
            flags = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / f"cache-{mode}")]
            if mode == "release":
                flags.append("--release")
            res = subprocess.run(
                [str(COMPILER), *flags],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (name, mode, res.stdout, res.stderr))
            return exe

        def test_json_logger_redaction(self):
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    exe = self._build("log_redaction", LOG_REDACTION_SOURCE, mode)
                    run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                    self.assertEqual(run.returncode, 0, (mode, run.returncode, run.stdout, run.stderr))
                    raw = run.stdout
                    self.assertNotIn("SHOULD_NOT_APPEAR", raw)
                    for canary in DEFAULT_CANARIES.values():
                        self.assertNotIn(canary, raw)
                    for canary in (
                        "CANARY_EXPLICIT_SENSITIVE_9001",
                        "CANARY_DIRECT_STRUCT_9002",
                        "CANARY_CUSTOM_KEY_9003",
                        "CANARY_PIN_UNDER_EXPLICIT_9004",
                        "CANARY_FORMAT_AUTH_9005",
                    ):
                        self.assertNotIn(canary, raw)

                    lines = [json.loads(line) for line in raw.strip().splitlines()]
                    self.assertEqual(len(lines), 3, raw)

                    rec0 = lines[0]
                    self.assertEqual(rec0["level"], "info")
                    self.assertEqual(rec0["msg"], "default_check")
                    f0 = rec0["fields"]
                    self.assertEqual(f0["method"], "GET")
                    self.assertEqual(f0["custom_secret"], "[REDACTED]")
                    self.assertEqual(f0["session_id"], "[REDACTED]")
                    self.assertEqual(f0["direct_secret"], "[REDACTED]")
                    for key in DEFAULT_CANARIES:
                        self.assertEqual(f0[key], "[REDACTED]", key)

                    rec1 = lines[1]
                    self.assertEqual(rec1["level"], "warn")
                    self.assertEqual(rec1["msg"], "explicit_check")
                    f1 = rec1["fields"]
                    self.assertEqual(f1["Authorization"], "allowed_under_explicit_only")
                    self.assertEqual(f1["X-Custom-Secret"], "[REDACTED]")
                    self.assertEqual(f1["pin"], "[REDACTED]")
                    self.assertEqual(f1["req_id"], "abc-123")

                    rec2 = lines[2]
                    self.assertEqual(rec2["level"], "error")
                    self.assertEqual(rec2["msg"], "format_check")
                    f2 = rec2["fields"]
                    self.assertEqual(f2["authorization"], "[REDACTED]")
                    self.assertEqual(f2["status"], "500")

        def test_diag_and_test_fixtures(self):
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    exe = self._build("diag_and_fixtures", DIAG_AND_TEST_FIXTURES_SOURCE, mode)
                    run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                    self.assertEqual(run.returncode, 0, (mode, run.returncode, run.stdout, run.stderr))

    return [("M4S16DiagTestFixtures", M4S16DiagTestFixtures)]


def _section_runtime_remediation() -> list[tuple[str, type[unittest.TestCase]]]:
    """Wave 2A L1 tests: runtime/panic.c, runtime/crash.c, runtime/args.c regressions."""

    import re
    import shutil
    import subprocess
    import tempfile
    import unittest

    COMPILER = get_compiler()

    CRASH_DUMP_SOURCE = r"""module main;

import std::crash;
import std::env;
import std::string::String;
import std::string::StringView;

fn env_str(name: StringView): String {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s;
            }
            return String::from("");
        },
        err(_) => {
            return String::from("");
        },
    }
}

fn main(): i32 {
    let dir = env_str("AGNI_CRASH_TEST_DIR");
    let bad = env_str("AGNI_CRASH_BAD_DIR");
    if (dir.len() == 0 || bad.len() == 0) {
        return 1;
    }
    match std::crash::dump_now(&bad, .mini, 1) {
        ok() => { return 2; },
        err(_) => {},
    }
    match std::crash::dump_now(&dir, .mini, 1) {
        ok() => {},
        err(_) => { return 3; },
    }
    match std::crash::dump_now(&dir, .mini, 1) {
        ok() => {},
        err(_) => { return 4; },
    }
    return 0;
}
"""

    CONCURRENT_TRACE_SOURCE = r"""module main;

import std::memory::core::AllocError;
import std::thread;

struct Boxed {
    value: i64;
}

fn try_alloc_once(v: i64): i64 fails AllocError {
    let p = try new Boxed { value: v };
    return ok(p.value);
}

fn main(): i32 {
    let h1 = std::thread::spawn_void(fn [](): void {
        for (i in 0..25) {
            let p = new Boxed { value: i as i64 };
            discard try_alloc_once(p.value);
        }
    });
    let h2 = std::thread::spawn_void(fn [](): void {
        for (i in 0..25) {
            let p = new Boxed { value: i as i64 };
            discard try_alloc_once(p.value);
        }
    });
    let h3 = std::thread::spawn_void(fn [](): void {
        for (i in 0..25) {
            let p = new Boxed { value: i as i64 };
            discard try_alloc_once(p.value);
        }
    });
    let h4 = std::thread::spawn_void(fn [](): void {
        for (i in 0..25) {
            let p = new Boxed { value: i as i64 };
            discard try_alloc_once(p.value);
        }
    });
    (move h1).join();
    (move h2).join();
    (move h3).join();
    (move h4).join();
    return 0;
}
"""

    CHILD_REDIRECT_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::env;
import std::io::Read;
import std::process::Command;
import std::string::String;
import std::string::StringView;

fn env_str(name: StringView): String {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s;
            }
            return String::from("");
        },
        err(_) => {
            return String::from("");
        },
    }
}

fn contains_bytes(haystack: Slice<u8>, needle: Slice<u8>): bool {
    if (needle.len() == 0) {
        return true;
    }
    if (haystack.len() < needle.len()) {
        return false;
    }
    for (i in 0..(haystack.len() - needle.len() + 1)) {
        var ok_match = true;
        for (j in 0..needle.len()) {
            if (haystack[i + j] != needle[j]) {
                ok_match = false;
                break;
            }
        }
        if (ok_match) {
            return true;
        }
    }
    return false;
}

fn main(): i32 {
    let py = env_str("AGNI_REDIR_PY");
    if (py.len() == 0) {
        return 1;
    }
    var cmd = Command::new(&py)
        .arg("-c")
        .arg("import sys; sys.stdout.write('DROP_OUT\\n'); sys.stderr.write('KEEP_ERR\\n'); sys.stdout.flush(); sys.stderr.flush()")
        .stdout(.null_io)
        .stderr(.piped);
    var child = match cmd.start() {
        ok(c) => move c,
        err(_) => { return 2; },
    };
    var err_buf = ArrayList<u8>::new();
    var read_ok = false;
    var read_err = false;
    if let err_pipe = child.take_stderr() {
        var pipe = move err_pipe;
        var chunk: u8[64] = [0; 64];
        while (true) {
            var got: usize = 0;
            match pipe.read(&mut chunk[0..64]) {
                ok(n) => {
                    got = n;
                },
                err(_) => {
                    read_err = true;
                    break;
                },
            }
            if (got == 0) {
                read_ok = true;
                break;
            }
            for (i in 0..got) {
                err_buf.push(chunk[i]);
            }
        }
    }
    if (read_err) {
        return 4;
    }
    if (!read_ok) {
        return 3;
    }
    let st = match child.wait() {
        ok(s) => s,
        err(_) => { return 5; },
    };
    if (!st.success()) {
        return 6;
    }
    if (!contains_bytes(err_buf.as_slice(), "KEEP_ERR".bytes())) {
        return 7;
    }
    return 0;
}
"""

    class RuntimeRemediationTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls):
            cls._tmp = tempfile.TemporaryDirectory(prefix="agni-w2a-l1-")
            cls.root = Path(cls._tmp.name)

        @classmethod
        def tearDownClass(cls):
            cls._tmp.cleanup()

        def _build(self, name: str, source: str, extra_args: tuple[str, ...] = ()) -> Path:
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            cmd = [str(COMPILER), "build", str(src), *extra_args, "-o", str(exe)]
            res = subprocess.run(cmd, cwd=REPO_ROOT, capture_output=True, text=True, timeout=180)
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            return exe

        def test_manual_crash_dump_failure_and_pruning(self):
            exe = self._build("crash_dump_prune", CRASH_DUMP_SOURCE)
            dump_dir = self.root / "crash_dir"
            dump_dir.mkdir(exist_ok=True)
            bad_dir = self.root / "missing_crash_dir"
            controls = [
                "keep-user.dmp",
                "keep-user.txt",
                "0000000000000000-100-000001.DMP",
                "ABCDEF0123456789-100-000001.dmp",
                "short-100-000001.dmp",
            ]
            for cname in controls:
                (dump_dir / cname).write_bytes(b"control")
            env = dict(os.environ)
            env["AGNI_CRASH_TEST_DIR"] = str(dump_dir)
            env["AGNI_CRASH_BAD_DIR"] = str(bad_dir)
            run = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, (run.returncode, run.stdout, run.stderr))
            for cname in controls:
                self.assertTrue((dump_dir / cname).is_file(), f"control removed: {cname}")
            suffix = ".dmp" if os.name == "nt" else ".txt"
            pat = re.compile(rf"^[0-9a-f]{{16}}-[0-9]+-[0-9]{{6,}}{re.escape(suffix)}$")
            owned = [p.name for p in dump_dir.iterdir() if pat.match(p.name)]
            self.assertEqual(len(owned), 1, owned)

        def test_concurrent_traced_allocations(self):
            exe = self._build("concurrent_trace", CONCURRENT_TRACE_SOURCE, ("--trace-resources",))
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, (run.returncode, run.stdout, run.stderr))
            alloc_ids: list[int] = []
            free_ids: list[int] = []
            for line in run.stderr.splitlines():
                m_alloc = re.match(r"^agni\.alloc (\d+) ", line)
                if m_alloc:
                    alloc_ids.append(int(m_alloc.group(1)))
                    continue
                m_free = re.match(r"^agni\.free (\d+) ", line)
                if m_free:
                    free_ids.append(int(m_free.group(1)))
            self.assertGreaterEqual(len(alloc_ids), 200)
            self.assertEqual(len(alloc_ids), len(set(alloc_ids)), "duplicate trace allocation IDs")
            self.assertEqual(len(free_ids), len(set(free_ids)), "duplicate trace free IDs")
            self.assertEqual(set(alloc_ids), set(free_ids), "unmatched trace alloc/free IDs")

        def test_child_stream_redirection_null_stdout_piped_stderr(self):
            exe = self._build("child_redir", CHILD_REDIRECT_SOURCE)
            env = dict(os.environ)
            env["AGNI_REDIR_PY"] = sys.executable
            run = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, (run.returncode, run.stdout, run.stderr))

        @unittest.skipIf(os.name == "nt", "POSIX-only runtime/args.c and runtime/crash.c probe")
        def test_posix_spawn_and_crash_edge_cases(self):
            cc = shutil.which("clang") or shutil.which("gcc")
            self.assertIsNotNone(cc)
            probe_src = self.root / "posix_probe.c"
            probe_bin = self.root / "posix_probe"
            probe_src.write_text(
                r"""#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_write_mode = 0, g_write_calls = 0;
static ssize_t mock_write(int fd, const void* buf, size_t n) {
    if (g_write_mode == 1) {
        g_write_calls++;
        if (g_write_calls == 1 && n > 4) return write(fd, buf, 4);
        errno = ENOSPC;
        return -1;
    }
    return write(fd, buf, n);
}
static int g_fail_fa = 0, g_fail_attr = 0;
static int mock_fa_init(posix_spawn_file_actions_t* fa) {
    if (g_fail_fa) { errno = EACCES; return ENOMEM; }
    return posix_spawn_file_actions_init(fa);
}
static int mock_attr_init(posix_spawnattr_t* a) {
    if (g_fail_attr) { errno = EACCES; return EINVAL; }
    return posix_spawnattr_init(a);
}
#define write mock_write
#define posix_spawn_file_actions_init mock_fa_init
#define posix_spawnattr_init mock_attr_init
#include "runtime/panic.c"
#undef write
#undef posix_spawn_file_actions_init
#undef posix_spawnattr_init

static int count_owned(const char* dir) {
    DIR* d = opendir(dir);
    assert(d);
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d))) if (agni_crash_is_report_name(e->d_name)) n++;
    closedir(d);
    return n;
}
static void touch(const char* dir, const char* name) {
    char p[512]; snprintf(p, sizeof(p), "%s/%s", dir, name);
    int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    assert(fd >= 0); close(fd);
}
static void* other_uninstall(void* arg) {
    (void)arg;
    stack_t b, a;
    assert(sigaltstack(NULL, &b) == 0);
    agni_rt_crash_uninstall();
    assert(sigaltstack(NULL, &a) == 0);
    assert(b.ss_sp == a.ss_sp && b.ss_flags == a.ss_flags);
    return NULL;
}
#if defined(__APPLE__)
#define AGNI_TEST_FD_DIR "/dev/fd"
#else
#define AGNI_TEST_FD_DIR "/proc/self/fd"
#endif

int main(int argc, char** argv) {
    assert(argc == 2);
    char d1[1024], d2[1024];
    assert(snprintf(d1, sizeof(d1), "%s/cr357", argv[1]) < (int)sizeof(d1));
    assert(snprintf(d2, sizeof(d2), "%s/cr363", argv[1]) < (int)sizeof(d2));
    assert(mkdir(d1, 0700) == 0);
    assert(mkdir(d2, 0700) == 0);
    g_write_mode = 1;
    assert(agni_rt_crash_dump_now(d1, strlen(d1), 0, 0) == ENOSPC);
    assert(count_owned(d1) == 0);
    g_write_mode = 0;
    assert(agni_rt_crash_dump_now(d1, strlen(d1), 0, 0) == 0);
    assert(count_owned(d1) == 1);

    agni_executable = 1;
    touch(d2, "0000000000000001-1-000001.txt");
    touch(d2, "0000000000000002-1-000002.txt");
    assert(agni_rt_crash_install(d2, strlen(d2), 0, 1) == 0);
    assert(count_owned(d2) == 0);
    assert(agni_rt_crash_dump_now(d2, strlen(d2), 0, 1) == 0);
    assert(count_owned(d2) == 0);
    pthread_t th;
    stack_t owner, owner2;
    assert(sigaltstack(NULL, &owner) == 0 && owner.ss_sp != NULL);
    assert(pthread_create(&th, NULL, other_uninstall, NULL) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(((AgniAltstackHeader*)owner.ss_sp)->magic == AGNI_ALTSTACK_MAGIC);
    assert(agni_rt_crash_install(d2, strlen(d2), 0, 1) == 0);
    assert(sigaltstack(NULL, &owner2) == 0 && owner2.ss_sp == owner.ss_sp);
    agni_rt_crash_uninstall();

    char* const argv_t[] = {(char*)"/bin/true", NULL};
    g_fail_fa = 1; errno = EACCES;
    assert(agni_rt_posix_spawn("/bin/true", argv_t, NULL, NULL, -1, -1, -1, NULL, 0) == -ENOMEM);
    g_fail_fa = 0; g_fail_attr = 1; errno = EACCES;
    assert(agni_rt_posix_spawn("/bin/true", argv_t, NULL, NULL, -1, -1, -1, NULL, 0) == -EINVAL);
    g_fail_attr = 0;

    int saved = dup(1); assert(saved >= 0); close(1);
    int ep[2]; assert(agni_rt_pipe2(ep) == 0);
    char* const argv_e[] = {(char*)"/bin/sh", (char*)"-c", (char*)"echo EOK >&2", NULL};
    int pid = agni_rt_posix_spawn("/bin/sh", argv_e, NULL, NULL, -1, -2, ep[1], NULL, 0);
    assert(pid > 0); close(ep[1]);
    int st = 0; assert(agni_rt_waitpid(pid, 0, &st) == 1 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    char buf[64] = {0}; ssize_t r = read(ep[0], buf, sizeof(buf) - 1);
    close(ep[0]); dup2(saved, 1); close(saved);
    assert(r > 0 && strstr(buf, "EOK") != NULL);

    int pin[2], pout[2]; assert(pipe(pin) == 0 && pipe(pout) == 0); close(pin[1]);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "if [ -e %s/%d ]; then echo LEAK; else echo OK; fi", AGNI_TEST_FD_DIR, pin[0]);
    char* const argv_c[] = {(char*)"/bin/sh", (char*)"-c", cmd, NULL};
    pid = agni_rt_posix_spawn("/bin/sh", argv_c, NULL, NULL, pin[0], pout[1], pout[1], NULL, 0);
    assert(pid > 0); close(pin[0]); close(pout[1]);
    assert(agni_rt_waitpid(pid, 0, &st) == 1 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    memset(buf, 0, sizeof(buf)); r = read(pout[0], buf, sizeof(buf) - 1); close(pout[0]);
    assert(r > 0 && strstr(buf, "OK") != NULL && strstr(buf, "LEAK") == NULL);
    return 0;
}
""",
                encoding="utf-8",
            )
            probe_work = self.root / "posix_probe_work"
            probe_work.mkdir(exist_ok=True)
            c = subprocess.run(
                [cc, "-std=c11", "-O1", f"-I{REPO_ROOT}", "-pthread", str(probe_src), "-o", str(probe_bin)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(c.returncode, 0, (c.stdout, c.stderr))
            r = subprocess.run([str(probe_bin), str(probe_work)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, (r.returncode, r.stdout, r.stderr))

    return [("RuntimeRemediationTests", RuntimeRemediationTests)]


def _section_program_run_remediation() -> list[tuple[str, type[unittest.TestCase]]]:
    """CR-061 / CR-062 / CR-064 regression tests for ProgramRun, ProcessCapture, and Subprocess."""

    import json
    import subprocess

    STREAM_OVER_LIMIT_SOURCE = r"""module main;

import std::io;
import std::string::String;

fn main(): i32 {
    var out_chunk = String::new();
    var err_chunk = String::new();
    var i: usize = 0;
    while (i < 4096) {
        out_chunk.push_str("O");
        err_chunk.push_str("E");
        i += 1;
    }
    var n: usize = 0;
    // 1280 * 4096 = 5 MiB > k_ProgramOutputLimit (4 MiB) on both stdout and stderr.
    while (n < 1280) {
        discard io::print(out_chunk.view());
        discard io::eprint(err_chunk.view());
        n += 1;
    }
    return 0;
}
"""

    STDIN_RUN_SOURCE = r"""module main;

import std::io::stdin;
import std::string::String;

fn main(): i32 {
    var s = String::new();
    var si = stdin();
    match si.read_line_limited(&mut s, 64) {
        ok(n) => {
            if (n == 0) {
                return 10;
            }
            if (s.view() == "hello\n") {
                return 0;
            }
            return 20;
        },
        err(_) => {
            return 30;
        },
    }
}
"""

    FUZZ_ENV_SOURCE = r"""module main;

import std::env;
import std::io;
import std::string::StringView;

fn has_env(name: StringView): bool {
    match env::var_str(name) {
        ok(v) => {
            return v != null;
        },
        err(_) => {
            return true;
        },
    }
}

fn env_equals(name: StringView, expected: StringView): bool {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s.view() == expected;
            }
            return false;
        },
        err(_) => {
            return false;
        },
    }
}

fn fail_env(msg: StringView) {
    discard io::eprintln(msg);
    var n: u8 = 255;
    let one: u8 = 1;
    n += one;
}

fn probe(data: Slice<u8>) {
    discard data.len();
    if (has_env("AGNI_REGISTRY_TOKEN")) {
        fail_env("AGNI_REGISTRY_TOKEN leaked to fuzz child");
    }
    if (!env_equals("AGNI_KEEP_MARKER", "ordinary-value")) {
        fail_env("AGNI_KEEP_MARKER missing or altered in fuzz child");
    }
}

fn main() {}
"""

    class ProgramRunRemediationTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls):
            cls._tmp = tempfile.TemporaryDirectory(prefix="agni-w4-seam-")
            cls.root = Path(cls._tmp.name)

        @classmethod
        def tearDownClass(cls):
            cls._tmp.cleanup()

        def _make_package(self, name: str, source: str) -> Path:
            pkg = self.root / name
            (pkg / "src").mkdir(parents=True, exist_ok=True)
            (pkg / "agni.toml").write_text(
                f'[package]\nname = "{name}"\nversion = "0.1.0"\n',
                encoding="utf-8",
            )
            (pkg / "src" / "main.agni").write_text(source, encoding="utf-8")
            return pkg

        def test_bounded_capture_streams_over_limit_without_temp_files(self):
            pkg = self._make_package("stream_cap", STREAM_OVER_LIMIT_SOURCE)
            build = subprocess.run(
                [str(COMPILER), "build", "--manifest-path", str(pkg / "agni.toml"), "--no-daemon"],
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(build.returncode, 0, (build.stdout, build.stderr))
            cap_tmp = self.root / "cap_tmp"
            cap_tmp.mkdir(exist_ok=True)
            env = dict(os.environ)
            env["TMP"] = str(cap_tmp)
            env["TEMP"] = str(cap_tmp)
            env["TMPDIR"] = str(cap_tmp)
            res = subprocess.run(
                [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml"), "--json", "--no-daemon"],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (res.returncode, res.stderr[:400]))
            payload = json.loads(res.stdout)
            limit = 4 * 1024 * 1024
            self.assertTrue(payload["program_output_truncated"])
            self.assertEqual(len(payload["program_stdout"].encode("utf-8")), limit)
            self.assertEqual(len(payload["program_stderr"].encode("utf-8")), limit)
            self.assertEqual(list(cap_tmp.iterdir()), [], "capture created temporary files on disk")

        def test_run_preserves_stdin_pipe_and_eof(self):
            pkg = self._make_package("run_stdin", STDIN_RUN_SOURCE)
            build = subprocess.run(
                [str(COMPILER), "build", "--manifest-path", str(pkg / "agni.toml"), "--no-daemon"],
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(build.returncode, 0, (build.stdout, build.stderr))
            for mode_args in ([], ["--json"]):
                piped = subprocess.run(
                    [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml"), "--no-daemon", *mode_args],
                    input=b"hello\n",
                    capture_output=True,
                    timeout=120,
                )
                self.assertEqual(piped.returncode, 0, (mode_args, piped.returncode, piped.stdout, piped.stderr))
                eof = subprocess.run(
                    [str(COMPILER), "run", "--manifest-path", str(pkg / "agni.toml"), "--no-daemon", *mode_args],
                    stdin=subprocess.DEVNULL,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(eof.returncode, 10, (mode_args, eof.returncode, eof.stdout, eof.stderr))

        def test_fuzz_strips_registry_token_in_text_and_json_modes(self):
            caps = subprocess.run(
                [str(COMPILER), "capabilities"],
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(caps.returncode, 0, (caps.stdout, caps.stderr))
            cap_json = json.loads(caps.stdout)
            sanitizers = cap_json.get("sanitizers", [])
            if "address,fuzzer" in sanitizers:
                san_arg = "--sanitize=address,fuzzer"
            elif "fuzzer" in sanitizers:
                san_arg = "--sanitize=fuzzer"
            else:
                self.skipTest(f"no fuzzer sanitizer available: {sanitizers}")
            pkg = self._make_package("fuzz_env", FUZZ_ENV_SOURCE)
            env = dict(os.environ)
            env["AGNI_REGISTRY_TOKEN"] = "synthetic-nonsecret-marker"
            env["AGNI_KEEP_MARKER"] = "ordinary-value"
            for mode_args in ([], ["--json"]):
                res = subprocess.run(
                    [
                        str(COMPILER),
                        "fuzz",
                        "main::probe",
                        "--manifest-path",
                        str(pkg / "agni.toml"),
                        san_arg,
                        "--no-daemon",
                        *mode_args,
                        "--",
                        "-runs=1",
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=180,
                )
                self.assertEqual(res.returncode, 0, (mode_args, res.returncode, res.stdout, res.stderr))

    return [("ProgramRunRemediationTests", ProgramRunRemediationTests)]


for _factory in (
    _section_bounded_io,
    _section_root_temp_fs,
    _section_process_async_file,
    _section_text_time_path,
    _section_diag_and_redaction,
    _section_runtime_remediation,
    _section_program_run_remediation,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()

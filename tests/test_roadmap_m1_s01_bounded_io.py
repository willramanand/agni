"""M1-S01 tests: std::io bounded readers, writers, strict collectors, and Stdin.read_line_limited."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def _default_compiler() -> Path:
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        return Path(sys.argv[1]).resolve()
    env_c = os.environ.get("AGNI_CLI")
    if env_c and Path(env_c).is_file():
        return Path(env_c).resolve()
    root = Path(__file__).resolve().parents[1]
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = root / build_dir / "bin" / exe
        if candidate.is_file():
            return candidate.resolve()
        candidate = root / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (root / "build-release" / "bin" / exe).resolve()


REPO_ROOT = Path(__file__).resolve().parents[1]
COMPILER = _default_compiler()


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
    var lrr = LimitedReader::new(rref, 4);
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


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        sys.argv.pop(1)
    unittest.main()

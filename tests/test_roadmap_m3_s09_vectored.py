"""M3-S09 tests: IoSlice, IoSliceMut, read_vectored, write_vectored, write_all_vectored, BufWriter vectored, and File.copy_range_to."""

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


MAIN_TEST_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::context::Context;
import std::env;
import std::fs::CopyRangeError;
import std::fs::File;
import std::fs::OpenOptions;
import std::fs::root as fs_root;
import std::io;
import std::io::BufWriter;
import std::io::ByteWriter;
import std::io::ErrorKind;
import std::io::IoError;
import std::io::IoSlice;
import std::io::IoSliceMut;
import std::io::Read;
import std::io::ReadRef;
import std::io::SeekFrom;
import std::io::SliceReader;
import std::io::VectoredRead;
import std::io::VectoredWrite;
import std::io::VectoredWriteError;
import std::io::Write;
import std::io::WriteRef;
import std::io::write_all_vectored;
import std::net::SocketAddr;
import std::net::TcpListener;
import std::net::TcpStream;
import std::path::Path;
import std::string::String;
import std::string::StringView;
import std::test::ShortWriter;

fn kind_tag(k: ErrorKind): i32 {
    return match k {
        .interrupted => 1,
        .write_zero => 2,
        .broken_pipe => 3,
        .invalid_input => 4,
        .other => 5,
        _ => 99,
    };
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

fn fail_code(code: i32): i32 {
    return code;
}

// Scripted vectored writer: supports per-call byte limits, injected interrupted, zero-write,
// and terminal error reporting.
struct ScriptedVectoredWriter: Write, VectoredWrite {
    out: ArrayList<u8>;
    calls: usize;
    vectored_calls: usize;
    interrupt_at: usize;
    fail_at: usize;
    fail_kind: ErrorKind;
    zero_at: usize;
    step_limit: usize;
}

fn ScriptedVectoredWriter::new(step_limit: usize): Self {
    return ScriptedVectoredWriter {
        out: ArrayList<u8>::new(),
        calls: 0,
        vectored_calls: 0,
        interrupt_at: 999999,
        fail_at: 999999,
        fail_kind: ErrorKind::other,
        zero_at: 999999,
        step_limit: step_limit,
    };
}

pub mut fn ScriptedVectoredWriter::Write.write(bytes: Slice<u8>): usize fails IoError {
    let op = self.calls;
    self.calls += 1;
    if (op == self.interrupt_at) {
        return err(IoError { kind: ErrorKind::interrupted, code: 0 });
    }
    if (op == self.zero_at) {
        return ok(0);
    }
    if (op == self.fail_at) {
        return err(IoError { kind: self.fail_kind, code: 0 });
    }
    var n = bytes.len();
    if (self.step_limit > 0 && n > self.step_limit) {
        n = self.step_limit;
    }
    self.out.extend_from_slice(bytes[0..n]);
    return ok(n);
}

pub mut fn ScriptedVectoredWriter::VectoredWrite.write_vectored(bufs: Slice<IoSlice>): usize fails IoError {
    let op = self.calls;
    self.calls += 1;
    self.vectored_calls += 1;
    if (op == self.interrupt_at) {
        return err(IoError { kind: ErrorKind::interrupted, code: 0 });
    }
    if (op == self.zero_at) {
        return ok(0);
    }
    if (op == self.fail_at) {
        return err(IoError { kind: self.fail_kind, code: 0 });
    }
    var remaining = self.step_limit;
    let bounded = self.step_limit > 0;
    var total: usize = 0;
    var i: usize = 0;
    while (i < bufs.len()) {
        let seg = bufs[i].as_slice();
        if (!seg.is_empty()) {
            var take = seg.len();
            if (bounded && take > remaining) {
                take = remaining;
            }
            if (take > 0) {
                self.out.extend_from_slice(seg[0..take]);
                total += take;
                if (bounded) {
                    remaining -= take;
                    if (remaining == 0) {
                        return ok(total);
                    }
                }
            }
        }
        i += 1;
    }
    return ok(total);
}

fn test_io_slice_ops(): i32 {
    let raw: u8[5] = [10, 20, 30, 40, 50];
    var s = IoSlice::new(raw[0..5]);
    if (s.len() != 5 || s.is_empty()) {
        return fail_code(1);
    }
    s.advance(2);
    if (s.len() != 3 || !bytes_eq(s.as_slice(), raw[2..5])) {
        return fail_code(2);
    }
    s.advance(99);
    if (s.len() != 0 || !s.is_empty()) {
        return fail_code(3);
    }

    var mraw: u8[5] = [1, 2, 3, 4, 5];
    var sm = IoSliceMut::new(mraw[0..5]);
    if (sm.len() != 5 || sm.is_empty()) {
        return fail_code(4);
    }
    sm.advance(1);
    if (sm.len() != 4 || sm.as_slice()[0] != 2) {
        return fail_code(5);
    }
    let ms = sm.as_mut_slice();
    ms[0] = 99;
    if (sm.as_slice()[0] != 99) {
        return fail_code(6);
    }
    sm.advance(10);
    if (sm.len() != 0 || !sm.is_empty()) {
        return fail_code(7);
    }
    if (mraw[1] != 99) {
        return fail_code(8);
    }
    return 0;
}

fn test_segment_counts_and_short_writer(): i32 {
    // 1 segment
    let e0: u8[0] = [];
    let s1: u8[5] = [65, 66, 67, 68, 69];
    let one: IoSlice[1] = [IoSlice::new(s1[0..5])];
    var sw1 = ShortWriter::new(2);
    let n1 = match write_all_vectored(&mut sw1, one[0..1]) {
        ok(n) => n,
        err(_) => { return fail_code(10); },
    };
    if (n1 != 5 || !bytes_eq(sw1.written_bytes(), s1[0..5])) {
        return fail_code(11);
    }

    // 2 segments with leading, middle, trailing empties (total 5 entries)
    let a: u8[3] = [1, 2, 3];
    let b: u8[4] = [4, 5, 6, 7];
    let two: IoSlice[5] = [
        IoSlice::new(e0[0..0]),
        IoSlice::new(a[0..3]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(b[0..4]),
        IoSlice::new(e0[0..0]),
    ];
    var sw2 = ShortWriter::new(2);
    let n2 = match write_all_vectored(&mut sw2, two[0..5]) {
        ok(n) => n,
        err(_) => { return fail_code(12); },
    };
    let exp2: u8[7] = [1, 2, 3, 4, 5, 6, 7];
    if (n2 != 7 || !bytes_eq(sw2.written_bytes(), exp2[0..7])) {
        return fail_code(13);
    }
    // Verify caller slice untouched.
    if (two[1].len() != 3 || two[3].len() != 4) {
        return fail_code(14);
    }

    // 8 non-empty segments with interspersed empties
    var data8 = ArrayList<u8>::new();
    var i: usize = 0;
    while (i < 8) {
        var j: usize = 0;
        while (j < 5) {
            data8.push(((i * 7 + j) % 251) as u8);
            j += 1;
        }
        i += 1;
    }
    let d8 = data8.as_slice();
    let eight: IoSlice[11] = [
        IoSlice::new(e0[0..0]),
        IoSlice::new(d8[0..5]),
        IoSlice::new(d8[5..10]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(d8[10..15]),
        IoSlice::new(d8[15..20]),
        IoSlice::new(d8[20..25]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(d8[25..30]),
        IoSlice::new(d8[30..35]),
        IoSlice::new(d8[35..40]),
    ];
    var sw8 = ShortWriter::new(3);
    let n8 = match write_all_vectored(&mut sw8, eight[0..11]) {
        ok(n) => n,
        err(_) => { return fail_code(15); },
    };
    if (n8 != 40 || !bytes_eq(sw8.written_bytes(), d8)) {
        return fail_code(16);
    }

    // All empty segments -> 0 bytes written, no error
    let only_empty: IoSlice[3] = [
        IoSlice::new(e0[0..0]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(e0[0..0]),
    ];
    var sw_e = ShortWriter::new(1);
    let ne = match write_all_vectored(&mut sw_e, only_empty[0..3]) {
        ok(n) => n,
        err(_) => { return fail_code(17); },
    };
    if (ne != 0 || sw_e.writes_performed() != 0) {
        return fail_code(18);
    }

    // ShortWriter with injected interrupted + terminal error mid-segment
    var sw_err = ShortWriter::new(2).with_error_at(2, IoError { kind: ErrorKind::interrupted, code: 0 });
    let err_res = write_all_vectored(&mut sw_err, two[0..5]);
    match err_res {
        ok(n) => {
            if (n != 7 || !bytes_eq(sw_err.written_bytes(), exp2[0..7])) {
                return fail_code(19);
            }
        },
        err(_) => { return fail_code(20); },
    }

    var sw_fail = ShortWriter::new(2).with_error_at(2, IoError { kind: ErrorKind::broken_pipe, code: 0 });
    match write_all_vectored(&mut sw_fail, two[0..5]) {
        ok(_) => { return fail_code(21); },
        err(e) => {
            if (kind_tag(e.error.kind) != kind_tag(ErrorKind::broken_pipe)) {
                return fail_code(22);
            }
            if (e.bytes_written != 3) {
                return fail_code(23);
            }
            if (!bytes_eq(sw_fail.written_bytes(), exp2[0..3])) {
                return fail_code(24);
            }
        },
    }

    // Custom ScriptedVectoredWriter: short write across multiple segments + mid-segment + interrupt + error
    var sv = ScriptedVectoredWriter::new(5);
    sv.interrupt_at = 1;
    sv.fail_at = 3;
    sv.fail_kind = ErrorKind::broken_pipe;
    let d8_segs: IoSlice[8] = [
        IoSlice::new(d8[0..5]),
        IoSlice::new(d8[5..10]),
        IoSlice::new(d8[10..15]),
        IoSlice::new(d8[15..20]),
        IoSlice::new(d8[20..25]),
        IoSlice::new(d8[25..30]),
        IoSlice::new(d8[30..35]),
        IoSlice::new(d8[35..40]),
    ];
    match write_all_vectored(&mut sv, d8_segs[0..8]) {
        ok(_) => { return fail_code(25); },
        err(e) => {
            if (kind_tag(e.error.kind) != kind_tag(ErrorKind::broken_pipe)) {
                return fail_code(26);
            }
            if (e.bytes_written != 10) {
                return fail_code(27);
            }
            if (!bytes_eq(sv.out.as_slice(), d8[0..10])) {
                return fail_code(28);
            }
        },
    }

    // ScriptedVectoredWriter with mid-segment step (step_limit = 7 across 5-byte segments)
    var sv2 = ScriptedVectoredWriter::new(7);
    sv2.interrupt_at = 2;
    let nv2 = match write_all_vectored(&mut sv2, d8_segs[0..8]) {
        ok(n) => n,
        err(_) => { return fail_code(29); },
    };
    if (nv2 != 40 || !bytes_eq(sv2.out.as_slice(), d8)) {
        return fail_code(30);
    }

    // write_zero rejection with exact progress
    var svz = ScriptedVectoredWriter::new(6);
    svz.zero_at = 1;
    match write_all_vectored(&mut svz, d8_segs[0..8]) {
        ok(_) => { return fail_code(31); },
        err(e) => {
            if (kind_tag(e.error.kind) != kind_tag(ErrorKind::write_zero)) {
                return fail_code(32);
            }
            if (e.bytes_written != 6) {
                return fail_code(33);
            }
        },
    }

    // 72 non-empty segments + interspersed empties (exceeds 64-entry internal stack window!)
    var big = ArrayList<u8>::new();
    i = 0;
    while (i < 72 * 4) {
        big.push(((i * 13 + 5) % 251) as u8);
        i += 1;
    }
    let big_s = big.as_slice();
    var segs_many: IoSlice[82] = [IoSlice::new(e0[0..0]); 82];
    var m_cnt: usize = 0;
    segs_many[m_cnt] = IoSlice::new(e0[0..0]);
    m_cnt += 1;
    i = 0;
    while (i < 72) {
        if (i % 9 == 0) {
            segs_many[m_cnt] = IoSlice::new(e0[0..0]);
            m_cnt += 1;
        }
        segs_many[m_cnt] = IoSlice::new(big_s[(i * 4)..((i + 1) * 4)]);
        m_cnt += 1;
        i += 1;
    }
    segs_many[m_cnt] = IoSlice::new(e0[0..0]);
    m_cnt += 1;
    var sv_big = ScriptedVectoredWriter::new(17);
    let nbig = match write_all_vectored(&mut sv_big, segs_many[0..m_cnt]) {
        ok(n) => n,
        err(_) => { return fail_code(34); },
    };
    if (nbig != (72 * 4) as u64 || !bytes_eq(sv_big.out.as_slice(), big_s)) {
        return fail_code(35);
    }
    return 0;
}

fn test_slice_reader_byte_writer_refs_and_buf_writer(): i32 {
    let e0: u8[0] = [];
    let src_data: u8[10] = [10, 11, 12, 13, 14, 15, 16, 17, 18, 19];
    var sr = SliceReader::new(src_data[0..10]);
    var b0: u8[0] = [];
    var b1: u8[3] = [0; 3];
    var b2: u8[0] = [];
    var b3: u8[4] = [0; 4];
    var b4: u8[5] = [0; 5];
    var rbufs: IoSliceMut[5] = [
        IoSliceMut::new(b0[0..0]),
        IoSliceMut::new(b1[0..3]),
        IoSliceMut::new(b2[0..0]),
        IoSliceMut::new(b3[0..4]),
        IoSliceMut::new(b4[0..5]),
    ];
    let rgot = match sr.read_vectored(rbufs[0..5]) {
        ok(n) => n,
        err(_) => { return fail_code(40); },
    };
    if (rgot != 10) {
        return fail_code(41);
    }
    if (!bytes_eq(b1[0..3], src_data[0..3])) {
        return fail_code(42);
    }
    if (!bytes_eq(b3[0..4], src_data[3..7])) {
        return fail_code(43);
    }
    if (!bytes_eq(b4[0..3], src_data[7..10])) {
        return fail_code(44);
    }

    // ReadRef wraps plain `&mut Read` and falls back via `default_read_vectored` (first non-empty buffer).
    var sr2 = SliceReader::new(src_data[0..10]);
    var c1: u8[4] = [0; 4];
    var c2: u8[6] = [0; 6];
    var cbufs: IoSliceMut[2] = [IoSliceMut::new(c1[0..4]), IoSliceMut::new(c2[0..6])];
    var rr = ReadRef::new(&mut sr2);
    let rgot2 = match rr.read_vectored(cbufs[0..2]) {
        ok(n) => n,
        err(_) => { return fail_code(45); },
    };
    if (rgot2 != 4 || !bytes_eq(c1[0..4], src_data[0..4])) {
        return fail_code(46);
    }

    // ByteWriter::Write.write_vectored
    var bw_mem = ByteWriter::new();
    let ws: IoSlice[4] = [
        IoSlice::new(e0[0..0]),
        IoSlice::new(src_data[0..4]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(src_data[4..10]),
    ];
    let wmem = match bw_mem.write_vectored(ws[0..4]) {
        ok(n) => n,
        err(_) => { return fail_code(47); },
    };
    if (wmem != 10 || !bytes_eq(bw_mem.as_bytes(), src_data[0..10])) {
        return fail_code(48);
    }

    // WriteRef wraps plain `&mut Write` and falls back via `default_write_vectored` (calling `write`).
    var sv_ref = ScriptedVectoredWriter::new(0);
    var wr = WriteRef::new(&mut sv_ref);
    let wref_n = match write_all_vectored(&mut wr, ws[0..4]) {
        ok(n) => n,
        err(_) => { return fail_code(49); },
    };
    if (wref_n != 10 || sv_ref.calls != 2 || sv_ref.vectored_calls != 0 || !bytes_eq(sv_ref.out.as_slice(), src_data[0..10])) {
        return fail_code(50);
    }

    // BufWriter coalescing small segments (0 inner calls until finish)
    var inner = ScriptedVectoredWriter::new(0);
    var bw = BufWriter::with_capacity(16, move inner);
    let small: IoSlice[3] = [
        IoSlice::new(src_data[0..3]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(src_data[3..6]),
    ];
    let sm_n = match bw.write_vectored(small[0..3]) {
        ok(n) => n,
        err(_) => {
            discard (move bw).abort();
            return fail_code(51);
        },
    };
    if (sm_n != 6 || bw.buffered() != 6 || bw.get_ref().calls != 0) {
        discard (move bw).abort();
        return fail_code(52);
    }
    // Now write payload >= buffer capacity (16 bytes): must flush 6 buffered bytes then delegate vectored!
    var big1: u8[10] = [20, 21, 22, 23, 24, 25, 26, 27, 28, 29];
    var big2: u8[10] = [30, 31, 32, 33, 34, 35, 36, 37, 38, 39];
    let large: IoSlice[3] = [
        IoSlice::new(big1[0..10]),
        IoSlice::new(e0[0..0]),
        IoSlice::new(big2[0..10]),
    ];
    let lg_n = match bw.write_vectored(large[0..3]) {
        ok(n) => n,
        err(_) => {
            discard (move bw).abort();
            return fail_code(53);
        },
    };
    if (lg_n != 20 || bw.buffered() != 0 || bw.get_ref().vectored_calls != 1) {
        discard (move bw).abort();
        return fail_code(54);
    }
    let finished = match (move bw).finish() {
        ok(w) => move w,
        err(fe) => {
            discard (move fe).abort();
            return fail_code(55);
        },
    };
    var expected = ArrayList<u8>::new();
    expected.extend_from_slice(src_data[0..6]);
    expected.extend_from_slice(big1[0..10]);
    expected.extend_from_slice(big2[0..10]);
    if (!bytes_eq(finished.out.as_slice(), expected.as_slice())) {
        return fail_code(56);
    }

    // BufWriter line_flushed mode across segments
    var line_inner = ScriptedVectoredWriter::new(0);
    var lw = BufWriter::line_flushed(move line_inner);
    let lp1: u8[3] = [97, 98, 10]; // "ab\n"
    let lp2: u8[2] = [99, 100]; // "cd"
    let lsegs: IoSlice[2] = [IoSlice::new(lp1[0..3]), IoSlice::new(lp2[0..2])];
    let ln = match lw.write_vectored(lsegs[0..2]) {
        ok(n) => n,
        err(_) => {
            discard (move lw).abort();
            return fail_code(57);
        },
    };
    if (ln != 5 || lw.buffered() != 2 || !bytes_eq(lw.get_ref().out.as_slice(), lp1[0..3])) {
        discard (move lw).abort();
        return fail_code(58);
    }
    let lfin = match (move lw).finish() {
        ok(w) => move w,
        err(fe) => {
            discard (move fe).abort();
            return fail_code(59);
        },
    };
    let lexp: u8[5] = [97, 98, 10, 99, 100];
    if (!bytes_eq(lfin.out.as_slice(), lexp[0..5])) {
        return fail_code(60);
    }
    return 0;
}

fn test_file_vectored_and_copy_range(dir_view: StringView): i32 {
    let vec_path = Path::from(dir_view).view().join("vec.bin");

    let e0: u8[0] = [];
    // 70 segments of 13 bytes each = 910 bytes (exceeds 64-entry POSIX IoVec cap!)
    var payload = ArrayList<u8>::new();
    var i: usize = 0;
    while (i < 70 * 13) {
        payload.push(((i * 31 + 7) % 251) as u8);
        i += 1;
    }
    let ps = payload.as_slice();
    var wsegs: IoSlice[75] = [IoSlice::new(e0[0..0]); 75];
    var w_cnt: usize = 0;
    wsegs[w_cnt] = IoSlice::new(e0[0..0]);
    w_cnt += 1;
    i = 0;
    while (i < 70) {
        if (i == 3 || i == 35 || i == 69) {
            wsegs[w_cnt] = IoSlice::new(e0[0..0]);
            w_cnt += 1;
        }
        wsegs[w_cnt] = IoSlice::new(ps[(i * 13)..((i + 1) * 13)]);
        w_cnt += 1;
        i += 1;
    }
    wsegs[w_cnt] = IoSlice::new(e0[0..0]);
    w_cnt += 1;

    var w_res: i32 = 0;
    {
        var wf = match File::create(vec_path.view()) {
            ok(f) => move f,
            err(_) => { return fail_code(70); },
        };
        let written = match write_all_vectored(&mut wf, wsegs[0..w_cnt]) {
            ok(n) => n,
            err(_) => { return fail_code(71); },
        };
        if (written != (70 * 13) as u64) {
            return fail_code(72);
        }
        match wf.flush() {
            ok() => {},
            err(_) => { return fail_code(73); },
        }
        w_res = 0;
    }
    if (w_res != 0) {
        return w_res;
    }

    // Read back with read_vectored using 1, 2, and 70+ segments (with empties interspersed).
    {
        var rf = match File::open(vec_path.view()) {
            ok(f) => move f,
            err(_) => { return fail_code(74); },
        };
        var out_data = ArrayList<u8>::new();
        out_data.resize_zeroed(70 * 13);
        var rb_empty1: u8[0] = [];
        var rb_empty2: u8[0] = [];
        var r_done: usize = 0;
        while (r_done < 70 * 13) {
            var seg_a: u8[11] = [0; 11];
            var seg_b: u8[23] = [0; 23];
            var rbufs: IoSliceMut[4] = [
                IoSliceMut::new(rb_empty1[0..0]),
                IoSliceMut::new(seg_a[0..11]),
                IoSliceMut::new(rb_empty2[0..0]),
                IoSliceMut::new(seg_b[0..23]),
            ];
            let got = match rf.read_vectored(rbufs[0..4]) {
                ok(n) => n,
                err(_) => { return fail_code(75); },
            };
            if (got == 0) {
                return fail_code(76);
            }
            let copy_a = if (got < 11) { got } else { 11 };
            var ci: usize = 0;
            while (ci < copy_a) {
                out_data[r_done + ci] = seg_a[ci];
                ci += 1;
            }
            if (got > 11) {
                let copy_b = got - 11;
                ci = 0;
                while (ci < copy_b) {
                    out_data[r_done + 11 + ci] = seg_b[ci];
                    ci += 1;
                }
            }
            r_done += got;
        }
        if (!bytes_eq(out_data.as_slice(), ps)) {
            return fail_code(77);
        }
        // Verify EOF returns 0
        var eof_buf: u8[8] = [0; 8];
        var eof_vec: IoSliceMut[1] = [IoSliceMut::new(eof_buf[0..8])];
        match rf.read_vectored(eof_vec[0..1]) {
            ok(n) => {
                if (n != 0) {
                    return fail_code(78);
                }
            },
            err(_) => { return fail_code(79); },
        }
    }

    // ---- File.copy_range_to tests ----
    let src_path = Path::from(dir_view).view().join("src_large.bin");
    let dst_path = Path::from(dir_view).view().join("dst_large.bin");

    let TOTAL_LEN: usize = 200000; // > 3 * 64 KiB chunks
    var big_src = ArrayList<u8>::new();
    big_src.reserve(TOTAL_LEN);
    i = 0;
    while (i < TOTAL_LEN) {
        big_src.push(((i * 17 + 3) % 253) as u8);
        i += 1;
    }
    {
        var src_init = match File::create(src_path.view()) {
            ok(f) => move f,
            err(_) => { return fail_code(80); },
        };
        match io::write_all(&mut src_init, big_src.as_slice()) {
            ok() => {},
            err(_) => { return fail_code(81); },
        }
    }

    var dst_fill = ArrayList<u8>::new();
    dst_fill.reserve(TOTAL_LEN + 200);
    i = 0;
    while (i < TOTAL_LEN + 200) {
        dst_fill.push(0xAA);
        i += 1;
    }
    {
        var dst_init = match File::create(dst_path.view()) {
            ok(f) => move f,
            err(_) => { return fail_code(82); },
        };
        match io::write_all(&mut dst_init, dst_fill.as_slice()) {
            ok() => {},
            err(_) => { return fail_code(83); },
        }
    }

    var ro = OpenOptions::new();
    ro.read = true;
    var src_f = match File::open_with(src_path.view(), &ro) {
        ok(f) => move f,
        err(_) => { return fail_code(84); },
    };
    var rw = OpenOptions::new();
    rw.read = true;
    rw.write = true;
    var dst_f = match File::open_with(dst_path.view(), &rw) {
        ok(f) => move f,
        err(_) => { return fail_code(85); },
    };

    // Set non-zero cursors to verify cursor preservation across copy_range_to!
    match src_f.seek(SeekFrom::start { offset: 1234 }) {
        ok(_p) => {},
        err(_) => { return fail_code(86); },
    }
    match dst_f.seek(SeekFrom::start { offset: 5678 }) {
        ok(_p) => {},
        err(_) => { return fail_code(87); },
    }

    // 1. Zero-length copy
    let zc = match src_f.copy_range_to(&mut dst_f, 10, 20, 0) {
        ok(n) => n,
        err(_) => { return fail_code(88); },
    };
    if (zc != 0) {
        return fail_code(89);
    }

    // 2. Invalid offset (u64::MAX)
    match src_f.copy_range_to(&mut dst_f, ~(0 as u64), 0, 10) {
        ok(_) => { return fail_code(90); },
        err(ce) => {
            let err_typed: CopyRangeError = ce;
            if (kind_tag(err_typed.error.kind) != kind_tag(ErrorKind::invalid_input) || err_typed.bytes_copied != 0) {
                return fail_code(91);
            }
        },
    }

    // 3. Large multi-chunk exact slice copy (180000 bytes from offset 1000 to offset 100)
    let copied = match src_f.copy_range_to(&mut dst_f, 1000, 100, 180000) {
        ok(n) => n,
        err(_) => { return fail_code(92); },
    };
    if (copied != 180000) {
        return fail_code(93);
    }

    // 4. EOF shorter than len (from offset TOTAL_LEN - 500 requesting 5000 bytes -> 500)
    let eof_c = match src_f.copy_range_to(&mut dst_f, (TOTAL_LEN - 500) as u64, 190000, 5000) {
        ok(n) => n,
        err(_) => { return fail_code(94); },
    };
    if (eof_c != 500) {
        return fail_code(95);
    }

    // Verify both cursors preserved!
    let sp = match src_f.stream_position() {
        ok(p) => p,
        err(_) => { return fail_code(96); },
    };
    let dp = match dst_f.stream_position() {
        ok(p) => p,
        err(_) => { return fail_code(97); },
    };
    if (sp != 1234 || dp != 5678) {
        return fail_code(98);
    }

    // Read back entire destination and verify exact byte-for-byte contents.
    match dst_f.seek(SeekFrom::start { offset: 0 }) {
        ok(_p) => {},
        err(_) => { return fail_code(99); },
    }
    var dst_read = ArrayList<u8>::new();
    match io::read_to_end(&mut dst_f, &mut dst_read) {
        ok(_n) => {},
        err(_) => { return fail_code(100); },
    }
    let ds = dst_read.as_slice();
    if (ds.len() != TOTAL_LEN + 200) {
        return fail_code(101);
    }
    // Untouched prefix [0..100)
    i = 0;
    while (i < 100) {
        if (ds[i] != 0xAA) {
            return fail_code(102);
        }
        i += 1;
    }
    // Multi-chunk copied slice [100..180100) == big_src[1000..181000)
    if (!bytes_eq(ds[100..180100], big_src.as_slice()[1000..181000])) {
        return fail_code(103);
    }
    // Untouched gap [180100..190000)
    i = 180100;
    while (i < 190000) {
        if (ds[i] != 0xAA) {
            return fail_code(104);
        }
        i += 1;
    }
    // EOF tail copied slice [190000..190500) == big_src[TOTAL_LEN-500..TOTAL_LEN)
    if (!bytes_eq(ds[190000..190500], big_src.as_slice()[(TOTAL_LEN - 500)..TOTAL_LEN])) {
        return fail_code(105);
    }
    // Untouched suffix [190500..TOTAL_LEN+200)
    i = 190500;
    while (i < TOTAL_LEN + 200) {
        if (ds[i] != 0xAA) {
            return fail_code(106);
        }
        i += 1;
    }

    return 0;
}

fn test_tcp_vectored_roundtrip(): i32 {
    let ctx = Context::none();
    let bind_addr = SocketAddr::v4(127, 0, 0, 1, 0);
    var listener = match TcpListener::bind(bind_addr) {
        ok(l) => move l,
        err(_) => { return fail_code(110); },
    };
    let local_addr = match listener.local_addr() {
        ok(a) => a,
        err(_) => { return fail_code(111); },
    };
    var client = match TcpStream::connect(&ctx, local_addr) {
        ok(s) => move s,
        err(_) => { return fail_code(112); },
    };
    let pair = match listener.accept() {
        ok(p) => move p,
        err(_) => { return fail_code(113); },
    };
    var server = move pair.0;

    // 70 non-empty segments of 11 bytes each = 770 bytes (exceeds 64-entry iovec/WSABUF cap!)
    var payload = ArrayList<u8>::new();
    var i: usize = 0;
    while (i < 70 * 11) {
        payload.push(((i * 23 + 9) % 251) as u8);
        i += 1;
    }
    let ps = payload.as_slice();
    let e0: u8[0] = [];
    var wsegs: IoSlice[75] = [IoSlice::new(e0[0..0]); 75];
    var w_cnt: usize = 0;
    wsegs[w_cnt] = IoSlice::new(e0[0..0]);
    w_cnt += 1;
    i = 0;
    while (i < 70) {
        if (i == 5 || i == 33 || i == 68) {
            wsegs[w_cnt] = IoSlice::new(e0[0..0]);
            w_cnt += 1;
        }
        wsegs[w_cnt] = IoSlice::new(ps[(i * 11)..((i + 1) * 11)]);
        w_cnt += 1;
        i += 1;
    }
    wsegs[w_cnt] = IoSlice::new(e0[0..0]);
    w_cnt += 1;

    // All-empty write_vectored returns 0 without error
    let empty_only: IoSlice[2] = [IoSlice::new(e0[0..0]), IoSlice::new(e0[0..0])];
    match client.write_vectored(empty_only[0..2]) {
        ok(n) => {
            if (n != 0) {
                return fail_code(114);
            }
        },
        err(_) => { return fail_code(115); },
    }

    let sent = match write_all_vectored(&mut client, wsegs[0..w_cnt]) {
        ok(n) => n,
        err(_) => { return fail_code(116); },
    };
    if (sent != (70 * 11) as u64) {
        return fail_code(117);
    }

    var got_data = ArrayList<u8>::new();
    got_data.resize_zeroed(70 * 11);
    var re0: u8[0] = [];
    var re1: u8[0] = [];
    var r_done: usize = 0;
    while (r_done < 70 * 11) {
        var seg_a: u8[9] = [0; 9];
        var seg_b: u8[17] = [0; 17];
        var rbufs: IoSliceMut[4] = [
            IoSliceMut::new(re0[0..0]),
            IoSliceMut::new(seg_a[0..9]),
            IoSliceMut::new(re1[0..0]),
            IoSliceMut::new(seg_b[0..17]),
        ];
        let got = match server.read_vectored(rbufs[0..4]) {
            ok(n) => n,
            err(_) => { return fail_code(118); },
        };
        if (got == 0) {
            return fail_code(119);
        }
        let copy_a = if (got < 9) { got } else { 9 };
        var ci: usize = 0;
        while (ci < copy_a) {
            got_data[r_done + ci] = seg_a[ci];
            ci += 1;
        }
        if (got > 9) {
            let copy_b = got - 9;
            ci = 0;
            while (ci < copy_b) {
                got_data[r_done + 9 + ci] = seg_b[ci];
                ci += 1;
            }
        }
        r_done += got;
    }
    if (!bytes_eq(got_data.as_slice(), ps)) {
        return fail_code(120);
    }
    return 0;
}

fn main(): i32 {
    let args = env::args();
    if (args.len() < 2) {
        return 200;
    }
    var dir_list = ArrayList<u8>::new();
    dir_list.extend_from_slice(args[1].as_bytes());
    let dir_str = match String::from_utf8(move dir_list) {
        ok(s) => move s,
        err(_) => { return 201; },
    };
    let dir = dir_str.view();
    let r1 = test_io_slice_ops();
    if (r1 != 0) {
        return r1;
    }
    let r2 = test_segment_counts_and_short_writer();
    if (r2 != 0) {
        return r2;
    }
    let r3 = test_slice_reader_byte_writer_refs_and_buf_writer();
    if (r3 != 0) {
        return r3;
    }
    let r4 = test_file_vectored_and_copy_range(dir);
    if (r4 != 0) {
        return r4;
    }
    return test_tcp_vectored_roundtrip();
}
"""


class RoadmapM3S09VectoredTests(unittest.TestCase):
    def _build_and_run(self, source: str, run_args: list[str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory(prefix="agni_m3_s09_build_") as tmp:
            src = Path(tmp) / "main.agni"
            exe = Path(tmp) / ("main.exe" if os.name == "nt" else "main")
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

    def test_vectored_and_copy_range(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni_m3_s09_data_") as data_tmp:
            proc = self._build_and_run(MAIN_TEST_SOURCE, [data_tmp])
            self.assertEqual(
                proc.returncode,
                0,
                f"test binary failed (rc={proc.returncode}):\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
            )


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()

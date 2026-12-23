"""M4-S13 tests: JSON StreamReader & duplicate rejection, archive hardening, regex limits."""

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


JSON_STREAM_TEST_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::io::error::IoError;
import std::io::stream::BufRead;
import std::json::Duplicates;
import std::json::Error;
import std::json::ErrorKind;
import std::json::Options;
import std::json::Reader;
import std::json::StreamReader;
import std::json::Surrogates;
import std::json::Token;
import std::string::String;
import std::string::StringView;

// BufRead that exposes at most 1 byte per fill_buf() call.
pub ref struct OneByteBufRead: BufRead {
    data: Slice<u8>;
    pos: usize;
}

fn OneByteBufRead::new(data: Slice<u8>): Self {
    return OneByteBufRead { data: data, pos: 0 };
}

pub mut fn OneByteBufRead.fill_buf(): Slice<u8> fails IoError {
    if (self.pos >= self.data.len()) {
        return ok(self.data[self.data.len()..self.data.len()]);
    }
    return ok(self.data[self.pos..self.pos + 1]);
}

pub mut fn OneByteBufRead.consume(amt: usize) {
    if (amt > 0 && self.pos < self.data.len()) {
        self.pos += 1;
    }
}

// BufRead that splits `data` at a single explicit cut index.
pub ref struct SplitBufRead: BufRead {
    data: Slice<u8>;
    pos: usize;
    cut: usize;
}

fn SplitBufRead::new(data: Slice<u8>, cut: usize): Self {
    return SplitBufRead { data: data, pos: 0, cut: cut };
}

pub mut fn SplitBufRead.fill_buf(): Slice<u8> fails IoError {
    if (self.pos >= self.data.len()) {
        return ok(self.data[self.data.len()..self.data.len()]);
    }
    if (self.pos < self.cut) {
        return ok(self.data[self.pos..self.cut]);
    }
    return ok(self.data[self.pos..self.data.len()]);
}

pub mut fn SplitBufRead.consume(amt: usize) {
    let rem = self.data.len() - self.pos;
    if (amt >= rem) {
        self.pos = self.data.len();
    } else {
        self.pos += amt;
    }
}

fn tokens_match_1byte(input: Slice<u8>, opts: &Options): bool {
    var r = Reader::new(input, opts);
    var sr = StreamReader<OneByteBufRead>::with_options(OneByteBufRead::new(input), opts);
    var buf_r = ArrayList<u8>::new();
    var buf_s = ArrayList<u8>::new();
    while (true) {
        let rt = r.next();
        let st = sr.next();
        match (rt, st) {
            (ok(tk1), ok(tk2)) => {
                if (tk1 != tk2) {
                    return false;
                }
                if (tk1 != .end && r.token_offset() != sr.token_offset()) {
                    return false;
                }
                if (tk1 == .key || tk1 == .string) {
                    let s1 = r.str();
                    let s2 = sr.str();
                    buf_r.resize_zeroed(s1.raw_len());
                    buf_s.resize_zeroed(s2.raw_len());
                    let d1 = match s1.decode_to(buf_r.as_mut_slice()) {
                        ok(v) => v,
                        err(_) => { return false; },
                    };
                    let d2 = match s2.decode_to(buf_s.as_mut_slice()) {
                        ok(v) => v,
                        err(_) => { return false; },
                    };
                    if (!d1.bytes().eq(d2.bytes())) {
                        return false;
                    }
                } else if (tk1 == .number) {
                    let n1 = r.number();
                    let n2 = sr.number();
                    if (n1.is_integer() != n2.is_integer()) {
                        return false;
                    }
                    if (!n1.raw().bytes().eq(n2.raw().bytes())) {
                        return false;
                    }
                } else if (tk1 == .boolean) {
                    if (r.boolean() != sr.boolean()) {
                        return false;
                    }
                } else if (tk1 == .end) {
                    return true;
                }
            },
            (err(e1), err(e2)) => {
                return e1.kind == e2.kind && e1.offset == e2.offset;
            },
            (ok(_), err(_)) => {
                return false;
            },
            (err(_), ok(_)) => {
                return false;
            },
        }
    }
}

fn tokens_match_split(input: Slice<u8>, cut: usize, opts: &Options): bool {
    var r = Reader::new(input, opts);
    var sr = StreamReader<SplitBufRead>::with_options(SplitBufRead::new(input, cut), opts);
    while (true) {
        let rt = r.next();
        let st = sr.next();
        match (rt, st) {
            (ok(tk1), ok(tk2)) => {
                if (tk1 != tk2) {
                    return false;
                }
                if (tk1 != .end && r.token_offset() != sr.token_offset()) {
                    return false;
                }
                if (tk1 == .end) {
                    return true;
                }
            },
            (err(e1), err(e2)) => {
                return e1.kind == e2.kind && e1.offset == e2.offset;
            },
            (ok(_), err(_)) => {
                return false;
            },
            (err(_), ok(_)) => {
                return false;
            },
        }
    }
}

fn reader_fails_kind(input: Slice<u8>, opts: &Options, want: ErrorKind): bool {
    var r = Reader::new(input, opts);
    while (true) {
        match r.next() {
            ok(tk) => {
                if (tk == .end) {
                    return false;
                }
            },
            err(e) => {
                return e.kind == want;
            },
        }
    }
}

fn stream_fails_kind(input: Slice<u8>, opts: &Options, want: ErrorKind): bool {
    var sr = StreamReader<OneByteBufRead>::with_options(OneByteBufRead::new(input), opts);
    while (true) {
        match sr.next() {
            ok(tk) => {
                if (tk == .end) {
                    return false;
                }
            },
            err(e) => {
                return e.kind == want;
            },
        }
    }
}

fn run(): i32 fails Error {
    let strict = Options::default();
    let complex = "{\"k\\u0065y\":\"hi\\n\\uD83D\\uDE00caf\\u00e9\",\"num\":-1.25e+12,\"int\":42,\"arr\":[true,false,null,{\"z\":\"\\u0041\"}],\"utf8\":\"日本語🚀\"}";
    if (!tokens_match_1byte(complex.bytes(), &strict)) { return ok(1); }

    // Test every single 2-part split cut boundary.
    var cut: usize = 0;
    while (cut <= complex.bytes().len()) {
        if (!tokens_match_split(complex.bytes(), cut, &strict)) {
            return ok(2);
        }
        cut += 1;
    }

    // Invalid fixtures match identically across 1-byte chunks.
    if (!tokens_match_1byte("\"\\uD800\"".bytes(), &strict)) { return ok(3); }
    if (!tokens_match_1byte("\"\\u12\"".bytes(), &strict)) { return ok(4); }
    if (!tokens_match_1byte("1 2".bytes(), &strict)) { return ok(5); }
    if (!tokens_match_1byte("01".bytes(), &strict)) { return ok(6); }
    let bad_utf8: u8[3] = [b'"', 0xFF, b'"'];
    if (!tokens_match_1byte(&bad_utf8, &strict)) { return ok(7); }
    let ctrl: u8[3] = [b'"', 0x09, b'"'];
    if (!tokens_match_1byte(&ctrl, &strict)) { return ok(8); }

    // JSONC comments and trailing commas + BOM.
    let jc = Options::jsonc();
    let jc_bytes: u8[31] = [
        0xEF, 0xBB, 0xBF,
        b'/', b'/', b'c', b'\n',
        b'{', b'"', b'a', b'"', b':',
        b'/', b'*', b'x', b'*', b'/',
        b'[', b'1', b',', b'2', b',', b']', b',',
        b'}', b' ', b' ', b' ', b' ', b' ', b' '
    ];
    if (!tokens_match_1byte(jc_bytes[0..25], &jc)) { return ok(9); }

    // Duplicate-key rejection in BOTH Reader and StreamReader.
    let dup_plain = "{\"a\":1,\"a\":2}";
    if (!reader_fails_kind(dup_plain.bytes(), &strict, .duplicate_key)) { return ok(10); }
    if (!stream_fails_kind(dup_plain.bytes(), &strict, .duplicate_key)) { return ok(11); }

    let dup_escaped = "{\"a\":1,\"\\u0061\":2}";
    if (!reader_fails_kind(dup_escaped.bytes(), &strict, .duplicate_key)) { return ok(12); }
    if (!stream_fails_kind(dup_escaped.bytes(), &strict, .duplicate_key)) { return ok(13); }

    // Nested object with same key is allowed; repeating outer key after pop is rejected.
    let nested_ok = "{\"a\":{\"a\":1},\"b\":2}";
    if (!tokens_match_1byte(nested_ok.bytes(), &strict)) { return ok(14); }
    let nested_dup = "{\"a\":{\"a\":1},\"a\":2}";
    if (!reader_fails_kind(nested_dup.bytes(), &strict, .duplicate_key)) { return ok(15); }
    if (!stream_fails_kind(nested_dup.bytes(), &strict, .duplicate_key)) { return ok(16); }

    // >16 keys forcing DupTracker rehash preserves LIFO duplicate detection.
    let big_dup = "{\"k00\":0,\"k01\":1,\"k02\":2,\"k03\":3,\"k04\":4,\"k05\":5,\"k06\":6,\"k07\":7,\"k08\":8,\"k09\":9,\"k10\":10,\"k11\":11,\"k12\":12,\"k13\":13,\"k14\":14,\"k15\":15,\"k16\":16,\"k07\":77}";
    if (!reader_fails_kind(big_dup.bytes(), &strict, .duplicate_key)) { return ok(17); }
    if (!stream_fails_kind(big_dup.bytes(), &strict, .duplicate_key)) { return ok(18); }

    // Surrogate-replaced duplicate keys match.
    var rep_opts = Options::default();
    rep_opts.surrogates = Surrogates::replace;
    let dup_surr = "{\"\\uD800\":1,\"\\uD801\":2}";
    if (!reader_fails_kind(dup_surr.bytes(), &rep_opts, .duplicate_key)) { return ok(19); }
    if (!stream_fails_kind(dup_surr.bytes(), &rep_opts, .duplicate_key)) { return ok(20); }

    // keep_first / keep_last allow duplicate keys in pull parsers.
    var kl_opts = Options::default();
    kl_opts.duplicates = Duplicates::keep_last;
    if (!tokens_match_1byte(dup_plain.bytes(), &kl_opts)) { return ok(21); }

    // StreamReader resource limits.
    var lim_in = Options::default();
    lim_in.limits.max_input_bytes = 3;
    if (!stream_fails_kind("true".bytes(), &lim_in, .input_too_large)) { return ok(22); }
    if (stream_fails_kind("123".bytes(), &lim_in, .input_too_large)) { return ok(23); }

    var lim_depth = Options::default();
    lim_depth.limits.max_depth = 2;
    if (stream_fails_kind("[[1]]".bytes(), &lim_depth, .too_deep)) { return ok(24); }
    if (!stream_fails_kind("[[[1]]]".bytes(), &lim_depth, .too_deep)) { return ok(25); }

    var lim_str = Options::default();
    lim_str.limits.max_string_bytes = 3;
    if (!stream_fails_kind("\"abcd\"".bytes(), &lim_str, .string_too_long)) { return ok(26); }

    var lim_num = Options::default();
    lim_num.limits.max_number_bytes = 3;
    if (!stream_fails_kind("1234".bytes(), &lim_num, .number_too_long)) { return ok(27); }

    // Owned string helper, skip(), peek(), advance(), and finish().
    let helper_src = "{\"skip\":{\"nested\":[1,2,3]},\"msg\":\"hello\\nworld\"}  ";
    var sr_h = StreamReader<OneByteBufRead>::with_options(OneByteBufRead::new(helper_src.bytes()), &strict);
    if (try sr_h.peek() != .begin_object) { return ok(28); }
    if (try sr_h.advance() != .begin_object) { return ok(29); }
    let k1 = try sr_h.next_string_owned();
    if (k1 != "skip") { return ok(30); }
    try sr_h.skip();
    let k2 = try sr_h.next_string_owned();
    if (k2 != "msg") { return ok(31); }
    let v2 = try sr_h.next_string_owned();
    if (v2 != "hello\nworld") { return ok(32); }
    if (try sr_h.next() != .end_object) { return ok(33); }
    try sr_h.finish();

    // finish() rejects trailing non-whitespace tokens.
    var sr_tr = StreamReader<OneByteBufRead>::with_options(OneByteBufRead::new("123 456".bytes()), &strict);
    if (try sr_tr.next() != .number) { return ok(34); }
    match sr_tr.finish() {
        ok() => { return ok(35); },
        err(e) => { if (e.kind != .trailing_content) { return ok(36); } },
    }

    // NDJSON / multi-document stream via next_document().
    let ndjson = "{\"a\":1}\n  {\"a\":2,\"b\":\"ok\"}\n[3,4]\n";
    var sr_nd = StreamReader<OneByteBufRead>::with_options(OneByteBufRead::new(ndjson.bytes()), &strict);
    if (!try sr_nd.next_document()) { return ok(37); }
    if (try sr_nd.next() != .begin_object || sr_nd.token_offset() != 0) { return ok(38); }
    if (try sr_nd.next_string_owned() != "a") { return ok(39); }
    if (try sr_nd.next() != .number || try sr_nd.number().as_i64() != 1) { return ok(40); }
    if (try sr_nd.next() != .end_object) { return ok(41); }

    if (!try sr_nd.next_document()) { return ok(42); }
    if (try sr_nd.next() != .begin_object || sr_nd.token_offset() != 10) { return ok(43); }
    if (try sr_nd.next_string_owned() != "a") { return ok(44); }
    if (try sr_nd.next() != .number || try sr_nd.number().as_i64() != 2) { return ok(45); }
    if (try sr_nd.next_string_owned() != "b") { return ok(46); }
    if (try sr_nd.next_string_owned() != "ok") { return ok(47); }
    if (try sr_nd.next() != .end_object) { return ok(48); }

    if (!try sr_nd.next_document()) { return ok(49); }
    if (try sr_nd.next() != .begin_array || sr_nd.token_offset() != 27) { return ok(50); }
    if (try sr_nd.next() != .number || try sr_nd.number().as_i64() != 3) { return ok(51); }
    if (try sr_nd.next() != .number || try sr_nd.number().as_i64() != 4) { return ok(52); }
    if (try sr_nd.next() != .end_array) { return ok(53); }

    if (try sr_nd.next_document()) { return ok(54); }
    if (sr_nd.byte_offset() != ndjson.bytes().len()) { return ok(55); }

    return ok(0);
}

fn main(): i32 {
    return match run() {
        ok(c) => c,
        err(_) => 99,
    };
}
"""


ARCHIVE_TAR_TEST_SOURCE = r"""module main;

import std::archive::error::ArchiveError;
import std::archive::error::ArchiveLimits;
import std::archive::error::DEFAULT_MAX_PATH_DEPTH;
import std::archive::error::DEFAULT_MAX_WORK_UNITS;
import std::archive::error::validate_limits;
import std::archive::path::validate_archive_path_with_depth;
import std::archive::tar::TarReader;
import std::archive::tar::TarWriter;
import std::collection::array_list::ArrayList;
import std::io::ByteWriter;
import std::io::stream::SliceReader;
import std::string::StringView;

fn make_tar_with(name: StringView, data: Slice<u8>): ArrayList<u8> fails ArchiveError {
    var w = TarWriter<ByteWriter>::new(ByteWriter::new());
    try w.add_bytes(name, data);
    try w.finish();
    return ok((move w).into_inner().into_bytes());
}

fn make_tar_two_entries(): ArrayList<u8> fails ArchiveError {
    var payload = ArrayList<u8>::new();
    payload.resize(2048, b'X');
    var w = TarWriter<ByteWriter>::new(ByteWriter::new());
    try w.add_bytes("skip.bin", payload.as_slice());
    try w.add_bytes("next.bin", "ok".bytes());
    try w.finish();
    return ok((move w).into_inner().into_bytes());
}

fn run(): i32 fails ArchiveError {
    let def = ArchiveLimits::defaults();
    if (def.max_depth != DEFAULT_MAX_PATH_DEPTH || def.max_depth != 32) { return ok(1); }
    if (def.max_work_units != DEFAULT_MAX_WORK_UNITS || def.max_work_units != 16000000) {
        return ok(2);
    }

    var bad_depth = ArchiveLimits::defaults();
    bad_depth.max_depth = 0;
    match validate_limits(&bad_depth) {
        ok() => { return ok(3); },
        err(e) => { if (e.kind != .invalid_config) { return ok(4); } },
    }
    var bad_work = ArchiveLimits::defaults();
    bad_work.max_work_units = 0;
    match validate_limits(&bad_work) {
        ok() => { return ok(5); },
        err(e) => { if (e.kind != .invalid_config) { return ok(6); } },
    }

    // validate_archive_path_with_depth counts normalized components (ignoring '.').
    let ok_p = try validate_archive_path_with_depth("./a/./b/c.txt", 4096, 3);
    if (ok_p != "a/b/c.txt") { return ok(7); }
    match validate_archive_path_with_depth("./a/b/c/d.txt", 4096, 3) {
        ok(_) => { return ok(8); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(9); } },
    }

    // TarReader max_depth enforcement.
    let tar_deep = try make_tar_with("a/b/c.txt", "x".bytes());
    var lim_d2 = ArchiveLimits::defaults();
    lim_d2.max_depth = 2;
    var tr_d = try TarReader<SliceReader>::from_bytes_with(tar_deep.as_slice(), lim_d2);
    match tr_d.next_entry() {
        ok(_) => { return ok(10); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(11); } },
    }

    // TarReader max_work_units enforcement on headers.
    var lim_work = ArchiveLimits::defaults();
    lim_work.max_work_units = 200;
    var tr_w = try TarReader<SliceReader>::from_bytes_with(tar_deep.as_slice(), lim_work);
    match tr_w.next_entry() {
        ok(_) => { return ok(12); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(13); } },
    }

    // TarReader max_work_units enforcement across skipped entry bytes.
    let tar_two = try make_tar_two_entries();
    var lim_skip = ArchiveLimits::defaults();
    lim_skip.max_work_units = 1000;
    var tr_s = try TarReader<SliceReader>::from_bytes_with(tar_two.as_slice(), lim_skip);
    if let _e1 = try tr_s.next_entry() {
        // Skipping 2048 bytes of entry 1 to reach entry 2 must trip max_work_units=1000.
        match tr_s.next_entry() {
            ok(_) => { return ok(14); },
            err(e) => { if (e.kind != .limit_exceeded) { return ok(15); } },
        }
    } else {
        return ok(16);
    }

    // Healthy TarReader tracks cumulative work_units_used().
    var tr_ok = try TarReader<SliceReader>::from_bytes_with(
        tar_two.as_slice(),
        ArchiveLimits::defaults()
    );
    discard try tr_ok.next_entry();
    let w1 = tr_ok.work_units_used();
    if (w1 < 512) { return ok(17); }
    discard try tr_ok.next_entry();
    if (tr_ok.work_units_used() <= w1) { return ok(18); }

    // TarReader max_depth enforcement with backslashes (backslash depth bypass).
    let tar_bs_deep = try make_tar_with("a\\b\\c.txt", "x".bytes());
    var tr_bs = try TarReader<SliceReader>::from_bytes_with(tar_bs_deep.as_slice(), lim_d2);
    match tr_bs.next_entry() {
        ok(_) => { return ok(19); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(20); } },
    }

    return ok(0);
}

fn main(): i32 {
    return match run() {
        ok(c) => c,
        err(_) => 99,
    };
}
"""


ARCHIVE_ZIP_TEST_SOURCE = r"""module main;

import std::archive::error::ArchiveError;
import std::archive::error::ArchiveLimits;
import std::archive::error::ExtractOptions;
import std::archive::zip::CompressionMethod;
import std::archive::zip::ZipReader;
import std::archive::zip::ZipWriter;
import std::collection::array_list::ArrayList;
import std::io::ByteWriter;
import std::io::stream::SliceReader;
import std::path::PathView;

fn make_zip_two_entries(a_len: usize, b_len: usize): ArrayList<u8> fails ArchiveError {
    var a = ArrayList<u8>::new();
    a.resize(a_len, b'A');
    var b = ArrayList<u8>::new();
    b.resize(b_len, b'B');
    var w = ZipWriter<ByteWriter>::new(ByteWriter::new());
    try w.add_bytes("a.bin", a.as_slice(), CompressionMethod::stored);
    try w.add_bytes("b.bin", b.as_slice(), CompressionMethod::stored);
    try w.finish();
    return ok((move w).into_inner().into_bytes());
}

fn make_zip_deep(): ArrayList<u8> fails ArchiveError {
    var w = ZipWriter<ByteWriter>::new(ByteWriter::new());
    try w.add_bytes("a/b/c.txt", "deep".bytes(), CompressionMethod::deflate);
    try w.finish();
    return ok((move w).into_inner().into_bytes());
}

fn run(): i32 fails ArchiveError {
    var lim_d2 = ArchiveLimits::defaults();
    lim_d2.max_depth = 2;
    let zip_deep = try make_zip_deep();
    match ZipReader<SliceReader>::from_bytes_with(zip_deep.as_slice(), lim_d2) {
        ok(_) => { return ok(1); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(2); } },
    }

    var lim_work = ArchiveLimits::defaults();
    lim_work.max_work_units = 100;
    match ZipReader<SliceReader>::from_bytes_with(zip_deep.as_slice(), lim_work) {
        ok(_) => { return ok(3); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(4); } },
    }

    // Decompression work-unit cap: CD opens cleanly under 350, inflating 512 bytes fails limit_exceeded.
    var big_a = ArrayList<u8>::new();
    big_a.resize(512, b'Z');
    var zw_b = ZipWriter<ByteWriter>::new(ByteWriter::new());
    try zw_b.add_bytes("z.bin", big_a.as_slice(), CompressionMethod::deflate);
    try zw_b.finish();
    let zip_big = (move zw_b).into_inner().into_bytes();
    var lim_decomp = ArchiveLimits::defaults();
    lim_decomp.max_work_units = 350;
    var zr_b = try ZipReader<SliceReader>::from_bytes_with(zip_big.as_slice(), lim_decomp);
    match zr_b.read_entry(0) {
        ok(_) => { return ok(8); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(9); } },
    }

    // Cumulative total_bytes_read across mixed read_entry + extract_to_with calls.
    let zip_two = try make_zip_two_entries(60, 60);
    var opts = ExtractOptions::defaults();
    opts.limits.max_total_bytes = 100;
    var zr = try ZipReader<SliceReader>::from_bytes_with(zip_two.as_slice(), opts.limits);
    let first = try zr.read_entry(0);
    if (first.len() != 60 || zr.cumulative_bytes_read() != 60) { return ok(5); }

    let dest = PathView::new("zip_out");
    // extract_to_with MUST carry the existing 60-byte allowance, so extracting 60+60=120 > 100 fails!
    match zr.extract_to_with(dest, opts) {
        ok() => { return ok(6); },
        err(e) => { if (e.kind != .limit_exceeded) { return ok(7); } },
    }
    return ok(0);
}

fn main(): i32 {
    return match run() {
        ok(c) => c,
        err(_) => 99,
    };
}
"""


REGEX_TEST_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::regex::Regex;
import std::regex::RegexError;
import std::regex::RegexOptions;
import std::string::String;

fn run(): i32 fails RegexError {
    let def = RegexOptions::default();
    let opts = def
        .with_max_pattern_bytes(32)
        .with_max_nest_depth(3)
        .with_max_insts(64)
        .with_max_captures(3)
        .with_max_repeat_expand(8)
        .with_max_match_steps(20)
        .with_max_replace_bytes(16);

    // Oversized pattern rejected.
    match Regex::compile_with("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", opts) {
        ok(_) => { return ok(1); },
        err(e) => { if (e != .pattern_too_large) { return ok(2); } },
    }

    // Excessive nesting rejected.
    match Regex::compile_with("((((a))))", opts) {
        ok(_) => { return ok(3); },
        err(e) => { if (e != .pattern_too_large) { return ok(4); } },
    }

    // Excessive capture groups rejected (group 0 counts, so 3 groups exceeds max_captures=3).
    match Regex::compile_with("(a)(b)(c)", opts) {
        ok(_) => { return ok(5); },
        err(e) => { if (e != .pattern_too_large) { return ok(6); } },
    }

    // Excessive repeat expansion rejected.
    match Regex::compile_with("a{20}", opts) {
        ok(_) => { return ok(7); },
        err(e) => { if (e != .pattern_too_large) { return ok(8); } },
    }

    // Excessive instruction count rejected.
    let tiny_insts = RegexOptions::default().with_max_insts(5);
    match Regex::compile_with("abcdefgh", tiny_insts) {
        ok(_) => { return ok(9); },
        err(e) => { if (e != .pattern_too_large) { return ok(10); } },
    }

    // Bounded matching succeeds within max_match_steps.
    let ok_re = try Regex::compile_with("ab", RegexOptions::default().with_max_match_steps(200));
    if (!try ok_re.try_is_match("zzabzz")) { return ok(11); }
    if let m = try ok_re.try_find("zzabzz") {
        if (m.start != 2 || m.end != 4) { return ok(12); }
    } else { return ok(13); }
    if let m2 = try ok_re.try_find_at("abzzab", 2) {
        if (m2.start != 4 || m2.end != 6) { return ok(14); }
    } else { return ok(15); }
    let all = try ok_re.try_find_all("ab-ab-ab");
    if (all.len() != 3) { return ok(16); }

    // Bounded matching rejects exceeding max_match_steps cleanly.
    let tight_re = try Regex::compile_with("a+b", RegexOptions::default().with_max_match_steps(15));
    match tight_re.try_is_match("aaaaaaaaaaaaaaaaaaaaaaaaaaaa") {
        ok(_) => { return ok(17); },
        err(e) => { if (e != .limit_exceeded) { return ok(18); } },
    }
    match tight_re.try_find("aaaaaaaaaaaaaaaaaaaaaaaaaaaa") {
        ok(_) => { return ok(19); },
        err(e) => { if (e != .limit_exceeded) { return ok(20); } },
    }
    match tight_re.try_find_at("aaaaaaaaaaaaaaaaaaaaaaaaaaaa", 0) {
        ok(_) => { return ok(21); },
        err(e) => { if (e != .limit_exceeded) { return ok(22); } },
    }
    match tight_re.try_find_all("aaaaaaaaaaaaaaaaaaaaaaaaaaaa") {
        ok(_) => { return ok(23); },
        err(e) => { if (e != .limit_exceeded) { return ok(24); } },
    }

    // Bounded replace_all succeeds within max_replace_bytes and fails with limit_exceeded beyond it.
    let rep_re = try Regex::compile_with("a", RegexOptions::default().with_max_replace_bytes(10));
    let ok_rep = try rep_re.try_replace_all("aa", "1234");
    if (ok_rep != "12341234") { return ok(25); }
    match rep_re.try_replace_all("aaa", "1234") {
        ok(_) => { return ok(26); },
        err(e) => { if (e != .limit_exceeded) { return ok(27); } },
    }

    // Existing infallible API stays source-compatible.
    let legacy = try Regex::compile("[0-9]+");
    if (!legacy.is_match("x42y")) { return ok(28); }
    if (legacy.replace_all("1-2", "#") != "#-#") { return ok(29); }

    // max_captures == 0 rejected (group 0 requires at least 1 slot).
    match Regex::compile_with("a", RegexOptions::default().with_max_captures(0)) {
        ok(_) => { return ok(30); },
        err(e) => { if (e != .pattern_too_large) { return ok(31); } },
    }

    return ok(0);
}

fn main(): i32 {
    return match run() {
        ok(c) => c,
        err(_) => 99,
    };
}
"""


class RoadmapM4S13FormatsTests(unittest.TestCase):
    def _build_and_run(self, name: str, source: str) -> None:
        exe_ext = ".exe" if os.name == "nt" else ""
        with tempfile.TemporaryDirectory(prefix=f"agni_m4_s13_{name}_") as td:
            src_path = Path(td) / f"{name}.agni"
            out_path = Path(td) / f"{name}{exe_ext}"
            src_path.write_text(source, encoding="utf-8")
            build = subprocess.run(
                [str(COMPILER), "build", str(src_path), "-o", str(out_path), "--no-daemon"],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run(
                [str(out_path)],
                cwd=str(td),
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(run.returncode, 0, f"{name} returned {run.returncode}\n{run.stdout}\n{run.stderr}")

    def _check_source(self, name: str, source: str) -> None:
        with tempfile.TemporaryDirectory(prefix=f"agni_m4_s13_{name}_chk_") as td:
            src_path = Path(td) / f"{name}.agni"
            src_path.write_text(source, encoding="utf-8")
            chk = subprocess.run(
                [str(COMPILER), "check", str(src_path), "--no-daemon"],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(chk.returncode, 0, f"check failed:\n{chk.stdout}\n{chk.stderr}")

    def test_json_stream_reader_and_duplicate_rejection(self) -> None:
        self._build_and_run("json_stream", JSON_STREAM_TEST_SOURCE)

    def test_archive_limits_and_tar_hardening(self) -> None:
        self._build_and_run("archive_tar", ARCHIVE_TAR_TEST_SOURCE)

    def test_zip_depth_work_and_cumulative_bytes(self) -> None:
        self._check_source("archive_zip", ARCHIVE_ZIP_TEST_SOURCE)
        vendor_env = os.environ.get("AGNI_INTERNAL_VENDOR_ROOT")
        vendor_roots = [COMPILER.parents[1] / "lib" / "agni" / "vendor"]
        if vendor_env:
            vendor_roots.insert(0, Path(vendor_env))
        if not any((r / "zlib-ng" / "DEPS").is_file() for r in vendor_roots):
            self.skipTest(f"vendored zlib-ng not installed under {[str(r) for r in vendor_roots]} (check passed)")
        self._build_and_run("archive_zip", ARCHIVE_ZIP_TEST_SOURCE)

    def test_regex_options_and_bounded_matching(self) -> None:
        self._build_and_run("regex_limits", REGEX_TEST_SOURCE)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

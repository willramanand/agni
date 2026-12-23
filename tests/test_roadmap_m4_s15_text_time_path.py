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


COMPILER = _default_compiler()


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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

"""G0.14 + G0.16 + G2.6 stdlib verification tests (debug + release)."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        cand = Path(sys.argv[1])
        if cand.is_file():
            return cand.resolve()
    env_val = os.environ.get("CRUX_BIN", "").strip()
    if env_val and Path(env_val).is_file():
        return Path(env_val).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"clynxc{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("clynxc binary not found")


CLYNXC = find_clynxc()


SRC = r'''module main;

import std::collection::ArrayList;
import std::encoding::escape;
import std::io::ByteWriter;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::string::ascii;
import std::time::duration::Duration;

fn test_g0_14_duration() {
    let max_u64: u64 = 18446744073709551615;
    let d_max = Duration.from_secs(max_u64).saturating_add(Duration.from_nanos(999999999));
    assert(d_max.as_secs() == max_u64 && d_max.subsec_nanos() == 999999999);
    let sat_sum = d_max.saturating_add(Duration.from_nanos(1));
    assert(sat_sum == d_max);

    let a = Duration.from_millis(1750);
    let b = Duration.from_millis(500);
    let sum_sat = a.saturating_add(b);
    assert(sum_sat.as_secs() == 2 && sum_sat.subsec_millis() == 250);
    assert(a.saturating_sub(Duration.from_secs(10)) == Duration.from_secs(0));

    assert(a.min(b) == b);
    assert(a.max(b) == a);
    let c = Duration.from_nanos(1000000001);
    let d = Duration.from_nanos(1000000002);
    assert(c.min(d) == c && d.max(c) == d);

    if let m1 = Duration.from_millis(1500).checked_mul(3) {
        assert(m1.as_secs() == 4 && m1.subsec_millis() == 500);
    } else {
        assert(false, "checked_mul normal");
    }
    assert(Duration.from_secs(max_u64 / 2 + 1).checked_mul(2) == null);
    if let m0 = Duration.from_secs(0).checked_mul(max_u64) {
        assert(m0 == Duration.from_secs(0));
    } else {
        assert(false, "checked_mul zero");
    }
    assert(Duration.from_secs(max_u64 / 2 + 1).saturating_mul(2) == d_max);
    assert(Duration.from_millis(250).mul(5) == Duration.from_millis(1250));

    assert(Duration.from_secs(5).checked_div(0) == null);
    if let q1 = Duration.from_secs(1).checked_div(4) {
        assert(q1.as_secs() == 0 && q1.subsec_millis() == 250);
    } else {
        assert(false, "checked_div subsec");
    }
    if let q_big = d_max.checked_div(max_u64) {
        assert(q_big.as_secs() == 1 && q_big.subsec_nanos() == 0);
    } else {
        assert(false, "checked_div 128-bit remainder");
    }
    assert(Duration.from_secs(5).div(2) == Duration.from_millis(2500));
}

fn test_g0_16_ascii_slice_string_arraylist() {
    assert(b'A'.is_ascii_upper() && b'Z'.is_ascii_upper() && !b'a'.is_ascii_upper() && !b'@'.is_ascii_upper());
    assert(b'a'.is_ascii_lower() && b'z'.is_ascii_lower() && !b'A'.is_ascii_lower() && !b'{'.is_ascii_lower());
    assert(b'M'.is_ascii_uppercase() && b'm'.is_ascii_lowercase());
    assert(ascii::is_upper(b'K') && !ascii::is_upper(b'k'));
    assert(ascii::is_lower(b'k') && !ascii::is_lower(b'K'));
    assert(!ascii::is_upper(0xFF) && !ascii::is_lower(0xFF));

    if let hv = ascii::hex_value(b'f') {
        assert(hv == 15);
    } else {
        assert(false, "hex_value f");
    }
    if let hv2 = ascii::hex_value(b'A') {
        assert(hv2 == 10);
    } else {
        assert(false, "hex_value A");
    }
    assert(ascii::hex_value(b'g') == null);
    assert(ascii::hex_value(0x80) == null);
    if let hv9 = b'9'.hex_value() {
        assert(hv9 == 9);
    } else {
        assert(false, "hex_value 9");
    }

    let h = "Content-Type: Application/JSON".bytes();
    let n = "content-type: application/json".bytes();
    assert(h.eq_ignore_ascii_case(n));
    assert(slice::eq_ignore_ascii_case(h, n));
    assert(h.contains_ignore_ascii_case("APPLICATION/json".bytes()));
    assert(!h.contains_ignore_ascii_case("text/plain".bytes()));
    assert(h.contains_ignore_ascii_case("".bytes()));
    assert(!("ab".bytes()).contains_ignore_ascii_case("abc".bytes()));
    let non_ascii_a: u8[2] = [0xC3, 0x80];
    let non_ascii_b: u8[2] = [0xE3, 0x80];
    assert(!(&non_ascii_a[..]).eq_ignore_ascii_case(&non_ascii_b[..]));

    let nums: i32[4] = [10, 20, 30, 40];
    let nums_slice: Slice<i32> = &nums;
    assert(nums_slice.contains(&30) && !nums_slice.contains(&99));

    var names = ArrayList<String>.new();
    names.push(String.from("alpha"));
    names.push(String.from("beta"));
    let beta = String.from("beta");
    let gamma = String.from("gamma");
    assert(names.contains(&beta));
    assert(!names.contains(&gamma));

    var built = String.new();
    built.push_byte(b'H');
    match built.try_push_byte(b'i') {
        ok() => {},
        // ignore: test aborts on allocation failure
        err(_) => { assert(false, "try_push_byte"); },
    }
    built.push_byte(b'!');
    assert(built.view() == "Hi!");

    let ows_src = " \t\rhello\n\t ";
    assert(ows_src.trim_ows_start() == "\rhello\n\t ");
    assert(ows_src.trim_ows_end() == " \t\rhello\n");
    assert(ows_src.trim_ows() == "\rhello\n");
    assert("  \t x \t ".trim_ows() == "x");
    assert(ows_src.trim_ascii() == "hello");

    // Verify escape.cx numeric hex entity uses u8.hex_value cleanly.
    match escape::unescape("&#x41;&#x1f600;") {
        ok(u) => { assert(u.view() == "A\u{1F600}"); },
        // ignore: valid numeric entity expected to succeed
        err(_) => { assert(false, "escape::unescape"); },
    }
}

fn test_g2_6_escape_js_string() {
    assert(escape::escape_js_string("").view() == "");

    let payload = "</script>&'\"\\\0\n\r\u{001F}\u{007F}\u{2028}\u{2029}café🚀";
    let got = escape::escape_js_string(payload);
    let want = "\\u003C/script\\u003E\\u0026\\u0027\\u0022\\\\\\u0000\\u000A\\u000D\\u001F\\u007F\\u2028\\u2029café🚀";
    assert(got.view() == want);

    var bw = ByteWriter.new();
    match escape::write_escaped_js_string(&mut bw, payload) {
        ok() => {},
        // ignore: ByteWriter memory sink test
        err(_) => { assert(false, "write_escaped_js_string"); },
    }
    let bytes = (move bw).into_bytes();
    assert(slice::eq<u8>(bytes.as_slice(), want.bytes()));
}

fn main(): i32 {
    test_g0_14_duration();
    test_g0_16_ascii_slice_string_arraylist();
    test_g2_6_escape_js_string();
    return 0;
}
'''


class StdlibGapTests(unittest.TestCase):
    def test_debug_and_release_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "main.cx"
            src.write_text(SRC, encoding="utf-8")

            env = os.environ.copy()
            env["CRUX_STDLIB_DIR"] = str(REPO / "stdlib")
            env["CLYNX_DAEMON"] = "off"
            env["CLYNX_COLOR"] = "never"

            for mode_name, extra_flags in (("debug", []), ("release", ["--release"])):
                with self.subTest(mode=mode_name):
                    exe = root / f"main_{mode_name}{EXE}"
                    cache = root / f"cache_{mode_name}"
                    cmd = [
                        str(CLYNXC),
                        "build",
                        str(src),
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(cache),
                        *extra_flags,
                    ]
                    build = subprocess.run(cmd, cwd=root, env=env, capture_output=True, text=True, timeout=120)
                    self.assertEqual(build.returncode, 0, (mode_name, build.stdout, build.stderr))
                    run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=30)
                    self.assertEqual(run.returncode, 0, (mode_name, run.stdout, run.stderr))


if __name__ == "__main__":
    unittest.main()

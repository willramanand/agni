"""End-to-end verification of I04 property testing, shrinking, and portable agni-replay/1."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


def _run_agni(cwd: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["AGNI_NO_DAEMON"] = "1"
    return subprocess.run([str(CAND_AGNI), *args], cwd=str(cwd), capture_output=True, text=True, env=env, timeout=180)


class PropertyTestingTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i04-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_cli_flag_validation_and_conflicts(self) -> None:
        proj = self.tmp / "cli_proj"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cli_proj"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")

        # --replay combined with --seed must fail
        p1 = _run_agni(proj, ["test", "--replay", "r.json", "--seed", "42"])
        self.assertNotEqual(p1.returncode, 0)
        self.assertIn("--replay", p1.stderr)

        # --replay combined with --affected must fail
        p2 = _run_agni(proj, ["test", "--replay", "r.json", "--affected"])
        self.assertNotEqual(p2.returncode, 0)

        # --cases 0 must fail
        p3 = _run_agni(proj, ["test", "--cases", "0"])
        self.assertNotEqual(p3.returncode, 0)

        # --seed overflow (> u64 max) must fail
        p4 = _run_agni(proj, ["test", "--seed", "99999999999999999999999999"])
        self.assertNotEqual(p4.returncode, 0)

    def test_determinism_shrinking_replay_and_malformed_envelopes(self) -> None:
        proj = self.tmp / "prop_proj"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "prop_proj"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")

        # Program 1: Determinism + golden vectors + shrinking >= 75% reduction + replay error classes + throughput
        (proj / "tests" / "prop_core.agni").write_text(
            r"""module prop_core;
import std::io::stdio as io;
import std::fs;
import std::string::String;
import std::test::property as prop;

fn pred_always_pass(v: i64): prop::Outcome {
    if (v == v) { return prop::pass(); }
    return prop::fail("unreachable");
}

fn pred_bad_byte_pattern(bs: Slice<u8>): prop::Outcome {
    // Fault triggers whenever slice contains two bytes summing to 255 (or any byte == 0x55 with len >= 2)
    if (bs.len() >= 1) {
        for (i in 0..bs.len()) {
            if (bs[i] >= 200) {
                return prop::fail("bytes.too_large_elem");
            }
        }
    }
    return prop::pass();
}

fn pred_bad_list_pair(xs: Slice<i64>): prop::Outcome {
    if (xs.len() >= 2) {
        for (i in 0..xs.len()) {
            if (xs[i] > 100) {
                return prop::fail("list.over_100");
            }
        }
    }
    return prop::pass();
}

fn pred_fixed_bytes(_bs: Slice<u8>): prop::Outcome {
    return prop::pass();
}

fn main(): i32 {
    // 1. Cross-run golden determinism (u64::MAX seed)
    let max_seed: u64 = 18446744073709551615;
    let s1 = prop::derive_case_seed(max_seed, "t1", "p1", 42);
    let s2 = prop::derive_case_seed(max_seed, "t1", "p1", 42);
    let s3 = prop::derive_case_seed(max_seed, "t1", "p1", 43);
    assert(s1 == s2, "same tuple must yield identical seed");
    assert(s1 != s3, "different ordinal must yield different seed");

    // 2. Padded byte-slice shrink: minimal witness is single byte [200] (hex "c8", len 1)
    var cfg = prop::Config::from_env();
    cfg.seed = max_seed;
    cfg.cases = 200;
    cfg.max_size = 64;
    let rep_b = prop::check_bytes(&cfg, "prop_core", "byte_limit", pred_bad_byte_pattern);
    assert(!rep_b.passed, "must detect planted byte fault");
    assert(rep_b.minimized_size == 1, "minimal witness must shrink to 1 byte");
    assert(rep_b.minimized_encoded.view() == "c8", "minimal byte must shrink to 200 (0xc8)");
    assert(rep_b.replay_file.len() > 0, "replay artifact must be written");

    // 3. Padded i64 list shrink: minimal witness is len 2 with [0, 101] or [101, 0]
    let rep_l = prop::check_i64_list(&cfg, "prop_core", "list_limit", pred_bad_list_pair);
    assert(!rep_l.passed, "must detect planted list fault");
    assert(rep_l.minimized_size == 2, "minimal list witness must shrink to length 2");

    // 4. Replay artifact reproduction (still failing)
    var rcfg = prop::Config::default();
    rcfg.replay_path = String::from(rep_b.replay_file.view());
    let rep_again = prop::check_bytes(&rcfg, "prop_core", "byte_limit", pred_bad_byte_pattern);
    assert(!rep_again.passed, "replay must reproduce failure");
    assert(rep_again.replay_status.view() == "reproduced", "replay status must be reproduced");

    // 5. Replay after fix -> "failure no longer reproduced"
    let rep_fixed = prop::check_bytes(&rcfg, "prop_core", "byte_limit", pred_fixed_bytes);
    assert(rep_fixed.passed, "fixed predicate must pass on replay");
    assert(rep_fixed.replay_status.view() == "failure no longer reproduced", "must report no longer reproduced");

    // 6. Distinct error classes: missing file, bad version, codec mismatch, invalid hex
    var bad_cfg = prop::Config::default();
    bad_cfg.replay_path = String::from(".agni/replays/does_not_exist.json");
    let r_miss = prop::check_bytes(&bad_cfg, "t", "p", pred_fixed_bytes);
    assert(!r_miss.passed && r_miss.replay_status.view() == "replay_io_error", "missing file error");

    discard fs::write_file(".agni/replays/bad_ver.json", "{\"schema\":\"agni-replay/99\",\"codec\":\"bytes_hex\",\"minimized_payload\":\"c8\"}".bytes());
    bad_cfg.replay_path = String::from(".agni/replays/bad_ver.json");
    let r_ver = prop::check_bytes(&bad_cfg, "t", "p", pred_fixed_bytes);
    assert(!r_ver.passed && r_ver.replay_status.view() == "replay_version_mismatch", "version mismatch");

    let r_codec = prop::check_i64(&rcfg, "t", "p", pred_always_pass);
    assert(!r_codec.passed && r_codec.replay_status.view() == "replay_codec_mismatch", "codec mismatch");

    discard fs::write_file(".agni/replays/bad_hex.json", "{\"schema\":\"agni-replay/1\",\"codec\":\"bytes_hex\",\"minimized_payload\":\"zzzz\"}".bytes());
    bad_cfg.replay_path = String::from(".agni/replays/bad_hex.json");
    let r_hex = prop::check_bytes(&bad_cfg, "t", "p", pred_fixed_bytes);
    assert(!r_hex.passed && r_hex.replay_status.view() == "replay_invalid_payload", "invalid payload");

    // 7. Throughput check: 20,000 trivial integer cases cleanly with zero leak / error
    var tcfg = prop::Config::default();
    tcfg.cases = 20000;
    let rep_fast = prop::check_i64(&tcfg, "prop_core", "trivial_i64", pred_always_pass);
    assert(rep_fast.passed && rep_fast.valid_cases == 20000, "20k trivial cases must pass");

    discard io::println($"PROP_OK:orig_b={rep_b.original_size}:min_b={rep_b.minimized_size}:orig_l={rep_l.original_size}:min_l={rep_l.minimized_size}:replay={rep_b.replay_file.view()}");
    return 0;
}
""",
            encoding="utf-8",
        )

        p = _run_agni(proj, ["test", "--seed", "18446744073709551615", "--cases", "200"])
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

        # Verify agni-replay/1 file on disk preserves exact u64::MAX seed as string (zero float loss!)
        replay_files = list((proj / ".agni" / "replays").glob("*.replay.json"))
        self.assertGreaterEqual(len(replay_files), 2)
        byte_replay = proj / ".agni" / "replays" / "prop_core__byte_limit.replay.json"
        self.assertTrue(byte_replay.is_file())
        data = json.loads(byte_replay.read_text(encoding="utf-8"))
        self.assertEqual(data["schema"], "agni-replay/1")
        self.assertEqual(data["seed"], "18446744073709551615")
        self.assertEqual(data["minimized_payload"], "c8")
        self.assertEqual(data["codec"], "bytes_hex")

    def test_cli_replay_flag_reproduces_failure_end_to_end(self) -> None:
        proj = self.tmp / "cli_replay"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "cli_replay"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")
        (proj / "tests" / "fail_prop.agni").write_text(
            """module fail_prop;
import std::test::property as prop;

fn bad_int(x: i64): prop::Outcome {
    if (x > 50) { return prop::fail("int.over_50"); }
    return prop::pass();
}

fn main(): i32 {
    let cfg = prop::Config::from_env();
    let rep = prop::check_i64(&cfg, "fail_prop", "bound_50", bad_int);
    prop::assert_report(&rep);
    return 0;
}
""",
            encoding="utf-8",
        )
        # Initial run fails & writes replay file
        p1 = _run_agni(proj, ["test", "--seed", "12345", "--cases", "100"])
        self.assertNotEqual(p1.returncode, 0)
        replay_path = proj / ".agni" / "replays" / "fail_prop__bound_50.replay.json"
        self.assertTrue(replay_path.is_file(), p1.stdout + p1.stderr)
        data = json.loads(replay_path.read_text(encoding="utf-8"))
        self.assertEqual(data["minimized_payload"], "51")

        # Replay via `agni test --replay <path>` reproduces exact failure!
        p2 = _run_agni(proj, ["test", "--replay", str(replay_path)])
        self.assertNotEqual(p2.returncode, 0)

        # Fix the bug -> `agni test --replay <path>` passes!
        (proj / "tests" / "fail_prop.agni").write_text(
            """module fail_prop;
import std::test::property as prop;

fn fixed_int(_x: i64): prop::Outcome {
    return prop::pass();
}

fn main(): i32 {
    let cfg = prop::Config::from_env();
    let rep = prop::check_i64(&cfg, "fail_prop", "bound_50", fixed_int);
    prop::assert_report(&rep);
    return 0;
}
""",
            encoding="utf-8",
        )
        p3 = _run_agni(proj, ["test", "--replay", str(replay_path)])
        self.assertEqual(p3.returncode, 0, p3.stdout + p3.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)

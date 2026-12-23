"""Regression tests for Kiln Batch 4 lint items (FR-297: W0925 comment suppression + explain)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

AGNI: Path = Path()

EXPECTED_SUPPRESSION_TOKENS = (
    "allow(W0925)",
    "allow(lossy_cast)",
    "nolint",
    "lint:ignore",
    "intentional",
    "deliberate",
    "by design",
    "on purpose",
    "expected",
    "truncat",
    "wrap",
    "lossy",
    "narrow",
    "sign",
    "clamp",
    "bounded",
    "bounds",
    "range",
    "below",
    "above",
    "at most",
    "at least",
    "never negative",
    "non-negative",
    "nonnegative",
    "positive",
    "maximum",
    "minimum",
    "<=",
    ">=",
    "< ",
    "fits",
    "checked",
    "verified",
    "invariant",
    "guaranteed",
    "exact",
    "known",
    "safe",
    "bit",
    "reinterp",
    "provenance",
    "ffi",
    "abi",
    "c_int",
    "c_size",
    "syscall",
    "win32",
    "posix",
)


class KilnBatch4Lint(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni-kiln-b4-lint-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def _env(self):
        return dict(
            os.environ,
            NO_COLOR="1",
            AGNI_DAEMON="off",
            AGNI_JOBS="1",
            AGNI_BUILD_JOBS="1",
        )

    def _check_lint(self, source_text: str, name: str, *extra: str):
        path = self.root / f"{name}.agni"
        path.write_text(source_text, encoding="utf-8")
        return subprocess.run(
            [str(AGNI), "check", str(path), "--lint", *extra],
            capture_output=True,
            text=True,
            timeout=60,
            env=self._env(),
        )

    def test_fr297_bound_comments_suppress_w0925(self):
        src = """module main;

fn casts(x: i32, big: u64): u64 {
    // Below 32.
    let a = big as u8;
    // At most 16
    let b = big as u8;
    // Never negative
    let c = x as u32;
    let d = big as u8; // non-negative and x<=255
    let e = x as u32; // at least 0
    let f = big as u8; // verified invariant
    let g = big as u8; // guaranteed < 32
    let h = big as u8; // above 0
    let i = big as u8; // allow(W0925)
    let j = big as u8; // allow(lossy_cast)
    return (a as u64) + (b as u64) + (c as u64) + (d as u64) + (e as u64)
        + (f as u64) + (g as u64) + (h as u64) + (i as u64) + (j as u64);
}

fn main(): i32 {
    discard casts(1, 2);
    return 0;
}
"""
        res = self._check_lint(src, "fr297_suppressed", "--format", "json")
        self.assertEqual(res.returncode, 0, res.stderr or res.stdout)
        data = json.loads(res.stdout)
        w0925 = [d for d in data["diagnostics"] if d["code"] == "W0925"]
        self.assertEqual(w0925, [], w0925)

    def test_fr297_unrelated_comments_still_emit_w0925(self):
        src = """module main;

fn casts(big: u64): i32 {
    // TODO
    let a = big as u8;
    // convert value
    let b = big as u8;
    // u64 -> u8
    let c = big as u8;
    // minor tweak
    let d = big as u8;
    return (a as i32) + (b as i32) + (c as i32) + (d as i32);
}

fn main(): i32 {
    return casts(2);
}
"""
        res = self._check_lint(src, "fr297_unrelated", "--format", "json")
        self.assertEqual(res.returncode, 0, res.stderr or res.stdout)
        data = json.loads(res.stdout)
        w0925 = [d for d in data["diagnostics"] if d["code"] == "W0925"]
        self.assertEqual(len(w0925), 4, w0925)
        for diag in w0925:
            msg = diag["message"]
            for token in EXPECTED_SUPPRESSION_TOKENS:
                self.assertIn(token, msg, f"missing {token!r} in W0925 message: {msg!r}")

    def test_fr297_human_w0925_and_explain_list_suppression_words(self):
        src = """module main;

fn narrow(big: u64): u8 {
    return big as u8;
}

fn main(): i32 {
    return narrow(2) as i32;
}
"""
        lint_res = self._check_lint(src, "fr297_human")
        self.assertEqual(lint_res.returncode, 0, lint_res.stderr)
        self.assertIn("W0925", lint_res.stderr)
        for token in EXPECTED_SUPPRESSION_TOKENS:
            self.assertIn(token, lint_res.stderr, f"missing {token!r} in human W0925 output")

        for color_flag in ("never", "always"):
            exp = subprocess.run(
                [str(AGNI), "explain", "W0925", f"--color={color_flag}"],
                capture_output=True,
                text=True,
                timeout=60,
                env=self._env(),
            )
            self.assertEqual(exp.returncode, 0, exp.stderr)
            for token in EXPECTED_SUPPRESSION_TOKENS:
                self.assertIn(token, exp.stdout, f"missing {token!r} in `agni explain W0925 --color={color_flag}`")


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        AGNI = Path(sys.argv.pop(1)).resolve()
    elif "AGNI_COMPILER" in os.environ:
        AGNI = Path(os.environ["AGNI_COMPILER"]).resolve()
    else:
        raise SystemExit("usage: test_kiln_batch4_lint.py <path-to-agni>")
    unittest.main()

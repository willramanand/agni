"""Tests for LC7 Part 1: zero D-bucket std string compares in modules/abi/annotations + @runtime::hook."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        ROOT / "build-release" / f"{name}{EXE}",
        ROOT / "build" / f"{name}{EXE}",
        ROOT / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError(f"{name} binary not found")


CLYNXC_EXE = find_bin(
    "clynxc",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)


def strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)


class Lc7DBucketTests(unittest.TestCase):
    def test_zero_d_bucket_std_string_compares_in_cleaned_files(self):
        d_bucket_patterns = (
            r'"std\.env"',
            r'"std\.io"',
            r'"std\.io\."',
            r'"std\.thread"',
            r'"std\.crash"',
            r'"std\.os\.signal"',
            r'"std\.fmt"',
            r'"std\.sys\.vendor\."',
            r'"std\.flags"',
            r'"std\.hash"',
        )
        combined = re.compile("|".join(d_bucket_patterns))
        for rel in ("src/modules.cpp", "src/lowering/abi.cpp", "src/annotations.cpp"):
            text = strip_comments((ROOT / rel).read_text(encoding="utf-8"))
            matches = combined.findall(text)
            self.assertEqual(matches, [], msg=f"{rel} still contains D-bucket string compare(s): {matches}")

    def test_runtime_hook_in_capabilities_and_parser_validation(self):
        caps_proc = subprocess.run(
            [str(CLYNXC_EXE), "capabilities"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=True,
            timeout=60,
        )
        caps = json.loads(caps_proc.stdout)
        by_name = {row["name"]: row for row in caps["builtin_annotations"]}
        self.assertIn("runtime::hook", by_name)
        hook_row = by_name["runtime::hook"]
        self.assertEqual(hook_row["argument"], "string_choice")
        self.assertTrue(hook_row["effective"])
        self.assertEqual(
            hook_row["choices"],
            ["args", "ignore_sigpipe", "main_thread", "executable"],
        )

        with tempfile.TemporaryDirectory(prefix="lc7-hook-") as td:
            tmp = Path(td)
            env = dict(os.environ, CLYNX_DAEMON="off", CLYNX_STD_CACHE=str(tmp / "std-cache"))

            bad_choice = tmp / "bad_choice.cx"
            bad_choice.write_text(
                'module main;\n@runtime::hook("bogus") fn init() {}\nfn main() {}\n',
                encoding="utf-8",
            )
            r_choice = subprocess.run(
                [str(CLYNXC_EXE), "check", str(bad_choice), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_choice.returncode, 0)
            self.assertEqual(json.loads(r_choice.stdout)["diagnostics"][0]["code"], "E0802")

            bad_target = tmp / "bad_target.cx"
            bad_target.write_text(
                'module main;\n@runtime::hook("args") struct S { x: i32; }\nfn main() {}\n',
                encoding="utf-8",
            )
            r_target = subprocess.run(
                [str(CLYNXC_EXE), "check", str(bad_target), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_target.returncode, 0)
            self.assertEqual(json.loads(r_target.stdout)["diagnostics"][0]["code"], "E0801")

            ok_syntax = tmp / "ok_hook.cx"
            ok_syntax.write_text(
                'module main;\n'
                '@runtime::hook("args") fn h1() {}\n'
                '@runtime::hook("ignore_sigpipe") fn h2() {}\n'
                '@runtime::hook("main_thread") fn h3() {}\n'
                '@runtime::hook("executable") fn h4() {}\n'
                "fn main() {}\n",
                encoding="utf-8",
            )
            r_ok = subprocess.run(
                [str(CLYNXC_EXE), "check", str(ok_syntax), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertEqual(r_ok.returncode, 0, msg=r_ok.stdout + r_ok.stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

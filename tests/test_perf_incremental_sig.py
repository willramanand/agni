"""Perf Track 4: Signature-only downstream digests + persistent ThinLTO cache tests.

Verifies:
  (a) Private / non-inline / non-generic body edits (including private closures and adding an
      unreferenced private helper) in an imported library module leave downstream CGUs and
      generic instance shards cached (0 downstream recompiles) and pass `--verify-incremental`.
  (b) Soundness: public signature edits, generic/inline body edits, and signature edits to
      private helpers called by generic templates DO invalidate downstream CGUs.
  (c) Warm `--release --lto=thin` links populate and reuse a deterministic per-project
      `thinlto-cache` directory, measure cold vs warm link times, and respect
      `CLYNX_NO_INCREMENTAL=1` by omitting the persistent ThinLTO cache flag.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD_DIR = Path(os.environ.get("CRUX_BUILD_DIR", REPO / "build-release"))
EXE = ".exe" if os.name == "nt" else ""
CLYNXC = BUILD_DIR / f"clynxc{EXE}"


LIB_V0 = """module lib;

pub fn identity<T>(x: T): T {
    return x;
}

pub fn api(x: i32): i32 {
    var acc: i32 = helper(x);
    var i: i32 = 0;
    while (i < 32) {
        acc = acc + ((i * 7) % 5);
        i = i + 1;
    }
    return acc;
}

fn helper(x: i32): i32 {
    return x + 1;
}
"""

MAIN_V0 = """module main;
import lib;

fn main(): i32 {
    let a = lib::api(10);
    let b = lib::identity<i32>(a);
    return b % 125;
}
"""


class PerfIncrementalSigTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not CLYNXC.is_file():
            raise RuntimeError(f"clynxc binary not found at {CLYNXC}")

    def _run_build(
        self,
        workdir: Path,
        entry: Path,
        out: Path,
        timings: Path,
        extra_args: tuple[str, ...] = (),
        extra_env: dict[str, str] | None = None,
    ) -> tuple[dict, str]:
        env = dict(os.environ)
        env.pop("CLYNX_NO_INCREMENTAL", None)
        env.pop("CRUX_NO_INCREMENTAL", None)
        if extra_env:
            env.update(extra_env)
        proc = subprocess.run(
            [
                str(CLYNXC),
                "build",
                str(entry),
                "-o",
                str(out),
                "--timings",
                str(timings),
                "--explain-cache",
                *extra_args,
            ],
            cwd=str(workdir),
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"clynxc build failed ({proc.returncode}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        data = json.loads(timings.read_text(encoding="utf-8"))
        return data, proc.stderr

    def _run_exe(self, exe: Path) -> int:
        proc = subprocess.run([str(exe)], capture_output=True, check=False)
        return proc.returncode

    def test_private_edits_keep_downstream_cached(self) -> None:
        tmp = Path(tempfile.mkdtemp(prefix="t4_priv_"))
        try:
            lib = tmp / "lib.cx"
            main = tmp / "main.cx"
            out = tmp / f"app{EXE}"
            timings = tmp / "timings.json"

            lib.write_text(LIB_V0, encoding="utf-8")
            main.write_text(MAIN_V0, encoding="utf-8")

            # Cold build: all 3 CGUs (lib, main, <instances>) compiled.
            cold, _ = self._run_build(tmp, main, out, timings)
            self.assertEqual(cold["counters"]["cgus_built"], 3)
            self.assertEqual(cold["counters"]["cgus_reused"], 0)
            rc0 = self._run_exe(out)

            # 1) Simple private body edit: only lib CGU rebuilds, 0 downstream recompiles.
            lib.write_text(LIB_V0.replace("return x + 1;", "return x + 2;"), encoding="utf-8")
            d1, err1 = self._run_build(tmp, main, out, timings)
            self.assertEqual(d1["counters"]["cgus_built"], 1, err1)
            self.assertEqual(d1["counters"]["cgus_reused"], 2, err1)
            self.assertEqual(self._run_exe(out), (rc0 + 1) % 125)

            # 2) Private body edit introducing a closure: still 0 downstream recompiles!
            lib.write_text(
                LIB_V0.replace(
                    "return x + 1;",
                    "let f = fn(v: i32): i32 => v + 5; return f(x);",
                ),
                encoding="utf-8",
            )
            d2, err2 = self._run_build(tmp, main, out, timings)
            self.assertEqual(d2["counters"]["cgus_built"], 1, err2)
            self.assertEqual(d2["counters"]["cgus_reused"], 2, err2)
            self.assertEqual(self._run_exe(out), (rc0 + 4) % 125)

            # 3) Adding an unreferenced private helper function: still 0 downstream recompiles!
            lib.write_text(
                LIB_V0.replace("return x + 1;", "return helper2(x);")
                + "\nfn helper2(x: i32): i32 { return x + 7; }\n",
                encoding="utf-8",
            )
            d3, err3 = self._run_build(tmp, main, out, timings)
            self.assertEqual(d3["counters"]["cgus_built"], 1, err3)
            self.assertEqual(d3["counters"]["cgus_reused"], 2, err3)
            self.assertEqual(self._run_exe(out), (rc0 + 6) % 125)

            # 4) Soundness verification via --verify-incremental on the private-helper edit.
            verify = subprocess.run(
                [str(CLYNXC), "build", str(main), "-o", str(out), "--verify-incremental"],
                cwd=str(tmp),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(verify.returncode, 0, verify.stderr)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    def test_public_signature_and_generic_body_invalidate_downstream(self) -> None:
        tmp = Path(tempfile.mkdtemp(prefix="t4_sound_"))
        try:
            lib = tmp / "lib.cx"
            main = tmp / "main.cx"
            out = tmp / f"app{EXE}"
            timings = tmp / "timings.json"

            lib.write_text(LIB_V0, encoding="utf-8")
            main.write_text(MAIN_V0, encoding="utf-8")

            self._run_build(tmp, main, out, timings)
            rc0 = self._run_exe(out)

            # 1) Generic / inline body edit MUST invalidate downstream <instances> CGU.
            lib.write_text(
                LIB_V0.replace(
                    "pub fn identity<T>(x: T): T {\n    return x;\n}",
                    "pub fn identity<T>(x: T): T {\n    let y: T = move x;\n    return y;\n}",
                ),
                encoding="utf-8",
            )
            d_gen, err_gen = self._run_build(tmp, main, out, timings)
            self.assertGreaterEqual(d_gen["counters"]["cgus_built"], 2, err_gen)
            self.assertIn("(<instances>) key miss", err_gen)

            # 2) Public signature edit MUST invalidate downstream main CGU.
            lib.write_text(
                LIB_V0.replace("pub fn api(x: i32): i32", "pub fn api(x: i32, y: i32): i32").replace(
                    "helper(x);", "helper(x + y);"
                ),
                encoding="utf-8",
            )
            main.write_text(
                MAIN_V0.replace("lib::api(10)", "lib::api(10, 3)"),
                encoding="utf-8",
            )
            d_sig, err_sig = self._run_build(tmp, main, out, timings)
            self.assertGreaterEqual(d_sig["counters"]["cgus_built"], 2, err_sig)
            self.assertIn("(main) key miss", err_sig)
            self.assertEqual(self._run_exe(out), (rc0 + 3) % 125)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    def test_release_thinlto_cache_populated_and_respects_no_incremental(self) -> None:
        tmp = Path(tempfile.mkdtemp(prefix="t4_lto_"))
        try:
            lib = tmp / "lib.cx"
            main = tmp / "main.cx"
            out = tmp / f"app{EXE}"
            timings = tmp / "timings.json"
            link_line = tmp / "link_line.txt"

            # Keep `api` large enough that O2 cross-unit inline does not copy it into `main`.
            big_loop = "\n".join(
                f"    acc = acc + ((x + {i}) * 3) % 17;" for i in range(40)
            )
            lib_lto = f"""module lib;

pub fn identity<T>(x: T): T {{
    return x;
}}

pub fn api(x: i32): i32 {{
    var acc: i32 = helper(x);
{big_loop}
    return acc;
}}

fn helper(x: i32): i32 {{
    return x + 1;
}}
"""
            lib.write_text(lib_lto, encoding="utf-8")
            main.write_text(MAIN_V0, encoding="utf-8")

            # Cold --release --lto=thin build.
            cold, err_cold = self._run_build(
                tmp,
                main,
                out,
                timings,
                extra_args=("--release", "--lto=thin"),
                extra_env={"CRUX_INTERNAL_LINK_LINE": str(link_line)},
            )
            cold_link_ms = cold["milliseconds"].get("link", 0.0)
            link_args = link_line.read_text(encoding="utf-8").splitlines()
            cache_flag = "/lldltocache:" if os.name == "nt" else (
                "-cache_path_lto" if sys.platform == "darwin" else "--thinlto-cache-dir="
            )
            matching_flags = [a for a in link_args if a.lower().startswith(cache_flag.lower())]
            self.assertTrue(
                matching_flags,
                f"Expected ThinLTO cache flag '{cache_flag}' in link args: {link_args}",
            )
            lto_caches = list(tmp.rglob("thinlto-cache"))
            self.assertEqual(len(lto_caches), 1, f"Expected 1 thinlto-cache dir, got {lto_caches}")
            cold_entries = list(lto_caches[0].iterdir())
            self.assertGreater(len(cold_entries), 0, "thinlto-cache should be populated on cold link")

            # Warm --release --lto=thin build after private helper body edit.
            lib.write_text(lib_lto.replace("return x + 1;", "return x + 9;"), encoding="utf-8")
            warm, err_warm = self._run_build(
                tmp,
                main,
                out,
                timings,
                extra_args=("--release", "--lto=thin"),
                extra_env={"CRUX_INTERNAL_LINK_LINE": str(link_line)},
            )
            warm_link_ms = warm["milliseconds"].get("link", 0.0)
            self.assertGreaterEqual(warm["counters"]["cgus_reused"], 2, err_warm)
            self.assertEqual(warm["counters"]["cgus_built"], 1, err_warm)
            self.assertGreater(len(list(lto_caches[0].iterdir())), 0)
            print(
                f"[perf-t4] release thinlto link: cold={cold_link_ms:.1f}ms warm={warm_link_ms:.1f}ms "
                f"(cgus_built={warm['counters']['cgus_built']}, cgus_reused={warm['counters']['cgus_reused']})"
            )

            # CLYNX_NO_INCREMENTAL=1 must omit persistent ThinLTO cache flag.
            self._run_build(
                tmp,
                main,
                out,
                timings,
                extra_args=("--release", "--lto=thin"),
                extra_env={
                    "CRUX_INTERNAL_LINK_LINE": str(link_line),
                    "CLYNX_NO_INCREMENTAL": "1",
                },
            )
            no_inc_args = link_line.read_text(encoding="utf-8").splitlines()
            no_inc_cache_flags = [a for a in no_inc_args if a.lower().startswith(cache_flag.lower())]
            self.assertEqual(
                no_inc_cache_flags,
                [],
                f"Expected no ThinLTO cache flag under CLYNX_NO_INCREMENTAL=1, got {no_inc_cache_flags}",
            )
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)

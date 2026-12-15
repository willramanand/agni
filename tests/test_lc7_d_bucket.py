"""Tests for LC7 Part 2b: zero D-bucket std string compares in modules/abi/build_cache/annotations + @runtime::hook + @link::vendor."""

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


AGNIC_EXE = find_bin(
    "agnic",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)


def strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)


class Lc7DBucketTests(unittest.TestCase):
    def test_zero_unexpected_d_bucket_std_string_compares_in_cleaned_files(self):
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
            r'"std\.memory\.arena"',
            r'"std\.dylib"',
            r'"std\.cell"',
            r'"std\.sync\.mutex"',
            r'"std\.sync\.once"',
        )
        combined = re.compile("|".join(d_bucket_patterns))
        for rel in (
            "src/annotations.cpp",
            "src/lowering/abi.cpp",
            "src/build_cache.cpp",
            "src/modules.cpp",
            "src/checker.cpp",
        ):
            text = strip_comments((ROOT / rel).read_text(encoding="utf-8"))
            self.assertEqual(combined.findall(text), [], msg=f"unexpected D-bucket match in {rel}")

        # abi.cpp and build_cache.cpp both derive startup hooks strictly from `@runtime::hook`.
        for rel in ("src/lowering/abi.cpp", "src/build_cache.cpp"):
            text = strip_comments((ROOT / rel).read_text(encoding="utf-8"))
            for token in (
                'a.space != "runtime"',
                'a.name != "hook"',
                '"args"',
                '"ignore_sigpipe"',
                '"main_thread"',
                '"executable"',
            ):
                self.assertIn(token, text, msg=f"missing {token} in {rel}")

        # modules.cpp uses explicit `@link::vendor` marker rather than `std.sys.vendor.` prefix check.
        mod_text = strip_comments((ROOT / "src/modules.cpp").read_text(encoding="utf-8"))
        self.assertIn('a.space == "link" && a.name == "vendor"', mod_text)

    def test_link_vendor_annotation_and_demand(self):
        caps_proc = subprocess.run(
            [str(AGNIC_EXE), "capabilities"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=True,
            timeout=60,
        )
        caps = json.loads(caps_proc.stdout)
        by_name = {row["name"]: row for row in caps["builtin_annotations"]}
        self.assertIn("link::vendor", by_name)
        vendor_row = by_name["link::vendor"]
        self.assertEqual(vendor_row["argument"], "none")
        self.assertTrue(vendor_row["effective"])

        with tempfile.TemporaryDirectory(prefix="lc7-vendor-") as td:
            tmp = Path(td)
            empty_vendor = tmp / "empty_vendor"
            empty_vendor.mkdir()
            env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(tmp / "std-cache"),
                CRUX_INTERNAL_VENDOR_ROOT=str(empty_vendor),
            )

            bad_target = tmp / "bad_vendor_target.agni"
            bad_target.write_text(
                "module main;\n@link::vendor fn helper() {}\nfn main() {}\n",
                encoding="utf-8",
            )
            r_target = subprocess.run(
                [str(AGNIC_EXE), "check", str(bad_target), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_target.returncode, 0)
            self.assertEqual(json.loads(r_target.stdout)["diagnostics"][0]["code"], "E0801")

            bad_arg = tmp / "bad_vendor_arg.agni"
            bad_arg.write_text(
                'module main;\n@link::vendor("sqlite") extern C fn ext(): c_int;\nfn main() {}\n',
                encoding="utf-8",
            )
            r_arg = subprocess.run(
                [str(AGNIC_EXE), "check", str(bad_arg), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_arg.returncode, 0)
            self.assertEqual(json.loads(r_arg.stdout)["diagnostics"][0]["code"], "E0802")

            no_lib = tmp / "vendor_without_lib.agni"
            no_lib.write_text(
                "module main;\n@link::vendor extern C fn ext(): c_int;\nfn main() {}\n",
                encoding="utf-8",
            )
            r_nolib = subprocess.run(
                [str(AGNIC_EXE), "check", str(no_lib), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_nolib.returncode, 0)
            self.assertEqual(json.loads(r_nolib.stdout)["diagnostics"][0]["code"], "E0801")

            # Reserved crux_* runtime symbols cannot be aliased via @link::vendor unless matching
            # `@link::library("<lib>")` -> `crux_<norm_lib>_*` (excluding crux_rt_* / crux_fn_*).
            for bad_sym, lib in (
                ("crux_panic", "myvendor"),
                ("crux_allocate", "myvendor"),
                ("crux_rt_args", "rt"),
                ("crux_other_fn", "myvendor"),
            ):
                bad_vendor = tmp / f"bad_{bad_sym}.agni"
                bad_vendor.write_text(
                    "module main;\n"
                    f'@link::library("{lib}")\n'
                    "@link::vendor\n"
                    f"extern C fn {bad_sym}(): c_int;\n"
                    "fn main() {}\n",
                    encoding="utf-8",
                )
                r_bad = subprocess.run(
                    [str(AGNIC_EXE), "check", str(bad_vendor), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertNotEqual(r_bad.returncode, 0, msg=bad_sym)
                self.assertEqual(json.loads(r_bad.stdout)["diagnostics"][0]["code"], "E0611", msg=bad_sym)

            # Matching normalized prefix passes check on both functions and extern globals.
            ok_vendor_norm = tmp / "ok_vendor_norm.agni"
            ok_vendor_norm.write_text(
                "module main;\n"
                '@link::library("my-lib.v1")\n'
                "@link::vendor\n"
                "extern C let crux_my_lib_v1_flag: c_int;\n"
                '@link::library("my-lib.v1")\n'
                "@link::vendor\n"
                "extern C fn crux_my_lib_v1_init(): c_int;\n"
                "fn main() {}\n",
                encoding="utf-8",
            )
            r_ok_norm = subprocess.run(
                [str(AGNIC_EXE), "check", str(ok_vendor_norm), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertEqual(r_ok_norm.returncode, 0, msg=r_ok_norm.stdout + r_ok_norm.stderr)

            # Dead @link::vendor extern produces no link demand; reached @link::vendor extern fails E9002.
            dead_cx = tmp / "dead_vendor.agni"
            dead_cx.write_text(
                'module main;\n'
                '@link::library("myvendor")\n'
                '@link::vendor\n'
                'extern C fn unreached_ext(): c_int;\n'
                "fn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            r_dead = subprocess.run(
                [str(AGNIC_EXE), "build", str(dead_cx), "-o", str(tmp / f"dead{EXE}"), "--cache-root", str(tmp / "c1")],
                capture_output=True,
                text=True,
                env=env,
                timeout=120,
            )
            self.assertEqual(r_dead.returncode, 0, msg=r_dead.stdout + r_dead.stderr)

            live_cx = tmp / "live_vendor.agni"
            live_cx.write_text(
                'module main;\n'
                '@link::library("myvendor")\n'
                '@link::vendor\n'
                'extern C fn reached_ext(): c_int;\n'
                "fn main(): i32 { unsafe { discard reached_ext(); } return 0; }\n",
                encoding="utf-8",
            )
            r_live = subprocess.run(
                [str(AGNIC_EXE), "build", str(live_cx), "-o", str(tmp / f"live{EXE}"), "--cache-root", str(tmp / "c2")],
                capture_output=True,
                text=True,
                env=env,
                timeout=120,
            )
            self.assertNotEqual(r_live.returncode, 0)
            self.assertIn("E9002", r_live.stdout + r_live.stderr)
            self.assertIn("myvendor", r_live.stdout + r_live.stderr)

            # Stdlib vendor leaf triggers E9002 purely via `@link::vendor` without module-name special case.
            std_b3 = tmp / "std_blake3.agni"
            std_b3.write_text(
                "module main;\n"
                "import std::sys::vendor::blake3;\n"
                "fn main(): i32 { unsafe { discard blake3::blake3_version(); } return 0; }\n",
                encoding="utf-8",
            )
            r_std = subprocess.run(
                [str(AGNIC_EXE), "build", str(std_b3), "-o", str(tmp / f"std_b3{EXE}"), "--cache-root", str(tmp / "c3")],
                capture_output=True,
                text=True,
                env=env,
                timeout=120,
            )
            self.assertNotEqual(r_std.returncode, 0)
            self.assertIn("E9002", r_std.stdout + r_std.stderr)
            self.assertIn("blake3", r_std.stdout + r_std.stderr)

    def test_runtime_hook_in_capabilities_and_parser_validation(self):
        caps_proc = subprocess.run(
            [str(AGNIC_EXE), "capabilities"],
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
            ["args", "ignore_sigpipe", "main_thread", "executable", "async_main"],
        )

        with tempfile.TemporaryDirectory(prefix="lc7-hook-") as td:
            tmp = Path(td)
            env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE=str(tmp / "std-cache"))

            bad_choice = tmp / "bad_choice.agni"
            bad_choice.write_text(
                'module main;\n@runtime::hook("bogus") fn init() {}\nfn main() {}\n',
                encoding="utf-8",
            )
            r_choice = subprocess.run(
                [str(AGNIC_EXE), "check", str(bad_choice), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_choice.returncode, 0)
            self.assertEqual(json.loads(r_choice.stdout)["diagnostics"][0]["code"], "E0802")

            bad_target = tmp / "bad_target.agni"
            bad_target.write_text(
                'module main;\n@runtime::hook("args") struct S { x: i32; }\nfn main() {}\n',
                encoding="utf-8",
            )
            r_target = subprocess.run(
                [str(AGNIC_EXE), "check", str(bad_target), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertNotEqual(r_target.returncode, 0)
            self.assertEqual(json.loads(r_target.stdout)["diagnostics"][0]["code"], "E0801")

            ok_syntax = tmp / "ok_hook.agni"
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
                [str(AGNIC_EXE), "check", str(ok_syntax), "--format", "json"],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
            self.assertEqual(r_ok.returncode, 0, msg=r_ok.stdout + r_ok.stderr)

            # Cold + warm build+run exercising `@runtime::hook` scanning in both abi.cpp and build_cache.cpp.
            hooks_prog = tmp / "hooks_e2e.agni"
            hooks_prog.write_text(
                "module main;\n"
                "import std::env;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                "    let args = env::args();\n"
                "    if (args.len() < 1) { return 1; }\n"
                '    match io::println("hooks-ok") {\n'
                "        ok() => {},\n"
                "        err(_) => { return 2; },\n"
                "    }\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            cache_root = tmp / "build-cache"
            for idx in (1, 2):
                exe = tmp / f"hooks_e2e_{idx}{EXE}"
                r_build = subprocess.run(
                    [str(AGNIC_EXE), "build", str(hooks_prog), "-o", str(exe), "--cache-root", str(cache_root)],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=120,
                )
                self.assertEqual(r_build.returncode, 0, msg=r_build.stdout + r_build.stderr)
                r_run = subprocess.run([str(exe), "arg1"], capture_output=True, text=True, timeout=60)
                self.assertEqual(r_run.returncode, 0, msg=r_run.stdout + r_run.stderr)
                self.assertIn("hooks-ok", r_run.stdout)

    def test_fmt_lang_items_and_user_static_const_fn(self):
        with tempfile.TemporaryDirectory(prefix="lc7-part2c-") as td:
            tmp = Path(td)
            env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE=str(tmp / "std-cache"))
            src = tmp / "part2c.agni"
            src.write_text(
                """module main;
import std::fmt;
import std::fmt::Buffer;
import std::fmt::Describe;
import std::slice;
import std::string::StringView;

struct Pair<T> {
    pub a: T;
    pub b: T;
}

pub const fn Pair.new(a: T, b: T): Self {
    return Pair<T> { a: move a, b: move b };
}

struct Tag impl Describe {
    code: i32;
}

pub fn Tag.description(self: &Self): StringView {
    return "tag";
}

static PAIR_STATIC: Pair<i32> = Pair<i32>.new(20, 22);

fn main(): i32 {
    var storage: u8[32] = [0; 32];
    var buf = Buffer.over(&mut storage);
    let t = Tag { code: 1 };
    match buf.try_write($"{t}={PAIR_STATIC.a}") {
        ok() => {},
        err(_) => { return 1; },
    }
    if (!slice::eq(buf.as_bytes(), "tag=20".bytes())) { return 2; }
    return PAIR_STATIC.a + PAIR_STATIC.b;
}
""",
                encoding="utf-8",
            )
            exe = tmp / f"part2c{EXE}"
            r_build = subprocess.run(
                [str(AGNIC_EXE), "build", str(src), "-o", str(exe), "--cache-root", str(tmp / "c1")],
                capture_output=True,
                text=True,
                env=env,
                timeout=120,
            )
            self.assertEqual(r_build.returncode, 0, msg=r_build.stdout + r_build.stderr)
            r_run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(r_run.returncode, 42, msg=r_run.stdout + r_run.stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

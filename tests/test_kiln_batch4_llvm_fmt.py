"""Regression tests for Kiln Batch 4: FR-310 (LLVM AsmParser + spin_loop) and FR-309 (marked closures fmt)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class KilnBatch4LlvmFmtTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-b4-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)
        self.env.pop("AGNI_FMT_ENGINE", None)

    def invoke(self, *args, input_bytes=None, env_extra=None, cwd=None):
        env = dict(self.env, **(env_extra or {}))
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.root,
            env=env,
            input=input_bytes,
            capture_output=True,
            timeout=120,
        )

    def test_fr310_spin_loop_and_black_box_debug_release_run_test(self):
        main_src = """module main;
import std::hint;

fn main(): i32 {
    hint::spin_loop();
    let v = hint::black_box(42);
    assert(v == 42);
    return 0;
}

test "spin_loop_and_black_box" {
    hint::spin_loop();
    let x: i32 = hint::black_box(7);
    assert(x == 7);
}
"""
        src = self.root / "main.agni"
        src.write_text(main_src, encoding="utf-8")

        for release in (False, True):
            exe = self.root / (("rel" if release else "dev") + (".exe" if os.name == "nt" else ""))
            cache = self.root / ("cache-rel" if release else "cache-dev")
            args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
            if release:
                args.append("--release")
            build = self.invoke(*args)
            self.assertEqual(
                build.returncode,
                0,
                (release, build.stdout.decode(errors="replace"), build.stderr.decode(errors="replace")),
            )
            run_exe = subprocess.run([str(exe)], cwd=self.root, capture_output=True, timeout=30)
            self.assertEqual(
                run_exe.returncode,
                0,
                (release, run_exe.stdout.decode(errors="replace"), run_exe.stderr.decode(errors="replace")),
            )

        run_cmd = self.invoke("run", str(src), "--cache-root", str(self.root / "cache-run"))
        self.assertEqual(
            run_cmd.returncode,
            0,
            (run_cmd.stdout.decode(errors="replace"), run_cmd.stderr.decode(errors="replace")),
        )

        pkg = self.root / "pkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "agni.toml").write_text(
            '[package]\nname = "spin_pkg"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        (pkg / "src" / "main.agni").write_text(main_src, encoding="utf-8")
        test_cmd = self.invoke("test", "--no-daemon", cwd=pkg)
        self.assertEqual(
            test_cmd.returncode,
            0,
            (test_cmd.stdout.decode(errors="replace"), test_cmd.stderr.decode(errors="replace")),
        )

    def test_fr310_spin_loop_only_release(self):
        src = self.root / "spin_only.agni"
        src.write_text("module main;\nimport std::hint;\nfn main() { hint::spin_loop(); }\n", encoding="utf-8")
        exe = self.root / ("spin_only" + (".exe" if os.name == "nt" else ""))
        build = self.invoke("build", str(src), "--release", "-o", str(exe), "--cache-root", str(self.root / "cache-s"))
        self.assertEqual(
            build.returncode,
            0,
            (build.stdout.decode(errors="replace"), build.stderr.decode(errors="replace")),
        )
        run_exe = subprocess.run([str(exe)], cwd=self.root, capture_output=True, timeout=30)
        self.assertEqual(run_exe.returncode, 0)

    def test_fr309_marked_closures_all_positions_and_engines(self):
        source = (
            "module main;\n"
            "\n"
            "@codegen::inline\n"
            "fn apply<F: FnMut(usize): void>(count: usize, body: F) {\n"
            "    var call = move body;\n"
            "    for (row in 0..count) {\n"
            "        call(row);\n"
            "    }\n"
            "}\n"
            "\n"
            "fn main() {\n"
            "    var sum: usize = 0;\n"
            "    apply(4, @codegen::inline fn(row: usize) { sum += row; });\n"
            "    var f = @codegen::inline fn(x: i32): i32 { return x + 1; };\n"
            "    let g = (@codegen::inline fn(x: i32): i32 { return x + 1; });\n"
            "    @codegen::inline fn(x: i32): i32 { return x + 1; };\n"
            "    let h = @codegen::noinline fn(x: i32): i32 => x + 1;\n"
            "    let k = @codegen::inline\n"
            "        fn(x: i32): i32 { return x + 1; };\n"
            "    assert(sum == 6);\n"
            "    assert(f(1) == 2);\n"
            "    assert(g(2) == 3);\n"
            "    assert(h(3) == 4);\n"
            "    assert(k(4) == 5);\n"
            "}\n"
        ).encode("utf-8")

        cfg = self.root / "agni-fmt.toml"
        cfg.write_bytes(b'profile = "first-party"\n')
        filepath = str(self.root / "marked.agni")

        for engine in (None, "cxx"):
            env_extra = {"AGNI_FMT_ENGINE": engine} if engine else None
            r1 = self.invoke(
                "fmt", "--stdin", "--stdin-filepath", filepath, "--config", str(cfg),
                input_bytes=source,
                env_extra=env_extra,
            )
            self.assertEqual(
                r1.returncode,
                0,
                (engine, r1.stdout.decode(errors="replace"), r1.stderr.decode(errors="replace")),
            )
            self.assertNotIn(b"@@", r1.stdout)
            r2 = self.invoke(
                "fmt", "--stdin", "--stdin-filepath", filepath, "--config", str(cfg), "--check",
                input_bytes=r1.stdout,
                env_extra=env_extra,
            )
            self.assertEqual(
                r2.returncode,
                0,
                (engine, r2.stdout.decode(errors="replace"), r2.stderr.decode(errors="replace")),
            )

        rj = self.invoke(
            "fmt", "--stdin", "--stdin-filepath", filepath, "--config", str(cfg), "--format", "json",
            input_bytes=source,
        )
        self.assertEqual(
            rj.returncode,
            0,
            (rj.stdout.decode(errors="replace"), rj.stderr.decode(errors="replace")),
        )
        payload = json.loads(rj.stdout.decode("utf-8"))
        self.assertEqual(payload["status"], "success")
        self.assertNotIn("@@", payload["formatted_source"])

        formatted_path = self.root / "marked.agni"
        formatted_path.write_bytes(r1.stdout)
        build = self.invoke("build", str(formatted_path), "--release", "--cache-root", str(self.root / "cache-fmt"))
        self.assertEqual(
            build.returncode,
            0,
            (build.stdout.decode(errors="replace"), build.stderr.decode(errors="replace")),
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()

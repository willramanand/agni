"""L4.2b tests: bounded partition/placement memo, key invalidation, tamper fallback, and timing.

Usage:
  python -I tests/test_l4_2b_partition_memo.py [<agni>] [<work_dir>]
"""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"{name}{EXE}",
        REPO / "build" / f"{name}{EXE}",
        REPO / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError(f"{name} binary not found")


AGNI_EXE = find_bin(
    "agni",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)
WORK_ROOT = (
    Path(sys.argv.pop(1)).resolve()
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
    else None
)


def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=240):
    merged = dict(os.environ)
    merged["AGNI_DAEMON"] = "off"
    merged["AGNI_STD_CACHE"] = "off"
    merged["AGNI_COLOR"] = "never"
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if expected is not None and proc.returncode != expected:
        raise AssertionError(
            f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


def write_tree(root: Path, files: dict[str, str]) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    return root / "main.agni"


def find_pmem_files(root: Path) -> list[Path]:
    return sorted(p for p in root.rglob("*.pmem") if p.is_file())


class L42bPartitionMemoTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            case_dir = WORK_ROOT / self._testMethodName
            shutil.rmtree(case_dir, ignore_errors=True)
            case_dir.mkdir(parents=True, exist_ok=True)
            self.root = case_dir
        else:
            tmp = tempfile.TemporaryDirectory(prefix="l4_2b-")
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)

    def _base_files(self, main_bias: int = 1, shared_bias: int = 0) -> dict[str, str]:
        return {
            "shared.agni": (
                "module shared;\n"
                "import std::collection::ArrayList;\n"
                "import std::task;\n"
                "pub struct Err { pub code: i32; }\n"
                "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                "pub enum Slot<T: Copy>: Copy { empty, full { pub v: T } }\n"
                "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                "pub fn slot_val<T: Copy>(s: Slot<T>, fallback: T): T {\n"
                "    match s {\n"
                "        .empty => { return fallback; },\n"
                "        .full { v } => { return v; },\n"
                "    }\n"
                "}\n"
                "pub fn list_len<T: Copy>(x: T): usize {\n"
                "    var list = ArrayList<T>::new();\n"
                "    list.push(x);\n"
                "    list.push(x);\n"
                "    return list.len();\n"
                "}\n"
                "pub async fn async_add<T: Copy>(tag: T, a: i32): i32 {\n"
                "    let b = wrap<T>(tag);\n"
                "    discard b;\n"
                f"    return a + {shared_bias};\n"
                "}\n"
                "pub fn checked_step(x: i32): i32 fails Err {\n"
                "    if (x < 0) { return err(Err { code: 1 }); }\n"
                "    return ok(x + 2);\n"
                "}\n"
            ),
            "helper.agni": (
                "module helper;\n"
                "import shared;\n"
                "import std::task;\n"
                "fn helper_priv(v: i32): i32 { return v + 1; }\n"
                "pub fn compute(x: i32): i32 {\n"
                "    let b = shared::wrap<i32>(x);\n"
                "    let s = shared::Slot<i32>::full { v: b.v };\n"
                "    let sv = shared::slot_val<i32>(s, 0);\n"
                "    let ln = shared::list_len<i32>(sv) as i32;\n"
                "    let ar = task::block_on(shared::async_add<i32>(sv, ln));\n"
                "    let c = match shared::checked_step(ar) { ok(v) => v, err(_) => 0, };\n"
                "    return helper_priv(c + sv);\n"
                "}\n"
            ),
            "main.agni": (
                "module app;\n"
                "import helper;\n"
                "import shared;\n"
                "fn main(): i32 {\n"
                "    let h = helper::compute(5);\n"
                "    let b = shared::wrap<bool>(true);\n"
                "    let bonus = if (b.v) { 3 } else { 0 };\n"
                f"    return h + bonus + {main_bias};\n"
                "}\n"
            ),
        }

    def test_generic_closure_replay_direct_and_erased(self) -> None:
        # A closure inside a generic function needs its own instance. Exercise both
        # the direct call and the vtable built when &F is passed as &Fn.
        main_src = write_tree(self.root / "src", {"main.agni": (
            "module main;\n"
            "fn via_ref(f: &Fn(i32): i32): i32 { return f(10); }\n"
            "fn erased<F: Fn(i32): i32>(f: &F): i32 { return via_ref(f); }\n"
            "fn capture<T>(tag: T, bias: i32): i32 {\n"
            "    let add = fn(v: i32): i32 => v + bias;\n"
            "    return erased(&add) + add(2);\n"
            "}\n"
            "fn main(): i32 { return capture(true, 15); }\n"
        )})
        env = {
            "AGNI_PARTITION_CACHE": str(self.root / "pmem"),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            "AGNI_INTERNAL_SINK_CHECK": "1",
        }
        # Share only the partition memo. Separate output caches force each build
        # to materialize the closure instead of reusing the previous executable.
        for name, flags in (("cold", []), ("traced", ["--trace-resources"]), ("plain", [])):
            with self.subTest(build=name):
                exe = self.root / f"{name}{EXE}"
                result = run_cmd(
                    AGNI_EXE, "build", main_src, "-o", exe, "--cache-root",
                    self.root / f"cache-{name}", "--emit-llvm", *flags, env=env,
                )
                if name == "cold":
                    self.assertIn("[partition-memo] miss", result.stderr)
                    self.assertIn("[partition-memo] written", result.stderr)
                else:
                    self.assertIn("[partition-memo] hit", result.stderr)
                run_cmd(exe, expected=42)

    def test_async_tcp_closure_replay(self) -> None:
        # Nested async operations, generic closures and erased calls in one graph.
        # A failed replay used to leave operation frames pointing into a discarded
        # partition, crashing the next suspension check during the rebuild.
        src = HERE / "fixtures" / "sql_async" / "tcp_1000_echo.agni"
        env = {
            "AGNI_PARTITION_CACHE": str(self.root / "pmem"),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            "AGNI_INTERNAL_SINK_CHECK": "1",
        }
        for step in ("cold", "warm"):
            exe = self.root / f"tcp-{step}{EXE}"
            result = run_cmd(
                AGNI_EXE, "build", src, "--debug=full", "-o", exe,
                "--cache-root", self.root / step, env=env,
            )
            expected = "written" if step == "cold" else "hit"
            self.assertIn(f"[partition-memo] {expected}", result.stderr)
            run_cmd(exe)

    def test_private_edit_hits_memo_and_matches_off_and_clean(self) -> None:
        proj = self.root / "proj"
        cache_dir = proj / ".agni"
        pmem_dir = self.root / "pmem"
        exe_memo = self.root / f"memo{EXE}"
        exe_off = self.root / f"off{EXE}"
        exe_clean = self.root / f"clean{EXE}"
        t_memo = self.root / "memo_timings.json"
        t_off = self.root / "off_timings.json"

        files = self._base_files(main_bias=1)
        main_src = write_tree(proj, files)
        env_trace = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
        }
        r_cold = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--cache-root",
            cache_dir,
            "-o",
            exe_memo,
            "--format",
            "json",
            env=env_trace,
        )
        self.assertIn("[partition-memo] miss", r_cold.stderr)
        self.assertIn("[partition-memo] written", r_cold.stderr)
        pmems = find_pmem_files(pmem_dir)
        self.assertEqual(len(pmems), 1, pmems)
        self.assertEqual(run_cmd(exe_memo, expected=None).returncode, 14)

        # Warm private edit in main.agni hits .pmem cleanly and matches AGNI_INTERNAL_PARTITION_MEMO=off.
        files["main.agni"] = self._base_files(main_bias=4)["main.agni"]
        write_tree(proj, files)
        r_memo = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--cache-root",
            cache_dir,
            "-o",
            exe_memo,
            "--timings",
            t_memo,
            "--verify-incremental",
            "--format",
            "json",
            env=env_trace,
        )
        self.assertIn("[partition-memo] hit", r_memo.stderr)
        self.assertIn("matches a clean build", r_memo.stderr)
        c_memo = json.loads(t_memo.read_text(encoding="utf-8"))["counters"]

        # Compare placement counters on the same edit with memo disabled on a twin cache.
        off_proj = self.root / "proj_off"
        off_cache = off_proj / ".agni"
        off_src = write_tree(off_proj, self._base_files(main_bias=1))
        env_off = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_PARTITION_MEMO": "off",
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
        }
        run_cmd(AGNI_EXE, "build", off_src, "--cache-root", off_cache, "-o", exe_off, env=env_off)
        write_tree(off_proj, files)
        r_off = run_cmd(
            AGNI_EXE,
            "build",
            off_src,
            "--cache-root",
            off_cache,
            "-o",
            exe_off,
            "--timings",
            t_off,
            "--format",
            "json",
            env=env_off,
        )
        self.assertNotIn("[partition-memo] hit", r_off.stderr)
        self.assertNotIn("[partition-memo] written", r_off.stderr)
        c_off = json.loads(t_off.read_text(encoding="utf-8"))["counters"]

        for key in (
            "cgus_built",
            "cgus_reused",
            "instances",
            "instances_placed",
            "partition_keys_recomputed",
        ):
            self.assertEqual(c_memo[key], c_off[key], f"mismatch for {key}: {c_memo} vs {c_off}")
        self.assertLessEqual(c_memo["instances_requested"], c_off["instances_requested"])

        # Clean --no-incremental build parity and default cache directory when env var is unset.
        clean_dir = self.root / "proj_clean"
        clean_src = write_tree(clean_dir, files)
        r_clean = run_cmd(
            AGNI_EXE,
            "build",
            clean_src,
            "--cache-root",
            clean_dir / ".agni",
            "--no-incremental",
            "-o",
            exe_clean,
            env={"AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1"},
        )
        self.assertNotIn("[partition-memo] hit", r_clean.stderr)
        self.assertEqual(run_cmd(exe_memo, expected=None).returncode, 17)
        self.assertEqual(run_cmd(exe_off, expected=None).returncode, 17)
        self.assertEqual(run_cmd(exe_clean, expected=None).returncode, 17)

    def test_default_partition_cache_dir_and_o2_inline_parity(self) -> None:
        proj = self.root / "proj_o2"
        cache_dir = proj / ".agni"
        local_cache = self.root / "localapp"
        exe = self.root / f"o2{EXE}"
        files = self._base_files(main_bias=2)
        main_src = write_tree(proj, files)
        env = {
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            "LOCALAPPDATA": str(local_cache),
            "XDG_CACHE_HOME": str(local_cache),
        }

        clean_env = dict(os.environ)
        clean_env.pop("AGNI_PARTITION_CACHE", None)
        merged_env = {**clean_env, **env, "AGNI_DAEMON": "off", "AGNI_STD_CACHE": "off", "AGNI_COLOR": "never"}
        r0 = subprocess.run(
            [str(AGNI_EXE), "build", str(main_src), "--opt-level=2", "--cache-root", str(cache_dir), "-o", str(exe)],
            env=merged_env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=240,
        )
        self.assertEqual(r0.returncode, 0, r0.stderr + r0.stdout)
        self.assertIn("[partition-memo] written", r0.stderr)
        default_pmems = find_pmem_files(local_cache)
        self.assertEqual(len(default_pmems), 1, default_pmems)

        files["main.agni"] = self._base_files(main_bias=6)["main.agni"]
        write_tree(proj, files)
        r1 = subprocess.run(
            [
                str(AGNI_EXE),
                "build",
                str(main_src),
                "--opt-level=2",
                "--verify-incremental",
                "--cache-root",
                str(cache_dir),
                "-o",
                str(exe),
            ],
            env=merged_env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=240,
        )
        self.assertEqual(r1.returncode, 0, r1.stderr + r1.stdout)
        self.assertIn("[partition-memo] hit", r1.stderr)
        self.assertIn("matches a clean build", r1.stderr)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 19)

    def test_invalidation_on_public_generic_and_effect_edits(self) -> None:
        proj = self.root / "inv_proj"
        cache_dir = proj / ".agni"
        pmem_dir = self.root / "inv_pmem"
        exe = self.root / f"inv{EXE}"
        files = self._base_files(main_bias=1, shared_bias=0)
        main_src = write_tree(proj, files)
        env = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
        }

        run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 14)

        # 1. Generic template body edit in shared::async_add invalidates .pmem cleanly.
        files["shared.agni"] = self._base_files(main_bias=1, shared_bias=5)["shared.agni"]
        write_tree(proj, files)
        r1 = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env=env,
        )
        self.assertIn("[partition-memo] miss", r1.stderr)
        self.assertIn("[partition-memo] written", r1.stderr)
        self.assertIn("matches a clean build", r1.stderr)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 19)

        # 2. Subsequent private edit hits the freshly rewritten .pmem.
        files["main.agni"] = self._base_files(main_bias=2, shared_bias=5)["main.agni"]
        write_tree(proj, files)
        r2 = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env=env,
        )
        self.assertIn("[partition-memo] hit", r2.stderr)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 20)

        # 3. Effect-changing private body edit (new generic call shared::wrap<u32>) invalidates unit app.
        files["main.agni"] = (
            "module app;\n"
            "import helper;\n"
            "import shared;\n"
            "fn main(): i32 {\n"
            "    let h = helper::compute(5);\n"
            "    let b = shared::wrap<bool>(true);\n"
            "    let w = shared::wrap<u32>(3 as u32);\n"
            "    let bonus = if (b.v) { w.v as i32 } else { 0 };\n"
            "    return h + bonus + 2;\n"
            "}\n"
        )
        write_tree(proj, files)
        r3 = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env=env,
        )
        self.assertIn("[partition-memo] miss", r3.stderr)
        self.assertIn("[partition-memo] written", r3.stderr)
        self.assertIn("matches a clean build", r3.stderr)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 20)

        # 4. Public signature edit in helper.agni invalidates helper and rebuilds parity cleanly.
        files["helper.agni"] = files["helper.agni"].replace(
            "pub fn compute(x: i32): i32 {", "pub fn compute(x: i32, delta: i32): i32 {"
        ).replace("return helper_priv(c + sv);", "return helper_priv(c + sv) + delta;")
        files["main.agni"] = files["main.agni"].replace("helper::compute(5)", "helper::compute(5, 4)")
        write_tree(proj, files)
        r4 = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env=env,
        )
        self.assertIn("[partition-memo] miss", r4.stderr)
        self.assertIn("[partition-memo] written", r4.stderr)
        self.assertIn("matches a clean build", r4.stderr)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 24)

        # 5. Adding a new private function call in helper.agni invalidates helper cleanly.
        files["helper.agni"] = files["helper.agni"].replace(
            "fn helper_priv(v: i32): i32 { return v + 1; }",
            "fn helper_extra(v: i32): i32 { return v + 2; }\nfn helper_priv(v: i32): i32 { return helper_extra(v); }",
        )
        write_tree(proj, files)
        r5 = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env=env,
        )
        self.assertIn("[partition-memo] miss", r5.stderr)
        self.assertIn("[partition-memo] written", r5.stderr)
        self.assertIn("matches a clean build", r5.stderr)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 25)

    def test_tamper_truncation_trailing_and_oversize_fallback_heals(self) -> None:
        proj = self.root / "tamper_proj"
        cache_dir = proj / ".agni"
        pmem_dir = self.root / "tamper_pmem"
        exe = self.root / f"tamper{EXE}"
        files = self._base_files(main_bias=1)
        main_src = write_tree(proj, files)
        env = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
        }

        run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env)
        pmems = find_pmem_files(pmem_dir)
        self.assertEqual(len(pmems), 1, pmems)
        pmem = pmems[0]
        valid = pmem.read_bytes()

        cases = []
        # 1. Flip leading MAC hex digit
        mac_pos = valid.find(b"\nmac ")
        self.assertNotEqual(mac_pos, -1, valid[:128])
        mac_flipped = bytearray(valid)
        mac_idx = mac_pos + 6
        mac_flipped[mac_idx] = ord("0") if mac_flipped[mac_idx] != ord("0") else ord("1")
        cases.append(("mac_flip", bytes(mac_flipped)))
        # 2. Truncated mid-file
        cases.append(("truncated", valid[: max(16, len(valid) // 2)]))
        # 3. Trailing garbage appended after valid payload
        cases.append(("trailing", valid + b"GARBAGE\n"))
        # 4. Payload byte mutated while keeping MAC untouched
        mid = len(valid) // 2
        payload_flipped = bytearray(valid)
        payload_flipped[mid] = ord("X") if payload_flipped[mid] != ord("X") else ord("Y")
        cases.append(("payload_flip", bytes(payload_flipped)))
        # 5. Oversized file exceeding bounded .pmem limit
        cases.append(("oversized", b"agni-partition-memo 1\n" + b"A" * (17 * 1024 * 1024)))

        for step, (label, corrupted) in enumerate(cases, start=2):
            pmem.write_bytes(corrupted)
            files["main.agni"] = self._base_files(main_bias=step)["main.agni"]
            write_tree(proj, files)
            res = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] invalid_or_tampered", res.stderr, label)
            self.assertIn("[partition-memo] written", res.stderr, label)
            self.assertIn("matches a clean build", res.stderr, label)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 13 + step, label)

            # Healed .pmem hits immediately on the following private edit.
            files["main.agni"] = self._base_files(main_bias=step + 20)["main.agni"]
            write_tree(proj, files)
            healed = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] hit", healed.stderr, label)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 33 + step, label)

    def test_multi_hundred_module_timing_and_placement_speedup(self) -> None:
        leaf_count = 300
        proj = self.root / "scale_proj"
        cache_dir = proj / ".agni"
        pmem_dir = self.root / "scale_pmem"
        exe = self.root / f"scale{EXE}"
        t_off = self.root / "scale_off.json"
        t_memo = self.root / "scale_memo.json"

        files: dict[str, str] = {}
        tags = "".join(f"pub struct Tag{i:03d}: Copy {{ pub x: i32; }}\n" for i in range(leaf_count))
        files["shared.agni"] = (
            "module shared;\n"
            "pub struct Err { pub code: i32; }\n"
            + tags
            + "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
            + "pub struct Pair<A: Copy, B: Copy>: Copy { pub a: A; pub b: B; }\n"
            + "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
            + "pub fn mix<A: Copy, B: Copy>(a: A, b: B): Pair<A, B> { return Pair<A, B> { a: a, b: b }; }\n"
            + "pub fn check_pos(x: i32): i32 fails Err {\n"
            + "    if (x < 0) { return err(Err { code: 1 }); }\n"
            + "    return ok(x + 1);\n"
            + "}\n"
        )
        group_size = 50
        group_count = (leaf_count + group_size - 1) // group_size
        for i in range(leaf_count):
            tag = f"shared::Tag{i:03d}"
            files[f"m{i:03d}.agni"] = (
                f"module m{i:03d};\n"
                "import shared;\n"
                f"pub fn step_{i:03d}(x: i32): i32 {{\n"
                f"    let b = shared::wrap<{tag}>({tag} {{ x: x }});\n"
                f"    let p = shared::mix<{tag}, i32>(b.v, x);\n"
                "    let r = match shared::check_pos(p.b) { ok(v) => v, err(_) => 0, };\n"
                f"    return r + ({i % 7});\n"
                "}\n"
            )
        for g in range(group_count):
            s = g * group_size
            e = min(leaf_count, s + group_size)
            imps = "".join(f"import m{i:03d};\n" for i in range(s, e))
            calls = " + ".join(f"m{i:03d}::step_{i:03d}(x)" for i in range(s, e))
            files[f"g{g:02d}.agni"] = (
                f"module g{g:02d};\n"
                + imps
                + f"pub fn sum_{g:02d}(x: i32): i32 {{ return {calls}; }}\n"
            )
        rimps = "".join(f"import g{g:02d};\n" for g in range(group_count))
        rcalls = " + ".join(f"g{g:02d}::sum_{g:02d}(1)" for g in range(group_count))
        files["main.agni"] = (
            "module app;\n" + rimps + f"fn main(): i32 {{ return ({rcalls}) % 97 + 1; }}\n"
        )
        main_src = write_tree(proj, files)

        env_on = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
        }
        env_off = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_PARTITION_MEMO": "off",
        }
        run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env_on)
        cold_exit = run_cmd(exe, expected=None).returncode

        memo_samples: list[float] = []
        off_samples: list[float] = []
        d_memo: dict = {}
        d_off: dict = {}
        delta = 2
        for _ in range(3):
            files["main.agni"] = (
                "module app;\n" + rimps + f"fn main(): i32 {{ return ({rcalls}) % 97 + {delta}; }}\n"
            )
            write_tree(proj, files)
            r_memo = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                "--timings",
                t_memo,
                "--format",
                "json",
                env=env_on,
            )
            self.assertIn("[partition-memo] hit", r_memo.stderr)
            memo_exit = run_cmd(exe, expected=None).returncode
            self.assertEqual(memo_exit, (cold_exit + delta - 1))
            d_memo = json.loads(t_memo.read_text(encoding="utf-8"))
            memo_samples.append(d_memo["milliseconds"]["partition"])
            delta += 1

            files["main.agni"] = (
                "module app;\n" + rimps + f"fn main(): i32 {{ return ({rcalls}) % 97 + {delta}; }}\n"
            )
            write_tree(proj, files)
            run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                "--timings",
                t_off,
                "--format",
                "json",
                env=env_off,
            )
            off_exit = run_cmd(exe, expected=None).returncode
            self.assertEqual(off_exit, (cold_exit + delta - 1))
            d_off = json.loads(t_off.read_text(encoding="utf-8"))
            off_samples.append(d_off["milliseconds"]["partition"])
            delta += 1

        part_memo = min(memo_samples)
        part_off = min(off_samples)
        self.assertEqual(d_memo["counters"]["instances"], d_off["counters"]["instances"])
        self.assertEqual(d_memo["counters"]["instances_placed"], d_off["counters"]["instances_placed"])
        self.assertLess(
            d_memo["counters"]["instances_requested"],
            d_off["counters"]["instances_requested"],
        )
        self.assertLess(
            part_memo,
            part_off,
            f"expected speedup: min(memo)={part_memo}ms ({memo_samples}) vs min(off)={part_off}ms ({off_samples})",
        )

    def test_async_generic_frame_parallel_workers_storage_parity(self) -> None:
        leaf_count = 180
        proj = self.root / "async_frame_proj"
        cache_dir = proj / ".agni"
        pmem_dir = self.root / "async_frame_pmem"
        exe = self.root / f"async_frame{EXE}"
        t_path = self.root / "async_frame_timings.json"

        tags = "".join(f"pub struct ATag{i:03d}: Copy {{ pub v: i32; }}\n" for i in range(leaf_count))
        files: dict[str, str] = {
            "shared.agni": (
                "module shared;\n"
                "import std::task;\n"
                + tags
                + "pub async fn yield_tag<T: Copy>(x: T, add: i32): i32 {\n"
                + "    return add + 1;\n"
                + "}\n"
                + "pub fn hold_opt<T: Copy>(x: T): i32 {\n"
                + "    let opt: T? = x;\n"
                + "    if (opt != null) { return 2; }\n"
                + "    return 0;\n"
                + "}\n"
                + "pub fn box_sum<T: Copy>(x: T): i32 {\n"
                + "    let pair: (T, i32) = (x, 3);\n"
                + "    return pair.1;\n"
                + "}\n"
                + "pub fn pair_sum<T: Copy>(x: T): i32 {\n"
                + "    let arr: i32[2] = [3, 4];\n"
                + "    return arr[0] + arr[1] + box_sum<T>(x);\n"
                + "}\n"
            )
        }
        group_size = 45
        group_count = (leaf_count + group_size - 1) // group_size
        for i in range(leaf_count):
            tag = f"shared::ATag{i:03d}"
            files[f"au{i:03d}.agni"] = (
                f"module au{i:03d};\n"
                "import shared;\n"
                f"pub fn run_{i:03d}(x: i32): i32 {{\n"
                f"    let t = {tag} {{ v: x }};\n"
                f"    return shared::hold_opt<{tag}>(t) + shared::pair_sum<{tag}>(t);\n"
                "}\n"
            )
        for g in range(group_count):
            s = g * group_size
            e = min(leaf_count, s + group_size)
            imps = "".join(f"import au{i:03d};\n" for i in range(s, e))
            calls = " + ".join(f"au{i:03d}::run_{i:03d}(1)" for i in range(s, e))
            files[f"ag{g}.agni"] = (
                f"module ag{g};\n"
                + imps
                + f"pub fn sum_{g}(): i32 {{ return {calls}; }}\n"
            )
        rimps = "".join(f"import ag{g};\n" for g in range(group_count))
        rcalls = " + ".join(f"ag{g}::sum_{g}()" for g in range(group_count))
        files["main.agni"] = (
            "module app;\n"
            "import std::task;\n"
            "import shared;\n"
            + rimps
            + "fn main(): i32 {\n"
            + "    let a = task::block_on(shared::yield_tag<shared::ATag000>(shared::ATag000 { v: 1 }, 4));\n"
            + f"    return ({rcalls} + a) % 97 + 1;\n"
            + "}\n"
        )
        main_src = write_tree(proj, files)
        env = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
        }
        run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env)
        base_exit = run_cmd(exe, expected=None).returncode

        # >= 540 parallel jobs + async generic frame forces multi-worker run_pool + has_generic_frames.
        files["main.agni"] = files["main.agni"].replace("+ 1;\n", "+ 5;\n")
        write_tree(proj, files)
        r_hit = run_cmd(
            AGNI_EXE,
            "build",
            main_src,
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            "--timings",
            t_path,
            "--format",
            "json",
            env=env,
        )
        self.assertIn("[partition-memo] hit", r_hit.stderr)
        self.assertRegex(r_hit.stderr, r"workers=([2-9]\d*|1\d+)")
        self.assertIn("matches a clean build", r_hit.stderr)
        counters = json.loads(t_path.read_text(encoding="utf-8"))["counters"]
        self.assertGreaterEqual(counters["instances"], 540, counters)
        self.assertEqual(run_cmd(exe, expected=None).returncode, base_exit + 4)


if __name__ == "__main__":
    unittest.main()

"""L4.3 tests: bounded instance verdict cache, selective invalidation, and tamper fallback.

Usage:
  python -I tests/test_l4_3_instance_verdict_cache.py [<agni>] [<agnic>] [<work_dir>]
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
AGNIC_EXE = find_bin(
    "agnic",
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


def find_iver_files(root: Path) -> list[Path]:
    return sorted(p for p in root.rglob("*.iver") if p.is_file())


class L43InstanceVerdictCacheTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            case_dir = WORK_ROOT / self._testMethodName
            shutil.rmtree(case_dir, ignore_errors=True)
            case_dir.mkdir(parents=True, exist_ok=True)
            self.root = case_dir
        else:
            tmp = tempfile.TemporaryDirectory(prefix="l4_3-")
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)

    def _rich_files(
        self,
        *,
        align_vec: bool = False,
        alpha_score: int = 3,
        beta_score: int = 5,
        wrap_bias: int = 0,
        mix_bias: int = 1,
        const_k: int = 4,
        fail_bias: int = 2,
        closure_bias: int = 10,
        async_bias: int = 6,
        non_gen_view: str = "x",
        cyc_leaf_bias: int = 1,
        extra_u64_call: bool = False,
        main_nonce: int = 0,
    ) -> dict[str, str]:
        vec_attr = "@layout::align(32)\n" if align_vec else ""
        extra_line = "    let wu = defs::wrap<u64>(2 as u64);\n    let ex = wu.v as i32;\n" if extra_u64_call else "    let ex = 0;\n"
        return {
            "types.agni": (
                "module types;\n"
                "pub struct ErrA { pub code: i32; }\n"
                "pub interface Score { fn score(self: &Self): i32; }\n"
                + vec_attr
                + "pub struct Vec2 impl Copy { pub x: i32; pub y: u8; }\n"
                "pub struct Plain2 impl Copy { pub x: i32; pub y: i32; }\n"
                f"pub fn Plain2.pick_x(self: &Self.{{ {non_gen_view} }}): &i32 {{ return &self.x; }}\n"
                "pub struct Alpha impl Score { pub v: i32; }\n"
                f"pub fn Alpha.score(self: &Self): i32 {{ return self.v + {alpha_score}; }}\n"
                "pub struct Beta impl Score { pub v: i32; }\n"
                f"pub fn Beta.score(self: &Self): i32 {{ return self.v + {beta_score}; }}\n"
                "pub struct Holder<T: Copy> impl Copy { pub items: T[2]; pub count: usize; }\n"
                "pub fn Holder.first(self: &Self.{ items }): &T { return &self.items[0]; }\n"
            ),
            "defs.agni": (
                "module defs;\n"
                "import types;\n"
                "import std::task;\n"
                "pub struct Box<T: Copy> impl Copy { pub v: T; }\n"
                f"pub fn wrap<T: Copy>(x: T): Box<T> {{ let b = Box<T> {{ v: x }}; discard {wrap_bias}; return b; }}\n"
                f"pub fn mix<T: Copy>(a: T, n: i32): i32 {{ discard a; return n + {mix_bias}; }}\n"
                "pub fn score_of<S: types::Score>(s: &S): i32 { return s.score(); }\n"
                "pub fn add_const<const K: i32>(x: i32): i32 { return x + K; }\n"
                f"pub fn leaf_check<T: Copy>(x: T, v: i32): i32 fails types::ErrA {{\n"
                "    discard x;\n"
                "    if (v < 0) { return err(types::ErrA { code: 1 }); }\n"
                f"    return ok(v + {fail_bias});\n"
                "}\n"
                "pub fn caller_check<T: Copy>(x: T, v: i32): i32 {\n"
                "    return match leaf_check<T>(x, v) { ok(r) => r, err(_) => 0, };\n"
                "}\n"
                "pub fn apply_fn<F: Fn(i32): i32>(f: &F, x: i32): i32 { return f(x); }\n"
                "pub async fn async_step<T: Copy>(tag: T, x: i32): i32 {\n"
                "    discard tag;\n"
                f"    return x + {async_bias};\n"
                "}\n"
                "pub fn use_non_gen<T: Copy>(x: T, p: &types::Plain2): i32 {\n"
                "    discard x;\n"
                "    return *p.pick_x();\n"
                "}\n"
                "pub fn cyc_leaf<T: Copy>(x: T, n: i32): i32 {\n"
                "    discard x;\n"
                f"    return n + {cyc_leaf_bias};\n"
                "}\n"
                "pub fn cyc_a<T: Copy>(x: T, n: i32): i32 {\n"
                "    if (n <= 0) { return cyc_leaf<T>(x, n); }\n"
                "    return cyc_b<T>(x, n - 1);\n"
                "}\n"
                "pub fn cyc_b<T: Copy>(x: T, n: i32): i32 {\n"
                "    if (n <= 0) { return 0; }\n"
                "    return cyc_a<T>(x, n - 1);\n"
                "}\n"
            ),
            "main.agni": (
                "module app;\n"
                "import types;\n"
                "import defs;\n"
                "import std::task;\n"
                "fn main(): i32 {\n"
                "    let v2 = types::Vec2 { x: 1, y: 2 as u8 };\n"
                "    let p2 = types::Plain2 { x: 3, y: 4 };\n"
                "    let bv = defs::wrap<types::Vec2>(v2);\n"
                "    let bp = defs::wrap<types::Plain2>(p2);\n"
                "    let m1 = defs::mix<i32>(7, 1);\n"
                "    let a = types::Alpha { v: 2 };\n"
                "    let b = types::Beta { v: 2 };\n"
                "    let sa = defs::score_of<types::Alpha>(&a);\n"
                "    let sb = defs::score_of<types::Beta>(&b);\n"
                f"    let ck = defs::add_const<{const_k}>(3);\n"
                "    let cc = defs::caller_check<i32>(1, 4);\n"
                "    let h = types::Holder<i32> { items: [5, 6], count: 2 as usize };\n"
                "    let hf = *h.first();\n"
                f"    let c_bias = {closure_bias};\n"
                "    let fn1 = fn(z: i32): i32 => z + c_bias + "
                f"{closure_bias};\n"
                "    let ar1 = defs::apply_fn(&fn1, 1);\n"
                "    let fn2 = fn(z: i32): i32 => z + 2;\n"
                "    let ar2 = defs::apply_fn(&fn2, 1);\n"
                "    let asy = task::block_on(defs::async_step<i32>(1, 2));\n"
                "    let ng = defs::use_non_gen<i32>(1, &p2);\n"
                "    let ca = defs::cyc_a<i32>(1, 2);\n"
                "    let cb = defs::cyc_b<i32>(1, 2);\n"
                + extra_line
                + "    return (bv.v.x + bp.v.x + m1 + sa + sb + ck + cc + hf + ar1 + ar2 + asy + ng + ca + cb + ex + app_nonce()) % 97;\n"
                "}\n"
                f"fn app_nonce(): i32 {{ return {main_nonce}; }}\n"
            ),
        }

    def _run_verdict_build(
        self,
        proj: Path,
        cache_dir: Path,
        iver_dir: Path,
        exe: Path,
        report: Path,
        timings: Path | None = None,
        extra_env: dict[str, str] | None = None,
        verify_inc: bool = True,
    ) -> tuple[dict, subprocess.CompletedProcess]:
        env = {
            "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
            "CRUX_INTERNAL_INSTANCE_VERDICT_REPORT": str(report),
            "CRUX_INTERNAL_TRACE_INSTANCE_VERDICTS": "1",
            "CRUX_INTERNAL_PARTITION_MEMO": "off",
        }
        if extra_env:
            env.update(extra_env)
        if report.exists():
            report.unlink()
        args = ["build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe, "--format", "json"]
        if timings is not None:
            args.extend(["--timings", timings])
        res = run_cmd(AGNIC_EXE, *args, env=env)
        self.assertTrue(report.exists(), f"missing verdict report {report}\nSTDERR:\n{res.stderr}")
        data = json.loads(report.read_text(encoding="utf-8"))
        if verify_inc:
            clean_exe = self.root / f"{exe.stem}_clean{EXE}"
            clean_cache = self.root / f"{exe.stem}_clean_cache"
            shutil.rmtree(clean_cache, ignore_errors=True)
            run_cmd(
                AGNIC_EXE,
                "build",
                proj / "main.agni",
                "--no-incremental",
                "--cache-root",
                clean_cache,
                "-o",
                clean_exe,
                "--format",
                "json",
            )
            inc_run = run_cmd(exe, expected=None)
            clean_run = run_cmd(clean_exe, expected=None)
            self.assertEqual(inc_run.returncode, clean_run.returncode)
            self.assertEqual(inc_run.stdout, clean_run.stdout)
        return data, res

    @staticmethod
    def _find_statuses(data: dict, needle: str) -> list[tuple[str, str]]:
        return [(k, v) for k, v in data["instances"].items() if needle in k]

    def test_cold_vs_warm_reuse_and_new_instance_accounting(self) -> None:
        proj = self.root / "proj"
        cache_dir = proj / ".agni"
        iver_dir = self.root / "iver"
        exe = self.root / f"app{EXE}"
        rep0 = self.root / "rep0.json"
        rep1 = self.root / "rep1.json"
        t0 = self.root / "t0.json"
        t1 = self.root / "t1.json"

        write_tree(proj, self._rich_files())
        d0, _ = self._run_verdict_build(
            proj,
            cache_dir,
            iver_dir,
            exe,
            rep0,
            timings=t0,
            verify_inc=False,
        )
        self.assertFalse(d0["cache_loaded"])
        self.assertGreater(d0["new"], 0, d0)
        self.assertEqual(d0["reused"], 0, d0)
        self.assertEqual(d0["invalidated"], 0, d0)
        self.assertTrue(d0["written"], d0)
        self.assertEqual(len(find_iver_files(iver_dir)), 1)
        c0 = json.loads(t0.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(c0["instance_verdict_hits"], 0, c0)
        self.assertEqual(c0["instance_verdict_misses"], d0["total_instances"], c0)
        base_out = run_cmd(exe, expected=None).returncode

        # Add one new instantiation wrap<u64>; all existing instances reuse & skip borrow recheck.
        write_tree(proj, self._rich_files(extra_u64_call=True))
        d1, res1 = self._run_verdict_build(
            proj,
            cache_dir,
            iver_dir,
            exe,
            rep1,
            timings=t1,
            verify_inc=True,
        )
        self.assertTrue(d1["cache_loaded"])
        self.assertEqual(d1["new"], 1, d1)
        self.assertEqual(d1["invalidated"], 0, d1)
        self.assertEqual(d1["reused"], d0["total_instances"], d1)
        async_st = self._find_statuses(d1, "async_step")
        self.assertTrue(async_st and all(v == "reused" for _, v in async_st), async_st)
        self.assertIn("new=1 reused=", res1.stderr)
        c1 = json.loads(t1.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(c1["instance_verdict_hits"], d1["reused"], c1)
        self.assertEqual(c1["instance_verdict_misses"], d1["new"] + d1["invalidated"], c1)
        self.assertLess(c1["borrow_runs"], c0["borrow_runs"], (c0, c1))
        self.assertEqual(run_cmd(exe, expected=None).returncode, (base_out + 2) % 97)

        # Follow-up warm->warm edit must reuse 100% of cached verdicts cleanly.
        rep2 = self.root / "rep2.json"
        t2 = self.root / "t2.json"
        write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=1))
        d2, res2 = self._run_verdict_build(
            proj,
            cache_dir,
            iver_dir,
            exe,
            rep2,
            timings=t2,
            verify_inc=False,
        )
        self.assertTrue(d2["cache_loaded"])
        self.assertEqual(d2["new"], 0, d2)
        self.assertEqual(d2["reused"], d1["total_instances"], d2)
        self.assertEqual(d2["invalidated"], 0, d2)
        self.assertIn("new=0 reused=", res2.stderr)
        c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(c2["instance_verdict_hits"], d2["total_instances"], c2)
        self.assertEqual(c2["instance_verdict_misses"], 0, c2)

    def test_single_input_invalidations_per_axis(self) -> None:
        proj = self.root / "axes"
        cache_dir = proj / ".agni"
        iver_dir = self.root / "axes_iver"
        exe = self.root / f"axes_bin{EXE}"
        rep = self.root / "rep.json"

        def reset_baseline() -> dict:
            write_tree(proj, self._rich_files())
            shutil.rmtree(iver_dir, ignore_errors=True)
            data, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
            self.assertEqual(data["reused"], 0)
            return data

        # 1. Template body edit: invalidates only defs::mix, reuses defs::wrap/score_of/etc.
        reset_baseline()
        write_tree(proj, self._rich_files(mix_bias=9))
        d_tpl, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        mix_st = self._find_statuses(d_tpl, "defs$mix")
        wrap_st = self._find_statuses(d_tpl, "defs$wrap")
        self.assertTrue(mix_st and all(v == "invalidated:template" for _, v in mix_st), mix_st)
        self.assertTrue(wrap_st and all(v == "reused" for _, v in wrap_st), wrap_st)
        self.assertGreater(d_tpl["invalidated_by_reason"]["template"], 0)

        # 2. Layout edit (@layout::align(32) on Vec2): invalidates Vec2 instance, reuses Plain2!
        reset_baseline()
        write_tree(proj, self._rich_files(align_vec=True))
        d_lay, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        vec_st = self._find_statuses(d_lay, "Vec2")
        plain_st = self._find_statuses(d_lay, "Plain2")
        self.assertTrue(vec_st and all(v == "invalidated:layout" for _, v in vec_st), vec_st)
        self.assertTrue(plain_st and all(v == "reused" for _, v in plain_st), plain_st)

        # 3. Impl identity edit (Alpha.score body): invalidates score_of<Alpha>, reuses score_of<Beta>!
        reset_baseline()
        write_tree(proj, self._rich_files(alpha_score=11))
        d_imp, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        alpha_st = self._find_statuses(d_imp, "Alpha")
        beta_st = self._find_statuses(d_imp, "Beta")
        self.assertTrue(alpha_st and all(v == "invalidated:impl" for _, v in alpha_st), alpha_st)
        self.assertTrue(beta_st and all(v == "reused" for _, v in beta_st), beta_st)

        # 4. Const generic argument edit (const_k 4 -> 9): adds new add_const<9>, reuses others!
        reset_baseline()
        write_tree(proj, self._rich_files(const_k=9))
        d_con, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        add9 = self._find_statuses(d_con, "add_const")
        self.assertTrue(add9 and any(v == "new" for _, v in add9), add9)
        self.assertGreater(d_con["reused"], 10, d_con)

        # 5. Transitive callee/result dependency edit (leaf_check body): invalidates leaf_check + caller_check!
        reset_baseline()
        write_tree(proj, self._rich_files(fail_bias=8))
        d_dep, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        leaf_st = self._find_statuses(d_dep, "leaf_check")
        caller_st = self._find_statuses(d_dep, "caller_check")
        self.assertTrue(leaf_st and all(v == "invalidated:template" for _, v in leaf_st), leaf_st)
        self.assertTrue(caller_st and all(v == "invalidated:dependency" for _, v in caller_st), caller_st)
        self.assertGreater(d_dep["reused"], 8, d_dep)

        # 6. Receiver-view contract edit on Holder.first: invalidates Holder.first, reuses wrap/score!
        reset_baseline()
        mod_files = self._rich_files()
        mod_files["types.agni"] = mod_files["types.agni"].replace(
            "pub fn Holder.first(self: &Self.{ items }): &T { return &self.items[0]; }",
            "pub fn Holder.first(self: &Self.{ count, items }): &T { return &self.items[0]; }",
        )
        write_tree(proj, mod_files)
        d_rcv, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        hold_st = self._find_statuses(d_rcv, "Holder.first")
        wrap_st2 = self._find_statuses(d_rcv, "defs$wrap")
        self.assertTrue(hold_st and all(v.startswith("invalidated:") for _, v in hold_st), hold_st)
        self.assertTrue(wrap_st2 and all(v == "reused" for _, v in wrap_st2), wrap_st2)

        # 7. Closure capture/body edit & async fn body edit: invalidates only edited closure/async!
        reset_baseline()
        write_tree(proj, self._rich_files(closure_bias=21, async_bias=12))
        d_ca, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        async_st = self._find_statuses(d_ca, "async_step")
        fn_st = self._find_statuses(d_ca, "apply_fn")
        self.assertTrue(async_st and any(v == "invalidated:template" for _, v in async_st), async_st)
        self.assertEqual(len(fn_st), 2, fn_st)
        self.assertEqual(sorted(v for _, v in fn_st), ["invalidated:substitution", "reused"], fn_st)

        # 8. Non-generic callee contract edit (Plain2.pick_x receiver view): invalidates use_non_gen!
        reset_baseline()
        write_tree(proj, self._rich_files(non_gen_view="x, y"))
        d_ng, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        ng_st = self._find_statuses(d_ng, "use_non_gen")
        wrap_st3 = self._find_statuses(d_ng, "defs$wrap")
        self.assertTrue(ng_st and all(v == "invalidated:impl" for _, v in ng_st), ng_st)
        self.assertTrue(wrap_st3 and all(v == "reused" for _, v in wrap_st3), wrap_st3)

        # 9. SCC mutual recursion (cyc_a <-> cyc_b, only cyc_a calls cyc_leaf): editing cyc_leaf invalidates BOTH!
        reset_baseline()
        write_tree(proj, self._rich_files(cyc_leaf_bias=9))
        d_scc, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
        cl_st = self._find_statuses(d_scc, "cyc_leaf")
        ca_st = self._find_statuses(d_scc, "cyc_a")
        cb_st = self._find_statuses(d_scc, "cyc_b")
        self.assertTrue(cl_st and all(v == "invalidated:template" for _, v in cl_st), cl_st)
        self.assertTrue(ca_st and all(v == "invalidated:dependency" for _, v in ca_st), ca_st)
        self.assertTrue(cb_st and all(v == "invalidated:dependency" for _, v in cb_st), cb_st)
        self.assertGreater(d_scc["reused"], 8, d_scc)

    def test_cross_target_and_project_slot_isolation(self) -> None:
        proj_a = self.root / "proj_a"
        proj_b = self.root / "proj_b"
        cache_dir = self.root / "shared_cache"
        iver_dir = self.root / "shared_iver"
        exe_a = self.root / f"a{EXE}"
        exe_b = self.root / f"b{EXE}"
        obj_linux = self.root / "linux_objs"
        rep = self.root / "rep.json"

        write_tree(proj_a, self._rich_files())
        write_tree(proj_b, self._rich_files())

        d_host, _ = self._run_verdict_build(proj_a, cache_dir, iver_dir, exe_a, rep, verify_inc=False)
        self.assertFalse(d_host["cache_loaded"])
        self.assertEqual(len(find_iver_files(iver_dir)), 1)

        if rep.exists():
            rep.unlink()
        env_linux = {
            "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
            "CRUX_INTERNAL_INSTANCE_VERDICT_REPORT": str(rep),
            "CRUX_INTERNAL_PARTITION_MEMO": "off",
        }
        run_cmd(
            AGNIC_EXE,
            "build",
            proj_a / "main.agni",
            "--cache-root",
            cache_dir,
            "--target",
            "linux-x64",
            "--emit-obj",
            "-o",
            obj_linux,
            env=env_linux,
        )
        d_linux = json.loads(rep.read_text(encoding="utf-8"))
        self.assertFalse(d_linux["cache_loaded"])
        self.assertEqual(len(find_iver_files(iver_dir)), 2)

        d_proj_b, _ = self._run_verdict_build(proj_b, cache_dir, iver_dir, exe_b, rep, verify_inc=False)
        self.assertFalse(d_proj_b["cache_loaded"])
        self.assertEqual(len(find_iver_files(iver_dir)), 3)

    def test_tamper_truncation_trailing_and_oversize_fallback_heals(self) -> None:
        proj = self.root / "tamper"
        cache_dir = proj / ".agni"
        iver_dir = self.root / "tamper_iver"
        exe = self.root / f"tamper_bin{EXE}"
        rep = self.root / "rep.json"

        write_tree(proj, self._rich_files())
        d0, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
        ivers = find_iver_files(iver_dir)
        self.assertEqual(len(ivers), 1, ivers)
        iver = ivers[0]
        valid = iver.read_bytes()

        mac_pos = valid.find(b"\nmac ")
        self.assertNotEqual(mac_pos, -1, valid[:128])
        mac_flipped = bytearray(valid)
        mac_idx = mac_pos + 6
        mac_flipped[mac_idx] = ord("0") if mac_flipped[mac_idx] != ord("0") else ord("1")

        mid = len(valid) // 2
        payload_flipped = bytearray(valid)
        payload_flipped[mid] = ord("X") if payload_flipped[mid] != ord("X") else ord("Y")

        cases = [
            ("mac_flip", bytes(mac_flipped)),
            ("payload_flip", bytes(payload_flipped)),
            ("truncated", valid[: max(16, len(valid) // 2)]),
            ("trailing", valid + b"TRAILING_GARBAGE\n"),
            ("oversized", b"crux-instance-verdict 1\n" + b"A" * (9 * 1024 * 1024)),
        ]
        nonce = 1
        for label, corrupt in cases:
            iver.write_bytes(corrupt)
            write_tree(proj, self._rich_files(main_nonce=nonce))
            nonce += 1
            d_bad, res_bad = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            self.assertTrue(d_bad["tamper_fallback"], (label, d_bad))
            self.assertIn("[instance-verdict] invalid_or_tampered", res_bad.stderr, label)
            self.assertEqual(d_bad["reused"], 0, (label, d_bad))
            self.assertEqual(d_bad["new"], d0["total_instances"], (label, d_bad))

            # Self-healed .iver reuses every entry on the immediately following build.
            write_tree(proj, self._rich_files(main_nonce=nonce))
            nonce += 1
            d_heal, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
            self.assertFalse(d_heal["tamper_fallback"], (label, d_heal))
            self.assertTrue(d_heal["cache_loaded"], (label, d_heal))
            self.assertEqual(d_heal["reused"], d0["total_instances"], (label, d_heal))

    def test_bypass_controls(self) -> None:
        proj = self.root / "bypass"
        cache_dir = proj / ".agni"
        iver_dir = self.root / "bypass_iver"
        exe = self.root / f"bypass_bin{EXE}"
        rep = self.root / "rep.json"

        write_tree(proj, self._rich_files())
        self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)

        write_tree(proj, self._rich_files(main_nonce=1))
        d_off, _ = self._run_verdict_build(
            proj,
            cache_dir,
            iver_dir,
            exe,
            rep,
            extra_env={"CRUX_INTERNAL_INSTANCE_VERDICT_CACHE": "off"},
            verify_inc=False,
        )
        self.assertEqual(d_off["reused"], 0)
        self.assertFalse(d_off["cache_loaded"])

        write_tree(proj, self._rich_files(main_nonce=2))
        if rep.exists():
            rep.unlink()
        env_noinc = {
            "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
            "CRUX_INTERNAL_INSTANCE_VERDICT_REPORT": str(rep),
            "CRUX_INTERNAL_PARTITION_MEMO": "off",
        }
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--no-incremental",
            "-o",
            exe,
            env=env_noinc,
        )
        d_noinc = json.loads(rep.read_text(encoding="utf-8"))
        self.assertEqual(d_noinc["reused"], 0)
        self.assertFalse(d_noinc["cache_loaded"])

    def test_nongeneric_nominal_type_arg_and_recheck_fault(self) -> None:
        proj = self.root / "nom_fault"
        cache_dir = proj / ".agni"
        iver_dir = self.root / "nom_fault_iver"
        exe = self.root / f"nom_fault_bin{EXE}"

        def write_proj(*, bad_item: bool = False, nonce: int = 0) -> None:
            extra_fld = "    pub pad: NonCopy;\n" if bad_item else ""
            non_copy = "pub struct NonCopy { pub p: &i32; }\n" if bad_item else ""
            write_tree(
                proj,
                {
                    "item.agni": (
                        "module item;\n\n"
                        + non_copy
                        + "pub struct Item {\n"
                        + "    pub x: i32;\n"
                        + extra_fld
                        + "}\n"
                    ),
                    "gen.agni": (
                        "module gen;\n"
                        "import std::meta;\n\n"
                        "pub fn check_copy_fields<T: meta::Record>(v: &T): i32 {\n"
                        "    discard v;\n"
                        "    const for <F: Copy> (f in meta::fields<T>()) {\n"
                        "        discard f.index();\n"
                        "    }\n"
                        "    return 40;\n"
                        "}\n"
                    ),
                    "main.agni": (
                        "module main;\n"
                        "import item;\n"
                        "import gen::check_copy_fields;\n\n"
                        "fn main(): i32 {\n"
                        + (
                            "    let y = 9;\n    let it = item::Item { x: 1, pad: item::NonCopy { p: &y } };\n"
                            if bad_item
                            else "    let it = item::Item { x: 1 };\n"
                        )
                        + f"    return check_copy_fields(&it) + {nonce};\n"
                        + "}\n"
                    ),
                },
            )

        env = {
            "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
            "CRUX_INTERNAL_RECHECK_INSTANCES": "1",
        }
        write_proj(bad_item=False, nonce=2)
        run_cmd(AGNIC_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe, env=env)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 42)
        self.assertEqual(len(find_iver_files(iver_dir)), 1)

        # Editing non-generic `Item` MUST invalidate cached `check_copy_fields<Item>` verdict!
        write_proj(bad_item=True, nonce=2)
        bad_res = run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env=env,
            expected=1,
        )
        self.assertIn("E0", bad_res.stderr)

        # Under CRUX_INTERNAL_RECHECK_INSTANCES=fault, `.iver` verdicts must NOT be preloaded.
        write_proj(bad_item=False, nonce=3)
        fault_tim = self.root / "fault_t.json"
        fault_env = {
            "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
            "CRUX_INTERNAL_RECHECK_INSTANCES": "fault",
        }
        run_cmd(
            AGNIC_EXE,
            "check",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--timings",
            fault_tim,
            env=fault_env,
        )
        fc = json.loads(fault_tim.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(fc["instance_verdict_hits"], 0, fc)

    def test_verify_incremental_byte_parity(self) -> None:
        proj = self.root / "verify_parity"
        cache_dir = proj / ".agni"
        iver_dir = self.root / "verify_parity_iver"
        exe = self.root / f"verify_parity_bin{EXE}"
        rep = self.root / "verify_rep.json"

        write_tree(proj, self._rich_files())
        # Cold build writes `.iver` cache, then warm edited build checks `--verify-incremental` byte parity.
        self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
        self.assertEqual(len(find_iver_files(iver_dir)), 1)

        write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=3))
        ver = run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--verify-incremental",
            "--cache-root",
            cache_dir,
            "-o",
            exe,
            env={
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                "CRUX_INTERNAL_PARTITION_MEMO": "off",
            },
        )
        self.assertEqual(ver.returncode, 0, ver.stderr)

        # Subsequent edit confirms `.iver` remained valid and reuses cached verdicts.
        write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=4))
        d, _ = self._run_verdict_build(
            proj,
            cache_dir,
            iver_dir,
            exe,
            self.root / "verify_rep2.json",
            verify_inc=False,
        )
        self.assertTrue(d["cache_loaded"], d)
        self.assertGreater(d["reused"], d["total_instances"] // 2, d)

    def test_default_config_partition_memo_on_and_verdict_cache(self) -> None:
        proj = self.root / "default_memo"
        cache_dir = proj / ".agni"
        pmem_dir = self.root / "pmem"
        iver_dir = self.root / "iver"
        exe = self.root / f"default_memo_bin{EXE}"
        t0 = self.root / "dm0.json"
        t1 = self.root / "dm1.json"
        t2 = self.root / "dm2.json"

        # Default config: CRUX_INTERNAL_PARTITION_MEMO and CRUX_INTERNAL_RECHECK_INSTANCES unset.
        # Isolate only cache directory locations under `self.root` so cold build starts clean.
        default_env = {
            "AGNI_PARTITION_CACHE": str(pmem_dir),
            "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
        }
        write_tree(proj, self._rich_files())
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--timings",
            t0,
            "-o",
            exe,
            env=default_env,
        )
        c0 = json.loads(t0.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(c0["instance_verdict_hits"], 0, c0)
        self.assertGreater(c0["instance_verdict_misses"], 0, c0)

        # Edit adding wrap<u64> misses partition memo -> exercises `.iver` verdict cache in default mode!
        write_tree(proj, self._rich_files(extra_u64_call=True))
        run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--timings",
            t1,
            "-o",
            exe,
            env=default_env,
        )
        c1 = json.loads(t1.read_text(encoding="utf-8"))["counters"]
        self.assertGreater(c1["instance_verdict_hits"], 0, c1)
        self.assertLess(c1["borrow_runs"], c0["borrow_runs"], (c0, c1))

        # Body-only nonce edit preserves partition memo on unchanged units while hitting `.pmem`.
        write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=5))
        pmem_res = run_cmd(
            AGNIC_EXE,
            "build",
            proj / "main.agni",
            "--cache-root",
            cache_dir,
            "--timings",
            t2,
            "-o",
            exe,
            env={**default_env, "CRUX_INTERNAL_TRACE_PARTITION_MEMO": "1"},
        )
        c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
        pmem_files = [p for p in pmem_dir.rglob("*.pmem") if p.is_file()]
        self.assertTrue(pmem_files, "expected .pmem file in default pmem_dir")
        self.assertIn("[partition-memo] hit", pmem_res.stderr)
        self.assertLess(c2["borrow_runs"], c0["borrow_runs"], (c0, c2))


if __name__ == "__main__":
    unittest.main()

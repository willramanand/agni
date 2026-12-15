"""AS-11 regression suite: KEEP `params` — full coverage of params_arguments / params_pack,
diagnostics (E0124/E0102/E0204), heterogeneous `&SqlEncode` interface packs, prebuilt slice / `&arr`,
non-Copy cleanup, async retention, zero heap allocation, and formatter idempotence.

Usage:
  python -I tests/test_as11_params_regression.py [<agnic>] [<work_dir>]
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_agnic(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"agnic{EXE}",
        REPO / "build" / f"agnic{EXE}",
        REPO / "build" / "Release" / f"agnic{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("agnic binary not found")


def run_agnic(agnic, args):
    env = os.environ.copy()
    env.setdefault("AGNI_STD_CACHE", "off")
    return subprocess.run(
        [str(agnic), *args],
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    agnic = find_agnic(argv[0] if len(argv) >= 1 else None)
    work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as11-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    try:
        # 1. Runtime suite: 0/1/multi args, heterogeneous &SqlEncode, prebuilt slice, &arr,
        #    non-Copy cleanup, and async retention across await.
        run_src = work / "params_runtime.agni"
        run_src.write_text(
            "module main;\n"
            "import std::sql::SqlEncode;\n"
            "import std::string::StringView;\n"
            "import std::task;\n"
            "\n"
            "fn sum(params xs: Slice<i32>): i32 {\n"
            "    var total: i32 = 0;\n"
            "    for (i in 0..xs.len()) {\n"
            "        total += xs[i];\n"
            "    }\n"
            "    return total;\n"
            "}\n"
            "\n"
            "fn count_generic<T>(params xs: Slice<T>): usize {\n"
            "    return xs.len();\n"
            "}\n"
            "\n"
            "fn count_sql(params args: Slice<&SqlEncode>): usize {\n"
            "    var n: usize = 0;\n"
            "    for (i in 0..args.len()) {\n"
            "        discard args[i].to_sql_param();\n"
            "        n += 1;\n"
            "    }\n"
            "    return n;\n"
            "}\n"
            "\n"
            "struct Tracked {\n"
            "    id: i32;\n"
            "    drops: i32*;\n"
            "}\n"
            "drop fn Tracked(self: &mut Tracked) {\n"
            "    unsafe {\n"
            "        self.drops.write(self.drops.read() + 1);\n"
            "    }\n"
            "}\n"
            "\n"
            "fn sum_tracked(params items: Slice<Tracked>): i32 {\n"
            "    var s: i32 = 0;\n"
            "    for (i in 0..items.len()) {\n"
            "        s += items[i].id;\n"
            "    }\n"
            "    return s;\n"
            "}\n"
            "\n"
            "async fn step(v: i32): i32 {\n"
            "    return v + 1;\n"
            "}\n"
            "\n"
            "async fn async_params(): i32 {\n"
            "    let a = await step(10);\n"
            "    let b = sum(a, await step(20), 3);\n"
            "    let c = await step(b);\n"
            "    return c;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    // 0 / 1 / multi args\n"
            "    if (sum() != 0) { return 1; }\n"
            "    if (sum(7) != 7) { return 2; }\n"
            "    if (sum(1, 2, 3, 4) != 10) { return 3; }\n"
            "    if (count_generic<i32>() != 0) { return 4; }\n"
            "    if (count_generic(10, 20) != 2) { return 5; }\n"
            "\n"
            "    // prebuilt slice and &arr pass-through\n"
            "    let arr: i32[3] = [5, 6, 7];\n"
            "    let sl: Slice<i32> = &arr[..];\n"
            "    if (sum(sl) != 18) { return 6; }\n"
            "    if (sum(&arr) != 18) { return 7; }\n"
            "\n"
            "    // heterogeneous SQL &SqlEncode\n"
            "    let id: i64 = 42;\n"
            "    let flag: bool = true;\n"
            "    let name: StringView = \"alice\";\n"
            "    if (count_sql(&id, &flag, &name) != 3) { return 8; }\n"
            "\n"
            "    // non-Copy cleanup\n"
            "    var drop_count: i32 = 0;\n"
            "    let ptr = &raw mut drop_count;\n"
            "    let t_sum = sum_tracked(\n"
            "        Tracked { id: 2, drops: ptr },\n"
            "        Tracked { id: 3, drops: ptr }\n"
            "    );\n"
            "    if (t_sum != 5 || drop_count != 2) { return 9; }\n"
            "\n"
            "    // async retention\n"
            "    if (task::block_on(async_params()) != 36) { return 10; }\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        exe = work / f"params_runtime{EXE}"
        r_build = run_agnic(agnic, ["build", str(run_src), "-o", str(exe), "--format", "json"])
        assert r_build.returncode == 0, f"build failed:\n{r_build.stdout}\n{r_build.stderr}"
        r_run = subprocess.run([str(exe)], capture_output=True, text=True)
        assert r_run.returncode == 0, f"runtime failed rc={r_run.returncode}\n{r_run.stdout}\n{r_run.stderr}"
        print("ok   1. params runtime: 0/1/multi, generic, Slice<&SqlEncode>, prebuilt slice, &arr, non-Copy cleanup, async")

        # 2. Negative diagnostics: untyped empty call (E0102), illegal escape (E0204), E0124 rules.
        neg_cases = [
            (
                "untyped_empty",
                "module main;\nfn f<T>(params xs: Slice<T>): usize { return xs.len(); }\nfn main(): i32 { discard f(); return 0; }\n",
                "E0102",
            ),
            (
                "illegal_escape",
                "module main;\nfn first(params xs: Slice<i32>): &i32 from xs { return &xs[0]; }\nfn bad(): &i32 { return first(1, 2); }\nfn main(): i32 { return 0; }\n",
                "E0204",
            ),
            (
                "e0124_not_last",
                "module main;\nfn f(params xs: Slice<i32>, y: i32) {}\nfn main(): i32 { return 0; }\n",
                "E0124",
            ),
            (
                "e0124_slice_mut",
                "module main;\nfn f(params xs: SliceMut<i32>) {}\nfn main(): i32 { return 0; }\n",
                "E0124",
            ),
            (
                "e0124_closure",
                "module main;\nfn main(): i32 { let f = fn (params xs: Slice<i32>) {}; discard f; return 0; }\n",
                "E0124",
            ),
        ]
        for name, code_text, expected_code in neg_cases:
            p = work / f"{name}.agni"
            p.write_text(code_text, encoding="utf-8")
            r = run_agnic(agnic, ["check", str(p), "--format", "json"])
            assert r.returncode != 0, f"expected {name} to fail with {expected_code}"
            diags = json.loads(r.stdout)["diagnostics"]
            assert any(d["code"] == expected_code for d in diags), f"{name}: expected {expected_code}, got {diags}"
        print("ok   2. params negative diagnostics: untyped empty (E0102), illegal escape (E0204), E0124 rules")

        # 3. Zero heap allocation for pack: inspect LLVM IR for a pure params call.
        ir_src = work / "params_no_alloc.agni"
        ir_src.write_text(
            "module main;\n"
            "fn sum(params xs: Slice<i32>): i32 {\n"
            "    var s: i32 = 0;\n"
            "    for (i in 0..xs.len()) { s += xs[i]; }\n"
            "    return s;\n"
            "}\n"
            "pub fn caller(a: i32, b: i32): i32 {\n"
            "    return sum(a, b, 3);\n"
            "}\n"
            "fn main(): i32 { return caller(1, 2) - 6; }\n",
            encoding="utf-8",
        )
        ir_cache = work / "ir-cache"
        ir_exe = work / f"params_no_alloc{EXE}"
        r_ir = run_agnic(
            agnic,
            [
                "build",
                str(ir_src),
                "--backend=llvm",
                "--emit-llvm",
                "--cache-root",
                str(ir_cache),
                "-o",
                str(ir_exe),
                "--format",
                "json",
            ],
        )
        assert r_ir.returncode == 0, f"emit-llvm failed:\n{r_ir.stdout}\n{r_ir.stderr}"
        ll_files = list(ir_cache.rglob("*.ll"))
        assert ll_files, f"no .ll files emitted under {ir_cache}"
        ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)
        # Extract caller function body from IR and verify zero heap allocation calls.
        caller_idx = ir_text.find("caller")
        assert caller_idx != -1, "caller symbol not found in emitted LLVM IR"
        fn_start = ir_text.rfind("define ", 0, caller_idx)
        fn_end = ir_text.find("\n}", caller_idx)
        caller_ir = ir_text[fn_start:fn_end]
        assert "crux_alloc" not in caller_ir and "@malloc" not in caller_ir, (
            f"unexpected heap allocation in params pack IR:\n{caller_ir}"
        )
        print("ok   3. params pack zero heap allocation verified in emitted LLVM IR")

        # 4. Formatter preserves `params` idempotently (via `agni fmt --check`).
        agni = agnic.with_name(f"agni{EXE}")
        fmt_src = work / "params_fmt.agni"
        fmt_src.write_text(
            "module main;\n\nfn sum(params xs: Slice<i32>): i32 {\n    return 0;\n}\n",
            encoding="utf-8",
        )
        r_fmt = subprocess.run(
            [str(agni), "fmt", "--check", str(fmt_src)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        assert r_fmt.returncode == 0, f"fmt --check failed:\n{r_fmt.stdout}\n{r_fmt.stderr}"
        print("ok   4. formatter preserves `params` idempotently")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()

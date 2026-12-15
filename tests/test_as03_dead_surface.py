"""AS-03a & AS-03b tests: removed `@layout::cb_element` and removed `gen fn` / `yield`,
with compiled `Iterator` replacement (`type Item = ...;`) and preserved `async fn` / `await`.

Usage:
  python -I tests/test_as03_dead_surface.py [<agnic>] [<work_dir>]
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
    work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as03-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    try:
        # 1. AS-03b: @layout::cb_element rejected with clear E0801 diagnostic.
        cb_src = work / "cb_element.agni"
        cb_src.write_text(
            "module main;\n"
            "@layout::cb_element\n"
            "c struct Buf { v: u32; }\n"
            "fn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        r_cb = run_agnic(agnic, ["check", str(cb_src), "--format", "json"])
        assert r_cb.returncode != 0, "expected @layout::cb_element to fail"
        d_cb = json.loads(r_cb.stdout)["diagnostics"]
        assert any(d["code"] == "E0801" and "cb_element" in d["message"] for d in d_cb), d_cb
        print("ok   1. AS-03b: @layout::cb_element removed with clear E0801 diagnostic")

        # 2. AS-03a: gen fn and yield rejected with E0901 suggesting Iterator.
        gen_src = work / "removed_gen.agni"
        gen_src.write_text(
            "module main;\n"
            "gen fn seq(): u32 { yield 1; }\n"
            "fn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        r_gen = run_agnic(agnic, ["check", str(gen_src), "--format", "json"])
        assert r_gen.returncode != 0, "expected gen fn to fail"
        d_gen = json.loads(r_gen.stdout)["diagnostics"]
        assert any(d["code"] == "E0901" and "gen fn" in d["message"] for d in d_gen), d_gen

        yield_src = work / "removed_yield.agni"
        yield_src.write_text(
            "module main;\n"
            "fn f() { yield 1; }\n"
            "fn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        r_yield = run_agnic(agnic, ["check", str(yield_src), "--format", "json"])
        assert r_yield.returncode != 0, "expected yield to fail"
        d_yield = json.loads(r_yield.stdout)["diagnostics"]
        assert any(d["code"] == "E0901" and "yield" in d["message"] for d in d_yield), d_yield
        print("ok   2. AS-03a: gen fn and yield rejected with clear E0901 diagnostics")

        # 3. AS-03a: Compiled Iterator replacement (`type Item = ...;`) + `yield` as identifier + `async fn`/`await`.
        iter_src = work / "iterator_and_async.agni"
        iter_src.write_text(
            "module main;\n"
            "import std::iter::Iterator;\n"
            "import std::task;\n"
            "\n"
            "struct Counter impl Iterator {\n"
            "    cur: u32;\n"
            "    end: u32;\n"
            "}\n"
            "type Counter.Iterator.Item = u32;\n"
            "fn Counter.Iterator.next(self: &mut Counter): u32? {\n"
            "    if (self.cur >= self.end) { return null; }\n"
            "    let v = self.cur;\n"
            "    self.cur += 1;\n"
            "    return v;\n"
            "}\n"
            "\n"
            "fn yield(x: u32): u32 { return x + 1; }\n"
            "\n"
            "async fn compute(v: u32): u32 {\n"
            "    return yield(v);\n"
            "}\n"
            "\n"
            "async fn run_async(): u32 {\n"
            "    return await compute(10);\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    var sum: u32 = 0;\n"
            "    var it = Counter { cur: 1, end: 5 };\n"
            "    for (v in move it) {\n"
            "        sum += v;\n"
            "    }\n"
            "    let a = task::block_on(run_async());\n"
            "    if (sum == 10 && a == 11) { return 0; }\n"
            "    return 1;\n"
            "}\n",
            encoding="utf-8",
        )
        exe = work / f"iterator_and_async{EXE}"
        r_build = run_agnic(agnic, ["build", str(iter_src), "-o", str(exe), "--format", "json"])
        assert r_build.returncode == 0, f"build failed:\n{r_build.stdout}\n{r_build.stderr}"
        r_run = subprocess.run([str(exe)], capture_output=True, text=True)
        assert r_run.returncode == 0, f"run failed: rc={r_run.returncode}\n{r_run.stdout}\n{r_run.stderr}"
        print("ok   3. AS-03a: Iterator replacement (`type Item = ...;`), `yield` identifier, and `async fn`/`await` all build & run")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()

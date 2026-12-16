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

        # 2. AS-03a: gen fn, async gen fn, and legacy yield forms rejected with E0901.
        for name, code, needle in (
            ("removed_gen", "module main;\ngen fn seq(): u32 { yield 1; }\nfn main(): i32 { return 0; }\n", "gen fn"),
            ("removed_async_gen", "module main;\nasync gen fn seq(): u32 { yield 1; }\nfn main(): i32 { return 0; }\n", "gen fn"),
            ("removed_async_gen_closure", "module main;\nfn main(): i32 { let f = async gen fn(): u32 { yield 1; }; discard f; return 0; }\n", "gen fn"),
            ("removed_iface_gen", "module main;\ninterface I { gen fn next(): u32; }\nfn main(): i32 { return 0; }\n", "gen fn"),
            ("removed_yield_lit", "module main;\nfn f() { yield 1; }\nfn main(): i32 { return 0; }\n", "yield"),
            ("removed_yield_var", "module main;\nfn f() { let x = 1; yield x; }\nfn main(): i32 { return 0; }\n", "yield"),
            ("removed_yield_array", "module main;\nfn f() { yield [1, 2]; }\nfn main(): i32 { return 0; }\n", "yield"),
        ):
            neg_src = work / f"{name}.agni"
            neg_src.write_text(code, encoding="utf-8")
            r_neg = run_agnic(agnic, ["check", str(neg_src), "--format", "json"])
            assert r_neg.returncode != 0, f"expected {name} to fail"
            d_neg = json.loads(r_neg.stdout)["diagnostics"]
            assert any(d["code"] == "E0901" and needle in d["message"] for d in d_neg), (name, d_neg)
        print("ok   2. AS-03a: gen fn, async gen fn, and legacy yield rejected with clear E0901 diagnostics")

        # 3. AS-03a: Compiled Iterator replacement (`type Item = ...;`) + `yield` as identifier
        #    (array indexing, scalar assign, struct field, calls, ops) + `async fn`/`await`.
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
            "struct Holder { v: i32; }\n"
            "\n"
            "fn yield(x: u32): u32 { return x + 1; }\n"
            "\n"
            "fn yield_array_index(): i32 {\n"
            "    var yield: i32[2] = [1, 2];\n"
            "    yield[0] = 4;\n"
            "    return yield[0] - 4;\n"
            "}\n"
            "\n"
            "fn yield_ident_forms(): i32 {\n"
            "    var yield: i32 = 10;\n"
            "    yield = 6;\n"
            "    yield += 2;\n"
            "    let ops = (yield - 4) + (yield * 2) - (yield + 8);\n"
            "    if (ops != 4) { return 10; }\n"
            "    var h = Holder { v: 1 };\n"
            "    if (h.v != 1) { return 11; }\n"
            "    return yield_field_and_call() - 9;\n"
            "}\n"
            "\n"
            "fn yield_field_and_call(): i32 {\n"
            "    var yield = Holder { v: 3 };\n"
            "    yield.v = 9;\n"
            "    return yield.v;\n"
            "}\n"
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
            "    if (sum != 10 || a != 11) { return 1; }\n"
            "    if (yield_array_index() != 0) { return 2; }\n"
            "    if (yield_ident_forms() != 0) { return 3; }\n"
            "    return 0;\n"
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

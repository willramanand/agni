"""AS-07 tests: narrow identity-based `std::slice::empty<T>()` contract and diagnostics.

Covers:
  Positive:
  - zero len, aligned pointer, non-null pointer, static validity (returned from local scope)
  - borrowed elements (`StringView`, `&i32`)
  - generic wrappers over `slice::empty<T>()`
  - zero heap allocation in emitted LLVM IR (with positive allocator control)
  - clean and cached (warm snapshot/build) builds
  Negative:
  - unrelated same-named `empty` fn without borrowed input -> E0204
  - lookalike module (`my::std::slice::empty`) -> E0204
  - `@runtime::lang_item("slice_empty")` outside shipped stdlib -> E0801
  - illegal returned loan / nested loan -> E0204 / E0902

Usage:
  python -I tests/test_as07_empty_slice.py [<agnic>] [<work_dir>]
"""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""
ALLOC_CALL_RE = re.compile(
    r"\bcall\b[^\n]*@(?:crux_allocate|crux_alloc|crux_realloc|malloc|calloc|realloc|aligned_alloc|_aligned_malloc|HeapAlloc)\b"
)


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


def run_agnic(agnic, args, env=None):
    run_env = os.environ.copy()
    if env:
        run_env.update(env)
    else:
        run_env.setdefault("AGNI_STD_CACHE", "off")
    return subprocess.run(
        [str(agnic), *args],
        env=run_env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def extract_llvm_define(ir_text, symbol_fragment):
    pattern = re.compile(
        rf"^define\b[^\n]*@{re.escape(symbol_fragment)}\([^\n]*\)\s*[^{{\n]*\{{(.*?)^\}}",
        re.M | re.S,
    )
    matches = list(pattern.finditer(ir_text))
    assert len(matches) == 1, f"expected 1 define matching @{symbol_fragment}, got {len(matches)}"
    body = matches[0].group(1)
    assert body.strip(), f"empty body for @{symbol_fragment}"
    return body


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    agnic = find_agnic(argv[0] if len(argv) >= 1 else None)
    work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as07-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    try:
        # 1. Positive runtime tests: zero len, alignment, non-null, static validity,
        #    borrowed elements (StringView, &i32), and generic forwarding.
        pos_src = work / "empty_pos.agni"
        pos_src.write_text(
            "module main;\n"
            "import std::memory::core as mem;\n"
            "import std::slice;\n"
            "import std::string::StringView;\n"
            "\n"
            "struct align16_t {\n"
            "    a: u64;\n"
            "    b: u64;\n"
            "}\n"
            "\n"
            "struct Box { v: i32; }\n"
            "\n"
            "fn static_empty_i32(): Slice<i32> {\n"
            "    return slice::empty<i32>();\n"
            "}\n"
            "\n"
            "fn static_empty_sv(): Slice<StringView> {\n"
            "    return slice::empty<StringView>();\n"
            "}\n"
            "\n"
            "fn static_empty_ref(): Slice<&i32> {\n"
            "    return slice::empty<&i32>();\n"
            "}\n"
            "\n"
            "fn generic_empty_len<ref T>(): usize {\n"
            "    let s: Slice<T> = slice::empty<T>();\n"
            "    return s.len();\n"
            "}\n"
            "\n"
            "pub fn zero_alloc_probe(): usize {\n"
            "    let s = slice::empty<u64>();\n"
            "    return s.len();\n"
            "}\n"
            "\n"
            "pub fn alloc_control_probe(): usize {\n"
            "    let b = new Box { v: 7 };\n"
            "    return b.v as usize;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    let s1 = static_empty_i32();\n"
            "    if (!s1.is_empty() || s1.len() != 0) { return 1; }\n"
            "    let p1 = s1.as_ptr().addr();\n"
            "    if (p1 == 0 || (p1 % mem::align_of<i32>()) != 0) { return 2; }\n"
            "\n"
            "    let s16 = slice::empty<align16_t>();\n"
            "    let p16 = s16.as_ptr().addr();\n"
            "    if (p16 == 0 || (p16 % mem::align_of<align16_t>()) != 0) { return 3; }\n"
            "\n"
            "    let s_sv = static_empty_sv();\n"
            "    if (s_sv.len() != 0) { return 4; }\n"
            "\n"
            "    let s_ref = static_empty_ref();\n"
            "    if (s_ref.len() != 0) { return 5; }\n"
            "\n"
            "    if (generic_empty_len<u8>() != 0 || generic_empty_len<StringView>() != 0) { return 6; }\n"
            "    if (generic_empty_len<&i32>() != 0) { return 6; }\n"
            "\n"
            "    if (zero_alloc_probe() != 0 || alloc_control_probe() != 7) { return 7; }\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        exe = work / f"empty_pos{EXE}"
        cache_dir = work / "cache"
        std_cache = work / "std-cache"
        warm_env = os.environ.copy()
        warm_env["AGNI_STD_CACHE"] = str(std_cache)
        warm_env["AGNI_STD_SNAPSHOT"] = "on"
        warm_env["AGNI_DAEMON"] = "off"

        # Clean build + --emit-llvm check.
        r_clean = run_agnic(
            agnic,
            [
                "build",
                str(pos_src),
                "--backend=llvm",
                "--emit-llvm",
                "--cache-root",
                str(cache_dir),
                "-o",
                str(exe),
                "--format",
                "json",
            ],
            env=warm_env,
        )
        assert r_clean.returncode == 0, f"clean build failed:\n{r_clean.stdout}\n{r_clean.stderr}"
        r_run = subprocess.run([str(exe)], capture_output=True, text=True)
        assert r_run.returncode == 0, f"run failed rc={r_run.returncode}\n{r_run.stdout}\n{r_run.stderr}"

        ll_files = list(cache_dir.rglob("*.ll"))
        assert ll_files, f"no .ll files emitted under {cache_dir}"
        ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)
        probe_ir = extract_llvm_define(ir_text, "crux_fn_main$zero_alloc_probe")
        assert not ALLOC_CALL_RE.search(probe_ir), f"unexpected alloc in zero_alloc_probe:\n{probe_ir}"
        ctrl_ir = extract_llvm_define(ir_text, "crux_fn_main$alloc_control_probe")
        assert ALLOC_CALL_RE.search(ctrl_ir), f"positive alloc control failed to detect alloc:\n{ctrl_ir}"

        # Cached rebuild (warm std snapshot + build cache).
        r_warm = run_agnic(
            agnic,
            [
                "build",
                str(pos_src),
                "--cache-root",
                str(cache_dir),
                "-o",
                str(exe),
                "--format",
                "json",
            ],
            env=warm_env,
        )
        assert r_warm.returncode == 0, f"cached build failed:\n{r_warm.stdout}\n{r_warm.stderr}"
        print("ok   1. AS-07 positive: len/align/non-null, static validity, borrowed elements, generic, zero alloc, clean+cached")

        # 2. Negative tests:
        #    (a) unrelated same-named `empty` fn -> E0204
        #    (b) lookalike module `my::std::slice` -> E0204
        #    (c) user `@runtime::lang_item("slice_empty")` -> E0801
        #    (d) unrelated borrowed result without borrowed input (`Slice<StringView>` / `&i32` / local slice) -> E0204 / E0902
        #    (e) `slice::empty<&mut i32>()` nested mutable borrow -> E0902
        neg_cases = [
            (
                "unrelated_same_name",
                "module main;\n"
                "fn empty<ref T>(): Slice<T> {\n"
                "    let a: T[0] = [];\n"
                "    return &a;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                ("E0204",),
            ),
            (
                "lookalike_module",
                "module my::std::slice;\n"
                "pub fn empty<ref T>(): Slice<T> {\n"
                "    let a: T[0] = [];\n"
                "    return &a;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                ("E0204",),
            ),
            (
                "forged_lang_item",
                "module main;\n"
                "@runtime::lang_item(\"slice_empty\")\n"
                "pub fn empty<ref T>(): Slice<T> {\n"
                "    let a: T[0] = [];\n"
                "    return &a;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                ("E0801",),
            ),
            (
                "illegal_local_slice_return",
                "module main;\n"
                "fn leak(x: &i32): Slice<i32> from x {\n"
                "    let arr: i32[1] = [*x];\n"
                "    return &arr;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                ("E0204",),
            ),
            (
                "illegal_user_nested_borrow_slice",
                "module main;\n"
                "import std::string::StringView;\n"
                "fn bad_nested(s: &StringView): Slice<StringView> from s {\n"
                "    let arr: StringView[1] = [*s];\n"
                "    return &arr;\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                ("E0204", "E0902"),
            ),
            (
                "unrelated_shipped_fn_borrowed_return",
                "module main;\n"
                "import std::slice;\n"
                "fn generic_wrapper<ref T>(): Slice<T> {\n"
                "    return slice::empty<T>();\n"
                "}\n"
                "fn main(): i32 { return 0; }\n",
                ("E0204",),
            ),
            (
                "mut_ref_empty_slice",
                "module main;\n"
                "import std::slice;\n"
                "fn main(): i32 {\n"
                "    let s = slice::empty<&mut i32>();\n"
                "    return s.len() as i32;\n"
                "}\n",
                ("E0902",),
            ),
        ]
        for name, code, expected_codes in neg_cases:
            p = work / f"{name}.agni"
            p.write_text(code, encoding="utf-8")
            r = run_agnic(agnic, ["check", str(p), "--format", "json"])
            assert r.returncode != 0, f"{name}: expected failure ({expected_codes}), got 0"
            diags = json.loads(r.stdout)["diagnostics"]
            assert any(d["code"] in expected_codes for d in diags), (name, expected_codes, diags)
        print("ok   2. AS-07 negative: same-named fn, lookalike module, forged lang_item, illegal loans, &mut element rejected")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()

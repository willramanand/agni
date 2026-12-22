"""Tooling Item 10: --release inlines closure-specialized generic functions without
@codegen::inline or --lto=full, and `agni build --help` lists --lto=off|full.

Usage:
  python -IB tests/test_release_closure_inline.py [<agni>] [<work_dir>]
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""

SOURCE = """\
module main;

fn for_each_step<F: FnMut(i32)>(limit: i32, stride: i32, var f: F) {
    // Deliberately exceed m_RootCalleeMaxBytes (192 bytes) without @codegen::inline.
    var index: i32 = 0;
    var adjusted: i32 = 0;
    while (index < limit) {
        adjusted = index;
        if (stride > 1) {
            adjusted = adjusted + (index % stride);
        }
        if (adjusted >= 0) {
            f(adjusted);
        }
        index = index + 1;
    }
}

fn main(): i32 {
    var total: i32 = 0;
    var step = fn(value: i32) {
        total = total + value;
    };
    for_each_step(16, 3, move step);
    // sum(i + (i % 3) for i in range(16)) = 120 + 15 = 135
    if (total != 135) {
        return 1;
    }
    return 0;
}
"""


def find_agni(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"agni{EXE}",
        REPO / "build" / f"agni{EXE}",
        REPO / "build" / "Release" / f"agni{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("agni binary not found")


def find_clang(agni):
    env_clang = os.environ.get("AGNI_CLANG")
    if env_clang:
        resolved = shutil.which(env_clang) or (env_clang if Path(env_clang).is_file() else None)
        if resolved:
            return resolved
    cache = agni.parent / "CMakeCache.txt"
    if cache.is_file():
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith(("AGNI_CLANG:", "AGNI_CLANG=")) and "=" in line:
                val = line.split("=", 1)[1].strip()
                if val and Path(val).is_file():
                    return val
                break
    for name in ("clang-23.exe", "clang-23", "clang.exe", "clang"):
        hit = shutil.which(name)
        if hit:
            return hit
    for tool_dir in (
        agni.parent,
        Path("C:/Program Files/LLVM/bin"),
        Path("C:/LLVM/bin"),
        Path("/usr/bin"),
    ):
        for name in (f"clang-23{EXE}", f"clang{EXE}"):
            cand = tool_dir / name
            if cand.is_file():
                return str(cand)
    return None


def run_cmd(cmd, cwd, env=None):
    merged_env = os.environ.copy()
    merged_env["AGNI_STD_CACHE"] = "off"
    merged_env["AGNI_DAEMON"] = "0"
    if env:
        merged_env.update(env)
    return subprocess.run(
        [str(x) for x in cmd],
        cwd=str(cwd),
        env=merged_env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


def function_body(ir, name):
    pattern = re.compile(
        r'^define [^\n]*@(?:"' + re.escape(name) + r'"|' + re.escape(name) + r')\([^\n]*\)[^{\n]*\{',
        re.M,
    )
    match = pattern.search(ir)
    if not match:
        return None
    rest = ir[match.start():]
    end = rest.find("\n}")
    return rest[:end] if end != -1 else rest


def function_has_inlinehint(ir, name):
    pattern = re.compile(
        r'^define [^\n]*@(?:"' + re.escape(name) + r'"|' + re.escape(name) + r')\([^\n]*\)([^{\n]*)\{',
        re.M,
    )
    match = pattern.search(ir)
    if not match:
        return False
    attrs = match.group(1)
    if re.search(r"\binlinehint\b", attrs):
        return True
    group_ref = re.search(r"#(\d+)", attrs)
    if not group_ref:
        return False
    group = re.search(rf'^attributes #{group_ref.group(1)} = \{{([^\n]*)\}}', ir, re.M)
    return bool(group and re.search(r"\binlinehint\b", group.group(1)))


def verify_help(agni, work):
    proc = run_cmd([agni, "build", "--help", "--color=never"], work)
    assert proc.returncode == 0, f"build --help failed:\n{proc.stdout}\n{proc.stderr}"
    assert "--lto=off|full" in proc.stdout, f"--lto=off|full missing from build --help:\n{proc.stdout}"


def verify_release_closure_inline(agni, work):
    src = work / "closure_inline.agni"
    exe = work / f"closure_inline{EXE}"
    cache = work / "cache"
    src.write_text(SOURCE, encoding="utf-8")

    # Sanity check: generic helper exceeds m_RootCalleeMaxBytes (192 bytes).
    helper_start = SOURCE.index("fn for_each_step")
    helper_end = SOURCE.index("\nfn main")
    assert helper_end - helper_start > 250, f"helper too small: {helper_end - helper_start}"

    proc = run_cmd(
        [agni, "build", src, "-o", exe, "--release", "--emit-llvm", "--cache-root", cache, "--format", "json"],
        work,
    )
    assert proc.returncode == 0, f"release build failed:\n{proc.stdout}\n{proc.stderr}"

    run_res = run_cmd([exe], work)
    assert run_res.returncode == 0, f"expected exit 0, got {run_res.returncode}:\n{run_res.stdout}\n{run_res.stderr}"

    slots = [
        path.parent
        for path in cache.rglob("metadata.json")
        if json.loads(path.read_text(encoding="utf-8")).get("output") == str(exe)
    ]
    assert len(slots) == 1, f"expected 1 cache slot for {exe}, found {len(slots)}"
    ir_files = sorted((slots[0] / "ir").glob("*.ll"), key=lambda p: int(p.stem))
    assert ir_files, f"no emitted .ll files under {slots[0] / 'ir'}"

    caller_ll = None
    caller_ir = None
    for path in ir_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        if function_body(text, "agni_fn_main$main") is not None:
            caller_ll = path
            caller_ir = text
            break
    assert caller_ll is not None, f"could not find agni_fn_main$main in {[str(p) for p in ir_files]}"

    # The generic instance must be copied as an internal `.copy` into main's CGU.
    copy_match = re.search(
        r'^define internal [^\n]*@(?:"([^"]*for_each_step[^"]*\.copy)"|([^\s(]*for_each_step[^\s(]*\.copy))\(',
        caller_ir,
        re.M,
    )
    assert copy_match, f"for_each_step .copy missing from caller CGU {caller_ll.name}"
    copy_sym = copy_match.group(1) or copy_match.group(2)
    assert function_has_inlinehint(caller_ir, copy_sym), f"missing inlinehint on {copy_sym}"

    closure_match = re.search(
        r'^define [^\n]*@(?:"([^"]*\$closure[^"]*)"|([^\s(]*\$closure[^\s(]*))\(',
        caller_ir,
        re.M,
    )
    assert closure_match, f"closure definition missing from caller CGU {caller_ll.name}"
    closure_sym = closure_match.group(1) or closure_match.group(2)
    assert function_has_inlinehint(caller_ir, closure_sym), f"missing inlinehint on {closure_sym}"

    clang = find_clang(agni)
    assert clang, "clang required to verify LLVM -O2 inlining"
    opt_ll = work / "caller.o2.ll"
    opt_proc = run_cmd([clang, "-O2", "-S", "-emit-llvm", "-Wno-override-module", caller_ll, "-o", opt_ll], work)
    assert opt_proc.returncode == 0, f"clang -O2 failed:\n{opt_proc.stderr}"
    opt_ir = opt_ll.read_text(encoding="utf-8", errors="replace")

    main_body = function_body(opt_ir, "agni_fn_main$main")
    if main_body is None:
        main_body = function_body(opt_ir, "main")
    assert main_body is not None, "could not find main body in optimized IR"
    assert not re.search(r"\bcall\b[^\n]*for_each_step", main_body), (
        f"uninlined call to for_each_step remained in optimized main:\n{main_body}"
    )
    assert not re.search(r"\bcall\b[^\n]*\$closure", main_body), (
        f"uninlined call to closure remained in optimized main:\n{main_body}"
    )


def main():
    agni = find_agni(sys.argv[1] if len(sys.argv) > 1 else None)
    if len(sys.argv) > 2:
        work = Path(sys.argv[2]).resolve()
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True, exist_ok=True)
        verify_help(agni, work)
        verify_release_closure_inline(agni, work)
    else:
        with tempfile.TemporaryDirectory(prefix="agni-release-closure-inline-") as tmp:
            work = Path(tmp)
            verify_help(agni, work)
            verify_release_closure_inline(agni, work)
    print("OK")


if __name__ == "__main__":
    main()

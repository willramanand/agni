"""LD-033: Opt-in debug error-return traces (--error-traces) with zero cost when disabled.

Usage:
  python -I tests/test_ld033_error_trace.py [<clynxc>] [<work_dir>]
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"clynxc{EXE}",
        REPO / "build" / f"clynxc{EXE}",
        REPO / "build" / "Release" / f"clynxc{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("clynxc binary not found")


def run_cmd(cmd, cwd, extra_env=None, check=True):
    env = os.environ.copy()
    env.setdefault("CLYNX_STD_CACHE", "off")
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if check and proc.returncode != 0:
        raise AssertionError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def read_ir_texts(cache_root):
    ir_files = sorted(cache_root.glob("**/ir/*.ll"))
    assert ir_files, f"no emitted .ll files found under {cache_root}"
    return "\n".join(p.read_text(encoding="utf-8") for p in ir_files)


def extract_type_defs(ir_text):
    return [line for line in ir_text.splitlines() if " = type " in line]


def test_panic_trace_and_line_numbers(clynxc, work):
    case = work / "panic_trace"
    case.mkdir(parents=True, exist_ok=True)
    src = case / "main.cx"
    lines = [
        "module main;",                               # line 1
        "fn leaf(fail: bool): i32 fails i32 {",      # line 2
        "    if (fail) {",                            # line 3
        "        return err(42);",                    # line 4
        "    }",                                      # line 5
        "    return ok(7);",                          # line 6
        "}",                                          # line 7
        "",                                           # line 8
        "fn mid(fail: bool): i32 fails i32 {",       # line 9
        "    let x = try leaf(fail);",                # line 10
        "    return ok(x + 1);",                      # line 11
        "}",                                          # line 12
        "",                                           # line 13
        "fn top(fail: bool): i32 fails i32 {",       # line 14
        "    let x = try mid(fail);",                 # line 15
        "    return ok(x + 1);",                      # line 16
        "}",                                          # line 17
        "",                                           # line 18
        "fn main() {",                                # line 19
        "    match top(true) {",                       # line 20
        "        ok(v) => assert(v >= 0),",            # line 21
        "        err(_) => assert(false, \"unhandled\"),",  # line 22
        "    }",                                      # line 23
        "}",                                          # line 24
    ]
    src.write_text("\n".join(lines) + "\n", encoding="utf-8")

    # Test with both default (-O0) and --release (-O2) + sink-check verification
    for tag, extra_flags in [("o0", []), ("o2", ["--release"])]:
        exe = case / f"app_{tag}{EXE}"
        cache = case / f"cache_{tag}"
        run_cmd(
            [str(clynxc), "build", *extra_flags, "--error-traces", "--cache-root", str(cache), "-o", str(exe), str(src)],
            cwd=case,
        )
        proc = run_cmd([str(exe)], cwd=case, check=False)
        assert proc.returncode != 0, f"expected panic exit code for {tag}"
        err = proc.stderr
        assert "crux-error-trace count=3" in err, f"missing trace header in {tag} stderr:\n{err}"
        trace_lines = [
            ln.strip()
            for ln in err.splitlines()
            if ln.startswith("  err ") or ln.startswith("  try ")
        ]
        assert len(trace_lines) == 3, f"expected 3 trace lines in {tag}, got:\n{err}"
        assert re.match(r"^err leaf at .*:4:\d+$", trace_lines[0]), f"unexpected frame 0: {trace_lines[0]}"
        assert re.match(r"^try mid at .*:10:\d+$", trace_lines[1]), f"unexpected frame 1: {trace_lines[1]}"
        assert re.match(r"^try top at .*:15:\d+$", trace_lines[2]), f"unexpected frame 2: {trace_lines[2]}"

    # Sink equivalence check under --error-traces --emit-llvm
    cache_sink = case / "cache_sink"
    run_cmd(
        [str(clynxc), "build", "--error-traces", "--emit-llvm", "--cache-root", str(cache_sink), "-o", str(case / f"app_sink{EXE}"), str(src)],
        cwd=case,
        extra_env={"CRUX_INTERNAL_SINK_CHECK": "1"},
    )


def test_ok_path_and_wraps_chain(clynxc, work):
    # 1. Success (ok) path records zero error frames even with --error-traces enabled.
    ok_case = work / "ok_path"
    ok_case.mkdir(parents=True, exist_ok=True)
    ok_src = ok_case / "main.cx"
    ok_src.write_text(
        """
module main;

fn leaf(fail: bool): i32 fails i32 {
    if (fail) {
        return err(9);
    }
    return ok(1);
}

fn mid(fail: bool): i32 fails i32 {
    let v = try leaf(fail);
    return ok(v);
}

fn main() {
    match mid(false) {
        ok(v) => assert(v == 1),
        err(_) => assert(false, "unexpected err"),
    }
    assert(false, "clean ok panic check");
}
""".lstrip(),
        encoding="utf-8",
    )
    ok_exe = ok_case / f"ok{EXE}"
    run_cmd(
        [str(clynxc), "build", "--error-traces", "--cache-root", str(ok_case / "cache"), "-o", str(ok_exe), str(ok_src)],
        cwd=ok_case,
    )
    ok_panic = run_cmd([str(ok_exe)], cwd=ok_case, check=False)
    assert ok_panic.returncode != 0
    assert "clean ok panic check" in ok_panic.stderr
    assert "crux-error-trace" not in ok_panic.stderr, (
        f"ok path should not record error-trace frames:\n{ok_panic.stderr}"
    )

    # 2. Multi-layer `wraps` propagation preserves chronological err -> try -> try frames.
    wraps_case = work / "wraps_chain"
    wraps_case.mkdir(parents=True, exist_ok=True)
    wraps_src = wraps_case / "main.cx"
    wraps_lines = [
        "module main;",
        "enum LeafErr { bad }",
        "enum MidErr { inner wraps LeafErr }",
        "enum TopErr { mid wraps MidErr }",
        "fn leaf(): i32 fails LeafErr { return err(.bad); }",
        "fn mid(): i32 fails MidErr { return ok(try leaf()); }",
        "fn top(): i32 fails TopErr { return ok(try mid()); }",
        "fn main() {",
        "    match top() {",
        "        ok(v) => assert(v >= 0),",
        "        err(_) => assert(false, \"wrapped unhandled\"),",
        "    }",
        "}",
    ]
    wraps_src.write_text("\n".join(wraps_lines) + "\n", encoding="utf-8")
    wraps_exe = wraps_case / f"wraps{EXE}"
    run_cmd(
        [str(clynxc), "build", "--error-traces", "--cache-root", str(wraps_case / "cache"), "-o", str(wraps_exe), str(wraps_src)],
        cwd=wraps_case,
    )
    wraps_panic = run_cmd([str(wraps_exe)], cwd=wraps_case, check=False)
    assert wraps_panic.returncode != 0
    assert "crux-error-trace count=3" in wraps_panic.stderr, wraps_panic.stderr
    trace_lines = [
        ln.strip()
        for ln in wraps_panic.stderr.splitlines()
        if ln.startswith("  err ") or ln.startswith("  try ")
    ]
    assert len(trace_lines) == 3, wraps_panic.stderr
    assert re.match(r"^err leaf at .*:5:\d+$", trace_lines[0]), trace_lines[0]
    assert re.match(r"^try mid at .*:6:\d+$", trace_lines[1]), trace_lines[1]
    assert re.match(r"^try top at .*:7:\d+$", trace_lines[2]), trace_lines[2]


    # 3. Handled error followed by a fresh error: origin resets ring so handled errors are dropped.
    handled_case = work / "handled_reset"
    handled_case.mkdir(parents=True, exist_ok=True)
    handled_src = handled_case / "main.cx"
    handled_lines = [
        "module main;",
        "fn first_leaf(): i32 fails i32 { return err(1); }",
        "fn first_mid(): i32 fails i32 { return ok(try first_leaf()); }",
        "fn second_leaf(): i32 fails i32 { return err(2); }",
        "fn second_mid(): i32 fails i32 { return ok(try second_leaf()); }",
        "fn main() {",
        "    match first_mid() {",
        "        ok(_) => assert(false, \"expected err\"),",
        "        err(e) => assert(e == 1),",
        "    }",
        "    match second_mid() {",
        "        ok(v) => assert(v >= 0),",
        "        err(_) => assert(false, \"second error unhandled\"),",
        "    }",
        "}",
    ]
    handled_src.write_text("\n".join(handled_lines) + "\n", encoding="utf-8")
    handled_exe = handled_case / f"handled{EXE}"
    run_cmd(
        [str(clynxc), "build", "--error-traces", "--cache-root", str(handled_case / "cache"), "-o", str(handled_exe), str(handled_src)],
        cwd=handled_case,
    )
    handled_panic = run_cmd([str(handled_exe)], cwd=handled_case, check=False)
    assert handled_panic.returncode != 0
    assert "crux-error-trace count=2" in handled_panic.stderr, handled_panic.stderr
    handled_trace = [
        ln.strip()
        for ln in handled_panic.stderr.splitlines()
        if ln.startswith("  err ") or ln.startswith("  try ")
    ]
    assert len(handled_trace) == 2, handled_panic.stderr
    assert re.match(r"^err second_leaf at .*:4:\d+$", handled_trace[0]), handled_trace[0]
    assert re.match(r"^try second_mid at .*:5:\d+$", handled_trace[1]), handled_trace[1]


def test_emit_obj_error_traces(clynxc, work):
    case = work / "emit_obj"
    case.mkdir(parents=True, exist_ok=True)
    src = case / "main.cx"
    src.write_text(
        """
module main;

fn leaf(): i32 fails i32 {
    return err(3);
}

fn main() {
    match leaf() {
        ok(v) => assert(v >= 0),
        err(e) => assert(e == 3),
    }
}
""".lstrip(),
        encoding="utf-8",
    )
    obj_off = case / "obj_off"
    obj_on = case / "obj_on"
    run_cmd(
        [str(clynxc), "build", "--emit-obj", "-o", str(obj_off), str(src)],
        cwd=case,
    )
    run_cmd(
        [str(clynxc), "build", "--emit-obj", "--error-traces", "-o", str(obj_on), str(src)],
        cwd=case,
    )
    off_bytes = sorted(obj_off.glob("cgu-*.o"))[0].read_bytes()
    on_bytes = sorted(obj_on.glob("cgu-*.o"))[0].read_bytes()
    assert b"crux_error_trace_record" not in off_bytes, "--emit-obj without --error-traces leaked trace hook"
    assert b"crux_error_trace_record" in on_bytes, "--emit-obj --error-traces dropped trace hook"


def test_zero_cost_ir_parity_when_disabled(clynxc, work):
    case = work / "zero_cost_ir"
    case.mkdir(parents=True, exist_ok=True)
    src = case / "main.cx"
    src.write_text(
        """
module main;

fn leaf(fail: bool): i32 fails i32 {
    if (fail) {
        return err(5);
    }
    return ok(10);
}

fn caller(fail: bool): i32 fails i32 {
    let x = try leaf(fail);
    return ok(x);
}

fn main() {
    match caller(true) {
        ok(v) => assert(v >= 0),
        err(_) => assert(false, "boom"),
    }
}
""".lstrip(),
        encoding="utf-8",
    )

    off_cache_a = case / "cache_off_a"
    off_cache_b = case / "cache_off_b"
    on_cache = case / "cache_on"

    run_cmd(
        [str(clynxc), "build", "--emit-llvm", "--cache-root", str(off_cache_a), "-o", str(case / f"off_a{EXE}"), str(src)],
        cwd=case,
    )
    run_cmd(
        [str(clynxc), "build", "--emit-llvm", "--cache-root", str(off_cache_b), "-o", str(case / f"off_b{EXE}"), str(src)],
        cwd=case,
    )
    run_cmd(
        [str(clynxc), "build", "--error-traces", "--emit-llvm", "--cache-root", str(on_cache), "-o", str(case / f"on{EXE}"), str(src)],
        cwd=case,
    )

    ir_off_a = read_ir_texts(off_cache_a)
    ir_off_b = read_ir_texts(off_cache_b)
    ir_on = read_ir_texts(on_cache)

    assert ir_off_a == ir_off_b, "deterministic trace-off IR mismatch"
    assert "crux_error_trace" not in ir_off_a, "trace-off IR must contain zero error-trace hooks"
    assert "crux_error_trace_record" in ir_on, "trace-on IR missing crux_error_trace_record"
    # Verify struct layout / ABI type definitions remain unchanged between trace-off and trace-on.
    assert extract_type_defs(ir_off_a) == extract_type_defs(ir_on), (
        "trace-on changed struct layouts/ABI type definitions"
    )


def test_cache_invalidation_between_modes(clynxc, work):
    case = work / "cache_invalidation"
    case.mkdir(parents=True, exist_ok=True)
    src = case / "main.cx"
    src.write_text(
        """
module main;

fn leaf(): i32 fails i32 {
    return err(7);
}

fn wrap(): i32 fails i32 {
    return ok(try leaf());
}

fn main() {
    match wrap() {
        ok(v) => assert(v >= 0),
        err(_) => assert(false, "boom"),
    }
}
""".lstrip(),
        encoding="utf-8",
    )

    shared_cache = case / "shared_cache"
    exe = case / f"app{EXE}"

    # 1. Build trace-off
    run_cmd(
        [str(clynxc), "build", "--cache-root", str(shared_cache), "-o", str(exe), str(src)],
        cwd=case,
    )
    p1 = run_cmd([str(exe)], cwd=case, check=False)
    assert p1.returncode != 0
    assert "crux-error-trace" not in p1.stderr, f"unexpected trace in trace-off binary:\n{p1.stderr}"

    # 2. Rebuild same output & cache with --error-traces (must not hit trace-off cache)
    run_cmd(
        [str(clynxc), "build", "--error-traces", "--cache-root", str(shared_cache), "-o", str(exe), str(src)],
        cwd=case,
    )
    p2 = run_cmd([str(exe)], cwd=case, check=False)
    assert p2.returncode != 0
    assert "crux-error-trace count=2" in p2.stderr, f"stale cache reused trace-off build:\n{p2.stderr}"

    # 3. Rebuild same output & cache without --error-traces (must restore trace-off binary)
    run_cmd(
        [str(clynxc), "build", "--cache-root", str(shared_cache), "-o", str(exe), str(src)],
        cwd=case,
    )
    p3 = run_cmd([str(exe)], cwd=case, check=False)
    assert p3.returncode != 0
    assert "crux-error-trace" not in p3.stderr, f"stale cache reused trace-on build:\n{p3.stderr}"


def main():
    explicit = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
    work_arg = sys.argv[2] if len(sys.argv) > 2 else None
    clynxc = find_clynxc(explicit)
    work = Path(work_arg).resolve() if work_arg else (REPO / "build-release" / "test-ld033-work")
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    test_panic_trace_and_line_numbers(clynxc, work)
    test_ok_path_and_wraps_chain(clynxc, work)
    test_emit_obj_error_traces(clynxc, work)
    test_zero_cost_ir_parity_when_disabled(clynxc, work)
    test_cache_invalidation_between_modes(clynxc, work)
    print("TESTS: OK (LD-033)")


if __name__ == "__main__":
    main()

"""AS-11 regression suite: KEEP `params` — hardened end-to-end coverage.

Covers:
  1. Runtime: 0/1/multi args, generic, Slice<&SqlEncode>, prebuilt slice, &arr,
     L-to-R argument evaluation order, reverse non-Copy drop order, failed arg eval
     (`try` aborting mid-pack drops prior args cleanly), async suspension & cancellation.
  2. Negative diagnostics: E0102 (untyped empty & type mismatch), E0204 (illegal escape), E0124 rules.
  3. Zero heap allocation in emitted LLVM IR (exact `define` match, nonempty body, intended call/pack,
     reliable allocator regex + positive control proving allocator detection catches allocation).
  4. Formatter idempotence (`agni fmt --check` on declaration + calls).
  5. LSP signatureHelp (`textDocument/signatureHelp` via `agni lsp --stdio`).
  6. Incremental rebuild across `params` signature change.

Usage:
  python -I tests/test_as11_params_regression.py [<agnic>] [<work_dir>]
"""
import json
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import sys
import threading
from urllib.parse import quote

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


def run_tool(exe, args, cwd=None, env=None):
    run_env = os.environ.copy()
    if env:
        run_env.update(env)
    else:
        run_env.setdefault("AGNI_STD_CACHE", "off")
    return subprocess.run(
        [str(exe), *args],
        cwd=cwd,
        env=run_env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def extract_llvm_define(ir_text, symbol_name):
    pattern = re.compile(
        rf'^define\b[^\n]*@"?{re.escape(symbol_name)}"?\([^\n]*\)\s*[^{{\n]*\{{(.*?)^\}}',
        re.M | re.S,
    )
    matches = list(pattern.finditer(ir_text))
    assert len(matches) == 1, f"expected 1 define for @{symbol_name}, got {len(matches)}"
    body = matches[0].group(1)
    assert body.strip(), f"empty LLVM body for @{symbol_name}"
    return body


def lsp_uri(path):
    text = Path(path).resolve().as_posix()
    return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


def lsp_frame(msg):
    body = json.dumps(msg).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def test_lsp_signature_help(agni, work):
    lsp_dir = work / "lsp_pkg"
    lsp_dir.mkdir(parents=True, exist_ok=True)
    main_path = lsp_dir / "main.agni"
    text = (
        "module main;\n"
        "import std::sql::SqlEncode;\n"
        "\n"
        "fn sum(params xs: Slice<i32>): i32 { return 0; }\n"
        "fn count_sql(tag: i32, params args: Slice<&SqlEncode>): usize { return args.len(); }\n"
        "\n"
        "fn main(): i32 {\n"
        "    let id: i64 = 1;\n"
        "    let a = sum(1, 2);\n"
        "    let b = count_sql(0, &id);\n"
        "    return a + (b as i32);\n"
        "}\n"
    )
    main_path.write_text(text, encoding="utf-8")

    proc = subprocess.Popen(
        [str(agni), "lsp", "--stdio"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        cwd=lsp_dir,
        env=dict(os.environ, AGNI_STD_CACHE="off"),
    )
    inbox = queue.Queue()

    def reader():
        try:
            while True:
                length = None
                while True:
                    line = proc.stdout.readline()
                    if not line:
                        inbox.put(None)
                        return
                    if line == b"\r\n":
                        break
                    k, _, v = line.decode("ascii", errors="replace").partition(":")
                    if k.lower() == "content-length":
                        length = int(v.strip())
                payload = proc.stdout.read(length)
                inbox.put(json.loads(payload))
        except Exception:
            inbox.put(None)

    threading.Thread(target=reader, daemon=True).start()

    def request(req_id, method, params):
        proc.stdin.write(lsp_frame({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params}))
        proc.stdin.flush()
        while True:
            msg = inbox.get(timeout=30)
            assert msg is not None, f"LSP server closed before responding to {method}"
            if msg.get("id") == req_id and "method" not in msg:
                assert "error" not in msg, msg
                return msg["result"]

    def notify(method, params):
        proc.stdin.write(lsp_frame({"jsonrpc": "2.0", "method": method, "params": params}))
        proc.stdin.flush()

    try:
        request(1, "initialize", {"processId": None, "rootUri": lsp_uri(lsp_dir), "capabilities": {}})
        notify("initialized", {})
        notify(
            "textDocument/didOpen",
            {"textDocument": {"uri": lsp_uri(main_path), "languageId": "agni", "version": 1, "text": text}},
        )

        # Cursor inside `sum(1, 2)` at `2`
        sum_off = text.index("sum(1, 2)") + len("sum(1, ")
        sum_lines = text[:sum_off].splitlines()
        res_sum = request(
            2,
            "textDocument/signatureHelp",
            {
                "textDocument": {"uri": lsp_uri(main_path)},
                "position": {"line": text[:sum_off].count("\n"), "character": len(sum_lines[-1]) if sum_lines else 0},
            },
        )
        assert res_sum and res_sum["signatures"], res_sum
        assert "params xs: Slice<i32>" in res_sum["signatures"][0]["label"], res_sum

        # Cursor inside `count_sql(0, &id)` at `&id`
        sql_off = text.index("count_sql(0, &id)") + len("count_sql(0, ")
        sql_lines = text[:sql_off].splitlines()
        res_sql = request(
            3,
            "textDocument/signatureHelp",
            {
                "textDocument": {"uri": lsp_uri(main_path)},
                "position": {"line": text[:sql_off].count("\n"), "character": len(sql_lines[-1]) if sql_lines else 0},
            },
        )
        assert res_sql and res_sql["signatures"], res_sql
        label = res_sql["signatures"][0]["label"]
        assert "params args: Slice<&" in label and "SqlEncode>" in label, res_sql

        request(4, "shutdown", {})
        notify("exit", {})
    finally:
        if proc.poll() is None:
            proc.terminate()
        proc.wait(timeout=15)


def test_incremental_signature_change(agni, work):
    proj = work / "inc_pkg"
    (proj / "src").mkdir(parents=True)
    (proj / "agni.toml").write_text('[package]\nname = "inc_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
    helper_path = proj / "src" / "helper.agni"
    main_path = proj / "src" / "main.agni"
    helper_path.write_text(
        "module helper;\n"
        "pub fn agg(params xs: Slice<i32>): i32 {\n"
        "    var s: i32 = 0;\n"
        "    for (i in 0..xs.len()) { s += xs[i]; }\n"
        "    return s;\n"
        "}\n",
        encoding="utf-8",
    )
    main_path.write_text(
        "module main;\n"
        "import helper;\n"
        "fn main(): i32 {\n"
        "    return helper::agg(10, 20) - 30;\n"
        "}\n",
        encoding="utf-8",
    )
    env = dict(os.environ, AGNI_STD_CACHE=str(work / "std-cache"), AGNI_DAEMON="off")
    r1 = run_tool(agni, ["run"], cwd=proj, env=env)
    assert r1.returncode == 0, f"initial run failed:\n{r1.stdout}\n{r1.stderr}"

    # Change signature: add required leading parameter `bias: i32`, keep `params xs: Slice<i32>`.
    helper_path.write_text(
        "module helper;\n"
        "pub fn agg(bias: i32, params xs: Slice<i32>): i32 {\n"
        "    var s: i32 = bias;\n"
        "    for (i in 0..xs.len()) { s += xs[i]; }\n"
        "    return s;\n"
        "}\n",
        encoding="utf-8",
    )
    main_path.write_text(
        "module main;\n"
        "import helper;\n"
        "fn main(): i32 {\n"
        "    return helper::agg(5, 10, 20) - 35;\n"
        "}\n",
        encoding="utf-8",
    )
    r2 = run_tool(agni, ["run"], cwd=proj, env=env)
    assert r2.returncode == 0, f"incremental sig change run failed:\n{r2.stdout}\n{r2.stderr}"

    # Verify stale 0-arg call fails cleanly after changing to require `bias: i32`.
    main_path.write_text(
        "module main;\n"
        "import helper;\n"
        "fn main(): i32 {\n"
        "    return helper::agg();\n"
        "}\n",
        encoding="utf-8",
    )
    r3 = run_tool(agni, ["check", "--format", "json"], cwd=proj, env=env)
    assert r3.returncode != 0, "expected 0-arg call after adding required param to fail"


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    agnic = find_agnic(argv[0] if len(argv) >= 1 else None)
    agni = agnic.with_name(f"agni{EXE}")
    work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as11-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    try:
        # 1. Runtime suite: 0/1/multi args, generic, heterogeneous &SqlEncode, prebuilt slice, &arr,
        #    L-to-R eval order, reverse drop order, failed arg eval, async suspension & cancellation.
        run_src = work / "params_runtime.agni"
        run_src.write_text(
            "module main;\n"
            "import std::sql::SqlEncode;\n"
            "import std::string::StringView;\n"
            "import std::task;\n"
            "\n"
            "enum EvalErr { boom }\n"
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
            "    order: i32*;\n"
            "}\n"
            "drop fn Tracked(self: &mut Tracked) {\n"
            "    unsafe {\n"
            "        self.drops.write(self.drops.read() + 1);\n"
            "        self.order.write(self.order.read() * 10 + self.id);\n"
            "    }\n"
            "}\n"
            "\n"
            "fn make_tracked(id: i32, eval_seq: i32*, drops: i32*, order: i32*): Tracked {\n"
            "    unsafe {\n"
            "        eval_seq.write(eval_seq.read() * 10 + id);\n"
            "    }\n"
            "    return Tracked { id: id, drops: drops, order: order };\n"
            "}\n"
            "\n"
            "fn fail_tracked(drops: i32*, order: i32*): Tracked fails EvalErr {\n"
            "    return err(EvalErr.boom);\n"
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
            "fn test_failed_arg_cleanup(drops: i32*, order: i32*): i32 fails EvalErr {\n"
            "    let _unused = sum_tracked(\n"
            "        Tracked { id: 9, drops: drops, order: order },\n"
            "        try fail_tracked(drops, order)\n"
            "    );\n"
            "    return ok(_unused);\n"
            "}\n"
            "\n"
            "struct PendingOnce impl task::Operation {\n"
            "    polled: bool;\n"
            "}\n"
            "type PendingOnce.Output = i32;\n"
            "fn PendingOnce.poll(self: &mut Self, cx: &mut task::Cx): task::Poll<i32> {\n"
            "    if (self.polled) { return task::Poll<i32>.ready { value: 1 }; }\n"
            "    self.polled = true;\n"
            "    cx.waker().wake();\n"
            "    return task::Poll<i32>.pending;\n"
            "}\n"
            "\n"
            "async fn step(v: i32): i32 {\n"
            "    discard await PendingOnce { polled: false };\n"
            "    return v + 1;\n"
            "}\n"
            "\n"
            "async fn async_params(drops: i32*, order: i32*): i32 {\n"
            "    let a = await step(10);\n"
            "    let b = sum(a, await step(20), 3);\n"
            "    let t = sum_tracked(\n"
            "        Tracked { id: 4, drops: drops, order: order },\n"
            "        Tracked { id: 5, drops: drops, order: order }\n"
            "    );\n"
            "    let c = await step(b + t);\n"
            "    return c;\n"
            "}\n"
            "\n"
            "async fn async_cancel_before_finish(drops: i32*, order: i32*): i32 {\n"
            "    let t = Tracked { id: 6, drops: drops, order: order };\n"
            "    let k = sum(await step(1), 2);\n"
            "    return k + t.id;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    if (sum() != 0) { return 1; }\n"
            "    if (sum(7) != 7) { return 2; }\n"
            "    if (sum(1, 2, 3, 4) != 10) { return 3; }\n"
            "    if (count_generic<i32>() != 0) { return 4; }\n"
            "    if (count_generic(10, 20) != 2) { return 5; }\n"
            "\n"
            "    let arr: i32[3] = [5, 6, 7];\n"
            "    let sl: Slice<i32> = &arr[..];\n"
            "    if (sum(sl) != 18) { return 6; }\n"
            "    if (sum(&arr) != 18) { return 7; }\n"
            "\n"
            "    let id: i64 = 42;\n"
            "    let flag: bool = true;\n"
            "    let name: StringView = \"alice\";\n"
            "    if (count_sql(&id, &flag, &name) != 3) { return 8; }\n"
            "\n"
            "    // L-to-R argument evaluation order + reverse drop order\n"
            "    var eval_seq: i32 = 0;\n"
            "    var drop_count: i32 = 0;\n"
            "    var drop_order: i32 = 0;\n"
            "    let t_sum = sum_tracked(\n"
            "        make_tracked(1, &raw mut eval_seq, &raw mut drop_count, &raw mut drop_order),\n"
            "        make_tracked(2, &raw mut eval_seq, &raw mut drop_count, &raw mut drop_order),\n"
            "        make_tracked(3, &raw mut eval_seq, &raw mut drop_count, &raw mut drop_order)\n"
            "    );\n"
            "    if (t_sum != 6 || eval_seq != 123 || drop_count != 3 || drop_order != 321) { return 9; }\n"
            "\n"
            "    // Failed arg eval drops already-evaluated Tracked(9)\n"
            "    drop_count = 0;\n"
            "    drop_order = 0;\n"
            "    match test_failed_arg_cleanup(&raw mut drop_count, &raw mut drop_order) {\n"
            "        ok(_) => { return 10; },\n"
            "        err(_) => {},\n"
            "    }\n"
            "    if (drop_count != 1 || drop_order != 9) { return 11; }\n"
            "\n"
            "    // Async suspension with params + tracked cleanup\n"
            "    drop_count = 0;\n"
            "    drop_order = 0;\n"
            "    if (task::block_on(async_params(&raw mut drop_count, &raw mut drop_order)) != 45) { return 12; }\n"
            "    if (drop_count != 2 || drop_order != 54) { return 13; }\n"
            "\n"
            "    // Async cancellation: poll once (suspends at step(1)), then drop op\n"
            "    drop_count = 0;\n"
            "    drop_order = 0;\n"
            "    {\n"
            "        let w = task::Waker.noop();\n"
            "        var cx = task::Cx.from_waker(&w);\n"
            "        var op = async_cancel_before_finish(&raw mut drop_count, &raw mut drop_order);\n"
            "        discard op.poll(&mut cx);\n"
            "    }\n"
            "    if (drop_count != 1 || drop_order != 6) { return 14; }\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        exe = work / f"params_runtime{EXE}"
        r_build = run_tool(agnic, ["build", str(run_src), "-o", str(exe), "--format", "json"])
        assert r_build.returncode == 0, f"build failed:\n{r_build.stdout}\n{r_build.stderr}"
        r_run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
        assert r_run.returncode == 0, f"runtime failed rc={r_run.returncode}\n{r_run.stdout}\n{r_run.stderr}"
        print("ok   1. params runtime: 0/1/multi, generic, &SqlEncode, slice/&arr, L-to-R eval, reverse drop, failed arg, async suspend/cancel")

        # 2. Negative diagnostics: E0102 (untyped empty & type mismatch), E0204 (illegal escape), E0124 rules.
        neg_cases = [
            (
                "untyped_empty",
                "module main;\nfn f<T>(params xs: Slice<T>): usize { return xs.len(); }\nfn main(): i32 { discard f(); return 0; }\n",
                "E0102",
            ),
            (
                "type_mismatch",
                "module main;\nfn f(params xs: Slice<i32>): usize { return xs.len(); }\nfn main(): i32 { discard f(1, true); return 0; }\n",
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
            r = run_tool(agnic, ["check", str(p), "--format", "json"])
            assert r.returncode != 0, f"expected {name} to fail with {expected_code}"
            diags = json.loads(r.stdout)["diagnostics"]
            assert any(d["code"] == expected_code for d in diags), f"{name}: expected {expected_code}, got {diags}"
        print("ok   2. params negative diagnostics: E0102 (untyped empty + mismatch), E0204, E0124 rules")

        # 3. Zero heap allocation in emitted LLVM IR + positive allocator control.
        ir_src = work / "params_no_alloc.agni"
        ir_src.write_text(
            "module main;\n"
            "struct HeapBox { v: i32; }\n"
            "fn sum(params xs: Slice<i32>): i32 {\n"
            "    var s: i32 = 0;\n"
            "    for (i in 0..xs.len()) { s += xs[i]; }\n"
            "    return s;\n"
            "}\n"
            "pub fn caller(a: i32, b: i32): i32 {\n"
            "    return sum(a, b, 3);\n"
            "}\n"
            "pub fn alloc_control(v: i32): i32 {\n"
            "    let box = new HeapBox { v: v };\n"
            "    return box.v;\n"
            "}\n"
            "fn main(): i32 { return caller(1, 2) + alloc_control(0) - 6; }\n",
            encoding="utf-8",
        )
        ir_cache = work / "ir-cache"
        ir_exe = work / f"params_no_alloc{EXE}"
        r_ir = run_tool(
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

        caller_ir = extract_llvm_define(ir_text, "crux_fn_main$caller")
        assert "alloca" in caller_ir, f"expected stack pack alloca in caller IR:\n{caller_ir}"
        assert "crux_fn_main$sum" in caller_ir, f"expected call to main$sum in caller IR:\n{caller_ir}"
        assert not ALLOC_CALL_RE.search(caller_ir), f"unexpected heap allocation in caller IR:\n{caller_ir}"

        ctrl_ir = extract_llvm_define(ir_text, "crux_fn_main$alloc_control")
        assert ALLOC_CALL_RE.search(ctrl_ir), f"positive allocator control failed to detect allocation:\n{ctrl_ir}"
        print("ok   3. params pack zero heap allocation verified in exact LLVM IR define + positive control")

        # 4. Formatter preserves `params` declaration and calls idempotently.
        fmt_src = work / "params_fmt.agni"
        fmt_src.write_text(
            "module main;\n\n"
            "fn sum(params xs: Slice<i32>): i32 {\n"
            "    return 0;\n"
            "}\n\n"
            "fn main(): i32 {\n"
            "    return sum(1, 2, 3);\n"
            "}\n",
            encoding="utf-8",
        )
        r_fmt = run_tool(agni, ["fmt", "--check", str(fmt_src)])
        assert r_fmt.returncode == 0, f"fmt --check failed:\n{r_fmt.stdout}\n{r_fmt.stderr}"
        print("ok   4. formatter preserves `params` declaration and calls idempotently")

        # 5. LSP signatureHelp on `params` calls.
        test_lsp_signature_help(agni, work)
        print("ok   5. LSP signatureHelp shows `params` parameter signature")

        # 6. Incremental signature change rebuild.
        test_incremental_signature_change(agni, work)
        print("ok   6. incremental rebuild across `params` signature change verified")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()

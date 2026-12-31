#!/usr/bin/env python3
"""End-to-end Windows/POSIX integration tests for Enterprise IDE & Agentic Diagnostics (Pillars 1-5)."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

AGNI_BIN = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path("build/agni.exe").resolve()


def run_agni(args, cwd=None, env=None, timeout=120):
    full_env = os.environ.copy()
    if env:
        full_env.update(env)
    return subprocess.run(
        [str(AGNI_BIN), *args],
        cwd=str(cwd) if cwd else None,
        env=full_env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def apply_byte_edits(file_path: Path, edits):
    data = file_path.read_bytes()
    ordered = sorted(edits, key=lambda e: (e["start_byte"], e["end_byte"]), reverse=True)
    for edit in ordered:
        s, e = edit["start_byte"], edit["end_byte"]
        rep = edit["replacement"].encode("utf-8")
        data = data[:s] + rep + data[e:]
    file_path.write_bytes(data)


def lsp_frame(payload: dict) -> bytes:
    body = json.dumps(payload).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def read_lsp_message(stream):
    headers = {}
    while True:
        line = stream.readline()
        if not line:
            return None
        if line in (b"\r\n", b"\n"):
            break
        k, _, v = line.decode("ascii", errors="replace").partition(":")
        headers[k.strip().lower()] = v.strip()
    length = int(headers.get("content-length", "0"))
    if length <= 0:
        return None
    body = stream.read(length)
    return json.loads(body.decode("utf-8"))


def list_pids_by_name(image_name: str):
    if sys.platform != "win32":
        return set()
    res = subprocess.run(
        ["tasklist", "/FI", f"IMAGENAME eq {image_name}", "/FO", "CSV", "/NH"],
        capture_output=True,
        text=True,
        timeout=15,
    )
    pids = set()
    for line in res.stdout.splitlines():
        parts = [p.strip('"') for p in line.split(",")]
        if len(parts) >= 2 and parts[0].lower() == image_name.lower():
            try:
                pids.add(int(parts[1]))
            except ValueError:
                pass
    return pids


class TestIdeAgenticDiagnostics(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni_ide_agentic_"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_00_capabilities_and_help(self):
        res = run_agni(["capabilities", "--format", "json"], cwd=self.tmp)
        self.assertEqual(res.returncode, 0, res.stderr)
        doc = json.loads(res.stdout)
        self.assertEqual(doc["schema_version"], "2.1")
        for cmd in ("inspect", "audit", "debug-probe"):
            self.assertIn(cmd, doc["commands"])
            h = run_agni(["help", cmd], cwd=self.tmp)
            self.assertEqual(h.returncode, 0, h.stderr)
        self.assertEqual(doc["emit_kinds"], ["mir", "llvm-ir", "asm", "obj", "dylib"])
        self.assertEqual(doc["coverage_formats"], ["json", "lcov", "summary"])
        self.assertIn("cli_schemas", doc)

    def test_01_emit_mir_llvm_asm_json_o0_and_o2(self):
        src = self.tmp / "math_sample.agni"
        src.write_text(
            "module math_sample;\n"
            "\n"
            "pub fn compute(a: i64, b: i64): i64 {\n"
            "    let sum = a + b;\n"
            "    return sum * 2;\n"
            "}\n"
            "\n"
            "export C fn entry(a: i64, b: i64): i64 {\n"
            "    return compute(a, b);\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    let v = entry(10, 11);\n"
            "    return (v - 42) as i32;\n"
            "}\n",
            encoding="utf-8",
        )
        for opt in ("0", "2"):
            res = run_agni(
                ["check", str(src), "--emit=mir,llvm-ir,asm", f"--opt-level={opt}", "--format", "json"],
                cwd=self.tmp,
            )
            self.assertEqual(res.returncode, 0, f"O{opt} failed: {res.stderr}\n{res.stdout}")
            doc = json.loads(res.stdout)
            self.assertEqual(doc["opt_level"], int(opt))
            artifacts = {a["kind"]: a["blocks"] for a in doc["artifacts"]}
            self.assertEqual(set(artifacts.keys()), {"mir", "llvm-ir", "asm"})
            for kind, blocks in artifacts.items():
                self.assertGreater(len(blocks), 0, f"O{opt} {kind} empty blocks")
                mapped_lines = {
                    b["line"]
                    for b in blocks
                    if b.get("line", 0) > 0 and "math_sample.agni" in b.get("file", "")
                }
                self.assertTrue(
                    mapped_lines & {3, 4, 5, 8, 9, 12, 13, 14}, f"O{opt} {kind} bad line map: {blocks[:10]}"
                )

        # --emit=obj --emit-dir
        emit_dir = self.tmp / "emitted"
        res_obj = run_agni(["build", str(src), "--emit=obj", "--emit-dir", str(emit_dir)], cwd=self.tmp)
        self.assertEqual(res_obj.returncode, 0, res_obj.stderr)
        objs = list(emit_dir.glob("*.obj")) + list(emit_dir.glob("*.o"))
        self.assertGreater(len(objs), 0, f"no obj emitted in {list(emit_dir.iterdir())}")

        # --emit=dylib --hot-reload
        dll_src = self.tmp / "reload_mod.agni"
        dll_src.write_text(
            "module reload_mod;\n"
            "export C fn add_one(x: c_int): c_int {\n"
            "    return x + 1;\n"
            "}\n",
            encoding="utf-8",
        )
        dll_out = self.tmp / ("reload_mod.dll" if sys.platform == "win32" else "libreload_mod.so")
        res_hr = run_agni(["build", str(dll_src), "--emit=dylib", "--hot-reload", "-o", str(dll_out)], cwd=self.tmp)
        self.assertEqual(res_hr.returncode, 0, res_hr.stderr)
        self.assertTrue(dll_out.is_file(), f"dylib missing at {dll_out}")
        sidecar = dll_out.with_suffix(".hotreload.json")
        self.assertTrue(sidecar.is_file(), f"hotreload sidecar missing: {list(self.tmp.iterdir())}")
        meta = json.loads(sidecar.read_text(encoding="utf-8"))
        self.assertIn("add_one", meta.get("exports", []))

    def test_02_test_coverage_and_json_results(self):
        pkg = self.tmp / "cov_pkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "agni.toml").write_text(
            '[package]\nname = "cov_pkg"\nversion = "0.1.0"\n',
            encoding="utf-8",
        )
        (pkg / "src" / "main.agni").write_text(
            "module main;\n"
            "\n"
            "fn classify(x: i64): i64 {\n"
            "    if (x > 0) {\n"
            "        return x + 1;\n"
            "    } else {\n"
            "        return -1;\n"
            "    }\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    return 0;\n"
            "}\n"
            "\n"
            'test "positive" {\n'
            "    let r = classify(5);\n"
            '    assert(r == 6, "positive branch");\n'
            "}\n",
            encoding="utf-8",
        )
        # 1. Structured JSON test results
        res_json = run_agni(["test", "--format", "json"], cwd=pkg)
        self.assertEqual(res_json.returncode, 0, f"{res_json.stderr}\n{res_json.stdout}")
        tdoc = json.loads(res_json.stdout)
        self.assertEqual(tdoc["summary"]["passed"], 1, tdoc)
        self.assertEqual(tdoc["summary"]["failed"], 0, tdoc)
        self.assertEqual(len(tdoc["results"]), 1, tdoc)
        self.assertEqual(tdoc["results"][0]["status"], "passed", tdoc)
        self.assertIsNone(tdoc["results"][0]["panic"], tdoc)

        # 2. Real source-based line + branch coverage JSON
        res_cov = run_agni(["test", "--coverage", "--format", "json"], cwd=pkg)
        self.assertEqual(res_cov.returncode, 0, f"{res_cov.stderr}\n{res_cov.stdout}")
        cdoc = json.loads(res_cov.stdout)
        self.assertGreater(cdoc["total_line_pct"], 0.0, cdoc)
        self.assertGreater(cdoc["total_branch_pct"], 0.0, cdoc)
        self.assertLess(cdoc["total_branch_pct"], 100.0, f"expected partial branch coverage: {cdoc}")
        self.assertGreater(len(cdoc["files"]), 0, cdoc)
        main_cov = cdoc["files"][0]
        by_line = {entry["line"]: entry for entry in main_cov["lines"]}
        self.assertGreater(by_line.get(5, {}).get("hits", 0), 0, by_line)
        self.assertEqual(by_line.get(7, {}).get("hits", -1), 0, by_line)

        # 3. LCOV output file
        lcov_path = self.tmp / "coverage.lcov"
        res_lcov = run_agni(
            ["test", "--coverage", "--coverage-format", "lcov", "--coverage-out", str(lcov_path)],
            cwd=pkg,
        )
        self.assertEqual(res_lcov.returncode, 0, res_lcov.stderr)
        lcov_text = lcov_path.read_text(encoding="utf-8")
        self.assertIn("SF:", lcov_text)
        self.assertIn("DA:", lcov_text)
        self.assertIn("end_of_record", lcov_text)

        # 4. --affected --coverage
        res_aff = run_agni(["test", "--affected", "--coverage", "--format", "json"], cwd=pkg)
        self.assertEqual(res_aff.returncode, 0, f"{res_aff.stderr}\n{res_aff.stdout}")
        adoc_cov = json.loads(res_aff.stdout)
        self.assertIn("files", adoc_cov)

        # 5. Failing panicking test -> structured panic object in agni test --format json
        (pkg / "src" / "main.agni").write_text(
            (pkg / "src" / "main.agni").read_text(encoding="utf-8")
            + '\ntest "fails_panic" {\n    assert(false, "expected_boom");\n}\n',
            encoding="utf-8",
        )
        res_fail = run_agni(["test", "--format", "json"], cwd=pkg)
        self.assertNotEqual(res_fail.returncode, 0)
        fdoc = json.loads(res_fail.stdout)
        self.assertEqual(fdoc["summary"]["passed"], 1, fdoc)
        self.assertEqual(fdoc["summary"]["failed"], 1, fdoc)
        failed = [r for r in fdoc["results"] if r["status"] == "failed"]
        self.assertEqual(len(failed), 1, fdoc)
        self.assertIsNotNone(failed[0]["panic"], failed[0])
        self.assertGreater(failed[0]["panic"]["line"], 0, failed[0]["panic"])

    def test_03_inspect_symbol_layout_ownership(self):
        src = self.tmp / "inspect_sample.agni"
        base_code = (
            "module inspect_sample;\n"
            "\n"
            "/// Padded inner struct\n"
            "pub struct Inner: Copy {\n"
            "    pub tag: u8;\n"
            "    pub value: i64;\n"
            "}\n"
            "\n"
            "pub struct Pair<A, B> {\n"
            "    pub first: A;\n"
            "    pub second: B;\n"
            "}\n"
            "\n"
            "pub struct Outer {\n"
            "    pub flag: u8;\n"
            "    pub inner: Inner;\n"
            "    pub pair: Pair<u8, i64>;\n"
            "}\n"
            "\n"
            "pub enum Status {\n"
            "    Ok { val: i64 },\n"
            "    Err { code: u8 },\n"
            "}\n"
            "\n"
            "pub struct Handle {\n"
            "    pub id: i64;\n"
            "}\n"
            "drop fn Handle(self: &mut Handle) {}\n"
            "\n"
            "fn consume(h: Handle): i64 {\n"
            "    return h.id;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    var h = Handle { id: 7 };\n"
            "    let r = &h;\n"
            "    let v = r.id;\n"
            "    let m = &mut h;\n"
            "    m.id = v + 1;\n"
            "    let _out = consume(move h);\n"
            "    return 0;\n"
            "}\n"
        )
        src.write_text(base_code, encoding="utf-8")

        # 1. agni inspect --layout
        lay = run_agni(["inspect", "--layout", str(src), "--format", "json"], cwd=self.tmp)
        self.assertEqual(lay.returncode, 0, f"{lay.stderr}\n{lay.stdout}")
        ldoc = json.loads(lay.stdout)
        self.assertTrue(ldoc.get("target_triple"))
        by_name = {t["name"].split(".")[-1]: t for t in ldoc["types"]}
        self.assertIn("Pair<u8, i64>", by_name, by_name.keys())
        outer_fields = {f["name"]: f for f in by_name["Outer"]["fields"]}
        inner_fields = {f["name"]: f for f in by_name["Inner"]["fields"]}
        pair_fields = {f["name"]: f for f in by_name["Pair<u8, i64>"]["fields"]}
        self.assertEqual(inner_fields["value"]["padding_before"], inner_fields["value"]["offset"] - 1)
        self.assertIsNotNone(by_name["Status"]["discriminant"])

        # 2. Verify compiler + runtime size_of / offset_of match inspect --layout 100% identically
        verify_src = self.tmp / "verify_layout.agni"
        verify_src.write_text(
            base_code.replace(
                "    return 0;\n",
                f"    static_assert(size_of<Outer>() == {by_name['Outer']['size']}, \"Outer size\");\n"
                f"    static_assert(offset_of<Outer>(.inner) == {outer_fields['inner']['offset']}, \"Outer.inner\");\n"
                f"    static_assert(offset_of<Outer>(.pair) == {outer_fields['pair']['offset']}, \"Outer.pair\");\n"
                f"    static_assert(size_of<Inner>() == {by_name['Inner']['size']}, \"Inner size\");\n"
                f"    static_assert(offset_of<Inner>(.value) == {inner_fields['value']['offset']}, \"Inner.value\");\n"
                f"    static_assert(size_of<Pair<u8, i64>>() == {by_name['Pair<u8, i64>']['size']}, \"Pair size\");\n"
                f"    static_assert(offset_of<Pair<u8, i64>>(.second) == {pair_fields['second']['offset']}, \"Pair.second\");\n"
                f"    static_assert(size_of<Status>() == {by_name['Status']['size']}, \"Status size\");\n"
                f"    assert(size_of<Outer>() == {by_name['Outer']['size']}, \"rt Outer size\");\n"
                f"    assert(offset_of<Outer>(.pair) == {outer_fields['pair']['offset']}, \"rt Outer.pair\");\n"
                "    return 0;\n",
            ),
            encoding="utf-8",
        )
        exe = self.tmp / ("layout_probe.exe" if sys.platform == "win32" else "layout_probe")
        bld = run_agni(["build", str(verify_src), "-o", str(exe)], cwd=self.tmp)
        self.assertEqual(bld.returncode, 0, bld.stderr)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, run.stderr)

        # 3. agni inspect file:line:col (line 4: pub struct Inner: Copy, line 25: pub struct Handle)
        sym = run_agni(["inspect", f"{src}:4:12", "--format", "json"], cwd=self.tmp)
        self.assertEqual(sym.returncode, 0, f"{sym.stderr}\n{sym.stdout}")
        sdoc = json.loads(sym.stdout)
        self.assertEqual(sdoc["kind"], "struct")
        self.assertEqual(sdoc["visibility"], "pub")
        self.assertTrue(sdoc["is_copy"])
        self.assertIn("Padded inner struct", sdoc.get("doc") or "")

        sym_move = run_agni(["inspect", f"{src}:25:12", "--format", "json"], cwd=self.tmp)
        self.assertEqual(sym_move.returncode, 0, f"{sym_move.stderr}\n{sym_move.stdout}")
        self.assertFalse(json.loads(sym_move.stdout)["is_copy"])

        # 4. agni inspect --ownership
        own = run_agni(["inspect", "--ownership", str(src), "--format", "json"], cwd=self.tmp)
        self.assertEqual(own.returncode, 0, f"{own.stderr}\n{own.stdout}")
        odoc = json.loads(own.stdout)
        kinds = {e["kind"] for e in odoc["events"]}
        self.assertTrue({"shared_borrow", "mut_borrow", "move"} <= kinds, odoc["events"])

    def test_04_check_include_fixes_compiles_cleanly(self):
        src = self.tmp / "fix_e0205.agni"
        src.write_text(
            "module fix_e0205;\n"
            "struct Res { id: i64; }\n"
            "drop fn Res(self: &mut Res) {}\n"
            "fn take(r: Res): i64 { return r.id; }\n"
            "fn main(): i32 {\n"
            "    let r = Res { id: 1 };\n"
            "    let _v = take(r);\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        chk = run_agni(["check", str(src), "--format", "json", "--include-fixes"], cwd=self.tmp)
        self.assertNotEqual(chk.returncode, 0)
        doc = json.loads(chk.stdout)
        e0205 = [d for d in doc["diagnostics"] if d["code"] == "E0205"]
        self.assertGreater(len(e0205), 0, doc)
        edits = e0205[0].get("edits", [])
        self.assertGreater(len(edits), 0, e0205[0])
        apply_byte_edits(src, [e for e in edits if e["applicability"] == "machine-applicable"])
        chk2 = run_agni(["check", str(src)], cwd=self.tmp)
        self.assertEqual(chk2.returncode, 0, f"fixed file failed check:\n{src.read_text()}\n{chk2.stderr}")

    def test_05_audit_orphans_and_context_slice(self):
        pkg = self.tmp / "audit_pkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "dep_unused" / "src").mkdir(parents=True)
        (pkg / "dep_unused" / "agni.toml").write_text(
            '[package]\nname = "dep_unused"\nversion = "0.1.0"\n[lib]\n',
            encoding="utf-8",
        )
        (pkg / "dep_unused" / "src" / "lib.agni").write_text(
            "module dep_unused;\npub fn noop(): i32 { return 0; }\n", encoding="utf-8"
        )
        (pkg / "agni.toml").write_text(
            '[package]\nname = "audit_pkg"\nversion = "0.1.0"\n\n'
            '[dependencies]\ndep_unused = { path = "dep_unused" }\n',
            encoding="utf-8",
        )
        (pkg / "src" / "main.agni").write_text(
            "module main;\n"
            "\n"
            "pub struct EventState {\n"
            "    pub pending: bool;\n"
            "    pub count: i64;\n"
            "}\n"
            "\n"
            "pub fn dead_helper(): i64 {\n"
            "    return 99;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    var s = EventState { pending: true, count: 1 };\n"
            "    s.pending = false;\n"
            "    return (s.count - 1) as i32;\n"
            "}\n",
            encoding="utf-8",
        )
        aud = run_agni(["audit", "--orphans", "--format", "json"], cwd=pkg)
        self.assertEqual(aud.returncode, 0, f"{aud.stderr}\n{aud.stdout}")
        adoc = json.loads(aud.stdout)
        unreachable_syms = {u["symbol"] for u in adoc["unreachable_pub"]}
        self.assertIn("dead_helper", unreachable_syms, adoc)
        anomalies = {(a["struct"], a["field"]): a["kind"] for a in adoc["field_anomalies"]}
        self.assertEqual(anomalies.get(("EventState", "pending")), "write_only", adoc)
        unused_deps = {d["dependency"] for d in adoc["unused_dependencies"]}
        self.assertIn("dep_unused", unused_deps, adoc)

        # Context slice with strict token budget
        ctx = run_agni(
            ["context", "--for", f"{pkg / 'src' / 'main.agni'}:13", "--tokens", "300", "--format", "json"],
            cwd=pkg,
        )
        self.assertEqual(ctx.returncode, 0, f"{ctx.stderr}\n{ctx.stdout}")
        cdoc = json.loads(ctx.stdout)
        self.assertLessEqual(cdoc["estimated_tokens"], 300, cdoc)
        self.assertEqual(cdoc["enclosing"]["name"], "main")
        self.assertTrue(cdoc["verification_command"])

        ctx_md = run_agni(
            ["context", "--for", f"{pkg / 'src' / 'main.agni'}:13", "--tokens", "300", "--format", "markdown"],
            cwd=pkg,
        )
        self.assertEqual(ctx_md.returncode, 0, ctx_md.stderr)
        self.assertIn("main", ctx_md.stdout)

    def test_06_lsp_enterprise_endpoints(self):
        src = self.tmp / "lsp_sample.agni"
        text = (
            "module lsp_sample;\n"
            "pub interface Greeter {\n"
            "    fn greet(): i64;\n"
            "}\n"
            "pub struct Bot: Greeter {\n"
            "    pub pad: u8;\n"
            "    pub id: i64;\n"
            "}\n"
            "fn Bot.greet(): i64 {\n"
            "    return self.id;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let b = Bot { pad: 1, id: 42 };\n"
            "    let x = b.greet();\n"
            "    return (x - 42) as i32;\n"
            "}\n"
        )
        src.write_text(text, encoding="utf-8")
        uri = src.as_uri()
        proc = subprocess.Popen(
            [str(AGNI_BIN), "lsp", "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            def send(msg):
                proc.stdin.write(lsp_frame(msg))
                proc.stdin.flush()

            def recv_id(req_id):
                while True:
                    m = read_lsp_message(proc.stdout)
                    self.assertIsNotNone(m, "LSP closed unexpectedly")
                    if m.get("id") == req_id:
                        return m

            send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"rootUri": self.tmp.as_uri(), "capabilities": {}}})
            init = recv_id(1)
            caps = init["result"]["capabilities"]
            self.assertTrue(caps.get("callHierarchyProvider"))
            self.assertTrue(caps.get("typeHierarchyProvider"))
            self.assertTrue(caps.get("codeLensProvider"))
            self.assertIn("agni.safeStructReorder", caps["executeCommandProvider"]["commands"])
            send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
            send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {"uri": uri, "languageId": "agni", "version": 1, "text": text}}})

            # Type hierarchy on Greeter (line 1, col 15)
            send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/prepareTypeHierarchy", "params": {"textDocument": {"uri": uri}, "position": {"line": 1, "character": 15}}})
            th = recv_id(2)["result"]
            self.assertTrue(th, "prepareTypeHierarchy empty")
            send({"jsonrpc": "2.0", "id": 3, "method": "typeHierarchy/subtypes", "params": {"item": th[0]}})
            subs = recv_id(3)["result"]
            self.assertTrue(any(s["name"] == "Bot" for s in subs), subs)

            # CodeLens
            send({"jsonrpc": "2.0", "id": 4, "method": "textDocument/codeLens", "params": {"textDocument": {"uri": uri}}})
            lenses = recv_id(4)["result"]
            self.assertGreater(len(lenses), 0, "codeLens empty")

            # Safe struct reorder via executeCommand (line 4: pub struct Bot)
            send({"jsonrpc": "2.0", "id": 5, "method": "workspace/executeCommand", "params": {"command": "agni.safeStructReorder", "arguments": [{"uri": uri, "line": 4, "character": 12}]}})
            reorder = recv_id(5)["result"]
            self.assertIsNotNone(reorder)

            send({"jsonrpc": "2.0", "id": 6, "method": "shutdown", "params": None})
            recv_id(6)
            send({"jsonrpc": "2.0", "method": "exit", "params": None})
        finally:
            proc.terminate()
            proc.wait(timeout=10)

    def test_07_debug_probe_and_flight_recorder(self):
        # 1. Flight recorder on panicking dev binary
        panic_src = self.tmp / "boom.agni"
        panic_src.write_text(
            "module boom;\n"
            "fn trigger_boom(): i32 {\n"
            '    assert(false, "boom_test");\n'
            "    return 0;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    return trigger_boom();\n"
            "}\n",
            encoding="utf-8",
        )
        panic_exe = self.tmp / ("boom.exe" if sys.platform == "win32" else "boom")
        bld = run_agni(["build", str(panic_src), "--debug=full", "-o", str(panic_exe)], cwd=self.tmp)
        self.assertEqual(bld.returncode, 0, bld.stderr)
        fr_dir = self.tmp / "flight_rec"
        env = os.environ.copy()
        env["AGNI_FLIGHT_RECORDER"] = str(fr_dir)
        run = subprocess.run([str(panic_exe)], env=env, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(run.returncode, 0)
        crashes = list(fr_dir.glob("*.crash.json"))
        self.assertGreater(len(crashes), 0, f"no .crash.json written in {fr_dir}")
        crash_doc = json.loads(crashes[0].read_text(encoding="utf-8"))
        self.assertGreater(len(crash_doc.get("frames", [])), 0, crash_doc)
        self.assertGreater(len(crash_doc.get("threads", [])), 0, crash_doc)

        # 2. One-shot debug-probe with zero leaked child processes
        dbg_src = self.tmp / "probe_target.agni"
        dbg_src.write_text(
            "module probe_target;\n"
            "fn main(): i32 {\n"
            "    let x: i64 = 41;\n"
            "    let y: i64 = x + 1;\n"
            "    return (y - 42) as i32;\n"
            "}\n",
            encoding="utf-8",
        )
        before_pids = list_pids_by_name("lldb-dap.exe")
        prb = run_agni(
            [
                "debug-probe",
                str(dbg_src),
                "--break",
                f"{dbg_src}:5",
                "--eval",
                "y",
                "--regs",
                "--stack",
                "--timeout-ms",
                "20000",
                "--format",
                "json",
            ],
            cwd=self.tmp,
        )
        after_pids = list_pids_by_name("lldb-dap.exe")
        self.assertEqual(after_pids - before_pids, set(), f"leaked lldb-dap.exe PIDs: {after_pids - before_pids}")
        self.assertEqual(prb.returncode, 0, f"{prb.stderr}\n{prb.stdout}")
        pdoc = json.loads(prb.stdout)
        self.assertEqual(pdoc["stop_reason"], "breakpoint", pdoc)
        self.assertGreater(len(pdoc.get("stack", [])), 0, pdoc)
        self.assertGreater(len(pdoc.get("registers", [])), 0, pdoc)
        self.assertTrue(any(e["expr"] == "y" and "42" in str(e.get("value", "")) for e in pdoc.get("eval", [])), pdoc)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(TestIdeAgenticDiagnostics)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)

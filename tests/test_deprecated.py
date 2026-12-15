"""Tests for @deprecated annotation, W0937 compiler warnings, suppression, and LSP Deprecated tag."""

import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import unittest
from urllib.parse import quote


ROOT = Path(__file__).resolve().parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _resolve_tools():
    agnic = None
    agni = None
    for idx in range(len(sys.argv) - 1, 0, -1):
        arg = sys.argv[idx]
        if arg.startswith("-"):
            continue
        p = Path(arg)
        if p.name.startswith("agnic") and p.is_file():
            agnic = p.resolve()
            sys.argv.pop(idx)
        elif p.name.startswith("agni") and p.is_file():
            agni = p.resolve()
            sys.argv.pop(idx)
        elif p.is_dir():
            sys.argv.pop(idx)
    if agnic is None:
        for rel in (f"build-release/agnic{EXE}", f"build/agnic{EXE}"):
            p = ROOT / rel
            if p.is_file():
                agnic = p
                break
    if agni is None and agnic is not None:
        sib = agnic.parent / f"agni{EXE}"
        if sib.is_file():
            agni = sib
    if agnic is None or agni is None:
        raise RuntimeError("agnic/agni executables not found")
    return agnic, agni


COMPILER, TOOL = _resolve_tools()


def _file_uri(path: Path) -> str:
    text = path.resolve().as_posix()
    return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


def _env(tmp: Path) -> dict:
    env = os.environ.copy()
    env["AGNI_DAEMON"] = "off"
    env["AGNI_STD_CACHE"] = str(tmp / "std-cache")
    return env


def _check_json(src: Path, tmp: Path, extra_args=()):
    proc = subprocess.run(
        [str(COMPILER), "check", str(src), "--format", "json", *extra_args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        env=_env(tmp),
        timeout=60,
    )
    data = json.loads(proc.stdout)
    return proc, data


class _LspClient:
    def __init__(self, cwd: Path, env: dict):
        self.proc = subprocess.Popen(
            [str(TOOL), "lsp", "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=cwd,
            env=env,
        )
        self.inbox = queue.Queue()
        self.next_id = 0
        threading.Thread(target=self._read_loop, daemon=True).start()

    def _read_loop(self):
        stream = self.proc.stdout
        try:
            while True:
                length = None
                while True:
                    line = stream.readline()
                    if not line:
                        self.inbox.put(None)
                        return
                    if line == b"\r\n":
                        break
                    name, _, val = line.decode().partition(":")
                    if name.lower() == "content-length":
                        length = int(val)
                body = stream.read(length)
                self.inbox.put(json.loads(body))
        except Exception:
            self.inbox.put(None)

    def send(self, msg: dict):
        body = json.dumps(msg).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def request(self, method: str, params: dict) -> dict:
        self.next_id += 1
        rid = self.next_id
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        while True:
            msg = self.inbox.get(timeout=30)
            if msg is None:
                raise AssertionError(f"LSP exited waiting for {method}")
            if msg.get("id") == rid:
                return msg

    def notify(self, method: str, params: dict):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait_diagnostics(self, uri: str) -> list:
        while True:
            msg = self.inbox.get(timeout=30)
            if msg is None:
                raise AssertionError("LSP exited waiting for publishDiagnostics")
            if msg.get("method") == "textDocument/publishDiagnostics":
                params = msg.get("params", {})
                if params.get("uri") == uri:
                    return params.get("diagnostics", [])

    def close(self):
        try:
            self.request("shutdown", {})
            self.notify("exit", {})
        except Exception:
            pass
        try:
            self.proc.wait(timeout=10)
        finally:
            for s in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
                if s is not None:
                    try:
                        s.close()
                    except Exception:
                        pass


class DeprecatedTests(unittest.TestCase):
    def test_all_forms_and_lint_default(self):
        with tempfile.TemporaryDirectory(prefix="agni-dep-forms-") as td:
            tmp = Path(td)
            src = tmp / "forms.agni"
            src.write_text(
                "module main;\n"
                "@deprecated\n"
                "fn old_bare(): i32 { return 1; }\n"
                "@deprecated(\"use new_pos\")\n"
                "fn old_pos(): i32 { return 2; }\n"
                "@deprecated(since = \"0.5.0\")\n"
                "fn old_since(): i32 { return 3; }\n"
                "@deprecated(note = \"use new_note\")\n"
                "fn old_note(): i32 { return 4; }\n"
                "@deprecated(since = \"0.5.0\", note = \"use new_both\")\n"
                "fn old_both(): i32 { return 5; }\n"
                "@deprecated(note = \"use reversed\", since = \"0.6.0\")\n"
                "fn old_rev(): i32 { return 6; }\n"
                "@lint::deprecated(since = \"0.4.0\", note = \"namespaced\")\n"
                "fn old_ns(): i32 { return 7; }\n"
                "\n"
                "fn main(): i32 {\n"
                "    let a = old_bare();\n"
                "    let b = old_pos();\n"
                "    let c = old_since();\n"
                "    let d = old_note();\n"
                "    let e = old_both();\n"
                "    let f = old_rev();\n"
                "    let g = old_ns();\n"
                "    return a + b + c + d + e + f + g - 28;\n"
                "}\n",
                encoding="utf-8",
            )
            proc, data = _check_json(src, tmp)
            self.assertEqual(proc.returncode, 0, data)
            warns = [d for d in data["diagnostics"] if d["code"] == "W0937"]
            msgs = [d["message"] for d in warns]
            self.assertEqual(len(warns), 7, msgs)
            self.assertIn("'old_bare' is deprecated", msgs)
            self.assertIn("'old_pos' is deprecated: use new_pos", msgs)
            self.assertIn("'old_since' is deprecated (since 0.5.0)", msgs)
            self.assertIn("'old_note' is deprecated: use new_note", msgs)
            self.assertIn("'old_both' is deprecated (since 0.5.0): use new_both", msgs)
            self.assertIn("'old_rev' is deprecated (since 0.6.0): use reversed", msgs)
            self.assertIn("'old_ns' is deprecated (since 0.4.0): namespaced", msgs)
            for w in warns:
                self.assertEqual(w["severity"], "warning")

            # Also verify --lint keeps W0937 and --deny-warnings rejects it.
            proc_lint, data_lint = _check_json(src, tmp, ["--lint"])
            self.assertEqual(proc_lint.returncode, 0)
            self.assertEqual(
                len([d for d in data_lint["diagnostics"] if d["code"] == "W0937"]), 7
            )
            proc_deny, _ = _check_json(src, tmp, ["--deny-warnings"])
            self.assertNotEqual(proc_deny.returncode, 0)

            # Verify `agnic build` emits W0937 warnings during normal build.
            exe_out = tmp / f"forms{EXE}"
            build_proc = subprocess.run(
                [str(COMPILER), "build", str(src), "-o", str(exe_out)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=_env(tmp),
                timeout=60,
            )
            self.assertEqual(build_proc.returncode, 0, build_proc.stderr)
            self.assertIn("W0937", build_proc.stderr)

    def test_all_targets(self):
        with tempfile.TemporaryDirectory(prefix="agni-dep-targets-") as td:
            tmp = Path(td)
            src = tmp / "targets.agni"
            src.write_text(
                "module main;\n"
                "\n"
                "@deprecated(\"fn\")\n"
                "fn dep_fn(x: i32): i32 { return x + 1; }\n"
                "\n"
                "@deprecated(\"struct\")\n"
                "struct DepStruct { pub v: i32; }\n"
                "\n"
                "struct Holder {\n"
                "    @deprecated(\"field\")\n"
                "    pub old_f: i32;\n"
                "    pub ok_f: i32;\n"
                "}\n"
                "\n"
                "@deprecated(\"method\")\n"
                "fn Holder.old_m(self: &Holder): i32 { return self.ok_f; }\n"
                "\n"
                "@deprecated(\"enum\")\n"
                "enum DepEnum { A, B }\n"
                "\n"
                "enum Choice {\n"
                "    @deprecated(\"variant\")\n"
                "    OldVar { pub n: i32 },\n"
                "    NewVar,\n"
                "}\n"
                "\n"
                "@deprecated(\"interface\")\n"
                "interface DepIface {\n"
                "    fn ping(self: &Self): i32;\n"
                "}\n"
                "struct ImplBox impl DepIface { pub x: i32; }\n"
                "fn ImplBox.ping(self: &ImplBox): i32 { return self.x; }\n"
                "fn use_iface<T: DepIface>(v: &T): i32 { return v.ping(); }\n"
                "fn use_dyn(v: &DepIface): i32 { return v.ping(); }\n"
                "\n"
                "@deprecated(\"alias\")\n"
                "type DepAlias = i32;\n"
                "\n"
                "@deprecated(\"const\")\n"
                "const DEP_CONST: i32 = 4;\n"
                "\n"
                "@deprecated(\"static\")\n"
                "static DEP_STATIC: i32 = 9;\n"
                "\n"
                "fn main(): i32 {\n"
                "    let f1 = dep_fn(1);\n"
                "    let fp: fn(i32): i32 = dep_fn;\n"
                "    let s: DepStruct = DepStruct { v: 2 };\n"
                "    var h = Holder { old_f: 3, ok_f: 4 };\n"
                "    let rf = h.old_f;\n"
                "    h.old_f = 5;\n"
                "    let rm = h.old_m();\n"
                "    let e: DepEnum = DepEnum.A;\n"
                "    let cv = Choice.OldVar { n: 6 };\n"
                "    var matched: i32 = 0;\n"
                "    match (cv) {\n"
                "        .OldVar { n } => { matched = n; }\n"
                "        .NewVar => {}\n"
                "    }\n"
                "    let ib = ImplBox { x: 7 };\n"
                "    let ui = use_iface(&ib);\n"
                "    let ud = use_dyn(&ib);\n"
                "    let al: DepAlias = 8;\n"
                "    let cc = DEP_CONST;\n"
                "    let arr: i32[DEP_CONST] = [0; 4];\n"
                "    let ss = DEP_STATIC;\n"
                "    match (h) {\n"
                "        { old_f: ov, .. } => { matched += ov; }\n"
                "    }\n"
                "    match (e) {\n"
                "        .A => { matched += 0; }\n"
                "        .B => { matched += 1; }\n"
                "    }\n"
                "    return f1 + fp(1) + s.v + rf + rm + matched + ui + ud + al + cc + arr[0] + ss;\n"
                "}\n",
                encoding="utf-8",
            )
            proc, data = _check_json(src, tmp)
            self.assertEqual(proc.returncode, 0, data)
            warns = [d for d in data["diagnostics"] if d["code"] == "W0937"]
            joined = "\n".join(d["message"] for d in warns)
            for needle in (
                "'dep_fn' is deprecated: fn",
                "'DepStruct' is deprecated: struct",
                "'Holder.old_f' is deprecated: field",
                "'Holder.old_m' is deprecated: method",
                "'DepEnum' is deprecated: enum",
                "'Choice.OldVar' is deprecated: variant",
                "'DepIface' is deprecated: interface",
                "'DepAlias' is deprecated: alias",
                "'DEP_CONST' is deprecated: const",
                "'DEP_STATIC' is deprecated: static",
            ):
                self.assertIn(needle, joined, joined)

    def test_suppression_allow_and_self_body(self):
        with tempfile.TemporaryDirectory(prefix="agni-dep-suppress-") as td:
            tmp = Path(td)
            src = tmp / "suppress.agni"
            src.write_text(
                "module main;\n"
                "@deprecated(since = \"0.5.0\", note = \"use v2\")\n"
                "fn old_rec(n: i32): i32 {\n"
                "    if (n <= 0) { return 0; }\n"
                "    return old_rec(n - 1) + old_helper();\n"
                "}\n"
                "@deprecated(\"helper\")\n"
                "fn old_helper(): i32 { return 1; }\n"
                "\n"
                "@deprecated(\"use NewBox\")\n"
                "struct OldBox { pub x: i32; }\n"
                "fn OldBox.get(self: &OldBox): i32 { return self.x; }\n"
                "\n"
                "@deprecated(\"alias\")\n"
                "type OldBoxAlias = OldBox;\n"
                "\n"
                "fn ok_caller(): i32 {\n"
                "    // agni:allow(W0937)\n"
                "    let a = old_rec(1);\n"
                "    let b = old_helper(); // agni:allow(W0937)\n"
                "    return a + b;\n"
                "}\n"
                "\n"
                "fn still_warns(): i32 {\n"
                "    // agni:allow(W0920)\n"
                "    return old_helper();\n"
                "}\n"
                "\n"
                "fn main(): i32 { return ok_caller() + still_warns() - 3; }\n",
                encoding="utf-8",
            )
            proc, data = _check_json(src, tmp)
            self.assertEqual(proc.returncode, 0, data)
            warns = [d for d in data["diagnostics"] if d["code"] == "W0937"]
            # Only `still_warns` line should warn (wrong allow code W0920).
            self.assertEqual(len(warns), 1, warns)
            self.assertEqual(warns[0]["primary_span"]["start_line"], 26, warns)

    def test_cross_module_generics_and_distinct(self):
        with tempfile.TemporaryDirectory(prefix="agni-dep-xmod-") as td:
            tmp = Path(td)
            lib = tmp / "legacy.agni"
            lib.write_text(
                "module legacy;\n"
                "\n"
                "@deprecated(since = \"0.5.0\", note = \"use new_api\")\n"
                "pub fn old_api(x: i32): i32 { return x; }\n"
                "\n"
                "@deprecated(\"old generic box\")\n"
                "pub struct OldBox<T> { pub val: T; }\n"
                "\n"
                "@deprecated(\"old distinct\")\n"
                "pub distinct OldId: i32;\n"
                "\n"
                "@deprecated(\"old c enum\")\n"
                "pub c enum OldFlags { ZERO = 0, ONE = 1 }\n"
                "\n"
                "@deprecated(\"old const\")\n"
                "pub const OLD_K: i32 = 3;\n"
                "\n"
                "@deprecated(\"old static\")\n"
                "pub static OLD_S: i32 = 5;\n"
                "\n"
                "@deprecated(\"old type\")\n"
                "pub type OldAlias<T> = OldBox<T>;\n",
                encoding="utf-8",
            )
            main = tmp / "main.agni"
            main.write_text(
                "module main;\n"
                "import legacy;\n"
                "\n"
                "fn main(): i32 {\n"
                "    let a = legacy::old_api(1);\n"
                "    let b = legacy::OldBox<i32> { val: 2 };\n"
                "    let id = legacy::OldId.from_repr(3);\n"
                "    let fl = legacy::OldFlags.ONE;\n"
                "    let k = legacy::OLD_K;\n"
                "    let s = legacy::OLD_S;\n"
                "    let al = legacy::OldAlias<i32> { val: 4 };\n"
                "    return a + b.val + (move id).repr() + (move fl).raw() + k + s + al.val - 19;\n"
                "}\n",
                encoding="utf-8",
            )
            proc = subprocess.run(
                [str(COMPILER), "check", str(main), "--module-root", str(tmp), "--format", "json"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=_env(tmp),
                timeout=60,
            )
            data = json.loads(proc.stdout)
            self.assertEqual(proc.returncode, 0, data)
            msgs = "\n".join(d["message"] for d in data["diagnostics"] if d["code"] == "W0937")
            for needle in (
                "'old_api' is deprecated (since 0.5.0): use new_api",
                "'OldBox' is deprecated: old generic box",
                "'OldId' is deprecated: old distinct",
                "'OldFlags' is deprecated: old c enum",
                "'OLD_K' is deprecated: old const",
                "'OLD_S' is deprecated: old static",
                "'OldAlias' is deprecated: old type",
            ):
                self.assertIn(needle, msgs, msgs)

    def test_invalid_deprecated_syntax_errors(self):
        with tempfile.TemporaryDirectory(prefix="agni-dep-err-") as td:
            tmp = Path(td)
            cases = [
                ("bad_int.agni", "module main;\n@deprecated(123)\nfn f() {}\nfn main() {}\n", "E0802"),
                ("bad_key.agni", 'module main;\n@deprecated(reason = "x")\nfn f() {}\nfn main() {}\n', "E0802"),
                ("dup_since.agni", 'module main;\n@deprecated(since = "1", since = "2")\nfn f() {}\nfn main() {}\n', "E0802"),
                ("dup_ann.agni", "module main;\n@deprecated\n@deprecated\nfn f() {}\nfn main() {}\n", "E0803"),
                ("bad_target.agni", 'module main;\n@deprecated\ntest "t" { assert(true); }\nfn main() {}\n', "E0801"),
            ]
            for fname, text, code in cases:
                p = tmp / fname
                p.write_text(text, encoding="utf-8")
                proc, data = _check_json(p, tmp)
                self.assertNotEqual(proc.returncode, 0, fname)
                codes = [d["code"] for d in data.get("diagnostics", [])]
                self.assertIn(code, codes, (fname, data))

    def test_lsp_deprecated_tag(self):
        with tempfile.TemporaryDirectory(prefix="agni-dep-lsp-") as td:
            tmp = Path(td)
            src = tmp / "lsp_dep.agni"
            text = (
                "module main;\n"
                "@deprecated(since = \"0.5.0\", note = \"use new_fn\")\n"
                "fn old_fn(): i32 { return 1; }\n"
                "fn main(): i32 {\n"
                "    let a = old_fn();\n"
                "    // agni:allow(W0937)\n"
                "    let b = old_fn();\n"
                "    return a + b - 2;\n"
                "}\n"
            )
            src.write_text(text, encoding="utf-8")
            uri = _file_uri(src)
            client = _LspClient(tmp, _env(tmp))
            try:
                init = client.request(
                    "initialize",
                    {
                        "processId": None,
                        "rootUri": _file_uri(tmp),
                        "capabilities": {
                            "textDocument": {
                                "diagnostic": {"tagSupport": {"valueSet": [1, 2]}},
                                "publishDiagnostics": {"codeDescriptionSupport": True},
                            }
                        },
                    },
                )
                self.assertIn("result", init)
                client.notify("initialized", {})
                client.notify(
                    "textDocument/didOpen",
                    {"textDocument": {"uri": uri, "languageId": "agni", "version": 1, "text": text}},
                )
                diags = client.wait_diagnostics(uri)
                dep_diags = [d for d in diags if d.get("code") == "W0937"]
                self.assertEqual(len(dep_diags), 1, diags)
                d = dep_diags[0]
                self.assertEqual(d["severity"], 2)
                self.assertEqual(d["tags"], [2])
                self.assertEqual(d["range"]["start"]["line"], 4)
                self.assertIn("since 0.5.0", d["message"])
                self.assertIn("use new_fn", d["message"])
            finally:
                client.close()


if __name__ == "__main__":
    unittest.main()

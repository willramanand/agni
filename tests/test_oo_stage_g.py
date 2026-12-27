"""Stage G tooling, cache, equivalence, scaling, and recovery tests (M02-M06, V12, S01-S09)."""
import json
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from urllib.parse import quote, unquote, urlparse

AGNI_EXE = Path(sys.argv[1]).resolve()
WORK_ROOT = Path(sys.argv[2]).resolve()
WORK_ROOT.mkdir(parents=True, exist_ok=True)
REPO_ROOT = Path(__file__).resolve().parents[1]
FIXTURES_DIR = REPO_ROOT / "tests" / "fixtures" / "oo_baseline"
EXAMPLES_DIR = REPO_ROOT / "examples"
DEFAULT_BASELINE_EXE = Path(
    r"C:\Users\willr\.gemini\antigravity\brain\6dd0d95e-2dad-4b1c-9aa5-f2f582fa65c6\scratch\baseline-bin\agni-baseline.exe"
)
BASELINE_EXE = Path(os.environ.get("AGNI_BASELINE_EXE", str(DEFAULT_BASELINE_EXE))).resolve()

TIMEOUT = 30
ENV_BASE = {
    "AGNI_DAEMON": "off",
    "AGNI_COLOR": "never",
    "AGNI_DIAGNOSTIC_STYLE": "plain",
    "AGNI_STD_CACHE": "off",
}

# ---------------------------------------------------------------------------
# Verbatim Edition 3 corpus snippets (§1.2, §4.6, §5.10)
# ---------------------------------------------------------------------------
LIVING_S12_SRC = """// §1.2 examples::living
module examples::living;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Player: Living(health) {
    health: Health;
}
fn Player::spawn(): Player {
    return Player { health: .create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var player = Player::spawn();
    if (!player.is_alive() || player.remaining() != 100) { return 1; }
    strike<Player>(&mut player, 35);
    if (player.remaining() != 65) { return 2; }
    mend(&mut player, 20);
    if (player.remaining() != 85) { return 3; }
    strike<Player>(&mut player, 200);
    if (player.is_alive() || player.remaining() != 0) { return 4; }
    return 0;
}
"""

WRAPPERS_S46_SRC = """// §4.6 examples::wrappers
module examples::wrappers;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Door: Damageable(health) {
    health: Health;
}
struct SealedDoor: Damageable(health) {
    health: Health;
    sealed: bool;
}
mut fn SealedDoor.take_damage(amount: i32) {
    if (!self.sealed) {
        self.health.take_damage(amount);
    }
}
struct Werewolf: Living(health) {
    health: Health;
}
fn Werewolf::spawn(): Werewolf {
    return Werewolf { health: .create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var door = Door { health: .create(80) };
    var sealed = SealedDoor { health: .create(80), sealed: true };
    var wolf = Werewolf::spawn();

    strike<Door>(&mut door, 25);
    if (door.remaining() != 55) { return 1; }

    strike<SealedDoor>(&mut sealed, 40);
    if (sealed.remaining() != 80) { return 2; }
    sealed.sealed = false;
    strike<SealedDoor>(&mut sealed, 40);
    if (sealed.remaining() != 40) { return 3; }

    strike<Werewolf>(&mut wolf, 60);
    if (wolf.remaining() != 40) { return 4; }
    mend(&mut wolf, 15);
    if (wolf.remaining() != 55 || !wolf.is_alive()) { return 5; }
    return 0;
}
"""

IN_RANGE_S510_SRC = """// §5.10 parameter defaults
module examples::defaults;

const MAX_SCORE: i32 = 100;

/// Checks whether `value` lies within `[low, high]`.
fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}

fn main(): i32 {
    if (!in_range(75)) { return 1; }
    if (!in_range(50, 10)) { return 2; }
    if (in_range(120, 0, 100)) { return 3; }
    return 0;
}
"""


# ---------------------------------------------------------------------------
# Process & LSP helpers (JSON-RPC framing matching tests/test_lsp.py)
# ---------------------------------------------------------------------------
def run_cmd(exe, *args, cwd=None, env=None, expected=0, input_data=None, timeout=TIMEOUT):
    merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
    merged.update(ENV_BASE)
    if env:
        merged.update(env)
    text_mode = not isinstance(input_data, (bytes, bytearray))
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        input=input_data,
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=text_mode,
        timeout=timeout,
    )
    if expected is not None and proc.returncode != expected:
        out = proc.stdout if text_mode else proc.stdout.decode(errors="replace")
        err = proc.stderr if text_mode else proc.stderr.decode(errors="replace")
        raise AssertionError(
            f"{Path(exe).name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected}):\nSTDOUT:\n{out}\nSTDERR:\n{err}"
        )
    return proc


def uri(path):
    text = Path(path).resolve().as_posix()
    return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


def uri_key(value):
    path = unquote(urlparse(value).path)
    if os.name == "nt" and len(path) > 2 and path[0] == "/" and path[2] == ":":
        path = path[1:]
    return os.path.normcase(os.path.normpath(path))


def frame(message):
    body = json.dumps(message).encode("utf-8") if not isinstance(message, bytes) else message
    return (b"Content-Length: %d\r\n\r\n" % len(body)) + body


def position(text, offset, utf8=False):
    before = text[:offset]
    line = before.count("\n")
    start = before.rfind("\n") + 1
    prefix = before[start:]
    units = len(prefix.encode("utf-8")) if utf8 else len(prefix.encode("utf-16-le")) // 2
    return {"line": line, "character": units}


def offset_of(text, pos, utf8=False):
    lines = text.splitlines(keepends=True)
    line_idx = pos["line"]
    char_units = pos["character"]
    base = sum(len(lines[i]) for i in range(min(line_idx, len(lines))))
    line_text = lines[line_idx] if line_idx < len(lines) else ""
    if utf8:
        raw = line_text.encode("utf-8")[:char_units]
        return base + len(raw.decode("utf-8", errors="ignore"))
    consumed = 0
    for idx, ch in enumerate(line_text):
        if consumed >= char_units:
            return base + idx
        consumed += len(ch.encode("utf-16-le")) // 2
    return base + len(line_text)


def pos_at(text, needle, occurrence=0, delta=0):
    start = 0
    found = -1
    for _ in range(occurrence + 1):
        found = text.find(needle, start)
        if found < 0:
            raise AssertionError(f"needle {needle!r} occurrence {occurrence} not found in:\n{text}")
        start = found + 1
    return position(text, found + delta)


def apply_edits_to_text(text, edits, utf8=False):
    spans = []
    for edit in edits:
        r = edit["range"]
        s = offset_of(text, r["start"], utf8=utf8)
        e = offset_of(text, r["end"], utf8=utf8)
        spans.append((s, e, edit["newText"]))
    spans.sort(key=lambda item: (item[0], item[1]), reverse=True)
    out = text
    for s, e, new_text in spans:
        out = out[:s] + new_text + out[e:]
    return out


def apply_workspace_edit(workspace_edit, docs_by_path, utf8=False):
    assert workspace_edit is not None, "expected non-null WorkspaceEdit"
    by_key = {uri_key(uri(p)): Path(p) for p in docs_by_path}
    updated = {Path(p): txt for p, txt in docs_by_path.items()}
    edits_by_path = {}
    if "documentChanges" in workspace_edit and workspace_edit["documentChanges"]:
        for change in workspace_edit["documentChanges"]:
            if "textDocument" not in change:
                continue
            target = by_key.get(uri_key(change["textDocument"]["uri"]))
            if target is not None:
                edits_by_path.setdefault(target, []).extend(change.get("edits", []))
    elif "changes" in workspace_edit and workspace_edit["changes"]:
        for doc_uri, edits in workspace_edit["changes"].items():
            target = by_key.get(uri_key(doc_uri))
            if target is not None:
                edits_by_path.setdefault(target, []).extend(edits)
    for target, edits in edits_by_path.items():
        updated[target] = apply_edits_to_text(updated[target], edits, utf8=utf8)
    return updated


def hover_text(result):
    if not result:
        return ""
    contents = result.get("contents", "")
    if isinstance(contents, str):
        return contents
    if isinstance(contents, dict):
        return contents.get("value", "")
    if isinstance(contents, list):
        parts = []
        for item in contents:
            parts.append(item if isinstance(item, str) else item.get("value", ""))
        return "\n".join(parts)
    return str(contents)


def completion_labels(result):
    if result is None:
        return []
    items = result.get("items", []) if isinstance(result, dict) else result
    return [item.get("label", "") for item in items]


def def_locations(result):
    if not result:
        return []
    if isinstance(result, dict):
        return [result]
    return list(result)


def errors(diag_params):
    return [d for d in diag_params.get("diagnostics", []) if d.get("severity") == 1]


def merged_dict(base, extra):
    out = dict(base)
    for key, value in extra.items():
        out[key] = merged_dict(out[key], value) if isinstance(value, dict) and isinstance(out.get(key), dict) else value
    return out


class LspClient:
    def __init__(self, cwd, env=None, *, tool=None):
        self.log_path = Path(cwd) / "server-stderr.txt"
        self.log = open(self.log_path, "ab")
        proc_env = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
        proc_env.update(ENV_BASE)
        if env:
            proc_env.update(env)
        self.process = subprocess.Popen(
            [str(tool or AGNI_EXE), "lsp", "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=self.log,
            cwd=str(cwd),
            env=proc_env,
        )
        self.inbox = queue.Queue()
        self.seen = []
        self.next_id = 0
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        stream = self.process.stdout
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
                    name, _, value = line.decode("ascii", errors="replace").partition(":")
                    if name.lower() == "content-length":
                        length = int(value.strip())
                if length is None:
                    continue
                body = stream.read(length)
                if not body:
                    self.inbox.put(None)
                    return
                self.inbox.put(json.loads(body))
        except Exception:
            self.inbox.put(None)

    def send(self, *messages):
        self.process.stdin.write(b"".join(frame(m) for m in messages))
        self.process.stdin.flush()

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def request_message(self, method, params):
        self.next_id += 1
        return self.next_id, {"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params}

    def wait(self, predicate, timeout=TIMEOUT):
        for msg in list(self.seen):
            if predicate(msg):
                self.seen.remove(msg)
                return msg
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError("timed out waiting for LSP message")
            try:
                msg = self.inbox.get(timeout=remaining)
            except queue.Empty as exc:
                raise AssertionError("timed out waiting for LSP message") from exc
            if msg is None:
                raise AssertionError("LSP server closed output unexpectedly")
            if predicate(msg):
                return msg
            self.seen.append(msg)

    def response(self, req_id, timeout=TIMEOUT):
        return self.wait(lambda m: m.get("id") == req_id and "method" not in m, timeout=timeout)

    def request(self, method, params, timeout=TIMEOUT):
        req_id, msg = self.request_message(method, params)
        self.send(msg)
        return self.response(req_id, timeout=timeout)

    def result(self, method, params, timeout=TIMEOUT):
        resp = self.request(method, params, timeout=timeout)
        assert "error" not in resp, resp
        return resp["result"]

    def initialize(self, folders=None, options=None, extra=None, document_changes=True):
        caps = {}
        if document_changes:
            caps["workspace"] = {"workspaceEdit": {"documentChanges": True}}
        extra = dict(extra or {})
        params = {
            "processId": None,
            "rootUri": uri(folders[0]) if folders else None,
            "capabilities": merged_dict(caps, extra.pop("capabilities", {})),
            **extra,
        }
        if folders is not None:
            params["workspaceFolders"] = [{"uri": uri(f), "name": Path(f).name} for f in folders]
        if options is not None:
            params["initializationOptions"] = options
        res = self.result("initialize", params)
        self.capabilities = res["capabilities"]
        self.notify("initialized", {})
        return res

    def open(self, path, text, version=1):
        self.notify(
            "textDocument/didOpen",
            {"textDocument": {"uri": uri(path), "languageId": "agni", "version": version, "text": text}},
        )

    def change(self, path, text, version):
        self.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": uri(path), "version": version},
                "contentChanges": [{"text": text}],
            },
        )

    def diagnostics(self, path, version=None, timeout=TIMEOUT):
        key = uri_key(uri(path))

        def match(m):
            if m.get("method") != "textDocument/publishDiagnostics":
                return False
            p = m["params"]
            return uri_key(p["uri"]) == key and (version is None or p.get("version") == version)

        return self.wait(match, timeout=timeout)["params"]

    def alive(self):
        req_id, msg = self.request_message("agni/ping", {})
        self.send(msg)
        resp = self.response(req_id)
        assert resp.get("error", {}).get("code") == -32601, resp

    def stop(self):
        if self.process.poll() is None:
            try:
                self.request("shutdown", None, timeout=10)
                self.notify("exit", None)
            except (OSError, AssertionError):
                pass
        try:
            return self.process.wait(timeout=10)
        finally:
            self.close()

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        for stream in (self.process.stdin, self.process.stdout):
            try:
                stream.close()
            except OSError:
                pass
        self.log.close()


# ---------------------------------------------------------------------------
# Test suite
# ---------------------------------------------------------------------------
class OoStageGTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-g-", dir=str(WORK_ROOT))).resolve()
        self.cache = self.tmp / "cache"
        self.clients = []

    def tearDown(self):
        for client in self.clients:
            if client.process.poll() is None:
                client.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def start_lsp(self, cwd, folders=None):
        client = LspClient(cwd)
        self.clients.append(client)
        client.initialize(folders=folders if folders is not None else [cwd])
        return client

    def write_file(self, rel, text, root=None):
        base = Path(root) if root is not None else self.tmp
        p = base / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
        return p

    def write_project(self, name, files, language="2026", extra_toml=""):
        proj = self.tmp / name
        proj.mkdir(parents=True, exist_ok=True)
        lang_line = f'language = "{language}"\n' if language is not None else ""
        (proj / "agni.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n{lang_line}{extra_toml}',
            encoding="utf-8",
        )
        written = {}
        for rel, content in files.items():
            written[rel] = self.write_file(rel, content, root=proj)
        return proj, written

    def fmt_stdin(self, source, logical_path=None, language="2026", expected=0):
        data = source.encode("utf-8") if isinstance(source, str) else source
        logical = logical_path or (self.tmp / "main.agni")
        args = ["fmt"]
        if language is not None:
            args.append(f"--language={language}")
        args += ["--stdin", "--stdin-filepath", logical]
        proc = run_cmd(AGNI_EXE, *args, cwd=self.tmp, input_data=data, expected=expected)
        return proc.stdout

    def fmt_stable(self, source, logical_path=None, language="2026"):
        first = self.fmt_stdin(source, logical_path=logical_path, language=language)
        second = self.fmt_stdin(first, logical_path=logical_path, language=language)
        self.assertEqual(second, first, "formatter was not idempotent on 2nd pass")
        return first.decode("utf-8")

    def doc_json(self, src, out_name="doc.json", language="2026"):
        out_path = self.tmp / out_name
        args = ["doc", src, "--format", "json"]
        if language is not None:
            args.append(f"--language={language}")
        args += ["--out", out_path]
        run_cmd(AGNI_EXE, *args, cwd=self.tmp, expected=0)
        return json.loads(out_path.read_text(encoding="utf-8"))

    def exe_name(self, stem):
        return stem + (".exe" if os.name == "nt" else "")

    def build_and_run_file(self, src, *, exe=AGNI_EXE, cache=None, language="2026", expected_rc=0, suffix=""):
        out_exe = self.tmp / self.exe_name(src.stem + suffix)
        args = ["build", src]
        if language is not None:
            args.append(f"--language={language}")
        if cache is not None:
            args += ["--cache-root", cache]
        args += ["-o", out_exe]
        build_proc = run_cmd(exe, *args, expected=0)
        run_proc = run_cmd(out_exe, cwd=self.tmp, expected=expected_rc)
        return build_proc, run_proc

    def build_project(self, proj, build_dir, extra=(), expected=0):
        env = {"AGNI_BUILD_DIR": str(build_dir)}
        return run_cmd(
            AGNI_EXE,
            "build",
            "--manifest-path",
            proj / "agni.toml",
            "--offline",
            *extra,
            cwd=proj,
            env=env,
            expected=expected,
        )

    def find_project_exe(self, build_dir, pkg_name):
        candidates = [
            build_dir / "dev" / self.exe_name(pkg_name),
            build_dir / "dev" / "bin" / self.exe_name(pkg_name),
        ]
        for cand in candidates:
            if cand.exists():
                return cand
        matches = list(build_dir.rglob(self.exe_name(pkg_name)))
        self.assertTrue(matches, f"built executable {pkg_name} not found under {build_dir}")
        return matches[0]

    # ------------------------------------------------------------------
    # M02: Formatter canonical output + idempotence
    # ------------------------------------------------------------------
    def test_m02_formatter_living_wrappers_in_range_views_long_contracts(self):
        # §1.2 examples::living
        living_fmt = self.fmt_stable(LIVING_S12_SRC, self.tmp / "living.agni")
        self.assertIn("// §1.2 examples::living", living_fmt)
        self.assertIn("interface Living: Damageable, Healable", living_fmt)
        self.assertIn("struct Player: Living(health)", living_fmt)
        self.assertIn("fn Health::create(maximum: i32): Health", living_fmt)
        self.assertIn("return Health { current: maximum, maximum };", living_fmt)
        self.assertIn("return .create(100);", living_fmt)
        self.assertIn("mut fn Health.take_damage(amount: i32)", living_fmt)
        self.assertIn("fn Health.remaining(): i32 => self.current;", living_fmt)

        # §4.6 examples::wrappers
        wrappers_fmt = self.fmt_stable(WRAPPERS_S46_SRC, self.tmp / "wrappers.agni")
        self.assertIn("// §4.6 examples::wrappers", wrappers_fmt)
        self.assertIn("struct Door: Damageable(health)", wrappers_fmt)
        self.assertIn("struct SealedDoor: Damageable(health)", wrappers_fmt)
        self.assertIn("struct Werewolf: Living(health)", wrappers_fmt)
        self.assertIn("Door { health: .create(80) }", wrappers_fmt)

        # §5.10 in_range
        in_range_fmt = self.fmt_stable(IN_RANGE_S510_SRC, self.tmp / "defaults.agni")
        self.assertIn("fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool", in_range_fmt)
        self.assertIn("in_range(75)", in_range_fmt)
        self.assertIn("in_range(50, 10)", in_range_fmt)

        # Field-scoped view + comments preserved
        view_src = (
            "module m;\n"
            "// step comment\n"
            "struct World { events: i32; velocities: i32; }\n"
            "fn  World.step(self: &mut World.{events, &velocities}) { self.events += self.velocities; }\n"
        )
        view_fmt = self.fmt_stable(view_src, self.tmp / "view.agni")
        self.assertIn("// step comment", view_fmt)
        self.assertIn("fn World.step(self: &mut World.{events, &velocities})", view_fmt)

        # Long contract list
        long_contracts_src = (
            "module long_contracts;\n"
            "interface Alpha { fn a(); }\n"
            "interface Beta { fn b(); }\n"
            "interface Gamma { fn c(); }\n"
            "interface Delta { fn d(); }\n"
            "interface Epsilon { fn e(); }\n"
            "interface Zeta { fn f(); }\n"
            "// keep combined comment\n"
            "interface CombinedSuperContract: Alpha, Beta, Gamma, Delta, Epsilon, Zeta { fn run_all(); }\n"
            "struct Actor: Alpha, Beta, Gamma, Delta, Epsilon, Zeta { id: i32; }\n"
        )
        long_fmt = self.fmt_stable(long_contracts_src, self.tmp / "long_contracts.agni")
        self.assertIn("// keep combined comment", long_fmt)
        for iface in ("Alpha", "Beta", "Gamma", "Delta", "Epsilon", "Zeta"):
            self.assertIn(iface, long_fmt)
        self.assertIn("CombinedSuperContract:", long_fmt)

    # ------------------------------------------------------------------
    # M02: LSP hover, completion, signature help, go-to-definition
    # ------------------------------------------------------------------
    def test_m02_lsp_hover_completion_signature_and_definition(self):
        main_src = """module main;

const MAX_SCORE: i32 = 100;

enum Direction {
    North,
    South,
}

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    self.current -= amount;
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    self.current += amount;
}
move fn Health.consume(): i32 => self.current;

struct Player: Living(health) {
    health: Health;
}
fn Player::spawn(): Player {
    return Player { health: .create(100) };
}

fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}

fn make_health(): Health {
    return .create(50);
}

fn make_dir(): Direction {
    return .North;
}

fn main(): i32 {
    var player = Player::spawn();
    player.take_damage(10);
    let check: fn(i32, i32, i32): bool = in_range;
    let a = in_range(75, 0);
    let b = check(75, 0, 100);
    if (a && b && player.is_alive()) {
        return 0;
    }
    return 1;
}
"""
        proj, files = self.write_project("m02_lsp", {"src/main.agni": main_src}, language="2026")
        main_path = files["src/main.agni"]
        client = self.start_lsp(proj)
        client.open(main_path, main_src, version=1)
        diags = client.diagnostics(main_path, version=1)
        self.assertEqual(errors(diags), [], diags)

        # Hover on fn, mut fn, move fn, fn Type::name, defaulted fn, and delegated call
        for needle, expected_bits in [
            ("remaining(): i32 => self.current", ("fn", "remaining")),
            ("take_damage(amount: i32)", ("mut fn", "take_damage")),
            ("consume(): i32", ("move fn", "consume")),
            ("Player::spawn", ("spawn", "Player")),
            ("in_range(value: i32", ("in_range", "MAX_SCORE")),
            ("player.take_damage", ("take_damage",)),
        ]:
            delta = needle.find("take_damage") if needle.startswith("player.") else 0
            if needle.startswith("Player::"):
                delta = len("Player::")
            h = client.result(
                "textDocument/hover",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(main_src, needle, delta=delta)},
            )
            txt = hover_text(h)
            self.assertTrue(txt.strip(), f"empty hover for {needle!r}")
            for bit in expected_bits:
                self.assertIn(bit, txt, f"hover for {needle!r} missing {bit!r}:\n{txt}")

        # Signature help: direct call (defaults + active param) vs indirect fn pointer (full arity)
        sig_direct = client.result(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": uri(main_path)}, "position": pos_at(main_src, "in_range(75, 0)", delta=len("in_range(75, "))},
        )
        self.assertIsNotNone(sig_direct)
        self.assertTrue(sig_direct.get("signatures"))
        d_sig = sig_direct["signatures"][0]
        self.assertEqual(sig_direct.get("activeParameter"), 1)
        self.assertIn("= 0", d_sig["label"])
        self.assertIn("MAX_SCORE", d_sig["label"])

        sig_indirect = client.result(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": uri(main_path)}, "position": pos_at(main_src, "check(75, 0, 100)", delta=len("check(75, "))},
        )
        self.assertIsNotNone(sig_indirect)
        self.assertTrue(sig_indirect.get("signatures"))
        i_sig = sig_indirect["signatures"][0]
        self.assertEqual(sig_indirect.get("activeParameter"), 1)
        self.assertEqual(len(i_sig.get("parameters", [])), 3)
        self.assertNotIn("MAX_SCORE", i_sig["label"])

        # Go-to-definition on delegated call player.take_damage
        locs = def_locations(
            client.result(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(main_src, "player.take_damage", delta=len("player.")),
                },
            )
        )
        self.assertTrue(locs, "expected definition location for delegated call player.take_damage")
        target_uri = locs[0].get("targetUri") or locs[0].get("uri")
        self.assertEqual(uri_key(target_uri), uri_key(uri(main_path)))
        target_range = locs[0].get("targetRange") or locs[0].get("range")
        self.assertIsNotNone(target_range)
        expected_def_lines = {
            pos_at(main_src, needle)["line"]
            for needle in (
                "mut fn take_damage(amount: i32);",
                "mut fn Health.take_damage(amount: i32)",
                "struct Player: Living(health)",
            )
        }
        actual_def_line = target_range["start"]["line"]
        self.assertIn(
            actual_def_line,
            expected_def_lines,
            f"delegated go-to-definition landed on unexpected line {actual_def_line}; expected one of {sorted(expected_def_lines)}",
        )

        # Completion checks using incremental document edits
        def complete_after(snippet, version):
            mutated = main_src.replace("player.take_damage(10);", snippet, 1)
            client.change(main_path, mutated, version=version)
            client.diagnostics(main_path, version=version)
            idx = mutated.index(snippet) + len(snippet)
            res = client.result(
                "textDocument/completion",
                {"textDocument": {"uri": uri(main_path)}, "position": position(mutated, idx)},
            )
            return completion_labels(res)

        dot_labels = complete_after("player.", 2)
        for member in ("take_damage", "remaining", "heal", "is_alive"):
            self.assertIn(member, dot_labels, f"player. completion missing {member}: {dot_labels}")
        self.assertNotIn("self", dot_labels, f"synthetic self leaked into player. completion: {dot_labels}")

        type_labels = complete_after("let _s = Player::", 3)
        self.assertIn("spawn", type_labels, f"Player:: completion missing spawn: {type_labels}")

        enum_labels = complete_after("let _d = Direction::", 4)
        self.assertIn("North", enum_labels, f"Direction:: completion missing North: {enum_labels}")
        self.assertIn("South", enum_labels, f"Direction:: completion missing South: {enum_labels}")

        # Leading `.` contextual completion (expected-type factory & variant)
        ctx_factory_src = main_src.replace("return .create(50);", "return .", 1)
        client.change(main_path, ctx_factory_src, version=5)
        client.diagnostics(main_path, version=5)
        factory_labels = completion_labels(
            client.result(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(ctx_factory_src, "fn make_health(): Health {\n    return .", delta=len("fn make_health(): Health {\n    return .")),
                },
            )
        )
        self.assertIn("create", factory_labels, f"contextual . completion for Health missing create: {factory_labels}")

        ctx_enum_src = main_src.replace("return .North;", "return .", 1)
        client.change(main_path, ctx_enum_src, version=6)
        client.diagnostics(main_path, version=6)
        ctx_enum_labels = completion_labels(
            client.result(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(ctx_enum_src, "fn make_dir(): Direction {\n    return .", delta=len("fn make_dir(): Direction {\n    return .")),
                },
            )
        )
        self.assertIn("North", ctx_enum_labels, f"contextual . completion for Direction missing North: {ctx_enum_labels}")
        client.alive()
        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # M02: LSP rename (delegated field + shorthand local + shorthand field)
    # ------------------------------------------------------------------
    def test_m02_lsp_rename_delegated_field_and_shorthand(self):
        src = """module main;

interface Pingable {
    fn ping(): i32;
}
struct Inner: Pingable {
    val: i32;
}
fn Inner.ping(): i32 => self.val;

struct Player: Pingable(health) {
    health: Inner;
}

struct Point {
    x: i32;
    y: i32;
}

fn make_point(x: i32, y: i32): Point {
    return Point { x, y };
}

fn main(): i32 {
    let p = Player { health: Inner { val: 1 } };
    let pt = make_point(p.ping(), 2);
    return pt.x + pt.y - 3;
}
"""
        proj, files = self.write_project("m02_rename", {"src/main.agni": src}, language="2026")
        main_path = files["src/main.agni"]
        client = self.start_lsp(proj)
        client.open(main_path, src, version=1)
        self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

        # 1. Rename delegated field health -> hp
        edit_health = client.result(
            "textDocument/rename",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(src, "health: Inner;"),
                "newName": "hp",
            },
        )
        after_health = apply_workspace_edit(edit_health, {main_path: src})[main_path]
        self.assertIn("struct Player: Pingable(hp)", after_health)
        self.assertIn("hp: Inner;", after_health)
        self.assertIn("Player { hp: Inner { val: 1 } }", after_health)

        # 2. Rename shorthand local x -> horizontal (expands `{ x, y }` -> `{ x: horizontal, y }`)
        edit_local = client.result(
            "textDocument/rename",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(src, "fn make_point(x: i32", delta=len("fn make_point(")),
                "newName": "horizontal",
            },
        )
        after_local = apply_workspace_edit(edit_local, {main_path: src})[main_path]
        self.assertIn("fn make_point(horizontal: i32", after_local)
        self.assertIn("Point { x: horizontal, y }", after_local)

        # 3. Rename shorthand field x -> left (expands `{ x, y }` -> `{ left: x, y }`)
        edit_field = client.result(
            "textDocument/rename",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(src, "x: i32;\n    y: i32;"),
                "newName": "left",
            },
        )
        after_field = apply_workspace_edit(edit_field, {main_path: src})[main_path]
        self.assertIn("left: i32;", after_field)
        self.assertIn("Point { left: x, y }", after_field)
        self.assertIn("return pt.left + pt.y - 3;", after_field)
        client.alive()
        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # B04: Formatter idempotence + LSP hover, completion, and rename
    # ------------------------------------------------------------------
    def test_b04_shorthand_closure_formatter_and_lsp(self):
        fmt_src = (
            "module b04_fmt;\n\n"
            "fn demo() {\n"
            "    let a = filter(items, x => x.active);\n"
            "    let b = sort_by(items, (a, b) => a.key < b.key);\n"
            "    let c = run(() => refresh());\n"
            "    each(items, x => { process(x); });\n"
            "    let d = curry(x => y => x + y);\n"
            "}\n"
        )
        formatted = self.fmt_stable(fmt_src, self.tmp / "b04_fmt.agni", language="2026")
        self.assertIn("x => x.active", formatted)
        self.assertIn("(a, b) => a.key < b.key", formatted)
        self.assertIn("() => refresh()", formatted)
        self.assertIn("x => {", formatted)
        self.assertIn("process(x);", formatted)
        self.assertIn("x => y => x + y", formatted)

        lsp_src = """module main;

struct Item {
    x: i32;
    active: bool;
}
fn Item.score(): i32 => self.x;

fn check_item<F: Fn(Item): bool>(it: Item, cb: F): bool => cb(it);

fn main(): i32 {
    let x = 99;
    let it = Item { x: 1, active: true };
    let ok = check_item(it, x => x.active && x.x == 1);
    return if (ok) { x - 99 } else { 1 };
}
"""
        proj, files = self.write_project("b04_lsp", {"src/main.agni": lsp_src}, language="2026")
        main_path = files["src/main.agni"]
        client = self.start_lsp(proj)
        client.open(main_path, lsp_src, version=1)
        self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

        # Hover on shorthand closure parameter `x` shows inferred type `Item`
        hover_res = client.result(
            "textDocument/hover",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(lsp_src, "x => x.active"),
            },
        )
        txt = hover_text(hover_res)
        self.assertIn("Item", txt, f"expected inferred type Item in hover for shorthand param x:\n{txt}")

        # Rename shorthand param `x` -> `item` (updates decl & body uses only, preserving `.x` and outer local `x`)
        rename_edit = client.result(
            "textDocument/rename",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(lsp_src, "x => x.active"),
                "newName": "item",
            },
        )
        after_rename = apply_workspace_edit(rename_edit, {main_path: lsp_src})[main_path]
        self.assertIn("item => item.active && item.x == 1", after_rename)
        self.assertIn("let x = 99;", after_rename)
        self.assertIn("return if (ok) { x - 99 } else { 1 };", after_rename)
        self.assertIn("x: i32;", after_rename)
        self.assertIn("fn Item.score(): i32 => self.x;", after_rename)
        self.assertIn("Item { x: 1, active: true }", after_rename)

        # Member completion on `x.` inside `x => x.`
        comp_src = lsp_src.replace(
            "check_item(it, x => x.active && x.x == 1);",
            "check_item(it, x => x.);",
            1,
        )
        client.change(main_path, comp_src, version=2)
        client.diagnostics(main_path, version=2)
        comp_res = client.result(
            "textDocument/completion",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(comp_src, "x => x.", delta=len("x => x.")),
            },
        )
        labels = completion_labels(comp_res)
        for member in ("active", "x", "score"):
            self.assertIn(member, labels, f"x. completion inside shorthand closure missing {member}: {labels}")
        client.alive()
        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # M03: Incremental invalidation across producer changes
    # ------------------------------------------------------------------
    def test_m03_incremental_invalidation_parent_delegation_default_receiver(self):
        producer_base = """module producer;

pub interface Base {
    fn value(): i32;
}
pub interface Derived: Base {
    fn bonus(): i32 => self.value() + 10;
}
pub struct Core: Derived {
    n: i32;
}
pub fn Core::new(n: i32): Core {
    return Core { n };
}
pub fn Core.value(): i32 => self.n;

pub struct Wrapper: Derived(core) {
    core: Core;
}
pub fn Wrapper::new(n: i32): Wrapper {
    return Wrapper { core: .new(n) };
}
"""
        main_src = """module main;
import producer;

fn main(): i32 {
    let w = producer::Wrapper::new(5);
    return w.bonus();
}
"""
        proj, files = self.write_project(
            "m03_inc",
            {"src/producer.agni": producer_base, "src/main.agni": main_src},
            language="2026",
        )
        inc_build = self.tmp / "m03_inc_build"
        self.build_project(proj, inc_build, expected=0)
        rc0 = run_cmd(self.find_project_exe(inc_build, "m03_inc"), expected=None).returncode
        self.assertEqual(rc0, 15)

        def compare_inc_vs_clean(label, new_producer, expect_rc, run_rc=None):
            files["src/producer.agni"].write_text(new_producer, encoding="utf-8")
            clean_build = self.tmp / f"m03_clean_{label}"
            inc_proc = self.build_project(proj, inc_build, expected=expect_rc)
            clean_proc = self.build_project(proj, clean_build, expected=expect_rc)
            self.assertEqual(inc_proc.returncode, clean_proc.returncode, label)
            if expect_rc == 0 and run_rc is not None:
                inc_run = run_cmd(self.find_project_exe(inc_build, "m03_inc"), expected=run_rc)
                clean_run = run_cmd(self.find_project_exe(clean_build, "m03_inc"), expected=run_rc)
                self.assertEqual(inc_run.stdout, clean_run.stdout, label)

        # 1. Default body edit in interface -> reflected in incremental and clean builds
        compare_inc_vs_clean(
            "default_body",
            producer_base.replace("self.value() + 10", "self.value() + 25"),
            expect_rc=0,
            run_rc=30,
        )
        # 2. Parent interface edit (adds unimplemented required method) -> both fail
        compare_inc_vs_clean(
            "parent_iface",
            producer_base.replace("fn value(): i32;", "fn value(): i32;\n    fn extra(): i32;"),
            expect_rc=1,
        )
        # 3. Delegation target field edit (missing field) -> both fail
        compare_inc_vs_clean(
            "delegation_field",
            producer_base.replace("struct Wrapper: Derived(core)", "struct Wrapper: Derived(missing_field)"),
            expect_rc=1,
        )
        # 4. Receiver mode change (fn -> mut fn called on immutable let) -> both fail
        compare_inc_vs_clean(
            "receiver_mode",
            producer_base.replace("fn bonus(): i32", "mut fn bonus(): i32"),
            expect_rc=1,
        )

    # ------------------------------------------------------------------
    # M04: Unrelated edit + no-op rebuild control
    # ------------------------------------------------------------------
    def test_m04_unrelated_edit_and_noop_rebuild(self):
        producer_src = """module producer;
pub struct Counter { n: i32; }
pub fn Counter::make(n: i32): Counter { return Counter { n }; }
pub fn Counter.get(): i32 => self.n;
"""
        unrelated_src = """module unrelated;
pub fn helper(): i32 => 7;
"""
        main_src = """module main;
import producer;
import unrelated;
fn main(): i32 {
    let c = producer::Counter::make(12);
    return c.get() + unrelated::helper();
}
"""
        proj, files = self.write_project(
            "m04_ctrl",
            {
                "src/producer.agni": producer_src,
                "src/unrelated.agni": unrelated_src,
                "src/main.agni": main_src,
            },
            language="2026",
        )
        bdir = self.tmp / "m04_build"
        self.build_project(proj, bdir, expected=0)
        run_cmd(self.find_project_exe(bdir, "m04_ctrl"), expected=19)

        # Edit unrelated method body and add unrelated import
        files["src/unrelated.agni"].write_text(
            "module unrelated;\nimport producer;\npub fn helper(): i32 => 9;\npub fn unused(): i32 => producer::Counter::make(1).get();\n",
            encoding="utf-8",
        )
        self.build_project(proj, bdir, expected=0)
        run_cmd(self.find_project_exe(bdir, "m04_ctrl"), expected=21)

        # No-op rebuild must hit cache without relinking/rewriting artifact
        exe_path = self.find_project_exe(bdir, "m04_ctrl")
        mtime_before = exe_path.stat().st_mtime_ns
        noop = self.build_project(proj, bdir, extra=["-v"], expected=0)
        self.assertIn("[agni] cache hit (no-op):", noop.stderr, noop.stderr)
        self.assertEqual(exe_path.stat().st_mtime_ns, mtime_before, "no-op rebuild unexpectedly rewrote executable")
        run_cmd(exe_path, expected=21)

    # ------------------------------------------------------------------
    # M05: Stale grammar cache isolation & incomplete source recovery
    # ------------------------------------------------------------------
    def test_m05_stale_grammar_cache_isolation(self):
        shared_cache = self.tmp / "shared_mode_cache"
        beta_file = self.write_file(
            "mode_beta.agni",
            """module mode_beta;
interface Ping { fn ping(): i32; }
struct S: Ping { v: i32; }
fn S.ping(): i32 => self.v;
fn main(): i32 { return S { v: 0 }.ping(); }
""",
        )
        # 1. Populate cache in legacy mode (must reject Beta2026 syntax)
        run_cmd(AGNI_EXE, "check", beta_file, "--language=legacy", "--cache-root", shared_cache, expected=1)
        # 2. Same file, same cache-root in 2026 mode MUST succeed (must NOT reuse legacy AST/verdict)
        run_cmd(AGNI_EXE, "check", beta_file, "--language=2026", "--cache-root", shared_cache, expected=0)
        self.build_and_run_file(beta_file, cache=shared_cache, language="2026", expected_rc=0, suffix="_2026")
        # 3. Legacy mode again sharing same cache-root MUST STILL reject
        run_cmd(AGNI_EXE, "check", beta_file, "--language=legacy", "--cache-root", shared_cache, expected=1)

    def test_m05_incomplete_source_recovery_cli_and_lsp(self):
        cases = {
            "path_colon": "module m;\nstruct Player { x: i32; }\nfn main(): i32 { let a = Player::\nreturn 0; }\n",
            "member_dot": "module m;\nstruct Player { x: i32; }\nfn main(): i32 { let player = Player { x: 1 }; player.\nreturn 0; }\n",
            "generic_open": "module m;\nfn read<T, U>(): i32 => 0;\nfn main(): i32 { return read<User,\n}\n",
            "struct_colon": "module m;\nstruct S: \nfn main(): i32 => 0;\n",
            "incomplete_default": "module m;\nfn f(a: i32 = )\nfn main(): i32 => 0;\n",
        }
        proj, _ = self.write_project("m05_rec", {"src/main.agni": "module main;\nfn main(): i32 => 0;\n"}, language="2026")
        client = self.start_lsp(proj)
        main_path = proj / "src" / "main.agni"
        client.open(main_path, "module main;\nfn main(): i32 => 0;\n", version=1)
        client.diagnostics(main_path, version=1)

        version = 2
        for name, snippet in cases.items():
            # CLI check recovers cleanly with non-zero exit (no crash/signal)
            src = self.write_file(f"rec_{name}.agni", snippet)
            cli_proc = run_cmd(
                AGNI_EXE, "check", src, "--language=2026", "--cache-root", self.cache, expected=None, timeout=15
            )
            self.assertEqual(cli_proc.returncode, 1, f"{name}: expected rc=1, got {cli_proc.returncode}: {cli_proc.stderr}")

            # LSP publishes diagnostics and stays alive
            client.change(main_path, snippet, version=version)
            diags = client.diagnostics(main_path, version=version, timeout=15)
            self.assertTrue(errors(diags), f"{name}: expected LSP error diagnostic, got {diags}")
            client.alive()
            version += 1

        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # M06: Migration rehearsal on baseline fixtures + representative examples
    # ------------------------------------------------------------------
    def test_m06_migration_rehearsal_baseline_and_examples(self):
        fixtures = sorted(FIXTURES_DIR.glob("*.agni"))
        self.assertGreaterEqual(len(fixtures), 3)
        for fixture in fixtures:
            with self.subTest(fixture=fixture.name):
                proj, files = self.write_project(
                    f"m06_{fixture.stem}",
                    {"src/main.agni": fixture.read_text(encoding="utf-8")},
                    language="legacy",
                )
                target = files["src/main.agni"]
                original = target.read_text(encoding="utf-8")

                dry = run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate=oo-syntax",
                    "--dry-run",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--format",
                    "json",
                    expected=0,
                )
                dry_json = json.loads(dry.stdout)
                self.assertTrue(dry_json["dry_run"])
                self.assertEqual(target.read_text(encoding="utf-8"), original)

                applied = run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate=oo-syntax",
                    "--apply",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--format",
                    "json",
                    expected=0,
                )
                applied_json = json.loads(applied.stdout)
                self.assertFalse(applied_json["dry_run"])
                self.assertTrue(applied_json["verified_empty_second_diff"])

                # 2nd pass idempotence
                second = run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate=oo-syntax",
                    "--language=2026",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--format",
                    "json",
                    expected=0,
                )
                second_json = json.loads(second.stdout)
                self.assertEqual(second_json["applied_fixes"], 0)
                self.assertEqual(second_json["diff"], "")

                self.build_and_run_file(target, cache=self.cache, language="2026", expected_rc=0, suffix=f"_{fixture.stem}")

        # Representative multi-file rehearsal with already-migrated Beta2026 examples
        arith_text = (EXAMPLES_DIR / "basics" / "types_casts.agni").read_text(encoding="utf-8")
        enums_text = (EXAMPLES_DIR / "data" / "enums_match.agni").read_text(encoding="utf-8")
        multi_proj, multi_files = self.write_project(
            "m06_examples",
            {
                "src/main.agni": arith_text,
                "src/borrowed_enums.agni": enums_text,
            },
            language="2026",
        )
        dry_multi = run_cmd(
            AGNI_EXE, "fix", "--migrate=oo-syntax", "--dry-run",
            "--manifest-path", multi_proj / "agni.toml", "--offline", "--format", "json", expected=0,
        )
        self.assertTrue(json.loads(dry_multi.stdout)["dry_run"])
        self.assertEqual(json.loads(dry_multi.stdout)["applied_fixes"], 0)

        apply_multi = run_cmd(
            AGNI_EXE, "fix", "--migrate=oo-syntax", "--apply",
            "--manifest-path", multi_proj / "agni.toml", "--offline", "--format", "json", expected=0,
        )
        self.assertTrue(json.loads(apply_multi.stdout)["verified_empty_second_diff"])
        self.assertEqual(json.loads(apply_multi.stdout)["applied_fixes"], 0)

        second_multi = run_cmd(
            AGNI_EXE, "fix", "--migrate=oo-syntax", "--language=2026",
            "--manifest-path", multi_proj / "agni.toml", "--offline", "--format", "json", expected=0,
        )
        self.assertEqual(json.loads(second_multi.stdout)["applied_fixes"], 0)

        self.build_and_run_file(multi_files["src/main.agni"], cache=self.cache, language="2026", expected_rc=0, suffix="_arith")
        self.build_and_run_file(multi_files["src/borrowed_enums.agni"], cache=self.cache, language="2026", expected_rc=0, suffix="_enums")

    # ------------------------------------------------------------------
    # V12: Parameter default tooling (fmt, rename, doc JSON, LSP sig, recovery)
    # ------------------------------------------------------------------
    def test_v12_parameter_default_tooling(self):
        # 1. Double-format preserves default expression and omitted call site
        formatted = self.fmt_stable(IN_RANGE_S510_SRC, self.tmp / "v12_defaults.agni")
        self.assertIn("high: i32 = MAX_SCORE", formatted)
        self.assertIn("in_range(75)", formatted)

        # 2. agni doc --format json --language=2026 exposes default/required metadata
        doc_file = self.write_file("v12_doc.agni", IN_RANGE_S510_SRC)
        doc_data = self.doc_json(doc_file, out_name="v12_doc.json", language="2026")
        items = [it for mod in doc_data.get("modules", []) for it in mod.get("items", [])]
        in_range_items = [it for it in items if it.get("name") == "in_range"]
        self.assertTrue(in_range_items, f"in_range missing from doc JSON: {doc_data}")
        item = in_range_items[0]
        self.assertIn("low: i32 = 0", item.get("signature", ""))
        self.assertIn("high: i32 = MAX_SCORE", item.get("signature", ""))
        params = item.get("parameters") or item.get("params")
        self.assertTrue(params and len(params) == 3, f"doc JSON missing structured parameter default/required metadata: {item}")
        p_by_name = {p.get("name"): p for p in params}
        self.assertTrue(p_by_name["value"].get("required", True))
        self.assertFalse(p_by_name["low"].get("required", True))
        self.assertEqual(p_by_name["low"].get("default"), "0")
        self.assertFalse(p_by_name["high"].get("required", True))
        self.assertEqual(p_by_name["high"].get("default"), "MAX_SCORE")

        # 3. LSP signature help agrees + rename MAX_SCORE -> LIMIT updates default
        lsp_src = IN_RANGE_S510_SRC.replace("in_range(50, 10)", "in_range(50, )")
        proj, files = self.write_project("v12_lsp", {"src/main.agni": lsp_src}, language="2026")
        main_path = files["src/main.agni"]
        client = self.start_lsp(proj)
        client.open(main_path, lsp_src, version=1)
        client.diagnostics(main_path, version=1)

        sig = client.result(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": uri(main_path)}, "position": pos_at(lsp_src, "in_range(50, )", delta=len("in_range(50, "))},
        )
        self.assertIsNotNone(sig)
        self.assertEqual(sig.get("activeParameter"), 1)
        sig_label = sig["signatures"][0]["label"]
        self.assertIn("0", sig_label)
        self.assertIn("MAX_SCORE", sig_label)

        client.change(main_path, IN_RANGE_S510_SRC, version=2)
        self.assertEqual(errors(client.diagnostics(main_path, version=2)), [])

        rename_edit = client.result(
            "textDocument/rename",
            {
                "textDocument": {"uri": uri(main_path)},
                "position": pos_at(IN_RANGE_S510_SRC, "const MAX_SCORE", delta=len("const ")),
                "newName": "LIMIT",
            },
        )
        renamed = apply_workspace_edit(rename_edit, {main_path: IN_RANGE_S510_SRC})[main_path]
        self.assertIn("const LIMIT: i32 = 100;", renamed)
        self.assertIn("high: i32 = LIMIT", renamed)

        # 4. Incomplete default recovers cleanly in LSP and CLI
        bad_default = "module main;\nfn f(a: i32 = ) {}\nfn main(): i32 => 0;\n"
        client.change(main_path, bad_default, version=3)
        self.assertTrue(errors(client.diagnostics(main_path, version=3)))
        client.alive()
        self.assertEqual(client.stop(), 0)

        bad_file = self.write_file("v12_bad_default.agni", bad_default)
        run_cmd(AGNI_EXE, "check", bad_file, "--language=2026", "--cache-root", self.cache, expected=1)

    # ------------------------------------------------------------------
    # S01: Full build vs incremental recheck vs LSP diagnostics agreement
    # ------------------------------------------------------------------
    def test_s01_build_incremental_lsp_agreement(self):
        good_src = LIVING_S12_SRC
        bad_src = LIVING_S12_SRC.replace("return 0;", 'return "wrong";', 1)
        proj, files = self.write_project("s01_agree", {"src/main.agni": good_src}, language="2026")
        main_path = files["src/main.agni"]
        bdir = self.tmp / "s01_build"

        self.build_project(proj, bdir, expected=0)
        recheck_ok = run_cmd(
            AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=0
        )
        self.assertEqual(json.loads(recheck_ok.stdout)["diagnostics"], [])

        client = self.start_lsp(proj)
        client.open(main_path, good_src, version=1)
        self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

        # Introduce error and compare full build, incremental check, and LSP
        files["src/main.agni"].write_text(bad_src, encoding="utf-8")
        self.build_project(proj, bdir, expected=1)
        recheck_bad = run_cmd(
            AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=1
        )
        cli_codes = {d["code"] for d in json.loads(recheck_bad.stdout)["diagnostics"] if d.get("severity") == "error"}
        self.assertTrue(cli_codes, recheck_bad.stdout)

        client.change(main_path, bad_src, version=2)
        lsp_diags = errors(client.diagnostics(main_path, version=2))
        lsp_codes = {d.get("code") for d in lsp_diags if d.get("code")}
        self.assertTrue(lsp_diags)
        self.assertTrue(lsp_codes, f"LSP diagnostics missing error codes: {lsp_diags}")
        self.assertEqual(lsp_codes, cli_codes)
        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # S02: Failed inference probe must not leak bindings or diagnostics
    # ------------------------------------------------------------------
    def test_s02_failed_inference_probe_no_leak(self):
        src = """module main;

struct A { x: i32; }
fn A::make(v: i32): A => A { x: v };

fn broken(): i32 {
    let bad = .nonexistent(1);
    return 0;
}

fn valid_sibling(): i32 {
    let a: A = .make(42);
    let x = a.x;
    let b = A { x };
    return b.x;
}

fn main(): i32 => valid_sibling() - 42;
"""
        proj, files = self.write_project("s02_leak", {"src/main.agni": src}, language="2026")
        main_path = files["src/main.agni"]

        cli = run_cmd(
            AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=1
        )
        cli_diags = json.loads(cli.stdout)["diagnostics"]
        self.assertTrue(cli_diags)
        for d in cli_diags:
            line = d.get("primary_span", {}).get("start_line")
            self.assertIsInstance(line, int, f"diagnostic missing primary_span.start_line: {d}")
            self.assertGreater(line, 0, f"diagnostic has non-positive start_line: {d}")
            self.assertLessEqual(line, 10, f"diagnostic leaked into valid_sibling/main: {d}")

        client = self.start_lsp(proj)
        client.open(main_path, src, version=1)
        lsp_diags = errors(client.diagnostics(main_path, version=1))
        self.assertTrue(lsp_diags)
        for d in lsp_diags:
            start_line = d["range"]["start"]["line"]
            self.assertLess(start_line, 10, f"LSP diagnostic leaked into valid_sibling/main: {d}")

        # Hover on valid sibling remains accurate after failed probe in broken()
        h = client.result(
            "textDocument/hover",
            {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "let x = a.x;", delta=4)},
        )
        self.assertIn("i32", hover_text(h))
        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # S03: Scaling bounds (depth-8 generics, 12-interface diamond, invalid)
    # ------------------------------------------------------------------
    def test_s03_scaling_deep_generics_wide_diamond_and_invalid(self):
        # 1. Depth-8 nested generic calls
        expr = "42"
        for _ in range(8):
            expr = f"wrap({expr})"
        deep_src = (
            "module s03_deep;\n"
            "struct Box<T> { val: T; }\n"
            "fn wrap<T>(v: T): Box<T> => Box { val: move v };\n"
            "fn main(): i32 {\n"
            f"    let nested = {expr};\n"
            "    return nested.val.val.val.val.val.val.val.val - 42;\n"
            "}\n"
        )
        deep_file = self.write_file("s03_deep.agni", deep_src)
        t0 = time.monotonic()
        self.build_and_run_file(deep_file, cache=self.cache, language="2026", expected_rc=0)
        self.assertLess(time.monotonic() - t0, 5.0, "depth-8 generic compile/run exceeded 5s budget")

        # 2. Wide diamond interface graph (12 interfaces: Root + M1..M10 + Sink)
        m_ifaces = "\n".join(f"interface M{i}: Root {{ fn m{i}(): i32 => self.root() + {i}; }}" for i in range(1, 11))
        sink_parents = ", ".join(f"M{i}" for i in range(1, 11))
        diamond_src = (
            "module s03_diamond;\n"
            "interface Root { fn root(): i32; }\n"
            f"{m_ifaces}\n"
            f"interface Sink: {sink_parents} {{ fn total(): i32; }}\n"
            "struct Node: Sink { v: i32; }\n"
            "fn Node.root(): i32 => self.v;\n"
            "fn Node.total(): i32 => self.m1() + self.m10();\n"
            "fn main(): i32 { let n = Node { v: 1 }; return n.total() - 13; }\n"
        )
        diamond_file = self.write_file("s03_diamond.agni", diamond_src)
        t1 = time.monotonic()
        self.build_and_run_file(diamond_file, cache=self.cache, language="2026", expected_rc=0)
        self.assertLess(time.monotonic() - t1, 5.0, "12-interface diamond compile/run exceeded 5s budget")

        # 3. Deliberately invalid deep generic + diamond mismatch
        bad_src = diamond_src.replace(
            "module s03_diamond;\n",
            "module s03_diamond;\nstruct Box<T> { val: T; }\nfn wrap<T>(v: T): Box<T> => Box { val: move v };\n",
            1,
        ).replace(
            "return n.total() - 13;",
            "return wrap(wrap(wrap(wrap(wrap(wrap(wrap(wrap(move n))))))));",
            1,
        )
        bad_file = self.write_file("s03_invalid.agni", bad_src)
        t2 = time.monotonic()
        run_cmd(AGNI_EXE, "check", bad_file, "--language=2026", "--cache-root", self.cache, expected=1, timeout=10)
        self.assertLess(time.monotonic() - t2, 5.0, "invalid deep+diamond check exceeded 5s budget")

    # ------------------------------------------------------------------
    # S04: CLI JSON diagnostics vs LSP diagnostics/hover/signature agreement
    # ------------------------------------------------------------------
    def test_s04_cli_json_vs_lsp_agreement(self):
        src = """module main;
interface Counter {
    mut fn bump(delta: i32);
    fn read(): i32;
}
struct Core: Counter {
    count: i32;
}
mut fn Core.bump(delta: i32) {
    self.count += delta;
}
fn Core.read(): i32 => self.count;
struct Boxed: Counter(core) {
    core: Core;
}
fn make_boxed(count: i32 = 10): Boxed {
    let core = Core { count };
    return Boxed { core };
}
fn main(): i32 {
    var b = make_boxed();
    b.bump(1);
    return b.read() - 11;
}
"""
        proj, files = self.write_project("s04_agree", {"src/main.agni": src}, language="2026")
        main_path = files["src/main.agni"]

        cli_ok = run_cmd(
            AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=0
        )
        self.assertEqual(json.loads(cli_ok.stdout)["diagnostics"], [])

        client = self.start_lsp(proj)
        client.open(main_path, src, version=1)
        self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

        # Hover on delegated call and shorthand local
        h_bump = hover_text(
            client.result(
                "textDocument/hover",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "b.bump(1)", delta=2)},
            )
        )
        self.assertIn("bump", h_bump)
        h_shorthand = hover_text(
            client.result(
                "textDocument/hover",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "Boxed { core }", delta=len("Boxed { "))},
            )
        )
        self.assertIn("Core", h_shorthand)

        sig_bump = client.result(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "b.bump(1)", delta=len("b.bump("))},
        )
        self.assertIsNotNone(sig_bump)
        self.assertIn("delta", sig_bump["signatures"][0]["label"])

        # Introduce bad call on shorthand/delegation and compare CLI JSON vs LSP
        bad = src.replace("b.bump(1);", "b.bump(1, 2);")
        files["src/main.agni"].write_text(bad, encoding="utf-8")
        cli_bad = run_cmd(
            AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=1
        )
        cli_codes = {d["code"] for d in json.loads(cli_bad.stdout)["diagnostics"] if d.get("severity") == "error"}
        client.change(main_path, bad, version=2)
        lsp_diags = errors(client.diagnostics(main_path, version=2))
        self.assertTrue(cli_codes and lsp_diags)
        lsp_codes = {d.get("code") for d in lsp_diags if d.get("code")}
        self.assertTrue(lsp_codes, f"LSP diagnostics missing error codes: {lsp_diags}")
        self.assertEqual(lsp_codes, cli_codes)
        self.assertEqual(client.stop(), 0)

    # ------------------------------------------------------------------
    # S05: Cold vs incremental after import/parent/assoc-type/default + control
    # ------------------------------------------------------------------
    def test_s05_cold_vs_incremental_multi_change(self):
        api_base = """module api;
pub interface Root {
    fn tag(): i32;
}
pub interface Provider: Root {
    type Output;
    fn make(v: i32): Self::Output;
}
pub struct Impl: Provider {
    pub base: i32;
}
type Impl::Output = i32;
pub fn Impl.tag(): i32 => self.base;
pub fn Impl.make(v: i32): i32 => self.base + v;
pub fn Impl.make_default(v: i32 = 3): i32 => self.make(v);
"""
        ctrl_base = "module ctrl;\npub fn pad(): i32 => 1;\n"
        main_base = """module main;
import api;
import ctrl;
fn main(): i32 {
    let x = api::Impl { base: 10 };
    return x.make_default() + x.tag() + ctrl::pad();
}
"""
        proj, files = self.write_project(
            "s05_matrix",
            {
                "src/api.agni": api_base,
                "src/ctrl.agni": ctrl_base,
                "src/main.agni": main_base,
            },
            language="2026",
        )
        inc_dir = self.tmp / "s05_inc"
        self.build_project(proj, inc_dir, expected=0)
        run_cmd(self.find_project_exe(inc_dir, "s05_matrix"), expected=24)

        def check_step(name, api_txt=api_base, ctrl_txt=ctrl_base, main_txt=main_base, expect_build=0, expect_rc=None):
            files["src/api.agni"].write_text(api_txt, encoding="utf-8")
            files["src/ctrl.agni"].write_text(ctrl_txt, encoding="utf-8")
            files["src/main.agni"].write_text(main_txt, encoding="utf-8")
            cold_dir = self.tmp / f"s05_cold_{name}"
            self.build_project(proj, inc_dir, expected=expect_build)
            self.build_project(proj, cold_dir, expected=expect_build)
            if expect_build == 0 and expect_rc is not None:
                run_cmd(self.find_project_exe(inc_dir, "s05_matrix"), expected=expect_rc)
                run_cmd(self.find_project_exe(cold_dir, "s05_matrix"), expected=expect_rc)

        check_step("default_val", api_txt=api_base.replace("v: i32 = 3", "v: i32 = 7"), expect_rc=28)
        check_step("control_edit", ctrl_txt="module ctrl;\npub fn pad(): i32 => 5;\n", expect_rc=28)
        check_step("import_removed", main_txt=main_base.replace("import api;\n", ""), expect_build=1)
        check_step("parent_change", api_txt=api_base.replace("fn tag(): i32;", "fn tag(): bool;"), expect_build=1)
        check_step("assoc_type_change", api_txt=api_base.replace("type Impl::Output = i32;", "type Impl::Output = bool;"), expect_build=1)

    # ------------------------------------------------------------------
    # S06: Pinned old compiler vs migrated candidate runtime equivalence
    # ------------------------------------------------------------------
    def test_s06_baseline_vs_migrated_runtime_equivalence(self):
        if not BASELINE_EXE.exists():
            self.skipTest(f"baseline compiler not found: {BASELINE_EXE}")

        runtime_legacy = """// Runtime stdout + exit code equivalence fixture
module runtime_legacy;
import std::io;
import std::string::String;

interface Meter {
    fn score(self: &Self): i32;
}
struct Gauge impl Meter {
    base: i32;
}
fn Gauge.make(base: i32): Gauge {
    return Gauge { base: base };
}
fn Gauge.score(self: &Self): i32 {
    return self.base * 2;
}

fn main(): i32 {
    let g = Gauge.make(11);
    var s = String.from("stage-g-");
    s.push_str("equiv-ok");
    discard std::io::println(s.view());
    return g.score() + (s.len() as i32);
}
"""
        cases = [(f.stem, f.read_text(encoding="utf-8")) for f in sorted(FIXTURES_DIR.glob("*.agni"))]
        cases.append(("runtime_legacy", runtime_legacy))

        # Stage baseline binary alongside legacy share/agni/stdlib so ShippedStdRoot()
        # locates a stdlib matching the pre-cutover baseline compiler.
        base_prefix = self.tmp / "s06_baseline_prefix"
        base_bin = base_prefix / "bin" / BASELINE_EXE.name
        base_bin.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(BASELINE_EXE, base_bin)
        baseline_std = base_prefix / "share" / "agni"
        baseline_std.mkdir(parents=True, exist_ok=True)
        git_std = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "archive", "--format=tar", "a918bbe0e", "stdlib"],
            capture_output=True,
        )
        if git_std.returncode == 0 and git_std.stdout:
            import io
            import tarfile
            with tarfile.open(fileobj=io.BytesIO(git_std.stdout), mode="r:") as tf:
                tf.extractall(baseline_std)
        else:
            shutil.copytree(REPO_ROOT / "stdlib", baseline_std / "stdlib")

        for name, legacy_src in cases:
            with self.subTest(case=name):
                base_file = self.write_file(f"s06_base_{name}.agni", legacy_src)
                base_cache = self.tmp / f"s06_bcache_{name}"
                base_exe = self.tmp / self.exe_name(f"s06_base_{name}")
                run_cmd(base_bin, "build", base_file, "--cache-root", base_cache, "-o", base_exe, expected=0)
                base_run = run_cmd(base_exe, cwd=self.tmp, expected=None)

                proj, files = self.write_project(f"s06_mig_{name}", {"src/main.agni": legacy_src}, language="legacy")
                run_cmd(
                    AGNI_EXE, "fix", "--migrate=oo-syntax", "--apply",
                    "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
                )
                mig_cache = self.tmp / f"s06_mcache_{name}"
                mig_exe = self.tmp / self.exe_name(f"s06_mig_{name}")
                run_cmd(
                    AGNI_EXE, "build", files["src/main.agni"], "--language=2026",
                    "--cache-root", mig_cache, "-o", mig_exe, expected=0,
                )
                mig_run = run_cmd(mig_exe, cwd=self.tmp, expected=None)

                self.assertEqual(mig_run.returncode, base_run.returncode, f"{name} exit code mismatch")
                self.assertEqual(mig_run.stdout, base_run.stdout, f"{name} stdout mismatch")

    # ------------------------------------------------------------------
    # S07: Mode selection, invalid flag, new --language=2026, mixed deps
    # ------------------------------------------------------------------
    def test_s07_language_mode_selection_and_mixed_deps(self):
        # 1. Invalid --language=bogus rejected
        probe = self.write_file("s07_probe.agni", "module s07_probe;\nfn main(): i32 { return 0; }\n")
        bad_mode = run_cmd(AGNI_EXE, "check", probe, "--language=bogus", "--cache-root", self.cache, expected=None)
        self.assertNotEqual(bad_mode.returncode, 0)
        self.assertIn("--language", bad_mode.stderr)

        # 2. Missing mode defaults deterministically to Beta2026
        beta_only = self.write_file(
            "s07_beta_only.agni",
            "module s07_beta_only;\ninterface I { fn m(): i32; }\nstruct S: I { x: i32; }\nfn S.m(): i32 => self.x;\nfn main(): i32 => S { x: 0 }.m();\n",
        )
        run_cmd(AGNI_EXE, "check", beta_only, "--cache-root", self.cache, expected=0)
        run_cmd(AGNI_EXE, "check", beta_only, "--language=legacy", "--cache-root", self.cache, expected=1)
        run_cmd(AGNI_EXE, "check", beta_only, "--language=2026", "--cache-root", self.cache, expected=0)
        self.build_and_run_file(beta_only, cache=self.cache, language=None, expected_rc=0, suffix="_default")

        # 3. Legacy file requires explicit --language=legacy
        legacy_ok = self.write_file(
            "s07_legacy_ok.agni",
            "module s07_legacy_ok;\nstruct S { x: i32; }\nfn S.m(self: &Self): i32 { return self.x; }\nfn main(): i32 { return S { x: 0 }.m(); }\n",
        )
        run_cmd(AGNI_EXE, "check", legacy_ok, "--cache-root", self.cache, expected=1)
        run_cmd(AGNI_EXE, "check", legacy_ok, "--language=legacy", "--cache-root", self.cache, expected=0)

        # 4. agni new --language=2026
        new_proj = self.tmp / "s07_new_pkg"
        run_cmd(AGNI_EXE, "new", new_proj, "--language=2026", "--offline", expected=0)
        toml_text = (new_proj / "agni.toml").read_text(encoding="utf-8")
        self.assertRegex(toml_text, r'language\s*=\s*"2026"')
        self.build_project(new_proj, self.tmp / "s07_new_build", expected=0)

        # 5. Mixed dependency: Beta2026 user importing Beta2026 std::io
        mixed_beta = self.write_file(
            "s07_mixed_beta.agni",
            """module s07_mixed_beta;
import std::io;
import std::string::String;
fn main(): i32 {
    var s = String::from("mixed-beta-ok");
    discard std::io::println(s.view());
    return 0;
}
""",
        )
        _, proc_beta = self.build_and_run_file(mixed_beta, cache=self.cache, language=None, expected_rc=0)
        self.assertIn("mixed-beta-ok", proc_beta.stdout)

        # 6. Mixed dependency: explicit --language=legacy user importing Beta2026 std::io
        mixed_legacy = self.write_file(
            "s07_mixed_legacy.agni",
            """module s07_mixed_legacy;
import std::io;
import std::string::String;
fn main(): i32 {
    var s = String.from("mixed-legacy-ok");
    discard std::io::println(s.view());
    return 0;
}
""",
        )
        _, proc_legacy = self.build_and_run_file(mixed_legacy, cache=self.cache, language="legacy", expected_rc=0)
        self.assertIn("mixed-legacy-ok", proc_legacy.stdout)

    # ------------------------------------------------------------------
    # S08: Migration with inactive @target::os & @build::feature + fmt bootstrap
    # ------------------------------------------------------------------
    def test_s08_migration_inactive_targets_and_formatter_bootstrap(self):
        src = """module main;

struct Platform {
    code: i32;
}

@target::os("windows")
fn Platform.id(self: &Self): i32 {
    return 10;
}

@target::os("linux")
fn Platform.id(self: &Self): i32 {
    return 20;
}

@build::feature("extra")
fn Platform.extra(self: &Self): i32 {
    return self.code + 1;
}

fn Platform.make(code: i32): Platform {
    return Platform { code: code };
}

fn main(): i32 {
    let p = Platform.make(5);
    discard p.id();
    return 0;
}
"""
        proj, files = self.write_project(
            "s08_targets",
            {"src/main.agni": src},
            language=None,
            extra_toml='\n[features]\nextra = []\n',
        )
        target = files["src/main.agni"]

        dry = run_cmd(
            AGNI_EXE, "fix", "--migrate=oo-syntax", "--dry-run",
            "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
        )
        dry_json = json.loads(dry.stdout)
        self.assertTrue(dry_json["dry_run"])

        applied = run_cmd(
            AGNI_EXE, "fix", "--migrate=oo-syntax", "--apply",
            "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
        )
        applied_json = json.loads(applied.stdout)
        self.assertFalse(applied_json["dry_run"])
        self.assertTrue(applied_json["verified_empty_second_diff"])

        migrated = target.read_text(encoding="utf-8")
        # Both target branches and feature branch must remain syntactically intact and migrated
        self.assertIn('@target::os("windows")', migrated)
        self.assertIn('@target::os("linux")', migrated)
        self.assertIn('@build::feature("extra")', migrated)
        self.assertNotIn("self: &Self", migrated, f"inactive target/feature branch retained legacy receiver:\n{migrated}")

        # Idempotent 2nd pass
        second = run_cmd(
            AGNI_EXE, "fix", "--migrate=oo-syntax", "--language=2026",
            "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
        )
        self.assertEqual(json.loads(second.stdout)["applied_fixes"], 0)

        # Formatter bootstrap check: double-format is byte-identical and checks cleanly under 2026
        bootstrapped = self.fmt_stable(migrated, target, language="2026")
        boot_file = self.write_file("s08_bootstrapped.agni", bootstrapped)
        run_cmd(AGNI_EXE, "check", boot_file, "--language=2026", "--cache-root", self.cache, expected=0)

    # ------------------------------------------------------------------
    # S09: Pinned Beta2026 corpus on two fresh clean caches
    # ------------------------------------------------------------------
    def test_s09_pinned_corpus_clean_cache_determinism(self):
        corpus = [
            ("s12_living", LIVING_S12_SRC),
            ("s46_wrappers", WRAPPERS_S46_SRC),
            ("s510_defaults", IN_RANGE_S510_SRC),
        ]
        for name, source in corpus:
            with self.subTest(program=name):
                src = self.write_file(f"s09_{name}.agni", source)
                cache_a = self.tmp / f"s09_{name}_cache_a"
                cache_b = self.tmp / f"s09_{name}_cache_b"
                build_a, run_a = self.build_and_run_file(src, cache=cache_a, language="2026", expected_rc=0, suffix="_a")
                build_b, run_b = self.build_and_run_file(src, cache=cache_b, language="2026", expected_rc=0, suffix="_b")
                self.assertEqual(build_a.returncode, build_b.returncode)
                self.assertEqual(build_a.stderr, build_b.stderr)
                self.assertNotIn("warning", build_a.stderr.lower(), f"unexpected warning in {name}:\n{build_a.stderr}")
                self.assertEqual(run_a.returncode, run_b.returncode)
                self.assertEqual(run_a.stdout, run_b.stdout)
                self.assertEqual(run_a.stderr, run_b.stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)

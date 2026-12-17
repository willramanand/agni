"""L5.4 tests: derived contract cards (JSON/HTML/LSP hover) and --check-conventions (LD-040)."""

import html.parser
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class HtmlCardParser(html.parser.HTMLParser):
    def __init__(self):
        super().__init__()
        self.stack = []
        self.void = {"meta", "br", "hr", "img", "input", "link"}
        self.in_card = 0
        self.in_item_id = None
        self.cards_by_id = {}

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        cls = values.get("class", "").split()
        if tag == "section" and "item" in cls and "id" in values:
            self.in_item_id = values["id"]
        if tag == "div" and "contract-card" in cls and self.in_item_id:
            self.in_card += 1
            self.cards_by_id.setdefault(self.in_item_id, "")
        if tag not in self.void:
            self.stack.append(tag)

    def handle_data(self, data):
        if self.in_card and self.in_item_id:
            self.cards_by_id[self.in_item_id] += data

    def handle_endtag(self, tag):
        assert self.stack and self.stack[-1] == tag, f"</{tag}> closes {self.stack[-1:]}"
        self.stack.pop()
        if tag == "div" and self.in_card:
            self.in_card -= 1
        elif tag == "section" and self.in_item_id:
            self.in_item_id = None


def send_lsp(proc, payload):
    body = json.dumps(payload).encode("utf-8")
    header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
    proc.stdin.write(header + body)
    proc.stdin.flush()


def recv_lsp(proc):
    headers = {}
    while True:
        line = proc.stdout.readline()
        if not line:
            raise EOFError("unexpected EOF from LSP")
        if line in (b"\r\n", b"\n"):
            break
        k, _, v = line.decode("ascii").partition(":")
        headers[k.strip().lower()] = v.strip()
    length = int(headers["content-length"])
    raw = proc.stdout.read(length)
    return json.loads(raw.decode("utf-8"))


def lsp_request(proc, req_id, method, params):
    send_lsp(proc, {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
    while True:
        msg = recv_lsp(proc)
        if msg.get("id") == req_id:
            return msg


def lsp_pos(text, needle):
    idx = text.index(needle)
    before = text[:idx]
    line = before.count("\n")
    col = idx - (before.rfind("\n") + 1)
    return {"line": line, "character": col}


LOCK_PROBES = """
/// Wait for the mutex.
pub fn lock_read(m: &Mutex<u32>): u32 {
    let g = m.lock();
    return *g.get();
}

/// Try once without waiting.
pub fn probe_free(m: &Mutex<u32>): void {
    discard m.lock_if_free();
}

/// A user's method with the same name.
pub struct Local { pub value: u32; }
/// Read with no synchronization.
pub fn Local.lock(self: &Self): u32 { return self.value; }
"""


GOLDEN_SOURCE = """/// Golden fixture for L5.4 derived contract cards.
module golden_cards;

import std::collection::ArrayList;
import std::memory::{AllocRef, Allocator, Layout};
import std::memory::core as mem;
import std::shared::Shared;
import std::string::String;
import std::sync::Mutex;
import std::task;
import std::thread;
import std::time::Duration;

/// 2D point value.
pub struct Point {
    /// X coordinate.
    pub x: i32;
    /// Y coordinate.
    pub y: i32;
}

/// Pure interface.
pub interface PureCheck {
    /// Returns true if valid.
    fn valid(self: &Self): bool;
}

/// Non-allocating value constructor.
pub fn Point.new(x: i32, y: i32): Point {
    return Point { x: x, y: y };
}

/// Non-allocating empty collection constructor wrapper.
pub fn empty_list(): ArrayList<u8> {
    return ArrayList<u8>.new();
}

/// Non-allocating empty string constructor wrapper.
pub fn empty_string(): String {
    return String.new();
}

/// Explicit heap allocation via `new Point`.
pub fn alloc_point(x: i32, y: i32): own Point {
    return new Point { x: x, y: y };
}

/// Heap-allocated shared local reference (`!Transfer`).
pub fn make_shared(v: u32): Shared<u32> {
    return Shared<u32>.new(v);
}

/// Allocating string constructor wrapper.
pub fn make_text(): String {
    return String.from("agni");
}

/// Pre-allocated list wrapper (`with_capacity`).
pub fn sized_list(n: usize): ArrayList<u8> {
    return ArrayList<u8>.with_capacity(n);
}

/// Allocator-parameterized constructor (`using`).
pub fn in_list(alloc: AllocRef): ArrayList<u8> {
    return ArrayList<u8>.using(move alloc);
}

/// Panic-free wrapping arithmetic.
pub fn wrap_add(a: u32, b: u32): u32 {
    return a +% b;
}

/// Checked arithmetic that may panic on overflow.
pub fn checked_add(a: i32, b: i32): i32 {
    return a + b;
}

""" + LOCK_PROBES + """

/// Blocking OS thread sleep.
pub fn pause_ms(): void {
    thread::sleep(Duration.from_millis(1));
}

/// Panic-free, allocation-free transferable async fn.
pub async fn plain_async(x: u32): u32 {
    return x +% 1;
}

/// Regression test: blocking via non-extern std::task::block_on_spin.
pub fn spin_run(x: u32): u32 {
    return task::block_on_spin(plain_async(x));
}

/// Regression test: mutually recursive allocator partner declared before mut_b.
pub fn mut_a(n: i32): own Point {
    if (n > 0) {
        let prev = mut_b(n - 1);
        discard move prev;
    }
    return new Point { x: n, y: 0 };
}

/// Regression test: calls mut_a while mut_a is still active on first visit.
pub fn mut_b(n: i32): own Point {
    return mut_a(n - 1);
}

/// Local non-Transfer async fn.
@task::local
pub async fn local_async(s: Shared<u32>): u32 {
    return *s.get();
}

fn main(): void {}
"""


class L54ContractCardsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l5_4-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def test_wait_contracts_across_targets(self):
        src = self.root / "probe.agni"
        src.write_text("module probe;\nimport std::sync::Mutex;\n" + LOCK_PROBES, encoding="utf-8")
        for target, backend in (("linux-x64", "posix"), ("macos-arm64", "posix"), ("windows-x64", "windows")):
            with self.subTest(target=target):
                result = subprocess.run(
                    [str(AGNIC), "doc", str(src), "--target", target, "--format", "json"],
                    cwd=self.root, env=self.env, capture_output=True, text=True, timeout=120,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                cards = {
                    item["id"]: item["contract"]["blocks"]
                    for mod in json.loads(result.stdout)["modules"]
                    for item in mod["items"] if "contract" in item
                }
                self.assertEqual(cards["probe::lock_read"], "may")
                self.assertEqual(cards["probe::probe_free"], "no")
                self.assertEqual(cards["probe::Local.lock"], "no")
                self.assertEqual(cards[f"std::sys::{backend}::futex_wait"], "may")
                self.assertEqual(cards[f"std::sys::{backend}::futex_wake"], "no")

    def test_doc_json_and_html_100_percent_pub_fn_contracts(self):
        src = self.root / "main.agni"
        src.write_text(GOLDEN_SOURCE, encoding="utf-8")

        res = subprocess.run(
            [str(AGNIC), "doc", str(src), "--format", "json"],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        data = json.loads(res.stdout)

        pub_fn_count = 0
        golden_seen = {}
        for mod in data["modules"]:
            for item in mod["items"]:
                if item["visibility"] == "pub" and item["kind"] in ("fn", "method"):
                    pub_fn_count += 1
                    self.assertIn("contract", item, item["id"])
                    c = item["contract"]
                    self.assertEqual(set(c.keys()), {"alloc", "panics", "blocks", "thread"}, item["id"])
                    self.assertIn(c["alloc"], ("no", "may", "yes"), item["id"])
                    self.assertIn(c["panics"], ("no", "may", "yes"), item["id"])
                    self.assertIn(c["blocks"], ("no", "may", "yes"), item["id"])
                    self.assertIn(c["thread"], ("any", "transfer", "local"), item["id"])
                if item["id"].startswith("golden_cards::"):
                    golden_seen[item["id"]] = item.get("contract")

        std_shared = Path(__file__).resolve().parents[1] / "stdlib" / "std" / "shared.agni"
        std_res = subprocess.run(
            [str(AGNIC), "doc", str(std_shared), "--format", "json"],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(std_res.returncode, 0, std_res.stderr)
        std_data = json.loads(std_res.stdout)
        for mod in std_data["modules"]:
            for item in mod["items"]:
                if item["visibility"] == "pub" and item["kind"] in ("fn", "method"):
                    pub_fn_count += 1
                    self.assertIn("contract", item, item["id"])
                    c = item["contract"]
                    self.assertEqual(set(c.keys()), {"alloc", "panics", "blocks", "thread"}, item["id"])
                    self.assertIn(c["alloc"], ("no", "may", "yes"), item["id"])
                    self.assertIn(c["panics"], ("no", "may", "yes"), item["id"])
                    self.assertIn(c["blocks"], ("no", "may", "yes"), item["id"])
                    self.assertIn(c["thread"], ("any", "transfer", "local"), item["id"])
                if item["id"] == "std::shared::Shared.new":
                    golden_seen[item["id"]] = item.get("contract")

        std_task = Path(__file__).resolve().parents[1] / "stdlib" / "std" / "task.agni"
        task_res = subprocess.run(
            [str(AGNIC), "doc", str(std_task), "--format", "json"],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(task_res.returncode, 0, task_res.stderr)
        task_data = json.loads(task_res.stdout)
        for mod in task_data["modules"]:
            for item in mod["items"]:
                if item["id"] == "std::task::block_on_spin":
                    golden_seen[item["id"]] = item.get("contract")

        self.assertGreater(pub_fn_count, 50)

        # Golden assertions covering >= 10 representative pub fns (incl. alloc/non-alloc ctors + review regressions).
        expected_golden = {
            "golden_cards::Point.new": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::empty_list": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::empty_string": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::alloc_point": {"alloc": "yes", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::make_shared": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "local"},
            "golden_cards::make_text": {"alloc": "may", "panics": "may", "blocks": "no", "thread": "any"},
            "golden_cards::sized_list": {"alloc": "may", "panics": "may", "blocks": "no", "thread": "any"},
            "golden_cards::in_list": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::wrap_add": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::checked_add": {"alloc": "no", "panics": "may", "blocks": "no", "thread": "any"},
            "golden_cards::lock_read": {"alloc": "no", "panics": "may", "blocks": "may", "thread": "any"},
            "golden_cards::pause_ms": {"alloc": "no", "panics": "may", "blocks": "may", "thread": "any"},
            "golden_cards::plain_async": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
            "golden_cards::spin_run": {"alloc": "no", "panics": "no", "blocks": "may", "thread": "any"},
            "golden_cards::mut_a": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "any"},
            "golden_cards::mut_b": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "any"},
            "golden_cards::local_async": {"alloc": "no", "panics": "may", "blocks": "no", "thread": "local"},
            "std::shared::Shared.new": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "local"},
            "std::task::block_on_spin": {"alloc": "no", "panics": "no", "blocks": "may", "thread": "local"},
        }
        for sym_id, want in expected_golden.items():
            with self.subTest(golden=sym_id):
                self.assertEqual(golden_seen.get(sym_id), want)

        # Render HTML via package mode (`agni doc`) so package modules render even when stdlib is imported.
        pkg_golden = self.root / "pkg_golden"
        (pkg_golden / "src").mkdir(parents=True)
        (pkg_golden / "agni.toml").write_text(
            '[package]\nname = "pkg_golden"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        (pkg_golden / "src" / "main.agni").write_text(GOLDEN_SOURCE, encoding="utf-8")
        site = self.root / "site"
        html_res = subprocess.run(
            [str(AGNI), "doc", "--manifest-path", str(pkg_golden / "agni.toml"), "--out", str(site)],
            cwd=pkg_golden,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(html_res.returncode, 0, html_res.stderr)
        golden_page = site / "m" / "golden_cards.html"
        self.assertTrue(golden_page.exists(), list(site.rglob("*.html")))
        parser = HtmlCardParser()
        parser.feed(golden_page.read_text(encoding="utf-8"))
        parser.close()
        self.assertEqual(parser.stack, [])
        for fn_name in ("empty_list", "empty_string", "alloc_point", "make_shared", "wrap_add", "checked_add"):
            self.assertIn(fn_name, parser.cards_by_id, parser.cards_by_id)
            card_text = parser.cards_by_id[fn_name]
            self.assertIn("alloc:", card_text)
            self.assertIn("panics:", card_text)
            self.assertIn("blocks:", card_text)
            self.assertIn("thread:", card_text)
        self.assertIn("alloc: yes", parser.cards_by_id["alloc_point"])
        self.assertIn("alloc: no", parser.cards_by_id["empty_list"])
        self.assertIn("blocks: may", parser.cards_by_id["lock_read"])
        self.assertIn("blocks: no", parser.cards_by_id["probe_free"])

        # Also verify type page renders method contract cards (`Point.new`).
        point_page = site / "t" / "golden_cards.Point.html"
        self.assertTrue(point_page.exists())
        point_parser = HtmlCardParser()
        point_parser.feed(point_page.read_text(encoding="utf-8"))
        point_parser.close()
        self.assertIn("new", point_parser.cards_by_id)
        self.assertIn("alloc: no", point_parser.cards_by_id["new"])

    def test_lsp_hover_shows_contract_card_on_pub_fn(self):
        src = self.root / "main.agni"
        text = (
            "module main;\n"
            "import std::sync::Mutex;\n"
            + LOCK_PROBES +
            "pub struct Point { pub x: i32; pub y: i32; }\n"
            "/// Non-allocating ctor.\n"
            "pub fn Point.new(x: i32, y: i32): Point { return Point { x: x, y: y }; }\n"
            "/// Explicit heap alloc.\n"
            "pub fn heap_point(x: i32, y: i32): own Point { return new Point { x: x, y: y }; }\n"
            "/// Checked add.\n"
            "pub fn add_checked(a: i32, b: i32): i32 { return a + b; }\n"
            "fn main(): void {\n"
            "    let p = Point.new(1, 2);\n"
            "    let q = heap_point(p.x, p.y);\n"
            "    discard add_checked(q.x, q.y);\n"
            "    let m = Mutex<u32>.new(0);\n"
            "    discard lock_read(&m);\n"
            "    probe_free(&m);\n"
            "}\n"
        )
        src.write_text(text, encoding="utf-8")
        doc_uri = src.resolve().as_uri()
        proc = subprocess.Popen(
            [str(AGNI), "lsp"],
            cwd=self.root,
            env=self.env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            init = lsp_request(
                proc, 1, "initialize", {"processId": None, "rootUri": self.root.resolve().as_uri(), "capabilities": {}}
            )
            self.assertIn("result", init)
            send_lsp(proc, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
            send_lsp(
                proc,
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {"textDocument": {"uri": doc_uri, "languageId": "agni", "version": 1, "text": text}},
                },
            )

            def hover_at(needle):
                resp = lsp_request(
                    proc,
                    10,
                    "textDocument/hover",
                    {"textDocument": {"uri": doc_uri}, "position": lsp_pos(text, needle)},
                )
                return resp["result"]["contents"]["value"]

            h_ctor = hover_at("new(1, 2)")
            self.assertIn("Contract:", h_ctor)
            self.assertIn("`alloc=no`", h_ctor)
            self.assertIn("`panics=no`", h_ctor)
            self.assertIn("`blocks=no`", h_ctor)
            self.assertIn("`thread=any`", h_ctor)

            h_alloc = hover_at("heap_point(p.x")
            self.assertIn("Contract:", h_alloc)
            self.assertIn("`alloc=yes`", h_alloc)
            self.assertIn("`panics=no`", h_alloc)

            h_panic = hover_at("add_checked(q.x")
            self.assertIn("Contract:", h_panic)
            self.assertIn("`alloc=no`", h_panic)
            self.assertIn("`panics=may`", h_panic)

            self.assertIn("`blocks=may`", hover_at("lock_read(&m)"))
            self.assertIn("`blocks=no`", hover_at("probe_free(&m)"))

            lsp_request(proc, 99, "shutdown", {})
            send_lsp(proc, {"jsonrpc": "2.0", "method": "exit", "params": {}})
            proc.wait(timeout=10)
        finally:
            proc.kill()
            proc.communicate()

    def test_check_conventions_hidden_allocation_ld040(self):
        # 1. Clean package passes `agni doc --check-conventions`.
        clean_dir = self.root / "pkg_clean"
        (clean_dir / "src").mkdir(parents=True)
        (clean_dir / "agni.toml").write_text(
            '[package]\nname = "pkg_clean"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        (clean_dir / "src" / "main.agni").write_text(
            """/// Clean package.
module pkg_clean;

import std::collection::ArrayList;
import std::memory::{AllocRef, Allocator, Layout};

/// Clean value type.
pub struct Pair {
    /// First field.
    pub a: i32;
    /// Second field.
    pub b: i32;
}

/// Non-allocating value constructor.
pub fn Pair.new(a: i32, b: i32): Pair {
    return Pair { a: a, b: b };
}

/// Non-allocating empty buffer wrapper.
pub struct Buffer {
    bytes: ArrayList<u8>;
}

/// Non-allocating constructor.
pub fn Buffer.new(): Buffer {
    return Buffer { bytes: ArrayList<u8>.new() };
}

/// Explicit allocator constructor passes LD-040.
pub fn Buffer.using(alloc: AllocRef): Buffer {
    return Buffer { bytes: ArrayList<u8>.with_capacity_in(16, move alloc) };
}

/// Generic `<A: Allocator>` constructor passes LD-040 without false positive.
pub fn Pair.init<A: Allocator>(alloc: &A, a: i32, b: i32): own Pair {
    let layout = Layout.of<Pair>();
    discard alloc.alloc(layout);
    return new Pair { a: a, b: b };
}

/// Explicit `new Pair` allocation site.
pub fn alloc_pair(a: i32, b: i32): own Pair {
    return new Pair { a: a, b: b };
}

/// Entrypoint.
fn main(): void {
    let p = Pair.new(1, 2);
    let hp = alloc_pair(p.a, p.b);
    let b = Buffer.new();
    let heap = AllocRef.heap();
    let pi = Pair.init(&heap, 3, 4);
    let b2 = Buffer.using(AllocRef.heap());
    discard move hp;
    discard move pi;
    discard move b;
    discard move b2;
}
""",
            encoding="utf-8",
        )
        clean_res = subprocess.run(
            [str(AGNI), "doc", "--manifest-path", str(clean_dir / "agni.toml"), "--check-conventions", "--out", str(clean_dir / "doc-out")],
            cwd=clean_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(clean_res.returncode, 0, (clean_res.stdout, clean_res.stderr))
        self.assertTrue((clean_dir / "doc-out" / "index.html").exists())

        # 2. Hidden-allocation constructors fail `agni doc --check-conventions` with [LD040].
        bad_dir = self.root / "pkg_bad"
        (bad_dir / "src").mkdir(parents=True)
        (bad_dir / "agni.toml").write_text(
            '[package]\nname = "pkg_bad"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        (bad_dir / "src" / "main.agni").write_text(
            """/// Package with hidden allocations inside constructors.
module pkg_bad;

import std::collection::ArrayList;
import std::shared::Shared;

/// Buffer with hidden pre-allocation in `new`.
pub struct BadCache {
    bytes: ArrayList<u8>;
}

/// Violates LD-040: allocates inside `.new()`.
pub fn BadCache.new(): BadCache {
    return BadCache { bytes: ArrayList<u8>.with_capacity(64) };
}

/// Box hiding `new HiddenHeap` behind `.new()`.
pub struct HiddenHeap {
    /// Payload.
    pub v: i32;
}

/// Violates LD-040: hides `new HiddenHeap` inside `.new()`.
pub fn HiddenHeap.new(v: i32): own HiddenHeap {
    return new HiddenHeap { v: v };
}

/// Wrapper hiding `Shared.new`.
pub struct BadShared {
    inner: Shared<i32>;
}

/// Violates LD-040: hides `Shared.new` allocation inside `.new()`.
pub fn BadShared.new(v: i32): BadShared {
    return BadShared { inner: Shared<i32>.new(v) };
}

/// Generic wrapper hiding `with_capacity` inside `.new()`.
pub struct BadGeneric<T> {
    items: ArrayList<T>;
}

/// Violates LD-040 on generic constructor.
pub fn BadGeneric.new(): BadGeneric<T> {
    return BadGeneric<T> { items: ArrayList<T>.with_capacity(8) };
}

/// Entrypoint.
fn main(): void {
    let a = BadCache.new();
    let b = HiddenHeap.new(3);
    let c = BadShared.new(4);
    let d = BadGeneric<i32>.new();
    discard move a;
    discard move b;
    discard move c;
    discard move d;
}
""",
            encoding="utf-8",
        )
        bad_res = subprocess.run(
            [str(AGNI), "doc", "--manifest-path", str(bad_dir / "agni.toml"), "--check-conventions", "--out", str(bad_dir / "doc-out")],
            cwd=bad_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(bad_res.returncode, 0, (bad_res.stdout, bad_res.stderr))
        combined = bad_res.stdout + bad_res.stderr
        self.assertIn("LD040", combined, combined)
        for bad_ctor in ("BadCache.new", "HiddenHeap.new", "BadShared.new", "BadGeneric.new"):
            self.assertIn(bad_ctor, combined, combined)

        # Also verify `agni check --check-conventions` passes clean_dir and catches bad_dir.
        chk_clean = subprocess.run(
            [str(AGNI), "check", "--manifest-path", str(clean_dir / "agni.toml"), "--check-conventions"],
            cwd=clean_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(chk_clean.returncode, 0, (chk_clean.stdout, chk_clean.stderr))
        chk_bad = subprocess.run(
            [str(AGNI), "check", "--manifest-path", str(bad_dir / "agni.toml"), "--check-conventions"],
            cwd=bad_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(chk_bad.returncode, 0, (chk_bad.stdout, chk_bad.stderr))
        self.assertIn("LD040", chk_bad.stdout + chk_bad.stderr)

        # Verify direct compiler CLI passthrough: `agnic doc --check-conventions` and
        # `agnic check --check-conventions` (and build refusal E0005).
        cc_doc_clean = subprocess.run(
            [
                str(AGNIC),
                "doc",
                str(clean_dir / "src" / "main.agni"),
                "--check-conventions",
                "--out",
                str(clean_dir / "cc-doc.json"),
                "--cache-root",
                str(clean_dir / ".agni" / "cc-cache"),
            ],
            cwd=clean_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(cc_doc_clean.returncode, 0, (cc_doc_clean.stdout, cc_doc_clean.stderr))
        self.assertTrue((clean_dir / "cc-doc.json").exists())

        cc_doc_bad = subprocess.run(
            [
                str(AGNIC),
                "doc",
                str(bad_dir / "src" / "main.agni"),
                "--check-conventions",
                "--out",
                str(bad_dir / "cc-doc.json"),
                "--cache-root",
                str(bad_dir / ".agni" / "cc-cache"),
            ],
            cwd=bad_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(cc_doc_bad.returncode, 0, (cc_doc_bad.stdout, cc_doc_bad.stderr))
        cc_doc_out = cc_doc_bad.stdout + cc_doc_bad.stderr
        self.assertIn("LD040", cc_doc_out, cc_doc_out)
        for bad_ctor in ("BadCache.new", "HiddenHeap.new", "BadShared.new", "BadGeneric.new"):
            self.assertIn(bad_ctor, cc_doc_out, cc_doc_out)

        cc_chk_clean = subprocess.run(
            [
                str(AGNIC),
                "check",
                str(clean_dir / "src" / "main.agni"),
                "--check-conventions",
                "--cache-root",
                str(clean_dir / ".agni" / "cc-cache"),
            ],
            cwd=clean_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(cc_chk_clean.returncode, 0, (cc_chk_clean.stdout, cc_chk_clean.stderr))

        cc_chk_bad = subprocess.run(
            [
                str(AGNIC),
                "check",
                str(bad_dir / "src" / "main.agni"),
                "--check-conventions",
                "--format",
                "json",
                "--cache-root",
                str(bad_dir / ".agni" / "cc-cache"),
            ],
            cwd=bad_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(cc_chk_bad.returncode, 0, (cc_chk_bad.stdout, cc_chk_bad.stderr))
        chk_payload = json.loads(cc_chk_bad.stdout)
        self.assertIn("LD040", [d["code"] for d in chk_payload["diagnostics"]], chk_payload)

        cc_build_bad = subprocess.run(
            [
                str(AGNIC),
                "build",
                str(clean_dir / "src" / "main.agni"),
                "--check-conventions",
                "--format",
                "json",
                "--cache-root",
                str(clean_dir / ".agni" / "cc-cache"),
            ],
            cwd=clean_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(cc_build_bad.returncode, 0, (cc_build_bad.stdout, cc_build_bad.stderr))
        build_payload = json.loads(cc_build_bad.stdout)
        self.assertEqual([d["code"] for d in build_payload["diagnostics"]], ["E0005"], build_payload)


if __name__ == "__main__":
    arg = Path(sys.argv.pop(1)).resolve(strict=True)
    exe = ".exe" if os.name == "nt" else ""
    if arg.stem in ("agni", "crux"):
        AGNI = arg
        AGNIC = arg.with_name(("cruxc" if arg.stem == "crux" else "agnic") + exe)
    else:
        AGNIC = arg
        AGNI = arg.with_name(("crux" if arg.stem == "cruxc" else "agni") + exe)
    unittest.main()

"""Documentation, manual site, doc-links, rationale, syntax fixtures, editor manifests, and tooling unit integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_doc_examples_std() -> list[tuple[str, type[unittest.TestCase]]]:
    """ctest `doc-examples-std` (docs/history.md#crux-doc step 8): std's docs build and its examples run.

`agni doc` checks every doc comment of the std tree (missing docs / unknown tags are errors in std, D331)
and writes the JSON; the `@example` blocks of the `std` / `std::*` modules then run through
`test_manual.py --doc-json` with the std tree as module root, so examples can import std.
The std tree = the shipped `stdlib/`; ENTRY = a generated module importing every applicable std module (D554).
Usage: test_doc_examples_std.py AGNI WORK_DIR
"""

    import json
    import shutil
    import subprocess
    import sys
    from pathlib import Path

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    import test_manual as manual  # noqa: E402

    STD_ROOT = ROOT / "stdlib"


    def module_import(module: str) -> str:
        # Let the compiler select the ABI even when cross-compiling. The pure Windows
        # command-line parser and other portable submodules still run on every host.
        gate = {
            "std::sys::posix": '@target::family("posix")\n',
            "std::sys::windows": '@target::os("windows")\n',
        }.get(module, "")
        return f"{gate}import {module} as {module.replace('::', '_')};\n"


    def main(argv: list[str]) -> int:
        if len(argv) != 3:
            print(__doc__, file=sys.stderr)
            return 2
        cruxc, work = argv[1], Path(argv[2])
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)
        full = work / "doc.json"
        modules = sorted("::".join(p.relative_to(STD_ROOT).with_suffix("").parts)
                         for p in (STD_ROOT / "std").rglob("*.agni"))
        entry = work / "main.agni"
        # Aliased: several std modules share a last segment (`error`, `os`), which would collide.
        entry.write_text("module doc_entry;\n"
                         + "".join(module_import(m) for m in modules)
                         + "fn main() {}\n", encoding="utf-8")
        result = subprocess.run([cruxc, "doc", str(entry), "--format", "json", "--out", str(full),
                                 "--std-root", str(STD_ROOT / "std")],
                                capture_output=True, text=True, timeout=120)
        if result.returncode != 0:
            print(f"agni doc failed (exit {result.returncode}):\n{result.stderr}")
            return 1
        warnings = [line for line in result.stderr.splitlines() if ": warning W07" in line]
        if warnings:
            print("Unresolved documentation warnings in std")
            print("\n".join(warnings))
            return 1
        document = json.loads(full.read_text(encoding="utf-8"))
        std = [m for m in document["modules"] if m["path"] == "std" or m["path"].startswith("std::")]
        # This run compiles and executes examples on the host. Require the complete
        # portable tree and its native ABI, even when a module has no examples.
        foreign_abi = "std::sys::posix" if sys.platform == "win32" else "std::sys::windows"
        expected = set(modules) - {foreign_abi}
        actual = {module["path"] for module in std}
        if actual != expected:
            print(f"std doc modules missing: {sorted(expected - actual)}, unexpected: {sorted(actual - expected)}")
            return 1
        filtered = work / "std.json"
        filtered.write_text(json.dumps({**document, "modules": std}), encoding="utf-8")
        report = manual.run_doc_json(filtered, [cruxc], work / "run", module_root=STD_ROOT)
        for failure in report.failures:
            print(failure)
        print(f"{len(std)} std modules; {report.summary()}")
        if report.passed == 0 and not report.failures:
            print("no std example ran")
            return 1
        return 1 if report.failures else 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_doc_examples_std(self) -> None:
            rc = main(['doc_examples_std', str(get_compiler()), str(get_work_dir() / 'doc_examples_std')])
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("DocExamplesStdTests", _WrappedScriptTests)]


def _section_doc_links() -> list[tuple[str, type[unittest.TestCase]]]:
    """Self-test for scripts/check_doc_links.py bare doc-name rule (`README.md` in backticks, no path).

Usage: python -I tests/test_doc_links.py <work_dir>
Builds a tiny fake repo in work_dir: one real cited doc passes, one planted dead name fails.
"""
    import os
    import shutil
    import subprocess
    import sys

    SCRIPT = os.path.join(str(_AGNI_TESTS_DIR), "..", "scripts", "check_doc_links.py")


    def write(path, text):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(text)


    def run(root):
        proc = subprocess.run([sys.executable, "-I", SCRIPT, root], capture_output=True, text=True)
        return proc.returncode, proc.stdout


    def main():
        work = os.path.abspath(sys.argv[1])
        shutil.rmtree(work, ignore_errors=True)
        record = os.path.join(work, "docs", "architecture", "real-doc.md")
        header = "# Real\n\n> Status — proposed. Reviewed at `123456789`.\n"
        write(record, header)
        write(os.path.join(work, "docs", "manual", "01-tour.md"), "# Tour\n")
        write(os.path.join(work, "ROADMAP.md"), "Planned: `future-doc.md`.\n")
        page = os.path.join(work, "docs", "architecture", "cite.md")
        write(page, header + "\nSee `real-doc.md` \"Steps\" and `01-tour.md:3`.\n")
        code, out = run(work)
        if code != 0:
            print("FAIL: real names reported dead:\n" + out)
            return 1
        write(page, header + "\nSee `real-doc.md` and `planted-dead.md` \"one copy\".\n")
        code, out = run(work)
        if code != 1 or "doc planted-dead.md" not in out or "real-doc.md" in out:
            print(f"FAIL: planted dead name not caught (exit {code}):\n" + out)
            return 1
        write(page, header)
        for state in ("implemented", "accepted", "superseded", "historical"):
            write(record, header.replace("proposed", state))
            code, out = run(work)
            if code:
                print(f"FAIL: valid status {state} rejected\n" + out)
                return 1
        for text, expected in [
            ("# Missing\n", "expected architecture status"),
            (header.replace("proposed", "maybe"), "expected architecture status"),
            (header.replace("123456789", "main"), "review revision"),
            (header + "\nStatus: design\n", "conflicting architecture status"),
            (header + "\n[bad](file:///C:/old/README.md)\n", "machine-local link"),
        ]:
            write(record, text)
            code, out = run(work)
            if code != 1 or expected not in out:
                print(f"FAIL: did not detect {expected}\n" + out)
                return 1
        shutil.rmtree(work, ignore_errors=True)
        print("test_doc_links: ok")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_doc_links(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['doc_links', str(get_work_dir() / 'doc_links')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("DocLinksTests", _WrappedScriptTests)]


def _section_doc_site() -> list[tuple[str, type[unittest.TestCase]]]:
    """ctest doc-site (docs/history.md#crux-doc step 6): `agni doc --format html --out DIR`.

Golden-free structural checks: every expected page exists, every page parses, every relative
href names an existing page and an existing `id` anchor in it, `{@link}` / signatures / source
links land on the right targets, badges render.

usage: test_doc_site.py AGNI WORKDIR
"""

    import html.parser
    import json
    import re
    import shutil
    import subprocess
    import sys
    import unittest
    from pathlib import Path
    from urllib.parse import urldefrag

    ROOT = _AGNI_REPO_ROOT
    COMPILER = get_compiler()
    WORK = get_work_dir()
    sys.argv[1:] = sys.argv[3:]


    class Page(html.parser.HTMLParser):
        def __init__(self):
            super().__init__()
            self.ids: set[str] = set()
            self.hrefs: list[str] = []
            self.stack: list[str] = []
            self.void = {"meta", "br", "hr", "img", "input", "link"}

        def handle_starttag(self, tag, attrs):
            values = dict(attrs)
            if "id" in values:
                assert values["id"] not in self.ids, f"duplicate id {values['id']}"
                self.ids.add(values["id"])
            if tag == "a" and "href" in values:
                self.hrefs.append(values["href"])
            if tag not in self.void:
                self.stack.append(tag)

        def handle_endtag(self, tag):
            assert self.stack and self.stack[-1] == tag, f"</{tag}> closes {self.stack[-1:]}"
            self.stack.pop()


    def build_site(source: Path, out: Path) -> dict[str, tuple[Page, str]]:
        shutil.rmtree(out, ignore_errors=True)
        result = subprocess.run([COMPILER, "doc", source, "--format", "html", "--out", out],
                                capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert result.stdout == ""
        pages = {}
        for path in sorted(out.rglob("*.html")):
            text = path.read_text(encoding="utf-8")
            page = Page()
            page.feed(text)
            page.close()
            assert page.stack == [], f"{path}: unclosed {page.stack}"
            pages[path.relative_to(out).as_posix()] = (page, text)
        return pages


    def check_links(case: unittest.TestCase, pages: dict[str, tuple[Page, str]]):
        for name, (page, _) in pages.items():
            for href in page.hrefs:
                if href.startswith(("http://", "https://")):
                    continue
                target, anchor = urldefrag(href)
                resolved = (Path(name).parent / target).as_posix() if target else name
                parts = []
                for part in resolved.split("/"):
                    if part == "..":
                        case.assertTrue(parts, f"{name}: {href} leaves the site")
                        parts.pop()
                    elif part not in ("", "."):
                        parts.append(part)
                resolved = "/".join(parts)
                case.assertIn(resolved, pages, f"{name}: dangling link {href}")
                if anchor:
                    case.assertIn(anchor, pages[resolved][0].ids, f"{name}: dangling anchor {href}")


    class DocSiteTests(unittest.TestCase):
        def test_interface_method_collision(self):
            source = WORK / "driver.agni"
            source.parent.mkdir(exist_ok=True, parents=True)
            source.write_text("""module driver;
pub interface WireDriver {
    fn dialect(): i32;
}
/// Client. See {@link Client.dialect} and {@link Client.WireDriver.dialect}.
pub struct Client: WireDriver {}
/// A unique implementation can still be linked as {@link Unique.WireDriver.dialect}.
pub struct Unique: WireDriver {}
pub fn Unique::WireDriver.dialect(): i32 { return 3; }
/// Visible to direct callers.
pub fn Client.dialect(): i32 {
    return 1;
}
/// Visible through the interface.
pub fn Client::WireDriver.dialect(): i32 {
    return 2;
}
""", encoding="utf8")
            pages = build_site(source, WORK / "driver")
            check_links(self, pages)
            client, text = pages["t/driver.Client.html"]
            self.assertIn("dialect", client.ids)
            self.assertIn("WireDriver.dialect", client.ids)
            self.assertIn("Visible to direct callers.", text)
            self.assertIn("Visible through the interface.", text)
            unique, _ = pages["t/driver.Unique.html"]
            self.assertIn("dialect", unique.ids)
            self.assertNotIn("WireDriver.dialect", unique.ids)

        def test_ambiguous_interface_link(self):
            source = WORK / "pair.agni"
            source.parent.mkdir(exist_ok=True, parents=True)
            content = """module pair;
pub interface Left {
    fn read(): i32;
}
pub interface Right {
    fn read(): i32;
}
/// See {@link Both.Left.read} and {@link Both.Right.read}.
pub struct Both: Left, Right {}
pub fn Both::Right.read(): i32 { return 1; }
pub fn Both::Left.read(): i32 { return 2; }
"""
            source.write_text(content, encoding="utf8")
            pages = build_site(source, WORK / "pair")
            check_links(self, pages)
            page, _ = pages["t/pair.Both.html"]
            self.assertTrue({"Left.read", "Right.read"} <= page.ids)
            self.assertNotIn("read", page.ids)
            source.write_text(content.replace("Both.Right.read}", "Both.read}"), encoding="utf8")
            result = subprocess.run([COMPILER, "doc", source, "--format", "json"],
                                    capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 1)
            self.assertIn("E0705", result.stderr + result.stdout)

        def test_variant_and_method(self):
            source = WORK / "op.agni"
            source.parent.mkdir(exist_ok=True, parents=True)
            source.write_text("""module op;
import std::ops::Eq;
/// The {@link Binary.eq} value is distinct from the {@link Binary.eq()} operation.
pub enum Binary: u8 impl Eq, Copy {
    eq = 0,
    plus = 1,
}
/// Compare the two discriminants.
pub fn Binary.eq(other: &Self): bool {
    return self.raw() == other.raw();
}
""", encoding="utf8")
            pages = build_site(source, WORK / "ops")
            check_links(self, pages)
            page, text = pages["t/op.Binary.html"]
            self.assertTrue({"eq", "eq()"} <= page.ids)
            self.assertIn('href="../t/op.Binary.html#eq"><code>Binary.eq</code>', text)
            self.assertIn('href="../t/op.Binary.html#eq()"><code>Binary.eq()</code>', text)

        def test_source_shares_std_basename(self):
            source = WORK / "ops.agni"
            source.parent.mkdir(exist_ok=True, parents=True)
            source.write_text("""module ops;
import std::ops::Eq;
pub struct Own: Eq { value: i32; }
pub fn Own::Eq.eq(other: &Self): bool {
    return self.value == other.value;
}
""", encoding="utf8")
            pages = build_site(source, WORK / "shared-source")
            check_links(self, pages)
            self.assertIn("pub struct Own", pages["src/ops.agni.html"][1])
            self.assertIn("src/std/ops.agni.html", pages)

        def test_search_js_runs(self):
            """search.js with JS on (tests/doc_search_harness.js: node + fake DOM): box unhides, typed
        queries list prefix matches before substring ones, links carry data-root, Enter follows the
        first hit; without the index the box stays hidden."""
            node = shutil.which("node")
            if not node:
                self.skipTest("node not on PATH")
            site = WORK / "search"
            build_site(ROOT / "tests/doc/links/app.agni", site)
            harness = str(ROOT / "tests/doc_search_harness.js")

            def run(*args):
                result = subprocess.run([node, harness, str(site), *args], capture_output=True, text=True,
                                        encoding="utf-8", timeout=60)
                self.assertEqual(result.returncode, 0, result.stderr)
                return json.loads(result.stdout)

            out = run("../", "shi", "  SIDE ", "oint", "zzz", "")
            self.assertFalse(out["hidden"])
            queries = out["queries"]
            self.assertEqual(queries["shi"]["rows"][0][:1] + queries["shi"]["rows"][0][2:],
                             ["geo::shift", "../m/geo.html#shift"])
            # Summary = plain text ({@link} -> its text / label), not raw Markdown (C bench 4).
            self.assertEqual(queries["shi"]["rows"][0][1], " fn - Moves a point; see Point.x and the left side.")
            self.assertEqual(queries["shi"]["enter"], "../m/geo.html#shift")
            side = [row[0] for row in queries["  SIDE "]["rows"]]
            self.assertEqual(side, ["geo::Side", "geo::Side.left", "geo::Side.right"])  # prefix, then inner
            self.assertEqual(queries["  SIDE "]["rows"][0][1:], [" enum - Which way to go.", "../t/geo.Side.html"])
            self.assertEqual([row[0] for row in queries["oint"]["rows"]],
                             ["geo::Point", "geo::Point.x", "geo::Point.y"])
            for query in ("zzz", ""):
                self.assertEqual(queries[query], {"rows": [], "enter": None})
            root = run("", "width")["queries"]["width"]
            self.assertEqual(root["rows"], [["geo::width", " const - Grid width.", "m/geo.html#width"]])
            self.assertEqual(run("", "--no-index", "geo"), {"hidden": True, "queries": {"geo": {"rows": [], "enter": None}}})

        def test_links_fixture(self):
            pages = build_site(ROOT / "tests/doc/links/app.agni", WORK / "links")
            self.assertEqual(sorted(pages), [
                "all.html", "index.html", "m/app.html", "m/geo.html", "src/app.agni.html", "src/geo.agni.html",
                "t/geo.Point.html", "t/geo.Side.html"])
            check_links(self, pages)
            geo = pages["m/geo.html"][1]
            # {@link} -> anchors; a {@link} in a fence stays text; signature types linked.
            self.assertIn('<a href="../t/geo.Point.html#x"><code>Point.x</code></a>', geo)
            self.assertIn('<a href="../t/geo.Side.html#left">the left side</a>', geo)
            self.assertIn("{@link not_a_link_in_a_fence}", geo)
            self.assertIn('shift(p: <a href="../t/geo.Point.html">Point</a>', geo)
            self.assertIn('href="../src/geo.agni.html#L22">source</a>', geo)
            self.assertIn('<section class="item" id="shift">', geo)
            point = pages["t/geo.Point.html"][1]
            self.assertIn('<h2>Fields</h2>', point)
            self.assertIn('id="x"', point)
            app = pages["m/app.html"][1]
            self.assertIn('<a href="../t/geo.Side.html#right"><code>geo::Side.right</code></a>', app)
            self.assertIn('<span class="badge">private</span>', app)
            source = pages["src/geo.agni.html"][1]
            self.assertIn('<span id="L22"><a class="n" href="#L22">22</a>pub fn shift(', source)
            index = pages["index.html"][1]
            self.assertIn('<a href="m/geo.html"><code>geo</code></a>', index)
            # Step 7: A-Z index + search. Scripts are local files only (offline, no CDN); the box
            # starts hidden so the site works with JS off.
            everything = pages["all.html"][1]
            self.assertLess(everything.index("<code>app</code>"), everything.index("<code>geo::Point</code>"))
            self.assertIn('<a href="t/geo.Point.html#x"><code>geo::Point.x</code></a>', everything)
            self.assertIn('<input id="agni-search" type="search" placeholder="Search" '
                          'aria-label="Search" hidden>', index)
            self.assertIn('<script src="../search.js" data-root="../"></script>', geo)
            for _, text in pages.values():
                for src in re.findall(r'<script src="([^"]*)"', text):
                    self.assertFalse(src.startswith(("http:", "https:", "//")), src)
            rows = json.loads(re.sub(r",\n\];\n$", "]", (WORK / "links/search-index.js").read_text(
                encoding="utf-8").removeprefix("window.AGNI_SEARCH = ")))
            self.assertIn(["geo::shift", "fn", "Moves a point; see Point.x and the left side.",
                           "m/geo.html#shift"], rows)
            self.assertFalse([r for r in rows if "{@link" in r[2] or "`" in r[2]], rows)
            self.assertIn("<td>Moves a point; see Point.x and the left side.</td>", everything)
            self.assertEqual([r[0] for r in rows], sorted(r[0] for r in rows))
            self.assertTrue((WORK / "links/search.js").read_text(encoding="utf-8").startswith("(function"))

        def test_badges_methods_escaping(self):
            source = WORK / "badges" / "lib.agni"
            source.parent.mkdir(parents=True, exist_ok=True)
            source.write_text(
                "/// Badge cases.\nmodule lib;\n"
                "/// A box.\npub struct Item { /// The value.\n pub value: i32; }\n"
                "/// Reads `a < b`; see {@link Item}.\n/// @deprecated use something else\n"
                "pub fn Item.read(): i32 { return self.value; }\n"
                "/// Windows only.\n@target::os(\"windows\") pub fn native() {}\n"
                "/// Linux only.\n@target::os(\"linux\") pub fn native() {}\n"
                "/// Raw <b> is not in the subset.\npub fn raw() {}\n"
                "fn main() {}\n", encoding="utf-8")
            pages = build_site(source, WORK / "badges" / "site")
            check_links(self, pages)
            item = pages["t/lib.Item.html"][1]
            self.assertIn("<h2>Methods</h2>", item)
            self.assertIn('<section class="item" id="read">', item)
            self.assertIn('<span class="badge deprecated">deprecated</span>', item)
            self.assertIn("<code>a &lt; b</code>", item)
            self.assertIn('href="../src/lib.agni.html#L', item)
            lib = pages["m/lib.html"][1]
            self.assertTrue('<span class="badge">windows</span>' in lib or
                            '<span class="badge">linux</span>' in lib, lib)
            # A body outside the Markdown subset falls back to escaped text (D325).
            self.assertIn("Raw &lt;b&gt; is not in the subset.", lib)

        def test_stems_never_collide(self):
            # Review carry (D327): `Foo` / `foo` and `a b.agni` / `a_b.agni` must stay separate pages
            # on case-insensitive file systems; `[x]({@link T})` links in a Markdown link target.
            folder = WORK / "stems"
            shutil.rmtree(folder, ignore_errors=True)
            folder.mkdir(parents=True)
            (folder / "a_b.agni").write_text(
                "/// Helper.\nmodule a_b;\n/// One.\npub fn one(): i32 { return 1; }\n",
                encoding="utf-8")
            source = folder / "a b.agni"
            source.write_text(
                "/// Case pair. CRUXDOCLINK0Z stays text.\nmodule app;\nimport a_b;\n"
                "/// Upper; see [the lower one]({@link foo}).\npub struct Foo { pub x: i32; }\n"
                "/// Lower.\npub struct foo { pub y: i32; }\n"
                "fn main() { let v = a_b::one(); }\n", encoding="utf-8")
            pages = build_site(source, folder / "site")
            check_links(self, pages)
            types = sorted(name for name in pages if name.startswith("t/"))
            self.assertEqual(len({name.lower() for name in types}), 2, types)
            sources = sorted(name for name in pages if name.startswith("src/"))
            self.assertEqual(len({name.lower() for name in sources}), 2, sources)
            self.assertIn(f'href="../{types[1]}">the lower one</a>', pages["m/app.html"][1])
            self.assertIn("CRUXDOCLINK0Z stays text.", pages["index.html"][1])

        def test_crlf_and_nested_source_pages(self):
            # Debt (site tests): a CRLF source renders without `\r` and one `#L<n>` per line; a
            # module in a subdirectory gets a nested source page whose relative links still resolve.
            folder = WORK / "nested"
            shutil.rmtree(folder, ignore_errors=True)
            (folder / "util").mkdir(parents=True)
            (folder / "util" / "math.agni").write_bytes(
                b"/// Math.\nmodule util::math;\n/// Two.\npub fn two(): i32 { return 2; }\n")
            source = folder / "app.agni"
            source.write_bytes(b"/// App.\r\nmodule app;\r\nimport util::math;\r\n"
                               b"/// Entry.\r\nfn main() { let v = util::math::two(); }\r\n")
            pages = build_site(source, folder / "site")
            check_links(self, pages)
            self.assertIn("src/util/math.agni.html", pages)
            app_source = pages["src/app.agni.html"][1]
            self.assertNotIn(b"\r", (folder / "site/src/app.agni.html").read_bytes())  # read_text drops \r
            self.assertEqual(re.findall(r'<span id="(L\d+)">', app_source), [f"L{n}" for n in range(1, 6)])
            self.assertIn('<a class="n" href="#L5">5</a>fn main()', app_source)
            math = pages["src/util/math.agni.html"][1]
            self.assertIn('<script src="../../search.js" data-root="../../"></script>', math)
            self.assertIn('href="../src/util/math.agni.html#L4">source</a>', pages["m/util.math.html"][1])

        def test_cli_errors(self):
            source = ROOT / "tests/doc/links/app.agni"
            result = subprocess.run([COMPILER, "doc", source, "--format", "html"],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("--format html needs --out DIR", result.stderr)
            result = subprocess.run([COMPILER, "check", source, "--format", "html"],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)

    return [("DocSiteTests", DocSiteTests)]


def _section_manual_selftest() -> list[tuple[str, type[unittest.TestCase]]]:
    """Runner self-test for tests/test_manual.py (history.md#manual "Doc-test harness", fail-on-old).
Fixtures: tests/manual_fixtures/{pass,drift,output}. The pass / drift cases use the real agni; expect-output
uses a stub compiler because agni has no stdout channel yet (the runtime writes only stderr).
Usage: test_manual_selftest.py AGNI WORK_DIR [unittest args]"""
    import io
    import contextlib
    import json
    import os
    from pathlib import Path
    from unittest import mock
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    import test_manual as manual  # noqa: E402
    import test_diagnostic_registry as diagnostics  # noqa: E402

    FIXTURES = ROOT / "tests" / "manual_fixtures"
    AGNI = get_compiler()
    WORK = get_work_dir()
    STUB = """import sys
if sys.argv[1] == "run":
    sys.stdout.write("hello\\nworld\\n")
"""


    def run_real(docs: Path, sub: str):
        return manual.run_docs(docs, [AGNI], WORK / sub)


    class RunnerTests(unittest.TestCase):
        def test_every_attribute_passes(self):
            report = run_real(FIXTURES / "pass", "pass")
            self.assertEqual(report.failures, [])
            self.assertEqual((report.blocks, report.passed, report.ignored), (9, 8, 1))

        def test_drifted_blocks_fail(self):
            report = run_real(FIXTURES / "drift", "drift")
            lines = sorted(failure.split(": ")[0] for failure in report.failures)
            self.assertEqual(lines, ["drift.md:11", "drift.md:20", "drift.md:28", "drift.md:3", "drift.md:40",
                                     "drift.md:49"])
            self.assertEqual(report.passed, 0)

        def test_exit_code_follows_failures(self):
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(manual.main(["x", AGNI, str(WORK / "cli-pass"), "--docs", str(FIXTURES / "pass")]), 0)
                self.assertEqual(manual.main(["x", AGNI, str(WORK / "cli-drift"), "--docs", str(FIXTURES / "drift")]),
                                 1)

        def test_edited_expectation_fails(self):
            """fail-on-old: the passing fixture with one expectation edited must be reported."""
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                text = (FIXTURES / "pass" / "pass.md").read_text(encoding="utf-8")
                self.assertIn("expect-exit=42\nmodule fixture::exit", text)
                (docs / "edited.md").write_text(text.replace("expect-exit=42\nmodule fixture::exit",
                                                             "expect-exit=41\nmodule fixture::exit"),
                                                encoding="utf-8", newline="\n")
                report = run_real(docs, "edited")
            self.assertEqual(len(report.failures), 1)
            self.assertTrue(report.failures[0].startswith("edited.md:"), report.failures)
            self.assertIn("expected exit 41, got 42", report.failures[0])

        def test_limit_requires_immediate_matching_error(self):
            marker = "**Not yet (E0102)** An integer cannot initialize this binding.\n"
            bad = "module example;\nfn main() { let x: bool = 1; }\n"
            example = "```agni expect-error=E0102\n" + bad + "```\n"
            for label, text in {
                "no example": marker,
                "heading": marker + "## Next\n" + example,
                "paragraph": marker + "\nDifferent rule.\n" + example,
                "other fence": marker + "```text\nNote\n```\n" + example,
                "two claims": marker + marker + example,
                "wrong code": marker.replace("E0102", "E0103") + example,
                "ignore": marker + "```agni ignore\n" + bad + "```\n",
                "passing block": marker + "```agni\nmodule example; fn main() {}\n```\n",
                "wrong entry": marker + "```agni file=lib.agni\nmodule lib;\n```\n"
                                + "```agni file=main.agni\nmodule example; fn main() {}\n```\n",
                "malformed": "**Not yet (E1)** A limitation.\n" + example,
                "legacy": "Not yet: this feature.\n" + example,
                "unmarked": "These forms are not yet supported.\n" + example,
                "reversed": "Linear arrays are not implemented yet (E0901).\n" + example,
                "reversed support": "This spelling is not supported yet.\n" + example,
                "inline marker": "Rule. " + marker + example,
                "inline": "Text. Not yet (E0102): this feature.\n" + example,
            }.items():
                with self.subTest(case=label), tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                    docs = Path(raw)
                    (docs / "limit.md").write_text("# Limits\n\n" + text, encoding="utf-8")
                    report = run_real(docs, "limit")
                    self.assertTrue(any("limit.md:3: runner:" in f and "Not yet" in f
                                        for f in report.failures), report.failures)

        def test_limit_uses_file_group_entry_and_detects_lifted_rule(self):
            text = ("A change not yet built can leave output stale.\n"
                    "Quote `**Not yet (E0901)**` in the guide.\n"
                    "Quote `not implemented yet` in the guide.\n"
                    "| `E0610` | C binding feature not implemented yet | [17](17-c-interop.md) |\n"
                    "A reserved code is one the compiler does not yet issue.\n\n"
                    "```text\n**Not yet (E0001)** This is sample text.\n```\n\n"
                    "**Not yet (E0102)** This type cannot be\nused as a boolean.\n\n"
                    "```agni file=lib.agni\nmodule lib;\npub fn value(): i32 { return 1; }\n```\n\n"
                    "```agni file=main.agni expect-error=E0102\nmodule example;\nimport lib;\n"
                    "fn main() { let x: bool = lib::value(); }\n```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                path = Path(raw) / "limit.md"
                path.write_text(text, encoding="utf-8")
                report = run_real(path.parent, "limit-multi")
                self.assertEqual(report.failures, [])
                self.assertEqual(report.passed, 2)
                path.write_text(text.replace("x: bool", "x: i32"), encoding="utf-8")
                report = run_real(path.parent, "limit-lifted")
                self.assertEqual(report.failed, 2)
                self.assertIn("expected error E0102, check passed", report.failures[0])

        def test_unmarked_limit_prose(self):
            # The marker is mandatory even if prose wraps across physical lines.
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                path = Path(raw) / "limits.md"
                for paragraph in (
                    "This form is not available yet.",
                    "The formatter is not built yet (E0901).",
                    "The layout rule lands\nlater (E0901).",
                    "Closures follow in later stages.",
                    "The compiler accepts concrete types for now.",
                    "The operation is unsupported.",
                    "An iterator cannot\nbe written yet.",
                    "A field cannot be taken directly yet.",
                    "A generic function cannot become a `fn(..)`\npointer yet.",
                    "There is no `Output = X` bound syntax yet.",
                    "These types have no `Hash` conformance yet.",
                    "A view has no `ops::Eq` yet.",
                    "This feature is not\nyet supported.",
                    "This feature is not\nimplemented\nyet.",
                    "The platform is not in the compiler yet.",
                    "A feature is not yet available.",
                    "This is not supported.",
                ):
                    with self.subTest(prose=paragraph):
                        path.write_text("# Heading\n\n" + paragraph, encoding="utf-8")
                        _, errors = manual.parse_chapter(path)
                        self.assertEqual(len(errors), 1, errors)
                        self.assertIn("limits.md:3: runner: use **Not yet", errors[0])
                path.write_text(
                    "# What does not work yet\n\n"
                    "A directory does not exist yet. An edit not yet built changes options.\n"
                    "A slot holds no value yet. A reserved code is one the compiler does not yet issue.\n"
                    "These types agree, yet their names differ.\n\n"
                    "Quote `not available\nyet` and `for now` as text.\n"
                    "A file is not\n\nimplemented yet.\n"
                    "```text\nThe feature is not implemented yet.\n```\n",
                    encoding="utf-8")
                self.assertEqual(manual.parse_chapter(path)[1], [])

        def test_prose_ends_file_group(self):
            """bug carry: two multi-file examples split by prose are two groups, not one merged tree."""
            example = ("```agni file=lib/{n}.agni\nmodule lib::{n};\n\npub fn value(): i32 {{\n    return {v};\n}}\n```\n\n"
                       "```agni run expect-exit={v} file=main.agni\nmodule app;\n\nimport lib::{n};\n\n"
                       "fn main(): i32 {{\n    return {n}::value();\n}}\n```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                (docs / "groups.md").write_text("# t\n\n" + example.format(n="one", v=1) + "\nA second example:\n\n"
                                                + example.format(n="two", v=2), encoding="utf-8", newline="\n")
                report = run_real(docs, "groups")
            self.assertEqual(report.failures, [])
            self.assertEqual((report.blocks, report.passed), (4, 4))

        def test_rejected_block_ends_file_group(self):
            """bug carry: a block rejected for an unknown attr between two file= groups keeps them apart."""
            example = ("```agni file=lib/{n}.agni\nmodule lib::{n};\n\npub fn value(): i32 {{\n    return {v};\n}}\n```\n\n"
                       "```agni run expect-exit={v} file=main.agni\nmodule app;\n\nimport lib::{n};\n\n"
                       "fn main(): i32 {{\n    return {n}::value();\n}}\n```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                (docs / "rejected.md").write_text("# t\n\n" + example.format(n="one", v=1)
                                                  + "\n```agni bogus-attr\nmodule a;\n```\n\n"
                                                  + example.format(n="two", v=2), encoding="utf-8", newline="\n")
                report = run_real(docs, "rejected")
            self.assertEqual(len(report.failures), 1, report.failures)
            self.assertIn("bogus-attr", report.failures[0])
            self.assertEqual(report.passed, 4)

        def test_failed_group_and_rejected_block_are_counted(self):
            """fail-on-old: a failing file= group counted one failure (2 blocks), a rejected block no block."""
            group = ("```agni file=lib/one.agni\nmodule lib::one;\n\npub fn value(): i32 {\n    return 1;\n}\n```\n\n"
                     "```agni run expect-exit=7 file=main.agni\nmodule app;\n\nimport lib::one;\n\n"
                     "fn main(): i32 {\n    return one::value();\n}\n```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                (docs / "counts.md").write_text("# t\n\n" + group + "\n```agni bogus-attr\nmodule a;\n```\n",
                                                encoding="utf-8", newline="\n")
                report = run_real(docs, "counts")
            self.assertEqual(len(report.failures), 2, report.failures)
            self.assertEqual((report.blocks, report.passed, report.failed), (3, 0, 3))
            self.assertEqual(report.summary(), "3 blocks, 0 pass, 3 fail, 0 ignored, 0 vendor-skipped")

        def test_vendor_attr_checks_only_when_not_installed(self):
            """vendor=: a missing library -> check only (a wrong exit still passes, counted vendor-skipped); all
        installed -> the block runs (the wrong exit fails); vendor= without a run mode / bad names rejected."""
            text = ("# t\n\n```agni run expect-exit=41 vendor=zstd,lz4\nmodule a;\n\nfn main(): i32 {\n    return 42;\n}\n```\n\n"
                    "```agni vendor=zstd\nmodule b;\n```\n\n"
                    "```agni run vendor=Bad/../x\nmodule c;\n\nfn main() {\n}\n```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "vendor.md").write_text(text, encoding="utf-8", newline="\n")
                root = Path(raw) / "vendor"
                (root / "zstd").mkdir(parents=True)
                (root / "zstd" / "DEPS").write_text("", encoding="utf-8")
                with mock.patch.dict(os.environ, {"AGNI_INTERNAL_VENDOR_ROOT": str(root)}):
                    skipped = run_real(docs, "vendor-missing")  # lz4 missing
                    (root / "lz4").mkdir()
                    (root / "lz4" / "DEPS").write_text("", encoding="utf-8")
                    installed = run_real(docs, "vendor-installed")
            self.assertEqual((skipped.passed, skipped.vendor_skipped), (1, 1), skipped.failures)
            self.assertEqual(len(skipped.notes), 1)
            self.assertIn("vendor skip: run needs vendored lz4, not installed under", skipped.notes[0])
            joined = "\n".join(skipped.failures)
            self.assertEqual(len(skipped.failures), 2, skipped.failures)
            self.assertIn("vendor= needs a run mode", joined)
            self.assertIn("want LIB[,LIB...]", joined)
            self.assertEqual((installed.passed, installed.vendor_skipped, installed.notes), (0, 0, []))
            self.assertIn("expected exit 41, got 42", installed.failures[0])

        def test_contradictory_attrs_are_rejected(self):
            """fail-on-old: `compile run` and a repeated file= path in one group were accepted."""
            one = "module lib::one;\n\npub fn value(): i32 {\n    return 1;\n}\n"
            main = "module app;\n\nimport lib::one;\n\nfn main(): i32 {\n    return one::value();\n}\n"
            text = ("# t\n\n```agni compile run\nmodule a;\n\nfn main() {\n}\n```\n\n"
                    "```agni ignore expect-error=E0102\nmodule a;\n```\n\n"
                    f"```agni file=lib/one.agni\n{one}```\n\n```agni file=lib/one.agni\n{one}```\n\n"
                    f"```agni run expect-exit=1 file=main.agni\n{main}```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                (docs / "contra.md").write_text(text, encoding="utf-8", newline="\n")
                report = run_real(docs, "contra")
            joined = "\n".join(report.failures)
            self.assertEqual(len(report.failures), 3, report.failures)
            self.assertIn("compile cannot combine with run", joined)
            self.assertIn("ignore cannot combine with expect-error", joined)
            self.assertIn("duplicate file= path 'lib/one.agni'", joined)
            self.assertEqual((report.blocks, report.passed, report.ignored), (5, 0, 0))

        def test_expect_output_against_stub(self):
            WORK.mkdir(parents=True, exist_ok=True)
            stub = WORK / "stub_agni.py"
            stub.write_text(STUB, encoding="utf-8")
            report = manual.run_docs(FIXTURES / "output", [sys.executable, "-I", str(stub)], WORK / "output")
            self.assertEqual(report.passed, 1)
            self.assertEqual(len(report.failures), 1)
            self.assertIn("stdout mismatch", report.failures[0])

        def test_expect_panic_needs_the_panic_line(self):
            """fail-on-old: `: TEXT` anywhere in stderr passed; only a `FILE:L:C: P000N: TEXT` line is a panic."""
            WORK.mkdir(parents=True, exist_ok=True)
            block = manual.Block("p.md", 1, {"run": None, "expect-panic": "integer overflow"}, "")

            def verdict(name: str, stderr: str):
                stub = WORK / f"{name}.py"
                stub.write_text(f"import sys\nsys.stderr.write({stderr!r})\nsys.exit(1)\n", encoding="utf-8")
                return manual.check_block([sys.executable, "-I", str(stub)], "run", block, "main.agni", [], WORK, WORK)

            self.assertIsNone(verdict("panic_line", "main.agni:4:18: P0001: integer overflow\n"))
            self.assertIsNone(verdict("panic_path", "C:\\x\\main.agni:4:18: P0001: integer overflow\n"))
            self.assertIn("expected panic", verdict("diagnostic", "main.agni:1:1: E0102: note: integer overflow\n"))
            self.assertIn("expected panic", verdict("noise", "x: integer overflow\n"))

        def test_runner_errors(self):
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                (docs / "bad.md").write_text(
                    "# t\n\n```output\norphan\n```\n\n```agni run expect-output\nmodule a;\n```\n\n"
                    "```agni expect-error=E0102 run\nmodule a;\n```\n\n```agni file=../x.agni\nmodule a;\n```\n\n"
                    "```agni\nunterminated\n", encoding="utf-8", newline="\n")
                report = run_real(docs, "errors")
            text = "\n".join(report.failures)
            for needle in ("without a preceding expect-output", "has no ```output block", "cannot combine",
                           "bad file= path", "unterminated code fence"):
                self.assertIn(needle, text)

        def bounded(self, name: str, value):
            old = getattr(manual, name)
            setattr(manual, name, value)
            self.addCleanup(setattr, manual, name, old)

        def test_block_cap_and_total_budget_stop_the_run(self):
            """hardening debt: a run had no block cap and no whole-run time budget."""
            self.bounded("MAX_BLOCKS", 3)
            report = run_real(FIXTURES / "pass", "capped")
            self.assertEqual(len(report.failures), 1, report.failures)
            self.assertIn("more than 3 blocks; stopped", report.failures[0])
            self.assertEqual(report.passed, 0)
            self.bounded("MAX_BLOCKS", 5000)
            self.bounded("TOTAL_BUDGET", -1)
            report = run_real(FIXTURES / "pass", "budget")
            self.assertEqual(len(report.failures), 1, report.failures)
            self.assertIn("total time budget -1s exceeded", report.failures[0])

        def test_hung_compiler_times_out(self):
            self.bounded("TIMEOUT", 1)
            WORK.mkdir(parents=True, exist_ok=True)
            stub = WORK / "hang.py"
            stub.write_text("import time\ntime.sleep(30)\n", encoding="utf-8")
            block = manual.Block("h.md", 1, {"run": None}, "")
            reason = manual.check_block([sys.executable, "-I", str(stub)], "run", block, "main.agni", [], WORK, WORK)
            self.assertEqual(reason, "timed out after 1s")

        def test_multi_file_group_failures(self):
            """A broken imported file fails the whole group at the entry line; expect-error sees its code."""
            lib = "```agni file=lib/one.agni\nmodule lib::one;\n\npub fn value(): i32 {\n    return true;\n}\n```\n\n"
            main = ("```agni {mode} file=main.agni\nmodule app;\n\nimport lib::one;\n\n"
                    "fn main(): i32 {{\n    return one::value();\n}}\n```\n")
            missing = ("```agni file=lib/one.agni\nmodule lib::one;\n```\n\n```agni run file=main.agni\nmodule app;\n\n"
                       "import lib::two;\n\nfn main() {\n}\n```\n")
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                docs = Path(raw)
                (docs / "multi.md").write_text("# t\n\n" + lib + main.format(mode="run") + "\nNext:\n\n" + lib
                                               + main.format(mode="expect-error=E0102") + "\nMissing:\n\n" + missing,
                                               encoding="utf-8", newline="\n")
                report = run_real(docs, "multi")
            self.assertEqual(len(report.failures), 2, report.failures)
            self.assertRegex(report.failures[0], r"^multi\.md:11: run file=main\.agni: FAIL expected exit 0")
            self.assertRegex(report.failures[1], r"^multi\.md:\d+: run file=main\.agni: FAIL expected exit 0")
            self.assertEqual((report.blocks, report.passed, report.failed), (6, 2, 4))


    class DocJsonTests(unittest.TestCase):
        """history.md#crux-doc "`@example` doc-tests": `agni doc --format json` examples[] run by --doc-json."""

        def doc_json(self, source: Path, out: Path) -> Path:
            out.parent.mkdir(parents=True, exist_ok=True)
            result = subprocess.run([AGNI, "doc", str(source), "--format", "json", "--out", str(out)],
                                    capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            return out

        def test_fixture_examples_pass(self):
            path = self.doc_json(FIXTURES / "doc" / "examples.agni", WORK / "docjson" / "examples.json")
            lines = [(e["line"], e["attrs"]) for m in json.loads(path.read_text(encoding="utf-8"))["modules"]
                     for owner in [m, *m["items"]] for e in owner["examples"]]
            self.assertEqual(lines, [(4, "run expect-exit=3"), (18, ""), (25, "expect-error=E0102"), (40, "ignore")])
            report = manual.run_doc_json(path, [AGNI], WORK / "docjson-pass")
            self.assertEqual(report.failures, [])
            self.assertEqual((report.blocks, report.passed, report.ignored), (4, 3, 1))
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(manual.main(["x", AGNI, str(WORK / "docjson-cli"), "--doc-json", str(path)]), 0)

        def test_option_without_value_is_a_usage_error(self):
            # Was an IndexError traceback when the option was the last argument.
            for option in ("--module-root", "--doc-json", "--docs"):
                with self.subTest(option=option), contextlib.redirect_stderr(io.StringIO()) as err:
                    self.assertEqual(manual.main(["x", AGNI, str(WORK / "usage"), option]), 2)
                    self.assertIn(f"missing value after {option}", err.getvalue())

        def test_edited_example_fails_at_its_line(self):
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                source = Path(raw) / "edited.agni"
                text = (FIXTURES / "doc" / "examples.agni").read_text(encoding="utf-8")
                source.write_text(text.replace("expect-exit=3", "expect-exit=4"), encoding="utf-8", newline="\n")
                path = self.doc_json(source, Path(raw) / "edited.json")
                report = manual.run_doc_json(path, [AGNI], WORK / "docjson-edited")
            self.assertEqual(len(report.failures), 1, report.failures)
            self.assertTrue(report.failures[0].startswith("edited.agni:4: run expect-exit=4: FAIL"), report.failures)

        def test_output_fence_and_runner_errors(self):
            with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
                source = Path(raw) / "out.agni"
                source.write_text("/// M.\n///\n/// @example run expect-output\n/// ```agni\n/// module a;\n/// ```\n"
                                  "/// ```output\n/// hello\n/// world\n/// ```\n/// @example run expect-output\n"
                                  "/// ```agni\n/// module b;\n/// ```\n/// @example bogus\n/// ```agni\n/// module c;\n"
                                  "/// ```\nmodule out;\n\nfn main() {}\n", encoding="utf-8", newline="\n")
                path = self.doc_json(source, Path(raw) / "out.json")
                examples = json.loads(path.read_text(encoding="utf-8"))["modules"][0]["examples"]
                self.assertEqual([e["output"] for e in examples], ["hello\nworld\n", None, None])
                WORK.mkdir(parents=True, exist_ok=True)
                stub = WORK / "stub_agni.py"
                stub.write_text(STUB, encoding="utf-8")
                report = manual.run_doc_json(path, [sys.executable, "-I", str(stub)], WORK / "docjson-out")
            self.assertEqual(report.passed, 1, report.failures)
            text = "\n".join(report.failures)
            self.assertIn("out.agni:12: runner: expect-output example has no ```output block", text)
            self.assertIn("out.agni:16: runner: unknown attribute 'bogus'", text)

        def test_deep_and_colliding_files_get_short_distinct_dirs(self):
            # Old code: the sanitized path was one directory name (> 255 chars -> mkdir OSError) and
            # `a/b.agni` + `a_b.agni` shared a directory.
            deep = "d/" * 150 + "m.agni"
            document = {"modules": [{"examples": [
                {"file": deep, "line": 3, "attrs": "run", "code": "module m;\n", "output": None},
                {"file": "a/b.agni", "line": 3, "attrs": "run", "code": "module a;\n", "output": None},
                {"file": "a_b.agni", "line": 3, "attrs": "run", "code": "module b;\n", "output": None}]}]}
            WORK.mkdir(parents=True, exist_ok=True)
            path = WORK / "deep.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            stub = WORK / "stub_agni.py"
            stub.write_text(STUB, encoding="utf-8")
            work = WORK / "docjson-deep"
            report = manual.run_doc_json(path, [sys.executable, "-I", str(stub)], work)
            self.assertEqual(report.failures, [])
            self.assertEqual(report.passed, 3)
            dirs = sorted(p.name for p in work.iterdir() if p.name != "cache")
            self.assertEqual(len(dirs), 3, dirs)
            self.assertTrue(all(len(name) <= 16 for name in dirs), dirs)


    class CodeIndexTests(unittest.TestCase):
        """Drift check: every E/P/W diagnostic code in src/ + runtime/ is listed in the ch. 13 code index."""

        def test_every_source_code_is_indexed(self):
            found = {code for _, source in diagnostics.sources(ROOT) for code in diagnostics.CODE.findall(source)}
            text = (ROOT / "docs" / "manual" / "13-diagnostics.md").read_text(encoding="utf-8")
            indexed = set(re.findall(r"^\| `([EPWF][0-9]{4})`", text, re.M))
            self.assertGreater(len(found), 30)
            self.assertEqual(sorted(found - indexed), [], "code in src/ or runtime/ missing from the ch. 13 index")

    return [("RunnerTests", RunnerTests), ("DocJsonTests", DocJsonTests), ("CodeIndexTests", CodeIndexTests)]


def _section_manual_site() -> list[tuple[str, type[unittest.TestCase]]]:
    """Smoke test for scripts/build_manual.py (history.md#manual "Site build"): the real manual builds to a temp dir, every
chapter page exists, no chapter link dangles; a dangling link / raw HTML in a chapter is a build error.
Usage: test_manual_site.py [unittest args]"""
    from pathlib import Path
    import json
    import re
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import build_manual  # noqa: E402
    import gen_diagnostic_index  # noqa: E402

    DOCS = ROOT / "docs" / "manual"


    class SiteTests(unittest.TestCase):
        def test_every_chapter_page_exists_and_links_resolve(self):
            with tempfile.TemporaryDirectory() as raw:
                out = Path(raw)
                written = build_manual.build(DOCS, out)
                chapters = sorted(p.name[:-3] + ".html" for p in DOCS.glob("[0-9][0-9]-*.md"))
                self.assertGreaterEqual(len(chapters), 13)
                for page in ["index.html", *chapters]:
                    self.assertIn(page, written)
                    self.assertTrue((out / page).is_file(), page)
                pages = {page: (out / page).read_text(encoding="utf-8") for page in written}
                ids = {page: set(re.findall(r' id="([^"]+)"', text)) for page, text in pages.items()}
                for page, text in pages.items():
                    for target, anchor in re.findall(r'href="([^"#:]*)#([^"]+)"', text):
                        self.assertIn(anchor, ids[target or page], f"{page}: broken link {target}#{anchor}")
                    for href in re.findall(r'href="([^"#]+\.html)(?:#[^"]*)?"', text):
                        self.assertTrue((out / href).is_file(), f"{page}: dangling link {href}")
                    self.assertNotIn("http://", text.replace("http://www.w3.org", ""))
                    self.assertNotRegex(text, r"<(script|link)\b|src=")
                    # an unconverted `[label](target)` shows up as literal `](` outside code, and
                    # CSS `@import` is only disallowed outside `<pre>` / `<code>` (C interop code may show `@import`).
                    prose = re.sub(r"<pre>.*?</pre>|<code[^>]*>.*?</code>", "", text, flags=re.S)
                    self.assertNotRegex(prose, r"@import")
                    self.assertNotIn("](", prose, f"{page}: unconverted markdown link")

                source = (ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8")
                for code, _, numbers in gen_diagnostic_index.entries(source):
                    for number in numbers:
                        (chapter,) = DOCS.glob(f"{number.zfill(2)}-*.md")
                        _, _, anchor = gen_diagnostic_index.chapter_info(DOCS, chapter.name, code)
                        if anchor:
                            self.assertIn(anchor, ids[build_manual.html_name(chapter.name)],
                                          f"{code}: broken link {chapter.name}#{anchor}")

                lang, compiler = build_manual.versions()
                index = pages["index.html"]
                self.assertIn(f"Agni {lang}, compiler {compiler}", index)

        def build_one(self, text: str):
            with tempfile.TemporaryDirectory() as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "README.md").write_text("# Index\n\n[one](01-one.md)\n", encoding="utf-8", newline="\n")
                (docs / "01-one.md").write_text(text, encoding="utf-8", newline="\n")
                return build_manual.build(docs, Path(raw) / "out")

        def build_one_html(self, text: str) -> str:
            with tempfile.TemporaryDirectory() as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "README.md").write_text("# Index\n\n[one](01-one.md)\n", encoding="utf-8", newline="\n")
                (docs / "01-one.md").write_text(text, encoding="utf-8", newline="\n")
                build_manual.build(docs, Path(raw) / "out")
                return (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")

        def test_dangling_chapter_link_is_an_error(self):
            with self.assertRaisesRegex(build_manual.BuildError, "01-one.md:3: dangling chapter link"):
                self.build_one("# One\n\nsee [two](02-two.md)\n")

        def test_raw_html_and_unknown_markdown_are_errors(self):
            with self.assertRaisesRegex(build_manual.BuildError, "raw HTML"):
                self.build_one("# One\n\ntext <div>x</div>\n")
            with self.assertRaisesRegex(build_manual.BuildError, "images"):
                self.build_one("# One\n\n![a](b.png)\n")

        def test_c_interop_at_import_in_code_vs_resource_import(self):
            # Positive fixture: `@import` inside a fenced or inline code block is allowed.
            one_html = self.build_one_html(
                "# One\n\nUse `@import` in code:\n\n```c\n@import Foundation;\n```\n"
            )
            self.assertIn("@import Foundation;", one_html)
            prose = re.sub(r"<pre>.*?</pre>|<code[^>]*>.*?</code>", "", one_html, flags=re.S)
            self.assertNotRegex(prose, r"@import")

            # Negative fixture: `@import` outside code blocks (e.g. CSS import in prose/style) is caught.
            bad_html = self.build_one_html("# One\n\n@import url(\"evil.css\");\n")
            bad_prose = re.sub(r"<pre>.*?</pre>|<code[^>]*>.*?</code>", "", bad_html, flags=re.S)
            self.assertRegex(bad_prose, r"@import")

        def test_link_label_with_inline_code(self):
            with tempfile.TemporaryDirectory() as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "README.md").write_text("# Index\n\n| a |\n|---|\n| [Tool: `agni`, x](01-one.md) |\n",
                                                encoding="utf-8", newline="\n")
                (docs / "01-one.md").write_text("# One\n\nsee [the `a[0]` rule](01-one.md#x) and `[no](link.md)`\n",
                                                encoding="utf-8", newline="\n")
                build_manual.build(docs, Path(raw) / "out")
                index = (Path(raw) / "out" / "index.html").read_text(encoding="utf-8")
                one = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
            self.assertIn('<a href="01-one.html">Tool: <code>agni</code>, x</a>', index)
            self.assertIn('<a href="01-one.html#x">the <code>a[0]</code> rule</a>', one)
            self.assertIn("<code>[no](link.md)</code>", one)

        def test_emphasis_spans_code_and_links(self):
            with tempfile.TemporaryDirectory() as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "README.md").write_text("# Index\n", encoding="utf-8", newline="\n")
                (docs / "01-one.md").write_text("# One\n\n**see [x](01-one.md)** and *a `b` c*\n",
                                                encoding="utf-8", newline="\n")
                build_manual.build(docs, Path(raw) / "out")
                one = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
            self.assertIn('<strong>see <a href="01-one.html">x</a></strong>', one)
            self.assertIn("<em>a <code>b</code> c</em>", one)

        def test_emphasis_in_link_label_spans_code(self):
            with tempfile.TemporaryDirectory() as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "README.md").write_text("# Index\n", encoding="utf-8", newline="\n")
                (docs / "01-one.md").write_text("# One\n\nsee [*a `b` c*](01-one.md) and [**x `y`**](01-one.md)\n",
                                                encoding="utf-8", newline="\n")
                build_manual.build(docs, Path(raw) / "out")
                one = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
            self.assertIn('<a href="01-one.html"><em>a <code>b</code> c</em></a>', one)
            self.assertIn('<a href="01-one.html"><strong>x <code>y</code></strong></a>', one)

        def test_code_is_escaped(self):
            with tempfile.TemporaryDirectory() as raw:
                docs = Path(raw) / "docs"
                docs.mkdir()
                (docs / "README.md").write_text("# Index\n", encoding="utf-8", newline="\n")
                (docs / "01-one.md").write_text("# One\n\n```agni expect-error=E0102\nlet a: Slice<i32> = 1 < 2;\n```\n",
                                                encoding="utf-8", newline="\n")
                build_manual.build(docs, Path(raw) / "out")
                text = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
            self.assertIn("Slice&lt;i32&gt; = 1 &lt; 2;", text)
            self.assertIn("error E0102", text)

        def test_shared_markdown_vectors(self):
            # history.md#crux-doc step 5 (D307): src/doc/markdown.cc (ctest doc-markdown) runs the same file.
            data = json.loads((ROOT / "tests" / "doc" / "markdown_cases.json").read_text(encoding="utf-8"))
            known = set(data["known"])
            self.assertGreaterEqual(len(data["cases"]), 40)
            for case in data["cases"]:
                with self.subTest(case["name"]):
                    converter = build_manual.Converter("case", case["markdown"], known, require_title=False)
                    if "error" in case:
                        with self.assertRaises(build_manual.BuildError) as raised:
                            converter.convert()
                        self.assertEqual(str(raised.exception), "case:" + case["error"])
                    else:
                        self.assertEqual(converter.convert(), case["html"])

    return [("SiteTests", SiteTests)]


def _section_doc_rationale() -> list[tuple[str, type[unittest.TestCase]]]:
    """Exercise the rationale check on a source archive without Git or network."""

    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    SCRIPT = _AGNI_REPO_ROOT / "scripts" / "check_rationale.py"
    REV = "a" * 40
    ROW = f"| [D1088](https://github.com/willramanand/crux/blob/{REV}/docs/architecture/async.md#L150)"
    NOTE = " | Keep the input loans with the operation. |\n"


    class RationaleTest(unittest.TestCase):
        def setUp(self):
            temp = tempfile.TemporaryDirectory()
            self.addCleanup(temp.cleanup)
            self.root = Path(temp.name)
            self.write("docs/ledger.md", ROW + NOTE)
            self.write("src/main.cpp", "// Keep argument loans (D1088)\n")

        def write(self, path, text):
            out = self.root / path
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_text(text, encoding="utf8")

        def check(self, *errors):
            result = subprocess.run([sys.executable, "-I", SCRIPT, self.root],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, int(bool(errors)), result.stdout + result.stderr)
            for message in errors:
                self.assertIn(message, result.stdout)

        def test_non_decisions(self):
            self.write("stdlib/std/math/big/uint.agni", "// D5/D6: add back\n// D8: unnormalize\n")
            self.write("docs/design.md", "D7.6 and LD-012 and a review probe LD-D999\n")
            self.write("src/data.cpp", r'// D0 D011 U+D800 \u{D800} {n:D1000000}')
            self.write("tests/interop_twins/test_c_structs.py", '("D5", "struct", [])')
            self.check()

        def test_unknown_ids(self):
            missing = "D123456"
            self.write("docs/reference.md", "See " + missing)
            self.write("src/main.cpp", "// D1088 and " + missing)
            self.check(f"docs/reference.md:1: unresolved decision {missing}",
                       f"src/main.cpp:1: unresolved decision {missing}")

        def test_nested_compiler_inputs(self):
            paths = ("src/target/main.cc", "src/other/main.cc", "src/target/generated.inc",
                     "src/build/inputs.def", "runtime/build_support/config.h")
            for path in paths:
                self.write(path, "// D123456")
            self.check(*(f"{path}:1: unresolved decision D123456" for path in paths))

        def test_empty_source_tree(self):
            (self.root / "src/main.cpp").unlink()
            self.write("docs/intro.md", "See D1088")
            self.check("no sources found in src")

        def test_generated_site_outputs(self):
            for path in ("site/dist/main.js", "registry/web/dist/main.js", "site/src/generated/manifest.ts"):
                self.write(path, "// D123456")
            self.check()
            self.write("site/src/main.ts", "// D123456")
            self.write("src/generated/messages.inc", "// D123456")
            self.check("site/src/main.ts:1: unresolved decision D123456",
                       "src/generated/messages.inc:1: unresolved decision D123456")

        def test_range_interior(self):
            self.write("docs/ledger.md", ROW + NOTE + ROW.replace("D1088", "D1090") + NOTE)
            for span in ("D1088-D1090", "D1088–1090", "D1088 — D1090"):
                with self.subTest(span=span):
                    self.write("docs/reference.md", "See " + span)
                    self.check("docs/reference.md:1: unresolved decision D1089")

        def test_unbounded_range(self):
            self.write("src/main.cpp", "// D1088-" + "9" * 25)
            self.check("unresolved decision D1088-")

        def test_json_prose_only(self):
            self.write("tests/vectors/example.json", '{"comment":"D23"}')
            self.write("tests/fixtures/example.json", '{"what":"D544"}')
            self.write("data.json", '{"input":"D23", "expected":"D544", "comment":"D1088"}')
            self.check()
            self.write("editors/syntax.json", '{"comment":"A text view (D544)."}')
            self.write("benchmarks/run.json", '{"what": "P1b D23"}')
            self.check("editors/syntax.json:1: unresolved decision D544",
                       "benchmarks/run.json:1: unresolved decision D23")

        def test_duplicate(self):
            self.write("docs/ledger.md", (ROW + NOTE) * 2)
            self.check("duplicate")

        def test_source_paths(self):
            self.write("docs/manual/example.md", "Manual")
            self.write("src/main.cpp", "// example.md and docs/manual/example.md")
            self.write("tests/probe.py", 'fake = "# deleted.md"\n# docs/manual/example.md\n')
            self.write("tests/vectors/case.json", '{"source": "fake.md"}')
            self.write("src/data.agni", "// https://example.invalid/other.md")
            self.check()
            self.write("src/main.cpp", "/*\nSee docs/architecture/example.md\n*/")
            self.write("src/data.agni", "// See deleted.md")
            self.write("tests/probe.py", '"""See gone.md"""\n# obsolete.md\n')
            self.write("docs/current.md", "See docs/absent.md")
            self.write("editors/syntax.json", '{"comment":"See former.md"}')
            self.check("src/main.cpp:2: unresolved document docs/architecture/example.md",
                       "src/data.agni:1: unresolved document deleted.md",
                       "tests/probe.py:1: unresolved document gone.md",
                       "tests/probe.py:2: unresolved document obsolete.md",
                       "docs/current.md:1: unresolved document docs/absent.md",
                       "editors/syntax.json:1: unresolved document former.md")

        def test_historical_sources(self):
            record = ("## prior\n\n[Former design](https://github.com/willramanand/crux/blob/"
                      f"{REV}/docs/architecture/prior.md#L1)\n")
            self.write("docs/history.md", record)
            self.write("src/main.cpp", "// docs/history.md#prior")
            self.check()
            self.write("src/main.cpp", "// history.md#missing and prior.md")
            self.check("unknown historical source missing", "unresolved document prior.md")
            self.write("src/main.cpp", "// history.md#prior")
            self.write("docs/history.md", record.replace(REV, "main"))
            self.check("matching pinned link", "unknown historical source prior")

        def test_project_prefixes(self):
            self.write("src/main.cpp", "// D-CI1-1, D-R5c.10, D-GX.85, D-TR-1")
            self.write("editors/runnables.scm", "; D-C227")
            self.write("benchmarks/run.json", '{"method":"D-P2.34"}')
            self.check(*(f"unresolved decision {name}" for name in
                         ("D-CI1-1", "D-R5c.10", "D-GX.85", "D-TR-1", "D-C227", "D-P2.34")))

        def test_local_vendor_inputs(self):
            self.write("third_party/vendor/library/upstream.h", "// D-C10")
            self.check()
            self.write("third_party/vendor/library/recipe.toml", "# D-C10")
            self.check("recipe.toml:1: unresolved decision D-C10")

        def test_project_range(self):
            records = "".join(ROW.replace("D1088", name) + NOTE for name in ("D-C352", "D-C354"))
            self.write("docs/ledger.md", records)
            self.write("src/main.cpp", "// D-C352..D-C354")
            self.check("unresolved decision D-C353")

        def test_map_entry_and_method_records(self):
            row = ROW.replace("D1088", "D-C293")
            entries = row.replace("async.md", "r5-alloc-collections.md") + " (entries)" + NOTE
            self.write("docs/ledger.md", ROW + NOTE + entries)
            self.check("needs both entries and methods")
            methods = row.replace("async.md", "collections-r5c.md") + " (methods)" + NOTE
            self.write("docs/ledger.md", ROW + NOTE + entries + methods)
            self.check()

        def test_reused_numbers_have_distinct_topics(self):
            row = ROW.replace("D1088", "D700")
            layout = row.replace("async.md", "layout-control.md") + " (layout)" + NOTE
            self.write("docs/ledger.md", ROW + NOTE + layout)
            self.check("needs both interface and layout")
            interface = row.replace("async.md", "interface-syntax-revert.md") + " (interface)" + NOTE
            self.write("docs/ledger.md", ROW + NOTE + layout + interface)
            self.check()
            self.write("docs/ledger.md", ROW + NOTE + layout + interface.replace("interface-syntax-revert", "layout-control"))
            self.check("wrong interface record")

        def test_unpinned(self):
            self.write("docs/ledger.md", ROW.replace(REV, "main") + NOTE)
            self.check("pinned source line")

        def test_pinned_compiler_sources(self):
            for repo, name in (("crux", "main.cpp"), ("crux", "bind_c/bind_c.hpp"),
                               ("agni", "ffi/bind_c/BindC.hpp"),
                               ("agni", "target/target.cc"), ("agni", "base/source.h")):
                with self.subTest(name=name):
                    row = ROW.replace("/crux/", f"/{repo}/").replace("docs/architecture/async.md", f"src/{name}")
                    self.write("docs/ledger.md", row + NOTE)
                    self.check()

        def test_invalid_compiler_pins(self):
            row = ROW.replace("docs/architecture/async.md", "src/target/main.cc")
            for invalid in (row.replace(REV, "main"), row.replace("#L150", "#L0"),
                            row.replace("src/", "tests/"), row.replace("target/", "../"),
                            row.replace("target/", "target//"), row.replace(".cc", ".c"),
                            row.replace(".cc", ".hh"), row.replace(".cc", ".cc.txt")):
                with self.subTest(row=invalid):
                    self.write("docs/ledger.md", invalid + NOTE)
                    self.check("pinned source line")

        def test_placeholder(self):
            self.write("docs/ledger.md", ROW + " | TODO |\n")
            self.check("missing rationale")

    return [("RationaleTest", RationaleTest)]


def _section_editor_manifests() -> list[tuple[str, type[unittest.TestCase]]]:
    """Editor manifests agree on the grammar name (R3b.7b).

Zed compiles the grammar named by an `[grammars.<name>]` table in editors/zed/extension.toml and
looks for the C symbol `tree_sitter_<name>`; each languages/*/config.toml picks its grammar by
that name, and `[language_servers.<name>]` serves the language listed there. A mismatch (02ce471:
`[grammars.agni]` vs grammar "crux") makes the dev-extension install fail at wasm link time, long
after any repository check. The grammar `rev` must also know every node the Zed queries use
(scripts/check_zed_grammar_pin.py). Pure stdlib + git, no npm or Zed needed.
Usage: test_editor_manifests.py [unittest args]"""
    import json
    from pathlib import Path
    import re
    import shutil
    import subprocess
    import sys
    import tempfile
    import tomllib
    import unittest

    ROOT = _AGNI_REPO_ROOT
    GRAMMAR = ROOT / "editors" / "tree-sitter-agni"
    ZED = ROOT / "editors" / "zed"


    def toml(path):
        with open(path, "rb") as file:
            return tomllib.load(file)


    class EditorManifestTests(unittest.TestCase):
        def grammar_name(self):
            js = re.search(r"grammar\(\{\s*name:\s*'([^']+)'", (GRAMMAR / "grammar.js").read_text(encoding="utf-8"))
            self.assertIsNotNone(js, "grammar.js: no `name:` in grammar({...})")
            name = js.group(1)
            generated = json.loads((GRAMMAR / "src" / "grammar.json").read_text(encoding="utf-8"))
            self.assertEqual(generated["name"], name, "src/grammar.json is stale: regenerate the parser")
            cli = json.loads((GRAMMAR / "tree-sitter.json").read_text(encoding="utf-8"))
            self.assertEqual([g["name"] for g in cli["grammars"]], [name], "tree-sitter.json grammars")
            parser = (GRAMMAR / "src" / "parser.c").read_text(encoding="utf-8", errors="replace")
            self.assertRegex(parser, rf"\btree_sitter_{re.escape(name)}\s*\(", "parser.c export")
            return name

        def test_canonical_editor_names_and_files(self):
            self.assertEqual(self.grammar_name(), "agni")
            grammar = json.loads((GRAMMAR / "tree-sitter.json").read_text(encoding="utf-8"))["grammars"][0]
            self.assertEqual(grammar["scope"], "source.agni")
            self.assertEqual(grammar["file-types"], ["agni"])
            self.assertEqual(grammar["injection-regex"], "^agni$")
            self.assertEqual(toml(ZED / "extension.toml")["id"], "agni")
            config = toml(ZED / "languages" / "agni" / "config.toml")
            self.assertEqual(config["path_suffixes"], ["agni"])
            self.assertEqual(config["code_fence_block_name"], "agni")

            vscode = ROOT / "editors" / "vscode"
            package = json.loads((vscode / "package.json").read_text(encoding="utf-8"))
            self.assertEqual(package["publisher"] + "." + package["name"], "agni.agni")
            contributions = package["contributes"]
            language, = contributions["languages"]
            self.assertEqual(language["id"], "agni")
            self.assertEqual(language["extensions"], [".agni"])
            self.assertEqual(language["aliases"], ["Agni", "agni"])
            self.assertEqual(set(contributions["configurationDefaults"]), {"[agni]"})
            properties = contributions["configuration"]["properties"]
            self.assertEqual(properties["agni.server.path"]["default"], "agni")
            registration, = contributions["grammars"]
            self.assertEqual(registration["language"], language["id"])
            self.assertEqual(registration["scopeName"], grammar["scope"])
            textmate = json.loads((vscode / registration["path"]).read_text(encoding="utf-8"))
            self.assertEqual(textmate["scopeName"], grammar["scope"])
            self.assertEqual(textmate["fileTypes"], ["agni"])
            includes = (vscode / ".vscodeignore").read_text(encoding="utf-8").splitlines()
            self.assertIn("!" + registration["path"].removeprefix("./"), includes)

        def test_zed_pin_validator_rejects_unknown_tokens(self):
            # Query validation must still fail after the grammar directory move.
            script = ROOT / "scripts" / "check_zed_grammar_pin.py"
            with tempfile.TemporaryDirectory(prefix="zed-query-") as temp:
                bad = Path(temp) / "bad.scm"
                bad.write_text('"+%=" @operator\n"__missing_operator__" @operator\n', encoding="utf-8")
                result = subprocess.run([sys.executable, "-I", str(script), "--queries", str(bad)],
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr[-2000:])
                self.assertIn('unknown anonymous token `"__missing_operator__"`', result.stderr)
                self.assertNotIn('unknown anonymous token `"+%="`', result.stderr)

        def test_zed_extension_names_the_tree_sitter_grammar(self):
            name = self.grammar_name()
            extension = toml(ZED / "extension.toml")
            self.assertEqual(list(extension.get("grammars", {})), [name], "[grammars.<name>] in extension.toml")
            self.assertEqual(Path(extension["grammars"][name]["path"]).as_posix(), "editors/tree-sitter-agni")
            self.assertEqual(list(extension.get("language_servers", {})), [name],
                             "[language_servers.<name>] in extension.toml")

        def test_zed_languages_use_the_extension_grammar_and_server(self):
            name = self.grammar_name()
            extension = toml(ZED / "extension.toml")
            configs = sorted((ZED / "languages").glob("*/config.toml"))
            self.assertTrue(configs, "no editors/zed/languages/*/config.toml")
            served = {language for server in extension.get("language_servers", {}).values()
                      for language in server.get("languages", [])}
            for path in configs:
                with self.subTest(config=path.parent.name):
                    config = toml(path)
                    self.assertEqual(config.get("grammar"), name, "config.toml grammar")
                    self.assertIn(config.get("grammar"), extension.get("grammars", {}))
                    self.assertIn(config.get("name"), served, "no language server lists this language")

        def test_zed_grammar_pin_covers_the_zed_queries(self):
            # Zed loads the queries from the tree but the grammar at extension.toml `rev`; a query
            # node the pin lacks (beca845 vs `+%=`) makes Zed drop the language.
            script = ROOT / "scripts" / "check_zed_grammar_pin.py"
            result = subprocess.run([sys.executable, "-I", str(script)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])

        def test_zed_grammar_pin_check_rejects_a_stale_rev(self):
            # beca845 predates the canonical grammar directory and cannot supply its parser.
            script = ROOT / "scripts" / "check_zed_grammar_pin.py"
            result = subprocess.run([sys.executable, "-I", str(script), "--rev", "beca84512c021978a1687bc3f2ea248df553b612"],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr[-2000:])
            self.assertIn('has no editors/tree-sitter-agni/src/node-types.json', result.stderr)

        def test_zed_grammar_pin_check_in_a_copy_without_git(self):
            # The WSL gate mirror has no .git (G4 failed 0053f62e): wsl_mirror.py --git-dir names the
            # repository in .crux-git-dir. Without it the check fails loudly; with it a stale rev is still red.
            git_dir = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--path-format=absolute", "--git-dir"],
                                     capture_output=True, text=True)
            if git_dir.returncode != 0:  # this tree is itself the mirror: use its marker
                git_dir_text = (ROOT / ".crux-git-dir").read_text(encoding="utf-8").strip()
            else:
                git_dir_text = git_dir.stdout.strip()
            with tempfile.TemporaryDirectory(prefix="zed-pin-") as temp:
                copy = Path(temp)
                shutil.copytree(ZED, copy / "editors" / "zed")
                (copy / "editors" / "tree-sitter-agni" / "src").mkdir(parents=True)
                shutil.copy(GRAMMAR / "src" / "node-types.json", copy / "editors" / "tree-sitter-agni" / "src")
                (copy / "scripts").mkdir()
                script = copy / "scripts" / "check_zed_grammar_pin.py"
                shutil.copy(ROOT / "scripts" / "check_zed_grammar_pin.py", script)

                def run(*extra):
                    return subprocess.run([sys.executable, "-I", str(script), *extra], capture_output=True, text=True)

                result = run()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(".crux-git-dir", result.stderr)
                (copy / ".crux-git-dir").write_text(git_dir_text + "\n", encoding="utf-8")
                result = run()
                self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])
                result = run("--rev", "beca84512c021978a1687bc3f2ea248df553b612")
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr[-2000:])
                self.assertIn('has no editors/tree-sitter-agni/src/node-types.json', result.stderr)

        def test_zed_runnables_tag_has_tasks(self):
            # D265: runnables.scm tags `fn main` as agni-main; tasks.json must offer run + test for it.
            agni = ZED / "languages" / "agni"
            query = (agni / "runnables.scm").read_text(encoding="utf-8")
            self.assertIn("(#set! tag agni-main)", query)
            tasks = json.loads((agni / "tasks.json").read_text(encoding="utf-8"))
            tagged = {tuple(task["args"]) for task in tasks if "agni-main" in task.get("tags", [])}
            self.assertEqual(tagged, {("run",), ("test",)})
            self.assertIn("@agni_test_name", query)
            self.assertIn("(#set! tag agni-test)", query)
            named = [task["args"] for task in tasks if "agni-test" in task.get("tags", [])]
            self.assertEqual(named, [["test", "$ZED_CUSTOM_agni_test_name"]])
            for task in tasks:
                self.assertEqual(task["command"], "agni")

        def test_vscode_run_lens_targets(self):
            # D265: the code lens target finder (editors/vscode/src/runnables.ts) under plain node.
            node = shutil.which("node")
            if not node:
                self.skipTest("node not on PATH")
            version = subprocess.run([node, "--version"], capture_output=True, text=True).stdout.strip()
            if tuple(int(p) for p in version.lstrip("v").split(".")[:2]) < (23, 6):
                self.skipTest(f"node {version} cannot strip TypeScript types")
            vscode = ROOT / "editors" / "vscode"
            result = subprocess.run([node, "--no-warnings", "test/check-runnables.mjs"], cwd=vscode,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])

    return [("EditorManifestTests", EditorManifestTests)]


def _section_std_index_imports() -> list[tuple[str, type[unittest.TestCase]]]:
    """D1104 grouped re-exports must produce the same std-index rows as flat imports."""
    from pathlib import Path
    import runpy
    import tempfile
    import unittest


    INDEX = runpy.run_path(str(_AGNI_REPO_ROOT / "scripts" / "gen_std_index.py"))


    class StdIndexImports(unittest.TestCase):
        def render(self, body):
            with tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                path = root / "stdlib" / "facade.agni"
                path.parent.mkdir()
                path.write_text("module std::facade;\n" + body, encoding="utf-8")
                return INDEX["render"](root)

        def test_flat_imports(self):
            text = self.render("import internal::Helper;\npub import a::X;\npub import a::b::Y as Z;\n")
            self.assertIn("(2 items,", text)
            self.assertNotIn("Helper", text)
            self.assertIn("| `X` | re-export | `pub import a::X` |", text)
            self.assertIn("| `Z` | re-export | `pub import a::b::Y as Z` |", text)

        def test_wrapped_signature(self):
            params = [f"arg{i}: T" for i in range(14)]
            flat = "pub fn compare<T: Eq>(" + ", ".join(params) + "): bool {}\n"
            wrapped = ("pub fn compare<\n    T: Eq\n>(\n    " + ",\n    ".join(params) +
                       "\n): bool {}\n")
            self.assertEqual(self.render(wrapped), self.render(flat))
            self.assertEqual(self.render(flat.replace("): bool", ",): bool")), self.render(flat))
            self.assertEqual(self.render("pub fn Group.spawn (self: &Self) {}\n"),
                             self.render("pub fn Group.spawn(self: &Self) {}\n"))

        def test_inline_function_annotation(self):
            doc = "/// Compares the operands.\n@codegen::inline"
            body = "pub fn bool.eq(self: &Self, other: &Self): bool {}\n"
            before = self.render(doc + " " + body)
            self.assertIn("bool.eq", before)
            self.assertEqual(before, self.render(doc + "\n" + body))

        def test_nested_aliases_and_docs(self):
            doc = '/// Common types. Further details.\n@target::family("posix")\n'
            grouped = doc + "pub import a::{X, b::{Y as Z, d::Q,}, R as Alias};\n"
            flat = "".join(doc + "pub import a::" + item + ";\n"
                           for item in ("X", "b::Y as Z", "b::d::Q", "R as Alias"))
            self.assertEqual(self.render(grouped), self.render(flat))

        def test_multiline_and_comments(self):
            items = [f"Item{i}" for i in range(16)]
            source = ("pub import api::{ // } ;\n"
                      "    sub::{Leaf /* ignored as Other ; */ as PublicLeaf}, /*\n"
                      "pub import fake::Bogus;\n"
                      "    */\n" + "".join("    " + item + ",\n" for item in items) + "};\n")
            flat = ("pub import api::sub::Leaf as PublicLeaf;\n"
                    + "".join(f"pub import api::{item};\n" for item in items))
            tail = "/// Retained separately.\npub fn after(): i32 { return 0; }\n"
            self.assertEqual(self.render(source + tail), self.render(flat + tail))

        def test_reject_incomplete_or_malformed_groups(self):
            for tail in ("{};", "{*};", "{X,,Y};", "{X} as Group;", "{X}::Y;", "{X as };", "{X", "{X}"):
                with self.subTest(tail=tail):
                    with self.assertRaisesRegex(ValueError, "facade.agni:2"):
                        self.render("pub import a::" + tail + "\n")

    return [("StdIndexImports", StdIndexImports)]


def _section_syntax_fixtures() -> list[tuple[str, type[unittest.TestCase]]]:
    """Lexer / parser fixtures with recorded diagnostics (L0.4).

    python -I tests/test_syntax_fixtures.py <agni> [--record]

Each .agni under tests/syntax_fixtures/{lex,parse}/ is checked (`agni check <file> --format json`);
its status and every diagnostic's code and primary byte span must equal the line recorded in
tests/syntax_fixtures/expected.txt:

    <rel path> <status> [<code>@<start>..<end> ...]

The fixtures came from the retired two-frontend differential harness (scripts/frontend_diff.py),
where the C++ and the Agni lexer / parser had to agree on them; the record is that agreed result.
--record rewrites expected.txt (the commit says why).
"""
    import json
    import subprocess
    import sys
    from pathlib import Path

    HERE = _AGNI_TESTS_DIR / "syntax_fixtures"
    EXPECTED = HERE / "expected.txt"


    def verdict(cruxc, path):
        result = subprocess.run([cruxc, "check", str(path), "--format", "json"], capture_output=True,
                                text=True, encoding="utf-8", timeout=120)
        if not 0 <= result.returncode < 0x80000000 or not result.stdout.strip():
            return f"crash exit {result.returncode}: {result.stderr.strip()[:200]}"
        data = json.loads(result.stdout)
        parts = [data["status"]]
        for diagnostic in data["diagnostics"]:
            span = diagnostic["primary_span"]
            parts.append(f'{diagnostic["code"]}@{span["start_byte"]}..{span["end_byte"]}')
        return " ".join(parts)


    def main():
        if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] != "--record"):
            print(__doc__, file=sys.stderr)
            return 2
        cruxc = sys.argv[1]
        files = sorted(p for p in HERE.rglob("*.agni"))
        got = {p.relative_to(HERE).as_posix(): verdict(cruxc, p) for p in files}
        if len(sys.argv) == 3:
            EXPECTED.write_text("".join(f"{rel} {v}\n" for rel, v in got.items()), encoding="utf-8",
                                newline="\n")
            print(f"syntax fixtures: recorded {len(got)}")
            return 0
        want = {}
        for line in EXPECTED.read_text(encoding="utf-8").splitlines():
            rel, _, rest = line.partition(" ")
            want[rel] = rest
        failures = 0
        for rel in sorted(set(want) | set(got)):
            if want.get(rel) != got.get(rel):
                failures += 1
                print(f"FAIL {rel}: want {want.get(rel)!r}, got {got.get(rel)!r}")
        print(f"syntax fixtures: {len(got)} checked, {failures} failures")
        return 1 if failures or not got else 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_syntax_fixtures(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['syntax_fixtures', str(get_compiler())]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("SyntaxFixturesTests", _WrappedScriptTests)]


def _section_ctest_shard() -> list[tuple[str, type[unittest.TestCase]]]:
    """ctest shards cover every test exactly once (T2, history.md#gate-speed-t1 `### T2`, D-T2.2 / D-T2.3):
tests/ctest_shard.py pick (conformance-*, ir-sink-equivalence-*, conformance-smoke-*) and
tests/test_manual.py shard_chapters (manual-doctest-*), against the real docs/manual chapters."""
    import os
    from pathlib import Path
    import sys
    import unittest

    TESTS = _AGNI_TESTS_DIR
    sys.path.insert(0, str(TESTS))
    import ctest_shard  # noqa: E402
    import test_manual  # noqa: E402


    class Shards(unittest.TestCase):
        def setUp(self):
            self.old = os.environ.pop("AGNI_TEST_SHARD", None)

        def tearDown(self):
            os.environ.pop("AGNI_TEST_SHARD", None)
            if self.old is not None:
                os.environ["AGNI_TEST_SHARD"] = self.old

        def each(self, count, function, items):
            parts = []
            for index in range(count):
                os.environ["AGNI_TEST_SHARD"] = f"{index}/{count}"
                parts.append(function(items))
            os.environ.pop("AGNI_TEST_SHARD")
            return parts

        def assert_partition(self, parts, items):
            flat = [item for part in parts for item in part]
            self.assertEqual(sorted(flat), sorted(items))  # every item once: no loss, no duplicate
            self.assertTrue(all(parts), parts)

        def test_pick_partitions_names(self):
            names = [f"CompilerTests.test_{i:03}" for i in range(50)]
            for count in (1, 3, 6, 8):
                self.assert_partition(self.each(count, ctest_shard.pick, names), names)
            self.assertEqual(ctest_shard.pick(names), names)

        def test_bad_spec_refused(self):
            for spec in ("3/3", "x", "1/0", "-1/2"):
                os.environ["AGNI_TEST_SHARD"] = spec
                with self.assertRaises(SystemExit):
                    ctest_shard.pick(["a"])

        def test_manual_chapters_partition_and_balance(self):
            chapters = sorted((TESTS.parent / "docs" / "manual").glob("*.md"))
            self.assertGreater(len(chapters), 8)
            parts = self.each(4, test_manual.shard_chapters, chapters)
            self.assert_partition(parts, chapters)
            blocks = [sum(path.read_text(encoding="utf-8").count("```agni") for path in part) for part in parts]
            self.assertLess(max(blocks), 2 * min(blocks), blocks)
            self.assertEqual(test_manual.shard_chapters(chapters), chapters)

    return [("Shards", Shards)]


def _section_job_guard() -> list[tuple[str, type[unittest.TestCase]]]:
    """job_guard.die_with_me(): a harness's children die when the harness dies (Windows).

A parent harness spawns a child that never exits on its own, then the parent exits. Unguarded,
the child survives (the orphan `crux fmt` / `fmt-cx` case); guarded, Windows kills it when the
parent's job handle closes. Both runs are checked, so the probe itself is shown to detect orphans.
"""
    import ctypes
    import os
    import pathlib
    import subprocess
    import sys
    import unittest
    from ctypes import wintypes

    TESTS = _AGNI_TESTS_DIR
    PARENT = (
        "import os, subprocess, sys\n"
        f"sys.path.insert(0, {str(TESTS)!r})\n"
        "import job_guard\n"
        "if sys.argv[1] == 'on': job_guard.die_with_me()\n"
        "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(120)'],\n"
        "                         stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,\n"
        "                         stderr=subprocess.DEVNULL)\n"
        "print(child.pid, flush=True)\n"
        "os._exit(0)\n"
    )


    @unittest.skipUnless(os.name == "nt", "job objects are Windows-only")
    class JobGuard(unittest.TestCase):
        def child_survives(self, mode):
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel32.OpenProcess.restype = wintypes.HANDLE
            kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
            kernel32.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
            kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
            run = subprocess.run([sys.executable, "-c", PARENT, mode], capture_output=True, text=True,
                                 timeout=60)
            self.assertEqual(run.returncode, 0, run.stderr)
            pid = int(run.stdout.split()[0])
            # SYNCHRONIZE | PROCESS_TERMINATE; a dead, reaped pid fails to open = not alive.
            handle = kernel32.OpenProcess(0x00100000 | 0x0001, False, pid)
            if not handle:
                return False
            try:
                alive = kernel32.WaitForSingleObject(handle, 5000) != 0  # 0 = WAIT_OBJECT_0 (exited)
                if alive:
                    kernel32.TerminateProcess(handle, 1)  # our own grandchild: clean up
                return alive
            finally:
                kernel32.CloseHandle(handle)

        def test_unguarded_child_is_orphaned(self):
            self.assertTrue(self.child_survives("off"))

        def test_guarded_child_dies_with_parent(self):
            self.assertFalse(self.child_survives("on"))

    return [("JobGuard", JobGuard)]


def _section_wsl_mirror() -> list[tuple[str, type[unittest.TestCase]]]:
    """scripts/wsl_mirror.py (T1.2, D90): content-compared mirror into ~/tmp/crux-gates/, with the delete
guard (containment, no symlink follow, top-level build*/ kept). Usage: test_wsl_mirror.py [unittest args]"""
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    SCRIPT = ROOT / "scripts" / "wsl_mirror.py"
    sys.path.insert(0, str(ROOT / "scripts"))
    import wsl_mirror  # noqa: E402

    OLD = 1_000_000_000  # mtime (s) stamped on destination files to see whether a run rewrote them


    def listing(*names):
        return b"".join(name.encode() + b"\0" for name in names)


    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode())


    def try_symlink(test, target, link, directory=False):
        try:
            os.symlink(target, link, target_is_directory=directory)
        except (OSError, NotImplementedError) as error:  # Windows without the symlink privilege
            test.skipTest(f"cannot create symlinks here: {error}")


    class MirrorTests(unittest.TestCase):
        def setUp(self):
            self.temp = tempfile.TemporaryDirectory(prefix="wsl-mirror-test-")
            base = Path(self.temp.name).resolve()
            self.base = base
            self.src = base / "wt"
            self.root = base / "home" / "tmp" / "crux-gates"
            self.dst = self.root / "label" / "src"
            self.root.mkdir(parents=True)
            write(self.src / "a.txt", "alpha")
            write(self.src / "dir" / "b.txt", "beta")
            write(self.src / "dir" / "deep" / "c.txt", "gamma")

        def tearDown(self):
            self.temp.cleanup()

        def run_mirror(self, data, dst=None):
            return wsl_mirror.mirror(str(self.src), data, str(dst or self.dst), root=str(self.root))

        def stamp_old(self, *relative):
            for name in relative:
                os.utime(self.dst / name, (OLD, OLD))

        def mtime(self, name):
            return os.stat(self.dst / name).st_mtime

        def test_first_run_copies_every_listed_file(self):
            dst, counts = self.run_mirror(listing("a.txt", "dir/b.txt", "dir/deep/c.txt"))
            self.assertEqual(dst, os.path.realpath(self.dst))
            self.assertEqual((self.dst / "dir" / "deep" / "c.txt").read_text(), "gamma")
            self.assertEqual(counts["written"], 3)
            self.assertEqual(counts["unchanged"], 0)

        def test_new_changed_deleted_and_unchanged_files(self):
            self.run_mirror(listing("a.txt", "dir/b.txt", "dir/deep/c.txt"))
            self.stamp_old("a.txt", "dir/b.txt", "dir/deep/c.txt")
            write(self.src / "dir" / "b.txt", "beta2")             # changed (same dir, new content)
            write(self.src / "new.txt", "new")                     # new
            (self.src / "dir" / "deep" / "c.txt").unlink()         # deleted in the work tree, still listed
            _, counts = self.run_mirror(listing("a.txt", "dir/b.txt", "dir/deep/c.txt", "new.txt"))
            self.assertEqual(self.mtime("a.txt"), OLD, "unchanged file must keep its mtime")
            self.assertEqual((self.dst / "dir" / "b.txt").read_text(), "beta2")
            self.assertGreater(self.mtime("dir/b.txt"), OLD, "changed file gets the current mtime")
            self.assertEqual((self.dst / "new.txt").read_text(), "new")
            self.assertFalse((self.dst / "dir" / "deep" / "c.txt").exists())
            self.assertFalse((self.dst / "dir" / "deep").exists(), "emptied extra dir removed")
            self.assertEqual((counts["written"], counts["unchanged"]), (2, 1))

        def test_same_size_different_content_is_rewritten(self):
            self.run_mirror(listing("a.txt"))
            self.stamp_old("a.txt")
            write(self.src / "a.txt", "ALPHA")
            self.run_mirror(listing("a.txt"))
            self.assertEqual((self.dst / "a.txt").read_text(), "ALPHA")
            self.assertGreater(self.mtime("a.txt"), OLD)

        def test_unlisted_files_and_dirs_deleted_top_level_build_kept(self):
            self.run_mirror(listing("a.txt", "dir/b.txt"))
            write(self.dst / "stray.txt", "x")
            write(self.dst / "dir" / "stray.txt", "x")
            write(self.dst / "olddir" / "sub" / "x.txt", "x")
            write(self.dst / "build-linux" / "CMakeCache.txt", "cache")
            write(self.dst / "build-linux-tsan" / "obj" / "o.o", "obj")
            write(self.dst / "dir" / "build" / "nested.txt", "nested build dir is not top-level")
            _, counts = self.run_mirror(listing("a.txt", "dir/b.txt"))
            self.assertFalse((self.dst / "stray.txt").exists())
            self.assertFalse((self.dst / "dir" / "stray.txt").exists())
            self.assertFalse((self.dst / "olddir").exists())
            self.assertFalse((self.dst / "dir" / "build").exists())
            self.assertEqual((self.dst / "build-linux" / "CMakeCache.txt").read_text(), "cache")
            self.assertTrue((self.dst / "build-linux-tsan" / "obj" / "o.o").is_file())
            self.assertEqual(counts["deleted_files"], 4)

        def test_file_dir_conflicts_resolved(self):
            self.run_mirror(listing("a.txt", "dir/b.txt"))
            (self.src / "a.txt").unlink()
            write(self.src / "a.txt" / "inner.txt", "now a dir")   # file -> dir
            write(self.dst / "x", "file")
            for path in (self.dst / "dir").iterdir():
                path.unlink()
            (self.dst / "dir").rmdir()
            write(self.dst / "dir", "dir became a file in dst")     # dst file where a dir is wanted
            self.run_mirror(listing("a.txt/inner.txt", "dir/b.txt"))
            self.assertEqual((self.dst / "a.txt" / "inner.txt").read_text(), "now a dir")
            self.assertEqual((self.dst / "dir" / "b.txt").read_text(), "beta")

        # --- modes (T1.3 carry nit: drvfs reports every file executable, so the source's own bits mean nothing) ---
        @staticmethod
        def index(*entries):
            """`git ls-files -s -z` bytes for (mode, path) pairs."""
            return b"".join(f"{mode} {'0' * 40} 0\t{name}".encode() + b"\0" for mode, name in entries)

        def test_parse_modes_reads_git_ls_files_stage_output(self):
            modes = wsl_mirror.parse_modes(self.index(("100755", "scripts/run.sh"), ("100644", "a.txt")))
            self.assertEqual(modes, {("scripts", "run.sh"): "100755", ("a.txt",): "100644"})
            with self.assertRaises(wsl_mirror.GuardError):
                wsl_mirror.parse_modes(b"scripts/run.sh\0")

        def test_wanted_mode_follows_the_index_then_the_shebang(self):
            write(self.src / "tool.sh", "#!/bin/sh\n")
            write(self.src / "plain.sh", "echo hi\n")
            modes = {("tool.sh",): "100644", ("plain.sh",): "100755"}
            self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "tool.sh"), ("tool.sh",), modes), 0o644,
                             "tracked 100644 stays 0644 even with a shebang")
            self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "plain.sh"), ("plain.sh",), modes), 0o755,
                             "tracked 100755 is executable without a shebang")
            self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "tool.sh"), ("new.sh",), modes), 0o755,
                             "untracked: shebang decides")
            self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "plain.sh"), ("new.sh",), modes), 0o644)
            self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "tool.sh")), 0o755, "no modes file: shebang decides")

        @unittest.skipIf(os.name == "nt", "POSIX permission bits")
        def test_mirrored_files_take_their_mode_from_the_index_not_the_source_bits(self):
            write(self.src / "run.sh", "#!/bin/sh\n")
            write(self.src / "untracked.sh", "#!/bin/sh\n")
            write(self.src / "data.txt", "d")
            for name in ("run.sh", "untracked.sh", "data.txt", "a.txt"):
                os.chmod(self.src / name, 0o777)                    # what drvfs shows: everything executable
            modes = self.index(("100755", "run.sh"), ("100644", "data.txt"), ("100644", "a.txt"))
            self.run_mirror_modes(listing("run.sh", "untracked.sh", "data.txt", "a.txt"), modes)
            got = {name: os.stat(self.dst / name).st_mode & 0o777 for name in ("run.sh", "untracked.sh", "data.txt", "a.txt")}
            self.assertEqual(got, {"run.sh": 0o755, "untracked.sh": 0o755, "data.txt": 0o644, "a.txt": 0o644})
            # An unchanged file whose index mode changed is chmod-ed in place (content kept, mtime kept).
            self.stamp_old("data.txt")
            self.run_mirror_modes(listing("run.sh", "untracked.sh", "data.txt", "a.txt"),
                                  self.index(("100755", "data.txt"), ("100755", "run.sh"), ("100644", "a.txt")))
            self.assertEqual(os.stat(self.dst / "data.txt").st_mode & 0o777, 0o755)
            self.assertEqual(self.mtime("data.txt"), OLD)

        def run_mirror_modes(self, data, modes):
            return wsl_mirror.mirror(str(self.src), data, str(self.dst), root=str(self.root), modes_data=modes)

        # --- guards: each refuses before any change ---
        def assert_refused(self, data, dst=None):
            with self.assertRaises(wsl_mirror.GuardError):
                self.run_mirror(data, dst)

        def test_destination_outside_root_refused(self):
            outside = self.base / "elsewhere" / "src"
            write(outside / "victim.txt", "keep")
            self.assert_refused(listing("a.txt"), outside)
            self.assert_refused(listing("a.txt"), self.root / ".." / "escape")
            self.assert_refused(listing("a.txt"), self.root)  # the root itself is not a destination
            self.assertEqual((outside / "victim.txt").read_text(), "keep")
            self.assertFalse((self.root.parent / "escape").exists())

        def test_bad_list_entries_refused(self):
            for bad in ("../up.txt", "dir/../../x", "/abs.txt", "C:/abs.txt", "dir//b.txt", "./a.txt",
                        "build-linux/injected.txt", "build/x"):
                with self.subTest(bad=bad):
                    self.assert_refused(listing("a.txt", bad))
            self.assertFalse(self.dst.exists(), "refused runs created nothing")

        def test_source_symlink_refused(self):
            try_symlink(self, str(self.src / "a.txt"), str(self.src / "link.txt"))
            self.assert_refused(listing("a.txt", "link.txt"))
            try_symlink(self, str(self.src / "dir"), str(self.src / "linkdir"), directory=True)
            self.assert_refused(listing("a.txt", "linkdir/b.txt"))
            self.assertFalse(self.dst.exists())

        def test_destination_symlink_never_followed(self):
            self.run_mirror(listing("a.txt", "dir/b.txt"))
            outside = self.base / "outside"
            write(outside / "victim.txt", "keep")
            try_symlink(self, str(outside), str(self.dst / "olddir"), directory=True)  # unlisted -> extra
            write(self.dst / "stray.txt", "would be deleted")
            self.assert_refused(listing("a.txt", "dir/b.txt"))
            self.assertEqual((outside / "victim.txt").read_text(), "keep")
            self.assertTrue((self.dst / "stray.txt").exists(), "nothing deleted on a refused run")

        def test_destination_itself_symlink_refused(self):
            outside = self.base / "outside"
            write(outside / "victim.txt", "keep")
            link = self.root / "label2"
            try_symlink(self, str(outside), str(link), directory=True)
            self.assert_refused(listing("a.txt"), link)                 # link itself
            self.assert_refused(listing("a.txt"), link / "src")         # resolves outside the root
            self.assertEqual(sorted(p.name for p in outside.iterdir()), ["victim.txt"])
            inside = self.root / "real" / "src"                         # a link even to a dir inside the root
            write(inside / "keep.txt", "keep")
            try_symlink(self, str(inside), str(self.root / "alias"), directory=True)
            self.assert_refused(listing("a.txt"), self.root / "alias")
            self.assertEqual((inside / "keep.txt").read_text(), "keep")


    class CliTests(unittest.TestCase):
        """The command line uses ~/tmp/crux-gates/ (HOME / USERPROFILE redirected to a temp dir)."""

        def setUp(self):
            self.temp = tempfile.TemporaryDirectory(prefix="wsl-mirror-cli-")
            self.base = Path(self.temp.name).resolve()
            self.home = self.base / "home"
            (self.home / "tmp" / "crux-gates").mkdir(parents=True)
            self.src = self.base / "wt"
            write(self.src / "a.txt", "alpha")
            self.list = self.base / "files.nul"
            self.list.write_bytes(listing("a.txt"))
            self.env = dict(os.environ, HOME=str(self.home), USERPROFILE=str(self.home))

        def tearDown(self):
            self.temp.cleanup()

        def run_cli(self, dst, *extra):
            return subprocess.run([sys.executable, "-I", str(SCRIPT), "--src", str(self.src), "--list", str(self.list),
                                   *extra, "--dst", dst], capture_output=True, text=True, env=self.env, timeout=60)

        def test_git_dir_marker_written_and_kept_across_runs(self):
            # The mirror has no .git; check_zed_grammar_pin.py reads the repository named in .crux-git-dir.
            git_dir = str(self.base / "repo" / ".git")
            result = self.run_cli("~/tmp/crux-gates/lbl/src", "--git-dir", git_dir)
            self.assertEqual(result.returncode, 0, result.stderr)
            marker = self.home / "tmp" / "crux-gates" / "lbl" / "src" / ".crux-git-dir"
            self.assertEqual(marker.read_text(encoding="utf-8"), git_dir + "\n")
            result = self.run_cli("~/tmp/crux-gates/lbl/src", "--git-dir", git_dir)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("0 deleted", result.stderr)
            self.assertTrue(marker.is_file())
            result = self.run_cli("~/tmp/crux-gates/lbl/src", "--git-dir", "relative/.git")
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

        @unittest.skipIf(os.name == "nt", "POSIX permission bits")
        def test_modes_flag_sets_the_exec_bit_from_the_index(self):
            modes = self.base / "modes.nul"
            modes.write_bytes(f"100755 {'0' * 40} 0\ta.txt".encode() + b"\0")
            result = self.run_cli("~/tmp/crux-gates/lbl/src", "--modes", str(modes))
            self.assertEqual(result.returncode, 0, result.stderr)
            target = self.home / "tmp" / "crux-gates" / "lbl" / "src" / "a.txt"
            self.assertEqual(os.stat(target).st_mode & 0o777, 0o755)
            bad = self.base / "bad.nul"
            bad.write_bytes(b"a.txt\0")
            result = self.run_cli("~/tmp/crux-gates/lbl/src", "--modes", str(bad))
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

        def test_tilde_destination_mirrors_and_prints_it(self):
            result = self.run_cli("~/tmp/crux-gates/lbl/src")
            self.assertEqual(result.returncode, 0, result.stderr)
            expected = os.path.realpath(self.home / "tmp" / "crux-gates" / "lbl" / "src")
            self.assertEqual(result.stdout.strip().splitlines()[-1], expected)
            self.assertEqual((Path(expected) / "a.txt").read_text(), "alpha")
            self.assertIn("1 written", result.stderr)

        def test_outside_root_exits_2(self):
            outside = self.base / "outside"
            write(outside / "victim.txt", "keep")
            result = self.run_cli(str(outside))
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("refused", result.stderr)
            self.assertEqual((outside / "victim.txt").read_text(), "keep")

    return [("MirrorTests", MirrorTests), ("CliTests", CliTests)]


def _section_arch_generator() -> list[tuple[str, type[unittest.TestCase]]]:
    """Check generated schema labels even on hosts without the pinned Clang."""

    import sys
    import unittest
    from pathlib import Path
    from unittest.mock import patch

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import gen_arch_intrinsics as generator


    def schema(text):
        lines = text.splitlines()
        start = next(i for i, line in enumerate(lines) if line.startswith("// AGNI_ARCH_ROW("))
        return lines[start:start + 6]


    class ArchGeneratorTest(unittest.TestCase):
        def test_row_descriptions_match_both_tables(self):
            with (patch.object(generator, "run", return_value=generator.PINNED),
                  patch.object(generator, "surface", return_value=({}, "empty")),
                  patch.object(generator, "recipes", return_value={}),
                  patch.object(generator, "macro_rows", return_value=[])):
                for arch in generator.ARCHES.values():
                    with self.subTest(target=arch["triple"]):
                        expected = (ROOT / "src" / "target" / arch["out"]).read_text(encoding="utf-8")
                        actual = schema(generator.generate("clang", arch))
                        self.assertIn("Agni result, Agni params", actual[0])
                        self.assertEqual(schema(expected), actual)

    return [("ArchGeneratorTest", ArchGeneratorTest)]


for _factory in (
    _section_doc_examples_std,
    _section_doc_links,
    _section_doc_site,
    _section_manual_selftest,
    _section_manual_site,
    _section_doc_rationale,
    _section_editor_manifests,
    _section_std_index_imports,
    _section_syntax_fixtures,
    _section_ctest_shard,
    _section_job_guard,
    _section_wsl_mirror,
    _section_arch_generator,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.select(all_names, os.environ["AGNI_TEST_SHARD"])
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()

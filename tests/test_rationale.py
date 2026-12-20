"""Exercise the rationale check on a source archive without Git or network."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "check_rationale.py"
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


if __name__ == "__main__":
    unittest.main()

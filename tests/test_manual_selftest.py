"""Runner self-test for tests/test_manual.py (history.md#manual "Doc-test harness", fail-on-old).
Fixtures: tests/manual_fixtures/{pass,drift,output}. The pass / drift cases use the real cruxc; expect-output
uses a stub compiler because cruxc has no stdout channel yet (the runtime writes only stderr).
Usage: test_manual_selftest.py CRUXC WORK_DIR [unittest args]"""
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

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import test_manual as manual  # noqa: E402

FIXTURES = ROOT / "tests" / "manual_fixtures"
CRUXC = ""
WORK = Path()

STUB = """import sys
if sys.argv[1] == "run":
    sys.stdout.write("hello\\nworld\\n")
"""


def run_real(docs: Path, sub: str):
    return manual.run_docs(docs, [CRUXC], WORK / sub)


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
            self.assertEqual(manual.main(["x", CRUXC, str(WORK / "cli-pass"), "--docs", str(FIXTURES / "pass")]), 0)
            self.assertEqual(manual.main(["x", CRUXC, str(WORK / "cli-drift"), "--docs", str(FIXTURES / "drift")]),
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
        example = "```crux expect-error=E0102\n" + bad + "```\n"
        for label, text in {
            "no example": marker,
            "heading": marker + "## Next\n" + example,
            "paragraph": marker + "\nDifferent rule.\n" + example,
            "other fence": marker + "```text\nNote\n```\n" + example,
            "two claims": marker + marker + example,
            "wrong code": marker.replace("E0102", "E0103") + example,
            "ignore": marker + "```crux ignore\n" + bad + "```\n",
            "passing block": marker + "```crux\nmodule example; fn main() {}\n```\n",
            "wrong entry": marker + "```crux file=lib.agni\nmodule lib;\n```\n"
                            + "```crux file=main.agni\nmodule example; fn main() {}\n```\n",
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
                "```crux file=lib.agni\nmodule lib;\npub fn value(): i32 { return 1; }\n```\n\n"
                "```crux file=main.agni expect-error=E0102\nmodule example;\nimport lib;\n"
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
        example = ("```crux file=lib/{n}.agni\nmodule lib::{n};\n\npub fn value(): i32 {{\n    return {v};\n}}\n```\n\n"
                   "```crux run expect-exit={v} file=main.agni\nmodule app;\n\nimport lib::{n};\n\n"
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
        example = ("```crux file=lib/{n}.agni\nmodule lib::{n};\n\npub fn value(): i32 {{\n    return {v};\n}}\n```\n\n"
                   "```crux run expect-exit={v} file=main.agni\nmodule app;\n\nimport lib::{n};\n\n"
                   "fn main(): i32 {{\n    return {n}::value();\n}}\n```\n")
        with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
            docs = Path(raw)
            (docs / "rejected.md").write_text("# t\n\n" + example.format(n="one", v=1)
                                              + "\n```crux bogus-attr\nmodule a;\n```\n\n"
                                              + example.format(n="two", v=2), encoding="utf-8", newline="\n")
            report = run_real(docs, "rejected")
        self.assertEqual(len(report.failures), 1, report.failures)
        self.assertIn("bogus-attr", report.failures[0])
        self.assertEqual(report.passed, 4)

    def test_failed_group_and_rejected_block_are_counted(self):
        """fail-on-old: a failing file= group counted one failure (2 blocks), a rejected block no block."""
        group = ("```crux file=lib/one.agni\nmodule lib::one;\n\npub fn value(): i32 {\n    return 1;\n}\n```\n\n"
                 "```crux run expect-exit=7 file=main.agni\nmodule app;\n\nimport lib::one;\n\n"
                 "fn main(): i32 {\n    return one::value();\n}\n```\n")
        with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
            docs = Path(raw)
            (docs / "counts.md").write_text("# t\n\n" + group + "\n```crux bogus-attr\nmodule a;\n```\n",
                                            encoding="utf-8", newline="\n")
            report = run_real(docs, "counts")
        self.assertEqual(len(report.failures), 2, report.failures)
        self.assertEqual((report.blocks, report.passed, report.failed), (3, 0, 3))
        self.assertEqual(report.summary(), "3 blocks, 0 pass, 3 fail, 0 ignored, 0 vendor-skipped")

    def test_vendor_attr_checks_only_when_not_installed(self):
        """vendor=: a missing library -> check only (a wrong exit still passes, counted vendor-skipped); all
        installed -> the block runs (the wrong exit fails); vendor= without a run mode / bad names rejected."""
        text = ("# t\n\n```crux run expect-exit=41 vendor=zstd,lz4\nmodule a;\n\nfn main(): i32 {\n    return 42;\n}\n```\n\n"
                "```crux vendor=zstd\nmodule b;\n```\n\n"
                "```crux run vendor=Bad/../x\nmodule c;\n\nfn main() {\n}\n```\n")
        with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
            docs = Path(raw) / "docs"
            docs.mkdir()
            (docs / "vendor.md").write_text(text, encoding="utf-8", newline="\n")
            root = Path(raw) / "vendor"
            (root / "zstd").mkdir(parents=True)
            (root / "zstd" / "DEPS").write_text("", encoding="utf-8")
            with mock.patch.dict(os.environ, {"CRUX_INTERNAL_VENDOR_ROOT": str(root)}):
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
        text = ("# t\n\n```crux compile run\nmodule a;\n\nfn main() {\n}\n```\n\n"
                "```crux ignore expect-error=E0102\nmodule a;\n```\n\n"
                f"```crux file=lib/one.agni\n{one}```\n\n```crux file=lib/one.agni\n{one}```\n\n"
                f"```crux run expect-exit=1 file=main.agni\n{main}```\n")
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
        stub = WORK / "stub_cruxc.py"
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
                "# t\n\n```output\norphan\n```\n\n```crux run expect-output\nmodule a;\n```\n\n"
                "```crux expect-error=E0102 run\nmodule a;\n```\n\n```crux file=../x.agni\nmodule a;\n```\n\n"
                "```crux\nunterminated\n", encoding="utf-8", newline="\n")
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
        lib = "```crux file=lib/one.agni\nmodule lib::one;\n\npub fn value(): i32 {\n    return true;\n}\n```\n\n"
        main = ("```crux {mode} file=main.agni\nmodule app;\n\nimport lib::one;\n\n"
                "fn main(): i32 {{\n    return one::value();\n}}\n```\n")
        missing = ("```crux file=lib/one.agni\nmodule lib::one;\n```\n\n```crux run file=main.agni\nmodule app;\n\n"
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
    """history.md#crux-doc "`@example` doc-tests": `cruxc doc --format json` examples[] run by --doc-json."""

    def doc_json(self, source: Path, out: Path) -> Path:
        out.parent.mkdir(parents=True, exist_ok=True)
        result = subprocess.run([CRUXC, "doc", str(source), "--format", "json", "--out", str(out)],
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        return out

    def test_fixture_examples_pass(self):
        path = self.doc_json(FIXTURES / "doc" / "examples.agni", WORK / "docjson" / "examples.json")
        lines = [(e["line"], e["attrs"]) for m in json.loads(path.read_text(encoding="utf-8"))["modules"]
                 for owner in [m, *m["items"]] for e in owner["examples"]]
        self.assertEqual(lines, [(4, "run expect-exit=3"), (18, ""), (25, "expect-error=E0102"), (40, "ignore")])
        report = manual.run_doc_json(path, [CRUXC], WORK / "docjson-pass")
        self.assertEqual(report.failures, [])
        self.assertEqual((report.blocks, report.passed, report.ignored), (4, 3, 1))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(manual.main(["x", CRUXC, str(WORK / "docjson-cli"), "--doc-json", str(path)]), 0)

    def test_option_without_value_is_a_usage_error(self):
        # Was an IndexError traceback when the option was the last argument.
        for option in ("--module-root", "--doc-json", "--docs"):
            with self.subTest(option=option), contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(manual.main(["x", CRUXC, str(WORK / "usage"), option]), 2)
                self.assertIn(f"missing value after {option}", err.getvalue())

    def test_edited_example_fails_at_its_line(self):
        with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
            source = Path(raw) / "edited.agni"
            text = (FIXTURES / "doc" / "examples.agni").read_text(encoding="utf-8")
            source.write_text(text.replace("expect-exit=3", "expect-exit=4"), encoding="utf-8", newline="\n")
            path = self.doc_json(source, Path(raw) / "edited.json")
            report = manual.run_doc_json(path, [CRUXC], WORK / "docjson-edited")
        self.assertEqual(len(report.failures), 1, report.failures)
        self.assertTrue(report.failures[0].startswith("edited.agni:4: run expect-exit=4: FAIL"), report.failures)

    def test_output_fence_and_runner_errors(self):
        with tempfile.TemporaryDirectory(dir=WORK.parent) as raw:
            source = Path(raw) / "out.agni"
            source.write_text("/// M.\n///\n/// @example run expect-output\n/// ```crux\n/// module a;\n/// ```\n"
                              "/// ```output\n/// hello\n/// world\n/// ```\n/// @example run expect-output\n"
                              "/// ```crux\n/// module b;\n/// ```\n/// @example bogus\n/// ```crux\n/// module c;\n"
                              "/// ```\nmodule out;\n\nfn main() {}\n", encoding="utf-8", newline="\n")
            path = self.doc_json(source, Path(raw) / "out.json")
            examples = json.loads(path.read_text(encoding="utf-8"))["modules"][0]["examples"]
            self.assertEqual([e["output"] for e in examples], ["hello\nworld\n", None, None])
            WORK.mkdir(parents=True, exist_ok=True)
            stub = WORK / "stub_cruxc.py"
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
        stub = WORK / "stub_cruxc.py"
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

    SUFFIXES = {".cpp", ".hpp", ".h", ".c", ".def", ".in"}

    def test_every_source_code_is_indexed(self):
        found = set()
        for root in (ROOT / "src", ROOT / "runtime"):
            for path in root.rglob("*"):
                if path.is_file() and path.suffix in self.SUFFIXES:
                    found.update(re.findall(r"\b[EPWF][0-9]{4}\b", path.read_text(encoding="utf-8", errors="replace")))
        text = (ROOT / "docs" / "manual" / "13-diagnostics.md").read_text(encoding="utf-8")
        indexed = set(re.findall(r"^\| `([EPWF][0-9]{4})`", text, re.M))
        self.assertGreater(len(found), 30)
        self.assertEqual(sorted(found - indexed), [], "code in src/ or runtime/ missing from the ch. 13 index")


if __name__ == "__main__":
    CRUXC, WORK = sys.argv[1], Path(sys.argv[2])
    WORK.mkdir(parents=True, exist_ok=True)
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])

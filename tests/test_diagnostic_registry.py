"""Guard the authoritative diagnostic registry and compiler/runtime messages."""
import importlib.util
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cpp_source import CPP_SUFFIXES, LEXEME, parser_sources, source_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("registry", ROOT / "scripts" / "gen_diagnostic_index.py")
registry = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(registry)
CODE = re.compile(r"\b[EPWF][0-9]{4}\b")
SUFFIXES = CPP_SUFFIXES | {".c", ".in"}
TABLES = {"src/diagnostic_index.inc", "src/diagnostic_chapters.inc"}


def sources(root=ROOT):
    """Scan compiler and runtime inputs independently of the tables they populate."""
    for folder in ("src", "runtime"):
        paths = [path for path in source_paths(root / folder, suffixes=SUFFIXES)
                 if path.relative_to(root).as_posix() not in TABLES]
        if not paths:
            raise AssertionError(f"No diagnostic sources under {folder}")
        for path in paths:
            yield path.relative_to(root), path.read_text(encoding="utf-8", errors="replace")


def uncovered(registered, source):
    return set(CODE.findall(source)) - registered


def rule_files(root, stems, suffixes):
    paths = [path for path in source_paths(root, suffixes=suffixes) if path.stem in stems]
    if not paths:
        raise AssertionError(f"Missing diagnostic source under {root}: {stems}")
    return paths


def declared_rules():
    headers = rule_files(ROOT / "src", ("DiagnosticRules",), {".hpp", ".h"})
    if len(headers) != 1:
        raise AssertionError(f"Ambiguous diagnostic rule declarations: {headers}")
    source = headers[0].read_text(encoding="utf-8")
    rules = re.findall(r'inline constexpr Rule (\w+)\s*\{\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)"\s*\};',
                       source)
    if len(rules) != source.count("inline constexpr Rule ") or not rules:
        raise AssertionError("incomplete diagnostic rule inventory")
    return rules


def producer_references(root, symbols):
    """Map declared rules to producer sites while preserving physical line numbers."""
    # Rules can be passed to an emitter or assigned into a report. Readers
    # comparing a code or name (for instance, editor actions) are not emitters.
    qualified = re.compile(
        r"(?P<assignment>(?<![!=<>])=\s*)?\bDiagnosticRules\s*::\s*"
        r"(?P<symbol>\w+)\b(?P<field>\s*\.)?")
    # require_unsafe calls fail inside the rules namespace.
    local = re.compile(r"\b[Ff]ail\s*\(\s*source\s*,\s*(?P<symbol>\w+)\s*,")
    references = {}
    for path in source_paths(root):
        text = path.read_text(encoding="utf-8")
        if "DiagnosticRules" not in text and path.stem not in {"diagnostic_rules", "DiagnosticRules"}:
            continue
        code = LEXEME.sub(lambda token: " " + "\n" * token[0].count("\n"), text)
        patterns = (qualified, local) if path.stem in {"diagnostic_rules", "DiagnosticRules"} else (qualified,)
        name = path.relative_to(root).as_posix()
        for pattern in patterns:
            line, start = 1, 0
            for match in pattern.finditer(code):
                symbol = match["symbol"]
                if symbol not in symbols:
                    continue
                if pattern is qualified and match["field"] and not match["assignment"]:
                    continue
                offset = match.start("symbol")
                line += code.count("\n", start, offset)
                start = offset
                references.setdefault(symbol, []).append(f"{name}:{line}")
    if not references:
        raise AssertionError(f"No diagnostic producer references under {root}")
    return references


class Registry(unittest.TestCase):
    def test_producer_references_follow_moved_sources(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            nested = root / "sema/passes"
            nested.mkdir(parents=True)
            (root / "Checker.cpp").write_text(
                'if (x == DiagnosticRules::rule.code) {}\n'
                'const char* s = "DiagnosticRules::rule";\n'
                '/* DiagnosticRules::rule */\n', encoding="utf-8")
            with self.assertRaisesRegex(AssertionError, "No diagnostic producer"):
                producer_references(root, {"rule"})
            (nested / "checker.cc").write_text(
                '/* a\nb */\nemit(DiagnosticRules::\n  rule, span);\n', encoding="utf-8")
            (nested / "diagnostic_rules.h").write_text(
                'report.code = DiagnosticRules::rule.code;\n', encoding="utf-8")
            (root / "diagnostic_rules.h").write_text(
                'inline constexpr Rule rule{};\nfail(source,\n  rule, span);\n', encoding="utf-8")
            self.assertEqual(producer_references(root, {"rule"}), {
                "rule": ["diagnostic_rules.h:3", "sema/passes/checker.cc:4",
                         "sema/passes/diagnostic_rules.h:1"]})

    def test_source_discovery(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            inputs = ("src/old.cpp", "src/main.cc", "src/target/main.cc", "src/config.h",
                      "src/target/config.h", "src/target/ops.def", "src/other/diagnostic_index.inc",
                      "runtime/diagnostic_chapters.inc", "runtime/lib.c", "runtime/config.hpp.in")
            for name in (*inputs, "src/diagnostic_index.inc", "src/diagnostic_chapters.inc"):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('fail("E9999", "see D1088");', encoding="utf-8")
            files = {path.as_posix(): source for path, source in sources(root)}
            self.assertEqual(set(inputs), set(files))
            for name, source in files.items():
                self.assertEqual(uncovered({"E0123"}, source), {"E9999"}, name)
                self.assertEqual(list(leaks(source)), [(1, "D1088")], name)

    def test_empty_source_roots(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            (root / "src").mkdir()
            (root / "src/diagnostic_index.inc").touch()
            with self.assertRaisesRegex(AssertionError, "src"):
                list(sources(root))
            (root / "src/main.cc").touch()
            with self.assertRaisesRegex(AssertionError, "runtime"):
                list(sources(root))

    def test_all_codes_declared(self):
        entries = list(registry.entries((ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8")))
        registered = {code for code, _, _ in entries}
        required = {"E0001", "E0002", "E0003", "E0004", "E0210", "E0211", "E0865", "E0922", "E0923"}
        self.assertFalse(required - registered)
        self.assertIn("destructor", dict((code, meaning) for code, meaning, _ in entries)["E0210"])
        missing = {str(path): sorted(codes) for path, source in sources()
                   if (codes := uncovered(registered, source))}
        self.assertEqual({}, missing)

    def test_json_schema_accepts_registered_codes(self):
        entries = list(registry.entries((ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8")))
        for filename in ("diagnostics.schema.json", "diagnostics-1.2.schema.json"):
            schema = json.loads((ROOT / "docs" / filename).read_text(encoding="utf-8"))
            pattern = schema["$defs"]["diagnostic"]["properties"]["code"]["pattern"]
            for code, _, _ in entries:
                self.assertRegex(code, pattern)
            self.assertNotRegex("F123", pattern)

    def test_structured_rules(self):
        entries = registry.entries((ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8"))
        registered = {code for code, _, _ in entries}
        schema = json.loads((ROOT / "docs" / "diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
        fields = schema["$defs"]["diagnostic"]["properties"]
        rules = [(code, kind, name) for _, code, kind, name in declared_rules()]
        self.assertEqual(len(rules), len({name for _, _, name in rules}))
        for code, kind, name in rules:
            self.assertIn(code, registered)
            self.assertIn(kind, fields["kind"]["enum"])
            self.assertRegex(name, fields["rule"]["pattern"])
        self.assertEqual({kind for code, kind, _ in rules if code == "E0202"}, {"proven", "conservative"})
        self.assertIn(("E0205", "proven", "move.consuming-argument"), rules)
        self.assertEqual({name for code, kind, name in rules if code == "E0100" and kind == "proven"},
                         {"resolution.unknown-" + item for item in ("type", "function", "binding", "constant")})
        self.assertIn(("E0203", "conservative", "move.incoming-path"), rules)
        self.assertIn(("E0204", "conservative", "borrow.possible-return-source"), rules)
        for code, name in [("E0204", "borrow.return-receiver"), ("E0207", "storage.boxed-capture")]:
            self.assertIn((code, "proven", name), rules)
        self.assertEqual({kind for code, kind, _ in rules if code == "E0902"}, {"conservative"})
        self.assertIn(("E0901", "unsupported", "async.task-group"), rules)
        self.assertIn(("E0901", "unsupported", "import.module-reexport"), rules)
        self.check_typed_sites(ROOT / "src")

    def check_typed_sites(self, root):
        # Keep every matching implementation on the typed path throughout a move.
        implementations = {".cpp", ".cc"}
        borrowing = rule_files(root, ("borrowing", "check_borrows", "borrow_pass", "BorrowPass"), implementations)
        checker = rule_files(root, ("Checker", "check_program", "CheckProgram"), implementations)
        parser = rule_files(root, ("parser", "Parser"), implementations)
        parser.extend(root / name for name in parser_sources(root))
        # A split pass can emit diagnostics without going through the driver.
        passes = [path for path in source_paths(root)
                  if path.relative_to(root).parts[0] in {"sema", "borrow", "analysis"}]
        results = [root / "borrow/Results.hpp"]
        self.assertTrue(results[0].is_file(), str(results[0]))
        for path in sorted(set(borrowing + checker + passes + parser)):
            self.assertNotRegex(path.read_text(encoding="utf-8"), r'\b(?:fail|Fail)\s*\(\s*"E020[347]"', str(path))
        for path in sorted(set(borrowing + checker + passes + results)):
            self.assertNotRegex(path.read_text(encoding="utf-8"), r'"E0[29]02"', str(path))

    def test_typed_sites_during_move(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            for name in ("borrow/check_borrows.cc", "borrow/Results.hpp", "syntax/Parser.cpp",
                         "Checker.cpp", "sema/check_program.cc", "other/Checker.cpp",
                         "sema/passes/Signatures.cpp", "syntax/Declarations.cpp", "borrow/impl/loan.h"):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.touch()
            self.check_typed_sites(root)
            coordinator = root / "analysis/BorrowPass.cpp"
            coordinator.parent.mkdir()
            (root / "borrow/check_borrows.cc").rename(coordinator)
            self.check_typed_sites(root)
            for name, code in (("other/Checker.cpp", 'Fail("E0203");'),
                               ("analysis/BorrowPass.cpp", '"E0902"'),
                               ("borrow/Results.hpp", '"E0902"'),
                               ("sema/passes/Signatures.cpp", '"E0202"'),
                               ("syntax/Declarations.cpp", 'fail("E0204");'),
                               ("borrow/impl/loan.h", 'fail("E0207");')):
                (root / name).write_text(code, encoding="utf-8")
                with self.assertRaisesRegex(AssertionError, Path(name).name):
                    self.check_typed_sites(root)
                (root / name).write_text("", encoding="utf-8")
            (root / "syntax/Parser.cpp").unlink()
            with self.assertRaisesRegex(AssertionError, "parser"):
                self.check_typed_sites(root)

    def test_duplicate_malformed_missing(self):
        row = 'DIAGNOSTIC(E0123, "test message", "3")\n'
        with self.assertRaisesRegex(ValueError, "duplicate E0123"):
            list(registry.entries(row * 2))
        with self.assertRaisesRegex(ValueError, "malformed entry"):
            list(registry.entries(row.replace("E0123", "E123")))
        self.assertEqual(uncovered({"E0123"}, 'source.fail("E0124", "test", span);'), {"E0124"})


# Ignore comments and character literals. Keep adjacent ordinary C++ strings together
# so wrapping a long message does not evade the check.
TOKEN = re.compile(
    r"""//[^\n]* | /\*.*?\*/ | '(?:\\.|[^'\\\n])'
        | R"(\w*)\((.*?)\)\1"
        | "((?:\\.|[^"\\\n])*)"
    """, re.S | re.X)
INTERNAL = re.compile(
    r"\b(?:D-?(?:[A-Z]+[.-]?)?\d+|(?:RF?|H|L|G|A|B|SA\.|PF|UA\.)\d+[a-z]?(?:[.-]\d+[a-z]?)*"
    r"|M\d{1,2}[a-z]?)\b")
MANGLED = re.compile(r"\$closure\d+|\$env\b|\$(?:op|gen)\b")


def leaks(source):
    pending = ""
    end = 0
    for token in TOKEN.finditer(source):
        if source[end:token.start()].strip():
            pending = ""
        end = token.end()
        piece = token[2] if token[2] is not None else token[3]
        if piece is None:
            continue
        pending += piece
        # Standalone pieces construct compiler identities. A sentence containing
        # one of those names would expose that identity to readers.
        if match := INTERNAL.search(pending) or (
                pending not in {"$env", "$env.", "$op", "$gen"} and MANGLED.search(pending)):
            yield source.count("\n", 0, token.start()) + 1, match[0]
            pending = ""


class MessageLint(unittest.TestCase):
    def test_internal_notes_stay_out_of_strings(self):
        found = []
        for path, source in sources():
            for line, name in leaks(source):
                found.append(f"{path}:{line}: {name}")
        entries = (ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8")
        for code, meaning, _ in registry.entries(entries):
            if match := INTERNAL.search(meaning) or MANGLED.search(meaning):
                found.append(f"diagnostic_index.inc: {code}: {match[0]}")
        if found:
            self.fail(f"{len(found)} internal identifiers in literals:\n" + "\n".join(found))

    def test_message_controls(self):
        for name in ("$closure7$env", "fn$op", "gen$gen", "$env"):
            self.assertTrue(list(leaks(f'fail("unexpected {name}");')), name)
        for name in ("D1088", "D-C59", "D-H4.5", "D-GX.79", "R9", "R4d", "SA.7", "H3.4b", "M1"):
            self.assertTrue(list(leaks(f'fail("unsupported ({name})");')), name)
        self.assertTrue(list(leaks('fail("unsupported (D" /* note */ "1088)");')))
        self.assertTrue(list(leaks('fail(R"text(see D601)text");')))
        self.assertFalse(list(leaks('suffix = "$op"; env = "$env.";')))
        self.assertFalse(list(leaks('// D456\n/* "R9" */ fail("P0001");')))


if __name__ == "__main__":
    unittest.main()

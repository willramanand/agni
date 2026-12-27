"""Test-Perf P06 verification: conservative impact selection, global fallbacks, shadow recall."""

from __future__ import annotations

from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.impact import ImpactGraph, evaluate_shadow_recall, select_impacted


class TestTP06ImpactAnalysis(unittest.TestCase):
    def _sample_graph_and_inv(self):
        inv = [
            "fmt-lexer",
            "fmt-layout",
            "fmt-render",
            "fmt-cli",
            "formatter",
            "type-parser",
            "borrow-regions",
            "borrow-diff",
            "llvm-smoke",
            "conformance-smoke-0",
            "doc-links",
            "doc-rationale",
            "setup-fixture",
        ]
        g = ImpactGraph(generation="gen-1")
        g.add_edge("tools/fmt/lex.agni", "tools/fmt/layout.agni")
        g.add_edge("tools/fmt/layout.agni", "fmt-layout")
        g.add_edge("tools/fmt/lex.agni", "fmt-lexer")
        g.add_edge("src/borrow/Check.cpp", "borrow-regions")
        g.add_edge("src/borrow/Check.cpp", "borrow-diff")
        g.test_prerequisites["borrow-diff"] = {"setup-fixture"}
        return g, inv

    def test_01_narrow_edit_transitive_and_prerequisites_v15(self):
        g, inv = self._sample_graph_and_inv()
        sel = select_impacted(
            ["src/borrow/Check.cpp"],
            inv,
            graph=g,
            mandatory_smoke=["conformance-smoke-0"],
            unresolved_failures=["llvm-smoke"],
            durations={"borrow-regions": 2.0, "borrow-diff": 70.0, "setup-fixture": 1.0, "llvm-smoke": 5.0},
        )
        self.assertFalse(sel.fallback_full)
        self.assertIn("borrow-regions", sel.selected)
        self.assertIn("borrow-diff", sel.selected)
        self.assertIn("setup-fixture", sel.selected)
        self.assertIn("conformance-smoke-0", sel.selected)
        # Unresolved previous failure prioritized first.
        self.assertEqual(sel.selected[0], "llvm-smoke")
        self.assertNotIn("doc-links", sel.selected)

    def test_02_global_change_and_incomplete_graph_fall_back_to_full_v16(self):
        g, inv = self._sample_graph_and_inv()
        # Global trigger: src/model/Program.hpp
        sel_global = select_impacted(["src/model/Program.hpp"], inv, graph=g)
        self.assertTrue(sel_global.fallback_full)
        self.assertEqual(set(sel_global.selected), set(inv))

        # Invalid baseline -> full fallback
        sel_base = select_impacted(["tools/fmt/lex.agni"], inv, graph=g, baseline_valid=False)
        self.assertTrue(sel_base.fallback_full)
        self.assertEqual(sel_base.fallback_reason, "invalid_or_missing_baseline")
        self.assertEqual(set(sel_base.selected), set(inv))

        # Incomplete graph -> full fallback
        g_inc = ImpactGraph(generation="gen-2", complete=False)
        sel_inc = select_impacted(["tools/fmt/lex.agni"], inv, graph=g_inc)
        self.assertTrue(sel_inc.fallback_full)
        self.assertEqual(sel_inc.fallback_reason, "incomplete_impact_graph")

    def test_03_explicit_filter_discloses_partial_and_old_graph_deletion_v17(self):
        g, inv = self._sample_graph_and_inv()
        old_g = ImpactGraph(generation="gen-0")
        old_g.add_edge("src/legacy/Removed.hpp", "type-parser")

        sel = select_impacted(
            ["src/legacy/Removed.hpp"],
            inv,
            graph=g,
            old_graph=old_g,
            explicit_filter={"fmt-lexer"},
        )
        self.assertTrue(sel.partial_due_to_filter)
        self.assertIn("type-parser", sel.excluded_impacted)
        self.assertEqual(sel.selected, ())

    def test_04_shadow_recall_evaluator(self):
        report = evaluate_shadow_recall(
            [
                ("chg-1", {"fmt-lexer", "fmt-layout"}, {"fmt-lexer", "fmt-layout", "conformance-smoke-0"}),
                ("chg-2", {"borrow-diff"}, {"borrow-regions"}),
            ]
        )
        self.assertEqual(report["recall_status"], "measured")
        self.assertEqual(report["total_failures"], 3)
        self.assertEqual(report["matched_failures"], 2)
        self.assertEqual(len(report["misses"]), 1)
        self.assertEqual(report["misses"][0]["missed_failures"], ["borrow-diff"])

        unmeasured = evaluate_shadow_recall([("chg-clean", set(), {"fmt-lexer"})])
        self.assertEqual(unmeasured["recall_status"], "unmeasured")
        self.assertIsNone(unmeasured["recall"])


if __name__ == "__main__":
    unittest.main()

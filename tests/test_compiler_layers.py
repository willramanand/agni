"""Prove the compiler include guard rejects private and transitive edges."""

from collections import defaultdict
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import check_compiler_layers as layers


class LayersTest(unittest.TestCase):
    def test_forbidden_includes_through_textual_inputs(self):
        for source, target in (("model", "integrations/veyl"), ("syntax", "backend/llvm"),
                               ("lsp", "link"), ("model", "cache"),
                               ("sema", "driver"), ("analysis", "driver"),
                               ("sema", "borrow"),
                               ("backend/x64", "backend/llvm"), ("backend/x64", "link"),
                               ("link", "backend/x64"), ("link", "backend/llvm"), ("link", "driver"),
                               ("link", "cache"), ("cache/products", "cache"),
                               ("backend/llvm", "backend/x64"), ("backend/llvm", "daemon"),
                               ("backend/llvm", "link"), ("backend/llvm", "driver"),
                               ("backend/llvm", "cache"),
                               ("ir", "lowering"), ("ir", "backend/llvm"), ("ir", "driver"),
                               ("ir", "sema"), ("lowering", "sema"), ("lowering", "driver"),
                               ("lowering", "backend/llvm"), ("lowering", "backend/x64"),
                               ("lowering", "cache"), ("lowering", "cache/products"),
                               ("partition", "cache"), ("partition", "cache/products"),
                               ("partition", "driver"), ("partition", "lowering"),
                               ("partition", "backend/llvm"), ("partition", "backend/x64")):
            with self.subTest(source=source, target=target):
                with tempfile.TemporaryDirectory() as directory:
                    root = Path(directory).resolve()
                    (root / "src").mkdir()
                    (root / "src/a.cc").write_text('#include "b.inc"\n', encoding="utf-8")
                    (root / "src/b.inc").write_text('#include "c.h"\n', encoding="utf-8")
                    (root / "src/c.h").touch()
                    owners = {"src/a.cc": source, "src/b.inc": "other", "src/c.h": target}
                    # Both direct edges permitted. The full path must fail.
                    rules = {source: {"other"}, "other": {target}, target: set()}
                    edges = layers.source_edges(owners, root)
                    with self.assertRaisesRegex(ValueError, "forbidden transitive"):
                        layers.enforce(owners, edges, rules, {})

    def test_analysis_reporting_support_is_limited_to_the_timer(self):
        report = "src/analysis/PassReport.hpp"
        caller = "src/analysis/borrow_pass.cc"
        timer = "src/support/stage_timer.h"
        other = "src/support/other.h"
        owners = {report: "analysis", caller: "analysis", timer: "support", other: "support"}
        rules = {"analysis": {"support"}, "support": set()}
        layers.enforce(owners, defaultdict(set, {report: {timer}}), rules, {})
        for source, header in ((report, other), (caller, timer)):
            with self.assertRaisesRegex(ValueError, "neutral stage timer"):
                layers.enforce(owners, defaultdict(set, {source: {header}}), rules, {})

    def test_exemption_is_exact_and_must_expire(self):
        owners = {"old.cc": "syntax", "new.cc": "syntax", "storage.h": "cache"}
        rules = {"syntax": set(), "cache": set()}
        edges = defaultdict(set, {"old.cc": {"storage.h"}})
        debt = {("old.cc", "storage.h"): "Move cache lookup into session"}
        self.assertEqual(layers.enforce(owners, edges, rules, debt), set(debt))
        edges["new.cc"].add("storage.h")
        with self.assertRaisesRegex(ValueError, "new.cc"):
            layers.enforce(owners, edges, rules, debt)
        edges["new.cc"].clear()
        edges["old.cc"] = {"new.cc"}
        with self.assertRaisesRegex(ValueError, "stale"):
            layers.enforce(owners, edges, rules, debt)

    def test_partition_schedules_only_the_async_pass(self):
        caller = "src/partition/async_instance.cc"
        other = "src/partition/clone_statement.cc"
        api = "src/transform/async_transform.h"
        private = "src/transform/frames.h"
        owners = {caller: "partition", other: "partition", api: "transform", private: "transform"}
        rules = {"partition": {"transform"}, "transform": set()}
        layers.enforce(owners, defaultdict(set, {caller: {api}}), rules, {})
        for source, header in ((caller, private), (other, api)):
            edges = defaultdict(set, {source: {header}})
            with self.assertRaisesRegex(ValueError, "may not schedule this transform"):
                layers.enforce(owners, edges, rules, {})

    def test_partition_rechecks_only_through_the_borrow_entry_point(self):
        caller = "src/partition/instance_recheck.cc"
        other = "src/partition/clone_statement.cc"
        api = "src/borrow/check.h"
        private = "src/borrow/results.h"
        owners = {caller: "partition", other: "partition", api: "borrow", private: "borrow"}
        rules = {"partition": {"borrow"}, "borrow": set()}
        layers.enforce(owners, defaultdict(set, {caller: {api}}), rules, {})
        for source, header in ((caller, private), (other, api)):
            edges = defaultdict(set, {source: {header}})
            with self.assertRaisesRegex(ValueError, "may not schedule this borrow check"):
                layers.enforce(owners, edges, rules, {})

    def test_migrated_leaf_must_not_inherit_old_exemptions(self):
        edges = defaultdict(set, {"src/base/x.cc": {"old.h"}, "old.h": {"model.h"}})
        owners = {"src/base/x.cc": "base", "old.h": "base", "model.h": "model"}
        with self.assertRaisesRegex(ValueError, "base reaches"):
            layers.enforce(owners, edges, {"base": set(), "model": set()},
                           {("old.h", "model.h"): "Extract values"})

    def test_migration_exemption_does_not_grant_the_next_hop(self):
        owners = {"document.cc": "lsp", "project.h": "integrations/veyl",
                  "symbols.h": "integrations/veyl"}
        rules = {"lsp": set(), "integrations/veyl": set()}
        edges = defaultdict(set, {"document.cc": {"project.h"}, "project.h": {"symbols.h"}})
        with self.assertRaisesRegex(ValueError, "forbidden transitive"):
            layers.enforce(owners, edges, rules, {("document.cc", "project.h"): "Move query"})

    def test_ninja_requires_every_object_and_known_headers(self):
        root = Path.cwd()
        build = root / "build"
        commands = [dict(file=str(root / "src/a.cc"), directory=str(build), output="a.o")]
        edges = defaultdict(set, {"src/a.cc": {"src/a.h"}})
        record = f"a.o: #deps 2, deps mtime 5 (VALID)\n    {root}/src/a.cc\n    {root}/src/a.h\n"
        self.assertEqual(layers.verify_deps(build, commands, record, edges, root)["objects"], 1)
        for broken in ("", record + "\n" + record, record.replace("#deps 2", "#deps 3"),
                       record.replace("VALID", "STALE"), record.replace("a.h", "b.h"),
                       record.replace("a.cc", "a.h")):
            with self.subTest(record=broken), self.assertRaises(ValueError):
                layers.verify_deps(build, commands, broken, edges, root)


if __name__ == "__main__":
    unittest.main()

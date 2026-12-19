"""Negative controls for the CMake File API reconciliation gate."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import check_compiler_graph as gate


def target(deps=(), libraries=()):
    return dict(dependencies=list(deps), libraries=list(libraries))


class GraphTest(unittest.TestCase):
    def test_bootstrap_closure(self):
        graph = {"agni": target(["agni_formatter_objects"]),
                 "agni_formatter_objects": target(["agni_bootstrap"]),
                 "agni_bootstrap": target(["leaf"]), "leaf": target()}
        gate.check_boundaries(graph)
        graph["leaf"] = target(["agni"])
        with self.assertRaisesRegex(ValueError, "bootstrap cycle"):
            gate.check_boundaries(graph)
        for fmt in ['"generated/formatter/Debug/agni_fmt.lib"', "nested/libagni_fmt.a"]:
            graph["leaf"] = target(libraries=[fmt])
            with self.assertRaisesRegex(ValueError, "links the bootstrapped formatter"):
                gate.check_boundaries(graph)
        del graph["leaf"]
        with self.assertRaisesRegex(ValueError, "missing target"):
            gate.check_boundaries(graph)

    def test_mapping_is_bijective(self):
        rows = [dict(current="src/a.cpp", destination="src/a.cc", platform="all", owner="base"),
                dict(current="src/b.cpp", destination="src/b.cc", platform="windows", owner="host")]
        paths = {"src/a.cpp", "src/b.cpp"}
        self.assertEqual(gate.source_map(paths, rows, True), paths)
        self.assertEqual(gate.source_map(paths, rows, False), {"src/a.cpp"})
        with self.assertRaisesRegex(ValueError, "source map"):
            gate.source_map(paths | {"src/other.cc"}, rows, False)
        rows[1]["destination"] = "src/A.cc"
        with self.assertRaisesRegex(ValueError, "duplicate destination"):
            gate.source_map(paths, rows, False)
        with self.assertRaisesRegex(ValueError, "empty"):
            gate.source_map(set(), [], False)

    def test_commands_belong_to_the_right_target_and_config(self):
        def command(name, config):
            return dict(file="/checkout/src/a.cc", command="clang++ ...",
                        output=f"CMakeFiles/{name}.dir/{config}/src/a.cc.o")

        paths = dict(source="/checkout")
        rows = [command("base", "Debug"), command("base", "Release"), command("test", "Release")]
        entries = gate.compile_entries(rows, paths, "Release", True)
        self.assertEqual(entries, {("base", "src/a.cc"): 1, ("test", "src/a.cc"): 1})
        sources = [dict(path="src/a.cc", compileGroupIndex=0)]
        sources.extend(dict(path=name, isGenerated=True) for name in gate.GENERATED)
        targets = {name: dict(sources=sources, type="STATIC_LIBRARY") for name in ("base", "test")}
        gate.inspect_targets(targets, entries)
        rows[-1] = command("base", "Release")
        with self.assertRaisesRegex(ValueError, "registrations"):
            gate.inspect_targets(targets, gate.compile_entries(rows, paths, "Release", True))
        with self.assertRaisesRegex(ValueError, "empty"):
            gate.compile_entries(rows, paths, "Other", True)
        sources.pop()
        with self.assertRaisesRegex(ValueError, "missing generated"):
            gate.inspect_targets(targets, entries)


if __name__ == "__main__":
    unittest.main()

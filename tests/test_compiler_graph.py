"""Negative controls for the CMake File API reconciliation gate."""

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_compiler_graph as gate
from cpp_source import source_paths, without_comments


def graph_fixture():
    def target(deps=(), libraries=(), generated=()):
        return dict(dependencies=list(deps), libraries=list(libraries), generated=list(generated))

    header = ["/build/generated/build_id.hpp"]
    return {
        "agni": target(["agni_compiler", "agni_tool"], ["generated/formatter/Release/libagni_fmt.a"], header),
        "agni_tool": target(["agni_formatter_objects"]),
        "agni_formatter_objects": target(["agni_bootstrap"]),
        "agni_bootstrap": target(["agni_compiler"]),
        "agni_compiler": target(["agni_runtime"], generated=header),
        "agni_runtime": target(generated=["/build/generated/runtime_objects.inc", "/build/generated/natvis.inc"]),
    }


class GraphTest(unittest.TestCase):
    def test_formatter_refusal_callback_has_c_linkage(self):
        # The bootstrap archive imports this symbol by name. Diagnose an
        # accidental rename before a full compiler link on either platform.
        root = Path(__file__).resolve().parents[1]
        library = (root / "tools/fmt/lib.agni").read_text(encoding="utf-8")
        self.assertRegex(library, r"\bextern\s+C\s+fn\s+fmt_bridge_refused\s*\(")
        definitions = []
        for path in source_paths(root / "src", {".cc", ".cpp"}):
            code = path.read_text(encoding="utf-8")
            if "fmt_bridge_refused" in code:
                definitions.extend(re.findall(
                    r'\bextern\s+"C"\s+void\s+fmt_bridge_refused\s*\([^;{}]*\)\s*noexcept\s*\{',
                    without_comments(code)))
        self.assertEqual(len(definitions), 1, "expected one noexcept C formatter refusal callback")

    def test_documentation_and_protocol_ownership(self):
        protocol = "src/protocol/Json.cpp"
        rendering = "src/doc/markdown/Markdown.cpp"
        html = "src/doc/Html.cpp"
        owners = {protocol: ["agni_protocol"], rendering: ["agni_markdown"], html: ["agni_doc"]}

        def fixture():
            graph = {
                "agni_json_escape": dict(
                    type="STATIC_LIBRARY",
                    sources=["src/support/json_escape/JsonEscape.cpp"],
                    dependencies=[]),
                "agni_protocol": dict(type="STATIC_LIBRARY", sources=[protocol], dependencies=["agni_json_escape"]),
                "agni_markdown": dict(type="STATIC_LIBRARY", sources=[rendering], dependencies=[]),
                "agni_doc": dict(type="STATIC_LIBRARY", sources=[html], dependencies=["agni_frontend", "agni_markdown"]),
                "agni_frontend": dict(dependencies=["agni_protocol"]),
                "agni-json-tests": dict(
                    sources=["tests/host/JsonProtocolTests.cpp"],
                    dependencies=["agni_protocol"],
                    libraries=[r"Release\agni_protocol.lib", r"Release\agni_json_escape.lib"]),
                "agni-markdown-recovery-tests": dict(
                    sources=["tests/host/MarkdownRecoveryTests.cpp"],
                    dependencies=["agni_markdown"],
                    libraries=[r"Release\agni_markdown.lib"]),
                "agni_tool": dict(dependencies=[]),
            }
            for name in ("agni-doc-tests", "agni-doc-markdown-tests"):
                graph[name] = dict(dependencies=["agni_doc"], libraries=['"path with spaces/libagni_doc.a"', "-lagni_markdown"])
            return graph

        gate.check_documentation(fixture(), owners)
        for target, dependency in (("agni_doc", "agni_tool"), ("agni_protocol", "agni_frontend"),
                                   ("agni_frontend", "agni_doc"), ("agni-json-tests", "agni_doc"),
                                   ("agni_frontend", "agni_markdown"), ("agni_markdown", "agni_protocol"),
                                   ("agni-markdown-recovery-tests", "agni_doc")):
            graph = fixture()
            graph[target]["dependencies"].append(dependency)
            with self.subTest(target=target), self.assertRaises(ValueError):
                gate.check_documentation(graph, owners)
        graph = fixture()
        graph["agni-markdown-recovery-tests"]["sources"] = ["tests/doc/other.cpp"]
        with self.assertRaisesRegex(ValueError, "test sources"):
            gate.check_documentation(graph, owners)
        graph = fixture()
        graph["agni-markdown-recovery-tests"]["dependencies"].append("agni_protocol")
        with self.assertRaisesRegex(ValueError, "test dependencies"):
            gate.check_documentation(graph, owners)
        graph = fixture()
        graph["agni_doc"]["dependencies"].remove("agni_markdown")
        with self.assertRaisesRegex(ValueError, "missing agni_markdown"):
            gate.check_documentation(graph, owners)
        for target in ("agni-json-tests", "agni-markdown-recovery-tests", "agni-doc-tests", "agni-doc-markdown-tests"):
            graph = fixture()
            graph[target]["libraries"].append("-lagni_tool")
            with self.subTest(target=target), self.assertRaisesRegex(ValueError, "linked libraries"):
                gate.check_documentation(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_documentation(fixture(), {**owners, protocol: ["agni_protocol", "agni_frontend"]})
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_documentation(fixture(), {**owners, rendering: ["agni_markdown", "agni_doc"]})

    def test_identity_follows_only_concrete_private_link_targets(self):
        script = Path(__file__).resolve().parents[1] / "scripts/compiler_identity.cmake"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for prop, edge, expected in (
                ("INTERFACE_LINK_LIBRARIES", "$<LINK_ONLY:tables>", "tables"),
                ("LINK_LIBRARIES", "tables", "tables"),
                ("INTERFACE_LINK_LIBRARIES", "$<LINK_ONLY:absent>", None),
                ("INTERFACE_LINK_LIBRARIES", "$<LINK_ONLY:$<TARGET_NAME:tables>>", None),
                ("INTERFACE_LINK_LIBRARIES", "$<BUILD_INTERFACE:tables>", None),
                ("INTERFACE_LINK_LIBRARIES", "$<LINK_ONLY:tables>other", None),
                ("SOURCES", "$<LINK_ONLY:tables>", None),
                ("LINK_LIBRARIES", "$<LINK_ONLY:tables>", None),
            ):
                with self.subTest(prop=prop, edge=edge):
                    (root / "CMakeLists.txt").write_text(f"""
cmake_minimum_required(VERSION 3.25)
project(IdentityEdges NONE)
include("{script.as_posix()}")
add_library(tables INTERFACE)
agni_identity_input(owner {prop} "{edge}" resolved)
file(WRITE "${{CMAKE_BINARY_DIR}}/resolved" "${{resolved}}")
""", encoding="utf-8")
                    build = root / "build"
                    result = subprocess.run(["cmake", "-G", "Ninja", "-S", str(root), "-B", str(build)],
                                            text=True, capture_output=True)
                    if expected is None:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("Unsupported build identity expression", result.stderr)
                    else:
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual((build / "resolved").read_text(), expected)

    def test_veyl_dependencies(self):
        def fixture():
            graph = graph_fixture()
            owners = {}
            rows = [dict(current="src/backend/llvm/Optimization.cpp", owner="backend/llvm")]
            for name, files in {
                "agni_veyl_export": ["ModelExport.cpp"], "agni_veyl_cache": ["Cache.cpp", "Manifest.cpp"],
                "agni_veyl_navigation": ["Navigation.cpp"], "agni_veyl_symbols": ["SymbolIndex.cpp"],
                "agni_veyl_project": ["Deployment.cpp", "ProjectBuild.cpp"],
                "agni_frontend": [], "agni-cancel-tests": [], "agni_codegen": [], "veyl-symbol-tests": [],
                "agni_package": [], "agni-package-resolution-tests": [],
                "agni_lsp": [], "agni-fuzz-lsp": [], "agni_doc": [],
            }.items():
                sources = ["src/integrations/veyl/" + f for f in files]
                graph[name] = dict(sources=sources, dependencies=[], libraries=[])
                for path in sources:
                    rows.append(dict(current=path, owner="integrations/veyl"))
                    owners[path] = [name]
            for node in graph.values():
                node.setdefault("sources", [])
            graph["agni_veyl_navigation"]["dependencies"].append("agni_veyl_cache")
            graph["agni_compiler"]["dependencies"].append("agni_frontend")
            graph["agni-cancel-tests"]["dependencies"].append("agni_frontend")
            graph["veyl-symbol-tests"]["dependencies"].append("agni_veyl_symbols")
            graph["agni_package"]["dependencies"].append("agni_veyl_cache")
            graph["agni-package-resolution-tests"]["dependencies"].append("agni_package")
            graph["agni_lsp"]["dependencies"].extend(["agni_veyl_navigation", "agni_package", "agni_doc"])
            graph["agni-fuzz-lsp"]["dependencies"].append("agni_lsp")
            graph["agni_tool"]["dependencies"].extend(["agni_lsp", "agni_package"])
            graph["agni"]["dependencies"].extend(["agni_veyl_project", "agni_veyl_symbols"])
            for driver in ("agni", "agni_bootstrap"):
                graph[driver]["dependencies"].append("agni_veyl_export")
                graph[driver]["libraries"].append("Release/agni_veyl_export.lib")
            return graph, owners, rows

        gate.check_veyl(*fixture())
        for target, field, value in (
                ("agni_frontend", "dependencies", "agni_veyl_export"),
                ("agni-cancel-tests", "dependencies", "agni_codegen"),
                ("agni_frontend", "sources", "src/backend/llvm/Optimization.cpp"),
                ("agni-cancel-tests", "libraries", "-l:libagni_veyl_export.a"),
                ("agni-cancel-tests", "libraries", "C:/build/LLVM.lib"),
                ("agni_veyl_navigation", "dependencies", "agni_veyl_project"),
                ("agni_tool", "dependencies", "agni_veyl_project"),
                ("agni_package", "dependencies", "agni_veyl_navigation"),
                ("agni_package", "dependencies", "agni_formatter_objects"),
                ("agni_package", "dependencies", "agni_codegen"),
                ("agni-package-resolution-tests", "dependencies", "agni_tool"),
                ("agni-package-resolution-tests", "libraries", "C:/build/LLVM.lib"),
                ("agni_lsp", "dependencies", "agni_compiler"),
                ("agni-fuzz-lsp", "libraries", "-l:libagni_lowering.a"),
                ("agni-package-resolution-tests", "libraries", "agni_partition.lib"),
                ("agni_lsp", "dependencies", "agni_veyl_project"),
                ("agni-fuzz-lsp", "dependencies", "agni_tool"),
                ("agni-fuzz-lsp", "libraries", "-l:libagni_fmt.a"),
                ("agni_package", "libraries", "-l:libagni_fmt.a"),
                ("agni-package-resolution-tests", "libraries", "C:/build/agni_tool.lib"),
                ("agni_veyl_cache", "sources", "src/integrations/veyl/Deployment.cpp")):
            graph, owners, rows = fixture()
            graph[target][field].append(value)
            with self.subTest(target=target, value=value), self.assertRaises(ValueError):
                gate.check_veyl(graph, owners, rows)
        graph, owners, rows = fixture()
        graph["agni_bootstrap"]["libraries"].clear()
        with self.assertRaisesRegex(ValueError, "missing exporter archive"):
            gate.check_veyl(graph, owners, rows)
        graph, owners, rows = fixture()
        owners["src/integrations/veyl/Navigation.cpp"].append("agni_frontend")
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_veyl(graph, owners, rows)

    def test_fast_x64_boundary(self):
        unit = "src/backend/x64/Elf.cpp"
        archive = "agni_fast_x64"
        fixtures = "agni_x64_fixtures"
        probe = "agni-fast-x64-tests"

        def fixture():
            graph = graph_fixture()
            for node in graph.values():
                node["sources"] = []
            graph[archive] = dict(type="STATIC_LIBRARY", sources=[unit],
                                  dependencies=["agni_lowering"], libraries=[])
            graph["agni_lowering"] = dict(dependencies=["agni_frontend"], sources=[], libraries=[])
            graph["agni_frontend"] = dict(dependencies=[], sources=[], libraries=[])
            graph["agni_codegen"] = dict(dependencies=[], sources=[], libraries=[])
            graph["agni_compiler"]["dependencies"].append(archive)
            graph[fixtures] = dict(dependencies=[archive], sources=[], libraries=[])
            for name in (probe, "agni-hash-tests"):
                graph[name] = dict(dependencies=[fixtures, archive], sources=[], libraries=[])
            for name in ("agni", "agni_bootstrap", probe, "agni-hash-tests"):
                graph[name]["libraries"].append("Release/agni_fast_x64.lib")
            graph["agni"]["libraries"][-1] = '"path with spaces/libagni_fast_x64.a"'
            return graph, {unit: [archive]}, [dict(owner="backend/llvm", current="src/lto.cc")]

        gate.check_fast_x64(*fixture())
        for name, field, addition in (
                (archive, "dependencies", "agni_codegen"),
                (fixtures, "dependencies", "agni_codegen"),
                ("agni_frontend", "dependencies", archive),
                (archive, "sources", "tests/extra.cc"),
                ("agni_frontend", "sources", "src/lto.cc"),
                (probe, "libraries", "-l:libagni_codegen.a"),
                (probe, "libraries", "/lib/libLLVM-23.so.1"),
                (probe, "libraries", r"C:\bin\LLVM-C.lib"),
                (probe, "libraries", "-lagni_link"),
                (probe, "libraries", "-lagni_veyl_project")):
            graph, owners, rows = fixture()
            graph[name][field].append(addition)
            with self.subTest(name=name, addition=addition), self.assertRaises(ValueError):
                gate.check_fast_x64(graph, owners, rows)
        for name in ("agni", "agni_bootstrap", probe, "agni-hash-tests"):
            graph, owners, rows = fixture()
            graph[name]["libraries"].clear()
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "missing fast x64 archive"):
                gate.check_fast_x64(graph, owners, rows)
        graph, owners, rows = fixture()
        owners[unit].append("agni_codegen")
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_fast_x64(graph, owners, rows)
        graph, owners, rows = fixture()
        del graph[archive]
        with self.assertRaisesRegex(ValueError, "missing fast x64 static library"):
            gate.check_fast_x64(graph, owners, rows)

    def test_cache_owners(self):
        graph = {
            "agni_cache_hash": dict(type="STATIC_LIBRARY", sources=["src/base/Hash.cpp"],
                                    dependencies=["agni_blake3"]),
            "agni_cache_key": dict(type="STATIC_LIBRARY", sources=["src/cache/KeyFile.cpp"],
                                   dependencies=["agni_platform"]),
            "agni_blake3": dict(dependencies=[]),
            "agni_platform": dict(dependencies=["agni_base"]),
            "agni_base": dict(dependencies=[]),
        }
        owners = {"src/base/Hash.cpp": ["agni_cache_hash"], "src/cache/KeyFile.cpp": ["agni_cache_key"]}
        gate.check_cache_owners(graph, owners)
        for owner, extra in (("agni_cache_hash", "agni_platform"), ("agni_blake3", "agni_cache_key"),
                             ("agni_cache_key", "agni_cache_hash")):
            graph[owner]["dependencies"].append(extra)
            with self.subTest(owner=owner), self.assertRaisesRegex(ValueError, "dependencies"):
                gate.check_cache_owners(graph, owners)
            graph[owner]["dependencies"].pop()
        for path, targets in owners.items():
            targets.append("agni_frontend")
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "belong only"):
                gate.check_cache_owners(graph, owners)
            targets.pop()
            graph[targets[0]]["sources"].append("src/Checker.cpp")
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "sources"):
                gate.check_cache_owners(graph, owners)
            graph[targets[0]]["sources"].pop()

    def test_snapshot_libraries(self):
        tables = "agni_snapshot_format"
        codec = "agni_syntax_codec"
        table_test = "agni-program-tables-tests"
        wire_test = "agni-syntax-codec-wire-tests"
        sources = {
            tables: ["src/cache/snapshot/ProgramTables.cpp"],
            codec: ["src/cache/snapshot/" + name
                    for name in ("SyntaxReader.cpp", "SyntaxWriter.cpp", "SyntaxCodec.cpp",
                                 "SyntaxReaderTypes.cpp", "SyntaxReaderExprs.cpp",
                                 "SyntaxReaderFunctions.cpp", "SyntaxReaderDecls.cpp",
                                 "SyntaxWriterTypes.cpp", "SyntaxWriterExprs.cpp",
                                 "SyntaxWriterFunctions.cpp", "SyntaxWriterDecls.cpp")],
        }
        graph = {name: dict(type="STATIC_LIBRARY", dependencies=[], sources=units)
                 for name, units in sources.items()}
        owners = {path: [name] for name, units in sources.items() for path in units}
        graph[codec]["dependencies"] = ["agni_ast_arena", "agni_cache_hash"]
        graph["agni_ast_arena"] = dict(dependencies=["agni_base", "agni_stack"])
        graph["agni_cache_hash"] = dict(dependencies=["agni_blake3"])
        graph["agni_stack"] = dict(dependencies=["agni_platform"])
        for name in ("agni_blake3", "agni_platform", "agni_base"):
            graph[name] = dict(dependencies=[])
        graph["agni_frontend"] = dict(dependencies=[codec, tables])
        for test, library in ((table_test, tables), (wire_test, codec)):
            fixture = "ProgramTablesTests" if library == tables else "SyntaxCodecWireTests"
            graph[test] = dict(dependencies=[library], sources=[f"tests/cache/{fixture}.cpp"], libraries=[])
        gate.check_snapshot_libraries(graph, owners)
        for name in (tables, codec, wire_test, table_test):
            graph[name]["dependencies"].append("agni_frontend")
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "dependencies"):
                gate.check_snapshot_libraries(graph, owners)
            graph[name]["dependencies"].pop()
        for name in (tables, codec):
            path = sources[name][0]
            owners[path].append("agni_frontend")
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "must belong only"):
                gate.check_snapshot_libraries(graph, owners)
            owners[path].pop()
            graph[name]["sources"].append("src/Checker.cpp")
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "sources"):
                gate.check_snapshot_libraries(graph, owners)
            graph[name]["sources"].pop()
        for name in (wire_test, table_test):
            for key, value in (("libraries", "-lagni_frontend"), ("sources", "src/Checker.cpp")):
                graph[name][key].append(value)
                with self.subTest(name=name, key=key), self.assertRaises(ValueError):
                    gate.check_snapshot_libraries(graph, owners)
                graph[name][key].pop()
        graph["agni_frontend"]["dependencies"].remove(codec)
        with self.assertRaisesRegex(ValueError, "frontend missing"):
            gate.check_snapshot_libraries(graph, owners)

    def test_ir_builder_boundary(self):
        archive = "agni_ir"
        probe = "agni-ir-builder-tests"
        units = ["src/ir/Builder.cpp", "src/ir/BuilderTypes.cpp",
                 "src/ir/BuilderModule.cpp", "src/ir/BuilderMemory.cpp",
                 "src/ir/TextSink.cpp", "src/ir/OperandText.cpp",
                 "src/ir/RecordLayout.cpp"]
        self.verify_leaf(gate.check_ir_builder, archive, probe, units, "tests/ir/BuilderTests.cpp")

    def test_calling_convention_boundary(self):
        self.verify_leaf(gate.check_abi, "agni_abi", "agni-calling-convention-tests",
                         ["src/abi/CallingConvention.cpp"], "tests/host/CallingConventionTests.cpp")

    def test_json_escape_boundary(self):
        archive = "agni_json_escape"
        probe = "agni-json-escape-tests"
        unit = "src/support/json_escape/JsonEscape.cpp"
        test_source = "tests/host/JsonEscapeTests.cpp"
        owners = {unit: [archive]}

        def fixture():
            return {
                archive: dict(type="STATIC_LIBRARY", sources=[unit], dependencies=[]),
                "agni_protocol": dict(dependencies=[archive]),
                probe: dict(sources=[test_source], dependencies=[archive],
                            libraries=[f'"path with spaces/lib{archive}.a"']),
            }

        gate.check_json_escape(fixture(), owners)
        for target, field, value, pattern in (
            (archive, "dependencies", "agni_protocol", f"{archive} dependencies"),
            (archive, "sources", "src/protocol/Json.cpp", f"{archive} sources"),
            (probe, "dependencies", "agni_protocol", f"{archive} test dependencies"),
            (probe, "sources", "tests/host/JsonProtocolTests.cpp", f"{archive} test sources"),
            (probe, "libraries", "agni_protocol.lib", f"{archive} linked libraries"),
            (probe, "libraries", "/usr/lib/libLLVMCore.a", f"{archive} linked libraries"),
        ):
            with self.subTest(target=target, field=field, value=value), self.assertRaisesRegex(ValueError, pattern):
                graph = fixture()
                graph[target][field].append(value)
                gate.check_json_escape(graph, owners)
        for target, field in (("agni_protocol", "dependencies"), (probe, "libraries")):
            with self.subTest(missing=target), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].clear()
                gate.check_json_escape(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_json_escape(fixture(), {unit: [archive, "agni_protocol"]})

    def test_borrow_options_boundary(self):
        archive = "agni_borrow_options_core"
        probe = "agni-borrow-options-core-tests"
        unit = "src/borrow/options/BorrowOptions.cpp"
        test_source = "tests/host/BorrowOptionsTests.cpp"
        owners = {unit: [archive]}

        def fixture():
            return {
                archive: dict(type="STATIC_LIBRARY", sources=[unit], dependencies=[]),
                "agni_borrow_options": dict(dependencies=[archive]),
                probe: dict(sources=[test_source], dependencies=[archive],
                            libraries=[f'"path with spaces/lib{archive}.a"']),
            }

        gate.check_borrow_options(fixture(), owners)
        for target, field, value, pattern in (
            (archive, "dependencies", "agni_borrow_options", f"{archive} dependencies"),
            (archive, "sources", "src/analysis/BorrowPolicy.cpp", f"{archive} sources"),
            (probe, "dependencies", "agni_borrow_options", f"{archive} test dependencies"),
            (probe, "sources", "tests/borrow/OptionsTests.cpp", f"{archive} test sources"),
            (probe, "libraries", "agni_borrow_options.lib", f"{archive} linked libraries"),
            (probe, "libraries", "/usr/lib/libLLVMCore.a", f"{archive} linked libraries"),
        ):
            with self.subTest(target=target, field=field, value=value), self.assertRaisesRegex(ValueError, pattern):
                graph = fixture()
                graph[target][field].append(value)
                gate.check_borrow_options(graph, owners)
        for target, field in (("agni_borrow_options", "dependencies"), (probe, "libraries")):
            with self.subTest(missing=target), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].clear()
                gate.check_borrow_options(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_borrow_options(fixture(), {unit: [archive, "agni_borrow_options"]})

    def test_count_parser_boundary(self):
        archive = "agni_count"
        probe = "agni-count-tests"
        unit = "src/support/count/ParseCount.cpp"
        test_source = "tests/host/ParseCountTests.cpp"
        consumers = ("agni_concurrency", "agni_compiler", "agni")
        owners = {unit: [archive]}

        def fixture():
            graph = {
                archive: dict(type="STATIC_LIBRARY", sources=[unit], dependencies=[]),
                "agni_frontend": dict(dependencies=[]),
                "agni_base": dict(dependencies=[]),
                probe: dict(sources=[test_source], dependencies=[archive],
                            libraries=[f'"path with spaces/lib{archive}.a"']),
            }
            for consumer in consumers:
                graph[consumer] = dict(dependencies=[archive])
            return graph

        gate.check_count(fixture(), owners)
        for consumer in consumers:
            with self.subTest(missing_consumer=consumer), self.assertRaisesRegex(ValueError, consumer):
                graph = fixture()
                graph[consumer]["dependencies"].clear()
                gate.check_count(graph, owners)
        for target, field, value, pattern in (
            (archive, "dependencies", "agni_frontend", f"{archive} dependencies"),
            (archive, "dependencies", "agni_base", f"{archive} dependencies"),
            (archive, "sources", "src/lowering/module.cpp", f"{archive} sources"),
            (probe, "dependencies", "agni_frontend", f"{archive} test dependencies"),
            (probe, "sources", "src/ir/TextSink.cpp", f"{archive} test sources"),
            (probe, "libraries", "agni_frontend.lib", f"{archive} linked libraries"),
            (probe, "libraries", "/usr/lib/libLLVMCore.a", f"{archive} linked libraries"),
        ):
            with self.subTest(target=target, field=field, value=value), self.assertRaisesRegex(ValueError, pattern):
                graph = fixture()
                graph[target][field].append(value)
                gate.check_count(graph, owners)
        for target, field, pattern in (
            (archive, "sources", f"{archive} sources"),
            (probe, "libraries", f"{archive} linked libraries"),
        ):
            with self.subTest(cleared=target, field=field), self.assertRaisesRegex(ValueError, pattern):
                graph = fixture()
                graph[target][field].clear()
                gate.check_count(graph, owners)
        with self.subTest(wrong_source=probe), self.assertRaisesRegex(ValueError, "test sources"):
            graph = fixture()
            graph[probe]["sources"] = ["tests/host/CallingConventionTests.cpp"]
            gate.check_count(graph, owners)
        for missing in (archive, probe):
            with self.subTest(missing_target=missing), self.assertRaises(ValueError):
                graph = fixture()
                del graph[missing]
                gate.check_count(graph, owners)
        with self.subTest(wrong_type=archive), self.assertRaisesRegex(ValueError, "missing independent"):
            graph = fixture()
            graph[archive]["type"] = "OBJECT_LIBRARY"
            gate.check_count(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_count(fixture(), {unit: [archive, "agni_concurrency"]})

    def verify_leaf(self, check, archive, probe, units, test_source):
        owners = {unit: [archive] for unit in units}

        def fixture():
            return {
                archive: dict(type="STATIC_LIBRARY", sources=list(units), dependencies=[]),
                "agni_frontend": dict(dependencies=[archive]),
                "agni-type-tests": dict(dependencies=[archive]),
                probe: dict(sources=[test_source], dependencies=[archive],
                            libraries=[f'"path with spaces/lib{archive}.a"']),
            }

        check(fixture(), owners)
        if archive == "agni_abi":
            graph = fixture()
            graph["agni-type-tests"]["dependencies"].clear()
            with self.assertRaisesRegex(ValueError, "type parser missing"):
                check(graph, owners)
        for target, field, value in (
            (archive, "dependencies", "agni_frontend"),
            (archive, "sources", "src/lowering/CallThunks.cpp"),
            (probe, "dependencies", "agni_frontend"),
            (probe, "sources", "src/ir/TextSink.cpp"),
            (probe, "libraries", "agni_frontend.lib"),
            (probe, "libraries", "/usr/lib/libLLVMCore.a"),
        ):
            with self.subTest(target=target, field=field, value=value), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].append(value)
                check(graph, owners)
        for target, field in (("agni_frontend", "dependencies"), (probe, "libraries")):
            with self.subTest(missing=target), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].clear()
                check(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            check(fixture(), {**owners, units[0]: [archive, "agni_frontend"]})

    def test_lowering_boundary(self):
        unit = "src/lowering/CallThunks.cpp"
        archive = "agni_lowering"
        probe = "agni-lowering-tests"
        consumers = ("agni_compiler", "agni_fast_x64", "agni_llvm")
        executables = (probe, "agni", "agni_bootstrap", "agni-c-abi-probe", "agni-debug-unit-tests",
                       "agni-fast-x64-tests", "agni-llvm-emission-tests")

        def fixture():
            graph = {"agni_frontend": dict(sources=[], dependencies=[], libraries=[]),
                     archive: dict(type="STATIC_LIBRARY", sources=[unit], dependencies=["agni_frontend"], libraries=[])}
            for name in consumers + executables:
                graph[name] = dict(sources=[], dependencies=[archive], libraries=[])
            for name in executables:
                graph[name]["libraries"].append(r"C:\build\agni_lowering.lib")
            graph[probe].update(sources=["tests/lowering/LoweringTests.cpp"],
                                libraries=['"path with spaces/libagni_lowering.a"', "-lagni_frontend"])
            return graph, {unit: [archive]}, [dict(owner="backend/x64", current="src/backend/x64/Elf.cpp")]

        gate.check_lowering(*fixture())
        for name, field, value in (
                ("agni_frontend", "dependencies", archive),
                ("agni_frontend", "sources", "src/backend/x64/Elf.cpp"),
                (archive, "sources", "tests/extra.cc"),
                (archive, "dependencies", "agni_llvm"),
                (probe, "dependencies", "agni_fast_x64"),
                (probe, "sources", "tests/extra.cc"),
                (probe, "libraries", "-l:libagni_partition.a"),
                (probe, "libraries", r"C:\tools\LLVM-C.lib"),
                (probe, "libraries", "-lagni_veyl_project"),
                (probe, "libraries", "libagni_link.a")):
            graph, owners, rows = fixture()
            graph[name][field].append(value)
            with self.subTest(name=name, value=value), self.assertRaises(ValueError):
                gate.check_lowering(graph, owners, rows)
        for name in consumers + executables:
            graph, owners, rows = fixture()
            graph[name]["dependencies" if name in consumers else "libraries"].clear()
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "missing lowering"):
                gate.check_lowering(graph, owners, rows)
        graph, owners, rows = fixture()
        owners[unit].append("agni_frontend")
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_lowering(graph, owners, rows)

    def test_partition_policy_boundary(self):
        archive = "agni_partition_policy"
        probe = "agni-cross-unit-tests"
        units = sorted(gate.PARTITION_POLICY_UNITS)
        owners = {unit: [archive] for unit in units}

        def fixture():
            return {
                archive: dict(type="STATIC_LIBRARY", sources=list(units), dependencies=["agni_base", "agni_platform"]),
                "agni_base": dict(dependencies=[]),
                "agni_platform": dict(dependencies=[]),
                "agni_frontend": dict(dependencies=[archive]),
                probe: dict(sources=["tests/partition/CrossUnitTests.cpp"], dependencies=[archive],
                            libraries=['"path with spaces/libagni_partition_policy.a"', "agni_base.lib",
                                       "agni_platform.lib"]),
            }

        gate.check_partition_policy(fixture(), owners)
        for target, field, value in (
            (archive, "dependencies", "agni_frontend"),
            (archive, "sources", "src/driver/PartitionPlan.cpp"),
            (probe, "dependencies", "agni_frontend"),
            (probe, "sources", "src/cache/Summary.cpp"),
            (probe, "libraries", "-l:libagni_frontend.a"),
            (probe, "libraries", r"C:\build\Release\LLVMCore.lib"),
        ):
            with self.subTest(target=target, field=field, value=value), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].append(value)
                gate.check_partition_policy(graph, owners)
        for target, field in (("agni_frontend", "dependencies"), (probe, "libraries")):
            with self.subTest(missing=target), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].clear()
                gate.check_partition_policy(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_partition_policy(fixture(), owners | {units[0]: [archive, "agni_frontend"]})

    def test_partition_boundary(self):
        archive = "agni_partition"
        unit = "src/partition/InstancePlan.cpp"
        policy = "src/partition/CrossUnit.cpp"
        owners = {unit: [archive], policy: ["agni_partition_policy"]}
        probe = "agni-memo-template-tests"

        def fixture():
            graph = {
                archive: dict(type="STATIC_LIBRARY", sources=[unit], dependencies=["agni_frontend"]),
                "agni_frontend": dict(dependencies=["agni_partition_policy"]),
                "agni_partition_policy": dict(dependencies=[]),
                "agni_codegen": dict(dependencies=[archive]),
                "agni_link": dict(dependencies=[]),
            }
            for name, stem in (("memo-template", "MemoTemplate"), ("instance-origin", "InstanceOrigins"),
                               ("panic-graph", "PanicGraph"), ("verdict-dependency", "Verdict")):
                graph[f"agni-{name}-tests"] = dict(
                    sources=[f"tests/partition/{stem}Tests.cpp"], dependencies=[archive],
                    libraries=['"path with spaces/libagni_partition.a"'])
            graph[probe]["libraries"] = [r"Release\agni_partition.lib"]
            return graph

        gate.check_partition(fixture(), owners)
        for target, field, value in (
            ("agni_frontend", "dependencies", archive),
            (archive, "dependencies", "agni_link"),
            (archive, "sources", policy),
            (probe, "dependencies", "agni_codegen"),
            (probe, "sources", "src/driver/InstanceVerdict.cpp"),
            (probe, "libraries", "-l:libagni_codegen.a"),
            ("agni-panic-graph-tests", "libraries", "LLVM-23.so"),
        ):
            with self.subTest(target=target, field=field, value=value), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].append(value)
                gate.check_partition(graph, owners)
        for target, field in (("agni_codegen", "dependencies"), (probe, "libraries")):
            with self.subTest(missing=target), self.assertRaises(ValueError):
                graph = fixture()
                graph[target][field].clear()
                gate.check_partition(graph, owners)
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_partition(fixture(), {unit: [archive, "agni_frontend"]})
        with self.assertRaisesRegex(ValueError, "empty partition"):
            gate.check_partition(fixture(), {policy: ["agni_partition_policy"]})

    def test_native_link_boundary(self):
        unit = "src/link/Archive.cpp"
        archive = "agni_link"
        probe = "agni-link-tests"
        vendor = "agni-vendor-link-tests"
        consumers = ("agni", "agni_bootstrap", probe, vendor, "agni-hash-tests", "agni-llvm-smoke")

        def fixture():
            graph = graph_fixture()
            for node in graph.values():
                node["sources"] = []
            graph[archive] = dict(type="STATIC_LIBRARY", sources=[unit],
                                  dependencies=["agni_frontend"], libraries=[])
            graph["agni_frontend"] = dict(dependencies=[], sources=[], libraries=[])
            graph["agni_codegen"] = dict(dependencies=[], sources=[], libraries=[])
            graph["agni_compiler"]["dependencies"].append(archive)
            for name in consumers[2:]:
                graph[name] = dict(dependencies=[archive], sources=[], libraries=[])
            for name in consumers:
                graph[name]["libraries"].append("Release/agni_link.lib")
            graph["agni"]["libraries"][-1] = '"path with spaces/libagni_link.a"'
            return graph, {unit: [archive]}, [dict(owner="backend/x64", current="src/elf.cc")]

        gate.check_native_link(*fixture())
        for name, field, addition in (
                (archive, "dependencies", "agni_codegen"),
                (vendor, "dependencies", "agni_codegen"),
                ("agni_frontend", "dependencies", archive),
                (archive, "sources", "tests/extra.cc"),
                ("agni_frontend", "sources", "src/elf.cc"),
                (probe, "libraries", "-l:libagni_codegen.a"),
                (probe, "libraries", "/lib/libLLVM-23.so.1"),
                (vendor, "libraries", r"C:\bin\LLVM-C.lib"),
                (vendor, "libraries", "-lagni_fast_x64"),
                (probe, "libraries", "-lagni_veyl_project")):
            graph, owners, rows = fixture()
            graph[name][field].append(addition)
            with self.subTest(name=name, addition=addition), self.assertRaises(ValueError):
                gate.check_native_link(graph, owners, rows)
        for name in consumers:
            graph, owners, rows = fixture()
            graph[name]["libraries"].clear()
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "missing native link archive"):
                gate.check_native_link(graph, owners, rows)
        graph, owners, rows = fixture()
        owners[unit].append("agni_codegen")
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_native_link(graph, owners, rows)

    def test_llvm_boundary(self):
        unit = "src/backend/llvm/Emit.cpp"
        target = "agni_llvm"
        include = r"C:\src\third_party\llvm\include"
        probe = "agni-llvm-emission-tests"

        def fixture():
            graph = graph_fixture()
            for node in graph.values():
                node.update(sources=[], include_dirs=[])
            graph["agni_lowering"] = dict(dependencies=["agni_frontend"], sources=[], libraries=[], include_dirs=[])
            graph[target] = dict(type="STATIC_LIBRARY", sources=[unit], dependencies=["agni_lowering"],
                                 libraries=[], include_dirs=[include])
            graph["agni_compiler"]["dependencies"].append(target)
            graph["agni_compiler"]["include_dirs"].append(include)
            for name in ("agni_frontend", "agni_link", "agni-llvm-ownership-tests"):
                graph[name] = dict(sources=[], dependencies=[], libraries=[], include_dirs=[])
            graph["agni-llvm-ownership-tests"]["include_dirs"].append(include)
            for name in (probe, "agni-llvm-sink-resources-tests", "agni-llvm-sink-tests", "agni-llvm-smoke"):
                graph[name] = dict(sources=[], dependencies=[target], libraries=["Release/agni_llvm.lib"],
                                   include_dirs=[include])
            graph["agni-llvm-smoke"]["dependencies"].append("agni_link")
            for name in ("agni", "agni_bootstrap"):
                graph[name]["libraries"].append('"path with spaces/libagni_llvm.a"')
            return graph, {unit: [target]}, [dict(owner="backend/x64", current="src/elf.cc")]

        gate.check_llvm(*fixture())
        for name, field, addition in (
                (target, "dependencies", "agni_link"),
                ("agni_frontend", "dependencies", target),
                (probe, "dependencies", "agni_tool"),
                ("agni_frontend", "include_dirs", include),
                ("agni", "include_dirs", "/tmp/root/third_party/llvm/include/"),
                (target, "sources", "tests/extra.cc"),
                ("agni_frontend", "sources", "src/elf.cc"),
                (probe, "libraries", "-lLLVM"),
                ("agni", "libraries", "/lib/libLLVM-23.so.1"),
                ("agni_bootstrap", "libraries", r"C:\bin\LLVM-C.lib")):
            graph, owners, rows = fixture()
            graph[name][field].append(addition)
            with self.subTest(name=name, addition=addition), self.assertRaises(ValueError):
                gate.check_llvm(graph, owners, rows)
        graph, owners, rows = fixture()
        graph["agni"]["libraries"].pop()
        with self.assertRaisesRegex(ValueError, "missing LLVM backend archive"):
            gate.check_llvm(graph, owners, rows)
        graph, owners, rows = fixture()
        owners[unit].append("agni_frontend")
        with self.assertRaisesRegex(ValueError, "must belong only"):
            gate.check_llvm(graph, owners, rows)

    def test_concurrency_boundary(self):
        target = "agni_concurrency"
        probe = "agni-worker-contract-tests"
        units = [
            f"src/base/concurrency/{stem}.cpp"
            for stem in ("Jobserver", "AdmissionBudget", "SchedulerTrace", "WorkerLimits", "WorkerPool")
        ]
        owners = {path: [target] for path in units}

        def fixture():
            support = ["agni_stack", "agni_base", "agni_count", "agni_platform"]
            graph = {name: dict(dependencies=[]) for name in support}
            graph[target] = dict(type="STATIC_LIBRARY", sources=units.copy(), dependencies=support)
            graph["agni_frontend"] = dict(dependencies=[target])
            graph[probe] = dict(dependencies=[target],
                                sources=["tests/base/concurrency/WorkerContractTests.cpp"],
                                libraries=[f"lib{lib}.a" for lib in [target, *support]])
            return graph

        gate.check_concurrency(fixture(), owners)
        for name in (target, probe):
            for field, item in (("dependencies", "agni_frontend"), ("sources", "src/main.cpp")):
                graph = fixture()
                graph[name][field].append(item)
                with self.subTest(name=name, field=field), self.assertRaises(ValueError):
                    gate.check_concurrency(graph, owners)
        for item in ("-lagni_frontend", "libagni_llvm.a", r"C:\tools\LLVM-C.lib"):
            graph = fixture()
            graph[probe]["libraries"].append(item)
            with self.subTest(item=item), self.assertRaisesRegex(ValueError, "linked libraries"):
                gate.check_concurrency(graph, owners)
        graph = fixture()
        graph[probe]["libraries"].pop(0)
        with self.assertRaisesRegex(ValueError, "linked libraries"):
            gate.check_concurrency(graph, owners)
        with self.assertRaisesRegex(ValueError, "Jobserver.cpp"):
            gate.check_concurrency(fixture(), owners | {units[0]: [target, "agni_frontend"]})

    def test_platform_boundary(self):
        def fixture():
            graph = graph_fixture()
            graph["agni_platform"] = dict(type="STATIC_LIBRARY", dependencies=[])
            for target in ("agni_compiler", "agni-type-tests", "agni-platform-tests", "agni-capture-tests"):
                graph[target] = dict(dependencies=["agni_platform"])
            return graph

        owners = {"src/platform/Files.cpp": ["agni_platform"], "src/platform/ProcessTuning.cpp": ["agni_platform"]}
        gate.check_platform(fixture(), owners)
        for target in ("agni_compiler", "agni-type-tests", "agni-platform-tests", "agni-capture-tests"):
            graph = fixture()
            graph[target]["dependencies"].clear()
            with self.subTest(target=target), self.assertRaisesRegex(ValueError, target):
                gate.check_platform(graph, owners)
        for target in ("agni_platform", "agni-platform-tests", "agni-capture-tests"):
            graph = fixture()
            graph[target]["dependencies"].append("agni_runtime")
            with self.subTest(target=target), self.assertRaisesRegex(ValueError, target):
                gate.check_platform(graph, owners)
        graph = fixture()
        del graph["agni_platform"]
        with self.assertRaisesRegex(ValueError, "agni_platform"):
            gate.check_platform(graph, owners)
        graph = fixture()
        graph["agni_platform"]["type"] = "OBJECT_LIBRARY"
        with self.assertRaisesRegex(ValueError, "static library"):
            gate.check_platform(graph, owners)
        for path in owners:
            duplicate = dict(owners)
            duplicate[path] = ["agni_platform", "agni_frontend"]
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, path):
                gate.check_platform(fixture(), duplicate)
        with self.assertRaisesRegex(ValueError, "empty"):
            gate.check_platform(fixture(), {})

    def test_bootstrap_closure(self):
        graph = graph_fixture()
        gate.check_boundaries(graph, "/build", "Release", False)
        graph["agni_runtime"]["dependencies"].append("agni")
        with self.assertRaisesRegex(ValueError, "bootstrap cycle"):
            gate.check_boundaries(graph, "/build", "Release", False)
        graph = graph_fixture()
        for fmt in ['"generated/formatter/Debug/agni_fmt.lib"', "nested/libagni_fmt.a",
                    "-lagni_fmt", "-l:libagni_fmt.a", "agni_fmt.LIB"]:
            graph["agni_runtime"]["libraries"] = [fmt]
            with self.subTest(fmt=fmt), self.assertRaisesRegex(ValueError, "links the bootstrapped formatter"):
                gate.check_boundaries(graph, "/build", "Release", False)
        del graph["agni_runtime"]
        with self.assertRaisesRegex(ValueError, "missing target"):
            gate.check_boundaries(graph, "/build", "Release", False)

    def test_formatter_archive_and_consumers(self):
        graph = graph_fixture()
        graph["agni"]["libraries"] = [r'"C:\build\generated\formatter\Release\agni_fmt.LIB"']
        gate.check_boundaries(graph, "C:/build", "Release", True)
        for libraries in ([], ["generated/formatter/Debug/libagni_fmt.a"], ["other/libagni_fmt.a"]):
            graph["agni"]["libraries"] = libraries
            with self.subTest(libraries=libraries), self.assertRaisesRegex(ValueError, "CLI missing formatter"):
                gate.check_boundaries(graph, "/build", "Release", False)
        for name in ("agni", "agni_tool", "agni_formatter_objects", "agni_bootstrap"):
            graph = graph_fixture()
            graph[name]["dependencies"].clear()
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "missing dependency"):
                gate.check_boundaries(graph, "/build", "Release", False)

    def test_independent_base(self):
        graph = graph_fixture()
        graph["agni_base"] = dict(type="STATIC_LIBRARY", dependencies=[], libraries=[])
        with self.assertRaisesRegex(ValueError, "missing agni_base"):
            gate.check_boundaries(graph, "/build", "Release", False)
        graph["agni_compiler"]["dependencies"].append("agni_base")
        gate.check_boundaries(graph, "/build", "Release", False)
        graph["agni_base"]["dependencies"].append("agni_runtime")
        with self.assertRaisesRegex(ValueError, "independent"):
            gate.check_boundaries(graph, "/build", "Release", False)

    def test_generated_paths_and_owners(self):
        paths = dict(source="/checkout", build="/build")
        graph = graph_fixture()
        gate.check_generated(graph, paths, "Release", False, False)
        for target in ("agni", "agni_compiler", "agni_runtime"):
            graph = graph_fixture()
            graph[target]["generated"][0] = graph[target]["generated"][0].replace("generated", "other")
            with self.subTest(target=target), self.assertRaisesRegex(ValueError, target + " missing generated"):
                gate.check_generated(graph, paths, "Release", False, False)
        paths = dict(source="C:/checkout", build="C:/checkout/build")
        graph = graph_fixture()
        for target in ("agni", "agni_compiler"):
            graph[target]["generated"] = ["build/generated/Debug/build_id.hpp"]
        graph["agni_runtime"]["generated"] = ["build/generated/natvis.inc", "build/generated/runtime_objects.inc"]
        gate.check_generated(graph, paths, "Debug", True, True)
        with self.assertRaisesRegex(ValueError, "missing generated"):
            gate.check_generated(graph, paths, "Release", True, True)

    def test_mapping_is_bijective(self):
        rows = [dict(original="src/combined.cpp", current="src/a.cpp", destination="src/a.cc", platform="all", owner="base"),
                dict(original="src/combined.cpp", current="src/b.cpp", destination="src/b.cc", platform="windows", owner="host")]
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
        for invalid in ("", "src/", "src/../other.cc", "tests/other.cc", "src//a.cc", "src\\a.cc"):
            for column in ("original", "current", "destination"):
                invalid_row = {**rows[0], column: invalid}
                with self.subTest(column=column, invalid=invalid), self.assertRaisesRegex(ValueError, f"invalid {column}"):
                    gate.source_map({"src/a.cpp"}, [invalid_row], False)

    def test_production_ownership_and_style_config(self):
        rows = [dict(original="src/combined.cpp", current="src/a.cc", destination="src/a.cc", owner="base", platform="all",
                     baseline_targets="formerly_frontend")]
        src = {"src/a.cc", "src/base/.clang-format", "src/other/nested/.clang-format"}
        owners = {"src/a.cc": ["agni_compiler", "unit"], "tests/a.cc": ["unit"]}
        args = src, {"tests/a.cc"}, rows, False, owners, graph_fixture()
        report = gate.check_inventory(*args, {"src/a.cc"})
        self.assertEqual(report["style_configs"], sorted(src - {"src/a.cc"}))
        self.assertFalse(report["platform_excluded"])
        with self.assertRaisesRegex(ValueError, "build identity"):
            gate.check_inventory(*args, {"src/a.cc", "src/base/.clang-format"})
        owners["src/a.cc"] = ["unit"]
        with self.assertRaisesRegex(ValueError, "no CLI owner"):
            gate.check_inventory(*args, {"src/a.cc"})

    def test_commands_belong_to_the_right_target_and_config(self):
        def command(name, config):
            return dict(file="/checkout/src/a.cc", command="clang++ ...",
                        output=f"CMakeFiles/{name}.dir/{config}/src/a.cc.o")

        paths = dict(source="/checkout")
        rows = [command("base", "Debug"), command("base", "Release"), command("test", "Release")]
        entries = gate.compile_entries(rows, paths, "Release", True)
        self.assertEqual(entries, {("base", "src/a.cc"): 1, ("test", "src/a.cc"): 1})
        sources = [dict(path="src/a.cc", compileGroupIndex=0)]
        targets = {name: dict(sources=sources, type="STATIC_LIBRARY") for name in ("base", "test")}
        gate.inspect_targets(targets, entries)
        rows[-1] = command("base", "Release")
        with self.assertRaisesRegex(ValueError, "registrations"):
            gate.inspect_targets(targets, gate.compile_entries(rows, paths, "Release", True))
        with self.assertRaisesRegex(ValueError, "empty"):
            gate.compile_entries(rows, paths, "Other", True)


if __name__ == "__main__":
    unittest.main()

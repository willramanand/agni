"""Reconcile a configured Ninja build with the compiler ownership map.

Request .cmake/api/v1/query/codemodel-v2 before CMake configuration. Run after
configuration with BUILD_TESTING=ON, once for each supported platform/config.
"""

import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path, PurePosixPath, PureWindowsPath
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
MAP = ROOT / "docs/architecture/compiler-sources.csv"
STANDALONE = {"tests/vendor/aws_lc_test_data.cc"}
IMPLEMENTATIONS = (".cc", ".cpp", ".cxx", ".c++")


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def require(condition, message):
    if not condition:
        raise ValueError(message)


def compare(actual, expected, label):
    require(actual == expected, f"{label}: missing {expected - actual}, extra {actual - expected}")


def source_map(paths, rows, windows):
    require(paths and rows, "empty source inventory")
    # Multiple extracts can trace back to one source. Keep all paths portable.
    for key in ("original", "current", "destination"):
        names = set()
        for row in rows:
            path = row.get(key)
            require(path and path.startswith("src/") and "\\" not in path
                    and all(part not in ("", ".", "..") and part == part.strip()
                            for part in path.split("/")), f"invalid {key} path {path!r}")
            if key != "original":
                require(path.casefold() not in names, f"duplicate {key} path {path}")
                names.add(path.casefold())
    compare({row["current"] for row in rows}, paths, "compiler source map")
    for row in rows:
        require((row["owner"] or "").strip().upper() not in ("", "REVIEW"), f"unowned source {row}")
        require(row["platform"] in {"all", "windows"}, f"unknown platform {row}")
    return {row["current"] for row in rows if windows or row["platform"] == "all"}


def model(build, config):
    reply = build / ".cmake/api/v1/reply"
    indices = sorted(reply.glob("index-*.json"))
    require(indices, f"request codemodel-v2 in {build}/.cmake/api/v1/query before configure")
    index = read_json(indices[-1])
    graph = read_json(reply / index["reply"]["codemodel-v2"]["jsonFile"])
    configs = graph["configurations"]
    selected = [c for c in configs if c["name"] == config]
    require(len(selected) == 1, f"no unique codemodel for {config}")
    targets = {t["name"]: read_json(reply / t["jsonFile"]) for t in selected[0]["targets"]}
    return graph["paths"], targets, len(configs) > 1


def compile_entries(commands, paths, config, multi):
    entries = Counter()
    for row in commands:
        output = row["output"].replace("\\", "/")
        if multi and f".dir/{config}/" not in output:
            continue
        target = re.search(r"(?:^|/)CMakeFiles/([^/]+)\.dir/", output)
        require(target and (row.get("command") or row.get("arguments")),
                f"unrecognized Ninja command for {output}")
        name = row["file"].replace("\\", "/").removeprefix(paths["source"] + "/")
        entries[target[1], name] += 1
    require(entries, "empty compilation database")
    return entries


def inspect_targets(targets, entries):
    expected = Counter()
    generated = set()
    owners = defaultdict(list)
    graph = {}
    for name, target in targets.items():
        sources = []
        outputs = []
        for item in target["sources"]:
            path = item["path"]
            if "compileGroupIndex" in item:
                expected[name, path] += 1
                owners[path].append(name)
                sources.append(path)
            if item.get("isGenerated") and path.endswith((".hpp", ".h", ".inc")):
                generated.add(Path(path).name)
                outputs.append(path)
        graph[name] = {
            "type": target["type"],
            "sources": sorted(sources),
            "include_dirs": sorted({item["path"] for group in target.get("compileGroups", [])
                                    for item in group.get("includes", [])}),
            "generated": sorted(outputs),
            "dependencies": sorted(dep["id"].split("::@")[0]
                                   for dep in target.get("dependencies", [])),
            "libraries": [f["fragment"] for f in target.get("link", {}).get("commandFragments", [])
                          if f["role"] == "libraries"],
        }
    compare(entries, expected, "target/translation unit registrations")
    return owners, graph, sorted(generated)


def check_generated(graph, paths, config, multi, windows):
    # CMake reports paths under the source tree relative to its top-level
    # directory, including generated headers in a nested build directory.
    path_type = PureWindowsPath if windows else PurePosixPath
    source = path_type(paths["source"])
    generated = path_type(paths["build"]) / "generated"
    build_id = (generated / config if multi else generated) / "build_id.hpp"
    expected = {
        "agni": {build_id},
        "agni_compiler": {build_id},
        "agni_runtime": {generated / "runtime_objects.inc", generated / "natvis.inc"},
    }
    for name, required in expected.items():
        actual = {source / path for path in graph[name]["generated"]}
        require(required <= actual, f"{name} missing generated files {required - actual}")


def closure(graph, target):
    pending = [target]
    visited = set()
    while pending:
        name = pending.pop()
        if name not in visited:
            require(name in graph, f"missing target {name}")
            visited.add(name)
            pending.extend(graph[name]["dependencies"])
    return visited


def check_boundaries(graph, build, config, windows):
    # The host-built formatter requires bootstrap. A reverse edge from
    # bootstrap to the formatted CLI or its objects introduces a cycle.
    bootstrap = closure(graph, "agni_bootstrap")
    forbidden = {"agni", "agni_formatter_objects", "agni_tool"}
    require(not bootstrap & forbidden, f"bootstrap cycle via {bootstrap & forbidden}")
    for consumer, producer in (("agni", "agni_tool"), ("agni_tool", "agni_formatter_objects"),
                               ("agni_formatter_objects", "agni_bootstrap"),
                               ("agni_bootstrap", "agni_compiler"), ("agni", "agni_compiler")):
        require(producer in graph[consumer]["dependencies"], f"{consumer} missing dependency {producer}")
    if "agni_base" in graph:
        base = graph["agni_base"]
        require(base["type"] == "STATIC_LIBRARY" and not base["dependencies"],
                "agni_base must be an independent static library")
        require("agni_base" in closure(graph, "agni_compiler"), "compiler missing agni_base")

    # An order dependency alone does not link the archive into the installed CLI.
    root = (PureWindowsPath if windows else PurePosixPath)(build)
    archive = root / "generated" / "formatter" / config / ("agni_fmt.lib" if windows else "libagni_fmt.a")
    require(any(root / library.strip('"') == archive for library in graph["agni"]["libraries"]),
            f"CLI missing formatter archive {archive}")
    for dependency in bootstrap:
        for library in graph[dependency]["libraries"]:
            name = library.replace("\\", "/").strip('"').split("/")[-1]
            require(not re.fullmatch(r"(?:-l:?)?(?:lib)?agni_fmt(?:\.(?:lib|a))?", name, re.I),
                    f"{dependency} links the bootstrapped formatter")


def check_cache_owners(graph, owners):
    # Fingerprints and MACs must not acquire any key-management dependencies.
    hashing = "agni_cache_hash"
    storage = "agni_cache_key"
    for target, path in ((hashing, "src/base/Hash.cpp"), (storage, "src/cache/KeyFile.cpp")):
        require(target in graph and graph[target]["type"] == "STATIC_LIBRARY",
                f"missing static library {target}")
        compare(set(graph[target]["sources"]), {path}, f"{target} sources")
        require(owners.get(path) == [target], f"{path} must belong only to {target}")
    compare(closure(graph, hashing), {hashing, "agni_blake3"}, f"{hashing} dependencies")
    compare(set(graph[storage]["dependencies"]), {"agni_platform"}, f"{storage} dependencies")


def check_snapshot_libraries(graph, owners):
    # A round-trip through the frontend would mask new checker or cache
    # dependencies. The format fixtures must link their owners directly.
    tables = "agni_snapshot_format"
    codec = "agni_syntax_codec"
    syntax_support = {"agni_ast_arena", "agni_stack", "agni_cache_hash",
                      "agni_platform", "agni_base", "agni_blake3"}
    cases = (
        (tables, "agni-program-tables-tests", {"ProgramTables.cpp"}, set()),
        (codec, "agni-syntax-codec-wire-tests",
         {"SyntaxCodec.cpp", "SyntaxReader.cpp", "SyntaxWriter.cpp",
          "SyntaxReaderTypes.cpp", "SyntaxReaderExprs.cpp",
          "SyntaxReaderFunctions.cpp", "SyntaxReaderDecls.cpp",
          "SyntaxWriterTypes.cpp", "SyntaxWriterExprs.cpp",
          "SyntaxWriterFunctions.cpp", "SyntaxWriterDecls.cpp"}, syntax_support),
    )
    frontend = closure(graph, "agni_frontend")
    for name, test, files, support in cases:
        target = graph.get(name)
        require(target and target["type"] == "STATIC_LIBRARY", f"missing static library {name}")
        units = {f"src/cache/snapshot/{file}" for file in files}
        compare(set(target["sources"]), units, f"{name} sources")
        for path in units:
            require(owners.get(path) == [name], f"{path} must belong only to {name}")
        compare(closure(graph, name), support | {name}, f"{name} dependencies")
        compare(closure(graph, test), support | {name, test}, f"{test} dependencies")
        fixture = "ProgramTablesTests" if name == tables else "SyntaxCodecWireTests"
        compare(set(graph[test]["sources"]), {f"tests/cache/{fixture}.cpp"}, f"{test} sources")
        for item in graph[test]["libraries"]:
            lib = item.replace("\\", "/").strip('"').split("/")[-1]
            require(not re.fullmatch(r"(?:-l:?)?(?:lib)?(?:agni_frontend|agni_codegen|agni_compiler|llvm[\w.-]*)"
                                     r"(?:\.(?:lib|a|so))?", lib, re.I),
                    f"{test} links {lib}")
        require(name in frontend, f"frontend missing {name}")


def check_concurrency(graph, owners):
    target = "agni_concurrency"
    probe = "agni-worker-contract-tests"
    support = {"agni_base", "agni_count", "agni_platform", "agni_stack"}
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing agni_concurrency static library")
    units = {
        f"src/base/concurrency/{name}.cpp"
        for name in ("AdmissionBudget", "Jobserver", "SchedulerTrace", "WorkerLimits", "WorkerPool")
    }
    compare(set(archive["sources"]), units, "agni_concurrency sources")
    for path in sorted(units):
        require(owners.get(path) == [target], f"{path} must belong only to {target}")
    compare(closure(graph, target), support | {target}, "agni_concurrency dependencies")
    require(target in closure(graph, "agni_frontend"), "frontend missing agni_concurrency")
    compare(closure(graph, probe), support | {target, probe}, "worker probe dependencies")
    compare(set(graph[probe]["sources"]), {"tests/base/concurrency/WorkerContractTests.cpp"},
            "worker probe sources")
    archives = set()
    for item in graph[probe]["libraries"]:
        lib = item.replace("\\", "/").strip('"').split("/")[-1].lower()
        match = re.fullmatch(r"(?:-l:?)?(?:lib)?((?:agni_|llvm)[\w.-]*?)(?:\.(?:lib|a|so))?", lib)
        if match:
            archives.add(match.group(1))
    compare(archives, support | {target}, "worker probe linked libraries")


def check_platform(graph, owners):
    platform = graph.get("agni_platform")
    require(platform and platform["type"] == "STATIC_LIBRARY" and not platform["dependencies"],
            "agni_platform must be an independent static library")
    for consumer in ("agni_compiler", "agni-type-tests"):
        require("agni_platform" in closure(graph, consumer), f"{consumer} missing agni_platform")
    for test in ("agni-platform-tests", "agni-capture-tests"):
        compare(closure(graph, test), {test, "agni_platform"}, f"{test} dependencies")
    units = {p for p in owners if p.startswith("src/platform/")}
    require(units, "empty platform implementation inventory")
    for path in sorted(units):
        require(owners[path] == ["agni_platform"], f"{path} must belong only to agni_platform: {owners[path]}")


def check_fast_x64(graph, owners, rows):
    target = "agni_fast_x64"
    fixtures = "agni_x64_fixtures"
    probe = "agni-fast-x64-tests"
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing fast x64 static library")
    units = {path for path in owners if path.startswith("src/backend/x64/")}
    require(units, "empty fast x64 implementation inventory")
    compare(set(archive["sources"]), units, "fast x64 sources")
    for path in units:
        require(owners[path] == [target], f"{path} must belong only to {target}")
    require(target in graph["agni_compiler"]["dependencies"], "compiler missing fast x64 backend")
    for name in ("agni", "agni_bootstrap", probe, "agni-hash-tests"):
        libraries = {lib.replace("\\", "/").strip('"').split("/")[-1].lower()
                     for lib in graph[name]["libraries"]}
        require(target in closure(graph, name) and
                libraries.intersection({"agni_fast_x64.lib", "libagni_fast_x64.a"}),
                f"{name} missing fast x64 archive")

    # The isolated object oracle exercises the entire encoder without the
    # LLVM implementation, linker, project tool or Veyl adapters.
    frontend = closure(graph, "agni_frontend")
    require(not frontend.intersection({target, fixtures, probe}), "frontend reaches fast x64")
    compare(closure(graph, target), frontend | {"agni_lowering", target}, "fast x64 dependencies")
    compare(closure(graph, probe), frontend | {"agni_lowering", target, fixtures, probe}, "fast x64 test dependencies")
    blocked = {r["current"] for r in rows if r["owner"] in
               {"backend/llvm", "link", "integrations/veyl", "cli", "package"}}
    for node in closure(graph, probe):
        require(not blocked.intersection(graph[node]["sources"]), f"{node} mixes backend sources")
        for lib in graph[node]["libraries"]:
            name = lib.replace("\\", "/").strip('"').split("/")[-1]
            require(not re.fullmatch(r"(?:-l:?)?(?:lib)?(?:llvm[\w.-]*|agni_codegen|agni_link|agni_llvm|agni_veyl_\w+)"
                                     r"(?:\.(?:lib|a|so))?", name, re.I),
                    f"{node} links {name} in fast x64 oracle")


def compiler_archives(graph, probe):
    archives = set()
    for item in graph[probe]["libraries"]:
        lib = item.replace("\\", "/").strip('"').split("/")[-1].lower()
        match = re.fullmatch(r"(?:-l:?)?(?:lib)?((?:agni_|llvm)[\w.-]*?)(?:\.(?:lib|a|so))?", lib)
        if match:
            archives.add(match.group(1))
    return archives


def check_documentation(graph, owners):
    protocol, doc = "agni_protocol", "agni_doc"
    markdown = "agni_markdown"
    renderer = {"src/doc/markdown/Markdown.cpp"}
    for target, directory in ((protocol, "src/protocol/"), (doc, "src/doc/")):
        archive = graph.get(target)
        require(archive and archive["type"] == "STATIC_LIBRARY", f"missing {target} archive")
        units = {path for path in owners if path.startswith(directory)} - renderer
        require(units, f"empty {target} inventory")
        compare(set(archive["sources"]), units, f"{target} sources")
        for path in sorted(units):
            require(owners[path] == [target], f"{path} must belong only to {target}")
    compare(closure(graph, protocol), {protocol, "agni_json_escape"}, "JSON protocol dependencies")
    probe = "agni-json-tests"
    compare(set(graph[probe]["sources"]), {"tests/host/JsonProtocolTests.cpp"}, "JSON test sources")
    compare(closure(graph, probe), {probe, protocol, "agni_json_escape"}, "JSON test dependencies")
    compare(compiler_archives(graph, probe), {protocol, "agni_json_escape"}, "JSON test linked libraries")

    frontend = closure(graph, "agni_frontend")
    require(protocol in frontend and not {doc, markdown} & frontend, "invalid frontend documentation boundary")
    check_leaf_archive(graph, owners, markdown, renderer, "agni-markdown-recovery-tests",
                       "tests/host/MarkdownRecoveryTests.cpp", doc)
    expected = frontend | {doc, markdown}
    compare(closure(graph, doc), expected, "documentation dependencies")
    for name in ("agni-doc-tests", "agni-doc-markdown-tests"):
        compare(closure(graph, name), expected | {name}, f"{name} dependencies")
        libraries = compiler_archives(graph, name)
        require({doc, markdown} <= libraries <= expected, f"unexpected {name} linked libraries")


def check_leaf_archive(graph, owners, target, units, probe, test_source, consumer="agni_frontend"):
    """Keep independent value and IR targets usable without the compiler."""
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", f"missing independent {target} archive")
    compare(set(archive["sources"]), units, f"{target} sources")
    for unit in units:
        require(owners.get(unit) == [target], f"{unit} must belong only to {target}")
    compare(closure(graph, target), {target}, f"{target} dependencies")
    require(target in graph[consumer]["dependencies"], f"{consumer} missing {target}")
    require(probe in graph, f"missing {target} test")
    compare(set(graph[probe]["sources"]), {test_source}, f"{target} test sources")
    compare(closure(graph, probe), {probe, target}, f"{target} test dependencies")
    compare(compiler_archives(graph, probe), {target}, f"{target} linked libraries")


def check_ir_builder(graph, owners):
    check_leaf_archive(graph, owners, "agni_ir",
                       {"src/ir/Builder.cpp", "src/ir/BuilderTypes.cpp",
                        "src/ir/BuilderModule.cpp", "src/ir/BuilderMemory.cpp",
                        "src/ir/TextSink.cpp", "src/ir/OperandText.cpp",
                        "src/ir/RecordLayout.cpp"}, "agni-ir-builder-tests", "tests/ir/BuilderTests.cpp")


def check_abi(graph, owners):
    check_leaf_archive(graph, owners, "agni_abi", {"src/abi/CallingConvention.cpp"},
                       "agni-calling-convention-tests", "tests/host/CallingConventionTests.cpp")
    require("agni_abi" in graph["agni-type-tests"]["dependencies"], "type parser missing ABI spellings")


def check_count(graph, owners):
    check_leaf_archive(graph, owners, "agni_count", {"src/support/count/ParseCount.cpp"},
                       "agni-count-tests", "tests/host/ParseCountTests.cpp", "agni_concurrency")
    for consumer in ("agni_compiler", "agni"):
        require("agni_count" in graph[consumer]["dependencies"], f"{consumer} missing count reader")


def check_json_escape(graph, owners):
    check_leaf_archive(graph, owners, "agni_json_escape",
                       {"src/support/json_escape/JsonEscape.cpp"},
                       "agni-json-escape-tests", "tests/host/JsonEscapeTests.cpp",
                       "agni_protocol")


def check_borrow_options(graph, owners):
    check_leaf_archive(graph, owners, "agni_borrow_options_core",
                       {"src/borrow/options/BorrowOptions.cpp"},
                       "agni-borrow-options-core-tests",
                       "tests/host/BorrowOptionsTests.cpp",
                       "agni_borrow_options")


def check_lowering(graph, owners, rows):
    target = "agni_lowering"
    probe = "agni-lowering-tests"
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing lowering archive")
    units = {path for path in owners if path.startswith("src/lowering/")}
    require(units, "empty lowering inventory")
    compare(set(archive["sources"]), units, "lowering sources")
    for path in sorted(units):
        require(owners[path] == [target], f"{path} must belong only to {target}")

    frontend = closure(graph, "agni_frontend")
    require(target not in frontend, "frontend reaches lowering")
    expected = frontend | {target}
    compare(closure(graph, target), expected, "lowering dependencies")
    compare(closure(graph, probe), expected | {probe}, "lowering test dependencies")
    compare(set(graph[probe]["sources"]), {"tests/lowering/LoweringTests.cpp"}, "lowering test sources")
    blocked = {row["current"] for row in rows if row["owner"] in
               {"backend/llvm", "backend/x64", "link", "integrations/veyl", "cli", "package"}}
    for name in expected | {probe}:
        require(not blocked.intersection(graph[name]["sources"]), f"{name} mixes lowering and backend sources")
        require(not compiler_archives(graph, name) - expected, f"{name} links outside lowering dependencies")
    for name in ("agni_compiler", "agni_fast_x64", "agni_llvm"):
        require(target in graph[name]["dependencies"], f"{name} missing lowering dependency")
    for name in (probe, "agni", "agni_bootstrap", "agni-c-abi-probe", "agni-debug-unit-tests",
                 "agni-fast-x64-tests", "agni-llvm-emission-tests"):
        require(target in closure(graph, name) and target in compiler_archives(graph, name),
                f"{name} missing lowering archive")


PARTITION_POLICY_UNITS = {
    "src/partition/CrossUnit.cpp",
    "src/partition/CrossUnitCost.cpp",
    "src/partition/QueryIndex.cpp",
}


def check_partition_policy(graph, owners):
    target = "agni_partition_policy"
    probe = "agni-cross-unit-tests"
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing partition policy archive")
    compare(set(archive["sources"]), PARTITION_POLICY_UNITS, "partition policy sources")
    for unit in sorted(PARTITION_POLICY_UNITS):
        require(owners.get(unit) == [target], f"{unit} must belong only to {target}")
    compare(closure(graph, target), {target, "agni_base", "agni_platform"}, "partition policy dependencies")
    require(target in graph["agni_frontend"]["dependencies"], "frontend missing partition policy")
    compare(closure(graph, probe), {probe, target, "agni_base", "agni_platform"}, "partition policy test dependencies")
    compare(set(graph[probe]["sources"]), {"tests/partition/CrossUnitTests.cpp"},
            "partition policy test sources")
    archives = compiler_archives(graph, probe)
    compare(archives, {target, "agni_base", "agni_platform"}, "partition policy test linked libraries")


def check_partition(graph, owners):
    target = "agni_partition"
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing partition archive")
    units = {path for path in owners if path.startswith("src/partition/")}
    units -= PARTITION_POLICY_UNITS  # independent policy library
    require(units, "empty partition implementation inventory")
    compare(set(archive["sources"]), units, "partition sources")
    for path in sorted(units):
        require(owners[path] == [target], f"{path} must belong only to {target}")
    require(target in graph["agni_codegen"]["dependencies"], "driver missing partition library")
    frontend = closure(graph, "agni_frontend")
    require(not frontend.intersection({target, "agni_codegen", "agni_link", "agni_fast_x64", "agni_llvm"}),
            "frontend reaches partition, driver or backend")
    compare(closure(graph, target), frontend | {target}, "partition dependencies")
    probes = {
        "agni-memo-template-tests": "MemoTemplateTests.cpp",
        "agni-instance-origin-tests": "InstanceOriginsTests.cpp",
        "agni-panic-graph-tests": "PanicGraphTests.cpp",
        "agni-verdict-dependency-tests": "VerdictTests.cpp",
    }
    for probe, source in probes.items():
        compare(closure(graph, probe), frontend | {target, probe}, f"{probe} dependencies")
        compare(set(graph[probe]["sources"]), {f"tests/partition/{source}"}, f"{probe} sources")
        libraries = {item.replace("\\", "/").strip('"').split("/")[-1].lower()
                     for item in graph[probe]["libraries"]}
        require(libraries.intersection({"agni_partition.lib", "libagni_partition.a"}),
                f"{probe} missing partition archive")
        for name in libraries:
            require(not re.fullmatch(r"(?:-l:?)?(?:lib)?(?:llvm[\w.-]*|agni_codegen|agni_link|agni_fast_x64|"
                                     r"agni_llvm|agni_veyl_\w+|agni_package)(?:\.(?:lib|a|so))?", name, re.I),
                    f"{probe} links {name}")


def check_native_link(graph, owners, rows):
    target = "agni_link"
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing native link static library")
    units = {path for path in owners if path.startswith("src/link/")}
    require(units, "empty native link implementation inventory")
    compare(set(archive["sources"]), units, "native link sources")
    for path in units:
        require(owners[path] == [target], f"{path} must belong only to {target}")
    require(target in graph["agni_compiler"]["dependencies"], "compiler missing native link")
    probes = {"agni-link-tests", "agni-vendor-link-tests"}
    for name in ("agni", "agni_bootstrap", "agni-hash-tests", "agni-llvm-smoke", *sorted(probes)):
        libraries = {lib.replace("\\", "/").strip('"').split("/")[-1].lower()
                     for lib in graph[name]["libraries"]}
        require(target in closure(graph, name) and libraries.intersection({"agni_link.lib", "libagni_link.a"}),
                f"{name} missing native link archive")

    # Verify the probes can link independently of LLVM, the encoder, the
    # driver and the editor. Inspect actual libraries as well as CMake edges.
    frontend = closure(graph, "agni_frontend")
    require(target not in frontend, "frontend reaches native linker")
    compare(closure(graph, target), frontend | {target}, "native link dependencies")
    blocked = {r["current"] for r in rows if r["owner"] in
               {"backend/llvm", "backend/x64", "integrations/veyl", "cli", "package"}}
    for probe in sorted(probes):
        reachable = closure(graph, probe)
        compare(reachable, frontend | {target, probe}, f"{probe} dependencies")
        for node in reachable:
            require(not blocked.intersection(graph[node]["sources"]), f"{node} mixes native link sources")
            for lib in graph[node]["libraries"]:
                name = lib.replace("\\", "/").strip('"').split("/")[-1]
                require(not re.fullmatch(r"(?:-l:?)?(?:lib)?(?:llvm[\w.-]*|agni_codegen|agni_llvm|agni_fast_x64|"
                                         r"agni_veyl_\w+|agni_tool)(?:\.(?:lib|a|so))?", name, re.I),
                        f"{node} links {name} in native link oracle")


def check_llvm(graph, owners, rows):
    target = "agni_llvm"
    archive = graph.get(target)
    require(archive and archive["type"] == "STATIC_LIBRARY", "missing LLVM backend archive")
    units = {path for path in owners if path.startswith("src/backend/llvm/")}
    require(units, "empty LLVM implementation inventory")
    compare(set(archive["sources"]), units, "LLVM backend sources")
    for path in units:
        require(owners[path] == [target], f"{path} must belong only to {target}")
    require(target in graph["agni_compiler"]["dependencies"], "compiler missing LLVM backend")
    frontend = closure(graph, "agni_frontend")
    require(target not in frontend, "frontend reaches LLVM backend")
    compare(closure(graph, target), frontend | {"agni_lowering", target}, "LLVM backend dependencies")
    probes = {"agni-llvm-emission-tests", "agni-llvm-sink-resources-tests", "agni-llvm-sink-tests"}
    for probe in sorted(probes):
        compare(closure(graph, probe), frontend | {"agni_lowering", target, probe}, f"{probe} dependencies")
    compare(closure(graph, "agni-llvm-smoke"),
            frontend | {"agni_lowering", target, "agni-llvm-smoke", "agni_link"}, "LLVM smoke dependencies")
    consumers = probes | {"agni-llvm-smoke", "agni", "agni_bootstrap"}
    for name in sorted(consumers):
        libraries = {lib.replace("\\", "/").strip('"').split("/")[-1].lower()
                     for lib in graph[name]["libraries"]}
        require(target in closure(graph, name) and libraries.intersection({"agni_llvm.lib", "libagni_llvm.a"}),
                f"{name} missing LLVM backend archive")

    # CMake expands PUBLIC includes into consuming targets' compile groups.
    # Disallow the vendored C API outside this small set of private consumers.
    allowed = probes | {"agni-llvm-smoke", "agni-llvm-ownership-tests", target, "agni_compiler"}
    exposed = {name for name, node in graph.items() if any(
        path.replace("\\", "/").rstrip("/").lower().endswith("/third_party/llvm/include")
        for path in node["include_dirs"])}
    compare(exposed, allowed, "LLVM C header consumers")
    blocked = {r["current"] for r in rows if r["owner"] in
               {"backend/x64", "link", "integrations/veyl", "cli", "package"}}
    for name in frontend | probes | {target}:
        require(not blocked.intersection(graph[name]["sources"]), f"{name} mixes LLVM backend sources")
    # LLVM itself must load lazily through the API table, never as an import.
    for name, node in graph.items():
        for lib in node["libraries"]:
            leaf = lib.replace("\\", "/").strip('"').split("/")[-1]
            require(not re.fullmatch(r"(?:-l:?)?(?:lib)?llvm[\w.-]*", leaf, re.I),
                    f"{name} links LLVM directly: {lib}")


def check_veyl(graph, owners, rows):
    # The exporter is a file-driver feature in both executables. Only the
    # installed CLI prepares projects. Editor queries consume published data.
    groups = {
        "agni_veyl_export": {"ModelExport.cpp"},
        "agni_veyl_cache": {"Cache.cpp", "Manifest.cpp"},
        "agni_veyl_navigation": {"Navigation.cpp"},
        "agni_veyl_project": {"ProjectBuild.cpp", "Deployment.cpp"},
        "agni_veyl_symbols": {"SymbolIndex.cpp"},
    }
    expected = {f"src/integrations/veyl/{file}": [target]
                for target, files in groups.items() for file in files}
    integration = {row["current"] for row in rows if row["owner"] == "integrations/veyl"}
    compare({path for path in owners if path in integration}, set(expected), "Veyl implementations")
    for path, targets in expected.items():
        require(owners.get(path) == targets, f"{path} must belong only to {targets[0]}")
    for target in groups:
        compare(set(graph[target]["sources"]), {p for p in expected if target in expected[p]},
                f"{target} sources")

    backend = {row["current"] for row in rows if row["owner"] == "backend/llvm"}
    # The formatter has an order-only dependency on the bootstrap executable.
    # Do not count it as a library of the project tool.
    formatter = graph["agni_formatter_objects"]
    linked = dict(graph, agni_formatter_objects={
        **formatter, "dependencies": [d for d in formatter["dependencies"] if d != "agni_bootstrap"]})
    for consumer, permitted in {
        "agni": set(groups),
        "agni_bootstrap": {"agni_veyl_export"},
        "agni_compiler": set(),
        "agni_codegen": set(),
        "agni_frontend": set(),
        "agni-cancel-tests": set(),
        "agni_tool": {"agni_veyl_cache", "agni_veyl_navigation"},
        "agni_lsp": {"agni_veyl_cache", "agni_veyl_navigation"},
        "agni-fuzz-lsp": {"agni_veyl_cache", "agni_veyl_navigation"},
        "agni_package": {"agni_veyl_cache"},
        "agni-package-resolution-tests": {"agni_veyl_cache"},
        "agni_veyl_navigation": {"agni_veyl_cache", "agni_veyl_navigation"},
        "veyl-symbol-tests": {"agni_veyl_symbols"},
    }.items():
        reachable = closure(linked, consumer)
        compare(reachable.intersection(groups), permitted, f"{consumer} Veyl dependencies")
        package_only = consumer in {"agni_package", "agni-package-resolution-tests"}
        editor = consumer in {"agni_lsp", "agni-fuzz-lsp"}
        if editor:
            require("agni_lsp" in reachable and "agni_doc" in reachable, f"{consumer} bypasses the editor")
        if package_only or editor:
            require("agni_package" in reachable, f"{consumer} bypasses the package library")
            require(not reachable.intersection({"agni_formatter_objects", "agni_formatter", "agni_bootstrap"}),
                    f"{consumer} requires the formatter or bootstrap compiler")
        frontend_only = package_only or editor or consumer in {
            "agni_frontend", "agni-cancel-tests", "agni_veyl_navigation", "veyl-symbol-tests"}
        if frontend_only:
            require(not reachable.intersection({"agni_codegen", "agni_fast_x64", "agni_link", "agni_llvm",
                                                "agni_lowering", "agni_partition",
                                                "agni_compiler", "agni_tool"}),
                    f"{consumer} reaches a backend or driver")
        for target in reachable:
            if frontend_only:
                require(not backend.intersection(graph[target]["sources"]),
                        f"{consumer} reaches LLVM via {target}")
            for library in graph[target]["libraries"]:
                name = library.replace("\\", "/").strip('"').split("/")[-1]
                if package_only or editor:
                    require(not re.fullmatch(r"(?:-l:?)?(?:lib)?(?:agni_fmt|agni_tool)(?:\.(?:lib|a|so))?",
                                             name, re.I), f"{consumer} links {name}")
                match = re.fullmatch(r"(?:-l:?)?(?:lib)?(agni_veyl_\w+|agni_codegen|agni_fast_x64|agni_link|"
                                     r"agni_llvm|agni_lowering|agni_partition|llvm\w*)"
                                     r"(?:\.(?:lib|a|so))?", name, re.I)
                if match:
                    key = match[1].lower()
                    require(key in permitted if key.startswith("agni_veyl_") else not frontend_only,
                            f"{consumer} links {name}")
    for driver in ("agni", "agni_bootstrap"):
        libraries = {item.replace("\\", "/").strip('"').split("/")[-1].lower()
                     for item in graph[driver]["libraries"]}
        require("agni_veyl_export" in graph[driver]["dependencies"] and
                libraries.intersection({"agni_veyl_export.lib", "libagni_veyl_export.a"}),
                f"{driver} missing exporter archive")


def check_inventory(src, tests, rows, windows, owners, graph, identity):
    style_configs = {p for p in src if PurePosixPath(p).name == ".clang-format"}
    active = source_map(src - style_configs, rows, windows)
    compare({p for p in owners if p.startswith("src/")},
            {p for p in active if p.endswith(IMPLEMENTATIONS)}, "compiler implementations")
    # Historical target names in the map do not constrain a target split.
    # A test-only compilation cannot stand in for a production registration.
    cli = closure(graph, "agni")
    for path, targets_for_path in owners.items():
        if path.startswith("src/"):
            require(cli.intersection(targets_for_path), f"{path} has no CLI owner: {targets_for_path}")
    compare({p for p in owners if p.startswith("tests/") and p.endswith(IMPLEMENTATIONS)},
            tests - STANDALONE, "test implementations (configure with BUILD_TESTING=ON)")
    compare({p for p in identity if p.startswith("src/")}, active, "build identity")
    return dict(platform_excluded=sorted(src - style_configs - active), style_configs=sorted(style_configs),
                standalone=sorted(tests & STANDALONE))


def audit(build, config, src, tests, rows, windows):
    paths, targets, multi = model(build, config)
    entries = compile_entries(read_json(build / "compile_commands.json"), paths, config, multi)
    owners, graph, generated = inspect_targets(targets, entries)
    check_boundaries(graph, paths["build"], config, windows)
    check_cache_owners(graph, owners)
    check_snapshot_libraries(graph, owners)
    check_platform(graph, owners)
    check_concurrency(graph, owners)
    check_fast_x64(graph, owners, rows)
    check_documentation(graph, owners)
    check_ir_builder(graph, owners)
    check_abi(graph, owners)
    check_count(graph, owners)
    check_json_escape(graph, owners)
    check_borrow_options(graph, owners)
    check_lowering(graph, owners, rows)
    check_partition_policy(graph, owners)
    check_partition(graph, owners)
    check_native_link(graph, owners, rows)
    check_llvm(graph, owners, rows)
    check_veyl(graph, owners, rows)
    check_generated(graph, paths, config, multi, windows)
    manifest = build / "generated/identity-inputs.txt"
    identity = set(manifest.read_text(encoding="utf-8").splitlines())
    inventory = check_inventory(src, tests, rows, windows, owners, graph, identity)
    return dict(configuration=config, commands=sum(entries.values()), targets=graph,
                registered=owners, generated=generated, identity_inputs=len(identity), **inventory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--config", required=True)
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    build = args.build_dir.resolve()
    paths, _, _ = model(build, args.config)
    require(Path(paths["source"]).resolve() == ROOT, "build belongs to a different checkout")
    tracked = subprocess.check_output(
        ["git", "ls-files", "-z", "--", "src", "tests"], cwd=ROOT).decode().split("\0")
    src = {p for p in tracked if p.startswith("src/")}
    tests = {p for p in tracked if p.startswith("tests/") and p.endswith(IMPLEMENTATIONS)}
    require(tests, "empty test inventory")
    with MAP.open(encoding="utf-8", newline="") as stream:
        result = audit(build, args.config, src, tests, list(csv.DictReader(stream)), sys.platform == "win32")
    args.report.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"{len(src)} tracked compiler files, {len(result['targets'])} targets, "
          f"{result['commands']} compile commands, {result['identity_inputs']} identity inputs")


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, ValueError, subprocess.CalledProcessError) as exc:
        sys.exit(f"compiler-graph: {exc}")

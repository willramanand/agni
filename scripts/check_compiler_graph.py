"""Reconcile a configured Ninja build with the compiler ownership map.

Request .cmake/api/v1/query/codemodel-v2 before CMake configuration. Run after
configuration with BUILD_TESTING=ON, once for each supported platform/config.
"""

import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
MAP = ROOT / "docs/architecture/compiler-sources.csv"
STANDALONE = {"tests/vendor/aws_lc_test_data.cc"}
IMPLEMENTATIONS = (".cc", ".cpp", ".cxx", ".c++")
GENERATED = {"runtime_objects.inc", "natvis.inc", "build_id.hpp"}


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def require(condition, message):
    if not condition:
        raise ValueError(message)


def compare(actual, expected, label):
    require(actual == expected, f"{label}: missing {expected - actual}, extra {actual - expected}")


def source_map(paths, rows, windows):
    require(paths and rows, "empty source inventory")
    for key in ["current", "destination"]:
        names = [row[key].casefold() for row in rows]
        require(len(set(names)) == len(rows), f"duplicate {key} path")
    compare({row["current"] for row in rows}, paths, "compiler source map")
    for row in rows:
        require(row["owner"] and row["owner"] != "REVIEW", f"unowned source {row}")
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
        for item in target["sources"]:
            path = item["path"]
            if "compileGroupIndex" in item:
                expected[name, path] += 1
                owners[path].append(name)
                sources.append(path)
            if item.get("isGenerated") and path.endswith((".hpp", ".h", ".inc")):
                generated.add(Path(path).name)
        graph[name] = {
            "type": target["type"],
            "sources": sorted(sources),
            "dependencies": sorted(dep["id"].split("::@")[0]
                                   for dep in target.get("dependencies", [])),
            "libraries": [f["fragment"] for f in target.get("link", {}).get("commandFragments", [])
                          if f["role"] == "libraries"],
        }
    compare(entries, expected, "target/translation unit registrations")
    require(GENERATED <= generated, f"missing generated files {GENERATED - generated}")
    return owners, graph, sorted(generated)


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


def check_boundaries(graph):
    # The host-built formatter requires bootstrap. A reverse edge from
    # bootstrap to the formatted CLI or its objects introduces a cycle.
    bootstrap = closure(graph, "agni_bootstrap")
    forbidden = {"agni", "agni_formatter_objects", "crux_tool"}
    require(not bootstrap & forbidden, f"bootstrap cycle via {bootstrap & forbidden}")
    require("agni_bootstrap" in closure(graph, "agni"), "CLI missing formatter bootstrap")
    for dependency in bootstrap:
        for library in graph[dependency]["libraries"]:
            name = library.replace("\\", "/").strip('"').split("/")[-1]
            require(not re.fullmatch(r"(?:lib)?agni_fmt\.(?:lib|a)", name),
                    f"{dependency} links the bootstrapped formatter")


def audit(build, config, src, tests, rows, windows):
    paths, targets, multi = model(build, config)
    entries = compile_entries(read_json(build / "compile_commands.json"), paths, config, multi)
    owners, graph, generated = inspect_targets(targets, entries)
    check_boundaries(graph)
    active = source_map(src, rows, windows)
    compare({p for p in owners if p.startswith("src/")},
            {p for p in active if p.endswith(IMPLEMENTATIONS)}, "compiler implementations")
    compare({p for p in owners if p.startswith("tests/") and p.endswith(IMPLEMENTATIONS)},
            tests - STANDALONE, "test implementations (configure with BUILD_TESTING=ON)")
    manifest = build / "generated/identity-inputs.txt"
    identity = set(manifest.read_text(encoding="utf-8").splitlines())
    compare({p for p in identity if p.startswith("src/")}, active, "build identity")
    return dict(configuration=config, commands=sum(entries.values()), targets=graph,
                registered=owners, generated=generated, identity_inputs=len(identity),
                platform_excluded=sorted(src - active), standalone=sorted(tests & STANDALONE))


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

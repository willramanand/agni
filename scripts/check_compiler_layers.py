"""Verify compiler include boundaries and optionally compare a full Ninja build."""

import argparse
from collections import Counter, defaultdict
import csv
from functools import cache
import json
from pathlib import Path
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import check_cpp
from check_compiler_graph import MAP, require


def reachable(edges, node):
    seen = set()
    pending = [node]
    while pending:
        current = pending.pop()
        if current not in seen:
            seen.add(current)
            pending.extend(edges[current])
    return seen - {node}


def source_edges(owners, root=ROOT):
    paths = [root / name for name in owners]
    reverse = check_cpp.include_graph(paths, root)
    require(reverse is not None, "unresolved local include, inspect include spelling")
    result = defaultdict(set)
    for path, users in reverse.items():
        if not path.is_relative_to(root / "src"):
            continue
        name = path.relative_to(root).as_posix()
        require(name in owners, f"unowned include {name}")
        for user in users:
            result[user.relative_to(root).as_posix()].add(name)
    require(result, "empty project include graph")
    return result


def enforce(owners, edges, allowed, debt):
    require(owners and edges, "empty ownership or include graph")
    require(set(owners.values()) == set(allowed), "owners and layer rules disagree")
    for name, dependencies in allowed.items():
        require(dependencies <= allowed.keys(), f"{name} allows an unknown layer")
    used = set()
    for source, deps in edges.items():
        group = owners[source]
        for dep in deps:
            target = owners[dep]
            if group == "analysis" and target == "support":
                require((source, dep) == ("src/analysis/PassReport.hpp", "src/support/stage_timer.h"),
                        f"analysis may only use the neutral stage timer: {source} -> {dep}")
            if group == "partition" and target == "transform":
                require((source, dep) == ("src/partition/async_instance.cc",
                                          "src/transform/async_transform.h"),
                        f"specialization may not schedule this transform: {source} -> {dep}")
            if group == "partition" and target == "borrow":
                require((source, dep) == ("src/partition/instance_recheck.cc",
                                          "src/borrow/check.h"),
                        f"specialization may not schedule this borrow check: {source} -> {dep}")
            if group == target or target in allowed[group]:
                continue
            edge = (source, dep)
            require(edge in debt and debt[edge].strip(),
                    f"{source} ({group}) may not include {dep} ({target})")
            used.add(edge)
    require(used == debt.keys(), f"stale dependency exemptions: {debt.keys() - used}")

    # Check whole paths as well as immediate edges. For example, an indirect
    # editor -> package -> linker path would evade a direct layer check.
    composition = {"cli", "driver", "integrations/veyl"}
    for source, group in owners.items():
        blocked = set()
        if group not in composition:
            blocked.add("integrations/veyl")
        if group in {"syntax", "language", "model", "lsp", "lsp/internal", "analysis",
                     "base", "platform", "source", "diagnostics", "target", "base/concurrency"}:
            blocked.update({"backend", "backend/llvm", "backend/x64", "link"})
        if group == "sema":
            blocked.add("borrow")
        if group in {"sema", "analysis"}:
            blocked.add("driver")
        if group in {"ir", "lowering"}:
            blocked.update({"sema", "backend", "backend/llvm", "backend/x64", "driver", "daemon",
                            "cache", "cache/snapshot", "cache/products", "cli", "link"})
        if group == "ir":
            blocked.add("lowering")
        if group == "partition":
            blocked.update({"backend", "backend/llvm", "backend/x64", "lowering", "link", "cli",
                            "driver", "daemon", "package", "cache", "cache/snapshot", "cache/products"})
        if group == "backend/llvm":
            blocked.update({"backend/x64", "link", "cli", "driver", "daemon", "package", "cache",
                            "cache/snapshot", "lsp", "lsp/internal"})
        if group == "backend/x64":
            blocked.update({"backend/llvm", "link", "cli", "driver", "package"})
        if group in {"link", "cache/products"}:
            blocked.update({"backend", "backend/llvm", "backend/x64", "cli", "driver", "package",
                            "cache", "cache/snapshot", "lsp", "lsp/internal"})
        if group == "model":
            blocked.update({"cache", "cache/snapshot"})
        # Allow only the reviewed endpoint. Always inspect its descendants.
        for dep in reachable(edges, source):
            if source.startswith("src/base/") and group == "base":
                require(owners[dep] == "base", f"base reaches {dep} from {source}")
            require(owners[dep] not in blocked or (source, dep) in used,
                    f"forbidden transitive include: {source} -> {dep}")
    return used


def verify_deps(build, commands, records, edges, root=ROOT):
    @cache
    def resolve(name):
        return (build / name).resolve()

    objects = {}
    for command in commands:
        file = Path(command["directory"], command["file"]).resolve()
        if file.is_relative_to(root / "src"):
            obj = Path(command["directory"], command["output"]).resolve()
            require(obj not in objects, f"duplicate object {obj}")
            objects[obj] = file.relative_to(root).as_posix()
    require(objects, "no compiler object commands")
    checked = set()
    counts = Counter()
    for entry in records.strip().split("\n\n"):
        heading, *lines = entry.splitlines()
        path, separator, status = heading.partition(": #deps ")
        obj = resolve(path)
        if obj not in objects:
            continue
        require(separator and status.endswith("(VALID)"), f"stale Ninja record: {heading}")
        require(obj not in checked, f"duplicate Ninja dependency record: {obj}")
        require(status.partition(",")[0] == str(len(lines)), f"incomplete dependencies: {heading}")
        source = objects[obj]
        possible = reachable(edges, source)
        inputs = set()
        for line in lines:
            path = resolve(line.strip())
            if path.is_relative_to(root / "src"):
                inputs.add(path.relative_to(root).as_posix())
        require(source in inputs, f"missing source dependency for {obj}")
        inputs.remove(source)
        require(inputs <= possible, f"unaccounted includes for {source}: {inputs - possible}")
        counts.update(inputs)
        checked.add(obj)
    require(checked == objects.keys(), f"objects missing from Ninja deps: {objects.keys() - checked}")
    require(counts, "no observed compiler include edges")
    return {"objects": len(objects), "dependency_count": counts.total(), "fanout": counts}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, help="fully built Ninja directory for depfile checks")
    parser.add_argument("--config", help="required for multi-config Ninja builds")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    with MAP.open(encoding="utf-8", newline="") as stream:
        owners = {row["current"]: row["owner"] for row in csv.DictReader(stream)}
    with (ROOT / "scripts/compiler_layers.toml").open("rb") as stream:
        rules = tomllib.load(stream)
    allowed = {group: set(names.split()) for group, names in rules["allowed"].items()}
    debt = {("src/" + path, "src/" + dep): reason
            for path, deps in rules["debt"].items() for dep, reason in deps.items()}
    edges = source_edges(owners)
    used = enforce(owners, edges, allowed, debt)
    report = {"includes": {p: sorted(deps) for p, deps in edges.items()},
              "debt": [dict(source=p, include=q, owner=owners[p], removal=debt[p, q])
                       for p, q in sorted(used)]}
    print(f"{len(owners)} inputs, {len(allowed)} owners, {sum(map(len, edges.values()))} edges, "
          f"{len(used)} migration exceptions")
    if args.build_dir:
        build = args.build_dir.resolve()
        cache = check_cpp.cmake_cache(build)
        require(args.config or not cache.get("CMAKE_CONFIGURATION_TYPES"), "choose --config")
        ninja = cache.get("CMAKE_MAKE_PROGRAM", "ninja")
        records = subprocess.check_output([ninja, "-C", build, "-t", "deps"], text=True, encoding="utf-8")
        with check_cpp.compile_database(build, cache, args.config) as (_, commands):
            report["observed"] = verify_deps(build, commands, records, edges)
        print(f"{report['observed']['objects']} compiler objects reconciled")
    if args.report:
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")


if __name__ == "__main__":
    try:
        main()
    except (KeyError, OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.exit(f"compiler-layers: {exc}")

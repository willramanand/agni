#!/usr/bin/env python3
"""Validate two explicit Agni source trees on Linux x64 with a fresh Release build.

Example (use an extracted toolchain with libLLVM-23.so as in ci-linux.sh):
  python3 -I -B scripts/validate_pair.py --agni . --packages ../agni-packages \
    --llvm-root /opt/LLVM-23.1.6-Linux-X64 --llvm-version 23.1.6 \
    --work /tmp/new-pair --vendor-cache /opt/archives

Supply both --agni-sha and --packages-sha for immutable Git validation.
Without them, working copies or source exports are identified by content.
Use --fetch-vendors instead of --vendor-cache to stage pinned archives online.
Project resolution is always locked and offline. The runner has no publish step.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import runpy
import subprocess
import sys
import tomllib

VERSIONS = ("23.1.6", "23.1.7")
CHECK = "scripts/check_pins_and_locks.py"
FIXTURES = "scripts/test_check_pins_and_locks.py"
SQL = "sql-sqlite/agni.toml"
# A source export can contain prior compiler or editor outputs.
EXCLUDE = {".git", ".agni", ".crux", "__pycache__", "node_modules", ".codex-attachments"}


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def source_identity(root, expected=None):
    """Hash working bytes independently of the Git index. Check clean Git only for pinned pairs."""
    head = None
    if (root / ".git").exists():
        def git(*args):
            return subprocess.check_output(["git", "--no-optional-locks", "-C", str(root), *args],
                                           text=True, env={"PATH": os.environ["PATH"]}).strip()
        require(Path(git("rev-parse", "--show-toplevel")).resolve() == root, f"wrong Git root {root}")
        head = git("rev-parse", "HEAD")
        if expected is not None:
            require(not git("status", "--porcelain", "--untracked-files=all"), f"dirty tree {root}")
    if expected is not None:
        require(re.fullmatch("[0-9a-f]{40}", expected) and head == expected,
                f"{root} expected full commit {expected}, found {head}")
    tree = hashlib.sha256()
    locks = {}
    count = 0

    def unreadable(error):
        raise error

    for directory, dirs, files in os.walk(root, onerror=unreadable):
        folder = Path(directory)
        dirs[:] = sorted(d for d in dirs if d not in EXCLUDE and
                         not (folder == root and (d == "build" or d.startswith("build-"))))
        for item in dirs + sorted(f for f in files if f not in {".git", ".env.registry.local"}):
            path = folder / item
            require(not path.is_symlink(), f"source link is not an isolated input: {path}")
            if path.is_dir():
                continue
            require(path.is_file(), f"unexpected source entry {path}")
            relative = path.relative_to(root).as_posix()
            sha = digest(path)
            tree.update(f"{sha} {relative}\0".encode())
            count += 1
            if item == "agni.lock":
                locks[relative] = sha
    return dict(root=str(root), head=head, files=count, sha256=tree.hexdigest(), locks=locks)


def verify_packages(root):
    for file in (CHECK, FIXTURES, "packages/" + SQL, "packages/http3/agni.toml"):
        require((root / file).is_file(), f"missing {root / file}")
    checks = runpy.run_path(str(root / CHECK))
    manifests, locks = checks["discover_projects"](root)
    for path in [*manifests, *locks]:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
        entries = list(data.get("packages", []))
        for table in ("dependencies", "dev-dependencies", "build-dependencies"):
            entries.extend(data.get(table, {}).values())
        for entry in entries:
            if isinstance(entry, dict) and "path" in entry:
                target = (path.parent / entry["path"]).resolve()
                require(target.is_relative_to(root), f"dependency outside package root in {path}: {target}")
    return len(manifests), len(locks)


def files_identity(root, paths):
    result = {}
    for name in paths:
        path = root / name
        target = path.resolve(strict=True)
        require(target.is_relative_to(root) and target.is_file(), f"foreign tool {path} -> {target}")
        result[name] = dict(path=str(path), target=str(target), sha256=digest(target))
    return result


def environment(work, packages, llvm, version, jobs):
    build = work / "build"
    # No inherited compiler, package, build, cache, daemon or Git selectors.
    env = {key: os.environ[key] for key in ("PATH", "LANG", "LC_ALL") if key in os.environ}
    env.update(PATH=os.pathsep.join([str(build), str(llvm / "bin"), os.environ["PATH"]]),
               HOME=str(work / "home"), TMPDIR=str(work / "tmp"), XDG_RUNTIME_DIR=str(work / "runtime"),
               AGNI_HOME=str(work / "agni-home"), AGNI_BUILD_DIR=str(work / "project-build"),
               AGNI_DAEMON="off", AGNI_JOBS=str(jobs), CRUX_BUILD_JOBS=str(jobs),
               AGNI_STD_CACHE=str(work / "std-cache"), AGNI_PARTITION_CACHE=str(work / "partitions"),
               AGNI_PACKAGES_DIR=str(packages / "packages"), AGNI_BIN=str(build / "agni"),
               AGNI_COMPILER=str(build / "agnic"), CRUX_LLVM_VERSION=version,
               CRUX_CLANG=str(llvm / "bin/clang"), CRUX_CXX=str(llvm / "bin/clang++"),
               CRUX_LLVM_AR=str(llvm / "bin/llvm-ar"), CRUX_LLVM_NM=str(llvm / "bin/llvm-nm"))
    return env


def package_commands(root, cli):
    py = [sys.executable, "-I", "-B"]
    yield [*py, root / CHECK, "--no-agni"]
    yield [*py, root / FIXTURES, "--no-agni"]
    yield [*py, root / FIXTURES]
    for _ in range(2):
        yield [*py, root / CHECK, "--agni", cli]


def configure(agni, build, llvm, env):
    return ["cmake", "-S", agni, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
            "-DBUILD_TESTING=OFF", f"-DCMAKE_CXX_COMPILER={env['CRUX_CXX']}",
            *(f"-D{k}={env[k]}" for k in ("CRUX_CLANG", "CRUX_LLVM_VERSION", "CRUX_LLVM_AR", "CRUX_LLVM_NM")),
            f"-DCRUX_LLD={llvm}/bin/ld.lld", f"-DCRUX_LLVM_SYMBOLIZER={llvm}/bin/llvm-symbolizer",
            f"-DCRUX_LLVM_LIBRARY={llvm}/lib/libLLVM-23.so", f"-DCRUX_LIBCLANG_LIBRARY={llvm}/lib/libclang.so"]


def validate(args):
    agni, packages, llvm, work = (p.resolve() for p in (args.agni, args.packages, args.llvm_root, args.work))
    require(platform.system() == "Linux" and platform.machine() == "x86_64", "requires Linux x64")
    require(args.llvm_version in VERSIONS, "unsupported LLVM version")
    require(args.jobs > 0, "jobs must be positive")
    require((args.agni_sha is None) == (args.packages_sha is None), "provide both commit IDs or neither")
    for root in (agni, packages):
        require(root.is_dir() and not work.is_relative_to(root), f"use a fresh work path outside {root}")
    require(not agni.is_relative_to(packages) and not packages.is_relative_to(agni),
            "compiler and packages must be separate roots")
    require((agni / "stdlib/std").is_dir() and (agni / "tests/package_plan.py").is_file(),
            f"invalid Agni source root: {agni}")
    work.mkdir()
    build = work / "build"
    cli, compiler = build / "agni", build / "agnic"
    env = environment(work, packages, llvm, args.llvm_version, args.jobs)
    for key in ("HOME", "TMPDIR", "XDG_RUNTIME_DIR", "AGNI_HOME"):
        Path(env[key]).mkdir(mode=0o700)
    tools = ["bin/" + n for n in ("clang", "clang++", "llvm-ar", "llvm-nm", "ld.lld", "llvm-symbolizer")]
    tools += ["lib/libLLVM-23.so", "lib/libclang.so"]

    def inputs():
        return dict(agni=source_identity(agni, args.agni_sha), packages=source_identity(packages, args.packages_sha),
                    llvm=files_identity(llvm, tools))

    record = {"status": "incomplete", "inputs": inputs(), "environment": env, "commands": [],
              "runner_sha256": digest(Path(__file__))}

    def save():
        (work / "pair.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

    def run(cmd, cwd=work):
        argv = list(map(str, cmd))
        entry = {"cwd": str(cwd), "argv": argv}
        record["commands"].append(entry)
        save()
        print("+", json.dumps(entry), flush=True)
        result = subprocess.run(argv, cwd=cwd, env=env)
        entry["exit"] = result.returncode
        save()
        result.check_returncode()

    save()
    # This helper reads the selector from the current Python process.
    os.environ["AGNI_PACKAGES_DIR"] = env["AGNI_PACKAGES_DIR"]
    plan = runpy.run_path(str(agni / "tests/package_plan.py"))
    require(plan["find_packages_root"]() == packages / "packages", "unexpected package selector")
    for kind in ("agni", "packages"):
        identity = record["inputs"][kind]
        print(kind, identity["root"], identity["head"], identity["sha256"], flush=True)
    record["manifests"], record["locks"] = verify_packages(packages)
    print("Package manifests and locks", record["manifests"], record["locks"], flush=True)
    run(configure(agni, build, llvm, env))
    cache_text = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    require(f"CRUX_SELECTED_LLD:INTERNAL={llvm}/bin/ld.lld" in cache_text.splitlines(),
            "configured linker differs from the selected LLVM release")
    config = (build / "generated/config.hpp").read_text(encoding="utf-8")
    for macro, path in (("STDLIB_DIR", agni / "stdlib"), ("CLANG_PATH", env["CRUX_CLANG"]),
                        ("LLVM_LIBRARY", llvm / "lib/libLLVM-23.so")):
        require(f'#define CRUX_{macro} R"({path})"' in config, f"unexpected {macro} in generated config")
    run(["cmake", "--build", build, "--parallel", args.jobs, "--target", "agni", "agnic"])
    record["executables"] = files_identity(build, ["agni", "agnic"])
    cache = ["--cache", args.vendor_cache.resolve()] if args.vendor_cache else ["--fetch"]
    run([sys.executable, "-I", "-B", agni / "scripts/stage_vendors.py", build, *cache])
    for command in package_commands(packages, cli):
        run(command, packages)
        require(source_identity(packages, args.packages_sha) == record["inputs"]["packages"],
                "a package or lock changed during validation")
    run([cli, "check", "--manifest-path", packages / "packages" / SQL, "--locked", "--offline"], packages)
    for target in ("windows-x64", "linux-x64", "macos-arm64"):
        for module in ("storage", "tasks"):
            src = packages / f"packages/seam/src/{module}.agni"
            run([compiler, "check", src, "--target", target, "--test", "--no-daemon"])
    # std is compiled on demand. The version command exercises the real local driver
    # and vendored SQLite without starting a service or measuring a benchmark.
    source = agni / "benchmarks/sql/crux/main.agni"
    exe = work / "sql"
    source_plan = plan["benchmark_plan"](source, exe)
    run([compiler, "build", source, "--source-plan", source_plan, "-o", exe,
         "--cache-root", work / "cache", "-j", args.jobs, "--no-daemon"])
    run([exe, "version"])
    require(files_identity(build, ["agni", "agnic"]) == record["executables"], "compiler or CLI changed")
    require(inputs() == record["inputs"], "source, lock or LLVM identity changed")
    record["status"] = "passed"
    save()
    print("Validated pair", work / "pair.json")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for option in ("agni", "packages", "llvm-root", "work"):
        parser.add_argument("--" + option, required=True, type=Path)
    for option in ("agni-sha", "packages-sha"):
        parser.add_argument("--" + option)
    parser.add_argument("--llvm-version", required=True, choices=VERSIONS)
    parser.add_argument("--jobs", type=int, default=2)
    staging = parser.add_mutually_exclusive_group(required=True)
    staging.add_argument("--vendor-cache", type=Path)
    staging.add_argument("--fetch-vendors", action="store_true")
    try:
        validate(parser.parse_args())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()

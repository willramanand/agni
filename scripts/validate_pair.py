#!/usr/bin/env python3
"""Validate two explicit Agni source trees on Linux x64 with a fresh Release build.

Example (use an extracted toolchain with libLLVM-23.so as in ci-linux.sh):
  python3 -I -B scripts/validate_pair.py --agni . --packages ../agni-packages \
    --llvm-root /opt/LLVM-23.1.6-Linux-X64 --llvm-version 23.1.6 \
    --work /tmp/new-pair --vendor-cache /opt/archives

Supply both --agni-sha and --packages-sha for immutable Git validation.
Without them, working copies or source exports are identified by content.
Use --fetch-vendors instead of --vendor-cache to stage pinned archives online.
Build a native Veyl SDK from the selected package tree and test both the build
and installed CLI. Package selection is offline. The runner has no publish step.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import runpy
import struct
import subprocess
import sys
import tomllib

PINS = Path(__file__).resolve().parents[1] / "cmake/HostToolchains.json"
VERSIONS = tuple(json.loads(PINS.read_text(encoding="utf-8"))["linux_shards"])
CHECK = "scripts/check_pins_and_locks.py"
FIXTURES = "scripts/test_check_pins_and_locks.py"
SQL = "sql-sqlite/agni.toml"
SDK_PRODUCER = "packages/veyl/tools/sdk/build.cmake"
SDK_INPUTS = ("VERSION", "bin/veyl", "lib/libveyl.so", "bindings/agni/veyl.agni", "bindings/agni/veyl_views.agni")
HOST_SDK_INPUTS = ("VERSION", "bin/veyl", "bindings/agni/veyl.agni", "bindings/agni/veyl_views.agni")
RUNTIME_SDK_INPUTS = ("VERSION", "lib/libveyl.so", "bindings/agni/veyl.agni", "bindings/agni/veyl_views.agni")
INSTALLED = ("bin/agni", "share/agni/stdlib/std/math.agni")
# A source export can contain prior compiler or editor outputs.
EXCLUDE = {".git", ".agni", ".crux", "__pycache__", "node_modules", ".codex-attachments"}
ELF_MACHINE_X86_64 = 62
ELF_MACHINE_AARCH64 = 183
EXPECTED_UIX_SCHEMA = 2
MIN_STABILITY_CYCLES = 100
RESOURCE_COUNTER_KEYS = ("windows", "nodes", "listeners", "handles", "fds", "allocations")


def expected_elf_machine(arch):
    norm = arch.lower()
    if norm in ("x86_64", "x64", "amd64", "linux-x64"):
        return ELF_MACHINE_X86_64
    if norm in ("aarch64", "arm64", "linux-arm64"):
        return ELF_MACHINE_AARCH64
    raise ValueError(f"unsupported ELF architecture: {arch!r}")


def parse_elf_machine(path):
    """Read ELF64 LSB header and return (e_type, e_machine). Fail closed on invalid files."""
    data = Path(path).read_bytes()
    require(len(data) >= 20, f"truncated ELF header: {path}")
    require(data[:4] == b"\x7fELF", f"not an ELF file: {path}")
    require(data[4] == 2, f"expected ELF64 (EI_CLASS=2), got {data[4]}: {path}")
    require(data[5] == 1, f"expected little-endian ELF (EI_DATA=1), got {data[5]}: {path}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    return e_type, e_machine


def parse_veyl_sdk_version(sdk, *, expected_schema=EXPECTED_UIX_SCHEMA):
    """Parse and validate VERSION marker in a Veyl SDK root."""
    marker = Path(sdk) / "VERSION"
    require(marker.is_file(), f"missing Veyl SDK VERSION marker: {marker}")
    lines = marker.read_text(encoding="utf-8").splitlines()
    require(len(lines) >= 4, f"incomplete Veyl SDK VERSION marker: {marker}")
    version_line, protocol_line, platform_line, compiler_line = (line.strip() for line in lines[:4])
    require(re.fullmatch(r"Veyl 0\.3\.\d+", version_line) is not None,
            f"incompatible Veyl SDK version line: {version_line!r}")
    match = re.fullmatch(r"UIX SDK (\d+)", protocol_line)
    require(match is not None, f"invalid UIX SDK protocol line: {protocol_line!r}")
    schema = int(match.group(1))
    require(schema == expected_schema,
            f"mismatched UIX SDK schema: expected {expected_schema}, found {schema} in {marker}")
    return dict(version=version_line, protocol=protocol_line, schema=schema,
                platform=platform_line, compiler=compiler_line)


def validate_split_sdk(host_sdk, runtime_sdk, *, host_arch=None, target_arch="aarch64",
                       expected_schema=EXPECTED_UIX_SCHEMA):
    """Validate distinct host UIX generator SDK and target libveyl.so runtime SDK roots."""
    host_root = Path(host_sdk).resolve()
    rt_root = Path(runtime_sdk).resolve()
    require(host_root.is_dir(), f"missing host Veyl SDK root: {host_root}")
    require(rt_root.is_dir(), f"missing runtime Veyl SDK root: {rt_root}")
    require(host_root != rt_root and not host_root.is_relative_to(rt_root) and not rt_root.is_relative_to(host_root),
            f"split-SDK mode requires distinct non-overlapping roots: {host_root} vs {rt_root}")

    host_meta = parse_veyl_sdk_version(host_root, expected_schema=expected_schema)
    rt_meta = parse_veyl_sdk_version(rt_root, expected_schema=expected_schema)
    require(host_meta["schema"] == rt_meta["schema"],
            f"split-SDK schema mismatch: host={host_meta['schema']} runtime={rt_meta['schema']}")

    host_files = files_identity(host_root, HOST_SDK_INPUTS)
    rt_files = files_identity(rt_root, RUNTIME_SDK_INPUTS)

    for binding in ("bindings/agni/veyl.agni", "bindings/agni/veyl_views.agni"):
        require(host_files[binding]["sha256"] == rt_files[binding]["sha256"],
                f"split-SDK binding mismatch for {binding}")

    eff_host_arch = host_arch or platform.machine()
    want_host_machine = expected_elf_machine(eff_host_arch)
    want_target_machine = expected_elf_machine(target_arch)

    _, host_machine = parse_elf_machine(host_root / "bin/veyl")
    require(host_machine == want_host_machine,
            f"host UIX generator arch mismatch: expected e_machine={want_host_machine}, got {host_machine}")

    _, rt_machine = parse_elf_machine(rt_root / "lib/libveyl.so")
    require(rt_machine == want_target_machine,
            f"runtime libveyl.so arch mismatch: expected e_machine={want_target_machine}, got {rt_machine}")

    return dict(
        host_sdk=host_files,
        runtime_sdk=rt_files,
        host_version=host_meta,
        runtime_version=rt_meta,
        host_machine=host_machine,
        runtime_machine=rt_machine,
        schema=expected_schema,
    )


def verify_resource_stability(report, *, min_cycles=MIN_STABILITY_CYCLES):
    """Verify 100-cycle mount/input/update/unmount resource counts do not leak or grow."""
    require(isinstance(report, dict), "resource stability report must be a JSON object")
    cycles = report.get("cycles")
    require(type(cycles) is int and cycles >= min_cycles,
            f"resource stability check requires >= {min_cycles} cycles, got {cycles!r}")
    before = report.get("before")
    after = report.get("after")
    require(isinstance(before, dict) and isinstance(after, dict),
            "resource stability report requires 'before' and 'after' counter maps")
    missing_before = [k for k in RESOURCE_COUNTER_KEYS if k not in before]
    missing_after = [k for k in RESOURCE_COUNTER_KEYS if k not in after]
    require(not missing_before and not missing_after,
            f"missing resource counters: before={missing_before} after={missing_after}")
    deltas = {}
    for key in RESOURCE_COUNTER_KEYS:
        bval, aval = before[key], after[key]
        require(type(bval) is int and bval >= 0 and type(aval) is int and aval >= 0,
                f"invalid resource counter {key}: before={bval!r} after={aval!r}")
        delta = aval - bval
        require(delta <= 0, f"resource leak detected across {cycles} cycles: {key} grew by {delta} ({bval} -> {aval})")
        deltas[key] = delta
    return dict(cycles=cycles, deltas=deltas, status="passed")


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
               AGNI_DAEMON="off", AGNI_JOBS=str(jobs), AGNI_BUILD_JOBS=str(jobs),
               AGNI_STD_CACHE=str(work / "std-cache"), AGNI_PARTITION_CACHE=str(work / "partitions"),
               AGNI_PACKAGES_DIR=str(packages / "packages"), AGNI_BIN=str(build / "agni"),
               AGNI_LLVM_VERSION=version,
               AGNI_CLANG=str(llvm / "bin/clang"), AGNI_CXX=str(llvm / "bin/clang++"),
               AGNI_LLVM_AR=str(llvm / "bin/llvm-ar"), AGNI_LLVM_NM=str(llvm / "bin/llvm-nm"))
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
            "-DBUILD_TESTING=OFF", f"-DCMAKE_CXX_COMPILER={env['AGNI_CXX']}",
            *(f"-D{k}={env[k]}" for k in ("AGNI_CLANG", "AGNI_LLVM_VERSION", "AGNI_LLVM_AR", "AGNI_LLVM_NM")),
            f"-DAGNI_LLD={llvm}/bin/ld.lld", f"-DAGNI_LLVM_SYMBOLIZER={llvm}/bin/llvm-symbolizer",
            f"-DAGNI_LLVM_LIBRARY={llvm}/lib/libLLVM-23.so", f"-DAGNI_LIBCLANG_LIBRARY={llvm}/lib/libclang.so"]


def validate_veyl(run, agni, packages, work, cli, record, *, mode="native-x64",
                  host_sdk=None, runtime_sdk=None, target="linux-arm64",
                  target_sdk=None, runner=None, cycles=MIN_STABILITY_CYCLES,
                  expected_schema=EXPECTED_UIX_SCHEMA):
    prefix = work / "installed"
    installed = prefix / "bin/agni"
    run(["cmake", "--install", work / "build", "--prefix", prefix])
    record["installed"] = files_identity(prefix, INSTALLED)
    py = [sys.executable, "-I", "-B"]
    for compiler in (cli, installed):
        run([*py, agni / "tests/integration/test_c_import_and_interop.py", compiler, "SdkFree", "Export"], compiler=compiler)

    if mode == "split-sdk":
        require(host_sdk is not None and runtime_sdk is not None,
                "split-sdk mode requires both --host-sdk and --runtime-sdk")
        split_info = validate_split_sdk(
            host_sdk, runtime_sdk,
            host_arch=platform.machine(), target_arch=target,
            expected_schema=expected_schema,
        )
        record["split_veyl_sdk"] = split_info
        for compiler in (cli, installed):
            cmd = [*py, agni / "tests/test_veyl_project.py", compiler]
            run(cmd, compiler=compiler, sdk=Path(host_sdk), runtime_sdk=Path(runtime_sdk),
                target=target, target_sdk=target_sdk, runner=runner)
        # Re-check immutability of both SDK roots after validation.
        recheck = validate_split_sdk(
            host_sdk, runtime_sdk,
            host_arch=platform.machine(), target_arch=target,
            expected_schema=expected_schema,
        )
        require(recheck["host_sdk"] == split_info["host_sdk"], "host Veyl SDK changed during split validation")
        require(recheck["runtime_sdk"] == split_info["runtime_sdk"], "runtime Veyl SDK changed during split validation")
        cycle_script = agni / "tests/test_veyl_lifecycle.py"
        if cycle_script.is_file():
            report_path = work / "veyl-cycles.json"
            run([*py, cycle_script, installed, "--cycles", str(cycles), "--report", report_path],
                compiler=installed, sdk=Path(host_sdk), runtime_sdk=Path(runtime_sdk),
                target=target, target_sdk=target_sdk, runner=runner)
            report = json.loads(report_path.read_text(encoding="utf-8"))
            record["resource_stability"] = verify_resource_stability(report, min_cycles=cycles)
        require(files_identity(prefix, INSTALLED) == record["installed"], "installed Agni changed during validation")
        return

    producer = packages / SDK_PRODUCER
    require(producer.is_file(), f"missing Veyl SDK producer: {producer}")
    output = work / "veyl"
    run(["cmake", f"-DAGNI={installed}", f"-DOUTPUT={output}", "-P", producer], compiler=installed)
    sdk = output / "work/veyl-sdk"
    record["veyl_sdk"] = files_identity(sdk, SDK_INPUTS)
    if mode == "native-arm64":
        want = expected_elf_machine("aarch64")
        for rel in ("bin/veyl", "lib/libveyl.so"):
            _, e_machine = parse_elf_machine(sdk / rel)
            require(e_machine == want, f"native ARM64 Veyl SDK {rel} wrong machine: {e_machine} != {want}")
        for rel in ("bin/agni",):
            _, e_machine = parse_elf_machine(prefix / rel)
            require(e_machine == want, f"native ARM64 installed {rel} wrong machine: {e_machine} != {want}")
    for compiler in (cli, installed):
        # Direct invocation makes a missing-SDK skip (77) a failing result.
        run([*py, agni / "tests/test_veyl_project.py", compiler], compiler=compiler, sdk=sdk)
    require(files_identity(sdk, SDK_INPUTS) == record["veyl_sdk"], "Veyl SDK changed during validation")
    require(files_identity(prefix, INSTALLED) == record["installed"], "installed Agni changed during validation")


def validate(args):
    agni, packages, llvm, work = (p.resolve() for p in (args.agni, args.packages, args.llvm_root, args.work))
    mode = getattr(args, "mode", None) or "native-x64"
    require(mode in ("native-x64", "native-arm64", "split-sdk"), f"unsupported validation mode: {mode!r}")
    machine = platform.machine()
    require(platform.system() == "Linux", "requires Linux")
    if mode == "native-x64":
        require(machine == "x86_64", "requires Linux x64")
    elif mode == "native-arm64":
        require(machine in ("aarch64", "arm64"), "native-arm64 mode requires Linux ARM64")
    else:
        require(machine in ("x86_64", "aarch64", "arm64"), f"unsupported host architecture: {machine}")
    target = getattr(args, "target", "linux-arm64") or "linux-arm64"
    host_sdk = getattr(args, "host_sdk", None)
    runtime_sdk = getattr(args, "runtime_sdk", None)
    target_sdk = getattr(args, "target_sdk", None)
    runner = getattr(args, "runner", None)
    cycles = getattr(args, "cycles", MIN_STABILITY_CYCLES)
    expected_schema = getattr(args, "expected_schema", EXPECTED_UIX_SCHEMA)
    if mode == "split-sdk":
        require(host_sdk is not None and runtime_sdk is not None,
                "split-sdk mode requires --host-sdk and --runtime-sdk")
        require(cycles >= MIN_STABILITY_CYCLES, f"--cycles must be >= {MIN_STABILITY_CYCLES}")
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
    cli = build / "agni"
    env = environment(work, packages, llvm, args.llvm_version, args.jobs)
    for key in ("HOME", "TMPDIR", "XDG_RUNTIME_DIR", "AGNI_HOME"):
        Path(env[key]).mkdir(mode=0o700)
    tools = ["bin/" + n for n in ("clang", "clang++", "llvm-ar", "llvm-nm", "ld.lld", "llvm-symbolizer",
                                            "llvm-readobj", "llvm-objcopy")]
    tools += ["lib/libLLVM-23.so", "lib/libclang.so"]

    def inputs():
        return dict(agni=source_identity(agni, args.agni_sha), packages=source_identity(packages, args.packages_sha),
                    llvm=files_identity(llvm, tools))

    record = {"status": "incomplete", "mode": mode, "host_machine": machine,
              "inputs": inputs(), "environment": env, "commands": [],
              "runner_sha256": digest(Path(__file__))}

    def save():
        (work / "pair.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

    def run(cmd, cwd=work, *, compiler=None, sdk=None, runtime_sdk=None,
            target=None, target_sdk=None, runner=None):
        argv = list(map(str, cmd))
        entry = {"cwd": str(cwd), "argv": argv}
        command_env = env.copy()
        if compiler:
            # The SDK producer and the integration fixtures own their project
            # build directories. Keep their outputs local to each fresh project.
            command_env.pop("AGNI_BUILD_DIR")
            command_env.update(AGNI_BIN=str(compiler),
                               PATH=str(compiler.parent) + os.pathsep + env["PATH"])
            if sdk:
                command_env["AGNI_VEYL_SDK"] = str(sdk)
            if runtime_sdk:
                command_env["AGNI_VEYL_RUNTIME_SDK"] = str(runtime_sdk)
            if target_sdk:
                command_env["AGNI_TARGET_SDK"] = str(target_sdk)
            if target and runtime_sdk:
                command_env["AGNI_TARGET"] = str(target)
            if runner:
                command_env["AGNI_RUNNER"] = str(runner)
            entry["environment_changes"] = {key: command_env.get(key) for key in
                                            ("AGNI_BUILD_DIR", "AGNI_BIN", "PATH", "AGNI_VEYL_SDK",
                                             "AGNI_VEYL_RUNTIME_SDK", "AGNI_TARGET_SDK", "AGNI_TARGET", "AGNI_RUNNER")
                                            if key in ("AGNI_BUILD_DIR", "AGNI_BIN", "PATH", "AGNI_VEYL_SDK") or key in command_env}
        record["commands"].append(entry)
        save()
        print("+", json.dumps(entry), flush=True)
        result = subprocess.run(argv, cwd=cwd, env=command_env)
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
    require(f"AGNI_SELECTED_LLD:INTERNAL={llvm}/bin/ld.lld" in cache_text.splitlines(),
            "configured linker differs from the selected LLVM release")
    config = (build / "generated/config.hpp").read_text(encoding="utf-8")
    for macro, path in (("STDLIB_DIR", agni / "stdlib"), ("CLANG_PATH", env["AGNI_CLANG"]),
                        ("LLVM_LIBRARY", llvm / "lib/libLLVM-23.so")):
        require(f'#define AGNI_{macro} R"({path})"' in config, f"unexpected {macro} in generated config")
    run(["cmake", "--build", build, "--parallel", args.jobs, "--target", "agni"])
    record["executables"] = files_identity(build, ["agni"])
    cache = ["--cache", args.vendor_cache.resolve()] if args.vendor_cache else ["--fetch"]
    run([sys.executable, "-I", "-B", agni / "scripts/stage_vendors.py", build, *cache])
    validate_veyl(
        run, agni, packages, work, cli, record,
        mode=mode, host_sdk=host_sdk, runtime_sdk=runtime_sdk,
        target=target, target_sdk=target_sdk, runner=runner,
        cycles=cycles, expected_schema=expected_schema,
    )
    for command in package_commands(packages, cli):
        run(command, packages)
        require(source_identity(packages, args.packages_sha) == record["inputs"]["packages"],
                "a package or lock changed during validation")
    run([cli, "check", "--manifest-path", packages / "packages" / SQL, "--locked", "--offline"], packages)
    check_targets = ("windows-x64", "linux-x64", "macos-arm64") if mode == "native-x64" else (
        "windows-x64", "linux-x64", "linux-arm64", "macos-arm64")
    for check_target in check_targets:
        for module in ("storage", "tasks"):
            src = packages / f"packages/seam/src/{module}.agni"
            run([cli, "check", src, "--target", check_target, "--test", "--no-daemon"])
    # std is compiled on demand. The version command exercises the real local driver
    # and vendored SQLite without starting a service or measuring a benchmark.
    source = agni / "benchmarks/sql/crux/main.agni"
    exe = work / "sql"
    source_plan = plan["benchmark_plan"](source, exe)
    run([cli, "build", source, "--source-plan", source_plan, "-o", exe,
         "--cache-root", work / "cache", "-j", args.jobs, "--no-daemon"])
    run([exe, "version"])
    require(files_identity(build, ["agni"]) == record["executables"], "agni executable changed")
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
    parser.add_argument("--mode", choices=("native-x64", "native-arm64", "split-sdk"), default="native-x64")
    parser.add_argument("--host-sdk", type=Path, help="host UIX generator SDK root (split-sdk mode)")
    parser.add_argument("--runtime-sdk", type=Path, help="target libveyl.so runtime SDK root (split-sdk mode)")
    parser.add_argument("--target", default="linux-arm64", help="target profile for split-sdk mode")
    parser.add_argument("--target-sdk", type=Path, help="target toolchain SDK root for cross-target validation")
    parser.add_argument("--runner", choices=("qemu-user",), help="explicit runner for foreign-target execution")
    parser.add_argument("--cycles", type=int, default=MIN_STABILITY_CYCLES, help="minimum mount/input/update/unmount cycles")
    parser.add_argument("--expected-schema", type=int, default=EXPECTED_UIX_SCHEMA, help="expected UIX SDK schema version")
    staging = parser.add_mutually_exclusive_group(required=True)
    staging.add_argument("--vendor-cache", type=Path)
    staging.add_argument("--fetch-vendors", action="store_true")
    try:
        validate(parser.parse_args())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()

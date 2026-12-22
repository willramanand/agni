"""Formatting and clang-tidy gate using the configured host compilation database."""
import argparse
from collections import defaultdict
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def cmake_cache(build):
    path=build/"CMakeCache.txt"
    if not path.exists(): return {}
    values={}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(("#","//")) and "=" in line:
            key,value=line.split("=",1); values[key.split(":",1)[0]]=value
    return values


def find_tool(name, override, cache):
    if override:
        path=Path(override).expanduser()
        if path.is_file(): return str(path.resolve())
        resolved=shutil.which(override)
        if resolved: return resolved
        raise RuntimeError(f"tool not found: {override}")
    candidates=[]
    configured=cache.get("AGNI_CLANG")
    if configured:
        directory=Path(configured).parent
        candidates.extend((directory/(name+".exe"), directory/(name+"-23"), directory/name))
    if os.name=="nt":
        candidates.append(Path(os.environ.get("ProgramFiles","C:/Program Files"))/"LLVM/bin"/(name+".exe"))
    else:
        candidates.append(ROOT/"build-linux-tools/root/usr/bin"/(name+"-23"))
    for candidate in candidates:
        if candidate.is_file(): return str(candidate)
    for candidate in (name+"-23",name):
        resolved=shutil.which(candidate)
        if resolved: return resolved
    raise RuntimeError(f"{name} is missing; install LLVM 23 tools or use scripts/setup-linux-quality.sh on Ubuntu")


BUILD_FIRST="run the build first (scripts/build.ps1 -SkipTests or scripts/build-linux.sh --skip-tests)"


def ensure_generated(build, config=None):
    """Check generated prerequisites and bootstrap missing build IDs for direct callers."""
    # Multi-config compilation databases have one command per source and
    # configuration. Each command searches a different generated directory.
    cache = cmake_cache(build)
    multi = cache.get("CMAKE_CONFIGURATION_TYPES")
    configs = multi.split(";") if multi else [cache.get("CMAKE_BUILD_TYPE", "")]
    if config:
        if config not in configs:
            raise RuntimeError(f"unknown configuration {config}; expected one of {configs}")
        configs = [config]
    headers = ["generated/config.hpp", "generated/natvis.inc", "generated/runtime_objects.inc"]
    for cfg in configs:
        headers.append((Path("generated") / (cfg if multi else "") / "build_id.hpp").as_posix())
        headers.append((Path("generated/formatter") / cfg / "agni_fmt.h").as_posix())
    missing=[name for name in headers if not (build/name).is_file()]
    if not missing: return headers
    # The embedded formatter needs its bootstrap tool and must be built for the
    # matching configuration. Never start a nested build for it from a quality target.
    if any(not name.endswith("/build_id.hpp") for name in missing):
        variant = ""
        if multi:
            variant = (f" --config {config}" if config else
                       " --config <config> for each configuration or select one with --config")
        raise RuntimeError(f"missing generated input(s): {', '.join(missing)}. "
                           f'Run cmake --build "{build}" --target quality-inputs{variant}')
    print(f"Generating {', '.join(missing)} in {build}",flush=True)
    cmake=shutil.which("cmake")
    result=subprocess.run([cmake,"--build",str(build),"--target",*missing],cwd=ROOT) if cmake else None
    still=[name for name in headers if not (build/name).is_file()]
    if result is None or result.returncode or still:
        raise RuntimeError(f"missing generated header {build/(still or missing)[0]}; {BUILD_FIRST}")
    return headers


def run(command, env=None):
    result=subprocess.run(command,cwd=ROOT,env=env)
    if result.returncode:
        raise RuntimeError(f"{Path(command[0]).name} failed (exit {result.returncode})")


def default_tidy_jobs():
    """AGNI_TIDY_JOBS, else half the logical CPUs (clang-tidy is one thread per file; the host is shared)."""
    configured=os.environ.get("AGNI_TIDY_JOBS")
    if configured:
        jobs=int(configured)
        if jobs<1: raise RuntimeError(f"AGNI_TIDY_JOBS={configured}: must be >= 1")
        return jobs
    return max(1,(os.cpu_count() or 2)//2)


def parse_shard(spec):
    """Parse an INDEX/TOTAL shard specification."""
    match = re.fullmatch(r"(-?[0-9]+)/(-?[0-9]+)", spec)
    if not match:
        raise ValueError(f"invalid --shard {spec!r}; expected INDEX/TOTAL")
    index, total = int(match.group(1)), int(match.group(2))
    if total < 1:
        raise ValueError(f"invalid --shard {spec!r}; TOTAL must be >= 1")
    if not 0 <= index < total:
        raise ValueError(f"invalid --shard {spec!r}; INDEX must satisfy 0 <= INDEX < TOTAL")
    return index, total


def shard_sources(sources, index, total):
    """Partition sources into `total` size-balanced shards via deterministic LPT bin-packing."""
    if total < 1:
        raise ValueError(f"invalid shard total {total}; must be >= 1")
    if not 0 <= index < total:
        raise ValueError(f"invalid shard index {index} for total {total}")
    sized = sorted(
        ((path.stat().st_size, path.as_posix(), path) for path in sources),
        key=lambda item: (-item[0], item[1]),
    )
    loads = [0] * total
    assigned = []
    for size, _, path in sized:
        target = loads.index(min(loads))
        loads[target] += size
        if target == index:
            assigned.append(path)
    return assigned


def tidy_files(command, sources, build, env, root=ROOT, jobs=1):
    """Runs clang-tidy (`command` + source + -p build) on every source, `jobs` at a time, then raises
    once naming every failing file, not just the first: one red file used to hide the rest.
    Largest sources start first (checker.cpp alone is ~1/3 of the serial time) so the pool drains
    evenly; each file's output is buffered and printed whole, in start order (T2, D-T2.1)."""
    import concurrent.futures
    ordered=sorted(sources,key=lambda path: -path.stat().st_size)  # stable: equal sizes keep their order
    def check(source):
        result=subprocess.run([*command,str(source),"-p",str(build),"--quiet"],cwd=root,env=env,
                              stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        return result.returncode,result.stdout.decode("utf-8",errors="replace")
    failed=[]
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1,jobs)) as pool:
        futures=[pool.submit(check,source) for source in ordered]
        for source,future in zip(ordered,futures):
            code,output=future.result()
            print(f"Checking {source.relative_to(root)}",flush=True)
            if output: sys.stdout.write(output if output.endswith("\n") else output+"\n")
            sys.stdout.flush()
            if code: failed.append(source.relative_to(root).as_posix())
    if failed:
        raise RuntimeError(f"clang-tidy failed in {len(failed)} file(s):\n"+"\n".join(f"  {name}" for name in failed))


SOURCE_EXTENSIONS = {".cpp", ".cc", ".cxx"}
HEADER_EXTENSIONS = {".h", ".hpp", ".hh", ".hxx"}
TEXT_EXTENSIONS = {".in", ".inc", ".def"}
TIDY_GLOBAL_INPUTS = {".clang-tidy", "STYLE_GUIDE.md", "cmake/HostToolchains.json", "CMakeLists.txt",
                      "scripts/check_cpp.py", "scripts/check-cpp.ps1", "scripts/check_host_standard.py"}

# Keep untracked build inputs in sync with the hook's enter_tree check. A new
# module or local policy must not change the checks for an existing commit.
CHECKED_PATHS = (
    "src", "tests", "include", "cmake", "runtime", "third_party", "tools", "stdlib",
    "scripts", ".githooks", "STYLE_GUIDE.md", "features.toml", "docs/manual",
    "docs/architecture/compiler-sources.csv", ".github/workflows", ":(glob)**/CMakeLists.txt",
    ":(glob)**/*.cmake", ":(glob)**/.clang-format", ":(glob)**/.clang-tidy",
)
NON_HOST_PREFIXES = (
    "tests/bind_c/",
    "tests/fuzz/bind_c/",
    "tests/ergonomics/",
    "tests/std_os/",
    "tests/vendor/",
)


DIRECT_ONLY_EXCLUDED_GLOBAL = {"scripts/check_cpp.py", "scripts/check-cpp.ps1"}


def global_tidy_input(name, direct_only=False):
    if direct_only and (name.startswith("cmake/tests/") or name in DIRECT_ONLY_EXCLUDED_GLOBAL):
        return False
    return (name in TIDY_GLOBAL_INPUTS or name.startswith("third_party/")
            or name.endswith(("/CMakeLists.txt", ".cmake", "/.clang-tidy")))


def inventory(root):
    files = sorted(
        path for directory in (root / "src", root / "tests")
        for path in directory.rglob("*")
        if path.is_file() and not path.relative_to(root).as_posix().startswith(NON_HOST_PREFIXES)
    )
    sources = [path for path in files if path.suffix.lower() in SOURCE_EXTENSIONS]
    if not sources:
        raise RuntimeError("no C++ sources discovered under src/ or tests/")
    headers = [path for path in files if path.suffix.lower() in HEADER_EXTENSIONS
               or path.name.endswith((".h.in", ".hpp.in"))]
    textual = [path for path in files if path.suffix.lower() in {".inc", ".def"}]
    return sources, headers, textual


def changed_paths(ref, root):
    base = subprocess.check_output(["git", "merge-base", ref, "HEAD"], cwd=root, text=True).strip()

    def paths(*args):
        data = subprocess.check_output(["git", *args], cwd=root, encoding="utf-8")
        return set(data.rstrip("\n").split("\0")) - {""}

    # Preserve both ends of moves. Include new generators and build inputs outside src/tests.
    return (paths("diff", "--name-only", "-z", "--no-renames", base, "--")
            | paths("ls-files", "-z", "--others", "--exclude-standard"))


# Outputs in the build directory use logical names across all configurations.
BUILD_HEADERS = {"build_id.hpp", "config.hpp", "natvis.inc", "runtime_objects.inc", "agni_fmt.h"}
TABLE_INPUTS = {
    "features.toml": ("src/language/feature_inventory.inc",),
    "scripts/gen_features.py": ("src/language/feature_inventory.inc",),
    "scripts/gen_diagnostic_index.py": ("src/diagnostic_chapters.inc",),
    "src/diagnostic_index.inc": ("src/diagnostic_chapters.inc",),
    "scripts/gen_nonprintable.py": ("src/doc/markdown/NonPrintable.inc",),
    "scripts/gen_arch_intrinsics.py": ("src/target/arch_intrinsics.inc",
                                       "src/target/arch_intrinsics_aarch64.inc"),
}


def affected_inputs(changed, root, build):
    inputs = {root / name for name in changed}
    generated = root / "generated"
    for name in changed:
        inputs.update(root / output for output in TABLE_INPUTS.get(name, ()))
        if name.startswith("docs/manual/"):
            inputs.add(root / "src/diagnostic_chapters.inc")
        if name.startswith(("tools/fmt/", "stdlib/")):
            inputs.add(generated / "agni_fmt.h")
        if name.startswith("runtime/"):
            inputs.add(generated / ("natvis.inc" if name.endswith(".natvis") else "runtime_objects.inc"))
        if name == "src/config.hpp.in":
            inputs.add(generated / "config.hpp")
    if build is not None:
        manifest = build / "generated/identity-inputs.txt"
        if not manifest.is_file():
            return None
        identity_inputs = manifest.read_text(encoding="utf-8").splitlines()
        if not identity_inputs:
            return None
        if changed.intersection(identity_inputs):
            inputs.add(generated / "build_id.hpp")
    return inputs


INCLUDE = re.compile(r'^[ \t]*#[ \t]*include\b[ \t]*(?:"([^"\n]+)"|<([^>\n]+)>)?', re.M)


def include_graph(sources, root):
    """Follow reachable includes, including conditional branches and textual data.
    Quoted lookup starts beside the including file, then uses the project include roots.
    Never treat stand-alone C test fixtures as translation units."""
    consumers = defaultdict(set)
    project_names = {path.name for directory in (root / "src", root / "tests", root / "include")
                     for path in directory.rglob("*") if path.is_file()}
    pending = list(sources)
    visited = set()
    while pending:
        path = pending.pop()
        if path in visited:
            continue
        visited.add(path)
        text = path.read_text(encoding="utf-8-sig").replace("\\\n", "")
        if re.search(r"\*/[ \t]*#[ \t]*include|^[ \t]*#[ \t]*/\*", text, re.M):
            # Comments can appear in place of directive whitespace. Avoid
            # stripping arbitrary blocks inside raw strings or literals.
            return None
        for quoted, angled in INCLUDE.findall(text):
            name = quoted or angled
            if not name:  # macro include or another expression we cannot resolve
                return None
            roots = [root / "src", root / "include"]
            if quoted:
                roots.insert(0, path.parent)
            for directory in roots:
                candidate = Path(os.path.abspath(directory / name))
                if not candidate.is_relative_to(root):
                    continue
                if candidate.is_file():
                    consumers[candidate].add(path)
                    pending.append(candidate)
                    break
                template = candidate.with_name(candidate.name + ".in")
                if template.is_file():
                    consumers[template].add(path)
                    pending.append(template)
                    break
            else:
                if name in BUILD_HEADERS:
                    consumers[root / "generated" / name].add(path)
                elif Path(name).name in project_names:
                    # The spelling also exists in the project under an unknown include root.
                    return None
    return consumers


def changed_scope(sources, ref, root=ROOT, build=None, direct_only=False):
    """Return the changed implementations and transitive consumers (or only direct source
    changes when direct_only is True), preserving input order."""
    if not sources:
        raise RuntimeError("no C++ sources available for scope selection")

    def full(reason):
        print(f"clang-tidy scope: all {len(sources)} sources ({reason} since {ref})")
        return sources

    changed = changed_paths(ref, root)
    if any(global_tidy_input(name, direct_only=direct_only) for name in changed):
        return full("global tidy input changed")
    if direct_only:
        direct = {root / name for name in changed if (root / name).suffix.lower() in SOURCE_EXTENSIONS}
        picked = [path for path in sources if path in direct]
        print(f"clang-tidy scope: {len(picked)} of {len(sources)} sources (direct changes since {ref})")
        return picked
    for name in changed:
        path = root / name
        if (path.suffix.lower() in SOURCE_EXTENSIONS | HEADER_EXTENSIONS | TEXT_EXTENSIONS
                and not path.is_file()):
            return full(f"removed or moved input {name}")
    dirty = affected_inputs(changed, root, build)
    if dirty is None:
        return full("missing or empty identity manifest")
    if dirty:
        consumers = include_graph(sources, root)
        if consumers is None:
            return full("incomplete include graph")
        pending = list(dirty)
        while pending:
            for path in consumers[pending.pop()] - dirty:
                dirty.add(path)
                pending.append(path)
    picked = [path for path in sources if path in dirty]
    print(f"clang-tidy scope: {len(picked)} of {len(sources)} sources (changed since {ref})")
    return picked


@contextmanager
def compile_database(build, cache, config):
    """Isolate the requested Ninja Multi-Config commands; keep repeated target builds."""
    path = build / "compile_commands.json"
    if not path.is_file():
        raise RuntimeError(f"missing {path}; {BUILD_FIRST}")
    commands = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(commands, list) or not commands or any(
        not isinstance(row, dict) or not row.get("file") or not row.get("directory")
        or not (row.get("command") or row.get("arguments")) for row in commands
    ):
        raise RuntimeError(f"empty or malformed compilation database: {path}")
    if config and cache.get("CMAKE_CONFIGURATION_TYPES"):
        # CMake writes .../CMakeFiles/<target>.dir/<config>/... for Ninja Multi-Config.
        marker = f".dir/{config}/"
        selected = [row for row in commands if marker in row.get("output", "").replace("\\", "/")]
        if not selected:
            raise RuntimeError(f"no compile commands for {config} in {path}")
        with tempfile.TemporaryDirectory(prefix="agni-tidy-") as directory:
            database = Path(directory)
            (database / path.name).write_text(json.dumps(selected), encoding="utf-8")
            yield database, selected
    else:
        yield build, commands


def registered_sources(sources, commands, report, root=ROOT):
    """Check every discovered host implementation before narrowing by Git range."""
    entries = defaultdict(int)
    for row in commands:
        path = Path(row["directory"], row["file"]).resolve()
        if path.suffix.lower() in SOURCE_EXTENSIONS and (
            path.is_relative_to(root / "src") or path.is_relative_to(root / "tests")
        ):
            entries[path] += 1
    if not sources or not entries:
        raise RuntimeError("no C++ sources registered under src/ or tests/")
    if len({path.resolve() for path in sources}) != len(sources):
        raise RuntimeError("duplicate source identities in C++ inventory")
    missing = set(sources) - entries.keys()
    stale = entries.keys() - set(sources)
    # This helper is compiled by test_vendor_aws_lc_upstream.py with its own
    # defines. Its guarded defaults deliberately support clang-tidy's fallback.
    standalone = missing & {root / "tests/vendor/aws_lc_test_data.cc"}
    platform = missing & {root / "src/WindowsSdk.cpp"} if os.name != "nt" else set()
    missing -= standalone | platform
    report["compile_commands"] = {path.relative_to(root).as_posix(): count
                                  for path, count in sorted(entries.items())}
    for key, paths in (("standalone", standalone), ("platform_excluded", platform),
                       ("missing_commands", missing), ("stale_commands", stale)):
        report[key] = sorted(path.relative_to(root).as_posix() for path in paths)
        if paths:
            print(f"clang-tidy {key}: {', '.join(report[key])}", flush=True)
    print(f"clang-tidy registration: {len(entries)} sources, {sum(entries.values())} compile commands")
    if missing or stale:
        raise RuntimeError("source inventory differs from compile commands; reconfigure with BUILD_TESTING=ON")
    return [path for path in sources if path not in platform]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir",type=Path,default=ROOT/("build" if os.name=="nt" else "build-linux"))
    parser.add_argument("--config", help="select one configured build variant for clang-tidy")
    parser.add_argument("--coverage-report", type=Path, help="write JSON inventory, selection and outcome")
    parser.add_argument("--fix-format",action="store_true",help="format project C++ files before checking")
    parser.add_argument("--require-committed",action="store_true",help="pre-push mode: check the exact committed source")
    selection=parser.add_mutually_exclusive_group()
    selection.add_argument("--format-only",action="store_true")
    selection.add_argument("--tidy-only",action="store_true")
    parser.add_argument("--changed-since",metavar="REF",help="step mode: clang-tidy only sources changed since the merge base "
                        "with REF, plus sources that include a changed header (format still checks every file; .githooks/pre-push passes the pushed range's base)")
    parser.add_argument("--direct-only",action="store_true",help="with --changed-since: clang-tidy only directly changed C++ source files, skipping transitive header fan-out")
    parser.add_argument("--clang-format")
    parser.add_argument("--clang-tidy")
    parser.add_argument("--jobs",type=int,help="clang-tidy processes at once (default $AGNI_TIDY_JOBS, else half the CPUs)")
    parser.add_argument("--shard",metavar="INDEX/TOTAL",help="check only one deterministic size-balanced shard of selected clang-tidy sources")
    args=parser.parse_args()
    if args.jobs is not None and args.jobs<1: parser.error("--jobs must be >= 1")
    if args.shard is not None:
        try: parse_shard(args.shard)
        except ValueError as error: parser.error(str(error))
    if args.require_committed and args.fix_format:
        parser.error("--fix-format cannot be combined with --require-committed")
    if args.require_committed:
        result=subprocess.run(["git","diff","--quiet","HEAD","--",*CHECKED_PATHS],cwd=ROOT)
        if result.returncode:
            raise RuntimeError("commit or stash C++/quality configuration changes before pushing; the gate must check the committed source")
        untracked=subprocess.check_output(["git","ls-files","--others","--exclude-standard","--",*CHECKED_PATHS],cwd=ROOT,text=True)
        if untracked.strip(): raise RuntimeError("untracked source or quality inputs must be committed before pushing")
    report = {"passed": False, "config": args.config, "changed_since": args.changed_since}
    start = time.monotonic()
    try:
        check(args, report)
        report["passed"] = True
    finally:
        report["seconds"] = round(time.monotonic() - start, 3)
        if args.coverage_report:
            args.coverage_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


def check(args, report):
    build=args.build_dir.resolve(); cache=cmake_cache(build)
    sources, headers, textual = inventory(ROOT)

    def names(paths):
        return [path.relative_to(ROOT).as_posix() for path in paths]

    report.update(sources=names(sources), headers=names(headers), textual_inputs=names(textual))
    print(f"C++ inventory: {len(sources)} sources, {len(headers)} headers/templates, "
          f"{len(textual)} textual inputs", flush=True)
    if not args.tidy_only:
        formatter=find_tool("clang-format",args.clang_format,cache)
        report["formatter"] = formatter
        run([formatter,"--version"])
        targets = [path.relative_to(ROOT).as_posix() for path in sources + headers]
        batch_size = 150
        if args.fix_format:
            for offset in range(0, len(targets), batch_size):
                run([formatter, "-i", "--style=file", *targets[offset:offset + batch_size]])
        for offset in range(0, len(targets), batch_size):
            run([formatter, "--dry-run", "--Werror", "--style=file", *targets[offset:offset + batch_size]])
    if not args.format_only:
        if not (build/"compile_commands.json").is_file():
            raise RuntimeError(f"missing {build/'compile_commands.json'}; {BUILD_FIRST}")
        report["generated_inputs"] = ensure_generated(build, args.config)
        tidy=find_tool("clang-tidy",args.clang_tidy,cache)
        report["tidy"] = tidy
        run([tidy,"--version"])
        env=dict(os.environ)
        if os.name=="nt" and cache.get("AGNI_HOST_INCLUDE"):
            env["INCLUDE"]=cache["AGNI_HOST_INCLUDE"]
        jobs=args.jobs or default_tidy_jobs()
        print(f"clang-tidy jobs: {jobs}",flush=True)
        with compile_database(build, cache, args.config) as (database, commands):
            active = registered_sources(sources, commands, report, root=ROOT)
            selected = (changed_scope(active, args.changed_since, root=ROOT, build=build, direct_only=args.direct_only)
                        if args.changed_since else active)
            if args.shard is not None:
                idx, total = parse_shard(args.shard)
                pre_shard_count = len(selected)
                selected = shard_sources(selected, idx, total)
                report["shard"] = {"index": idx, "total": total}
                print(f"clang-tidy shard {idx}/{total}: {len(selected)} of {pre_shard_count} sources", flush=True)
            report["tidy_selected"] = names(selected)
            print(f"clang-tidy selected: {len(selected)} of {len(active)} sources", flush=True)
            tidy_files([tidy], selected, database, env, root=ROOT, jobs=jobs)
    if args.format_only: print("C++ formatting checks passed.")
    elif args.tidy_only: print("clang-tidy checks passed.")
    else: print("C++ formatting and clang-tidy checks passed.")


if __name__=="__main__":
    try: main()
    except (OSError,RuntimeError,ValueError,subprocess.CalledProcessError) as error:
        print(error,file=sys.stderr); sys.exit(1)

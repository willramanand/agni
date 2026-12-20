"""Run the additional Google style gate on complete migrated host C++ directories."""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tests"))
import check_cpp  # noqa: E402
import cpp_source  # noqa: E402

PILOTS = ("src/base", "tests/base", "src/platform", "tests/platform", "src/driver",
          "src/integrations/veyl", "src/package", "tests/package", "tests/driver", "src/cli", "tests/cli",
          "src/syntax", "tests/syntax",
          "src/backend/llvm", "tests/backend/llvm", "src/backend/x64", "tests/backend/x64",
          "src/link", "tests/link", "src/partition", "tests/partition",
          "src/daemon", "tests/daemon", "src/cache", "tests/cache",
          "src/doc", "src/protocol", "tests/protocol",
          "src/lsp",
          "src/format")
PROFILE = ROOT / "scripts/cpp-style.yaml"
VERSIONS = set(json.loads((ROOT / "cmake/HostToolchains.json").read_text(encoding="utf-8"))["versions"])
CHECKS = {
    "readability-identifier-naming", "google-explicit-constructor", "google-build-using-namespace",
    "google-readability-casting", "misc-include-cleaner",
    "custom-agni-class-field", "custom-agni-struct-field", "custom-agni-function",
}
FORMAT = ("BasedOnStyle: Google", "Language: Cpp", "IndentWidth: 2",
          "ColumnLimit: 80", "UseTab: Never", "LineEnding: LF")


def run(command, *, cwd=ROOT, data=None):
    result = subprocess.run(command, cwd=cwd, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode:
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        raise RuntimeError(f"{command[0]} exited {result.returncode}\n{output}")
    return result.stdout


def require_version(text, expected):
    if expected not in VERSIONS or not re.search(rf"\bversion {re.escape(expected)}(?:\s|$)", text):
        raise RuntimeError(f"expected a pinned LLVM release ({expected}), got {text.strip()}")


class Tools:
    def __init__(self, build):
        self.cache = check_cpp.cmake_cache(build)
        self.version = self.cache.get("AGNI_LLVM_VERSION")
        self.cxx = self.cache.get("CMAKE_CXX_COMPILER")
        if not self.cxx or not self.version:
            raise RuntimeError(f"configure a C++ build first: {build}")
        if os.name == "nt" and self.cache.get("AGNI_HOST_INCLUDE"):
            os.environ["INCLUDE"] = self.cache["AGNI_HOST_INCLUDE"]
        self.formatter = check_cpp.find_tool("clang-format", None, self.cache)
        self.tidy = check_cpp.find_tool("clang-tidy", None, self.cache)
        for program in (self.cxx, self.formatter, self.tidy):
            require_version(run([program, "--version"]).decode(), self.version)
            print(f"{program} ({self.version})", flush=True)
        # LLVM 23 verifies built-in names before registering query-based checks.
        # Validate the custom module separately using the actual enabled list.
        run([self.tidy, f"--config-file={PROFILE}", "--verify-config"])
        enabled = set(run([*self.tidy_command(), "--list-checks"]).decode().split())
        if CHECKS - enabled:
            raise RuntimeError(f"missing checks: {sorted(CHECKS - enabled)}")

    def tidy_command(self, source=None):
        checks = "custom-*"
        if source is not None and source.is_relative_to(ROOT / "src/package"):
            # Concurrent package requests may have different fetch policies.
            checks += ",cppcoreguidelines-avoid-non-const-global-variables"
        return [self.tidy, f"--config-file={PROFILE}", "--experimental-custom-checks", f"--checks={checks}"]


def validate_paths(files, root):
    guards = set()
    for path in files:
        name = path.relative_to(root).as_posix()
        if not re.fullmatch(r"(?:[a-z][a-z0-9_]*/)+[a-z][a-z0-9_]*\.(?:h|cc)", name) or (
            name.startswith("tests/") and name.endswith(".cc") and not name.endswith("_test.cc")
        ):
            raise RuntimeError(f"invalid migrated C++ path: {name}")
        text = path.read_text(encoding="utf-8")
        if path.suffix == ".h":
            guard = "AGNI_" + re.sub(r"[/.]", "_", name.upper()) + "_"
            lines = [line for line in text.splitlines() if line.strip() and not line.startswith("//")]
            if (guard in guards or lines[:2] != [f"#ifndef {guard}", f"#define {guard}"]
                    or lines[-1] != f"#endif  // {guard}"):
                raise RuntimeError(f"{name}: expected unique include guard {guard}")
            guards.add(guard)

    owners = {}
    for header in (path for path in files if path.suffix == ".h"):
        owner = header.with_suffix(".cc")
        if owner not in files and header.is_relative_to(root / "src"):
            relative = header.relative_to(root / "src")
            owner = root / "tests" / relative.with_name(header.stem + "_test.cc")
        if owner not in files:
            owners[header] = None
            continue
        # A matching include in a disabled branch would leave header
        # diagnostics invisible to tidy. Require it before any directive.
        text = owner.read_text(encoding="utf-8")
        match = check_cpp.INCLUDE.match(cpp_source.without_comments(text).lstrip())
        if not match or not match[1] or header not in (owner.parent / match[1], root / "src" / match[1]):
            raise RuntimeError(f"{owner}: first include must be the matching header")
        owners[header] = owner
    return owners


def check_format(tools, path):
    command = [tools.formatter, "--style={" + ", ".join(FORMAT) + "}", f"--assume-filename={path}"]
    source = path.read_bytes()
    for token in cpp_source.LEXEME.finditer(source.decode("utf-8")):
        if re.match(r"/[/*]\s*clang-format\s+off\b", token[0]):
            raise RuntimeError(f"{path}: clang-format off is not permitted in migrated files")
    formatted = run(command, data=source)
    if source != formatted or run(command, data=formatted) != formatted:
        raise RuntimeError(f"{path}: expected stable Google format with LF line endings")


def arguments(row):
    if "arguments" in row:
        return row["arguments"]
    if os.name != "nt":
        return shlex.split(row["command"])
    # Ninja emits Windows command lines with backslashes and quoted paths.
    import ctypes
    split = ctypes.windll.shell32.CommandLineToArgvW
    split.restype = ctypes.POINTER(ctypes.c_wchar_p)
    count = ctypes.c_int()
    argv = split(row["command"], ctypes.byref(count))
    if not argv:
        raise ctypes.WinError()
    try:
        return argv[:count.value]
    finally:
        ctypes.windll.kernel32.LocalFree(argv)


def header_flags(header, row):
    args = iter(arguments(row)[1:])
    flags = []
    for arg in args:
        if arg == "-o":
            next(args, None)
        elif arg.startswith(("-include", "/FI", "-FI")):
            raise RuntimeError(f"{header}: forced includes can hide missing prerequisites")
        elif arg != "-c" and Path(arg) != Path(row["file"]):
            flags.append(arg)
    return flags


def check_header(tools, header, row):
    """Compile the header alone with its owner's definitions, include paths and language options."""
    flags = header_flags(header, row)
    run([tools.cxx, *flags, "-fsyntax-only", "-x", "c++", str(header)], cwd=row["directory"])


def standalone_configurations(owners, commands):
    """Follow all local includes, even conditional ones. Fail closed on unknown edges."""
    headers = [path for path, owner in owners.items() if owner is None]
    if not headers:
        return {}
    rows = {}
    for row in commands:
        source = Path(row["directory"], row["file"]).resolve()
        if source.suffix in {".cc", ".cpp"} and source.is_file() and any(
                source.is_relative_to(ROOT / name) for name in ("src", "tests")):
            rows.setdefault(source, []).append(row)
    consumers = check_cpp.include_graph(rows, ROOT)
    if consumers is None:
        raise RuntimeError("unresolved includes while finding standalone header consumers")
    result = {}
    for header in headers:
        configs = {}
        pending = [header]
        seen = set()
        while pending:
            path = pending.pop()
            if path in seen:
                continue
            seen.add(path)
            pending.extend(consumers.get(path, ()))
            for row in rows.get(path, ()):
                key = (row["directory"], tuple(header_flags(header, row)))
                configs.setdefault(key, row)
        if not configs:
            raise RuntimeError(f"{header}: no compiled consumer")
        result[header] = configs
    return result


def check_standalone(tools, header, configs):
    # A real translation unit forces the include to be active even when
    # every normal consumer hides it under a preprocessor condition.
    with tempfile.TemporaryDirectory(prefix="agni-header-") as directory:
        probe = Path(directory) / "probe.cc"
        # The generated probe deliberately has no uses beyond this include.
        probe.write_bytes(f'#include "{header.as_posix()}"  // IWYU pragma: keep\n'.encode())
        for (cwd, flags), row in configs.items():
            check_header(tools, header, row)
            run([*tools.tidy_command(header), str(probe), "--", *flags], cwd=cwd)


def check(args, report):
    build = args.build_dir.resolve()
    tools = Tools(build)
    if (args.config and not tools.cache.get("CMAKE_CONFIGURATION_TYPES")
            and args.config != tools.cache.get("CMAKE_BUILD_TYPE")):
        raise RuntimeError(f"configuration {args.config} does not match {build}")
    report.update(version=tools.version, checks=sorted(CHECKS))
    import check_host_standard

    host_modules = tuple(ROOT / module for module in check_host_standard.MODULES)
    files = []
    for name in PILOTS:
        directory = ROOT / name
        # Do not filter by an allowlist of valid C++ suffixes before checking
        # paths. Otherwise a new .c++ or .h++ could bypass the entire pilot.
        # Hand off subtrees owned by the Agni 1.1 host-standard profile.
        group = sorted(path for path in directory.rglob("*") if path.is_file()
                       and path != directory / ".clang-format"
                       and not any(path.is_relative_to(module) for module in host_modules)
                       and path.suffix not in {".md", ".inc", ".def", ".in"})
        if not group:
            raise RuntimeError(f"no migrated C++ files in {directory}")
        if tuple((directory / ".clang-format").read_text(encoding="utf-8").splitlines()) != FORMAT:
            raise RuntimeError(f"unexpected formatting policy in {directory}")
        files.extend(group)
    owners = validate_paths(files, ROOT)
    report["files"] = [path.relative_to(ROOT).as_posix() for path in files]
    for path in files:
        check_format(tools, path)
    with check_cpp.compile_database(build, tools.cache, args.config) as (database, commands):
        configurations = standalone_configurations(owners, commands)
        report["standalone"] = {path.relative_to(ROOT).as_posix(): len(configs)
                                for path, configs in configurations.items()}
        for path in files:
            if path in configurations:
                check_standalone(tools, path, configurations[path])
                continue
            owner = owners.get(path, path)
            rows = [row for row in commands if Path(row["directory"], row["file"]).resolve() == owner]
            if not rows:
                raise RuntimeError(f"missing owning compile command for {path}")
            print(f"Checking {path.relative_to(ROOT)} with {len(rows)} compile commands", flush=True)
            if path.suffix == ".h":
                for row in rows:
                    check_header(tools, path, row)
            else:
                run([*tools.tidy_command(path), str(path), "-p", str(database)])
    print(f"Google style checks passed on {len(files)} files.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--config")
    parser.add_argument("--coverage-report", type=Path)
    args = parser.parse_args()
    report = {"passed": False}
    try:
        check(args, report)
        report["passed"] = True
    finally:
        if args.coverage_report:
            args.coverage_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError) as error:
        sys.exit(str(error))

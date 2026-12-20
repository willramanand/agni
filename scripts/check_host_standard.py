"""Validate the migrated Agni host subtree against its own target commands."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import check_cpp
import check_cpp_style as style

STANDARD = ROOT / "tests/host"
FILES = {"HostProfileTests.cpp": "cpp_test", "CallingConventionTests.cpp": "cpp_test",
         "ParseCountTests.cpp": "cpp_test", "JsonEscapeTests.cpp": "cpp_test"}
MODULES = {
    "src/abi": {"CallingConvention.cpp": "cpp_source", "CallingConvention.hpp": "cpp_header"},
    "src/support/count": {"ParseCount.cpp": "cpp_source", "ParseCount.hpp": "cpp_header"},
    "src/support/json_escape": {"JsonEscape.cpp": "cpp_source", "JsonEscape.hpp": "cpp_header"},
}
NAMES = {
    "cpp_header": r"[A-Z][A-Za-z0-9]*\.hpp",
    "cpp_source": r"[A-Z][A-Za-z0-9]*\.cpp",
    "cpp_test": r"[A-Z][A-Za-z0-9]*Tests\.cpp",
    "c_header": r"[A-Z][A-Za-z0-9]*\.h",
    "c_source": r"[A-Z][A-Za-z0-9]*\.c",
}
POLICY = {
    ".clang-format": "60143400c78283613d9037587fb85c97d9298cd76d52c387cfde519d2f256e7f",
    ".clang-tidy": "030bc35a60e325e9bcd2ef60ab0b506d4ed4a4d744bf2571182287e834ef96e9",
    "STYLE_GUIDE.md": "945aa091f63a5ca93dc210ad8614cba42b5c698ed8b5ebecf51fec4e078e1275",
}
REQUIRED = {"-std=c++23", "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra", "-Wconversion",
            "-Wshadow", "-Wswitch-enum", "-Werror"}
RULES = {"readability-identifier-naming", "readability-inconsistent-declaration-parameter-name",
         "modernize-use-trailing-return-type", "bugprone-unsafe-functions",
         "bugprone-unused-return-value", "bugprone-unchecked-optional-access",
         "bugprone-signed-bitwise", "readability-braces-around-statements",
         "google-explicit-constructor", "modernize-avoid-c-style-cast",
         "bugprone-assert-side-effect"}


def inventory(folder, roles):
    configs = POLICY.keys() if folder == STANDARD else {".clang-format"}
    names = {p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file()} - configs
    if not names or names != roles.keys():
        raise RuntimeError(f"missing or unclassified host inputs: {sorted(names ^ roles.keys())}")
    if len(set(map(str.casefold, names))) != len(names):
        raise RuntimeError("case-insensitive collision in host inventory")
    for name, role in roles.items():
        if role not in NAMES or not re.fullmatch(NAMES[role], Path(name).name):
            raise RuntimeError(f"{name}: invalid {role} filename")
    return sorted(folder / name for name in names)


def validate_flags(args):
    missing = REQUIRED - set(args)
    if missing:
        raise RuntimeError(f"missing required host flags: {sorted(missing)}")
    for arg in args:
        if (arg in {"-w", "-fexceptions", "-frtti", "-fcxx-exceptions"}
                or arg.startswith(("-Wno-", "-include", "/FI", "-FI"))
                or (arg.startswith("-std=") and arg != "-std=c++23")):
            raise RuntimeError(f"conflicting host flag: {arg}")


def tools(cache):
    version = cache["AGNI_LLVM_VERSION"]
    if os.name == "nt":
        os.environ["INCLUDE"] = cache["AGNI_HOST_INCLUDE"]
        os.environ["LIB"] = cache["AGNI_HOST_LIB"]
    compiler = Path(cache["CMAKE_CXX_COMPILER"])
    directory = Path(cache["AGNI_CLANG"]).parent
    if not compiler.is_absolute() or not directory.is_absolute():
        raise RuntimeError("configured compiler and Clang paths must be absolute")
    paths = {"compiler": compiler}
    for tool in ("clang-format", "clang-tidy"):
        suffixes = (".exe",) if os.name == "nt" else ("-" + version.split(".")[0], "")
        path = next((directory / (tool + end) for end in suffixes if (directory / (tool + end)).is_file()), None)
        if path is None:
            raise RuntimeError(f"missing {tool} beside configured Clang in {directory}")
        paths[tool] = path
    for path in paths.values():
        style.require_version(style.run([path, "--version"]).decode(), version)
    return paths


def format_twice(tool, name, source):
    command = [tool, "--style=file", "--fallback-style=none", f"--assume-filename={name}"]
    formatted = style.run(command, data=source)
    if style.run(command, data=formatted) != formatted:
        raise RuntimeError(f"{name}: formatting is not stable")
    return formatted


def commands_for(path, commands):
    rows = [row for row in commands if Path(row["directory"], row["file"]).resolve() == path]
    if not rows:
        raise RuntimeError(f"missing host command: {path}")
    return rows


def check_pragma(source):
    text = style.cpp_source.without_comments(source).strip()
    once = r"(?m)^[ \t]*#[ \t]*pragma[ \t]+once[ \t]*$"
    if not re.match(once, text) or len(re.findall(once, text)) != 1:
        raise RuntimeError("expected one leading #pragma once")
    first = text.split("\n", 1)[-1].lstrip()
    if re.match(r"#\s*ifndef\s+(\w+)\s*\n\s*#\s*define\s+\1\b", first):
        raise RuntimeError("duplicate header protection")


def check_header(programs, path, rows):
    check_pragma(path.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(prefix="agni-header-") as temporary:
        probe = Path(temporary) / "Include.cpp"
        probe.write_text(f'#include "{path.as_posix()}"\n' * 2, encoding="utf-8")
        for row in rows:
            flags = style.header_flags(path, row)
            style.run([programs["compiler"], *flags, "-fsyntax-only", probe], cwd=row["directory"])


def check(build, config, report):
    files = inventory(STANDARD, FILES)
    for folder, roles in MODULES.items():
        directory = ROOT / folder
        if (directory / ".clang-format").read_bytes() != (STANDARD / ".clang-format").read_bytes():
            raise RuntimeError(f"{folder}: unexpected formatter policy")
        files.extend(inventory(directory, roles))
    for name, digest in POLICY.items():
        if hashlib.sha256((STANDARD / name).read_bytes()).hexdigest() != digest:
            raise RuntimeError(f"{name}: changed frozen host standard")
    cache = check_cpp.cmake_cache(build)
    if not cache.get("CMAKE_CONFIGURATION_TYPES") and config != cache["CMAKE_BUILD_TYPE"]:
        raise RuntimeError(f"wrong host configuration: {config}")
    programs = tools(cache)
    tidy = [programs["clang-tidy"], f"--config-file={STANDARD / '.clang-tidy'}"]
    style.run([*tidy, "--verify-config"])
    enabled = set(style.run([*tidy, "--list-checks"]).decode().splitlines()[1:])
    enabled = {key.strip() for key in enabled if key.strip()}
    if RULES - enabled:
        raise RuntimeError(f"missing host diagnostics: {sorted(RULES - enabled)}")
    report.update(version=cache["AGNI_LLVM_VERSION"], tools={k: str(p) for k, p in programs.items()},
                  config=config, checks=sorted(enabled), units=[])
    with check_cpp.compile_database(build, cache, config) as (database, commands):
        for path in files:
            unit = path.with_suffix(".cpp") if path.suffix == ".hpp" else path
            rows = commands_for(unit, commands)
            for row in rows:
                args = style.arguments(row)
                if Path(args[0]).resolve() != programs["compiler"].resolve():
                    raise RuntimeError(f"{path}: host compiler mismatch")
                validate_flags(args)
            source = path.read_bytes()
            for token in style.cpp_source.LEXEME.finditer(source.decode("utf-8")):
                if re.match(r"/[/*]\s*clang-format\s+off\b", token[0]):
                    raise RuntimeError(f"{path}: disabled host formatting")
            if format_twice(programs["clang-format"], path, source) != source:
                raise RuntimeError(f"{path}: expected the Agni 1.1 layout")
            if path != unit:
                check_header(programs, path, rows)
                first = style.cpp_source.without_comments(unit.read_text(encoding="utf-8")).lstrip()
                if not first.startswith(f'#include "{path.relative_to(ROOT / "src").as_posix()}"'):
                    raise RuntimeError(f"{unit}: expected the matching header first")
            else:
                style.run([*tidy, "-p", database, path])
            report["units"].append({"file": path.relative_to(ROOT).as_posix(), "commands": len(rows)})
    print(f"Agni 1.1 host profile: {len(files)} files, {len(enabled)} checks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--config", required=True)
    parser.add_argument("--report", required=True, type=Path)
    args = parser.parse_args()
    report = {"passed": False}
    try:
        check(args.build_dir.resolve(), args.config, report)
        report["passed"] = True
    finally:
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

"""Static check guarding against raw native tool/LLVM lookups outside the provider layer."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

ALLOWED_PREFIXES = (
    "src/toolchain/",
    "src/platform/",
)
ALLOWED_FILES = {
    "src/NativeTools.hpp",
    "src/WindowsSdk.cpp",
}

ENV_VARS = (
    "AGNI_CLANG",
    "AGNI_LLD",
    "AGNI_LLVM_LIBRARY",
    "AGNI_LIBCLANG",
    "AGNI_LLVM_AR",
)

RAW_ENV_PATTERN = re.compile(
    r'(?:TryEnvironmentValue|std::getenv|getenv|GetEnvironmentVariable[AW]?|_dupenv_s|_wgetenv)\s*\(\s*[LR]?"('
    + "|".join(ENV_VARS)
    + r')"'
)

HARDCODED_LLVM_PATTERN = re.compile(
    r'(?:/usr/lib/llvm(?:-?\d+)?|Program Files\\\\LLVM|Program Files\\LLVM|Program Files/LLVM)'
)

SOURCE_EXTS = {".h", ".hpp", ".hh", ".c", ".cc", ".cpp", ".cxx", ".inc"}

# Pre-existing legacy lookups awaiting Phase 02 Wave 2 migration.
# Any NEW lookup (even in the same file) fails this check.
LEGACY_BASELINE: dict[tuple[str, str], int] = {
    ("src/ffi/bind_c/Libclang.cpp", 'raw-env:AGNI_LIBCLANG'): 1,
}


@dataclass(frozen=True)
class Violation:
    rel_path: str
    line: int
    kind: str
    snippet: str


def is_allowed(rel_path: str) -> bool:
    if rel_path in ALLOWED_FILES:
        return True
    return any(rel_path.startswith(prefix) for prefix in ALLOWED_PREFIXES)


def strip_line_comment(line: str) -> str:
    in_str = False
    escaped = False
    i = 0
    while i < len(line):
        ch = line[i]
        if in_str:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            i += 1
            continue
        if ch == "/" and i + 1 < len(line) and line[i + 1] == "/":
            return line[:i]
        i += 1
    return line


def scan_repo(root: Path) -> list[Violation]:
    src_dir = root / "src"
    if not src_dir.is_dir():
        return []
    violations: list[Violation] = []
    for path in sorted(src_dir.rglob("*")):
        if not path.is_file() or path.suffix.lower() not in SOURCE_EXTS:
            continue
        rel = path.relative_to(root).as_posix()
        if is_allowed(rel):
            continue
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        in_block_comment = False
        for lineno, raw_line in enumerate(text.splitlines(), start=1):
            line = raw_line
            if in_block_comment:
                end = line.find("*/")
                if end == -1:
                    continue
                line = line[end + 2 :]
                in_block_comment = False
            while "/*" in line:
                start = line.find("/*")
                end = line.find("*/", start + 2)
                if end == -1:
                    line = line[:start]
                    in_block_comment = True
                    break
                line = line[:start] + " " + line[end + 2 :]
            code = strip_line_comment(line)
            for match in RAW_ENV_PATTERN.finditer(code):
                violations.append(Violation(rel, lineno, f"raw-env:{match.group(1)}", raw_line.strip()))
            for match in HARDCODED_LLVM_PATTERN.finditer(code):
                violations.append(Violation(rel, lineno, f"hardcoded-llvm:{match.group(0)}", raw_line.strip()))
    return violations


def filter_baseline(violations: list[Violation], use_baseline: bool) -> list[Violation]:
    if not use_baseline:
        return violations
    remaining = dict(LEGACY_BASELINE)
    unexpected: list[Violation] = []
    for v in violations:
        key = (v.rel_path, v.kind)
        if remaining.get(key, 0) > 0:
            remaining[key] -= 1
            continue
        unexpected.append(v)
    return unexpected


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT, help="Repository root to scan")
    parser.add_argument(
        "--no-baseline",
        action="store_true",
        help="Report pre-existing legacy baseline entries as violations too",
    )
    args = parser.parse_args(argv)

    violations = scan_repo(args.root.resolve())
    unexpected = filter_baseline(violations, use_baseline=not args.no_baseline)
    if unexpected:
        for v in unexpected:
            print(f"{v.rel_path}:{v.line}: [{v.kind}] {v.snippet}", file=sys.stderr)
        print(
            f"check_native_tool_lookups: {len(unexpected)} disallowed native tool lookup(s) found "
            "(route through src/toolchain/ instead)",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

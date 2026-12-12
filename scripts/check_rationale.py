"""Resolve decision references in repository sources and public docs.

The default check needs only the source tree. --verify-history also reads
the pinned Git blobs, for reviewers with a full clone of the repository.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

LEDGER = "docs/ledger.md"
TOKEN = r"D(?:[1-9][0-9]*|-[A-Z]+(?:(?:[0-9]+[a-z]?)?[.-])?[0-9]+)"
ROW = re.compile(
    rf"\| \[({TOKEN})\]\(https://github\.com/willramanand/crux/blob/"
    r"([a-f0-9]{40})/(docs/[\w./-]+\.md|src/[\w./-]+\.[ch]pp)#L([1-9][0-9]*)\)"
    r"(?: \((interface|layout|entries|methods)\))? \| (.+) \|"
)
# Independent teams reused these identifiers. Keep both records for each.
SHARED = {f"D{i}": ("interface", "layout") for i in range(700, 710)}
SHARED["D-C293"] = ("entries", "methods")
TOPICS = {"interface": "interface-syntax-revert", "layout": "layout-control",
          "entries": "r5-alloc-collections", "methods": "collections-r5c"}
ID = re.compile(rf"(?<!LD-)(?<!U\+)(?<!\\u\{{)\b({TOKEN})\b"
                rf"(?:\s*(?:[-–—]|\.\.)\s*({TOKEN}|[1-9][0-9]*)\b)?")
JSON_PROSE = re.compile(r'"(?:_?comment|source|method|what|reason|description)"\s*:\s*"((?:[^"\\]|\\.)*)"')
SOURCES = {
    ".c", ".cc", ".cpp", ".cx", ".h", ".hpp", ".inc", ".def", ".rs", ".go",
    ".cmake", ".py", ".ps1", ".sh", ".toml", ".js", ".ts", ".mjs", ".md",
    ".json", ".scm", ".natvis",
}


def sources(root):
    # Locally authored recipes are separate from imported dependency sources.
    for pattern in ("*/MANIFEST", "*/recipe.toml", "*/bind.toml"):
        for path in (root / "third_party" / "vendor").glob(pattern):
            yield path.relative_to(root).as_posix()
    for directory, subdirs, files in os.walk(root):
        relative = Path(directory).relative_to(root)
        subdirs[:] = [
            name for name in subdirs
            if name not in ("node_modules", "third_party", "target", "__pycache__")
            and not name.startswith(("build", "."))
            and (relative / name).as_posix() not in ("docs/archive", "editors/zed/grammars")
        ]
        for name in files:
            if Path(name).suffix in SOURCES or name == "CMakeLists.txt":
                path = relative / name
                rel = path.as_posix()
                if name.endswith(".json") and rel.startswith(("tests/vectors/", "tests/fixtures/")):
                    continue
                # The self-test deliberately embeds unresolved references and fixture data.
                if rel not in (LEDGER, "tests/test_rationale.py"):
                    yield rel


def references(path, line):
    if path.endswith(".json"):
        line = " ".join(JSON_PROSE.findall(line))
    for match in ID.finditer(line):
        token, end = match.groups()
        if len(token) == 2:
            # Design sections and Knuth's division steps reuse the short names.
            if token[1] <= "7" and (re.match(r"\.\d", line[match.end():]) or
                                    path.startswith("docs/architecture/language-")):
                continue
            if token[1] <= "8" and path in ("stdlib/std/math/big/uint.cx",
                                           "docs/architecture/std-math-big.md"):
                continue
            if (path == "tests/interop_twins/test_c_structs.py" and
                    line.lstrip().startswith(f'("{token}", "struct",')):
                continue
        # Decimal formatting precision in a literal, e.g. {count:D5}.
        if line[:match.start()].endswith(":") and line[match.end():].startswith(("}", "'", '"')):
            continue
        yield token
        if end:
            # Fail malformed or huge spans without constructing an unbounded range.
            start = re.search(r"[0-9]+$", token)
            prefix = token[:start.start()]
            if end.startswith(prefix):
                end = end[len(prefix):]
            if (not end.isdecimal() or len(end) > 9 or len(start.group()) > 9
                    or not 0 <= int(end) - int(start.group()) <= 1024):
                yield match.group()
                continue
            for number in range(int(start.group()) + 1, int(end) + 1):
                yield f"{prefix}{number}"


def index(root, errors, verify):
    keys = set()
    blobs = {}
    for number, line in enumerate((root / LEDGER).read_text(encoding="utf8").splitlines(), 1):
        if not line.startswith("|") or line in ("| Record | Decision and rationale |", "| --- | --- |"):
            continue
        location = f"{LEDGER}:{number}"
        row = ROW.fullmatch(line)
        if not row:
            errors.append(f"{location}: expected a decision, pinned source line and rationale")
            continue
        token, sha, path, source, topic, note = row.groups()
        if (token, topic) in keys or topic not in SHARED.get(token, (None,)):
            errors.append(f"{location}: duplicate or incorrectly qualified {token}")
        if topic:
            record = TOPICS[topic]
            if path != f"docs/architecture/{record}.md":
                errors.append(f"{location}: wrong {topic} record for {token}")
        keys.add((token, topic))
        if len(note.split()) < 4:
            errors.append(f"{location}: missing rationale for {token}")
        if verify:
            blob = f"{sha}:{path}"
            if blob not in blobs:
                blobs[blob] = subprocess.check_output(
                    ["git", "-C", str(root), "show", blob], encoding="utf8"
                ).splitlines()
            lines = blobs[blob]
            i = int(source) - 1
            if i >= len(lines) or not re.search(rf"\b{re.escape(token)}\b", lines[i]):
                errors.append(f"{location}: {path}:{source} does not cite {token}")
    ids = {token for token, _ in keys}
    for token in SHARED.keys() & ids:
        if not all((token, topic) in keys for topic in SHARED[token]):
            errors.append(f"{LEDGER}: {token} needs both {' and '.join(SHARED[token])} decisions")
    if not ids:
        errors.append(f"{LEDGER}: empty decision index")
    return ids


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, nargs="?", default=Path(__file__).resolve().parents[1])
    parser.add_argument("--verify-history", action="store_true")
    args = parser.parse_args()
    errors = []
    known = index(args.root, errors, args.verify_history)
    cited = set()
    for path in sources(args.root):
        text = (args.root / path).read_text(encoding="utf8", errors="replace")
        for number, line in enumerate(text.splitlines(), 1):
            if "D" not in line:
                continue
            for token in references(path, line):
                cited.add(token)
                if token not in known:
                    errors.append(f"{path}:{number}: unresolved decision {token}")
    for error in sorted(errors):
        print(error)
    print(f"check_rationale: {len(cited)} cited, {len(known)} indexed, {len(errors)} errors")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())

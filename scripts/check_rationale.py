"""Resolve decision references in repository sources and public docs.

The default check needs only the source tree. --verify-history also reads
the pinned Git blobs, for reviewers with a full clone of the repository.
"""

import argparse
import io
import os
from pathlib import Path
import re
import subprocess
import sys
import tokenize

LEDGER = "docs/ledger.md"
HISTORY = "docs/history.md"
DOCUMENT = re.compile(r"(?<![\w./-])((?:[\w.-]+/)*[\w][\w.-]*\.md)\b(?:#([\w-]+))?")
HISTORICAL_LINK = re.compile(
    r"\[[^]]+\]\(https://github\.com/willramanand/(?:agni|crux)/blob/"
    r"([0-9a-f]{40})/(docs/[\w./-]+\.md)#L([1-9][0-9]*)\)"
)
TOKEN = r"D(?:[1-9][0-9]*|-[A-Z]+(?:(?:[0-9]+[a-z]?)?[.-])?[0-9]+)"
PIN_PATH = r"(?:[\w-][\w.-]*/)*[\w-][\w.-]*"
ROW = re.compile(
    rf"\| \[({TOKEN})\]\(https://github\.com/willramanand/(?:agni|crux)/blob/"
    r"([a-f0-9]{40})/"
    rf"(docs/{PIN_PATH}\.md|src/{PIN_PATH}\.(?:cpp|hpp|cc|h))#L([1-9][0-9]*)\)"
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
    ".c", ".cc", ".cpp", ".agni", ".cx", ".h", ".hpp", ".inc", ".def", ".rs", ".go",
    ".cmake", ".py", ".ps1", ".sh", ".toml", ".js", ".ts", ".mjs", ".md",
    ".json", ".scm", ".natvis",
}
EXCLUDED_DIRS = {
    "docs/archive", "editors/zed/grammars",
    # Local site builds duplicate or transform authored documentation.
    "registry/web/dist", "site/dist", "site/src/generated",
}


def sources(root):
    # Locally authored recipes are separate from imported dependency sources.
    for pattern in ("*/MANIFEST", "*/recipe.toml", "*/bind.toml"):
        for path in (root / "third_party" / "vendor").glob(pattern):
            yield path.relative_to(root).as_posix()
    for directory, subdirs, files in os.walk(root):
        relative = Path(directory).relative_to(root)
        # Names like src/target are compiler modules, not build output.
        compiler = relative.parts[:1] in (("src",), ("runtime",))
        subdirs[:] = [
            name for name in subdirs
            if name not in ("node_modules", "third_party", "__pycache__")
            and not name.startswith(".")
            and (compiler or (name != "target" and not name.startswith("build")))
            and (relative / name).as_posix() not in EXCLUDED_DIRS
        ]
        for name in files:
            if Path(name).suffix in SOURCES or name == "CMakeLists.txt":
                path = relative / name
                rel = path.as_posix()
                if name.endswith(".json") and rel.startswith(("tests/vectors/", "tests/fixtures/")):
                    continue
                # The self-test deliberately embeds unresolved references and fixture data,
                # and CHANGELOG.md is auto-generated from commit subjects by release_plan.py.
                if rel not in (LEDGER, "CHANGELOG.md", "tests/integration/test_docs_and_tooling.py"):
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
            if token[1] <= "8" and path in ("stdlib/std/math/big/uint.agni",
                                           "stdlib/std/math/big/uint.cx",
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


def historical_sources(root, errors, verify):
    """Archive headings are also the keys used by source comments."""
    path = root / HISTORY
    keys = set()
    if not path.is_file():
        return keys
    lines = path.read_text(encoding="utf8").splitlines()
    for i, line in enumerate(lines):
        if not line.startswith("## "):
            continue
        key = line[3:]
        location = f"{HISTORY}:{i + 1}"
        link = HISTORICAL_LINK.fullmatch(lines[i + 2]) if i + 2 < len(lines) else None
        if not link or Path(link[2]).stem.lower() != key or key in keys:
            errors.append(f"{location}: expected a unique historical record and matching pinned link")
            continue
        keys.add(key)
        if verify:
            sha, source, number = link.groups()
            contents = subprocess.check_output(
                ["git", "-C", str(root), "show", f"{sha}:{source}"], encoding="utf8"
            ).splitlines()
            if int(number) > len(contents) or not contents[int(number) - 1].startswith("# "):
                errors.append(f"{location}: expected the title of {source} at line {number}")
    return keys


def python_comments(text):
    # Distinguish comments and docstrings from fixture data in ordinary strings.
    start = True
    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        if token.type == tokenize.COMMENT or (start and token.type == tokenize.STRING):
            if ".md" in token.string:
                yield from enumerate(token.string.splitlines(), token.start[0])
        if token.type not in (tokenize.NL, tokenize.NEWLINE, tokenize.COMMENT):
            start = token.type == tokenize.INDENT


def document_references(path, text):
    """Find prose paths outside fixture strings, code fences and external URLs."""
    if path.startswith("docs/architecture/lang-review/"):
        # Dated reports quote removed names as evidence. Their links are still checked by doc-links.
        return
    in_block = False
    lines = python_comments(text) if path.endswith(".py") else enumerate(text.splitlines(), 1)
    for number, line in lines:
        stripped = line.lstrip()
        if path.endswith(".md"):
            if stripped.startswith(("```", "~~~")):
                in_block = not in_block
            if in_block:
                continue
        elif path.endswith(".json"):
            line = " ".join(JSON_PROSE.findall(line))
        elif path.endswith((".toml", ".sh", ".cmake", ".ps1", "CMakeLists.txt", "MANIFEST")):
            if stripped.startswith("<#"):
                in_block = True
            if stripped.startswith("#>"):
                in_block = False
            if not in_block and not stripped.startswith("#"):
                continue
        elif not path.endswith(".py"):
            if not in_block and not (stripped.startswith(("<!--", ";")) or "//" in line or "/*" in line):
                continue
            if "/*" in line or "*/" in line:
                in_block = line.rfind("/*") > line.rfind("*/")
        if ".md" not in line:
            continue
        line = re.sub(r"(?:https?://|agni-packages[:/])\S+", "", line).replace("\\", "/")
        for match in DOCUMENT.finditer(line):
            target, anchor = match.groups()
            if path == "scripts/nightly.ps1" and Path(target).name in ("summary.md", "latest.md"):
                continue  # Outputs written by the nightly job.
            if Path(target).name.startswith("NN-"):
                continue
            if target == "docs/migration/AGENT-BRIEF.md" and path in (
                "docs/architecture/language-simplification-design.md",
                "docs/architecture/language-simplification-roadmap.md",
            ):
                continue  # Named deliverable of L11.3.
            yield number, target, anchor


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, nargs="?", default=Path(__file__).resolve().parents[1])
    parser.add_argument("--verify-history", action="store_true")
    args = parser.parse_args()
    errors = []
    known = index(args.root, errors, args.verify_history)
    historical = historical_sources(args.root, errors, args.verify_history)
    paths = set(sources(args.root))
    if not any(path.startswith("src/") for path in paths):
        errors.append("no sources found in src")
    documents = {p for p in paths if p.endswith(".md")} | {LEDGER, "CHANGELOG.md"}
    names = {Path(p).name for p in documents if p.startswith("docs/") or "/" not in p}
    cited = set()
    for path in paths:
        text = (args.root / path).read_text(encoding="utf8", errors="replace")
        if ".md" in text:
            for number, target, anchor in document_references(path, text):
                relative = os.path.normpath(Path(path).parent / target).replace("\\", "/")
                if target not in names and target not in documents and relative not in documents:
                    errors.append(f"{path}:{number}: unresolved document {target}")
                elif Path(target).name == "history.md" and anchor and anchor not in historical:
                    errors.append(f"{path}:{number}: unknown historical source {anchor}")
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

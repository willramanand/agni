"""Compare authored first-party Agni code with a selected Git revision.

The compiler owns typed rules. This offline check looks at source contracts and
review candidates, including inactive platforms. All findings remain in JSON.
"""
from __future__ import annotations

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import asdict, dataclass
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys
import tarfile
import tomllib

BLOCKING = {"missing_public_documentation", "missing_unsafe_justification",
            "unexplained_empty_error_arm"}
TOKEN = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\\n])*\x27', re.S)
DECL = re.compile(
    r"(?m)^[ \t]*(?:(?P<pub>pub)\s+|pub\(pkg\)\s+)?"
    r"(?:(?:unsafe|async|inline|linear|ref|c|mut|move|(?:extern|export)\s+C|const(?=\s+fn\b))\s+)*"
    r"(?P<kind>fn|struct|interface|enum|union|const|type|global|static|distinct)\s+"
    r"(?P<name>[A-Za-z_]\w*(?:(?:::|\.)\w+)*)")
SAFETY = re.compile(
    r"///\s*SAFETY\((?:M[1-7]|owner|immutable|sync|handle|confined|carried|ffi|init|pun|raw-rw|parts|alloc)\):\s*\S")
INTEGER = r"(?:[iu](?:8|16|32|64|128|size))"
BRANCH = re.compile(r"\b(?:if|match|while|for|loop|catch)\b|[{}]|&&|\|\|")
NAMES = {
    "fn": r"[a-z][a-z0-9_]*", "global": r"[a-z][a-z0-9_]*",
    "const": r"[A-Z][A-Z0-9_]*", "static": r"[A-Z][A-Z0-9_]*",
}
TYPE_NAME = r"[A-Z][A-Za-z0-9]*"


@dataclass(frozen=True)
class Finding:
    rule: str
    file: str
    line: int
    owner: str
    detail: str

    def identity(self):
        return (self.rule, self.file, self.owner, self.detail)


def git(root, *args):
    return subprocess.check_output(["git", "-C", str(root), *args])


def snapshot(root, scope, revision):
    if revision:
        sha = git(root, "rev-parse", "--verify", "--end-of-options",
                  revision + "^{commit}").decode().strip()
        data = git(root, "archive", "--format=tar", sha, "--", scope)
        with tarfile.open(fileobj=io.BytesIO(data)) as archive:
            return {f.name: archive.extractfile(f).read() for f in archive
                    if f.isfile() and relevant(f.name)}
    paths = git(root, "ls-files", "-z", "--", scope).decode().split("\0")
    return {name: (root / name).read_bytes() for name in paths if relevant(name)}


def relevant(path):
    return path.endswith((".agni", "/agni-lint.toml"))


def authored(snapshot):
    generated = set()
    for file, data in snapshot.items():
        if file.endswith("/agni-lint.toml"):
            for item in tomllib.loads(data.decode()).get("generated", []):
                generated.add(str(PurePosixPath(file).parent / item))
    if generated - snapshot.keys():
        raise ValueError(f"missing generated sources: {sorted(generated - snapshot.keys())}")
    return sorted(p for p in snapshot if p.endswith(".agni") and p not in generated)


def mask(match):
    # Keep character offsets, line numbers and statement boundaries intact.
    return re.sub(r"[^\n]", " ", match[0])


def preceding(lines, index, attributes):
    # An annotation may span several lines. Only the comments before it
    # document the declaration, never comments inside the annotation value.
    while index:
        if index - 1 in attributes:
            index = attributes[index - 1]
        elif lines[index - 1].lstrip().startswith("@"):
            index -= 1
        else:
            break
    start = index
    while start and lines[start - 1].lstrip().startswith("//"):
        start -= 1
    return lines[start:index]


def shape(body):
    """Approximate nesting and decisions for review, never for a semantic rejection."""
    nesting = peak = complexity = 0
    for token in BRANCH.finditer(body):
        word = token[0]
        if word == "{":
            nesting += 1
            peak = max(peak, nesting)
        elif word == "}":
            nesting = max(0, nesting - 1)
        else:
            complexity += 1 if word in {"&&", "||"} else 1 + nesting
    return peak, complexity


def arity(params):
    depth = 0
    count = 0
    for ch in params:
        if ch == ")" and depth == 0:
            break
        if ch in "(<[":
            depth += 1
        elif ch in ")>]":
            depth = max(depth - 1, 0)
        elif ch == ":" and not depth:
            count += 1
    return count


def inspect_file(name, text, findings, bodies, stats):
    code = TOKEN.sub(mask, text)
    lines = text.split("\n")
    offsets = [m.start() for m in re.finditer("\n", code)]
    number = lambda pos: bisect_right(offsets, pos) + 1
    stats["lines"] += len(lines)
    if len(lines) > 800:
        findings.append(Finding("file_length", name, 1, "<module>", str(len(lines))))
    stack = []
    close = {}
    top = set()
    for brace in re.finditer("[{}]", code):
        if brace[0] == "{":
            if not stack:
                top.add(brace.start())
            stack.append(brace.start())
        elif stack:
            close[stack.pop()] = brace.start()
    blocks = sorted(top)
    attributes = {}
    for start in blocks:
        if start in close:
            first = number(start) - 1
            if lines[first].lstrip().startswith("@"):
                attributes[number(close[start]) - 1] = first
    decls = list(DECL.finditer(code))
    owners = {}
    families = defaultdict(list)
    functions = {}
    for d in decls:
        # Only module declarations. A local const or a nested callback is not a public API.
        pos = d.start()
        n = bisect_right(blocks, pos)
        if n and close.get(blocks[n - 1], 0) > pos:
            continue
        line = number(pos)
        kind = d["kind"]
        title = d["name"].rstrip(":")
        method_end = d.end()
        if kind == "fn" and code[method_end:method_end + 1] == "<":
            depth = 0
            for offset in range(method_end, len(code)):
                if code[offset] == "<":
                    depth += 1
                elif code[offset] == ">":
                    depth -= 1
                    if not depth:
                        suffix = re.match(r"(?:(?:::|\.)\w+)+", code[offset + 1:offset + 512])
                        if suffix:
                            title += suffix[0]
                            method_end = offset + 1 + suffix.end()
                        break
                elif code[offset] == "{":
                    break
        short = title.split(".")[-1].split("::")[-1]
        owner = kind + " " + title
        def note(rule, detail):
            findings.append(Finding(rule, name, line, owner, detail))
        if d["pub"] and kind == "fn" and (short.startswith("_") or "internal" in PurePosixPath(name).parts):
            note("unnecessary_public_visibility", "review the public boundary of this internal operation")
        if d["pub"]:
            stats["public_declarations"] += 1
            doc = preceding(lines, line - 1, attributes)
            if not any(re.match(r"^\s*///\s*\S", row) for row in doc):
                note("missing_public_documentation", "document the owning declaration")
            if not re.fullmatch(NAMES.get(kind, TYPE_NAME), short):
                note("inconsistent_api_naming", short)
            if kind == "const" and "_" in title and re.match(
                    r"\s*:\s*" + INTEGER + r"\s*=", code[d.end():d.end() + 128]):
                families[title.split("_")[0]].append((line, title))
        if kind != "fn" or n == len(blocks):
            continue
        start = blocks[n]
        if start not in close or re.search(r";(?![^\[\];]*\])", code[method_end:start]):
            continue
        end = close[start]
        owners[start] = (end, owner)
        body = code[start+1:end]
        header = code[method_end:start]
        params = header.partition("(")[2]
        count = arity(re.sub(r"::", ".", params))
        if re.match(r"\s*(&(?:mut\s+)?)?self\b", params):
            count -= 1
        if count > 5:
            note("parameter_count", str(count))
        if d["pub"] and re.search(r"\b(?:backend|kind|mode|state|tag|status|format)\s*:\s*"
                                   + INTEGER + r"\b", params):
            note("raw_integer_discriminant", "review numeric domain and unknown values")
        length = number(end) - line + 1
        if length > 60:
            note("function_length", str(length))
        depth, complexity = shape(body)
        if depth > 3:
            note("nesting", str(depth))
        if complexity > 15:
            note("complexity", str(complexity))
        stats["functions"] += 1
        functions[title] = (line, re.sub(r"\s+", "", header))
        if length >= 8:
            # Preserve identifiers, strings and operators. Whitespace and comments alone
            # must not turn two different literal values into a duplicate.
            raw = text[start+1:end]
            parts = []
            last = 0
            for tok in TOKEN.finditer(raw):
                parts.extend(raw[last:tok.start()].split())
                if not tok[0].startswith("/"):
                    parts.append(tok[0])
                last = tok.end()
            parts.extend(raw[last:].split())
            norm = " ".join(parts)
            if len(norm) >= 180:
                bodies[hashlib.sha256(norm.encode()).hexdigest()].append((name, line, owner))
    for family in families.values():
        if len(family) >= 3:
            line, title = family[0]
            findings.append(Finding("enum_like_constants", name, line, title,
                                    ", ".join(k for _, k in family)))
    for title, (line, signature) in functions.items():
        if title.endswith("_async") and title[:-6] in functions:
            if functions[title[:-6]][1] != signature:
                findings.append(Finding("inconsistent_sync_async_api", name, line, title,
                                        "compare arguments, errors and cancellation with " + title[:-6]))
    starts = sorted(owners)
    for match in re.finditer(r"\bunsafe\s*\{|\bimpl\s+unsafe\b|\berr\s*\(\s*_\s*\)\s*=>\s*\{\s*\}", code):
        line = number(match.start())
        n = bisect_right(starts, match.start())
        end, owner = owners[starts[n-1]] if n else (-1, "")
        if match.start() > end:
            owner = "<module>"
        remarks = preceding(lines, line - 1, attributes)
        if match[0].startswith("err"):
            arm = text[match.start():match.end()]
            if not remarks and "//" not in lines[line-1] and "/*" not in arm and "//" not in arm:
                findings.append(Finding("unexplained_empty_error_arm", name, line, owner,
                                        "explain why ignoring this error is safe"))
        else:
            stats["unsafe_sites"] += 1
            if not any(SAFETY.search(row) for row in remarks + [lines[line-1]]):
                findings.append(Finding("missing_unsafe_justification", name, line, owner,
                                        "document the invariant at this site"))


def inspect(data):
    files = authored(data)
    if not files:
        raise ValueError("empty authored source inventory")
    stats = Counter(files=len(files))
    findings = []
    bodies = defaultdict(list)
    for path in files:
        inspect_file(path, data[path].decode("utf-8-sig").replace("\r\n", "\n"),
                     findings, bodies, stats)
    for group in bodies.values():
        for name, line, owner in group[1:]:
            findings.append(Finding("duplicate_implementation", name, line, owner,
                                    f"compare with {group[0][0]}:{group[0][1]}"))
    return stats, findings


def regressions(current, baseline):
    remaining = Counter(f.identity() for f in baseline if f.rule in BLOCKING)
    for f in current:
        if f.rule in BLOCKING:
            if remaining[f.identity()]:
                remaining[f.identity()] -= 1
            else:
                yield f


MEASURED = {"function_length", "parameter_count", "nesting", "complexity", "file_length"}


def review_metrics(findings):
    """Keep the full inventory. Track frequency, worst case and total measured size."""
    metrics = Counter()
    for finding in findings:
        if finding.rule in BLOCKING:
            continue
        key = finding.rule
        metrics[key + ".count"] += 1
        if key in MEASURED:
            size = int(finding.detail)
            metrics[key + ".total"] += size
            metrics[key + ".peak"] = max(metrics[key + ".peak"], size)
    return dict(sorted(metrics.items()))


def exceeded(metrics, limits):
    if not isinstance(limits, dict) or not limits or any(
            type(n) is not int or n < 0 for n in limits.values()):
        raise ValueError("review limits must be a nonempty map of nonnegative integers")
    return {k: {"observed": n, "limit": limits.get(k, 0)}
            for k, n in metrics.items() if n > limits.get(k, 0)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--scope", choices=("stdlib", "packages"), required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--base", help="reject new contract gaps versus this Git commit")
    mode.add_argument("--enforce", action="store_true", help="reject every contract gap")
    parser.add_argument("--revision", help="inventory a Git snapshot instead of tracked working files")
    parser.add_argument("--json", type=Path, required=True)
    parser.add_argument("--limits", type=Path, help="reject growth beyond reviewed structural metrics")
    args = parser.parse_args()
    root = args.root.resolve()
    stats, current = inspect(snapshot(root, args.scope, args.revision))
    prior = inspect(snapshot(root, args.scope, args.base))[1] if args.base else []
    failures = list(regressions(current, prior)) if args.base or args.enforce else []
    counts = dict(sorted(Counter(f.rule for f in current).items()))
    metrics = review_metrics(current)
    growth = {}
    if args.limits:
        policy = json.loads(args.limits.read_text(encoding="utf8"))
        if policy["scope"] != args.scope:
            parser.error("review limits are for a different scope")
        growth = exceeded(metrics, policy["limits"])
    result = dict(scope=args.scope, base=args.base, statistics=dict(stats), counts=counts,
                  metrics=metrics, exceeded=growth,
                  findings=[asdict(f) for f in current], regressions=[asdict(f) for f in failures])
    args.json.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf8")
    print(args.scope, dict(stats), counts)
    for finding in failures[:40]:
        print(f"{finding.file}:{finding.line}: {finding.rule} in {finding.owner}")
    if args.enforce:
        print(f"{len(failures)} contract gaps")
    else:
        print(f"{len(failures)} new contract gaps" if args.base else "Inventory only")
    for name, values in growth.items():
        print(f"{name} grew to {values['observed']} (limit {values['limit']})")
    return int(bool(failures or growth))


if __name__ == "__main__":
    sys.exit(main())

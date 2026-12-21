"""Check IR builder escape hatches in src/lowering and src/ir against their per-file maxima.

  check_lowering_escapes.py [SRC_LOWERING] [--report]

Escapes (docs/history.md#typed-ir-builder):
  assume    Addr::assume(...): a pointer whose pointee the IR erases by design
  constant  .constant(...): constant text the builder cannot check
  raw       untyped emission: line( / instruction( / frame_line( / frame_slot( / frame_flag(
            calls and direct writes to the module text streams. Sealed at 0: the builder keeps
            these private, so this count only guards against a new public path.
  value     a hand-built Value: Value{type, text}, `Value name{type, text}`, or a braced
            {type, "%name"} argument. Its type is asserted, not produced by an instruction.

The maxima only ever go down; a kind missing from a file's entry is 0.
--report prints the counts without checking them.
"""
import argparse
import re
import sys
from pathlib import Path

PATTERNS = {
    "assume": re.compile(r"\bAddr\s*::\s*[aA]ssume\s*\("),
    "constant": re.compile(r"(?:\.|->)\s*[cC]onstant\s*\("),
    "raw": re.compile(r"\b(?:[lL]ine|[iI]nstruction|frame_line|frame_slot|frame_flag|FrameLine|FrameSlot|FrameFlag)\s*\(|"
                      r"\b(?:code|globals|declarations)_?\s*<<"),
    # Value{} (no value) has no comma and is not counted. A braced argument counts when its
    # second element is an SSA name literal and its first is not a string (a parameter pair).
    "value": re.compile(r"(?<!->\s)(?<!->)\bValue\s*(?:\w+\s*)?\{[^{};]*,|\(\s*\{\s*[^\"{}\s][^{};]*,\s*\"%"),
}

# Count both naming conventions together throughout the API migration.
# Per file: the most escapes of each kind allowed (`value` is 0 everywhere since fast-builds 9a).
MAXIMUM = {
    # Assume: an `&I` vtable pointer (R4d d1), the [N x ptr] table its {data, vtable} pair erases.
    "Abi.cpp": {"assume": 1},
    # Assume: an async poll's `self` pointer (R9 step 4) and its `Cx` pointer (L10.6b/L10.8).
    "Async.cpp": {"assume": 2},
    # Assume: referent() (dereference, borrowed match / if-let scrutinee) and agni_allocate result.
    "Expressions.cpp": {"assume": 2},
    # Assume: slice data in array_storage().
    "References.cpp": {"assume": 1},
    "FunctionState.cpp": {},
    # Assume: an Owner's payload in its drop helper.
    "DropHelpers.cpp": {"assume": 1},
    "Statements.cpp": {},
    "Types.cpp": {},
}
# The builder and the TextSink (which prints the IR) are the only places raw text is allowed.
IR_EXEMPT = {"ir/Builder.cpp", "ir/BuilderMemory.cpp", "ir/TextSink.cpp"}


LEXEME = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"(?P<delim>[^()\\\s]{0,16})\((?P<raw>.*?)\)(?P=delim)"|'
    r'"(?:\\.|[^"\\\n])*"|(?<!\w)\'(?:\\.|[^\'\\\n])*\'', re.S)


def strip_comments(text):
    # Comments separate tokens. Respect // inside strings and ignore call-like
    # literal text. Only the leading % of an SSA name matters for Value checks.
    def mask(match):
        if match[0].startswith("/"):
            return " "
        if match[0].startswith('"%') or (match["raw"] or "").startswith("%"):
            return '"%"'
        return '""'

    return LEXEME.sub(mask, text.replace("\\\n", ""))


def count(path):
    text = strip_comments(path.read_text(encoding="utf-8"))
    return {kind: len(pattern.findall(text)) for kind, pattern in PATTERNS.items()}


def check_directory(root, *, shared, report):
    failures = []
    seen = {}
    checked = 0
    for path in sorted(root.rglob("*")):
        if path.suffix.lower() not in (".cpp", ".cc") or not path.is_file():
            continue
        relative = path.relative_to(root)
        # A shared IR file must never borrow a lowering file's allowance.
        if shared:
            relative = Path("ir") / relative
        name = relative.as_posix()
        # Keep the original budget keys across suffix-only moves. A second
        # spelling must never acquire another copy of a budget or exemption.
        key = relative.with_suffix(".cpp").as_posix()
        if key in seen:
            failures.append(f"duplicate lowering implementation: {seen[key]} and {name}")
        seen[key] = name
        if shared and key in IR_EXEMPT:
            continue
        checked += 1
        counts = count(path)
        print(f"{name}: " + ", ".join(f"{kind} {n}" for kind, n in counts.items()))
        if report:
            continue
        limits = MAXIMUM.get(key)
        if limits is None:
            if any(counts.values()):
                failures.append(f"{name}: escapes in a file without a recorded maximum")
            continue
        for kind, n in counts.items():
            if n > limits.get(kind, 0):
                failures.append(f"{name}: {kind} {n} exceeds the maximum {limits.get(kind, 0)}")
    if not checked:
        area = "shared IR" if shared else "lowering"
        failures.append(f"no {area} implementations to check under {root}")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("lowering", nargs="?", default=str(Path(__file__).resolve().parent.parent / "src" / "lowering"))
    parser.add_argument("--report", action="store_true")
    args = parser.parse_args()
    root = Path(args.lowering).resolve()
    failures = check_directory(root, shared=False, report=args.report)
    if root.name == "lowering" and root.parent.name == "src":
        failures.extend(check_directory(root.parent / "ir", shared=True, report=args.report))
    for failure in failures:
        print("lowering-escapes: " + failure, file=sys.stderr)
    if failures:
        return 1
    print("lowering-escapes: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())

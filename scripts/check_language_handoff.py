"""Check the two language plans and the handoff from local copies, without Git or a build."""
import argparse
from collections import Counter
from graphlib import TopologicalSorter
from pathlib import Path
import re

DOCS = Path(__file__).resolve().parents[1] / "docs" / "architecture"
PHASE_SIZES = (22, 14, 10, 13, 12, 15, 13, 10)
OTHER_DEPS = {"—", "historical tag", "earlier inline stages", "loan and async test coverage", "sql-split"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def phases(text, heading):
    sections = {}
    for match in re.finditer(heading + r"Phase (\d+) — [^\n]+\n(.*?)(?=^#{1,3} |\Z)",
                             text, re.MULTILINE | re.DOTALL):
        number = int(match[1])
        require(number not in sections, f"duplicate phase {number}")
        sections[number] = match[2]
    require(list(sections) == list(range(len(PHASE_SIZES))), "expected phases 0 through 7 in order")
    return sections


def tasks(detail, packages):
    planned = {}
    deps = {}
    for phase, section in phases(detail, r"^## \d+\. ").items():
        table = section.split("| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |")
        require(len(table) == 2, f"phase {phase} needs one detailed task table")
        for line in table[1].strip().splitlines()[1:]:
            if not line.startswith("|"):
                continue
            cells = [part.strip() for part in line.strip("|").split("|")]
            require(len(cells) == 9, f"phase {phase} malformed row: {line}")
            key, goal, _, _, _, gate, prerequisites, _, _ = cells
            require(key and key not in planned, f"missing or duplicate task {key}")
            for field, value in [("goal", goal), ("gate", gate), ("dependencies", prerequisites)]:
                require(value and value.lower() not in {"tbd", "todo"} and
                        (field == "dependencies" or value != "—"), f"{key} missing {field}")
            planned[key] = (phase, bool(re.match(r"Done\b", goal)))
            deps[key] = set(prerequisites.split(", ")) - OTHER_DEPS
    for key, prerequisites in deps.items():
        for dependency in prerequisites:
            require(dependency in planned, f"{key} has unknown dependency {dependency}")
            require(planned[dependency][0] <= planned[key][0], f"{key} depends on a later phase")
            require(not planned[key][1] or planned[dependency][1],
                    f"{key} marked complete before {dependency}")
    list(TopologicalSorter(deps).static_order())

    master = {}
    section = re.search(r"^## L — [^\n]+\n(.*?)(?=^## |\Z)", packages, re.MULTILINE | re.DOTALL)
    require(section, "packages roadmap lacks the L section")
    for phase, body in phases(section[1], "^### ").items():
        for line in body.splitlines():
            if line.startswith("- ["):
                row = re.fullmatch(r"- \[([ x])\] (\S+) .+", line)
                require(row, f"malformed master checkbox: {line}")
                key = row[2]
                require(key not in master, f"duplicate master task {key}")
                master[key] = (phase, row[1] == "x")
    for key in sorted(planned.keys() | master.keys()):
        require(key in planned, f"{key} missing from detailed roadmap")
        require(key in master, f"{key} missing from master roadmap")
        require(planned[key] == master[key], f"{key} disagrees on phase or completion")
    counts = Counter(phase for phase, done in planned.values())
    for phase, size in enumerate(PHASE_SIZES):
        require(counts[phase] == size, f"phase {phase} has {counts[phase]} tasks, expected {size}")
    return planned


def checkpoint_progress(handoff):
    section = re.search(r"^## Current checkpoint[ \t]*\n(.*?)(?=^## |\Z)",
                        handoff, re.MULTILINE | re.DOTALL)
    require(section, "handoff missing Current checkpoint")
    # Allow line wraps, emphasis and either 'X of Y rows' or 'X/Y tasks'.
    ratio = re.compile(r"\b(\d+)[*`]*(?:\s+of\s+|\s*/\s*)[*`]*(\d+)[*`]*\s+(?:rows|tasks)\b", re.I)
    counts = list(ratio.finditer(handoff, section.start(1), section.end(1)))
    require(len(counts) == 1, "checkpoint needs one overall count of completed and total rows")
    return counts[0]


def check(detail, packages, ledger, handoff):
    planned = tasks(detail, packages)
    counts = checkpoint_progress(handoff)
    done = sum(complete for _, complete in planned.values())
    require((int(counts[1]), int(counts[2])) == (done, len(planned)),
            f"checkpoint reports {counts[0]}, expected {done} of {len(planned)} rows")
    for phase, body in phases(handoff, "^### ").items():
        for label in ("Start", "Goal", "Exit"):
            require(f"**{label}**" in body, f"phase {phase} missing {label}")
    expected = {f"LD-{i:03d}" for i in range(1, 42)}
    for name, document in [("ledger", ledger), ("handoff", handoff)]:
        ids = re.findall(r"^\| (LD-\d+) \|", document, re.MULTILINE)
        require(len(ids) == len(set(ids)), f"{name} has duplicate decisions")
        require(set(ids) == expected, f"{name} decision mismatch: {sorted(set(ids) ^ expected)}")
    for row in handoff.splitlines():
        if row.startswith("| LD-"):
            cells = [part.strip() for part in row.strip("|").split("|")]
            require(len(cells) == 3 and all(cells), f"incomplete decision mapping: {row}")
            key, scope, _ = cells
            if scope not in {"All", "Long term"}:
                for target in scope.split(", "):
                    require(target in planned, f"{key} points to unknown task {target}")
    return planned


def self_test(detail, packages, ledger, handoff):
    """Mutate the current texts in memory so the checks follow the real document layout."""
    row = next(line for line in detail.splitlines() if line.startswith("| L4.9 |"))
    parts = row.split("|")
    checkbox = next(line for line in packages.splitlines() if re.match(r"- \[.\] L4\.9 ", line))
    wrong = checkbox.replace("[x]", "[ ]") if "[x]" in checkbox else checkbox.replace("[ ]", "[x]")
    counts = checkpoint_progress(handoff)

    def stale_count(group):
        start, end = counts.span(group)
        return handoff[:start] + str(int(counts[group]) + 1) + handoff[end:]

    for label, texts in {
        "stale completion count": (detail, packages, ledger, stale_count(1)),
        "stale task total": (detail, packages, ledger, stale_count(2)),
        "missing row": (detail.replace(row, ""), packages, ledger, handoff),
        "duplicate row": (detail, packages.replace(checkbox, checkbox + "\n" + checkbox), ledger, handoff),
        "missing from both": (detail.replace(row, ""), packages.replace(checkbox, ""), ledger, handoff),
        "status drift": (detail, packages.replace(checkbox, wrong), ledger, handoff),
        "empty gate": (detail.replace(row, row.replace(parts[6], " ")), packages, ledger, handoff),
        "unknown dependency": (detail.replace(row, row.replace(parts[7], " L999 ")), packages, ledger, handoff),
        "phase goal": (detail, packages, ledger, handoff.replace("**Goal**", "", 1)),
        "missing decision": (detail, packages, ledger.replace("| LD-031 |", "| |"), handoff),
        "missing mapping": (detail, packages, ledger, handoff.replace("| LD-041 |", "| |")),
        "invalid target": (detail, packages, ledger, handoff.replace("| LD-041 | LC6 |", "| LD-041 | L999 |")),
    }.items():
        try:
            check(*texts)
        except ValueError:
            continue
        raise ValueError(f"self-test accepted {label}")
    print("handoff negative controls passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--packages-root", type=Path, required=True, help="clynx-packages checkout or archive")
    parser.add_argument("--self-test", action="store_true", help="also exercise the negative controls")
    args = parser.parse_args()
    try:
        files = [DOCS / "language-simplification-roadmap.md", args.packages_root / "ROADMAP.md",
                 DOCS / "language-decision-ledger.md", DOCS / "language-handoff.md"]
        texts = [path.read_text(encoding="utf-8") for path in files]
        planned = check(*texts)
        if args.self_test:
            self_test(*texts)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(f"{len(planned)} tasks agree across {len(PHASE_SIZES)} phases, "
          f"{sum(done for phase, done in planned.values())} complete, 41 decisions mapped")


if __name__ == "__main__":
    main()

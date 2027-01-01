"""Plan a release from reachable history. Only the workflow writes Git refs."""
from __future__ import annotations

import argparse
import html
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
REPO = "willramanand/agni"
PREFIX = "v"
SOURCE = ROOT / "CMakeLists.txt"
VERSION = re.compile(r"(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}")
CHANGELOG = ROOT / "CHANGELOG.md"


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=ROOT).decode("utf-8").strip()


def checked(value: str) -> str:
    if not VERSION.fullmatch(value):
        raise ValueError(f"Invalid stable version {value!r}")
    return value


def current_version() -> str:
    match = re.search(r"^project\(Agni VERSION (\S+) LANGUAGES CXX\)$",
                      SOURCE.read_text(encoding="utf-8"), re.M)
    if not match:
        raise ValueError("Agni version missing from CMakeLists.txt")
    return match[1]


def bump(version: str, agni: str | None) -> None:
    text = SOURCE.read_text(encoding="utf-8")
    old = f"project(Agni VERSION {current_version()} "
    SOURCE.write_text(text.replace(old, f"project(Agni VERSION {checked(version)} ", 1),
                      encoding="utf-8", newline="\n")


def next_version(current: str, subjects: list[str]) -> str:
    major, minor, patch = map(int, checked(current).split("."))
    breaking = any(re.match(r"^(?:[\w-]+(?:\([^)]*\))?!:|BREAKING CHANGE:)", s) for s in subjects)
    feature = any(re.match(r"^feat(?:\([^)]*\))?:", s) for s in subjects)
    if breaking and major:
        return f"{major + 1}.0.0"
    if breaking or feature:
        return f"{major}.{minor + 1}.0"
    return f"{major}.{minor}.{patch + 1}"


def changes(base: str) -> list[tuple[str, str]]:
    git("merge-base", "--is-ancestor", base, "HEAD")
    lines = git("log", "--no-merges", "--format=%H %s", f"{base}..HEAD")
    return [(line[:40], line[41:]) for line in lines.splitlines()
            if not line[41:].startswith("chore(release): ")]


def releasable(paths: list[str]) -> bool:
    return any(p.startswith(("src/", "stdlib/", "runtime/", "third_party/", "tools/", "scripts/toolchain/")) or
               (p.startswith("cmake/") and p.endswith(".cmake") and
                not p.startswith("cmake/tests/") and p != "cmake/Quality.cmake") or
               p in {"CMakeLists.txt", "cmake/PortableToolchains.json", "scripts/stage_install.py",
                     "scripts/package_release.py", "scripts/release_payload.py"} for p in paths)


def entry(version: str, commits: list[tuple[str, str]]) -> str:
    # Escape commit subjects before displaying them in GitHub Markdown.
    rows = []
    for sha, subject in commits:
        title = html.escape(" ".join(subject.split()), quote=False)
        title = re.sub(r"([\\*_\x60\[\]~])", r"\\\1", title).replace("@", "&#64;")
        rows.append(f"- {title} ([{sha[:9]}](https://github.com/{REPO}/commit/{sha}))")
    return f"## {version}\n\n" + "\n".join(rows) + "\n"


def notes(version: str) -> str:
    text = CHANGELOG.read_text(encoding="utf-8")
    heading = f"## {version}\n"
    if not text.startswith("# Changelog\n\n" + heading) or text.count("\n" + heading) != 1:
        raise ValueError("Expected one current changelog entry")
    return text.split(heading, 1)[1].split("\n## ", 1)[0].strip() + "\n"


def emit(version: str | None) -> None:
    rows = ["ship=" + ("true" if version else "false")]
    if version:
        checked(version)
        rows += ["version=" + version, "tag=" + PREFIX + version]
    print("\n".join(rows))
    if os.environ.get("GITHUB_OUTPUT"):
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as f:
            print("\n".join(rows), file=f)


def prepare(args: argparse.Namespace) -> None:
    current = checked(current_version())
    if args.notes:
        Path(args.notes).write_text(notes(current), encoding="utf-8", newline="\n")
        return
    if args.initial_base:
        if CHANGELOG.exists():
            raise ValueError("Initial changelog already exists")
        commits = changes(args.initial_base)
        if not commits:
            raise ValueError("No commits to document")
        CHANGELOG.write_text("# Changelog\n\n" + entry(current, commits), encoding="utf-8", newline="\n")
        emit(current)
        return
    notes(current)
    if args.verify:
        if checked(args.verify.removeprefix(PREFIX)) != current:
            raise ValueError("Tag or release version differs from the manifest")
        emit(current)
        return

    tag = PREFIX + current
    if not git("tag", "--list", tag):
        # An explicitly prepared version, or recovery after a failed build.
        emit(current)
        return
    base = "refs/tags/" + tag
    paths = git("diff", "--name-only", base, "HEAD").splitlines()
    if not releasable(paths):
        emit(None)
        return
    commits = changes(base)
    if not commits:
        raise ValueError("No non-release commits found for changed sources")
    records = [s for _, s in commits]
    if re.search(r"^BREAKING CHANGE:", git("log", "--format=%b", f"{base}..HEAD"), re.M):
        records.append("BREAKING CHANGE:")
    version = next_version(current, records)
    if git("tag", "--list", PREFIX + version):
        raise ValueError(f"Tag for {version} already exists")
    if git("status", "--porcelain", "--untracked-files=no"):
        raise ValueError("Cannot prepare a release with tracked local edits")
    bump(version, args.agni)
    if current_version() != version:
        raise ValueError("Version update failed")
    prior = CHANGELOG.read_text(encoding="utf-8").removeprefix("# Changelog\n\n")
    CHANGELOG.write_text("# Changelog\n\n" + entry(version, commits) + "\n" + prior,
                         encoding="utf-8", newline="\n")
    notes(version)
    emit(version)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--initial-base", help="One-time changelog baseline")
    action.add_argument("--verify", help="Check a release version or tag without writing")
    action.add_argument("--notes", help="Extract just the latest release notes")
    parser.add_argument("--agni", help="Agni executable for lock generation")
    prepare(parser.parse_args())

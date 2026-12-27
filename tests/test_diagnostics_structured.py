"""Replay the original A7 diagnostics through the public check and build commands."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS))  # The CTest runner uses isolated Python.
from host_timing import SCALE
from schema_check import validate

ROOT = TESTS.parent
CASES = TESTS / "fixtures/diagnostics_a7"
# Select the source tree or installation from the test input, never a reported span.
STD = (ROOT / "stdlib/std").resolve(strict=True)
SCHEMA = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))


def select_standard_library(tool):
    global STD
    binary_dir = tool.resolve(strict=True).parent
    root = binary_dir.parent / "share/agni" if binary_dir.name == "bin" else ROOT
    STD = (root / "stdlib/std").resolve(strict=True)


def run(compiler, command, source, cache):
    args = [compiler, command, source, "--format", "json", "--diagnostics-version", "1.2"]
    if source.name == "main.agni":
        args.extend(["--module-root", source.parent])
    if command == "build":
        args.extend(["-o", source.parent / "program.exe"])
    result = subprocess.run(args, cwd=source.parent, capture_output=True, timeout=90 * SCALE,
                            env=dict(os.environ, AGNI_STD_CACHE=str(cache), AGNI_DAEMON="off"))
    assert result.returncode in (0, 1), (args, result.returncode, result.stderr)
    data = json.loads(result.stdout)
    validate(data, SCHEMA)
    assert data["command"] == command and (data["status"] == "success") == (result.returncode == 0), data
    return data


def location(span, root, *, related=False):
    # The frozen examples are ASCII. Verify both byte and editor coordinates.
    file = Path(span["file"]).resolve(strict=True)
    if related and file.is_relative_to(STD):
        assert file.suffix == ".agni", span
        name = "stdlib/std/" + file.relative_to(STD).as_posix()
    else:
        assert file.is_relative_to(root), span
        name = file.relative_to(root).as_posix()
        assert not name.startswith("stdlib/std/"), span
    data = file.read_bytes()
    assert 0 <= span["start_byte"] < span["end_byte"] <= len(data), span
    for end in ("start", "end"):
        prefix = data[:span[end + "_byte"]]
        assert span[end + "_line"] == 1 + prefix.count(b"\n"), span
        assert span[end + "_column"] == 1 + len(prefix.rsplit(b"\n", 1)[-1]), span
    return name, span["start_line"], data[span["start_byte"]:span["end_byte"]].decode("ascii")


def verify(d, expected, source):
    assert d["severity"] == "error" and d["code"] == expected["code"], d
    # Only p02 and p14 have edit validators. The ownership decision at p02
    # always needs review, even when the edit is a single insertion.
    assert not d["fixes"] or expected.get("mechanical") is True or expected.get("reviewed") == "discard-owner", d
    if "applicability" in expected:
        fix, = d["fixes"]
        assert fix["applicability"] == expected["applicability"], fix
    if expected.get("reviewed") == "discard-owner":
        discard_edit(d, source)
    assert location(d["primary_span"], source.parent)[:2] == (source.name, expected["line"]), d
    facts = " ".join([d["message"], *d["notes"], *(r["message"] for r in d["related"]),
                      *(e["replacement"] for f in d["fixes"] for e in f["edits"])])
    for term in expected["terms"]:
        assert term.lower() in facts.lower(), (term, d)
    assert "$closure" not in facts and "D1088" not in facts, d
    # Additional rules and origins may land independently. Never accept the wrong kind
    # or the loss of facts already present at the time of review.
    if "kind" in d:
        assert d["kind"] == expected["kind"] and d["attempted"]["operation"], d
    if "rule" in expected:
        assert d.get("rule") == expected["rule"] and d["attempted"]["operation"] == expected["operation"], d
        if "place" in expected:
            assert d["attempted"].get("place") == expected["place"], d
        assert d["notes"] or d["fixes"], d
    for link in d["related"]:
        location(link["span"], source.parent, related=True)
    origins = []
    for item in d.get("origin", []):
        assert {"message": item["message"], "span": item["span"]} in d["related"], d
        origins.append((item["role"], *location(item["span"], source.parent, related=True)))
    for role, name, line, token in expected.get("origin", []):
        assert any((r, f, n) == (role, name, line) and token in text for r, f, n, text in origins), d


def discard_edit(d, source):
    original = source.read_bytes()
    fix, = d["fixes"]
    edit, = fix["edits"]
    assert fix["applicability"] == "requires_review", fix
    assert Path(edit["file"]).resolve() == source, edit
    assert edit["original_sha256"] == hashlib.sha256(original).hexdigest(), edit
    at = original.index(b"discard s;") + len(b"discard ")
    assert edit["start_byte"] == edit["end_byte"] == d["primary_span"]["start_byte"] == at, edit
    assert edit["replacement"] == "move ", edit
    return original[:at] + edit["replacement"].encode() + original[at:]


def verify_discard(compiler, source, cache, d, baseline):
    fix, = d["fixes"]
    edit, = fix["edits"]
    for bad in [dict(fix, applicability="machine_applicable"),
                dict(fix, edits=[dict(edit, file=str(source.parent / "other.agni"))]),
                dict(fix, edits=[dict(edit, original_sha256="0" * 64)]),
                dict(fix, edits=[dict(edit, start_byte=0, end_byte=0)]),
                dict(fix, edits=[dict(edit, replacement="&")])]:
        try:
            verify(dict(d, fixes=[bad]), baseline, source)
        except AssertionError:
            continue
        raise AssertionError("p02 accepted an invalid discard edit")
    original = source.read_bytes()
    try:
        repaired = discard_edit(d, source)
        source.write_bytes(repaired)
        report = run(compiler, "check", source, cache)
        assert [item["code"] for item in report["diagnostics"]] == ["E0203"], report
        # The second diagnostic requires a separate control-flow decision.
        first = b"consume(move s);"
        source.write_bytes(repaired.replace(first, first + b" return;", 1))
        report = run(compiler, "check", source, cache)
        assert report["status"] == "success", report
    finally:
        source.write_bytes(original)


def verify_import(compiler, source, cache, fixes):
    # p14 is a single missing import. Check the offered edit against the source
    # snapshot and the resulting program, independently of the diagnostic prose.
    original = source.read_bytes()
    try:
        for fix in fixes:
            edit, = fix["edits"]
            assert Path(edit["file"]).resolve() == source, edit
            assert edit["original_sha256"] == hashlib.sha256(original).hexdigest(), edit
            start = edit["start_byte"]
            assert start == original.index(b";") + 1, edit
            assert start == edit["end_byte"] and 0 <= start <= len(original), edit
            assert edit["replacement"].strip() == "import std::collection::ArrayList;", edit
            source.write_bytes(original[:start] + edit["replacement"].encode() + original[start:])
            report = run(compiler, "check", source, cache)
            assert report["status"] == "success", report
    finally:
        source.write_bytes(original)


def reject_unsolicited_contract_edit(diagnostic, baseline, source):
    # A schema-valid fix can still be stale, outside the source, and unsafe to apply.
    edit = dict(file=str(source), original_sha256="0" * 64, start_byte=9999,
                end_byte=9999, replacement=" from other")
    fix = dict(title="Change source contract", applicability="machine_applicable", edits=[edit])
    broken = dict(diagnostic, fixes=[fix])
    validate(broken, SCHEMA["$defs"]["diagnostic"], SCHEMA)
    try:
        verify(broken, baseline, source)
    except AssertionError:
        return
    raise AssertionError("p03 accepted an unsolicited automatic contract edit")


def reject_invalid_origin(diagnostic, baseline, source):
    # A file with the right suffix and bytes outside this checkout is not
    # the compiler's stdlib. Also check the byte range and the related link.
    field = [item for item in diagnostic["origin"] if item["role"] == "field"][0]
    span = field["span"]
    original = Path(span["file"])
    other = source.parent.parent / "other/stdlib/std/cell.agni"
    other.parent.mkdir(parents=True)
    shutil.copyfile(original, other)
    for changed in (dict(span, file=str(other)), dict(span, end_byte=original.stat().st_size + 1), None):
        def replace(item):
            return dict(item, span=changed) if item["span"] == span else item
        broken = dict(diagnostic, related=[replace(item) for item in diagnostic["related"]
                                          if changed or item["span"] != span],
                      origin=[replace(item) for item in diagnostic["origin"]] if changed else diagnostic["origin"])
        try:
            verify(broken, baseline, source)
        except AssertionError:
            continue
        raise AssertionError("p04 accepted an unrelated, out-of-bounds or unlinked field origin")


def reviewed_scores():
    # Keep the manual judgement in one place. Only numeric scores and IDs are read.
    report = ROOT / "docs/architecture/diagnostic-replay.md"
    scores = {}
    for line in report.read_text(encoding="utf-8").splitlines():
        if re.match(r"^\| p\d{2} \| E\d{4} \|", line):
            probe, code, *fields = [cell.strip() for cell in line.split("|")[1:]]
            points = [int(v) for v in fields[:5]]
            assert all(0 <= v <= 2 for v in points) and sum(points) == int(fields[5]), line
            assert (probe, code) not in scores, line
            scores[probe, code] = sum(points)
    return scores


def main():
    if not __debug__:
        raise SystemExit("A7 replay requires Python assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--require-complete", action="store_true", help="apply the full L3.3 acceptance criteria")
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    select_standard_library(compiler)
    expected = json.loads((CASES / "expected.json").read_text(encoding="utf-8"))
    # p09 (`gen fn` E0209) and p17 (`E0212`) were retired in AS-03 and L-OWN.7.
    ids = [f"p{i:02}" for i in (*range(1, 9), *range(10, 15), 18)]
    assert sorted(expected) == ids
    scores = reviewed_scores()
    scores.pop(("p09", "E0209"), None)
    missing = 0
    with tempfile.TemporaryDirectory(prefix="diagnostics-a7-") as directory:
        root = Path(directory).resolve()
        cache = root / "std"
        for probe in ids:
            fixture, = CASES.glob(probe + "_*")
            folder = root / probe
            if fixture.is_dir():
                shutil.copytree(fixture, folder)
                source = folder / "main.agni"
            else:
                folder.mkdir()
                source = folder / fixture.name
                shutil.copyfile(fixture, source)
            check, build = [run(compiler, cmd, source, cache) for cmd in ("check", "build")]
            status = "unsupported" if probe in ("p12", "p13", "p18") else "error"
            assert check["status"] == build["status"] == status, (probe, check, build)
            assert check["diagnostics"] == build["diagnostics"], (probe, check, build)
            assert len(check["diagnostics"]) == len(expected[probe]), (probe, check)
            for diagnostic, baseline in zip(check["diagnostics"], expected[probe]):
                verify(diagnostic, baseline, source)
                if baseline.get("reviewed") == "discard-owner":
                    verify_discard(compiler, source, cache, diagnostic, baseline)
                if probe == "p03":
                    reject_unsolicited_contract_edit(diagnostic, baseline, source)
                if probe == "p04":
                    reject_invalid_origin(diagnostic, baseline, source)
                score = scores.pop((probe, diagnostic["code"]))
                gaps = []
                if score < 8:
                    gaps.append("score below 8")
                if "kind" not in diagnostic:
                    gaps.append("missing kind/rule/attempted/origin")
                if baseline.get("mechanical"):
                    if diagnostic["fixes"]:
                        verify_import(compiler, source, cache, diagnostic["fixes"])
                    else:
                        gaps.append("missing mechanical edit")
                missing += bool(gaps)
                print(probe, diagnostic["code"], f"{score}/10", diagnostic.get("kind", "-"),
                      ", ".join(gaps) if gaps else "meets criteria", flush=True)
    assert not scores, scores
    print(f"{len(ids)} original cases replayed. {missing} diagnostics below acceptance.")
    if args.require_complete and missing:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

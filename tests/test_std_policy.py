"""Check the shipped library as source. Application imports must not inherit its policy."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tomllib


STDLIB = Path(__file__).resolve().parents[1] / "stdlib"
POLICY = "agni-lint.toml"
GENERATED = {
    "std/crypto/saslprep_tables.agni",
    "std/random/normal_tables.agni",
    "std/string/unicode_tables.agni",
    "std/time/zone/tzdb_data.agni",
    *(f"std/sys/vendor/{name}.agni" for name in
      ("argon2", "awslc", "blake3", "llhttp", "lz4", "nghttp2", "zlib", "zstd")),
}


def check(agni: Path, path: Path, expected: int = 0) -> dict:
    result = subprocess.run(
        [agni, "check", path, "--lint", "--no-daemon", "--format", "json",
         "--diagnostics-version", "1.2"], cwd=path.parent, timeout=180, capture_output=True)
    if result.returncode != expected:
        raise RuntimeError(f"{path} exited {result.returncode}\n{result.stderr!r}\n{result.stdout!r}")
    report = json.loads(result.stdout)
    for phase in ("syntax", "types", "ownership", "lint"):
        required = "failed" if expected and phase == "lint" else "passed"
        if report["checks"][phase] != required:
            raise RuntimeError(f"{path} incomplete {phase} check {report['checks']}")
    return report


def check_boundary(agni: Path, work: Path) -> None:
    # Give the compiler a tiny installed stdlib so a deliberate violation can
    # exercise the actual shipped-module path without touching the checkout.
    binary = work / "bin" / agni.name
    library = work / "share/agni/stdlib"
    probe = library / "std/probe.agni"
    binary.parent.mkdir()
    probe.parent.mkdir(parents=True)
    shutil.copy2(agni, binary)
    shutil.copyfile(STDLIB / POLICY, library / POLICY)
    probe.write_bytes(b"module std::probe;\n/// Probe value.\npub fn value(): i32 { discard 7; return 2; }\n")
    errors = [d["code"] for d in check(binary, probe, 1)["diagnostics"] if d["severity"] == "error"]
    if errors != ["W0938"]:
        raise RuntimeError(f"first-party std source policy was not enforced: {errors}")
    probe.write_bytes(b"module std::probe;\npub fn value(): i32 { return 2; }\n")
    undoc_errors = [d["code"] for d in check(binary, probe, 1)["diagnostics"] if d["severity"] == "error"]
    if undoc_errors != ["W0972"]:
        raise RuntimeError(f"first-party std missing_public_doc policy was not enforced: {undoc_errors}")
    app = work / "main.agni"
    app.write_bytes(b"module main;\nimport std::probe;\nfn main(): i32 { return probe::value(); }\n")
    if check(binary, app)["diagnostics"]:
        raise RuntimeError("lint from the shipped library leaked into the application")


def main(agni: Path) -> None:
    config = tomllib.loads((STDLIB / POLICY).read_text(encoding="utf-8"))
    if config != {"profile": "first-party", "generated": sorted(GENERATED)}:
        raise RuntimeError("standard library policy or generated source inventory changed")
    fmt_config = tomllib.loads((STDLIB / "agni-fmt.toml").read_text(encoding="utf-8"))
    if fmt_config != {"profile": "first-party"}:
        raise RuntimeError("standard library formatter configuration changed")
    sources = sorted(STDLIB.rglob("*.agni"))
    paths = {p.relative_to(STDLIB).as_posix() for p in sources}
    if not GENERATED < paths or "std/math/linalg.agni" not in paths:
        raise RuntimeError(f"incomplete stdlib inventory, missing {sorted(GENERATED - paths)}")
    authored = [p for p in sources if p.relative_to(STDLIB).as_posix() not in GENERATED]
    with tempfile.TemporaryDirectory(prefix="agni std policy ") as folder:
        work = Path(folder)
        check_boundary(agni, work)
        inputs = work / "authored.txt"
        inputs.write_text("".join(f"{p}\n" for p in authored), encoding="utf-8", newline="\n")
        subprocess.run([agni, "fmt", "--check", f"@{inputs}"], cwd=STDLIB, check=True, timeout=240)
        report = subprocess.run([agni, "fmt", "--check", "--format", "json", f"@{inputs}"],
                                cwd=STDLIB, check=True, timeout=240, stdout=subprocess.PIPE)
        rows = json.loads(report.stdout)["files"]
        if sorted(Path(row["path"]) for row in rows) != authored or any(row["changed"] for row in rows):
            raise RuntimeError("incomplete or dirty standard library formatting check")
    # Every module is an entry, even unreferenced, generated and target-specific files.
    for source in sources:
        diagnostics = check(agni, source)["diagnostics"]
        if diagnostics:
            raise RuntimeError(f"unreviewed stdlib diagnostics in {source}: {diagnostics}")
    print(f"Checked {len(sources)} stdlib roots, {len(authored)} authored files, "
          f"{len(GENERATED)} generated files")


if __name__ == "__main__":
    os.environ.update(AGNI_DAEMON="off", AGNI_BUILD_JOBS="1")
    os.environ.pop("AGNI_FMT_ENGINE", None)
    main(Path(sys.argv[1]).resolve())

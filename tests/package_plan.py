"""Local source plans for compiler fixtures and their benchmark counterparts."""

import json
import os
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

_L57_PACKAGES = {
    "jobs": ("jobs", ()),
    "validate": ("validate", ()),
    "smtp": ("smtp", ()),
    "quic": ("quic", ()),
    "http3": ("http3", ("quic",)),
    "knot": ("knot", ()),
    "loom": ("loom", ()),
    "weft": ("weft", ("http_conditional", "http3", "knot", "loom", "quic", "validate")),
    "http_conditional": ("http-conditional", ()),
    "sql_sqlite": ("sql-sqlite", ()),
    "sql_odbc": ("sql-odbc", ()),
    "sql_table": ("sql-table", ()),
    "sql_wire": ("sql-wire", ()),
}


def find_packages_root():
    if raw := os.environ.get("AGNI_PACKAGES_DIR", "").strip():
        path = Path(raw).expanduser().resolve()
        if not (path / "sql-sqlite/agni.toml").is_file():
            raise FileNotFoundError(f"AGNI_PACKAGES_DIR does not point at agni-packages/packages: {path}")
        return path
    cands = []
    cands.append(ROOT.parent / "agni-packages" / "packages")
    cands.append(ROOT.parents[1] / "agni-packages" / "packages")
    cands.append(ROOT.parent / "clynx-packages" / "packages")
    for cand in cands:
        if (cand / "sql-sqlite" / "agni.toml").is_file() and (cand / "http3" / "agni.toml").is_file():
            return cand
    return None


def write_plan(pkgs_root, app_root, entry_rel, needed, plan):
    ordered = []
    seen = set()
    def add_pkg(pid):
        if pid in seen:
            return
        seen.add(pid)
        _, deps = _L57_PACKAGES[pid]
        for d in deps:
            add_pkg(d)
        ordered.append(pid)
    for pid in sorted(needed):
        add_pkg(pid)
    lines = [
        "schema_version=2",
        'entry_package="app"',
        "[[packages]]",
        'id="app"',
        f"root={json.dumps(app_root.resolve().as_posix())}",
        'source_root="."',
        f"entry={json.dumps(entry_rel)}",
    ]
    if ordered:
        lines.append("[packages.dependencies]")
        for pid in ordered:
            lines.append(f'{pid}="{pid}"')
    for pid in ordered:
        dir_name, deps = _L57_PACKAGES[pid]
        pkg_dir = (pkgs_root / dir_name).resolve()
        src_dir = pkg_dir / "src"
        legacy_pkg = False
        if src_dir.is_dir():
            for agni_file in sorted(src_dir.rglob("*.agni")):
                head = agni_file.read_text(encoding="utf-8", errors="ignore")
                if re.search(r"(?m)^\s*(?:pub(?:\(pkg\))?\s+)?fn\s+[A-Z]\w*\.\w+(?:<[^>]*>)?\(\s*self\s*:", head):
                    legacy_pkg = True
                    break
        lines.extend([
            "",
            "[[packages]]",
            f'id="{pid}"',
            f"root={json.dumps(pkg_dir.as_posix())}",
            'source_root="src"',
            'entry="src/lib.agni"',
        ])
        if legacy_pkg:
            lines.append('language="legacy"')
        if deps:
            lines.append("[packages.dependencies]")
            for d in deps:
                lines.append(f'{d}="{d}"')
    plan.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return plan

# The benchmark runners and the CI build test use the same sources and graph.
BENCHMARKS = {
    "sql/crux/main.agni": ("sql_sqlite",),
    "sql_remote/crux/async.agni": ("sql_wire",),
    "sql_remote/crux/native.agni": ("sql_wire",),
    "sql_remote/crux/odbc.agni": ("sql_odbc",),
    "http/crux/server.agni": ("weft", "http3", "quic"),
    "quic/crux_bench.agni": ("quic",),
}


def benchmark_plan(src, exe):
    packages = find_packages_root()
    if packages is None:
        raise FileNotFoundError("Set AGNI_PACKAGES_DIR to the packages directory in agni-packages")
    key = src.relative_to(ROOT / "benchmarks").as_posix()
    return write_plan(packages, src.parent, src.name, BENCHMARKS[key], exe.with_suffix(".plan.toml"))

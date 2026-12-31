#!/usr/bin/env python3
"""Generate deterministic agent bundle data under data/agents/ (zero drift).

Reuses tests/test_manual.py (parse_chapter, parse_attrs, chapter_groups,
mode_of, safe_relative) so Markdown fence handling stays identical to the
doc-test runner.

Usage:
  python -IB scripts/gen_agent_bundle.py [--out DIR]
  python -IB scripts/gen_agent_bundle.py --check [--out DIR]
"""
from __future__ import annotations

import argparse
import ast
import hashlib
import json
import re
import subprocess
import sys
import tomllib
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import test_manual  # noqa: E402

SCHEMA_VERSION = "1.0"
GENERATOR_VERSION = 1

DEFAULT_OUT = ROOT / "data" / "agents"
FEATURES_TOML = ROOT / "features.toml"
DIAGNOSTIC_INC = ROOT / "src" / "diagnostic_index.inc"
DOCS_MANUAL_DIR = ROOT / "docs" / "manual"
AGENTS_DOC = ROOT / "docs" / "agents" / "agni-for-agents.md"

ORDERED_TOPICS = [
    "basics",
    "modules",
    "methods",
    "errors",
    "optionals",
    "ownership",
    "borrowing",
    "linear",
    "collections",
    "strings",
    "generics",
    "async",
    "interop",
    "testing",
    "defaults",
    "inference",
    "delegation",
    "migration",
]

ALIASES: dict[str, str] = {
    "lifetimes": "borrowing",
    "traits": "methods",
    "interfaces": "methods",
    "enums": "optionals",
    "result": "errors",
    "move": "ownership",
    "ffi": "interop",
    "c": "interop",
    "vec": "collections",
    "str": "strings",
    "string": "strings",
    "tasks": "async",
    "tests": "testing",
    "generics_inference": "inference",
    "legacy": "migration",
}

MODULE_DECL_RE = re.compile(r"^module\s+([A-Za-z0-9_:]+);", re.MULTILINE)
DIAG_CODE_RE = re.compile(r"DIAGNOSTIC\(([A-Z][0-9]{4}),")
SYMBOL_DECL_RE = re.compile(
    r"^(?:pub\s+)?(?:unsafe\s+)?(?:async\s+)?(?:mut\s+|move\s+)?(?:c\s+|ref\s+|linear\s+)?"
    r"(?:struct|enum|interface|fn)\s+([A-Za-z_][A-Za-z0-9_:.]*)",
    re.MULTILINE,
)


def canonical_json(obj: Any) -> str:
    return json.dumps(obj, indent=2, sort_keys=True, ensure_ascii=False) + "\n"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_files(files: list[dict[str, str]]) -> str:
    ordered = sorted(files, key=lambda item: item["name"])
    payload = json.dumps(ordered, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
    return sha256_bytes(payload.encode("utf-8"))


def load_capability_ids() -> set[str]:
    data = tomllib.loads(FEATURES_TOML.read_text(encoding="utf-8"))
    ids: set[str] = set()
    for key, value in data.get("feature", {}).items():
        ids.add(key)
        for alias in value.get("also", []):
            ids.add(str(alias))
    return ids


def load_diagnostic_codes() -> set[str]:
    text = DIAGNOSTIC_INC.read_text(encoding="utf-8")
    return set(DIAG_CODE_RE.findall(text))


def extract_module_name(code: str) -> str | None:
    match = MODULE_DECL_RE.search(code)
    return match.group(1) if match else None


def extract_symbol_ids(module_name: str | None, files: list[dict[str, str]]) -> list[str]:
    found: list[str] = []
    seen: set[str] = set()
    for f in files:
        mod = extract_module_name(f["content"]) or module_name or ""
        for match in SYMBOL_DECL_RE.finditer(f["content"]):
            name = match.group(1)
            if name == "main":
                continue
            sym = f"{mod}::{name}" if mod else name
            if sym not in seen:
                seen.add(sym)
                found.append(sym)
    return found[:12]


def group_verification(attrs: dict[str, str | None]) -> tuple[str, str]:
    mode = test_manual.mode_of(attrs)
    if mode == "error":
        return "expected_rejection", f"error:{attrs['expect-error']}"
    if mode == "run":
        if "expect-exit" in attrs:
            return "executed", f"exit:{attrs['expect-exit']}"
        if "expect-panic" in attrs:
            return "executed", f"panic:{attrs['expect-panic']}"
        if "expect-output" in attrs:
            return "executed", "stdout_match"
        return "executed", "exit:0"
    return "checked", "clean_check"


def build_entry_from_group(
    group: list[test_manual.Block],
    *,
    example_id: str,
    title: str,
    topics: list[str],
    source_path: str,
    counterpart_id: str | None = None,
    language_mode: str = "2026",
) -> dict[str, Any]:
    last = group[-1]
    multi = "file" in last.attrs
    files: list[dict[str, str]] = []
    entry_file = "main.agni"
    for block in group:
        raw_name = block.attrs["file"] if multi else "main.agni"
        name = test_manual.safe_relative(raw_name or "")
        if name is None:
            raise ValueError(f"unsafe file= path {raw_name!r} in {source_path}:{block.line}")
        files.append({"name": name, "content": block.code.replace("\r\n", "\n")})
        entry_file = name
    files_sorted = sorted(files, key=lambda item: item["name"])
    vmode, expected = group_verification(last.attrs)
    mod_name = extract_module_name(last.code)
    return {
        "id": example_id,
        "title": title,
        "topics": topics,
        "symbol_ids": extract_symbol_ids(mod_name, files_sorted),
        "source_anchor": f"{source_path}:{last.line}",
        "entry_file": entry_file,
        "files": files_sorted,
        "language_mode": language_mode,
        "verification_mode": vmode,
        "expected_result": expected,
        "counterpart_id": counterpart_id,
        "prerequisites": [],
        "targets": ["*"],
        "sha256": sha256_files(files_sorted),
    }


def extract_python_string_literal(rel_path: str, module_header: str) -> tuple[str, int]:
    """Extract a verbatim tested Agni source literal from a Python test file via AST."""
    path = ROOT / rel_path
    source = path.read_text(encoding="utf-8")
    tree = ast.parse(source, filename=str(path))
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            text = node.value.replace("\r\n", "\n")
            if text.startswith(module_header):
                if not text.endswith("\n"):
                    text += "\n"
                return text, int(node.lineno)
    raise RuntimeError(f"Could not find tested literal starting with {module_header!r} in {rel_path}")


def build_entry_from_file(
    rel_path: str,
    *,
    example_id: str,
    title: str,
    topics: list[str],
    expected_result: str = "exit:0",
    verification_mode: str = "executed",
    language_mode: str = "2026",
) -> dict[str, Any]:
    path = ROOT / rel_path
    content = path.read_text(encoding="utf-8").replace("\r\n", "\n")
    if not content.endswith("\n"):
        content += "\n"
    name = Path(rel_path).name
    files = [{"name": name, "content": content}]
    mod_name = extract_module_name(content)
    return {
        "id": example_id,
        "title": title,
        "topics": topics,
        "symbol_ids": extract_symbol_ids(mod_name, files),
        "source_anchor": f"{rel_path}:1",
        "entry_file": name,
        "files": files,
        "language_mode": language_mode,
        "verification_mode": verification_mode,
        "expected_result": expected_result,
        "counterpart_id": None,
        "prerequisites": [],
        "targets": ["*"],
        "sha256": sha256_files(files),
    }


def collect_examples() -> list[dict[str, Any]]:
    examples: list[dict[str, Any]] = []

    # 1. All non-ignore, non-vendor blocks from docs/agents/agni-for-agents.md
    agents_meta: dict[str, tuple[str, str, list[str], str | None]] = {
        "agents::basics": ("basics/functions", "Functions, var, explicit return", ["basics"], None),
        "agents::tail": (
            "negative/tail-return",
            "Rejected implicit tail return",
            ["basics"],
            "basics/functions",
        ),
        "agents::interfaces": (
            "methods/interfaces",
            "Structs, module-scope methods, and interfaces",
            ["methods", "generics"],
            None,
        ),
        "agents::impl_block": (
            "negative/impl-block",
            "Rejected Rust-style impl I for T block",
            ["methods"],
            "methods/interfaces",
        ),
        "agents::unsafe_interface": (
            "methods/unsafe-interface",
            "Unsafe interface conformance",
            ["methods", "interop"],
            None,
        ),
        "agents::errors": (
            "errors/fails-try",
            "Typed errors with fails, wraps, and prefix try",
            ["errors"],
            None,
        ),
        "agents::question": (
            "negative/postfix-question",
            "Rejected postfix ? operator",
            ["errors"],
            "errors/fails-try",
        ),
        "agents::ownership": (
            "ownership/move-transfer",
            "Owned allocations with own, new, and move",
            ["ownership"],
            None,
        ),
        "agents::borrows": (
            "borrowing/returned-view",
            "Returned borrows with from and ref struct",
            ["borrowing"],
            None,
        ),
        "agents::closures": (
            "closures/fn-bounds",
            "Explicit closures, Fn bounds, and move captures",
            ["generics"],
            None,
        ),
        "agents::generic_types": (
            "generics/associated-types",
            "Generic types, bounds, and associated types",
            ["generics", "methods"],
            None,
        ),
        "agents::collections": (
            "collections/array-list",
            "ArrayList, String, Arena, and params slices",
            ["collections", "strings"],
            None,
        ),
        "agents::control": (
            "optionals/control-defer",
            "Optionals, tagged enums, match, and defer",
            ["optionals"],
            None,
        ),
        "agents::app": (
            "modules/reexports",
            "Multi-file modules and pub import re-exports",
            ["modules"],
            None,
        ),
        "agents::unsafe_c": (
            "interop/unsafe-c",
            "Raw pointers, unsafe blocks, and extern C calls",
            ["interop"],
            None,
        ),
        "agents::mode_2026": (
            "basics/mode-2026",
            "Language mode 2026 idioms end to end",
            ["basics", "methods", "defaults", "delegation", "inference", "migration"],
            None,
        ),
    }

    agents_rel = "docs/agents/agni-for-agents.md"
    agents_blocks, agents_errs = test_manual.parse_chapter(AGENTS_DOC)
    if agents_errs:
        raise RuntimeError(f"{agents_rel}: parse errors: {agents_errs}")
    seen_agents: set[str] = set()
    for group in test_manual.chapter_groups(agents_blocks):
        last = group[-1]
        if "ignore" in last.attrs or "vendor" in last.attrs:
            continue
        mod = extract_module_name(last.code)
        if not mod or mod not in agents_meta:
            raise RuntimeError(f"{agents_rel}:{last.line}: unmapped module {mod!r}")
        seen_agents.add(mod)
        eid, title, topics, counterpart = agents_meta[mod]
        examples.append(
            build_entry_from_group(
                group,
                example_id=eid,
                title=title,
                topics=topics,
                source_path=agents_rel,
                counterpart_id=counterpart,
            )
        )
    missing_agents = set(agents_meta) - seen_agents
    if missing_agents:
        raise RuntimeError(f"{agents_rel}: missing expected modules: {sorted(missing_agents)}")

    # 2. Curated tested examples from docs/manual/
    manual_specs: list[tuple[str, str, str, str, list[str], str | None]] = [
        # 05-ownership.md
        ("docs/manual/05-ownership.md", "ownership::basics", "ownership/basics", "Basic own allocation and automatic drop", ["ownership"], None),
        ("docs/manual/05-ownership.md", "ownership::return_field", "ownership/return-field", "Returning an owned field directly", ["ownership"], None),
        ("docs/manual/05-ownership.md", "ownership::partial", "ownership/partial-move", "Moving out of a struct field without destructor", ["ownership"], None),
        ("docs/manual/05-ownership.md", "ownership::implicit", "negative/implicit-move", "Rejected implicit move without move keyword", ["ownership"], "ownership/move-transfer"),
        ("docs/manual/05-ownership.md", "ownership::after_move", "negative/use-after-move", "Rejected use of moved value", ["ownership"], "ownership/move-transfer"),
        ("docs/manual/05-ownership.md", "ownership::maybe_moved", "negative/maybe-moved", "Rejected use of conditionally moved value", ["ownership"], "ownership/move-transfer"),
        # 06-borrowing.md
        ("docs/manual/06-borrowing.md", "borrowing::basics", "borrowing/basics", "Shared and exclusive loans", ["borrowing"], None),
        ("docs/manual/06-borrowing.md", "borrowing::from_input", "borrowing/from-input", "Returned borrow linked to input with from", ["borrowing"], None),
        ("docs/manual/06-borrowing.md", "borrowing::two_sources", "borrowing/two-sources", "Returned borrow with multiple from sources", ["borrowing"], None),
        ("docs/manual/06-borrowing.md", "borrowing::ref_struct", "borrowing/ref-struct", "Borrow-holding ref struct", ["borrowing"], None),
        ("docs/manual/06-borrowing.md", "borrowing::ref_param", "borrowing/ref-generic-param", "Generic parameter admitting borrows via ref T", ["borrowing", "generics"], None),
        ("docs/manual/06-borrowing.md", "borrowing::conflict", "negative/borrow-conflict", "Rejected conflicting loan access", ["borrowing"], "borrowing/basics"),
        ("docs/manual/06-borrowing.md", "borrowing::dangling", "negative/dangling-borrow", "Rejected reference outliving source", ["borrowing"], "borrowing/from-input"),
        ("docs/manual/06-borrowing.md", "borrowing::ref_struct_storage", "negative/ref-struct-storage", "Rejected borrow stored in ordinary struct", ["borrowing"], "borrowing/ref-struct"),
        ("docs/manual/06-borrowing.md", "borrowing::plain_param", "negative/plain-generic-borrow", "Rejected borrowed arg to non-ref generic param", ["borrowing", "generics"], "borrowing/ref-generic-param"),
        # 07-cleanup.md
        ("docs/manual/07-cleanup.md", "cleanup::order", "ownership/defer-order", "LIFO defer execution order", ["ownership", "optionals"], None),
        ("docs/manual/07-cleanup.md", "cleanup::destructor", "ownership/destructor", "Custom drop fn destructor", ["ownership"], None),
        ("docs/manual/07-cleanup.md", "cleanup::linear_txn", "linear/must-consume", "Linear transaction consumed on success path", ["linear", "errors"], None),
        ("docs/manual/07-cleanup.md", "cleanup::linear_rollback_commit", "linear/rollback-commit", "Linear guard with rollback destructor", ["linear", "ownership"], None),
        ("docs/manual/07-cleanup.md", "cleanup::linear_lost", "negative/linear-unconsumed", "Rejected unconsumed linear value leaving scope", ["linear"], "linear/must-consume"),
        ("docs/manual/07-cleanup.md", "cleanup::defer_try", "negative/defer-try", "Rejected try inside defer block", ["errors"], "errors/fails-try"),
        # 09-errors.md
        ("docs/manual/09-errors.md", "errors::basics", "errors/basics", "Fallible functions and match handling", ["errors"], None),
        ("docs/manual/09-errors.md", "errors::inspect", "errors/inspect-borrowed", "Inspecting a borrowed result payload", ["errors", "borrowing"], None),
        ("docs/manual/09-errors.md", "errors::wrapping", "errors/wraps", "Automatic error conversion with wraps", ["errors"], None),
        ("docs/manual/09-errors.md", "errors::unhandled", "negative/unhandled-result", "Rejected unhandled fallible result", ["errors"], "errors/basics"),
        ("docs/manual/09-errors.md", "errors::try_outside", "negative/try-outside-fallible", "Rejected try outside fallible function", ["errors"], "errors/basics"),
        ("docs/manual/09-errors.md", "errors::wrap_twice", "negative/duplicate-wraps", "Rejected duplicate wraps variant", ["errors"], "errors/wraps"),
        # 19-collections.md
        ("docs/manual/19-collections.md", "arrays::lists", "collections/lists-basics", "ArrayList creation, push, pop, and indexing", ["collections"], None),
        ("docs/manual/19-collections.md", "collections::owners", "collections/owned-elements", "ArrayList of owned move types", ["collections", "ownership"], None),
        ("docs/manual/19-collections.md", "collections::failing", "collections/try-push", "Fallible ArrayList try_push and try_reserve", ["collections", "errors"], None),
        ("docs/manual/19-collections.md", "collections::maps", "collections/hash-map", "HashMap insert, lookup, and iteration", ["collections"], None),
        ("docs/manual/19-collections.md", "collections::sets", "collections/hash-set", "HashSet membership and operations", ["collections"], None),
        ("docs/manual/19-collections.md", "collections::borrow_across_push", "negative/borrow-across-push", "Rejected element borrow held across push", ["collections", "borrowing"], "collections/lists-basics"),
        # 26-async.md
        ("docs/manual/26-async.md", "manual::async_fn", "async/async-fn", "Basic async fn and await", ["async"], None),
        ("docs/manual/26-async.md", "manual::frame_borrow", "async/frame-borrow", "Local borrow held across await inside async frame", ["async", "borrowing"], None),
        ("docs/manual/26-async.md", "manual::await_sync", "negative/await-in-sync", "Rejected await outside async fn", ["async"], "async/async-fn"),
        ("docs/manual/26-async.md", "manual::await_value", "negative/await-non-operation", "Rejected await on non-operation value", ["async"], "async/async-fn"),
        ("docs/manual/26-async.md", "manual::pin_move", "negative/pin-move", "Rejected move of pinned value", ["async", "ownership"], "async/frame-borrow"),
        ("docs/manual/26-async.md", "manual::guard_across_await", "negative/guard-across-await", "Rejected @task::not_across_await guard across await", ["async"], "async/frame-borrow"),
        ("docs/manual/26-async.md", "manual::async_linear_param_no_drop", "negative/async-linear-no-drop", "Rejected linear param without rollback destructor in async fn", ["async", "linear"], "linear/must-consume"),
        # 03-types.md (strings)
        ("docs/manual/03-types.md", "types::views", "strings/string-views", "UTF-8 StringView slices and indexing", ["strings"], None),
        ("docs/manual/03-types.md", "types::owned_text", "strings/owned-string", "Owned std::string::String allocation and edits", ["strings", "ownership"], None),
        # 02-toolchain.md (testing)
        ("docs/manual/02-toolchain.md", "smoke", "testing/smoke-program", "Minimal tests/ integration test program", ["testing"], None),
    ]

    # Parse each referenced manual file once.
    by_file: dict[str, dict[str, list[test_manual.Block]]] = {}
    by_file_line: dict[tuple[str, int], list[test_manual.Block]] = {}
    needed_files = sorted({spec[0] for spec in manual_specs})
    for rel in needed_files:
        blocks, errs = test_manual.parse_chapter(ROOT / rel)
        if errs:
            raise RuntimeError(f"{rel}: parse errors: {errs}")
        mod_map: dict[str, list[test_manual.Block]] = {}
        for group in test_manual.chapter_groups(blocks):
            last = group[-1]
            if "ignore" in last.attrs or "vendor" in last.attrs:
                continue
            by_file_line[(rel, last.line)] = group
            mod = extract_module_name(last.code)
            if mod and mod not in mod_map:
                mod_map[mod] = group
        by_file[rel] = mod_map

    for rel, mod, eid, title, topics, counterpart in manual_specs:
        group = by_file[rel].get(mod)
        if group is None:
            raise RuntimeError(f"{rel}: module {mod!r} not found")
        examples.append(
            build_entry_from_group(
                group,
                example_id=eid,
                title=title,
                topics=topics,
                source_path=rel,
                counterpart_id=counterpart,
            )
        )

    # Unit test block in docs/manual/02-toolchain.md (shares module name `main` with panic example).
    unit_test_group = next(
        (
            grp
            for (rel, _line), grp in sorted(by_file_line.items())
            if rel == "docs/manual/02-toolchain.md" and 'test "adds two numbers"' in grp[-1].code
        ),
        None,
    )
    if unit_test_group is None:
        raise RuntimeError("docs/manual/02-toolchain.md unit test block not found")
    examples.append(
        build_entry_from_group(
            unit_test_group,
            example_id="testing/unit-tests",
            title="Inline test declarations with assert and panics",
            topics=["testing"],
            source_path="docs/manual/02-toolchain.md",
        )
    )

    # 3. Standalone files from examples/
    examples.extend(
        [
            build_entry_from_file(
                "examples/memory/borrowing_from.agni",
                example_id="borrowing/returned-borrows-file",
                title="Shared and mutable borrows with returned borrow from input",
                topics=["borrowing", "methods"],
                expected_result="exit:0",
            ),
            build_entry_from_file(
                "examples/errors/fails_try.agni",
                example_id="errors/borrowed-results-file",
                title="Fallible functions with fails, try propagation, and match",
                topics=["errors", "borrowing"],
                expected_result="exit:0",
            ),
            build_entry_from_file(
                "examples/data/enums_match.agni",
                example_id="optionals/borrowed-enums-file",
                title="Enums with unit and payload variants and exhaustive match",
                topics=["optionals", "borrowing"],
                expected_result="exit:0",
            ),
            build_entry_from_file(
                "examples/memory/ownership_move.agni",
                example_id="ownership/ownership-file",
                title="Owned counter factory, mutation, and move",
                topics=["ownership", "methods"],
                expected_result="exit:42",
            ),
        ]
    )

    # 4. Exact verified 2026 feature examples extracted from tests/integration/test_oo_and_migration.py
    lit_specs = [
        (
            "tests/integration/test_oo_and_migration.py",
            "module v08_ok;",
            "defaults/direct-and-indirect",
            "Parameter defaults on direct calls vs full-arity function pointers",
            ["defaults", "generics"],
            "exit:0",
        ),
        (
            "tests/integration/test_oo_and_migration.py",
            "module v01_ok;",
            "defaults/trailing-constants",
            "Trailing constant parameter defaults and zero-arg calls",
            ["defaults"],
            "exit:0",
        ),
        (
            "tests/integration/test_oo_and_migration.py",
            "module examples::living;",
            "delegation/field-forward",
            "Interface composition and explicit field delegation",
            ["delegation", "methods"],
            "exit:0",
        ),
        (
            "tests/integration/test_oo_and_migration.py",
            "module examples::wrappers;",
            "inference/contextual-wrappers",
            "Field shorthand, contextual .create calls, and delegation overrides",
            ["inference", "delegation", "methods"],
            "exit:0",
        ),
    ]
    for rel_path, header, eid, title, topics, expected in lit_specs:
        code, lineno = extract_python_string_literal(rel_path, header)
        name = f"{eid.replace('/', '_')}.agni"
        files = [{"name": name, "content": code}]
        mod_name = extract_module_name(code)
        examples.append(
            {
                "id": eid,
                "title": title,
                "topics": topics,
                "symbol_ids": extract_symbol_ids(mod_name, files),
                "source_anchor": f"{rel_path}:{lineno}",
                "entry_file": name,
                "files": files,
                "language_mode": "2026",
                "verification_mode": "executed",
                "expected_result": expected,
                "counterpart_id": None,
                "prerequisites": [],
                "targets": ["*"],
                "sha256": sha256_files(files),
            }
        )

    # Sort deterministically by id and assert uniqueness.
    ids = [e["id"] for e in examples]
    if len(ids) != len(set(ids)):
        dups = sorted({i for i in ids if ids.count(i) > 1})
        raise RuntimeError(f"Duplicate example IDs: {dups}")
    return sorted(examples, key=lambda e: e["id"])


def build_guide() -> dict[str, Any]:
    topics: list[dict[str, Any]] = [
        {
            "id": "basics",
            "title": "Functions, let/var, and explicit return",
            "summary": "Write `: ReturnType`, `let` for immutable bindings, `var` for mutable ones, and explicit `return` or `=> expr`.",
            "idiom": "fn add(a: i32, b: i32): i32 => a + b;\nvar total = add(40, 2);\nreturn total;",
            "modes": {
                "2026": "language = \"2026\" is default: `fn T::create()`, `Enum::variant`, implicit receivers, field shorthand.",
                "legacy": "language = \"legacy\": `fn T.create()`, `Enum.variant`, explicit `self: &Self`, `struct S impl I`.",
            },
            "mistake": "Implicit tail return (`a + b` without `return`) is E0003; write `return a + b;` or `=> a + b;`.",
            "capability_ids": ["scalar_functions", "if"],
            "manual_links": ["docs/manual/01-tour.md", "docs/manual/03-types.md"],
            "example_ids": ["basics/functions", "basics/mode-2026", "negative/tail-return"],
            "related_topics": ["methods", "migration", "inference"],
        },
        {
            "id": "modules",
            "title": "Modules, imports, and re-exports",
            "summary": "Start every file with `module a::b;` matching its path under the module root; use `pub import` to re-export.",
            "idiom": "module geo;\npub import geo::shapes::area;",
            "modes": {},
            "mistake": "Missing or mismatched `module` path fails with E0110/E0112; import a module or symbol explicitly.",
            "capability_ids": ["local_modules", "target_conditions"],
            "manual_links": ["docs/manual/10-modules.md", "docs/manual/12-targets.md"],
            "example_ids": ["modules/reexports"],
            "related_topics": ["basics", "testing"],
        },
        {
            "id": "methods",
            "title": "Structs, methods, and interfaces",
            "summary": "Declare conformance on the type head (`struct T: I`) and define flat module-scope `fn`/`mut fn`/`move fn` methods.",
            "idiom": "struct Square: Shape { side: i32; }\nfn Square::create(side: i32): Square => Square { side };\nfn Square.area(): i32 => self.side * self.side;",
            "modes": {
                "2026": "`struct S: I`, `fn S::make()`, implicit `fn`/`mut fn`/`move fn` receivers; keep `impl` on backed/C/conditional/foreign conformances.",
                "legacy": "`struct S impl I`, `fn S.make()`, explicit `self: &Self` / `&mut Self` / `Self`.",
            },
            "mistake": "Rust `impl I for T {}` and `unsafe impl I for T {}` are E0003; use `struct T: I` or `struct T: unsafe I`.",
            "capability_ids": ["native_methods", "interfaces", "value_structs"],
            "manual_links": ["docs/manual/04-structs-methods.md", "docs/manual/16-operators.md"],
            "example_ids": ["methods/interfaces", "methods/unsafe-interface", "negative/impl-block"],
            "related_topics": ["delegation", "generics", "defaults", "migration"],
        },
        {
            "id": "errors",
            "title": "Fallible calls with fails and try",
            "summary": "Return `T fails E` with `ok(v)`/`err(e)` and propagate with prefix `try`. Wrap child errors using `variant wraps ChildError`.",
            "idiom": "fn load(n: i32): i32 fails LoadError {\n    let v = try parse(n);\n    return ok(v + 2);\n}",
            "modes": {},
            "mistake": "Postfix `f()?` is E0003; write prefix `try f()`. Unhandled results are E0301; bare `return v;` is E0102.",
            "capability_ids": ["typed_results", "borrowed_result_handling"],
            "manual_links": ["docs/manual/09-errors.md"],
            "example_ids": [
                "errors/fails-try",
                "errors/basics",
                "errors/wraps",
                "errors/inspect-borrowed",
                "errors/borrowed-results-file",
                "negative/postfix-question",
                "negative/unhandled-result",
                "negative/try-outside-fallible",
                "negative/duplicate-wraps",
                "negative/defer-try",
            ],
            "related_topics": ["optionals", "ownership", "linear"],
        },
        {
            "id": "optionals",
            "title": "Optionals, enums, match, and defer",
            "summary": "Use `T?` with `null`, `if let`, and `??`; match tagged enums exhaustively with `.variant` arms; register cleanup with `defer`.",
            "idiom": "if let v = find(true) { total += v; }\nlet fallback = find(false) ?? 1;\nmatch e { .quit => 0, .damage { amount } => amount }",
            "modes": {
                "2026": "Construct variants with `Enum::variant`; pattern-match with `.variant`.",
                "legacy": "Construct variants with `Enum.variant`; pattern-match with `.variant`.",
            },
            "mistake": "`match` on optionals is unsupported (E0003); use `if let` or `??`.",
            "capability_ids": ["optional_values", "tagged_enums", "value_match_block_arms"],
            "manual_links": ["docs/manual/08-optionals-enums.md", "docs/manual/07-cleanup.md"],
            "example_ids": ["optionals/control-defer", "optionals/borrowed-enums-file", "ownership/defer-order"],
            "related_topics": ["errors", "borrowing", "ownership"],
        },
        {
            "id": "ownership",
            "title": "Ownership: own, new, move, and drop",
            "summary": "Allocate owned values with `new T { .. }`, pass/assign move types with explicit `move`, and clean up via `drop fn T(self: &mut T)`.",
            "idiom": "let c = new Counter { value: 42 };\nlet moved = move c;\nreturn consume(move moved);",
            "modes": {},
            "mistake": "Omitting `move` on a move-type binding assignment or call is E0205; using a moved binding is E0201.",
            "capability_ids": ["owning_allocations", "automatic_cleanup"],
            "manual_links": ["docs/manual/05-ownership.md", "docs/manual/07-cleanup.md"],
            "example_ids": [
                "ownership/move-transfer",
                "ownership/basics",
                "ownership/return-field",
                "ownership/partial-move",
                "ownership/destructor",
                "ownership/defer-order",
                "ownership/ownership-file",
                "negative/implicit-move",
                "negative/use-after-move",
                "negative/maybe-moved",
            ],
            "related_topics": ["borrowing", "linear", "errors"],
        },
        {
            "id": "borrowing",
            "title": "Borrows, from clauses, and ref struct",
            "summary": "Use `from a` / `from a, b` to name returned borrow sources instead of lifetimes; store references by value only in `ref struct`/`ref enum`.",
            "idiom": "fn pricier(a: &Item, b: &Item): &Item from a, b {\n    return if (a.cost > b.cost) a else b;\n}",
            "modes": {},
            "mistake": "Returning a local borrow or wrong source is E0204; conflicting live loan access is E0202; `&T` in an ordinary struct is E0207.",
            "capability_ids": ["shared_references", "returned_borrows", "ref_structs"],
            "manual_links": ["docs/manual/06-borrowing.md"],
            "example_ids": [
                "borrowing/returned-view",
                "borrowing/basics",
                "borrowing/from-input",
                "borrowing/two-sources",
                "borrowing/ref-struct",
                "borrowing/ref-generic-param",
                "borrowing/returned-borrows-file",
                "negative/borrow-conflict",
                "negative/dangling-borrow",
                "negative/ref-struct-storage",
                "negative/plain-generic-borrow",
            ],
            "related_topics": ["ownership", "generics", "async"],
        },
        {
            "id": "linear",
            "title": "Linear types that must be consumed",
            "summary": "Mark must-use obligations `linear struct`; consume them on every normal exit, while error exits run normal cleanup.",
            "idiom": "linear struct Txn { amount: u32; }\nmove fn Txn.commit(ledger: &mut Ledger) { ledger.total += self.amount; }",
            "modes": {},
            "mistake": "Letting a live linear value exit scope unconsumed is E0208; async frames holding a linear value need a rollback `drop fn`.",
            "capability_ids": ["linear_types"],
            "manual_links": ["docs/manual/07-cleanup.md", "docs/manual/26-async.md"],
            "example_ids": [
                "linear/must-consume",
                "linear/rollback-commit",
                "negative/linear-unconsumed",
                "negative/async-linear-no-drop",
            ],
            "related_topics": ["ownership", "errors", "async"],
        },
        {
            "id": "collections",
            "title": "Collections, slices, params, and arenas",
            "summary": "Use `std::collection::ArrayList<T>`, `HashMap`, `HashSet`, `Slice<T>`/`SliceMut<T>`, `params values: Slice<T>`, and `Arena`.",
            "idiom": "var xs = ArrayList<i32>::new();\ntry xs.try_push(42);\nlet last = xs.pop() ?? 0;",
            "modes": {
                "2026": "Construct with `ArrayList<i32>::new()`, `Arena::new(...)`.",
                "legacy": "Construct with `ArrayList<i32>.new()`, `Arena.new(...)`.",
            },
            "mistake": "Holding an element borrow across `xs.push(...)` is E0202 because growth may reallocate.",
            "capability_ids": ["allocators", "fixed_arrays"],
            "manual_links": ["docs/manual/19-collections.md", "docs/manual/11-arrays-views.md"],
            "example_ids": [
                "collections/array-list",
                "collections/lists-basics",
                "collections/owned-elements",
                "collections/try-push",
                "collections/hash-map",
                "collections/hash-set",
                "negative/borrow-across-push",
            ],
            "related_topics": ["strings", "ownership", "borrowing", "errors"],
        },
        {
            "id": "strings",
            "title": "StringView and owned std::string::String",
            "summary": "String literals are UTF-8 `StringView`; import `std::string::String` for owned heap text and `std::string::StringView` to name views.",
            "idiom": "import std::string::String;\nlet name = String::from(\"abc\");\nlet bytes = name.as_view().bytes();",
            "modes": {},
            "mistake": "Rust `str` is not a type name; use `StringView` (borrowed UTF-8) or `std::string::String` (owned).",
            "capability_ids": ["text_views", "owned_text"],
            "manual_links": ["docs/manual/03-types.md"],
            "example_ids": ["strings/string-views", "strings/owned-string", "collections/array-list"],
            "related_topics": ["collections", "borrowing", "ownership"],
        },
        {
            "id": "generics",
            "title": "Generics, associated types, and closures",
            "summary": "Bound generics with `T: Interface`, pass `ref T` when borrows are allowed, and prefer explicit `fn(x: T): R => ...` closures.",
            "idiom": "fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 => f(x);\nlet add = fn(v: i32): i32 => v + 1;",
            "modes": {
                "2026": "Call receiver-less requirements with `T::make(x)` and explicit associated types `type Counter::Item = T;`.",
                "legacy": "Legacy mode used `T.make(x)` and `type Counter.Item = T;`.",
            },
            "mistake": "Repeating owner generic parameters (`fn S.get<T>()`) is E0101; methods already inherit `S<T>`'s type parameters.",
            "capability_ids": ["generic_functions", "const_generics", "anonymous_functions"],
            "manual_links": ["docs/manual/04-structs-methods.md", "docs/manual/18-closures.md"],
            "example_ids": [
                "generics/associated-types",
                "closures/fn-bounds",
                "methods/interfaces",
                "borrowing/ref-generic-param",
                "negative/plain-generic-borrow",
            ],
            "related_topics": ["methods", "inference", "borrowing", "defaults"],
        },
        {
            "id": "async",
            "title": "Async functions, pinning, and cancellation",
            "summary": "Declare `async fn`, suspend with `await`, and keep non-awaitable guards (`@task::not_across_await`) out of suspension points.",
            "idiom": "async fn work(x: i32): i32 {\n    let v = await step(x);\n    return v + 1;\n}",
            "modes": {},
            "mistake": "`await` outside `async fn` is E0920; moving pinned state is E0211; holding a guard across `await` is E0923.",
            "capability_ids": ["async_functions"],
            "manual_links": ["docs/manual/26-async.md"],
            "example_ids": [
                "async/async-fn",
                "async/frame-borrow",
                "negative/await-in-sync",
                "negative/await-non-operation",
                "negative/pin-move",
                "negative/guard-across-await",
                "negative/async-linear-no-drop",
            ],
            "related_topics": ["borrowing", "linear", "ownership"],
        },
        {
            "id": "interop",
            "title": "Unsafe code, raw pointers, and C interop",
            "summary": "Isolate raw pointer derefs and `extern C fn` calls in `unsafe { }`; take raw addresses with `&raw mut x`.",
            "idiom": "@link::name(\"abs\")\nextern C fn c_abs(x: c_int): c_int;\nunsafe { let r = c_abs(-4); }",
            "modes": {},
            "mistake": "Calling `unsafe fn` or dereferencing `T*` outside `unsafe { }` is E0830; `&raw` on a non-place is E0836.",
            "capability_ids": ["c_abi", "raw_pointers", "binding_generation"],
            "manual_links": ["docs/manual/14-unsafe-raw-memory.md", "docs/manual/17-c-interop.md"],
            "example_ids": ["interop/unsafe-c", "methods/unsafe-interface"],
            "related_topics": ["methods", "ownership"],
        },
        {
            "id": "testing",
            "title": "Unit tests, panic tests, and test programs",
            "summary": "Write inline `test \"name\" { assert(...); }` blocks (or `panics P0001`) alongside code; run everything with `agni test`.",
            "idiom": "test \"adds\" {\n    assert(add(1, 2) == 3);\n}",
            "modes": {},
            "mistake": "Duplicate test names in one module fail with E0880; `agni test` runs both unit tests and `tests/*.agni` programs.",
            "capability_ids": ["packages", "json_diagnostics"],
            "manual_links": ["docs/manual/02-toolchain.md"],
            "example_ids": ["testing/unit-tests", "testing/smoke-program"],
            "related_topics": ["basics", "modules"],
        },
        {
            "id": "defaults",
            "title": "Trailing constant parameter defaults",
            "summary": "Functions and inherent methods may supply trailing constant defaults for direct calls only; no named arguments exist.",
            "idiom": "fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;\nlet f: fn(i32, i32, i32): bool = in_range;",
            "modes": {
                "2026": "Trailing constant defaults supported on functions and inherent methods (direct calls only).",
                "legacy": "Defaults are a 2026 language feature.",
            },
            "mistake": "Function values, callbacks, and interface requirements require full arity (short pointer type is E0102).",
            "capability_ids": ["native_methods", "scalar_functions"],
            "manual_links": ["docs/manual/04-structs-methods.md"],
            "example_ids": ["defaults/direct-and-indirect", "defaults/trailing-constants", "basics/mode-2026"],
            "related_topics": ["methods", "generics", "inference"],
        },
        {
            "id": "inference",
            "title": "Contextual inference and struct shorthand",
            "summary": "Omit redundant type arguments, use `Point { x, y }` field shorthand, and write `.create(v)` when expected type is known.",
            "idiom": "fn Point::create(x: i32, y: i32): Point => Point { x, y };\nlet origin: Point = .create(100, 0);",
            "modes": {
                "2026": "Contextual `.create(...)` calls, `Point { x, y }` shorthand, and bidirectional generic inference.",
                "legacy": "Write explicit `Point { x: x, y: y }` and `Point.create(...)`.",
            },
            "mistake": "Do not recommend generic `_` placeholders in type or call slots; keep explicit `fn(...)` closures portable.",
            "capability_ids": ["generic_functions", "value_structs", "anonymous_functions"],
            "manual_links": ["docs/manual/04-structs-methods.md", "docs/manual/18-closures.md"],
            "example_ids": ["inference/contextual-wrappers", "basics/mode-2026", "defaults/direct-and-indirect"],
            "related_topics": ["basics", "generics", "delegation", "defaults"],
        },
        {
            "id": "delegation",
            "title": "Interface composition and field delegation",
            "summary": "Compose super-interfaces with `interface Living: Damageable, Healable` and forward conformance via `struct Player: Living(health)`.",
            "idiom": "interface Living: Damageable, Healable {}\nstruct Player: Living(health) { health: Health; }",
            "modes": {
                "2026": "Direct composition `:` and field delegation `I(field)` with optional method overrides.",
                "legacy": "Legacy mode requires manual forwarding methods and standalone `impl` statements.",
            },
            "mistake": "Do not use `+` or field delegation inside an `interface` parent list; use comma-separated super-interfaces.",
            "capability_ids": ["interfaces", "native_methods"],
            "manual_links": ["docs/manual/04-structs-methods.md"],
            "example_ids": ["delegation/field-forward", "inference/contextual-wrappers", "basics/mode-2026"],
            "related_topics": ["methods", "inference", "migration"],
        },
        {
            "id": "migration",
            "title": "Migrating legacy code to language = \"2026\"",
            "summary": "Preview mechanical rewrites with `agni fix --migrate=oo-syntax --dry-run`, apply with `--apply`, then run `fmt`/`check`/`test`.",
            "idiom": "agni fix --migrate=oo-syntax --dry-run\nagni fix --migrate=oo-syntax --apply\nagni fmt && agni check && agni test",
            "modes": {
                "2026": "Default mode: `::` type access, `struct S: I`, implicit receivers, `Point { x, y }`, `.create(...)`.",
                "legacy": "Opt in temporarily via `language = \"legacy\"` in `agni.toml` or `--language=legacy` on CLI.",
            },
            "mistake": "Keep explicit receivers for `pin self`, `drop fn`, field-scoped views, and `impl` for backed/C/conditional conformances.",
            "capability_ids": ["formatter", "native_methods", "interfaces"],
            "manual_links": ["docs/manual/04-structs-methods.md", "docs/manual/02-toolchain.md"],
            "example_ids": ["basics/mode-2026", "delegation/field-forward", "inference/contextual-wrappers"],
            "related_topics": ["basics", "methods", "delegation", "defaults"],
        },
    ]

    topic_ids = [t["id"] for t in topics]
    if topic_ids != ORDERED_TOPICS:
        raise RuntimeError(f"Topic order mismatch: {topic_ids!r} != {ORDERED_TOPICS!r}")

    return {
        "schema_version": SCHEMA_VERSION,
        "root": {
            "title": "Agni Agent Guide (language = \"2026\" default)",
            "summary": "Value-oriented systems language with explicit return, ownership/borrowing (`own`/`move`/`from`), `fails`/`try` errors, and flat `fn T.m` methods.",
            "rules": [
                "Use `: ReturnType`, `let` (immutable), `var` (mutable), and explicit `return` or `=> expr`.",
                "Mode 2026 is default: `Type::create()`, `Enum::variant`, `struct S: I`, implicit `fn`/`mut fn`/`move fn` receivers.",
                "Use `struct S: I` + module-scope `fn S.m()`, never Rust `impl I for S`.",
                "Errors use `fails E`, `ok(v)`/`err(e)`, `wraps`, and prefix `try f()` (never postfix `?`).",
                "Move types require explicit `move` on transfer; return owned bindings directly without redundant `move`.",
                "Returned borrows declare sources with `from a` / `from a, b`; store refs only in `ref struct`/`ref enum`.",
                "Use `T?`, `null`, `if let`, `??`; do not `match` on optionals.",
                "Prefer explicit `fn(x: T): R => ...` closures; never emit generic `_` placeholders.",
                "Trailing constant defaults apply to direct calls only; no named arguments.",
            ],
            "workflow": [
                "agni check FILE.agni --format json",
                "agni explain E0205",
                "agni capabilities --format json",
                "agni fix --migrate=oo-syntax --dry-run",
            ],
            "topics": ORDERED_TOPICS,
        },
        "aliases": dict(sorted(ALIASES.items())),
        "topics": topics,
    }


def build_explain_links() -> dict[str, Any]:
    links: dict[str, dict[str, list[str]]] = {
        "E0003": {
            "guide_topics": ["basics", "methods", "errors", "optionals"],
            "example_ids": ["negative/tail-return", "negative/impl-block", "negative/postfix-question"],
        },
        "E0101": {
            "guide_topics": ["methods", "generics"],
            "example_ids": ["methods/interfaces", "generics/associated-types"],
        },
        "E0102": {
            "guide_topics": ["basics", "errors", "defaults"],
            "example_ids": ["errors/fails-try", "defaults/direct-and-indirect"],
        },
        "E0104": {
            "guide_topics": ["basics", "methods", "borrowing"],
            "example_ids": ["basics/functions", "borrowing/basics"],
        },
        "E0106": {
            "guide_topics": ["borrowing", "ownership"],
            "example_ids": ["borrowing/basics", "ownership/move-transfer"],
        },
        "E0110": {
            "guide_topics": ["modules"],
            "example_ids": ["modules/reexports"],
        },
        "E0201": {
            "guide_topics": ["ownership"],
            "example_ids": ["negative/use-after-move", "ownership/move-transfer"],
        },
        "E0202": {
            "guide_topics": ["borrowing", "collections"],
            "example_ids": ["negative/borrow-conflict", "negative/borrow-across-push", "borrowing/basics"],
        },
        "E0203": {
            "guide_topics": ["ownership"],
            "example_ids": ["negative/maybe-moved", "ownership/move-transfer"],
        },
        "E0204": {
            "guide_topics": ["borrowing"],
            "example_ids": ["negative/dangling-borrow", "borrowing/from-input", "borrowing/returned-view"],
        },
        "E0205": {
            "guide_topics": ["ownership"],
            "example_ids": ["negative/implicit-move", "ownership/move-transfer"],
        },
        "E0206": {
            "guide_topics": ["ownership"],
            "example_ids": ["ownership/partial-move", "ownership/destructor"],
        },
        "E0207": {
            "guide_topics": ["borrowing"],
            "example_ids": ["negative/ref-struct-storage", "borrowing/ref-struct"],
        },
        "E0208": {
            "guide_topics": ["linear", "async"],
            "example_ids": ["negative/linear-unconsumed", "negative/async-linear-no-drop", "linear/must-consume"],
        },
        "E0211": {
            "guide_topics": ["async", "ownership"],
            "example_ids": ["negative/pin-move", "async/frame-borrow"],
        },
        "E0213": {
            "guide_topics": ["borrowing", "generics"],
            "example_ids": ["negative/plain-generic-borrow", "borrowing/ref-generic-param"],
        },
        "E0301": {
            "guide_topics": ["errors"],
            "example_ids": ["negative/unhandled-result", "errors/basics"],
        },
        "E0302": {
            "guide_topics": ["errors"],
            "example_ids": ["negative/try-outside-fallible", "errors/fails-try"],
        },
        "E0303": {
            "guide_topics": ["errors", "optionals"],
            "example_ids": ["negative/defer-try", "ownership/defer-order"],
        },
        "E0304": {
            "guide_topics": ["errors"],
            "example_ids": ["negative/duplicate-wraps", "errors/wraps"],
        },
        "E0414": {
            "guide_topics": ["methods", "generics", "collections"],
            "example_ids": ["methods/interfaces", "closures/fn-bounds"],
        },
        "E0422": {
            "guide_topics": ["methods", "interop"],
            "example_ids": ["methods/unsafe-interface"],
        },
        "E0423": {
            "guide_topics": ["generics"],
            "example_ids": ["closures/fn-bounds"],
        },
        "E0830": {
            "guide_topics": ["interop"],
            "example_ids": ["interop/unsafe-c"],
        },
        "E0836": {
            "guide_topics": ["interop"],
            "example_ids": ["interop/unsafe-c"],
        },
        "E0920": {
            "guide_topics": ["async"],
            "example_ids": ["negative/await-in-sync", "async/async-fn"],
        },
        "E0921": {
            "guide_topics": ["async"],
            "example_ids": ["negative/await-non-operation", "async/async-fn"],
        },
        "E0923": {
            "guide_topics": ["async"],
            "example_ids": ["negative/guard-across-await", "async/frame-borrow"],
        },
        "F0001": {
            "guide_topics": ["migration", "basics"],
            "example_ids": ["basics/mode-2026"],
        },
        "W0925": {
            "guide_topics": ["basics", "interop"],
            "example_ids": ["basics/functions"],
        },
        "W0928": {
            "guide_topics": ["errors"],
            "example_ids": ["errors/basics", "errors/fails-try"],
        },
        "W0933": {
            "guide_topics": ["borrowing"],
            "example_ids": ["borrowing/from-input"],
        },
        "W0934": {
            "guide_topics": ["generics"],
            "example_ids": ["closures/fn-bounds"],
        },
        "W0939": {
            "guide_topics": ["ownership"],
            "example_ids": ["ownership/return-field"],
        },
        "W0972": {
            "guide_topics": ["testing", "modules"],
            "example_ids": ["modules/reexports"],
        },
        "W0975": {
            "guide_topics": ["errors"],
            "example_ids": ["errors/borrowed-results-file", "errors/basics"],
        },
        "W0976": {
            "guide_topics": ["methods", "defaults"],
            "example_ids": ["defaults/trailing-constants", "methods/interfaces"],
        },
        "W0977": {
            "guide_topics": ["optionals", "methods"],
            "example_ids": ["optionals/control-defer"],
        },
    }
    return {
        "schema_version": SCHEMA_VERSION,
        "links": dict(sorted(links.items())),
    }


def validate_all(
    guide: dict[str, Any],
    examples_doc: dict[str, Any],
    explain_links: dict[str, Any],
) -> None:
    capability_ids = load_capability_ids()
    diag_codes = load_diagnostic_codes()
    topic_set = {t["id"] for t in guide["topics"]}
    example_map = {e["id"]: e for e in examples_doc["examples"]}

    # Validate aliases
    for alias, target in guide["aliases"].items():
        if target not in topic_set:
            raise ValueError(f"alias {alias!r} targets unknown topic {target!r}")

    # Validate topics
    for topic in guide["topics"]:
        tid = topic["id"]
        for cap in topic["capability_ids"]:
            if cap not in capability_ids:
                raise ValueError(f"topic {tid!r} references unknown capability_id {cap!r}")
        for link in topic["manual_links"]:
            file_part = link.split("#", 1)[0]
            target = ROOT / file_part
            if not target.is_file() or not target.resolve().is_relative_to(DOCS_MANUAL_DIR.resolve()):
                raise ValueError(f"topic {tid!r} manual_link missing or outside docs/manual: {link!r}")
        for eid in topic["example_ids"]:
            if eid not in example_map:
                raise ValueError(f"topic {tid!r} references unknown example_id {eid!r}")
        for rel in topic["related_topics"]:
            if rel not in topic_set:
                raise ValueError(f"topic {tid!r} references unknown related_topic {rel!r}")
        if not topic["example_ids"]:
            raise ValueError(f"topic {tid!r} must reference at least one example_id")

    # Validate example topics and counterpart_id
    for ex in examples_doc["examples"]:
        for tid in ex["topics"]:
            if tid not in topic_set:
                raise ValueError(f"example {ex['id']!r} references unknown topic {tid!r}")
        cp = ex["counterpart_id"]
        if cp is not None and cp not in example_map:
            raise ValueError(f"example {ex['id']!r} counterpart_id {cp!r} missing")
        if ex["verification_mode"] not in ("executed", "checked", "expected_rejection"):
            raise ValueError(f"example {ex['id']!r} invalid verification_mode {ex['verification_mode']!r}")
        if ex["sha256"] != sha256_files(ex["files"]):
            raise ValueError(f"example {ex['id']!r} sha256 mismatch")

    # Validate explain_links
    required_codes = {
        "E0003", "E0101", "E0102", "E0106", "E0110", "E0201", "E0202", "E0204",
        "E0205", "E0208", "E0422", "E0830", "E0836", "F0001", "W0925", "W0928",
        "W0972", "W0975", "W0976", "W0977",
    }
    missing_req = required_codes - set(explain_links["links"])
    if missing_req:
        raise ValueError(f"explain_links missing required codes: {sorted(missing_req)}")
    for code, entry in explain_links["links"].items():
        if code not in diag_codes:
            raise ValueError(f"explain_links code {code!r} not in src/diagnostic_index.inc")
        for tid in entry["guide_topics"]:
            if tid not in topic_set:
                raise ValueError(f"explain_links[{code!r}] unknown guide_topic {tid!r}")
        for eid in entry["example_ids"]:
            if eid not in example_map:
                raise ValueError(f"explain_links[{code!r}] unknown example_id {eid!r}")


OPTIONAL_STD_FILES = ("std-index.json", "std-coverage.json")


def generate_payloads(extra_files: dict[str, bytes] | None = None) -> dict[str, bytes]:
    guide = build_guide()
    examples_doc = {
        "schema_version": SCHEMA_VERSION,
        "examples": collect_examples(),
    }
    explain_links = build_explain_links()
    validate_all(guide, examples_doc, explain_links)

    raw_files: dict[str, bytes] = {
        "guide.json": canonical_json(guide).encode("utf-8"),
        "examples.json": canonical_json(examples_doc).encode("utf-8"),
        "explain_links.json": canonical_json(explain_links).encode("utf-8"),
    }
    manifest_files: dict[str, bytes] = dict(raw_files)
    if extra_files:
        for name, data in sorted(extra_files.items()):
            manifest_files[name] = data
    bundle = {
        "schema_version": SCHEMA_VERSION,
        "generator_version": GENERATOR_VERSION,
        "files": {
            name: {"sha256": sha256_bytes(data), "bytes": len(data)}
            for name, data in sorted(manifest_files.items())
        },
    }
    raw_files["bundle.json"] = canonical_json(bundle).encode("utf-8")
    return raw_files


def read_existing_std_files(out_dir: Path) -> dict[str, bytes]:
    present: dict[str, bytes] = {}
    for name in OPTIONAL_STD_FILES:
        path = out_dir / name
        if path.is_file():
            present[name] = path.read_bytes()
    return present


def emit_std_index(agni_bin: Path, out_dir: Path) -> dict[str, bytes]:
    out_dir.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        [str(agni_bin), "api", "--emit-std-index", "--out-dir", str(out_dir)],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
    )
    if result.returncode != 0:
        raise RuntimeError(
            f"{agni_bin} api --emit-std-index exited {result.returncode}\n"
            f"stdout: {result.stdout}\nstderr: {result.stderr}"
        )
    emitted: dict[str, bytes] = {}
    for name in OPTIONAL_STD_FILES:
        path = out_dir / name
        if not path.is_file():
            raise RuntimeError(f"expected emitted file missing: {path}")
        emitted[name] = path.read_bytes()
    return emitted


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Generate or check data/agents/*.json bundle.")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help="Output directory (default: data/agents)")
    parser.add_argument("--check", action="store_true", help="Fail if files on disk differ from generated output")
    parser.add_argument(
        "--agni-bin",
        type=Path,
        default=None,
        help="Optional path to agni binary to emit std-index.json and std-coverage.json",
    )
    args = parser.parse_args(argv)

    out_dir: Path = args.out
    if args.check:
        extra_files = read_existing_std_files(out_dir)
        payloads = generate_payloads(extra_files)
        drifted: list[str] = []
        for name, expected in sorted(payloads.items()):
            path = out_dir / name
            if not path.is_file():
                drifted.append(f"missing: {path}")
            elif path.read_bytes() != expected:
                drifted.append(f"drift: {path}")
        bundle_path = out_dir / "bundle.json"
        if bundle_path.is_file():
            try:
                on_disk_bundle = json.loads(bundle_path.read_text(encoding="utf-8"))
                recorded = on_disk_bundle.get("files", {})
            except (OSError, json.JSONDecodeError, AttributeError):
                recorded = {}
            for name in OPTIONAL_STD_FILES:
                if name in recorded:
                    path = out_dir / name
                    entry = recorded[name]
                    if not path.is_file():
                        drifted.append(f"missing: {path}")
                    else:
                        data = path.read_bytes()
                        if entry.get("sha256") != sha256_bytes(data) or entry.get("bytes") != len(data):
                            drifted.append(f"drift: {path}")
        if drifted:
            for item in drifted:
                print(item, file=sys.stderr)
            return 1
        return 0

    if args.agni_bin is not None:
        extra_files = emit_std_index(args.agni_bin, out_dir)
    else:
        extra_files = read_existing_std_files(out_dir)
    payloads = generate_payloads(extra_files)

    out_dir.mkdir(parents=True, exist_ok=True)
    for name, data in sorted(payloads.items()):
        (out_dir / name).write_bytes(data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

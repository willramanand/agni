"""Tests for L11.2 (`clynx fix --migrate <id|all>`) fix-it migration engine."""

import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS))  # CTest runs with isolated Python (-I).
from schema_check import validate

ROOT = TESTS.parent
SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))

CLYNX_EXE = Path(sys.argv[1]).resolve()
CLYNXC_EXE = Path(sys.argv[2]).resolve()
WORK_ROOT = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged_env = dict(os.environ)
    merged_env.setdefault("CLYNX_DAEMON", "off")
    merged_env.setdefault("CLYNX_COLOR", "never")
    if env:
        merged_env.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged_env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=120,
    )
    if expected is not None:
        if proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
    return proc


def slug_heading(heading: str) -> str:
    s = heading.strip().lower()
    s = re.sub(r"[^a-z0-9\- ]+", "", s)
    return s.replace(" ", "-")


def migration_doc_anchors() -> set[str]:
    text = (ROOT / "docs/migration/language.md").read_text(encoding="utf-8")
    anchors = set()
    for line in text.splitlines():
        m = re.match(r"^#{1,6}\s+(.+?)\s*$", line)
        if m:
            anchors.add(slug_heading(m.group(1)))
    return anchors


def envelope_1_2(status="error", diagnostics=()):
    return {
        "schema_version": "1.2",
        "language_version": "0.1",
        "compiler_version": "0.4.1-prototype",
        "command": "check",
        "status": status,
        "target": "windows-x64",
        "checks": {"syntax": "passed", "types": "failed", "ownership": "not_run"},
        "diagnostics": list(diagnostics),
    }


def make_span(file_path: Path, text: bytes, needle: bytes):
    start = text.index(needle)
    end = start + len(needle)
    prefix = text[:start]
    line = 1 + prefix.count(b"\n")
    col = 1 + len(prefix.rsplit(b"\n", 1)[-1])
    end_prefix = text[:end]
    end_line = 1 + end_prefix.count(b"\n")
    end_col = 1 + len(end_prefix.rsplit(b"\n", 1)[-1])
    return {
        "file": str(file_path),
        "start_byte": start,
        "end_byte": end,
        "start_line": line,
        "start_column": col,
        "end_line": end_line,
        "end_column": end_col,
    }


class MigrateFixitTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        self._tmp = tempfile.TemporaryDirectory(
            prefix="migrate-fixit-", dir=str(WORK_ROOT) if WORK_ROOT else None
        )
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def new_app(self, name="app"):
        app = self.tmp / name
        run_cmd(CLYNX_EXE, "new", app, "--offline")
        return app

    def test_cli_validation_and_regular_fix_backward_compat(self):
        app = self.new_app("cli_val")
        manifest = app / "clynx.toml"

        bad_id = run_cmd(CLYNX_EXE, "fix", "--migrate", "L999", "--manifest-path", manifest, "--offline", expected=1)
        self.assertIn("PKG0001", bad_id.stderr)
        self.assertIn("L7.12", bad_id.stderr)
        self.assertIn("all", bad_id.stderr)

        both_flags = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "all", "--dry-run", "--apply", "--manifest-path", manifest, "--offline", expected=1
        )
        self.assertIn("PKG0001", both_flags.stderr)

        wrong_cmd = run_cmd(CLYNX_EXE, "check", "--migrate", "all", "--manifest-path", manifest, "--offline", expected=1)
        self.assertIn("PKG0001", wrong_cmd.stderr)

        orphan_diag = run_cmd(
            CLYNX_EXE, "fix", "--diagnostics-json", self.tmp / "none.json", "--manifest-path", manifest, "--offline", expected=1
        )
        self.assertIn("PKG0001", orphan_diag.stderr)

        # Without --migrate, regular `clynx fix` keeps PKG0010 error bailout on compile errors.
        main_cx = app / "src" / "main.cx"
        original = b"module main;\nstruct Box { x: i32; }\nfn take(b: own Box) {}\nfn main() { let b = new Box { x: 1 }; take(b); }\n"
        main_cx.write_bytes(original)
        plain_fix = run_cmd(CLYNX_EXE, "fix", "--manifest-path", manifest, "--offline", "--format", "json", expected=1)
        self.assertIn("PKG0010", plain_fix.stdout)
        self.assertEqual(main_cx.read_bytes(), original)

    def test_dry_run_default_apply_parity_and_idempotence(self):
        app = self.new_app("dry_apply")
        manifest = app / "clynx.toml"
        helper_cx = app / "src" / "helper.cx"
        extra_cx = app / "src" / "extra.cx"
        main_cx = app / "src" / "main.cx"

        helper_cx.write_text("module helper;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")
        extra_text = "module extra;\nimport helper;\npub fn zero(): i32 { return 0; }\n"
        extra_cx.write_text(extra_text, encoding="utf-8")
        main_text = "module main;\nimport helper;\nimport extra;\nfn main(): i32 { return extra::zero(); }\n"
        main_cx.write_text(main_text, encoding="utf-8")

        before_main = main_cx.read_bytes()
        before_extra = extra_cx.read_bytes()
        before_helper = helper_cx.read_bytes()

        # Default dry-run prints unified diff and leaves all files unmodified.
        preview = run_cmd(CLYNX_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline")
        self.assertIn("--- a/src/main.cx", preview.stdout)
        self.assertIn("+++ b/src/main.cx", preview.stdout)
        self.assertIn("-import helper;", preview.stdout)
        self.assertIn("--- a/src/extra.cx", preview.stdout)
        self.assertEqual(main_cx.read_bytes(), before_main)
        self.assertEqual(extra_cx.read_bytes(), before_extra)
        self.assertEqual(helper_cx.read_bytes(), before_helper)

        preview_json = json.loads(
            run_cmd(CLYNX_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline", "--format", "json").stdout
        )
        self.assertTrue(preview_json["dry_run"])
        self.assertEqual(preview_json["migrate_id"], "all")
        self.assertEqual(preview_json["applied_files"], 2)
        self.assertEqual(preview_json["applied_fixes"], 2)
        self.assertEqual(preview_json["diff"], preview.stdout)
        self.assertEqual(main_cx.read_bytes(), before_main)
        self.assertEqual(extra_cx.read_bytes(), before_extra)

        # Apply with --apply, verify exact expected buffers and post-apply empty second diff.
        applied = json.loads(
            run_cmd(CLYNX_EXE, "fix", "--migrate", "all", "--apply", "--manifest-path", manifest, "--offline", "--format", "json").stdout
        )
        self.assertFalse(applied["dry_run"])
        self.assertTrue(applied["verified_empty_second_diff"])
        self.assertEqual(applied["applied_files"], 2)
        self.assertEqual(applied["diff"], preview.stdout)
        self.assertEqual(main_cx.read_text(encoding="utf-8"), "module main;\nimport extra;\nfn main(): i32 { return extra::zero(); }\n")
        self.assertEqual(extra_cx.read_text(encoding="utf-8"), "module extra;\npub fn zero(): i32 { return 0; }\n")

        # Second dry-run must produce an empty diff and zero edits.
        second = json.loads(
            run_cmd(CLYNX_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline", "--format", "json").stdout
        )
        self.assertEqual(second["diff"], "")
        self.assertEqual(second["applied_files"], 0)
        self.assertEqual(second["applied_fixes"], 0)

    def test_stale_and_overlapping_rejection_zero_partial_writes(self):
        app = self.new_app("reject_atomic")
        manifest = app / "clynx.toml"
        main_cx = app / "src" / "main.cx"
        sibling_cx = app / "src" / "sibling.cx"

        main_bytes = b"module main;\npub(std) fn alpha(): i32 { return 1; }\ninline fn beta(): i32 { return 2; }\nfn main() {}\n"
        sibling_bytes = b"module sibling;\npub(std) fn helper(): i32 { return 3; }\n"
        main_cx.write_bytes(main_bytes)
        sibling_cx.write_bytes(sibling_bytes)

        # 1. Stale SHA-256 on one file aborts all-or-nothing without touching valid sibling file.
        main_span = make_span(main_cx, main_bytes, b"pub(std)")
        sib_span = make_span(sibling_cx, sibling_bytes, b"pub(std)")
        stale_env = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "visibility `pub(std)` replaced by `pub(pkg)`",
                    "primary_span": main_span,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace `pub(std)` with `pub(pkg)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": main_span["start_byte"],
                                    "end_byte": main_span["end_byte"],
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                },
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "visibility `pub(std)` replaced by `pub(pkg)`",
                    "primary_span": sib_span,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace `pub(std)` with `pub(pkg)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(sibling_cx),
                                    "original_sha256": sha256_hex(sibling_bytes),
                                    "start_byte": sib_span["start_byte"],
                                    "end_byte": sib_span["end_byte"],
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                },
            ],
        )
        validate(stale_env, SCHEMA_1_2)
        stale_json = self.tmp / "stale.json"
        stale_json.write_text(json.dumps(stale_env), encoding="utf-8")

        # Mutate sibling.cx after diagnostics capture -> stale mismatch on sibling.cx must abort ALL edits.
        mutated_sibling = sibling_bytes + b"// touched\n"
        sibling_cx.write_bytes(mutated_sibling)
        stale_proc = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", stale_json,
            "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
        )
        self.assertIn("PKG0011", stale_proc.stdout)
        self.assertIn("stale", stale_proc.stdout.lower())
        self.assertEqual(main_cx.read_bytes(), main_bytes)
        self.assertEqual(sibling_cx.read_bytes(), mutated_sibling)

        # Reset sibling.cx cleanly before overlap tests.
        sibling_cx.write_bytes(sibling_bytes)

        # 2. Overlapping edits across two fixes AND valid edit on sibling -> conflict diagnostic + zero writes.
        overlap_a = make_span(main_cx, main_bytes, b"pub(std) fn alpha")
        overlap_b = make_span(main_cx, main_bytes, b"std) fn")
        overlap_two_fixes = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "first fix",
                    "primary_span": overlap_a,
                    "related": [],
                    "notes": [],
                    "kind": "proven",
                    "rule": "visibility.pub-std",
                    "attempted": {"operation": "parse"},
                    "origin": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "edit A",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": overlap_a["start_byte"],
                                    "end_byte": overlap_a["end_byte"],
                                    "replacement": "pub(pkg) fn alpha",
                                }
                            ],
                        }
                    ],
                },
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "second overlapping fix",
                    "primary_span": overlap_b,
                    "related": [],
                    "notes": [],
                    "kind": "proven",
                    "rule": "visibility.public-keyword",
                    "attempted": {"operation": "parse"},
                    "origin": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "edit B",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": overlap_b["start_byte"],
                                    "end_byte": overlap_b["end_byte"],
                                    "replacement": "pkg) fn",
                                }
                            ],
                        }
                    ],
                },
                stale_env["diagnostics"][1],
            ],
        )
        validate(overlap_two_fixes, SCHEMA_1_2)
        overlap_json = self.tmp / "overlap.json"
        overlap_json.write_text(json.dumps(overlap_two_fixes), encoding="utf-8")
        conflict = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", overlap_json,
            "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
        )
        self.assertIn("PKG0011", conflict.stdout)
        self.assertIn("visibility.pub-std", conflict.stdout)
        self.assertIn("visibility.public-keyword", conflict.stdout)
        self.assertEqual(main_cx.read_bytes(), main_bytes)
        self.assertEqual(sibling_cx.read_bytes(), sibling_bytes)

        # 3. Overlapping edits within a single multi-edit fix -> conflict + zero partial writes.
        overlap_multi = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "multi-edit conflict",
                    "primary_span": overlap_a,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "overlapping edits in one fix",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(sibling_cx),
                                    "original_sha256": sha256_hex(sibling_bytes),
                                    "start_byte": sib_span["start_byte"],
                                    "end_byte": sib_span["end_byte"],
                                    "replacement": "pub(pkg)",
                                },
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": overlap_a["start_byte"],
                                    "end_byte": overlap_a["end_byte"],
                                    "replacement": "X",
                                },
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": overlap_b["start_byte"],
                                    "end_byte": overlap_b["end_byte"],
                                    "replacement": "Y",
                                },
                            ],
                        }
                    ],
                }
            ],
        )
        validate(overlap_multi, SCHEMA_1_2)
        overlap_multi_json = self.tmp / "overlap_multi.json"
        overlap_multi_json.write_text(json.dumps(overlap_multi), encoding="utf-8")
        conflict_multi = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", overlap_multi_json,
            "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
        )
        self.assertIn("PKG0011", conflict_multi.stdout)
        self.assertEqual(main_cx.read_bytes(), main_bytes)
        self.assertEqual(sibling_cx.read_bytes(), sibling_bytes)

        # 4. Exact preview == applied parity for L7.12 mechanical rewrite using --no-dry-run alias.
        inline_span = make_span(main_cx, main_bytes, b"inline")
        valid_l712 = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "replace `pub(std)` with `pub(pkg)`",
                    "primary_span": main_span,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace `pub(std)` with `pub(pkg)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": main_span["start_byte"],
                                    "end_byte": main_span["end_byte"],
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                },
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "replace `inline` with `@codegen::inline`",
                    "primary_span": inline_span,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace `inline` with `@codegen::inline`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha256_hex(main_bytes),
                                    "start_byte": inline_span["start_byte"],
                                    "end_byte": inline_span["end_byte"],
                                    "replacement": "@codegen::inline",
                                }
                            ],
                        }
                    ],
                },
            ],
        )
        validate(valid_l712, SCHEMA_1_2)
        valid_json = self.tmp / "valid_l712.json"
        valid_json.write_text(json.dumps(valid_l712), encoding="utf-8")
        diff_preview = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--diagnostics-json", valid_json,
            "--manifest-path", manifest, "--offline",
        )
        self.assertIn("-pub(std) fn alpha", diff_preview.stdout)
        self.assertIn("+pub(pkg) fn alpha", diff_preview.stdout)
        self.assertIn("-inline fn beta", diff_preview.stdout)
        self.assertIn("+@codegen::inline fn beta", diff_preview.stdout)
        self.assertEqual(main_cx.read_bytes(), main_bytes)

        run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--no-dry-run", "--diagnostics-json", valid_json,
            "--manifest-path", manifest, "--offline",
        )
        self.assertEqual(
            main_cx.read_bytes(),
            b"module main;\npub(pkg) fn alpha(): i32 { return 1; }\n@codegen::inline fn beta(): i32 { return 2; }\nfn main() {}\n",
        )

    def test_judgment_deferral_live_compiler_and_mixed_apply(self):
        anchors = migration_doc_anchors()

        # 4a. Live compiler diagnostics (requires_review E0205 -> L-DX.2, and LC2 E0116) emit migration_id
        # in --diagnostics-version 1.2 and defer cleanly under `clynx fix --migrate`.
        app = self.new_app("defer_live")
        manifest = app / "clynx.toml"
        main_cx = app / "src" / "main.cx"
        e0205_src = (
            "module main;\n"
            "struct Box { x: i32; }\n"
            "fn take(b: own Box) {}\n"
            "fn main() { let b = new Box { x: 1 }; take(b); }\n"
        )
        main_cx.write_text(e0205_src, encoding="utf-8")

        raw_12 = json.loads(
            run_cmd(CLYNXC_EXE, "check", main_cx, "--format", "json", "--diagnostics-version", "1.2", expected=1).stdout
        )
        validate(raw_12, SCHEMA_1_2)
        self.assertEqual(raw_12["diagnostics"][0]["code"], "E0205")
        self.assertEqual(raw_12["diagnostics"][0]["migration_id"], "L-DX.2")

        live_all = run_cmd(CLYNX_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline")
        self.assertIn("E0205/move.consuming-argument", live_all.stderr)
        self.assertIn("docs/migration/language.md#l-dx2--optional-moves-at-return", live_all.stderr)
        self.assertIn("l-dx2--optional-moves-at-return", anchors)
        self.assertEqual(main_cx.read_text(encoding="utf-8"), e0205_src)

        # Filtering by non-matching migration ID produces empty deferred list; matching L-DX.2 retains it.
        only_lc2 = json.loads(
            run_cmd(CLYNX_EXE, "fix", "--migrate", "LC2", "--manifest-path", manifest, "--offline", "--format", "json").stdout
        )
        self.assertEqual(only_lc2["deferred"], [])
        only_ldx2 = json.loads(
            run_cmd(CLYNX_EXE, "fix", "--migrate", "L-DX.2", "--manifest-path", manifest, "--offline", "--format", "json").stdout
        )
        self.assertEqual(len(only_ldx2["deferred"]), 1)
        self.assertEqual(only_ldx2["deferred"][0]["migration_id"], "L-DX.2")

        # 4b. Mixed mechanical fix + judgment-call diagnostic in one run:
        # mechanical fix applies cleanly while judgment item stays untouched and directs to language.md.
        helper_cx = app / "src" / "helper.cx"
        helper_bytes = b"module helper;\npub(std) fn ping(): i32 { return 1; }\n"
        helper_cx.write_bytes(helper_bytes)

        helper_span = make_span(helper_cx, helper_bytes, b"pub(std)")
        main_bytes = main_cx.read_bytes()
        main_span = make_span(main_cx, main_bytes, b"take(b)")

        mixed = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "visibility `pub(std)` replaced by `pub(pkg)`",
                    "primary_span": helper_span,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace `pub(std)` with `pub(pkg)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(helper_cx),
                                    "original_sha256": sha256_hex(helper_bytes),
                                    "start_byte": helper_span["start_byte"],
                                    "end_byte": helper_span["end_byte"],
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                },
                {
                    "code": "E0863",
                    "severity": "error",
                    "message": "recursive generic instance violates capability",
                    "primary_span": main_span,
                    "related": [],
                    "notes": [],
                    "migration_id": "LC1",
                    "fixes": [],
                },
            ],
        )
        validate(mixed, SCHEMA_1_2)
        mixed_json = self.tmp / "mixed.json"
        mixed_json.write_text(json.dumps(mixed), encoding="utf-8")
        res = json.loads(
            run_cmd(
                CLYNX_EXE, "fix", "--migrate", "all", "--apply", "--diagnostics-json", mixed_json,
                "--manifest-path", manifest, "--offline", "--format", "json",
            ).stdout
        )
        self.assertEqual(res["applied_files"], 1)
        self.assertEqual(helper_cx.read_bytes(), b"module helper;\npub(pkg) fn ping(): i32 { return 1; }\n")
        self.assertEqual(main_cx.read_bytes(), main_bytes)
        self.assertEqual(len(res["deferred"]), 1)
        self.assertEqual(res["deferred"][0]["migration_id"], "LC1")
        self.assertEqual(
            res["deferred"][0]["guide"],
            "docs/migration/language.md#lc1--settle-recursive-generic-instances-before-publishing-capabilities",
        )
        self.assertIn("lc1--settle-recursive-generic-instances-before-publishing-capabilities", anchors)

    def test_symlink_target_containment_rejected(self):
        app = self.new_app("symlink_reject")
        manifest = app / "clynx.toml"
        outside = self.tmp / "outside.cx"
        outside_bytes = b"module outside;\npub(std) fn leak(): i32 { return 9; }\n"
        outside.write_bytes(outside_bytes)
        link_cx = app / "src" / "evil.cx"
        try:
            link_cx.symlink_to(outside)
        except OSError:
            self.skipTest("host OS denied creating symlink")

        span = make_span(link_cx, outside_bytes, b"pub(std)")
        env = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "escape check",
                    "primary_span": span,
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace `pub(std)` with `pub(pkg)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(link_cx),
                                    "original_sha256": sha256_hex(outside_bytes),
                                    "start_byte": span["start_byte"],
                                    "end_byte": span["end_byte"],
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                }
            ],
        )
        link_json = self.tmp / "symlink.json"
        link_json.write_text(json.dumps(env), encoding="utf-8")
        proc = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", link_json,
            "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
        )
        self.assertIn("PKG0002", proc.stdout)
        self.assertIn("symbolic link or junction", proc.stdout)
        self.assertEqual(outside.read_bytes(), outside_bytes)

    def test_multi_hunk_diff_mixed_boundary_and_missing_applicability(self):
        app = self.new_app("hunks_and_guards")
        manifest = app / "clynx.toml"
        main_cx = app / "src" / "main.cx"
        outside_cx = self.tmp / "outside_sibling.cx"
        outside_bytes = b"module out;\npub(std) fn ext(): i32 { return 7; }\n"
        outside_cx.write_bytes(outside_bytes)

        lines = [
            b"module main;",
            b"pub(std) fn first(): i32 { return 1; }",
            b"fn pad1(): i32 { return 1; }",
            b"fn pad2(): i32 { return 2; }",
            b"fn pad3(): i32 { return 3; }",
            b"fn pad4(): i32 { return 4; }",
            b"fn pad5(): i32 { return 5; }",
            b"fn pad6(): i32 { return 6; }",
            b"fn pad7(): i32 { return 7; }",
            b"fn pad8(): i32 { return 8; }",
            b"pub(std) fn second(): i32 { return 2; }",
            b"fn main() {}",
            b"",
        ]
        main_bytes = b"\n".join(lines)
        main_cx.write_bytes(main_bytes)

        first_start = main_bytes.index(b"pub(std) fn first")
        second_start = main_bytes.index(b"pub(std) fn second")
        sha = sha256_hex(main_bytes)

        # 1. Multi-hunk unified diff (>6 unchanged lines between edits): two non-overlapping hunks.
        multi_hunk_env = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "replace `pub(std)` with `pub(pkg)`",
                    "primary_span": {
                        "file": str(main_cx),
                        "start_byte": first_start,
                        "end_byte": first_start + 8,
                        "start_line": 2,
                        "start_column": 1,
                        "end_line": 2,
                        "end_column": 9,
                    },
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace first `pub(std)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha,
                                    "start_byte": first_start,
                                    "end_byte": first_start + 8,
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                },
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "replace `pub(std)` with `pub(pkg)`",
                    "primary_span": {
                        "file": str(main_cx),
                        "start_byte": second_start,
                        "end_byte": second_start + 8,
                        "start_line": 11,
                        "start_column": 1,
                        "end_line": 11,
                        "end_column": 9,
                    },
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "replace second `pub(std)`",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha,
                                    "start_byte": second_start,
                                    "end_byte": second_start + 8,
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                },
            ],
        )
        validate(multi_hunk_env, SCHEMA_1_2)
        hunk_json = self.tmp / "multi_hunk.json"
        hunk_json.write_text(json.dumps(multi_hunk_env), encoding="utf-8")
        diff_res = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--diagnostics-json", hunk_json,
            "--manifest-path", manifest, "--offline",
        )
        hunk_headers = re.findall(r"^@@ -(\d+),(\d+) \+(\d+),(\d+) @@$", diff_res.stdout, re.M)
        self.assertEqual(len(hunk_headers), 2, diff_res.stdout)
        h1_start, h1_len, _, _ = (int(x) for x in hunk_headers[0])
        h2_start, h2_len, _, _ = (int(x) for x in hunk_headers[1])
        self.assertLess(h1_start + h1_len, h2_start, diff_res.stdout)
        # Exact 3-line trailing/leading context: pad3 at line 5, pad6 at line 8; pad4/pad5 omitted between hunks.
        self.assertEqual(diff_res.stdout.count("fn pad3():"), 1, diff_res.stdout)
        self.assertEqual(diff_res.stdout.count("fn pad4():"), 0, diff_res.stdout)
        self.assertEqual(diff_res.stdout.count("fn pad5():"), 0, diff_res.stdout)
        self.assertEqual(diff_res.stdout.count("fn pad6():"), 1, diff_res.stdout)
        self.assertEqual(main_cx.read_bytes(), main_bytes)

        # 2. Mixed workspace + outside-workspace multi-edit fix must reject with PKG0011 and zero writes.
        out_span = make_span(outside_cx, outside_bytes, b"pub(std)")
        mixed_boundary = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "cross-boundary fix",
                    "primary_span": multi_hunk_env["diagnostics"][0]["primary_span"],
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "cross-boundary edit",
                            "applicability": "machine_applicable",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha,
                                    "start_byte": first_start,
                                    "end_byte": first_start + 8,
                                    "replacement": "pub(pkg)",
                                },
                                {
                                    "file": str(outside_cx),
                                    "original_sha256": sha256_hex(outside_bytes),
                                    "start_byte": out_span["start_byte"],
                                    "end_byte": out_span["end_byte"],
                                    "replacement": "pub(pkg)",
                                },
                            ],
                        }
                    ],
                }
            ],
        )
        mixed_boundary_json = self.tmp / "mixed_boundary.json"
        mixed_boundary_json.write_text(json.dumps(mixed_boundary), encoding="utf-8")
        boundary_proc = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", mixed_boundary_json,
            "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
        )
        self.assertIn("PKG0011", boundary_proc.stdout)
        self.assertIn("outside workspace boundary", boundary_proc.stdout)
        self.assertEqual(main_cx.read_bytes(), main_bytes)
        self.assertEqual(outside_cx.read_bytes(), outside_bytes)

        # 3. Missing applicability in a fix must NOT be treated as machine_applicable (rejects PKG0011, zero writes).
        missing_app = envelope_1_2(
            "error",
            [
                {
                    "code": "E0003",
                    "severity": "error",
                    "message": "missing applicability",
                    "primary_span": multi_hunk_env["diagnostics"][0]["primary_span"],
                    "related": [],
                    "notes": [],
                    "migration_id": "L7.12",
                    "fixes": [
                        {
                            "title": "untyped applicability",
                            "edits": [
                                {
                                    "file": str(main_cx),
                                    "original_sha256": sha,
                                    "start_byte": first_start,
                                    "end_byte": first_start + 8,
                                    "replacement": "pub(pkg)",
                                }
                            ],
                        }
                    ],
                }
            ],
        )
        missing_app_json = self.tmp / "missing_app.json"
        missing_app_json.write_text(json.dumps(missing_app), encoding="utf-8")
        app_proc = run_cmd(
            CLYNX_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", missing_app_json,
            "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
        )
        self.assertIn("PKG0011", app_proc.stdout)
        self.assertEqual(main_cx.read_bytes(), main_bytes)

    def test_migration_catalog_anchors_match_docs(self):
        rules_text = (ROOT / "src/diagnostic_rules.hpp").read_text(encoding="utf-8")
        cat_match = re.search(
            r"migration_catalog\{\{(.*?)\}\};", rules_text, re.DOTALL
        )
        self.assertIsNotNone(cat_match)
        entries = re.findall(
            r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\}',
            cat_match.group(1),
        )
        self.assertGreaterEqual(len(entries), 18)
        doc_anchors = migration_doc_anchors()
        for series, number, anchor, _title in entries:
            self.assertIn(
                anchor,
                doc_anchors,
                f"migration_catalog {series}{number} anchor {anchor!r} missing in docs/migration/language.md",
            )

    def test_live_lint_rule_and_migration_id_mappings(self):

        app = self.new_app("rule_mappings")
        manifest = app / "clynx.toml"
        main_cx = app / "src" / "main.cx"
        main_cx.write_text(
            "module main;\n"
            "pub struct Point { pub x: i32; pub y: i32; }\n"
            "struct RedundantShare { v: i32; }\n"
            "/// SAFETY(layout): immutable plain value.\n"
            "RedundantShare impl unsafe Share;\n"
            "fn id(p: &i32): &i32 from p { return p; }\n"
            "fn pair_adaptor<ref F: FnMut(i32): i32, T>(f: F, v: T): (F, T) { return (move f, move v); }\n"
            "fn main(): i32 {\n"
            "    let pt = Point { x: 1, y: 2 };\n"
            "    let r = id(&pt.x);\n"
            "    let rs = RedundantShare { v: *r };\n"
            "    let p = pair_adaptor(fn(x: i32): i32 => x + 1, 0);\n"
            "    return rs.v - 1 + p.1;\n"
            "}\n",
            encoding="utf-8",
        )
        chk = run_cmd(
            CLYNXC_EXE,
            "check",
            main_cx,
            "--lint",
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
            env={"CLYNX_PREVIEW_CAPABILITY_PROMISES": "1"},
        )
        validate(json.loads(chk.stdout), SCHEMA_1_2)
        diags = json.loads(chk.stdout)["diagnostics"]
        by_code = {d["code"]: d for d in diags}
        self.assertIn("W0930", by_code, diags)
        self.assertEqual(by_code["W0930"].get("rule"), "capability.redundant-unsafe", by_code["W0930"])
        self.assertEqual(by_code["W0930"].get("migration_id"), "LC3", by_code["W0930"])
        self.assertIn("W0931", by_code, diags)
        self.assertEqual(by_code["W0931"].get("rule"), "capability.pub-promise", by_code["W0931"])
        self.assertEqual(by_code["W0931"].get("migration_id"), "LC6", by_code["W0931"])
        self.assertIn("W0933", by_code, diags)
        self.assertEqual(by_code["W0933"].get("rule"), "borrow.redundant-from", by_code["W0933"])
        self.assertEqual(by_code["W0933"].get("migration_id"), "L-OWN.7", by_code["W0933"])
        self.assertNotIn("W0935", by_code, diags)

        # Post-L-OWN.7 migration IDs are accepted without PKG0001.
        for mid in ("L7.10", "L7.2", "L10.4", "L10.9", "LC5", "L5.5"):
            ok_mig = run_cmd(
                CLYNX_EXE, "fix", "--migrate", mid, "--manifest-path", manifest, "--offline", "--format", "json"
            )
            self.assertIn("deferred", json.loads(ok_mig.stdout))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

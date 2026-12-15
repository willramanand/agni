"""L8.2 tests: needless `discard` lint (W0938, transitional W0928 allow), required Result discards, `_` silencing, and E0301 preservation.

Usage:
  python -I tests/test_l8_2_discard_lint.py [<agnic>] [<work_dir>]
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_agnic(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"agnic{EXE}",
        REPO / "build" / f"agnic{EXE}",
        REPO / "build" / "Release" / f"agnic{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("agnic binary not found")


def run_check(agnic, source_path, extra_args=()):
    env = os.environ.copy()
    env.setdefault("AGNI_STD_CACHE", "off")
    cmd = [str(agnic), "check", str(source_path), "--format", "json", *extra_args]
    return subprocess.run(cmd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")


def parse_diagnostics(proc):
    return json.loads(proc.stdout)


def apply_byte_fixes(raw_bytes, diagnostics):
    edits = []
    for d in diagnostics:
        for fx in d.get("fixes", []):
            for ed in fx.get("edits", []):
                edits.append((ed["start_byte"], ed["end_byte"], ed["replacement"]))
    for start, end, repl in sorted(edits, reverse=True):
        raw_bytes = raw_bytes[:start] + repl.encode("utf-8") + raw_bytes[end:]
    return raw_bytes


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    agnic = find_agnic(argv[0] if len(argv) >= 1 else None)
    work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-l8-2-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)

    try:
        # 1. Needless discards flagged (i32, void, Option, try-unwrapped, literal) while required discards
        #    (`fails` Result, composite Result holder, `discard move` early drop, borrow release) & `_` stay clean.
        lint_src = work / "lint_cases.agni"
        lint_src.write_text(
            "module main;\n"
            "\n"
            "struct DropBox { tag: i32; }\n"
            "drop fn DropBox(self: &mut DropBox) {}\n"
            "\n"
            "struct WrappedRes { res: Result<i32, i32>; }\n"
            "\n"
            "fn plain_i32(): i32 { return 7; }\n"
            "fn side_effect() {}\n"
            "fn opt_val(): i32? { return 3; }\n"
            "fn fallible(flag: bool): i32 fails i32 {\n"
            "    if (!flag) { return err(1); }\n"
            "    return ok(9);\n"
            "}\n"
            "fn make_wrapped(): WrappedRes { return WrappedRes { res: ok(1) }; }\n"
            "fn cb(_silenced_param: i32): i32 { return 0; }\n"
            "\n"
            "fn main(): i32 fails i32 {\n"
            "    // Flagged cases (5 W0928 hits):\n"
            "    discard plain_i32();\n"
            "    discard side_effect();\n"
            "    discard opt_val();\n"
            "    discard try fallible(true);\n"
            "    discard 42;\n"
            "\n"
            "    // Required discards (must emit 0 W0928 hits):\n"
            "    discard fallible(false);\n"
            "    discard make_wrapped();\n"
            "    let early = DropBox { tag: 1 };\n"
            "    discard move early;\n"
            "    var cell: i32 = 1;\n"
            "    let borrow = &cell;\n"
            "    discard borrow;\n"
            "    cell = 2;\n"
            "\n"
            "    // `_`-silenced non-result bindings (must emit 0 warnings):\n"
            "    let _unused_i32 = plain_i32();\n"
            "    let _unused_opt = opt_val();\n"
            "\n"
            "    // Comment-suppressed needless discards (must emit 0 W0938 hits; both W0938 and transitional W0928 accepted):\n"
            "    // allow(w0938)\n"
            "    discard plain_i32();\n"
            "    // allow(w0928)\n"
            "    discard plain_i32();\n"
            "    // allow(needless_discard)\n"
            "    discard side_effect();\n"
            "    discard opt_val(); // intentional: keep discard marker\n"
            "\n"
            "    // Statement-form expression-if requires `discard` syntactically (no broken autofix):\n"
            "    discard if (cell == 2) { plain_i32() } else { 0 };\n"
            "\n"
            "    return ok(cb(cell));\n"
            "}\n",
            encoding="utf-8",
        )

        # Plain check without --lint reports 0 diagnostics.
        plain_res = run_check(agnic, lint_src)
        assert plain_res.returncode == 0, f"plain check failed: {plain_res.stdout}\n{plain_res.stderr}"
        plain_data = parse_diagnostics(plain_res)
        assert plain_data["diagnostics"] == [], f"expected no plain diagnostics: {plain_data}"

        # With --lint: exactly the 5 needless discards are flagged with W0938 and mechanical fixes.
        lint_res = run_check(agnic, lint_src, ("--lint",))
        assert lint_res.returncode == 0, f"lint check failed: {lint_res.stdout}\n{lint_res.stderr}"
        lint_data = parse_diagnostics(lint_res)
        text = lint_src.read_text(encoding="utf-8")
        lines = text.splitlines()
        w938 = [d for d in lint_data["diagnostics"] if d["code"] == "W0938"]
        w928 = [d for d in lint_data["diagnostics"] if d["code"] == "W0928"]
        assert w928 == [], f"expected 0 W0928 diagnostics on needless discards, got {w928}"
        assert len(w938) == 5, f"expected 5 W0938 diagnostics, got {len(w938)}: {lint_data}"
        flagged_lines = [lines[d["primary_span"]["start_line"] - 1].strip() for d in w938]
        assert flagged_lines == [
            "discard plain_i32();",
            "discard side_effect();",
            "discard opt_val();",
            "discard try fallible(true);",
            "discard 42;",
        ], flagged_lines
        for d in w938:
            assert d.get("fixes"), f"expected mechanical fix on {d}"
            assert "needless `discard`" in d["message"], d

        # --deny-warnings fails when needless discards exist.
        deny_res = run_check(agnic, lint_src, ("--lint", "--deny-warnings"))
        assert deny_res.returncode != 0, "expected --lint --deny-warnings to reject W0938"

        # Applying fixes yields clean `--lint --deny-warnings`.
        fixed_src = work / "lint_fixed.agni"
        fixed_src.write_bytes(apply_byte_fixes(lint_src.read_bytes(), w938))
        fixed_res = run_check(agnic, fixed_src, ("--lint", "--deny-warnings"))
        assert fixed_res.returncode == 0, f"fixed check failed: {fixed_res.stdout}\n{fixed_res.stderr}"
        fixed_data = parse_diagnostics(fixed_res)
        assert fixed_data["diagnostics"] == [], f"expected clean fixed output: {fixed_data}"
        print("ok   1. needless discard flagged & fixed; required/move/borrow/_/suppressed discards allowed")

        # 2. E0301 preserved strictly on unhandled results (both statement expression and `_`-prefixed binding).
        unhandled_stmt = work / "unhandled_stmt.agni"
        unhandled_stmt.write_text(
            "module main;\n"
            "fn fallible(): i32 fails i32 { return err(1); }\n"
            "fn main(): i32 { fallible(); return 0; }\n",
            encoding="utf-8",
        )
        r_stmt = run_check(agnic, unhandled_stmt, ("--lint",))
        assert r_stmt.returncode != 0, "unhandled Result call must fail"
        d_stmt = parse_diagnostics(r_stmt)
        assert any(d["code"] == "E0301" for d in d_stmt["diagnostics"]), d_stmt

        unhandled_wild = work / "unhandled_wild.agni"
        unhandled_wild.write_text(
            "module main;\n"
            "fn fallible(): i32 fails i32 { return err(1); }\n"
            "fn main(): i32 { let _res = fallible(); return 0; }\n",
            encoding="utf-8",
        )
        r_wild = run_check(agnic, unhandled_wild, ("--lint",))
        assert r_wild.returncode != 0, "`let _res = fallible()` must fail with E0301"
        d_wild = parse_diagnostics(r_wild)
        assert any(d["code"] == "E0301" for d in d_wild["diagnostics"]), d_wild
        print("ok   2. E0301 preserved on unhandled Result statement and `let _res = fallible()`")

        print("test_l8_2_discard_lint: ok")
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

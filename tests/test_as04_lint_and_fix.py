"""AS-04 tests: W0928/W0938 split, W0939 redundant return move, and `agni fix --code` / `--test`.

Usage:
  python -I tests/test_as04_lint_and_fix.py [<agni>] [<agnic>] [<work_dir>]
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


def find_bin(name, explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"{name}{EXE}",
        REPO / "build" / f"{name}{EXE}",
        REPO / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError(f"{name} binary not found")


def run_agnic(agnic, args, cwd=None):
    env = os.environ.copy()
    env.setdefault("AGNI_STD_CACHE", "off")
    return subprocess.run(
        [str(agnic), *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def run_agni(agni, args, cwd=None):
    env = os.environ.copy()
    env.setdefault("AGNI_STD_CACHE", "off")
    return subprocess.run(
        [str(agni), *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def apply_byte_fixes(raw_bytes, diagnostics):
    edits = []
    for d in diagnostics:
        for fx in d.get("fixes", []):
            for ed in fx.get("edits", []):
                edits.append((ed["start_byte"], ed["end_byte"], ed["replacement"]))
    for start, end, repl in sorted(edits, reverse=True):
        raw_bytes = raw_bytes[:start] + repl.encode("utf-8") + raw_bytes[end:]
    return raw_bytes


def test_w0939_redundant_return_move(agnic, work):
    src = work / "w0939_cases.agni"
    src.write_text(
        "module main;\n"
        "\n"
        "struct Owned { tag: i32; }\n"
        "drop fn Owned(self: &mut Owned) {}\n"
        "\n"
        "struct Pair { a: Owned; b: Owned; }\n"
        "enum Pick { First, Second }\n"
        "\n"
        "struct ErrBox { code: i32; }\n"
        "drop fn ErrBox(self: &mut ErrBox) {}\n"
        "\n"
        "interface Marker {\n"
        "    fn id(self: &Self): i32;\n"
        "}\n"
        "struct ImplMarker impl Marker { v: i32; }\n"
        "fn ImplMarker.id(self: &Self): i32 { return self.v; }\n"
        "drop fn ImplMarker(self: &mut ImplMarker) {}\n"
        "\n"
        "fn ret_direct(): Owned {\n"
        "    let x = Owned { tag: 1 };\n"
        "    return move x;\n"
        "}\n"
        "\n"
        "fn ret_ok(): Owned fails ErrBox {\n"
        "    let x = Owned { tag: 2 };\n"
        "    return ok(move x);\n"
        "}\n"
        "\n"
        "fn ret_err(): i32 fails ErrBox {\n"
        "    let e = ErrBox { code: 3 };\n"
        "    return err(move e);\n"
        "}\n"
        "\n"
        "fn ret_match(flag: Pick): Owned {\n"
        "    let a = Owned { tag: 4 };\n"
        "    let b = Owned { tag: 5 };\n"
        "    return match (flag) {\n"
        "        .First => move a,\n"
        "        .Second => move b,\n"
        "    };\n"
        "}\n"
        "\n"
        "fn ret_field(): Owned {\n"
        "    let p = Pair { a: Owned { tag: 6 }, b: Owned { tag: 7 } };\n"
        "    return move p.a;\n"
        "}\n"
        "\n"
        "fn ret_opt(): Owned? {\n"
        "    let x = Owned { tag: 8 };\n"
        "    return move x;\n"
        "}\n"
        "\n"
        "fn ret_iface(): own Marker {\n"
        "    let m: own ImplMarker = new ImplMarker { v: 9 };\n"
        "    return move m;\n"
        "}\n"
        "\n"
        "// Must NOT flag: closure captures ($env roots), including inferred-move FnOnce closures\n"
        "fn ret_capture(): Owned {\n"
        "    let x = Owned { tag: 10 };\n"
        "    let f = fn [move x](): Owned { return move x; };\n"
        "    return f();\n"
        "}\n"
        "\n"
        "fn ret_inferred_capture(): Owned {\n"
        "    let x = Owned { tag: 16 };\n"
        "    let f = fn (): Owned { return move x; };\n"
        "    return f();\n"
        "}\n"
        "\n"
        "// Must NOT flag: shadowed ok function\n"
        "fn ok(v: Owned): Owned { return v; }\n"
        "fn ret_shadowed(): Owned {\n"
        "    let x = Owned { tag: 11 };\n"
        "    return ok(move x);\n"
        "}\n"
        "\n"
        "// Must NOT flag: early drop & loan ending\n"
        "fn early_drop_and_loan(): i32 {\n"
        "    let x = Owned { tag: 12 };\n"
        "    discard move x;\n"
        "    var n: i32 = 1;\n"
        "    let r = &n;\n"
        "    discard r;\n"
        "    n = 2;\n"
        "    return n;\n"
        "}\n"
        "\n"
        "// Must NOT flag: suppressed by allow(w0939)\n"
        "fn ret_suppressed(): Owned {\n"
        "    let x = Owned { tag: 13 };\n"
        "    // allow(w0939)\n"
        "    return move x;\n"
        "}\n"
        "\n"
        "// Must NOT flag: borrowed/owned projections and Copy places (excluded from return_move_place)\n"
        "fn ret_ref_field_copy(): i32 {\n"
        "    let x = Owned { tag: 14 };\n"
        "    let r = &x;\n"
        "    return move r.tag;\n"
        "}\n"
        "\n"
        "fn ret_own_field_copy(): i32 {\n"
        "    let p = new Owned { tag: 15 };\n"
        "    return move p.tag;\n"
        "}\n"
        "\n"
        "fn main(): i32 {\n"
        "    let _a = ret_direct();\n"
        "    discard ret_ok();\n"
        "    discard ret_err();\n"
        "    let _m = ret_match(.First);\n"
        "    let _f = ret_field();\n"
        "    let _o = ret_opt();\n"
        "    let _i = ret_iface();\n"
        "    let _c = ret_capture();\n"
        "    let _ic = ret_inferred_capture();\n"
        "    let _s = ret_shadowed();\n"
        "    let _sup = ret_suppressed();\n"
        "    if (ret_ref_field_copy() != 14 || ret_own_field_copy() != 15) { return 1; }\n"
        "    return early_drop_and_loan() - 2;\n"
        "}\n",
        encoding="utf-8",
    )

    res = run_agnic(agnic, ["check", str(src), "--lint", "--format", "json"])
    assert res.returncode == 0, f"check failed:\n{res.stdout}\n{res.stderr}"
    data = json.loads(res.stdout)
    w939 = [d for d in data["diagnostics"] if d["code"] == "W0939"]
    lines = src.read_text(encoding="utf-8").splitlines()
    flagged = [lines[d["primary_span"]["start_line"] - 1].strip() for d in w939]
    expected = [
        "return move x;",
        "return ok(move x);",
        "return err(move e);",
        ".First => move a,",
        ".Second => move b,",
        "return move p.a;",
        "return move x;",
        "return move m;",
    ]
    assert flagged == expected, f"expected {expected}, got {flagged}\nall diags: {data['diagnostics']}"
    for d in w939:
        assert d.get("fixes"), f"expected mechanical fix on {d}"

    fixed = work / "w0939_fixed.agni"
    fixed.write_bytes(apply_byte_fixes(src.read_bytes(), w939))
    res_fixed = run_agnic(agnic, ["check", str(fixed), "--lint", "--deny-warnings", "--format", "json"])
    assert res_fixed.returncode == 0, f"fixed check failed:\n{res_fixed.stdout}\n{res_fixed.stderr}"
    print("ok   1. W0939 redundant return move detection, exclusions, and autofix")


def test_agni_fix_code_and_test(agni, work):
    pkg = work / "fix_pkg"
    dep = pkg / "deps" / "subpkg"
    (pkg / "src").mkdir(parents=True)
    (pkg / "tests").mkdir(parents=True)
    (dep / "src").mkdir(parents=True)
    (dep / "agni.toml").write_text(
        '[package]\nname = "subpkg"\nversion = "0.1.0"\n',
        encoding="utf-8",
    )
    dep_orig = (
        "module subpkg;\n"
        "pub fn dep_val(): i32 {\n"
        "    discard 99;\n"
        "    return 7;\n"
        "}\n"
    )
    (dep / "src" / "lib.agni").write_text(dep_orig, encoding="utf-8")
    (pkg / "agni.toml").write_text(
        '[package]\nname = "fix_pkg"\nversion = "0.1.0"\n\n'
        '[dependencies]\nsubpkg = { path = "deps/subpkg" }\n',
        encoding="utf-8",
    )
    lib_src = (
        "module fix_pkg;\n"
        "import subpkg;\n"
        "\n"
        "pub struct Boxed { pub v: i32; }\n"
        "drop fn Boxed(self: &mut Boxed) {}\n"
        "\n"
        "pub fn make_boxed(v: i32): Boxed {\n"
        "    let b = Boxed { v: v + subpkg::dep_val() };\n"
        "    return move b;\n"
        "}\n"
        "\n"
        "pub fn helper(): i32 {\n"
        "    discard 42;\n"
        "    return 1;\n"
        "}\n"
        "\n"
        "test \"unit_lints\" {\n"
        "    discard helper();\n"
        "}\n"
    )
    test_src = (
        "module main;\n"
        "import fix_pkg;\n"
        "\n"
        "fn build_one(): fix_pkg::Boxed {\n"
        "    let b = fix_pkg::make_boxed(7);\n"
        "    return move b;\n"
        "}\n"
        "\n"
        "fn main(): i32 {\n"
        "    discard fix_pkg::helper();\n"
        "    let _b = build_one();\n"
        "    return 0;\n"
        "}\n"
    )
    (pkg / "src" / "lib.agni").write_text(lib_src, encoding="utf-8")
    (pkg / "tests" / "integ.agni").write_text(test_src, encoding="utf-8")

    r_fetch = run_agni(agni, ["fetch"], cwd=pkg)
    assert r_fetch.returncode == 0, f"fetch failed:\n{r_fetch.stdout}\n{r_fetch.stderr}"

    # 2a. Unknown --code is rejected.
    bad = run_agni(agni, ["fix", "--code", "W9999"], cwd=pkg)
    assert bad.returncode != 0, f"expected unknown --code to fail: {bad.stdout}\n{bad.stderr}"

    # 2b. --code W0938 fixes only W0938 in src/lib.agni, leaving W0939 and tests untouched.
    r_code = run_agni(agni, ["fix", "--code", "W0938"], cwd=pkg)
    assert r_code.returncode == 0, f"fix --code W0938 failed:\n{r_code.stdout}\n{r_code.stderr}"
    lib_after = (pkg / "src" / "lib.agni").read_text(encoding="utf-8")
    assert "discard 42;" not in lib_after, lib_after
    assert "return move b;" in lib_after, "W0939 should remain untouched"
    assert "discard fix_pkg::helper();" in (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")
    assert "return move b;" in (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")

    # 2c. --test --dry-run reports fixes without mutating files.
    lib_snap = (pkg / "src" / "lib.agni").read_text(encoding="utf-8")
    test_snap = (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")
    r_dry = run_agni(agni, ["fix", "--test", "--dry-run", "--code", "W0938", "--code", "W0939"], cwd=pkg)
    assert r_dry.returncode == 0, f"fix --test --dry-run failed:\n{r_dry.stdout}\n{r_dry.stderr}"
    assert (pkg / "src" / "lib.agni").read_text(encoding="utf-8") == lib_snap
    assert (pkg / "tests" / "integ.agni").read_text(encoding="utf-8") == test_snap

    # 2d. --test --code W0938,W0939 fixes unit test in src/ and standalone tests/integ.agni.
    r_test = run_agni(agni, ["fix", "--test", "--code", "W0938,W0939"], cwd=pkg)
    assert r_test.returncode == 0, f"fix --test failed:\n{r_test.stdout}\n{r_test.stderr}"
    lib_final = (pkg / "src" / "lib.agni").read_text(encoding="utf-8")
    test_final = (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")
    assert "return move b;" not in lib_final, lib_final
    assert "discard helper();" not in lib_final, lib_final
    assert "return move b;" not in test_final, test_final
    assert "discard fix_pkg::helper();" not in test_final, test_final

    # 2e. Nested dependency under deps/subpkg/ MUST remain completely untouched.
    assert (dep / "src" / "lib.agni").read_text(encoding="utf-8") == dep_orig, (
        "nested dependency was modified by root `agni fix`"
    )

    # 2f. Idempotent second run makes 0 edits and passes `agni check --lint --test --deny-warnings`.
    r_idem = run_agni(agni, ["fix", "--test", "--code", "W0938,W0939"], cwd=pkg)
    assert r_idem.returncode == 0, f"second fix --test failed:\n{r_idem.stdout}\n{r_idem.stderr}"
    assert "No fixable issues found" in r_idem.stderr, r_idem.stderr
    r_chk = run_agni(agni, ["check", "--lint", "--test", "--deny-warnings"], cwd=pkg)
    assert r_chk.returncode == 0, f"final check --lint --test failed:\n{r_chk.stdout}\n{r_chk.stderr}"

    # 2g. Conflicting edits and stale file checks via --migrate --diagnostics-json -> PKG0011.
    target_file = pkg / "src" / "lib.agni"
    target_bytes = target_file.read_bytes()
    import hashlib
    good_sha = hashlib.sha256(target_bytes).hexdigest()
    diag_stale = work / "stale.json"
    diag_stale.write_text(
        json.dumps({
            "schema_version": "1.2",
            "diagnostics": [{
                "code": "W0938",
                "severity": "warning",
                "rule": "discard.needless",
                "migration_id": "L7.12",
                "message": "needless discard",
                "primary_span": {"file": str(target_file), "start_byte": 0, "end_byte": 1, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 2},
                "fixes": [{
                    "title": "stale edit",
                    "applicability": "machine_applicable",
                    "edits": [{"file": str(target_file), "original_sha256": "0" * 64, "start_byte": 0, "end_byte": 0, "replacement": "// "}],
                }],
            }],
        }),
        encoding="utf-8",
    )
    r_stale = run_agni(agni, ["fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", str(diag_stale)], cwd=pkg)
    assert r_stale.returncode != 0 and "PKG0011" in (r_stale.stdout + r_stale.stderr), (r_stale.stdout, r_stale.stderr)
    assert target_file.read_bytes() == target_bytes

    diag_conflict = work / "conflict.json"
    diag_conflict.write_text(
        json.dumps({
            "schema_version": "1.2",
            "diagnostics": [
                {
                    "code": "W0938",
                    "severity": "warning",
                    "rule": "discard.needless",
                    "migration_id": "L7.12",
                    "message": "insert a",
                    "primary_span": {"file": str(target_file), "start_byte": 0, "end_byte": 1, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 2},
                    "fixes": [{
                        "title": "edit a",
                        "applicability": "machine_applicable",
                        "edits": [{"file": str(target_file), "original_sha256": good_sha, "start_byte": 0, "end_byte": 0, "replacement": "// a\n"}],
                    }],
                },
                {
                    "code": "W0938",
                    "severity": "warning",
                    "rule": "discard.needless",
                    "migration_id": "L7.12",
                    "message": "insert b",
                    "primary_span": {"file": str(target_file), "start_byte": 0, "end_byte": 1, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 2},
                    "fixes": [{
                        "title": "edit b",
                        "applicability": "machine_applicable",
                        "edits": [{"file": str(target_file), "original_sha256": good_sha, "start_byte": 0, "end_byte": 0, "replacement": "// b\n"}],
                    }],
                },
            ],
        }),
        encoding="utf-8",
    )
    r_conflict = run_agni(agni, ["fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", str(diag_conflict)], cwd=pkg)
    assert r_conflict.returncode != 0 and "PKG0011" in (r_conflict.stdout + r_conflict.stderr), (r_conflict.stdout, r_conflict.stderr)
    assert target_file.read_bytes() == target_bytes
    print("ok   2. agni fix --code (repeatable/comma/unknown) and --test (dry-run, nested-dep isolation, stale/conflict, idempotent)")


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    agni = find_bin("agni", argv[0] if len(argv) >= 1 else None)
    agnic = find_bin("agnic", argv[1] if len(argv) >= 2 else None)
    work = Path(argv[2]).resolve() if len(argv) >= 3 else (REPO / "build-release" / "test-as04-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    try:
        test_w0939_redundant_return_move(agnic, work)
        test_agni_fix_code_and_test(agni, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()

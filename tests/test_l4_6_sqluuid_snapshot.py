"""L4.6: Verify sqluuid warm stdlib snapshot hits, union-merge, parity, and strict refusal.

Usage:
  python -I tests/test_l4_6_sqluuid_snapshot.py [<clynxc>] [<work_dir>]
"""
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"clynxc{EXE}",
        REPO / "build" / f"clynxc{EXE}",
        REPO / "build" / "Release" / f"clynxc{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("clynxc binary not found")


def run_cruxc(clynxc, args, cwd, env_extra=None, check=True):
    env = os.environ.copy()
    env.pop("CLYNX_STD_CACHE", None)
    env["CLYNX_DAEMON"] = "0"
    env["CRUX_DAEMON"] = "0"
    if env_extra:
        env.update(env_extra)
    proc = subprocess.run(
        [str(clynxc), *args],
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )
    if check and proc.returncode != 0:
        raise AssertionError(
            f"clynxc failed ({proc.returncode}): {' '.join(map(str, args))}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def read_counters(timings_path):
    return json.loads(timings_path.read_text(encoding="utf-8"))["counters"]


def test_sqluuid_cold_warm_and_facade(clynxc, work):
    for label, import_line, call_line in [
        ("sqluuid_symbol", "import std::sql::Uuid;", "let u = Uuid.nil();"),
        ("sqluuid_facade", "import std::sql;", "let u = sql::Uuid.nil();"),
    ]:
        case = work / label
        case.mkdir(parents=True, exist_ok=True)
        src = case / "main.cx"
        src.write_text(
            f"module app;\n{import_line}\nfn main(): i32 {{\n"
            f"    {call_line}\n    if (u.is_nil()) {{ return 0; }}\n    return 1;\n}}\n",
            encoding="utf-8",
        )
        std_cache = case / "std_cache"
        env_on = {
            "CLYNX_STD_CACHE": str(std_cache),
            "CLYNX_STD_SNAPSHOT": "on",
            "CRUX_INTERNAL_STD_SNAPSHOT_STRICT": "1",
        }
        # Cold build publishes complete SQL + async stdlib snapshot under STRICT=1.
        t_cold = case / "cold.json"
        exe_cold = case / f"cold{EXE}"
        run_cruxc(
            clynxc,
            ["build", str(src), "-o", str(exe_cold), "--cache-root", str(case / "c_cold"), "--timings", str(t_cold)],
            cwd=case,
            env_extra=env_on,
        )
        c_cold = read_counters(t_cold)
        assert c_cold["std_snapshot_hit"] == 0, c_cold
        if label == "sqluuid_symbol":
            assert c_cold["modules_checked"] <= 27, c_cold
        else:
            assert 50 <= c_cold["modules_checked"] < 90, c_cold

        # Warm build from separate project cache hits all hydrated units.
        t_warm = case / "warm.json"
        exe_warm = case / f"warm{EXE}"
        r_warm = run_cruxc(
            clynxc,
            [
                "build",
                str(src),
                "-o",
                str(exe_warm),
                "--cache-root",
                str(case / "c_warm"),
                "--timings",
                str(t_warm),
                "--explain-cache",
            ],
            cwd=case,
            env_extra=env_on,
        )
        c_warm = read_counters(t_warm)
        assert c_warm["std_snapshot_hit"] == 1, f"{label} missed snapshot:\n{r_warm.stderr}\n{c_warm}"
        assert c_warm["modules_checked"] == 1, f"{label} rechecked std modules: {c_warm}"
        assert c_warm["std_bodies_checked"] == 0, f"{label} checked std bodies: {c_warm}"
        assert "std snapshot hit:" in r_warm.stderr, r_warm.stderr

        # Compare runtime behavior against snapshot-off build.
        exe_off = case / f"off{EXE}"
        t_off = case / "off.json"
        run_cruxc(
            clynxc,
            ["build", str(src), "-o", str(exe_off), "--cache-root", str(case / "c_off"), "--timings", str(t_off)],
            cwd=case,
            env_extra={**env_on, "CLYNX_STD_SNAPSHOT": "off"},
        )
        c_off = read_counters(t_off)
        assert c_off["std_snapshot_hit"] == 0, c_off
        assert subprocess.run([str(exe_warm)], cwd=case, check=False).returncode == 0
        assert subprocess.run([str(exe_off)], cwd=case, check=False).returncode == 0


def test_uuid_then_sqluuid_union_merge(clynxc, work):
    case = work / "union_merge"
    case.mkdir(parents=True, exist_ok=True)
    uuid_src = case / "uuid.cx"
    sql_src = case / "sqluuid.cx"
    uuid_src.write_text(
        "module app;\nimport std::uuid;\nfn main(): i32 {\n"
        "    let u = uuid::Uuid.nil();\n    if (u.is_nil()) { return 0; }\n    return 1;\n}\n",
        encoding="utf-8",
    )
    sql_src.write_text(
        "module app;\nimport std::sql::Uuid;\nfn main(): i32 {\n"
        "    let u = Uuid.nil();\n    if (u.is_nil()) { return 0; }\n    return 1;\n}\n",
        encoding="utf-8",
    )
    env_on = {
        "CLYNX_STD_CACHE": str(case / "std_cache"),
        "CLYNX_STD_SNAPSHOT": "on",
        "CRUX_INTERNAL_STD_SNAPSHOT_STRICT": "1",
    }
    # 1. Warm subset via std::uuid (~54 units)
    run_cruxc(
        clynxc,
        ["build", str(uuid_src), "-o", str(case / f"u1{EXE}"), "--cache-root", str(case / "cu1")],
        cwd=case,
        env_extra=env_on,
    )
    # 2. sqluuid hydrates the 53 uuid units, checks SQL units, and merges them into std.cxmod.
    t_s1 = case / "s1.json"
    run_cruxc(
        clynxc,
        ["build", str(sql_src), "-o", str(case / f"s1{EXE}"), "--cache-root", str(case / "cs1"), "--timings", str(t_s1)],
        cwd=case,
        env_extra=env_on,
    )
    assert read_counters(t_s1)["std_snapshot_hit"] == 1
    # 3. Second sqluuid hits 100% of std modules (modules_checked == 1).
    t_s2 = case / "s2.json"
    run_cruxc(
        clynxc,
        ["build", str(sql_src), "-o", str(case / f"s2{EXE}"), "--cache-root", str(case / "cs2"), "--timings", str(t_s2)],
        cwd=case,
        env_extra=env_on,
    )
    c_s2 = read_counters(t_s2)
    assert c_s2["std_snapshot_hit"] == 1, c_s2
    assert c_s2["modules_checked"] == 1, c_s2
    assert c_s2["std_bodies_checked"] == 0, c_s2


def test_diagnostics_parity_and_corruption_refusal(clynxc, work):
    case = work / "parity_corrupt"
    case.mkdir(parents=True, exist_ok=True)
    ok_src = case / "main.cx"
    ok_src.write_text(
        "module app;\nimport std::sql::Uuid;\nfn main(): i32 {\n"
        "    let u = Uuid.nil();\n    if (u.is_nil()) { return 0; }\n    return 1;\n}\n",
        encoding="utf-8",
    )
    err_src = case / "bad.cx"
    err_src.write_text(
        "module bad;\nimport std::sql::Uuid;\nfn main(): i32 {\n"
        "    let u: Uuid = 123;\n    return 0;\n}\n",
        encoding="utf-8",
    )
    std_cache = case / "std_cache"
    env_on = {
        "CLYNX_STD_CACHE": str(std_cache),
        "CLYNX_STD_SNAPSHOT": "on",
        "CRUX_INTERNAL_STD_SNAPSHOT_STRICT": "1",
    }
    env_off = {**env_on, "CLYNX_STD_SNAPSHOT": "off"}

    # Warm snapshot
    run_cruxc(
        clynxc,
        ["build", str(ok_src), "-o", str(case / f"ok{EXE}"), "--cache-root", str(case / "c_ok")],
        cwd=case,
        env_extra=env_on,
    )

    # Diagnostic parity (snapshot ON vs OFF)
    r_on = run_cruxc(
        clynxc,
        ["build", str(err_src), "-o", str(case / f"bad_on{EXE}"), "--cache-root", str(case / "c_on"), "--format", "json"],
        cwd=case,
        env_extra=env_on,
        check=False,
    )
    r_off = run_cruxc(
        clynxc,
        ["build", str(err_src), "-o", str(case / f"bad_off{EXE}"), "--cache-root", str(case / "c_off"), "--format", "json"],
        cwd=case,
        env_extra=env_off,
        check=False,
    )
    assert r_on.returncode != 0 and r_on.returncode == r_off.returncode
    assert json.loads(r_on.stdout)["diagnostics"] == json.loads(r_off.stdout)["diagnostics"]

    # Corrupt / truncate `.cxmod` snapshot and verify strict refusal + clean self-heal
    snap_files = list((std_cache / "snapshot").glob("*.cxmod"))
    assert snap_files, "expected .cxmod file"
    for mode in ("truncate", "tamper_mac", "bad_magic"):
        for sf in snap_files:
            raw = bytearray(sf.read_bytes())
            if mode == "truncate":
                sf.write_bytes(bytes(raw[:48]))
            elif mode == "tamper_mac":
                raw[20] ^= 0xFF
                sf.write_bytes(bytes(raw))
            else:
                raw[0:4] = struct.pack("<I", 0xDEADBEEF)
                sf.write_bytes(bytes(raw))
        t_refuse = case / f"refuse_{mode}.json"
        run_cruxc(
            clynxc,
            ["build", str(ok_src), "-o", str(case / f"ref_{mode}{EXE}"), "--cache-root", str(case / f"cr_{mode}"), "--timings", str(t_refuse)],
            cwd=case,
            env_extra=env_on,
        )
        c_refuse = read_counters(t_refuse)
        assert c_refuse["std_snapshot_hit"] == 0, f"{mode} was not refused: {c_refuse}"
        # Self-healed snapshot hits again on subsequent build.
        t_heal = case / f"heal_{mode}.json"
        run_cruxc(
            clynxc,
            ["build", str(ok_src), "-o", str(case / f"heal_{mode}{EXE}"), "--cache-root", str(case / f"ch_{mode}"), "--timings", str(t_heal)],
            cwd=case,
            env_extra=env_on,
        )
        c_heal = read_counters(t_heal)
        assert c_heal["std_snapshot_hit"] == 1 and c_heal["modules_checked"] == 1, c_heal


def main():
    explicit = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
    work_arg = sys.argv[2] if len(sys.argv) > 2 else None
    clynxc = find_clynxc(explicit)
    work = Path(work_arg).resolve() if work_arg else (REPO / "build-release" / "test-l4-6-work")
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    test_sqluuid_cold_warm_and_facade(clynxc, work)
    test_uuid_then_sqluuid_union_merge(clynxc, work)
    test_diagnostics_parity_and_corruption_refusal(clynxc, work)
    print("TESTS: OK (L4.6 sqluuid snapshot)")


if __name__ == "__main__":
    main()

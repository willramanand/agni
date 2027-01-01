"""Test infrastructure integration suite: inventory, scheduling, corpus runners, in-process session, workers, fixtures, impact, verdict cache, incremental unit tests, CLI watch, CI aggregation, and qualification."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
TESTS_DIR = REPO_ROOT / "tests"
SCRIPTS_DIR = REPO_ROOT / "scripts"
for _p in (str(TESTS_DIR), str(SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()

def _section_inventory() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P00 verification: inventory export, inner case enumeration, accounting, and evidence."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.accounting import (
        AccountingSummary,
        reconcile_obligations,
        verify_two_jobs,
    )
    from test_perf.evidence import (
        empty_evidence,
        summarize_paired_samples,
        validate_evidence,
    )
    from test_perf.inventory import (
        ISOLATED_FRESH_ONLY,
        export_ctest_inventory,
        parse_ctest_json,
    )

    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)


    class TestTP00InventoryAndAccounting(unittest.TestCase):
        def test_01_ctest_inventory_export_fast(self):
            if not (BUILD_DIR / "CTestTestfile.cmake").exists():
                self.skipTest("build-release CTestTestfile.cmake not present")
            inv = export_ctest_inventory(BUILD_DIR, config="Fast", label_regex="^fast$")
            entries = inv["tests"]
            self.assertGreater(len(entries), 100)
            names = [e["name"] for e in entries]
            self.assertEqual(len(names), len(set(names)), "duplicate CTest names in Fast inventory")
            sample = entries[0]
            self.assertEqual(sample["config"], "Fast")
            self.assertTrue(sample["command_digest"])
            self.assertIn("litmus", ISOLATED_FRESH_ONLY)

        def test_02_duplicate_ctest_name_rejected(self):
            dup_json = {
                "tests": [
                    {"name": "dup-test", "command": ["echo", "1"], "properties": []},
                    {"name": "dup-test", "command": ["echo", "2"], "properties": []},
                ]
            }
            with self.assertRaises(ValueError):
                parse_ctest_json(dup_json, config="Fast")

        def test_03_inner_case_enumeration_fmt_and_safety_lint(self):
            for flag, expected_suite in (
                ([], "fmt-lexer"),
                (["--layout"], "fmt-layout"),
                (["--render"], "fmt-render"),
            ):
                proc = subprocess.run(
                    [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--list-cases", *flag],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    check=True,
                )
                data = json.loads(proc.stdout)
                self.assertEqual(data["schema"], "agni-case-inventory/1")
                self.assertEqual(data["suite"], expected_suite)
                self.assertEqual(data["count"], len(data["cases"]))
                self.assertGreater(data["count"], 50)
                ids = [c["id"] for c in data["cases"]]
                self.assertEqual(len(ids), len(set(ids)), f"duplicate IDs in {expected_suite}")

            lint_proc = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "integration" / "test_lint_and_policy.py"), "--list-cases"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=True,
            )
            lint_data = json.loads(lint_proc.stdout)
            self.assertEqual(lint_data["schema"], "agni-case-inventory/1")
            self.assertEqual(lint_data["suite"], "safety-lint")
            self.assertEqual(lint_data["targets"], ["windows-x64", "linux-x64", "macos-arm64"])
            self.assertGreater(lint_data["std_file_count"], 5)
            std_cases = [c for c in lint_data["cases"] if c["kind"] == "std_target_check"]
            self.assertEqual(len(std_cases), lint_data["std_file_count"] * 3)

        def test_04_verify_two_jobs_fault_injection_v01_v02(self):
            common = {"llvm-smoke", "ergonomics-lowering", "sanitize-address", "vendor-stage"}
            smoke = {"conformance-smoke-0", "conformance-smoke-1", "conformance-smoke-2"}
            controls = {"gates-timeout-scale", "heavy-gate-lock"}
            inv = sorted(common | smoke | controls | {"fmt-lexer", "fmt-layout", "fmt-render", "integration-lint-policy"})
            job0 = sorted(common | {"conformance-smoke-0", "conformance-smoke-2", "gates-timeout-scale", "fmt-lexer", "fmt-layout"})
            job1 = sorted(common | {"conformance-smoke-1", "heavy-gate-lock", "fmt-render", "integration-lint-policy"})
            verify_two_jobs(inv, job0, job1, common=common, smoke=smoke, controls=controls)

            # V01: missing case
            with self.assertRaises(ValueError):
                verify_two_jobs(inv, [x for x in job0 if x != "fmt-lexer"], job1, common=common, smoke=smoke, controls=controls)
            # V01: duplicate non-common case
            with self.assertRaises(ValueError):
                verify_two_jobs(inv, job0 + ["fmt-render"], job1, common=common, smoke=smoke, controls=controls)
            # V01: renamed / extra unknown case
            with self.assertRaises(ValueError):
                verify_two_jobs(inv, job0 + ["bogus-case"], job1, common=common, smoke=smoke, controls=controls)
            # V02: missing COMMON replica on job1
            with self.assertRaises(ValueError):
                verify_two_jobs(inv, job0, [x for x in job1 if x != "llvm-smoke"], common=common, smoke=smoke, controls=controls)
            # V02: missing SMOKE coverage on job1
            j0_all_smoke = sorted(set(job0) | {"conformance-smoke-1"})
            j1_no_smoke = [x for x in job1 if x != "conformance-smoke-1"]
            with self.assertRaises(ValueError):
                verify_two_jobs(inv, j0_all_smoke, j1_no_smoke, common=common, smoke=smoke, controls=controls)

        def test_05_accounting_reconciliation_and_v03_faults(self):
            summary = AccountingSummary(
                inventory=10,
                selected=8,
                user_filtered=2,
                out_of_scope=0,
                fresh_pass=7,
                fresh_fail=0,
                skipped=1,
                reused=0,
                infra_error=0,
                cancelled=0,
                unstarted=0,
            )
            self.assertEqual(summary.verify(require_complete_fresh=True), [])

            # Certified cache hit is rejected when fresh-complete is required.
            bad_reuse = AccountingSummary(
                inventory=2, selected=2, user_filtered=0, out_of_scope=0,
                fresh_pass=1, fresh_fail=0, skipped=0, reused=1,
                infra_error=0, cancelled=0, unstarted=0,
            )
            self.assertTrue(bad_reuse.verify(require_complete_fresh=True))

            # V03: reconcile_obligations catches unapproved skip and missing obligation.
            ok_summary, ok_errs = reconcile_obligations(
                ["a", "b", "c"],
                {"a": "fresh_pass", "b": "fresh_pass", "c": "skipped"},
                allowed_skips={"c"},
            )
            self.assertEqual(ok_errs, [])
            self.assertEqual(ok_summary.fresh_pass, 2)
            self.assertEqual(ok_summary.skipped, 1)

            _, skip_errs = reconcile_obligations(
                ["a", "b"],
                {"a": "fresh_pass", "b": "skipped"},
                allowed_skips=set(),
            )
            self.assertTrue(any("unapproved skip" in e for e in skip_errs))

            _, missing_errs = reconcile_obligations(["a", "b"], {"a": "fresh_pass"})
            self.assertTrue(any("missing obligations" in e for e in missing_errs))

        def test_06_paired_evidence_bootstrap_and_validation(self):
            samples = [
                {"pair_id": i, "base_ms": b, "cand_ms": c, "base_rc": 0, "cand_rc": 0}
                for i, (b, c) in enumerate([(10.0, 7.0), (10.2, 7.1), (9.8, 6.9), (10.1, 7.0), (9.9, 7.2)])
            ]
            stats = summarize_paired_samples(samples, seed=42)
            self.assertGreater(stats["speedup"], 1.3)
            self.assertLess(stats["interval95"][1], 0.85)
            rec = empty_evidence("P00", "synthetic-check", "W00")
            rec["status"] = "completed"
            rec["decision"] = "adopt"
            rec["accounting"] = {
                "selected": 10, "fresh_pass": 10, "fresh_fail": 0, "skipped": 0,
                "reused": 0, "infra_error": 0, "cancelled": 0, "unstarted": 0,
            }
            rec["comparison"] = {"missing": 0, "unexpected": 0, "mismatches": 0}
            rec["paired_samples"] = samples
            rec["summary"] = stats
            self.assertEqual(validate_evidence(rec, require_adopted=True), [])

    return [("InventoryAndAccounting", TestTP00InventoryAndAccounting)]


def _section_scheduling() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P01 verification: deterministic duration-balanced Linux Fast scheduling."""


    import os
    from pathlib import Path
    import random
    import subprocess
    import sys
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.accounting import COMMON_FAST, REQUIRED_CONTROLS, SMOKE_FAST
    from test_perf.inventory import CTestEntry, TestIdentity
    from test_perf.scheduler import (
        DEFAULT_HISTORY_PATH,
        load_history,
        plan_fast_jobs,
    )


    def _entry(
        name: str,
        *,
        cost: float | None = None,
        processors: int = 1,
        run_serial: bool = False,
        depends: tuple[str, ...] = (),
        fixtures_setup: tuple[str, ...] = (),
        fixtures_required: tuple[str, ...] = (),
        resource_locks: tuple[str, ...] = (),
    ) -> CTestEntry:
        return CTestEntry(
            name=name,
            config="Fast",
            command=["echo", name],
            working_dir="",
            cost=cost,
            processors=processors,
            run_serial=run_serial,
            depends=list(depends),
            fixtures_setup=list(fixtures_setup),
            fixtures_required=list(fixtures_required),
            resource_locks=list(resource_locks),
        )


    def _base_entries(extra: list[CTestEntry] | None = None) -> list[CTestEntry]:
        required = sorted(COMMON_FAST | SMOKE_FAST | REQUIRED_CONTROLS)
        entries = [_entry(name) for name in required]
        if extra:
            entries.extend(extra)
        return entries


    class TestTP01Scheduling(unittest.TestCase):
        def test_01_historical_fast_imbalance_reduction(self):
            history = load_history(DEFAULT_HISTORY_PATH)
            self.assertIsNotNone(history)
            entries = _base_entries(
                [
                    _entry(name, run_serial=(name in ("litmus", "borrow-scaling")))
                    for name in sorted(history["durations"])
                    if name not in (COMMON_FAST | SMOKE_FAST | REQUIRED_CONTROLS)
                ]
            )
            for i in range(200):
                entries.append(_entry(f"unit-fast-{i:03d}", cost=0.25))

            legacy = plan_fast_jobs(entries, num_jobs=2, mode="legacy", history=history, outer_slots=2)
            balanced = plan_fast_jobs(entries, num_jobs=2, mode="balanced", history=history, outer_slots=2)

            self.assertEqual(balanced.mode, "balanced")
            self.assertIsNone(balanced.fallback_reason)
            self.assertLessEqual(balanced.imbalance_ratio, 0.10)
            self.assertLess(balanced.predicted_max_makespan, legacy.predicted_max_makespan)

        def test_02_shuffled_inventories_produce_identical_digest_v04(self):
            history = load_history(DEFAULT_HISTORY_PATH)
            entries = _base_entries(
                [
                    _entry("fmt-layout", cost=180.0),
                    _entry("fmt-lexer", cost=80.0),
                    _entry("fmt-render", cost=80.0),
                    _entry("lc4-safety-lint", cost=135.0),
                    _entry("as06-package-consumers", cost=120.0),
                    _entry("tie-case-a", cost=25.0),
                    _entry("tie-case-b", cost=25.0),
                    _entry("tie-case-c", cost=25.0),
                    _entry("regex+special[name].1", cost=12.0),
                    _entry("unicode-\u00e9-case", cost=12.0),
                ]
            )
            ref = plan_fast_jobs(entries, num_jobs=2, mode="balanced", history=history, outer_slots=2)
            rng = random.Random(20261227)
            for _ in range(10):
                shuffled = list(entries)
                rng.shuffle(shuffled)
                plan = plan_fast_jobs(shuffled, num_jobs=2, mode="balanced", history=history, outer_slots=2)
                self.assertEqual(plan.plan_digest, ref.plan_digest)
                self.assertEqual(plan.assignments, ref.assignments)

        def test_03_cross_process_hash_seed_determinism(self):
            code = (
                "import sys; sys.path.insert(0, 'scripts'); "
                "from test_perf.accounting import COMMON_FAST, REQUIRED_CONTROLS, SMOKE_FAST; "
                "from test_perf.inventory import CTestEntry; "
                "from test_perf.scheduler import DEFAULT_HISTORY_PATH, load_history, plan_fast_jobs; "
                "h = load_history(DEFAULT_HISTORY_PATH); "
                "names = sorted(COMMON_FAST | REQUIRED_CONTROLS | SMOKE_FAST | set(h['durations'])); "
                "entries = [CTestEntry(name=n, config='Fast', command=['echo', n], working_dir='') for n in names]; "
                "print(plan_fast_jobs(entries, num_jobs=2, mode='balanced', history=h).plan_digest)"
            )
            digests = set()
            for seed in ("1", "42", "999999"):
                env = dict(os.environ, PYTHONHASHSEED=seed)
                out = subprocess.check_output([sys.executable, "-c", code], cwd=ROOT, env=env, text=True).strip()
                digests.add(out)
            self.assertEqual(len(digests), 1, f"non-deterministic across PYTHONHASHSEED: {digests}")

        def test_04_missing_or_corrupt_history_falls_back_cleanly(self):
            entries = _base_entries([_entry("alpha", cost=10.0), _entry("beta", cost=20.0)])
            plan = plan_fast_jobs(entries, num_jobs=2, mode="balanced", history=None, outer_slots=2)
            self.assertEqual(plan.mode, "legacy")
            self.assertEqual(plan.fallback_reason, "missing_or_corrupt_history")
            self.assertIsNone(load_history(ROOT / "scripts" / "test_perf" / "nonexistent_history.json"))

        def test_05_fixture_dependency_and_pin_constraints_v05(self):
            entries = _base_entries(
                [
                    _entry("fix-setup", cost=5.0, fixtures_setup=("db_fix",)),
                    _entry("fix-consumer-a", cost=90.0, fixtures_required=("db_fix",)),
                    _entry("fix-consumer-b", cost=80.0, depends=("fix-consumer-a",)),
                    _entry("pinned-only-j1", cost=120.0),
                    _entry("other-heavy", cost=110.0),
                ]
            )
            plan = plan_fast_jobs(
                entries,
                num_jobs=2,
                mode="balanced",
                history={"durations": {}, "post_stages": {}},
                pinned_map={"pinned-only-j1": 1},
                outer_slots=2,
            )
            j0, j1 = set(plan.assignments[0]), set(plan.assignments[1])
            for member in ("fix-setup", "fix-consumer-a", "fix-consumer-b"):
                self.assertEqual(member in j0, "fix-setup" in j0)
                self.assertEqual(member in j1, "fix-setup" in j1)
            self.assertIn("pinned-only-j1", j1)
            self.assertNotIn("pinned-only-j1", j0)

            with self.assertRaises(ValueError):
                plan_fast_jobs(
                    entries,
                    num_jobs=2,
                    mode="balanced",
                    history={"durations": {}, "post_stages": {}},
                    pinned_map={"fix-setup": 0, "fix-consumer-b": 1},
                    outer_slots=2,
                )

        def test_06_more_jobs_than_smoke_cases_replicates_smoke(self):
            entries = _base_entries([_entry(f"t-{i}", cost=10.0 + i) for i in range(6)])
            plan = plan_fast_jobs(entries, num_jobs=4, mode="balanced", history={"durations": {}, "post_stages": {}})
            for j, assigned in enumerate(plan.assignments):
                self.assertTrue(set(assigned) & SMOKE_FAST, f"job {j} missing smoke coverage")
                self.assertTrue(COMMON_FAST.issubset(set(assigned)), f"job {j} missing COMMON")

        def test_07_ci_linux_fast_dry_run_on_build_release(self):
            build_dir = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)
            if not (build_dir / "CTestTestfile.cmake").exists():
                self.skipTest("build-release not present")
            for mode in ("balanced", "shadow", "legacy"):
                res = subprocess.run(
                    [
                        sys.executable,
                        str(ROOT / "scripts" / "ci_linux_fast.py"),
                        str(build_dir),
                        "0",
                        "--mode",
                        mode,
                        "--dry-run",
                    ],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn("Fast shard 0:", res.stdout)
                self.assertIn("Fast shard 1:", res.stdout)

    return [("Scheduling", TestTP01Scheduling)]


def _section_corpus_runners() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P02 verification: binary batch transport, compile-once equivalence, and rollback."""


    import os
    from pathlib import Path
    import shutil
    import struct
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.batch_codec import (
        BatchInputRecord,
        BatchProtocolError,
        MODE_LAYOUT,
        MODE_LEXER,
        RESP_MAGIC,
        chunk_records,
        decode_layout_response,
        decode_lexer_response,
        encode_request,
    )


    class TestTP02CorpusRunners(unittest.TestCase):
        def test_01_batch_codec_raw_bytes_and_chunking_v06(self):
            tricky = [
                BatchInputRecord(0, b""),
                BatchInputRecord(1, b"\xef\xbb\xbfmodule m;\r\nfn main(): i32 { return 0; }\r\n"),
                BatchInputRecord(2, b"let s = \"a\x00b\";\xff\n"),
                BatchInputRecord(3, b"x" * 2048),
            ]
            raw = encode_request(MODE_LEXER, tricky)
            self.assertTrue(raw.startswith(b"AGFB"))
            batches, oversized = chunk_records(tricky, max_cases=2, max_bytes=1024)
            self.assertEqual(len(oversized), 1)
            self.assertEqual(oversized[0].case_id, 3)
            flattened = [r.case_id for b in batches for r in b] + [r.case_id for r in oversized]
            self.assertEqual(sorted(flattened), [0, 1, 2, 3])

        def test_02_batch_codec_rejects_corrupt_truncated_duplicate_unknown_v06(self):
            # Truncated header
            with self.assertRaises(BatchProtocolError):
                decode_lexer_response(b"AGFR")
            # Wrong magic
            with self.assertRaises(BatchProtocolError):
                decode_lexer_response(struct.pack("<4sIII", b"NOPE", 1, MODE_LEXER, 0))
            # Wrong mode
            with self.assertRaises(BatchProtocolError):
                decode_lexer_response(struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LAYOUT, 0))
            # Duplicate case_id
            dup = (
                struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LEXER, 2)
                + struct.pack("<6I", 7, 0, 0, 0, 0, 0)
                + struct.pack("<6I", 7, 0, 0, 0, 0, 0)
            )
            with self.assertRaises(BatchProtocolError):
                decode_lexer_response(dup, expected_ids=[7])
            # Missing / unknown expected id
            one = struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LEXER, 1) + struct.pack("<6I", 9, 0, 0, 0, 0, 0)
            with self.assertRaises(BatchProtocolError):
                decode_lexer_response(one, expected_ids=[1])
            # Truncated layout payload
            bad_layout = struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LAYOUT, 1) + struct.pack("<5I", 0, 0, 5, 0, 0)
            with self.assertRaises(BatchProtocolError):
                decode_layout_response(bad_layout, expected_ids=[0])

        def test_03_batch_vs_legacy_equivalence_and_rollback_v07_v08(self):
            build_dir = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)
            agni = build_dir / ("agni.exe" if os.name == "nt" else "agni")
            probe = build_dir / ("agni-lex-probe.exe" if os.name == "nt" else "agni-lex-probe")
            if not (agni.exists() and probe.exists()):
                self.skipTest("build-release agni / agni-lex-probe not present")

            sample_files = [
                ROOT / "tools" / "fmt" / "lex.agni",
                ROOT / "examples" / "hello.agni",
            ]
            sample_files = [p for p in sample_files if p.exists()]
            self.assertGreaterEqual(len(sample_files), 1)

            with tempfile.TemporaryDirectory(prefix="tp02-equiv-") as td:
                td_path = Path(td)
                # Also include a malformed UTF-8 + NUL file and a valid CRLF+BOM file.
                edge_bad = td_path / "err-utf8-nul.agni"
                edge_bad.write_bytes(b"let a = 1;\x00\xff\n")
                edge_bom = td_path / "ok-bom-crlf.agni"
                edge_bom.write_bytes(b"\xef\xbb\xbfmodule m;\r\nfn main(): i32 { return 0; }\r\n")
                inputs = [str(p) for p in [*sample_files, edge_bad, edge_bom]]

                # Lexer: batched vs AGNI_FMT_LEGACY=1
                batch_lex = subprocess.run(
                    [sys.executable, str(ROOT / "tests" / "test_fmt.py"), str(agni), str(probe), str(td_path / "b-lex"), *inputs],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(batch_lex.returncode, 0, batch_lex.stdout + batch_lex.stderr)
                legacy_lex = subprocess.run(
                    [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--legacy", str(agni), str(probe), str(td_path / "l-lex"), *inputs],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(legacy_lex.returncode, 0, legacy_lex.stdout + legacy_lex.stderr)
                self.assertEqual(batch_lex.stdout.splitlines(), legacy_lex.stdout.splitlines())

                # Layout: batched vs AGNI_FMT_LEGACY=1 on valid inputs
                valid_inputs = [str(p) for p in [*sample_files, edge_bom]]
                batch_lay = subprocess.run(
                    [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--layout", str(agni), str(probe), str(td_path / "b-lay"), *valid_inputs],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(batch_lay.returncode, 0, batch_lay.stdout + batch_lay.stderr)
                legacy_lay = subprocess.run(
                    [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--legacy", "--layout", str(agni), str(probe), str(td_path / "l-lay"), *valid_inputs],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(legacy_lay.returncode, 0, legacy_lay.stdout + legacy_lay.stderr)
                self.assertEqual(batch_lay.stdout.splitlines(), legacy_lay.stdout.splitlines())

    return [("CorpusRunners", TestTP02CorpusRunners)]


def _section_in_process_session() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P03 verification: in-process CompilerTestSession parity vs CLI and V09/V10 checks."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.worker_pool import WorkerPool, WorkerRequest

    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)
    EXT = ".exe" if os.name == "nt" else ""


    class TestTP03InProcessSessions(unittest.TestCase):
        def test_01_cpp_session_isolation_suite_v10(self):
            exe = BUILD_DIR / f"agni-test-session-tests{EXT}"
            if not exe.exists():
                self.skipTest(f"{exe} not built")
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("CompilerTestSessionTests: OK", res.stdout)

        def test_02_session_vs_cli_differential_parity(self):
            agni = BUILD_DIR / f"agni{EXT}"
            worker = BUILD_DIR / f"agni-test-worker{EXT}"
            if not (agni.exists() and worker.exists()):
                self.skipTest("agni or agni-test-worker not built")

            fixtures = [
                ("valid-arith", b"module m;\npub fn f(a: i32, b: i32): i32 { return a + b; }\n", True),
                ("err-type", b"module m;\nfn f(): i32 { return true; }\n", False),
                ("err-undef", b"module m;\nfn f(): i32 { return missing_ident; }\n", False),
                ("err-parse", b"module m;\nfn f( { }\n", False),
            ]

            with tempfile.TemporaryDirectory(prefix="tp03-diff-") as td, WorkerPool(worker) as pool:
                td_path = Path(td)
                for name, src, expect_ok in fixtures:
                    fpath = td_path / f"{name}.agni"
                    fpath.write_bytes(src)
                    cli = subprocess.run(
                        [str(agni), "check", str(fpath), "--no-daemon", "--format", "json", "--diagnostics-version", "1.2"],
                        cwd=ROOT,
                        capture_output=True,
                        text=True,
                        timeout=60,
                    )
                    cli_ok = cli.returncode == 0
                    cli_data = json.loads(cli.stdout)
                    cli_codes = [d["code"] for d in cli_data.get("diagnostics", []) if d["severity"] == "error"]

                    obs = pool.run_case(
                        WorkerRequest(
                            request_id=f"diff-{name}",
                            case_id=name,
                            source=src,
                            path=str(fpath),
                            stage="borrow",
                        )
                    )
                    self.assertTrue(obs.audit_clean)
                    self.assertEqual(obs.succeeded, expect_ok, f"{name}: session={obs}")
                    self.assertEqual(cli_ok, expect_ok, f"{name}: cli={cli.stdout}")
                    sess_codes = [d["code"] for d in obs.diagnostics if d["severity"] == "error"]
                    self.assertEqual(sess_codes, cli_codes, f"{name}: diagnostic code drift")

        def test_03_safety_lint_three_target_matrix_inventory_v09(self):
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "integration" / "test_lint_and_policy.py"), "--list-cases"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=True,
            )
            data = json.loads(proc.stdout)
            self.assertEqual(data["targets"], ["windows-x64", "linux-x64", "macos-arm64"])
            std_cases = [c for c in data["cases"] if c["kind"] == "std_target_check"]
            by_file: dict[str, set[str]] = {}
            for c in std_cases:
                by_file.setdefault(c["file"], set()).add(c["target"])
            for rel, tgts in by_file.items():
                self.assertEqual(tgts, {"windows-x64", "linux-x64", "macos-arm64"}, f"missing target for {rel}")

    return [("InProcessSessions", TestTP03InProcessSessions)]


def _section_worker_pool() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P04 verification: persistent isolated workers, recycling, crash recovery, protocol guards."""


    import io
    import os
    from pathlib import Path
    import random
    import struct
    import sys
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.worker_pool import (
        MAX_FRAME_BYTES,
        WorkerPool,
        WorkerProtocolError,
        WorkerRequest,
        encode_frame,
        read_json_frame,
    )

    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)
    EXT = ".exe" if os.name == "nt" else ""


    class TestTP04Workers(unittest.TestCase):
        def _worker_bin(self) -> Path:
            exe = BUILD_DIR / f"agni-test-worker{EXT}"
            if not exe.exists():
                self.skipTest(f"{exe} not built")
            return exe

        def test_01_frame_protocol_bounds_and_truncation_v29(self):
            # Oversized outbound frame rejected before writing.
            with self.assertRaises(WorkerProtocolError):
                encode_frame(b"x" * 32, max_bytes=16)
            # Oversized inbound header rejected before reading payload.
            oversized = struct.pack("<I", MAX_FRAME_BYTES + 1)
            with self.assertRaises(WorkerProtocolError):
                read_json_frame(io.BytesIO(oversized))
            # Truncated payload rejected cleanly.
            truncated = struct.pack("<I", 20) + b'{"type":"Ready"'
            with self.assertRaises(WorkerProtocolError):
                read_json_frame(io.BytesIO(truncated))
            # Malformed JSON rejected cleanly.
            bad_json = struct.pack("<I", 4) + b"{bad"
            with self.assertRaises(WorkerProtocolError):
                read_json_frame(io.BytesIO(bad_json))

        def test_02_randomized_stress_and_order_independence_v11(self):
            exe = self._worker_bin()
            corpus = [
                ("ok-add", b"module m;\nfn add(a: i32, b: i32): i32 { return a + b; }\n", "linux-x64", True),
                ("ok-win", b"module m;\nfn f(): i32 { return 42; }\n", "windows-x64", True),
                ("ok-mac", b"module m;\nfn g(x: i32): i32 { return x * 2; }\n", "macos-arm64", True),
                ("err-type", b"module m;\nfn bad(): i32 { return false; }\n", "linux-x64", False),
                ("err-utf8", b"module m;\nlet x = 1;\xff\n", "linux-x64", False),
            ]
            rng = random.Random(20261227)
            baseline_sigs: dict[str, tuple[bool, str, tuple[str, ...]]] = {}
            with WorkerPool(exe, max_cases_per_worker=100) as pool:
                for i in range(260):
                    name, src, target, expect_ok = corpus[i % len(corpus)] if i < len(corpus) else rng.choice(corpus)
                    res = pool.run_case(
                        WorkerRequest(
                            request_id=f"req-{i}",
                            case_id=name,
                            source=src,
                            target=target,
                            stage="borrow",
                        )
                    )
                    self.assertTrue(res.audit_clean)
                    self.assertEqual(res.succeeded, expect_ok)
                    sig = (res.succeeded, res.outcome, tuple(d["code"] for d in res.diagnostics))
                    if name not in baseline_sigs:
                        baseline_sigs[name] = sig
                    else:
                        self.assertEqual(sig, baseline_sigs[name], f"order-dependent drift on {name}")
                # 260 cases with max_cases=100 must recycle cleanly (>= 3 spawns, >= 2 recycles).
                self.assertGreaterEqual(pool.total_spawns, 3)
                self.assertGreaterEqual(pool.total_recycles, 2)

        def test_03_crash_mid_batch_recovery_and_epoch_fencing_v12(self):
            exe = self._worker_bin()
            with WorkerPool(exe, max_cases_per_worker=50) as pool:
                ok1 = pool.run_case(
                    WorkerRequest(request_id="c1", case_id="ok1", source=b"module m;\nfn f(): i32 { return 1; }\n")
                )
                self.assertTrue(ok1.succeeded)
                gen1 = ok1.worker_generation

                # Inject deterministic worker crash right after Began.
                with self.assertRaises(WorkerProtocolError):
                    pool.run_case(
                        WorkerRequest(
                            request_id="c2-crash",
                            case_id="crash-case",
                            source=b"module m;\n",
                            crash_after_began=True,
                        )
                    )
                self.assertEqual(pool.total_crashes, 1)

                # Next case must spawn a fresh generation cleanly with zero contamination.
                ok3 = pool.run_case(
                    WorkerRequest(request_id="c3", case_id="ok3", source=b"module m;\nfn f(): i32 { return 2; }\n")
                )
                self.assertTrue(ok3.succeeded)
                self.assertTrue(ok3.audit_clean)
                self.assertGreater(ok3.worker_generation, gen1)

    return [("Workers", TestTP04Workers)]


def _section_fixture_cache() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P05 verification: immutable shared fixtures, safe cloning, and unified resource admission."""


    from concurrent.futures import ThreadPoolExecutor
    from pathlib import Path
    import sys
    import tempfile
    import threading
    import time
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.admission import JobResources, ResourceAdmission
    from test_perf.fixtures import FixtureError, FixtureRecipe, FixtureRegistry


    class TestTP05FixturesAndAdmission(unittest.TestCase):
        def test_01_concurrent_single_producer_and_mutable_isolation_v13(self):
            with tempfile.TemporaryDirectory(prefix="tp05-fix-") as td:
                td_path = Path(td)
                reg = FixtureRegistry(td_path / "store")
                recipe = FixtureRecipe(
                    name="pkg-seed",
                    producer="tp05-test",
                    recipe_version="1",
                    toolchain_digest="tc-abc123",
                    variant="release",
                    inputs={"src/main.agni": "deadbeef"},
                )
                build_calls = 0
                lock = threading.Lock()

                def build_fixture(dest: Path) -> None:
                    nonlocal build_calls
                    with lock:
                        build_calls += 1
                    time.sleep(0.05)
                    (dest / "src").mkdir(parents=True, exist_ok=True)
                    (dest / "src" / "main.agni").write_text("module m;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

                # 8 concurrent consumers must trigger exactly 1 build and 7 hits.
                with ThreadPoolExecutor(max_workers=8) as ex:
                    paths = list(ex.map(lambda _: reg.ensure_published(recipe, build_fixture), range(8)))
                self.assertEqual(build_calls, 1)
                self.assertEqual(reg.builds_performed, 1)
                self.assertEqual(reg.hits, 7)
                self.assertEqual(len(set(paths)), 1)

                # Mutable copy isolation: mutating consumer workspace must NOT affect shared fixture.
                ws1 = reg.checkout_mutable_copy(recipe, td_path / "ws1")
                ws2 = reg.checkout_mutable_copy(recipe, td_path / "ws2")
                (ws1 / "src" / "main.agni").write_text("MUTATED\n", encoding="utf-8")
                self.assertIn("return 0", (ws2 / "src" / "main.agni").read_text(encoding="utf-8"))
                self.assertTrue(reg.verify_generation(reg.generation_dir(recipe)))

        def test_02_producer_failure_leaves_no_partial_generation(self):
            with tempfile.TemporaryDirectory(prefix="tp05-fail-") as td:
                reg = FixtureRegistry(Path(td) / "store")
                recipe = FixtureRecipe(
                    name="failing-seed",
                    producer="tp05-test",
                    recipe_version="1",
                    toolchain_digest="tc-1",
                    variant="dev",
                    inputs={"a": "1"},
                )

                def broken_builder(dest: Path) -> None:
                    (dest / "partial.txt").write_text("half-built", encoding="utf-8")
                    raise RuntimeError("simulated producer crash")

                with self.assertRaises(RuntimeError):
                    reg.ensure_published(recipe, broken_builder)

                self.assertFalse(reg.generation_dir(recipe).exists())
                leftovers = list((Path(td) / "store").glob(".staging-*"))
                self.assertEqual(leftovers, [])

        def test_03_unified_admission_cpu_mem_locks_and_serial_fallback_v14(self):
            adm = ResourceAdmission(max_cpu=4, max_memory_mb=1024)
            active_lock_a = 0
            max_lock_a = 0
            mu = threading.Lock()

            def work_locked(idx: int) -> bool:
                nonlocal active_lock_a, max_lock_a
                # Reverse lock order on odd threads; canonical sorting must prevent deadlock.
                locks = ("lock-a", "lock-b") if idx % 2 == 0 else ("lock-b", "lock-a")
                with adm.lease(JobResources(cpu_permits=2, memory_mb=256, exclusive_locks=locks)):
                    with mu:
                        active_lock_a += 1
                        max_lock_a = max(max_lock_a, active_lock_a)
                    time.sleep(0.01)
                    with mu:
                        active_lock_a -= 1
                return True

            with ThreadPoolExecutor(max_workers=6) as ex:
                results = list(ex.map(work_locked, range(8)))
            self.assertTrue(all(results))
            self.assertEqual(max_lock_a, 1)
            self.assertLessEqual(adm.peak_cpu, 4)
            self.assertLessEqual(adm.peak_memory_mb, 1024)

            # Oversized job exceeding steady-state budget must still run via serial fallback.
            with adm.lease(JobResources(cpu_permits=8, memory_mb=2048)) as grant:
                self.assertTrue(grant["serial_fallback"])
            self.assertEqual(adm.serial_fallbacks, 1)

    return [("FixturesAndAdmission", TestTP05FixturesAndAdmission)]


def _section_impact_selection() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P06 verification: conservative impact selection, global fallbacks, shadow recall."""


    from pathlib import Path
    import sys
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.impact import ImpactGraph, evaluate_shadow_recall, select_impacted


    class TestTP06ImpactAnalysis(unittest.TestCase):
        def _sample_graph_and_inv(self):
            inv = [
                "fmt-lexer",
                "fmt-layout",
                "fmt-render",
                "fmt-cli",
                "formatter",
                "type-parser",
                "borrow-regions",
                "borrow-diff",
                "llvm-smoke",
                "conformance-smoke-0",
                "doc-links",
                "doc-rationale",
                "setup-fixture",
            ]
            g = ImpactGraph(generation="gen-1")
            g.add_edge("tools/fmt/lex.agni", "tools/fmt/layout.agni")
            g.add_edge("tools/fmt/layout.agni", "fmt-layout")
            g.add_edge("tools/fmt/lex.agni", "fmt-lexer")
            g.add_edge("src/borrow/Check.cpp", "borrow-regions")
            g.add_edge("src/borrow/Check.cpp", "borrow-diff")
            g.test_prerequisites["borrow-diff"] = {"setup-fixture"}
            return g, inv

        def test_01_narrow_edit_transitive_and_prerequisites_v15(self):
            g, inv = self._sample_graph_and_inv()
            sel = select_impacted(
                ["src/borrow/Check.cpp"],
                inv,
                graph=g,
                mandatory_smoke=["conformance-smoke-0"],
                unresolved_failures=["llvm-smoke"],
                durations={"borrow-regions": 2.0, "borrow-diff": 70.0, "setup-fixture": 1.0, "llvm-smoke": 5.0},
            )
            self.assertFalse(sel.fallback_full)
            self.assertIn("borrow-regions", sel.selected)
            self.assertIn("borrow-diff", sel.selected)
            self.assertIn("setup-fixture", sel.selected)
            self.assertIn("conformance-smoke-0", sel.selected)
            # Unresolved previous failure prioritized first.
            self.assertEqual(sel.selected[0], "llvm-smoke")
            self.assertNotIn("doc-links", sel.selected)

        def test_02_global_change_and_incomplete_graph_fall_back_to_full_v16(self):
            g, inv = self._sample_graph_and_inv()
            # Global trigger: src/model/Program.hpp
            sel_global = select_impacted(["src/model/Program.hpp"], inv, graph=g)
            self.assertTrue(sel_global.fallback_full)
            self.assertEqual(set(sel_global.selected), set(inv))

            # Invalid baseline -> full fallback
            sel_base = select_impacted(["tools/fmt/lex.agni"], inv, graph=g, baseline_valid=False)
            self.assertTrue(sel_base.fallback_full)
            self.assertEqual(sel_base.fallback_reason, "invalid_or_missing_baseline")
            self.assertEqual(set(sel_base.selected), set(inv))

            # Incomplete graph -> full fallback
            g_inc = ImpactGraph(generation="gen-2", complete=False)
            sel_inc = select_impacted(["tools/fmt/lex.agni"], inv, graph=g_inc)
            self.assertTrue(sel_inc.fallback_full)
            self.assertEqual(sel_inc.fallback_reason, "incomplete_impact_graph")

        def test_03_explicit_filter_discloses_partial_and_old_graph_deletion_v17(self):
            g, inv = self._sample_graph_and_inv()
            old_g = ImpactGraph(generation="gen-0")
            old_g.add_edge("src/legacy/Removed.hpp", "type-parser")

            sel = select_impacted(
                ["src/legacy/Removed.hpp"],
                inv,
                graph=g,
                old_graph=old_g,
                explicit_filter={"fmt-lexer"},
            )
            self.assertTrue(sel.partial_due_to_filter)
            self.assertIn("type-parser", sel.excluded_impacted)
            self.assertEqual(sel.selected, ())

        def test_04_shadow_recall_evaluator(self):
            report = evaluate_shadow_recall(
                [
                    ("chg-1", {"fmt-lexer", "fmt-layout"}, {"fmt-lexer", "fmt-layout", "conformance-smoke-0"}),
                    ("chg-2", {"borrow-diff"}, {"borrow-regions"}),
                ]
            )
            self.assertEqual(report["recall_status"], "measured")
            self.assertEqual(report["total_failures"], 3)
            self.assertEqual(report["matched_failures"], 2)
            self.assertEqual(len(report["misses"]), 1)
            self.assertEqual(report["misses"][0]["missed_failures"], ["borrow-diff"])

            unmeasured = evaluate_shadow_recall([("chg-clean", set(), {"fmt-lexer"})])
            self.assertEqual(unmeasured["recall_status"], "unmeasured")
            self.assertIsNone(unmeasured["recall"])

    return [("ImpactAnalysis", TestTP06ImpactAnalysis)]


def _section_verdict_cache() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P07 verification: content-addressed verdict cache keys, allowlist, audit, eviction."""


    from dataclasses import replace
    from pathlib import Path
    import sys
    import tempfile
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.verdict_cache import (
        LocalVerdictCache,
        VerdictKeyInputs,
        is_eligible,
        should_audit_hit,
    )


    def _sample_inputs(**overrides) -> VerdictKeyInputs:
        base = VerdictKeyInputs(
            case_id="fmt-lexer::corpus::examples/hello.agni",
            family="fmt-lexer-case",
            variant="default",
            test_impl_digest="impl-1",
            oracle_digest="oracle-1",
            options={"mode": "lexer"},
            toolchain_digest="tc-1",
            stdlib_digest="std-1",
            target="windows-x64",
            profile="release",
            sanitizer="none",
            source_closure_digests={"examples/hello.agni": "sha-a"},
            fixture_digest="fix-1",
            absent_paths=("local.toml",),
            relevant_env={"LC_ALL": "C"},
            execution_mode="batch",
            isolation_mode="worker-reset",
        )
        return replace(base, **overrides)


    class TestTP07VerdictCache(unittest.TestCase):
        def test_01_every_key_group_mutation_invalidates_digest_v18(self):
            base = _sample_inputs()
            base_key = base.compute_key()
            mutations = [
                _sample_inputs(case_id="other-case"),
                _sample_inputs(oracle_digest="oracle-2"),
                _sample_inputs(options={"mode": "layout"}),
                _sample_inputs(toolchain_digest="tc-2"),
                _sample_inputs(target="linux-x64"),
                _sample_inputs(sanitizer="asan"),
                _sample_inputs(source_closure_digests={"examples/hello.agni": "sha-b"}),
                _sample_inputs(absent_paths=("local.toml", "extra.agni")),
                _sample_inputs(relevant_env={"LC_ALL": "en_US.UTF-8"}),
                _sample_inputs(execution_mode="legacy"),
                _sample_inputs(namespace="v2"),
            ]
            for mutated in mutations:
                self.assertNotEqual(mutated.compute_key(), base_key)

        def test_02_eligibility_and_never_cache_failures_or_ineligible_v19(self):
            self.assertTrue(is_eligible("fmt-lexer-case"))
            self.assertFalse(is_eligible("fmt-lexer-case", classification="fuzz"))
            self.assertFalse(is_eligible("user-app-unit"))
            self.assertFalse(is_eligible("native-test", classification="native-runtime"))

            with tempfile.TemporaryDirectory(prefix="tp07-cache-") as td:
                cache = LocalVerdictCache(Path(td), mode="use", audit_rate=0.0)
                inp = _sample_inputs()
                # Failed/skipped outcomes must never publish.
                for bad_outcome in ("fresh_fail", "skipped", "cancelled", "infra_error"):
                    self.assertFalse(cache.publish(inp, outcome=bad_outcome, elapsed_ms=10.0, output_digest="d1"))
                self.assertEqual(cache.lookup(inp).status, "miss")

                # Ineligible family must never publish or hit.
                inelig = _sample_inputs(family="user-app-unit")
                self.assertFalse(cache.publish(inelig, outcome="fresh_pass", elapsed_ms=10.0, output_digest="d1"))
                self.assertEqual(cache.lookup(inelig).status, "ineligible")

                # Eligible fresh_pass publishes atomically and hits cleanly.
                self.assertTrue(cache.publish(inp, outcome="fresh_pass", elapsed_ms=12.5, output_digest="d1", now=1000.0))
                hit = cache.lookup(inp, now=1005.0)
                self.assertEqual(hit.status, "hit")
                self.assertEqual(hit.verdict["output_digest"], "d1")

                # Corrupt record on disk must fail closed (never stale pass).
                entry_path = cache._entry_path(inp.compute_key())
                entry_path.write_text("{corrupt json", encoding="utf-8")
                self.assertEqual(cache.lookup(inp, now=1006.0).status, "corrupt")

        def test_03_modes_rotating_audit_and_eviction(self):
            # Rotating epoch audits different cases across epochs.
            audited_e1 = {i for i in range(400) if should_audit_hit(f"case-{i}", epoch=1, rate=0.05)}
            audited_e2 = {i for i in range(400) if should_audit_hit(f"case-{i}", epoch=2, rate=0.05)}
            self.assertTrue(5 <= len(audited_e1) <= 45)
            self.assertNotEqual(audited_e1, audited_e2)

            with tempfile.TemporaryDirectory(prefix="tp07-evict-") as td:
                root = Path(td)
                verify_cache = LocalVerdictCache(root, mode="verify", audit_rate=0.0)
                inp = _sample_inputs()
                self.assertTrue(verify_cache.publish(inp, outcome="fresh_pass", elapsed_ms=5.0, output_digest="x", now=100.0))
                # Verify mode forces re-execution of every would-be hit.
                self.assertEqual(verify_cache.lookup(inp, now=105.0).status, "audit_reexec")

                # Age + size eviction.
                small_cache = LocalVerdictCache(root, mode="use", max_bytes=350, max_age_seconds=50.0, audit_rate=0.0)
                for i in range(4):
                    ci = _sample_inputs(case_id=f"c-{i}")
                    small_cache.publish(ci, outcome="fresh_pass", elapsed_ms=1.0, output_digest="ok", now=100.0 + i)
                evicted = small_cache.evict(now=120.0)
                self.assertGreaterEqual(evicted, 2)
                # Expired entries evicted when clock advances past max_age_seconds.
                evicted_age = small_cache.evict(now=500.0)
                self.assertGreaterEqual(evicted_age, 1)

    return [("VerdictCache", TestTP07VerdictCache)]


def _section_incremental_unit_test() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P08 verification: incremental test compilation, discovery sidecar, unimported modules, bundles."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = REPO_ROOT
    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)
    EXT = ".exe" if os.name == "nt" else ""
    AGNI = BUILD_DIR / f"agni{EXT}"


    def _write_pkg(root: Path) -> None:
        (root / "src").mkdir(parents=True, exist_ok=True)
        (root / "tests").mkdir(parents=True, exist_ok=True)
        (root / "agni.toml").write_text(
            '[package]\nname = "tp08_pkg"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        (root / "src" / "main.agni").write_text(
            'module main;\n'
            'pub fn add(a: i32, b: i32): i32 { return a + b; }\n'
            'fn main(): i32 { return 0; }\n'
            '@test::tag("fast")\n'
            'test "unit_add" { assert(add(2, 3) == 5); }\n'
            '@test::serial\n'
            'test "unit_serial" { assert(add(1, 1) == 2); }\n',
            encoding="utf-8",
        )
        (root / "tests" / "integ_a.agni").write_text(
            'module integ_a;\n'
            'import tp08_pkg;\n'
            'fn main(): i32 { if (tp08_pkg::add(2, 3) == 5) { return 0; } return 1; }\n',
            encoding="utf-8",
        )
        (root / "tests" / "integ_b.agni").write_text(
            'module integ_b;\n'
            'import tp08_pkg;\n'
            'fn main(): i32 { if (tp08_pkg::add(4, 5) == 9) { return 0; } return 1; }\n',
            encoding="utf-8",
        )


    class TestTP08IncrementalTestCompilation(unittest.TestCase):
        def setUp(self):
            if not AGNI.exists():
                self.skipTest(f"{AGNI} not built")
            self.env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
            self.env.pop("AGNI_BUILD_DIR", None)

        def _run(self, cwd: Path, *args: str) -> subprocess.CompletedProcess:
            return subprocess.run(
                [str(AGNI), *args],
                cwd=cwd,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def test_01_discovery_sidecar_hit_and_invalidation_v21_v22(self):
            with tempfile.TemporaryDirectory(prefix="tp08-inc-") as td:
                pkg = Path(td) / "pkg"
                _write_pkg(pkg)

                # Cold run: discovery sidecar misses, then gets written.
                t1 = pkg / "t1.json"
                r1 = self._run(pkg, "test", "--offline", "--timings", str(t1))
                self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
                d1 = json.loads(t1.read_text(encoding="utf-8"))
                disc1 = [p for p in d1["phases"] if p["name"] == "test_discovery"]
                self.assertEqual(len(disc1), 1)
                self.assertFalse(disc1[0]["cache_hit"])

                # Unchanged second run: discovery sidecar hits while tests still run!
                t2 = pkg / "t2.json"
                r2 = self._run(pkg, "test", "--offline", "--timings", str(t2))
                self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
                d2 = json.loads(t2.read_text(encoding="utf-8"))
                self.assertEqual(d2["unit_count"], 2)
                disc2 = [p for p in d2["phases"] if p["name"] == "test_discovery"]
                self.assertEqual(len(disc2), 1)
                self.assertTrue(disc2[0]["cache_hit"])

                # --no-cache bypasses discovery sidecar.
                t3 = pkg / "t3.json"
                r3 = self._run(pkg, "test", "--offline", "--no-cache", "--timings", str(t3))
                self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
                d3 = json.loads(t3.read_text(encoding="utf-8"))
                disc3 = [p for p in d3["phases"] if p["name"] == "test_discovery"]
                self.assertFalse(disc3[0]["cache_hit"])

                # V22: adding an unimported test module with a failing test must invalidate and fail!
                (pkg / "src" / "hidden_tests.agni").write_text(
                    'module hidden_tests;\n'
                    'test "unimported_fails" { assert(false); }\n',
                    encoding="utf-8",
                )
                t4 = pkg / "t4.json"
                r4 = self._run(pkg, "test", "--offline", "--timings", str(t4))
                self.assertNotEqual(r4.returncode, 0, "unimported failing test must fail")
                self.assertIn("unimported_fails", r4.stdout + r4.stderr)
                d4 = json.loads(t4.read_text(encoding="utf-8"))
                disc4 = [p for p in d4["phases"] if p["name"] == "test_discovery"]
                self.assertFalse(disc4[0]["cache_hit"])

                # V21: fix unimported test and change tag -> reflected cleanly in --list.
                (pkg / "src" / "hidden_tests.agni").write_text(
                    'module hidden_tests;\n'
                    '@test::tag("extra")\n'
                    'test "unimported_ok" { assert(true); }\n',
                    encoding="utf-8",
                )
                r5 = self._run(pkg, "test", "--offline", "--list", "--tag", "extra", "--format", "json")
                self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
                listed = json.loads(r5.stdout)
                names = [t["name"] for t in listed["tests"]]
                self.assertEqual(names, ["unimported_ok"])

        def test_02_bundled_vs_separate_test_bins_equivalence_v24(self):
            with tempfile.TemporaryDirectory(prefix="tp08-bins-") as td:
                pkg = Path(td) / "pkg"
                _write_pkg(pkg)
                r_bundled = self._run(pkg, "test", "--offline", "--format", "json")
                self.assertEqual(r_bundled.returncode, 0, r_bundled.stdout + r_bundled.stderr)
                r_sep = self._run(pkg, "test", "--offline", "--separate-test-bins", "--format", "json")
                self.assertEqual(r_sep.returncode, 0, r_sep.stdout + r_sep.stderr)
                j_b = json.loads(r_bundled.stdout)
                j_s = json.loads(r_sep.stdout)
                self.assertEqual(len(j_b.get("tests", [])), len(j_s.get("tests", [])))

    return [("IncrementalTestCompilation", TestTP08IncrementalTestCompilation)]


def _section_cli_watch_and_timings() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P09 verification: --list, --failed ledger, --affected, --shard, --timings, --watch."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import threading
    import time
    import unittest

    ROOT = REPO_ROOT
    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)
    EXT = ".exe" if os.name == "nt" else ""
    AGNI = BUILD_DIR / f"agni{EXT}"


    def _write_pkg(root: Path, *, fail_a: bool = False, fail_b: bool = False) -> None:
        (root / "src").mkdir(parents=True, exist_ok=True)
        (root / "tests").mkdir(parents=True, exist_ok=True)
        (root / "agni.toml").write_text(
            '[package]\nname = "tp09_pkg"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
            encoding="utf-8",
        )
        a_expr = "false" if fail_a else "true"
        b_expr = "false" if fail_b else "true"
        (root / "src" / "main.agni").write_text(
            'module main;\n'
            'import std::fs;\n'
            'pub fn val(): i32 { return 7; }\n'
            'fn main(): i32 { return 0; }\n'
            f'test "alpha" {{ assert({a_expr}); }}\n'
            f'test "beta" {{ assert({b_expr}); }}\n'
            'test "sentinel_no_run" {\n'
            '    discard fs::write_file("../sentinel.ran", b"ran");\n'
            '    assert(true);\n'
            '}\n',
            encoding="utf-8",
        )
        (root / "tests" / "prog_one.agni").write_text(
            'module prog_one;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 1; }\n',
            encoding="utf-8",
        )
        (root / "tests" / "prog_two.agni").write_text(
            'module prog_two;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 1; }\n',
            encoding="utf-8",
        )


    class TestTP09CliAndWatch(unittest.TestCase):
        def setUp(self):
            if not AGNI.exists():
                self.skipTest(f"{AGNI} not built")
            self.env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
            self.env.pop("AGNI_BUILD_DIR", None)

        def _run(self, cwd: Path, *args: str, extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
            env = dict(self.env)
            if extra_env:
                env.update(extra_env)
            return subprocess.run(
                [str(AGNI), *args],
                cwd=cwd,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def test_01_list_does_not_execute_sentinel_and_option_validation(self):
            with tempfile.TemporaryDirectory(prefix="tp09-list-") as td:
                pkg = Path(td) / "pkg"
                _write_pkg(pkg)

                res = self._run(pkg, "test", "--offline", "--list", "--format", "json")
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertFalse((pkg.parent / "sentinel.ran").exists(), "--list must NEVER execute test bodies")
                data = json.loads(res.stdout)
                self.assertEqual(data["schema"], "agni-test-list/1")
                unit_names = [t["name"] for t in data["tests"]]
                self.assertEqual(unit_names, ["alpha", "beta", "sentinel_no_run"])
                prog_stems = [p["stem"] for p in data["programs"]]
                self.assertEqual(prog_stems, ["prog_one", "prog_two"])

                # Invalid combinations must fail cleanly.
                for bad_args in (
                    ("test", "--affected", "--failed"),
                    ("test", "--list", "--watch"),
                    ("test", "--watch", "--shard", "1/2"),
                    ("test", "--shard", "0/2"),
                    ("test", "--shard", "3/2"),
                    ("build", "--list"),
                ):
                    bad = self._run(pkg, *bad_args)
                    self.assertNotEqual(bad.returncode, 0, f"expected failure for {bad_args}")

        def test_02_sharding_partitions_units_and_programs_disjointly(self):
            with tempfile.TemporaryDirectory(prefix="tp09-shard-") as td:
                pkg = Path(td) / "pkg"
                _write_pkg(pkg)

                s1 = json.loads(self._run(pkg, "test", "--offline", "--list", "--shard", "1/2", "--format", "json").stdout)
                s2 = json.loads(self._run(pkg, "test", "--offline", "--list", "--shard", "2/2", "--format", "json").stdout)
                u1 = {t["id"] for t in s1["tests"]}
                u2 = {t["id"] for t in s2["tests"]}
                p1 = {p["id"] for p in s1["programs"]}
                p2 = {p["id"] for p in s2["programs"]}
                self.assertEqual(u1 & u2, set())
                self.assertEqual(len(u1 | u2), 3)
                self.assertEqual(p1 & p2, set())
                self.assertEqual(len(p1 | p2), 2)

        def test_03_failed_ledger_retains_filtered_unresolved_failures_v20(self):
            with tempfile.TemporaryDirectory(prefix="tp09-failed-") as td:
                pkg = Path(td) / "pkg"
                _write_pkg(pkg, fail_a=True, fail_b=True)

                # Both alpha and beta fail -> recorded in .agni/test-failures.v1.
                r1 = self._run(pkg, "test", "--offline")
                self.assertNotEqual(r1.returncode, 0)
                self.assertTrue((pkg / ".agni" / "test-failures.v1").is_file())

                # Fix alpha only and run filtered `agni test alpha`; beta is filtered out,
                # so beta MUST remain in the failure ledger (V20)!
                _write_pkg(pkg, fail_a=False, fail_b=True)
                r2 = self._run(pkg, "test", "--offline", "alpha")
                self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)

                # Now --failed must still select and fail beta (and NOT rerun alpha).
                r3 = self._run(pkg, "test", "--offline", "--failed")
                self.assertNotEqual(r3.returncode, 0, "--failed must retain filtered unresolved failure beta")
                self.assertIn("beta", r3.stdout + r3.stderr)
                self.assertNotIn("main::alpha", r3.stdout)

                # Fix beta -> --failed runs beta, passes, and clears ledger.
                _write_pkg(pkg, fail_a=False, fail_b=False)
                r4 = self._run(pkg, "test", "--offline", "--failed")
                self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)

                # Subsequent --failed reports empty failure list cleanly.
                r5 = self._run(pkg, "test", "--offline", "--failed")
                self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
                self.assertIn("no previously failed tests", r5.stdout)

        def test_04_affected_timings_profile_and_watch_v27(self):
            with tempfile.TemporaryDirectory(prefix="tp09-watch-") as td:
                pkg = Path(td) / "pkg"
                _write_pkg(pkg)

                # Full green run establishes baseline + writes atomic timings with --profile-tests.
                timings = pkg / "reports" / "timings.json"
                r_full = self._run(pkg, "test", "--offline", "--timings", str(timings), "--profile-tests")
                self.assertEqual(r_full.returncode, 0, r_full.stdout + r_full.stderr)
                t_data = json.loads(timings.read_text(encoding="utf-8"))
                self.assertEqual(t_data["schema"], "agni-test-timings/1")
                self.assertEqual(t_data["unit_count"], 3)
                self.assertEqual(t_data["program_count"], 2)
                self.assertEqual(len(t_data["unit_cases"]), 3)
                self.assertEqual(len(t_data["program_cases"]), 2)
                phase_names = [p["name"] for p in t_data["phases"]]
                for required_phase in (
                    "compiler.frontend",
                    "compiler.partition",
                    "compiler.llvm_ir",
                    "compiler.optimizer",
                    "compiler.objects",
                    "compiler.link",
                ):
                    self.assertIn(required_phase, phase_names, f"missing phase {required_phase} in {phase_names}")

                # Edit only tests/prog_one.agni -> --affected selects ONLY prog_one!
                (pkg / "tests" / "prog_one.agni").write_text(
                    'module prog_one;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 2; }\n',
                    encoding="utf-8",
                )
                r_aff = self._run(pkg, "test", "--offline", "--affected", "--list", "--format", "json")
                self.assertEqual(r_aff.returncode, 0, r_aff.stdout + r_aff.stderr)
                aff_data = json.loads(r_aff.stdout)
                self.assertEqual(aff_data["selection_reason"], "affected_integration_only")
                self.assertEqual([p["stem"] for p in aff_data["programs"]], ["prog_one"])
                self.assertEqual(aff_data["tests"], [])

                # Watch mode: run 2 cycles while triggering a real edit after gen 1 (V27).
                def mutate_later():
                    time.sleep(2.5)
                    (pkg / "tests" / "prog_two.agni").write_text(
                        'module prog_two;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 3; }\n',
                        encoding="utf-8",
                    )

                t = threading.Thread(target=mutate_later, daemon=True)
                t.start()
                r_watch = self._run(
                    pkg, "test", "--offline", "--watch", "prog_two",
                    extra_env={"AGNI_WATCH_MAX_CYCLES": "2"},
                )
                t.join(timeout=10)
                self.assertEqual(r_watch.returncode, 0, r_watch.stdout + r_watch.stderr)
                self.assertIn("[watch gen=1]", r_watch.stderr)
                self.assertIn("[watch gen=2]", r_watch.stderr)

        def test_05_affected_detects_path_dependency_and_content_edits(self):
            with tempfile.TemporaryDirectory(prefix="affected-dep-") as td:
                root = Path(td)
                lib_dir = root / "lib"
                app_dir = root / "app"
                (lib_dir / "src").mkdir(parents=True)
                (app_dir / "src").mkdir(parents=True)
                (app_dir / "data").mkdir(parents=True)
                (lib_dir / "agni.toml").write_text(
                    '[package]\nname = "lib"\nversion = "0.0.1"\nkind = "library"\nentry = "src/lib.agni"\n',
                    encoding="utf-8",
                )
                lib_src = lib_dir / "src" / "lib.agni"
                lib_ok = "module lib;\npub fn twice(value: i32): i32 { return value * 2; }\n"
                lib_src.write_text(lib_ok, encoding="utf-8")
                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.0.1"\nentry = "src/main.agni"\n\n'
                    '[dependencies]\nlib = { path = "../lib" }\n',
                    encoding="utf-8",
                )
                (app_dir / "data" / "config.txt").write_text("v1\n", encoding="utf-8")
                (app_dir / "src" / "main.agni").write_text(
                    'module app;\nimport lib::twice;\n'
                    'fn main() { discard twice(2); }\n'
                    'test "twice doubles" { assert(twice(2) == 4); }\n'
                    'test "one is one" { assert(1 == 1); }\n',
                    encoding="utf-8",
                )

                # Initial green baseline (fetch lock + full test pass).
                r_fetch = self._run(app_dir, "fetch", "--offline")
                self.assertEqual(r_fetch.returncode, 0, r_fetch.stdout + r_fetch.stderr)
                r_base = self._run(app_dir, "test", "--offline")
                self.assertEqual(r_base.returncode, 0, r_base.stdout + r_base.stderr)

                # Break the path dependency -> --affected MUST run the tests and FAIL!
                lib_src.write_text(lib_ok.replace("* 2", "* 3"), encoding="utf-8")
                r_broken = self._run(app_dir, "test", "--offline", "--affected")
                self.assertNotEqual(r_broken.returncode, 0, "path dependency edit must fail --affected")
                self.assertIn("twice doubles", r_broken.stdout + r_broken.stderr)

                # Restore path dependency, establish clean baseline again, then edit a content file.
                lib_src.write_text(lib_ok, encoding="utf-8")
                r_ok = self._run(app_dir, "test", "--offline")
                self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)
                (app_dir / "data" / "config.txt").write_text("v2\n", encoding="utf-8")
                r_content = self._run(app_dir, "test", "--offline", "--affected", "--list", "--format", "json")
                self.assertEqual(r_content.returncode, 0, r_content.stdout + r_content.stderr)
                cdata = json.loads(r_content.stdout)
                self.assertEqual(cdata["selection_reason"], "affected_fallback_source_edit")
                self.assertEqual(len(cdata["tests"]), 2)

                # --explain-cache together with --format json emits cache lines on stderr while keeping stdout valid JSON.
                r_exp = self._run(app_dir, "test", "--offline", "--release", "--format", "json", "--explain-cache")
                self.assertEqual(r_exp.returncode, 0, r_exp.stdout + r_exp.stderr)
                edata = json.loads(r_exp.stdout)
                self.assertEqual(edata["status"], "success")
                self.assertIn("[cache]", r_exp.stderr)
                # Second --release run reuses all O2 copy-keyed CGUs cleanly.
                r_exp2 = self._run(app_dir, "test", "--offline", "--release", "--format", "json", "--explain-cache")
                self.assertEqual(r_exp2.returncode, 0, r_exp2.stdout + r_exp2.stderr)
                edata2 = json.loads(r_exp2.stdout)
                self.assertEqual(edata2["status"], "success")
                self.assertIn("[cache]", r_exp2.stderr)

        def test_06_o1_shared_deps_per_dep_inline_and_filtered_test_build(self):
            with tempfile.TemporaryDirectory(prefix="o1-shared-filter-") as td:
                root = Path(td)
                cold_dir = root / "cold_dep"
                hot_dir = root / "hot_dep"
                app_dir = root / "app"
                for d in (cold_dir, hot_dir, app_dir):
                    (d / "src").mkdir(parents=True)
                (cold_dir / "agni.toml").write_text(
                    '[package]\nname = "cold_dep"\nversion = "0.1.0"\nkind = "library"\nentry = "src/lib.agni"\n',
                    encoding="utf-8",
                )
                (cold_dir / "src" / "lib.agni").write_text(
                    "module cold_dep;\n"
                    "@codegen::inline\n"
                    "pub fn fast_add(a: i32, b: i32): i32 { return a + b; }\n"
                    "@codegen::noinline\n"
                    "pub fn cold_mul(a: i32, b: i32): i32 { return a * b; }\n"
                    "pub fn gen_id<T>(x: T): T { return x; }\n",
                    encoding="utf-8",
                )
                (hot_dir / "agni.toml").write_text(
                    '[package]\nname = "hot_dep"\nversion = "0.1.0"\nkind = "library"\nentry = "src/lib.agni"\n',
                    encoding="utf-8",
                )
                (hot_dir / "src" / "lib.agni").write_text(
                    "module hot_dep;\n"
                    "pub fn hot_inc(x: i32): i32 { return x + 1; }\n",
                    encoding="utf-8",
                )
                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n\n'
                    '[dependencies]\n'
                    'cold_dep = { path = "../cold_dep" }\n'
                    'hot_dep = { path = "../hot_dep", shared = false }\n',
                    encoding="utf-8",
                )
                (app_dir / "src" / "main.agni").write_text(
                    "module app;\n"
                    "import cold_dep::{fast_add, cold_mul, gen_id};\n"
                    "import hot_dep::hot_inc;\n"
                    "fn compute(x: i32): i32 { return fast_add(cold_mul(x, 2), hot_inc(gen_id<i32>(x))); }\n"
                    "fn main(): i32 { return compute(3) - 10; }\n"
                    'test "alpha_case" { assert(compute(3) == 10); }\n'
                    'test "beta_case" { assert(compute(4) == 13); }\n',
                    encoding="utf-8",
                )

                r_fetch = self._run(app_dir, "fetch", "--offline")
                self.assertEqual(r_fetch.returncode, 0, r_fetch.stdout + r_fetch.stderr)

                # Invalid --shared-dep / --no-shared-dep rejected cleanly with PKG0001.
                r_bad = self._run(app_dir, "build", "--offline", "--opt-level=1", "--dev-shared-deps", "--shared-dep", "missing_dep")
                self.assertNotEqual(r_bad.returncode, 0)
                self.assertIn("unknown dependency", r_bad.stdout + r_bad.stderr)

                # O1 + --dev-shared-deps build & run works end-to-end (cold_dep shared, hot_dep static).
                r_run = self._run(app_dir, "run", "--offline", "--opt-level=1", "--dev-shared-deps")
                self.assertEqual(r_run.returncode, 0, r_run.stdout + r_run.stderr)
                if os.name == "nt":
                    dlls = list((app_dir / ".agni" / "build" / "dev").glob("dev-deps-*.dll"))
                    self.assertTrue(dlls, "expected dev-deps-*.dll beside O1 dev binary on Windows")

                # CLI --no-shared-dep override succeeds cleanly.
                r_override = self._run(app_dir, "build", "--offline", "--opt-level=1", "--dev-shared-deps", "--no-shared-dep", "cold_dep")
                self.assertEqual(r_override.returncode, 0, r_override.stdout + r_override.stderr)

                # Filtered unit test build at O1 --dev-shared-deps runs ONLY alpha_case and reports filtered: 1.
                r_filt = self._run(app_dir, "test", "alpha_case", "--offline", "--opt-level=1", "--dev-shared-deps", "--format", "json")
                self.assertEqual(r_filt.returncode, 0, r_filt.stdout + r_filt.stderr)
                fdata = json.loads(r_filt.stdout)
                self.assertEqual([c["name"] for c in fdata["test_cases"]], ["alpha_case"], fdata)
                self.assertEqual(fdata["test_summary"], {"passed": 1, "failed": 0, "skipped": 0, "filtered": 1}, fdata)
                # Verify filtered test binary itself only lists alpha_case + #filtered\t1.
                test_bins = list((app_dir / ".agni" / "build" / "dev" / "tests").glob("app-tests-*"))
                test_exes = [p for p in test_bins if p.suffix in ("", ".exe") and not p.name.endswith(".v1")]
                self.assertTrue(test_exes, f"expected filtered test binary in {test_bins}")
                lst = subprocess.run([str(test_exes[0]), "--agni-test-list"], capture_output=True, text=True, check=True)
                self.assertIn("alpha_case", lst.stdout)
                self.assertNotIn("beta_case", lst.stdout)
                self.assertIn("#filtered\t1", lst.stdout)

                # Zero-match filter exits non-zero (SEQ 44 #2) while preserving exact filtered count (2).
                r_zero = self._run(app_dir, "test", "zz_no_such_test", "--offline", "--format", "json")
                self.assertEqual(r_zero.returncode, 1, r_zero.stdout + r_zero.stderr)
                zdata = json.loads(r_zero.stdout)
                self.assertEqual(zdata["test_cases"], [])
                self.assertEqual(zdata["test_summary"], {"passed": 0, "failed": 0, "skipped": 0, "filtered": 2}, zdata)
                self.assertTrue(
                    any("no tests matched filter 'zz_no_such_test'" in d.get("message", "") for d in zdata.get("diagnostics", [])),
                    zdata,
                )

        def test_07_hint_cache_verify_and_or_pattern_reuse(self):
            # Regression for FR-927 / SEQ 42: for-in + try desugaring frees heap Expr*
            # nodes inside parallel body workers right before or-pattern cloning
            # (`CloneAstExpr`) allocates fresh Exprs. Unique Expr::m_NodeId prevents
            # ABA aliasing in m_HintCache/m_OperatorMethods, and AGNI_VERIFY_HINTS=1
            # cross-checks every hint cache hit on the fly.
            with tempfile.TemporaryDirectory(prefix="hint-verify-") as td:
                app_dir = Path(td) / "app"
                (app_dir / "src").mkdir(parents=True)
                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "hint_verify"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                    encoding="utf-8",
                )
                (app_dir / "src" / "main.agni").write_text(
                    "module hint_verify;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::math::linalg::Vec3;\n"
                    "enum Call { storm, front, rain, snow, hail, dust }\n"
                    "enum Err { failed }\n"
                    "struct System { id: i32; }\n"
                    "struct Order { tag: i32; velocity: Vec3; }\n"
                    "fn near(): ArrayList<System> fails Err {\n"
                    "    var list: ArrayList<System> = ArrayList::new();\n"
                    "    list.push(System { id: 1 });\n"
                    "    return ok(move list);\n"
                    "}\n"
                    "fn touch(s: &System): void fails Err { return ok(); }\n"
                    "fn check_call(call: Call, way: Vec3): Order fails Err {\n"
                    "    let there = try near();\n"
                    "    for (system in there) {\n"
                    "        try touch(system);\n"
                    "    }\n"
                    "    return ok(match call {\n"
                    "        .storm => Order { tag: 1, velocity: way * -1.0 },\n"
                    "        .front => Order { tag: 2, velocity: way * -7.0 },\n"
                    "        .rain | .snow => Order {\n"
                    "            tag: match call { .rain => 3, _ => 4, },\n"
                    "            velocity: way * -0.02\n"
                    "        },\n"
                    "        .hail | .dust => Order {\n"
                    "            tag: match call { .hail => 5, _ => 6, },\n"
                    "            velocity: way * -0.02\n"
                    "        },\n"
                    "    });\n"
                    "}\n"
                    "fn peer_a(c: Call, w: Vec3): f32 { if let ok(o) = check_call(c, w) { return o.velocity.x; } return 0.0; }\n"
                    "fn peer_b(c: Call, w: Vec3): f32 { if let ok(o) = check_call(c, w) { return o.velocity.y; } return 0.0; }\n"
                    "fn main(): i32 { return 0; }\n"
                    'test "or_pattern_hint_ok" {\n'
                    "    let w = Vec3::new(100.0, 50.0, 0.0);\n"
                    "    assert(peer_a(Call::snow, w) < 0.0);\n"
                    "    assert(peer_b(Call::dust, w) < 0.0);\n"
                    "}\n",
                    encoding="utf-8",
                )
                env = dict(self.env)
                env["AGNI_VERIFY_HINTS"] = "1"
                r = subprocess.run(
                    [str(AGNI), "test", "--offline", "--no-daemon", "-j", "4", "--format", "json"],
                    cwd=str(app_dir),
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                data = json.loads(r.stdout)
                self.assertEqual(data["status"], "success", data)
                self.assertEqual(data["test_summary"]["passed"], 1, data)

        def test_08_generic_method_on_poisoned_ref_struct_reports_e0207_not_abort(self):
            """SEQ 48 §3: generic method on struct wrapping poisoned ref-struct field reports E0207, never aborts."""
            with tempfile.TemporaryDirectory(prefix="tp09_e0207_abort_") as td:
                app_dir = Path(td)
                (app_dir / "src" / "c").mkdir(parents=True)
                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\n',
                    encoding="utf-8",
                )
                (app_dir / "src" / "main.agni").write_text(
                    "module app;\nimport c::play;\nfn main() {}\n",
                    encoding="utf-8",
                )
                (app_dir / "src" / "c" / "fittings.agni").write_text(
                    "module c::fittings;\nimport std::string::StringView;\npub struct Fittings {\n    text: StringView;\n}\n",
                    encoding="utf-8",
                )
                (app_dir / "src" / "c" / "play.agni").write_text(
                    "module c::play;\n"
                    "import c::fittings::Fittings;\n"
                    "pub struct Client<B> {\n"
                    "    fittings: Fittings;\n"
                    "    spare: B?;\n"
                    "}\n"
                    "pub struct Game<B> {\n"
                    "    client: Client<B>;\n"
                    "}\n"
                    "pub fn Game.zero(): i32 {\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                r = subprocess.run(
                    [str(AGNI), "check", "--no-daemon", "--offline"],
                    cwd=str(app_dir),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(r.returncode, 1, f"expected clean E0207 exit 1, got {r.returncode}: {r.stdout + r.stderr}")
                self.assertIn("E0207", r.stdout + r.stderr)
                self.assertIn("a ref struct can only be a field of another ref struct", r.stdout + r.stderr)

        def test_09_hot_reload_o1_dev_shared_deps_and_panic_line(self):
            """Hot Reload Phase 1: --lib reloadable --opt-level=1 --dev-shared-deps swaps live and reports new panic file:line."""
            import time

            ext = ".dll" if sys.platform == "win32" else ".so"
            exe_ext = ".exe" if sys.platform == "win32" else ""
            with tempfile.TemporaryDirectory(prefix="tp09_hot_reload_o1_") as td:
                root = Path(td).resolve()
                guest_src = root / "guest.agni"
                host_src = root / "host.agni"
                guest_out = root / f"guest{ext}"
                host_out = root / f"host{exe_ext}"
                ready_file = root / "ready.txt"

                def write_guest(step_delta: int, pad_lines: int) -> int:
                    lines = [
                        "module guest;",
                        "import std::dylib::reload;",
                        "import std::memory::core as memory;",
                        "pub struct GameState { pub counter: u64; }",
                        "type StateOwn = own GameState;",
                        "pub reflect c struct GameApi {",
                        "    pub state_create: extern C fn(): u8*;",
                        "    pub state_step: extern C fn(u8*): u64;",
                        "    pub state_destroy: extern C fn(u8*);",
                        "    pub state_panic: extern C fn(usize): i32;",
                        "}",
                        "export C fn reload_info(): reload::ReloadInfo { return reload::info<GameApi, GameState>(); }",
                        "export C fn state_create(): u8* { unsafe { return memory::transmute<u8*>(new GameState { counter: 0 }); } }",
                        f"export C fn state_step(raw: u8*): u64 {{ unsafe {{ let st = raw.cast<GameState>(); (*st).counter += {step_delta}; return (*st).counter; }} }}",
                        "export C fn state_destroy(raw: u8*) { unsafe { let _o: StateOwn = memory::transmute<StateOwn>(raw); } }",
                        "export C fn state_panic(idx: usize): i32 {",
                        "    let arr: i32[2] = [10, 20];",
                    ]
                    for pad_idx in range(pad_lines):
                        lines.append(f"    let _pad{pad_idx}: usize = idx;")
                    lines.append("    return arr[idx];")
                    panic_line = len(lines)
                    lines.append("}")
                    guest_src.write_text("\n".join(lines) + "\n", encoding="utf-8")
                    return panic_line

                write_guest(1, 0)

                # 1. --lib reloadable --release must still be rejected with E0005.
                rel_bad = subprocess.run(
                    [str(AGNI), "build", str(guest_src), "--lib", "reloadable", "--release", "-o", str(guest_out)],
                    cwd=str(root),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(rel_bad.returncode, 1, rel_bad.stdout + rel_bad.stderr)
                self.assertIn("E0005", rel_bad.stdout + rel_bad.stderr)

                host_src.write_text(
                    "module main;\n"
                    "import std::dylib::reload::ReloadOutcome;\n"
                    "import std::dylib::reload::Reloadable;\n"
                    "import std::env;\n"
                    "import std::fs;\n"
                    "import std::io;\n"
                    "import std::path::PathView;\n"
                    "import std::thread;\n"
                    "import std::time::Duration;\n"
                    "pub reflect c struct GameApi {\n"
                    "    pub state_create: extern C fn(): u8*;\n"
                    "    pub state_step: extern C fn(u8*): u64;\n"
                    "    pub state_destroy: extern C fn(u8*);\n"
                    "    pub state_panic: extern C fn(usize): i32;\n"
                    "}\n"
                    "fn main(): i32 {\n"
                    "    let args = env::args();\n"
                    "    if (args.len() < 3) { return 2; }\n"
                    "    unsafe {\n"
                    "        var rel = match Reloadable<GameApi>::open(&args[1]) {\n"
                    "            ok(v) => move v,\n"
                    "            err(e) => {\n"
                    "                discard io::eprintln(e.os_message.view());\n"
                    "                return 3;\n"
                    "            },\n"
                    "        };\n"
                    "        let st = (rel.fns().state_create)();\n"
                    "        let v1 = (rel.fns().state_step)(st);\n"
                    '        discard io::println($"v1={v1}");\n'
                    '        discard fs::write_atomic(PathView::from_bytes(args[2].as_bytes()), "ready".bytes());\n'
                    "        var swapped = false;\n"
                    "        var tries: i32 = 0;\n"
                    "        while (!swapped && tries < 600) {\n"
                    "            match rel.poll() {\n"
                    "                ok(maybe) => {\n"
                    "                    if let outcome = move maybe {\n"
                    "                        match move outcome {\n"
                    "                            .swapped => { swapped = true; },\n"
                    "                            .refused { reason } => {\n"
                    "                                discard io::eprintln(reason.view());\n"
                    "                                return 4;\n"
                    "                            },\n"
                    "                        }\n"
                    "                    }\n"
                    "                },\n"
                    "                err(e) => {\n"
                    "                    discard io::eprintln(e.os_message.view());\n"
                    "                    return 5;\n"
                    "                },\n"
                    "            }\n"
                    "            if (!swapped) { thread::sleep(Duration::from_millis(25)); }\n"
                    "            tries += 1;\n"
                    "        }\n"
                    "        if (!swapped) { return 6; }\n"
                    "        let v2 = (rel.fns().state_step)(st);\n"
                    '        discard io::println($"v2={v2}");\n'
                    "        let _p = (rel.fns().state_panic)(5);\n"
                    '        discard io::println($"p={_p}");\n'
                    "        (rel.fns().state_destroy)(st);\n"
                    "    }\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )

                # 2. Build guest v1 and host with --opt-level=1 --debug=lines --dev-shared-deps.
                g1 = subprocess.run(
                    [
                        str(AGNI), "build", str(guest_src),
                        "--lib", "reloadable", "--opt-level=1", "--debug=lines", "--dev-shared-deps",
                        "--no-daemon", "-o", str(guest_out),
                    ],
                    cwd=str(root),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=180,
                )
                self.assertEqual(g1.returncode, 0, g1.stdout + g1.stderr)
                if sys.platform == "win32":
                    dev_deps_files = list(root.glob(f"*dev-deps-*{ext}"))
                    self.assertTrue(
                        dev_deps_files,
                        f"expected dev-deps shared bundle beside guest in {list(root.iterdir())}",
                    )

                h1 = subprocess.run(
                    [
                        str(AGNI), "build", str(host_src),
                        "--opt-level=1", "--debug=lines", "--dev-shared-deps",
                        "--no-daemon", "-o", str(host_out),
                    ],
                    cwd=str(root),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=180,
                )
                self.assertEqual(h1.returncode, 0, h1.stdout + h1.stderr)

                # 3. Launch host, wait until v1 is running, then edit & rebuild guest v2.
                proc = subprocess.Popen(
                    [str(host_out), str(guest_out), str(ready_file)],
                    cwd=str(root),
                    env=self.env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    deadline = time.monotonic() + 15.0
                    while not ready_file.exists() and time.monotonic() < deadline:
                        if proc.poll() is not None:
                            break
                        time.sleep(0.02)
                    self.assertTrue(ready_file.exists(), f"host failed to reach v1: rc={proc.poll()} err={proc.stderr.read() if proc.poll() is not None else ''}")

                    panic_line = write_guest(100, 5)
                    t0 = time.monotonic()
                    g2 = subprocess.run(
                        [
                            str(AGNI), "build", str(guest_src),
                            "--lib", "reloadable", "--opt-level=1", "--debug=lines", "--dev-shared-deps",
                            "--no-daemon", "-o", str(guest_out),
                        ],
                        cwd=str(root),
                        env=self.env,
                        capture_output=True,
                        text=True,
                        timeout=180,
                    )
                    self.assertEqual(g2.returncode, 0, g2.stdout + g2.stderr)

                    out, err = proc.communicate(timeout=20)
                    _swap_s = time.monotonic() - t0
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.communicate(timeout=5)

                self.assertIn("v1=1", out, f"stdout={out!r} stderr={err!r}")
                self.assertIn("v2=101", out, f"stdout={out!r} stderr={err!r}")
                self.assertNotEqual(proc.returncode, 0, f"expected gen-2 panic exit, stdout={out!r} stderr={err!r}")
                self.assertIn(f"guest.agni:{panic_line}:", err, f"missing new file:line in stderr={err!r}")
                self.assertIn("P0006", err, f"missing bounds panic code in stderr={err!r}")

                if sys.platform == "win32":
                    hot_dlls = list((root / ".agni" / "hot").glob("*/hot_2.dll"))
                    self.assertEqual(len(hot_dlls), 1, f"expected staged hot_2.dll, got {hot_dlls}")
                    pdbs = sorted(root.glob("guest-*.pdb"))
                    self.assertGreaterEqual(len(pdbs), 2, f"expected unique PDB per reload build, got {pdbs}")
                    hot_bytes = hot_dlls[0].read_bytes()
                    matched_pdb = any(str(p.resolve()).encode("utf-8") in hot_bytes for p in pdbs)
                    self.assertTrue(matched_pdb, f"hot_2.dll RSDS record does not reference any absolute PDB in {pdbs}")

                # 4. Separate-directory host without --dev-shared-deps must still open the
                #    --dev-shared-deps reloadable guest (Windows sibling dev-deps preload / Linux rpath).
                plain_dir = root / "plain_host"
                plain_dir.mkdir()
                plain_src = plain_dir / "plain_host.agni"
                plain_out = plain_dir / f"plain_host{exe_ext}"
                plain_src.write_text(
                    "module main;\n"
                    "import std::dylib::reload::Reloadable;\n"
                    "import std::env;\n"
                    "import std::io;\n"
                    "pub reflect c struct GameApi {\n"
                    "    pub state_create: extern C fn(): u8*;\n"
                    "    pub state_step: extern C fn(u8*): u64;\n"
                    "    pub state_destroy: extern C fn(u8*);\n"
                    "    pub state_panic: extern C fn(usize): i32;\n"
                    "}\n"
                    "fn main(): i32 {\n"
                    "    let args = env::args();\n"
                    "    if (args.len() < 2) { return 2; }\n"
                    "    unsafe {\n"
                    "        var rel = match Reloadable<GameApi>::open(&args[1]) {\n"
                    "            ok(v) => move v,\n"
                    "            err(e) => { discard io::eprintln(e.os_message.view()); return 3; },\n"
                    "        };\n"
                    "        let st = (rel.fns().state_create)();\n"
                    "        let v = (rel.fns().state_step)(st);\n"
                    '        discard io::println($"plain={v}");\n'
                    "        (rel.fns().state_destroy)(st);\n"
                    "    }\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                p_build = subprocess.run(
                    [str(AGNI), "build", str(plain_src), "--opt-level=1", "--no-dev-shared-deps", "--no-daemon", "-o", str(plain_out)],
                    cwd=str(plain_dir),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=180,
                )
                self.assertEqual(p_build.returncode, 0, p_build.stdout + p_build.stderr)
                p_run = subprocess.run(
                    [str(plain_out), str(guest_out)],
                    cwd=str(plain_dir),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                self.assertEqual(p_run.returncode, 0, p_run.stdout + p_run.stderr)
                self.assertIn("plain=100", p_run.stdout)

        def test_10_dev_shared_deps_with_cpu_has_keeps_runtime_in_dll(self):
            """SEQ 50 §3: std::arch::has_feature at O1 on Windows uses agni_cpu_detect() (CODE),
            so Rule 1 does not kick agni_runtime out of dev-deps-*.dll."""
            if sys.platform != "win32":
                self.skipTest("Windows dev-deps COFF DATA partition check")
            with tempfile.TemporaryDirectory(prefix="tp09_dev_deps_cpu_") as td:
                root = Path(td).resolve()
                src = root / "cpu_probe.agni"
                out = root / "cpu_probe.exe"
                src.write_text(
                    "module main;\n"
                    "import std::arch;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    '    let avx2 = arch::has_feature("avx2");\n'
                    '    let sse = arch::has_feature("sse4.2");\n'
                    '    discard io::println($"avx2={avx2} sse={sse}");\n'
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                b = subprocess.run(
                    [str(AGNI), "build", str(src), "--opt-level=1", "--dev-shared-deps", "--no-daemon", "-o", str(out)],
                    cwd=str(root),
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=180,
                )
                self.assertEqual(b.returncode, 0, b.stdout + b.stderr)
                self.assertNotIn("rt_kick=r1:agni_cpu_features", b.stderr, b.stderr)
                self.assertNotIn("fell back to static linking", b.stderr, b.stderr)
                dev_deps = list(root.glob("dev-deps-*.dll"))
                self.assertTrue(dev_deps, f"expected dev-deps-*.dll beside exe in {list(root.iterdir())}")
                r = subprocess.run([str(out)], cwd=str(root), env=self.env, capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn("avx2=", r.stdout)

    return [("CliAndWatch", TestTP09CliAndWatch)]


def _section_ci_aggregation() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P10 verification: CI lane aggregation, lost-lane, mixed-commit, and skip faults (V28)."""


    from pathlib import Path
    import sys
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.ci_aggregate import aggregate_ci_lanes


    def _sample_plan():
        return {
            "schema": "agni-test-plan/1",
            "num_jobs": 2,
            "plan_digest": "digest-abc123",
            "assignments": [
                ["llvm-smoke", "conformance-smoke-0", "fmt-lexer", "editor-grammars"],
                ["llvm-smoke", "conformance-smoke-1", "fmt-layout"],
            ],
        }


    def _sample_lanes(commit="deadbeef", digest="digest-abc123"):
        return [
            {
                "lane_index": 0,
                "commit": commit,
                "plan_digest": digest,
                "lane_status": "completed",
                "elapsed_seconds": 410.0,
                "results": [
                    {"name": "llvm-smoke", "status": "fresh_pass"},
                    {"name": "conformance-smoke-0", "status": "fresh_pass"},
                    {"name": "fmt-lexer", "status": "fresh_pass"},
                    {"name": "editor-grammars", "status": "skipped"},
                ],
            },
            {
                "lane_index": 1,
                "commit": commit,
                "plan_digest": digest,
                "lane_status": "completed",
                "elapsed_seconds": 395.0,
                "results": [
                    {"name": "llvm-smoke", "status": "fresh_pass"},
                    {"name": "conformance-smoke-1", "status": "fresh_pass"},
                    {"name": "fmt-layout", "status": "fresh_pass"},
                ],
            },
        ]


    class TestTP10CIAggregation(unittest.TestCase):
        def test_01_clean_two_lane_aggregation_passes(self):
            agg = aggregate_ci_lanes(_sample_plan(), _sample_lanes(), expected_commit="deadbeef")
            self.assertTrue(agg["passed"], agg["errors"])
            self.assertEqual(agg["totals"]["fresh_pass"], 6)
            self.assertEqual(agg["totals"]["skipped"], 1)
            self.assertEqual(agg["critical_path_seconds"], 410.0)
            self.assertLessEqual(agg["imbalance_ratio"], 0.05)

        def test_02_adversarial_v28_faults_all_rejected(self):
            plan = _sample_plan()

            # Lost lane
            lost = aggregate_ci_lanes(plan, [_sample_lanes()[0]], expected_commit="deadbeef")
            self.assertFalse(lost["passed"])
            self.assertTrue(any("lost CI lane" in e for e in lost["errors"]))

            # Mixed commit SHA
            lanes_commit = _sample_lanes()
            lanes_commit[1]["commit"] = "othercommit"
            mixed = aggregate_ci_lanes(plan, lanes_commit, expected_commit="deadbeef")
            self.assertFalse(mixed["passed"])
            self.assertTrue(any("commit mismatch" in e for e in mixed["errors"]))

            # Stale plan digest
            lanes_digest = _sample_lanes()
            lanes_digest[0]["plan_digest"] = "stale-digest"
            stale = aggregate_ci_lanes(plan, lanes_digest, expected_commit="deadbeef")
            self.assertFalse(stale["passed"])
            self.assertTrue(any("stale plan_digest" in e for e in stale["errors"]))

            # Cancelled lane never treated as pass
            lanes_cancel = _sample_lanes()
            lanes_cancel[1]["lane_status"] = "cancelled"
            cancelled = aggregate_ci_lanes(plan, lanes_cancel, expected_commit="deadbeef")
            self.assertFalse(cancelled["passed"])
            self.assertTrue(any("did not complete cleanly" in e for e in cancelled["errors"]))

            # Duplicate replica on lane 1
            lanes_dup = _sample_lanes()
            lanes_dup[1]["results"].append({"name": "fmt-layout", "status": "fresh_pass"})
            dup = aggregate_ci_lanes(plan, lanes_dup, expected_commit="deadbeef")
            self.assertFalse(dup["passed"])
            self.assertTrue(any("unexpected or duplicate" in e for e in dup["errors"]))

            # Unapproved skip
            lanes_skip = _sample_lanes()
            lanes_skip[1]["results"][2]["status"] = "skipped"
            unapproved = aggregate_ci_lanes(plan, lanes_skip, expected_commit="deadbeef")
            self.assertFalse(unapproved["passed"])
            self.assertTrue(any("unapproved skip" in e for e in unapproved["errors"]))

            # Failed test on lane 1
            lanes_fail = _sample_lanes()
            lanes_fail[1]["results"][1]["status"] = "fresh_fail"
            failed = aggregate_ci_lanes(plan, lanes_fail, expected_commit="deadbeef")
            self.assertFalse(failed["passed"])
            self.assertEqual(failed["totals"]["fresh_fail"], 1)

    return [("CIAggregation", TestTP10CIAggregation)]


def _section_qualification() -> list[tuple[str, type[unittest.TestCase]]]:
    """Test-Perf P11 qualification: rollback switches (V30), end-to-end doc/test matrix integrity."""


    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = REPO_ROOT
    SCRIPTS = ROOT / "scripts"
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))

    from test_perf.fixtures import FixtureRecipe, FixtureRegistry
    from test_perf.verdict_cache import LocalVerdictCache, VerdictKeyInputs

    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent)


    class TestTP11QualificationAndRollback(unittest.TestCase):
        def test_01_all_phase_architecture_docs_and_suites_present(self):
            expected_docs = [
                "test-perf-inventory.md",
                "test-perf-scheduling.md",
                "test-perf-corpus-runners.md",
                "test-perf-in-process.md",
                "test-perf-workers.md",
                "test-perf-fixtures.md",
                "test-perf-impact.md",
                "test-perf-verdict-cache.md",
                "test-perf-incremental-test.md",
                "test-perf-cli-watch.md",
                "test-perf-ci.md",
                "test-perf-qualification.md",
            ]
            for doc in expected_docs:
                p = ROOT / "docs" / "architecture" / doc
                self.assertTrue(p.is_file(), f"missing doc: {p}")
                head = p.read_text(encoding="utf-8").splitlines()[:4]
                self.assertTrue(any("Status — implemented." in line for line in head), f"missing status in {doc}")

            expected_tests = [
                "agni_test.py",
                "integration/test_test_infra.py",
                "integration/test_lint_and_policy.py",
            ]
            for test_file in expected_tests:
                self.assertTrue((ROOT / "tests" / test_file).is_file(), f"missing test: {test_file}")

        def test_02_rollback_and_namespace_downgrade_switches_v30(self):
            # 1. Scheduler legacy kill-switch via AGNI_FAST_PLAN_MODE=legacy
            if (BUILD_DIR / "CTestTestfile.cmake").exists():
                env = dict(os.environ, AGNI_FAST_PLAN_MODE="legacy")
                res = subprocess.run(
                    [sys.executable, str(ROOT / "scripts" / "ci_linux_fast.py"), str(BUILD_DIR), "0", "--dry-run"],
                    cwd=ROOT,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn("mode=legacy", res.stdout)

            # 2. Verdict cache mode="off" and namespace switch invalidate immediately without deleting user state.
            with tempfile.TemporaryDirectory(prefix="tp11-rb-") as td:
                root = Path(td)
                inp = VerdictKeyInputs(
                    case_id="c1",
                    family="fmt-lexer-case",
                    variant="default",
                    test_impl_digest="i1",
                    oracle_digest="o1",
                    options={},
                    toolchain_digest="t1",
                    stdlib_digest="s1",
                    target="linux-x64",
                    profile="release",
                    sanitizer="none",
                    source_closure_digests={"a.agni": "h1"},
                    fixture_digest="f1",
                    absent_paths=(),
                    relevant_env={},
                    execution_mode="batch",
                    isolation_mode="reset",
                )
                c_use = LocalVerdictCache(root, mode="use", namespace="v1", audit_rate=0.0)
                self.assertTrue(c_use.publish(inp, outcome="fresh_pass", elapsed_ms=1.0, output_digest="d"))
                self.assertEqual(c_use.lookup(inp).status, "hit")

                c_off = LocalVerdictCache(root, mode="off", namespace="v1")
                self.assertEqual(c_off.lookup(inp).status, "disabled")

                c_ns2 = LocalVerdictCache(root, mode="use", namespace="v2", audit_rate=0.0)
                self.assertEqual(c_ns2.lookup(inp).status, "miss")

                # 3. Fixture allow_reuse=False rebuilds cleanly.
                reg = FixtureRegistry(root / "fixtures")
                recipe = FixtureRecipe("f", "p", "1", "tc", "dev", {"a": "1"})
                calls = 0

                def mk(d: Path) -> None:
                    nonlocal calls
                    calls += 1
                    (d / "x.txt").write_text("ok", encoding="utf-8")

                reg.ensure_published(recipe, mk, allow_reuse=True)
                reg.ensure_published(recipe, mk, allow_reuse=True)
                self.assertEqual(calls, 1)
                reg.ensure_published(recipe, mk, allow_reuse=False)
                self.assertEqual(calls, 2)

    return [("QualificationAndRollback", TestTP11QualificationAndRollback)]


for _factory in (
    _section_inventory,
    _section_scheduling,
    _section_corpus_runners,
    _section_in_process_session,
    _section_worker_pool,
    _section_fixture_cache,
    _section_impact_selection,
    _section_verdict_cache,
    _section_incremental_unit_test,
    _section_cli_watch_and_timings,
    _section_ci_aggregation,
    _section_qualification,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()

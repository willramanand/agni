"""Unit tests for Phase 12 portable toolchain qualification scripts."""
from __future__ import annotations

import csv
import hashlib
import os
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOLCHAIN_SCRIPTS = ROOT / "scripts" / "toolchain"
if str(TOOLCHAIN_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(TOOLCHAIN_SCRIPTS))

import benchmark_suite as bs  # noqa: E402
import qualify_clean_linux as qcl  # noqa: E402
import verify_negative as vn  # noqa: E402


def _tar_link_info(name: str, ttype: bytes, linkname: str) -> tarfile.TarInfo:
    info = tarfile.TarInfo(name=name)
    info.type = ttype
    info.linkname = linkname
    info.size = 0
    return info


def _make_synthetic_elf64(
    *,
    interp: str = "/lib64/ld-linux-x86-64.so.2",
    needed: list[str] | None = None,
    rpath: str = "",
    runpath: str = "",
    glibc_versions: list[str] | None = None,
) -> bytes:
    """Builds a minimal valid ELF64 LE binary with PT_INTERP, PT_DYNAMIC, .dynstr, and .gnu.version_r."""
    needed = needed or ["libc.so.6", "libm.so.6"]
    glibc_versions = glibc_versions or ["GLIBC_2.17", "GLIBC_2.34"]

    dynstr = bytearray(b"\x00")

    def add_str(s: str) -> int:
        off = len(dynstr)
        dynstr.extend(s.encode("utf-8") + b"\x00")
        return off

    interp_bytes = interp.encode("utf-8") + b"\x00"
    dyn_entries = bytearray()
    for lib in needed:
        dyn_entries.extend(struct.pack("<qQ", qcl.DT_NEEDED, add_str(lib)))
    if rpath:
        dyn_entries.extend(struct.pack("<qQ", qcl.DT_RPATH, add_str(rpath)))
    if runpath:
        dyn_entries.extend(struct.pack("<qQ", qcl.DT_RUNPATH, add_str(runpath)))

    verneed = bytearray()
    if glibc_versions:
        file_off = add_str("libc.so.6")
        verneed.extend(struct.pack("<HHIII", 1, len(glibc_versions), file_off, 16, 0))
        for idx, ver in enumerate(glibc_versions):
            next_off = 16 if idx + 1 < len(glibc_versions) else 0
            verneed.extend(struct.pack("<IHHII", 0, 0, idx + 2, add_str(ver), next_off))

    # Layout:
    # 0x000: ELF header (64B)
    # 0x040: 3 program headers (3 * 56 = 168B): PT_LOAD, PT_INTERP, PT_DYNAMIC
    # 0x100: interp bytes
    # 0x200: dynstr
    # 0x400: dynamic section (including DT_STRTAB pointing to vaddr 0x400200)
    # 0x600: .gnu.version_r
    # 0x800: 3 section headers (3 * 64 = 192B): NULL, .dynstr, .gnu.version_r
    base_vaddr = 0x400000
    interp_off = 0x100
    dynstr_off = 0x200
    dyn_off = 0x400
    verneed_off = 0x600
    shoff = 0x800

    dyn_entries.extend(struct.pack("<qQ", qcl.DT_STRTAB, base_vaddr + dynstr_off))
    dyn_entries.extend(struct.pack("<qQ", qcl.DT_NULL, 0))

    total_size = shoff + 3 * 64
    buf = bytearray(total_size)
    buf[interp_off : interp_off + len(interp_bytes)] = interp_bytes
    buf[dynstr_off : dynstr_off + len(dynstr)] = dynstr
    buf[dyn_off : dyn_off + len(dyn_entries)] = dyn_entries
    buf[verneed_off : verneed_off + len(verneed)] = verneed

    # ELF header
    buf[0:4] = qcl.ELF_MAGIC
    buf[4] = qcl.ELFCLASS64
    buf[5] = qcl.ELFDATA2LSB
    buf[6] = 1  # EV_CURRENT
    struct.pack_into("<HHI", buf, 16, 3, 62, 1)  # ET_DYN, EM_X86_64, EV_CURRENT
    struct.pack_into("<Q", buf, 32, 64)  # e_phoff
    struct.pack_into("<Q", buf, 40, shoff)  # e_shoff
    struct.pack_into("<HHHHHH", buf, 52, 64, 56, 3, 64, 3, 0)

    # Program headers: PT_LOAD, PT_INTERP, PT_DYNAMIC
    struct.pack_into("<IIQQQQQQ", buf, 64 + 0 * 56, 1, 5, 0, base_vaddr, base_vaddr, total_size, total_size, 0x1000)
    struct.pack_into(
        "<IIQQQQQQ", buf, 64 + 1 * 56, qcl.PT_INTERP, 4, interp_off, base_vaddr + interp_off, base_vaddr + interp_off, len(interp_bytes), len(interp_bytes), 1
    )
    struct.pack_into(
        "<IIQQQQQQ", buf, 64 + 2 * 56, qcl.PT_DYNAMIC, 6, dyn_off, base_vaddr + dyn_off, base_vaddr + dyn_off, len(dyn_entries), len(dyn_entries), 8
    )

    # Section headers: 0=NULL, 1=.dynstr (SHT_STRTAB=3), 2=.gnu.version_r (SHT_GNU_VERNEED)
    struct.pack_into("<IIQQQQIIQQ", buf, shoff + 1 * 64, 0, 3, 2, base_vaddr + dynstr_off, dynstr_off, len(dynstr), 0, 0, 1, 0)
    struct.pack_into(
        "<IIQQQQIIQQ", buf, shoff + 2 * 64, 0, qcl.SHT_GNU_VERNEED, 2, base_vaddr + verneed_off, verneed_off, len(verneed), 1, 1, 4, 0
    )
    return bytes(buf)


class TestBenchmarkStats(unittest.TestCase):
    def test_nearest_rank_p95(self):
        self.assertIsNone(bs.nearest_rank_p95([]))
        self.assertEqual(bs.nearest_rank_p95([42.0]), 42.0)
        vals = [float(i) for i in range(1, 21)]  # 1..20 -> ceil(0.95*20)=19
        self.assertEqual(bs.nearest_rank_p95(list(reversed(vals))), 19.0)
        vals100 = [float(i) for i in range(1, 101)]  # ceil(0.95*100)=95
        self.assertEqual(bs.nearest_rank_p95(vals100), 95.0)

    def test_paired_median_and_inverse_ratio(self):
        pairs = [(105.0, 100.0), (102.0, 100.0), (108.0, 100.0)]
        self.assertAlmostEqual(bs.paired_median_ratio(pairs), 1.05, places=6)
        self.assertAlmostEqual(bs.paired_median_ratio(pairs, inverse=True), 100.0 / 105.0, places=6)

    def test_paired_bootstrap_ci_deterministic_and_stratified(self):
        pairs = [(100.0 + (i % 3), 100.0) for i in range(30)]
        sessions = [(i % 3) + 1 for i in range(30)]
        lo1, hi1 = bs.paired_bootstrap_ci(pairs, sessions=sessions, resamples=1000, seed=42)
        lo2, hi2 = bs.paired_bootstrap_ci(pairs, sessions=sessions, resamples=1000, seed=42)
        self.assertEqual((lo1, hi1), (lo2, hi2))
        self.assertIsNotNone(lo1)
        self.assertIsNotNone(hi1)
        self.assertLessEqual(lo1, 1.01)
        self.assertGreaterEqual(hi1, 1.01)

    def test_paired_bootstrap_10000_resamples_tail(self):
        pairs = [(110.0, 100.0) for _ in range(20)]
        lo, hi = bs.paired_bootstrap_ci(pairs, stat="p95_ratio", resamples=10_000, seed=7)
        self.assertAlmostEqual(lo, 1.10, places=6)
        self.assertAlmostEqual(hi, 1.10, places=6)

    def test_gate_decision_logic(self):
        self.assertEqual(bs.evaluate_ratio_gate(0.99, 1.01, 1.02), "PASS")
        self.assertEqual(bs.evaluate_ratio_gate(1.00, 1.02, 1.02), "PASS")
        self.assertEqual(bs.evaluate_ratio_gate(1.03, 1.07, 1.02), "FAIL")
        self.assertEqual(bs.evaluate_ratio_gate(1.01, 1.04, 1.02), "INCONCLUSIVE")
        self.assertEqual(bs.evaluate_ratio_gate(None, None, 1.02), "INCONCLUSIVE")
        self.assertEqual(bs.evaluate_ratio_gate(0.99, 1.00, 1.02, available=False), "BLOCKED")

    def test_pair_schedule_balanced_per_session(self):
        sched = bs.build_pair_schedule(30, 3, seed=99)
        self.assertEqual(len(sched), 30)
        for sess in (1, 2, 3):
            orders = [o for s, _, o in sched if s == sess]
            self.assertEqual(orders.count("AB"), 5)
            self.assertEqual(orders.count("BA"), 5)
        self.assertEqual(sched, bs.build_pair_schedule(30, 3, seed=99))

    def test_raw_sample_schema_exact_columns(self):
        expected = (
            "runId", "pairId", "order", "session", "seed", "host", "imageDigest",
            "toolchainId", "sdkId", "target", "abi", "workload", "cacheState",
            "backend", "threads", "wallNs", "cpuNs", "peakBytes", "outputBytes",
            "resultDigest", "exitCode", "traceRef",
        )
        self.assertEqual(bs.RAW_SAMPLE_COLUMNS, expected)

    def test_run_measured_short_command(self):
        sample = bs.run_measured([sys.executable, "-c", "print('ok')"])
        self.assertEqual(sample.returncode, 0)
        self.assertIn("ok", sample.stdout)
        self.assertGreater(sample.wall_ns, 0)

    def test_csv_updaters_preserve_templates(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            raw_csv = root / "raw.csv"
            bs.write_raw_samples_csv(raw_csv, [{"runId": "r1", "pairId": 1, "order": "AB", "exitCode": 0}])
            with raw_csv.open(encoding="utf-8", newline="") as h:
                reader = csv.DictReader(h)
                self.assertEqual(tuple(reader.fieldnames or ()), bs.RAW_SAMPLE_COLUMNS)
                rows = list(reader)
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0]["runId"], "r1")

            tpl = root / "bench_tpl.csv"
            tpl_text = ",".join(bs.BENCHMARK_CSV_COLUMNS) + "\nB01,startup,ratio <= 1.02,Gate," + "," * 21 + "NOT_RUN,,,,\n"
            tpl.write_text(tpl_text, encoding="utf-8")
            out = root / "bench_out.csv"
            bs.update_benchmark_csv(tpl, out, {"B01": {"Status": "PASS", "Pairs": 30, "Paired_ratio": "1.0050"}})
            self.assertEqual(tpl.read_text(encoding="utf-8"), tpl_text)
            with out.open(encoding="utf-8", newline="") as h:
                updated = list(csv.DictReader(h))
            self.assertEqual(updated[0]["Status"], "PASS")
            self.assertEqual(updated[0]["Pairs"], "30")
            with self.assertRaises(ValueError):
                bs.update_benchmark_csv(tpl, tpl, {})


class TestVerifyNegative(unittest.TestCase):
    def test_all_20_cases_registered(self):
        self.assertEqual(len(vn.ALL_CASES), 20)
        self.assertEqual(vn.ALL_CASES[0], "V01")
        self.assertEqual(vn.ALL_CASES[-1], "V20")

    def test_manifest_and_inventory_validation(self):
        valid_m = '{"schema": 1, "id": "t1", "host": {"os": "linux"}, "mode": "bundled"}'
        valid_i = '{"schema": 1, "files": [{"path": "bin/agni", "sha256": "aa"}]}'
        self.assertEqual(vn.validate_manifest_and_inventory(valid_m, valid_i), [])
        self.assertTrue(vn.validate_manifest_and_inventory('{"schema":1,"schema":1,"id":"x","host":{},"mode":"b"}'))
        self.assertTrue(vn.validate_manifest_and_inventory('{"schema":2,"id":"x","host":{},"mode":"b"}'))
        self.assertTrue(vn.validate_manifest_and_inventory(valid_m, '{"schema":1,"files":[{"path":"../x","sha256":"00"}]}'))
        self.assertTrue(vn.validate_manifest_and_inventory(valid_m, '{"schema":1,"files":[{"path":"a/B","sha256":"00"},{"path":"a/b","sha256":"00"}]}'))
        self.assertTrue(vn.validate_manifest_and_inventory(valid_m, '{"schema":1,"files":[{"path":"dir/NUL.txt","sha256":"00"}]}'))

    def test_standalone_cases_v09_v13_v14_v17(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            tpl = Path(tmp) / "ver_tpl.csv"
            tpl_lines = [",".join(vn.VERIFICATION_CSV_COLUMNS)]
            for cid in ("V09", "V13", "V14", "V17", "V19"):
                tpl_lines.append(f"{cid},setup,exp,,,,,,,NOT_RUN,,,,")
            tpl_text = "\n".join(tpl_lines) + "\n"
            tpl.write_text(tpl_text, encoding="utf-8")

            args = vn.parse_args(["--out", str(out), "--cases", "V09,V13,V14,V17,V19", "--csv-template", str(tpl)])
            doc = vn.NegativeSuite(args).run_all(["V09", "V13", "V14", "V17", "V19"])
            by_id = {c["ID"]: c["Status"] for c in doc["cases"]}
            self.assertEqual(by_id["V09"], "PASS")
            self.assertEqual(by_id["V13"], "BLOCKED")
            self.assertEqual(by_id["V14"], "PASS")
            self.assertEqual(by_id["V17"], "PASS")
            expected_v19 = "BLOCKED" if os.name == "nt" else "NOT_APPLICABLE"
            self.assertEqual(by_id["V19"], expected_v19)
            # Confirm V17 checks exact Phase 11 naming pattern.
            self.assertFalse(vn.is_legacy_archive_name("agni-0.5.0-portable-windows-x64-ucrt.zip"))
            self.assertFalse(vn.is_legacy_archive_name("agni-0.5.0-portable-linux-x64-gnu.tar.gz"))
            self.assertFalse(vn.is_legacy_archive_name("agni-0.5.0-portable-sdk-linux-x64-r1.tar.gz"))
            self.assertTrue(vn.is_legacy_archive_name("agni-0.5.0-windows-x64.zip"))
            self.assertTrue((out / "verification" / "results.json").is_file())
            # Original template preserved untouched.
            self.assertEqual(tpl.read_text(encoding="utf-8"), tpl_text)
            work_csv = out / "Agni-Self-Contained-Toolchain-Verification-Cases.working.csv"
            with work_csv.open(encoding="utf-8", newline="") as h:
                rows = {r["ID"]: r["Status"] for r in csv.DictReader(h)}
            self.assertEqual(rows["V09"], "PASS")
            self.assertEqual(rows["V19"], expected_v19)


class TestQualifyCleanLinux(unittest.TestCase):
    def test_docker_commands_isolated_and_readonly(self):
        ctrl = qcl.build_control_cmd("ubuntu:24.04")
        self.assertIn("--network=none", ctrl)
        self.assertIn("ubuntu:24.04", ctrl)

        cons = qcl.build_consumer_cmd(Path("/tmp/tc"), Path("/tmp/work"), image="ubuntu:24.04")
        self.assertIn("--network=none", cons)
        self.assertTrue(any(arg.endswith(":/opt/agni:ro") for arg in cons))
        self.assertTrue(any(arg.endswith(":/work:rw") for arg in cons))
        script = cons[-1]
        for token in (
            "--version",
            "capabilities --format json",
            "doctor --verify --format json",
            "new hello",
            "fmt --check",
            "check",
            "build --release",
            "run --release",
            "test --release",
            "std::math",
            "c-source.calc",
        ):
            self.assertIn(token, script)

        dep = qcl.build_deploy_cmd(Path("/tmp/dep"), image="ubuntu:24.04", binary_name="probe42-rel", expected_rc=42)
        self.assertIn("--network=none", dep)
        self.assertFalse(any("/opt/agni" in arg and arg.startswith("/") for arg in dep))
        self.assertIn("DEPLOY_OK=1", dep[-1])

    def test_archive_digest_verification_and_dry_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            archive = root / "agni-0.5.0-linux-x64-portable.tar.gz"
            dummy = root / "payload.txt"
            dummy.write_text("hello", encoding="utf-8")
            with tarfile.open(archive, "w:gz") as tf:
                tf.add(dummy, arcname="bin/readme.txt")
            good_sha = hashlib.sha256(archive.read_bytes()).hexdigest()
            self.assertEqual(qcl.verify_archive_digest(archive, good_sha), good_sha)
            with self.assertRaises(ValueError):
                qcl.verify_archive_digest(archive, "0" * 64)

            out = root / "qual_out"
            rc = qcl.main(["--archive", str(archive), "--sha256", good_sha, "--out", str(out), "--dry-run"])
            self.assertEqual(rc, 0)
            self.assertTrue((out / "clean_linux.json").is_file())

    def test_safe_extract_rejects_links_and_specials(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for label, maker in (
                ("symlink", lambda: _tar_link_info("bin/evil", tarfile.SYMTYPE, "/etc/passwd")),
                ("hardlink", lambda: _tar_link_info("bin/evil", tarfile.LNKTYPE, "bin/other")),
                ("fifo", lambda: _tar_link_info("bin/pipe", tarfile.FIFOTYPE, "")),
                ("traversal", lambda: _tar_link_info("../escape", tarfile.REGTYPE, "")),
            ):
                archive = root / f"{label}.tar.gz"
                with tarfile.open(archive, "w:gz") as tf:
                    tf.addfile(maker())
                with self.assertRaises(ValueError, msg=label):
                    qcl.safe_extract_archive(archive, root / f"out_{label}")

    def test_elf64_inspector(self):
        blob = _make_synthetic_elf64(
            interp="/lib64/ld-linux-x86-64.so.2",
            needed=["libc.so.6", "libm.so.6"],
            rpath="/old/rpath",
            runpath="$ORIGIN/../lib",
            glibc_versions=["GLIBC_2.17", "GLIBC_2.34"],
        )
        info = qcl.inspect_elf_bytes(blob)
        self.assertTrue(info["valid_elf64"])
        self.assertEqual(info["interp"], "/lib64/ld-linux-x86-64.so.2")
        self.assertEqual(info["needed"], ["libc.so.6", "libm.so.6"])
        self.assertEqual(info["rpath"], ["/old/rpath"])
        self.assertEqual(info["runpath"], ["$ORIGIN/../lib"])
        self.assertEqual(info["glibc_versions"], ["GLIBC_2.17", "GLIBC_2.34"])

        bad = qcl.inspect_elf_bytes(b"not-an-elf")
        self.assertFalse(bad["valid_elf64"])


if __name__ == "__main__":
    unittest.main()

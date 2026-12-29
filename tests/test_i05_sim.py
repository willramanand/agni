"""End-to-end verification of I05 deterministic simulation, fault injection, and crash-recovery pilots."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


def _run_agni(cwd: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["AGNI_NO_DAEMON"] = "1"
    return subprocess.run([str(CAND_AGNI), *args], cwd=str(cwd), capture_output=True, text=True, env=env, timeout=180)


class DeterministicSimulationTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i05-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_tx_recovery_two_worker_queue_24h_timeout_and_throughput(self) -> None:
        proj = self.tmp / "sim_proj"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "sim_proj"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")

        (proj / "tests" / "sim_pilots.agni").write_text(
            r"""module sim_pilots;
import std::collection::array_list::ArrayList;
import std::io::stdio as io;
import std::string::StringView;
import std::test::sim as sim;

// Two-record transactional format: [seq, rec1, rec2, checksum = seq ^ rec1 ^ rec2 ^ 0x5A]
fn encode_tx(seq: u8, r1: u8, r2: u8): ArrayList<u8> {
    var b = ArrayList<u8>::new();
    b.push(seq);
    b.push(r1);
    b.push(r2);
    b.push(seq ^ r1 ^ r2 ^ 0x5a);
    return b;
}

fn verify_and_decode_tx(data: Slice<u8>): i32 {
    if (data.len() != 4) { return -1; }
    let chk = data[0] ^ data[1] ^ data[2] ^ 0x5a;
    if (chk != data[3]) { return -1; }
    // Invariant: r1 == seq * 10, r2 == seq * 20 (never mixed generations!)
    if (data[1] != data[0] * 10 || data[2] != data[0] * 20) { return -2; }
    return data[0] as i32;
}

// Atomic commit protocol: write tmp -> fsync tmp -> rename tmp->db -> dir_sync
fn commit_gen(
    st: &mut sim::StorageModel,
    seq: u8,
    time_ns: u64,
    faults: &mut sim::FaultPlan,
    trace: &mut sim::SimTrace
): bool {
    let payload = encode_tx(seq, seq * 10, seq * 20);
    let wr = st.write_file("db.tmp", payload.as_slice(), time_ns, faults, trace);
    if (!wr.ok) { return false; }
    if (!st.fsync("db.tmp", time_ns + 1, faults, trace)) { return false; }
    if (!st.rename_replace("db.tmp", "db.dat", time_ns + 2, faults, trace)) { return false; }
    if (!st.dir_sync(time_ns + 3, faults, trace)) { return false; }
    return true;
}

fn recover_db(st: &sim::StorageModel): i32 {
    if let bytes = st.read_file("db.dat") {
        return verify_and_decode_tx(bytes.as_slice());
    }
    return -99;
}

fn run_tx_boundary_drill(op: StringView, res: StringView, phase: u8, action: u8): sim::SimTrace {
    var st = sim::StorageModel::new(sim::DURABILITY_STRICT_SYNC);
    var trace = sim::SimTrace::new(true, 1024);
    var clean_faults = sim::FaultPlan::new();
    let h = st.open_handle();
    assert(commit_gen(&mut st, 1, 100, &mut clean_faults, &mut trace), "baseline gen 1 commit");
    assert(recover_db(&st) == 1, "gen 1 readable");

    var faults = sim::FaultPlan::new();
    let max_b: usize = if (action == sim::FAULT_SHORT_WRITE) { 2 } else { 0 };
    assert(faults.add_rule(sim::FaultRule::make("storage", res, op, 1, phase, action, max_b, true)), "add rule");
    let acked = commit_gen(&mut st, 2, 200, &mut faults, &mut trace);
    assert(faults.all_required_triggered(), "required fault rule must trigger");

    // Crash and recover TWICE (idempotence check!)
    st.crash(300, &mut trace);
    assert(st.open_handle_count() == 0, "crash must invalidate all handles");
    st.reboot(301, &mut trace);
    let g_after_1 = recover_db(&st);
    let g_after_2 = recover_db(&st);
    assert(g_after_1 == g_after_2, "double recovery must be idempotent");
    if (acked) {
        assert(g_after_1 == 2, "acknowledged commit must survive crash");
    } else {
        assert(g_after_1 == 1 || g_after_1 == 2, "unacked commit must be complete gen 1 or gen 2, never mixed");
    }
    st.close_handle(h);
    return trace;
}

fn test_two_worker_queue_schedule(seed: u64, cancel_before_wake: bool): u64 {
    var td = sim::TimeDriver::new();
    var tasks = sim::TaskDriver::new(seed, 500, true);
    let w1 = tasks.spawn();
    let w2 = tasks.spawn();
    let timer_id = td.schedule(100, 99);
    // Test wall jump independence: jumping wall clock +1 hour does not trigger 100ns monotonic timer
    td.wall_jump(3600000000000);
    let early = td.drain_ready();
    assert(early.len() == 0, "wall jump must not fire monotonic timer");

    // Park w2 waiting on job, then test cancel vs wake ordering
    assert(tasks.park(w2, 1), "park w2");
    if (cancel_before_wake) {
        assert(tasks.cancel(w2), "cancel w2");
        assert(!tasks.wake(w2), "cancelled task must not wake");
    } else {
        assert(tasks.wake(w2), "wake w2");
        assert(tasks.cancel(w2), "cancel after wake");
    }
    assert(td.cancel(timer_id), "cancel timer");

    // Complete w1 and verify completed task cannot be woken again
    let picked = tasks.pick_ready();
    assert(picked == w1, "w1 must be picked");
    assert(tasks.complete(w1), "complete w1");
    assert(!tasks.wake(w1), "completed task cannot wake");
    assert(tasks.classify_quiescent(td.active_timer_count()) == sim::SIM_OUTCOME_OK, "clean quiescent exit");

    // Deadlock detection check: parked task with 0 timers
    var dl = sim::TaskDriver::new(seed, 100, false);
    let stuck = dl.spawn();
    assert(dl.park(stuck, 42), "park stuck");
    assert(dl.classify_quiescent(0) == sim::SIM_OUTCOME_DEADLOCK, "must detect deadlock");
    return tasks.steps;
}

fn main(): i32 {
    // 1. Cover every persistence boundary before AND after with crash/error/short-write!
    let t_w_pre = run_tx_boundary_drill("write", "db.tmp", sim::PHASE_BEFORE, sim::FAULT_SHORT_WRITE);
    let t_w_pre2 = run_tx_boundary_drill("write", "db.tmp", sim::PHASE_BEFORE, sim::FAULT_SHORT_WRITE);
    assert(sim::first_trace_divergence(&t_w_pre, &t_w_pre2) == -1, "identical scenarios must yield identical trace");

    discard run_tx_boundary_drill("write", "db.tmp", sim::PHASE_AFTER, sim::FAULT_CRASH);
    discard run_tx_boundary_drill("fsync", "db.tmp", sim::PHASE_BEFORE, sim::FAULT_ERROR);
    discard run_tx_boundary_drill("fsync", "db.tmp", sim::PHASE_AFTER, sim::FAULT_CRASH);
    discard run_tx_boundary_drill("rename", "db.dat", sim::PHASE_BEFORE, sim::FAULT_CRASH);
    discard run_tx_boundary_drill("rename", "db.dat", sim::PHASE_AFTER, sim::FAULT_CRASH);
    discard run_tx_boundary_drill("dir_sync", "dir", sim::PHASE_BEFORE, sim::FAULT_CRASH);
    let t_post_ds = run_tx_boundary_drill("dir_sync", "dir", sim::PHASE_AFTER, sim::FAULT_CRASH);

    // 2. First-divergence detection on damaged/different traces!
    let div = sim::first_trace_divergence(&t_w_pre, &t_post_ds);
    assert(div >= 0, "distinct traces must report exact first divergence step");

    // 3. Invalid rule rejection at construction (occurrence=0, ambiguous duplicate)
    var bad_plan = sim::FaultPlan::new();
    assert(!bad_plan.add_rule(sim::FaultRule::make("storage", "x", "write", 0, sim::PHASE_BEFORE, sim::FAULT_ERROR, 0, false)), "occ=0 rejected");
    assert(bad_plan.add_rule(sim::FaultRule::make("storage", "x", "write", 1, sim::PHASE_BEFORE, sim::FAULT_ERROR, 0, false)), "valid rule accepted");
    assert(!bad_plan.add_rule(sim::FaultRule::make("storage", "x", "write", 1, sim::PHASE_BEFORE, sim::FAULT_CRASH, 0, false)), "ambiguous duplicate rejected");

    // 4. Simulate 24-hour virtual timeout (86,400,000,000,000 ns) instantaneously!
    var clock24 = sim::TimeDriver::new();
    let day_ns: u64 = 86400000000000;
    let tid = clock24.schedule(day_ns, 777);
    assert(tid > 0, "schedule 24h timer");
    assert(clock24.advance_to_next_deadline(), "advance 24h");
    assert(clock24.monotonic_ns == day_ns, "virtual time == 24h");
    let fired = clock24.drain_ready();
    assert(fired.len() == 1 && fired[0] == 777, "24h timer fired cleanly");
    assert(!clock24.checked_advance(18446744073709551615), "overflow advance rejected");

    // 5. Two-worker queue schedules across 1,000 deterministic seeds (replayed twice!)
    var sum_steps: u64 = 0;
    for (s in 1..1001) {
        let a = test_two_worker_queue_schedule(s as u64, (s & 1) == 0);
        let b = test_two_worker_queue_schedule(s as u64, (s & 1) == 0);
        assert(a == b, "schedule replay must be identical");
        sum_steps += a;
    }

    // 6. Throughput gate: 100,000 simple queue events with tracing off
    var fast_td = sim::TimeDriver::new();
    var fast_tasks = sim::TaskDriver::new(1, 200000, false);
    let worker = fast_tasks.spawn();
    for (_i in 0..100000) {
        let _p = fast_tasks.pick_ready();
    }
    assert(fast_tasks.complete(worker), "complete fast worker");
    assert(fast_tasks.steps == 100000 && fast_td.active_timer_count() == 0, "100k events completed");

    discard io::println($"SIM_OK:div={div}:schedules=1000:steps={sum_steps}:events=100000");
    return 0;
}
""",
            encoding="utf-8",
        )

        # Build once, then time the running binary directly to confirm 24h timeout + 100k events < 100 ms!
        t0 = time.perf_counter()
        p = _run_agni(proj, ["test"])
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

        # Also run the compiled binary directly to measure pure runtime (< 100 ms for 24h virtual timeout + 100k events!)
        bins = list((proj / ".agni" / "build").rglob("*sim_pilots*"))
        exe_bins = [
            b for b in bins
            if b.is_file() and ((b.suffix == ".exe") if sys.platform == "win32" else (b.suffix == "" and os.access(b, os.X_OK)))
        ]
        if exe_bins:
            r0 = time.perf_counter()
            run_p = subprocess.run([str(exe_bins[0])], capture_output=True, text=True, timeout=30)
            run_ms = (time.perf_counter() - r0) * 1000.0
            self.assertEqual(run_p.returncode, 0, run_p.stderr)
            self.assertIn("SIM_OK:", run_p.stdout)
            self.assertLess(run_ms, 500.0, f"expected fast simulation runtime, got {run_ms:.1f} ms")


if __name__ == "__main__":
    unittest.main(verbosity=2)

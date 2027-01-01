"""End-to-end verification of I08 lightweight contracts and bounded BFS model explorer (including M2 Spool lease)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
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


class VerifyContractsAndExplorerTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i08-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_contracts_spool_lease_m2_exact_limits_enumerator_and_throughput(self) -> None:
        proj = self.tmp / "verify_proj"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "verify_proj"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")

        (proj / "tests" / "verify_pilots.agni").write_text(
            r"""module verify_pilots;
import std::collection::array_list::ArrayList;
import std::io::stdio as io;
import std::verify as ver;

// --- Worked Example M2: Spool-style lease model ---
// State encoded injectively in StateKey.w0:
//   holder: 0=none, 1=w1, 2=w2 (bits 0..2)
//   gen: 0..=2 (bits 4..6)
//   w1_held_gen: 0..=2 (bits 8..10)
//   w2_held_gen: 0..=2 (bits 12..14)
//   committed: 0 or 1 (bit 16)
//   stale_commit: 0 or 1 (bit 17)
// Actions: 1=claim_w1, 2=claim_w2, 3=expire, 4=complete_w1, 5=complete_w2
fn enc_lease(holder: u64, gen: u64, w1g: u64, w2g: u64, committed: u64, stale: u64): ver::StateKey {
    let v = holder | (gen << 4) | (w1g << 8) | (w2g << 12) | (committed << 16) | (stale << 17);
    return ver::StateKey::from_u64(v);
}

fn lease_init_ok(s: ver::StateKey): bool {
    return ((s.w0 >> 17) & 1) == 0;
}

fn lease_is_terminal(s: ver::StateKey): bool {
    return ((s.w0 >> 16) & 1) == 1 || ((s.w0 >> 4) & 7) >= 2;
}

fn lease_actions(s: ver::StateKey, out: &mut ArrayList<u32>) {
    let holder = s.w0 & 7;
    let gen = (s.w0 >> 4) & 7;
    let w1g = (s.w0 >> 8) & 7;
    let w2g = (s.w0 >> 12) & 7;
    let committed = (s.w0 >> 16) & 1;
    if (committed == 1) { return; }
    if (holder == 0 && gen < 2) {
        out.push(1); // claim_w1
        out.push(2); // claim_w2
    }
    if (holder != 0) {
        out.push(3); // expire
    }
    if (w1g > 0) { out.push(4); } // w1 attempts complete (possibly stale!)
    if (w2g > 0) { out.push(5); } // w2 attempts complete (possibly stale!)
}

fn step_lease_common(s: ver::StateKey, act: u32, check_gen_guard: bool): ver::StepResult {
    let holder = s.w0 & 7;
    let gen = (s.w0 >> 4) & 7;
    let w1g = (s.w0 >> 8) & 7;
    let w2g = (s.w0 >> 12) & 7;
    var nh = holder;
    var ng = gen;
    var nw1 = w1g;
    var nw2 = w2g;
    var nc: u64 = 0;
    var stale: u64 = 0;

    if (act == 1) {
        ng = gen + 1;
        nh = 1;
        nw1 = ng;
    } else if (act == 2) {
        ng = gen + 1;
        nh = 2;
        nw2 = ng;
    } else if (act == 3) {
        nh = 0;
    } else if (act == 4) {
        if (check_gen_guard) {
            if (holder == 1 && w1g == gen) { nc = 1; }
        } else {
            // Missing generation guard: stale w1 commits after expire + w2 claim!
            nc = 1;
            if (holder != 1 || w1g != gen) { stale = 1; }
        }
    } else if (act == 5) {
        if (check_gen_guard) {
            if (holder == 2 && w2g == gen) { nc = 1; }
        } else {
            nc = 1;
            if (holder != 2 || w2g != gen) { stale = 1; }
        }
    }
    let next = enc_lease(nh, ng, nw1, nw2, nc, stale);
    return ver::StepResult {
        valid: true,
        next_state: next,
        transition_ok: stale == 0,
        invariant_ok: stale == 0,
    };
}

fn step_lease_buggy(s: ver::StateKey, act: u32): ver::StepResult {
    return step_lease_common(s, act, false);
}

fn step_lease_guarded(s: ver::StateKey, act: u32): ver::StepResult {
    return step_lease_common(s, act, true);
}

// --- Exact-at-limit 4-state cycle model (0 -> 1 -> 2 -> 3 -> 0) ---
fn cyc_init_ok(_s: ver::StateKey): bool { return true; }
fn cyc_terminal(_s: ver::StateKey): bool { return false; }
fn cyc_actions(_s: ver::StateKey, out: &mut ArrayList<u32>) { out.push(1); }
fn cyc_step(s: ver::StateKey, _act: u32): ver::StepResult {
    let nxt = (s.w0 + 1) % 4;
    return ver::StepResult { valid: true, next_state: ver::StateKey::from_u64(nxt), transition_ok: true, invariant_ok: true };
}

// --- Deadlock model (0 -> 1, state 1 has 0 actions and is NOT terminal) ---
fn dl_actions(s: ver::StateKey, out: &mut ArrayList<u32>) {
    if (s.w0 == 0) { out.push(1); }
}
fn dl_step(s: ver::StateKey, _act: u32): ver::StepResult {
    return ver::StepResult { valid: true, next_state: ver::StateKey::from_u64(s.w0 + 1), transition_ok: true, invariant_ok: true };
}

// --- Pilot 2: 2-record storage recovery finite-state model ---
// State: bit0=vol_a, bit1=dur_a, bit2=vol_b, bit3=dur_b, bit4=crashed, bit5=bad_recovery
// Actions: 1=write_a, 2=fsync_a, 3=write_b, 4=fsync_b, 5=crash, 6=recover
fn store_init_ok(s: ver::StateKey): bool { return ((s.w0 >> 5) & 1) == 0; }
fn store_terminal(s: ver::StateKey): bool { return ((s.w0 >> 1) & 1) == 1 && ((s.w0 >> 3) & 1) == 1 && ((s.w0 >> 4) & 1) == 0; }
fn store_actions(s: ver::StateKey, out: &mut ArrayList<u32>) {
    let va = s.w0 & 1;
    let da = (s.w0 >> 1) & 1;
    let vb = (s.w0 >> 2) & 1;
    let db = (s.w0 >> 3) & 1;
    let cr = (s.w0 >> 4) & 1;
    if (cr == 1) {
        out.push(6); // recover
        return;
    }
    if (va == 0) { out.push(1); }
    if (va == 1 && da == 0) { out.push(2); }
    if (da == 1 && vb == 0) { out.push(3); }
    if (vb == 1 && db == 0) { out.push(4); }
    if (!(da == 1 && db == 1)) { out.push(5); } // crash before both durable
}
fn store_step(s: ver::StateKey, act: u32): ver::StepResult {
    var va = s.w0 & 1;
    var da = (s.w0 >> 1) & 1;
    var vb = (s.w0 >> 2) & 1;
    var db = (s.w0 >> 3) & 1;
    var cr = (s.w0 >> 4) & 1;
    var bad: u64 = 0;
    if (act == 1) { va = 1; }
    else if (act == 2) { da = 1; }
    else if (act == 3) { vb = 1; }
    else if (act == 4) { db = 1; }
    else if (act == 5) { cr = 1; va = da; vb = db; }
    else if (act == 6) {
        cr = 0;
        // Invariant: durable B must never exist without durable A!
        if (db == 1 && da == 0) { bad = 1; }
    }
    let nxt = va | (da << 1) | (vb << 2) | (db << 3) | (cr << 4) | (bad << 5);
    return ver::StepResult {
        valid: true,
        next_state: ver::StateKey::from_u64(nxt),
        transition_ok: bad == 0,
        invariant_ok: bad == 0,
    };
}

// --- Compact 100,000-state counter benchmark (depth <= 17, 2 actions/state -> 200,000 transitions) ---
fn bench_actions(_s: ver::StateKey, out: &mut ArrayList<u32>) {
    out.push(1);
    out.push(2);
}
fn bench_step(s: ver::StateKey, act: u32): ver::StepResult {
    let nxt = (s.w0 * 2 + (act as u64)) % 100000;
    return ver::StepResult {
        valid: true,
        next_state: ver::StateKey::from_4(nxt, nxt * 3, nxt ^ 0x55aa, 0),
        transition_ok: true,
        invariant_ok: true,
    };
}

fn main(): i32 {
    // 1. Lightweight contracts (ordinary checked constructors, recoverable errors)
    let id_ok = match ver::NonEmptyIdent::try_new("valid_id_1") { ok(_v) => true, err(_e) => false, };
    let id_bad = match ver::NonEmptyIdent::try_new("") { ok(_v) => true, err(_e) => false, };
    let id_bad2 = match ver::NonEmptyIdent::try_new("9bad") { ok(_v) => true, err(_e) => false, };
    assert(id_ok && !id_bad && !id_bad2, "NonEmptyIdent contract");

    let port_ok = match ver::Port::try_new(8080) { ok(_v) => true, err(_e) => false, };
    let port_zero = match ver::Port::try_new(0) { ok(_v) => true, err(_e) => false, };
    assert(port_ok && !port_zero, "Port contract");

    let sub_ok = match ver::Subrange::try_new(2, 5, 10) { ok(_v) => true, err(_e) => false, };
    let sub_bad = match ver::Subrange::try_new(6, 5, 10) { ok(_v) => true, err(_e) => false, };
    assert(sub_ok && !sub_bad, "Subrange contract");

    // 2. Spool-style lease M2: guard OFF -> shortest counterexample!
    var init_lease = ArrayList<ver::StateKey>::new();
    init_lease.push(enc_lease(0, 0, 0, 0, 0, 0));
    let lim = ver::ExploreLimits::default();
    let rep_bug = ver::explore_bfs(init_lease.as_slice(), lim, lease_init_ok, lease_is_terminal, lease_actions, step_lease_buggy);
    assert(rep_bug.outcome == ver::VERIFY_COUNTEREXAMPLE, "buggy lease must yield counterexample");
    assert(rep_bug.shortest_trace_guaranteed, "untruncated BFS must guarantee shortest trace");
    assert(rep_bug.trace_actions.len() == 3, "shortest stale-complete trace is claim(1) -> expire(3) -> stale_complete(4)");

    // 3. Spool-style lease M2: guard ON -> complete_for_model!
    let rep_ok = ver::explore_bfs(init_lease.as_slice(), lim, lease_init_ok, lease_is_terminal, lease_actions, step_lease_guarded);
    assert(rep_ok.outcome == ver::VERIFY_COMPLETE_FOR_MODEL, "guarded lease must be complete_for_model");
    assert(rep_ok.states_visited > 5, "guarded lease explored reachable space");

    // 4. Limit=1 -> incomplete (never false completion!)
    var lim1 = ver::ExploreLimits::default();
    lim1.max_states = 1;
    let rep_lim1 = ver::explore_bfs(init_lease.as_slice(), lim1, lease_init_ok, lease_is_terminal, lease_actions, step_lease_guarded);
    assert(rep_lim1.outcome == ver::VERIFY_INCOMPLETE, "limit=1 must return incomplete");

    // 5. Exact-at-limit completion: 4-state cycle with max_states=4 -> complete_for_model; max_states=3 -> incomplete!
    var init_cyc = ArrayList<ver::StateKey>::new();
    init_cyc.push(ver::StateKey::from_u64(0));
    var lim4 = ver::ExploreLimits::default();
    lim4.max_states = 4;
    let rep_eq4 = ver::explore_bfs(init_cyc.as_slice(), lim4, cyc_init_ok, cyc_terminal, cyc_actions, cyc_step);
    assert(rep_eq4.outcome == ver::VERIFY_COMPLETE_FOR_MODEL && rep_eq4.states_visited == 4, "exact-at-limit=4 must complete");
    var lim3 = ver::ExploreLimits::default();
    lim3.max_states = 3;
    let rep_lt4 = ver::explore_bfs(init_cyc.as_slice(), lim3, cyc_init_ok, cyc_terminal, cyc_actions, cyc_step);
    assert(rep_lt4.outcome == ver::VERIFY_INCOMPLETE, "limit=3 on 4-state cycle must be incomplete");

    // 6. Deadlock detection
    let rep_dl = ver::explore_bfs(init_cyc.as_slice(), lim, cyc_init_ok, cyc_terminal, dl_actions, dl_step);
    assert(rep_dl.outcome == ver::VERIFY_DEADLOCK && rep_dl.trace_actions.len() == 1, "must detect forbidden deadlock");

    // 6b. Pilot 2: 2-record storage recovery finite-state model
    let rep_store = ver::explore_bfs(init_cyc.as_slice(), lim, store_init_ok, store_terminal, store_actions, store_step);
    assert(rep_store.outcome == ver::VERIFY_COMPLETE_FOR_MODEL && rep_store.states_visited >= 6, "2-record storage model complete");

    // 7. Throughput benchmark: 100,000 compact 32-byte states / 200,000 transitions!
    var init_bench = ArrayList<ver::StateKey>::new();
    init_bench.push(ver::StateKey::from_4(0, 0, 0x55aa, 0));
    let rep_bench = ver::explore_bfs(init_bench.as_slice(), lim, cyc_init_ok, cyc_terminal, bench_actions, bench_step);
    assert(rep_bench.outcome == ver::VERIFY_COMPLETE_FOR_MODEL && rep_bench.states_visited == 100000, "100k state model complete");

    discard io::println($"VERIFY_OK:lease_states={rep_ok.states_visited}:store_states={rep_store.states_visited}:bench_states={rep_bench.states_visited}:bench_trans={rep_bench.transitions_checked}");
    return 0;
}
""",
            encoding="utf-8",
        )

        # Build & run in release mode to measure real states/s throughput cleanly!
        p = _run_agni(proj, ["test", "--release"])
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

        bins = list((proj / ".agni" / "build").rglob("*verify_pilots*"))
        exe_bins = [
            b for b in bins
            if b.is_file() and ((b.suffix == ".exe") if sys.platform == "win32" else (b.suffix == "" and os.access(b, os.X_OK)))
        ]
        self.assertTrue(len(exe_bins) >= 1, "compiled verify_pilots binary not found")
        subprocess.run([str(exe_bins[0])], capture_output=True, text=True, check=True)  # warmup
        t0 = time.perf_counter()
        run_p = subprocess.run([str(exe_bins[0])], capture_output=True, text=True, timeout=30)
        elapsed_s = time.perf_counter() - t0
        self.assertEqual(run_p.returncode, 0, run_p.stderr)
        self.assertIn("VERIFY_OK:", run_p.stdout)
        states_per_sec = 100000.0 / max(elapsed_s, 1e-4)
        print(f"\n[I08 benchmark] 100,000 32-byte states / 200,000 transitions in {elapsed_s*1000:.1f} ms ({states_per_sec:,.0f} states/s)")

    def test_1000_random_models_match_independent_python_enumerator(self) -> None:
        """Compare std::verify::explore_bfs against an independent Python BFS reference across 1,000 generated models."""
        from collections import deque
        import random

        rng = random.Random(20261228)
        models = []
        expected_lines = []
        # Generate 1,000 deterministic finite-state models (n in 3..10, 0..2 actions per state,
        # bad-state bits, terminal bits, max_states in 2..12).
        for mid in range(1000):
            n = rng.randint(3, 10)
            term_mask = 0
            bad_mask = 0
            adj: list[list[int]] = []
            for s in range(n):
                if rng.random() < 0.2:
                    term_mask |= (1 << s)
                if s != 0 and rng.random() < 0.15:
                    bad_mask |= (1 << s)
                k = rng.choice([0, 1, 1, 2, 2])
                succs = [rng.randrange(n) for _ in range(k)]
                adj.append(succs)
            max_states = rng.choice([2, 3, 4, 6, 12, 16])

            # Independent Python BFS reference
            init = 0
            if (bad_mask >> init) & 1:
                outcome, states_v, trans_c, wlen = 1, 1, 0, 0
            else:
                seen = {init}
                q = deque([(init, 0)])
                trans_c = 0
                outcome = 0  # complete
                wlen = 0
                truncated = False
                while q:
                    cur, depth = q.popleft()
                    acts = adj[cur]
                    if not acts:
                        if not ((term_mask >> cur) & 1):
                            outcome = 2  # deadlock
                            wlen = depth
                            break
                        continue
                    for nxt in acts:
                        trans_c += 1
                        if (bad_mask >> nxt) & 1:
                            outcome = 1  # counterexample
                            wlen = depth + 1
                            break
                        if nxt not in seen:
                            if len(seen) >= max_states:
                                truncated = True
                                continue
                            seen.add(nxt)
                            q.append((nxt, depth + 1))
                    if outcome != 0:
                        break
                if outcome == 0 and truncated:
                    outcome = 3  # incomplete
                states_v = len(seen)
            models.append((n, term_mask, bad_mask, max_states, adj))
            expected_lines.append(f"{mid}:{outcome}:{states_v}:{trans_c}:{wlen}")

        # Emit an Agni test binary that runs all 1,000 models through std::verify::explore_bfs!
        # Encode model parameters in StateKey.w1..w3 so stateless callbacks can decode the model!
        # w0 = state id (0..9)
        # w1 = packed next-state nibbles for act 0 (10 * 4 = 40 bits) + has_act0 mask (bits 40..49) + term_mask (bits 50..59)
        # w2 = packed next-state nibbles for act 1 (10 * 4 = 40 bits) + has_act1 mask (bits 40..49) + bad_mask (bits 50..59)
        proj = self.tmp / "enum1000"
        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "tests").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text('[package]\nname = "enum1000"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "lib.agni").write_text("module lib;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")

        rows = []
        for mid, (n, term_mask, bad_mask, max_states, adj) in enumerate(models):
            w1 = term_mask << 50
            w2 = bad_mask << 50
            for s in range(n):
                if len(adj[s]) >= 1:
                    w1 |= (1 << (40 + s))
                    w1 |= (adj[s][0] << (4 * s))
                if len(adj[s]) >= 2:
                    w2 |= (1 << (40 + s))
                    w2 |= (adj[s][1] << (4 * s))
            rows.append(f"    check_one({mid}, {w1}, {w2}, {max_states});")

        src = (
            "module enum_check;\n"
            "import std::collection::array_list::ArrayList;\n"
            "import std::io::stdio as io;\n"
            "import std::verify as ver;\n\n"
            "fn m_init_ok(s: ver::StateKey): bool {\n"
            "    let bad = (s.w2 >> 50) & 1023;\n"
            "    return ((bad >> s.w0) & 1) == 0;\n"
            "}\n"
            "fn m_term(s: ver::StateKey): bool {\n"
            "    let term = (s.w1 >> 50) & 1023;\n"
            "    return ((term >> s.w0) & 1) == 1;\n"
            "}\n"
            "fn m_actions(s: ver::StateKey, out: &mut ArrayList<u32>) {\n"
            "    let has0 = (s.w1 >> (40 + s.w0)) & 1;\n"
            "    let has1 = (s.w2 >> (40 + s.w0)) & 1;\n"
            "    if (has0 == 1) { out.push(0); }\n"
            "    if (has1 == 1) { out.push(1); }\n"
            "}\n"
            "fn m_step(s: ver::StateKey, act: u32): ver::StepResult {\n"
            "    var nxt: u64 = 0;\n"
            "    if (act == 0) { nxt = (s.w1 >> (4 * s.w0)) & 15; }\n"
            "    else { nxt = (s.w2 >> (4 * s.w0)) & 15; }\n"
            "    let bad = (s.w2 >> 50) & 1023;\n"
            "    let ok = ((bad >> nxt) & 1) == 0;\n"
            "    return ver::StepResult {\n"
            "        valid: true,\n"
            "        next_state: ver::StateKey::from_4(nxt, s.w1, s.w2, 0),\n"
            "        transition_ok: ok,\n"
            "        invariant_ok: ok,\n"
            "    };\n"
            "}\n"
            "fn check_one(mid: i32, w1: u64, w2: u64, lim_s: usize) {\n"
            "    var init = ArrayList<ver::StateKey>::new();\n"
            "    init.push(ver::StateKey::from_4(0, w1, w2, 0));\n"
            "    var lim = ver::ExploreLimits::default();\n"
            "    lim.max_states = lim_s;\n"
            "    let rep = ver::explore_bfs(init.as_slice(), lim, m_init_ok, m_term, m_actions, m_step);\n"
            "    discard io::println($\"{mid}:{rep.outcome}:{rep.states_visited}:{rep.transitions_checked}:{rep.trace_actions.len()}\");\n"
            "}\n"
            "fn main(): i32 {\n"
            + "\n".join(rows)
            + "\n    return 0;\n}\n"
        )
        (proj / "tests" / "enum_check.agni").write_text(src, encoding="utf-8")
        p = _run_agni(proj, ["test", "--release"])
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

        bins = list((proj / ".agni" / "build").rglob("*enum_check*"))
        exe_bins = [
            b for b in bins
            if b.is_file() and ((b.suffix == ".exe") if sys.platform == "win32" else (b.suffix == "" and os.access(b, os.X_OK)))
        ]
        self.assertTrue(len(exe_bins) >= 1)
        run_p = subprocess.run([str(exe_bins[0])], capture_output=True, text=True, timeout=30)
        self.assertEqual(run_p.returncode, 0, run_p.stderr)
        actual_lines = [ln.strip() for ln in run_p.stdout.splitlines() if ln.strip()]
        self.assertEqual(len(actual_lines), 1000)
        mismatches = [
            (exp, act) for exp, act in zip(expected_lines, actual_lines) if exp != act
        ]
        self.assertEqual(mismatches, [], f"Mismatches vs independent Python BFS enumerator (first 5): {mismatches[:5]}")


def _decode_v2_record_field(encoded: str) -> str:
    out: list[str] = []
    i = 0
    while i < len(encoded):
        ch = encoded[i]
        if ch in ("\t", "\n", "\r", "|") or ord(ch) < 0x20 or ord(ch) == 0x7F:
            raise ValueError(f"unescaped delimiter/control byte in record field: {encoded!r}")
        if ch != "\\":
            out.append(ch)
            i += 1
            continue
        if i + 1 >= len(encoded):
            raise ValueError(f"truncated escape in record field: {encoded!r}")
        esc = encoded[i + 1]
        if esc == "\\":
            out.append("\\")
            i += 2
        elif esc == "t":
            out.append("\t")
            i += 2
        elif esc == "n":
            out.append("\n")
            i += 2
        elif esc == "r":
            out.append("\r")
            i += 2
        elif esc == "|":
            out.append("|")
            i += 2
        elif esc == "x":
            if i + 3 >= len(encoded):
                raise ValueError(f"truncated hex escape in record field: {encoded!r}")
            out.append(chr(int(encoded[i + 2 : i + 4], 16)))
            i += 4
        else:
            raise ValueError(f"unknown escape \\{esc} in record field: {encoded!r}")
    return "".join(out)


class DaemonAndVerifyIncrementalRegressionTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-w1-d1-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run_agni_env(self, cwd: Path, args: list[str], extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        env["AGNI_NO_DAEMON"] = "1"
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [str(CAND_AGNI), *args],
            cwd=str(cwd),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            timeout=180,
        )

    def _write_two_module_fixture(self, root: Path) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        (root / "lib.agni").write_text("module lib;\npub fn twice(x: i32): i32 { return x * 2; }\n", encoding="utf-8")
        main = root / "main.agni"
        main.write_text("module main;\nimport lib;\nfn main(): i32 { return lib::twice(3); }\n", encoding="utf-8")
        return main

    def test_cr192_daemon_current_rss_semantics_and_live_status(self) -> None:
        daemon_hpp = (REPO_ROOT / "src" / "Daemon.hpp").read_text(encoding="utf-8")
        daemon_cpp = (REPO_ROOT / "src" / "Daemon.cpp").read_text(encoding="utf-8")
        self.assertIn("DaemonRssMetricKind", daemon_hpp)
        self.assertIn("DaemonSampleRss", daemon_hpp)
        self.assertIn("WorkingSetSize", daemon_cpp)
        self.assertIn("/proc/self/statm", daemon_cpp)
        self.assertIn("MACH_TASK_BASIC_INFO", daemon_cpp)
        self.assertIn("info.resident_size", daemon_cpp)
        # Ensure DaemonCurrentRssMib delegates strictly to QueryCurrentRssMib and never peak ru_maxrss.
        cur_fn = re.search(r"auto DaemonCurrentRssMib\(\)\s*->\s*uint64_t\s*\{([^}]*)\}", daemon_cpp)
        self.assertIsNotNone(cur_fn)
        self.assertNotIn("ru_maxrss", cur_fn.group(1))
        self.assertIn("QueryCurrentRssMib", cur_fn.group(1))
        # Ensure QueryCurrentRssMib itself never reads ru_maxrss.
        qcur_fn = re.search(r"auto QueryCurrentRssMib\(\)[\s\S]*?auto QueryPeakRssMib\(\)", daemon_cpp)
        self.assertIsNotNone(qcur_fn)
        self.assertNotIn("ru_maxrss", qcur_fn.group(0))

        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")

        env = dict(os.environ)
        env["AGNI_DAEMON"] = "1"
        env["AGNI_DAEMON_ID"] = f"cr192-{os.getpid()}"
        if sys.platform == "win32":
            env["AGNI_DAEMON_SOCKET"] = rf"\\.\pipe\agni-cr192-{os.getpid()}"
        else:
            env["AGNI_DAEMON_SOCKET"] = str(self.tmp / "daemon.sock")

        src = self._write_two_module_fixture(self.tmp / "daemon_proj")
        exe = self.tmp / ("app.exe" if sys.platform == "win32" else "app")
        try:
            b = subprocess.run(
                [str(CAND_AGNI), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")],
                capture_output=True, text=True, env=env, timeout=180,
            )
            self.assertEqual(b.returncode, 0, b.stdout + b.stderr)
            st = subprocess.run(
                [str(CAND_AGNI), "--daemon-status", "--json"],
                capture_output=True, text=True, env=env, timeout=30,
            )
            self.assertEqual(st.returncode, 0, st.stdout + st.stderr)
            payload = json.loads(st.stdout)
            rss_mib = payload.get("rss_mib")
            if rss_mib is None and payload.get("workers"):
                rss_mib = payload["workers"][0].get("rss_mib")
            self.assertIsInstance(rss_mib, int, payload)
            self.assertGreaterEqual(rss_mib, 0, payload)
        finally:
            subprocess.run(
                [str(CAND_AGNI), "--daemon-stop"],
                capture_output=True, text=True, env=env, timeout=30,
            )

    def test_cr193_verify_incremental_dump_records_per_leg_allowlisted_env(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")

        proj = self.tmp / "proj_env"
        src = self._write_two_module_fixture(proj)
        exe = proj / ("ver.exe" if sys.platform == "win32" else "ver")
        cache = proj / "cache"
        iso_tmp = proj / "tmp"
        iso_tmp.mkdir(parents=True, exist_ok=True)
        base_env = {"TMP": str(iso_tmp), "TEMP": str(iso_tmp), "TMPDIR": str(iso_tmp)}

        first = self._run_agni_env(proj, ["build", str(src), "-o", str(exe), "--cache-root", str(cache), "--verify-incremental"], base_env)
        self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
        self.assertIn("matches a clean build", first.stderr)

        (proj / "lib.agni").write_text("module lib;\npub fn twice(x: i32): i32 { return x * 7; }\n", encoding="utf-8")
        mismatch_env = {
            **base_env,
            "AGNI_INTERNAL_CACHE_FAULT": "stale-object",
            "AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES": "1",
            "AGNI_GIT_TOKEN": "super_secret_token_do_not_dump",
            "AGNI_UNRELATED_AMBIENT": "unrelated_value_do_not_dump",
        }
        res = self._run_agni_env(
            proj,
            ["build", str(src), "-o", str(exe), "--cache-root", str(cache), "--verify-incremental"],
            mismatch_env,
        )
        self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
        dumps = [p for p in iso_tmp.iterdir() if p.is_dir() and p.name.startswith("agni-verify-")]
        self.assertEqual(len(dumps), 1, dumps)
        inputs_txt = (dumps[0] / "inputs.txt").read_text(encoding="utf-8")
        self.assertIn("[incremental environment]", inputs_txt)
        self.assertIn("[clean environment]", inputs_txt)
        self.assertIn("[environment differences]", inputs_txt)

        diff_section = inputs_txt.split("[environment differences]", 1)[1]
        self.assertIn("AGNI_INTERNAL_VERIFY_INCREMENTAL", diff_section)
        self.assertIn("AGNI_INTERNAL_BUILD_RECORD", diff_section)
        self.assertIn("incremental=<unset> | clean=1", diff_section)

        for forbidden in (
            "AGNI_GIT_TOKEN",
            "super_secret_token_do_not_dump",
            "AGNI_UNRELATED_AMBIENT",
            "unrelated_value_do_not_dump",
            "AGNI_INTERNAL_CACHE_FAULT",
        ):
            self.assertNotIn(forbidden, inputs_txt)

        inc_rec = (dumps[0] / "incremental.record").read_text(encoding="utf-8")
        clean_rec = (dumps[0] / "clean.record").read_text(encoding="utf-8")
        self.assertTrue(inc_rec.startswith("agni-build-record-2\n"))
        self.assertTrue(clean_rec.startswith("agni-build-record-2\n"))

    def test_cr194_build_record_v2_escape_codec_unicode_and_truncation(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")

        proj = self.tmp / "proj_unicode"
        src = self._write_two_module_fixture(proj)
        out_dir = proj / "dir with spaces café"
        out_dir.mkdir(parents=True, exist_ok=True)
        exe = out_dir / ("app.exe" if sys.platform == "win32" else "app")
        cache = proj / "cache"
        iso_tmp = proj / "tmp"
        iso_tmp.mkdir(parents=True, exist_ok=True)
        rec_file = proj / "direct.record"

        env = {
            "TMP": str(iso_tmp),
            "TEMP": str(iso_tmp),
            "TMPDIR": str(iso_tmp),
            "AGNI_INTERNAL_BUILD_RECORD": str(rec_file),
        }
        direct = self._run_agni_env(proj, ["build", str(src), "-o", str(exe), "--cache-root", str(cache)], env)
        self.assertEqual(direct.returncode, 0, direct.stdout + direct.stderr)
        raw = rec_file.read_text(encoding="utf-8")
        self.assertTrue(raw.startswith("agni-build-record-2\n"), raw)
        self.assertTrue(raw.endswith("\n"), raw)
        lines = raw[:-1].split("\n")
        self.assertEqual(lines[0], "agni-build-record-2")
        output_line = next(ln for ln in lines[1:] if ln.startswith("output\t"))
        decoded_output = _decode_v2_record_field(output_line.split("\t", 1)[1])
        self.assertEqual(Path(decoded_output).resolve(), exe.resolve())
        for ln in lines[1:]:
            for field in ln.split("\t")[1:]:
                _decode_v2_record_field(field)

        verify_res = self._run_agni_env(
            proj,
            ["build", str(src), "-o", str(exe), "--cache-root", str(cache), "--verify-incremental"],
            {"TMP": str(iso_tmp), "TEMP": str(iso_tmp), "TMPDIR": str(iso_tmp)},
        )
        self.assertEqual(verify_res.returncode, 0, verify_res.stdout + verify_res.stderr)
        self.assertIn("matches a clean build", verify_res.stderr)
        self.assertEqual(list(iso_tmp.iterdir()), [])

        # Confirm truncated escapes and raw delimiters are rejected by the v2 contract.
        for bad_encoded in ("trailing\\", "short\\x", "short\\x4", "bad\\q", "raw|pipe", "raw\ttab"):
            with self.assertRaises(ValueError, msg=bad_encoded):
                _decode_v2_record_field(bad_encoded)


if __name__ == "__main__":
    unittest.main(verbosity=2)

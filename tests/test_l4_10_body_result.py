"""L4.10 Part 1: BodyResult & deterministic parallel body-check harness tests.

Compiles a C++ probe against `src/body_result.hpp` + `crux_frontend` / `crux_codegen` /
`crux_blake3` and verifies:
  1. `plan_body_tasks` deterministic `(unit_index, is_synthesized, decl_index)` scheduling,
     hydration/poisoned/skipped filtering, and non-overlapping local symbol intervals.
  2. `BodyResult::alloc_symbol` budget enforcement without corrupting adjacent tasks.
  3. Byte-identical merged diagnostics, warnings, sequence numbers, canonical instance
     deduplication, closure/async_poll/body-check tables, L4.2 effects, and local loan
     summaries between `explicit_jobs = 1` and `explicit_jobs = 8` even under reverse/jittered
     worker timings.
  4. `Stop` containment per task and `AGNI_PARALLEL_BODIES=off` kill switch.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD_DIR = Path(os.environ.get("CRUX_BUILD_DIR", REPO / "build-release"))
EXE = ".exe" if os.name == "nt" else ""
AGNIC_EXE = Path(os.environ.get("AGNIC_BIN", BUILD_DIR / f"agnic{EXE}"))

PROBE_CPP = r'''
#include "body_result.hpp"

#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace crux;

namespace {

void require(bool cond, const std::string& msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
        std::exit(1);
    }
}

struct BuiltFixture {
    std::vector<std::unique_ptr<Source>> sources;
    Program program;
};

BuiltFixture make_program() {
    BuiltFixture fix;
    for (size_t ui = 0; ui < 4; ++ui) {
        auto src = std::make_unique<Source>(Source{
            "unit_" + std::to_string(ui) + ".agni",
            "module u" + std::to_string(ui) + ";\nfn dummy() {}\n",
            {},
        });
        src->validate();
        auto unit = std::make_unique<Unit>();
        unit->storage = std::move(src);
        unit->source = unit->storage.get();
        unit->module.name = "u" + std::to_string(ui);
        if (ui == 1) {
            unit->snapshot_hydrated = true; // must be skipped by plan_body_tasks
        }
        for (size_t fi = 0; fi < 5; ++fi) {
            Function fn;
            fn.name = "fn_" + std::to_string(ui) + "_" + std::to_string(fi);
            fn.link_name = unit->module.name + "::" + fn.name;
            if (ui == 0 && fi == 1) {
                fn.summary_skipped = true;
            }
            if (ui == 2 && fi == 3) {
                fn.poisoned = true;
            }
            unit->module.functions.push_back(std::move(fn));
        }
        auto sm = std::make_unique<Function>();
        sm->name = "synth_" + std::to_string(ui);
        sm->link_name = unit->module.name + "::" + sm->name;
        unit->module.synthesized_methods.push_back(std::move(sm));
        fix.program.units.push_back(std::move(unit));
    }
    return fix;
}

std::string snapshot_state(const Program& p, const BodyMergeStats& stats,
                           const std::vector<std::pair<size_t, std::string>>& instances,
                           const std::vector<std::string>& effects) {
    std::string out;
    out += "stats=" + std::to_string(stats.tasks_merged) + "," +
           std::to_string(stats.stopped_count) + "," +
           std::to_string(stats.diagnostics_merged) + "," +
           std::to_string(stats.warnings_merged) + "," +
           std::to_string(stats.unique_instances_committed) + "," +
           std::to_string(stats.duplicate_instances_deduped) + "," +
           std::to_string(stats.closures_committed) + "," +
           std::to_string(stats.async_polls_committed) + "," +
           std::to_string(stats.effects_merged) + "," +
           std::to_string(stats.telemetry.bodies_checked) + "," +
           std::to_string(stats.telemetry.borrow_runs) + "," +
           std::to_string(stats.telemetry.borrow_work) + "\n";

    for (size_t ui = 0; ui < p.units.size(); ++ui) {
        const auto& u = *p.units[ui];
        for (const auto& d : u.source->diagnostics) {
            out += "D|" + std::to_string(ui) + "|" + std::to_string(d.sequence) + "|" + d.code +
                   "|" + d.message + "\n";
        }
        for (const auto& w : u.source->warnings) {
            out += "W|" + std::to_string(ui) + "|" + std::to_string(w.sequence) + "|" + w.code +
                   "|" + w.message + "\n";
        }
        for (size_t fi = 0; fi < u.module.functions.size(); ++fi) {
            const auto& f = u.module.functions[fi];
            if (!f.replaces_parameters.empty()) {
                out += "L|" + std::to_string(ui) + "|" + std::to_string(fi) + "|";
                for (bool b : f.replaces_parameters) {
                    out.push_back(b ? '1' : '0');
                }
                out += "\n";
            }
        }
    }
    for (const auto& [owner_u, key] : instances) {
        out += "I|" + std::to_string(owner_u) + "|" + key + "\n";
    }
    for (const auto& e : effects) {
        out += "E|" + e + "\n";
    }
    out += "C=" + std::to_string(p.closure_environments.size()) +
           ",P=" + std::to_string(p.async_polls.size()) + "\n";
    if (p.non_root_body_checks) {
        out += "NB=" + std::to_string(p.non_root_body_checks->const_for_reqs.size()) + "," +
               std::to_string(p.non_root_body_checks->generic_edges.size()) + "," +
               std::to_string(p.non_root_body_checks->static_assert_reqs.size()) + "\n";
    }
    return out;
}

void run_parity_check(size_t jobs, std::string& out_serialized) {
    BuiltFixture fix = make_program();
    // Pre-existing diagnostic at sequence 10 to check monotonic continuation across merge.
    fix.program.units[0]->source->diagnostics.push_back(
        Diagnostic{"E0001", "preexisting", Span{0, 1}, std::nullopt, {}, 10});

    // A diagnostic can stop the serial prefix before any unit is ready for workers.
    require(plan_body_tasks(fix.program, {}, 1000, 64, true).empty(),
            "an empty active batch must not schedule uninitialized units");

    // Reverse unit order deliberately passed in to verify plan_body_tasks normalizes it.
    std::vector<BodyTaskKey> keys = plan_body_tasks(fix.program, {3, 2, 1, 0}, 1000, 64, true);

    require(!keys.empty(), "expected planned body tasks");
    for (size_t i = 0; i < keys.size(); ++i) {
        require(keys[i].unit_index != 1, "snapshot_hydrated unit must be excluded");
        if (i > 0) {
            require(keys[i - 1] < keys[i], "plan_body_tasks keys must be strictly ordered");
            require(static_cast<int64_t>(keys[i - 1].base_symbol) + keys[i - 1].symbol_stride <=
                        keys[i].base_symbol,
                    "symbol intervals overlap");
        }
    }

    std::vector<std::pair<size_t, std::string>> committed_instances;
    std::vector<std::string> merged_effects;
    std::vector<BodyResult> raw_results;

    BodyMergeStats stats = run_parallel_body_checks(
        fix.program, keys, jobs,
        [&](BodyResult& br) {
            // Reversed sleep jitter so later tasks often finish earlier under parallel pool.
            const size_t delay_ms = (keys.size() - (br.key.unit_index * 3 + br.key.decl_index)) % 5;
            if (jobs > 1 && delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            }
            const int32_t s0 = br.alloc_symbol();
            const int32_t s1 = br.alloc_symbol();
            require(s0 == br.key.base_symbol && s1 == br.key.base_symbol + 1,
                    "unexpected local symbol assignment");
            require(!br.symbol_budget_exhausted, "symbol budget should not exhaust on 2 allocs");

            br.telemetry.bodies_checked = 1;
            br.telemetry.borrow_runs = 1;
            br.telemetry.borrow_work = 10 + br.key.unit_index + br.key.decl_index;

            br.record_diagnostic(Diagnostic{
                "E0301",
                "diag_" + std::to_string(br.key.unit_index) + "_" +
                    std::to_string(br.key.decl_index) + "_" +
                    (br.key.is_synthesized ? "s" : "f"),
                Span{0, 1},
            });
            if (br.key.decl_index % 2 == 0) {
                br.record_warning(Diagnostic{"W0001", "warn", Span{0, 1}});
            }

            // Intentional canonical instance collision across workers (dedup winner = earliest task).
            DeferredInstanceRequest req;
            req.kind = DeferredInstanceRequest::Kind::ResultShape;
            req.canonical_key = "Res<shared_" + std::to_string((br.key.unit_index + br.key.decl_index) % 3) + ">";
            br.record_instance(std::move(req));

            auto env = std::make_unique<Structure>();
            env->name = "Closure_" + std::to_string(br.key.unit_index) + "_" +
                        std::to_string(br.key.decl_index);
            br.closure_environments.push_back(std::move(env));

            BodyLocalLoans loans;
            loans.replaces_parameters = {(br.key.decl_index % 2) == 0, false};
            loans.borrow_work = br.telemetry.borrow_work;
            br.loans = std::move(loans);

            br.record_effect(RecordedEffect{
                SummaryEffect::Tuple,
                "u" + std::to_string(br.key.unit_index),
                "m" + std::to_string(br.key.decl_index),
                {"a"},
            });

            if (!br.key.is_synthesized && br.key.unit_index == 2 && br.key.decl_index == 2) {
                throw Stop{};
            }
        },
        &raw_results,
        [&](const BodyResult& br, const DeferredInstanceRequest& req) {
            committed_instances.emplace_back(br.key.unit_index, req.canonical_key);
        },
        [&](const BodyResult& br) {
            for (const auto& fx : br.effects) {
                merged_effects.push_back(fx.primary + ":" + fx.member);
            }
        });

    require(raw_results.size() == keys.size(), "missing results");
    require(stats.stopped_count == 1, "expected exactly 1 stopped task");
    require(stats.unique_instances_committed == 3, "expected 3 unique canonical instances");
    require(stats.duplicate_instances_deduped == keys.size() - 3, "expected remaining deduped");
    out_serialized = snapshot_state(fix.program, stats, committed_instances, merged_effects);
}

} // namespace

int main() {
    // 1. Test symbol budget exhaustion + INT32_MAX & negative boundary safety cleanly.
    {
        BodyResult r;
        r.reset_for(BodyTaskKey{0, 0, false, 500, 2});
        require(r.alloc_symbol() == 500, "first alloc mismatch");
        require(r.alloc_symbol() == 501, "second alloc mismatch");
        require(!r.symbol_budget_exhausted, "premature overflow");
        require(r.alloc_symbol() == -1, "overflow did not clamp");
        require(r.symbol_budget_exhausted, "overflow flag not set");

        BodyResult hi;
        hi.reset_for(BodyTaskKey{0, 0, false, INT32_MAX - 1, 1000});
        require(hi.alloc_symbol() == INT32_MAX - 1, "INT32_MAX-1 alloc failed");
        require(!hi.symbol_budget_exhausted, "premature overflow near INT32_MAX");
        require(hi.alloc_symbol() == -1, "INT32_MAX cap did not stop safely");
        require(hi.symbol_budget_exhausted, "INT32_MAX overflow flag not set");

        BodyResult neg;
        neg.reset_for(BodyTaskKey{0, 0, false, -5, 10});
        require(neg.alloc_symbol() == -1 && neg.symbol_budget_exhausted, "negative base must fail");
    }

    // 1b. Dynamic stride shrink under tight INT32_MAX headroom & negative base rejection.
    {
        BuiltFixture tight_fix = make_program();
        const auto shrunk = plan_body_tasks(tight_fix.program, {0}, INT32_MAX - 10, 64, false);
        require(shrunk.size() == 4, "tight range must not silently drop tasks");
        require(shrunk[0].symbol_stride == 2, "expected dynamically shrunk stride=2");
        bool bad_arg = false;
        try {
            (void)plan_body_tasks(tight_fix.program, {0}, -1, 64, false);
        } catch (const std::invalid_argument&) {
            bad_arg = true;
        }
        require(bad_arg, "negative initial_base_symbol must throw invalid_argument");
    }

    // 2. Test deterministic parity across jobs=1 and jobs=8 under reverse sleep jitter.
    std::string serial_out, parallel_out;
    run_parity_check(1, serial_out);
    run_parity_check(8, parallel_out);
    require(serial_out == parallel_out,
            "jobs=1 vs jobs=8 output diverged:\nSERIAL:\n" + serial_out + "\nPARALLEL:\n" +
                parallel_out);

    // 3. Verify kill switch AGNI_PARALLEL_BODIES=off.
#ifdef _WIN32
    _putenv_s("AGNI_PARALLEL_BODIES", "off");
#else
    ::setenv("AGNI_PARALLEL_BODIES", "off", 1);
#endif
    require(!parallel_bodies_enabled(), "kill switch did not disable parallel bodies");
    require(body_check_workers(16, 8) == 1, "kill switch did not clamp workers to 1");
#ifdef _WIN32
    _putenv_s("AGNI_PARALLEL_BODIES", "");
#else
    ::unsetenv("AGNI_PARALLEL_BODIES");
#endif

    // 4. Verify non-Stop exception rethrows deterministically.
    BuiltFixture err_fix = make_program();
    std::vector<BodyTaskKey> err_keys = plan_body_tasks(err_fix.program, {0}, 100, 16, false);
    bool caught_runtime = false;
    try {
        (void)run_parallel_body_checks(err_fix.program, err_keys, 4, [](BodyResult& br) {
            if (br.key.decl_index == 2) {
                throw std::runtime_error("boom_l4_10");
            }
        });
    } catch (const std::runtime_error& e) {
        caught_runtime = std::string(e.what()) == "boom_l4_10";
    }
    require(caught_runtime, "non-Stop worker exception was not rethrown");

    std::printf("ok l4_10_body_result (tasks=%zu, jobs=1_eq_8, symbol_bounds, kill_switch, rethrow)\n",
                err_keys.size());
    return 0;
}
'''


def find_vcvars64() -> str | None:
    for cand in (
        r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
    ):
        if Path(cand).is_file():
            return cand
    return None


def compile_and_run_probe(work: Path) -> str:
    ninja_text = (BUILD_DIR / "build.ninja").read_text(encoding="utf-8", errors="replace")
    cache_text = (BUILD_DIR / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")

    cxx_m = re.search(r"^CMAKE_CXX_COMPILER:STRING=(.+)$", cache_text, re.MULTILINE)
    cxx = cxx_m.group(1).strip() if cxx_m else ("clang++" if os.name != "nt" else "clang++.exe")

    m_obj = re.search(
        r"build CMakeFiles/crux-hash-tests\.dir/tests/hash\.cpp\.o(?:bj)?:[^\n]*\n((?:  [^\n]*\n)+)",
        ninja_text,
    )
    assert m_obj, "could not locate crux-hash-tests compile flags in build.ninja"
    block = m_obj.group(1)
    flags = re.search(r"^\s+FLAGS\s*=\s*(.+)$", block, re.MULTILINE).group(1).strip()
    includes = re.search(r"^\s+INCLUDES\s*=\s*(.+)$", block, re.MULTILINE).group(1).strip()

    m_link = re.search(
        r"build crux-hash-tests(?:\.exe)?:[^\n]*\n((?:  [^\n]*\n)+)",
        ninja_text,
    )
    assert m_link, "could not locate crux-hash-tests link libraries in build.ninja"
    lblock = m_link.group(1)
    link_flags = re.search(r"^\s+LINK_FLAGS\s*=\s*(.+)$", lblock, re.MULTILINE)
    link_libs = re.search(r"^\s+LINK_LIBRARIES\s*=\s*(.+)$", lblock, re.MULTILINE).group(1).strip()

    probe_cpp = work / "body_result_probe.cpp"
    probe_exe = work / f"body_result_probe{EXE}"
    probe_cpp.write_text(PROBE_CPP, encoding="utf-8")

    cmd = (
        f'"{cxx}" {flags} {includes} "{probe_cpp}" -o "{probe_exe}" '
        f'{link_flags.group(1).strip() if link_flags else ""} {link_libs}'
    )
    if os.name == "nt":
        vcvars = find_vcvars64()
        if vcvars:
            cmd = f'cmd /c "call "{vcvars}" >nul 2>&1 && {cmd}"'
    res = subprocess.run(cmd, cwd=str(BUILD_DIR), shell=True, capture_output=True, text=True, timeout=120)
    if res.returncode != 0:
        raise AssertionError(
            f"failed compiling probe ({res.returncode}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )

    run_res = subprocess.run([str(probe_exe)], capture_output=True, text=True, timeout=60)
    if run_res.returncode != 0:
        raise AssertionError(
            f"body_result_probe failed ({run_res.returncode}):\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}"
        )
    return run_res.stdout


class L410BodyResultTests(unittest.TestCase):
    def test_body_result_parallel_determinism_symbol_budget_and_kill_switch(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_10_br-") as tmp:
            out = compile_and_run_probe(Path(tmp))
            self.assertIn("ok l4_10_body_result", out)

    def _run_agnic(
        self,
        args: list[str | Path],
        *,
        env_overrides: dict[str, str] | None = None,
        expected: int | None = 0,
    ) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env.pop("AGNI_PARALLEL_BODIES", None)
        env.pop("CRUX_PARALLEL_BODIES", None)
        if env_overrides:
            env.update(env_overrides)
        res = subprocess.run(
            [str(AGNIC_EXE), *(str(a) for a in args)],
            capture_output=True,
            text=True,
            env=env,
            timeout=120,
        )
        if expected is not None and res.returncode != expected:
            raise AssertionError(
                f"agnic {' '.join(str(a) for a in args)} exited {res.returncode} "
                f"(expected {expected}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
            )
        return res

    def test_end_to_end_parallel_vs_serial_parity(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_10_e2e-") as tmp:
            root = Path(tmp)
            proj = root / "proj"
            proj.mkdir(parents=True)
            (proj / "shared.agni").write_text(
                "module shared;\n"
                "pub struct Err { pub code: i32; }\n"
                "pub struct Box<T: Copy> impl Copy { pub v: T; }\n"
                "pub enum Mode impl Copy { idle, scaled { pub factor: i32 } }\n"
                "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                "pub fn check_pos(x: i32): i32 fails Err {\n"
                "    if (x < 0) { return err(Err { code: 1 }); }\n"
                "    return ok(x + 3);\n"
                "}\n"
                "pub fn score_mode(m: Mode): i32 {\n"
                "    return match m {\n"
                "        .idle => 1,\n"
                "        .scaled { factor } => factor + 2,\n"
                "    };\n"
                "}\n",
                encoding="utf-8",
            )
            (proj / "mod_a.agni").write_text(
                "module mod_a;\n"
                "import shared;\n"
                "pub fn a1(x: i32): i32 {\n"
                "    let b = shared::wrap<i32>(x);\n"
                "    let pair = (b.v, x + 4);\n"
                "    let r = match shared::check_pos(pair.0) { ok(v) => v, err(_) => 0, };\n"
                "    return r + pair.1 + shared::score_mode(shared::Mode.scaled { factor: x });\n"
                "}\n"
                "pub fn a2(x: i32): i32 {\n"
                "    let f = fn(z: i32): i32 => z + x;\n"
                "    return f(7) + shared::score_mode(shared::Mode.idle);\n"
                "}\n",
                encoding="utf-8",
            )
            (proj / "mod_b.agni").write_text(
                "module mod_b;\n"
                "import shared;\n"
                "import mod_a;\n"
                "pub fn b1(x: i32): i32 { return mod_a::a1(x) + mod_a::a2(x); }\n"
                "pub fn b2(x: i32): i32 {\n"
                "    let m = if (x % 2 == 0) { shared::Mode.idle } else { shared::Mode.scaled { factor: x } };\n"
                "    return shared::score_mode(m) + shared::wrap<i32>(x).v;\n"
                "}\n",
                encoding="utf-8",
            )
            main_cx = proj / "main.agni"
            main_cx.write_text(
                "module app;\n"
                "import mod_a;\n"
                "import mod_b;\n"
                "fn main(): i32 {\n"
                "    let v = (mod_b::b1(5) + mod_b::b2(6) + mod_a::a1(3)) % 97;\n"
                "    return v;\n"
                "}\n",
                encoding="utf-8",
            )

            t_off = root / "t_off.json"
            res_off = self._run_agnic(
                ["check", main_cx, "--format", "json", "--timings", t_off, "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
            )
            c_off = json.loads(t_off.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c_off["parallel_body_workers"], 1, c_off)
            self.assertEqual(c_off["parallel_body_tasks"], 0, c_off)

            t_j4 = root / "t_j4.json"
            res_j4 = self._run_agnic(
                ["check", main_cx, "--format", "json", "--timings", t_j4, "-j", "4"],
            )
            c_j4 = json.loads(t_j4.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c_j4["parallel_body_workers"], 2, c_j4)
            self.assertGreater(c_j4["parallel_body_tasks"], 0, c_j4)

            t_j8 = root / "t_j8.json"
            res_j8 = self._run_agnic(
                ["check", main_cx, "--format", "json", "--timings", t_j8, "-j", "8"],
            )
            c_j8 = json.loads(t_j8.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c_j8["parallel_body_workers"], 2, c_j8)
            self.assertEqual(c_j4["parallel_body_tasks"], c_j8["parallel_body_tasks"])
            self.assertEqual(res_off.stdout, res_j4.stdout)
            self.assertEqual(res_off.stdout, res_j8.stdout)

            ir_off = root / "out_off.ll"
            ir_j1 = root / "out_j1.ll"
            ir_j4 = root / "out_j4.ll"
            ir_j8 = root / "out_j8.ll"
            self._run_agnic(
                ["build", main_cx, "--emit-llvm", "-o", ir_off, "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
            )
            self._run_agnic(["build", main_cx, "--emit-llvm", "-o", ir_j1, "-j", "1"])
            self._run_agnic(["build", main_cx, "--emit-llvm", "-o", ir_j4, "-j", "4"])
            self._run_agnic(["build", main_cx, "--emit-llvm", "-o", ir_j8, "-j", "8"])
            base_ir = ir_off.read_bytes()
            self.assertEqual(base_ir, ir_j1.read_bytes())
            self.assertEqual(base_ir, ir_j4.read_bytes())
            self.assertEqual(base_ir, ir_j8.read_bytes())

            exe_off = root / f"app_off{EXE}"
            exe_j8 = root / f"app_j8{EXE}"
            self._run_agnic(
                ["build", main_cx, "-o", exe_off, "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
            )
            self._run_agnic(["build", main_cx, "-o", exe_j8, "-j", "8"])
            run_off = subprocess.run([str(exe_off)], capture_output=True, text=True, timeout=30)
            run_j8 = subprocess.run([str(exe_j8)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run_off.returncode, run_j8.returncode)
            self.assertEqual(run_off.stdout, run_j8.stdout)
            self.assertNotEqual(run_j8.returncode, 0)

    def test_parallel_error_diagnostic_ordering_parity(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_10_errs-") as tmp:
            root = Path(tmp)
            proj = root / "err_proj"
            proj.mkdir(parents=True)
            (proj / "u1.agni").write_text(
                "module u1;\n"
                "pub fn u1_a(): i32 { return \"bad_a\"; }\n"
                "pub fn u1_b(): i32 { let unused_1 = 10; return 1; }\n"
                "pub fn u1_c(): i32 { return \"bad_c\"; }\n",
                encoding="utf-8",
            )
            (proj / "u2.agni").write_text(
                "module u2;\n"
                "import u1;\n"
                "pub fn u2_a(): i32 { return \"bad_u2_a\"; }\n"
                "pub fn u2_b(): i32 { return u1::u1_b() + true; }\n",
                encoding="utf-8",
            )
            main_cx = proj / "main.agni"
            main_cx.write_text(
                "module app;\n"
                "import u1;\n"
                "import u2;\n"
                "fn helper(): i32 { return \"bad_helper\"; }\n"
                "fn main(): i32 { return helper() + u1::u1_a() + u2::u2_a(); }\n",
                encoding="utf-8",
            )

            serial_out = self._run_agnic(
                ["check", main_cx, "--format", "json", "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
                expected=1,
            ).stdout
            j1_out = self._run_agnic(
                ["check", main_cx, "--format", "json", "-j", "1"],
                expected=1,
            ).stdout
            self.assertEqual(serial_out, j1_out)

            parsed = json.loads(serial_out)
            self.assertGreaterEqual(len(parsed["diagnostics"]), 4, parsed)

            for jobs in ("4", "8"):
                par_out = self._run_agnic(
                    ["check", main_cx, "--format", "json", "-j", jobs],
                    expected=1,
                ).stdout
                self.assertEqual(serial_out, par_out)


if __name__ == "__main__":
    unittest.main()

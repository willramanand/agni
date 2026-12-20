#include "sema/body/dispatch.h"
#include "sema/body/merge.h"
#include "sema/body/result.h"
#include "sema/body/task_plan.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/unit.h"
#include "source/source_file.h"
#include "source/span.h"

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
      unit->snapshot_hydrated = true;  // must be skipped by plan_body_tasks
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

std::string snapshot_state(
    const Program& p, const BodyMergeStats& stats,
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
      out += "D|" + std::to_string(ui) + "|" + std::to_string(d.sequence) +
             "|" + d.code + "|" + d.message + "\n";
    }
    for (const auto& w : u.source->warnings) {
      out += "W|" + std::to_string(ui) + "|" + std::to_string(w.sequence) +
             "|" + w.code + "|" + w.message + "\n";
    }
    for (size_t fi = 0; fi < u.module.functions.size(); ++fi) {
      const auto& f = u.module.functions[fi];
      if (!f.replaces_parameters.empty()) {
        out += "L|" + std::to_string(ui) + "|" + std::to_string(fi) + "|";
        for (bool b : f.replaces_parameters) {
          out.push_back(b ? '1' : '0');
        }
        out += '\n';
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
    out +=
        "NB=" + std::to_string(p.non_root_body_checks->const_for_reqs.size()) +
        "," + std::to_string(p.non_root_body_checks->generic_edges.size()) +
        "," +
        std::to_string(p.non_root_body_checks->static_assert_reqs.size()) +
        "\n";
  }
  return out;
}

void run_parity_check(size_t jobs, std::string& out_serialized) {
  BuiltFixture fix = make_program();
  // Pre-existing diagnostic at sequence 10 to check monotonic continuation
  // across merge.
  fix.program.units[0]->source->diagnostics.push_back(
      Diagnostic{"E0001", "preexisting", Span{0, 1}, std::nullopt, {}, 10});

  // A diagnostic can stop the serial prefix before any unit is ready for
  // workers.
  require(plan_body_tasks(fix.program, {}, 1000, 64, true).empty(),
          "an empty active batch must not schedule uninitialized units");

  // Reverse unit order deliberately passed in to verify plan_body_tasks
  // normalizes it.
  std::vector<BodyTaskKey> keys =
      plan_body_tasks(fix.program, {3, 2, 1, 0}, 1000, 64, true);

  require(!keys.empty(), "expected planned body tasks");
  for (size_t i = 0; i < keys.size(); ++i) {
    require(keys[i].unit_index != 1, "snapshot_hydrated unit must be excluded");
    if (i > 0) {
      require(keys[i - 1] < keys[i],
              "plan_body_tasks keys must be strictly ordered");
      require(static_cast<int64_t>(keys[i - 1].base_symbol) +
                      keys[i - 1].symbol_stride <=
                  keys[i].base_symbol,
              "symbol intervals overlap");
    }
  }

  std::vector<std::pair<size_t, std::string>> committed_instances;
  std::vector<std::string> merged_effects;
  std::vector<BodyResult> raw_results;

  BodyMergeStats stats = run_parallel_body_checks(
      fix.program, keys, ReadBodyWorkerPolicy(jobs),
      [&](BodyResult& br) {
        // Reversed sleep jitter so later tasks often finish earlier under
        // parallel pool.
        const size_t delay_ms =
            (keys.size() - (br.key.unit_index * 3 + br.key.decl_index)) % 5;
        if (jobs > 1 && delay_ms > 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
        const int32_t s0 = br.alloc_symbol();
        const int32_t s1 = br.alloc_symbol();
        require(s0 == br.key.base_symbol && s1 == br.key.base_symbol + 1,
                "unexpected local symbol assignment");
        require(!br.symbol_budget_exhausted,
                "symbol budget should not exhaust on 2 allocs");

        br.telemetry.bodies_checked = 1;
        br.telemetry.borrow_runs = 1;
        br.telemetry.borrow_work = 10 + br.key.unit_index + br.key.decl_index;

        br.record_diagnostic(Diagnostic{
            "E0301",
            "diag_" + std::to_string(br.key.unit_index) + "_" +
                std::to_string(br.key.decl_index) + "_" +
                (br.key.is_synthesized ? "s" : "f"),
            Span{0, 1},
            {},
        });
        if (br.key.decl_index % 2 == 0) {
          br.record_warning(Diagnostic{"W0001", "warn", Span{0, 1}, {}});
        }

        // Intentional canonical instance collision across workers (dedup winner
        // = earliest task).
        DeferredInstanceRequest req;
        req.kind = DeferredInstanceRequest::Kind::kResultShape;
        req.canonical_key =
            "Res<shared_" +
            std::to_string((br.key.unit_index + br.key.decl_index) % 3) + ">";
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
            SummaryEffect::kTuple,
            "u" + std::to_string(br.key.unit_index),
            "m" + std::to_string(br.key.decl_index),
            {"a"},
        });

        if (!br.key.is_synthesized && br.key.unit_index == 2 &&
            br.key.decl_index == 2) {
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
  require(stats.unique_instances_committed == 3,
          "expected 3 unique canonical instances");
  require(stats.duplicate_instances_deduped == keys.size() - 3,
          "expected remaining deduped");
  out_serialized =
      snapshot_state(fix.program, stats, committed_instances, merged_effects);
}

}  // namespace

static int RunProbe() {
  // 1. Test symbol budget exhaustion + INT32_MAX & negative boundary safety
  // cleanly.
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
    require(neg.alloc_symbol() == -1 && neg.symbol_budget_exhausted,
            "negative base must fail");
  }

  // 1b. Dynamic stride shrink under tight INT32_MAX headroom & negative base
  // rejection.
  {
    BuiltFixture tight_fix = make_program();
    const auto shrunk =
        plan_body_tasks(tight_fix.program, {0}, INT32_MAX - 10, 64, false);
    require(shrunk.size() == 4, "tight range must not silently drop tasks");
    require(shrunk[0].symbol_stride == 2,
            "expected dynamically shrunk stride=2");
    bool bad_arg = false;
    try {
      (void)plan_body_tasks(tight_fix.program, {0}, -1, 64, false);
    } catch (const std::invalid_argument&) {
      bad_arg = true;
    }
    require(bad_arg,
            "negative initial_base_symbol must throw invalid_argument");
  }

  // 2. Test deterministic parity across jobs=1 and jobs=8 under reverse sleep
  // jitter.
  std::string serial_out, parallel_out;
  run_parity_check(1, serial_out);
  run_parity_check(8, parallel_out);
  require(serial_out == parallel_out,
          "jobs=1 vs jobs=8 output diverged:\nSERIAL:\n" + serial_out +
              "\nPARALLEL:\n" + parallel_out);

  // 3. Verify kill switch AGNI_PARALLEL_BODIES=off.
#ifdef _WIN32
  _putenv_s("AGNI_PARALLEL_BODIES", "off");
#else
  ::setenv("AGNI_PARALLEL_BODIES", "off", 1);
#endif
  const auto disabled = ReadBodyWorkerPolicy(8);
  require(!disabled.enabled, "kill switch did not disable parallel bodies");
  require(disabled.Workers(16) == 1, "kill switch did not clamp workers to 1");
#ifdef _WIN32
  _putenv_s("AGNI_PARALLEL_BODIES", "");
#else
  ::unsetenv("AGNI_PARALLEL_BODIES");
#endif

  // 4. Verify non-Stop exception rethrows deterministically.
  const auto resumed = ReadBodyWorkerPolicy(8);
  require(
      disabled.Workers(16) == 1 && resumed.Workers(16) == 8 &&
          resumed.Workers(3) == 3 && resumed.Workers(0) == 1,
      "request worker selection changed after the environment was restored");
  BuiltFixture err_fix = make_program();
  std::vector<BodyTaskKey> err_keys =
      plan_body_tasks(err_fix.program, {0}, 100, 16, false);
  bool caught_runtime = false;
  try {
    (void)run_parallel_body_checks(err_fix.program, err_keys,
                                   ReadBodyWorkerPolicy(4), [](BodyResult& br) {
                                     if (br.key.decl_index == 2) {
                                       throw std::runtime_error("boom_l4_10");
                                     }
                                   });
  } catch (const std::runtime_error& e) {
    caught_runtime = std::string(e.what()) == "boom_l4_10";
  }
  require(caught_runtime, "non-Stop worker exception was not rethrown");

  std::printf(
      "ok l4_10_body_result (tasks=%zu, jobs=1_eq_8, symbol_bounds, "
      "kill_switch, rethrow)\n",
      err_keys.size());
  return 0;
}

int main() {
  try {
    return RunProbe();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}

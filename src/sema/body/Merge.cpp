#include "sema/body/Merge.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/Result.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

namespace {
void SortBodyResults(std::vector<BodyResult>& results) {
  std::stable_sort(
      results.begin(), results.end(),
      [](const BodyResult& a, const BodyResult& b) { return a.key < b.key; });
  for (auto& r : results) {
    std::stable_sort(r.diagnostics.begin(), r.diagnostics.end(),
                     [](const Diagnostic& a, const Diagnostic& b) {
                       return a.m_Sequence < b.m_Sequence;
                     });
    std::stable_sort(r.warnings.begin(), r.warnings.end(),
                     [](const Diagnostic& a, const Diagnostic& b) {
                       return a.m_Sequence < b.m_Sequence;
                     });
  }
}

std::string CanonicalInstanceRequestId(const DeferredInstanceRequest& req) {
  return std::to_string(static_cast<unsigned>(req.kind)) + ":" +
         req.canonical_key;
}
}  // namespace

BodyMergeStats MergeBodyResults(
    Program& program, std::vector<BodyResult>& results,
    const std::function<void(
        const BodyResult&, const DeferredInstanceRequest&)>& on_unique_instance,
    const std::function<void(const BodyResult&)>& on_unit_effects) {
  SortBodyResults(results);

  uint64_t next_diag_seq = 0;
  uint64_t next_warn_seq = 0;
  for (const auto& u : program.m_Units) {
    if (!u || !u->m_Source) {
      continue;
    }
    for (const auto& d : u->m_Source->m_Diagnostics) {
      next_diag_seq = std::max(next_diag_seq, d.m_Sequence);
    }
    for (const auto& w : u->m_Source->m_Warnings) {
      next_warn_seq = std::max(next_warn_seq, w.m_Sequence);
    }
  }

  std::unordered_set<std::string> seen_instances;
  BodyMergeStats stats{};

  for (auto& r : results) {
    ++stats.tasks_merged;
    if (r.stopped) {
      ++stats.stopped_count;
    }
    if (r.symbol_budget_exhausted) {
      ++stats.symbol_overflow_count;
    }
    stats.telemetry.bodies_checked += r.telemetry.bodies_checked;
    stats.telemetry.borrow_runs += r.telemetry.borrow_runs;
    stats.telemetry.borrow_work += r.telemetry.borrow_work;
    stats.telemetry.instances_requested += r.telemetry.instances_requested;
    stats.effects_merged += r.effects.size();

    Source* unit_source = (r.key.unit_index < program.m_Units.size() &&
                           program.m_Units[r.key.unit_index])
                              ? program.m_Units[r.key.unit_index]->m_Source
                              : nullptr;
    if (unit_source) {
      for (auto& d : r.diagnostics) {
        d.m_Sequence = ++next_diag_seq;
        unit_source->m_Diagnostics.push_back(std::move(d));
        ++stats.diagnostics_merged;
      }
      for (auto& w : r.warnings) {
        w.m_Sequence = ++next_warn_seq;
        unit_source->m_Warnings.push_back(std::move(w));
        ++stats.warnings_merged;
      }
    }

    if (r.loans && r.key.unit_index < program.m_Units.size() &&
        program.m_Units[r.key.unit_index]) {
      auto& u = *program.m_Units[r.key.unit_index];
      Function* fn = nullptr;
      if (!r.key.is_synthesized &&
          r.key.decl_index < u.m_Module.m_Functions.size()) {
        fn = &u.m_Module.m_Functions[r.key.decl_index];
      } else if (r.key.is_synthesized &&
                 r.key.decl_index < u.m_Module.m_SynthesizedMethods.size()) {
        fn = u.m_Module.m_SynthesizedMethods[r.key.decl_index].get();
      }
      if (fn) {
        fn->m_ReplacesParameters = std::move(r.loans->replaces_parameters);
        fn->m_InferredReceiverView = std::move(r.loans->inferred_receiver_view);
        fn->m_ReplacementCalls = std::move(r.loans->replacement_calls);
      }
    }

    for (const auto& req : r.instance_requests) {
      const std::string dedup_id = CanonicalInstanceRequestId(req);
      if (!seen_instances.insert(dedup_id).second) {
        ++stats.duplicate_instances_deduped;
        continue;
      }
      ++stats.unique_instances_committed;
      if (on_unique_instance) {
        on_unique_instance(r, req);
      }
    }

    for (auto& env : r.closure_environments) {
      if (env) {
        program.m_ClosureEnvironments.push_back(std::move(env));
        ++stats.closures_committed;
      }
    }
    for (auto& poll : r.async_polls) {
      if (poll) {
        program.m_AsyncPolls.push_back(std::move(poll));
        ++stats.async_polls_committed;
      }
    }

    if (!r.const_for_reqs.empty() || !r.generic_edges.empty() ||
        !r.static_assert_reqs.empty()) {
      if (!program.m_NonRootBodyChecks) {
        program.m_NonRootBodyChecks = std::make_shared<ProgramBodyChecks>();
      }
      auto& dst = *program.m_NonRootBodyChecks;
      for (auto& req : r.const_for_reqs) {
        dst.m_ConstForReqs.push_back(std::move(req));
      }
      for (auto& edge : r.generic_edges) {
        dst.m_GenericEdges.push_back(std::move(edge));
      }
      for (auto& req : r.static_assert_reqs) {
        dst.m_StaticAssertReqs.push_back(std::move(req));
      }
    }

    if (on_unit_effects && (!r.effects.empty() || !r.surface_deps.empty())) {
      on_unit_effects(r);
    }
  }

  return stats;
}

}  // namespace Agni

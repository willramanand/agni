#include "cache/stdlib_summaries.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/digest_bytes.h"
#include "cache/summary.h"
#include "cache/summary_limits.h"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/cross_unit.h"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "source/Span.hpp"

namespace Agni {

using cache_internal::DigestBytes;
SummaryFile CollectStdSummaries(const Program& program, const Partition& cgus,
                                const std::vector<std::string>& inputs,
                                const SummaryCopies* copies) {
  SummaryFile file;
  const auto* summaries = program.body_summaries;
  if (!summaries || summaries->std_context.empty() ||
      inputs.size() != program.units.size() ||
      summaries->std_predict.size() != program.units.size()) {
    return file;
  }
  std::unordered_set<std::string> seen_predict, seen_source;
  for (size_t index = 0; index < program.units.size(); ++index) {
    const auto& unit_ptr = program.units[index];
    if (!unit_ptr->shipped_std || unit_ptr->snapshot_hydrated ||
        summaries->tainted[index] || inputs[index].size() != k_HashSize) {
      continue;
    }
    const Digest pred = summaries->std_predict[index];
    if (!seen_predict.insert(DigestBytes(pred)).second) {
      continue;
    }
    UnitSummary unit;
    unit.predict = pred;
    std::copy(inputs[index].begin(), inputs[index].end(), unit.input.begin());
    unit.source = summaries->StdSourceKey(*unit_ptr->source);
    if (!seen_source.insert(DigestBytes(unit.source)).second) {
      continue;
    }
    const auto& functions = unit_ptr->module.functions;
    if (functions.size() > kSummaryFunctionLimit ||
        file.units.size() >= kStdCacheMaxSummaryUnits) {
      continue;
    }
    bool fits = true;
    for (size_t i = 0; i < functions.size(); ++i) {
      const auto& f = functions[i];
      if (!SummaryPlainFunction(f)) {
        continue;
      }
      if ((copies && copies->Has(&f)) ||
          (cgus.cross_unit_inline && CopiedFrom(cgus, f))) {
        continue;
      }
      if (f.parameters.size() > kSummaryParameterLimit ||
          f.link_name.size() > kSummaryNameLimit ||
          f.link_name.find('\n') != std::string::npos) {
        fits = false;
        break;
      }
      SummaryFunction function;
      function.index = static_cast<uint32_t>(i);
      function.name = f.link_name;
      if (std::find(f.replaces_parameters.begin(), f.replaces_parameters.end(),
                    true) != f.replaces_parameters.end()) {
        function.replaces = f.replaces_parameters;
      }
      Span body{};
      if (f.lazy_body.m_End != 0) {
        body = f.lazy_body;
      } else if (f.body_portable && f.body) {
        body = f.body->span;
      }
      if (body.m_Start < body.m_End && body.m_End <= kSummaryOffsetLimit) {
        function.body_start = static_cast<uint32_t>(body.m_Start);
        function.body_end = static_cast<uint32_t>(body.m_End);
      }
      unit.functions.push_back(std::move(function));
    }
    if (copies && index < copies->deps.size()) {
      for (const size_t dep : copies->deps[index]) {
        if (dep != index && dep < program.units.size() &&
            program.units[dep]->shipped_std &&
            dep < summaries->std_predict.size()) {
          unit.deps.push_back(summaries->std_predict[dep]);
        }
      }
      std::sort(unit.deps.begin(), unit.deps.end());
      unit.deps.erase(std::unique(unit.deps.begin(), unit.deps.end()),
                      unit.deps.end());
    }
    if (index < summaries->recorded.size()) {
      const auto& fx = summaries->recorded[index];
      if (fx.size() > kSummaryEffectLimit ||
          !std::all_of(fx.begin(), fx.end(), ValidateRecordedEffect)) {
        fits = false;
      } else {
        unit.effects = fx;
      }
    }
    if (fits) {
      file.units.push_back(std::move(unit));
    }
  }
  return file;
}

SummaryReachMap CollectStdSummaryReach(const Program& program,
                                       const BodySummaries& summaries,
                                       const SummaryReachMap* previous_local,
                                       const SummaryReachMap* previous_std) {
  SummaryReachMap out;
  if (summaries.std_context.empty() ||
      summaries.std_predict.size() != program.units.size()) {
    return out;
  }
  for (size_t index = 0; index < program.units.size(); ++index) {
    if (!program.units[index]->shipped_std ||
        program.units[index]->snapshot_hydrated || summaries.tainted[index]) {
      continue;
    }
    const std::string std_pbytes = DigestBytes(summaries.std_predict[index]);
    const std::string local_pbytes = index < summaries.predict.size()
                                         ? DigestBytes(summaries.predict[index])
                                         : std::string();
    const std::unordered_map<std::string, SummaryFunctionReach>*
        prev_local_unit = nullptr;
    if (previous_local && !local_pbytes.empty()) {
      if (const auto it = previous_local->units.find(local_pbytes);
          it != previous_local->units.end()) {
        prev_local_unit = &it->second;
      }
    }
    const std::unordered_map<std::string, SummaryFunctionReach>* prev_std_unit =
        nullptr;
    if (previous_std) {
      if (const auto it = previous_std->units.find(std_pbytes);
          it != previous_std->units.end()) {
        prev_std_unit = &it->second;
      }
    }
    std::unordered_map<std::string, SummaryFunctionReach> unit_entries;
    bool ok = true;
    for (const auto& f : program.units[index]->module.functions) {
      if (!SummaryPlainFunction(f)) {
        continue;
      }
      if (f.link_name.size() > kSummaryNameLimit) {
        ok = false;
        break;
      }
      if (f.summary_skipped) {
        const SummaryFunctionReach* found = nullptr;
        if (prev_local_unit) {
          if (const auto it = prev_local_unit->find(f.link_name);
              it != prev_local_unit->end()) {
            found = &it->second;
          }
        }
        if (!found && prev_std_unit) {
          if (const auto it = prev_std_unit->find(f.link_name);
              it != prev_std_unit->end()) {
            found = &it->second;
          }
        }
        if (!found) {
          ok = false;
          break;
        }
        unit_entries.emplace(f.link_name, *found);
      } else {
        unit_entries.emplace(f.link_name, ExtractFunctionReach(program, f));
      }
    }
    if (ok) {
      out.units.emplace(std_pbytes, std::move(unit_entries));
    }
  }
  return out;
}

}  // namespace Agni

#include "cache/StdlibSummaries.hpp"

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
#include "cache/DigestBytes.hpp"
#include "cache/Summary.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "source/Span.hpp"

namespace Agni {

using cache_internal::DigestBytes;
SummaryFile CollectStdSummaries(const Program& program, const Partition& cgus,
                                const std::vector<std::string>& inputs,
                                const SummaryCopies* copies) {
  SummaryFile file;
  const auto* summaries = program.m_BodySummaries;
  if (!summaries || summaries->m_StdContext.empty() ||
      inputs.size() != program.m_Units.size() ||
      summaries->m_StdPredict.size() != program.m_Units.size()) {
    return file;
  }
  std::unordered_set<std::string> seen_predict, seen_source;
  for (size_t index = 0; index < program.m_Units.size(); ++index) {
    const auto& unit_ptr = program.m_Units[index];
    if (!unit_ptr->m_ShippedStd || unit_ptr->m_SnapshotHydrated ||
        summaries->m_Tainted[index] || inputs[index].size() != k_HashSize) {
      continue;
    }
    const Digest pred = summaries->m_StdPredict[index];
    if (!seen_predict.insert(DigestBytes(pred)).second) {
      continue;
    }
    UnitSummary unit;
    unit.m_Predict = pred;
    std::copy(inputs[index].begin(), inputs[index].end(), unit.m_Input.begin());
    unit.m_Source = summaries->StdSourceKey(*unit_ptr->m_Source);
    if (!seen_source.insert(DigestBytes(unit.m_Source)).second) {
      continue;
    }
    const auto& functions = unit_ptr->m_Module.m_Functions;
    if (functions.size() > kSummaryFunctionLimit ||
        file.m_Units.size() >= kStdCacheMaxSummaryUnits) {
      continue;
    }
    bool fits = true;
    for (size_t i = 0; i < functions.size(); ++i) {
      const auto& f = functions[i];
      if (!SummaryPlainFunction(f)) {
        continue;
      }
      if ((copies && copies->Has(&f)) ||
          (cgus.m_CrossUnitInline && CopiedFrom(cgus, f))) {
        continue;
      }
      if (f.m_Parameters.size() > kSummaryParameterLimit ||
          f.m_LinkName.size() > kSummaryNameLimit ||
          f.m_LinkName.find('\n') != std::string::npos) {
        fits = false;
        break;
      }
      SummaryFunction function;
      function.m_Index = static_cast<uint32_t>(i);
      function.m_Name = f.m_LinkName;
      if (std::find(f.m_ReplacesParameters.begin(), f.m_ReplacesParameters.end(),
                    true) != f.m_ReplacesParameters.end()) {
        function.m_Replaces = f.m_ReplacesParameters;
      }
      Span body{};
      if (f.m_LazyBody.m_End != 0) {
        body = f.m_LazyBody;
      } else if (f.m_BodyPortable && f.m_Body) {
        body = f.m_Body->m_Span;
      }
      if (body.m_Start < body.m_End && body.m_End <= kSummaryOffsetLimit) {
        function.m_BodyStart = static_cast<uint32_t>(body.m_Start);
        function.m_BodyEnd = static_cast<uint32_t>(body.m_End);
      }
      unit.m_Functions.push_back(std::move(function));
    }
    if (copies && index < copies->deps.size()) {
      for (const size_t dep : copies->deps[index]) {
        if (dep != index && dep < program.m_Units.size() &&
            program.m_Units[dep]->m_ShippedStd &&
            dep < summaries->m_StdPredict.size()) {
          unit.m_Deps.push_back(summaries->m_StdPredict[dep]);
        }
      }
      std::sort(unit.m_Deps.begin(), unit.m_Deps.end());
      unit.m_Deps.erase(std::unique(unit.m_Deps.begin(), unit.m_Deps.end()),
                      unit.m_Deps.end());
    }
    if (index < summaries->m_Recorded.size()) {
      const auto& fx = summaries->m_Recorded[index];
      if (fx.size() > k_SummaryEffectLimit ||
          !std::all_of(fx.begin(), fx.end(), ValidateRecordedEffect)) {
        fits = false;
      } else {
        unit.m_Effects = fx;
      }
    }
    if (fits) {
      file.m_Units.push_back(std::move(unit));
    }
  }
  return file;
}

SummaryReachMap CollectStdSummaryReach(const Program& program,
                                       const BodySummaries& summaries,
                                       const SummaryReachMap* previous_local,
                                       const SummaryReachMap* previous_std) {
  SummaryReachMap out;
  if (summaries.m_StdContext.empty() ||
      summaries.m_StdPredict.size() != program.m_Units.size()) {
    return out;
  }
  for (size_t index = 0; index < program.m_Units.size(); ++index) {
    if (!program.m_Units[index]->m_ShippedStd ||
        program.m_Units[index]->m_SnapshotHydrated || summaries.m_Tainted[index]) {
      continue;
    }
    const std::string std_pbytes = DigestBytes(summaries.m_StdPredict[index]);
    const std::string local_pbytes = index < summaries.m_Predict.size()
                                         ? DigestBytes(summaries.m_Predict[index])
                                         : std::string();
    const std::unordered_map<std::string, SummaryFunctionReach>*
        prev_local_unit = nullptr;
    if (previous_local && !local_pbytes.empty()) {
      if (const auto it = previous_local->m_Units.find(local_pbytes);
          it != previous_local->m_Units.end()) {
        prev_local_unit = &it->second;
      }
    }
    const std::unordered_map<std::string, SummaryFunctionReach>* prev_std_unit =
        nullptr;
    if (previous_std) {
      if (const auto it = previous_std->m_Units.find(std_pbytes);
          it != previous_std->m_Units.end()) {
        prev_std_unit = &it->second;
      }
    }
    std::unordered_map<std::string, SummaryFunctionReach> unit_entries;
    bool ok = true;
    for (const auto& f : program.m_Units[index]->m_Module.m_Functions) {
      if (!SummaryPlainFunction(f)) {
        continue;
      }
      if (f.m_LinkName.size() > kSummaryNameLimit) {
        ok = false;
        break;
      }
      if (f.m_SummarySkipped) {
        const SummaryFunctionReach* found = nullptr;
        if (prev_local_unit) {
          if (const auto it = prev_local_unit->find(f.m_LinkName);
              it != prev_local_unit->end()) {
            found = &it->second;
          }
        }
        if (!found && prev_std_unit) {
          if (const auto it = prev_std_unit->find(f.m_LinkName);
              it != prev_std_unit->end()) {
            found = &it->second;
          }
        }
        if (!found) {
          ok = false;
          break;
        }
        unit_entries.emplace(f.m_LinkName, *found);
      } else {
        unit_entries.emplace(f.m_LinkName, ExtractFunctionReach(program, f));
      }
    }
    if (ok) {
      out.m_Units.emplace(std_pbytes, std::move(unit_entries));
    }
  }
  return out;
}

}  // namespace Agni

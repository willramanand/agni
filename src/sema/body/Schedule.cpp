#include "sema/body/Schedule.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

std::vector<std::vector<size_t>> PlanBodyBatches(
    const Program& program, const std::vector<size_t>& order) {
  std::vector<std::vector<size_t>> batches;
  if (program.m_BodySummaries) {
    std::vector<uint8_t> in_order(program.m_Units.size(), 0);
    for (size_t idx : order) {
      in_order[idx] = 1;
    }
    std::vector<size_t> level(program.m_Units.size(), 0);
    size_t max_level = 0;
    for (size_t idx : order) {
      size_t lvl = 0;
      const auto& u = *program.m_Units[idx];
      for (const auto& [_, dep] : u.m_Imports) {
        if (dep != idx && dep < in_order.size() && in_order[dep]) {
          lvl = std::max(lvl, level[dep] + 1);
        }
      }
      for (const auto& [_, sym] : u.m_ImportedSymbols) {
        if (sym.m_Unit != idx && sym.m_Unit < in_order.size() &&
            in_order[sym.m_Unit]) {
          lvl = std::max(lvl, level[sym.m_Unit] + 1);
        }
      }
      level[idx] = lvl;
      max_level = std::max(max_level, lvl);
    }
    batches.resize(max_level + 1);
    for (size_t idx : order) {
      batches[level[idx]].push_back(idx);
    }
  } else {
    batches.push_back(order);
  }

  return batches;
}
void UnitPrefixCapture::Detach(Source& source, size_t diag_start,
                               size_t warn_start) {
  if (source.m_Diagnostics.size() > diag_start) {
    diagnostics_.assign(
        std::make_move_iterator(source.m_Diagnostics.begin() +
                                static_cast<std::ptrdiff_t>(diag_start)),
        std::make_move_iterator(source.m_Diagnostics.end()));
    source.m_Diagnostics.resize(diag_start);
  }
  if (source.m_Warnings.size() > warn_start) {
    warnings_.assign(
        std::make_move_iterator(source.m_Warnings.begin() +
                                static_cast<std::ptrdiff_t>(warn_start)),
        std::make_move_iterator(source.m_Warnings.end()));
    source.m_Warnings.resize(warn_start);
  }
}
void UnitPrefixCapture::Restore(Source& source) {
  for (auto& d : diagnostics_) {
    source.m_Diagnostics.push_back(std::move(d));
  }
  for (auto& w : warnings_) {
    source.m_Warnings.push_back(std::move(w));
  }
}

}  // namespace Agni

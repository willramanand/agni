#include "driver/PinningReport.hpp"

#include <cstddef>
#include <unordered_set>
#include <vector>

#include "borrow/Pinning.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
bool ReportPinning(Program& program, Source& source, PinningFailure failure) {
  struct SourceStart {
    Source* unit_source = nullptr;
    std::size_t start = 0;
  };
  std::vector<SourceStart> starts;
  starts.reserve(program.m_Units.size());
  std::unordered_set<const Source*> seen;
  seen.reserve(program.m_Units.size());
  for (const auto& unit : program.m_Units) {
    if (!unit || !unit->m_Source || !seen.insert(unit->m_Source).second) {
      continue;
    }
    starts.push_back({unit->m_Source, unit->m_Source->m_Diagnostics.size()});
  }
  const std::size_t emitted = Pinning::CheckPinning(program, source);
  bool any_new = emitted > 0;
  for (const auto& entry : starts) {
    if (!entry.unit_source || entry.unit_source == &source) {
      continue;
    }
    auto& diags = entry.unit_source->m_Diagnostics;
    if (diags.size() > entry.start) {
      any_new = true;
      source.m_Diagnostics.insert(
          source.m_Diagnostics.end(),
          diags.begin() + static_cast<std::ptrdiff_t>(entry.start),
          diags.end());
    }
  }
  return !(any_new && failure == PinningFailure::kStop);
}

}  // namespace Agni

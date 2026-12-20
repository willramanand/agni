#include "driver/pinning_report.h"

#include <cstddef>
#include <unordered_set>
#include <vector>

#include "borrow/pinning.h"
#include "diagnostics/stop.h"
#include "model/program.h"
#include "model/unit.h"
#include "source/source_file.h"

namespace crux {
void ReportPinning(Program& program, Source& source, PinningFailure failure) {
  struct SourceStart {
    Source* unit_source = nullptr;
    std::size_t start = 0;
  };
  std::vector<SourceStart> starts;
  starts.reserve(program.units.size());
  std::unordered_set<const Source*> seen;
  seen.reserve(program.units.size());
  for (const auto& unit : program.units) {
    if (!unit || !unit->source || !seen.insert(unit->source).second) {
      continue;
    }
    starts.push_back({unit->source, unit->source->diagnostics.size()});
  }
  const std::size_t emitted = pinning::check_pinning(program, source);
  bool any_new = emitted > 0;
  for (const auto& entry : starts) {
    if (!entry.unit_source || entry.unit_source == &source) {
      continue;
    }
    auto& diags = entry.unit_source->diagnostics;
    if (diags.size() > entry.start) {
      any_new = true;
      source.diagnostics.insert(
          source.diagnostics.end(),
          diags.begin() + static_cast<std::ptrdiff_t>(entry.start),
          diags.end());
    }
  }
  if (any_new && failure == PinningFailure::kStop) {
    throw Stop{};
  }
}

}  // namespace crux

#include "sema/body/wave_diagnostics.h"

#include <cstddef>
#include <iterator>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/program.h"
#include "model/unit.h"
#include "sema/body/worker_outcome.h"

namespace Agni {

namespace {
void AssignRange(std::vector<Diagnostic>& source, size_t& cursor, size_t count,
                 std::vector<Diagnostic>& slot) {
  if (count == 0 || cursor > source.size() || count > source.size() - cursor) {
    return;
  }
  const auto begin = source.begin() + static_cast<std::ptrdiff_t>(cursor);
  slot.assign(
      std::make_move_iterator(begin),
      std::make_move_iterator(begin + static_cast<std::ptrdiff_t>(count)));
  cursor += count;
}
}  // namespace

WaveDiagnostics::WaveDiagnostics(Program& program)
    : program_(program), marks_(program.units.size()) {
  for (size_t i = 0; i < program.units.size(); ++i) {
    const auto& unit = program.units[i];
    if (unit && unit->source) {
      const auto diagnostics = unit->source->diagnostics.size();
      const auto warnings = unit->source->warnings.size();
      marks_[i] = {diagnostics, warnings, diagnostics, warnings};
    }
  }
}

void WaveDiagnostics::AssignSlot(size_t unit, const WorkerOutcome& outcome,
                                 std::vector<Diagnostic>& diagnostics,
                                 std::vector<Diagnostic>& warnings) {
  if (auto* source = program_.units[unit]->source) {
    auto& mark = marks_[unit];
    AssignRange(source->diagnostics, mark.next_diagnostic, outcome.diag_count,
                diagnostics);
    AssignRange(source->warnings, mark.next_warning, outcome.warn_count,
                warnings);
  }
}

void WaveDiagnostics::RestoreSources() {
  for (size_t i = 0; i < program_.units.size(); ++i) {
    const auto& unit = program_.units[i];
    if (unit && unit->source) {
      auto& source = *unit->source;
      const auto& mark = marks_[i];
      if (source.diagnostics.size() > mark.diagnostic_start) {
        source.diagnostics.resize(mark.diagnostic_start);
      }
      if (source.warnings.size() > mark.warning_start) {
        source.warnings.resize(mark.warning_start);
      }
    }
  }
}

}  // namespace Agni

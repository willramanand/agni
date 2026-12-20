#include "sema/body/wave_diagnostics.h"

#include <cstddef>
#include <iterator>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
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
      const auto diagnostics = unit->source->m_Diagnostics.size();
      const auto warnings = unit->source->m_Warnings.size();
      marks_[i] = {diagnostics, warnings, diagnostics, warnings};
    }
  }
}

void WaveDiagnostics::AssignSlot(size_t unit, const WorkerOutcome& outcome,
                                 std::vector<Diagnostic>& diagnostics,
                                 std::vector<Diagnostic>& warnings) {
  if (auto* source = program_.units[unit]->source) {
    auto& mark = marks_[unit];
    AssignRange(source->m_Diagnostics, mark.next_diagnostic, outcome.diag_count,
                diagnostics);
    AssignRange(source->m_Warnings, mark.next_warning, outcome.warn_count,
                warnings);
  }
}

void WaveDiagnostics::RestoreSources() {
  for (size_t i = 0; i < program_.units.size(); ++i) {
    const auto& unit = program_.units[i];
    if (unit && unit->source) {
      auto& source = *unit->source;
      const auto& mark = marks_[i];
      if (source.m_Diagnostics.size() > mark.diagnostic_start) {
        source.m_Diagnostics.resize(mark.diagnostic_start);
      }
      if (source.m_Warnings.size() > mark.warning_start) {
        source.m_Warnings.resize(mark.warning_start);
      }
    }
  }
}

}  // namespace Agni

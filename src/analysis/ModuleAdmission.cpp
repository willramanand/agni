#include "analysis/ModuleAdmission.hpp"

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// Check the written declaration even when the caller has already prefixed a
// package ID. Shipped imports are resolved under std_root(). Entry files use
// shipped_std_entry().
bool RefuseStdOnly(const Unit& unit) {
  if (!unit.shipped_std && unit.module.declared_std_root.m_End != 0) {
    RecordFailure(
        *unit.source,
        Diagnostic{
            "E0116",
            "only the shipped standard library can declare modules under the "
            "reserved root 'std'; rename the first module component",
            unit.module.declared_std_root,
            unit.source->Locate(unit.module.declared_std_root)});
    return false;
  }
  if (!unit.shipped_std && !unit.module.std_only.empty()) {
    const Span span = unit.module.std_only.begin()->second;
    RecordFailure(
        *unit.source,
        Diagnostic{"E0111", "pub(std) is reserved for the shipped std; use pub",
                   span, unit.source->Locate(span)});
    return false;
  }
  return true;
}

}  // namespace Agni

#include "analysis/module_admission.h"

#include "model/module.h"
#include "model/unit.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

// Check the written declaration even when the caller has already prefixed a
// package ID. Shipped imports are resolved under std_root(). Entry files use
// shipped_std_entry().
void RefuseStdOnly(const Unit& unit) {
  if (!unit.shipped_std && unit.module.declared_std_root.end != 0) {
    unit.source->fail(
        "E0116",
        "only the shipped standard library can declare modules under the "
        "reserved root 'std'; rename the first module component",
        unit.module.declared_std_root);
  }
  if (!unit.shipped_std && !unit.module.std_only.empty()) {
    unit.source->fail("E0111",
                      "pub(std) is reserved for the shipped std; use pub",
                      unit.module.std_only.begin()->second);
  }
}

}  // namespace crux

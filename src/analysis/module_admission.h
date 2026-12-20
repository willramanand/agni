#ifndef AGNI_SRC_ANALYSIS_MODULE_ADMISSION_H_
#define AGNI_SRC_ANALYSIS_MODULE_ADMISSION_H_

namespace Agni {

struct Unit;

// Enforce shipped-only declarations for both initial loads and rechecks.
// Returns false after recording a diagnostic on `unit.source`.
[[nodiscard]] bool RefuseStdOnly(const Unit& unit);

}  // namespace Agni

#endif  // AGNI_SRC_ANALYSIS_MODULE_ADMISSION_H_

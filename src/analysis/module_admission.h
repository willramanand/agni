#ifndef AGNI_SRC_ANALYSIS_MODULE_ADMISSION_H_
#define AGNI_SRC_ANALYSIS_MODULE_ADMISSION_H_

namespace crux {

struct Unit;

// Enforce shipped-only declarations for both initial loads and rechecks.
void RefuseStdOnly(const Unit& unit);

}  // namespace crux

#endif  // AGNI_SRC_ANALYSIS_MODULE_ADMISSION_H_

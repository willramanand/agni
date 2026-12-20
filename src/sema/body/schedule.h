#ifndef AGNI_SRC_SEMA_BODY_SCHEDULE_H_
#define AGNI_SRC_SEMA_BODY_SCHEDULE_H_

#include <cstddef>
#include <vector>

#include "diagnostics/Diagnostic.hpp"

namespace Agni {

struct Program;
struct Source;

// Summaries read imported interfaces. Finish a dependency level before
// entering its consumers, preserving loader order within each level.
std::vector<std::vector<size_t>> PlanBodyBatches(
    const Program& program, const std::vector<size_t>& order);

// A unit's prefix can stop after earlier units have started work. Retain
// only its new diagnostics for ordered commit, including the stop case.
class UnitPrefixCapture {
 public:
  bool stopped = false;
  bool entered = false;

  void Detach(Source& source, size_t diag_start, size_t warn_start);
  void Restore(Source& source);

 private:
  std::vector<Diagnostic> diagnostics_;
  std::vector<Diagnostic> warnings_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_SCHEDULE_H_

#ifndef AGNI_SRC_SEMA_BODY_WAVE_DIAGNOSTICS_H_
#define AGNI_SRC_SEMA_BODY_WAVE_DIAGNOSTICS_H_

#include <cstddef>
#include <vector>

#include "diagnostics/Diagnostic.hpp"

namespace Agni {

struct Program;
struct WorkerOutcome;

// The worker pool merges diagnostics by task key. Recover the segments for
// each completed slot, then remove the merged tails before ordered commit.
// Keep restoration explicit so an exceptional join follows its original path.
class WaveDiagnostics {
 public:
  explicit WaveDiagnostics(Program& program);
  void AssignSlot(size_t unit, const WorkerOutcome& outcome,
                  std::vector<Diagnostic>& diagnostics,
                  std::vector<Diagnostic>& warnings);
  void RestoreSources();

 private:
  struct Mark {
    size_t diagnostic_start = 0;
    size_t warning_start = 0;
    size_t next_diagnostic = 0;
    size_t next_warning = 0;
  };
  Program& program_;
  std::vector<Mark> marks_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_WAVE_DIAGNOSTICS_H_

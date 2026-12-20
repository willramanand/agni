#ifndef AGNI_SRC_DIAGNOSTICS_RECOVERY_H_
#define AGNI_SRC_DIAGNOSTICS_RECOVERY_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "base/cancellation.h"
#include "diagnostics/diagnostic.h"
#include "source/source_file.h"
#include "source/source_limits.h"

namespace crux {

// Record one error in thread report order and continue. Use this only when
// the operation can still finish, e.g. registering a conformance despite a
// mismatched safety marker. Source::fail records the same way and raises Stop.
void RecordFailure(Source& source, Diagnostic&& diagnostic);

// Failures recorded by this thread and the source of the last one.
struct FailureMark {
  uint64_t count = 0;
  Source* source = nullptr;
};
FailureMark last_failure();

// Non-throwing per-thread bailout channel shared by Checker methods and
// free-function helpers across sema/{types,generics,body,passes}. Mirrors the
// thread-local lifetime of `last_failure()`.
enum class ThreadBailKind : uint8_t {
  kNone,
  kStop,
  kPoisoned,
  kDeferred,
  kCancelled,
};
ThreadBailKind CurrentThreadBail() noexcept;
bool HasThreadBail() noexcept;
void SetThreadBail(ThreadBailKind kind) noexcept;
void ClearThreadBail() noexcept;
void RecordThreadStop(Source& source, Diagnostic&& diagnostic);
void RecordThreadStop(Source& source, std::string code, std::string message,
                      Span span);
void RecordThreadPoisoned() noexcept;
void RecordThreadDeferred() noexcept;
void RecordThreadCancelled() noexcept;

// Appends each `others` source's diagnostics from its start index to `root`,
// then orders root's diagnostics from `root_start` on by report order
// (Diagnostic::sequence). Sources equal to `root` are skipped.
void merge_diagnostics(
    Source& root, size_t root_start,
    const std::vector<std::pair<const Source*, size_t>>& others);
// P2 b3: re-numbers `source`'s reported diagnostics (sequence != 0) from
// `first` on in this thread's report order, as if this thread had reported them
// now. Work done on a pool worker numbers them on the worker's counter; the
// thread that adopts the result calls this, so the merge order (and
// last_failure) equals the serial run's.
void adopt_failures(Source& source, size_t first = 0);
// P2 b3: true when this thread has a cancellation flag, a poll observer or
// bound package spellings (an editor analysis or a test hook). Pool workers see
// none of them, so work that must honour them stays on this thread.
bool thread_scopes_bound();

// Runs `work`, then moves what it reported into `units`' sources over to `root`
// (merge_diagnostics) so no path drops a unit's diagnostic.
template <typename Units, typename Work>
void with_merged_diagnostics(Source& root, const Units& units, Work&& work) {
  const size_t root_start = root.diagnostics.size();
  std::vector<std::pair<const Source*, size_t>> starts;
  starts.reserve(units.size());
  for (const auto& unit : units) {
    starts.emplace_back(unit->source, unit->source->diagnostics.size());
  }
  work();
  merge_diagnostics(root, root_start, starts);
}

}  // namespace crux

#endif  // AGNI_SRC_DIAGNOSTICS_RECOVERY_H_

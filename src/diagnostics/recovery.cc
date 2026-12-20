#include "diagnostics/recovery.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "base/cancellation.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "source/package_spelling.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

namespace {
thread_local FailureMark failures;
thread_local ThreadBailKind thread_bail = ThreadBailKind::kNone;
}  // namespace
[[noreturn]] void Source::fail(std::string code, std::string message,
                               Span span) {
  fail(Diagnostic{std::move(code), std::move(message), span, locate(span)});
}
void RecordFailure(Source& source, Diagnostic&& diagnostic) {
  diagnostic.sequence = ++failures.count;
  failures.source = &source;
  source.diagnostics.push_back(std::move(diagnostic));
}
[[noreturn]] void Source::fail(Diagnostic diagnostic) {
  RecordFailure(*this, std::move(diagnostic));
  throw Stop{};
}
FailureMark last_failure() { return failures; }
ThreadBailKind CurrentThreadBail() noexcept { return thread_bail; }
bool HasThreadBail() noexcept { return thread_bail != ThreadBailKind::kNone; }
void SetThreadBail(ThreadBailKind kind) noexcept { thread_bail = kind; }
void ClearThreadBail() noexcept { thread_bail = ThreadBailKind::kNone; }
void RecordThreadStop(Source& source, Diagnostic&& diagnostic) {
  RecordFailure(source, std::move(diagnostic));
  thread_bail = ThreadBailKind::kStop;
}
void RecordThreadStop(Source& source, std::string code, std::string message,
                      Span span) {
  RecordThreadStop(source, Diagnostic{std::move(code), std::move(message), span,
                                      source.locate(span)});
}
void RecordThreadPoisoned() noexcept {
  thread_bail = ThreadBailKind::kPoisoned;
}
void RecordThreadDeferred() noexcept {
  thread_bail = ThreadBailKind::kDeferred;
}
void RecordThreadCancelled() noexcept {
  thread_bail = ThreadBailKind::kCancelled;
}
bool thread_scopes_bound() {
  return CancellationBound() || PackageSpellingsBound();
}
void adopt_failures(Source& source, size_t first) {
  for (size_t i = first; i < source.diagnostics.size(); ++i) {
    if (source.diagnostics[i].sequence != 0) {
      source.diagnostics[i].sequence = ++failures.count;
      failures.source = &source;
    }
  }
}
void merge_diagnostics(
    Source& root, size_t root_start,
    const std::vector<std::pair<const Source*, size_t>>& others) {
  for (const auto& [source, start] : others) {
    if (source != &root && start < source->diagnostics.size()) {
      root.diagnostics.insert(
          root.diagnostics.end(),
          source->diagnostics.begin() + static_cast<ptrdiff_t>(start),
          source->diagnostics.end());
    }
  }
  std::stable_sort(
      root.diagnostics.begin() + static_cast<ptrdiff_t>(root_start),
      root.diagnostics.end(), [](const Diagnostic& a, const Diagnostic& b) {
        return a.sequence < b.sequence;
      });
}

}  // namespace crux

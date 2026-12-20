#ifndef AGNI_SRC_SOURCE_SOURCE_FILE_H_
#define AGNI_SRC_SOURCE_SOURCE_FILE_H_

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "source/span.h"

namespace crux {

struct Source {
  std::string path, text;
  std::vector<Diagnostic> diagnostics;
  [[noreturn]] void fail(std::string code, std::string message, Span span);
  [[noreturn]] void fail(Diagnostic diagnostic);
  std::pair<std::size_t, std::size_t> position(std::size_t byte) const;
  Location locate(Span span) const;
  [[nodiscard]] bool try_validate();
  // Wave R6g bridge: remove once unmigrated tests call try_validate().
  void validate();
  // JSON goes to `out`, human diagnostics to `err` (the driver preformats crash
  // reports, D24).
  void report(bool json, const std::map<std::string, std::string>& checks,
              const std::string& command, const std::string& target,
              std::ostream& out = std::cout, std::ostream& err = std::cerr,
              bool deny_warnings = false,
              DiagnosticVersion version = DiagnosticVersion::v11) const;
  // Line-start index for position(), built eagerly by try_validate() /
  // validate() (text is final from then on; re-validate after replacing it),
  // so position() is a const read, safe to share across threads, costing
  // O(log lines + column). Offsets fit u32: try_validate() bounds text to
  // source_size_limit() first. Without an index (unvalidated source, or a
  // text-size change), position() scans from the file start - diagnostics only,
  // never on a hot path.
  std::vector<std::uint32_t> line_starts = {};
  std::size_t indexed_size = 0;
  void index_lines();
  // Warnings (`W` codes, e.g. `agni check --doc-check`): reported after the
  // errors with severity "warning"; they never change the status or exit code.
  std::vector<Diagnostic> warnings = {};
};

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_SOURCE_FILE_H_

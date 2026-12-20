#include "source/source_file.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "utf8.h"

namespace crux {

std::pair<size_t, size_t> Source::position(size_t byte) const {
  const size_t end = std::min(byte, text.size());
  size_t line = 1;
  size_t start = 0;
  if (!line_starts.empty() && indexed_size == text.size()) {
    // Last line start <= end; a '\n' at end - 1 starts the line at end, as the
    // scan below does.
    auto it = std::upper_bound(line_starts.begin(), line_starts.end(), end);
    line = static_cast<size_t>(it - line_starts.begin());
    start = *(it - 1);
  } else {
    // Not validated (or text replaced since): diagnostics-only path, scan from
    // the start.
    for (size_t i = 0; i < end; ++i) {
      if (text[i] == '\n') {
        ++line;
        start = i + 1;
      }
    }
  }
  size_t column = 1;
  for (size_t i = start; i < end; ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80) {
      ++column;
    }
  }
  return {line, column};
}
void Source::index_lines() {
  line_starts.assign(1, 0);
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n') {
      line_starts.push_back(static_cast<uint32_t>(i + 1));
    }
  }
  indexed_size = text.size();
}
Location Source::locate(Span span) const {
  return {path, span, position(span.start), position(span.end)};
}
bool Source::try_validate() {
  if (text.size() > source_size_limit()) {
    RecordFailure(*this,
                  Diagnostic{"E0002",
                             "source exceeds " + source_size_limit_text(),
                             {0, 0}, locate({0, 0})});
    return false;
  }
  const auto validation = crux_utf8_validate(
      reinterpret_cast<const unsigned char*>(text.data()), text.size());
  if (!validation.valid) {
    const Span span{validation.error_offset, validation.error_offset + 1};
    RecordFailure(*this, Diagnostic{"E0001", "source is not valid UTF-8", span,
                                    locate(span)});
    return false;
  }
  index_lines();
  return true;
}
void Source::validate() {
  if (!try_validate()) {
    throw Stop{};
  }
}

}  // namespace crux

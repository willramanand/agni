#include "source/source_file.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <type_traits>
#include <utility>
#include <vector>

static_assert(std::is_aggregate_v<crux::Source>);

bool CheckDiagnosticRecords();

namespace {

using Position = std::pair<std::size_t, std::size_t>;

bool CheckLocations() {
  // Three scalars in seven bytes, then CRLF and a final newline.
  crux::Source source{"unit.agni", "a\xc3\xa9\xf0\x9f\xa7\xad\r\nx\n", {}};
  const auto correct = [&] {
    const auto at = source.locate({3, 7});
    return at.file == source.path && at.bytes.start == 3 && at.bytes.end == 7 &&
           at.start == Position{1, 3} && at.end == Position{1, 4} &&
           source.position(9) == Position{2, 1} &&
           source.position(11) == Position{3, 1} &&
           source.position(99) == Position{3, 1};
  };
  if (!correct()) {
    return false;
  }
  source.validate();
  if (!correct() ||
      source.line_starts != std::vector<std::uint32_t>{0, 9, 11}) {
    return false;
  }

  // A size change invalidates the index before the next validation.
  source.text = "\nxy";
  if (source.position(2) != Position{2, 2}) {
    return false;
  }
  source.validate();
  return source.position(2) == Position{2, 2} &&
         source.line_starts == std::vector<std::uint32_t>{0, 1};
}

bool CheckInvalidUtf8() {
  crux::Source source{"bad.agni", "x\n\xff", {}};
  try {
    source.validate();
  } catch (const std::exception&) {
    if (source.diagnostics.size() != 1) {
      return false;
    }
    const auto& error = source.diagnostics.front();
    return error.code == "E0001" && error.span.start == 2 &&
           error.span.end == 3 && error.sequence != 0 && error.location &&
           error.location->start == Position{2, 1};
  }
  return false;
}

}  // namespace

int main() {
  if (!CheckLocations()) {
    std::fputs("Source byte and line positions changed\n", stderr);
    return 1;
  }
  if (!CheckInvalidUtf8()) {
    std::fputs("Invalid UTF-8 diagnostic changed\n", stderr);
    return 1;
  }
  if (!CheckDiagnosticRecords()) {
    std::fputs("Diagnostic edit or related records changed\n", stderr);
    return 1;
  }
}

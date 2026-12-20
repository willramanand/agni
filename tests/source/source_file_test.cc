#include "source/source_file.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#if defined(__cpp_exceptions)
#include <exception>
#endif
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"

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
  if (!source.try_validate()) {
    return false;
  }
  if (!correct() ||
      source.line_starts != std::vector<std::uint32_t>{0, 9, 11}) {
    return false;
  }

  // A size change invalidates the index before the next validation.
  source.text = "\nxy";
  if (source.position(2) != Position{2, 2}) {
    return false;
  }
  if (!source.try_validate()) {
    return false;
  }
  return source.position(2) == Position{2, 2} &&
         source.line_starts == std::vector<std::uint32_t>{0, 1};
}

bool CheckInvalidUtf8() {
  crux::Source source{"bad.agni", "x\n\xff", {}};
  if (source.try_validate() || source.diagnostics.size() != 1) {
    return false;
  }
  const auto& error = source.diagnostics.front();
  return error.code == "E0001" && error.span.start == 2 &&
         error.span.end == 3 && error.sequence != 0 && error.location &&
         error.location->start == Position{2, 1};
}

#if defined(__cpp_exceptions)
void RecordFailure(crux::Source& source, const char* code,
                   const char* message) {
  try {
    source.fail(code, message, {0, 1});
  } catch (const crux::Stop&) {
    // Resume the next unit, as the checker does after a recoverable error.
  }
}

bool CheckReporting() {
  crux::Source root{"entry.agni", "x\n", {}};
  crux::Source unit{"unit.agni", "y\n", {}};
  const auto first_sequence = crux::last_failure().count;
  RecordFailure(unit, "E0001", "first");
  RecordFailure(root, "E0002", "second");
  if (crux::last_failure().source != &root ||
      crux::last_failure().count != first_sequence + 2) {
    return false;
  }
  crux::merge_diagnostics(root, 0, {{&unit, 0}});
  root.warnings.push_back({"W0001", "third", {0, 1}, root.locate({0, 1})});

  std::ostringstream out, err;
  root.report(false, {}, "check", "target", out, err);
  if (!out.str().empty() || err.str() !=
                                "unit.agni:1:1: error E0001: first\n"
                                "entry.agni:1:1: error E0002: second\n"
                                "entry.agni:1:1: warning W0001: third\n") {
    return false;
  }
  for (const auto version :
       {crux::DiagnosticVersion::v11, crux::DiagnosticVersion::v12}) {
    std::ostringstream json, errors;
    root.report(true, {{"types", "failed"}}, "check", "target", json, errors,
                false, version);
    const auto text = json.str();
    const auto schema = version == crux::DiagnosticVersion::v11
                            ? R"({"schema_version":"1.1",)"
                            : R"({"schema_version":"1.2",)";
    const auto first =
        text.find(R"("code":"E0001","severity":"error","message":"first")");
    const auto second =
        text.find(R"("code":"E0002","severity":"error","message":"second")");
    const auto third =
        text.find(R"("code":"W0001","severity":"warning","message":"third")");
    if (!errors.str().empty() || !text.starts_with(schema) ||
        !text.ends_with("]}\n") ||
        !(first < second && second < third && third != std::string::npos)) {
      return false;
    }
  }
  return true;
}
#endif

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
#if defined(__cpp_exceptions)
  if (!CheckReporting()) {
    std::fputs("Diagnostic sequencing or output stream changed\n", stderr);
    return 1;
  }
#endif
  if (!CheckDiagnosticRecords()) {
    std::fputs("Diagnostic edit or related records changed\n", stderr);
    return 1;
  }
}

#include "syntax/annotations.h"

#include <stdexcept>
#include <string>
#include <string_view>

void CheckBuiltinAnnotations() {
  namespace annotations = crux::annotations;
  const auto entries = annotations::entries();
  if (entries.empty() || !annotations::find("layout", "align") ||
      annotations::find("layout", "not_a_directive") ||
      !annotations::reserved_namespace("target") ||
      annotations::reserved_namespace("project")) {
    throw std::runtime_error("built-in annotation ownership changed");
  }
  for (const auto& entry : entries) {
    if (annotations::find(entry.space, entry.name) != &entry) {
      throw std::runtime_error("ambiguous built-in annotation entry");
    }
  }
  constexpr std::string_view kHead =
      R"(/* note */ @deprecated(since = "1", note = "use new") fn old() {})";
  annotations::DeprecationInfo info;
  if (!annotations::parse_leading_deprecation(kHead, 0, kHead.size(), info) ||
      annotations::format_deprecation_message("old", info) !=
          "'old' is deprecated (since 1): use new") {
    throw std::runtime_error("deprecation spelling or source range changed");
  }
}

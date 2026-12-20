#include "syntax/annotations.h"

#include <stdexcept>
#include <string_view>

void CheckBuiltinAnnotations() {
  namespace annotations = crux::annotations;
  const auto entries = annotations::Entries();
  if (entries.empty() || !annotations::Find("layout", "align") ||
      annotations::Find("layout", "not_a_directive") ||
      !annotations::ReservedNamespace("target") ||
      annotations::ReservedNamespace("project")) {
    throw std::runtime_error("built-in annotation ownership changed");
  }
  for (const auto& entry : entries) {
    if (annotations::Find(entry.space, entry.name) != &entry) {
      throw std::runtime_error("ambiguous built-in annotation entry");
    }
  }
  constexpr std::string_view kHead =
      R"(/* note */ @deprecated(since = "1", note = "use new") fn old() {})";
  annotations::DeprecationInfo info;
  if (!annotations::ParseLeadingDeprecation(kHead, 0, kHead.size(), info) ||
      annotations::FormatDeprecationMessage("old", info) !=
          "'old' is deprecated (since 1): use new") {
    throw std::runtime_error("deprecation spelling or source range changed");
  }
}

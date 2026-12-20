#include "syntax/Annotations.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>

void CheckBuiltinAnnotations() {
  namespace annotations = Agni::annotations;
  const auto entries = annotations::Entries();
  if (entries.empty() || !annotations::Find("layout", "align") ||
      annotations::Find("layout", "not_a_directive") ||
      !annotations::ReservedNamespace("target") ||
      annotations::ReservedNamespace("project")) {
    std::fputs("built-in annotation ownership changed\n", stderr);
    std::exit(1);
  }
  for (const auto& entry : entries) {
    if (annotations::Find(entry.space, entry.name) != &entry) {
      std::fputs("ambiguous built-in annotation entry\n", stderr);
      std::exit(1);
    }
  }
  constexpr std::string_view kHead =
      R"(/* note */ @deprecated(since = "1", note = "use new") fn old() {})";
  annotations::DeprecationInfo info;
  if (!annotations::ParseLeadingDeprecation(kHead, 0, kHead.size(), info) ||
      annotations::FormatDeprecationMessage("old", info) !=
          "'old' is deprecated (since 1): use new") {
    std::fputs("deprecation spelling or source range changed\n", stderr);
    std::exit(1);
  }
}

#include "diagnostics/semantic_options.h"

#include <cstdio>
#include <string>

#include "platform/environment.h"

namespace {
bool Check(const std::string& value, bool preview, bool verify) {
  if (!crux::ProcessVariable("AGNI_PREVIEW_CAPABILITY_PROMISES", value)
           .Apply() ||
      !crux::ProcessVariable("AGNI_INTERNAL_VERIFY_INCREMENTAL", value)
           .Apply()) {
    return false;
  }
  const auto recording = crux::ReadSemanticOptions(true);
  const auto ordinary = crux::ReadSemanticOptions(false);
  if (recording.preview_capability_promises != preview ||
      ordinary.preview_capability_promises != preview ||
      recording.verify_summary_effects != verify ||
      ordinary.verify_summary_effects) {
    std::fprintf(stderr, "Unexpected semantic options for '%s'\n",
                 value.c_str());
    return false;
  }
  return true;
}
}  // namespace

int main() {
  if (!Check("1", true, true)) return 1;
  const auto first = crux::ReadSemanticOptions(true);
  if (!Check("0", false, false) || !Check("true", true, false) ||
      !Check("True", false, false) || !Check("on", true, false) ||
      !Check("yes", false, false) || !Check("", false, false)) {
    return 1;
  }
  return first.preview_capability_promises && first.verify_summary_effects ? 0
                                                                           : 1;
}

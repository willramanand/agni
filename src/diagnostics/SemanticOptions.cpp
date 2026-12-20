#include "diagnostics/SemanticOptions.hpp"

#include <optional>

#include "platform/Environment.hpp"

namespace Agni {

SemanticOptions ReadSemanticOptions(bool recording_summaries) {
  const auto preview = TryAgniEnv("PREVIEW_CAPABILITY_PROMISES");
  bool verify_effects = false;
  if (recording_summaries) {
    const auto verify = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL");
    verify_effects = verify && *verify == "1";
  }
  return {
      .preview_capability_promises =
          preview && *preview &&
          (**preview == "1" || **preview == "on" || **preview == "true"),
      .verify_summary_effects = verify_effects,
  };
}

}  // namespace Agni

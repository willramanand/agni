#include "diagnostics/semantic_options.h"

#include <optional>

#include "platform/environment.h"

namespace crux {

SemanticOptions ReadSemanticOptions(bool recording_summaries) {
  const auto preview = AgniEnv("PREVIEW_CAPABILITY_PROMISES");
  return {
      .preview_capability_promises =
          preview &&
          (*preview == "1" || *preview == "on" || *preview == "true"),
      .verify_summary_effects =
          recording_summaries &&
          EnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL") == "1",
  };
}

}  // namespace crux

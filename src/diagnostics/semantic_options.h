#ifndef AGNI_SRC_DIAGNOSTICS_SEMANTIC_OPTIONS_H_
#define AGNI_SRC_DIAGNOSTICS_SEMANTIC_OPTIONS_H_

namespace Agni {

// Captured before checking a program, shared by all workers and closures.
struct SemanticOptions {
  bool preview_capability_promises = false;
  bool verify_summary_effects = false;
};

SemanticOptions ReadSemanticOptions(bool recording_summaries);

}  // namespace Agni

#endif  // AGNI_SRC_DIAGNOSTICS_SEMANTIC_OPTIONS_H_

#ifndef AGNI_SRC_SYNTAX_SELECTION_H_
#define AGNI_SRC_SYNTAX_SELECTION_H_

#include <vector>

#include "source/span.h"

namespace crux {

struct Source;
struct Module;
struct BuildConfig;
struct TargetDescription;
void select_target(Source& source, Module& module, const BuildConfig& build,
                   std::vector<Span>& inactive_spans);
// The default configuration of `target`: profile `dev`, no features, names
// unchecked.
void select_target(Source& source, Module& module,
                   const TargetDescription& target,
                   std::vector<Span>& inactive_spans);

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_SELECTION_H_

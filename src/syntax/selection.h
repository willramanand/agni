#ifndef AGNI_SRC_SYNTAX_SELECTION_H_
#define AGNI_SRC_SYNTAX_SELECTION_H_

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Source;
struct Module;
struct BuildConfig;
struct TargetDescription;
struct TargetPredicate;
bool EvaluateTarget(const TargetPredicate& condition, const BuildConfig& build);
bool EvaluateTarget(const std::vector<TargetPredicate>& conditions,
                    const BuildConfig& build);
// `any(os("linux"), build::feature("x"))`: a condition as written inside a
// combinator.
std::string TargetConditionText(const TargetPredicate& condition);
// `@target::os("linux")` / `@build::feature("x")`: one stacked annotation.
std::string TargetAnnotationText(const TargetPredicate& condition);

[[nodiscard]] bool TrySelectTarget(Source& source, Module& module,
                                   const BuildConfig& build,
                                   std::vector<Span>& inactive_spans);
[[nodiscard]] bool TrySelectTarget(Source& source, Module& module,
                                   const TargetDescription& target,
                                   std::vector<Span>& inactive_spans);
void SelectTarget(Source& source, Module& module, const BuildConfig& build,
                  std::vector<Span>& inactive_spans);
// The default configuration of `target`: profile `dev`, no features, names
// unchecked.
void SelectTarget(Source& source, Module& module,
                  const TargetDescription& target,
                  std::vector<Span>& inactive_spans);

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_SELECTION_H_

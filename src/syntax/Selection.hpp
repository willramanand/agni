#pragma once

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Source;
struct Module;
struct BuildConfig;
struct TargetDescription;
struct TargetPredicate;
auto EvaluateTarget(const TargetPredicate& condition, const struct BuildConfig& build) -> bool;
auto EvaluateTarget(const std::vector<TargetPredicate>& conditions, const struct BuildConfig& build) -> bool;
// `any(os("linux"), build::feature("x"))`: a condition as written inside a
// combinator.
auto TargetConditionText(const TargetPredicate& condition) -> std::string;
// `@target::os("linux")` / `@build::feature("x")`: one stacked annotation.
auto TargetAnnotationText(const TargetPredicate& condition) -> std::string;

[[nodiscard]]
auto TrySelectTarget(Source& source, Module& module, const struct BuildConfig& build, std::vector<Span>& inactiveSpans)
    -> bool;
[[nodiscard]]
auto TrySelectTarget(Source& source, Module& module, const TargetDescription& target, std::vector<Span>& inactiveSpans)
    -> bool;
void SelectTarget(Source& source, Module& module, const struct BuildConfig& build, std::vector<Span>& inactiveSpans);
// The default configuration of `target`: profile `dev`, no features, names
// unchecked.
void SelectTarget(Source& source, Module& module, const TargetDescription& target, std::vector<Span>& inactiveSpans);

} // namespace Agni

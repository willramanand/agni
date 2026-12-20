#pragma once

#include <optional>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct Source;
struct ClosureContext
{
    std::optional<std::vector<Type>> m_Params;
    std::optional<Type> m_Result;
};

auto ClosureNeedsInference(const Function& function) -> bool;
// Prefer the expected signature. The callback fills only missing pieces.
auto ClosureContextOf(const Type* expected, const Type* callbackResult) -> ClosureContext;
auto FillClosureContext(Source& source, const Function* enclosing, Function& closure, const ClosureContext& context,
                        Span literalSpan) -> bool;

} // namespace Agni

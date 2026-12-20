#pragma once

#include <optional>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Function;
struct Source;
struct ClosureContext {
  std::optional<std::vector<Type>> params;
  std::optional<Type> result;
};

bool ClosureNeedsInference(const Function& function);
// Prefer the expected signature. The callback fills only missing pieces.
ClosureContext ClosureContextOf(const Type* expected,
                                const Type* callback_result);
bool FillClosureContext(Source& source, const Function* enclosing,
                        Function& closure, const ClosureContext& context,
                        Span literal_span);

}  // namespace Agni

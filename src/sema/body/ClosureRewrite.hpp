#pragma once

#include <functional>
#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Function;
struct Structure;
struct Type;

// The checker owns projection lookup and the diagnostic context it needs.
using ClosureFieldLookup =
    std::function<const Type*(const Type&, const std::string&, Span)>;

// After building the environment, replace captured uses in place. Preserve
// the result context through match arms and optional result constructors.
void RewriteClosure(Function& function, Structure& environment,
                    const Type* output, const ClosureFieldLookup& lookup);

}  // namespace Agni

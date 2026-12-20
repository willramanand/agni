#pragma once

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct GenericParam;
struct Type;
struct Unit;
struct DeferredBoundCheck;

// Defer obligations depending on unresolved nominal traits and revisit
// their original argument positions once those traits are settled.
void CheckInstanceBounds(Program& program,
                         const std::vector<GenericParam>& generics,
                         const std::vector<Type>& args, const std::string& name,
                         Unit& use, Span span);
void RecheckBounds(Program& program, const DeferredBoundCheck& check);

}  // namespace Agni

#pragma once

#include <map>
#include <string>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct Program;
struct Source;
struct Unit;

// The checker owns the function. Creating its operation installs the operation
// and poll links. A speculative miss requests replay before creating either.
auto EnsureAsyncOperation(Program& program, Unit& unit, Source& source, const Function& f) -> Type;
[[nodiscard]]
auto InstantiateAsyncOperation(Program& program, Unit& unit, Source& source, const Function& f,
                               const std::vector<Type>& args, Span span) -> Type;
// A declaration-only unit without a body checker has no operation source.
void RecordAssociatedOperation(Program& program, Unit& unit, Source* operationSource, const Function& fn,
                               const std::string& method, std::map<std::string, Type>& types);

} // namespace Agni

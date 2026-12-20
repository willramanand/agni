#pragma once

#include "source/Span.hpp"

namespace Agni
{

struct Type;
struct Program;
struct Function;
struct Source;
auto ReferencesBorrowing(const Type& type) -> bool;
auto IsDeferredParamRefResult(const Function& function) -> bool;
void ValidateInstantiatedBorrowResult(const Program& program, Source& source, Span span, const Function& function,
                                      const Type& result);

} // namespace Agni

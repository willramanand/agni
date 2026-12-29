#pragma once

#include "source/Span.hpp"

namespace Agni
{

struct Type;
struct Program;
struct Function;
struct Source;
auto ReferencesBorrowing(const Type& t) -> bool;
auto IsDeferredParamRefResult(const Function& f) -> bool;
void ValidateInstantiatedBorrowResult(const Program& program, Source& s, Span span, const Function& f,
                                      const Type& made);

} // namespace Agni

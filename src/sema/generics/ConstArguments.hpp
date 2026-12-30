#pragma once

#include <string>

#include "model/WideConstant.hpp"
#include "sema/types/Resolve.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct GenericParam;
struct Unit;
struct Source;
struct Type;
struct TypeArgument;
auto ConstArgRangeCheck(Source& source, const GenericParam& param, const std::string& owner, Wide value, Span span)
    -> Type;
auto ConstTypeArgument(Program& program, Unit& unit, const GenericParam& param, const std::string& owner,
                       const TypeArgument& written, const LocalNames* locals) -> Type;

} // namespace Agni

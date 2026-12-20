#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Expr;
struct Program;
struct Function;
struct Source;
// DF.5: canonical spelling and substitution of parametric array length
// expressions (`u8[N]`, `u64[(BITS + 63) / 64]`), shared between the checker
// and generic monomorphization.
auto CanonicalLengthText(const Expr& expr) -> std::string;
auto RebuildArrayType(Type element, const Type& templateArray) -> Type;
auto SubstituteArrayLength(const Program& program, Type element, const Type& arrayType,
                           const std::function<const Type*(std::string_view)>& lookup, Source* source, Span span)
    -> Type;
auto SubstituteTypeParams(Program& program, const std::vector<GenericParam>& generics, const std::vector<Type>& args,
                          const Type& t) -> Type;
auto ConstCalleeOf(const Program& program, const Expr& call, bool any = false) -> const Function*;
auto ConstArgumentValue(const Type& t) -> Wide;
auto ConstArgumentText(Wide value) -> std::string;

} // namespace Agni

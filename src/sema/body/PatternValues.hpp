#pragma once

#include "model/Ast.hpp"
#include "model/WideConstant.hpp"

namespace Agni
{

struct Source;
struct Program;
struct Type;
struct Variant;
void CheckVariantGate(Source& source, const MatchArm& arm, const Variant& variant);
auto PatternConstant(const Program& program, Source& source, const Type& type, const Expr& value) -> Wide;
auto SubpatternRange(Source& source, const MatchValuePattern& pattern, Wide low, Wide high)
    -> MatchArm::FieldTest::Range;

} // namespace Agni

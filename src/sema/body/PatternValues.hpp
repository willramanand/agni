#pragma once

#include "model/Ast.hpp"
#include "model/WideConstant.hpp"

namespace Agni
{

struct Source;
struct Program;
struct Type;
struct Variant;
void CheckVariantGate(Source& s, const MatchArm& arm, const Variant& variant);
auto PatternConstant(const Program& program, Source& s, const Type& type, const Expr& value) -> Wide;
auto SubpatternRange(Source& s, const MatchValuePattern& pattern, Wide low, Wide high) -> MatchArm::FieldTest::Range;

} // namespace Agni

#pragma once

#include <string>

#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct GenericParam;
struct Interface;
struct Program;
struct Type;
struct Unit;

auto SpellsSelf(const Type& t) -> bool;
auto ResolveSelfArgs(Program& program, Unit& unit, const Interface* interface, const Type& want, const Type& self,
                     Span span) -> Type;
auto AsyncRequirementBorrows(Program& program, Unit* owner, const Interface& interface, const Function& r,
                             bool receiverBorrows = false) -> bool;
void AppendAsyncOpProjections(Program& program, GenericParam& ownerParam, const Type& selfType, Unit* owner,
                              const Interface& interface, Span span, const std::string& prefix,
                              bool receiverBorrows = false);

} // namespace Agni

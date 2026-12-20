#pragma once

namespace Agni
{

struct Program;
struct Type;
struct Enumeration;
auto IsBackingInteger(const Type& t) -> bool;
auto BackedEnumeration(const Program& program, const Type& t) -> const Enumeration*;

} // namespace Agni

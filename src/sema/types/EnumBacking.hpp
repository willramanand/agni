#pragma once

namespace Agni
{

struct Program;
struct Type;
struct Enumeration;
auto IsBackingInteger(const Type& type) -> bool;
auto BackedEnumeration(const Program& program, const Type& type) -> const Enumeration*;

} // namespace Agni

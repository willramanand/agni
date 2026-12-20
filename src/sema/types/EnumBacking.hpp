#pragma once

namespace Agni {

struct Program;
struct Type;
struct Enumeration;
bool IsBackingInteger(const Type& type);
const Enumeration* BackedEnumeration(const Program& program, const Type& type);

}  // namespace Agni

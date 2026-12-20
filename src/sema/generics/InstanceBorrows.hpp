#pragma once

#include <string>

namespace Agni
{

struct Program;
struct Type;
struct Structure;
struct Enumeration;

// A reference parameter can make individual instances borrow after
// substitution. A raw pointer never participates in that inference.
auto TemplateStoresRefParam(const Structure& structure) -> bool;
auto TemplateStoresRefParam(const Enumeration& enumeration) -> bool;
void ComputeInstanceBorrows(Structure& instance);
void ComputeInstanceBorrows(Enumeration& instance);
auto FieldLiterallyBorrows(const Program& program, const Type& type) -> bool;
auto BorrowedInstanceNote(const Program& program, const Type& type) -> std::string;

} // namespace Agni

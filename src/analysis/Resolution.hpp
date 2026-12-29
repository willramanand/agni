#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "analysis/ResolutionIndex.hpp"

namespace Agni
{

struct Program;
struct Unit;
struct Function;
struct Structure;
struct Field;
struct Enumeration;
struct Constant;
struct TypeAlias;
// Declaration descriptions: `target`, `declaration` and `detail` are filled;
// the use site is not.
auto Describe(const Unit& owner, const Function& function) -> SymbolReference;
auto Describe(const Unit& owner, const Structure& structure) -> SymbolReference;
auto Describe(const Unit& owner, const Structure& structure, const Field& field) -> SymbolReference;
auto Describe(const Unit& owner, const Enumeration& enumeration) -> SymbolReference;
auto Describe(const Unit& owner, const Enumeration& enumeration, size_t variant) -> SymbolReference;
auto Describe(const Unit& owner, const Constant& constant) -> SymbolReference;
// `type Name = target;`: hover shows the spelling as written and, when it
// differs, the resolved type.
auto Describe(const Unit& owner, const TypeAlias& alias) -> SymbolReference;
auto DescribeModule(const Unit& owner) -> SymbolReference;
// Records every declaration of one checked unit (names, fields, variants,
// parameters).
void IndexDeclarations(const Program& program, size_t unit, ResolutionIndex& index);
// Resolves a type path exactly as the checker would inside `unit`; no
// diagnostics remain.
auto ResolveTypeReference(Program& program, size_t unitIndex, const std::string& name)
    -> std::optional<SymbolReference>;

} // namespace Agni

#pragma once

#include <optional>
#include <string>

namespace Agni
{

struct Module;
struct Program;
struct Type;
struct TypeAlias;
struct Unit;
auto FindAlias(Module& module, const std::string& name) -> TypeAlias*;
auto OwnerUnit(const Program& program, const Module& module) -> Unit&;

// The type alias that `name` spells from `unit` (a local, imported or qualified
// one) with its defining unit; a private alias of another module is not
// visible. Resolves and reports nothing.
struct VisibleAlias
{
    const Unit& m_Owner;
    const TypeAlias& m_Alias;
};
auto FindVisibleAlias(Program& program, Unit& unit, const std::string& name) -> std::optional<VisibleAlias>;

// HX1.5 (L339): a written C-boundary type with its non-generic type aliases
// expanded
// (`type B = bool;`, `m::B`, `type BA = bool[2];`), with the unit the result is
// spelled in. Runs after resolution, so the alias chain is finite.
struct WrittenType
{
    const Type* m_Type;
    Unit* m_Scope;
};
auto ExpandWrittenAlias(Program& program, Unit& unit, const Type& written) -> WrittenType;
auto SpellsNativeBool(Program& program, Unit& unit, const Type& written) -> bool;

// Interface qualifiers compare by declaration, including an owner's aliases.
// Value arguments have no canonical spelling and require an exact match.
auto SpellingKey(Program& program, Unit& unit, const Type& type) -> std::optional<std::string>;
} // namespace Agni

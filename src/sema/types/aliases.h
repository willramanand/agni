#ifndef AGNI_SRC_SEMA_TYPES_ALIASES_H_
#define AGNI_SRC_SEMA_TYPES_ALIASES_H_

#include <optional>
#include <string>

namespace Agni {

struct Module;
struct Program;
struct Type;
struct TypeAlias;
struct Unit;
TypeAlias* FindAlias(Module& module, const std::string& name);
Unit& OwnerUnit(Program& program, const Module& module);

// The type alias that `name` spells from `unit` (a local, imported or qualified
// one) with its defining unit; a private alias of another module is not
// visible. Resolves and reports nothing.
struct VisibleAlias {
  const Unit& owner;
  const TypeAlias& alias;
};
std::optional<VisibleAlias> FindVisibleAlias(Program& program, Unit& unit,
                                             const std::string& name);

// HX1.5 (L339): a written C-boundary type with its non-generic type aliases
// expanded
// (`type B = bool;`, `m::B`, `type BA = bool[2];`), with the unit the result is
// spelled in. Runs after resolution, so the alias chain is finite.
struct WrittenType {
  const Type* type;
  Unit* scope;
};
WrittenType ExpandWrittenAlias(Program& program, Unit& unit,
                               const Type& written);
bool SpellsNativeBool(Program& program, Unit& unit, const Type& written);

// Interface qualifiers compare by declaration, including an owner's aliases.
// Value arguments have no canonical spelling and require an exact match.
std::optional<std::string> SpellingKey(Program& program, Unit& unit,
                                       const Type& type);
}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_ALIASES_H_

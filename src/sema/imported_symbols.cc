#include "sema/imported_symbols.h"

#include <algorithm>
#include <string>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

const Unit::ImportedSymbol* FindImportedSymbol(const Unit& unit,
                                               const std::string& name) {
  if (auto found = unit.imported_symbols.find(name);
      found != unit.imported_symbols.end()) {
    return &found->second;
  }
  if (auto found = unit.symbol_paths.find(name);
      found != unit.symbol_paths.end()) {
    return &found->second;
  }
  return nullptr;
}
// D733: an unqualified interface name the module does not declare may be a
// symbol import
// (`import std::ops::Add;` / `import std::ops::Add as Plus;`): its home module
// + real name.
Module* FindImportedInterface(const Program& program, const Unit& unit,
                              std::string& name) {
  for (const auto& i : unit.module.interfaces) {
    if (i.name == name) {
      return nullptr;
    }
  }
  const auto* symbol = FindImportedSymbol(unit, name);
  if (!symbol || symbol->kind != Unit::ImportedSymbol::Interface) {
    return nullptr;
  }
  name = symbol->name;
  return &program.units[symbol->unit]->module;
}
bool IsImportedType(const Unit& unit, const std::string& name) {
  const auto* symbol = FindImportedSymbol(unit, name);
  return symbol && (symbol->kind == Unit::ImportedSymbol::Structure ||
                    symbol->kind == Unit::ImportedSymbol::Enumeration ||
                    symbol->kind == Unit::ImportedSymbol::Alias);
}

// A module-scope item `name` the unit declares or imports (shadows a builtin
// bound name).
bool HasScopeItem(const Unit& unit, const std::string& name) {
  const auto& m = unit.module;
  const auto named = [&](const auto& item) { return item.name == name; };
  return FindImportedSymbol(unit, name) ||
         std::ranges::any_of(m.interfaces, named) ||
         std::ranges::any_of(m.structures, named) ||
         std::ranges::any_of(m.enumerations, named);
}

}  // namespace Agni

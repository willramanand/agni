#include "sema/ImportedSymbols.hpp"

#include <algorithm>
#include <string>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

const Unit::ImportedSymbol* FindImportedSymbol(const Unit& unit,
                                               const std::string& name) {
  if (auto found = unit.m_ImportedSymbols.find(name);
      found != unit.m_ImportedSymbols.end()) {
    return &found->second;
  }
  if (auto found = unit.m_SymbolPaths.find(name);
      found != unit.m_SymbolPaths.end()) {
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
  for (const auto& i : unit.m_Module.m_Interfaces) {
    if (i.m_Name == name) {
      return nullptr;
    }
  }
  const auto* symbol = FindImportedSymbol(unit, name);
  if (!symbol || symbol->m_Kind != Unit::ImportedSymbol::Kind::Interface) {
    return nullptr;
  }
  name = symbol->m_Name;
  return &program.m_Units[symbol->m_Unit]->m_Module;
}
bool IsImportedType(const Unit& unit, const std::string& name) {
  const auto* symbol = FindImportedSymbol(unit, name);
  return symbol && (symbol->m_Kind == Unit::ImportedSymbol::Kind::Structure ||
                    symbol->m_Kind == Unit::ImportedSymbol::Kind::Enumeration ||
                    symbol->m_Kind == Unit::ImportedSymbol::Kind::Alias);
}

// A module-scope item `name` the unit declares or imports (shadows a builtin
// bound name).
bool HasScopeItem(const Unit& unit, const std::string& name) {
  const auto& m = unit.m_Module;
  const auto named = [&](const auto& item) { return item.m_Name == name; };
  return FindImportedSymbol(unit, name) ||
         std::ranges::any_of(m.m_Interfaces, named) ||
         std::ranges::any_of(m.m_Structures, named) ||
         std::ranges::any_of(m.m_Enumerations, named);
}

}  // namespace Agni

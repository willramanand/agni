#include "sema/ImportedSymbols.hpp"

#include <algorithm>
#include <string>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

auto FindImportedSymbol(const Unit& unit, const std::string& name) -> const Unit::ImportedSymbol*
{
    if (const auto k_Found = unit.m_ImportedSymbols.find(name); k_Found != unit.m_ImportedSymbols.end())
    {
        return &k_Found->second;
    }
    if (const auto k_Found = unit.m_SymbolPaths.find(name); k_Found != unit.m_SymbolPaths.end())
    {
        return &k_Found->second;
    }
    return nullptr;
}
// D733: an unqualified interface name the module does not declare may be a
// symbol import
// (`import std::ops::Add;` / `import std::ops::Add as Plus;`): its home module
// + real name.
auto FindImportedInterface(const Program& program, const Unit& unit, std::string& name) -> Module*
{
    for (const auto& i : unit.m_Module.m_Interfaces)
    {
        if (i.m_Name == name)
        {
            return nullptr;
        }
    }
    const auto* symbol = FindImportedSymbol(unit, name);
    if (!symbol || symbol->m_Kind != Unit::ImportedSymbol::Kind::Interface)
    {
        return nullptr;
    }
    name = symbol->m_Name;
    return &program.m_Units[symbol->m_Unit]->m_Module;
}
auto IsImportedType(const Unit& unit, const std::string& name) -> bool
{
    const auto* symbol = FindImportedSymbol(unit, name);
    return symbol && (symbol->m_Kind == Unit::ImportedSymbol::Kind::Structure ||
                      symbol->m_Kind == Unit::ImportedSymbol::Kind::Enumeration ||
                      symbol->m_Kind == Unit::ImportedSymbol::Kind::Alias);
}

// A module-scope item `name` the unit declares or imports (shadows a builtin
// bound name).
auto HasScopeItem(const Unit& unit, const std::string& name) -> bool
{
    const auto& m = unit.m_Module;
    const auto k_Named = [&](const auto& item)
    {
        return item.m_Name == name;
    };
    const auto* sym = FindImportedSymbol(unit, name);
    const bool k_SymShadows =
        sym && (!unit.m_Imports.contains(name) || sym->m_Kind != Unit::ImportedSymbol::Kind::Function);
    return k_SymShadows || std::ranges::any_of(m.m_Interfaces, k_Named) ||
           std::ranges::any_of(m.m_Structures, k_Named) || std::ranges::any_of(m.m_Enumerations, k_Named);
}

} // namespace Agni

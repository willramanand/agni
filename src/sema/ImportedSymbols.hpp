#pragma once

#include <string>

#include "model/Unit.hpp"

namespace Agni
{

struct Module;
struct Program;

// Explicit bindings take precedence over path-based imports.
auto FindImportedSymbol(const Unit& unit, const std::string& name) -> const Unit::ImportedSymbol*;
// On success replace the alias with the interface's declared name.
auto FindImportedInterface(const Program& program, const Unit& unit, std::string& name) -> Module*;
auto IsImportedType(const Unit& unit, const std::string& name) -> bool;
auto HasScopeItem(const Unit& unit, const std::string& name) -> bool;

} // namespace Agni

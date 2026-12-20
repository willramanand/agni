#ifndef AGNI_SRC_SEMA_IMPORTED_SYMBOLS_H_
#define AGNI_SRC_SEMA_IMPORTED_SYMBOLS_H_

#include <string>

#include "model/Unit.hpp"

namespace Agni {

struct Module;
struct Program;

// Explicit bindings take precedence over path-based imports.
const Unit::ImportedSymbol* FindImportedSymbol(const Unit& unit,
                                               const std::string& name);
// On success replace the alias with the interface's declared name.
Module* FindImportedInterface(const Program& program, const Unit& unit,
                              std::string& name);
bool IsImportedType(const Unit& unit, const std::string& name);
bool HasScopeItem(const Unit& unit, const std::string& name);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_IMPORTED_SYMBOLS_H_

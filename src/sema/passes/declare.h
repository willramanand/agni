#ifndef AGNI_SRC_SEMA_PASSES_DECLARE_H_
#define AGNI_SRC_SEMA_PASSES_DECLARE_H_

#include <map>
#include <string>

#include "source/span.h"

namespace crux {

struct Function;
struct Program;
struct Unit;
class CSymbolTable;
class DeclarationRecovery;

// Shared only across the declaration and signature passes. A lifted literal
// inherits its lexical parent's resolved bounds, even after AST replay.
struct LexicalBinder {
  const Function* parent = nullptr;
  bool bounds_ready = false;
};
using LexicalBinders = std::map<const Function*, LexicalBinder>;

void RegisterHydratedSymbols(Unit& unit, CSymbolTable& symbols);

// One module namespace survives through conformance statement preparation.
// The caller keeps the unit's arena active until both stages complete.
class UnitDeclarations {
 public:
  UnitDeclarations(Program& program, Unit& unit, DeclarationRecovery& recovery)
      : program_(program), unit_(unit), recovery_(recovery) {}
  void DeclareItems();
  void DeclareFunctions(LexicalBinders& lexical_binders, CSymbolTable& symbols);

 private:
  void DeclareName(const std::string& name, Span span, bool placeholder);
  Program& program_;
  Unit& unit_;
  DeclarationRecovery& recovery_;
  // A parser placeholder yields to the first real declaration (D227).
  std::map<std::string, bool> names_;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_DECLARE_H_

#ifndef AGNI_SRC_SEMA_PASSES_DECLARE_H_
#define AGNI_SRC_SEMA_PASSES_DECLARE_H_

#include <map>

namespace crux {

struct Function;
struct Program;
class CSymbolTable;
class DeclarationRecovery;

// Shared only across the declaration and signature passes. A lifted literal
// inherits its lexical parent's resolved bounds, even after AST replay.
struct LexicalBinder {
  const Function* parent = nullptr;
  bool bounds_ready = false;
};
using LexicalBinders = std::map<const Function*, LexicalBinder>;

class PhaseUnits;
void DeclareProgram(Program& program, const PhaseUnits& phase_units,
                    DeclarationRecovery& recovery,
                    LexicalBinders& lexical_binders, CSymbolTable& c_symbols);
}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_DECLARE_H_

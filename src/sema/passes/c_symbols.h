#ifndef AGNI_SRC_SEMA_PASSES_C_SYMBOLS_H_
#define AGNI_SRC_SEMA_PASSES_C_SYMBOLS_H_

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

#include "source/span.h"

namespace crux {

struct BuiltinAnnotation;
struct Function;
struct GlobalDeclaration;
struct Unit;

// Owned by one declaration/signature pass. Registrations retain function
// indices because specialization can grow the module's function vector.
// Compare imports in registration order once every signature is resolved.
class CSymbolTable {
 public:
  static std::string LinkName(const std::vector<BuiltinAnnotation>& annotations,
                              const std::string& name);
  static void CheckLocalAbi(Unit& unit, const Function& function);
  static void CheckGenericExport(Unit& unit, const Function& function);
  void RegisterFunction(Unit& unit, const Function& function);
  void RegisterHydratedFunction(Unit& unit, size_t index);
  void RegisterGlobal(Unit& unit, const GlobalDeclaration& global);
  void CheckSignatures() const;

 private:
  struct Symbol {
    std::string module;
    Unit* unit = nullptr;
    size_t function = 0;
  };
  struct Twin {
    Unit* unit;
    size_t function;
    Symbol first;
  };
  void Register(Unit& unit, const std::string& name, Span span, bool plain,
                const std::string& what, bool imported, size_t function,
                const std::vector<BuiltinAnnotation>& annotations);

  std::unordered_map<std::string, Symbol> symbols_;
  std::vector<Twin> twins_;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_C_SYMBOLS_H_

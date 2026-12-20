#ifndef AGNI_SRC_SEMA_PASSES_C_SYMBOLS_H_
#define AGNI_SRC_SEMA_PASSES_C_SYMBOLS_H_

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

#include "sema/passes/declaration_recovery.h"
#include "source/Span.hpp"

namespace Agni {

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
  [[nodiscard]] static SemaBailKind CheckLocalAbi(Unit& unit,
                                                  const Function& function);
  [[nodiscard]] static SemaBailKind CheckGenericExport(
      Unit& unit, const Function& function);
  [[nodiscard]] SemaBailKind RegisterFunction(Unit& unit,
                                              const Function& function);
  [[nodiscard]] SemaBailKind RegisterHydratedFunction(Unit& unit, size_t index);
  [[nodiscard]] SemaBailKind RegisterGlobal(Unit& unit,
                                            const GlobalDeclaration& global);
  [[nodiscard]] SemaBailKind CheckSignatures() const;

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
  [[nodiscard]] SemaBailKind Register(
      Unit& unit, const std::string& name, Span span, bool plain,
      const std::string& what, bool imported, size_t function,
      const std::vector<BuiltinAnnotation>& annotations);

  std::unordered_map<std::string, Symbol> symbols_;
  std::vector<Twin> twins_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_C_SYMBOLS_H_

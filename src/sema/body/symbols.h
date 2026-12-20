#ifndef AGNI_SRC_SEMA_BODY_SYMBOLS_H_
#define AGNI_SRC_SEMA_BODY_SYMBOLS_H_

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "analysis/ResolutionIndex.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Unit;
struct Source;
struct Type;
struct Constant;
struct GlobalDeclaration;
class BindingScopes;

// One table belongs to one checker and source buffer. Entering a closure
// changes the active scopes without resetting IDs or declaration links.
class BodySymbols {
 public:
  BodySymbols(Program& program, Unit& unit, Source& source,
              BindingScopes& scopes)
      : program_(program), unit_(unit), source_(source), scopes_(scopes) {}
  BodySymbols(const BodySymbols&) = delete;
  BodySymbols& operator=(const BodySymbols&) = delete;

  // Copy only the module maps and cursor. The worker does not inherit
  // references recorded for the parent checker.
  void InitializeWorkerFrom(const BodySymbols& parent);
  int FreshId(Span span);
  int NextId() const noexcept { return next_id_; }
  // Used only while restoring unchanged constants or committing a body draft.
  int& SerialCursor() noexcept { return next_id_; }
  int Bind(const std::string& name, const Type& type, bool mut, Span span,
           WideConstant constant = {},
           std::optional<double> floating_constant = {});
  void BindForeign(const GlobalDeclaration& global);
  void BindStatic(const GlobalDeclaration& global, const std::string& name,
                  Span span);
  void RecordConstant(const Constant& constant);
  bool IsForeign(int id) const { return foreign_symbols_.contains(id); }
  const GlobalDeclaration* GlobalFor(int id) const;
  const Constant* ConstantFor(int id) const;
  const SymbolReference* DeclarationFor(int id) const;

 private:
  void IndexBinding(const std::string& name, const Type& type, bool mut,
                    Span span, int id);
  Program& program_;
  Unit& unit_;
  Source& source_;
  BindingScopes& scopes_;
  int next_id_ = 0;
  std::unordered_set<int> foreign_symbols_;
  std::unordered_set<int> static_symbols_;
  std::unordered_map<int, const GlobalDeclaration*> global_decls_by_symbol_;
  std::unordered_map<int, const Constant*> constant_decls_by_symbol_;
  std::map<int, SymbolReference> binding_declarations_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_SYMBOLS_H_

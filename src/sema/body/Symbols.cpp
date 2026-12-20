#include "sema/body/Symbols.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/References.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/WorkerContext.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni {

// Local symbol ids are per module (one Checker per unit) and stored as int:
// checked, so a module can never wrap them (a module of at most
// source_size_limit() bytes stays far below).
int BodySymbols::FreshId(Span span) {
  if (auto* ctx = active_body_ctx; ctx && ctx->result) {
    const int32_t id = ctx->result->AllocSymbol();
    if (id < 0 || ctx->result->symbol_budget_exhausted) {
      DeferNonInstanceTask();
      return -1;
    }
    return id;
  }
  if (next_id_ == INT32_MAX) {
    RecordThreadStop(
        source_, "E0002",
        "module has more than 2^31 - 1 local bindings and temporaries", span);
    return -1;
  }
  return next_id_++;
}
// R6a.7 slice 4: an `extern C let / var` binds at module scope beside the
// constants; a Name naming it carries the C symbol as link_name (lowering: an
// external global).
void BodySymbols::BindForeign(const GlobalDeclaration& g) {
  auto& scope = scopes_.ModuleScope();
  if (scope.contains(g.m_Name)) {
    RecordThreadStop(source_, "E0101", "duplicate module item '" + g.m_Name + "'",
                     g.m_Span);
    return;
  }
  const int id = FreshId(g.m_Span);
  if (HasThreadBail() || id < 0) {
    return;
  }
  scope[g.m_Name] = {g.m_Type, id,  g.m_MutableBinding, {}, {}, g.m_LinkName,
                   false,  true};
  foreign_symbols_.insert(id);
  global_decls_by_symbol_[id] = &g;
}
// H4.3: a `static` binds at module scope, never assignable; a Name naming it
// carries its global as link_name (lowering: the defining CGU's global, else a
// hidden declaration). `name` = the local spelling: the declaration's own, or
// an `import m::NAME` (HX1.4).
void BodySymbols::BindStatic(const GlobalDeclaration& g,
                             const std::string& name, Span span) {
  auto& scope = scopes_.ModuleScope();
  if (scope.contains(name)) {
    RecordThreadStop(source_, "E0101", "duplicate module item '" + name + "'",
                     span);
    return;
  }
  const int id = FreshId(span);
  if (HasThreadBail() || id < 0) {
    return;
  }
  scope[name] = {g.m_Type, id, false, {}, {}, g.m_LinkName};
  static_symbols_.insert(id);
  global_decls_by_symbol_[id] = &g;
}

int BodySymbols::Bind(const std::string& name, const Type& type, bool mut,
                      Span span, WideConstant constant,
                      std::optional<double> floating_constant) {
  if (type.m_Name == "void") {
    RecordThreadStop(source_, "E0102", "void cannot be used as a value type",
                     span);
    return -1;
  }
  if (scopes_.Current().contains(name)) {
    RecordThreadStop(
        source_,
        diagnostic_rules::with_subject(
            source_, "E0101",
            "duplicate name in the same block: '" + name + "'", span,
            DuplicateBinding{name}));
    return -1;
  }
  int id = FreshId(span);
  if (HasThreadBail() || id < 0) {
    return -1;
  }
  scopes_.Current()[name] = {
      type, id, mut, std::move(constant), floating_constant, {}};
  IndexBinding(name, type, mut, span, id);
  return id;
}
void BodySymbols::IndexBinding(const std::string& name, const Type& type,
                               bool mut, Span span, int id) {
  if (!program_.m_Resolutions) {
    return;
  }
  if (scopes_.Size() == 1) {
    for (const auto& constant : unit_.m_Module.m_Constants) {
      if (constant.m_Name == name) {
        binding_declarations_[id] = Describe(unit_, constant);
      }
    }
    return;
  }
  const auto at = IdentifierSpan(source_.m_Text, span, name);
  if (at.m_End <= at.m_Start) {
    return;
  }
  SymbolReference declaration;
  declaration.m_Kind = SymbolReference::Kind::Local;
  declaration.m_Target = source_.m_Path;
  declaration.m_Declaration = at;
  declaration.m_Detail = std::string(mut ? "var " : "let ") + name + ": " +
                       DisplayDiagnosticType(program_, type);
  IndexLink(program_, source_, at, declaration);
  binding_declarations_[id] = std::move(declaration);
}

void BodySymbols::InitializeWorkerFrom(const BodySymbols& parent) {
  foreign_symbols_ = parent.foreign_symbols_;
  static_symbols_ = parent.static_symbols_;
  global_decls_by_symbol_ = parent.global_decls_by_symbol_;
  constant_decls_by_symbol_ = parent.constant_decls_by_symbol_;
  next_id_ = parent.next_id_;
}
void BodySymbols::RecordConstant(const Constant& constant) {
  constant_decls_by_symbol_[constant.m_Symbol] = &constant;
}
const Constant* BodySymbols::ConstantFor(int id) const {
  const auto found = constant_decls_by_symbol_.find(id);
  return found == constant_decls_by_symbol_.end() ? nullptr : found->second;
}
const GlobalDeclaration* BodySymbols::GlobalFor(int id) const {
  const auto found = global_decls_by_symbol_.find(id);
  return found == global_decls_by_symbol_.end() ? nullptr : found->second;
}
const SymbolReference* BodySymbols::DeclarationFor(int id) const {
  const auto found = binding_declarations_.find(id);
  return found == binding_declarations_.end() ? nullptr : &found->second;
}

}  // namespace Agni

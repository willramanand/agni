#include "partition/instance_queries.h"

#include <algorithm>
#include <string>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "partition/reachability.h"
#include "platform/Environment.hpp"
#include "sema/instance_types.h"

namespace Agni {

// AGNI_INTERNAL_RECHECK_INSTANCES: default = on (L4.3 verdict-cache gated);
// "off"/"0" = disable recheck; "1"/"fault" = force recheck bypassing partition
// memo/noop ("fault" also breaks the first instance's substitution so tests see
// the recheck fire).
const std::string& RecheckMode() {
  static const std::string kMode = [] {
    auto value = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
    if (!value || !*value) {
      return std::string();
    }
    return **value == "1" || **value == "fault" ? **value : std::string();
  }();
  return kMode;
}
bool RecheckDisabled() {
  static const bool kDisabled = [] {
    auto value = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
    return value && *value && (**value == "off" || **value == "0");
  }();
  return kDisabled;
}

namespace {
int MaxSymbolInStmt(const Stmt& s);
int MaxSymbolInExpr(const Expr& e) {
  int m = e.kind == Expr::Variant ? -1 : e.symbol;
  for (const auto& a : e.args) {
    if (a) {
      m = std::max(m, MaxSymbolInExpr(*a));
    }
  }
  for (const auto& arm : e.arms) {
    for (int sym : arm->symbols) {
      m = std::max(m, sym);
    }
    if (arm->guard) {
      m = std::max(m, MaxSymbolInExpr(*arm->guard));
    }
    if (arm->expr) {
      m = std::max(m, MaxSymbolInExpr(*arm->expr));
    }
    if (arm->body) {
      m = std::max(m, MaxSymbolInStmt(*arm->body));
    }
  }
  return m;
}
int MaxSymbolInStmt(const Stmt& s) {
  int m = s.symbol;
  for (const E* e : {&s.expr, &s.condition, &s.place}) {
    if (*e) {
      m = std::max(m, MaxSymbolInExpr(**e));
    }
  }
  for (const auto& child : s.statements) {
    if (child) {
      m = std::max(m, MaxSymbolInStmt(*child));
    }
  }
  for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
    if (*child) {
      m = std::max(m, MaxSymbolInStmt(**child));
    }
  }
  if (s.expr) {
    for (const auto& arm : s.expr->arms) {
      if (arm->body) {
        m = std::max(m, MaxSymbolInStmt(*arm->body));
      }
    }
  }
  return m;
}
}  // namespace
int MaxSymbolInFn(const Function& f) {
  int m = -1;
  for (const auto& p : f.parameters) {
    m = std::max(m, p.symbol);
  }
  if (f.body) {
    m = std::max(m, MaxSymbolInStmt(*f.body));
  }
  return m;
}
bool CanQueryStorageLayout(const Program& program, const Type& t, int depth) {
  if (depth > 32 || IsConstArgument(t) || TypeMentionsAnyParameter(t)) {
    return false;
  }
  if (t.slice() || t.interface_reference() || t.owned_closure() ||
      t.reference() || t.form == Type::Owner || t.pointer() || t.fn_pointer() ||
      t.null_niche() || t.form == Type::Interface) {
    return true;
  }
  if (t.form == Type::Array) {
    return t.length == Type::unsized || !t.element ||
           CanQueryStorageLayout(program, *t.element, depth + 1);
  }
  if (t.form == Type::Optional) {
    return t.element && CanQueryStorageLayout(program, *t.element, depth + 1);
  }
  if (t.form == Type::Result) {
    return t.element && t.error &&
           CanQueryStorageLayout(program, *t.element, depth + 1) &&
           CanQueryStorageLayout(program, *t.error, depth + 1);
  }
  if (t.form == Type::Parameter) {
    return false;
  }
  if (t.name == "void" || t.bits() > 0 || t.simd()) {
    return true;
  }
  return program.nominal_layouts && program.nominal_layouts->contains(t.name);
}

}  // namespace Agni

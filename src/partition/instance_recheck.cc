#include "partition/instance_recheck.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "base/origin_work.h"
#include "borrow/check.h"
#include "model/ast.h"
#include "model/display.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "partition/instance_queries.h"
#include "partition/instance_walk.h"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

namespace {

enum class BodyKind { kInstance, kExpansion };

struct ResidueCheck {
  const Program& program;
  Source& source;
  const Function& function;
  BodyKind kind;

  void CheckType(const Type& type, Span span) const {
    if (TypeMentionsAnyParameter(type)) {
      const char* prefix = kind == BodyKind::kInstance
                               ? "internal compiler error: instance '"
                               : "internal compiler error: expanded fn '";
      source.fail("E9000",
                  prefix + function.link_name + "' keeps a type parameter in " +
                      display_diagnostic_type(program, type) +
                      " after substitution; please report",
                  span);
    }
  }

  void operator()(const Expr& expr) const {
    CheckType(expr.type, expr.span);
    if (kind == BodyKind::kInstance && expr.kind == Expr::Cast) {
      CheckType(expr.cast_type, expr.span);
    }
  }

  void operator()(const Stmt& stmt) const {
    if (stmt.kind == Stmt::ConstFor && stmt.body) {
      source.fail("E9000",
                  kind == BodyKind::kInstance
                      ? "internal compiler error: unexpanded `const for` "
                        "survived instantiation"
                      : "internal compiler error: unexpanded `const for` "
                        "survived concrete expansion",
                  stmt.span);
    }
    CheckType(stmt.type, stmt.span);
    if (kind == BodyKind::kInstance && stmt.annotation) {
      CheckType(*stmt.annotation, stmt.span);
    }
  }
};

}  // namespace

void RecheckInstances(Program& program, const Partition& result,
                      std::span<const uint8_t> need_recheck,
                      uint64_t* borrow_work, OriginCounters counters) {
  if (RecheckDisabled()) {
    return;
  }
  const auto recheck_borrows =
      instance_borrow_checker(program, borrow_work, counters);
  auto check = [&](Function& function, size_t unit, BodyKind kind) {
    const ResidueCheck visit{program, *program.units[unit]->source, function,
                             kind};
    if (kind == BodyKind::kInstance) {
      visit.CheckType(function.result, function.span);
      for (const auto& parameter : function.parameters) {
        visit.CheckType(parameter.type, function.span);
      }
    }
    if (function.body) {
      WalkStmt(*function.body, visit);
    }
    // The async transform rewrites the body after checking. Only the original
    // body shape can be checked again for borrows.
    if (!function.async_op) {
      recheck_borrows(unit, function);
    }
  };
  for (size_t i = 0; i < result.instances.size(); ++i) {
    if (i < need_recheck.size() && !need_recheck[i]) {
      continue;
    }
    auto& function = *result.instances[i];
    if (!function.async_body) {
      check(function, result.instance_units[i], BodyKind::kInstance);
    }
  }
  for (size_t i = 0; i < result.expanded_functions.size(); ++i) {
    check(*result.expanded_functions[i], result.expanded_units[i],
          BodyKind::kExpansion);
  }
}

}  // namespace crux

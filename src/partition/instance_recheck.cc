#include "partition/instance_recheck.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

#include "base/OriginWork.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/instance_queries.h"
#include "partition/instance_walk.h"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {

enum class BodyKind { kInstance, kExpansion };

struct ResidueCheck {
  const Program& program;
  Source& source;
  const Function& function;
  BodyKind kind;
  bool* failed = nullptr;

  void CheckType(const Type& type, Span span) const {
    if (failed && *failed) {
      return;
    }
    if (TypeMentionsAnyParameter(type)) {
      const char* prefix = kind == BodyKind::kInstance
                               ? "internal compiler error: instance '"
                               : "internal compiler error: expanded fn '";
      std::string message = prefix + function.link_name +
                            "' keeps a type parameter in " +
                            display_diagnostic_type(program, type) +
                            " after substitution; please report";
      RecordFailure(source,
                    Diagnostic{"E9000", std::move(message), span,
                               source.Locate(span)});
      if (failed) {
        *failed = true;
      }
    }
  }

  void operator()(const Expr& expr) const {
    if (failed && *failed) {
      return;
    }
    CheckType(expr.type, expr.span);
    if (kind == BodyKind::kInstance && expr.kind == Expr::Cast) {
      CheckType(expr.cast_type, expr.span);
    }
  }

  void operator()(const Stmt& stmt) const {
    if (failed && *failed) {
      return;
    }
    if (stmt.kind == Stmt::ConstFor && stmt.body) {
      std::string message =
          kind == BodyKind::kInstance
              ? "internal compiler error: unexpanded `const for` "
                "survived instantiation"
              : "internal compiler error: unexpanded `const for` "
                "survived concrete expansion";
      RecordFailure(source,
                    Diagnostic{"E9000", std::move(message), stmt.span,
                               source.Locate(stmt.span)});
      if (failed) {
        *failed = true;
      }
      return;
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
  bool failed = false;
  auto check = [&](Function& function, size_t unit, BodyKind kind) {
    const ResidueCheck visit{program, *program.units[unit]->source, function,
                             kind, &failed};
    if (kind == BodyKind::kInstance) {
      visit.CheckType(function.result, function.span);
      for (const auto& parameter : function.parameters) {
        visit.CheckType(parameter.type, function.span);
      }
    }
    if (!failed && function.body) {
      WalkStmt(*function.body, visit);
    }
    if (failed) {
      return;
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
      if (failed) {
        return;
      }
    }
  }
  for (size_t i = 0; i < result.expanded_functions.size(); ++i) {
    check(*result.expanded_functions[i], result.expanded_units[i],
          BodyKind::kExpansion);
    if (failed) {
      return;
    }
  }
}

}  // namespace Agni

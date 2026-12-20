#include "partition/InstanceRecheck.hpp"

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
#include "partition/InstanceQueries.hpp"
#include "partition/InstanceWalk.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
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
      std::string message = prefix + function.m_LinkName +
                            "' keeps a type parameter in " +
                            DisplayDiagnosticType(program, type) +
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
    CheckType(expr.m_Type, expr.m_Span);
    if (kind == BodyKind::kInstance && expr.m_Kind == Expr::Kind::Cast) {
      CheckType(expr.m_CastType, expr.m_Span);
    }
  }

  void operator()(const Stmt& stmt) const {
    if (failed && *failed) {
      return;
    }
    if (stmt.m_Kind == Stmt::Kind::ConstFor && stmt.m_Body) {
      std::string message =
          kind == BodyKind::kInstance
              ? "internal compiler error: unexpanded `const for` "
                "survived instantiation"
              : "internal compiler error: unexpanded `const for` "
                "survived concrete expansion";
      RecordFailure(source,
                    Diagnostic{"E9000", std::move(message), stmt.m_Span,
                               source.Locate(stmt.m_Span)});
      if (failed) {
        *failed = true;
      }
      return;
    }
    CheckType(stmt.m_Type, stmt.m_Span);
    if (kind == BodyKind::kInstance && stmt.m_Annotation) {
      CheckType(*stmt.m_Annotation, stmt.m_Span);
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
      InstanceBorrowChecker(program, borrow_work, counters);
  bool failed = false;
  auto check = [&](Function& function, size_t unit, BodyKind kind) {
    const ResidueCheck visit{program, *program.m_Units[unit]->m_Source, function,
                             kind, &failed};
    if (kind == BodyKind::kInstance) {
      visit.CheckType(function.m_Result, function.m_Span);
      for (const auto& parameter : function.m_Parameters) {
        visit.CheckType(parameter.m_Type, function.m_Span);
      }
    }
    if (!failed && function.m_Body) {
      WalkStmt(*function.m_Body, visit);
    }
    if (failed) {
      return;
    }
    // The async transform rewrites the body after checking. Only the original
    // body shape can be checked again for borrows.
    if (!function.m_AsyncOp) {
      recheck_borrows(unit, function);
    }
  };
  for (size_t i = 0; i < result.instances.size(); ++i) {
    if (i < need_recheck.size() && !need_recheck[i]) {
      continue;
    }
    auto& function = *result.instances[i];
    if (!function.m_AsyncBody) {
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

#pragma once

#include "borrow/Results.hpp"
#include "model/Ast.hpp"
#include "source/Span.hpp"

#include <optional>
#include <vector>

namespace Agni
{

struct Diagnostic;
struct Function;
struct IntegerGuards;
struct LintTargets;
struct LocalUses;
struct Program;
struct Source;
struct SourceIndex;
struct Unit;
struct UnitRules;

void CheckCountingFor(const Source& source, const Stmt& st, std::vector<Diagnostic>& out);
void CheckLossyCastExpr(const Program& program, const Source& source, const SourceIndex& index,
                        const IntegerGuards& integerGuards, const Expr& e, std::vector<Diagnostic>& out);
void CheckDiscardedErrorExpr(const Program& program, const Unit& unit, const Source& source, const SourceIndex& index,
                             LintTargets& targets, UnitRules& rules, const std::vector<Span>& mergedInactive,
                             const LocalUses& usedSymbols, const Expr& e, Span statement);
void CheckNeedlessDiscardStmt(const Program& program, const Source& source, const SourceIndex& index, UnitRules& rules,
                              const std::vector<Span>& mergedInactive, Function* genericFunction,
                              std::optional<BorrowResults::Storage>& resultStorage, Span currentFnSpan, const Stmt& st);
void CheckRedundantReturnMoveExpr(const Source& source, const SourceIndex& index, UnitRules& rules,
                                  const std::vector<Span>& mergedInactive, Span currentFnSpan, const E& rootExpr,
                                  Span statement);
void CheckReceiverViewFn(const Program& program, const Source& source, const SourceIndex& index, const Function& f,
                         std::vector<Diagnostic>& out);

} // namespace Agni

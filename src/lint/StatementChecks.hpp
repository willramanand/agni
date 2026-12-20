#pragma once

#include "borrow/Results.hpp"
#include "model/Ast.hpp"
#include "source/Span.hpp"

#include <optional>
#include <vector>

namespace Agni {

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

void check_counting_for(const Source& source, const Stmt& st, std::vector<Diagnostic>& out);
void check_lossy_cast_expr(const Program& program, const Source& source, const SourceIndex& index,
                           const IntegerGuards& integer_guards, const Expr& e,
                           std::vector<Diagnostic>& out);
void check_discarded_error_expr(const Program& program, const Unit& unit, const Source& source,
                                const SourceIndex& index, LintTargets& targets, UnitRules& rules,
                                const std::vector<Span>& merged_inactive,
                                const LocalUses& used_symbols, const Expr& e, Span statement);
void check_needless_discard_stmt(const Program& program, const Source& source,
                                 const SourceIndex& index, UnitRules& rules,
                                 const std::vector<Span>& merged_inactive,
                                 Function* generic_function,
                                 std::optional<borrow_results::Storage>& result_storage,
                                 Span current_fn_span, const Stmt& st);
void check_redundant_return_move_expr(const Source& source, const SourceIndex& index,
                                      UnitRules& rules, const std::vector<Span>& merged_inactive,
                                      Span current_fn_span, const E& root_expr, Span statement);
void check_receiver_view_fn(const Program& program, const Source& source, const SourceIndex& index,
                            const Function& f, std::vector<Diagnostic>& out);

} // namespace Agni

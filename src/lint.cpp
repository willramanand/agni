// Optional project lints for `agni check --lint` and the editor.
// W0920 (D-C219): counting C-style `for` that `for (i in a..b)` says the same way.
// W0921 (D935): redundant `x as T` cast.
// W0922 (D1105): unused explicit `import`.
// W0923-W0929: bad-practice and receiver-view lints suppressed by intentionality comments/docs.

#include "lint/lint.h"

#include "borrow/Results.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/Capabilities.hpp"
#include "lint/CallableHygiene.hpp"
#include "lint/DeclarationRules.hpp"
#include "lint/IntegerBounds.hpp"
#include "lint/LocalUses.hpp"
#include "lint/SafetyComments.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/StatementChecks.hpp"
#include "lint/UnitDeclarations.hpp"
#include "lint/UnitRules.hpp"
#include "lint_policy.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <expected>
#include <array>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni {
namespace {

struct Linter {
    LintTargets& targets;
    UnitRules& rules;
    const Unit& unit;
    const Program& program;
    const Source& source;
    const SourceIndex& index;
    const std::unordered_set<const Function*>& conformance_fns;
    std::vector<Span> merged_inactive;
    std::vector<Diagnostic>& out;
    LocalUses used_symbols;
    Span current_fn_span = {};
    bool check_safety = false;
    const Function* enclosing = nullptr;
    Function* generic_function = nullptr;
    std::optional<BorrowResults::Storage> result_storage = {};
    std::optional<const Function*> slice_empty = {}, option_ok_or = {};
    size_t loop_depth = 0;
    IntegerGuards integer_guards = {};
    const bool quality_enabled = std::any_of(
        rules.policy.settings.begin() + static_cast<size_t>(Idiom::unnecessary_mutability),
        rules.policy.settings.end(),
        [](const auto& setting) { return setting.level != LintLevel::Off; });

    bool is_inactive(Span s) const {
        return span_is_inactive(merged_inactive, s);
    }

    bool used_in_inactive_block(std::string_view name) const {
        const auto it = index.code_words.find(name);
        if (it == index.code_words.end()) {
            return false;
        }
        for (const auto& s : it->second) {
            if (s.m_Start >= current_fn_span.m_Start && s.m_End <= current_fn_span.m_End &&
                is_inactive(s)) {
                return true;
            }
        }
        return false;
    }

    void emit(std::string code, std::string message, Span span,
              std::optional<std::string> fix = std::nullopt) {
        Diagnostic d;
        d.m_Code = std::move(code);
        d.m_Message = std::move(message);
        d.m_Span = span;
        d.m_Location = source.Locate(d.m_Span);
        d.m_Fix = std::move(fix);
        out.push_back(std::move(d));
    }

    void counting_for(const Stmt& st) {
        check_counting_for(source, st, out);
    }

    void check_unused_binding(std::string_view name, int symbol, Span stmt_span, Span id_span) {
        if (name.empty() || name[0] == '_' || name[0] == '$' || symbol < 0 ||
            used_symbols.contains(symbol) || used_in_inactive_block(name)) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kUnusedVarWords = {
            "unused", "keep",  "kept",        "guard", "raii",  "drop",
            "hold",   "alive", "placeholder", "todo",  "fixme", "debug",
        };
        if (has_intentional_comment(source, index, stmt_span, "W0923", "unused_variable",
                                    kUnusedVarWords)) {
            return;
        }
        std::optional<std::string> fix;
        if (text_of(source, id_span) == name) {
            fix = "_" + std::string(name);
        }
        emit("W0923", "unused variable `" + std::string(name) + "`", id_span, std::move(fix));
    }

    void check_lossy_cast(const Expr& e) {
        check_lossy_cast_expr(program, source, index, integer_guards, e, out);
    }

    void check_discarded_error(const Expr& e, Span statement) {
        check_discarded_error_expr(program, unit, source, index, targets, rules, merged_inactive,
                                   used_symbols, e, statement);
    }

    void check_needless_discard(const Stmt& st) {
        check_needless_discard_stmt(program, source, index, rules, merged_inactive,
                                    generic_function, result_storage, current_fn_span, st);
    }

    void check_redundant_return_move(const E& root_expr, Span statement) {
        check_redundant_return_move_expr(source, index, rules, merged_inactive, current_fn_span,
                                         root_expr, statement);
    }

#include "lint_idioms.inc"
#include "lint_quality.inc"
    // A continuing arm cannot export its own bounds. The negated predicate of
    // an unconditional early exit dominates the rest of this block.
    void visit_guard(const Stmt& st) {
        const auto before = integer_guards;
        lambda(st.m_Condition.Get(), st.m_Span);
        integer_guards.add(*st.m_Condition, true);
        stmt(st.m_Body.Get());
        integer_guards = before;
        integer_guards.add(*st.m_Condition, false);
        stmt(st.m_Otherwise.Get());
        integer_guards = before;
        if (!st.m_Otherwise && st.m_Body && stmt_terminates(source, *st.m_Body)) {
            integer_guards.add(*st.m_Condition, false);
        } else {
            integer_guards.invalidate_writable();
        }
    }

    void stmt(const Stmt* st, bool restrictions_only = false) {
        if (!st) {
            return;
        }
        if (!restrictions_only && st->m_Kind == Stmt::Kind::If && plain_guard(st->m_Condition.Get())) {
            visit_guard(*st);
            return;
        }
        if (integer_guards.size == 0 && !st->m_RangeFor) {
            visit_statement(st, restrictions_only);
            integer_guards.size = 0;
            remember_assertion(*st, restrictions_only);
            return;
        }
        const bool simple =
            st->m_Kind == Stmt::Kind::Return || st->m_Kind == Stmt::Kind::Binding || st->m_Kind == Stmt::Kind::Expression ||
            (st->m_Kind == Stmt::Kind::Assign && st->m_Place && st->m_Place->m_Kind == Expr::Kind::Name);
        if (simple) {
            Touched effects;
            effects.expr(st->m_Expr.Get());
            if (effects.calls || !effects.names.empty() ||
                (st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Match)) {
                integer_guards.invalidate_writable();
            }
        } else if (st->m_Kind != Stmt::Kind::Block || st->m_UnsafeBlock || st->m_RangeFor || st->m_ForIn) {
            integer_guards.invalidate_writable();
        }
        const auto before = integer_guards;
        RangeBounds range;
        if (!restrictions_only && st->m_RangeFor && range.read(*st)) {
            range.outer = integer_guards.ranges;
            integer_guards.ranges = &range;
        }
        visit_statement(st, restrictions_only);
        integer_guards = before;
        if (!simple || st->m_Kind == Stmt::Kind::Assign) {
            integer_guards.invalidate_writable();
        }
        remember_assertion(*st, restrictions_only);
    }

    void remember_assertion(const Stmt& st, bool restrictions_only) {
        if (restrictions_only || st.m_Kind != Stmt::Kind::Expression || !st.m_Expr ||
            st.m_Expr->m_Kind != Expr::Kind::PointerMethod || st.m_Expr->m_Text != "assert" ||
            st.m_Expr->m_Args.empty() || !plain_guard(st.m_Expr->m_Args.front().Get())) {
            return;
        }
        integer_guards.add(*st.m_Expr->m_Args.front(), true);
    }

    void visit_statement(const Stmt* st, bool restrictions_only) {
        if (!st) {
            return;
        }
        if (rules.unsafe != LintLevel::Off && st->m_UnsafeBlock && !is_inactive(st->m_Span) &&
            text_of(source, st->m_Span).starts_with("unsafe")) {
            Diagnostic d;
            d.m_Span = {st->m_Span.m_Start, st->m_Span.m_Start + 6};
            d.m_Message = "explicit `unsafe` block in checked source";
            rules.report(std::move(d), diagnostic_rules::explicit_unsafe_block, rules.unsafe,
                         st->m_Span, current_fn_span);
        }
        if (!restrictions_only && st->m_Kind == Stmt::Kind::For) {
            if (rules.policy.generated || !manual_index(*st)) {
                counting_for(*st);
            }
        } else if (st->m_Kind == Stmt::Kind::Discard && rules.discard != LintLevel::Off &&
                   (!restrictions_only || !permits_prose(rules.discard))) {
            check_needless_discard(*st);
        } else if (rules.move != LintLevel::Off &&
                   (!restrictions_only || !permits_prose(rules.move)) &&
                   (st->m_Kind == Stmt::Kind::Return ||
                    (st->m_Kind == Stmt::Kind::Expression && st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Try &&
                     st->m_Expr->m_Text == "$return"))) {
            check_redundant_return_move(st->m_Expr, st->m_Span);
        } else if (!restrictions_only && st->m_Kind == Stmt::Kind::Binding && !st->m_DestructureEnd) {
            Span search = st->m_Span;
            if (st->m_Expr && st->m_Expr->m_Span.m_Start > search.m_Start &&
                st->m_Expr->m_Span.m_Start < search.m_End) {
                search.m_End = st->m_Expr->m_Span.m_Start;
            }
            if (!st->m_DestructurePart) {
                const Span let_kw =
                    find_ident_span(source, search, st->m_MutableBinding ? "var" : "let");
                if (let_kw.m_End < search.m_End &&
                    text_of(source, let_kw) == (st->m_MutableBinding ? "var" : "let")) {
                    search.m_Start = let_kw.m_End;
                }
            }
            check_unused_binding(st->m_Name, st->m_Symbol, st->m_Span,
                                 find_ident_span(source, search, st->m_Name));
        } else if (!restrictions_only && st->m_Kind == Stmt::Kind::IfLet) {
            Span search = st->m_Span;
            if (st->m_Condition && st->m_Condition->m_Span.m_Start > search.m_Start &&
                st->m_Condition->m_Span.m_Start < search.m_End) {
                search.m_End = st->m_Condition->m_Span.m_Start;
            }
            const Span let_kw = find_ident_span(source, search, "let");
            if (let_kw.m_End < search.m_End && text_of(source, let_kw) == "let") {
                search.m_Start = let_kw.m_End;
            }
            check_unused_binding(st->m_Name, st->m_Symbol, st->m_Span,
                                 find_ident_span(source, search, st->m_Name));
        } else if (!restrictions_only && st->m_Kind == Stmt::Kind::Block && !st->m_RangeFor && !st->m_ForIn) {
            if (check_safety && st->m_UnsafeBlock && !is_inactive(st->m_Span)) {
                check_unsafe_block_safety(*st);
            }
            static constexpr std::initializer_list<std::string_view> kUnreachWords = {
                "unreachable", "dead",  "stub",     "placeholder", "todo",
                "fixme",       "debug", "fallback", "defensive",   "exhaustive",
            };
            bool ended = false;
            bool warned = false;
            for (size_t i = 0; i < st->m_Statements.size(); ++i) {
                const auto& s = st->m_Statements[i];
                if (!s || is_inactive(s->m_Span)) {
                    continue;
                }
                if (ended) {
                    if (!warned && s->m_Span.m_Start < s->m_Span.m_End && !s->m_DestructureEnd &&
                        !s->m_DestructurePart &&
                        !has_intentional_comment(source, index, s->m_Span, "W0926",
                                                 "unreachable_code", kUnreachWords)) {
                        emit("W0926", "unreachable code after diverging statement", s->m_Span);
                    }
                    // W0926 only concerns the first unreachable statement. A restriction
                    // still applies to the remaining explicitly written source.
                    if (rules.recursion == LintLevel::Off && rules.unsafe == LintLevel::Off &&
                        rules.discard < LintLevel::Error && rules.move < LintLevel::Error) {
                        return;
                    }
                    warned = true;
                    stmt(s.Get(), true);
                    continue;
                }
                if (enclosing && !rules.policy.generated && !st->m_UnsafeBlock &&
                    !condition_gated_block(source, *st)) {
                    const auto* next =
                        i + 1 < st->m_Statements.size() ? st->m_Statements[i + 1].Get() : nullptr;
                    if (next && is_inactive(next->m_Span)) {
                        next = nullptr;
                    }
                    idiom_statement(*s, next);
                    if (quality_enabled) {
                        quality_statement(*s, next);
                    }
                }
                stmt(s.Get());
                if (stmt_terminates(source, *s)) {
                    ended = true;
                }
            }
            return;
        }
        for (const auto& s : st->m_Statements) {
            stmt(s.Get(), restrictions_only);
        }
        const bool loop = quality_enabled && (st->m_Kind == Stmt::Kind::While || st->m_Kind == Stmt::Kind::For);
        loop_depth += loop;
        stmt(st->m_Body.Get(), restrictions_only);
        loop_depth -= loop;
        stmt(st->m_Otherwise.Get(), restrictions_only);
        stmt(st->m_Init.Get(), restrictions_only);
        stmt(st->m_Increment.Get(), restrictions_only);
        lambda(st->m_Expr.Get(), st->m_Span, restrictions_only);
        lambda(st->m_Condition.Get(), st->m_Span, restrictions_only);
        lambda(st->m_Place.Get(), st->m_Span, restrictions_only);
    }

    // SO.2 slice 2: W0921, `x as T` where the argument / returned value already converts to T
    // (same type or lossless widening, D935); the fix is the operand alone.
    void redundant_cast(const Expr& e, Span statement) {
        const auto operand = text_of(source, e.m_Args[0]->m_Span);
        const auto whole = text_of(source, e.m_Span);
        if (operand.empty() || whole.empty()) {
            return;
        }
        Diagnostic d;
        d.m_Span = e.m_Span;
        d.m_Fix = std::string(operand);
        d.m_Message = "redundant `as " + DisplayDiagnosticType(program, e.m_Type) +
                    "`: the value already converts here";
        rules.report(std::move(d), diagnostic_rules::redundant_conversion, rules.conversion,
                     statement, current_fn_span);
    }

    // Match arms hold statement bodies and pattern bindings.
    void lambda(const Expr* e, Span statement, bool restrictions_only = false) {
        if (!e) {
            return;
        }
        if (!restrictions_only && !rules.policy.generated && !is_inactive(e->m_Span)) {
            length_test(*e, statement);
            if (quality_enabled) {
                quality_expression(*e, statement);
            }
            if (e->m_Kind == Expr::Kind::Call) {
                boolean_runs(*e, statement);
            }
            if (e->m_Kind == Expr::Kind::Match) {
                if (enabled(Idiom::manual_try) || enabled(Idiom::nested_success_path)) {
                    result_match(*e, statement);
                }
                nested_pattern(*e, statement);
            }
        }
        if (rules.recursion != LintLevel::Off && enclosing &&
            (e->m_Kind == Expr::Kind::Call || e->m_Kind == Expr::Kind::MethodCall) && !is_inactive(e->m_Span)) {
            // Generic calls point at the template even before concrete specialization.
            // Indirect calls have no direct link identity. Never infer a target from text.
            const bool self = e->m_InstanceCall ? e->m_InstanceCall->m_Generic == enclosing
                                               : !enclosing->m_LinkName.empty() &&
                                                     e->m_LinkName.Str() == enclosing->m_LinkName;
            if (self) {
                Diagnostic d;
                d.m_Span = e->m_Span;
                d.m_Message = "direct recursive call to `" + enclosing->m_Name +
                            "`; this restriction also covers calls with a base case";
                rules.report(std::move(d), diagnostic_rules::direct_recursion, rules.recursion,
                             statement, current_fn_span);
            }
        }
        if (!restrictions_only && e->m_RedundantCast) {
            if (rules.conversion != LintLevel::Off) {
                redundant_cast(*e, statement);
            }
        } else if (!restrictions_only && e->m_Kind == Expr::Kind::Cast) {
            check_lossy_cast(*e);
        } else if (!restrictions_only && e->m_Kind == Expr::Kind::Match) {
            if (rules.error_discard != LintLevel::Off) {
                check_discarded_error(*e, statement);
            }
        }
        if (e->m_Count) {
            lambda(e->m_Count.get(), statement, restrictions_only);
        }
        for (const auto& arm : e->m_Arms) {
            if (!arm) {
                continue;
            }
            for (size_t i = 0;
                 !restrictions_only && i < arm->m_Bindings.size() && i < arm->m_Symbols.size(); ++i) {
                Span id_span = arm->m_Span;
                add_pattern_binding_spans(source, *arm, arm->m_Bindings[i], id_span);
                check_unused_binding(arm->m_Bindings[i], arm->m_Symbols[i], arm->m_Span, id_span);
            }
            lambda(arm->m_Guard.Get(), statement, restrictions_only);
            lambda(arm->m_Expr.Get(), statement, restrictions_only);
            stmt(arm->m_Body.Get(), restrictions_only);
        }
        // Only the right operand can rely on the short-circuit predicate.
        // A call or a write there may invalidate evidence about a mutable value.
        if (!restrictions_only && e->m_Kind == Expr::Kind::Binary && e->m_LinkName.Empty() &&
            (e->m_Text == "&&" || e->m_Text == "||") && e->m_Args.size() == 2 &&
            plain_guard(e->m_Args.front().Get())) {
            const auto& left = *e->m_Args.front();
            const auto* right = e->m_Args.back().Get();
            lambda(&left, statement);
            const auto before = integer_guards;
            if (immutable_guard(left) || plain_guard(right)) {
                integer_guards.add(left, e->m_Text == "&&");
            }
            lambda(right, statement);
            integer_guards = before;
            return;
        }
        for (const auto& a : e->m_Args) {
            lambda(a.Get(), statement, restrictions_only);
        }
    }

    void check_unsafe_block_safety(const Stmt& st) {
        if (st.m_Span.m_Start >= st.m_Span.m_End || st.m_Span.m_End > source.m_Text.size()) {
            return;
        }
        Span header_end = st.m_Span;
        const size_t le = line_end_of(source.m_Text, st.m_Span.m_Start);
        header_end.m_End = std::min(st.m_Span.m_End, le);
        check_safety_target(source, index, st.m_Span, header_end, {}, "unsafe-block",
                            "untagged `unsafe` block; add a `/// SAFETY(<class>): ...` comment",
                            out);
    }

    void check_receiver_view(const Function& f) {
        check_receiver_view_fn(program, source, index, f, out);
    }

    void check_function(Function& f) {
        if (f.m_Instance || f.m_Poisoned || f.m_PartialBody) {
            return;
        }
        current_fn_span = f.m_Span;
        check_receiver_view(f);
        if (!rules.policy.generated && enabled(Idiom::ambiguous_boolean_parameters)) {
            boolean_parameters(f);
        }
        used_symbols.symbols.clear();
        used_symbols.track_mutations =
            !rules.policy.generated && enabled(Idiom::unnecessary_mutability);
        collect_used_symbols_stmt(f.m_Body.Get(), used_symbols);

        const bool skip_params =
            f.m_Builtin || f.m_DefaultBodyTemplate || f.m_CAbi != Function::CAbi::None ||
            !f.m_DestructorTarget.empty() || f.m_ConformanceStatement.has_value() ||
            !f.m_AlsoImplements.empty() || f.m_ConformanceQualifier.HasValue() ||
            f.m_HasDefaultBody || f.m_BoundInterface != nullptr || f.m_DynInterface != nullptr ||
            f.m_AsyncBody != nullptr || conformance_fns.contains(&f);
        if (!skip_params && f.m_Body) {
            static constexpr std::initializer_list<std::string_view> kUnusedParamWords = {
                "unused", "ignored", "ignore",      "callback", "abi",  "signature", "interface",
                "trait",  "stub",    "placeholder", "reserved", "todo", "fixme",     "future",
            };
            for (const auto& p : f.m_Parameters) {
                if (p.m_Name.empty() || p.m_Name == "self" || p.m_Name[0] == '_' || p.m_Name[0] == '$' ||
                    p.m_Symbol < 0 || used_symbols.contains(p.m_Symbol) ||
                    used_in_inactive_block(p.m_Name)) {
                    continue;
                }
                if (has_intentional_comment(source, index, p.m_Span, "W0924", "unused_parameter",
                                            kUnusedParamWords, f.m_Doc)) {
                    continue;
                }
                const Span id_span = find_ident_span(source, p.m_Span, p.m_Name);
                std::optional<std::string> fix;
                if (text_of(source, id_span) == p.m_Name) {
                    fix = "_" + p.m_Name;
                }
                emit("W0924", "unused parameter `" + p.m_Name + "`", id_span, std::move(fix));
            }
        }
        generic_function = f.m_Generics.empty() ? nullptr : &f;
        enclosing = &f;
        stmt(f.m_Body.Get());
        enclosing = nullptr;
        current_fn_span = {};
        result_storage.reset();
        generic_function = nullptr;
    }
};

} // namespace

std::vector<Diagnostic> lint(const Program& program, const Source* only, bool check_format) {
    auto result = try_lint_with_policy(program, only, check_format, nullptr);
    if (!result) {
        Diagnostic diag;
        diag.m_Code = "E9000";
        diag.m_Message = std::move(result.error());
        diag.m_LintLevel = LintLevel::Error;
        return {std::move(diag)};
    }
    return std::move(*result);
}

std::expected<std::vector<Diagnostic>, std::string> try_lint_with_policy(
    const Program& program, const Source* only, bool check_format, const SourcePlan* plan,
    std::string_view generated_tree) {
    std::vector<Diagnostic> out;
    if (program.m_Units.empty()) {
        return out;
    }
    LintTargets targets;
    std::filesystem::path package_root;
    if (plan) {
        const auto it = plan->m_Packages.find(plan->m_EntryPackage);
        if (it == plan->m_Packages.end()) {
            return std::unexpected("missing entry package in source plan");
        }
        package_root = it->second.m_Root;
    }
    LintResolver resolver(package_root, generated_tree);
    const auto& package = program.m_Units[0]->m_PackageId;
    std::unordered_set<const Function*> conformance_fns;
    for (const auto& entry : program.m_ConformanceMethods) {
        if (entry.second.first) {
            conformance_fns.insert(entry.second.first);
        }
    }
    std::unordered_set<std::string_view> unit_names;
    std::unordered_set<std::string_view> facade_names;
    for (const auto& u : program.m_Units) {
        unit_names.insert(u->m_Module.m_Name);
        if ((u->m_ShippedStd || u->m_Module.m_Name == "std" || u->m_Module.m_Name.starts_with("std.")) &&
            is_std_facade_unit(*u)) {
            facade_names.insert(u->m_Module.m_Name);
        }
    }
    const auto safety_lint_env = TryAgniEnv("STD_SAFETY_LINT");
    if (!safety_lint_env) {
        return std::unexpected(safety_lint_env.error());
    }
    const bool std_safety_lint = *safety_lint_env == std::optional<std::string>("1") ||
                                 *safety_lint_env == std::optional<std::string>("error");
    for (const auto& unit : program.m_Units) {
        if (unit->m_PackageId != package || (only && unit->m_Source != only) ||
            (unit->m_ShippedStd && !program.m_Units[0]->m_ShippedStd)) {
            continue;
        }
        const bool is_std_unit = unit->m_ShippedStd || unit->m_Module.m_Name == "std" ||
                                 unit->m_Module.m_Name.starts_with("std.");
        const bool check_safety = !is_std_unit || std_safety_lint;
        const auto resolved = resolver.try_resolve(unit->m_Source->m_Path);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        const LintPolicy& policy = **resolved;
        if (check_format && !policy.generated) {
            check_lint_format(*unit->m_Source, policy, out);
        }
        SourceIndex index;
        index.structured = policy.configured;
        scan_source(*unit->m_Source, index);
        UnitRules rules{policy, *unit->m_Source, index, out};
        rules.directives();
        const std::vector<Span> merged_inactive = merge_inactive_spans(unit->m_InactiveSpans);
        if (rules.imports != LintLevel::Off) {
            unused_imports(program, *unit, rules);
        }
        Linter linter{targets,         rules, *unit, program, *unit->m_Source, index, conformance_fns,
                      merged_inactive, out,   {},    {},      check_safety};
        for (auto& f : unit->m_Module.m_Functions) {
            linter.check_function(f);
        }
        for (const auto& c : unit->m_Module.m_Constants) {
            linter.lambda(c.m_Expr.Get(), c.m_Span);
        }
        for (const auto& g : unit->m_Module.m_Globals) {
            linter.lambda(g.m_Initializer.Get(), g.m_Span);
        }

        if ((unit->m_ShippedStd || unit->m_Module.m_Name == "std" ||
             unit->m_Module.m_Name.starts_with("std.")) &&
            !facade_names.contains(unit->m_Module.m_Name)) {
            std_facade_imports(*unit, facade_names, unit_names, out);
        }
        if (rules.unused_private != LintLevel::Off) {
            dead_items(*unit, rules, conformance_fns);
        }
        rules.finish();
        redundant_marker_overrides(*unit, out);
        check_redundant_from_unit(*unit, out);
        check_callable_hygiene_unit(program, *unit, out);
        check_deref_shadow_unit(program, *unit, conformance_fns, out);
        if (check_safety) {
            unsafe_marker_safety(*unit, index, merged_inactive, out);
        }
    }
    return out;
}

} // namespace Agni

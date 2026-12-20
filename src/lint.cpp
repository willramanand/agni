// Optional project lints for `agni check --lint` and the editor.
// W0920 (D-C219): counting C-style `for` that `for (i in a..b)` says the same way.
// W0921 (D935): redundant `x as T` cast.
// W0922 (D1105): unused explicit `import`.
// W0923-W0929: bad-practice and receiver-view lints suppressed by intentionality comments/docs.

#include "lint/lint.h"

#include "borrow/results.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "language/capabilities.h"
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
#include "model/ast.h"
#include "model/display.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "platform/environment.h"
#include "sema/check_program.h"
#include "source/package_plan.h"
#include "source/source_file.h"
#include "source/span.h"

#include <algorithm>
#include <expected>
#include <stdexcept>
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

namespace crux {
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
    std::optional<borrow_results::Storage> result_storage = {};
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
            if (s.start >= current_fn_span.start && s.end <= current_fn_span.end &&
                is_inactive(s)) {
                return true;
            }
        }
        return false;
    }

    void emit(std::string code, std::string message, Span span,
              std::optional<std::string> fix = std::nullopt) {
        Diagnostic d;
        d.code = std::move(code);
        d.message = std::move(message);
        d.span = span;
        d.location = source.locate(d.span);
        d.fix = std::move(fix);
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
        lambda(st.condition.get(), st.span);
        integer_guards.add(*st.condition, true);
        stmt(st.body.get());
        integer_guards = before;
        integer_guards.add(*st.condition, false);
        stmt(st.otherwise.get());
        integer_guards = before;
        if (!st.otherwise && st.body && stmt_terminates(source, *st.body)) {
            integer_guards.add(*st.condition, false);
        } else {
            integer_guards.invalidate_writable();
        }
    }

    void stmt(const Stmt* st, bool restrictions_only = false) {
        if (!st) {
            return;
        }
        if (!restrictions_only && st->kind == Stmt::If && plain_guard(st->condition.get())) {
            visit_guard(*st);
            return;
        }
        if (integer_guards.size == 0 && !st->range_for) {
            visit_statement(st, restrictions_only);
            integer_guards.size = 0;
            remember_assertion(*st, restrictions_only);
            return;
        }
        const bool simple =
            st->kind == Stmt::Return || st->kind == Stmt::Binding || st->kind == Stmt::Expression ||
            (st->kind == Stmt::Assign && st->place && st->place->kind == Expr::Name);
        if (simple) {
            Touched effects;
            effects.expr(st->expr.get());
            if (effects.calls || !effects.names.empty() ||
                (st->expr && st->expr->kind == Expr::Match)) {
                integer_guards.invalidate_writable();
            }
        } else if (st->kind != Stmt::Block || st->unsafe_block || st->range_for || st->for_in) {
            integer_guards.invalidate_writable();
        }
        const auto before = integer_guards;
        RangeBounds range;
        if (!restrictions_only && st->range_for && range.read(*st)) {
            range.outer = integer_guards.ranges;
            integer_guards.ranges = &range;
        }
        visit_statement(st, restrictions_only);
        integer_guards = before;
        if (!simple || st->kind == Stmt::Assign) {
            integer_guards.invalidate_writable();
        }
        remember_assertion(*st, restrictions_only);
    }

    void remember_assertion(const Stmt& st, bool restrictions_only) {
        if (restrictions_only || st.kind != Stmt::Expression || !st.expr ||
            st.expr->kind != Expr::PointerMethod || st.expr->text != "assert" ||
            st.expr->args.empty() || !plain_guard(st.expr->args.front().get())) {
            return;
        }
        integer_guards.add(*st.expr->args.front(), true);
    }

    void visit_statement(const Stmt* st, bool restrictions_only) {
        if (!st) {
            return;
        }
        if (rules.unsafe != LintLevel::Off && st->unsafe_block && !is_inactive(st->span) &&
            text_of(source, st->span).starts_with("unsafe")) {
            Diagnostic d;
            d.span = {st->span.start, st->span.start + 6};
            d.message = "explicit `unsafe` block in checked source";
            rules.report(std::move(d), diagnostic_rules::explicit_unsafe_block, rules.unsafe,
                         st->span, current_fn_span);
        }
        if (!restrictions_only && st->kind == Stmt::For) {
            if (rules.policy.generated || !manual_index(*st)) {
                counting_for(*st);
            }
        } else if (st->kind == Stmt::Discard && rules.discard != LintLevel::Off &&
                   (!restrictions_only || !permits_prose(rules.discard))) {
            check_needless_discard(*st);
        } else if (rules.move != LintLevel::Off &&
                   (!restrictions_only || !permits_prose(rules.move)) &&
                   (st->kind == Stmt::Return ||
                    (st->kind == Stmt::Expression && st->expr && st->expr->kind == Expr::Try &&
                     st->expr->text == "$return"))) {
            check_redundant_return_move(st->expr, st->span);
        } else if (!restrictions_only && st->kind == Stmt::Binding && !st->destructure_end) {
            Span search = st->span;
            if (st->expr && st->expr->span.start > search.start &&
                st->expr->span.start < search.end) {
                search.end = st->expr->span.start;
            }
            if (!st->destructure_part) {
                const Span let_kw =
                    find_ident_span(source, search, st->mutable_binding ? "var" : "let");
                if (let_kw.end < search.end &&
                    text_of(source, let_kw) == (st->mutable_binding ? "var" : "let")) {
                    search.start = let_kw.end;
                }
            }
            check_unused_binding(st->name, st->symbol, st->span,
                                 find_ident_span(source, search, st->name));
        } else if (!restrictions_only && st->kind == Stmt::IfLet) {
            Span search = st->span;
            if (st->condition && st->condition->span.start > search.start &&
                st->condition->span.start < search.end) {
                search.end = st->condition->span.start;
            }
            const Span let_kw = find_ident_span(source, search, "let");
            if (let_kw.end < search.end && text_of(source, let_kw) == "let") {
                search.start = let_kw.end;
            }
            check_unused_binding(st->name, st->symbol, st->span,
                                 find_ident_span(source, search, st->name));
        } else if (!restrictions_only && st->kind == Stmt::Block && !st->range_for && !st->for_in) {
            if (check_safety && st->unsafe_block && !is_inactive(st->span)) {
                check_unsafe_block_safety(*st);
            }
            static constexpr std::initializer_list<std::string_view> kUnreachWords = {
                "unreachable", "dead",  "stub",     "placeholder", "todo",
                "fixme",       "debug", "fallback", "defensive",   "exhaustive",
            };
            bool ended = false;
            bool warned = false;
            for (size_t i = 0; i < st->statements.size(); ++i) {
                const auto& s = st->statements[i];
                if (!s || is_inactive(s->span)) {
                    continue;
                }
                if (ended) {
                    if (!warned && s->span.start < s->span.end && !s->destructure_end &&
                        !s->destructure_part &&
                        !has_intentional_comment(source, index, s->span, "W0926",
                                                 "unreachable_code", kUnreachWords)) {
                        emit("W0926", "unreachable code after diverging statement", s->span);
                    }
                    // W0926 only concerns the first unreachable statement. A restriction
                    // still applies to the remaining explicitly written source.
                    if (rules.recursion == LintLevel::Off && rules.unsafe == LintLevel::Off &&
                        rules.discard < LintLevel::Error && rules.move < LintLevel::Error) {
                        return;
                    }
                    warned = true;
                    stmt(s.get(), true);
                    continue;
                }
                if (enclosing && !rules.policy.generated && !st->unsafe_block &&
                    !condition_gated_block(source, *st)) {
                    const auto* next =
                        i + 1 < st->statements.size() ? st->statements[i + 1].get() : nullptr;
                    if (next && is_inactive(next->span)) {
                        next = nullptr;
                    }
                    idiom_statement(*s, next);
                    if (quality_enabled) {
                        quality_statement(*s, next);
                    }
                }
                stmt(s.get());
                if (stmt_terminates(source, *s)) {
                    ended = true;
                }
            }
            return;
        }
        for (const auto& s : st->statements) {
            stmt(s.get(), restrictions_only);
        }
        const bool loop = quality_enabled && (st->kind == Stmt::While || st->kind == Stmt::For);
        loop_depth += loop;
        stmt(st->body.get(), restrictions_only);
        loop_depth -= loop;
        stmt(st->otherwise.get(), restrictions_only);
        stmt(st->init.get(), restrictions_only);
        stmt(st->increment.get(), restrictions_only);
        lambda(st->expr.get(), st->span, restrictions_only);
        lambda(st->condition.get(), st->span, restrictions_only);
        lambda(st->place.get(), st->span, restrictions_only);
    }

    // SO.2 slice 2: W0921, `x as T` where the argument / returned value already converts to T
    // (same type or lossless widening, D935); the fix is the operand alone.
    void redundant_cast(const Expr& e, Span statement) {
        const auto operand = text_of(source, e.args[0]->span);
        const auto whole = text_of(source, e.span);
        if (operand.empty() || whole.empty()) {
            return;
        }
        Diagnostic d;
        d.span = e.span;
        d.fix = std::string(operand);
        d.message = "redundant `as " + display_diagnostic_type(program, e.type) +
                    "`: the value already converts here";
        rules.report(std::move(d), diagnostic_rules::redundant_conversion, rules.conversion,
                     statement, current_fn_span);
    }

    // Match arms hold statement bodies and pattern bindings.
    void lambda(const Expr* e, Span statement, bool restrictions_only = false) {
        if (!e) {
            return;
        }
        if (!restrictions_only && !rules.policy.generated && !is_inactive(e->span)) {
            length_test(*e, statement);
            if (quality_enabled) {
                quality_expression(*e, statement);
            }
            if (e->kind == Expr::Call) {
                boolean_runs(*e, statement);
            }
            if (e->kind == Expr::Match) {
                if (enabled(Idiom::manual_try) || enabled(Idiom::nested_success_path)) {
                    result_match(*e, statement);
                }
                nested_pattern(*e, statement);
            }
        }
        if (rules.recursion != LintLevel::Off && enclosing &&
            (e->kind == Expr::Call || e->kind == Expr::MethodCall) && !is_inactive(e->span)) {
            // Generic calls point at the template even before concrete specialization.
            // Indirect calls have no direct link identity. Never infer a target from text.
            const bool self = e->instance_call ? e->instance_call->generic == enclosing
                                               : !enclosing->link_name.empty() &&
                                                     e->link_name.str() == enclosing->link_name;
            if (self) {
                Diagnostic d;
                d.span = e->span;
                d.message = "direct recursive call to `" + enclosing->name +
                            "`; this restriction also covers calls with a base case";
                rules.report(std::move(d), diagnostic_rules::direct_recursion, rules.recursion,
                             statement, current_fn_span);
            }
        }
        if (!restrictions_only && e->redundant_cast) {
            if (rules.conversion != LintLevel::Off) {
                redundant_cast(*e, statement);
            }
        } else if (!restrictions_only && e->kind == Expr::Cast) {
            check_lossy_cast(*e);
        } else if (!restrictions_only && e->kind == Expr::Match) {
            if (rules.error_discard != LintLevel::Off) {
                check_discarded_error(*e, statement);
            }
        }
        if (e->count) {
            lambda(e->count.get(), statement, restrictions_only);
        }
        for (const auto& arm : e->arms) {
            if (!arm) {
                continue;
            }
            for (size_t i = 0;
                 !restrictions_only && i < arm->bindings.size() && i < arm->symbols.size(); ++i) {
                Span id_span = arm->span;
                add_pattern_binding_spans(source, *arm, arm->bindings[i], id_span);
                check_unused_binding(arm->bindings[i], arm->symbols[i], arm->span, id_span);
            }
            lambda(arm->guard.get(), statement, restrictions_only);
            lambda(arm->expr.get(), statement, restrictions_only);
            stmt(arm->body.get(), restrictions_only);
        }
        // Only the right operand can rely on the short-circuit predicate.
        // A call or a write there may invalidate evidence about a mutable value.
        if (!restrictions_only && e->kind == Expr::Binary && e->link_name.empty() &&
            (e->text == "&&" || e->text == "||") && e->args.size() == 2 &&
            plain_guard(e->args.front().get())) {
            const auto& left = *e->args.front();
            const auto* right = e->args.back().get();
            lambda(&left, statement);
            const auto before = integer_guards;
            if (immutable_guard(left) || plain_guard(right)) {
                integer_guards.add(left, e->text == "&&");
            }
            lambda(right, statement);
            integer_guards = before;
            return;
        }
        for (const auto& a : e->args) {
            lambda(a.get(), statement, restrictions_only);
        }
    }

    void check_unsafe_block_safety(const Stmt& st) {
        if (st.span.start >= st.span.end || st.span.end > source.text.size()) {
            return;
        }
        Span header_end = st.span;
        const size_t le = line_end_of(source.text, st.span.start);
        header_end.end = std::min(st.span.end, le);
        check_safety_target(source, index, st.span, header_end, {}, "unsafe-block",
                            "untagged `unsafe` block; add a `/// SAFETY(<class>): ...` comment",
                            out);
    }

    void check_receiver_view(const Function& f) {
        check_receiver_view_fn(program, source, index, f, out);
    }

    void check_function(Function& f) {
        if (f.instance || f.poisoned || f.partial_body) {
            return;
        }
        current_fn_span = f.span;
        check_receiver_view(f);
        if (!rules.policy.generated && enabled(Idiom::ambiguous_boolean_parameters)) {
            boolean_parameters(f);
        }
        used_symbols.symbols.clear();
        used_symbols.track_mutations =
            !rules.policy.generated && enabled(Idiom::unnecessary_mutability);
        collect_used_symbols_stmt(f.body.get(), used_symbols);

        const bool skip_params =
            f.builtin || f.default_body_template || f.c_abi != Function::CAbi::None ||
            !f.destructor_target.empty() || f.conformance_statement.has_value() ||
            !f.also_implements.empty() || f.conformance_qualifier.has_value() ||
            f.has_default_body || f.bound_interface != nullptr || f.dyn_interface != nullptr ||
            f.async_body != nullptr || conformance_fns.contains(&f);
        if (!skip_params && f.body) {
            static constexpr std::initializer_list<std::string_view> kUnusedParamWords = {
                "unused", "ignored", "ignore",      "callback", "abi",  "signature", "interface",
                "trait",  "stub",    "placeholder", "reserved", "todo", "fixme",     "future",
            };
            for (const auto& p : f.parameters) {
                if (p.name.empty() || p.name == "self" || p.name[0] == '_' || p.name[0] == '$' ||
                    p.symbol < 0 || used_symbols.contains(p.symbol) ||
                    used_in_inactive_block(p.name)) {
                    continue;
                }
                if (has_intentional_comment(source, index, p.span, "W0924", "unused_parameter",
                                            kUnusedParamWords, f.doc)) {
                    continue;
                }
                const Span id_span = find_ident_span(source, p.span, p.name);
                std::optional<std::string> fix;
                if (text_of(source, id_span) == p.name) {
                    fix = "_" + p.name;
                }
                emit("W0924", "unused parameter `" + p.name + "`", id_span, std::move(fix));
            }
        }
        generic_function = f.generics.empty() ? nullptr : &f;
        enclosing = &f;
        stmt(f.body.get());
        enclosing = nullptr;
        current_fn_span = {};
        result_storage.reset();
        generic_function = nullptr;
    }
};

} // namespace

std::vector<Diagnostic> lint(const Program& program, const Source* only, bool check_format) {
    return lint_with_policy(program, only, check_format, nullptr);
}

std::expected<std::vector<Diagnostic>, std::string> try_lint_with_policy(
    const Program& program, const Source* only, bool check_format, const SourcePlan* plan,
    std::string_view generated_tree) {
    std::vector<Diagnostic> out;
    if (program.units.empty()) {
        return out;
    }
    LintTargets targets;
    std::filesystem::path package_root;
    if (plan) {
        const auto it = plan->packages.find(plan->entry_package);
        if (it == plan->packages.end()) {
            return std::unexpected("missing entry package in source plan");
        }
        package_root = it->second.root;
    }
    LintResolver resolver(package_root, generated_tree);
    const auto& package = program.units[0]->package_id;
    std::unordered_set<const Function*> conformance_fns;
    for (const auto& entry : program.conformance_methods) {
        if (entry.second.first) {
            conformance_fns.insert(entry.second.first);
        }
    }
    std::unordered_set<std::string_view> unit_names;
    std::unordered_set<std::string_view> facade_names;
    for (const auto& u : program.units) {
        unit_names.insert(u->module.name);
        if ((u->shipped_std || u->module.name == "std" || u->module.name.starts_with("std.")) &&
            is_std_facade_unit(*u)) {
            facade_names.insert(u->module.name);
        }
    }
    const auto safety_lint_env = TryAgniEnv("STD_SAFETY_LINT");
    if (!safety_lint_env) {
        return std::unexpected(safety_lint_env.error());
    }
    const bool std_safety_lint = *safety_lint_env == std::optional<std::string>("1") ||
                                 *safety_lint_env == std::optional<std::string>("error");
    for (const auto& unit : program.units) {
        if (unit->package_id != package || (only && unit->source != only) ||
            (unit->shipped_std && !program.units[0]->shipped_std)) {
            continue;
        }
        const bool is_std_unit = unit->shipped_std || unit->module.name == "std" ||
                                 unit->module.name.starts_with("std.");
        const bool check_safety = !is_std_unit || std_safety_lint;
        const auto resolved = resolver.try_resolve(unit->source->path);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        const LintPolicy& policy = **resolved;
        if (check_format && !policy.generated) {
            check_lint_format(*unit->source, policy, out);
        }
        SourceIndex index;
        index.structured = policy.configured;
        scan_source(*unit->source, index);
        UnitRules rules{policy, *unit->source, index, out};
        rules.directives();
        const std::vector<Span> merged_inactive = merge_inactive_spans(unit->inactive_spans);
        if (rules.imports != LintLevel::Off) {
            unused_imports(program, *unit, rules);
        }
        Linter linter{targets,         rules, *unit, program, *unit->source, index, conformance_fns,
                      merged_inactive, out,   {},    {},      check_safety};
        for (auto& f : unit->module.functions) {
            linter.check_function(f);
        }
        for (const auto& c : unit->module.constants) {
            linter.lambda(c.expr.get(), c.span);
        }
        for (const auto& g : unit->module.globals) {
            linter.lambda(g.initializer.get(), g.span);
        }

        if ((unit->shipped_std || unit->module.name == "std" ||
             unit->module.name.starts_with("std.")) &&
            !facade_names.contains(unit->module.name)) {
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

// Wave R6: remove once cli/lsp use try_lint_with_policy
std::vector<Diagnostic> lint_with_policy(const Program& program, const Source* only,
                                         bool check_format, const SourcePlan* plan,
                                         std::string_view generated_tree) {
    auto result = try_lint_with_policy(program, only, check_format, plan, generated_tree);
    if (!result) {
        throw std::runtime_error(result.error());
    }
    return std::move(*result);
}

} // namespace crux

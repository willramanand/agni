#include "lint/CallableHygiene.hpp"

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni {
namespace {

bool type_mentions_param(const Type& t, std::string_view param_name,
                         const Program* program = nullptr) {
    if (t.form == Type::Parameter && t.name.str() == param_name) {
        return true;
    }
    if (t.element && type_mentions_param(*t.element, param_name, program)) {
        return true;
    }
    if (t.error && type_mentions_param(*t.error, param_name, program)) {
        return true;
    }
    if (t.params) {
        for (const auto& p_ty : *t.params) {
            if (type_mentions_param(p_ty, param_name, program)) {
                return true;
            }
        }
    }
    if (t.args) {
        for (const auto& arg : *t.args) {
            if (type_mentions_param(arg.type, param_name, program)) {
                return true;
            }
        }
    }
    if (program && t.form == Type::Named) {
        if (program->structures) {
            if (const auto it = program->structures->find(t.name);
                it != program->structures->end()) {
                if (it->second->tuple) {
                    for (const auto& f : it->second->fields) {
                        if (type_mentions_param(f.type, param_name, program)) {
                            return true;
                        }
                    }
                }
                for (const auto& arg : it->second->instance_args) {
                    if (type_mentions_param(arg, param_name, program)) {
                        return true;
                    }
                }
            }
        }
        if (program->enumerations) {
            if (const auto it = program->enumerations->find(t.name);
                it != program->enumerations->end()) {
                for (const auto& arg : it->second->instance_args) {
                    if (type_mentions_param(arg, param_name, program)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

std::optional<Span> find_generic_ref_span(const std::string& text, const GenericParam& gp) {
    if (gp.span.m_Start == 0 || gp.span.m_Start > text.size()) {
        return std::nullopt;
    }
    auto is_ident_cont = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
               u == '_';
    };
    size_t pos = gp.span.m_Start;
    while (pos > 0 && (text[pos - 1] == ' ' || text[pos - 1] == '\t' || text[pos - 1] == '\r' ||
                       text[pos - 1] == '\n')) {
        --pos;
    }
    if (pos < 3 || text.compare(pos - 3, 3, "ref") != 0) {
        return std::nullopt;
    }
    const size_t ref_start = pos - 3;
    if (ref_start > 0 && is_ident_cont(text[ref_start - 1])) {
        return std::nullopt;
    }
    return Span{ref_start, gp.span.m_Start};
}

std::optional<Span> find_fn_bound_token_span(const std::string& text, const GenericParam& gp,
                                             size_t limit, std::string_view expected) {
    if (gp.span.m_End >= limit || limit > text.size()) {
        return std::nullopt;
    }
    auto is_ident_start = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_';
    };
    auto is_ident_cont = [&](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return is_ident_start(c) || (u >= '0' && u <= '9');
    };
    size_t pos = gp.span.m_End;
    auto skip_trivia = [&]() {
        while (pos < limit) {
            const char ch = text[pos];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                ++pos;
                continue;
            }
            if (pos + 1 < limit && ch == '/' && text[pos + 1] == '/') {
                pos += 2;
                while (pos < limit && text[pos] != '\n') {
                    ++pos;
                }
                continue;
            }
            if (pos + 1 < limit && ch == '/' && text[pos + 1] == '*') {
                pos += 2;
                while (pos + 1 < limit && !(text[pos] == '*' && text[pos + 1] == '/')) {
                    ++pos;
                }
                pos = (pos + 1 < limit) ? (pos + 2) : limit;
                continue;
            }
            break;
        }
    };
    skip_trivia();
    if (pos >= limit || text[pos] != ':') {
        return std::nullopt;
    }
    ++pos;

    size_t paren_depth = 0;
    size_t bracket_depth = 0;
    size_t angle_depth = 0;
    while (pos < limit) {
        skip_trivia();
        if (pos >= limit) {
            break;
        }
        const char ch = text[pos];
        if (ch == '"' || ch == '\'') {
            const char quote = ch;
            ++pos;
            while (pos < limit) {
                if (text[pos] == '\\' && pos + 1 < limit) {
                    pos += 2;
                    continue;
                }
                if (text[pos] == quote) {
                    ++pos;
                    break;
                }
                ++pos;
            }
            continue;
        }
        if (paren_depth == 0 && bracket_depth == 0 && angle_depth == 0 &&
            (ch == ',' || ch == '=' || ch == '>' || ch == ')')) {
            break;
        }
        if (ch == '(') {
            ++paren_depth;
            ++pos;
            continue;
        }
        if (ch == ')') {
            if (paren_depth > 0) {
                --paren_depth;
            }
            ++pos;
            continue;
        }
        if (ch == '[') {
            ++bracket_depth;
            ++pos;
            continue;
        }
        if (ch == ']') {
            if (bracket_depth > 0) {
                --bracket_depth;
            }
            ++pos;
            continue;
        }
        if (ch == '<') {
            ++angle_depth;
            ++pos;
            continue;
        }
        if (ch == '>') {
            if (angle_depth > 0) {
                --angle_depth;
            }
            ++pos;
            continue;
        }
        if (is_ident_start(ch)) {
            const size_t id_start = pos;
            while (pos < limit && is_ident_cont(text[pos])) {
                ++pos;
            }
            if (paren_depth == 0 && bracket_depth == 0 && angle_depth == 0 &&
                text.compare(id_start, pos - id_start, expected) == 0) {
                const size_t id_end = pos;
                skip_trivia();
                if (pos < limit && text[pos] == '(') {
                    return Span{id_start, id_end};
                }
            }
            continue;
        }
        ++pos;
    }
    return std::nullopt;
}

} // namespace

void check_callable_hygiene_unit(const Program& program, const Unit& unit,
                                 std::vector<Diagnostic>& out) {
    if (!unit.source) {
        return;
    }
    const auto& source = *unit.source;
    const std::string& text = source.m_Text;
    std::vector<std::pair<size_t, size_t>> seen_ref_spans;
    auto check_redundant_fn_ref = [&](const std::vector<GenericParam>& generics, size_t start_idx,
                                      const Type& result) {
        for (size_t gp_idx = start_idx; gp_idx < generics.size(); ++gp_idx) {
            const auto& gp = generics[gp_idx];
            if (!gp.ref || (!gp.fn_bound && !gp.fn_signature) || gp.transfer_bound ||
                type_mentions_param(result, gp.name, &program)) {
                continue;
            }
            const auto rm = find_generic_ref_span(text, gp);
            if (!rm || rm->m_Start >= rm->m_End) {
                continue;
            }
            const auto key = std::pair<size_t, size_t>{rm->m_Start, rm->m_End};
            if (std::find(seen_ref_spans.begin(), seen_ref_spans.end(), key) !=
                seen_ref_spans.end()) {
                continue;
            }
            seen_ref_spans.push_back(key);

            Diagnostic d;
            d.m_Code = diagnostic_rules::callable_redundant_ref.code;
            d.m_Message = "redundant `ref` on `" + gp.name + "`: `Fn` bounds imply `ref`";
            d.m_Span = *rm;
            d.m_Location = source.Locate(d.m_Span);
            d.m_Fix = std::string{};
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = diagnostic_rules::callable_redundant_ref.kind;
            facts.m_Rule = diagnostic_rules::callable_redundant_ref.name;
            facts.m_Operation = "declare-bound";
            facts.m_Place = gp.name;
            facts.m_Notes.push_back(
                "Remove `ref`; callable bounds without `+ Transfer` already allow borrowed "
                "captures.");
            out.push_back(std::move(d));
        }
    };

    auto sat_add = [](uint8_t a, uint8_t b) -> uint8_t {
        const unsigned sum = static_cast<unsigned>(a) + static_cast<unsigned>(b);
        return sum >= 2U ? uint8_t{2} : static_cast<uint8_t>(sum);
    };

    struct FlowResult {
        uint8_t fallthrough = 0;
        uint8_t exit_calls = 0;
        bool exits = false;
        uint8_t max_calls() const {
            return std::max(fallthrough, exit_calls);
        }
    };

    for (const auto& f : unit.module.functions) {
        if (f.poisoned || f.placeholder || f.instance || f.async_body != nullptr ||
            f.default_body_template || f.default_template != nullptr ||
            f.dyn_interface != nullptr || f.builtin || f.summary_skipped || f.partial_body) {
            continue;
        }
        check_redundant_fn_ref(f.generics, f.owner_generics, f.result);
        if (!f.body) {
            continue;
        }
        const size_t decl_limit =
            (f.body->span.m_Start > f.span.m_Start && f.body->span.m_Start <= f.span.m_End)
                ? f.body->span.m_Start
                : f.span.m_End;

        for (size_t gp_idx = f.owner_generics; gp_idx < f.generics.size(); ++gp_idx) {
            const auto& gp = f.generics[gp_idx];
            if ((!gp.fn_bound && !gp.fn_signature) || gp.fn_bound_once || gp.share_bound ||
                gp.copy_bound || gp.plain_bound || !gp.interfaces.empty() ||
                type_mentions_param(f.result, gp.name, &program)) {
                continue;
            }
            std::optional<size_t> matching_param;
            bool ineligible = false;
            bool by_value = false;
            bool mut_ref = false;
            for (size_t p_idx = 0; p_idx < f.parameters.size(); ++p_idx) {
                const auto& param = f.parameters[p_idx];
                if (!type_mentions_param(param.type, gp.name)) {
                    continue;
                }
                if (matching_param.has_value()) {
                    ineligible = true;
                    break;
                }
                if (param.type.form == Type::Parameter && param.type.name.str() == gp.name) {
                    by_value = true;
                } else if (param.type.form == Type::MutableReference && param.type.element &&
                           param.type.element->form == Type::Parameter &&
                           param.type.element->name.str() == gp.name) {
                    mut_ref = true;
                } else {
                    ineligible = true;
                    break;
                }
                matching_param = p_idx;
            }
            if (ineligible || !matching_param.has_value()) {
                continue;
            }
            const Parameter& target_param = f.parameters[*matching_param];
            auto is_target_expr = [&](const Expr& ex) {
                if (ex.kind != Expr::Name) {
                    return false;
                }
                if (target_param.symbol >= 0 && ex.symbol >= 0) {
                    return ex.symbol == target_param.symbol;
                }
                return ex.text == target_param.name;
            };
            auto is_direct_bound_callee = [&](const Expr* arg0) -> bool {
                if (!arg0) {
                    return false;
                }
                const Expr* inner = arg0;
                if ((inner->kind == Expr::Borrow || inner->kind == Expr::Move) &&
                    inner->args.size() == 1) {
                    inner = inner->args[0].get();
                    if (mut_ref && inner && inner->kind == Expr::Dereference &&
                        inner->args.size() == 1) {
                        inner = inner->args[0].get();
                    }
                }
                return inner && is_target_expr(*inner);
            };

            bool safe_usage = true;
            std::function<FlowResult(const Stmt*)> stmt_calls;
            auto expr_calls = [&](auto& self, const Expr* e) -> uint8_t {
                if (!e || !safe_usage) {
                    return 0;
                }
                if (e->kind == Expr::Name && is_target_expr(*e)) {
                    safe_usage = false;
                    return 0;
                }
                if (e->kind == Expr::Call && e->link_name == closure_bound_call &&
                    !e->args.empty() && is_direct_bound_callee(e->args[0].get())) {
                    uint8_t total = 1;
                    for (size_t a_idx = 1; a_idx < e->args.size(); ++a_idx) {
                        total = sat_add(total, self(self, e->args[a_idx].get()));
                    }
                    total = sat_add(total, self(self, e->count.get()));
                    return total;
                }
                if (e->kind == Expr::Match) {
                    uint8_t total = 0;
                    total = sat_add(total, self(self, e->count.get()));
                    for (const auto& arg : e->args) {
                        total = sat_add(total, self(self, arg.get()));
                    }
                    uint8_t prior_guards = 0;
                    uint8_t arm_max = 0;
                    for (const auto& arm : e->arms) {
                        if (!arm) {
                            continue;
                        }
                        const uint8_t guard_c = self(self, arm->guard.get());
                        const uint8_t body_c = sat_add(
                            self(self, arm->expr.get()),
                            arm->body ? stmt_calls(arm->body.get()).max_calls() : uint8_t{0});
                        const uint8_t arm_total = sat_add(prior_guards, sat_add(guard_c, body_c));
                        arm_max = std::max(arm_max, arm_total);
                        prior_guards = sat_add(prior_guards, guard_c);
                    }
                    arm_max = std::max(arm_max, prior_guards);
                    return sat_add(total, arm_max);
                }
                uint8_t total = self(self, e->count.get());
                for (const auto& arg : e->args) {
                    total = sat_add(total, self(self, arg.get()));
                }
                for (const auto& arm : e->arms) {
                    if (arm) {
                        total = sat_add(total, self(self, arm->guard.get()));
                        total = sat_add(total, self(self, arm->expr.get()));
                    }
                }
                return total;
            };

            stmt_calls = [&](const Stmt* st) -> FlowResult {
                if (!st || !safe_usage) {
                    return {};
                }
                if (st->kind == Stmt::Block) {
                    FlowResult acc;
                    for (const auto& sub : st->statements) {
                        if (acc.exits || !safe_usage) {
                            break;
                        }
                        const FlowResult step = stmt_calls(sub.get());
                        acc.exit_calls =
                            std::max(acc.exit_calls, sat_add(acc.fallthrough, step.exit_calls));
                        acc.fallthrough = sat_add(acc.fallthrough, step.fallthrough);
                        acc.exits = step.exits;
                    }
                    if (acc.exits) {
                        acc.fallthrough = 0;
                    }
                    return acc;
                }
                if (st->kind == Stmt::If || st->kind == Stmt::IfLet) {
                    const uint8_t cond_c = expr_calls(expr_calls, st->condition.get());
                    const FlowResult t = stmt_calls(st->body.get());
                    const FlowResult oth =
                        st->otherwise ? stmt_calls(st->otherwise.get()) : FlowResult{};
                    const bool all_exits = t.exits && oth.exits;
                    uint8_t exit_c = 0;
                    if (t.exits || t.exit_calls > 0) {
                        exit_c = std::max(exit_c, sat_add(cond_c, t.exit_calls));
                    }
                    if (oth.exits || oth.exit_calls > 0) {
                        exit_c = std::max(exit_c, sat_add(cond_c, oth.exit_calls));
                    }
                    const uint8_t branch_fall = std::max(t.exits ? uint8_t{0} : t.fallthrough,
                                                         oth.exits ? uint8_t{0} : oth.fallthrough);
                    const uint8_t fall_c = all_exits ? uint8_t{0} : sat_add(cond_c, branch_fall);
                    return {fall_c, exit_c, all_exits};
                }
                if (st->kind == Stmt::While || st->kind == Stmt::For ||
                    st->kind == Stmt::ConstFor) {
                    const FlowResult init_r = stmt_calls(st->init.get());
                    const uint8_t loop_c =
                        sat_add(expr_calls(expr_calls, st->condition.get()),
                                sat_add(stmt_calls(st->increment.get()).max_calls(),
                                        stmt_calls(st->body.get()).max_calls()));
                    if (init_r.exits) {
                        return {0, init_r.exit_calls, true};
                    }
                    const uint8_t max_loop = loop_c > 0 ? uint8_t{2} : init_r.fallthrough;
                    return {max_loop, init_r.exit_calls, false};
                }
                uint8_t total = expr_calls(expr_calls, st->expr.get());
                total = sat_add(total, expr_calls(expr_calls, st->condition.get()));
                total = sat_add(total, expr_calls(expr_calls, st->place.get()));
                total = sat_add(total, stmt_calls(st->body.get()).max_calls());
                total = sat_add(total, stmt_calls(st->otherwise.get()).max_calls());
                for (const auto& sub : st->statements) {
                    total = sat_add(total, stmt_calls(sub.get()).max_calls());
                }
                if (st->kind == Stmt::Return || st->kind == Stmt::Break ||
                    st->kind == Stmt::Continue) {
                    return {0, total, true};
                }
                return {total, 0, false};
            };

            const FlowResult body_flow = stmt_calls(f.body.get());
            const uint8_t total_calls = body_flow.max_calls();
            if (!safe_usage || total_calls == 0) {
                continue;
            }
            std::string target_kind;
            bool fix_safe = false;
            if (total_calls == 1 && by_value) {
                target_kind = "FnOnce";
                fix_safe = true;
            } else if (!gp.fn_bound_mutable) {
                target_kind = "FnMut";
                fix_safe = target_param.mutable_binding || mut_ref;
            } else {
                continue;
            }

            const std::string current_kind = gp.fn_bound_mutable ? "FnMut" : "Fn";
            const auto bound_span = find_fn_bound_token_span(text, gp, decl_limit, current_kind);
            if (!bound_span) {
                continue;
            }
            const std::string display_param =
                gp.name.starts_with("$Fn") ? target_param.name : gp.name;

            Diagnostic d;
            d.m_Code = diagnostic_rules::callable_stricter_bound.code;
            d.m_Message = "callable bound `";
            d.m_Message += current_kind;
            d.m_Message += "` on `";
            d.m_Message += display_param;
            d.m_Message += "` is stricter than needed; `";
            d.m_Message += target_kind;
            d.m_Message += "` suffices";
            d.m_Span = *bound_span;
            d.m_Location = source.Locate(d.m_Span);
            if (fix_safe) {
                d.m_Fix = target_kind;
            }
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = diagnostic_rules::callable_stricter_bound.kind;
            facts.m_Rule = diagnostic_rules::callable_stricter_bound.name;
            facts.m_Operation = "declare-bound";
            facts.m_Place = display_param;
            std::string note = "Relax `";
            note += current_kind;
            note += "` to `";
            note += target_kind;
            note += '`';
            if (fix_safe) {
                note += '.';
            } else {
                note += " (with `var ";
                note += target_param.name;
                note += "` or `&mut ";
                note += gp.name;
                note += "`).";
            }
            facts.m_Notes.push_back(std::move(note));
            out.push_back(std::move(d));
        }
    }
}

} // namespace Agni

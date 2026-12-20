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
    if (t.m_Form == Type::Form::Parameter && t.m_Name.Str() == param_name) {
        return true;
    }
    if (t.m_Element && type_mentions_param(*t.m_Element, param_name, program)) {
        return true;
    }
    if (t.m_Error && type_mentions_param(*t.m_Error, param_name, program)) {
        return true;
    }
    if (t.m_Params) {
        for (const auto& p_ty : *t.m_Params) {
            if (type_mentions_param(p_ty, param_name, program)) {
                return true;
            }
        }
    }
    if (t.m_Args) {
        for (const auto& arg : *t.m_Args) {
            if (type_mentions_param(arg.m_Type, param_name, program)) {
                return true;
            }
        }
    }
    if (program && t.m_Form == Type::Form::Named) {
        if (program->m_Structures) {
            if (const auto it = program->m_Structures->find(t.m_Name);
                it != program->m_Structures->end()) {
                if (it->second->m_Tuple) {
                    for (const auto& f : it->second->m_Fields) {
                        if (type_mentions_param(f.m_Type, param_name, program)) {
                            return true;
                        }
                    }
                }
                for (const auto& arg : it->second->m_InstanceArgs) {
                    if (type_mentions_param(arg, param_name, program)) {
                        return true;
                    }
                }
            }
        }
        if (program->m_Enumerations) {
            if (const auto it = program->m_Enumerations->find(t.m_Name);
                it != program->m_Enumerations->end()) {
                for (const auto& arg : it->second->m_InstanceArgs) {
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
    if (gp.m_Span.m_Start == 0 || gp.m_Span.m_Start > text.size()) {
        return std::nullopt;
    }
    auto is_ident_cont = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
               u == '_';
    };
    size_t pos = gp.m_Span.m_Start;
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
    return Span{ref_start, gp.m_Span.m_Start};
}

std::optional<Span> find_fn_bound_token_span(const std::string& text, const GenericParam& gp,
                                             size_t limit, std::string_view expected) {
    if (gp.m_Span.m_End >= limit || limit > text.size()) {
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
    size_t pos = gp.m_Span.m_End;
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
    if (!unit.m_Source) {
        return;
    }
    const auto& source = *unit.m_Source;
    const std::string& text = source.m_Text;
    std::vector<std::pair<size_t, size_t>> seen_ref_spans;
    auto check_redundant_fn_ref = [&](const std::vector<GenericParam>& generics, size_t start_idx,
                                      const Type& result) {
        for (size_t gp_idx = start_idx; gp_idx < generics.size(); ++gp_idx) {
            const auto& gp = generics[gp_idx];
            if (!gp.m_Ref || (!gp.m_FnBound && !gp.m_FnSignature) || gp.m_TransferBound ||
                type_mentions_param(result, gp.m_Name, &program)) {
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
            d.m_Message = "redundant `ref` on `" + gp.m_Name + "`: `Fn` bounds imply `ref`";
            d.m_Span = *rm;
            d.m_Location = source.Locate(d.m_Span);
            d.m_Fix = std::string{};
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = diagnostic_rules::callable_redundant_ref.kind;
            facts.m_Rule = diagnostic_rules::callable_redundant_ref.name;
            facts.m_Operation = "declare-bound";
            facts.m_Place = gp.m_Name;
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

    for (const auto& f : unit.m_Module.m_Functions) {
        if (f.m_Poisoned || f.m_Placeholder || f.m_Instance || f.m_AsyncBody != nullptr ||
            f.m_DefaultBodyTemplate || f.m_DefaultTemplate != nullptr ||
            f.m_DynInterface != nullptr || f.m_Builtin || f.m_SummarySkipped || f.m_PartialBody) {
            continue;
        }
        check_redundant_fn_ref(f.m_Generics, f.m_OwnerGenerics, f.m_Result);
        if (!f.m_Body) {
            continue;
        }
        const size_t decl_limit =
            (f.m_Body->m_Span.m_Start > f.m_Span.m_Start && f.m_Body->m_Span.m_Start <= f.m_Span.m_End)
                ? f.m_Body->m_Span.m_Start
                : f.m_Span.m_End;

        for (size_t gp_idx = f.m_OwnerGenerics; gp_idx < f.m_Generics.size(); ++gp_idx) {
            const auto& gp = f.m_Generics[gp_idx];
            if ((!gp.m_FnBound && !gp.m_FnSignature) || gp.m_FnBoundOnce || gp.m_ShareBound ||
                gp.m_CopyBound || gp.m_PlainBound || !gp.m_Interfaces.empty() ||
                type_mentions_param(f.m_Result, gp.m_Name, &program)) {
                continue;
            }
            std::optional<size_t> matching_param;
            bool ineligible = false;
            bool by_value = false;
            bool mut_ref = false;
            for (size_t p_idx = 0; p_idx < f.m_Parameters.size(); ++p_idx) {
                const auto& param = f.m_Parameters[p_idx];
                if (!type_mentions_param(param.m_Type, gp.m_Name)) {
                    continue;
                }
                if (matching_param.has_value()) {
                    ineligible = true;
                    break;
                }
                if (param.m_Type.m_Form == Type::Form::Parameter && param.m_Type.m_Name.Str() == gp.m_Name) {
                    by_value = true;
                } else if (param.m_Type.m_Form == Type::Form::MutableReference && param.m_Type.m_Element &&
                           param.m_Type.m_Element->m_Form == Type::Form::Parameter &&
                           param.m_Type.m_Element->m_Name.Str() == gp.m_Name) {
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
            const Parameter& target_param = f.m_Parameters[*matching_param];
            auto is_target_expr = [&](const Expr& ex) {
                if (ex.m_Kind != Expr::Kind::Name) {
                    return false;
                }
                if (target_param.m_Symbol >= 0 && ex.m_Symbol >= 0) {
                    return ex.m_Symbol == target_param.m_Symbol;
                }
                return ex.m_Text == target_param.m_Name;
            };
            auto is_direct_bound_callee = [&](const Expr* arg0) -> bool {
                if (!arg0) {
                    return false;
                }
                const Expr* inner = arg0;
                if ((inner->m_Kind == Expr::Kind::Borrow || inner->m_Kind == Expr::Kind::Move) &&
                    inner->m_Args.size() == 1) {
                    inner = inner->m_Args[0].Get();
                    if (mut_ref && inner && inner->m_Kind == Expr::Kind::Dereference &&
                        inner->m_Args.size() == 1) {
                        inner = inner->m_Args[0].Get();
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
                if (e->m_Kind == Expr::Kind::Name && is_target_expr(*e)) {
                    safe_usage = false;
                    return 0;
                }
                if (e->m_Kind == Expr::Kind::Call && e->m_LinkName == k_ClosureBoundCall &&
                    !e->m_Args.empty() && is_direct_bound_callee(e->m_Args[0].Get())) {
                    uint8_t total = 1;
                    for (size_t a_idx = 1; a_idx < e->m_Args.size(); ++a_idx) {
                        total = sat_add(total, self(self, e->m_Args[a_idx].Get()));
                    }
                    total = sat_add(total, self(self, e->m_Count.get()));
                    return total;
                }
                if (e->m_Kind == Expr::Kind::Match) {
                    uint8_t total = 0;
                    total = sat_add(total, self(self, e->m_Count.get()));
                    for (const auto& arg : e->m_Args) {
                        total = sat_add(total, self(self, arg.Get()));
                    }
                    uint8_t prior_guards = 0;
                    uint8_t arm_max = 0;
                    for (const auto& arm : e->m_Arms) {
                        if (!arm) {
                            continue;
                        }
                        const uint8_t guard_c = self(self, arm->m_Guard.Get());
                        const uint8_t body_c = sat_add(
                            self(self, arm->m_Expr.Get()),
                            arm->m_Body ? stmt_calls(arm->m_Body.Get()).max_calls() : uint8_t{0});
                        const uint8_t arm_total = sat_add(prior_guards, sat_add(guard_c, body_c));
                        arm_max = std::max(arm_max, arm_total);
                        prior_guards = sat_add(prior_guards, guard_c);
                    }
                    arm_max = std::max(arm_max, prior_guards);
                    return sat_add(total, arm_max);
                }
                uint8_t total = self(self, e->m_Count.get());
                for (const auto& arg : e->m_Args) {
                    total = sat_add(total, self(self, arg.Get()));
                }
                for (const auto& arm : e->m_Arms) {
                    if (arm) {
                        total = sat_add(total, self(self, arm->m_Guard.Get()));
                        total = sat_add(total, self(self, arm->m_Expr.Get()));
                    }
                }
                return total;
            };

            stmt_calls = [&](const Stmt* st) -> FlowResult {
                if (!st || !safe_usage) {
                    return {};
                }
                if (st->m_Kind == Stmt::Kind::Block) {
                    FlowResult acc;
                    for (const auto& sub : st->m_Statements) {
                        if (acc.exits || !safe_usage) {
                            break;
                        }
                        const FlowResult step = stmt_calls(sub.Get());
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
                if (st->m_Kind == Stmt::Kind::If || st->m_Kind == Stmt::Kind::IfLet) {
                    const uint8_t cond_c = expr_calls(expr_calls, st->m_Condition.Get());
                    const FlowResult t = stmt_calls(st->m_Body.Get());
                    const FlowResult oth =
                        st->m_Otherwise ? stmt_calls(st->m_Otherwise.Get()) : FlowResult{};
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
                if (st->m_Kind == Stmt::Kind::While || st->m_Kind == Stmt::Kind::For ||
                    st->m_Kind == Stmt::Kind::ConstFor) {
                    const FlowResult init_r = stmt_calls(st->m_Init.Get());
                    const uint8_t loop_c =
                        sat_add(expr_calls(expr_calls, st->m_Condition.Get()),
                                sat_add(stmt_calls(st->m_Increment.Get()).max_calls(),
                                        stmt_calls(st->m_Body.Get()).max_calls()));
                    if (init_r.exits) {
                        return {0, init_r.exit_calls, true};
                    }
                    const uint8_t max_loop = loop_c > 0 ? uint8_t{2} : init_r.fallthrough;
                    return {max_loop, init_r.exit_calls, false};
                }
                uint8_t total = expr_calls(expr_calls, st->m_Expr.Get());
                total = sat_add(total, expr_calls(expr_calls, st->m_Condition.Get()));
                total = sat_add(total, expr_calls(expr_calls, st->m_Place.Get()));
                total = sat_add(total, stmt_calls(st->m_Body.Get()).max_calls());
                total = sat_add(total, stmt_calls(st->m_Otherwise.Get()).max_calls());
                for (const auto& sub : st->m_Statements) {
                    total = sat_add(total, stmt_calls(sub.Get()).max_calls());
                }
                if (st->m_Kind == Stmt::Kind::Return || st->m_Kind == Stmt::Kind::Break ||
                    st->m_Kind == Stmt::Kind::Continue) {
                    return {0, total, true};
                }
                return {total, 0, false};
            };

            const FlowResult body_flow = stmt_calls(f.m_Body.Get());
            const uint8_t total_calls = body_flow.max_calls();
            if (!safe_usage || total_calls == 0) {
                continue;
            }
            std::string target_kind;
            bool fix_safe = false;
            if (total_calls == 1 && by_value) {
                target_kind = "FnOnce";
                fix_safe = true;
            } else if (!gp.m_FnBoundMutable) {
                target_kind = "FnMut";
                fix_safe = target_param.m_MutableBinding || mut_ref;
            } else {
                continue;
            }

            const std::string current_kind = gp.m_FnBoundMutable ? "FnMut" : "Fn";
            const auto bound_span = find_fn_bound_token_span(text, gp, decl_limit, current_kind);
            if (!bound_span) {
                continue;
            }
            const std::string display_param =
                gp.m_Name.starts_with("$Fn") ? target_param.m_Name : gp.m_Name;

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
                note += target_param.m_Name;
                note += "` or `&mut ";
                note += gp.m_Name;
                note += "`).";
            }
            facts.m_Notes.push_back(std::move(note));
            out.push_back(std::move(d));
        }
    }
}

} // namespace Agni

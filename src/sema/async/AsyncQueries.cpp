#include "sema/async/AsyncInternal.hpp"

#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace Agni::async_internal {

bool expression_awaits(const Expr& e);
bool statement_awaits(const Stmt& st) {
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
        if (*e && expression_awaits(**e)) {
            return true;
        }
    }
    for (const auto& inner : st.m_Statements) {
        if (inner && statement_awaits(*inner)) {
            return true;
        }
    }
    for (const S* inner : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
        if (*inner && statement_awaits(**inner)) {
            return true;
        }
    }
    return false;
}
bool arm_awaits(const MatchArm& arm) {
    return (arm.m_Guard && expression_awaits(*arm.m_Guard)) ||
           (arm.m_Expr && expression_awaits(*arm.m_Expr)) || (arm.m_Body && statement_awaits(*arm.m_Body));
}

// L10.8 (D6.7): `defer await expr;` (plus `defer discard await expr;`) is the only
// await-bearing `defer` form; nested `await` inside its operand or multi-stmt `defer` blocks stay
// refused.
bool is_defer_await(const Stmt& st) {
    if (st.m_Kind != Stmt::Kind::Defer || !st.m_Body) {
        return false;
    }
    const Stmt* inner = st.m_Body.Get();
    if ((inner->m_Kind != Stmt::Kind::Expression && inner->m_Kind != Stmt::Kind::Discard) || !inner->m_Expr ||
        inner->m_Expr->m_Kind != Expr::Kind::Await || inner->m_Expr->m_Args.empty() || !inner->m_Expr->m_Args[0]) {
        return false;
    }
    return !expression_awaits(*inner->m_Expr->m_Args[0]);
}
bool expression_awaits(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Await) {
        return true;
    }
    for (const auto& a : e.m_Args) {
        if (a && expression_awaits(*a)) {
            return true;
        }
    }
    for (const auto& arm : e.m_Arms) {
        if (arm && arm_awaits(*arm)) {
            return true;
        }
    }
    return false;
}
// Whether evaluating `e` runs code with effects that lifting an `await` past it would reorder.
bool expression_calls(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall || e.m_Kind == Expr::Kind::New) {
        return true;
    }
    for (const auto& a : e.m_Args) {
        if (a && expression_calls(*a)) {
            return true;
        }
    }
    return !e.m_Arms.empty();
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit);
void each_symbol(const Expr& e, const std::function<void(int)>& visit) {
    visit(e.m_Symbol);
    for (const auto& a : e.m_Args) {
        if (a) {
            each_symbol(*a, visit);
        }
    }
    for (const auto& arm : e.m_Arms) {
        for (int s : arm->m_Symbols) {
            visit(s);
        }
        for (const E* x : {&arm->m_Guard, &arm->m_Expr}) {
            if (*x) {
                each_symbol(**x, visit);
            }
        }
        if (arm->m_Body) {
            each_symbol(*arm->m_Body, visit);
        }
    }
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit) {
    visit(st.m_Symbol);
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
        if (*e) {
            each_symbol(**e, visit);
        }
    }
    for (const auto& inner : st.m_Statements) {
        if (inner) {
            each_symbol(*inner, visit);
        }
    }
    for (const S* inner : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
        if (*inner) {
            each_symbol(**inner, visit);
        }
    }
}


namespace {
std::string not_across_await_reason(const Program& program, const Type& type,
                                    std::set<const Structure*>& seen_structs,
                                    std::set<const Enumeration*>& seen_enums) {
    const auto has_attr = [](const std::vector<BuiltinAnnotation>& annotations) {
        return std::ranges::any_of(annotations, [](const BuiltinAnnotation& a) {
            return a.m_Space == "task" && a.m_Name == "not_across_await";
        });
    };
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Array || type.m_Form == Type::Form::Owner) {
        return type.m_Element
                   ? not_across_await_reason(program, *type.m_Element, seen_structs, seen_enums)
                   : std::string{};
    }
    if (type.m_Form == Type::Form::Result) {
        if (type.m_Element) {
            if (auto r = not_across_await_reason(program, *type.m_Element, seen_structs, seen_enums);
                !r.empty()) {
                return r;
            }
        }
        return type.m_Error ? not_across_await_reason(program, *type.m_Error, seen_structs, seen_enums)
                          : std::string{};
    }
    if (type.m_Form == Type::Form::Tuple && type.m_Params) {
        for (const auto& elem : *type.m_Params) {
            if (auto r = not_across_await_reason(program, elem, seen_structs, seen_enums);
                !r.empty()) {
                return r;
            }
        }
        return {};
    }
    if (type.m_Form != Type::Form::Named) {
        return {};
    }
    if (program.m_Structures) {
        if (auto it = program.m_Structures->find(type.m_Name); it != program.m_Structures->end()) {
            const Structure* s = it->second;
            if (has_attr(s->m_Annotations) ||
                (s->m_InstanceOf && has_attr(s->m_InstanceOf->m_Annotations))) {
                return DisplayDiagnosticType(program, type);
            }
            if (seen_structs.insert(s).second) {
                const Function* afn = s->m_AsyncFn
                                          ? s->m_AsyncFn
                                          : (s->m_InstanceOf ? s->m_InstanceOf->m_AsyncFn : nullptr);
                if (afn) {
                    for (const auto& p : afn->m_Parameters) {
                        if (auto r =
                                not_across_await_reason(program, p.m_Type, seen_structs, seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                    for (const auto& arg : s->m_InstanceArgs) {
                        if (auto r =
                                not_across_await_reason(program, arg, seen_structs, seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                } else {
                    for (const auto& field : s->m_Fields) {
                        if (auto r = not_across_await_reason(program, field.m_Type, seen_structs,
                                                             seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                }
            }
            return {};
        }
    }
    if (program.m_Enumerations) {
        if (auto it = program.m_Enumerations->find(type.m_Name); it != program.m_Enumerations->end()) {
            const Enumeration* en = it->second;
            if (has_attr(en->m_Annotations) ||
                (en->m_InstanceOf && has_attr(en->m_InstanceOf->m_Annotations))) {
                return DisplayDiagnosticType(program, type);
            }
            if (seen_enums.insert(en).second) {
                for (const auto& variant : en->m_Variants) {
                    for (const auto& field : variant.m_Fields) {
                        if (auto r = not_across_await_reason(program, field.m_Type, seen_structs,
                                                             seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                }
            }
        }
    }
    return {};
}
}  // namespace
std::string not_across_await_type(const Program& program, const Type& type) {
    std::set<const Structure*> seen_structs;
    std::set<const Enumeration*> seen_enums;
    return not_across_await_reason(program, type, seen_structs, seen_enums);
}

bool frame_holds_self(const Type& type, const Structure& target, std::set<const Structure*>& open,
           const Program& program) {
    if (type.m_Form == Type::Form::Result) {
        return frame_holds_self(*type.m_Element, target, open, program) ||
               frame_holds_self(*type.m_Error, target, open, program);
    }
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Array) {
        return frame_holds_self(*type.m_Element, target, open, program);
    }
    if (type.m_Form != Type::Form::Named) {
        return false;
    }
    const auto found = program.m_Structures->find(type.m_Name);
    if (found == program.m_Structures->end()) {
        return false;
    }
    const auto* s = found->second;
    if (s == &target) {
        return true;
    }
    if (!open.insert(s).second) {
        return false;
    }
    for (const auto& field : s->m_Fields) {
        if (frame_holds_self(field.m_Type, target, open, program)) {
            return true;
        }
    }
    return false;
}

}  // namespace Agni::async_internal

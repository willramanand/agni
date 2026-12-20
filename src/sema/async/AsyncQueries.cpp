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
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e && expression_awaits(**e)) {
            return true;
        }
    }
    for (const auto& inner : st.statements) {
        if (inner && statement_awaits(*inner)) {
            return true;
        }
    }
    for (const S* inner : {&st.body, &st.otherwise, &st.init, &st.increment}) {
        if (*inner && statement_awaits(**inner)) {
            return true;
        }
    }
    return false;
}
bool arm_awaits(const MatchArm& arm) {
    return (arm.guard && expression_awaits(*arm.guard)) ||
           (arm.expr && expression_awaits(*arm.expr)) || (arm.body && statement_awaits(*arm.body));
}

// L10.8 (D6.7): `defer await expr;` (plus `defer discard await expr;`) is the only
// await-bearing `defer` form; nested `await` inside its operand or multi-stmt `defer` blocks stay
// refused.
bool is_defer_await(const Stmt& st) {
    if (st.kind != Stmt::Defer || !st.body) {
        return false;
    }
    const Stmt* inner = st.body.get();
    if ((inner->kind != Stmt::Expression && inner->kind != Stmt::Discard) || !inner->expr ||
        inner->expr->kind != Expr::Await || inner->expr->args.empty() || !inner->expr->args[0]) {
        return false;
    }
    return !expression_awaits(*inner->expr->args[0]);
}
bool expression_awaits(const Expr& e) {
    if (e.kind == Expr::Await) {
        return true;
    }
    for (const auto& a : e.args) {
        if (a && expression_awaits(*a)) {
            return true;
        }
    }
    for (const auto& arm : e.arms) {
        if (arm && arm_awaits(*arm)) {
            return true;
        }
    }
    return false;
}
// Whether evaluating `e` runs code with effects that lifting an `await` past it would reorder.
bool expression_calls(const Expr& e) {
    if (e.kind == Expr::Call || e.kind == Expr::MethodCall || e.kind == Expr::New) {
        return true;
    }
    for (const auto& a : e.args) {
        if (a && expression_calls(*a)) {
            return true;
        }
    }
    return !e.arms.empty();
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit);
void each_symbol(const Expr& e, const std::function<void(int)>& visit) {
    visit(e.symbol);
    for (const auto& a : e.args) {
        if (a) {
            each_symbol(*a, visit);
        }
    }
    for (const auto& arm : e.arms) {
        for (int s : arm->symbols) {
            visit(s);
        }
        for (const E* x : {&arm->guard, &arm->expr}) {
            if (*x) {
                each_symbol(**x, visit);
            }
        }
        if (arm->body) {
            each_symbol(*arm->body, visit);
        }
    }
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit) {
    visit(st.symbol);
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e) {
            each_symbol(**e, visit);
        }
    }
    for (const auto& inner : st.statements) {
        if (inner) {
            each_symbol(*inner, visit);
        }
    }
    for (const S* inner : {&st.body, &st.otherwise, &st.init, &st.increment}) {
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
            return a.space == "task" && a.name == "not_across_await";
        });
    };
    if (type.form == Type::Optional || type.form == Type::Array || type.form == Type::Owner) {
        return type.element
                   ? not_across_await_reason(program, *type.element, seen_structs, seen_enums)
                   : std::string{};
    }
    if (type.form == Type::Result) {
        if (type.element) {
            if (auto r = not_across_await_reason(program, *type.element, seen_structs, seen_enums);
                !r.empty()) {
                return r;
            }
        }
        return type.error ? not_across_await_reason(program, *type.error, seen_structs, seen_enums)
                          : std::string{};
    }
    if (type.form == Type::Tuple && type.params) {
        for (const auto& elem : *type.params) {
            if (auto r = not_across_await_reason(program, elem, seen_structs, seen_enums);
                !r.empty()) {
                return r;
            }
        }
        return {};
    }
    if (type.form != Type::Named) {
        return {};
    }
    if (program.structures) {
        if (auto it = program.structures->find(type.name); it != program.structures->end()) {
            const Structure* s = it->second;
            if (has_attr(s->annotations) ||
                (s->instance_of && has_attr(s->instance_of->annotations))) {
                return display_diagnostic_type(program, type);
            }
            if (seen_structs.insert(s).second) {
                const Function* afn = s->async_fn
                                          ? s->async_fn
                                          : (s->instance_of ? s->instance_of->async_fn : nullptr);
                if (afn) {
                    for (const auto& p : afn->parameters) {
                        if (auto r =
                                not_across_await_reason(program, p.type, seen_structs, seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                    for (const auto& arg : s->instance_args) {
                        if (auto r =
                                not_across_await_reason(program, arg, seen_structs, seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                } else {
                    for (const auto& field : s->fields) {
                        if (auto r = not_across_await_reason(program, field.type, seen_structs,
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
    if (program.enumerations) {
        if (auto it = program.enumerations->find(type.name); it != program.enumerations->end()) {
            const Enumeration* en = it->second;
            if (has_attr(en->annotations) ||
                (en->instance_of && has_attr(en->instance_of->annotations))) {
                return display_diagnostic_type(program, type);
            }
            if (seen_enums.insert(en).second) {
                for (const auto& variant : en->variants) {
                    for (const auto& field : variant.fields) {
                        if (auto r = not_across_await_reason(program, field.type, seen_structs,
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
    if (type.form == Type::Result) {
        return frame_holds_self(*type.element, target, open, program) ||
               frame_holds_self(*type.error, target, open, program);
    }
    if (type.form == Type::Optional || type.form == Type::Array) {
        return frame_holds_self(*type.element, target, open, program);
    }
    if (type.form != Type::Named) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    const auto* s = found->second;
    if (s == &target) {
        return true;
    }
    if (!open.insert(s).second) {
        return false;
    }
    for (const auto& field : s->fields) {
        if (frame_holds_self(field.type, target, open, program)) {
            return true;
        }
    }
    return false;
}

}  // namespace Agni::async_internal

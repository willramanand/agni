#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni {

std::optional<size_t> Checker::parameter_index(const Function& f, const Type& t) {
    return GenericParameterIndex(f, t);
}
bool Checker::length_mentions_unbound(const Function& f, const Expr& e, const Bindings& bound) {
    if (e.kind == Expr::Name) {
        auto index = parameter_index(f, Type{e.text});
        return index && !bound[*index];
    }
    if (e.kind == Expr::Unary) {
        return length_mentions_unbound(f, *e.args[0], bound);
    }
    if (e.kind == Expr::Binary) {
        return length_mentions_unbound(f, *e.args[0], bound) ||
               length_mentions_unbound(f, *e.args[1], bound);
    }
    return false;
}
bool Checker::mentions_unbound(const Function& f, const Type& t, const Bindings& bound) const {
    if (t.form == Type::Parameter) {
        auto index = parameter_index(f, t);
        return index && !bound[*index];
    }
    if (t.traits && t.traits->parametric) {
        auto [_, args] = instance_parts(t);
        return args && std::any_of(args->begin(), args->end(), [&](const Type& arg) {
                   return mentions_unbound(f, arg, bound);
               });
    }
    if (t.form == Type::Array && t.length_expr &&
        length_mentions_unbound(f, *t.length_expr, bound)) {
        return true;
    }
    return (t.element && mentions_unbound(f, *t.element, bound)) ||
           (t.error && mentions_unbound(f, *t.error, bound));
}
// R4c c5: an instance's template and arguments (null for any other type).
std::pair<const void*, const std::vector<Type>*> Checker::instance_parts(const Type& t) const {
    if (t.form != Type::Named || !t.traits) {
        return {};
    }
    static const int tuple_sentinel = 0;
    if (auto found = program.structures->find(t.name); found != program.structures->end()) {
        if (found->second->tuple) {
            return {&tuple_sentinel, &found->second->instance_args};
        }
        if (found->second->instance_of) {
            return {found->second->instance_of, &found->second->instance_args};
        }
    }
    if (auto e = program.enumerations->find(t.name);
        e != program.enumerations->end() && e->second->instance_of) {
        return {e->second->instance_of, &e->second->instance_args};
    }
    return {};
}
// Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
const Type* Checker::array_list_element(const Type& t) const {
    if (t.form != Type::Named || !program.structures) {
        return nullptr;
    }
    const auto it = program.structures->find(t.name);
    if (it == program.structures->end()) {
        return nullptr;
    }
    const Structure* st = it->second;
    const Structure* root = st->instance_of ? st->instance_of : st;
    if (root->module_name == "std.collection.array_list" && root->name == "ArrayList" &&
        st->instance_args.size() == 1) {
        return &st->instance_args[0];
    }
    return nullptr;
}
// Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
// a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
bool Checker::unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) {
    if (pattern.form == Type::Parameter) {
        auto index = parameter_index(f, pattern);
        if (!index) {
            return pattern == actual;
        }
        if (projection_parts(pattern)) {
            // `T.Name` binds nothing; the substituted parameter type checks the argument.
            return true;
        }
        if (!bound[*index]) {
            bound[*index] = actual;
            return true;
        }
        return *bound[*index] == actual || match_default_self_types(*bound[*index], actual);
    }
    if (!NeedsSubstitution(pattern)) {
        return true; // checked against the argument by the ordinary rules
    }
    if (pattern.form == Type::Named) {
        // `Pair<T, u8>` against `Pair<i32, u8>`: same template, arguments unify.
        auto [want, want_args] = instance_parts(pattern);
        auto [have, have_args] = instance_parts(actual);
        if (!want || want != have || want_args->size() != have_args->size()) {
            return false;
        }
        for (size_t i = 0; i < want_args->size(); ++i) {
            if (!unify(f, (*want_args)[i], (*have_args)[i], bound)) {
                return false;
            }
        }
        return true;
    }
    const bool reborrow =
        pattern.form == Type::SharedReference && actual.form == Type::MutableReference;
    if (pattern.form != actual.form && !reborrow) {
        return false;
    }
    // L1444: `&T[N]` / `&mut T[N]` and `&ArrayList<T>` / `&mut ArrayList<T>` coerce to a
    // `Slice<T>` / `SliceMut<T>` view, binding the view's element parameter.
    if (pattern.reference() && pattern.element && pattern.element->form == Type::Array &&
        pattern.element->length == Type::unsized && actual.element &&
        pattern.element->element) {
        if (actual.element->form == Type::Array && actual.element->element) {
            return unify(f, *pattern.element->element, *actual.element->element, bound);
        }
        if (const Type* elem = array_list_element(*actual.element)) {
            return unify(f, *pattern.element->element, *elem, bound);
        }
    }
    if (pattern.form == Type::Array) {
        if (pattern.length == Type::unsized || actual.length == Type::unsized) {
            if (pattern.length != actual.length) {
                return false;
            }
        } else if (!pattern.length_expr) {
            if (actual.length_expr || pattern.length != actual.length) {
                return false;
            }
        } else if (pattern.length_expr->kind == Expr::Name) {
            auto index = parameter_index(f, Type{pattern.length_expr->text});
            if (!index) {
                if (!actual.length_expr || pattern.length_text != actual.length_text) {
                    return false;
                }
            } else if (!actual.length_expr) {
                Type inferred{const_argument_text(Wide(actual.length))};
                if (!bound[*index]) {
                    bound[*index] = std::move(inferred);
                } else if (*bound[*index] != inferred) {
                    return false;
                }
            } else if (actual.length_expr->kind == Expr::Name) {
                const auto* p = ConstParameter(program, actual.length_expr->text);
                Type inferred = p ? p->type : Type{actual.length_expr->text};
                inferred.form = Type::Parameter;
                if (!bound[*index]) {
                    bound[*index] = std::move(inferred);
                } else if (*bound[*index] != inferred) {
                    return false;
                }
            } else {
                const Type substituted = substitute(f, pattern, bound);
                if (aborted() || !substituted.length_expr ||
                    substituted.length_text != actual.length_text) {
                    return false;
                }
            }
        } else {
            const Type substituted = substitute(f, pattern, bound);
            if (aborted()) {
                return false;
            }
            if (substituted.length_expr) {
                if (!actual.length_expr || substituted.length_text != actual.length_text) {
                    return false;
                }
            } else if (actual.length_expr || substituted.length != actual.length) {
                return false;
            }
        }
    }
    if (pattern.signature_leaf()) { // RF2.d.2 (F-035): parameters unify pairwise
        if (!actual.signature_leaf() || pattern.params->size() != actual.params->size()) {
            return false;
        }
        for (size_t i = 0; i < pattern.params->size(); ++i) {
            if (!unify(f, (*pattern.params)[i], (*actual.params)[i], bound)) {
                return false;
            }
        }
    }
    if (pattern.element &&
        (!actual.element || !unify(f, *pattern.element, *actual.element, bound))) {
        return false;
    }
    return !pattern.error || (actual.error && unify(f, *pattern.error, *actual.error, bound));
}
// A `fn(A): R` bound signature with the call's inferred args substituted.
Type Checker::substitute_signature(const Function& f, const Type& sig, const Bindings& bound) {
    std::vector<Type> params;
    for (const auto& p : *sig.params) {
        Type sub = substitute(f, p, bound);
        if (aborted()) {
            return {};
        }
        params.push_back(std::move(sub));
    }
    Type out = substitute(f, *sig.element, bound);
    if (aborted()) {
        return {};
    }
    return Type::function_pointer(std::move(params), std::move(out), false);
}
// R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
// type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
// enclosing generic fn's own Fn-bounded parameter of the same signature.
bool Checker::meets_fn_bound(const GenericParam& p, const Type& sig, const Type& argument) {
    return SatisfiesFnBound(program, p, sig, argument,
                              argument.form == Type::Parameter ? fn_bounded(argument)
                                                               : nullptr);
}
// SA.9 (spec 11): the call-interface conformance of a concrete type. A closure type conforms
// to `Fn` / `FnMut` / `FnOnce` by its body (D752); a native `fn(A): R` pointer conforms to
// `Fn(A): R` (so to FnMut and FnOnce too): no conversion rule, the pointer is one more
// conforming type. An `extern C fn(..)` pointer does not conform.
std::optional<FnConformance> Checker::fn_conformance(const Type& argument) const {
    return ClosureFnConformance(program, argument);
}
// The native `fn(..)` signature a conforming closure type or fn pointer carries (D861).
std::optional<Type> Checker::fn_argument_signature(const Type& argument) const {
    if (auto conforms = fn_conformance(argument)) {
        return std::move(conforms->signature);
    }
    return std::nullopt;
}
// The enclosing generic fn's Fn-bounded parameter `t` names, else nullptr.
const GenericParam* Checker::fn_bounded(const Type& t) const {
    if (t.form != Type::Parameter || !current_function) {
        return nullptr;
    }
    for (const auto& p : current_function->generics) {
        if (p.name == t.name && p.fn_signature) {
            return &p;
        }
    }
    return nullptr;
}
Type Checker::substitute(const Function& f, const Type& t, const Bindings& bound) {
    return SubstituteGeneric(program, f, t, bound);
}
std::optional<Span> Checker::callable_argument_span(const Expr& call, const Function& f,
                                                  const GenericParam& p) {
    std::optional<Span> use;
    for (size_t j = 0; j < f.parameters.size() && j < call.args.size(); ++j) {
        const auto& param = f.parameters[j].type;
        const auto& type = param.reference() ? *param.element : param;
        if (type.form == Type::Parameter && type.name == p.name) {
            if (use) {
                return std::nullopt; // Two arguments share the same callable parameter.
            }
            use = call.args[j]->span;
        }
    }
    return use;
}
Type Checker::substitute_call_result(const Expr& call, const Function& f, const Bindings& bound) {
    const auto void_slots =
        std::ranges::count_if(bound, [](const auto& t) { return t && t->name == "void"; });
    if (void_slots == 0) {
        return substitute(f, f.result, bound);
    }
    std::vector<VoidCallback> callbacks;
    for (const auto& p : f.generics) {
        if (!p.fn_signature || p.fn_signature->element->form != Type::Parameter) {
            continue;
        }
        const auto i = parameter_index(f, *p.fn_signature->element);
        if (i && bound[*i] && bound[*i]->name == "void") {
            const auto use = callable_argument_span(call, f, p);
            callbacks.push_back({*i, use.value_or(call.span), use ? &p : nullptr});
        }
    }
    const auto* owner = callbacks.empty() ? nullptr : FindDeclarationOwner(program, f);
    // A failure inside result substitution has no slot identity. Only
    // name a callback when it is the sole possible source of void.
    const auto* callback =
        callbacks.size() == 1 && void_slots == 1 ? &callbacks.front() : nullptr;
    const VoidResultUse context(program, s, callback ? callback->use : call.span,
                                callback ? callback->bound : nullptr,
                                owner ? owner->source : nullptr);
    auto made = substitute(f, f.result, bound);
    if (aborted()) {
        return {};
    }
    if (!program.navigating && !f.builtin) {
        void_calls.push_back(
            {call.instance_call, call.span, std::move(callbacks), context.declaration});
    }
    return made;
}
bool Checker::satisfies(const Type& type, const Interface* interface) {
    return SatisfiesInterface(program, type, interface);
}
Type Checker::generic_call(E& e, const Function& f, const std::optional<Type>& expected, bool instance) {
    const bool operands = std::exchange(generic_operator, false); // nested calls: plain
    Bindings bound(f.generics.size());
    if (e->type_args) {
        const auto& written = *e->type_args;
        // D476: args written on the type (`Pair<u8>.make()`) bind the template's params;
        // args on the method (`p.m<T>()`) bind the method's own.
        // L7.3: synthetic `$Fn*` bounds from bare `f: FnMut(..)` params are always inferred.
        const size_t first = e->type_args_on_type ? 0 : f.owner_generics;
        const size_t all_want =
            e->type_args_on_type ? f.owner_generics : (f.generics.size() - f.owner_generics);
        size_t want = 0;
        if (e->type_args_on_type) {
            want = f.owner_generics;
        } else {
            for (size_t gi = f.owner_generics; gi < f.generics.size(); ++gi) {
                if (!f.generics[gi].name.starts_with("$Fn")) {
                    ++want;
                }
            }
        }
        const bool bind_all = written.size() == all_want;
        if (!bind_all && written.size() != want) {
            // D459: D115 names an E04xx code, not indexed yet; E0102 until it lands.
            fail_nonthrowing(s, "E0102",
                             "'" + e->text + "' takes " + std::to_string(want) + " type argument" +
                                 (want == 1 ? "" : "s") +
                                 (e->type_args_on_type ? " on its type" : "") + ", got " +
                                 std::to_string(written.size()),
                             GenericNameSpan(s, *e));
            return {};
        }
        size_t wi = 0;
        for (size_t slot = first; wi < written.size() && slot < f.generics.size(); ++slot) {
            const auto& param = f.generics[slot];
            if (!bind_all && param.name.starts_with("$Fn")) {
                continue;
            }
            if (param.const_type) {
                if (written[wi].resolved) {
                    bound[slot] = written[wi].type;
                } else {
                    const LocalNames locals = LocalBindingNames(scopes);
                    bound[slot] = ConstTypeArgument(program, unit, param, e->text,
                                                      written[wi], &locals);
                    if (aborted()) {
                        return {};
                    }
                }
                ++wi;
                continue;
            }
            if (written[wi].value) {
                fail_nonthrowing(s, "E0102",
                                 "type parameter '" + param.name + "' of '" + e->text +
                                     "' takes a type, not a constant",
                                 written[wi].span);
                return {};
            }
            const bool uninit_arg =
                e->type_args_on_type && ((f.method_type && f.method_type->traits &&
                                          f.method_type->traits->never_drops) ||
                                         (f.result.traits && f.result.traits->never_drops));
            const UninitLinearArrayScope uninit_scope(uninit_arg);
            bound[slot] = written[wi].resolved
                              ? written[wi].type
                              : ResolveLocalType(program, unit, scopes, written[wi].type, written[wi].span);
            if (aborted()) {
                return {};
            }
            ++wi;
        }
    }
    if (instance && f.owner_generics && !e->args.empty()) {
        // D476: the receiver's instance binds the template's params (`p.m()` on a
        // `Pair<u8, u64>`), seen through references / owners on both sides.
        Type pattern = f.parameters[0].type, told = e->args[0]->type;
        while (pattern.reference() || pattern.form == Type::Owner) {
            pattern = *pattern.element;
        }
        while (told.reference() || told.form == Type::Owner) {
            told = *told.element;
        }
        if (f.sealed_builtin && told.form == Type::Array) {
            told = Type::array(*told.element, Type::unsized); // R5c.1: arrays auto-view
        }
        if (!unify(f, pattern, told, bound)) {
            if (aborted()) {
                return {};
            }
            fail_nonthrowing(s, "E0102",
                             "receiver of '" + e->text + "' is " + display_type(e->args[0]->type) +
                                 ", which does not fit " + display_type(f.parameters[0].type),
                             e->args[0]->span);
            return {};
        }
        if (aborted()) {
            return {};
        }
    }
    if (expected && mentions_unbound(f, f.result, bound)) {
        // A clash is not an error here: the ordinary result check reports it.
        Bindings trial = bound;
        if (unify(f, f.result, *expected, trial)) {
            bound = std::move(trial);
        }
        if (aborted()) {
            return {};
        }
    }
    std::vector<bool> checked(e->args.size(), false);
    // A bare generic call argument (`make()`) cannot tell its own parameters alone; it waits
    // for the other arguments, then takes the substituted parameter type as its expected one.
    const auto bare_generic_call = [&](const E& arg) {
        if (arg->kind != Expr::Call || arg->type_args ||
            arg->text.find_last_of('.') != std::string::npos) {
            return false;
        }
        const auto* g = find_function(arg->text, arg->span);
        return g && !g->generics.empty() && NeedsSubstitution(g->result);
    };
    const auto infer_from = [&](size_t i, bool deferrable) {
        const Type& pattern = f.parameters[i].type;
        // A method's receiver never mentions the method's own parameters (D468); it is
        // checked as a receiver below.
        if ((instance && i == 0) || !mentions_unbound(f, pattern, bound)) {
            return false;
        }
        // A name, borrow or typed literal tells its type without being checked; anything
        // else (an integer literal, an expression) is checked on its own first.
        Bindings trial = bound;
        struct HintScope {
            bool& flag;
            bool outer;
            explicit HintScope(bool& f) : flag(f), outer(f) {
                flag = true;
            }
            ~HintScope() {
                flag = outer;
            }
        };
        std::optional<Type> told;
        {
            HintScope scope(infer_hint);
            told = hint(e->args[i]);
        }
        if (aborted()) {
            return false;
        }
        if (told && unify(f, pattern, *told, trial)) {
            bound = std::move(trial);
        }
        if (aborted()) {
            return false;
        }
        if (!mentions_unbound(f, pattern, bound)) {
            return false;
        }
        if (deferrable && bare_generic_call(e->args[i])) {
            return true;
        }
        if (aborted()) {
            return false;
        }
        // L7.3: an immediate callable parameter (generic `F: Fn..`, `fn(A): R`, `&Fn(A): R`,
        // `own Fn(A): R`) supplies parameter types (and concrete output if bound) to a
        // closure literal. Defer when parameter types or an inferred output are not bound yet.
        std::optional<Type> closure_expected;
        std::optional<Type> callback_result;
        const auto& arg = *e->args[i];
        const bool borrowed = pattern.reference() && arg.kind == Expr::Borrow;
        const auto& value = borrowed ? *arg.args[0] : arg;
        const auto& parameter = borrowed ? *pattern.element : pattern;
        const auto closure_lit = [&](const Expr& v) -> Function* {
            const Expr* target = &v;
            if (target->kind == Expr::New && target->args.size() == 1 && target->args[0]) {
                target = target->args[0].get();
            }
            if (target->kind == Expr::Name && target->text.starts_with("$closure")) {
                const auto it = functions.find(target->text);
                return it != functions.end() && it->second->closure ? it->second : nullptr;
            }
            return nullptr;
        };
        if (Function* cl = closure_lit(value)) {
            const Type* bound_sig = nullptr;
            std::string iface_kind = "Fn";
            if (parameter.form == Type::Parameter) {
                const auto index = parameter_index(f, parameter);
                if (index && f.generics[*index].fn_signature) {
                    bound_sig = &*f.generics[*index].fn_signature;
                    iface_kind = f.generics[*index].fn_bound_once      ? "FnOnce"
                                 : f.generics[*index].fn_bound_mutable ? "FnMut"
                                                                       : "Fn";
                }
            } else if (parameter.fn_pointer() || parameter.fn_interface()) {
                bound_sig = &parameter;
            } else if ((parameter.reference() || parameter.form == Type::Owner) &&
                       parameter.element && parameter.element->fn_interface()) {
                bound_sig = parameter.element.get();
                iface_kind = parameter.element->name.str();
            }
            if (bound_sig && bound_sig->params) {
                const bool params_unbound =
                    std::ranges::any_of(*bound_sig->params, [&](const Type& pt) {
                        return mentions_unbound(f, pt, bound);
                    });
                const bool output_unbound =
                    bound_sig->element && mentions_unbound(f, *bound_sig->element, bound);
                const bool omits_result =
                    cl->infer_closure_result ||
                    (cl->result.form == Type::Named && cl->result.name.empty());
                if (deferrable && (params_unbound || (omits_result && output_unbound))) {
                    return true;
                }
                std::vector<Type> resolved_params;
                bool any_param_bound = false;
                for (const auto& sp : *bound_sig->params) {
                    if (!mentions_unbound(f, sp, bound)) {
                        Type sub = substitute(f, sp, bound);
                        if (aborted()) {
                            return false;
                        }
                        resolved_params.push_back(std::move(sub));
                        any_param_bound = true;
                    } else {
                        resolved_params.push_back(Type{""});
                    }
                }
                std::optional<Type> resolved_out;
                if (bound_sig->element && !output_unbound) {
                    Type out = substitute(f, *bound_sig->element, bound);
                    if (aborted()) {
                        return false;
                    }
                    resolved_out = std::move(out);
                    callback_result = *resolved_out;
                }
                if (any_param_bound || resolved_out || bound_sig->params->empty()) {
                    Type sig_iface =
                        Type::fn_interface_type(iface_kind, std::move(resolved_params),
                                                resolved_out.value_or(Type{""}));
                    callback_result = std::move(sig_iface);
                    if (!output_unbound &&
                        (parameter.fn_pointer() ||
                         (pattern.form == Type::Owner && pattern.element &&
                          pattern.element->fn_interface()) ||
                         (borrowed && pattern.element && pattern.element->fn_interface()))) {
                        Type exp = substitute(f, pattern, bound);
                        if (aborted()) {
                            return false;
                        }
                        closure_expected = std::move(exp);
                    }
                }
            }
        }
        expression(e->args[i], closure_expected,
                   callback_result ? ExpectedType(&*callback_result) : ExpectedType{});
        if (aborted()) {
            return false;
        }
        checked[i] = true;
        if (!unify(f, pattern, e->args[i]->type, bound)) {
            if (aborted()) {
                return false;
            }
            fail_nonthrowing(s, "E0102",
                             "argument " + std::to_string(i + 1) + " of '" + e->text + "' is " +
                                 display_type(e->args[i]->type) + ", which does not fit " +
                                 display_type(pattern),
                             e->args[i]->span);
            return false;
        }
        if (aborted()) {
            return false;
        }
        return false;
    };
    std::vector<size_t> deferred;
    for (size_t i = 0; i < e->args.size(); ++i) {
        if (infer_from(i, true)) {
            deferred.push_back(i);
        }
        if (aborted()) {
            return {};
        }
    }
    for (size_t i : deferred) {
        infer_from(i, false);
        if (aborted()) {
            return {};
        }
    }
    // R8.1 (D861): `F: FnOnce(): R` bound to a closure or fn pointer tells the parameters
    // its signature mentions (`spawn(fn (): i32 { .. })` binds R = i32).
    for (size_t i = 0; i < f.generics.size(); ++i) {
        const auto& p = f.generics[i];
        if (p.fn_signature && bound[i] && mentions_unbound(f, *p.fn_signature, bound)) {
            if (const auto told = fn_argument_signature(*bound[i])) {
                Bindings trial = bound;
                if (unify(f, *p.fn_signature, *told, trial)) {
                    bound = std::move(trial);
                }
                if (aborted()) {
                    return {};
                }
            }
        }
    }
    for (size_t i = 0; i < f.generics.size(); ++i) {
        if (!bound[i]) {
            // D459: D115 names an E04xx code, not indexed yet.
            fail_nonthrowing(s, "E0102",
                             std::string("cannot infer ") +
                                 (f.generics[i].const_type ? "const" : "type") + " parameter '" +
                                 f.generics[i].name + "' of '" + e->text +
                                 "'; write it explicitly: " + e->text + "<..>(..)",
                             e->span);
            return {};
        }
        const auto& p = f.generics[i];
        const Type& argument = *bound[i];
        if (p.const_type) {
            if (IsConstArgument(argument)) {
                ConstArgRangeCheck(s, p, e->text, const_argument_value(argument), e->span);
                if (aborted()) {
                    return {};
                }
            } else if (const auto* enclosing = ConstParameter(program, argument.name.str());
                       enclosing && enclosing->const_type->name != p.const_type->name) {
                fail_nonthrowing(s, "E0102",
                                 "const parameter '" + p.name + "' of '" + e->text +
                                     "' has type " + p.const_type->name + ", got '" +
                                     enclosing->name + "' of type " +
                                     enclosing->const_type->name,
                                 e->span);
                return {};
            }
            continue;
        }
        const auto unmet = [&](const std::string& bound_name, const char* code,
                               const std::string& hint = {},
                               const FnConformance* callback = nullptr) {
            // E0414 = no declared conformance (D568); `Copy` is no impl, so E0102 (D593).
            std::string message;
            if (!callback || !callback->literal) {
                message = "type ";
            }
            message += display_type(argument);
            if (callback && callback->literal) {
                const auto kind = callback->once_body      ? "FnOnce"
                                  : callback->mutable_body ? "FnMut"
                                                           : "Fn";
                message += " with signature ";
                message += kind;
                message += display_type(callback->signature).substr(2);
                if (callback->literal->borrow_from == "self" ||
                    (callback->literal->async_function &&
                     !callback->literal->closure_captures.empty())) {
                    message += " from self";
                }
            }
            message += " does not implement ";
            message += bound_name;
            if (p.name.starts_with("$Fn")) {
                message += ", required by callable parameter in '";
            } else {
                message += ", required by the bound of '";
                message += p.name;
                message += "' in '";
            }
            message += e->text;
            message += '\'';
            if (std::string_view(code) == "E0863" || std::string_view(code) == "E0864") {
                RejectMarkerBound(program, s, e->span, argument, p,
                                    FindDeclarationOwner(program, f), bound_name, "call",
                                    std::move(message), hint + DeclaredBoundHelp(program, f));
                return;
            }
            message += BoundFailureTail(program, bound_name, argument);
            message += hint;
            message += DeclaredBoundHelp(program, f);
            if (!callback) {
                fail_nonthrowing(s, code, message, e->span);
                return;
            }
            // The argument belongs to the caller. A separately bound literal
            // and a requirement in another module each own their own span.
            const Span use = callable_argument_span(*e, f, p).value_or(e->span);
            Diagnostic diagnostic{code, std::move(message), use, s.Locate(use)};
            if (const auto* literal = callback->literal) {
                const auto* owner = FindDeclarationOwner(program, *literal);
                if (owner && (owner != &unit || literal->span.m_Start < use.m_Start ||
                              literal->span.m_End > use.m_End)) {
                    diagnostic.m_Related.push_back(
                        {owner->source->Locate(literal->span), "closure defined here"});
                }
            }
            if (const auto* owner = FindDeclarationOwner(program, f)) {
                diagnostic.m_Related.push_back(
                    {owner->source->Locate(p.span), "callable bound declared here"});
            }
            record_stop(s, std::move(diagnostic));
        };
        // R6a.7 slice 3 (spec 14): a c opaque type has no size or value, so `rd<T>(p: T*)`
        // inferred from a `Tally*` must not bind T to it (the body reads and binds a T).
        if (argument.form == Type::Named && !argument.args) {
            if (const auto opaque = program.structures->find(argument.name);
                opaque != program.structures->end() && opaque->second->c_opaque) {
                fail_nonthrowing(s, "E0607",
                                 "c opaque type '" + opaque->second->name +
                                     "' has no size or value; it cannot bind type parameter '" +
                                     p.name + "' of '" + e->text + "' (use it behind a pointer)",
                                 e->span);
                return {};
            }
        }
        // SA.6: a type parameter argument is Copy when its own declaration says so (Copy or
        // Plain), the rule CheckInstanceBounds uses (`dup<T: Copy>` calling `c.get()`).
        const GenericParam* declared = argument.form == Type::Parameter
                                           ? ScopeTypeParameter(program, argument)
                                           : nullptr;
        if (p.copy_bound &&
            !(declared ? declared->copy_bound || declared->plain_bound : argument.copyable())) {
            unmet("Copy", "E0102");
            return {};
        }
        if (p.fn_signature) {
            const auto required = substitute_signature(f, *p.fn_signature, bound);
            if (aborted()) {
                return {};
            }
            if (!meets_fn_bound(p, required, argument)) {
                const auto callback = fn_conformance(argument);
                unmet(std::string(p.fn_bound_once      ? "FnOnce"
                                  : p.fn_bound_mutable ? "FnMut"
                                                       : "Fn") +
                          display_type(required).substr(2) +
                          (p.fn_bound_lending ? " from self" : ""),
                      "E0414", {}, callback ? &*callback : nullptr);
                return {};
            }
        }
        if (p.plain_bound && !PlainType(program, argument)) {
            unmet("Plain", "E0832");
            return {};
        }
        if (p.share_bound && !MarkerType(program, argument, true)) {
            unmet("Share", "E0863");
            return {};
        }
        if (p.transfer_bound && !MarkerType(program, argument, false)) {
            unmet("Transfer", "E0863");
            return {};
        }
        if (p.reload_safe_bound && !MarkerType(program, argument, MarkerKind::kReloadSafe)) {
            unmet("ReloadSafe", "E0864");
            return {};
        }
        if (p.record_bound && !is_meta_record(program, argument) &&
            !is_self_record_ok(argument)) {
            unmet("meta::Record", "E0102");
            return {};
        }
        if (p.enum_bound && !is_meta_enum(program, argument) && !is_self_enum_ok(argument)) {
            unmet("meta::Enum", "E0102");
            return {};
        }
        if (p.no_drop_bound && !SatisfiesNoDrop(argument, declared)) {
            unmet("NoDrop", "E0102");
            return {};
        }
        if (p.owned_bound && !SatisfiesOwned(argument, declared)) {
            unmet("Owned", "E0102");
            return {};
        }
        // H9.2 (spec 14): a dylib symbol is a C code pointer or a raw data pointer; any other
        // F would read the address as a value of the wrong shape. A parameter argument (a
        // generic body) is checked where its instance is made.
        if (f.foreign_symbol && argument.form != Type::Parameter && !argument.c_fn_pointer() &&
            !argument.pointer()) {
            fail_nonthrowing(s, "E0872",
                             "type " + display_type(argument) + " cannot be a dylib symbol: '" +
                                 e->text +
                                 "' takes an `extern C fn(..)` pointer type or a raw pointer "
                                 "(`T*` / `const T*`)",
                             e->span);
            return {};
        }
        if (f.foreign_table && argument.form != Type::Parameter) {
            link_table_check(argument, e->span, e->text);
            if (aborted()) {
                return {};
            }
        }
        if (program.reflect_role(f) == ReflectRole::Query && argument.form != Type::Parameter) {
            reflect_check(argument, e->span);
            if (aborted()) {
                return {};
            }
        }
        // R4-5 slice 3: a closure view type inferred from the expected result
        // (`let f: &mut FnMut(..) = arena.create(fn ..)`) is no value type.
        if (argument.fn_interface()) {
            fail_nonthrowing(s, "E0901",
                             "a closure type " + display_type(argument) +
                                 " cannot be the type argument '" + p.name + "' of '" + e->text +
                                 "' (only usable behind `&` / `&mut` / `own`); bind the call's result "
                                 "first, then convert it",
                             e->span);
            return {};
        }
        // D-C216 / D824: a Linear argument needs a `<linear P>` parameter; a plain one may
        // drop or leak it (`Shared.new(move v)` with a `<linear T>` v).
        if (std::optional<std::unordered_set<std::string_view>> seen;
            !p.linear && holds_linear(argument, seen)) {
            fail_nonthrowing(s, "E0126",
                             "type " + display_type(argument) + " is linear, but '" + p.name +
                                 "' in '" + e->text +
                                 "' does not admit linear types (declare `<linear " + p.name +
                                 ">`)",
                             e->span);
            return {};
        }
        for (size_t j = 0; j < p.interfaces.size(); ++j) {
            const auto* interface = p.interfaces[j].second;
            const auto& written =
                j < p.interface_args.size() ? p.interface_args[j] : std::vector<Type>{};
            if (!SatisfiesBound(program, argument, interface, written)) {
                unmet(BoundDisplay(program, interface, written), "E0414",
                      MissingBoundHint(program, argument, interface));
                return {};
            }
            CheckOutputIsSelf(program, p, j, argument, "'" + e->text + "'", s, e->span);
            if (aborted()) {
                return {};
            }
        }
        // DF.3a (D122): a borrowed argument needs a `<ref P>` parameter (a plain one may
        // store it anywhere). A closure bound implies `ref` (D122, d3). After the bound
        // checks (D762): an argument that meets no bound reports that first (E0414).
        if (!p.ref && !p.owned_bound && !p.fn_signature && stores_borrow(argument)) {
            RejectBorrowedArgument(program, s, e->span, p, argument, e->text,
                                     FindDeclarationOwner(program, f), true,
                                     callable_argument_span(*e, f, p));
            return {};
        } else if (!p.ref && p.fn_signature && p.transfer_bound && stores_borrow(argument)) {
            // D861: a Transfer closure bound takes owned closures only.
            std::string message = "closure for '";
            message += p.name;
            message += "' in '";
            message += e->text;
            message += "' borrows its captures, but a Transfer closure may outlive this frame "
                       "(another thread runs it); move them in with `fn [move x, ..]`";
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::borrow_transfer_capture, e->span, std::move(message),
                "pass-closure",
                "Pass a closure whose captures own their data for the lifetime of the task.");
            diagnostic.m_Facts->m_Place = p.name;
            record_stop(s, std::move(diagnostic));
            return {};
        }
    }
    for (size_t i = 0; i < e->args.size(); ++i) {
        auto want = substitute(f, f.parameters[i].type, bound);
        if (aborted()) {
            return {};
        }
        if (checked[i]) {
            coerce(e->args[i], want);
        } else if (instance && i == 0) {
            receiver(e->args[i], want);
        } else if (operands && want.reference()) {
            // R5c.1 slice 3: `a == b` on a generic instance (`ArrayList<i32>`) passes `b`
            // as `&b`, as the non-generic operator path does.
            const auto given = hint(e->args[i]);
            if (aborted()) {
                return {};
            }
            if (given && given->reference()) {
                expression(e->args[i]);
            } else {
                expression(e->args[i], *want.element);
            }
            if (aborted()) {
                return {};
            }
            receiver(e->args[i], want);
        } else {
            expression(e->args[i], want);
        }
        if (aborted()) {
            return {};
        }
    }
    // R4c c4 (D116): record the instance; a concrete one links by its mangled name now, one
    // inside a generic body (args mention our own parameters) when its clone substitutes.
    auto call = std::make_shared<InstanceCall>();
    call->generic = &f;
    bool concrete = true;
    for (const auto& argument : bound) {
        call->args.push_back(argument.value_or(Type{}));
        concrete = concrete && !NeedsSubstitution(call->args.back());
    }
    if (concrete) {
        e->link_name = instance_link_name(f.link_name, call->args);
        if (!program.navigating && !f.builtin) {
            concrete_generic_calls.push_back({&f, call->args, &unit, e->span});
        }
    } else if (current_function && !current_function->generics.empty() && !program.navigating &&
               !f.builtin) {
        generic_call_edges.push_back({current_function, &f, call->args});
    }
    {
        const EffectCaptureScope fx_scope(program);
        if (auto effect = fx_scope.Recorder()) {
            effect->FunctionArgs(SummaryEffect::kGenericCall, f, call->args, concrete);
        }
        e->instance_call = std::move(call);
    }
    Type made = substitute_call_result(*e, f, bound);
    if (aborted()) {
        return {};
    }
    if (!NeedsSubstitution(made) && !f.generics.empty()) {
        ValidateInstantiatedBorrowResult(program, s, e->span, f, made);
        if (aborted()) {
            return {};
        }
    }
    // R8.1: `R fails E` with R bound here names a result shape nothing spelled yet
    // (`Result<i32, i32>`); register it so a match on the call finds its enum. Also when it
    // names the caller's own parameters (`JoinHandle<T> fails io::Error` in a generic body:
    // E9000 "invalid map<K, T> key" at the match before r8-3).
    if (made.form == Type::Result && !program.enumerations->contains(made.name)) {
        made = ResolveResultShape(program, unit, made, e->span);
        if (aborted()) {
            return {};
        }
    }
    // H4.2: `Atomic<f32>.new(..)` makes its instance here, with no written `Atomic<f32>`
    // type for make_instance to check (the only way to a value, so E0860 stays complete).
    if (const Structure* atomic = atomic_structure(made)) {
        if (const auto why = AtomicLockFree(program, atomic->instance_args[0]);
            !why.empty()) {
            fail_nonthrowing(s, "E0860", why, e->span);
            return {};
        }
    }
    return made;
}

}  // namespace Agni

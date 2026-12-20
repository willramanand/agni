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
    if (e.m_Kind == Expr::Kind::Name) {
        auto index = parameter_index(f, Type{e.m_Text});
        return index && !bound[*index];
    }
    if (e.m_Kind == Expr::Kind::Unary) {
        return length_mentions_unbound(f, *e.m_Args[0], bound);
    }
    if (e.m_Kind == Expr::Kind::Binary) {
        return length_mentions_unbound(f, *e.m_Args[0], bound) ||
               length_mentions_unbound(f, *e.m_Args[1], bound);
    }
    return false;
}
bool Checker::mentions_unbound(const Function& f, const Type& t, const Bindings& bound) const {
    if (t.m_Form == Type::Form::Parameter) {
        auto index = parameter_index(f, t);
        return index && !bound[*index];
    }
    if (t.m_Traits && t.m_Traits->m_Parametric) {
        auto [_, args] = instance_parts(t);
        return args && std::any_of(args->begin(), args->end(), [&](const Type& arg) {
                   return mentions_unbound(f, arg, bound);
               });
    }
    if (t.m_Form == Type::Form::Array && t.m_LengthExpr &&
        length_mentions_unbound(f, *t.m_LengthExpr, bound)) {
        return true;
    }
    return (t.m_Element && mentions_unbound(f, *t.m_Element, bound)) ||
           (t.m_Error && mentions_unbound(f, *t.m_Error, bound));
}
// R4c c5: an instance's template and arguments (null for any other type).
std::pair<const void*, const std::vector<Type>*> Checker::instance_parts(const Type& t) const {
    if (t.m_Form != Type::Form::Named || !t.m_Traits) {
        return {};
    }
    static const int tuple_sentinel = 0;
    if (auto found = program.m_Structures->find(t.m_Name); found != program.m_Structures->end()) {
        if (found->second->m_Tuple) {
            return {&tuple_sentinel, &found->second->m_InstanceArgs};
        }
        if (found->second->m_InstanceOf) {
            return {found->second->m_InstanceOf, &found->second->m_InstanceArgs};
        }
    }
    if (auto e = program.m_Enumerations->find(t.m_Name);
        e != program.m_Enumerations->end() && e->second->m_InstanceOf) {
        return {e->second->m_InstanceOf, &e->second->m_InstanceArgs};
    }
    return {};
}
// Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
const Type* Checker::array_list_element(const Type& t) const {
    if (t.m_Form != Type::Form::Named || !program.m_Structures) {
        return nullptr;
    }
    const auto it = program.m_Structures->find(t.m_Name);
    if (it == program.m_Structures->end()) {
        return nullptr;
    }
    const Structure* st = it->second;
    const Structure* root = st->m_InstanceOf ? st->m_InstanceOf : st;
    if (root->m_ModuleName == "std.collection.array_list" && root->m_Name == "ArrayList" &&
        st->m_InstanceArgs.size() == 1) {
        return &st->m_InstanceArgs[0];
    }
    return nullptr;
}
// Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
// a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
bool Checker::unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) {
    if (pattern.m_Form == Type::Form::Parameter) {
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
    if (pattern.m_Form == Type::Form::Named) {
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
        pattern.m_Form == Type::Form::SharedReference && actual.m_Form == Type::Form::MutableReference;
    if (pattern.m_Form != actual.m_Form && !reborrow) {
        return false;
    }
    // L1444: `&T[N]` / `&mut T[N]` and `&ArrayList<T>` / `&mut ArrayList<T>` coerce to a
    // `Slice<T>` / `SliceMut<T>` view, binding the view's element parameter.
    if (pattern.Reference() && pattern.m_Element && pattern.m_Element->m_Form == Type::Form::Array &&
        pattern.m_Element->m_Length == Type::k_Unsized && actual.m_Element &&
        pattern.m_Element->m_Element) {
        if (actual.m_Element->m_Form == Type::Form::Array && actual.m_Element->m_Element) {
            return unify(f, *pattern.m_Element->m_Element, *actual.m_Element->m_Element, bound);
        }
        if (const Type* elem = array_list_element(*actual.m_Element)) {
            return unify(f, *pattern.m_Element->m_Element, *elem, bound);
        }
    }
    if (pattern.m_Form == Type::Form::Array) {
        if (pattern.m_Length == Type::k_Unsized || actual.m_Length == Type::k_Unsized) {
            if (pattern.m_Length != actual.m_Length) {
                return false;
            }
        } else if (!pattern.m_LengthExpr) {
            if (actual.m_LengthExpr || pattern.m_Length != actual.m_Length) {
                return false;
            }
        } else if (pattern.m_LengthExpr->m_Kind == Expr::Kind::Name) {
            auto index = parameter_index(f, Type{pattern.m_LengthExpr->m_Text});
            if (!index) {
                if (!actual.m_LengthExpr || pattern.m_LengthText != actual.m_LengthText) {
                    return false;
                }
            } else if (!actual.m_LengthExpr) {
                Type inferred{const_argument_text(Wide(actual.m_Length))};
                if (!bound[*index]) {
                    bound[*index] = std::move(inferred);
                } else if (*bound[*index] != inferred) {
                    return false;
                }
            } else if (actual.m_LengthExpr->m_Kind == Expr::Kind::Name) {
                const auto* p = ConstParameter(program, actual.m_LengthExpr->m_Text);
                Type inferred = p ? p->m_Type : Type{actual.m_LengthExpr->m_Text};
                inferred.m_Form = Type::Form::Parameter;
                if (!bound[*index]) {
                    bound[*index] = std::move(inferred);
                } else if (*bound[*index] != inferred) {
                    return false;
                }
            } else {
                const Type substituted = substitute(f, pattern, bound);
                if (aborted() || !substituted.m_LengthExpr ||
                    substituted.m_LengthText != actual.m_LengthText) {
                    return false;
                }
            }
        } else {
            const Type substituted = substitute(f, pattern, bound);
            if (aborted()) {
                return false;
            }
            if (substituted.m_LengthExpr) {
                if (!actual.m_LengthExpr || substituted.m_LengthText != actual.m_LengthText) {
                    return false;
                }
            } else if (actual.m_LengthExpr || substituted.m_Length != actual.m_Length) {
                return false;
            }
        }
    }
    if (pattern.SignatureLeaf()) { // RF2.d.2 (F-035): parameters unify pairwise
        if (!actual.SignatureLeaf() || pattern.m_Params->size() != actual.m_Params->size()) {
            return false;
        }
        for (size_t i = 0; i < pattern.m_Params->size(); ++i) {
            if (!unify(f, (*pattern.m_Params)[i], (*actual.m_Params)[i], bound)) {
                return false;
            }
        }
    }
    if (pattern.m_Element &&
        (!actual.m_Element || !unify(f, *pattern.m_Element, *actual.m_Element, bound))) {
        return false;
    }
    return !pattern.m_Error || (actual.m_Error && unify(f, *pattern.m_Error, *actual.m_Error, bound));
}
// A `fn(A): R` bound signature with the call's inferred args substituted.
Type Checker::substitute_signature(const Function& f, const Type& sig, const Bindings& bound) {
    std::vector<Type> params;
    for (const auto& p : *sig.m_Params) {
        Type sub = substitute(f, p, bound);
        if (aborted()) {
            return {};
        }
        params.push_back(std::move(sub));
    }
    Type out = substitute(f, *sig.m_Element, bound);
    if (aborted()) {
        return {};
    }
    return Type::FunctionPointer(std::move(params), std::move(out), false);
}
// R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
// type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
// enclosing generic fn's own Fn-bounded parameter of the same signature.
bool Checker::meets_fn_bound(const GenericParam& p, const Type& sig, const Type& argument) {
    return SatisfiesFnBound(program, p, sig, argument,
                              argument.m_Form == Type::Form::Parameter ? fn_bounded(argument)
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
    if (t.m_Form != Type::Form::Parameter || !current_function) {
        return nullptr;
    }
    for (const auto& p : current_function->m_Generics) {
        if (p.m_Name == t.m_Name && p.m_FnSignature) {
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
    for (size_t j = 0; j < f.m_Parameters.size() && j < call.m_Args.size(); ++j) {
        const auto& param = f.m_Parameters[j].m_Type;
        const auto& type = param.Reference() ? *param.m_Element : param;
        if (type.m_Form == Type::Form::Parameter && type.m_Name == p.m_Name) {
            if (use) {
                return std::nullopt; // Two arguments share the same callable parameter.
            }
            use = call.m_Args[j]->m_Span;
        }
    }
    return use;
}
Type Checker::substitute_call_result(const Expr& call, const Function& f, const Bindings& bound) {
    const auto void_slots =
        std::ranges::count_if(bound, [](const auto& t) { return t && t->m_Name == "void"; });
    if (void_slots == 0) {
        return substitute(f, f.m_Result, bound);
    }
    std::vector<VoidCallback> callbacks;
    for (const auto& p : f.m_Generics) {
        if (!p.m_FnSignature || p.m_FnSignature->m_Element->m_Form != Type::Form::Parameter) {
            continue;
        }
        const auto i = parameter_index(f, *p.m_FnSignature->m_Element);
        if (i && bound[*i] && bound[*i]->m_Name == "void") {
            const auto use = callable_argument_span(call, f, p);
            callbacks.push_back({*i, use.value_or(call.m_Span), use ? &p : nullptr});
        }
    }
    const auto* owner = callbacks.empty() ? nullptr : FindDeclarationOwner(program, f);
    // A failure inside result substitution has no slot identity. Only
    // name a callback when it is the sole possible source of void.
    const auto* callback =
        callbacks.size() == 1 && void_slots == 1 ? &callbacks.front() : nullptr;
    const VoidResultUse context(program, s, callback ? callback->use : call.m_Span,
                                callback ? callback->bound : nullptr,
                                owner ? owner->m_Source : nullptr);
    auto made = substitute(f, f.m_Result, bound);
    if (aborted()) {
        return {};
    }
    if (!program.m_Navigating && !f.m_Builtin) {
        void_calls.push_back(
            {call.m_InstanceCall, call.m_Span, std::move(callbacks), context.declaration});
    }
    return made;
}
bool Checker::satisfies(const Type& type, const Interface* interface) {
    return SatisfiesInterface(program, type, interface);
}
Type Checker::generic_call(E& e, const Function& f, const std::optional<Type>& expected, bool instance) {
    const bool operands = std::exchange(generic_operator, false); // nested calls: plain
    Bindings bound(f.m_Generics.size());
    if (e->m_TypeArgs) {
        const auto& written = *e->m_TypeArgs;
        // D476: args written on the type (`Pair<u8>.make()`) bind the template's params;
        // args on the method (`p.m<T>()`) bind the method's own.
        // L7.3: synthetic `$Fn*` bounds from bare `f: FnMut(..)` params are always inferred.
        const size_t first = e->m_TypeArgsOnType ? 0 : f.m_OwnerGenerics;
        const size_t all_want =
            e->m_TypeArgsOnType ? f.m_OwnerGenerics : (f.m_Generics.size() - f.m_OwnerGenerics);
        size_t want = 0;
        if (e->m_TypeArgsOnType) {
            want = f.m_OwnerGenerics;
        } else {
            for (size_t gi = f.m_OwnerGenerics; gi < f.m_Generics.size(); ++gi) {
                if (!f.m_Generics[gi].m_Name.starts_with("$Fn")) {
                    ++want;
                }
            }
        }
        const bool bind_all = written.size() == all_want;
        if (!bind_all && written.size() != want) {
            // D459: D115 names an E04xx code, not indexed yet; E0102 until it lands.
            fail_nonthrowing(s, "E0102",
                             "'" + e->m_Text + "' takes " + std::to_string(want) + " type argument" +
                                 (want == 1 ? "" : "s") +
                                 (e->m_TypeArgsOnType ? " on its type" : "") + ", got " +
                                 std::to_string(written.size()),
                             GenericNameSpan(s, *e));
            return {};
        }
        size_t wi = 0;
        for (size_t slot = first; wi < written.size() && slot < f.m_Generics.size(); ++slot) {
            const auto& param = f.m_Generics[slot];
            if (!bind_all && param.m_Name.starts_with("$Fn")) {
                continue;
            }
            if (param.m_ConstType) {
                if (written[wi].m_Resolved) {
                    bound[slot] = written[wi].m_Type;
                } else {
                    const LocalNames locals = LocalBindingNames(scopes);
                    bound[slot] = ConstTypeArgument(program, unit, param, e->m_Text,
                                                      written[wi], &locals);
                    if (aborted()) {
                        return {};
                    }
                }
                ++wi;
                continue;
            }
            if (written[wi].m_Value) {
                fail_nonthrowing(s, "E0102",
                                 "type parameter '" + param.m_Name + "' of '" + e->m_Text +
                                     "' takes a type, not a constant",
                                 written[wi].m_Span);
                return {};
            }
            const bool uninit_arg =
                e->m_TypeArgsOnType && ((f.m_MethodType && f.m_MethodType->m_Traits &&
                                          f.m_MethodType->m_Traits->m_NeverDrops) ||
                                         (f.m_Result.m_Traits && f.m_Result.m_Traits->m_NeverDrops));
            const UninitLinearArrayScope uninit_scope(uninit_arg);
            bound[slot] = written[wi].m_Resolved
                              ? written[wi].m_Type
                              : ResolveLocalType(program, unit, scopes, written[wi].m_Type, written[wi].m_Span);
            if (aborted()) {
                return {};
            }
            ++wi;
        }
    }
    if (instance && f.m_OwnerGenerics && !e->m_Args.empty()) {
        // D476: the receiver's instance binds the template's params (`p.m()` on a
        // `Pair<u8, u64>`), seen through references / owners on both sides.
        Type pattern = f.m_Parameters[0].m_Type, told = e->m_Args[0]->m_Type;
        while (pattern.Reference() || pattern.m_Form == Type::Form::Owner) {
            pattern = *pattern.m_Element;
        }
        while (told.Reference() || told.m_Form == Type::Form::Owner) {
            told = *told.m_Element;
        }
        if (f.m_SealedBuiltin && told.m_Form == Type::Form::Array) {
            told = Type::Array(*told.m_Element, Type::k_Unsized); // R5c.1: arrays auto-view
        }
        if (!unify(f, pattern, told, bound)) {
            if (aborted()) {
                return {};
            }
            fail_nonthrowing(s, "E0102",
                             "receiver of '" + e->m_Text + "' is " + display_type(e->m_Args[0]->m_Type) +
                                 ", which does not fit " + display_type(f.m_Parameters[0].m_Type),
                             e->m_Args[0]->m_Span);
            return {};
        }
        if (aborted()) {
            return {};
        }
    }
    if (expected && mentions_unbound(f, f.m_Result, bound)) {
        // A clash is not an error here: the ordinary result check reports it.
        Bindings trial = bound;
        if (unify(f, f.m_Result, *expected, trial)) {
            bound = std::move(trial);
        }
        if (aborted()) {
            return {};
        }
    }
    std::vector<bool> checked(e->m_Args.size(), false);
    // A bare generic call argument (`make()`) cannot tell its own parameters alone; it waits
    // for the other arguments, then takes the substituted parameter type as its expected one.
    const auto bare_generic_call = [&](const E& arg) {
        if (arg->m_Kind != Expr::Kind::Call || arg->m_TypeArgs ||
            arg->m_Text.find_last_of('.') != std::string::npos) {
            return false;
        }
        const auto* g = find_function(arg->m_Text, arg->m_Span);
        return g && !g->m_Generics.empty() && NeedsSubstitution(g->m_Result);
    };
    const auto infer_from = [&](size_t i, bool deferrable) {
        const Type& pattern = f.m_Parameters[i].m_Type;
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
            told = hint(e->m_Args[i]);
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
        if (deferrable && bare_generic_call(e->m_Args[i])) {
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
        const auto& arg = *e->m_Args[i];
        const bool borrowed = pattern.Reference() && arg.m_Kind == Expr::Kind::Borrow;
        const auto& value = borrowed ? *arg.m_Args[0] : arg;
        const auto& parameter = borrowed ? *pattern.m_Element : pattern;
        const auto closure_lit = [&](const Expr& v) -> Function* {
            const Expr* target = &v;
            if (target->m_Kind == Expr::Kind::New && target->m_Args.size() == 1 && target->m_Args[0]) {
                target = target->m_Args[0].Get();
            }
            if (target->m_Kind == Expr::Kind::Name && target->m_Text.starts_with("$closure")) {
                const auto it = functions.find(target->m_Text);
                return it != functions.end() && it->second->m_Closure ? it->second : nullptr;
            }
            return nullptr;
        };
        if (Function* cl = closure_lit(value)) {
            const Type* bound_sig = nullptr;
            std::string iface_kind = "Fn";
            if (parameter.m_Form == Type::Form::Parameter) {
                const auto index = parameter_index(f, parameter);
                if (index && f.m_Generics[*index].m_FnSignature) {
                    bound_sig = &*f.m_Generics[*index].m_FnSignature;
                    iface_kind = f.m_Generics[*index].m_FnBoundOnce      ? "FnOnce"
                                 : f.m_Generics[*index].m_FnBoundMutable ? "FnMut"
                                                                       : "Fn";
                }
            } else if (parameter.FnPointer() || parameter.FnInterface()) {
                bound_sig = &parameter;
            } else if ((parameter.Reference() || parameter.m_Form == Type::Form::Owner) &&
                       parameter.m_Element && parameter.m_Element->FnInterface()) {
                bound_sig = parameter.m_Element.get();
                iface_kind = parameter.m_Element->m_Name.Str();
            }
            if (bound_sig && bound_sig->m_Params) {
                const bool params_unbound =
                    std::ranges::any_of(*bound_sig->m_Params, [&](const Type& pt) {
                        return mentions_unbound(f, pt, bound);
                    });
                const bool output_unbound =
                    bound_sig->m_Element && mentions_unbound(f, *bound_sig->m_Element, bound);
                const bool omits_result =
                    cl->m_InferClosureResult ||
                    (cl->m_Result.m_Form == Type::Form::Named && cl->m_Result.m_Name.Empty());
                if (deferrable && (params_unbound || (omits_result && output_unbound))) {
                    return true;
                }
                std::vector<Type> resolved_params;
                bool any_param_bound = false;
                for (const auto& sp : *bound_sig->m_Params) {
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
                if (bound_sig->m_Element && !output_unbound) {
                    Type out = substitute(f, *bound_sig->m_Element, bound);
                    if (aborted()) {
                        return false;
                    }
                    resolved_out = std::move(out);
                    callback_result = *resolved_out;
                }
                if (any_param_bound || resolved_out || bound_sig->m_Params->empty()) {
                    Type sig_iface =
                        Type::FnInterfaceType(iface_kind, std::move(resolved_params),
                                                resolved_out.value_or(Type{""}));
                    callback_result = std::move(sig_iface);
                    if (!output_unbound &&
                        (parameter.FnPointer() ||
                         (pattern.m_Form == Type::Form::Owner && pattern.m_Element &&
                          pattern.m_Element->FnInterface()) ||
                         (borrowed && pattern.m_Element && pattern.m_Element->FnInterface()))) {
                        Type exp = substitute(f, pattern, bound);
                        if (aborted()) {
                            return false;
                        }
                        closure_expected = std::move(exp);
                    }
                }
            }
        }
        expression(e->m_Args[i], closure_expected,
                   callback_result ? ExpectedType(&*callback_result) : ExpectedType{});
        if (aborted()) {
            return false;
        }
        checked[i] = true;
        if (!unify(f, pattern, e->m_Args[i]->m_Type, bound)) {
            if (aborted()) {
                return false;
            }
            fail_nonthrowing(s, "E0102",
                             "argument " + std::to_string(i + 1) + " of '" + e->m_Text + "' is " +
                                 display_type(e->m_Args[i]->m_Type) + ", which does not fit " +
                                 display_type(pattern),
                             e->m_Args[i]->m_Span);
            return false;
        }
        if (aborted()) {
            return false;
        }
        return false;
    };
    std::vector<size_t> deferred;
    for (size_t i = 0; i < e->m_Args.size(); ++i) {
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
    for (size_t i = 0; i < f.m_Generics.size(); ++i) {
        const auto& p = f.m_Generics[i];
        if (p.m_FnSignature && bound[i] && mentions_unbound(f, *p.m_FnSignature, bound)) {
            if (const auto told = fn_argument_signature(*bound[i])) {
                Bindings trial = bound;
                if (unify(f, *p.m_FnSignature, *told, trial)) {
                    bound = std::move(trial);
                }
                if (aborted()) {
                    return {};
                }
            }
        }
    }
    for (size_t i = 0; i < f.m_Generics.size(); ++i) {
        if (!bound[i]) {
            // D459: D115 names an E04xx code, not indexed yet.
            fail_nonthrowing(s, "E0102",
                             std::string("cannot infer ") +
                                 (f.m_Generics[i].m_ConstType ? "const" : "type") + " parameter '" +
                                 f.m_Generics[i].m_Name + "' of '" + e->m_Text +
                                 "'; write it explicitly: " + e->m_Text + "<..>(..)",
                             e->m_Span);
            return {};
        }
        const auto& p = f.m_Generics[i];
        const Type& argument = *bound[i];
        if (p.m_ConstType) {
            if (IsConstArgument(argument)) {
                ConstArgRangeCheck(s, p, e->m_Text, const_argument_value(argument), e->m_Span);
                if (aborted()) {
                    return {};
                }
            } else if (const auto* enclosing = ConstParameter(program, argument.m_Name.Str());
                       enclosing && enclosing->m_ConstType->m_Name != p.m_ConstType->m_Name) {
                fail_nonthrowing(s, "E0102",
                                 "const parameter '" + p.m_Name + "' of '" + e->m_Text +
                                     "' has type " + p.m_ConstType->m_Name + ", got '" +
                                     enclosing->m_Name + "' of type " +
                                     enclosing->m_ConstType->m_Name,
                                 e->m_Span);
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
                if (callback->literal->m_BorrowFrom == "self" ||
                    (callback->literal->m_AsyncFunction &&
                     !callback->literal->m_ClosureCaptures.empty())) {
                    message += " from self";
                }
            }
            message += " does not implement ";
            message += bound_name;
            if (p.m_Name.starts_with("$Fn")) {
                message += ", required by callable parameter in '";
            } else {
                message += ", required by the bound of '";
                message += p.m_Name;
                message += "' in '";
            }
            message += e->m_Text;
            message += '\'';
            if (std::string_view(code) == "E0863" || std::string_view(code) == "E0864") {
                RejectMarkerBound(program, s, e->m_Span, argument, p,
                                    FindDeclarationOwner(program, f), bound_name, "call",
                                    std::move(message), hint + DeclaredBoundHelp(program, f));
                return;
            }
            message += BoundFailureTail(program, bound_name, argument);
            message += hint;
            message += DeclaredBoundHelp(program, f);
            if (!callback) {
                fail_nonthrowing(s, code, message, e->m_Span);
                return;
            }
            // The argument belongs to the caller. A separately bound literal
            // and a requirement in another module each own their own span.
            const Span use = callable_argument_span(*e, f, p).value_or(e->m_Span);
            Diagnostic diagnostic{code, std::move(message), use, s.Locate(use)};
            if (const auto* literal = callback->literal) {
                const auto* owner = FindDeclarationOwner(program, *literal);
                if (owner && (owner != &unit || literal->m_Span.m_Start < use.m_Start ||
                              literal->m_Span.m_End > use.m_End)) {
                    diagnostic.m_Related.push_back(
                        {owner->m_Source->Locate(literal->m_Span), "closure defined here"});
                }
            }
            if (const auto* owner = FindDeclarationOwner(program, f)) {
                diagnostic.m_Related.push_back(
                    {owner->m_Source->Locate(p.m_Span), "callable bound declared here"});
            }
            record_stop(s, std::move(diagnostic));
        };
        // R6a.7 slice 3 (spec 14): a c opaque type has no size or value, so `rd<T>(p: T*)`
        // inferred from a `Tally*` must not bind T to it (the body reads and binds a T).
        if (argument.m_Form == Type::Form::Named && !argument.m_Args) {
            if (const auto opaque = program.m_Structures->find(argument.m_Name);
                opaque != program.m_Structures->end() && opaque->second->m_COpaque) {
                fail_nonthrowing(s, "E0607",
                                 "c opaque type '" + opaque->second->m_Name +
                                     "' has no size or value; it cannot bind type parameter '" +
                                     p.m_Name + "' of '" + e->m_Text + "' (use it behind a pointer)",
                                 e->m_Span);
                return {};
            }
        }
        // SA.6: a type parameter argument is Copy when its own declaration says so (Copy or
        // Plain), the rule CheckInstanceBounds uses (`dup<T: Copy>` calling `c.get()`).
        const GenericParam* declared = argument.m_Form == Type::Form::Parameter
                                           ? ScopeTypeParameter(program, argument)
                                           : nullptr;
        if (p.m_CopyBound &&
            !(declared ? declared->m_CopyBound || declared->m_PlainBound : argument.Copyable())) {
            unmet("Copy", "E0102");
            return {};
        }
        if (p.m_FnSignature) {
            const auto required = substitute_signature(f, *p.m_FnSignature, bound);
            if (aborted()) {
                return {};
            }
            if (!meets_fn_bound(p, required, argument)) {
                const auto callback = fn_conformance(argument);
                unmet(std::string(p.m_FnBoundOnce      ? "FnOnce"
                                  : p.m_FnBoundMutable ? "FnMut"
                                                       : "Fn") +
                          display_type(required).substr(2) +
                          (p.m_FnBoundLending ? " from self" : ""),
                      "E0414", {}, callback ? &*callback : nullptr);
                return {};
            }
        }
        if (p.m_PlainBound && !PlainType(program, argument)) {
            unmet("Plain", "E0832");
            return {};
        }
        if (p.m_ShareBound && !MarkerType(program, argument, true)) {
            unmet("Share", "E0863");
            return {};
        }
        if (p.m_TransferBound && !MarkerType(program, argument, false)) {
            unmet("Transfer", "E0863");
            return {};
        }
        if (p.m_ReloadSafeBound && !MarkerType(program, argument, MarkerKind::kReloadSafe)) {
            unmet("ReloadSafe", "E0864");
            return {};
        }
        if (p.m_RecordBound && !is_meta_record(program, argument) &&
            !is_self_record_ok(argument)) {
            unmet("meta::Record", "E0102");
            return {};
        }
        if (p.m_EnumBound && !is_meta_enum(program, argument) && !is_self_enum_ok(argument)) {
            unmet("meta::Enum", "E0102");
            return {};
        }
        if (p.m_NoDropBound && !SatisfiesNoDrop(argument, declared)) {
            unmet("NoDrop", "E0102");
            return {};
        }
        if (p.m_OwnedBound && !SatisfiesOwned(argument, declared)) {
            unmet("Owned", "E0102");
            return {};
        }
        // H9.2 (spec 14): a dylib symbol is a C code pointer or a raw data pointer; any other
        // F would read the address as a value of the wrong shape. A parameter argument (a
        // generic body) is checked where its instance is made.
        if (f.m_ForeignSymbol && argument.m_Form != Type::Form::Parameter && !argument.CFnPointer() &&
            !argument.Pointer()) {
            fail_nonthrowing(s, "E0872",
                             "type " + display_type(argument) + " cannot be a dylib symbol: '" +
                                 e->m_Text +
                                 "' takes an `extern C fn(..)` pointer type or a raw pointer "
                                 "(`T*` / `const T*`)",
                             e->m_Span);
            return {};
        }
        if (f.m_ForeignTable && argument.m_Form != Type::Form::Parameter) {
            link_table_check(argument, e->m_Span, e->m_Text);
            if (aborted()) {
                return {};
            }
        }
        if (program.ReflectRole(f) == ReflectRole::Query && argument.m_Form != Type::Form::Parameter) {
            reflect_check(argument, e->m_Span);
            if (aborted()) {
                return {};
            }
        }
        // R4-5 slice 3: a closure view type inferred from the expected result
        // (`let f: &mut FnMut(..) = arena.create(fn ..)`) is no value type.
        if (argument.FnInterface()) {
            fail_nonthrowing(s, "E0901",
                             "a closure type " + display_type(argument) +
                                 " cannot be the type argument '" + p.m_Name + "' of '" + e->m_Text +
                                 "' (only usable behind `&` / `&mut` / `own`); bind the call's result "
                                 "first, then convert it",
                             e->m_Span);
            return {};
        }
        // D-C216 / D824: a Linear argument needs a `<linear P>` parameter; a plain one may
        // drop or leak it (`Shared.new(move v)` with a `<linear T>` v).
        if (std::optional<std::unordered_set<std::string_view>> seen;
            !p.m_Linear && holds_linear(argument, seen)) {
            fail_nonthrowing(s, "E0126",
                             "type " + display_type(argument) + " is linear, but '" + p.m_Name +
                                 "' in '" + e->m_Text +
                                 "' does not admit linear types (declare `<linear " + p.m_Name +
                                 ">`)",
                             e->m_Span);
            return {};
        }
        for (size_t j = 0; j < p.m_Interfaces.size(); ++j) {
            const auto* interface = p.m_Interfaces[j].second;
            const auto& written =
                j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : std::vector<Type>{};
            if (!SatisfiesBound(program, argument, interface, written)) {
                unmet(BoundDisplay(program, interface, written), "E0414",
                      MissingBoundHint(program, argument, interface));
                return {};
            }
            CheckOutputIsSelf(program, p, j, argument, "'" + e->m_Text + "'", s, e->m_Span);
            if (aborted()) {
                return {};
            }
        }
        // DF.3a (D122): a borrowed argument needs a `<ref P>` parameter (a plain one may
        // store it anywhere). A closure bound implies `ref` (D122, d3). After the bound
        // checks (D762): an argument that meets no bound reports that first (E0414).
        if (!p.m_Ref && !p.m_OwnedBound && !p.m_FnSignature && StoresBorrow(argument)) {
            RejectBorrowedArgument(program, s, e->m_Span, p, argument, e->m_Text,
                                     FindDeclarationOwner(program, f), true,
                                     callable_argument_span(*e, f, p));
            return {};
        } else if (!p.m_Ref && p.m_FnSignature && p.m_TransferBound && StoresBorrow(argument)) {
            // D861: a Transfer closure bound takes owned closures only.
            std::string message = "closure for '";
            message += p.m_Name;
            message += "' in '";
            message += e->m_Text;
            message += "' borrows its captures, but a Transfer closure may outlive this frame "
                       "(another thread runs it); move them in with `fn [move x, ..]`";
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::borrow_transfer_capture, e->m_Span, std::move(message),
                "pass-closure",
                "Pass a closure whose captures own their data for the lifetime of the task.");
            diagnostic.m_Facts->m_Place = p.m_Name;
            record_stop(s, std::move(diagnostic));
            return {};
        }
    }
    for (size_t i = 0; i < e->m_Args.size(); ++i) {
        auto want = substitute(f, f.m_Parameters[i].m_Type, bound);
        if (aborted()) {
            return {};
        }
        if (checked[i]) {
            coerce(e->m_Args[i], want);
        } else if (instance && i == 0) {
            receiver(e->m_Args[i], want);
        } else if (operands && want.Reference()) {
            // R5c.1 slice 3: `a == b` on a generic instance (`ArrayList<i32>`) passes `b`
            // as `&b`, as the non-generic operator path does.
            const auto given = hint(e->m_Args[i]);
            if (aborted()) {
                return {};
            }
            if (given && given->Reference()) {
                expression(e->m_Args[i]);
            } else {
                expression(e->m_Args[i], *want.m_Element);
            }
            if (aborted()) {
                return {};
            }
            receiver(e->m_Args[i], want);
        } else {
            expression(e->m_Args[i], want);
        }
        if (aborted()) {
            return {};
        }
    }
    // R4c c4 (D116): record the instance; a concrete one links by its mangled name now, one
    // inside a generic body (args mention our own parameters) when its clone substitutes.
    auto call = std::make_shared<InstanceCall>();
    call->m_Generic = &f;
    bool concrete = true;
    for (const auto& argument : bound) {
        call->m_Args.push_back(argument.value_or(Type{}));
        concrete = concrete && !NeedsSubstitution(call->m_Args.back());
    }
    if (concrete) {
        e->m_LinkName = InstanceLinkName(f.m_LinkName, call->m_Args);
        if (!program.m_Navigating && !f.m_Builtin) {
            concrete_generic_calls.push_back({&f, call->m_Args, &unit, e->m_Span});
        }
    } else if (current_function && !current_function->m_Generics.empty() && !program.m_Navigating &&
               !f.m_Builtin) {
        generic_call_edges.push_back({current_function, &f, call->m_Args});
    }
    {
        const EffectCaptureScope fx_scope(program);
        if (auto effect = fx_scope.Recorder()) {
            effect->FunctionArgs(SummaryEffect::GenericCall, f, call->m_Args, concrete);
        }
        e->m_InstanceCall = std::move(call);
    }
    Type made = substitute_call_result(*e, f, bound);
    if (aborted()) {
        return {};
    }
    if (!NeedsSubstitution(made) && !f.m_Generics.empty()) {
        ValidateInstantiatedBorrowResult(program, s, e->m_Span, f, made);
        if (aborted()) {
            return {};
        }
    }
    // R8.1: `R fails E` with R bound here names a result shape nothing spelled yet
    // (`Result<i32, i32>`); register it so a match on the call finds its enum. Also when it
    // names the caller's own parameters (`JoinHandle<T> fails io::Error` in a generic body:
    // E9000 "invalid map<K, T> key" at the match before r8-3).
    if (made.m_Form == Type::Form::Result && !program.m_Enumerations->contains(made.m_Name)) {
        made = ResolveResultShape(program, unit, made, e->m_Span);
        if (aborted()) {
            return {};
        }
    }
    // H4.2: `Atomic<f32>.new(..)` makes its instance here, with no written `Atomic<f32>`
    // type for make_instance to check (the only way to a value, so E0860 stays complete).
    if (const Structure* atomic = atomic_structure(made)) {
        if (const auto why = AtomicLockFree(program, atomic->m_InstanceArgs[0]);
            !why.empty()) {
            fail_nonthrowing(s, "E0860", why, e->m_Span);
            return {};
        }
    }
    return made;
}

}  // namespace Agni

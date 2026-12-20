#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni {

// H3.2a (history.md#layout-control "Packed", spec section 15 rule 2): a reference promises its
// type's alignment, which a packed field place may not have.
uint64_t Checker::natural_alignment(const Type& type) {
    std::set<std::string> open;
    const auto laid = layout_type(type, open);
    if (aborted()) {
        return 1;
    }
    return laid ? layout_types.alignment(*laid) : 1;
}
// H3.3a (history.md#layout-control "Bitfields", L18): a constant written to a
// `@layout::bits(W)` field must fit W bits (run-time values: P0004 in lowering).
void Checker::bit_constant(uint64_t width, const Type& field, const Expr& value) {
    if (width == 0 || !value.constant || !field.integer() ||
        width >= static_cast<uint64_t>(field.bits())) {
        return;
    }
    const bool is_signed = field.signed_int();
    const Wide low = is_signed ? -(Wide{1} << (width - 1)) : Wide{0};
    const Wide high = is_signed ? (Wide{1} << (width - 1)) - 1 : (Wide{1} << width) - 1;
    if (*value.constant < low || *value.constant > high) {
        fail_nonthrowing(s, "E0842",
                         "constant " + WideDecimal(*value.constant) + " does not fit bitfield " +
                             field.name + " bits(" + std::to_string(width) + ") (range " +
                             WideDecimal(low) + " to " + WideDecimal(high) + ")",
                         value.span);
        return;
    }
}
// H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
void Checker::refuse_bitfield_borrow(const Expr& place, const std::string& what) {
    if (place.bit_width != 0) {
        fail_nonthrowing(s, "E0833",
                         "cannot take " + what + " of bitfield '" + place.text +
                             "': it has no address of its own; copy the field out (`let v = s." +
                             place.text + ";`)",
                         place.span);
        return;
    }
}
void Checker::refuse_packed_borrow(const Expr& place, const std::string& what) {
    refuse_bitfield_borrow(place, what);
    if (aborted() || place.packed_align == 0) {
        return;
    }
    const std::string name =
        place.kind == Expr::Member ? "field '" + place.text + "'" : "place";
    const uint64_t align = natural_alignment(place.type);
    if (aborted()) {
        return;
    }
    fail_nonthrowing(s, "E0833",
                     "cannot borrow packed " + name + " for " + what + ": its type needs alignment " +
                         std::to_string(align) + ", the packed place has " +
                         std::to_string(place.packed_align) +
                         "; copy the field out (`let v = s.f;`) or use `&raw`",
                     place.span);
}
void Checker::receiver(E& e, const Type& expected) {
    if (expected.form == Type::Owner) {
        coerce(e, expected);
        return;
    }
    if (is_owned_interface_type(e->type) && expected.interface_reference() &&
        *e->type.element == *expected.element) {
        if (expected.form == Type::MutableReference && e->is_place && !e->mutable_place &&
            !mutable_index(*e)) {
            if (aborted()) {
                return;
            }
            fail_nonthrowing(s, "E0104", "exclusive receiver borrow requires a mutable place",
                             e->span);
            return;
        }
        if (aborted()) {
            return;
        }
        if (!e->is_place) {
            auto temporary = make_expr();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = symbols_.FreshId(temporary->span);
            if (aborted() || temporary->symbol < 0) {
                return;
            }
            temporary->is_place = temporary->mutable_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
        auto borrow = make_expr();
        borrow->kind = Expr::Borrow;
        borrow->autoref = true;
        borrow->text = expected.form == Type::MutableReference ? "&mut" : "&";
        borrow->span = e->span;
        borrow->type = Type::compose(expected.form, e->type);
        borrow->args.push_back(std::move(e));
        e = std::move(borrow);
        coerce(e, expected);
        return;
    }
    if (e->type.form == Type::Owner) {
        dereference(e);
        if (aborted()) {
            return;
        }
    }
    if (!expected.reference()) {
        raw_value_check(*e);
        if (aborted()) {
            return;
        }
        dereference(e);
        if (aborted()) {
            return;
        }
        coerce(e, expected);
        return;
    }
    if (e->type == expected) {
        return;
    }
    if (e->type.reference()) {
        if (expected.form == Type::MutableReference && e->type.form != Type::MutableReference) {
            fail_nonthrowing(s, "E0102", "a shared receiver cannot provide exclusive access",
                             e->span);
            return;
        }
        dereference(e);
        if (aborted()) {
            return;
        }
    }
    // R5c.1: a sized array receiver of a sealed view method auto-views (`xs.reverse()` is
    // `(&mut xs).reverse()`): borrow the array, then coerce the borrow to the view.
    const auto& want = *expected.element;
    const bool auto_view = want.form == Type::Array && want.length == Type::unsized &&
                           e->type.form == Type::Array && e->type.length != Type::unsized &&
                           *e->type.element == *want.element;
    if (e->type != want && !auto_view) {
        fail_nonthrowing(s, "E0102", "receiver type does not match its method", e->span);
        return;
    }
    if (!e->is_place) {
        auto temporary = make_expr();
        temporary->kind = Expr::Temporary;
        temporary->span = e->span;
        temporary->type = e->type;
        temporary->symbol = symbols_.FreshId(temporary->span);
        if (aborted() || temporary->symbol < 0) {
            return;
        }
        temporary->is_place = temporary->mutable_place = true;
        temporary->args.push_back(std::move(e));
        e = std::move(temporary);
    }
    if (expected.form == Type::MutableReference && !e->mutable_place && !mutable_index(*e)) {
        if (aborted()) {
            return;
        }
        fail_nonthrowing(s, "E0104", "exclusive receiver borrow requires a mutable place",
                         e->span);
        return;
    }
    if (aborted()) {
        return;
    }
    refuse_packed_borrow(*e, "the method receiver");
    if (aborted()) {
        return;
    }
    auto borrow = make_expr();
    borrow->kind = Expr::Borrow;
    borrow->autoref = true;
    borrow->type = auto_view ? Type::compose(expected.form, e->type) : expected;
    borrow->span = e->span;
    borrow->text = expected.form == Type::MutableReference ? "&mut" : "&";
    borrow->args.push_back(std::move(e));
    e = std::move(borrow);
    if (auto_view) {
        expression(e, expected);
    }
}
// SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
// binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
void Checker::refuse_builtin_reference(const Function& f, Span span) {
    if (f.builtin) {
        fail_nonthrowing(s, "E0102",
                         "'" + f.name +
                             "' is a compiler-provided operation (@runtime::builtin): call it "
                             "directly, it cannot be used as a function value",
                         span);
        return;
    }
}
// R4d d2 (spec 11 Function pointers): a non-local name that names a function (not a
// constant) in a value position, else nullptr. Leaves every other name to lookup().
Function* Checker::named_function_value(const std::string& name, Span span) {
    if (scopes.HasLocalRoot(name)) {
        return nullptr;
    }
    if (name.find('.') == std::string::npos) {
        if (!functions.contains(name)) {
            const auto* symbol = FindImportedSymbol(unit, name);
            if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
                return nullptr;
            }
        }
        return find_function(name, span);
    }
    if (functions.contains(name)) {
        return find_function(name, span); // `Type.method` of this module
    }
    auto [target, member] = qualified(name, span);
    if (aborted() || !target) {
        return nullptr;
    }
    if (LookupConstantOrAbort(*target, member) ||
        member.find('.') != std::string::npos) {
        return nullptr;
    }
    for (const auto& f : target->functions) {
        if (f.name == member) {
            return find_function(name, span);
        }
    }
    return nullptr;
}
// D-C369 (H6.1b): a generic fn named with explicit type args (`f<u32>`, `Box<u8>.cb`) as
// a value: the args bind as for a call with no arguments (generic_call records the
// instance and its link name; bounds, arity and inference errors are the call's), and the
// pointer type is the substituted signature.
Type Checker::generic_function_value(E& e, const Function& f) {
    generic_call(e, f, std::nullopt, false);
    if (aborted()) {
        return Type{};
    }
    Bindings bound;
    if (e->instance_call) {
        for (const auto& argument : e->instance_call->args) {
            bound.emplace_back(argument);
        }
    }
    bound.resize(f.generics.size());
    return function_pointer_of(f, e->span, &bound);
}
// The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet);
// `bound` = a generic fn's instance args (D-C369).
Type Checker::function_pointer_of(const Function& f, Span span, const Bindings* bound) {
    target_feature_use(f, span, "the address of");
    if (aborted()) {
        return Type{};
    }
    if (!f.generics.empty() && !bound) {
        fail_nonthrowing(s, "E0901",
                         "a generic function cannot become a function pointer yet; wrap one instance "
                         "in a non-generic fn",
                         span);
        return Type{};
    }
    // R6a.7: an `extern C fn` is unsafe to call, but its address is a plain value (calls
    // through any `extern C fn(..)` pointer need `unsafe`, D-C239). A body-form
    // `extern <abi> unsafe fn` (H6.1) is the same: its pointer type is an `extern` one.
    if ((f.unsafe_function && f.c_abi != Function::CAbi::Extern &&
         f.c_abi != Function::CAbi::Local) ||
        f.dyn_interface || f.bound_interface || !f.destructor_target.empty() || f.test ||
        f.bench) {
        fail_nonthrowing(s, "E0901", "function '" + f.name + "' cannot become a function pointer",
                         span);
        return Type{};
    }
    if (std::ranges::find(f.replaces_parameters, true) != f.replaces_parameters.end()) {
        fail_nonthrowing(s, "E0901",
                         "a function with replaced parameters cannot become a function pointer yet",
                         span);
        return Type{};
    }
    // R4-5 (D1025): a container store's callee keeps loans only because every caller places
    // them (store_call); a call through a pointer carries no store plan, so the pointer
    // would store a loan nobody tracks.
    if (f.store_into && std::ranges::any_of(*f.store_into, [](const StoreInto& entry) {
            return entry.whole;
        })) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::pointer_store, span,
            "function '" + f.name +
                "' may store a borrowed argument into a parameter, which a function "
                "pointer cannot track yet; call it directly",
            "take-function-pointer",
            "Use a direct call so the checker can track where borrowed arguments are stored.");
        const auto* owner = FindDeclarationOwner(program, f);
        const auto at = diagnostic_rules::signature(f);
        if (owner && owner->source && at.m_Start < at.m_End &&
            at.m_End <= owner->source->m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back({"contract", owner->source->Locate(at),
                                                "this function may store a borrowed argument"});
        }
        record_stop(s, std::move(diagnostic));
        return Type{};
    }
    Type returned = f.result;
    if (bound) {
        if (f.async_function) {
            std::vector<Type> iargs;
            iargs.reserve(bound->size());
            for (const auto& b : *bound) {
                iargs.push_back(b.value_or(Type{}));
            }
            returned = InstantiateAsyncOperation(program, unit, s, f, iargs, span);
        } else {
            returned = substitute(f, f.result, *bound);
        }
    } else if (f.async_function) {
        returned = EnsureAsyncOperation(program, unit, s, f);
    }
    if (aborted()) {
        return Type{};
    }
    if (returned.contains_borrow() || f.borrow_source) {
        fail_nonthrowing(s, "E0901", "a function pointer returning a borrow is not implemented",
                         span);
        return Type{};
    }
    std::vector<Type> params;
    params.reserve(f.parameters.size());
    for (const auto& p : f.parameters) {
        params.push_back(bound ? substitute(f, p.type, *bound) : p.type);
        if (aborted()) {
            return Type{};
        }
    }
    // R6a.7: a C-convention fn is an `extern C fn(A): R` (a native `fn(A): R` call would
    // use the Agni signature lowering: sret / aggregates differ).
    return Type::function_pointer(std::move(params), returned, f.c_abi != Function::CAbi::None,
                                  f.c_variadic, f.abi);
}
// A Fn-family bound erases the closure's 'from' clause. The generic body must
// hold every possible input until the result dies. Slot zero is the callee,
// including when an instance will call through a borrowed closure.
void Checker::check_closure_bound_call(E& e, const Type& sig, bool lending) {
    for (size_t i = 0; i < sig.params->size(); ++i) {
        expression(e->args[i + 1], (*sig.params)[i]);
        if (aborted()) {
            return;
        }
    }
    e->type = *sig.element;
    e->link_name = std::string(closure_bound_call);
    e->dyn_slot = Expr::fn_pointer_slot;
    // Even a void call can store one input into another. Do not infer
    // store_result here: a concrete closure could return a reference into
    // the destination itself, not just the loans carried by its value.
    e->store_into = BuildStorePlan(program, *current_function, &sig);
    if (!e->type.contains_borrow()) {
        return;
    }
    e->moves_opaque_inputs =
        e->type.borrow_parameter() && !e->type.copyable() && !sig.params->empty() &&
        std::all_of(e->args.begin() + 1, e->args.end(), [&](const auto& arg) {
            return arg->kind == Expr::Move && arg->type == e->type;
        });
    bool exclusive = false;
    std::vector<size_t> more;
    if (lending && !e->args.empty() && e->args[0]->type.contains_borrow()) {
        exclusive = e->args[0]->type.contains_mutable_borrow();
        e->borrow_source = 0;
    }
    for (size_t i = 0; i < sig.params->size(); ++i) {
        if ((*sig.params)[i].contains_borrow()) {
            exclusive = exclusive || (*sig.params)[i].contains_mutable_borrow();
            if (e->borrow_source) {
                more.push_back(i + 1);
            } else {
                e->borrow_source = i + 1;
            }
        }
    }
    if (!more.empty()) {
        e->borrow_sources_more = std::make_shared<const std::vector<size_t>>(std::move(more));
    }
    if (!e->borrow_source && !static_text_result(e->type)) {
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::borrow_missing_input, e->span,
                           "a returned borrow requires a borrowed input", "call",
                           "Return an owned value or borrow from an input that lives long enough."));
        return;
    }
    if (e->type.contains_mutable_borrow() && !exclusive) {
        std::string place;
        Span contract_span{};
        if (e->borrow_source && *e->borrow_source < e->args.size() &&
            e->args[*e->borrow_source]) {
            const auto& bs_arg = *e->args[*e->borrow_source];
            if (bs_arg.kind == Expr::Name) {
                place = bs_arg.text;
            }
            contract_span = bs_arg.span;
        }
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::borrow_exclusive_input, e->span,
            "a mutable returned borrow requires an exclusive input", "call",
            "Return a shared view for read-only access or borrow from an exclusive input.");
        diagnostic.m_Facts->m_Place = std::move(place);
        if (contract_span.m_Start < contract_span.m_End && contract_span.m_End <= s.m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back(
                {"contract", s.Locate(contract_span), "the result borrows from this input"});
        }
        record_stop(s, std::move(diagnostic));
        return;
    }
}
// R4d d2: `f(x)` through a local fn pointer, `(e)(x)` / `a[i](x)` (parser: text "", args[0]
// = the callee). False for every other call. `callee_checked`: args[0] is checked already
// (CI.3: the Member a `v.f(x)` call through a fn-pointer field made).
bool Checker::fn_pointer_call(E& e, bool callee_checked) {
    if (e->kind != Expr::Call) {
        return false;
    }
    if (!e->text.empty()) {
        if (e->text.find('.') != std::string::npos || !scopes.HasLocalRoot(e->text)) {
            return false;
        }
        auto callee = make_expr();
        callee->kind = Expr::Name;
        callee->text = e->text;
        callee->span = {e->span.m_Start, e->span.m_Start + e->text.size()};
        e->args.insert(e->args.begin(), std::move(callee));
        e->text.clear();
    }
    if (!callee_checked) {
        expression(e->args[0]);
        if (aborted()) {
            return false;
        }
    }
    // L1442: `h(x)` on `h: &own Fn(..)` / `&mut own FnMut(..)` calls `(*h)(x)`.
    // R4-5 slice 3b (finding 4): `r(x)` on `r: &mut C` / `&C` of a closure type C (an
    // `arena.create(fn ..)` result) calls `(*r)(x)`: the closure-value call below.
    const auto closure_referent = [&](const Type& held) {
        if ((!held.reference() && held.form != Type::Owner) || !held.element ||
            held.element->form != Type::Named || held.element->fn_pointer()) {
            return false;
        }
        const auto found = program.structures->find(held.element->name.str());
        return found != program.structures->end() && found->second->closure;
    };
    const auto unwrap_callable_refs = [&]() {
        for (;;) {
            const Type& held = e->args[0]->type;
            if (!(held.reference() || held.form == Type::Owner) || !held.element) {
                break;
            }
            if (held.interface_reference() && held.element->fn_interface()) {
                break;
            }
            if (held.reference() && fn_bounded(*held.element)) {
                break;
            }
            const Type& elem = *held.element;
            const bool should_deref =
                elem.fn_pointer() || elem.owned_closure() || closure_referent(held) ||
                elem.reference() || elem.form == Type::Owner ||
                (elem.interface_reference() && elem.element && elem.element->fn_interface()) ||
                fn_bounded(elem) != nullptr;
            if (!should_deref) {
                break;
            }
            auto dereference = make_expr();
            dereference->kind = Expr::Dereference;
            dereference->span = e->args[0]->span;
            dereference->type = elem;
            dereference->is_place = true;
            dereference->mutable_place =
                (held.form == Type::MutableReference && !through_shared(*e->args[0])) ||
                (held.form == Type::Owner && e->args[0]->mutable_place);
            dereference->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(dereference);
        }
    };
    const auto is_callable_now = [&](const Type& p) {
        if (fn_bounded(p) || p.owned_closure() || p.fn_pointer() ||
            (p.interface_reference() && p.element->fn_interface())) {
            return true;
        }
        if (!p.fn_pointer() && p.form == Type::Named) {
            if (const auto f = program.structures->find(p.name.str());
                f != program.structures->end() && f->second->closure) {
                return true;
            }
        }
        return false;
    };
    unwrap_callable_refs();
    for (size_t deref_steps = 0;
         !is_callable_now(e->args[0]->type) && deref_steps < max_deref_steps; ++deref_steps) {
        if (!try_deref_step(e->args[0], e->span)) {
            if (aborted()) {
                return false;
            }
            break;
        }
        unwrap_callable_refs();
    }
    const Type pointer = e->args[0]->type;
    // R4d d3 slice 2 (D747): `f(a)` on `f: F` with `F: Fn(A): R` passes `&f` (`&mut f`
    // for FnMut) as the callee; each instance turns it into a direct call of the closure
    // type's fn (or a call through a `fn(A): R` argument), see Instantiator::clone.
    if (const auto* bound = fn_bounded(pointer)) {
        if (e->args[0]->kind != Expr::Name && !e->args[0]->is_place) {
            fail_nonthrowing(s, "E0901",
                             "calling a closure parameter needs its name (`f(x)`); bind it first",
                             e->args[0]->span);
            return false;
        }
        const auto& sig = *bound->fn_signature;
        if (e->args[0]->kind != Expr::Name) {
            // d4 slice 4 (D756): a captured `f` (`$env.f` / `*$env.f` inside a closure):
            // wrap the checked place as the Name path's Borrow / Move comes out.
            auto view = make_expr();
            view->span = e->args[0]->span;
            if (bound->fn_bound_once) {
                view->kind = Expr::Move;
                view->text = "move";
                view->type = pointer;
                record_partial_move(*e->args[0]);
                if (aborted()) {
                    return false;
                }
            } else {
                view->kind = Expr::Borrow;
                view->text = bound->fn_bound_mutable ? "&mut" : "&";
                if (bound->fn_bound_mutable && !e->args[0]->mutable_place) {
                    fail_nonthrowing(s, "E0104", "an exclusive borrow requires a mutable place",
                                     view->span);
                    return false;
                }
                view->type = Type::compose(bound->fn_bound_mutable ? Type::MutableReference
                                                                   : Type::SharedReference,
                                           pointer);
            }
            view->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(view);
        }
        if (!sig.params->empty() &&
            program.is_lang_item(LangItem::Caller, sig.params->back()) &&
            e->args.size() == sig.params->size()) {
            e->args.push_back(make_caller(e->span, sig.params->back()));
        }
        if (e->args.size() - 1 != sig.params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for closure '" + e->args[0]->text +
                                 "': expected " + std::to_string(sig.params->size()) +
                                 ", found " + std::to_string(e->args.size() - 1),
                             e->span);
            return false;
        }
        if (e->args[0]->kind == Expr::Name) {
            auto name = make_expr();
            name->kind = Expr::Name;
            name->text = e->args[0]->text;
            name->span = e->args[0]->span;
            auto borrow = make_expr();
            // d4 slice 2 (D752): an FnOnce-bounded `f` is passed by value (`move f`).
            borrow->kind = bound->fn_bound_once ? Expr::Move : Expr::Borrow;
            borrow->text = bound->fn_bound_once      ? "move"
                           : bound->fn_bound_mutable ? "&mut"
                                                     : "&";
            borrow->span = e->args[0]->span;
            borrow->args.push_back(std::move(name));
            e->args[0] = std::move(borrow);
            expression(e->args[0]);
            if (aborted()) {
                return false;
            }
        }
        check_closure_bound_call(e, sig, bound->fn_bound_lending);
        return !aborted();
    }
    // R4d d3: calling a closure value calls its fn with `&v` (Fn) / `&mut v` (FnMut).
    if (auto found = program.structures->find(pointer.name.str());
        !pointer.fn_pointer() && pointer.form == Type::Named &&
        found != program.structures->end() && found->second->closure) {
        auto borrow = make_expr();
        // d4 (D751): an FnOnce closure is passed by value: the call consumes it.
        borrow->kind = found->second->closure_once ? Expr::Move : Expr::Borrow;
        borrow->text = found->second->closure_once      ? "move"
                       : found->second->closure_mutable ? "&mut"
                                                        : "&";
        borrow->span = e->args[0]->span;
        borrow->args.push_back(std::move(e->args[0]));
        e->args[0] = std::move(borrow);
        e->text = found->second->closure->name;
        // d3 slice 7 (D755): a generic closure fn takes the env instance's args explicitly
        // (a parameter used by no capture or param could not be inferred).
        if (found->second->instance_of && !found->second->closure->generics.empty()) {
            auto args = std::make_shared<TypeArguments>();
            for (const auto& a : found->second->instance_args) {
                args->push_back(
                    {a.form == Type::Parameter ? Type{a.name.str()} : a, nullptr, e->span});
            }
            e->type_args = std::move(args);
            e->type_args_on_type = false;
        }
        return false;
    }
    // R4d d3 slice 3 (D748): `f(a)` on `f: &F` / `&mut F` (F Fn-bounded) passes `f` itself
    // as the env reference (FnMut needs `&mut F`); instances lower it like the by-value
    // bound call (Instantiator::closure_call).
    if (const auto* bound =
            pointer.reference() && pointer.element ? fn_bounded(*pointer.element) : nullptr) {
        if (bound->fn_bound_once) {
            fail_nonthrowing(s, "E0423",
                             "closure '" + display(*pointer.element) +
                                 "' is FnOnce: a call consumes it, so call it by value (`f: " +
                                 display(*pointer.element) + "`), not through a reference",
                             e->args[0]->span);
            return false;
        }
        if (bound->fn_bound_mutable && pointer.form != Type::MutableReference) {
            fail_nonthrowing(s, "E0423",
                             "closure '" + display(*pointer.element) +
                                 "' is FnMut: call it through `&mut " +
                                 display(*pointer.element) + "`",
                             e->args[0]->span);
            return false;
        }
        if (pointer.form == Type::MutableReference && e->args[0]->kind != Expr::Name &&
            e->args[0]->is_place) {
            // d4 slice 4 (D756): a captured `f: &mut F` (`$env.f`) reborrows as
            // `&mut *$env.f`, so the env keeps it for the next call.
            auto dereference = make_expr();
            dereference->kind = Expr::Dereference;
            dereference->span = e->args[0]->span;
            dereference->type = *pointer.element;
            dereference->is_place = true;
            dereference->mutable_place = true;
            dereference->args.push_back(std::move(e->args[0]));
            auto borrow = make_expr();
            borrow->kind = Expr::Borrow;
            borrow->text = "&mut";
            borrow->span = dereference->span;
            borrow->type = pointer;
            borrow->args.push_back(std::move(dereference));
            e->args[0] = std::move(borrow);
        }
        const auto& sig = *bound->fn_signature;
        if (e->args.size() - 1 != sig.params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for closure call: expected " +
                                 std::to_string(sig.params->size()) + ", found " +
                                 std::to_string(e->args.size() - 1),
                             e->span);
            return false;
        }
        check_closure_bound_call(e, sig, bound->fn_bound_lending);
        return !aborted();
    }
    // R4d d4 slice 3 (D753): `f(a)` on `f: own Fn(..)` / `own FnMut(..)` calls through a
    // borrowed view of the fat owner (`&f` / `&mut f` cast to `&Fn` / `&mut FnMut`, same
    // {env, vtable}); `own FnOnce(..)` passes `move f` and the call frees the env after.
    if (pointer.owned_closure()) {
        const Type& sig = *pointer.element;
        if (!e->args[0]->is_place) {
            fail_nonthrowing(s, "E0901",
                             "calling an `own " + display(sig) +
                                 "` needs a place (`f(x)`); bind it "
                                 "first",
                             e->args[0]->span);
            return false;
        }
        // The callee place is checked already: wrap it as the checker's own Borrow / Move
        // nodes would come out (a closure's `$env.f` capture included).
        auto view = make_expr();
        view->span = e->args[0]->span;
        if (sig.fn_interface_once()) {
            view->kind = Expr::Move;
            view->text = "move";
            view->type = pointer;
            record_partial_move(*e->args[0]);
            if (aborted()) {
                return false;
            }
        } else {
            view->kind = Expr::Borrow;
            view->text = sig.fn_interface_mutable() ? "&mut" : "&";
            if (sig.fn_interface_mutable() && !e->args[0]->mutable_place) {
                fail_nonthrowing(s, "E0104", "an exclusive borrow requires a mutable place",
                                 view->span);
                return false;
            }
            view->type = Type::compose(sig.fn_interface_mutable() ? Type::MutableReference
                                                                  : Type::SharedReference,
                                       pointer);
        }
        view->args.push_back(std::move(e->args[0]));
        if (!sig.fn_interface_once()) {
            auto cast = make_expr();
            cast->kind = Expr::Cast;
            cast->type = Type::compose(sig.fn_interface_mutable() ? Type::MutableReference
                                                                  : Type::SharedReference,
                                       sig);
            cast->cast_type = cast->type;
            cast->span = view->span;
            cast->args.push_back(std::move(view));
            view = std::move(cast);
        }
        e->args[0] = std::move(view);
        if (!sig.params->empty() &&
            program.is_lang_item(LangItem::Caller, sig.params->back()) &&
            e->args.size() == sig.params->size()) {
            e->args.push_back(make_caller(e->span, sig.params->back()));
        }
        if (e->args.size() - 1 != sig.params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for a call through " + display(pointer) +
                                 ": expected " + std::to_string(sig.params->size()) + ", found " +
                                 std::to_string(e->args.size() - 1),
                             e->span);
            return false;
        }
        for (size_t i = 0; i < sig.params->size(); ++i) {
            expression(e->args[i + 1], (*sig.params)[i]);
            if (aborted()) {
                return false;
            }
        }
        e->type = *sig.element;
        e->link_name.Clear();
        e->dyn_interface = nullptr;
        e->dyn_slot = 0;
        return true;
    }
    // R4d d3 slice 3 (D748): `f(a)` on `f: &Fn(A): R` / `&mut FnMut(A): R` calls vtable
    // slot 0 with the env pointer (Backend::dynamic_call, like a d1 `&I` method).
    if (pointer.interface_reference() && pointer.element->fn_interface()) {
        const Type& sig = *pointer.element;
        if ((sig.fn_interface_mutable() || sig.fn_interface_once()) &&
            pointer.form != Type::MutableReference) {
            fail_nonthrowing(s, "E0423",
                             "a " + display(sig) +
                                 (sig.fn_interface_once()
                                      ? " closure can be called only once: call it through `&mut "
                                      : " closure mutates its captures: call it through `&mut ") +
                                 display(sig) + "`",
                             e->args[0]->span);
            return false;
        }
        if (sig.fn_interface_once() && e->args[0]->is_place && e->args[0]->kind != Expr::Move) {
            auto view = make_expr();
            view->kind = Expr::Move;
            view->text = "move";
            view->type = pointer;
            view->span = e->args[0]->span;
            record_partial_move(*e->args[0]);
            if (aborted()) {
                return false;
            }
            view->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(view);
        }
        if (!sig.params->empty() &&
            program.is_lang_item(LangItem::Caller, sig.params->back()) &&
            e->args.size() == sig.params->size()) {
            e->args.push_back(make_caller(e->span, sig.params->back()));
        }
        if (e->args.size() - 1 != sig.params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for a call through " + display(pointer) +
                                 ": expected " + std::to_string(sig.params->size()) + ", found " +
                                 std::to_string(e->args.size() - 1),
                             e->span);
            return false;
        }
        for (size_t i = 0; i < sig.params->size(); ++i) {
            expression(e->args[i + 1], (*sig.params)[i]);
            if (aborted()) {
                return false;
            }
        }
        e->type = *sig.element;
        e->link_name.Clear();
        e->dyn_interface = nullptr;
        e->dyn_slot = 0;
        return true;
    }
    if (!pointer.fn_pointer()) {
        fail_nonthrowing(s, "E0102",
                         e->args[0]->kind == Expr::Name
                             ? "binding '" + e->args[0]->text + "' is not callable"
                             : "a value of type " + display(pointer) +
                                   " is not callable (only fn pointers are)",
                         e->args[0]->span);
        return false;
    }
    if (e->type_args) {
        fail_nonthrowing(s, "E0102",
                         "a call through a function pointer takes no type arguments", e->span);
        return false;
    }
    if (pointer.c_fn_pointer() && unsafe_depth == 0) {
        record_stop(
            s, diagnostic_rules::error(
                   s, diagnostic_rules::missing_unsafe, e->span,
                   "a call through C function pointer " + display(pointer) +
                       " requires an `unsafe { }` block (the caller upholds its contract)",
                   "unsafe-operation",
                   "Verify the operation's safety requirements before introducing an unsafe block."));
        return false;
    }
    const auto& params = *pointer.params;
    const bool variadic = pointer.c_variadic();
    if (!variadic && !params.empty() && program.is_lang_item(LangItem::Caller, params.back()) &&
        e->args.size() == params.size()) {
        e->args.push_back(make_caller(e->span, params.back()));
    }
    if (variadic ? e->args.size() - 1 < params.size() : e->args.size() - 1 != params.size()) {
        fail_nonthrowing(s, "E0102",
                         "wrong argument count for a call through " + display(pointer) +
                             ": expected " + (variadic ? "at least " : "") +
                             std::to_string(params.size()) + ", found " +
                             std::to_string(e->args.size() - 1),
                         e->span);
        return false;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        expression(e->args[i + 1], params[i]);
        if (aborted()) {
            return false;
        }
    }
    for (size_t i = params.size() + 1; i < e->args.size(); ++i) {
        variadic_argument(e->args[i]); // H9.1a (D-C78)
        if (aborted()) {
            return false;
        }
    }
    e->type = *pointer.element;
    e->link_name.Clear();
    e->dyn_slot = Expr::fn_pointer_slot;
    return true;
}
// H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
// C default-promoted type; Agni never promotes implicitly (E0870 names the explicit fix).
void Checker::variadic_argument(E& arg) {
    if (arg->kind == Expr::Null) {
        fail_nonthrowing(
            s, "E0870",
            "untyped `null` cannot be a C variadic argument (its type is unknown); pass a "
            "typed null such as `let none: void*? = null;`",
            arg->span);
        return;
    }
    const bool literal = arg->kind == Expr::Integer && arg->literal == Expr::Literal::Number;
    if (literal) {
        // An integer literal types to `c_int` there; a larger one needs its C type.
        expression(arg, Type{"u64"});
        if (aborted()) {
            return;
        }
        if (arg->constant && *arg->constant > maximum(Type{"i32"})) {
            fail_nonthrowing(s, "E0870",
                             "integer literal does not fit `c_int` in a C variadic slot; give it a C "
                             "type first: `let v: c_longlong = " +
                                 arg->text + ";` (or the C type the format expects)",
                             arg->span);
            return;
        }
        arg->type = Type{"i32"};
        return;
    }
    expression(arg);
    if (aborted()) {
        return;
    }
    const Type& t = arg->type;
    std::string fix;
    if (t.form == Type::Named && t.name == "f32") {
        fix = "`as f64` (C promotes float to double)";
    } else if (t.form == Type::Named && (t.name == "bool" || t.character())) {
        fix = "`as c_int`";
    } else if (t.form == Type::Named && t.integer() && t.bits() < 32) {
        fix = "`as c_int` (C promotes 8 / 16-bit integers to int)";
    } else if ((t.form == Type::Named &&
                ((t.integer() && t.bits() <= 64) || t.name == "f64")) ||
               t.pointer() || t.c_fn_pointer() || t.null_niche()) {
        // c_int / c_uint and every wider C integer, double, raw / nullable pointers,
        // `extern C fn` pointers: these cross `...` as written.
        return;
    } else if (const auto* d = DistinctStructure(program, t)) {
        fix = d->c_enum ? "`.repr() as c_int` (a c enum crosses as its representation)"
                        : "`.repr()` (a distinct crosses as its representation)";
    } else if (t.string_view() || t.c_string() || t.slice() || t.reference()) {
        fix = "a raw pointer (`.c_str()` / `.ptr()` / `&raw x`; no automatic pointer)";
    } else {
        fix = "a C scalar or raw pointer (aggregates and Agni-only types do not cross `...`)";
    }
    fail_nonthrowing(
        s, "E0870",
        "argument of type '" + display(t) + "' cannot be passed to a C variadic; use " + fix,
        arg->span);
}
Binding Checker::lookup(const std::string& name, Span span) {
    refuse_capture(name, span);
    if (aborted()) {
        return {};
    }
    if (name.find('.') != std::string::npos) {
        auto dot = name.find('.');
        auto root = name.substr(0, dot);
        for (auto scope = scopes.ReverseBegin(); scope != scopes.ReverseEnd(); ++scope) {
            auto found = scope->find(root);
            if (found == scope->end()) {
                continue;
            }
            auto b = found->second;
            while (dot != std::string::npos) {
                auto begin = dot + 1;
                dot = name.find('.', begin);
                while (b.type.reference() || b.type.form == Type::Owner) {
                    b.type = *b.type.element;
                }
                auto f = field(b.type, name.substr(begin, dot - begin), span).first;
                if (aborted() || !f) {
                    return {};
                }
                if (const auto info = FindDeprecation(f->annotations)) {
                    std::string label = f->name;
                    if (auto st = program.structures->find(b.type.name);
                        st != program.structures->end() && !st->second->tuple) {
                        const auto& base =
                            st->second->instance_of ? *st->second->instance_of : *st->second;
                        label = base.name + "." + f->name;
                    }
                    EmitDeprecationWarning(program, unit, s, span, label, *info, f);
                }
                b.type = f->type;
                b.constant.reset();
                b.floating_constant.reset();
            }
            return b;
        }
        auto [target, member] = qualified(name, span);
        if (aborted() || !target) {
            return {};
        }
        if (const Constant* found = LookupConstantOrAbort(*target, member)) {
            const Constant& c = *found;
            if (target != &module && !c.public_symbol) {
                record_stop(s, diagnostic_rules::with_subject(
                                   s, "E0111",
                                   "constant '" + name + "' is private to module " + target->name,
                                   span, PrivateDeclaration{target->name, c.name, c.span}));
                return {};
            }
            RequireVisibleMember(program, unit, *target, member, name, span);
            if (aborted()) {
                return {};
            }
            if (c.poisoned) {
                record_poisoned();
                return {};
            }
            WarnConstantDeprecated(program, unit, s, FindUnitByModule(program, target->name), c, span);
            Binding b{c.type,     c.symbol, false, c.expr->constant, c.expr->floating_constant,
                      c.link_name};
            b.view = static_view_literal(c) ? &c : nullptr;
            b.composite = composite_constant(c) ? &c : nullptr;
            return b;
        }
        for (const auto& g : target->globals) {
            if (!g.is_static || g.name != member) {
                continue;
            }
            // H4.3: another module's static (`m::TICKS`).
            if (target != &module && !g.public_symbol) {
                fail_nonthrowing(s, "E0111",
                                 "static '" + name + "' is private to module " + target->name,
                                 span);
                return {};
            }
            RequireVisibleMember(program, unit, *target, member, name, span);
            if (aborted()) {
                return {};
            }
            if (g.poisoned) {
                record_poisoned();
                return {};
            }
            WarnGlobalDeprecated(program, unit, s, g, span);
            return {g.type, -1, false, {}, {}, g.link_name};
        }
        ProbeName(program, unit, scopes, symbols_, name);
        record_stop(s, MissingName(s, diagnostic_rules::unknown_constant, name, span,
                                   "unknown constant '" + name + "'", "resolve-constant"));
        return {};
    }
    for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
        if (i->contains(name)) {
            const auto& found_binding = i->at(name);
            if (found_binding.poisoned) {
                record_poisoned();
                return {};
            }
            if (const auto* global = symbols_.GlobalFor(found_binding.id)) {
                WarnGlobalDeprecated(program, unit, s, *global, span);
            } else if (const auto* constant = symbols_.ConstantFor(found_binding.id)) {
                WarnConstantDeprecated(program, unit, s, &unit, *constant, span);
            }
            return found_binding;
        }
    }
    if (const auto* symbol = FindImportedSymbol(unit, name);
        symbol && symbol->kind == Unit::ImportedSymbol::Constant) {
        const auto& constants = program.units[symbol->unit]->module.constants;
        for (const auto& constant : constants) {
            if (constant.name == symbol->name) {
                if (constant.poisoned) {
                    record_poisoned();
                    return {};
                }
                WarnConstantDeprecated(program, unit, s, program.units[symbol->unit].get(), constant, span);
                Binding b{constant.type,
                          constant.symbol,
                          false,
                          constant.expr->constant,
                          constant.expr->floating_constant,
                          constant.link_name};
                b.view = static_view_literal(constant) ? &constant : nullptr;
                b.composite = composite_constant(constant) ? &constant : nullptr;
                return b;
            }
        }
    }
    ProbeName(program, unit, scopes, symbols_, name);
    record_stop(s, MissingName(s, diagnostic_rules::unknown_binding, name, span,
                               "unknown binding '" + name + "'", "resolve-binding"));
    return {};
}
// R4d d2: a name (or the root of `a.b`) inside a closure literal that names an enclosing
// param / local and is not bound in the closure's own scopes. Checked before any module
// constant / fn / import lookup, so a same-named module item cannot silently stand in for
// the capture.
void Checker::refuse_capture(const std::string& name, Span span) {
    if (current_function && current_function->closure) {
        const auto root = name.substr(0, name.find('.'));
        if (std::ranges::find(current_function->closure_outer, root) ==
            current_function->closure_outer.end()) {
            return;
        }
        for (size_t i = scope_floor; i < scopes.Size(); ++i) {
            if (scopes[i].contains(root)) {
                return;
            }
        }
        fail_nonthrowing(s, "E0901",
                         "closure captures '" + root +
                             "' where captures are not supported yet (a capturing closure inside a "
                             "closure or a generic fn); pass it as a parameter",
                         span);
        return;
    }
}
// RF2.d.7 (Veyl): a non-capturing literal generic over the enclosing fn's parameters (the
// parser gave it them, D755).
bool Checker::parametric_closure(const Function& f) const {
    return f.closure && !f.generics.empty() && current_function &&
           !current_function->generics.empty();
}
// R4d d3: `$closure<N>` when it names a closure literal of this module that captures.
Function* Checker::capturing_closure(const std::string& name, Span span) {
    if (!name.starts_with("$closure") || !functions.contains(name)) {
        return nullptr;
    }
    if (active_body_ctx && active_body_ctx->speculative) {
        DeferNonInstanceTask();
        return nullptr;
    }
    auto* f = find_function(name, span);
    if (aborted() || !f || !f->closure) {
        return nullptr;
    }
    if (!f->closure_scanned) {
        std::vector<std::string> rebound;
        f->closure_scanned = true; // before the scan: a nested literal never loops back
        ScanClosure(*f, rebound,
                     [&](const std::string& inner) { return capturing_closure(inner, span); });
        if (aborted()) {
            return nullptr;
        }
        for (const auto& c : f->closure_captures) {
            if (std::ranges::find(rebound, c.name) != rebound.end()) {
                fail_nonthrowing(s, "E0901",
                                 "closure rebinds captured name '" + c.name +
                                     "' in its body; rename the inner binding",
                                 f->span);
                return nullptr;
            }
        }
    }
    return f->closure_captures.empty() ? nullptr : f;
}
void Checker::infer_closure(Function& f, ExpectedType output, bool force_body) {
    if (f.closure && active_body_ctx && active_body_ctx->speculative) {
        DeferNonInstanceTask();
        return;
    }
    if ((!ClosureNeedsInference(f) && !force_body) ||
        !checked_closures.insert(f.name).second) {
        return;
    }
    // An outer T can occur solely in the expected result, as in
    // `let f: fn(): T? = fn() => null;`. Its pointer still needs substitution.
    if (output && current_function && f.generics.empty() && NeedsSubstitution(*output)) {
        f.generics = current_function->generics;
    }
    const ClosureScope scope(*this);
    if (!f.infer_closure_result) {
        // `{ ... }` block closure with omitted `: R` or omitted parameter types:
        // fill omitted result from immediate context if concrete, else default to void.
        if (f.result.form == Type::Named && f.result.name.empty()) {
            f.result = (output && !(output->form == Type::Named && output->name.empty()))
                           ? *output
                           : canonical_type("void");
        }
        if (f.result.contains_borrow()) {
            ValidateClosureBorrowResult(s, f, f.result);
            if (aborted()) {
                return;
            }
        }
        body(f);
        return;
    }
    // Only an explicit : void permits a value to be ignored. A void target
    // must still check the actual expression type before matching the target.
    if (output && output->name != "void") {
        if (output->contains_borrow()) {
            ValidateClosureBorrowResult(s, f, *output);
            if (aborted()) {
                return;
            }
        }
        f.result = *output;
        f.body->statements.front()->kind = Stmt::Return;
    } else {
        inferred_return.site = f.body->statements.front().get();
    }
    body(f);
}
// R4d d3 (D746): a capturing closure literal = an initializer of its anonymous ref struct
// `mod.$closure<N>$env` whose fields borrow the captures (`&x`, or `&mut x` when the body
// mutates x), so the b6 / b7 engine holds the loans to the value's last use. The closure fn
// gets the hidden first param `$env: &Env` (Fn) / `&mut Env` (FnMut).
void Checker::closure_value(E& e, Function& closure, const std::optional<Type>& expected,
                   ExpectedType output) {
    const ClosureContext ctx = ClosureContextOf(expected ? &*expected : nullptr, output.ptr);
    const bool filled_params = FillClosureContext(s, current_function, closure, ctx, e->span);
    if (aborted()) {
        return;
    }
    const ExpectedType inferred_out =
        ctx.result ? ExpectedType(&*ctx.result)
                   : (output && !output->signature_leaf() ? output : ExpectedType{});
    record_body_effect(program, SummaryEffect::kClosure);
    // d3 slice 4 (D749): a closure nested in a closure captures the enclosing closure's own
    // params / locals like any local. d3 slice 5 (D750): a name from beyond it is the
    // enclosing closure's own capture (its scan took the inner captures), so the inner env
    // chains through `$env`: the source place is `$env.x` (a by-copy field) or `*$env.x`.
    struct Source {
        Type type;
        bool mut = false;
        bool chained = false, outer_copy = false;
    };
    const auto source_of = [&](const std::string& name) -> Source {
        if (current_function && current_function->closure) {
            bool local = false;
            for (size_t i = scope_floor; i < scopes.Size() && !local; ++i) {
                local = scopes[i].contains(name);
            }
            const auto& outer = *current_function;
            const auto oc = std::ranges::find_if(outer.closure_captures,
                                                 [&](const auto& c) { return c.name == name; });
            if (!local && oc != outer.closure_captures.end() && !outer.parameters.empty() &&
                outer.parameters[0].name == "$env") {
                // An FnOnce closure takes `$env` by value (no element); Fn / FnMut by
                // reference.
                const auto& env_type = outer.parameters[0].type;
                const auto& env = *program.structures->at(
                    (env_type.element ? env_type.element->name : env_type.name).str());
                const auto field = std::ranges::find_if(
                    env.fields, [&](const auto& f) { return f.name == name; });
                if (field != env.fields.end()) {
                    if (oc->by_copy) {
                        return {field->type, false, true, true};
                    }
                    return {*field->type.element, field->type.form == Type::MutableReference,
                            true, false};
                }
            }
            if (!local) {
                fail_nonthrowing(s, "E0901",
                                 "closure nested in a closure captures '" + name +
                                     "' that the enclosing closure does not capture; copy or borrow "
                                     "it into a local of the enclosing closure first",
                                 e->span);
                return {};
            }
        }
        const auto b = lookup(name, e->span);
        if (aborted()) {
            return {};
        }
        return {b.type, b.mut, false, false};
    };
    const auto source_place = [&](const Source& src, const std::string& name) -> E {
        auto field = make_expr();
        field->kind = Expr::Name;
        field->text = src.chained ? "$env." + name : name;
        field->span = e->span;
        if (!src.chained || src.outer_copy) {
            return field;
        }
        auto deref = make_expr();
        deref->kind = Expr::Dereference;
        deref->text = "*";
        deref->span = e->span;
        deref->args.push_back(std::move(field));
        return deref;
    };
    std::vector<Source> sources;
    sources.reserve(closure.closure_captures.size());
    for (const auto& c : closure.closure_captures) {
        sources.push_back(source_of(c.name));
        if (aborted()) {
            return;
        }
    }
    // d3 slice 7 (D755): in a generic fn the closure fn and its env are generic over the
    // enclosing fn's parameters: the env is a template whose parametric instance (`Env<T>`)
    // types the literal, and each generic instance substitutes both (Instantiator).
    const bool generic_env = current_function && !current_function->generics.empty();
    if (generic_env && closure.generics.empty()) {
        closure.generics = current_function->generics;
    }
    if (expected && expected->fn_pointer()) {
        fail_nonthrowing(s, "E0423",
                         "a capturing closure cannot become a function pointer " +
                             display(*expected) + " (it borrows '" +
                             closure.closure_captures.front().name +
                             "'); call it directly, or capture nothing",
                         e->span);
        return;
    }
    auto made = std::make_unique<Structure>();
    auto& env = *made;
    env.name = closure.name + "$env";
    env.module_name = module.name;
    env.span = closure.span;
    env.ref_struct = true;
    env.closure = &closure;
    env.type = Type{module.name + "." + env.name};
    env.type.traits = std::make_shared<TypeTraits>();
    env.type.traits->borrows = true;
    bool any_borrow = false;
    // d4 slice 4 (D756): `x(..)` on a captured FnMut value (`own FnMut`, an FnMut closure,
    // an FnMut-bounded F) needs `&mut x`: the env holds it exclusively (FnMut env).
    const auto calls_mutably = [&](const Type& held) {
        const Type& t =
            held.form == Type::MutableReference && held.element && !held.interface_reference()
                ? *held.element
                : held;
        if (t.owned_closure()) {
            return t.element->fn_interface_mutable();
        }
        if (const auto* bound = fn_bounded(t)) {
            return bound->fn_bound_mutable;
        }
        const auto found = program.structures->find(t.name.str());
        return t.form == Type::Named && found != program.structures->end() &&
               found->second->closure && found->second->closure_mutable;
    };
    std::vector<bool> inferred_moves(closure.closure_captures.size(), false);
    for (size_t ci = 0; ci < closure.closure_captures.size(); ++ci) {
        auto& c = closure.closure_captures[ci];
        const auto& b = sources[ci];
        const bool mutating_call = c.called && calls_mutably(b.type);
        // An `own FnOnce` capture called in the body is moved out: an owned one makes the
        // closure FnOnce, a borrowed one is inferred moved by L7.8 M1 below.
        const auto* once_bound = fn_bounded(b.type);
        const bool ref_once_capture =
            b.type.interface_reference() && b.type.element->fn_interface_once();
        if (c.called && ((b.type.owned_closure() && b.type.element->fn_interface_once()) ||
                         ref_once_capture || (once_bound && once_bound->fn_bound_once))) {
            c.consumed = true;
        }
        const bool opaque = b.type.borrow_parameter() && !b.type.copyable();
        bool mut_body =
            c.assigned || c.written_through || mutating_call || (c.receiver && b.mut);
        for (const auto& m : c.methods) {
            mut_body = mut_body || (b.mut && mutating_method(b.type, m));
        }
        // L7.8 (M1): a capture moved/consumed in the body is inferred moved; M2: a copyable
        // unmutated capture in an owning closure context (`new fn`) is inferred copied.
        if (!c.moved && c.consumed && (!b.type.reference() || ref_once_capture) &&
            (!b.type.contains_borrow() || opaque || ref_once_capture)) {
            c.moved = true;
            inferred_moves[ci] = true;
        } else if (!c.moved && owning_closure_context && b.type.copyable() &&
                   !b.type.contains_borrow()) {
            if (mut_body) {
                auto diagnostic = diagnostic_rules::error(
                    s, diagnostic_rules::storage_boxed_capture, e->span,
                    "closure mutates '" + c.name +
                        "' in an owning closure, which would only mutate an inferred copy; "
                        "write `new fn [move " +
                        c.name + "](..)` to mutate an explicit copy",
                    "box-closure",
                    "Write `[move " + c.name + "]` if an independent copy should mutate.");
                diagnostic.m_Facts->m_Place = c.name;
                if (e->span.m_Start < e->span.m_End && e->span.m_End <= s.m_Text.size()) {
                    diagnostic.m_Facts->m_Origin.push_back(
                        {"capture", s.Locate(e->span), "mutated copyable capture without `[move]`"});
                }
                record_stop(s, std::move(diagnostic));
                return;
            }
            c.moved = true;
            inferred_moves[ci] = true;
        }
        if (c.moved) {
            // d4 (D751): `[move x]`: the env owns x (field type = x's type, initializer
            // `move x`), the body reads / writes `$env.x`; moving it out makes FnOnce.
            // d4 slice 3 (D753): moving an enclosing closure's owned capture made that
            // closure FnOnce (its scan saw this list), so its `$env` is by value and the
            // initializer `move $env.x` is a partial move of it.
            if (b.chained && !b.type.copyable() &&
                current_function->parameters[0].type.element) {
                fail_nonthrowing(s, "E0901",
                                 "closure nested in a closure moves '" + c.name +
                                     "', which the enclosing closure captures by reference; move it "
                                     "into the enclosing closure first with `fn [move " +
                                     c.name + "](..)`",
                                 e->span);
                return;
            }
            bool mut = c.assigned || c.written_through || mutating_call ||
                       (inferred_moves[ci] ? (c.receiver && b.mut) : c.receiver);
            for (const auto& m : c.methods) {
                mut = mut || ((!inferred_moves[ci] || b.mut) && mutating_method(b.type, m));
            }
            c.by_copy = true;
            if (c.consumed && !b.type.copyable()) {
                env.closure_once = true;
            }
            env.closure_mutable = env.closure_mutable || mut;
            any_borrow = any_borrow || b.type.contains_borrow();
            Field field;
            field.name = c.name;
            field.type = b.type;
            field.span = e->span;
            env.fields.push_back(std::move(field));
            continue;
        }
        // DF.3b slice 5 (D766): a noncopyable `ref F` value (an `Fn..`-bounded parameter)
        // is captured by reference like an owned value (`&f` / `&mut f` env field); its
        // opaque loans sit one carried level below the env's (src/borrow/engine.h, D767).
        if (c.consumed && !b.type.copyable() && (!b.type.contains_borrow() || opaque)) {
            fail_nonthrowing(s, "E0205",
                             "closure moves captured '" + c.name +
                                 "' out of its borrow; capture it by value with `fn [move " +
                                 c.name + "](..)`",
                             e->span);
            return;
        }
        any_borrow = true;
        if (b.type.form == Type::MutableReference && !b.type.interface_reference()) {
            // d3 slice 4 (D749): a `&mut T` capture (`self: &mut S`) reborrows into the env:
            // `&*x` when the body only reads through it, `&mut *x` (an FnMut env holding the
            // exclusive loan) when it assigns / takes `&mut` / calls a mutating method.
            const auto& pointee = *b.type.element;
            if (c.assigned && !c.written_through) {
                fail_nonthrowing(s, "E0901",
                                 "closure assigns captured reference '" + c.name +
                                     "' itself; rebinding a captured borrow is not supported, "
                                     "assign through it ('*" +
                                     c.name + " = ..') or pass it as a parameter",
                                 e->span);
                return;
            }
            bool mut = c.assigned || c.written_through || c.receiver || mutating_call;
            for (const auto& m : c.methods) {
                mut = mut || mutating_method(pointee, m);
            }
            for (const auto& [callee, index] : c.passed) {
                mut = mut || passes_mutably(closure, sources, callee, index);
            }
            c.by_copy = true;
            c.reborrow = mut ? 2 : 1;
            env.closure_mutable = env.closure_mutable || mut;
            Field field;
            field.name = c.name;
            field.type = mut ? b.type : Type::compose(Type::SharedReference, pointee);
            field.span = e->span;
            env.fields.push_back(std::move(field));
            continue;
        }
        if (b.type.contains_borrow() && !opaque) {
            // d3 slice 3 (D748): a shared borrow (`&T`, `self: &S`, `Slice<T>`,
            // StringView) is copied into the env as-is; its loans become the env's.
            // d3 slice 4 (D749): any copyable borrow-holding value (a shared-only ref
            // struct too) copies the same way.
            if (!b.type.copyable()) {
                fail_nonthrowing(s, "E0901",
                                 "closure captures '" + c.name + "' of borrowed type " +
                                     display(b.type) +
                                     ": borrowing a noncopyable ref struct or `&mut` interface "
                                     "reference into a closure is not supported; move it in with "
                                     "`fn [move " +
                                     c.name + "](..)` or pass it as a parameter",
                                 e->span);
                return;
            } else if (c.assigned) {
                fail_nonthrowing(s, "E0901",
                                 "closure assigns captured borrow '" + c.name +
                                     "'; rebinding a captured borrow is not supported, pass it as a "
                                     "parameter",
                                 e->span);
                return;
            }
            c.by_copy = true;
            Field field;
            field.name = c.name;
            field.type = b.type;
            field.span = e->span;
            env.fields.push_back(std::move(field));
            continue;
        }
        // `(*o).n = v` / `*o = v` on an `own T` write through the binding (the place walk
        // clears `assigned` at a Dereference), so they need the same `&mut` env slot.
        bool mut = c.assigned || c.written_through || (c.receiver && b.mut) ||
                   (mutating_call && b.mut);
        for (const auto& m : c.methods) {
            mut = mut || (b.mut && mutating_method(b.type, m));
        }
        env.closure_mutable = env.closure_mutable || mut;
        Field field;
        field.name = c.name;
        field.type =
            Type::compose(mut ? Type::MutableReference : Type::SharedReference, b.type);
        field.span = e->span;
        env.fields.push_back(std::move(field));
    }
    if (!closure.closure_rewritten) {
        closure.closure_rewritten = true;
        RewriteClosure(closure, env, inferred_out.ptr,
                       [this](const Type& type, const std::string& member_name, Span span) -> const Type* {
                           const auto* member = field(type, member_name, span, false).first;
                           return !aborted() && member ? &member->type : nullptr;
                       });
        if (aborted()) {
            return;
        }
    }
    // d4 (D751): an env of only owned (moved) captures borrows nothing: an ordinary struct
    // (may outlive the frame, drops its captures once).
    env.ref_struct = any_borrow;
    env.type.traits->borrows = any_borrow;
    settle_fields(env);
    if (aborted()) {
        return;
    }
    if (env.closure_once) {
        env.type.traits->copyable = false;
    }
    const bool mutable_env = env.closure_mutable;
    const bool once_env = env.closure_once;
    (*program.structures)[env.type.name.str()] = &env;
    program.closure_environments.push_back(std::move(made));
    Type env_type = env.type;
    if (generic_env) {
        env.generics = closure.generics;
        env.generic_unit = &unit;
        std::vector<Type> identity;
        identity.reserve(closure.generics.size());
        for (const auto& g : closure.generics) {
            identity.push_back(g.type);
        }
        env_type = InstantiateType(program, &env, nullptr, std::move(identity), &unit, e->span);
        if (aborted()) {
            return;
        }
    } else {
        std::set<std::string> active;
        MeasureLayout(program, ActiveWorkerLayouts(), active, env_type, s, e->span);
        if (aborted()) {
            return;
        }
    }
    const Type param_type =
        once_env ? env_type
                 : Type::compose(mutable_env ? Type::MutableReference : Type::SharedReference,
                                 env_type);
    if (closure.parameters.empty() || closure.parameters[0].name != "$env") {
        Parameter p;
        p.name = "$env";
        p.type = param_type;
        p.span = closure.span;
        p.mutable_binding = false;
        closure.parameters.insert(closure.parameters.begin(), std::move(p));
        // The signature pass resolved the written result against user parameters.
        // Both the body and each direct call now have the environment at slot zero.
        // A contextual result is resolved later by infer_closure, after insertion.
        if (closure.borrow_source) {
            ++*closure.borrow_source;
        }
        if (closure.borrow_sources_more) {
            auto more = std::make_shared<std::vector<size_t>>(*closure.borrow_sources_more);
            for (size_t& index : *more) {
                ++index;
            }
            closure.borrow_sources_more = std::move(more);
        }
        // A result from an exclusive input also carries any loans stored there.
        // Translate the existing user signature without making the environment
        // a store candidate or changing the plan shared by other instances.
        if (closure.store_into) {
            auto plan = std::make_shared<std::vector<StoreInto>>(*closure.store_into);
            for (auto& entry : *plan) {
                ++entry.dest;
                for (auto& from : entry.sources) {
                    ++from.index;
                }
            }
            closure.store_into = std::move(plan);
        }
    } else {
        closure.parameters[0].type = param_type;
    }
    if (closure.async_function && !closure.result.contains_borrow() &&
        closure.borrow_from.empty()) {
        auto more = std::make_shared<std::vector<size_t>>();
        closure.borrow_source.reset();
        for (size_t i = 0; i < closure.parameters.size(); ++i) {
            if (!closure.parameters[i].type.contains_borrow()) {
                continue;
            }
            if (!closure.borrow_source) {
                closure.borrow_source = i;
            } else {
                more->push_back(i);
            }
        }
        closure.borrow_sources_more = more->empty() ? nullptr : std::move(more);
    }
    if (closure.result.contains_borrow() && !closure.borrow_source &&
        !closure.infer_closure_result) {
        ValidateClosureBorrowResult(s, closure, closure.result);
        if (aborted()) {
            return;
        }
    }
    if (closure.async_function && !closure.async_op &&
        !(closure.infer_closure_result ||
          (closure.result.form == Type::Named && closure.result.name.empty()))) {
        async_signature(closure);
        if (aborted()) {
            return;
        }
    }
    infer_closure(closure, inferred_out, filled_params);
    if (aborted()) {
        return;
    }
    e->kind = Expr::Initializer;
    e->text.clear();
    e->field_names.clear();
    e->args.clear();
    for (size_t i = 0; i < closure.closure_captures.size(); ++i) {
        const auto& c = closure.closure_captures[i];
        auto name = source_place(sources[i], c.name);
        if (c.moved && !sources[i].type.copyable()) {
            auto moved = make_expr();
            moved->kind = Expr::Move;
            moved->text = "move";
            moved->span = e->span;
            moved->inferred_capture = inferred_moves[i];
            moved->args.push_back(std::move(name));
            e->field_names.push_back(c.name);
            e->args.push_back(std::move(moved));
            continue;
        }
        if (c.by_copy && c.reborrow != 0) {
            auto deref = make_expr();
            deref->kind = Expr::Dereference;
            deref->text = "*";
            deref->span = e->span;
            deref->args.push_back(std::move(name));
            auto borrow = make_expr();
            borrow->kind = Expr::Borrow;
            borrow->text = c.reborrow == 2 ? "&mut" : "&";
            borrow->span = e->span;
            borrow->args.push_back(std::move(deref));
            e->field_names.push_back(c.name);
            e->args.push_back(std::move(borrow));
            continue;
        }
        if (c.by_copy) {
            e->field_names.push_back(c.name);
            e->args.push_back(std::move(name));
            continue;
        }
        auto borrow = make_expr();
        borrow->kind = Expr::Borrow;
        borrow->text = env_type_field_mutable(env_type, i) ? "&mut" : "&";
        borrow->span = e->span;
        borrow->args.push_back(std::move(name));
        e->field_names.push_back(c.name);
        e->args.push_back(std::move(borrow));
    }
    expression(e, env_type);
    if (aborted()) {
        return;
    }
    // HX1.4: a borrowing closure literal is never an owning `own Fn..` value (an array
    // literal slot took its env as the fat owner's bits); `new fn [..]` makes one.
    if (expected && expected->owned_closure()) {
        fail_nonthrowing(s, "E0102",
                         "expected " + display(*expected) +
                             ", found a closure that borrows its captures; note: write `new fn [..] "
                             "(..) { .. }`",
                         e->span);
        return;
    }
}
bool Checker::mutating_method(const Type& type, const std::string& name) {
    // The built-in array accessors (`len`, `slice`) read.
    if (type.form == Type::Array && array_method(type, name)) {
        return false;
    }
    if (type.form != Type::Named) {
        return true;
    }
    auto found = program.structures->find(type.name.str());
    if (found == program.structures->end()) {
        return true;
    }
    const auto* named = found->second->instance_of ? found->second->instance_of : found->second;
    for (const auto& target : program.units) {
        if (target->module.name != named->module_name) {
            continue;
        }
        for (const auto& f : target->module.functions) {
            if (f.name == named->name + '.' + name && !f.parameters.empty() &&
                f.parameters[0].name == "self") {
                return f.parameters[0].type.form == Type::MutableReference;
            }
        }
        for (const auto& fp : target->module.synthesized_methods) {
            if (fp->name == named->name + '.' + name && !fp->parameters.empty() &&
                fp->parameters[0].name == "self") {
                return fp->parameters[0].type.form == Type::MutableReference;
            }
        }
    }
    return true;
}
bool Checker::env_type_field_mutable(const Type& env, size_t i) {
    return program.structures->at(env.name.str())->fields.at(i).type.form ==
           Type::MutableReference;
}
// Lossless widening is implicit: same signedness to wider, or unsigned to a wider signed
// type (SO.2 D935: `u8` -> `i16`). Narrowing and signed -> unsigned keep `as`.
bool Checker::widens(const Type& from, const Type& to) {
    return from.integer() && to.integer() && from.bits() < to.bits() &&
           (from.signed_int() == to.signed_int() || to.signed_int());
}
bool Checker::index_widens(const Type& from, const Type& to) {
    return to.form == Type::Named && to.name == "usize" && from.form == Type::Named &&
           (from.name == "u8" || from.name == "u16" || from.name == "u32");
}
void Checker::check_index_operand(E& idx) {
    struct Guard {
        bool& flag;
        bool prev;
        ~Guard() {
            flag = prev;
        }
    } guard{allow_index_widening, allow_index_widening};
    allow_index_widening = true;
    expression(idx, Type{"usize"});
}
// This diagnostic precedes payload checking. Inspect literals and existing
// bindings without invoking expression() or committing another diagnostic.
bool Checker::field_may_match(const Expr& value, const Type& field) const {
    if (value.kind == Expr::Null) {
        return field.form == Type::Optional;
    }
    const Type* target = &field;
    while (target->form == Type::Optional) {
        target = target->element.get();
    }
    const auto& expected = *target;
    const bool negative = value.kind == Expr::Unary && value.text == "-";
    const auto& number = negative ? *value.args[0] : value;
    if (number.kind == Expr::Float ||
        (number.kind == Expr::Integer && number.literal == Expr::Literal::Number &&
         expected.floating())) {
        return expected.floating() &&
               FloatingLiteralValue(program, number, expected, nullptr).has_value();
    }
    if (number.kind == Expr::Integer) {
        if (negative && number.literal != Expr::Literal::Number) {
            return false;
        }
        switch (number.literal) {
        case Expr::Literal::Number:
            return expected.integer() &&
                   IntegerLiteralValue(number, expected, negative, nullptr).has_value();
        case Expr::Literal::Text:
            return expected.string_view();
        case Expr::Literal::Char:
            return expected.character();
        case Expr::Literal::Byte:
            return expected.name == "u8" || widens(Type{"u8"}, expected);
        default:
            return false;
        }
    }
    if (value.kind == Expr::Boolean) {
        return expected.name == "bool";
    }
    const auto accepts = [&](const Type& actual) {
        return actual == field || actual == expected || widens(actual, expected);
    };
    if (value.kind == Expr::Call && !scopes.HasLocalRoot(value.text)) {
        const auto fn = functions.find(value.text);
        return fn != functions.end() && fn->second->generics.empty() &&
               accepts(fn->second->result);
    }
    if (value.kind == Expr::Name) {
        for (auto it = scopes.ReverseBegin(); it != scopes.ReverseEnd(); ++it) {
            if (const auto found = it->find(value.text); found != it->end()) {
                const auto& actual = found->second.type;
                return actual.copyable() && accepts(actual);
            }
        }
    }
    return false; // a speculative check could change inference or issue another error
}
// A qualified constructor has already resolved through its module or alias.
// Only a contextual .tag can acquire different identities in the two arms.
bool Checker::variant_payload(const Expr& e, const Type& arm, const Enumeration* declared) const {
    if (arm.form != Type::Named) {
        return false;
    }
    const auto found = program.enumerations->find(arm.name);
    if (found == program.enumerations->end()) {
        return false;
    }
    const auto* candidate = found->second;
    if (!e.text.starts_with('.') &&
        (!declared || (declared != candidate && declared != candidate->instance_of))) {
        return false;
    }
    const auto name = e.text.substr(e.text.find_last_of('.') + 1);
    const auto tag = std::ranges::find(candidate->variants, name, &Variant::name);
    if (tag == candidate->variants.end() || tag->inactive ||
        tag->fields.size() != e.field_names.size()) {
        return false;
    }
    std::set<std::string_view> seen;
    for (size_t i = 0; i < e.field_names.size(); ++i) {
        const auto& field = e.field_names[i];
        const auto it = std::ranges::find(tag->fields, field, &Field::name);
        if (!seen.insert(field).second || it == tag->fields.end() ||
            (!it->public_symbol && candidate->module_name != module.name) ||
            !field_may_match(*e.args[i], it->type)) {
            return false;
        }
    }
    return true;
}
bool Checker::matches_payload(const Expr& e, const Type& arm) {
    // A bare literal took the default i32 because Result itself is not
    // numeric. Check its actual value, including the sign, for each arm.
    const auto literal = [](const Expr& value) {
        return value.kind == Expr::Integer && value.literal == Expr::Literal::Number;
    };
    if (arm.integer() && e.constant &&
        (literal(e) || (e.kind == Expr::Unary && e.text == "-" && literal(*e.args[0])))) {
        return *e.constant >= minimum(arm) && *e.constant <= maximum(arm);
    }
    return arm.name != "void" && (e.type == arm || widens(e.type, arm));
}
bool Checker::cast_fits(const Expr& e, const Type& target) {
    if (e.constant) {
        const auto n = *e.constant;
        if (target.integer()) {
            return n >= minimum(target) && n <= maximum(target);
        }
        if (target.half()) {
            return !std::isinf(integer_to_floating(n, target));
        }
        return target.name != "f32" ||
               (n < f32_overflow_integer() && n > -f32_overflow_integer());
    }
    if (e.floating_constant) {
        const auto n = *e.floating_constant;
        if (target.integer()) {
            return floating_in_integer_range(n, target);
        }
        return target.name == "f64" || !std::isfinite(n) ||
               std::abs(n) <= half_max(target).value_or(std::numeric_limits<float>::max());
    }
    return true;
}
// The checker can diagnose just an operand, e.g. the x in -x or x+1.
// Never attach a conversion to that operand in place of the whole RHS.
bool Checker::whole_conversion(Span span) const {
    constexpr std::string_view space = " \t\r\n";
    const std::string_view text = s.m_Text;
    const auto before = text.substr(0, span.m_Start).find_last_not_of(space);
    const auto after = text.find_first_not_of(space, span.m_End);
    if (before == text.npos || after == text.npos ||
        std::string_view(";,)]}").find(text[after]) == text.npos) {
        return false;
    }
    if (text[before] == '=') {
        return before == 0 ||
               std::string_view("=!<>+-*/%&|^").find(text[before - 1]) == text.npos;
    }
    return std::string_view("(,[:").find(text[before]) != text.npos ||
           text.substr(0, before + 1).ends_with("return");
}
bool Checker::return_borrow_input(const Expr& e) const {
    const auto* base = &e;
    while (base->kind == Expr::Member || base->kind == Expr::Index ||
           base->kind == Expr::Dereference) {
        base = base->args.front().get();
    }
    if (!current_function || base->kind != Expr::Name || !base->type.reference()) {
        return false;
    }
    const auto& f = *current_function;
    const auto input = [&](size_t i) {
        return i < f.parameters.size() && f.parameters[i].symbol == base->symbol;
    };
    return (f.borrow_source && input(*f.borrow_source)) ||
           (f.borrow_sources_more && std::ranges::any_of(*f.borrow_sources_more, input));
}
void Checker::reject_mismatch(const E& value, const Type& target, std::string message,
                                  bool constructor,
                                  const Enumeration* declared) {
    const auto& e = *value;
    const bool direct = &value == cast_site.slot;
    const bool returning = direct && !cast_site.callee;
    const auto span = e.span;
    const bool wrap = target.form == Type::Result;
    auto diagnostic = diagnostic_rules::error(
        s, constructor ? diagnostic_rules::result_constructor : diagnostic_rules::type_mismatch,
        span, std::move(message), wrap ? "construct-result" : "convert",
        wrap ? "Choose ok for a success value or err for a failure value."
             : "Check the expected type and the value supplied here.");
    if (span.m_Start >= span.m_End || span.m_End > s.m_Text.size()) {
        record_stop(s, std::move(diagnostic));
        return;
    }
    auto& reviews = diagnostic.m_Facts->m_Reviews;
    const auto offer = [&](std::string title, const std::string& prefix,
                           const std::string& suffix = {}) {
        const auto hash =
            reviews.empty()
                ? (program.check_index ? program.check_index->EditHash(s) : sha256_hex(s.m_Text))
                : reviews.front().m_OriginalSha256;
        auto& fix = reviews.emplace_back(std::move(title), s.m_Path, hash);
        if (!prefix.empty()) {
            fix.m_Edits.push_back({{span.m_Start, span.m_Start}, prefix});
        }
        if (!suffix.empty()) {
            fix.m_Edits.push_back({{span.m_End, span.m_End}, suffix});
        }
    };
    if (wrap) {
        // A plain return transfers an existing owner. In other contexts
        // wrapping it would still need a separate move decision.
        if (!constructor && e.is_place && !e.type.copyable() &&
            (!returning || !return_move_place(e))) {
            record_stop(s, std::move(diagnostic));
            return;
        }
        const auto accepts = [&](const Type& arm) {
            return constructor ? variant_payload(e, arm, declared) : matches_payload(e, arm);
        };
        // A keyword can touch the original punctuation in return(x),
        // return-1 or return.tag. Keep the new constructor a separate
        // token without changing existing spaces or comments.
        const char previous = span.m_Start == 0 ? ' ' : s.m_Text[span.m_Start - 1];
        const bool separate =
            previous == '_' || std::isalnum(static_cast<unsigned char>(previous));
        if (accepts(*target.element)) {
            offer("Wrap in 'ok(...)'", separate ? " ok(" : "ok(", ")");
        }
        if (accepts(*target.error)) {
            offer("Wrap in 'err(...)'", separate ? " err(" : "err(", ")");
        }
    } else if (e.kind == Expr::Name || e.kind == Expr::Member || e.kind == Expr::Index ||
               e.kind == Expr::Integer || e.kind == Expr::Float || e.kind == Expr::Boolean ||
               (e.kind == Expr::Call && !operator_methods.contains(&e)) ||
               e.kind == Expr::MethodCall || e.kind == Expr::PointerMethod ||
               e.kind == Expr::Length) {
        if (target.numeric() && e.type.numeric() && whole_conversion(span) &&
            cast_fits(e, target)) {
            offer("Convert to " + target.name + " with 'as'", {}, " as " + target.name);
        } else if (target.reference() && *target.element == e.type && !e.packed_align &&
                   !e.bit_width && foreign_root(e) < 0) {
            const bool temporary =
                direct && cast_site.callee && !cast_site.callee->result.contains_borrow();
            const bool leaves = cast_site.returned && result.contains_borrow();
            if ((!leaves || return_borrow_input(e)) && (e.is_place || temporary)) {
                if (target.form == Type::SharedReference) {
                    offer("Borrow with '&'", "&");
                } else if (e.is_place && e.mutable_place) {
                    offer("Borrow mutably with '&mut'", "&mut ");
                }
            }
        } else if (e.type.reference() && *e.type.element == target && target.copyable()) {
            offer("Dereference with '*'", "*");
        }
    }
    record_stop(s, std::move(diagnostic));
    return;
}
void Checker::coerce(E& e, const Type& target) {
    if (e.get() == cast_site.value && e->kind == Expr::Cast && e->type == target &&
        e->args.size() == 1 && e->args[0]->span.m_End < e->span.m_End &&
        (e->args[0]->type == target || widens(e->args[0]->type, target))) {
        e->redundant_cast = true;
    }
    if (e->type == target || match_default_self_types(e->type, target)) {
        return;
    }
    if (widens(e->type, target) || (allow_index_widening && index_widens(e->type, target))) {
        auto cast = make_expr();
        cast->kind = Expr::Cast;
        cast->type = target;
        cast->cast_type = target;
        cast->span = e->span;
        cast->constant = e->constant;
        cast->args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    // `T*` -> `const T*` widens implicitly (history.md#raw-memory Types, like `&mut` -> `&`);
    // one level only (`T**` stays distinct from `const T**`). Same `ptr` in the IR: a retype.
    if (e->type.form == Type::Pointer && target.form == Type::ConstPointer &&
        *e->type.element == *target.element) {
        e->type = target;
        return;
    }
    if (e->type.form == target.form && e->type.element && target.element &&
        e->type.element->fn_interface() && target.element->fn_interface() &&
        e->type.element->fn_interface_transfer() && !target.element->fn_interface_transfer()) {
        const auto& from = *e->type.element;
        const auto& to = *target.element;
        const auto kind_of = [](const Type& t) {
            return t.name.str().substr(0, t.name.str().find('('));
        };
        if (kind_of(from) == kind_of(to) && from.params && to.params &&
            *from.params == *to.params && *from.element == *to.element) {
            e->type = target;
            return;
        }
    }
    if (target.owned_closure() && e->type.form == Type::Owner && !e->type.owned_closure()) {
        owned_closure_coercion(e, target);
        return;
    }
    if (is_owned_interface_type(target) && !target.owned_closure() && e->type.form == Type::Owner &&
        !is_owned_interface_type(e->type)) {
        owned_interface_coercion(e, target);
        return;
    }
    if (target.owned_closure() && e->type.fn_pointer()) {
        fn_interface_coercion(e, target);
        return;
    }
    // R4d d1: `&T` -> `&I` (spec 11 Object safety); `&mut I` -> `&I` stays a mismatch (a
    // receiver call through it is fine).
    if (target.interface_reference() && e->type.reference() && !e->type.interface_reference() &&
        !e->type.slice()) {
        if (target.element->fn_interface()) {
            fn_interface_coercion(e, target);
            return;
        }
        if (is_owned_interface_type(*e->type.element) && !e->type.element->owned_closure()) {
            if (*e->type.element->element != *target.element) {
                reject_mismatch(e, target,
                                "expected " + display(target) + ", found " + display(e->type));
                return;
            }
            if (target.form == Type::MutableReference &&
                e->type.form != Type::MutableReference) {
                fail_nonthrowing(s, "E0102",
                                 "expected " + display(target) + ", found " + display(e->type) +
                                     ": a shared reference cannot give exclusive access",
                                 e->span);
                return;
            }
            auto cast = make_expr();
            cast->kind = Expr::Cast;
            cast->type = target;
            cast->cast_type = target;
            cast->span = e->span;
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        interface_coercion(e, target);
        return;
    }
    // D2.4 (L-DX.1): `&mut T` -> `&T` is a shared reborrow `&*e` at known non-generic
    // targets (including `SliceMut<T>` -> `Slice<T>`). The borrow checker then freezes
    // writes through the mutable reference while the shared one lives (`E0202`).
    // `&mut I` -> `&I` stays a mismatch (R4d d1; receiver calls work through `&mut I`).
    if (e->type.form == Type::MutableReference && target.form == Type::SharedReference &&
        *e->type.element == *target.element && !target.interface_reference()) {
        auto dereference = make_expr();
        dereference->kind = Expr::Dereference;
        dereference->span = e->span;
        dereference->type = *e->type.element;
        dereference->is_place = true;
        dereference->mutable_place = true;
        dereference->args.push_back(std::move(e));
        auto borrow = make_expr();
        borrow->kind = Expr::Borrow;
        borrow->text = "&";
        borrow->span = dereference->span;
        borrow->type = target;
        borrow->args.push_back(std::move(dereference));
        e = std::move(borrow);
        return;
    }
    // P1-5: `&String` / `&mut String` -> `StringView`, `&ArrayList<T>` / `&mut ArrayList<T>`
    // -> `Slice<T>`, and `&mut ArrayList<T>` -> `SliceMut<T>` view coercions.
    if (e->type.reference() && e->type.element) {
        const auto coerce_via_method = [&](const char* method) {
            Expr* raw = e.get();
            const bool was_prechecked = raw->prechecked;
            raw->prechecked = true;
            auto call = make_expr();
            call->kind = Expr::MethodCall;
            call->text = method;
            call->span = e->span;
            call->args.push_back(std::move(e));
            expression(call, target);
            raw->prechecked = was_prechecked;
            if (aborted()) {
                return;
            }
            e = std::move(call);
        };
        if (is_owned_string_type(*e->type.element) && target.string_view()) {
            coerce_via_method("view");
            return;
        }
        if (target.element && target.element->form == Type::Array &&
            target.element->length == Type::unsized && target.element->element) {
            if (const Type* elem = array_list_element(*e->type.element);
                elem && *elem == *target.element->element) {
                if (target.form == Type::SharedReference) {
                    coerce_via_method("as_slice");
                    return;
                }
                if (target.form == Type::MutableReference &&
                    e->type.form == Type::MutableReference) {
                    coerce_via_method("as_mut_slice");
                    return;
                }
            }
        }
    }
    std::string advice;
    if (target.numeric() && e->type.numeric()) {
        advice = "; use an explicit checked 'as' conversion";
    } else if (e->type.form == Type::Optional && target.form != Type::Optional) {
        advice = "; access the optional payload with if let or the null-default operator";
    }
    reject_mismatch(e, target,
                    "expected " + display(target) + ", found " + display(e->type) + advice);
    return;
}
Wide Checker::integer(const Expr& e, const Type& t, bool negative) {
    if (const auto value = IntegerLiteralValue(e, t, negative, &s)) {
        return *value;
    }
    SetThreadBail(BailKind::Stop);
    return Wide{0};
}
// c7 slice 5 (D738): may `e` be checked before its sibling literal, with no expected type?
// Yes when it holds no untyped number literal, or when it is (a member of) a call to a
// generic fn whose result is a projection `T.Output` (its type comes from a conformance,
// never from literal defaulting; `scale(v, 3.0).x != 6.0`).
bool Checker::checkable_first(const E& e) {
    if (!HasUntypedNumber(e)) {
        return true;
    }
    const Expr* base = e.get();
    while ((base->kind == Expr::Member || base->kind == Expr::Dereference ||
            base->kind == Expr::Borrow || base->kind == Expr::Move) &&
           !base->args.empty()) {
        base = base->args[0].get();
    }
    if (base->kind != Expr::Call || scopes.HasLocalRoot(base->text)) {
        return false;
    }
    const auto* f = find_function(base->text, base->span);
    if (aborted() || !f || f->generics.empty()) {
        return false;
    }
    if (projection_parts(f->result)) {
        return true;
    }
    // D740: `T.Output` of an operator bound resolves to T; keep its D738 behavior.
    return f->result.form == Type::Parameter &&
           std::ranges::any_of(f->generics, [&](const GenericParam& p) {
               return p.name == f->result.name &&
                      std::ranges::any_of(p.interfaces, [&](const auto& i) {
                          return OutputIsSelf(program, i.second);
                      });
           });
}
double Checker::floating(const Expr& e, const Type& target) {
    if (const auto value = FloatingLiteralValue(program, e, target, &s)) {
        return *value;
    }
    SetThreadBail(BailKind::Stop);
    return 0.0;
}

}  // namespace Agni

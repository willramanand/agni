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
    if (width == 0 || !value.m_Constant || !field.Integer() ||
        width >= static_cast<uint64_t>(field.Bits())) {
        return;
    }
    const bool is_signed = field.SignedInt();
    const Wide low = is_signed ? -(Wide{1} << (width - 1)) : Wide{0};
    const Wide high = is_signed ? (Wide{1} << (width - 1)) - 1 : (Wide{1} << width) - 1;
    if (*value.m_Constant < low || *value.m_Constant > high) {
        fail_nonthrowing(s, "E0842",
                         "constant " + WideDecimal(*value.m_Constant) + " does not fit bitfield " +
                             field.m_Name + " bits(" + std::to_string(width) + ") (range " +
                             WideDecimal(low) + " to " + WideDecimal(high) + ")",
                         value.m_Span);
        return;
    }
}
// H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
void Checker::refuse_bitfield_borrow(const Expr& place, const std::string& what) {
    if (place.m_BitWidth != 0) {
        fail_nonthrowing(s, "E0833",
                         "cannot take " + what + " of bitfield '" + place.m_Text +
                             "': it has no address of its own; copy the field out (`let v = s." +
                             place.m_Text + ";`)",
                         place.m_Span);
        return;
    }
}
void Checker::refuse_packed_borrow(const Expr& place, const std::string& what) {
    refuse_bitfield_borrow(place, what);
    if (aborted() || place.m_PackedAlign == 0) {
        return;
    }
    const std::string name =
        place.m_Kind == Expr::Kind::Member ? "field '" + place.m_Text + "'" : "place";
    const uint64_t align = natural_alignment(place.m_Type);
    if (aborted()) {
        return;
    }
    fail_nonthrowing(s, "E0833",
                     "cannot borrow packed " + name + " for " + what + ": its type needs alignment " +
                         std::to_string(align) + ", the packed place has " +
                         std::to_string(place.m_PackedAlign) +
                         "; copy the field out (`let v = s.f;`) or use `&raw`",
                     place.m_Span);
}
void Checker::receiver(E& e, const Type& expected) {
    if (expected.m_Form == Type::Form::Owner) {
        coerce(e, expected);
        return;
    }
    if (IsOwnedInterfaceType(e->m_Type) && expected.InterfaceReference() &&
        *e->m_Type.m_Element == *expected.m_Element) {
        if (expected.m_Form == Type::Form::MutableReference && e->m_IsPlace && !e->m_MutablePlace &&
            !mutable_index(*e)) {
            if (aborted()) {
                return;
            }
            fail_nonthrowing(s, "E0104", "exclusive receiver borrow requires a mutable place",
                             e->m_Span);
            return;
        }
        if (aborted()) {
            return;
        }
        if (!e->m_IsPlace) {
            auto temporary = make_expr();
            temporary->m_Kind = Expr::Kind::Temporary;
            temporary->m_Span = e->m_Span;
            temporary->m_Type = e->m_Type;
            temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
            if (aborted() || temporary->m_Symbol < 0) {
                return;
            }
            temporary->m_IsPlace = temporary->m_MutablePlace = true;
            temporary->m_Args.push_back(std::move(e));
            e = std::move(temporary);
        }
        auto borrow = make_expr();
        borrow->m_Kind = Expr::Kind::Borrow;
        borrow->m_Autoref = true;
        borrow->m_Text = expected.m_Form == Type::Form::MutableReference ? "&mut" : "&";
        borrow->m_Span = e->m_Span;
        borrow->m_Type = Type::Compose(expected.m_Form, e->m_Type);
        borrow->m_Args.push_back(std::move(e));
        e = std::move(borrow);
        coerce(e, expected);
        return;
    }
    if (e->m_Type.m_Form == Type::Form::Owner) {
        dereference(e);
        if (aborted()) {
            return;
        }
    }
    if (!expected.Reference()) {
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
    if (e->m_Type == expected) {
        return;
    }
    if (e->m_Type.Reference()) {
        if (expected.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference) {
            fail_nonthrowing(s, "E0102", "a shared receiver cannot provide exclusive access",
                             e->m_Span);
            return;
        }
        dereference(e);
        if (aborted()) {
            return;
        }
    }
    // R5c.1: a sized array receiver of a sealed view method auto-views (`xs.reverse()` is
    // `(&mut xs).reverse()`): borrow the array, then coerce the borrow to the view.
    const auto& want = *expected.m_Element;
    const bool auto_view = want.m_Form == Type::Form::Array && want.m_Length == Type::k_Unsized &&
                           e->m_Type.m_Form == Type::Form::Array && e->m_Type.m_Length != Type::k_Unsized &&
                           *e->m_Type.m_Element == *want.m_Element;
    if (e->m_Type != want && !auto_view) {
        fail_nonthrowing(s, "E0102", "receiver type does not match its method", e->m_Span);
        return;
    }
    if (!e->m_IsPlace) {
        auto temporary = make_expr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Span;
        temporary->m_Type = e->m_Type;
        temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
        if (aborted() || temporary->m_Symbol < 0) {
            return;
        }
        temporary->m_IsPlace = temporary->m_MutablePlace = true;
        temporary->m_Args.push_back(std::move(e));
        e = std::move(temporary);
    }
    if (expected.m_Form == Type::Form::MutableReference && !e->m_MutablePlace && !mutable_index(*e)) {
        if (aborted()) {
            return;
        }
        fail_nonthrowing(s, "E0104", "exclusive receiver borrow requires a mutable place",
                         e->m_Span);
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
    borrow->m_Kind = Expr::Kind::Borrow;
    borrow->m_Autoref = true;
    borrow->m_Type = auto_view ? Type::Compose(expected.m_Form, e->m_Type) : expected;
    borrow->m_Span = e->m_Span;
    borrow->m_Text = expected.m_Form == Type::Form::MutableReference ? "&mut" : "&";
    borrow->m_Args.push_back(std::move(e));
    e = std::move(borrow);
    if (auto_view) {
        expression(e, expected);
    }
}
// SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
// binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
void Checker::refuse_builtin_reference(const Function& f, Span span) {
    if (f.m_Builtin) {
        fail_nonthrowing(s, "E0102",
                         "'" + f.m_Name +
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
            if (!symbol || symbol->m_Kind != Unit::ImportedSymbol::Kind::Function) {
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
    for (const auto& f : target->m_Functions) {
        if (f.m_Name == member) {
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
    if (e->m_InstanceCall) {
        for (const auto& argument : e->m_InstanceCall->m_Args) {
            bound.emplace_back(argument);
        }
    }
    bound.resize(f.m_Generics.size());
    return function_pointer_of(f, e->m_Span, &bound);
}
// The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet);
// `bound` = a generic fn's instance args (D-C369).
Type Checker::function_pointer_of(const Function& f, Span span, const Bindings* bound) {
    target_feature_use(f, span, "the address of");
    if (aborted()) {
        return Type{};
    }
    if (!f.m_Generics.empty() && !bound) {
        fail_nonthrowing(s, "E0901",
                         "a generic function cannot become a function pointer yet; wrap one instance "
                         "in a non-generic fn",
                         span);
        return Type{};
    }
    // R6a.7: an `extern C fn` is unsafe to call, but its address is a plain value (calls
    // through any `extern C fn(..)` pointer need `unsafe`, D-C239). A body-form
    // `extern <abi> unsafe fn` (H6.1) is the same: its pointer type is an `extern` one.
    if ((f.m_UnsafeFunction && f.m_CAbi != Function::CAbi::Extern &&
         f.m_CAbi != Function::CAbi::Local) ||
        f.m_DynInterface || f.m_BoundInterface || !f.m_DestructorTarget.empty() || f.m_Test ||
        f.m_Bench) {
        fail_nonthrowing(s, "E0901", "function '" + f.m_Name + "' cannot become a function pointer",
                         span);
        return Type{};
    }
    if (std::ranges::find(f.m_ReplacesParameters, true) != f.m_ReplacesParameters.end()) {
        fail_nonthrowing(s, "E0901",
                         "a function with replaced parameters cannot become a function pointer yet",
                         span);
        return Type{};
    }
    // R4-5 (D1025): a container store's callee keeps loans only because every caller places
    // them (store_call); a call through a pointer carries no store plan, so the pointer
    // would store a loan nobody tracks.
    if (f.m_StoreInto && std::ranges::any_of(*f.m_StoreInto, [](const StoreInto& entry) {
            return entry.m_Whole;
        })) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::pointer_store, span,
            "function '" + f.m_Name +
                "' may store a borrowed argument into a parameter, which a function "
                "pointer cannot track yet; call it directly",
            "take-function-pointer",
            "Use a direct call so the checker can track where borrowed arguments are stored.");
        const auto* owner = FindDeclarationOwner(program, f);
        const auto at = diagnostic_rules::signature(f);
        if (owner && owner->m_Source && at.m_Start < at.m_End &&
            at.m_End <= owner->m_Source->m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back({"contract", owner->m_Source->Locate(at),
                                                "this function may store a borrowed argument"});
        }
        record_stop(s, std::move(diagnostic));
        return Type{};
    }
    Type returned = f.m_Result;
    if (bound) {
        if (f.m_AsyncFunction) {
            std::vector<Type> iargs;
            iargs.reserve(bound->size());
            for (const auto& b : *bound) {
                iargs.push_back(b.value_or(Type{}));
            }
            returned = InstantiateAsyncOperation(program, unit, s, f, iargs, span);
        } else {
            returned = substitute(f, f.m_Result, *bound);
        }
    } else if (f.m_AsyncFunction) {
        returned = EnsureAsyncOperation(program, unit, s, f);
    }
    if (aborted()) {
        return Type{};
    }
    if (returned.ContainsBorrow() || f.m_BorrowSource) {
        fail_nonthrowing(s, "E0901", "a function pointer returning a borrow is not implemented",
                         span);
        return Type{};
    }
    std::vector<Type> params;
    params.reserve(f.m_Parameters.size());
    for (const auto& p : f.m_Parameters) {
        params.push_back(bound ? substitute(f, p.m_Type, *bound) : p.m_Type);
        if (aborted()) {
            return Type{};
        }
    }
    // R6a.7: a C-convention fn is an `extern C fn(A): R` (a native `fn(A): R` call would
    // use the Agni signature lowering: sret / aggregates differ).
    return Type::FunctionPointer(std::move(params), returned, f.m_CAbi != Function::CAbi::None,
                                  f.m_CVariadic, f.m_Abi);
}
// A Fn-family bound erases the closure's 'from' clause. The generic body must
// hold every possible input until the result dies. Slot zero is the callee,
// including when an instance will call through a borrowed closure.
void Checker::check_closure_bound_call(E& e, const Type& sig, bool lending) {
    for (size_t i = 0; i < sig.m_Params->size(); ++i) {
        expression(e->m_Args[i + 1], (*sig.m_Params)[i]);
        if (aborted()) {
            return;
        }
    }
    e->m_Type = *sig.m_Element;
    e->m_LinkName = std::string(k_ClosureBoundCall);
    e->m_DynSlot = Expr::k_FnPointerSlot;
    // Even a void call can store one input into another. Do not infer
    // store_result here: a concrete closure could return a reference into
    // the destination itself, not just the loans carried by its value.
    e->m_StoreInto = BuildStorePlan(program, *current_function, &sig);
    if (!e->m_Type.ContainsBorrow()) {
        return;
    }
    e->m_MovesOpaqueInputs =
        e->m_Type.BorrowParameter() && !e->m_Type.Copyable() && !sig.m_Params->empty() &&
        std::all_of(e->m_Args.begin() + 1, e->m_Args.end(), [&](const auto& arg) {
            return arg->m_Kind == Expr::Kind::Move && arg->m_Type == e->m_Type;
        });
    bool exclusive = false;
    std::vector<size_t> more;
    if (lending && !e->m_Args.empty() && e->m_Args[0]->m_Type.ContainsBorrow()) {
        exclusive = e->m_Args[0]->m_Type.ContainsMutableBorrow();
        e->m_BorrowSource = 0;
    }
    for (size_t i = 0; i < sig.m_Params->size(); ++i) {
        if ((*sig.m_Params)[i].ContainsBorrow()) {
            exclusive = exclusive || (*sig.m_Params)[i].ContainsMutableBorrow();
            if (e->m_BorrowSource) {
                more.push_back(i + 1);
            } else {
                e->m_BorrowSource = i + 1;
            }
        }
    }
    if (!more.empty()) {
        e->m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
    }
    if (!e->m_BorrowSource && !StaticTextResult(e->m_Type)) {
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::borrow_missing_input, e->m_Span,
                           "a returned borrow requires a borrowed input", "call",
                           "Return an owned value or borrow from an input that lives long enough."));
        return;
    }
    if (e->m_Type.ContainsMutableBorrow() && !exclusive) {
        std::string place;
        Span contract_span{};
        if (e->m_BorrowSource && *e->m_BorrowSource < e->m_Args.size() &&
            e->m_Args[*e->m_BorrowSource]) {
            const auto& bs_arg = *e->m_Args[*e->m_BorrowSource];
            if (bs_arg.m_Kind == Expr::Kind::Name) {
                place = bs_arg.m_Text;
            }
            contract_span = bs_arg.m_Span;
        }
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::borrow_exclusive_input, e->m_Span,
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
    if (e->m_Kind != Expr::Kind::Call) {
        return false;
    }
    if (!e->m_Text.empty()) {
        if (e->m_Text.find('.') != std::string::npos || !scopes.HasLocalRoot(e->m_Text)) {
            return false;
        }
        auto callee = make_expr();
        callee->m_Kind = Expr::Kind::Name;
        callee->m_Text = e->m_Text;
        callee->m_Span = {e->m_Span.m_Start, e->m_Span.m_Start + e->m_Text.size()};
        e->m_Args.insert(e->m_Args.begin(), std::move(callee));
        e->m_Text.clear();
    }
    if (!callee_checked) {
        expression(e->m_Args[0]);
        if (aborted()) {
            return false;
        }
    }
    // L1442: `h(x)` on `h: &own Fn(..)` / `&mut own FnMut(..)` calls `(*h)(x)`.
    // R4-5 slice 3b (finding 4): `r(x)` on `r: &mut C` / `&C` of a closure type C (an
    // `arena.create(fn ..)` result) calls `(*r)(x)`: the closure-value call below.
    const auto closure_referent = [&](const Type& held) {
        if ((!held.Reference() && held.m_Form != Type::Form::Owner) || !held.m_Element ||
            held.m_Element->m_Form != Type::Form::Named || held.m_Element->FnPointer()) {
            return false;
        }
        const auto found = program.m_Structures->find(held.m_Element->m_Name.Str());
        return found != program.m_Structures->end() && found->second->m_Closure;
    };
    const auto unwrap_callable_refs = [&]() {
        for (;;) {
            const Type& held = e->m_Args[0]->m_Type;
            if (!(held.Reference() || held.m_Form == Type::Form::Owner) || !held.m_Element) {
                break;
            }
            if (held.InterfaceReference() && held.m_Element->FnInterface()) {
                break;
            }
            if (held.Reference() && fn_bounded(*held.m_Element)) {
                break;
            }
            const Type& elem = *held.m_Element;
            const bool should_deref =
                elem.FnPointer() || elem.OwnedClosure() || closure_referent(held) ||
                elem.Reference() || elem.m_Form == Type::Form::Owner ||
                (elem.InterfaceReference() && elem.m_Element && elem.m_Element->FnInterface()) ||
                fn_bounded(elem) != nullptr;
            if (!should_deref) {
                break;
            }
            auto dereference = make_expr();
            dereference->m_Kind = Expr::Kind::Dereference;
            dereference->m_Span = e->m_Args[0]->m_Span;
            dereference->m_Type = elem;
            dereference->m_IsPlace = true;
            dereference->m_MutablePlace =
                (held.m_Form == Type::Form::MutableReference && !through_shared(*e->m_Args[0])) ||
                (held.m_Form == Type::Form::Owner && e->m_Args[0]->m_MutablePlace);
            dereference->m_Args.push_back(std::move(e->m_Args[0]));
            e->m_Args[0] = std::move(dereference);
        }
    };
    const auto is_callable_now = [&](const Type& p) {
        if (fn_bounded(p) || p.OwnedClosure() || p.FnPointer() ||
            (p.InterfaceReference() && p.m_Element->FnInterface())) {
            return true;
        }
        if (!p.FnPointer() && p.m_Form == Type::Form::Named) {
            if (const auto f = program.m_Structures->find(p.m_Name.Str());
                f != program.m_Structures->end() && f->second->m_Closure) {
                return true;
            }
        }
        return false;
    };
    unwrap_callable_refs();
    for (size_t deref_steps = 0;
         !is_callable_now(e->m_Args[0]->m_Type) && deref_steps < max_deref_steps; ++deref_steps) {
        if (!try_deref_step(e->m_Args[0], e->m_Span)) {
            if (aborted()) {
                return false;
            }
            break;
        }
        unwrap_callable_refs();
    }
    const Type pointer = e->m_Args[0]->m_Type;
    // R4d d3 slice 2 (D747): `f(a)` on `f: F` with `F: Fn(A): R` passes `&f` (`&mut f`
    // for FnMut) as the callee; each instance turns it into a direct call of the closure
    // type's fn (or a call through a `fn(A): R` argument), see Instantiator::clone.
    if (const auto* bound = fn_bounded(pointer)) {
        if (e->m_Args[0]->m_Kind != Expr::Kind::Name && !e->m_Args[0]->m_IsPlace) {
            fail_nonthrowing(s, "E0901",
                             "calling a closure parameter needs its name (`f(x)`); bind it first",
                             e->m_Args[0]->m_Span);
            return false;
        }
        const auto& sig = *bound->m_FnSignature;
        if (e->m_Args[0]->m_Kind != Expr::Kind::Name) {
            // d4 slice 4 (D756): a captured `f` (`$env.f` / `*$env.f` inside a closure):
            // wrap the checked place as the Name path's Borrow / Move comes out.
            auto view = make_expr();
            view->m_Span = e->m_Args[0]->m_Span;
            if (bound->m_FnBoundOnce) {
                view->m_Kind = Expr::Kind::Move;
                view->m_Text = "move";
                view->m_Type = pointer;
                record_partial_move(*e->m_Args[0]);
                if (aborted()) {
                    return false;
                }
            } else {
                view->m_Kind = Expr::Kind::Borrow;
                view->m_Text = bound->m_FnBoundMutable ? "&mut" : "&";
                if (bound->m_FnBoundMutable && !e->m_Args[0]->m_MutablePlace) {
                    fail_nonthrowing(s, "E0104", "an exclusive borrow requires a mutable place",
                                     view->m_Span);
                    return false;
                }
                view->m_Type = Type::Compose(bound->m_FnBoundMutable ? Type::Form::MutableReference
                                                                   : Type::Form::SharedReference,
                                           pointer);
            }
            view->m_Args.push_back(std::move(e->m_Args[0]));
            e->m_Args[0] = std::move(view);
        }
        if (!sig.m_Params->empty() &&
            program.IsLangItem(LangItem::Caller, sig.m_Params->back()) &&
            e->m_Args.size() == sig.m_Params->size()) {
            e->m_Args.push_back(make_caller(e->m_Span, sig.m_Params->back()));
        }
        if (e->m_Args.size() - 1 != sig.m_Params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for closure '" + e->m_Args[0]->m_Text +
                                 "': expected " + std::to_string(sig.m_Params->size()) +
                                 ", found " + std::to_string(e->m_Args.size() - 1),
                             e->m_Span);
            return false;
        }
        if (e->m_Args[0]->m_Kind == Expr::Kind::Name) {
            auto name = make_expr();
            name->m_Kind = Expr::Kind::Name;
            name->m_Text = e->m_Args[0]->m_Text;
            name->m_Span = e->m_Args[0]->m_Span;
            auto borrow = make_expr();
            // d4 slice 2 (D752): an FnOnce-bounded `f` is passed by value (`move f`).
            borrow->m_Kind = bound->m_FnBoundOnce ? Expr::Kind::Move : Expr::Kind::Borrow;
            borrow->m_Text = bound->m_FnBoundOnce      ? "move"
                           : bound->m_FnBoundMutable ? "&mut"
                                                     : "&";
            borrow->m_Span = e->m_Args[0]->m_Span;
            borrow->m_Args.push_back(std::move(name));
            e->m_Args[0] = std::move(borrow);
            expression(e->m_Args[0]);
            if (aborted()) {
                return false;
            }
        }
        check_closure_bound_call(e, sig, bound->m_FnBoundLending);
        return !aborted();
    }
    // R4d d3: calling a closure value calls its fn with `&v` (Fn) / `&mut v` (FnMut).
    if (auto found = program.m_Structures->find(pointer.m_Name.Str());
        !pointer.FnPointer() && pointer.m_Form == Type::Form::Named &&
        found != program.m_Structures->end() && found->second->m_Closure) {
        auto borrow = make_expr();
        // d4 (D751): an FnOnce closure is passed by value: the call consumes it.
        borrow->m_Kind = found->second->m_ClosureOnce ? Expr::Kind::Move : Expr::Kind::Borrow;
        borrow->m_Text = found->second->m_ClosureOnce      ? "move"
                       : found->second->m_ClosureMutable ? "&mut"
                                                        : "&";
        borrow->m_Span = e->m_Args[0]->m_Span;
        borrow->m_Args.push_back(std::move(e->m_Args[0]));
        e->m_Args[0] = std::move(borrow);
        e->m_Text = found->second->m_Closure->m_Name;
        // d3 slice 7 (D755): a generic closure fn takes the env instance's args explicitly
        // (a parameter used by no capture or param could not be inferred).
        if (found->second->m_InstanceOf && !found->second->m_Closure->m_Generics.empty()) {
            auto args = std::make_shared<TypeArguments>();
            for (const auto& a : found->second->m_InstanceArgs) {
                args->push_back(
                    {a.m_Form == Type::Form::Parameter ? Type{a.m_Name.Str()} : a, nullptr, e->m_Span});
            }
            e->m_TypeArgs = std::move(args);
            e->m_TypeArgsOnType = false;
        }
        return false;
    }
    // R4d d3 slice 3 (D748): `f(a)` on `f: &F` / `&mut F` (F Fn-bounded) passes `f` itself
    // as the env reference (FnMut needs `&mut F`); instances lower it like the by-value
    // bound call (Instantiator::closure_call).
    if (const auto* bound =
            pointer.Reference() && pointer.m_Element ? fn_bounded(*pointer.m_Element) : nullptr) {
        if (bound->m_FnBoundOnce) {
            fail_nonthrowing(s, "E0423",
                             "closure '" + display(*pointer.m_Element) +
                                 "' is FnOnce: a call consumes it, so call it by value (`f: " +
                                 display(*pointer.m_Element) + "`), not through a reference",
                             e->m_Args[0]->m_Span);
            return false;
        }
        if (bound->m_FnBoundMutable && pointer.m_Form != Type::Form::MutableReference) {
            fail_nonthrowing(s, "E0423",
                             "closure '" + display(*pointer.m_Element) +
                                 "' is FnMut: call it through `&mut " +
                                 display(*pointer.m_Element) + "`",
                             e->m_Args[0]->m_Span);
            return false;
        }
        if (pointer.m_Form == Type::Form::MutableReference && e->m_Args[0]->m_Kind != Expr::Kind::Name &&
            e->m_Args[0]->m_IsPlace) {
            // d4 slice 4 (D756): a captured `f: &mut F` (`$env.f`) reborrows as
            // `&mut *$env.f`, so the env keeps it for the next call.
            auto dereference = make_expr();
            dereference->m_Kind = Expr::Kind::Dereference;
            dereference->m_Span = e->m_Args[0]->m_Span;
            dereference->m_Type = *pointer.m_Element;
            dereference->m_IsPlace = true;
            dereference->m_MutablePlace = true;
            dereference->m_Args.push_back(std::move(e->m_Args[0]));
            auto borrow = make_expr();
            borrow->m_Kind = Expr::Kind::Borrow;
            borrow->m_Text = "&mut";
            borrow->m_Span = dereference->m_Span;
            borrow->m_Type = pointer;
            borrow->m_Args.push_back(std::move(dereference));
            e->m_Args[0] = std::move(borrow);
        }
        const auto& sig = *bound->m_FnSignature;
        if (e->m_Args.size() - 1 != sig.m_Params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for closure call: expected " +
                                 std::to_string(sig.m_Params->size()) + ", found " +
                                 std::to_string(e->m_Args.size() - 1),
                             e->m_Span);
            return false;
        }
        check_closure_bound_call(e, sig, bound->m_FnBoundLending);
        return !aborted();
    }
    // R4d d4 slice 3 (D753): `f(a)` on `f: own Fn(..)` / `own FnMut(..)` calls through a
    // borrowed view of the fat owner (`&f` / `&mut f` cast to `&Fn` / `&mut FnMut`, same
    // {env, vtable}); `own FnOnce(..)` passes `move f` and the call frees the env after.
    if (pointer.OwnedClosure()) {
        const Type& sig = *pointer.m_Element;
        if (!e->m_Args[0]->m_IsPlace) {
            fail_nonthrowing(s, "E0901",
                             "calling an `own " + display(sig) +
                                 "` needs a place (`f(x)`); bind it "
                                 "first",
                             e->m_Args[0]->m_Span);
            return false;
        }
        // The callee place is checked already: wrap it as the checker's own Borrow / Move
        // nodes would come out (a closure's `$env.f` capture included).
        auto view = make_expr();
        view->m_Span = e->m_Args[0]->m_Span;
        if (sig.FnInterfaceOnce()) {
            view->m_Kind = Expr::Kind::Move;
            view->m_Text = "move";
            view->m_Type = pointer;
            record_partial_move(*e->m_Args[0]);
            if (aborted()) {
                return false;
            }
        } else {
            view->m_Kind = Expr::Kind::Borrow;
            view->m_Text = sig.FnInterfaceMutable() ? "&mut" : "&";
            if (sig.FnInterfaceMutable() && !e->m_Args[0]->m_MutablePlace) {
                fail_nonthrowing(s, "E0104", "an exclusive borrow requires a mutable place",
                                 view->m_Span);
                return false;
            }
            view->m_Type = Type::Compose(sig.FnInterfaceMutable() ? Type::Form::MutableReference
                                                                  : Type::Form::SharedReference,
                                       pointer);
        }
        view->m_Args.push_back(std::move(e->m_Args[0]));
        if (!sig.FnInterfaceOnce()) {
            auto cast = make_expr();
            cast->m_Kind = Expr::Kind::Cast;
            cast->m_Type = Type::Compose(sig.FnInterfaceMutable() ? Type::Form::MutableReference
                                                                  : Type::Form::SharedReference,
                                       sig);
            cast->m_CastType = cast->m_Type;
            cast->m_Span = view->m_Span;
            cast->m_Args.push_back(std::move(view));
            view = std::move(cast);
        }
        e->m_Args[0] = std::move(view);
        if (!sig.m_Params->empty() &&
            program.IsLangItem(LangItem::Caller, sig.m_Params->back()) &&
            e->m_Args.size() == sig.m_Params->size()) {
            e->m_Args.push_back(make_caller(e->m_Span, sig.m_Params->back()));
        }
        if (e->m_Args.size() - 1 != sig.m_Params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for a call through " + display(pointer) +
                                 ": expected " + std::to_string(sig.m_Params->size()) + ", found " +
                                 std::to_string(e->m_Args.size() - 1),
                             e->m_Span);
            return false;
        }
        for (size_t i = 0; i < sig.m_Params->size(); ++i) {
            expression(e->m_Args[i + 1], (*sig.m_Params)[i]);
            if (aborted()) {
                return false;
            }
        }
        e->m_Type = *sig.m_Element;
        e->m_LinkName.Clear();
        e->m_DynInterface = nullptr;
        e->m_DynSlot = 0;
        return true;
    }
    // R4d d3 slice 3 (D748): `f(a)` on `f: &Fn(A): R` / `&mut FnMut(A): R` calls vtable
    // slot 0 with the env pointer (Backend::dynamic_call, like a d1 `&I` method).
    if (pointer.InterfaceReference() && pointer.m_Element->FnInterface()) {
        const Type& sig = *pointer.m_Element;
        if ((sig.FnInterfaceMutable() || sig.FnInterfaceOnce()) &&
            pointer.m_Form != Type::Form::MutableReference) {
            fail_nonthrowing(s, "E0423",
                             "a " + display(sig) +
                                 (sig.FnInterfaceOnce()
                                      ? " closure can be called only once: call it through `&mut "
                                      : " closure mutates its captures: call it through `&mut ") +
                                 display(sig) + "`",
                             e->m_Args[0]->m_Span);
            return false;
        }
        if (sig.FnInterfaceOnce() && e->m_Args[0]->m_IsPlace && e->m_Args[0]->m_Kind != Expr::Kind::Move) {
            auto view = make_expr();
            view->m_Kind = Expr::Kind::Move;
            view->m_Text = "move";
            view->m_Type = pointer;
            view->m_Span = e->m_Args[0]->m_Span;
            record_partial_move(*e->m_Args[0]);
            if (aborted()) {
                return false;
            }
            view->m_Args.push_back(std::move(e->m_Args[0]));
            e->m_Args[0] = std::move(view);
        }
        if (!sig.m_Params->empty() &&
            program.IsLangItem(LangItem::Caller, sig.m_Params->back()) &&
            e->m_Args.size() == sig.m_Params->size()) {
            e->m_Args.push_back(make_caller(e->m_Span, sig.m_Params->back()));
        }
        if (e->m_Args.size() - 1 != sig.m_Params->size()) {
            fail_nonthrowing(s, "E0102",
                             "wrong argument count for a call through " + display(pointer) +
                                 ": expected " + std::to_string(sig.m_Params->size()) + ", found " +
                                 std::to_string(e->m_Args.size() - 1),
                             e->m_Span);
            return false;
        }
        for (size_t i = 0; i < sig.m_Params->size(); ++i) {
            expression(e->m_Args[i + 1], (*sig.m_Params)[i]);
            if (aborted()) {
                return false;
            }
        }
        e->m_Type = *sig.m_Element;
        e->m_LinkName.Clear();
        e->m_DynInterface = nullptr;
        e->m_DynSlot = 0;
        return true;
    }
    if (!pointer.FnPointer()) {
        fail_nonthrowing(s, "E0102",
                         e->m_Args[0]->m_Kind == Expr::Kind::Name
                             ? "binding '" + e->m_Args[0]->m_Text + "' is not callable"
                             : "a value of type " + display(pointer) +
                                   " is not callable (only fn pointers are)",
                         e->m_Args[0]->m_Span);
        return false;
    }
    if (e->m_TypeArgs) {
        fail_nonthrowing(s, "E0102",
                         "a call through a function pointer takes no type arguments", e->m_Span);
        return false;
    }
    if (pointer.CFnPointer() && unsafe_depth == 0) {
        record_stop(
            s, diagnostic_rules::error(
                   s, diagnostic_rules::missing_unsafe, e->m_Span,
                   "a call through C function pointer " + display(pointer) +
                       " requires an `unsafe { }` block (the caller upholds its contract)",
                   "unsafe-operation",
                   "Verify the operation's safety requirements before introducing an unsafe block."));
        return false;
    }
    const auto& params = *pointer.m_Params;
    const bool variadic = pointer.CVariadic();
    if (!variadic && !params.empty() && program.IsLangItem(LangItem::Caller, params.back()) &&
        e->m_Args.size() == params.size()) {
        e->m_Args.push_back(make_caller(e->m_Span, params.back()));
    }
    if (variadic ? e->m_Args.size() - 1 < params.size() : e->m_Args.size() - 1 != params.size()) {
        fail_nonthrowing(s, "E0102",
                         "wrong argument count for a call through " + display(pointer) +
                             ": expected " + (variadic ? "at least " : "") +
                             std::to_string(params.size()) + ", found " +
                             std::to_string(e->m_Args.size() - 1),
                         e->m_Span);
        return false;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        expression(e->m_Args[i + 1], params[i]);
        if (aborted()) {
            return false;
        }
    }
    for (size_t i = params.size() + 1; i < e->m_Args.size(); ++i) {
        variadic_argument(e->m_Args[i]); // H9.1a (D-C78)
        if (aborted()) {
            return false;
        }
    }
    e->m_Type = *pointer.m_Element;
    e->m_LinkName.Clear();
    e->m_DynSlot = Expr::k_FnPointerSlot;
    return true;
}
// H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
// C default-promoted type; Agni never promotes implicitly (E0870 names the explicit fix).
void Checker::variadic_argument(E& arg) {
    if (arg->m_Kind == Expr::Kind::Null) {
        fail_nonthrowing(
            s, "E0870",
            "untyped `null` cannot be a C variadic argument (its type is unknown); pass a "
            "typed null such as `let none: void*? = null;`",
            arg->m_Span);
        return;
    }
    const bool literal = arg->m_Kind == Expr::Kind::Integer && arg->m_Literal == Expr::Literal::Number;
    if (literal) {
        // An integer literal types to `c_int` there; a larger one needs its C type.
        expression(arg, Type{"u64"});
        if (aborted()) {
            return;
        }
        if (arg->m_Constant && *arg->m_Constant > Maximum(Type{"i32"})) {
            fail_nonthrowing(s, "E0870",
                             "integer literal does not fit `c_int` in a C variadic slot; give it a C "
                             "type first: `let v: c_longlong = " +
                                 arg->m_Text + ";` (or the C type the format expects)",
                             arg->m_Span);
            return;
        }
        arg->m_Type = Type{"i32"};
        return;
    }
    expression(arg);
    if (aborted()) {
        return;
    }
    const Type& t = arg->m_Type;
    std::string fix;
    if (t.m_Form == Type::Form::Named && t.m_Name == "f32") {
        fix = "`as f64` (C promotes float to double)";
    } else if (t.m_Form == Type::Form::Named && (t.m_Name == "bool" || t.Character())) {
        fix = "`as c_int`";
    } else if (t.m_Form == Type::Form::Named && t.Integer() && t.Bits() < 32) {
        fix = "`as c_int` (C promotes 8 / 16-bit integers to int)";
    } else if ((t.m_Form == Type::Form::Named &&
                ((t.Integer() && t.Bits() <= 64) || t.m_Name == "f64")) ||
               t.Pointer() || t.CFnPointer() || t.NullNiche()) {
        // c_int / c_uint and every wider C integer, double, raw / nullable pointers,
        // `extern C fn` pointers: these cross `...` as written.
        return;
    } else if (const auto* d = DistinctStructure(program, t)) {
        fix = d->m_CEnum ? "`.repr() as c_int` (a c enum crosses as its representation)"
                        : "`.repr()` (a distinct crosses as its representation)";
    } else if (t.StringView() || t.CString() || t.Slice() || t.Reference()) {
        fix = "a raw pointer (`.c_str()` / `.ptr()` / `&raw x`; no automatic pointer)";
    } else {
        fix = "a C scalar or raw pointer (aggregates and Agni-only types do not cross `...`)";
    }
    fail_nonthrowing(
        s, "E0870",
        "argument of type '" + display(t) + "' cannot be passed to a C variadic; use " + fix,
        arg->m_Span);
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
                while (b.type.Reference() || b.type.m_Form == Type::Form::Owner) {
                    b.type = *b.type.m_Element;
                }
                auto f = field(b.type, name.substr(begin, dot - begin), span).first;
                if (aborted() || !f) {
                    return {};
                }
                if (const auto info = FindDeprecation(f->m_Annotations)) {
                    std::string label = f->m_Name;
                    if (auto st = program.m_Structures->find(b.type.m_Name);
                        st != program.m_Structures->end() && !st->second->m_Tuple) {
                        const auto& base =
                            st->second->m_InstanceOf ? *st->second->m_InstanceOf : *st->second;
                        label = base.m_Name + "." + f->m_Name;
                    }
                    EmitDeprecationWarning(program, unit, s, span, label, *info, f);
                }
                b.type = f->m_Type;
                b.constant.Reset();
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
            if (target != &module && !c.m_PublicSymbol) {
                record_stop(s, diagnostic_rules::with_subject(
                                   s, "E0111",
                                   "constant '" + name + "' is private to module " + target->m_Name,
                                   span, PrivateDeclaration{target->m_Name, c.m_Name, c.m_Span}));
                return {};
            }
            RequireVisibleMember(program, unit, *target, member, name, span);
            if (aborted()) {
                return {};
            }
            if (c.m_Poisoned) {
                record_poisoned();
                return {};
            }
            WarnConstantDeprecated(program, unit, s, FindUnitByModule(program, target->m_Name), c, span);
            Binding b{c.m_Type,     c.m_Symbol, false, c.m_Expr->m_Constant, c.m_Expr->m_FloatingConstant,
                      c.m_LinkName};
            b.view = StaticViewLiteral(c) ? &c : nullptr;
            b.composite = CompositeConstant(c) ? &c : nullptr;
            return b;
        }
        for (const auto& g : target->m_Globals) {
            if (!g.m_IsStatic || g.m_Name != member) {
                continue;
            }
            // H4.3: another module's static (`m::TICKS`).
            if (target != &module && !g.m_PublicSymbol) {
                fail_nonthrowing(s, "E0111",
                                 "static '" + name + "' is private to module " + target->m_Name,
                                 span);
                return {};
            }
            RequireVisibleMember(program, unit, *target, member, name, span);
            if (aborted()) {
                return {};
            }
            if (g.m_Poisoned) {
                record_poisoned();
                return {};
            }
            WarnGlobalDeprecated(program, unit, s, g, span);
            return {g.m_Type, -1, false, {}, {}, g.m_LinkName};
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
        symbol && symbol->m_Kind == Unit::ImportedSymbol::Kind::Constant) {
        const auto& constants = program.m_Units[symbol->m_Unit]->m_Module.m_Constants;
        for (const auto& constant : constants) {
            if (constant.m_Name == symbol->m_Name) {
                if (constant.m_Poisoned) {
                    record_poisoned();
                    return {};
                }
                WarnConstantDeprecated(program, unit, s, program.m_Units[symbol->m_Unit].get(), constant, span);
                Binding b{constant.m_Type,
                          constant.m_Symbol,
                          false,
                          constant.m_Expr->m_Constant,
                          constant.m_Expr->m_FloatingConstant,
                          constant.m_LinkName};
                b.view = StaticViewLiteral(constant) ? &constant : nullptr;
                b.composite = CompositeConstant(constant) ? &constant : nullptr;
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
    if (current_function && current_function->m_Closure) {
        const auto root = name.substr(0, name.find('.'));
        if (std::ranges::find(current_function->m_ClosureOuter, root) ==
            current_function->m_ClosureOuter.end()) {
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
    return f.m_Closure && !f.m_Generics.empty() && current_function &&
           !current_function->m_Generics.empty();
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
    if (aborted() || !f || !f->m_Closure) {
        return nullptr;
    }
    if (!f->m_ClosureScanned) {
        std::vector<std::string> rebound;
        f->m_ClosureScanned = true; // before the scan: a nested literal never loops back
        ScanClosure(*f, rebound,
                     [&](const std::string& inner) { return capturing_closure(inner, span); });
        if (aborted()) {
            return nullptr;
        }
        for (const auto& c : f->m_ClosureCaptures) {
            if (std::ranges::find(rebound, c.m_Name) != rebound.end()) {
                fail_nonthrowing(s, "E0901",
                                 "closure rebinds captured name '" + c.m_Name +
                                     "' in its body; rename the inner binding",
                                 f->m_Span);
                return nullptr;
            }
        }
    }
    return f->m_ClosureCaptures.empty() ? nullptr : f;
}
void Checker::infer_closure(Function& f, ExpectedType output, bool force_body) {
    if (f.m_Closure && active_body_ctx && active_body_ctx->speculative) {
        DeferNonInstanceTask();
        return;
    }
    if ((!ClosureNeedsInference(f) && !force_body) ||
        !checked_closures.insert(f.m_Name).second) {
        return;
    }
    // An outer T can occur solely in the expected result, as in
    // `let f: fn(): T? = fn() => null;`. Its pointer still needs substitution.
    if (output && current_function && f.m_Generics.empty() && NeedsSubstitution(*output)) {
        f.m_Generics = current_function->m_Generics;
    }
    const ClosureScope scope(*this);
    if (!f.m_InferClosureResult) {
        // `{ ... }` block closure with omitted `: R` or omitted parameter types:
        // fill omitted result from immediate context if concrete, else default to void.
        if (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty()) {
            f.m_Result = (output && !(output->m_Form == Type::Form::Named && output->m_Name.Empty()))
                           ? *output
                           : CanonicalType("void");
        }
        if (f.m_Result.ContainsBorrow()) {
            ValidateClosureBorrowResult(s, f, f.m_Result);
            if (aborted()) {
                return;
            }
        }
        body(f);
        return;
    }
    // Only an explicit : void permits a value to be ignored. A void target
    // must still check the actual expression type before matching the target.
    if (output && output->m_Name != "void") {
        if (output->ContainsBorrow()) {
            ValidateClosureBorrowResult(s, f, *output);
            if (aborted()) {
                return;
            }
        }
        f.m_Result = *output;
        f.m_Body->m_Statements.front()->m_Kind = Stmt::Kind::Return;
    } else {
        inferred_return.site = f.m_Body->m_Statements.front().Get();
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
    const bool filled_params = FillClosureContext(s, current_function, closure, ctx, e->m_Span);
    if (aborted()) {
        return;
    }
    const ExpectedType inferred_out =
        ctx.result ? ExpectedType(&*ctx.result)
                   : (output && !output->SignatureLeaf() ? output : ExpectedType{});
    record_body_effect(program, SummaryEffect::Closure);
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
        if (current_function && current_function->m_Closure) {
            bool local = false;
            for (size_t i = scope_floor; i < scopes.Size() && !local; ++i) {
                local = scopes[i].contains(name);
            }
            const auto& outer = *current_function;
            const auto oc = std::ranges::find_if(outer.m_ClosureCaptures,
                                                 [&](const auto& c) { return c.m_Name == name; });
            if (!local && oc != outer.m_ClosureCaptures.end() && !outer.m_Parameters.empty() &&
                outer.m_Parameters[0].m_Name == "$env") {
                // An FnOnce closure takes `$env` by value (no element); Fn / FnMut by
                // reference.
                const auto& env_type = outer.m_Parameters[0].m_Type;
                const auto& env = *program.m_Structures->at(
                    (env_type.m_Element ? env_type.m_Element->m_Name : env_type.m_Name).Str());
                const auto field = std::ranges::find_if(
                    env.m_Fields, [&](const auto& f) { return f.m_Name == name; });
                if (field != env.m_Fields.end()) {
                    if (oc->m_ByCopy) {
                        return {field->m_Type, false, true, true};
                    }
                    return {*field->m_Type.m_Element, field->m_Type.m_Form == Type::Form::MutableReference,
                            true, false};
                }
            }
            if (!local) {
                fail_nonthrowing(s, "E0901",
                                 "closure nested in a closure captures '" + name +
                                     "' that the enclosing closure does not capture; copy or borrow "
                                     "it into a local of the enclosing closure first",
                                 e->m_Span);
                return {};
            }
        }
        const auto b = lookup(name, e->m_Span);
        if (aborted()) {
            return {};
        }
        return {b.type, b.mut, false, false};
    };
    const auto source_place = [&](const Source& src, const std::string& name) -> E {
        auto field = make_expr();
        field->m_Kind = Expr::Kind::Name;
        field->m_Text = src.chained ? "$env." + name : name;
        field->m_Span = e->m_Span;
        if (!src.chained || src.outer_copy) {
            return field;
        }
        auto deref = make_expr();
        deref->m_Kind = Expr::Kind::Dereference;
        deref->m_Text = "*";
        deref->m_Span = e->m_Span;
        deref->m_Args.push_back(std::move(field));
        return deref;
    };
    std::vector<Source> sources;
    sources.reserve(closure.m_ClosureCaptures.size());
    for (const auto& c : closure.m_ClosureCaptures) {
        sources.push_back(source_of(c.m_Name));
        if (aborted()) {
            return;
        }
    }
    // d3 slice 7 (D755): in a generic fn the closure fn and its env are generic over the
    // enclosing fn's parameters: the env is a template whose parametric instance (`Env<T>`)
    // types the literal, and each generic instance substitutes both (Instantiator).
    const bool generic_env = current_function && !current_function->m_Generics.empty();
    if (generic_env && closure.m_Generics.empty()) {
        closure.m_Generics = current_function->m_Generics;
    }
    if (expected && expected->FnPointer()) {
        fail_nonthrowing(s, "E0423",
                         "a capturing closure cannot become a function pointer " +
                             display(*expected) + " (it borrows '" +
                             closure.m_ClosureCaptures.front().m_Name +
                             "'); call it directly, or capture nothing",
                         e->m_Span);
        return;
    }
    auto made = std::make_unique<Structure>();
    auto& env = *made;
    env.m_Name = closure.m_Name + "$env";
    env.m_ModuleName = module.m_Name;
    env.m_Span = closure.m_Span;
    env.m_RefStruct = true;
    env.m_Closure = &closure;
    env.m_Type = Type{module.m_Name + "." + env.m_Name};
    env.m_Type.m_Traits = std::make_shared<TypeTraits>();
    env.m_Type.m_Traits->m_Borrows = true;
    bool any_borrow = false;
    // d4 slice 4 (D756): `x(..)` on a captured FnMut value (`own FnMut`, an FnMut closure,
    // an FnMut-bounded F) needs `&mut x`: the env holds it exclusively (FnMut env).
    const auto calls_mutably = [&](const Type& held) {
        const Type& t =
            held.m_Form == Type::Form::MutableReference && held.m_Element && !held.InterfaceReference()
                ? *held.m_Element
                : held;
        if (t.OwnedClosure()) {
            return t.m_Element->FnInterfaceMutable();
        }
        if (const auto* bound = fn_bounded(t)) {
            return bound->m_FnBoundMutable;
        }
        const auto found = program.m_Structures->find(t.m_Name.Str());
        return t.m_Form == Type::Form::Named && found != program.m_Structures->end() &&
               found->second->m_Closure && found->second->m_ClosureMutable;
    };
    std::vector<bool> inferred_moves(closure.m_ClosureCaptures.size(), false);
    for (size_t ci = 0; ci < closure.m_ClosureCaptures.size(); ++ci) {
        auto& c = closure.m_ClosureCaptures[ci];
        const auto& b = sources[ci];
        const bool mutating_call = c.m_Called && calls_mutably(b.type);
        // An `own FnOnce` capture called in the body is moved out: an owned one makes the
        // closure FnOnce, a borrowed one is inferred moved by L7.8 M1 below.
        const auto* once_bound = fn_bounded(b.type);
        const bool ref_once_capture =
            b.type.InterfaceReference() && b.type.m_Element->FnInterfaceOnce();
        if (c.m_Called && ((b.type.OwnedClosure() && b.type.m_Element->FnInterfaceOnce()) ||
                         ref_once_capture || (once_bound && once_bound->m_FnBoundOnce))) {
            c.m_Consumed = true;
        }
        const bool opaque = b.type.BorrowParameter() && !b.type.Copyable();
        bool mut_body =
            c.m_Assigned || c.m_WrittenThrough || mutating_call || (c.m_Receiver && b.mut);
        for (const auto& m : c.m_Methods) {
            mut_body = mut_body || (b.mut && mutating_method(b.type, m));
        }
        // L7.8 (M1): a capture moved/consumed in the body is inferred moved; M2: a copyable
        // unmutated capture in an owning closure context (`new fn`) is inferred copied.
        if (!c.m_Moved && c.m_Consumed && (!b.type.Reference() || ref_once_capture) &&
            (!b.type.ContainsBorrow() || opaque || ref_once_capture)) {
            c.m_Moved = true;
            inferred_moves[ci] = true;
        } else if (!c.m_Moved && owning_closure_context && b.type.Copyable() &&
                   !b.type.ContainsBorrow()) {
            if (mut_body) {
                auto diagnostic = diagnostic_rules::error(
                    s, diagnostic_rules::storage_boxed_capture, e->m_Span,
                    "closure mutates '" + c.m_Name +
                        "' in an owning closure, which would only mutate an inferred copy; "
                        "write `new fn [move " +
                        c.m_Name + "](..)` to mutate an explicit copy",
                    "box-closure",
                    "Write `[move " + c.m_Name + "]` if an independent copy should mutate.");
                diagnostic.m_Facts->m_Place = c.m_Name;
                if (e->m_Span.m_Start < e->m_Span.m_End && e->m_Span.m_End <= s.m_Text.size()) {
                    diagnostic.m_Facts->m_Origin.push_back(
                        {"capture", s.Locate(e->m_Span), "mutated copyable capture without `[move]`"});
                }
                record_stop(s, std::move(diagnostic));
                return;
            }
            c.m_Moved = true;
            inferred_moves[ci] = true;
        }
        if (c.m_Moved) {
            // d4 (D751): `[move x]`: the env owns x (field type = x's type, initializer
            // `move x`), the body reads / writes `$env.x`; moving it out makes FnOnce.
            // d4 slice 3 (D753): moving an enclosing closure's owned capture made that
            // closure FnOnce (its scan saw this list), so its `$env` is by value and the
            // initializer `move $env.x` is a partial move of it.
            if (b.chained && !b.type.Copyable() &&
                current_function->m_Parameters[0].m_Type.m_Element) {
                fail_nonthrowing(s, "E0901",
                                 "closure nested in a closure moves '" + c.m_Name +
                                     "', which the enclosing closure captures by reference; move it "
                                     "into the enclosing closure first with `fn [move " +
                                     c.m_Name + "](..)`",
                                 e->m_Span);
                return;
            }
            bool mut = c.m_Assigned || c.m_WrittenThrough || mutating_call ||
                       (inferred_moves[ci] ? (c.m_Receiver && b.mut) : c.m_Receiver);
            for (const auto& m : c.m_Methods) {
                mut = mut || ((!inferred_moves[ci] || b.mut) && mutating_method(b.type, m));
            }
            c.m_ByCopy = true;
            if (c.m_Consumed && !b.type.Copyable()) {
                env.m_ClosureOnce = true;
            }
            env.m_ClosureMutable = env.m_ClosureMutable || mut;
            any_borrow = any_borrow || b.type.ContainsBorrow();
            Field field;
            field.m_Name = c.m_Name;
            field.m_Type = b.type;
            field.m_Span = e->m_Span;
            env.m_Fields.push_back(std::move(field));
            continue;
        }
        // DF.3b slice 5 (D766): a noncopyable `ref F` value (an `Fn..`-bounded parameter)
        // is captured by reference like an owned value (`&f` / `&mut f` env field); its
        // opaque loans sit one carried level below the env's (src/borrow/engine.h, D767).
        if (c.m_Consumed && !b.type.Copyable() && (!b.type.ContainsBorrow() || opaque)) {
            fail_nonthrowing(s, "E0205",
                             "closure moves captured '" + c.m_Name +
                                 "' out of its borrow; capture it by value with `fn [move " +
                                 c.m_Name + "](..)`",
                             e->m_Span);
            return;
        }
        any_borrow = true;
        if (b.type.m_Form == Type::Form::MutableReference && !b.type.InterfaceReference()) {
            // d3 slice 4 (D749): a `&mut T` capture (`self: &mut S`) reborrows into the env:
            // `&*x` when the body only reads through it, `&mut *x` (an FnMut env holding the
            // exclusive loan) when it assigns / takes `&mut` / calls a mutating method.
            const auto& pointee = *b.type.m_Element;
            if (c.m_Assigned && !c.m_WrittenThrough) {
                fail_nonthrowing(s, "E0901",
                                 "closure assigns captured reference '" + c.m_Name +
                                     "' itself; rebinding a captured borrow is not supported, "
                                     "assign through it ('*" +
                                     c.m_Name + " = ..') or pass it as a parameter",
                                 e->m_Span);
                return;
            }
            bool mut = c.m_Assigned || c.m_WrittenThrough || c.m_Receiver || mutating_call;
            for (const auto& m : c.m_Methods) {
                mut = mut || mutating_method(pointee, m);
            }
            for (const auto& [callee, index] : c.m_Passed) {
                mut = mut || passes_mutably(closure, sources, callee, index);
            }
            c.m_ByCopy = true;
            c.m_Reborrow = mut ? 2 : 1;
            env.m_ClosureMutable = env.m_ClosureMutable || mut;
            Field field;
            field.m_Name = c.m_Name;
            field.m_Type = mut ? b.type : Type::Compose(Type::Form::SharedReference, pointee);
            field.m_Span = e->m_Span;
            env.m_Fields.push_back(std::move(field));
            continue;
        }
        if (b.type.ContainsBorrow() && !opaque) {
            // d3 slice 3 (D748): a shared borrow (`&T`, `self: &S`, `Slice<T>`,
            // StringView) is copied into the env as-is; its loans become the env's.
            // d3 slice 4 (D749): any copyable borrow-holding value (a shared-only ref
            // struct too) copies the same way.
            if (!b.type.Copyable()) {
                fail_nonthrowing(s, "E0901",
                                 "closure captures '" + c.m_Name + "' of borrowed type " +
                                     display(b.type) +
                                     ": borrowing a noncopyable ref struct or `&mut` interface "
                                     "reference into a closure is not supported; move it in with "
                                     "`fn [move " +
                                     c.m_Name + "](..)` or pass it as a parameter",
                                 e->m_Span);
                return;
            } else if (c.m_Assigned) {
                fail_nonthrowing(s, "E0901",
                                 "closure assigns captured borrow '" + c.m_Name +
                                     "'; rebinding a captured borrow is not supported, pass it as a "
                                     "parameter",
                                 e->m_Span);
                return;
            }
            c.m_ByCopy = true;
            Field field;
            field.m_Name = c.m_Name;
            field.m_Type = b.type;
            field.m_Span = e->m_Span;
            env.m_Fields.push_back(std::move(field));
            continue;
        }
        // `(*o).n = v` / `*o = v` on an `own T` write through the binding (the place walk
        // clears `assigned` at a Dereference), so they need the same `&mut` env slot.
        bool mut = c.m_Assigned || c.m_WrittenThrough || (c.m_Receiver && b.mut) ||
                   (mutating_call && b.mut);
        for (const auto& m : c.m_Methods) {
            mut = mut || (b.mut && mutating_method(b.type, m));
        }
        env.m_ClosureMutable = env.m_ClosureMutable || mut;
        Field field;
        field.m_Name = c.m_Name;
        field.m_Type =
            Type::Compose(mut ? Type::Form::MutableReference : Type::Form::SharedReference, b.type);
        field.m_Span = e->m_Span;
        env.m_Fields.push_back(std::move(field));
    }
    if (!closure.m_ClosureRewritten) {
        closure.m_ClosureRewritten = true;
        RewriteClosure(closure, env, inferred_out.ptr,
                       [this](const Type& type, const std::string& member_name, Span span) -> const Type* {
                           const auto* member = field(type, member_name, span, false).first;
                           return !aborted() && member ? &member->m_Type : nullptr;
                       });
        if (aborted()) {
            return;
        }
    }
    // d4 (D751): an env of only owned (moved) captures borrows nothing: an ordinary struct
    // (may outlive the frame, drops its captures once).
    env.m_RefStruct = any_borrow;
    env.m_Type.m_Traits->m_Borrows = any_borrow;
    settle_fields(env);
    if (aborted()) {
        return;
    }
    if (env.m_ClosureOnce) {
        env.m_Type.m_Traits->m_Copyable = false;
    }
    const bool mutable_env = env.m_ClosureMutable;
    const bool once_env = env.m_ClosureOnce;
    (*program.m_Structures)[env.m_Type.m_Name.Str()] = &env;
    program.m_ClosureEnvironments.push_back(std::move(made));
    Type env_type = env.m_Type;
    if (generic_env) {
        env.m_Generics = closure.m_Generics;
        env.m_GenericUnit = &unit;
        std::vector<Type> identity;
        identity.reserve(closure.m_Generics.size());
        for (const auto& g : closure.m_Generics) {
            identity.push_back(g.m_Type);
        }
        env_type = InstantiateType(program, &env, nullptr, std::move(identity), &unit, e->m_Span);
        if (aborted()) {
            return;
        }
    } else {
        std::set<std::string> active;
        MeasureLayout(program, ActiveWorkerLayouts(), active, env_type, s, e->m_Span);
        if (aborted()) {
            return;
        }
    }
    const Type param_type =
        once_env ? env_type
                 : Type::Compose(mutable_env ? Type::Form::MutableReference : Type::Form::SharedReference,
                                 env_type);
    if (closure.m_Parameters.empty() || closure.m_Parameters[0].m_Name != "$env") {
        Parameter p;
        p.m_Name = "$env";
        p.m_Type = param_type;
        p.m_Span = closure.m_Span;
        p.m_MutableBinding = false;
        closure.m_Parameters.insert(closure.m_Parameters.begin(), std::move(p));
        // The signature pass resolved the written result against user parameters.
        // Both the body and each direct call now have the environment at slot zero.
        // A contextual result is resolved later by infer_closure, after insertion.
        if (closure.m_BorrowSource) {
            ++*closure.m_BorrowSource;
        }
        if (closure.m_BorrowSourcesMore) {
            auto more = std::make_shared<std::vector<size_t>>(*closure.m_BorrowSourcesMore);
            for (size_t& index : *more) {
                ++index;
            }
            closure.m_BorrowSourcesMore = std::move(more);
        }
        // A result from an exclusive input also carries any loans stored there.
        // Translate the existing user signature without making the environment
        // a store candidate or changing the plan shared by other instances.
        if (closure.m_StoreInto) {
            auto plan = std::make_shared<std::vector<StoreInto>>(*closure.m_StoreInto);
            for (auto& entry : *plan) {
                ++entry.m_Dest;
                for (auto& from : entry.m_Sources) {
                    ++from.m_Index;
                }
            }
            closure.m_StoreInto = std::move(plan);
        }
    } else {
        closure.m_Parameters[0].m_Type = param_type;
    }
    if (closure.m_AsyncFunction && !closure.m_Result.ContainsBorrow() &&
        closure.m_BorrowFrom.empty()) {
        auto more = std::make_shared<std::vector<size_t>>();
        closure.m_BorrowSource.reset();
        for (size_t i = 0; i < closure.m_Parameters.size(); ++i) {
            if (!closure.m_Parameters[i].m_Type.ContainsBorrow()) {
                continue;
            }
            if (!closure.m_BorrowSource) {
                closure.m_BorrowSource = i;
            } else {
                more->push_back(i);
            }
        }
        closure.m_BorrowSourcesMore = more->empty() ? nullptr : std::move(more);
    }
    if (closure.m_Result.ContainsBorrow() && !closure.m_BorrowSource &&
        !closure.m_InferClosureResult) {
        ValidateClosureBorrowResult(s, closure, closure.m_Result);
        if (aborted()) {
            return;
        }
    }
    if (closure.m_AsyncFunction && !closure.m_AsyncOp &&
        !(closure.m_InferClosureResult ||
          (closure.m_Result.m_Form == Type::Form::Named && closure.m_Result.m_Name.Empty()))) {
        async_signature(closure);
        if (aborted()) {
            return;
        }
    }
    infer_closure(closure, inferred_out, filled_params);
    if (aborted()) {
        return;
    }
    e->m_Kind = Expr::Kind::Initializer;
    e->m_Text.clear();
    e->m_FieldNames.clear();
    e->m_Args.clear();
    for (size_t i = 0; i < closure.m_ClosureCaptures.size(); ++i) {
        const auto& c = closure.m_ClosureCaptures[i];
        auto name = source_place(sources[i], c.m_Name);
        if (c.m_Moved && !sources[i].type.Copyable()) {
            auto moved = make_expr();
            moved->m_Kind = Expr::Kind::Move;
            moved->m_Text = "move";
            moved->m_Span = e->m_Span;
            moved->m_InferredCapture = inferred_moves[i];
            moved->m_Args.push_back(std::move(name));
            e->m_FieldNames.push_back(c.m_Name);
            e->m_Args.push_back(std::move(moved));
            continue;
        }
        if (c.m_ByCopy && c.m_Reborrow != 0) {
            auto deref = make_expr();
            deref->m_Kind = Expr::Kind::Dereference;
            deref->m_Text = "*";
            deref->m_Span = e->m_Span;
            deref->m_Args.push_back(std::move(name));
            auto borrow = make_expr();
            borrow->m_Kind = Expr::Kind::Borrow;
            borrow->m_Text = c.m_Reborrow == 2 ? "&mut" : "&";
            borrow->m_Span = e->m_Span;
            borrow->m_Args.push_back(std::move(deref));
            e->m_FieldNames.push_back(c.m_Name);
            e->m_Args.push_back(std::move(borrow));
            continue;
        }
        if (c.m_ByCopy) {
            e->m_FieldNames.push_back(c.m_Name);
            e->m_Args.push_back(std::move(name));
            continue;
        }
        auto borrow = make_expr();
        borrow->m_Kind = Expr::Kind::Borrow;
        borrow->m_Text = env_type_field_mutable(env_type, i) ? "&mut" : "&";
        borrow->m_Span = e->m_Span;
        borrow->m_Args.push_back(std::move(name));
        e->m_FieldNames.push_back(c.m_Name);
        e->m_Args.push_back(std::move(borrow));
    }
    expression(e, env_type);
    if (aborted()) {
        return;
    }
    // HX1.4: a borrowing closure literal is never an owning `own Fn..` value (an array
    // literal slot took its env as the fat owner's bits); `new fn [..]` makes one.
    if (expected && expected->OwnedClosure()) {
        fail_nonthrowing(s, "E0102",
                         "expected " + display(*expected) +
                             ", found a closure that borrows its captures; note: write `new fn [..] "
                             "(..) { .. }`",
                         e->m_Span);
        return;
    }
}
bool Checker::mutating_method(const Type& type, const std::string& name) {
    // The built-in array accessors (`len`, `slice`) read.
    if (type.m_Form == Type::Form::Array && array_method(type, name)) {
        return false;
    }
    if (type.m_Form != Type::Form::Named) {
        return true;
    }
    auto found = program.m_Structures->find(type.m_Name.Str());
    if (found == program.m_Structures->end()) {
        return true;
    }
    const auto* named = found->second->m_InstanceOf ? found->second->m_InstanceOf : found->second;
    for (const auto& target : program.m_Units) {
        if (target->m_Module.m_Name != named->m_ModuleName) {
            continue;
        }
        for (const auto& f : target->m_Module.m_Functions) {
            if (f.m_Name == named->m_Name + '.' + name && !f.m_Parameters.empty() &&
                f.m_Parameters[0].m_Name == "self") {
                return f.m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference;
            }
        }
        for (const auto& fp : target->m_Module.m_SynthesizedMethods) {
            if (fp->m_Name == named->m_Name + '.' + name && !fp->m_Parameters.empty() &&
                fp->m_Parameters[0].m_Name == "self") {
                return fp->m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference;
            }
        }
    }
    return true;
}
bool Checker::env_type_field_mutable(const Type& env, size_t i) {
    return program.m_Structures->at(env.m_Name.Str())->m_Fields.at(i).m_Type.m_Form ==
           Type::Form::MutableReference;
}
// Lossless widening is implicit: same signedness to wider, or unsigned to a wider signed
// type (SO.2 D935: `u8` -> `i16`). Narrowing and signed -> unsigned keep `as`.
bool Checker::widens(const Type& from, const Type& to) {
    return from.Integer() && to.Integer() && from.Bits() < to.Bits() &&
           (from.SignedInt() == to.SignedInt() || to.SignedInt());
}
bool Checker::index_widens(const Type& from, const Type& to) {
    return to.m_Form == Type::Form::Named && to.m_Name == "usize" && from.m_Form == Type::Form::Named &&
           (from.m_Name == "u8" || from.m_Name == "u16" || from.m_Name == "u32");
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
    if (value.m_Kind == Expr::Kind::Null) {
        return field.m_Form == Type::Form::Optional;
    }
    const Type* target = &field;
    while (target->m_Form == Type::Form::Optional) {
        target = target->m_Element.get();
    }
    const auto& expected = *target;
    const bool negative = value.m_Kind == Expr::Kind::Unary && value.m_Text == "-";
    const auto& number = negative ? *value.m_Args[0] : value;
    if (number.m_Kind == Expr::Kind::Float ||
        (number.m_Kind == Expr::Kind::Integer && number.m_Literal == Expr::Literal::Number &&
         expected.Floating())) {
        return expected.Floating() &&
               FloatingLiteralValue(program, number, expected, nullptr).has_value();
    }
    if (number.m_Kind == Expr::Kind::Integer) {
        if (negative && number.m_Literal != Expr::Literal::Number) {
            return false;
        }
        switch (number.m_Literal) {
        case Expr::Literal::Number:
            return expected.Integer() &&
                   IntegerLiteralValue(number, expected, negative, nullptr).has_value();
        case Expr::Literal::Text:
            return expected.StringView();
        case Expr::Literal::Char:
            return expected.Character();
        case Expr::Literal::Byte:
            return expected.m_Name == "u8" || widens(Type{"u8"}, expected);
        default:
            return false;
        }
    }
    if (value.m_Kind == Expr::Kind::Boolean) {
        return expected.m_Name == "bool";
    }
    const auto accepts = [&](const Type& actual) {
        return actual == field || actual == expected || widens(actual, expected);
    };
    if (value.m_Kind == Expr::Kind::Call && !scopes.HasLocalRoot(value.m_Text)) {
        const auto fn = functions.find(value.m_Text);
        return fn != functions.end() && fn->second->m_Generics.empty() &&
               accepts(fn->second->m_Result);
    }
    if (value.m_Kind == Expr::Kind::Name) {
        for (auto it = scopes.ReverseBegin(); it != scopes.ReverseEnd(); ++it) {
            if (const auto found = it->find(value.m_Text); found != it->end()) {
                const auto& actual = found->second.type;
                return actual.Copyable() && accepts(actual);
            }
        }
    }
    return false; // a speculative check could change inference or issue another error
}
// A qualified constructor has already resolved through its module or alias.
// Only a contextual .tag can acquire different identities in the two arms.
bool Checker::variant_payload(const Expr& e, const Type& arm, const Enumeration* declared) const {
    if (arm.m_Form != Type::Form::Named) {
        return false;
    }
    const auto found = program.m_Enumerations->find(arm.m_Name);
    if (found == program.m_Enumerations->end()) {
        return false;
    }
    const auto* candidate = found->second;
    if (!e.m_Text.starts_with('.') &&
        (!declared || (declared != candidate && declared != candidate->m_InstanceOf))) {
        return false;
    }
    const auto name = e.m_Text.substr(e.m_Text.find_last_of('.') + 1);
    const auto tag = std::ranges::find(candidate->m_Variants, name, &Variant::m_Name);
    if (tag == candidate->m_Variants.end() || tag->m_Inactive ||
        tag->m_Fields.size() != e.m_FieldNames.size()) {
        return false;
    }
    std::set<std::string_view> seen;
    for (size_t i = 0; i < e.m_FieldNames.size(); ++i) {
        const auto& field = e.m_FieldNames[i];
        const auto it = std::ranges::find(tag->m_Fields, field, &Field::m_Name);
        if (!seen.insert(field).second || it == tag->m_Fields.end() ||
            (!it->m_PublicSymbol && candidate->m_ModuleName != module.m_Name) ||
            !field_may_match(*e.m_Args[i], it->m_Type)) {
            return false;
        }
    }
    return true;
}
bool Checker::matches_payload(const Expr& e, const Type& arm) {
    // A bare literal took the default i32 because Result itself is not
    // numeric. Check its actual value, including the sign, for each arm.
    const auto literal = [](const Expr& value) {
        return value.m_Kind == Expr::Kind::Integer && value.m_Literal == Expr::Literal::Number;
    };
    if (arm.Integer() && e.m_Constant &&
        (literal(e) || (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-" && literal(*e.m_Args[0])))) {
        return *e.m_Constant >= Minimum(arm) && *e.m_Constant <= Maximum(arm);
    }
    return arm.m_Name != "void" && (e.m_Type == arm || widens(e.m_Type, arm));
}
bool Checker::cast_fits(const Expr& e, const Type& target) {
    if (e.m_Constant) {
        const auto n = *e.m_Constant;
        if (target.Integer()) {
            return n >= Minimum(target) && n <= Maximum(target);
        }
        if (target.Half()) {
            return !std::isinf(IntegerToFloating(n, target));
        }
        return target.m_Name != "f32" ||
               (n < F32OverflowInteger() && n > -F32OverflowInteger());
    }
    if (e.m_FloatingConstant) {
        const auto n = *e.m_FloatingConstant;
        if (target.Integer()) {
            return FloatingInIntegerRange(n, target);
        }
        return target.m_Name == "f64" || !std::isfinite(n) ||
               std::abs(n) <= HalfMax(target).value_or(std::numeric_limits<float>::max());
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
    while (base->m_Kind == Expr::Kind::Member || base->m_Kind == Expr::Kind::Index ||
           base->m_Kind == Expr::Kind::Dereference) {
        base = base->m_Args.front().Get();
    }
    if (!current_function || base->m_Kind != Expr::Kind::Name || !base->m_Type.Reference()) {
        return false;
    }
    const auto& f = *current_function;
    const auto input = [&](size_t i) {
        return i < f.m_Parameters.size() && f.m_Parameters[i].m_Symbol == base->m_Symbol;
    };
    return (f.m_BorrowSource && input(*f.m_BorrowSource)) ||
           (f.m_BorrowSourcesMore && std::ranges::any_of(*f.m_BorrowSourcesMore, input));
}
void Checker::reject_mismatch(const E& value, const Type& target, std::string message,
                                  bool constructor,
                                  const Enumeration* declared) {
    const auto& e = *value;
    const bool direct = &value == cast_site.slot;
    const bool returning = direct && !cast_site.callee;
    const auto span = e.m_Span;
    const bool wrap = target.m_Form == Type::Form::Result;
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
                ? (program.m_CheckIndex ? program.m_CheckIndex->EditHash(s) : sha256_hex(s.m_Text))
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
        if (!constructor && e.m_IsPlace && !e.m_Type.Copyable() &&
            (!returning || !ReturnMovePlace(e))) {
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
        if (accepts(*target.m_Element)) {
            offer("Wrap in 'ok(...)'", separate ? " ok(" : "ok(", ")");
        }
        if (accepts(*target.m_Error)) {
            offer("Wrap in 'err(...)'", separate ? " err(" : "err(", ")");
        }
    } else if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index ||
               e.m_Kind == Expr::Kind::Integer || e.m_Kind == Expr::Kind::Float || e.m_Kind == Expr::Kind::Boolean ||
               (e.m_Kind == Expr::Kind::Call && !operator_methods.contains(&e)) ||
               e.m_Kind == Expr::Kind::MethodCall || e.m_Kind == Expr::Kind::PointerMethod ||
               e.m_Kind == Expr::Kind::Length) {
        if (target.Numeric() && e.m_Type.Numeric() && whole_conversion(span) &&
            cast_fits(e, target)) {
            offer("Convert to " + target.m_Name + " with 'as'", {}, " as " + target.m_Name);
        } else if (target.Reference() && *target.m_Element == e.m_Type && !e.m_PackedAlign &&
                   !e.m_BitWidth && foreign_root(e) < 0) {
            const bool temporary =
                direct && cast_site.callee && !cast_site.callee->m_Result.ContainsBorrow();
            const bool leaves = cast_site.returned && result.ContainsBorrow();
            if ((!leaves || return_borrow_input(e)) && (e.m_IsPlace || temporary)) {
                if (target.m_Form == Type::Form::SharedReference) {
                    offer("Borrow with '&'", "&");
                } else if (e.m_IsPlace && e.m_MutablePlace) {
                    offer("Borrow mutably with '&mut'", "&mut ");
                }
            }
        } else if (e.m_Type.Reference() && *e.m_Type.m_Element == target && target.Copyable()) {
            offer("Dereference with '*'", "*");
        }
    }
    record_stop(s, std::move(diagnostic));
    return;
}
void Checker::coerce(E& e, const Type& target) {
    if (e.Get() == cast_site.value && e->m_Kind == Expr::Kind::Cast && e->m_Type == target &&
        e->m_Args.size() == 1 && e->m_Args[0]->m_Span.m_End < e->m_Span.m_End &&
        (e->m_Args[0]->m_Type == target || widens(e->m_Args[0]->m_Type, target))) {
        e->m_RedundantCast = true;
    }
    if (e->m_Type == target || match_default_self_types(e->m_Type, target)) {
        return;
    }
    if (widens(e->m_Type, target) || (allow_index_widening && index_widens(e->m_Type, target))) {
        auto cast = make_expr();
        cast->m_Kind = Expr::Kind::Cast;
        cast->m_Type = target;
        cast->m_CastType = target;
        cast->m_Span = e->m_Span;
        cast->m_Constant = e->m_Constant;
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    // `T*` -> `const T*` widens implicitly (history.md#raw-memory Types, like `&mut` -> `&`);
    // one level only (`T**` stays distinct from `const T**`). Same `ptr` in the IR: a retype.
    if (e->m_Type.m_Form == Type::Form::Pointer && target.m_Form == Type::Form::ConstPointer &&
        *e->m_Type.m_Element == *target.m_Element) {
        e->m_Type = target;
        return;
    }
    if (e->m_Type.m_Form == target.m_Form && e->m_Type.m_Element && target.m_Element &&
        e->m_Type.m_Element->FnInterface() && target.m_Element->FnInterface() &&
        e->m_Type.m_Element->FnInterfaceTransfer() && !target.m_Element->FnInterfaceTransfer()) {
        const auto& from = *e->m_Type.m_Element;
        const auto& to = *target.m_Element;
        const auto kind_of = [](const Type& t) {
            return t.m_Name.Str().substr(0, t.m_Name.Str().find('('));
        };
        if (kind_of(from) == kind_of(to) && from.m_Params && to.m_Params &&
            *from.m_Params == *to.m_Params && *from.m_Element == *to.m_Element) {
            e->m_Type = target;
            return;
        }
    }
    if (target.OwnedClosure() && e->m_Type.m_Form == Type::Form::Owner && !e->m_Type.OwnedClosure()) {
        owned_closure_coercion(e, target);
        return;
    }
    if (IsOwnedInterfaceType(target) && !target.OwnedClosure() && e->m_Type.m_Form == Type::Form::Owner &&
        !IsOwnedInterfaceType(e->m_Type)) {
        owned_interface_coercion(e, target);
        return;
    }
    if (target.OwnedClosure() && e->m_Type.FnPointer()) {
        fn_interface_coercion(e, target);
        return;
    }
    // R4d d1: `&T` -> `&I` (spec 11 Object safety); `&mut I` -> `&I` stays a mismatch (a
    // receiver call through it is fine).
    if (target.InterfaceReference() && e->m_Type.Reference() && !e->m_Type.InterfaceReference() &&
        !e->m_Type.Slice()) {
        if (target.m_Element->FnInterface()) {
            fn_interface_coercion(e, target);
            return;
        }
        if (IsOwnedInterfaceType(*e->m_Type.m_Element) && !e->m_Type.m_Element->OwnedClosure()) {
            if (*e->m_Type.m_Element->m_Element != *target.m_Element) {
                reject_mismatch(e, target,
                                "expected " + display(target) + ", found " + display(e->m_Type));
                return;
            }
            if (target.m_Form == Type::Form::MutableReference &&
                e->m_Type.m_Form != Type::Form::MutableReference) {
                fail_nonthrowing(s, "E0102",
                                 "expected " + display(target) + ", found " + display(e->m_Type) +
                                     ": a shared reference cannot give exclusive access",
                                 e->m_Span);
                return;
            }
            auto cast = make_expr();
            cast->m_Kind = Expr::Kind::Cast;
            cast->m_Type = target;
            cast->m_CastType = target;
            cast->m_Span = e->m_Span;
            cast->m_Args.push_back(std::move(e));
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
    if (e->m_Type.m_Form == Type::Form::MutableReference && target.m_Form == Type::Form::SharedReference &&
        *e->m_Type.m_Element == *target.m_Element && !target.InterfaceReference()) {
        auto dereference = make_expr();
        dereference->m_Kind = Expr::Kind::Dereference;
        dereference->m_Span = e->m_Span;
        dereference->m_Type = *e->m_Type.m_Element;
        dereference->m_IsPlace = true;
        dereference->m_MutablePlace = true;
        dereference->m_Args.push_back(std::move(e));
        auto borrow = make_expr();
        borrow->m_Kind = Expr::Kind::Borrow;
        borrow->m_Text = "&";
        borrow->m_Span = dereference->m_Span;
        borrow->m_Type = target;
        borrow->m_Args.push_back(std::move(dereference));
        e = std::move(borrow);
        return;
    }
    // P1-5: `&String` / `&mut String` -> `StringView`, `&ArrayList<T>` / `&mut ArrayList<T>`
    // -> `Slice<T>`, and `&mut ArrayList<T>` -> `SliceMut<T>` view coercions.
    if (e->m_Type.Reference() && e->m_Type.m_Element) {
        const auto coerce_via_method = [&](const char* method) {
            Expr* raw = e.Get();
            const bool was_prechecked = raw->m_Prechecked;
            raw->m_Prechecked = true;
            auto call = make_expr();
            call->m_Kind = Expr::Kind::MethodCall;
            call->m_Text = method;
            call->m_Span = e->m_Span;
            call->m_Args.push_back(std::move(e));
            expression(call, target);
            raw->m_Prechecked = was_prechecked;
            if (aborted()) {
                return;
            }
            e = std::move(call);
        };
        if (is_owned_string_type(*e->m_Type.m_Element) && target.StringView()) {
            coerce_via_method("view");
            return;
        }
        if (target.m_Element && target.m_Element->m_Form == Type::Form::Array &&
            target.m_Element->m_Length == Type::k_Unsized && target.m_Element->m_Element) {
            if (const Type* elem = array_list_element(*e->m_Type.m_Element);
                elem && *elem == *target.m_Element->m_Element) {
                if (target.m_Form == Type::Form::SharedReference) {
                    coerce_via_method("as_slice");
                    return;
                }
                if (target.m_Form == Type::Form::MutableReference &&
                    e->m_Type.m_Form == Type::Form::MutableReference) {
                    coerce_via_method("as_mut_slice");
                    return;
                }
            }
        }
    }
    std::string advice;
    if (target.Numeric() && e->m_Type.Numeric()) {
        advice = "; use an explicit checked 'as' conversion";
    } else if (e->m_Type.m_Form == Type::Form::Optional && target.m_Form != Type::Form::Optional) {
        advice = "; access the optional payload with if let or the null-default operator";
    }
    reject_mismatch(e, target,
                    "expected " + display(target) + ", found " + display(e->m_Type) + advice);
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
    const Expr* base = e.Get();
    while ((base->m_Kind == Expr::Kind::Member || base->m_Kind == Expr::Kind::Dereference ||
            base->m_Kind == Expr::Kind::Borrow || base->m_Kind == Expr::Kind::Move) &&
           !base->m_Args.empty()) {
        base = base->m_Args[0].Get();
    }
    if (base->m_Kind != Expr::Kind::Call || scopes.HasLocalRoot(base->m_Text)) {
        return false;
    }
    const auto* f = find_function(base->m_Text, base->m_Span);
    if (aborted() || !f || f->m_Generics.empty()) {
        return false;
    }
    if (projection_parts(f->m_Result)) {
        return true;
    }
    // D740: `T.Output` of an operator bound resolves to T; keep its D738 behavior.
    return f->m_Result.m_Form == Type::Form::Parameter &&
           std::ranges::any_of(f->m_Generics, [&](const GenericParam& p) {
               return p.m_Name == f->m_Result.m_Name &&
                      std::ranges::any_of(p.m_Interfaces, [&](const auto& i) {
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

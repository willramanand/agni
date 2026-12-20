#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni {

Type Checker::bound_signature_type(const Type& want, const Type& self, Unit& owner, Span span,
                          const Interface* bound) {
    if (want.form == Type::Named && want.name == "Self") {
        return self;
    }
    if (want.form == Type::Named && want.name.starts_with("Self.")) {
        // D475: `Self.Name` on a parameter `T` is the projection `T.Name` (the interface
        // check already proved Name is one of its associated types).
        const auto name = want.name.str().substr(5);
        if (name == "Output" && OutputIsSelf(program, bound)) {
            return self; // D740: an operator bound's Output is T
        }
        if (name.ends_with(".Op") && bound) {
            const auto method = std::string_view(name).substr(0, name.size() - 3);
            for (const auto& r : bound->requirements) {
                if (r.name == method && r.async_function) {
                    return projection_type(
                        self, name, AsyncRequirementBorrows(program, &owner, *bound, r));
                }
            }
        }
        const bool borrows = bound && std::ranges::any_of(bound->types, [&](const auto& a) {
                                 return a.name == name && a.ref;
                             });
        const bool copies = bound && std::ranges::any_of(bound->types, [&](const auto& a) {
                                return a.name == name && associated_copies(a);
                            });
        bool plain_proj = false;
        bool share_proj = false;
        bool transfer_proj = false;
        bool reload_safe_proj = false;
        if (bound) {
            for (const auto& a : bound->types) {
                if (a.name != name) {
                    continue;
                }
                if (const auto* b = AssociatedTypeBound(program, owner, a)) {
                    plain_proj = plain_proj || b->plain_bound;
                    share_proj = share_proj || b->share_bound;
                    transfer_proj = transfer_proj || b->transfer_bound;
                    reload_safe_proj = reload_safe_proj || b->reload_safe_bound;
                }
                if (aborted()) {
                    return Type{};
                }
            }
        }
        return projection_type(self, name, borrows, copies, plain_proj, share_proj,
                               transfer_proj, reload_safe_proj);
    }
    if (want.form == Type::Named && want.args && MentionsRequirementSelf(want)) {
        auto out = ResolveSelfArgs(program, owner, bound, want, self,
                                   span); // `Poll<Self.Output>`
        return aborted() ? Type{} : out;
    }
    if (want.form == Type::Named || !(want.element && MentionsRequirementSelf(want))) {
        auto out = ResolveType(program, owner, want, span);
        return aborted() ? Type{} : out;
    }
    auto element = bound_signature_type(*want.element, self, owner, span, bound);
    if (aborted()) {
        return Type{};
    }
    if (want.form == Type::Result) {
        auto error = bound_signature_type(*want.error, self, owner, span, bound);
        if (aborted()) {
            return Type{};
        }
        return Type::result(std::move(element), std::move(error));
    }
    if (want.form == Type::Array) {
        // RF2.d.7 (F-047): `Slice<Self.Item>` / `Self.Item[N]` (requirement_type refused a
        // bare `Self` element); the length folds in the interface's unit.
        if (want.length != Type::unsized && want.length_expr) {
            auto out = ResolveArrayType(program, owner, std::move(element), *want.length_expr,
                                        nullptr);
            return aborted() ? Type{} : out;
        }
        return Type::array(std::move(element), want.length);
    }
    return Type::compose(want.form, std::move(element));
}
bool Checker::MentionsRequirementSelf(const Type& t) {
    return SpellsSelf(t);
}

// A call through a requirement (generic bound or `&I`) returns a borrow from the inputs the
// requirement's `from a[, b]` names (else the borrowed receiver, else the first borrowed
// input), found on the synthesized parameters. Requirements carry only the written names,
// never resolved indices, so the call site must resolve them or its loans fall on `self`.
// D770: the result's only borrows are `ref` projections of `param` (`P.X` or `P.X?`).
bool Checker::carried_projection(const Type& result, const std::string& param) {
    if (result.form == Type::Optional && result.element) {
        return carried_projection(*result.element, param);
    }
    const auto parts = projection_parts(result);
    return parts && parts->first == param && result.borrow_parameter();
}
void Checker::requirement_borrow_sources(Function& f, const Function& requirement) {
    if (!f.result.contains_borrow() && !requirement.async_function) {
        return;
    }
    const auto index_of = [&](const std::string& name) -> std::optional<size_t> {
        for (size_t i = 0; i < f.parameters.size(); ++i) {
            if (f.parameters[i].name == name) {
                return i;
            }
        }
        return std::nullopt;
    };
    if (!requirement.borrow_from.empty()) {
        f.borrow_source = index_of(requirement.borrow_from);
        std::vector<size_t> more;
        for (const auto& name : requirement.borrow_from_more) {
            if (const auto i = index_of(name)) {
                more.push_back(*i);
            }
        }
        if (!more.empty()) {
            f.borrow_sources_more =
                std::make_shared<const std::vector<size_t>>(std::move(more));
        }
    }
    if (f.borrow_source) {
        return;
    }
    // L-OWN.7: without `from`, methods default to `self` (except async requirements, whose
    // operation frame holds every borrowed input), and non-receiver requirements default to
    // the union of all borrowed parameters.
    if (!requirement.async_function && f.receiver && !f.parameters.empty() &&
        f.parameters[0].type.contains_borrow()) {
        f.borrow_source = 0;
        return;
    }
    std::vector<size_t> more;
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        if (f.parameters[i].type.contains_borrow()) {
            if (!f.borrow_source) {
                f.borrow_source = i;
            } else {
                more.push_back(i);
            }
        }
    }
    if (!more.empty()) {
        f.borrow_sources_more = std::make_shared<const std::vector<size_t>>(std::move(more));
    }
}
// `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
// and two bounds giving an unqualified `T.name` / `x.name` are E0416.
Function* Checker::bound_method(const Type& type, const std::string& name, Span span,
                       const std::string* qualified, bool fail_missing) {
    const GenericParam* param = nullptr;
    for (auto it = const_for_params.rbegin(); it != const_for_params.rend(); ++it) {
        if ((*it)->name == type.name) {
            param = *it;
            break;
        }
    }
    if (!param && current_function) {
        EachNamedParameter(&current_function->generics, type.name.str(),
                             [&](const GenericParam& p) { param = &p; });
    }
    if (!param) {
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102", "type parameter '" + type.name + "' has no methods here",
                         span);
        return nullptr;
    }
    auto& slot = bound_methods[{param, qualified ? *qualified : name}];
    if (slot) {
        return slot.get();
    }
    const Function* requirement = nullptr;
    const Interface* bound = nullptr;
    Unit* owner = nullptr;
    const std::vector<Type>* written = nullptr; // D737: the bound's interface args
    const std::string interface_name =
        qualified ? qualified->substr(0, qualified->size() - name.size() - 1) : std::string();
    bool named = false;
    for (size_t j = 0; j < param->interfaces.size(); ++j) {
        const auto& [unit_of, interface] = param->interfaces[j];
        if (qualified && interface->name != interface_name) {
            continue;
        }
        named = true;
        for (const auto& r : interface->requirements) {
            if (r.name != name) {
                continue;
            }
            if (requirement) {
                // R4-1 slice 2: one rule for `T.name(..)` and `x.name(..)` (old value form:
                // E0101 "rename one"); the qualified calls take the receiver as an argument.
                std::string message = "bounds of '";
                message.append(param->name).append("' declare '").append(name);
                message.append("' more than once; call '").append(param->name).append(".");
                message.append(bound->name).append(".").append(name).append("(..)' or '");
                message.append(param->name).append(".").append(interface->name);
                message.append(".").append(name).append("(..)'");
                fail_nonthrowing(s, "E0416", message, span);
                return nullptr;
            }
            requirement = &r;
            bound = interface;
            owner = unit_of;
            written = j < param->interface_args.size() ? &param->interface_args[j] : nullptr;
        }
    }
    if (qualified && !named) {
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102",
                         "type parameter '" + param->name + "' has no bound '" + interface_name +
                             "'",
                         span);
        return nullptr;
    }
    if (!requirement) {
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102",
                         "type parameter '" + param->name + "' has no method '" + name +
                             "': add a bound whose interface declares it",
                         span);
        return nullptr;
    }
    auto f = std::make_unique<Function>();
    f->name = param->name + '.' + (qualified ? *qualified : name);
    f->link_name = "crux_bound$" + module.name + '$' + param->name + '$' + name;
    f->bound_interface = bound;
    if (written && !written->empty()) {
        f->bound_arguments = std::make_shared<const std::vector<Type>>(*written);
    }
    f->span = requirement->span;
    f->receiver = !requirement->parameters.empty() && requirement->parameters[0].name == "self";
    f->unsafe_function = requirement->unsafe_function;
    f->public_symbol = true;
    {
        // Requirement types are the interface module's: no type parameter of ours there.
        const auto* scope = ActiveTypeParameters(program);
        SetActiveTypeParameters(program, nullptr);
        struct Restore {
            Program& program;
            const std::vector<GenericParam>* scope;
            ~Restore() {
                SetActiveTypeParameters(program, scope);
            }
        } restore{program, scope};
        // c7 slice 3: a bound's omitted interface args are its defaults (`Rhs = Self`);
        // c7 slice 5 (D737): a written one (`Mul<f32>`) is already resolved here.
        // H9.3d: a part naming no interface parameter resolves whole, so `ID2D1Image*?` is
        // a pointer (its opaque pointee alone is no value: E0607).
        std::function<bool(const Type&)> names_generic = [&](const Type& t) {
            const bool named = std::ranges::any_of(
                bound->generics, [&](const GenericParam& g) { return t.name == g.name; });
            return named || (t.element && names_generic(*t.element)) ||
                   (t.error && names_generic(*t.error)) ||
                   (t.params && std::ranges::any_of(*t.params, names_generic)) ||
                   (t.args && std::ranges::any_of(*t.args, [&](const TypeArgument& a) {
                        return names_generic(a.type);
                    }));
        };
        std::function<Type(const Type&)> defaults = [&](const Type& t) -> Type {
            if (t.form != Type::Named && !names_generic(t)) {
                return bound_signature_type(t, param->type, *owner, span, bound);
            }
            if (t.form == Type::Named) {
                for (size_t i = 0; i < bound->generics.size(); ++i) {
                    const auto& g = bound->generics[i];
                    if (t.name != g.name) {
                        continue;
                    }
                    if (written && i < written->size()) {
                        return (*written)[i];
                    }
                    if (g.default_type) {
                        return bound_signature_type(*g.default_type, param->type, *owner, span,
                                                    bound);
                    }
                }
                return bound_signature_type(t, param->type, *owner, span, bound);
            }
            if (!t.element) {
                return bound_signature_type(t, param->type, *owner, span, bound);
            }
            if (t.signature_leaf()) { // H9.3d: `(extern C fn(void*?))?` keeps its params
                return t.map_signature(defaults);
            }
            auto element = defaults(*t.element);
            if (aborted()) {
                return Type{};
            }
            if (t.form == Type::Result) {
                auto error = defaults(*t.error);
                if (aborted()) {
                    return Type{};
                }
                return Type::result(std::move(element), std::move(error));
            }
            if (t.form == Type::Array) {
                return rebuild_array_type(std::move(element), t);
            }
            return Type::compose(t.form, std::move(element));
        };
        for (const auto& p : requirement->parameters) {
            auto copy = p;
            copy.type = defaults(p.type);
            if (aborted()) {
                return nullptr;
            }
            f->parameters.push_back(std::move(copy));
        }
        if (requirement->async_function) {
            const bool op_borrows =
                bound && AsyncRequirementBorrows(program, owner, *bound, *requirement);
            f->result = projection_type(param->type, requirement->name + ".Op", op_borrows);
        } else {
            f->result =
                bound_signature_type(requirement->result, param->type, *owner, span, bound);
            if (aborted()) {
                return nullptr;
            }
        }
    }
    // c7 slice 4: a returned borrow (`index(self: &Self, ..): &Self.Output`) comes from
    // the requirement's `from` or its borrowed receiver, like a module fn's (E0204 rule).
    requirement_borrow_sources(*f, *requirement);
    // DF.3b slice 8 (D770): a `Self.X` (X `ref`) result of a `&Self` / `&mut Self` receiver
    // lies in the loans the receiver's referent holds: D761 makes every impl `from
    // self.field` (never the receiver borrow), so two live items need no receiver loan.
    if (!requirement->async_function && f->borrow_source == 0 && f->receiver &&
        !f->borrow_sources_more && f->parameters[0].type.reference() &&
        f->parameters[0].type.element->form == Type::Parameter &&
        carried_projection(f->result, f->parameters[0].type.element->name.str())) {
        f->borrow_carried = true;
    }
    f->replaces_parameters.assign(f->parameters.size(), false);
    links_.RecordRequirement(f.get(), owner, requirement);
    slot = std::move(f);
    return slot.get();
}
// R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
// interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
// receiver, no generics of its own, no other `Self` in the signature.
std::string Checker::dyn_refusal(const Function& r) {
    if (r.async_function) {
        return "is `async fn` (returns an unboxed operation type per implementor; "
               "use a generic bound or `std::task::erased::ErasedOp`)";
    }
    if (r.parameters.empty() || r.parameters[0].name != "self") {
        return "has no `self` receiver (call it on a type: `T.Iface." + r.name + "(..)`)";
    }
    const auto& receiver = r.parameters[0].type;
    if (!receiver.reference() || !receiver.element || receiver.element->form != Type::Named ||
        receiver.element->name != "Self") {
        return "takes `self` by value (an interface reference only borrows)";
    }
    if (!r.generics.empty()) {
        return "is generic";
    }
    for (size_t i = 1; i < r.parameters.size(); ++i) {
        if (MentionsRequirementSelf(r.parameters[i].type)) {
            return "mentions `Self` in a parameter";
        }
    }
    if (MentionsRequirementSelf(r.result)) {
        return "returns `Self`";
    }
    return {};
}
Unit& Checker::interface_unit(const Interface& interface) {
    for (auto& u : program.units) {
        if (u->module.name == interface.module_name) {
            return *u;
        }
    }
    std::fputs("internal error: interface without a module\n", stderr);
    std::fflush(stderr);
    std::abort();
}
// R4d d1: the synthetic callee of `r.m(..)` with `r: &I` / `&mut I` (a dynamic call through
// the vtable slot of requirement `m`); its receiver parameter is the receiver's own type.
Function* Checker::dyn_method(const Type& receiver, const std::string& name, Span span) {
    if (receiver.element->fn_interface()) {
        fail_nonthrowing(s, "E0102",
                         display(receiver) + " has no method '" + name +
                             "'; call the closure as `f(..)`",
                         span);
        return nullptr;
    }
    const Interface* interface = InterfaceOf(program, *receiver.element);
    if (!interface) {
        std::fputs("internal error: interface reference without an interface\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    const Function* requirement = nullptr;
    int slot = -1;
    for (size_t i = 0; i < interface->requirements.size(); ++i) {
        if (interface->requirements[i].name == name) {
            requirement = &interface->requirements[i];
            slot = static_cast<int>(i);
        }
    }
    const std::string shown = display(*receiver.element);
    if (!requirement) {
        fail_nonthrowing(s, "E0102", "interface '" + shown + "' has no method '" + name + "'",
                         span);
        return nullptr;
    }
    if (const auto why = dyn_refusal(*requirement); !why.empty()) {
        fail_nonthrowing(s, "E0421",
                         "method '" + name + "' of interface '" + shown + "' " + why +
                             ", so it is not callable through `&" + shown +
                             "` (spec 11 Object safety)",
                         span);
        return nullptr;
    }
    if (requirement->parameters[0].type.form == Type::MutableReference &&
        receiver.form != Type::MutableReference) {
        fail_nonthrowing(s, "E0102",
                         "method '" + name + "' takes `self: &mut Self`; call it through `&mut " +
                             shown + "`",
                         span);
        return nullptr;
    }
    for (const auto& made : dyn_methods) {
        if (made->dyn_interface == interface && made->dyn_slot == slot &&
            made->parameters[0].type == receiver) {
            return made.get(); // hints and the checked call share one callee
        }
    }
    auto f = std::make_unique<Function>();
    f->name = shown + '.' + name;
    f->dyn_interface = interface;
    f->dyn_slot = slot;
    f->span = requirement->span;
    f->receiver = true;
    f->unsafe_function = requirement->unsafe_function;
    f->public_symbol = true;
    {
        const auto* scope = ActiveTypeParameters(program);
        SetActiveTypeParameters(program, nullptr);
        struct Restore {
            Program& program;
            const std::vector<GenericParam>* scope;
            ~Restore() {
                SetActiveTypeParameters(program, scope);
            }
        } restore{program, scope};
        Unit& owner = interface_unit(*interface);
        for (size_t i = 0; i < requirement->parameters.size(); ++i) {
            auto copy = requirement->parameters[i];
            copy.type = i == 0 ? receiver : ResolveType(program, owner, copy.type, span);
            if (aborted()) {
                return nullptr;
            }
            f->parameters.push_back(std::move(copy));
        }
        f->result = ResolveType(program, owner, requirement->result, span);
        if (aborted()) {
            return nullptr;
        }
    }
    requirement_borrow_sources(*f, *requirement);
    f->replaces_parameters.assign(f->parameters.size(), false);
    // Hover / go-to-definition link the dynamic call to the requirement, like a bound call.
    links_.RecordRequirement(f.get(), &interface_unit(*interface), requirement);
    dyn_methods.push_back(std::move(f));
    return dyn_methods.back().get();
}
// A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
Function* Checker::any_method(const Type& receiver, const std::string& name, Span span) {
    return receiver.interface_reference() ? dyn_method(receiver, name, span)
                                          : find_method(receiver, name, span);
}
// CI.3 (D-CI3-2): `v.f(..)`'s callee: a method `f` first; with none, a field `f` of
// fn-pointer type (`*field`, the call goes through it like `(v.f)(..)`).
Function* Checker::method_or_field(const Type& receiver, const std::string& name, Span span,
                          const Field** field, bool fail_missing) {
    *field = nullptr;
    // A hint sees the original &&I. The checked call already reads the inner
    // interface reference before lookup, so use the same dynamic method here.
    if (receiver.form == Type::SharedReference && receiver.element &&
        receiver.element->form == Type::SharedReference &&
        receiver.element->interface_reference()) {
        return dyn_method(*receiver.element, name, span);
    }
    if (receiver.interface_reference()) {
        return dyn_method(receiver, name, span);
    }
    if (is_owned_interface_type(receiver) && !receiver.owned_closure()) {
        return dyn_method(Type::compose(Type::MutableReference, *receiver.element), name, span);
    }
    struct Restore {
        const Field**& probe;
        const Field** saved;
        ~Restore() {
            probe = saved;
        }
    } restore{callable_field_probe, callable_field_probe};
    callable_field_probe = field;
    Function* f = find_method(receiver, name, span, fail_missing);
    if (f) {
        *field = nullptr;
    }
    return f;
}
// R4d d3 slice 3 (D748): `&c` / `&mut c` of a capturing closure -> `&Fn(A): R` /
// `&mut FnMut(A): R`: a d1 Cast whose one-slot vtable holds the closure's fn (it takes the
// env pointer first, so the data pointer is its `$env`). Loans: the Cast passes its source's
// through like any `&I` (src/borrow), so the env stays borrowed while the ref lives.
void Checker::fn_interface_coercion(E& e, const Type& target) {
    const Type& sig = *target.element;
    const Type concrete = e->type.fn_pointer() ? e->type : *e->type.element;
    const std::string mismatch = "expected " + display(target) + ", found " + display(e->type);
    const auto found = program.structures->find(concrete.name.str());
    const auto same_signature = [&](const std::vector<Type>& params, const Type& returns) {
        bool same = params.size() == sig.params->size() && returns == *sig.element;
        for (size_t i = 0; same && i < params.size(); ++i) {
            same = params[i] == (*sig.params)[i];
        }
        if (!same) {
            fail_nonthrowing(s, "E0423", mismatch + ": the signature differs", e->span);
            return;
        }
    };
    const auto erased_cast = [&](std::string_view link) {
        auto cast = make_expr();
        cast->kind = Expr::Cast;
        cast->type = target;
        cast->cast_type = target;
        cast->span = e->span;
        cast->link_name = link;
        // A `&mut` place (`f: &mut F` passed on) is not copyable: reborrow it as `&mut *f`
        // like any `&mut` argument, so the source stays usable after the call.
        if (e->type.form == Type::MutableReference &&
            (e->kind == Expr::Name || (e->kind == Expr::Member && e->is_place))) {
            auto dereference = make_expr();
            dereference->kind = Expr::Dereference;
            dereference->span = e->span;
            dereference->type = *e->type.element;
            dereference->is_place = true;
            dereference->mutable_place = true;
            const Type reference = e->type;
            dereference->args.push_back(std::move(e));
            auto borrow = make_expr();
            borrow->kind = Expr::Borrow;
            borrow->text = "&mut";
            borrow->span = dereference->span;
            borrow->type = reference;
            borrow->args.push_back(std::move(dereference));
            e = std::move(borrow);
        }
        cast->args.push_back(std::move(e));
        e = std::move(cast);
    };
    const auto exclusive = [&] {
        if (target.form == Type::MutableReference && e->type.form != Type::MutableReference) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": a shared reference cannot give exclusive access",
                             e->span);
            return;
        }
    };
    const auto check_transfer = [&](const Type& checked) {
        if (sig.fn_interface_transfer() &&
            !MarkerType(program, checked, MarkerKind::kTransfer)) {
            const std::string tail =
                MarkerFailureTail(program, checked, MarkerKind::kTransfer);
            fail_nonthrowing(s, "E0423",
                             mismatch + ": closure captures do not implement `Transfer`" +
                                 (tail.empty() ? std::string{} : " (" + tail + ")"),
                             e->span);
            return;
        }
    };
    // Borrow an already erased owner just like a direct call (D753). The Cast keeps
    // the loan on the owner and loads its {env, vtable} pair without moving the box.
    if (concrete.owned_closure() && target.reference()) {
        const auto& owned = *concrete.element;
        if (owned.fn_interface_once() && !sig.fn_interface_once()) {
            fail_nonthrowing(
                s, "E0423", mismatch + ": FnOnce consumes its closure; pass it by value", e->span);
            return;
        }
        if (owned.fn_interface_mutable() && !sig.fn_interface_mutable() &&
            !sig.fn_interface_once()) {
            fail_nonthrowing(
                s, "E0423", mismatch + ": FnMut needs exclusive access; use `&mut FnMut(..)`",
                e->span);
            return;
        }
        exclusive();
        if (aborted()) {
            return;
        }
        same_signature(*owned.params, *owned.element);
        if (aborted()) {
            return;
        }
        if (sig.fn_interface_transfer() && !owned.fn_interface_transfer()) {
            fail_nonthrowing(s, "E0423", mismatch + ": the closure does not implement `Transfer`",
                             e->span);
            return;
        }
        if (sig.fn_interface_once()) {
            if (e->kind != Expr::Borrow || e->args.empty() ||
                (e->args[0]->kind != Expr::Name && e->args[0]->kind != Expr::Temporary) ||
                e->args[0]->symbol < 0) {
                fail_nonthrowing(s, "E0423",
                                 mismatch + ": coerce directly from a closure binding (`&mut f`)",
                                 e->span);
                return;
            }
            erased_cast(ref_once_vtable);
            e->field_names = {owned.fn_interface_once() ? "1" : "0"};
            return;
        }
        erased_cast({});
        return;
    }
    // d3 slice 6 (D754): a bounded `&F` / `&mut F` -> `&Fn` / `&mut FnMut`. The vtable
    // depends on F, so the Cast stays open (empty link_name) and each instance fills it
    // (Instantiator::fn_vtable).
    if (concrete.form == Type::Parameter && fn_bounded(concrete)) {
        const auto& bound = *fn_bounded(concrete);
        if (target.form == Type::Owner || bound.fn_bound_once ||
            (bound.fn_bound_mutable && !sig.fn_interface_mutable())) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": a `" + concrete.name.str() + ": " +
                                 (bound.fn_bound_once ? "FnOnce" : "FnMut") +
                                 "` parameter may need exclusive or consuming access; take it as `" +
                                 (bound.fn_bound_once ? "f: F` and call it" : "&mut FnMut(..)`"),
                             e->span);
            return;
        }
        exclusive();
        if (aborted()) {
            return;
        }
        same_signature(*bound.fn_signature->params, *bound.fn_signature->element);
        if (aborted()) {
            return;
        }
        if (sig.fn_interface_transfer() && !bound.transfer_bound) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": parameter `" + concrete.name.str() +
                                 "` lacks `+ Transfer`",
                             e->span);
            return;
        }
        erased_cast({});
        return;
    }
    // SA.9: a native `fn(A): R` pointer conforms to `Fn(A): R` (fn_conformance), so `&p` is
    // an `&Fn(A): R` like any `&I` of a conforming type. Its vtable (D754): the data
    // pointer is the pointer's slot; lowering emits a thunk (Backend::GetPointerThunk)
    // that loads it and calls through it.
    if (concrete.fn_pointer()) {
        if (concrete.c_fn_pointer()) {
            fail_nonthrowing(s, "E0423",
                             mismatch +
                                 ": an `extern C fn(..)` pointer does not conform to `Fn`; call it in "
                                 "`unsafe`",
                             e->span);
            return;
        }
        if (target.form == Type::Owner) {
            same_signature(*concrete.params, *concrete.element);
            if (aborted()) {
                return;
            }
            if (e->kind == Expr::Name && e->symbol == -1 && !e->link_name.Empty()) {
                const InternedString target_link = e->link_name;
                erased_cast(static_fn_vtable);
                e->field_names = {target_link};
            } else {
                erased_cast(owned_fn_pointer_vtable);
            }
            return;
        }
        exclusive();
        if (aborted()) {
            return;
        }
        same_signature(*concrete.params, *concrete.element);
        if (aborted()) {
            return;
        }
        erased_cast(fn_pointer_vtable);
        return;
    }
    if (concrete.form != Type::Named || found == program.structures->end() ||
        !found->second->closure) {
        fail_nonthrowing(s, "E0423",
                         mismatch + ": only a closure or a `fn(..)` pointer conforms to " +
                             display(target),
                         e->span);
        return;
    }
    exclusive();
    if (aborted()) {
        return;
    }
    check_transfer(concrete);
    if (aborted()) {
        return;
    }
    const Function& closure = *found->second->closure;
    // d4 slice 4 (D756): a body-FnOnce env meets `own FnOnce(..)` (lowering's GetOnceThunk
    // loads the env from the box as slot 0); every other target needs repeat calls.
    if (found->second->closure_once && !sig.fn_interface_once()) {
        fail_nonthrowing(
            s, "E0423",
            mismatch + ": the closure moves a capture out (FnOnce); call it directly", e->span);
        return;
    }
    if (found->second->closure_mutable && !sig.fn_interface_mutable() &&
        !sig.fn_interface_once()) {
        fail_nonthrowing(s, "E0423",
                         mismatch + ": the closure mutates its captures (FnMut); take it as `" +
                             (target.form == Type::Owner ? "own" : "&mut") + " FnMut(..)`",
                         e->span);
        return;
    }
    bool same =
        closure.parameters.size() == sig.params->size() + 1 && closure.result == *sig.element;
    for (size_t i = 1; same && i < closure.parameters.size(); ++i) {
        same = closure.parameters[i].type == (*sig.params)[i - 1];
    }
    if (!same) {
        fail_nonthrowing(s, "E0423", mismatch + ": the closure's signature differs", e->span);
        return;
    }
    auto cast = make_expr();
    cast->kind = Expr::Cast;
    cast->type = target;
    cast->cast_type = target;
    cast->span = e->span;
    if (target.form == Type::MutableReference && sig.fn_interface_once()) {
        if (!closure.generics.empty()) {
            fail_nonthrowing(s, "E0901",
                             "`&mut FnOnce(..)` from a generic closure is not implemented",
                             e->span);
            return;
        }
        if (e->kind != Expr::Borrow || e->args.empty() ||
            (e->args[0]->kind != Expr::Name && e->args[0]->kind != Expr::Temporary) ||
            e->args[0]->symbol < 0) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": coerce directly from a closure binding (`&mut f`)",
                             e->span);
            return;
        }
        cast->link_name = ref_once_vtable;
        cast->field_names = {closure.link_name};
        cast->args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    if (!closure.generics.empty()) {
        // d3 slice 7 (D755): a generic closure's vtable names its instance: the Cast stays
        // open and each instance fills it (Instantiator::fn_vtable); d4 slice 4 (D756):
        // `own Fn(..)` too.
        cast->args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    cast->link_name = "crux_vt$" + concrete.name.str() + '$' +
                      sig.name.str().substr(0, sig.name.str().find('('));
    cast->field_names = {closure.link_name};
    cast->args.push_back(std::move(e));
    e = std::move(cast);
}
// R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
// where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
// every capture must be a `[move x]` (or a copied value without loans).
void Checker::boxed_closure(E& e, ExpectedType expected, ExpectedType callback_result) {
    if (expected && expected->owned_closure()) {
        callback_result = expected->element.get();
    }
    {
        const bool prev_owning = std::exchange(owning_closure_context, true);
        struct Restore {
            bool& slot;
            bool prev;
            ~Restore() {
                slot = prev;
            }
        } restore{owning_closure_context, prev_owning};
        expression(e->args[0], {}, callback_result);
    }
    if (aborted()) {
        return;
    }
    // L-DX.4: a capture-free closure needs no heap box; unwrap to its `fn(..)` value so it
    // coerces to `own Fn..` with null env and zero heap allocations.
    if (e->args[0]->type.fn_pointer()) {
        e = std::move(e->args[0]);
        return;
    }
    const Type env = e->args[0]->type;
    const auto found = program.structures->find(env.name.str());
    if (env.form != Type::Named || found == program.structures->end() ||
        !found->second->closure) {
        fail_nonthrowing(s, "E0423",
                         "`new fn ..` boxes a capturing closure's env; a closure that captures "
                         "nothing is a `fn(..)` pointer and needs no box",
                         e->span);
        return;
    }
    std::string borrowed;
    for (const auto& field : found->second->fields) {
        if (field.type.contains_borrow()) {
            borrowed += (borrowed.empty() ? "'" : ", '") + field.name + "'";
        }
    }
    if (!borrowed.empty()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::storage_boxed_capture, e->span,
            "a boxed closure must own its captures (all-owned rule), but it borrows " +
                borrowed + "; move them in with `fn [move x, ..]`",
            "box-closure",
            "Keep the closure local or capture owned data that can leave this scope.");
        if (e->args[0]->span.m_Start < e->args[0]->span.m_End &&
            e->args[0]->span.m_End <= s.m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back(
                {"capture", s.Locate(e->args[0]->span), "this closure borrows " + borrowed});
        }
        record_stop(s, std::move(diagnostic));
        return;
    }
    // Like any other `new`, the box can be dropped without consuming its
    // payload. Check captured fields before erasing the environment.
    if (env.contains_linear()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::linear_storage, e->span,
            "a boxed closure cannot own a linear capture", "box-closure",
            "Consume the value outside the closure and capture only non-linear data.");
        if (e->args[0]->span.m_Start < e->args[0]->span.m_End &&
            e->args[0]->span.m_End <= s.m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back(
                {"capture", s.Locate(e->args[0]->span), "this closure owns a linear value"});
        }
        record_stop(s, std::move(diagnostic));
        return;
    }
    e->type = Type::compose(Type::Owner, env);
}
void Checker::owned_interface_coercion(E& e, const Type& target) {
    const Type concrete = *e->type.element;
    if (concrete.contains_ref_struct()) {
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::storage_owned_ref_struct, e->span,
                           "a ref struct cannot be placed in owned interface storage" +
                               BorrowedInstanceNote(program, concrete),
                           "allocate",
                           "Store an owned value and borrow it locally when needed."));
        return;
    } else if (stores_borrow(concrete)) {
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::storage_owned_borrow, e->span,
                           "owned interface storage cannot contain borrowed references",
                           "allocate",
                           "Store an owned value and borrow it locally when needed."));
        return;
    }
    if (concrete.contains_linear()) {
        std::string message = "a linear value cannot be placed in owned interface storage";
        message += LinearConsumeHint(program, concrete);
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::linear_storage, e->span, std::move(message),
                           "allocate",
                           "Keep this value outside owned interface storage and consume it explicitly."));
        return;
    }
    interface_coercion(e, target);
}
// `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
// data pointer is the box); the source moves into the fat owner.
void Checker::owned_closure_coercion(E& e, const Type& target) {
    if (e->is_place && e->kind == Expr::Name) {
        auto name = make_expr();
        name->kind = Expr::Name;
        name->text = e->text;
        name->span = e->span;
        auto moved = make_expr();
        moved->kind = Expr::Move;
        moved->text = "move";
        moved->span = e->span;
        moved->args.push_back(std::move(name));
        e = std::move(moved);
        expression(e);
        if (aborted()) {
            return;
        }
    }
    fn_interface_coercion(e, target);
}
// R4d d1: `&T` / `&mut T` -> `&I` / `&mut I` for a T implementing I: a Cast carrying the
// (T, I) vtable (link_name) and its slots in requirement order (field_names; "" = a
// requirement not callable through `&I`, D946). Layout: notes history.md#r4-foundations d1.
void Checker::interface_coercion(E& e, const Type& target) {
    const Interface* interface = InterfaceOf(program, *target.element);
    const Type concrete = *e->type.element;
    const std::string shown = display(*target.element);
    if (!interface) {
        std::fputs("internal error: interface reference without an interface\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    if (target.form == Type::MutableReference && e->type.form != Type::MutableReference) {
        fail_nonthrowing(s, "E0102",
                         "expected " + display(target) + ", found " + display(e->type) +
                             ": a shared reference cannot give exclusive access",
                         e->span);
        return;
    }
    if ((concrete.form != Type::Named && concrete.form != Type::Parameter) ||
        !satisfies(concrete, interface)) {
        fail_nonthrowing(s, "E0102",
                         "expected " + display(target) + ", found " + display(e->type) + ": " +
                             display(concrete) + " does not implement " + shown,
                         e->span);
        return;
    }
    auto cast = make_expr();
    cast->kind = Expr::Cast;
    cast->type = target;
    cast->cast_type = target;
    cast->span = e->span;
    cast->dyn_interface = interface;
    // d1b: `&T` with T a type parameter (or an instance naming one) inside a generic body:
    // the instance clone picks the vtable of the substituted type (empty link_name here).
    // field_names marks each slot: "" = not callable through `&I`, "?" = to resolve.
    if (NeedsSubstitution(concrete)) {
        for (const auto& r : interface->requirements) {
            cast->field_names.emplace_back(dyn_refusal(r).empty() ? "?" : "");
        }
        cast->args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    // d1b: a generic instance's slots are its template's methods instantiated with the
    // instance's args (dyn_slot_calls); the vtable symbol names the instance type.
    const std::vector<Type>* instance_args = nullptr;
    if (const auto structure = program.structures->find(concrete.name);
        structure != program.structures->end() && structure->second->instance_of) {
        instance_args = &structure->second->instance_args;
    } else if (const auto enumeration = program.enumerations->find(concrete.name);
               enumeration != program.enumerations->end() && enumeration->second->instance_of) {
        instance_args = &enumeration->second->instance_args;
    }
    std::vector<std::shared_ptr<const InstanceCall>> slot_calls;
    const std::string key = ConformanceKey(program, concrete);
    std::vector<std::string> slots;
    for (const auto& r : interface->requirements) {
        if (!dyn_refusal(r).empty()) {
            slots.emplace_back();
            slot_calls.emplace_back();
            continue;
        }
        const Function* method = nullptr;
        if (auto met = program.conformance_methods.find({interface, key, "", r.name});
            met != program.conformance_methods.end()) {
            method = met->second.first;
        }
        if (!method) {
            method = find_method(concrete, r.name, e->span);
            if (aborted()) {
                return;
            }
        }
        const size_t owner_params = instance_args ? instance_args->size() : 0;
        if (!method || method->link_name.empty() || method->generics.size() != owner_params ||
            (instance_args && !method->generics.empty() &&
             method->owner_generics != owner_params)) {
            fail_nonthrowing(s, "E0901",
                             "method '" + r.name + "' of " + display(concrete) + " for `&" +
                                 shown +
                                 "` is not implemented yet (a default body or a built-in operator)",
                             e->span);
            return;
        }
        if (method->generics.empty()) {
            slots.push_back(method->link_name);
            slot_calls.emplace_back();
            continue;
        }
        auto call = std::make_shared<InstanceCall>();
        call->generic = method;
        call->args = *instance_args;
        slots.push_back(instance_link_name(method->link_name, call->args));
        slot_calls.push_back(std::move(call));
    }
    cast->link_name = "crux_vt$" + (instance_args ? concrete.name.str() : key) + '$' +
                      interface->module_name + '.' + interface->name;
    cast->field_names = std::move(slots);
    if (std::ranges::any_of(slot_calls, [](const auto& c) { return c != nullptr; })) {
        const EffectCaptureScope fx_scope(program);
        if (auto effect = fx_scope.Recorder()) {
            effect->DynamicCall(*interface, concrete, slot_calls);
        }
        cast->dyn_slot_calls =
            std::make_shared<const std::vector<std::shared_ptr<const InstanceCall>>>(
                std::move(slot_calls));
    }
    cast->args.push_back(std::move(e));
    e = std::move(cast);
}

}  // namespace Agni

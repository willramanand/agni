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
    if (want.m_Form == Type::Form::Named && want.m_Name == "Self") {
        return self;
    }
    if (want.m_Form == Type::Form::Named && want.m_Name.StartsWith("Self.")) {
        // D475: `Self.Name` on a parameter `T` is the projection `T.Name` (the interface
        // check already proved Name is one of its associated types).
        const auto name = want.m_Name.Str().substr(5);
        if (name == "Output" && OutputIsSelf(program, bound)) {
            return self; // D740: an operator bound's Output is T
        }
        if (name.ends_with(".Op") && bound) {
            const auto method = std::string_view(name).substr(0, name.size() - 3);
            for (const auto& r : bound->m_Requirements) {
                if (r.m_Name == method && r.m_AsyncFunction) {
                    return projection_type(
                        self, name, AsyncRequirementBorrows(program, &owner, *bound, r));
                }
            }
        }
        const bool borrows = bound && std::ranges::any_of(bound->m_Types, [&](const auto& a) {
                                 return a.m_Name == name && a.m_Ref;
                             });
        const bool copies = bound && std::ranges::any_of(bound->m_Types, [&](const auto& a) {
                                return a.m_Name == name && associated_copies(a);
                            });
        bool plain_proj = false;
        bool share_proj = false;
        bool transfer_proj = false;
        bool reload_safe_proj = false;
        if (bound) {
            for (const auto& a : bound->m_Types) {
                if (a.m_Name != name) {
                    continue;
                }
                if (const auto* b = AssociatedTypeBound(program, owner, a)) {
                    plain_proj = plain_proj || b->m_PlainBound;
                    share_proj = share_proj || b->m_ShareBound;
                    transfer_proj = transfer_proj || b->m_TransferBound;
                    reload_safe_proj = reload_safe_proj || b->m_ReloadSafeBound;
                }
                if (aborted()) {
                    return Type{};
                }
            }
        }
        return projection_type(self, name, borrows, copies, plain_proj, share_proj,
                               transfer_proj, reload_safe_proj);
    }
    if (want.m_Form == Type::Form::Named && want.m_Args && MentionsRequirementSelf(want)) {
        auto out = ResolveSelfArgs(program, owner, bound, want, self,
                                   span); // `Poll<Self.Output>`
        return aborted() ? Type{} : out;
    }
    if (want.m_Form == Type::Form::Named || !(want.m_Element && MentionsRequirementSelf(want))) {
        auto out = ResolveType(program, owner, want, span);
        return aborted() ? Type{} : out;
    }
    auto element = bound_signature_type(*want.m_Element, self, owner, span, bound);
    if (aborted()) {
        return Type{};
    }
    if (want.m_Form == Type::Form::Result) {
        auto error = bound_signature_type(*want.m_Error, self, owner, span, bound);
        if (aborted()) {
            return Type{};
        }
        return Type::Result(std::move(element), std::move(error));
    }
    if (want.m_Form == Type::Form::Array) {
        // RF2.d.7 (F-047): `Slice<Self.Item>` / `Self.Item[N]` (requirement_type refused a
        // bare `Self` element); the length folds in the interface's unit.
        if (want.m_Length != Type::k_Unsized && want.m_LengthExpr) {
            auto out = ResolveArrayType(program, owner, std::move(element), *want.m_LengthExpr,
                                        nullptr);
            return aborted() ? Type{} : out;
        }
        return Type::Array(std::move(element), want.m_Length);
    }
    return Type::Compose(want.m_Form, std::move(element));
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
    if (result.m_Form == Type::Form::Optional && result.m_Element) {
        return carried_projection(*result.m_Element, param);
    }
    const auto parts = projection_parts(result);
    return parts && parts->first == param && result.BorrowParameter();
}
void Checker::requirement_borrow_sources(Function& f, const Function& requirement) {
    if (!f.m_Result.ContainsBorrow() && !requirement.m_AsyncFunction) {
        return;
    }
    const auto index_of = [&](const std::string& name) -> std::optional<size_t> {
        for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
            if (f.m_Parameters[i].m_Name == name) {
                return i;
            }
        }
        return std::nullopt;
    };
    if (!requirement.m_BorrowFrom.empty()) {
        f.m_BorrowSource = index_of(requirement.m_BorrowFrom);
        std::vector<size_t> more;
        for (const auto& name : requirement.m_BorrowFromMore) {
            if (const auto i = index_of(name)) {
                more.push_back(*i);
            }
        }
        if (!more.empty()) {
            f.m_BorrowSourcesMore =
                std::make_shared<const std::vector<size_t>>(std::move(more));
        }
    }
    if (f.m_BorrowSource) {
        return;
    }
    // L-OWN.7: without `from`, methods default to `self` (except async requirements, whose
    // operation frame holds every borrowed input), and non-receiver requirements default to
    // the union of all borrowed parameters.
    if (!requirement.m_AsyncFunction && f.m_Receiver && !f.m_Parameters.empty() &&
        f.m_Parameters[0].m_Type.ContainsBorrow()) {
        f.m_BorrowSource = 0;
        return;
    }
    std::vector<size_t> more;
    for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
        if (f.m_Parameters[i].m_Type.ContainsBorrow()) {
            if (!f.m_BorrowSource) {
                f.m_BorrowSource = i;
            } else {
                more.push_back(i);
            }
        }
    }
    if (!more.empty()) {
        f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
    }
}
// `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
// and two bounds giving an unqualified `T.name` / `x.name` are E0416.
Function* Checker::bound_method(const Type& type, const std::string& name, Span span,
                       const std::string* qualified, bool fail_missing) {
    const GenericParam* param = nullptr;
    for (auto it = const_for_params.rbegin(); it != const_for_params.rend(); ++it) {
        if ((*it)->m_Name == type.m_Name) {
            param = *it;
            break;
        }
    }
    if (!param && current_function) {
        EachNamedParameter(&current_function->m_Generics, type.m_Name.Str(),
                             [&](const GenericParam& p) { param = &p; });
    }
    if (!param) {
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102", "type parameter '" + type.m_Name + "' has no methods here",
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
    for (size_t j = 0; j < param->m_Interfaces.size(); ++j) {
        const auto& [unit_of, interface] = param->m_Interfaces[j];
        if (qualified && interface->m_Name != interface_name) {
            continue;
        }
        named = true;
        for (const auto& r : interface->m_Requirements) {
            if (r.m_Name != name) {
                continue;
            }
            if (requirement) {
                // R4-1 slice 2: one rule for `T.name(..)` and `x.name(..)` (old value form:
                // E0101 "rename one"); the qualified calls take the receiver as an argument.
                std::string message = "bounds of '";
                message.append(param->m_Name).append("' declare '").append(name);
                message.append("' more than once; call '").append(param->m_Name).append(".");
                message.append(bound->m_Name).append(".").append(name).append("(..)' or '");
                message.append(param->m_Name).append(".").append(interface->m_Name);
                message.append(".").append(name).append("(..)'");
                fail_nonthrowing(s, "E0416", message, span);
                return nullptr;
            }
            requirement = &r;
            bound = interface;
            owner = unit_of;
            written = j < param->m_InterfaceArgs.size() ? &param->m_InterfaceArgs[j] : nullptr;
        }
    }
    if (qualified && !named) {
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102",
                         "type parameter '" + param->m_Name + "' has no bound '" + interface_name +
                             "'",
                         span);
        return nullptr;
    }
    if (!requirement) {
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102",
                         "type parameter '" + param->m_Name + "' has no method '" + name +
                             "': add a bound whose interface declares it",
                         span);
        return nullptr;
    }
    auto f = std::make_unique<Function>();
    f->m_Name = param->m_Name + '.' + (qualified ? *qualified : name);
    f->m_LinkName = "crux_bound$" + module.m_Name + '$' + param->m_Name + '$' + name;
    f->m_BoundInterface = bound;
    if (written && !written->empty()) {
        f->m_BoundArguments = std::make_shared<const std::vector<Type>>(*written);
    }
    f->m_Span = requirement->m_Span;
    f->m_Receiver = !requirement->m_Parameters.empty() && requirement->m_Parameters[0].m_Name == "self";
    f->m_UnsafeFunction = requirement->m_UnsafeFunction;
    f->m_PublicSymbol = true;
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
                bound->m_Generics, [&](const GenericParam& g) { return t.m_Name == g.m_Name; });
            return named || (t.m_Element && names_generic(*t.m_Element)) ||
                   (t.m_Error && names_generic(*t.m_Error)) ||
                   (t.m_Params && std::ranges::any_of(*t.m_Params, names_generic)) ||
                   (t.m_Args && std::ranges::any_of(*t.m_Args, [&](const TypeArgument& a) {
                        return names_generic(a.m_Type);
                    }));
        };
        std::function<Type(const Type&)> defaults = [&](const Type& t) -> Type {
            if (t.m_Form != Type::Form::Named && !names_generic(t)) {
                return bound_signature_type(t, param->m_Type, *owner, span, bound);
            }
            if (t.m_Form == Type::Form::Named) {
                for (size_t i = 0; i < bound->m_Generics.size(); ++i) {
                    const auto& g = bound->m_Generics[i];
                    if (t.m_Name != g.m_Name) {
                        continue;
                    }
                    if (written && i < written->size()) {
                        return (*written)[i];
                    }
                    if (g.m_DefaultType) {
                        return bound_signature_type(*g.m_DefaultType, param->m_Type, *owner, span,
                                                    bound);
                    }
                }
                return bound_signature_type(t, param->m_Type, *owner, span, bound);
            }
            if (!t.m_Element) {
                return bound_signature_type(t, param->m_Type, *owner, span, bound);
            }
            if (t.SignatureLeaf()) { // H9.3d: `(extern C fn(void*?))?` keeps its params
                return t.MapSignature(defaults);
            }
            auto element = defaults(*t.m_Element);
            if (aborted()) {
                return Type{};
            }
            if (t.m_Form == Type::Form::Result) {
                auto error = defaults(*t.m_Error);
                if (aborted()) {
                    return Type{};
                }
                return Type::Result(std::move(element), std::move(error));
            }
            if (t.m_Form == Type::Form::Array) {
                return rebuild_array_type(std::move(element), t);
            }
            return Type::Compose(t.m_Form, std::move(element));
        };
        for (const auto& p : requirement->m_Parameters) {
            auto copy = p;
            copy.m_Type = defaults(p.m_Type);
            if (aborted()) {
                return nullptr;
            }
            f->m_Parameters.push_back(std::move(copy));
        }
        if (requirement->m_AsyncFunction) {
            const bool op_borrows =
                bound && AsyncRequirementBorrows(program, owner, *bound, *requirement);
            f->m_Result = projection_type(param->m_Type, requirement->m_Name + ".Op", op_borrows);
        } else {
            f->m_Result =
                bound_signature_type(requirement->m_Result, param->m_Type, *owner, span, bound);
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
    if (!requirement->m_AsyncFunction && f->m_BorrowSource == 0 && f->m_Receiver &&
        !f->m_BorrowSourcesMore && f->m_Parameters[0].m_Type.Reference() &&
        f->m_Parameters[0].m_Type.m_Element->m_Form == Type::Form::Parameter &&
        carried_projection(f->m_Result, f->m_Parameters[0].m_Type.m_Element->m_Name.Str())) {
        f->m_BorrowCarried = true;
    }
    f->m_ReplacesParameters.assign(f->m_Parameters.size(), false);
    links_.RecordRequirement(f.get(), owner, requirement);
    slot = std::move(f);
    return slot.get();
}
// R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
// interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
// receiver, no generics of its own, no other `Self` in the signature.
std::string Checker::dyn_refusal(const Function& r) {
    if (r.m_AsyncFunction) {
        return "is `async fn` (returns an unboxed operation type per implementor; "
               "use a generic bound or `std::task::erased::ErasedOp`)";
    }
    if (r.m_Parameters.empty() || r.m_Parameters[0].m_Name != "self") {
        return "has no `self` receiver (call it on a type: `T.Iface." + r.m_Name + "(..)`)";
    }
    const auto& receiver = r.m_Parameters[0].m_Type;
    if (!receiver.Reference() || !receiver.m_Element || receiver.m_Element->m_Form != Type::Form::Named ||
        receiver.m_Element->m_Name != "Self") {
        return "takes `self` by value (an interface reference only borrows)";
    }
    if (!r.m_Generics.empty()) {
        return "is generic";
    }
    for (size_t i = 1; i < r.m_Parameters.size(); ++i) {
        if (MentionsRequirementSelf(r.m_Parameters[i].m_Type)) {
            return "mentions `Self` in a parameter";
        }
    }
    if (MentionsRequirementSelf(r.m_Result)) {
        return "returns `Self`";
    }
    return {};
}
Unit& Checker::interface_unit(const Interface& interface) {
    for (auto& u : program.m_Units) {
        if (u->m_Module.m_Name == interface.m_ModuleName) {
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
    if (receiver.m_Element->FnInterface()) {
        fail_nonthrowing(s, "E0102",
                         display(receiver) + " has no method '" + name +
                             "'; call the closure as `f(..)`",
                         span);
        return nullptr;
    }
    const Interface* interface = InterfaceOf(program, *receiver.m_Element);
    if (!interface) {
        std::fputs("internal error: interface reference without an interface\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    const Function* requirement = nullptr;
    int slot = -1;
    for (size_t i = 0; i < interface->m_Requirements.size(); ++i) {
        if (interface->m_Requirements[i].m_Name == name) {
            requirement = &interface->m_Requirements[i];
            slot = static_cast<int>(i);
        }
    }
    const std::string shown = display(*receiver.m_Element);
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
    if (requirement->m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference &&
        receiver.m_Form != Type::Form::MutableReference) {
        fail_nonthrowing(s, "E0102",
                         "method '" + name + "' takes `self: &mut Self`; call it through `&mut " +
                             shown + "`",
                         span);
        return nullptr;
    }
    for (const auto& made : dyn_methods) {
        if (made->m_DynInterface == interface && made->m_DynSlot == slot &&
            made->m_Parameters[0].m_Type == receiver) {
            return made.get(); // hints and the checked call share one callee
        }
    }
    auto f = std::make_unique<Function>();
    f->m_Name = shown + '.' + name;
    f->m_DynInterface = interface;
    f->m_DynSlot = slot;
    f->m_Span = requirement->m_Span;
    f->m_Receiver = true;
    f->m_UnsafeFunction = requirement->m_UnsafeFunction;
    f->m_PublicSymbol = true;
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
        for (size_t i = 0; i < requirement->m_Parameters.size(); ++i) {
            auto copy = requirement->m_Parameters[i];
            copy.m_Type = i == 0 ? receiver : ResolveType(program, owner, copy.m_Type, span);
            if (aborted()) {
                return nullptr;
            }
            f->m_Parameters.push_back(std::move(copy));
        }
        f->m_Result = ResolveType(program, owner, requirement->m_Result, span);
        if (aborted()) {
            return nullptr;
        }
    }
    requirement_borrow_sources(*f, *requirement);
    f->m_ReplacesParameters.assign(f->m_Parameters.size(), false);
    // Hover / go-to-definition link the dynamic call to the requirement, like a bound call.
    links_.RecordRequirement(f.get(), &interface_unit(*interface), requirement);
    dyn_methods.push_back(std::move(f));
    return dyn_methods.back().get();
}
// A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
Function* Checker::any_method(const Type& receiver, const std::string& name, Span span) {
    return receiver.InterfaceReference() ? dyn_method(receiver, name, span)
                                          : find_method(receiver, name, span);
}
// CI.3 (D-CI3-2): `v.f(..)`'s callee: a method `f` first; with none, a field `f` of
// fn-pointer type (`*field`, the call goes through it like `(v.f)(..)`).
Function* Checker::method_or_field(const Type& receiver, const std::string& name, Span span,
                          const Field** field, bool fail_missing) {
    *field = nullptr;
    // A hint sees the original &&I. The checked call already reads the inner
    // interface reference before lookup, so use the same dynamic method here.
    if (receiver.m_Form == Type::Form::SharedReference && receiver.m_Element &&
        receiver.m_Element->m_Form == Type::Form::SharedReference &&
        receiver.m_Element->InterfaceReference()) {
        return dyn_method(*receiver.m_Element, name, span);
    }
    if (receiver.InterfaceReference()) {
        return dyn_method(receiver, name, span);
    }
    if (IsOwnedInterfaceType(receiver) && !receiver.OwnedClosure()) {
        return dyn_method(Type::Compose(Type::Form::MutableReference, *receiver.m_Element), name, span);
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
    const Type& sig = *target.m_Element;
    const Type concrete = e->m_Type.FnPointer() ? e->m_Type : *e->m_Type.m_Element;
    const std::string mismatch = "expected " + display(target) + ", found " + display(e->m_Type);
    const auto found = program.m_Structures->find(concrete.m_Name.Str());
    const auto same_signature = [&](const std::vector<Type>& params, const Type& returns) {
        bool same = params.size() == sig.m_Params->size() && returns == *sig.m_Element;
        for (size_t i = 0; same && i < params.size(); ++i) {
            same = params[i] == (*sig.m_Params)[i];
        }
        if (!same) {
            fail_nonthrowing(s, "E0423", mismatch + ": the signature differs", e->m_Span);
            return;
        }
    };
    const auto erased_cast = [&](std::string_view link) {
        auto cast = make_expr();
        cast->m_Kind = Expr::Kind::Cast;
        cast->m_Type = target;
        cast->m_CastType = target;
        cast->m_Span = e->m_Span;
        cast->m_LinkName = link;
        // A `&mut` place (`f: &mut F` passed on) is not copyable: reborrow it as `&mut *f`
        // like any `&mut` argument, so the source stays usable after the call.
        if (e->m_Type.m_Form == Type::Form::MutableReference &&
            (e->m_Kind == Expr::Kind::Name || (e->m_Kind == Expr::Kind::Member && e->m_IsPlace))) {
            auto dereference = make_expr();
            dereference->m_Kind = Expr::Kind::Dereference;
            dereference->m_Span = e->m_Span;
            dereference->m_Type = *e->m_Type.m_Element;
            dereference->m_IsPlace = true;
            dereference->m_MutablePlace = true;
            const Type reference = e->m_Type;
            dereference->m_Args.push_back(std::move(e));
            auto borrow = make_expr();
            borrow->m_Kind = Expr::Kind::Borrow;
            borrow->m_Text = "&mut";
            borrow->m_Span = dereference->m_Span;
            borrow->m_Type = reference;
            borrow->m_Args.push_back(std::move(dereference));
            e = std::move(borrow);
        }
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
    };
    const auto exclusive = [&] {
        if (target.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": a shared reference cannot give exclusive access",
                             e->m_Span);
            return;
        }
    };
    const auto check_transfer = [&](const Type& checked) {
        if (sig.FnInterfaceTransfer() &&
            !MarkerType(program, checked, MarkerKind::kTransfer)) {
            const std::string tail =
                MarkerFailureTail(program, checked, MarkerKind::kTransfer);
            fail_nonthrowing(s, "E0423",
                             mismatch + ": closure captures do not implement `Transfer`" +
                                 (tail.empty() ? std::string{} : " (" + tail + ")"),
                             e->m_Span);
            return;
        }
    };
    // Borrow an already erased owner just like a direct call (D753). The Cast keeps
    // the loan on the owner and loads its {env, vtable} pair without moving the box.
    if (concrete.OwnedClosure() && target.Reference()) {
        const auto& owned = *concrete.m_Element;
        if (owned.FnInterfaceOnce() && !sig.FnInterfaceOnce()) {
            fail_nonthrowing(
                s, "E0423", mismatch + ": FnOnce consumes its closure; pass it by value", e->m_Span);
            return;
        }
        if (owned.FnInterfaceMutable() && !sig.FnInterfaceMutable() &&
            !sig.FnInterfaceOnce()) {
            fail_nonthrowing(
                s, "E0423", mismatch + ": FnMut needs exclusive access; use `&mut FnMut(..)`",
                e->m_Span);
            return;
        }
        exclusive();
        if (aborted()) {
            return;
        }
        same_signature(*owned.m_Params, *owned.m_Element);
        if (aborted()) {
            return;
        }
        if (sig.FnInterfaceTransfer() && !owned.FnInterfaceTransfer()) {
            fail_nonthrowing(s, "E0423", mismatch + ": the closure does not implement `Transfer`",
                             e->m_Span);
            return;
        }
        if (sig.FnInterfaceOnce()) {
            if (e->m_Kind != Expr::Kind::Borrow || e->m_Args.empty() ||
                (e->m_Args[0]->m_Kind != Expr::Kind::Name && e->m_Args[0]->m_Kind != Expr::Kind::Temporary) ||
                e->m_Args[0]->m_Symbol < 0) {
                fail_nonthrowing(s, "E0423",
                                 mismatch + ": coerce directly from a closure binding (`&mut f`)",
                                 e->m_Span);
                return;
            }
            erased_cast(k_RefOnceVtable);
            e->m_FieldNames = {owned.FnInterfaceOnce() ? "1" : "0"};
            return;
        }
        erased_cast({});
        return;
    }
    // d3 slice 6 (D754): a bounded `&F` / `&mut F` -> `&Fn` / `&mut FnMut`. The vtable
    // depends on F, so the Cast stays open (empty link_name) and each instance fills it
    // (Instantiator::fn_vtable).
    if (concrete.m_Form == Type::Form::Parameter && fn_bounded(concrete)) {
        const auto& bound = *fn_bounded(concrete);
        if (target.m_Form == Type::Form::Owner || bound.m_FnBoundOnce ||
            (bound.m_FnBoundMutable && !sig.FnInterfaceMutable())) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": a `" + concrete.m_Name.Str() + ": " +
                                 (bound.m_FnBoundOnce ? "FnOnce" : "FnMut") +
                                 "` parameter may need exclusive or consuming access; take it as `" +
                                 (bound.m_FnBoundOnce ? "f: F` and call it" : "&mut FnMut(..)`"),
                             e->m_Span);
            return;
        }
        exclusive();
        if (aborted()) {
            return;
        }
        same_signature(*bound.m_FnSignature->m_Params, *bound.m_FnSignature->m_Element);
        if (aborted()) {
            return;
        }
        if (sig.FnInterfaceTransfer() && !bound.m_TransferBound) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": parameter `" + concrete.m_Name.Str() +
                                 "` lacks `+ Transfer`",
                             e->m_Span);
            return;
        }
        erased_cast({});
        return;
    }
    // SA.9: a native `fn(A): R` pointer conforms to `Fn(A): R` (fn_conformance), so `&p` is
    // an `&Fn(A): R` like any `&I` of a conforming type. Its vtable (D754): the data
    // pointer is the pointer's slot; lowering emits a thunk (Backend::GetPointerThunk)
    // that loads it and calls through it.
    if (concrete.FnPointer()) {
        if (concrete.CFnPointer()) {
            fail_nonthrowing(s, "E0423",
                             mismatch +
                                 ": an `extern C fn(..)` pointer does not conform to `Fn`; call it in "
                                 "`unsafe`",
                             e->m_Span);
            return;
        }
        if (target.m_Form == Type::Form::Owner) {
            same_signature(*concrete.m_Params, *concrete.m_Element);
            if (aborted()) {
                return;
            }
            if (e->m_Kind == Expr::Kind::Name && e->m_Symbol == -1 && !e->m_LinkName.Empty()) {
                const InternedString target_link = e->m_LinkName;
                erased_cast(k_StaticFnVtable);
                e->m_FieldNames = {target_link};
            } else {
                erased_cast(k_OwnedFnPointerVtable);
            }
            return;
        }
        exclusive();
        if (aborted()) {
            return;
        }
        same_signature(*concrete.m_Params, *concrete.m_Element);
        if (aborted()) {
            return;
        }
        erased_cast(k_FnPointerVtable);
        return;
    }
    if (concrete.m_Form != Type::Form::Named || found == program.m_Structures->end() ||
        !found->second->m_Closure) {
        fail_nonthrowing(s, "E0423",
                         mismatch + ": only a closure or a `fn(..)` pointer conforms to " +
                             display(target),
                         e->m_Span);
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
    const Function& closure = *found->second->m_Closure;
    // d4 slice 4 (D756): a body-FnOnce env meets `own FnOnce(..)` (lowering's GetOnceThunk
    // loads the env from the box as slot 0); every other target needs repeat calls.
    if (found->second->m_ClosureOnce && !sig.FnInterfaceOnce()) {
        fail_nonthrowing(
            s, "E0423",
            mismatch + ": the closure moves a capture out (FnOnce); call it directly", e->m_Span);
        return;
    }
    if (found->second->m_ClosureMutable && !sig.FnInterfaceMutable() &&
        !sig.FnInterfaceOnce()) {
        fail_nonthrowing(s, "E0423",
                         mismatch + ": the closure mutates its captures (FnMut); take it as `" +
                             (target.m_Form == Type::Form::Owner ? "own" : "&mut") + " FnMut(..)`",
                         e->m_Span);
        return;
    }
    bool same =
        closure.m_Parameters.size() == sig.m_Params->size() + 1 && closure.m_Result == *sig.m_Element;
    for (size_t i = 1; same && i < closure.m_Parameters.size(); ++i) {
        same = closure.m_Parameters[i].m_Type == (*sig.m_Params)[i - 1];
    }
    if (!same) {
        fail_nonthrowing(s, "E0423", mismatch + ": the closure's signature differs", e->m_Span);
        return;
    }
    auto cast = make_expr();
    cast->m_Kind = Expr::Kind::Cast;
    cast->m_Type = target;
    cast->m_CastType = target;
    cast->m_Span = e->m_Span;
    if (target.m_Form == Type::Form::MutableReference && sig.FnInterfaceOnce()) {
        if (!closure.m_Generics.empty()) {
            fail_nonthrowing(s, "E0901",
                             "`&mut FnOnce(..)` from a generic closure is not implemented",
                             e->m_Span);
            return;
        }
        if (e->m_Kind != Expr::Kind::Borrow || e->m_Args.empty() ||
            (e->m_Args[0]->m_Kind != Expr::Kind::Name && e->m_Args[0]->m_Kind != Expr::Kind::Temporary) ||
            e->m_Args[0]->m_Symbol < 0) {
            fail_nonthrowing(s, "E0423",
                             mismatch + ": coerce directly from a closure binding (`&mut f`)",
                             e->m_Span);
            return;
        }
        cast->m_LinkName = k_RefOnceVtable;
        cast->m_FieldNames = {closure.m_LinkName};
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    if (!closure.m_Generics.empty()) {
        // d3 slice 7 (D755): a generic closure's vtable names its instance: the Cast stays
        // open and each instance fills it (Instantiator::fn_vtable); d4 slice 4 (D756):
        // `own Fn(..)` too.
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    cast->m_LinkName = "crux_vt$" + concrete.m_Name.Str() + '$' +
                      sig.m_Name.Str().substr(0, sig.m_Name.Str().find('('));
    cast->m_FieldNames = {closure.m_LinkName};
    cast->m_Args.push_back(std::move(e));
    e = std::move(cast);
}
// R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
// where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
// every capture must be a `[move x]` (or a copied value without loans).
void Checker::boxed_closure(E& e, ExpectedType expected, ExpectedType callback_result) {
    if (expected && expected->OwnedClosure()) {
        callback_result = expected->m_Element.get();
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
        expression(e->m_Args[0], {}, callback_result);
    }
    if (aborted()) {
        return;
    }
    // L-DX.4: a capture-free closure needs no heap box; unwrap to its `fn(..)` value so it
    // coerces to `own Fn..` with null env and zero heap allocations.
    if (e->m_Args[0]->m_Type.FnPointer()) {
        e = std::move(e->m_Args[0]);
        return;
    }
    const Type env = e->m_Args[0]->m_Type;
    const auto found = program.m_Structures->find(env.m_Name.Str());
    if (env.m_Form != Type::Form::Named || found == program.m_Structures->end() ||
        !found->second->m_Closure) {
        fail_nonthrowing(s, "E0423",
                         "`new fn ..` boxes a capturing closure's env; a closure that captures "
                         "nothing is a `fn(..)` pointer and needs no box",
                         e->m_Span);
        return;
    }
    std::string borrowed;
    for (const auto& field : found->second->m_Fields) {
        if (field.m_Type.ContainsBorrow()) {
            borrowed += (borrowed.empty() ? "'" : ", '") + field.m_Name + "'";
        }
    }
    if (!borrowed.empty()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::storage_boxed_capture, e->m_Span,
            "a boxed closure must own its captures (all-owned rule), but it borrows " +
                borrowed + "; move them in with `fn [move x, ..]`",
            "box-closure",
            "Keep the closure local or capture owned data that can leave this scope.");
        if (e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
            e->m_Args[0]->m_Span.m_End <= s.m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back(
                {"capture", s.Locate(e->m_Args[0]->m_Span), "this closure borrows " + borrowed});
        }
        record_stop(s, std::move(diagnostic));
        return;
    }
    // Like any other `new`, the box can be dropped without consuming its
    // payload. Check captured fields before erasing the environment.
    if (env.ContainsLinear()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::linear_storage, e->m_Span,
            "a boxed closure cannot own a linear capture", "box-closure",
            "Consume the value outside the closure and capture only non-linear data.");
        if (e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
            e->m_Args[0]->m_Span.m_End <= s.m_Text.size()) {
            diagnostic.m_Facts->m_Origin.push_back(
                {"capture", s.Locate(e->m_Args[0]->m_Span), "this closure owns a linear value"});
        }
        record_stop(s, std::move(diagnostic));
        return;
    }
    e->m_Type = Type::Compose(Type::Form::Owner, env);
}
void Checker::owned_interface_coercion(E& e, const Type& target) {
    const Type concrete = *e->m_Type.m_Element;
    if (concrete.ContainsRefStruct()) {
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::storage_owned_ref_struct, e->m_Span,
                           "a ref struct cannot be placed in owned interface storage" +
                               BorrowedInstanceNote(program, concrete),
                           "allocate",
                           "Store an owned value and borrow it locally when needed."));
        return;
    } else if (StoresBorrow(concrete)) {
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::storage_owned_borrow, e->m_Span,
                           "owned interface storage cannot contain borrowed references",
                           "allocate",
                           "Store an owned value and borrow it locally when needed."));
        return;
    }
    if (concrete.ContainsLinear()) {
        std::string message = "a linear value cannot be placed in owned interface storage";
        message += LinearConsumeHint(program, concrete);
        record_stop(s, diagnostic_rules::error(
                           s, diagnostic_rules::linear_storage, e->m_Span, std::move(message),
                           "allocate",
                           "Keep this value outside owned interface storage and consume it explicitly."));
        return;
    }
    interface_coercion(e, target);
}
// `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
// data pointer is the box); the source moves into the fat owner.
void Checker::owned_closure_coercion(E& e, const Type& target) {
    if (e->m_IsPlace && e->m_Kind == Expr::Kind::Name) {
        auto name = make_expr();
        name->m_Kind = Expr::Kind::Name;
        name->m_Text = e->m_Text;
        name->m_Span = e->m_Span;
        auto moved = make_expr();
        moved->m_Kind = Expr::Kind::Move;
        moved->m_Text = "move";
        moved->m_Span = e->m_Span;
        moved->m_Args.push_back(std::move(name));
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
    const Interface* interface = InterfaceOf(program, *target.m_Element);
    const Type concrete = *e->m_Type.m_Element;
    const std::string shown = display(*target.m_Element);
    if (!interface) {
        std::fputs("internal error: interface reference without an interface\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    if (target.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference) {
        fail_nonthrowing(s, "E0102",
                         "expected " + display(target) + ", found " + display(e->m_Type) +
                             ": a shared reference cannot give exclusive access",
                         e->m_Span);
        return;
    }
    if ((concrete.m_Form != Type::Form::Named && concrete.m_Form != Type::Form::Parameter) ||
        !satisfies(concrete, interface)) {
        fail_nonthrowing(s, "E0102",
                         "expected " + display(target) + ", found " + display(e->m_Type) + ": " +
                             display(concrete) + " does not implement " + shown,
                         e->m_Span);
        return;
    }
    auto cast = make_expr();
    cast->m_Kind = Expr::Kind::Cast;
    cast->m_Type = target;
    cast->m_CastType = target;
    cast->m_Span = e->m_Span;
    cast->m_DynInterface = interface;
    // d1b: `&T` with T a type parameter (or an instance naming one) inside a generic body:
    // the instance clone picks the vtable of the substituted type (empty link_name here).
    // field_names marks each slot: "" = not callable through `&I`, "?" = to resolve.
    if (NeedsSubstitution(concrete)) {
        for (const auto& r : interface->m_Requirements) {
            cast->m_FieldNames.emplace_back(dyn_refusal(r).empty() ? "?" : "");
        }
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    // d1b: a generic instance's slots are its template's methods instantiated with the
    // instance's args (dyn_slot_calls); the vtable symbol names the instance type.
    const std::vector<Type>* instance_args = nullptr;
    if (const auto structure = program.m_Structures->find(concrete.m_Name);
        structure != program.m_Structures->end() && structure->second->m_InstanceOf) {
        instance_args = &structure->second->m_InstanceArgs;
    } else if (const auto enumeration = program.m_Enumerations->find(concrete.m_Name);
               enumeration != program.m_Enumerations->end() && enumeration->second->m_InstanceOf) {
        instance_args = &enumeration->second->m_InstanceArgs;
    }
    std::vector<std::shared_ptr<const InstanceCall>> slot_calls;
    const std::string key = ConformanceKey(program, concrete);
    std::vector<std::string> slots;
    for (const auto& r : interface->m_Requirements) {
        if (!dyn_refusal(r).empty()) {
            slots.emplace_back();
            slot_calls.emplace_back();
            continue;
        }
        const Function* method = nullptr;
        if (auto met = program.m_ConformanceMethods.find({interface, key, "", r.m_Name});
            met != program.m_ConformanceMethods.end()) {
            method = met->second.first;
        }
        if (!method) {
            method = find_method(concrete, r.m_Name, e->m_Span);
            if (aborted()) {
                return;
            }
        }
        const size_t owner_params = instance_args ? instance_args->size() : 0;
        if (!method || method->m_LinkName.empty() || method->m_Generics.size() != owner_params ||
            (instance_args && !method->m_Generics.empty() &&
             method->m_OwnerGenerics != owner_params)) {
            fail_nonthrowing(s, "E0901",
                             "method '" + r.m_Name + "' of " + display(concrete) + " for `&" +
                                 shown +
                                 "` is not implemented yet (a default body or a built-in operator)",
                             e->m_Span);
            return;
        }
        if (method->m_Generics.empty()) {
            slots.push_back(method->m_LinkName);
            slot_calls.emplace_back();
            continue;
        }
        auto call = std::make_shared<InstanceCall>();
        call->m_Generic = method;
        call->m_Args = *instance_args;
        slots.push_back(InstanceLinkName(method->m_LinkName, call->m_Args));
        slot_calls.push_back(std::move(call));
    }
    cast->m_LinkName = "crux_vt$" + (instance_args ? concrete.m_Name.Str() : key) + '$' +
                      interface->m_ModuleName + '.' + interface->m_Name;
    cast->m_FieldNames = std::move(slots);
    if (std::ranges::any_of(slot_calls, [](const auto& c) { return c != nullptr; })) {
        const EffectCaptureScope fx_scope(program);
        if (auto effect = fx_scope.Recorder()) {
            effect->DynamicCall(*interface, concrete, slot_calls);
        }
        cast->m_DynSlotCalls =
            std::make_shared<const std::vector<std::shared_ptr<const InstanceCall>>>(
                std::move(slot_calls));
    }
    cast->m_Args.push_back(std::move(e));
    e = std::move(cast);
}

}  // namespace Agni

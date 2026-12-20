#include "sema/conformance/Requirements.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/associated_types.h"
#include "sema/generics/bindings.h"
#include "sema/generics/parameters.h"
#include "sema/generics/self_types.h"
#include "sema/instance_types.h"
#include "sema/passes/signatures.h"
#include "sema/substitution.h"
#include "sema/types/length_folding.h"
#include "sema/types/resolve.h"
#include "source/source_file.h"
#include "source/span.h"
#include "value_requirements.hpp"

namespace crux
{

static auto InterfaceParameter(const Interface& interface, const Type& t) -> bool
{
    for (const auto& g : interface.generics)
    {
        if (t.form == Type::Named && t.name == g.name)
        {
            return true;
        }
    }
    return false;
}
auto MentionsRequirementSelf(const Interface& interface, const Type& t) -> bool
{
    if (t.form == Type::Tuple && t.params)
    {
        return std::ranges::any_of(*t.params,
                                   [&](const Type& p)
                                   {
                                       return MentionsRequirementSelf(interface, p);
                                   });
    }
    if (t.form == Type::Named)
    {
        return t.name == "Self" || t.name.starts_with("Self.") || InterfaceParameter(interface, t) ||
               (t.args && std::ranges::any_of(*t.args,
                                              [](const auto& a)
                                              {
                                                  return SpellsSelf(a.type);
                                              }));
    }
    return (t.element && MentionsRequirementSelf(interface, *t.element)) ||
           (t.error && MentionsRequirementSelf(interface, *t.error));
}
// A bare `Self` anywhere in `t` (not a `Self.Name` projection).
static auto SpellsBareSelf(const Type& t) -> bool
{
    if (t.form == Type::Named && t.name == "Self")
    {
        return true;
    }
    if (t.params && std::ranges::any_of(*t.params, SpellsBareSelf))
    {
        return true;
    }
    if (t.args && std::ranges::any_of(*t.args,
                                      [](const auto& a)
                                      {
                                          return SpellsBareSelf(a.type);
                                      }))
    {
        return true;
    }
    return (t.element && SpellsBareSelf(*t.element)) || (t.error && SpellsBareSelf(*t.error));
}
// A requirement's written type: every non-Self part resolves, `Self.Name` names
// one of the interface's associated types.
auto RequirementMatcher::ResolveNonThrowing(Unit& unit, const Interface& interface, const Type& t,
                                            Span span) -> SemaBailKind
{
    if (!MentionsRequirementSelf(interface, t))
    {
        auto resolved = ResolveType(m_Program, unit, t, span);
        if (HasThreadBail())
        {
            return CurrentThreadBail();
        }
        m_Parts.insert_or_assign({&interface, &t}, std::move(resolved));
        return SemaBailKind::kNone;
    }
    if (t.form == Type::Named)
    {
        if (t.name == "Self" || InterfaceParameter(interface, t))
        {
            return SemaBailKind::kNone;
        }
        if (t.args)
        { // R9 step 1: `Poll<Self.Output>` (args name associated
          // types)
            static_cast<void>(
                ResolveSelfArgs(m_Program, unit, &interface, t, ScopedParameter(unit, interface.span, "Self"), span));
            return SemaBailKind::kNone;
        }
        const auto name = std::string(t.name).substr(5);
        for (const auto& a : interface.types)
        {
            if (a.name == name)
            {
                return SemaBailKind::kNone;
            }
        }
        if (name.ends_with(".Op"))
        {
            const auto method = std::string_view(name).substr(0, name.size() - 3);
            for (const auto& req : interface.requirements)
            {
                if (req.name == method && req.async_function)
                {
                    return SemaBailKind::kNone;
                }
            }
        }
        return FailNonThrowing(*unit.source, "E0102", "interface has no associated type '" + name + "'", span);
    }
    if (t.form == Type::Tuple && t.params)
    {
        for (const auto& elem : *t.params)
        {
            if (const auto bail = ResolveNonThrowing(unit, interface, elem, span); bail != SemaBailKind::kNone)
            {
                return bail;
            }
        }
        return SemaBailKind::kNone;
    }
    if (t.form == Type::Array)
    {
        // RF2.d.7 (F-047): arrays / slices of associated types or interface
        // parameters
        // (`Slice<Self.Item>`) check like their element; a bare `Self` element
        // stays E0901.
        if (SpellsBareSelf(*t.element))
        {
            return FailNonThrowing(*unit.source, "E0901", "arrays of Self in interfaces are not implemented", span);
        }
        if (t.length != Type::unsized && t.length_expr)
        {
            m_Lengths.insert_or_assign({&interface, &t}, FoldLength(m_Program, unit, *t.length_expr, nullptr));
        }
    }
    if (t.error)
    {
        if (const auto bail = ResolveNonThrowing(unit, interface, *t.error, span); bail != SemaBailKind::kNone)
        {
            return bail;
        }
    }
    if (t.element)
    {
        return ResolveNonThrowing(unit, interface, *t.element, span);
    }
    return SemaBailKind::kNone;
}
void RequirementMatcher::Resolve(Unit& unit, const Interface& interface, const Type& t, Span span)
{
    (void)ResolveNonThrowing(unit, interface, t, span);
}
// Whether requirement type `want` (unresolved, in the interface's unit) is
// `got` (resolved impl type) once Self / Self.Name are the impl's.
auto RequirementMatcher::MatchesType(const Type& want, const Type& got, const RequirementBindings& c, Span span,
                                     SemaBailKind& bail) const -> bool
{
    if (!MentionsRequirementSelf(*c.m_Interface, want))
    {
        // Unvisited only in an editor root recheck (the interface's unit is not
        // root).
        auto found = m_Parts.find({c.m_Interface, &want});
        if (found != m_Parts.end())
        {
            return found->second == got;
        }
        const Type resolved = ResolveType(m_Program, *c.m_Owner, want, span);
        if (HasThreadBail())
        {
            bail = CurrentThreadBail();
            return false;
        }
        return resolved == got;
    }
    if (want.form == Type::Named && want.args)
    {
        // R9 step 1: `Poll<Self.Output>`: resolve over an opaque Self, then map
        // Self and its projections to the impl's type and associated types.
        const Type parametric = ResolveSelfArgs(m_Program, *c.m_Owner, c.m_Interface, want,
                                                ScopedParameter(*c.m_Owner, c.m_Interface->span, "Self"), span);
        std::function<Type(const Type&)> map = [&](const Type& t) -> Type
        {
            if (t.form == Type::Parameter)
            {
                if (const auto parts = projection_parts(t); parts && parts->first == "Self")
                {
                    const auto found = c.m_Types.find(parts->second);
                    return found != c.m_Types.end() ? found->second : t;
                }
                return t.name == "Self" ? *c.m_Self : t;
            }
            if (t.form == Type::Named && NeedsSubstitution(t))
            {
                Type mapped = substitute_instance_type(m_Program, t, map);
                if (HasThreadBail())
                {
                    bail = CurrentThreadBail();
                }
                return mapped;
            }
            if (t.element && t.form != Type::Named && !t.signature_leaf())
            {
                auto element = map(*t.element);
                if (bail != SemaBailKind::kNone)
                {
                    return Type{};
                }
                if (t.form == Type::Result)
                {
                    auto error = map(*t.error);
                    if (bail != SemaBailKind::kNone)
                    {
                        return Type{};
                    }
                    return Type::result(std::move(element), std::move(error));
                }
                if (t.form == Type::Array)
                {
                    return rebuild_array_type(std::move(element), t);
                }
                return Type::compose(t.form, std::move(element));
            }
            return t;
        };
        const Type mapped = map(parametric);
        if (bail != SemaBailKind::kNone || HasThreadBail())
        {
            if (bail == SemaBailKind::kNone)
            {
                bail = CurrentThreadBail();
            }
            return false;
        }
        return mapped == got;
    }
    if (want.form == Type::Named)
    {
        if (want.name == "Self")
        {
            return got == *c.m_Self;
        }
        if (auto argument = c.m_Arguments.find(want.name.str()); argument != c.m_Arguments.end())
        {
            return got == argument->second;
        }
        auto found = c.m_Types.find(std::string(want.name).substr(5));
        if (found == c.m_Types.end())
        {
            bail = FailNonThrowing(*c.m_Owner->source, "E0102",
                                   "interface has no associated type '" + std::string(want.name).substr(5) + "'", span);
            return false;
        }
        return got == found->second;
    }
    if (want.form == Type::Tuple && want.params)
    {
        if (!got.is_tuple_type() || !got.params || want.params->size() != got.params->size())
        {
            return false;
        }
        for (size_t i = 0; i < want.params->size(); ++i)
        {
            if (!MatchesType((*want.params)[i], (*got.params)[i], c, span, bail))
            {
                return false;
            }
        }
        return true;
    }
    if (want.form == Type::Array)
    { // RF2.d.7 (F-047): same length, matching element
        uint64_t length = want.length;
        if (want.length != Type::unsized && want.length_expr)
        {
            const auto found = m_Lengths.find({c.m_Interface, &want});
            length = found != m_Lengths.end() ? found->second
                                              : FoldLength(m_Program, *c.m_Owner, *want.length_expr, nullptr);
        }
        return got.form == Type::Array && !got.length_expr && got.element && got.length == length &&
               MatchesType(*want.element, *got.element, c, span, bail);
    }
    if (want.form != got.form || !got.element)
    {
        return false;
    }
    if (want.form == Type::Result && !MatchesType(*want.error, *got.error, c, span, bail))
    {
        return false;
    }
    return MatchesType(*want.element, *got.element, c, span, bail);
}
auto RequirementMatcher::Matches(const Function& r, const Function& f, const RequirementBindings& c) const -> bool
{
    SemaBailKind bail = SemaBailKind::kNone;
    const bool ok = MatchesNonThrowing(r, f, c, bail);
    if (bail != SemaBailKind::kNone)
    {
        SetThreadBail(bail);
    }
    return ok;
}
auto RequirementMatcher::MatchesNonThrowing(const Function& r, const Function& f, const RequirementBindings& c,
                                            SemaBailKind& bail) const -> bool
{
    bail = SemaBailKind::kNone;
    // The impl target and associated types were resolved in the owner's scope.
    // Match them in the method's scope, just as we would instantiate a generic
    // call. The declaration and method parameters already agree in spelling and
    // order.
    if (f.owner_generics && (!f.owner_bounds.empty() || f.conformance_statement))
    {
        Bindings owner(f.generics.size());
        for (size_t i = 0; i < f.owner_generics; ++i)
        {
            owner[i] = f.generics[i].type;
        }
        auto local = c;
        const auto self = SubstituteGeneric(m_Program, f, *c.m_Self, owner);
        local.m_Self = &self;
        for (auto& [_, type] : local.m_Types)
        {
            type = SubstituteGeneric(m_Program, f, type, owner);
        }
        for (auto& [_, type] : local.m_Arguments)
        {
            type = SubstituteGeneric(m_Program, f, type, owner);
        }
        return MatchesInScope(r, f, local, bail);
    }
    return MatchesInScope(r, f, c, bail);
}
auto RequirementMatcher::MatchesInScope(const Function& r, const Function& f, const RequirementBindings& c,
                                        SemaBailKind& bail) const -> bool
{
    // A method's own type parameters (past the owner's, D476) must match the
    // requirement's: a generic `fn S.get<T>` cannot meet a non-generic
    // requirement (is1-a4 review; a bound call would have no instance to link).
    bool same = r.parameters.size() == f.parameters.size() &&
                f.generics.size() - std::min(f.owner_generics, f.generics.size()) == r.generics.size() &&
                r.unsafe_function == f.unsafe_function && r.async_function == f.async_function &&
                MatchesType(r.result, f.result, c, r.span, bail);
    if (bail != SemaBailKind::kNone)
    {
        return false;
    }
    for (size_t i = 0; same && i < f.parameters.size(); ++i)
    {
        same = MatchesType(r.parameters[i].type, f.parameters[i].type, c, r.parameters[i].span, bail);
        if (bail != SemaBailKind::kNone)
        {
            return false;
        }
    }
    // The returned borrow's source, explicit `from` or implicit (receiver, else
    // the one borrowed input), on the written types (Self never borrows). A
    // requirement's named parts borrow as resolved: a written `StringView` is a
    // ref struct only once resolved (SA.7: `fmt::Describe.description` returns
    // one).
    const auto borrows = [&](const Function& g, const Type& t)
    {
        if (&g != &r || t.contains_borrow() || MentionsRequirementSelf(*c.m_Interface, t))
        {
            return t.contains_borrow();
        }
        const auto found = m_Parts.find({c.m_Interface, &t});
        return (found != m_Parts.end() ? found->second : ResolveType(m_Program, *c.m_Owner, t, r.span))
            .contains_borrow();
    };
    auto from = [&](const Function& g) -> std::optional<size_t>
    {
        std::optional<size_t> found;
        for (size_t i = 0; i < g.parameters.size(); ++i)
        {
            const auto& p = g.parameters[i];
            if (!g.borrow_from.empty() ? p.name == g.borrow_from : borrows(g, p.type) && !found)
            {
                found = i;
            }
            if (g.borrow_from.empty() && i == 0 && found && p.name == "self")
            {
                break;
            }
        }
        return borrows(g, g.result) ? found : std::nullopt;
    };
    // R4-14 (D949): `from a, b` sets match in any order.
    auto more = [](const Function& g)
    {
        std::vector<size_t> listed;
        for (size_t i = 0; i < g.parameters.size(); ++i)
        {
            const auto& name = g.parameters[i].name;
            if (name == g.borrow_from ||
                std::find(g.borrow_from_more.begin(), g.borrow_from_more.end(), name) != g.borrow_from_more.end())
            {
                listed.push_back(i);
            }
        }
        return listed;
    };
    if (MentionsRefAssociated(*c.m_Interface, r.result))
    {
        return same; // CheckLendingImplementation checked the impl's contract
                     // (D124)
    }
    if (!r.borrow_from_more.empty() || !f.borrow_from_more.empty())
    {
        same = same && more(r) == more(f);
    }
    else
    {
        same = same && from(r) == from(f);
    }
    same = same && r.borrow_from_fields == f.borrow_from_fields;
    return same;
}

} // namespace crux

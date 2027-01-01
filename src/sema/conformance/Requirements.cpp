#include "sema/conformance/Requirements.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/LengthFolding.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "ValueRequirements.hpp"

namespace Agni
{

static auto InterfaceParameter(const Interface& interface, const Type& t) -> bool
{
    for (const auto& g : interface.m_Generics)
    {
        if (t.m_Form == Type::Form::Named && t.m_Name == g.m_Name)
        {
            return true;
        }
    }
    return false;
}
static auto ResolveWithInterfaceScope(Program& program, Unit& unit, const Interface& interface, const Type& want,
                                      Span span) -> Type
{
    std::vector<GenericParam> scope;
    if (const auto* active = ActiveTypeParameters(program))
    {
        scope = *active;
    }
    for (const auto& g : interface.m_Generics)
    {
        if (std::ranges::any_of(scope,
                                [&](const GenericParam& existing)
                                {
                                    return existing.m_Name == g.m_Name;
                                }))
        {
            continue;
        }
        GenericParam gp = g;
        if (gp.m_Type.m_Form != Type::Form::Parameter)
        {
            gp.m_Type = ScopedParameter(unit, interface.m_Span, gp.m_Name);
        }
        scope.push_back(std::move(gp));
    }
    const TypeParameters k_Guard(program, scope);
    return ResolveSelfArgs(program, unit, &interface, want, ScopedParameter(unit, interface.m_Span, "Self"), span);
}
static auto LookupAssociatedType(Program& program, const RequirementBindings& c, const std::string& assocName,
                                 Span span, SemaBailKind& bail) -> std::optional<Type>
{
    const auto k_Found = c.m_Types.find(assocName);
    if (k_Found != c.m_Types.end())
    {
        return k_Found->second;
    }
    if (c.m_Interface && c.m_Self)
    {
        std::vector<Type> selfIargs;
        selfIargs.reserve(c.m_Interface->m_Generics.size());
        for (const auto& g : c.m_Interface->m_Generics)
        {
            if (const auto k_A = c.m_Arguments.find(g.m_Name); k_A != c.m_Arguments.end())
            {
                selfIargs.push_back(k_A->second);
            }
        }
        const auto k_Parents = CollectTransitiveParents(*c.m_Interface, selfIargs, program, c.m_Self);
        std::vector<std::tuple<const Interface*, std::string, Type>> matches;
        for (const auto& reach : k_Parents)
        {
            if (!reach.m_Interface)
            {
                continue;
            }
            const auto k_ParentKey = ConformanceKey(program, *c.m_Self);
            const std::string k_ArgsText = CanonicalInterfaceArgs(reach.m_Args);
            const std::string k_WithArgs = std::string(k_ParentKey).append(1, '|').append(k_ArgsText);
            auto table = program.m_AssociatedTypes.find({reach.m_Interface, k_WithArgs});
            if (table == program.m_AssociatedTypes.end())
            {
                table = program.m_AssociatedTypes.find({reach.m_Interface, k_ParentKey});
            }
            if (table == program.m_AssociatedTypes.end())
            {
                continue;
            }
            if (const auto k_T = table->second.find(assocName); k_T != table->second.end())
            {
                if (std::ranges::none_of(matches,
                                         [&](const auto& m)
                                         {
                                             return std::get<0>(m) == reach.m_Interface && std::get<1>(m) == k_ArgsText;
                                         }))
                {
                    matches.emplace_back(reach.m_Interface, k_ArgsText, k_T->second);
                }
            }
        }
        if (matches.size() == 1)
        {
            return std::get<2>(matches[0]);
        }
        if (matches.size() > 1)
        {
            bail = FailNonThrowing(*c.m_Owner->m_Source, "E0416",
                                   "associated type '" + assocName + "' is ambiguous for " + c.m_Interface->m_Name +
                                       ": inherited from both " + std::get<0>(matches[0])->m_Name + " and " +
                                       std::get<0>(matches[1])->m_Name,
                                   span);
            return std::nullopt;
        }
    }
    bail = FailNonThrowing(*c.m_Owner->m_Source, "E0102", "interface has no associated type '" + assocName + "'", span);
    return std::nullopt;
}
auto MentionsRequirementSelf(const Interface& interface, const Type& t) -> bool
{
    if (t.m_Params && std::ranges::any_of(*t.m_Params,
                                          [&](const Type& p)
                                          {
                                              return MentionsRequirementSelf(interface, p);
                                          }))
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named)
    {
        return t.m_Name == "Self" || t.m_Name.StartsWith("Self.") || InterfaceParameter(interface, t) ||
               (t.m_Args && std::ranges::any_of(*t.m_Args,
                                                [&](const auto& a)
                                                {
                                                    return MentionsRequirementSelf(interface, a.m_Type);
                                                }));
    }
    return (t.m_Element && MentionsRequirementSelf(interface, *t.m_Element)) ||
           (t.m_Error && MentionsRequirementSelf(interface, *t.m_Error));
}
// A bare `Self` anywhere in `t` (not a `Self.Name` projection).
static auto SpellsBareSelf(const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Named && t.m_Name == "Self")
    {
        return true;
    }
    if (t.m_Params && std::ranges::any_of(*t.m_Params, SpellsBareSelf))
    {
        return true;
    }
    if (t.m_Args && std::ranges::any_of(*t.m_Args,
                                        [](const auto& a)
                                        {
                                            return SpellsBareSelf(a.m_Type);
                                        }))
    {
        return true;
    }
    return (t.m_Element && SpellsBareSelf(*t.m_Element)) || (t.m_Error && SpellsBareSelf(*t.m_Error));
}
// A requirement's written type: every non-Self part resolves, `Self.Name` names
// one of the interface's associated types.
auto RequirementMatcher::ResolveNonThrowing(Unit& unit, const Interface& interface, const Type& t, Span span)
    -> SemaBailKind
{
    if (!MentionsRequirementSelf(interface, t))
    {
        auto resolved = ResolveType(m_Program, unit, t, span);
        if (HasThreadBail())
        {
            return CurrentThreadBail();
        }
        m_Parts.insert_or_assign({&interface, &t}, std::move(resolved));
        return SemaBailKind::None;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Name == "Self" || InterfaceParameter(interface, t))
        {
            return SemaBailKind::None;
        }
        if (t.m_Args)
        { // R9 step 1: `Poll<Self.Output>` (args name associated types or interface params)
            static_cast<void>(ResolveWithInterfaceScope(m_Program, unit, interface, t, span));
            if (HasThreadBail())
            {
                return CurrentThreadBail();
            }
            return SemaBailKind::None;
        }
        const auto k_Name = std::string(t.m_Name).substr(5);
        for (const auto& a : interface.m_Types)
        {
            if (a.m_Name == k_Name)
            {
                return SemaBailKind::None;
            }
        }
        if (k_Name.ends_with(".Op"))
        {
            const auto k_Method = std::string_view(k_Name).substr(0, k_Name.size() - 3);
            for (const auto& req : interface.m_Requirements)
            {
                if (req.m_Name == k_Method && req.m_AsyncFunction)
                {
                    return SemaBailKind::None;
                }
            }
        }
        std::vector<Type> selfIargs;
        selfIargs.reserve(interface.m_Generics.size());
        for (const auto& g : interface.m_Generics)
        {
            selfIargs.push_back(ScopedParameter(unit, interface.m_Span, g.m_Name));
        }
        const auto k_Parents = CollectTransitiveParents(interface, selfIargs, m_Program);
        std::vector<std::pair<const Interface*, std::string>> assocOrigins;
        for (const auto& reach : k_Parents)
        {
            if (!reach.m_Interface || reach.m_Interface->m_Poisoned)
            {
                continue;
            }
            if (k_Name.ends_with(".Op"))
            {
                const auto k_Method = std::string_view(k_Name).substr(0, k_Name.size() - 3);
                for (const auto& req : reach.m_Interface->m_Requirements)
                {
                    if (req.m_Name == k_Method && req.m_AsyncFunction)
                    {
                        return SemaBailKind::None;
                    }
                }
            }
            const std::string k_ArgsText = CanonicalInterfaceArgs(reach.m_Args);
            for (const auto& a : reach.m_Interface->m_Types)
            {
                if (a.m_Name == k_Name && std::ranges::none_of(assocOrigins,
                                                               [&](const auto& o)
                                                               {
                                                                   return o.first == reach.m_Interface &&
                                                                          o.second == k_ArgsText;
                                                               }))
                {
                    assocOrigins.emplace_back(reach.m_Interface, k_ArgsText);
                    break;
                }
            }
        }
        if (assocOrigins.size() == 1)
        {
            return SemaBailKind::None;
        }
        if (assocOrigins.size() > 1)
        {
            return FailNonThrowing(*unit.m_Source, "E0416",
                                   "associated type '" + k_Name + "' is ambiguous for " + interface.m_Name +
                                       ": inherited from both " + assocOrigins[0].first->m_Name + " and " +
                                       assocOrigins[1].first->m_Name,
                                   span);
        }
        return FailNonThrowing(*unit.m_Source, "E0102", "interface has no associated type '" + k_Name + "'", span);
    }
    if (t.SignatureLeaf())
    {
        for (const auto& param : *t.m_Params)
        {
            if (const auto k_Bail = ResolveNonThrowing(unit, interface, param, span); k_Bail != SemaBailKind::None)
            {
                return k_Bail;
            }
        }
        return t.m_Element ? ResolveNonThrowing(unit, interface, *t.m_Element, span) : SemaBailKind::None;
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        for (const auto& elem : *t.m_Params)
        {
            if (const auto k_Bail = ResolveNonThrowing(unit, interface, elem, span); k_Bail != SemaBailKind::None)
            {
                return k_Bail;
            }
        }
        return SemaBailKind::None;
    }
    if (t.m_Form == Type::Form::Array)
    {
        // RF2.d.7 (F-047): arrays / slices of associated types or interface
        // parameters
        // (`Slice<Self.Item>`) check like their element; a bare `Self` element
        // stays E0901.
        if (SpellsBareSelf(*t.m_Element))
        {
            return FailNonThrowing(*unit.m_Source, "E0901", "arrays of Self in interfaces are not implemented", span);
        }
        if (t.m_Length != Type::k_Unsized && t.m_LengthExpr)
        {
            m_Lengths.insert_or_assign({&interface, &t}, FoldLength(m_Program, unit, *t.m_LengthExpr, nullptr));
        }
    }
    if (t.m_Error)
    {
        if (const auto k_Bail = ResolveNonThrowing(unit, interface, *t.m_Error, span); k_Bail != SemaBailKind::None)
        {
            return k_Bail;
        }
    }
    if (t.m_Element)
    {
        return ResolveNonThrowing(unit, interface, *t.m_Element, span);
    }
    return SemaBailKind::None;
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
        const auto k_Found = m_Parts.find({c.m_Interface, &want});
        if (k_Found != m_Parts.end())
        {
            return k_Found->second == got;
        }
        const Type k_Resolved = ResolveType(m_Program, *c.m_Owner, want, span);
        if (HasThreadBail())
        {
            bail = CurrentThreadBail();
            return false;
        }
        return k_Resolved == got;
    }
    if (want.m_Form == Type::Form::Named && want.m_Args)
    {
        // R9 step 1: `Poll<Self.Output>` / `Box<T>`: resolve over opaque Self and interface params,
        // then map Self, its (including inherited) projections, and interface params to the impl's types.
        const Type k_Parametric = ResolveWithInterfaceScope(m_Program, *c.m_Owner, *c.m_Interface, want, span);
        if (HasThreadBail())
        {
            bail = CurrentThreadBail();
            return false;
        }
        std::function<Type(const Type&)> map = [&](const Type& t) -> Type
        {
            if (t.m_Form == Type::Form::Parameter)
            {
                if (const auto k_Parts = ProjectionParts(t); k_Parts && k_Parts->first == "Self")
                {
                    const auto k_Resolved = LookupAssociatedType(m_Program, c, k_Parts->second, span, bail);
                    return k_Resolved ? *k_Resolved : Type{};
                }
                if (t.m_Name == "Self")
                {
                    return *c.m_Self;
                }
                if (const auto k_Arg = c.m_Arguments.find(t.m_Name.Str()); k_Arg != c.m_Arguments.end())
                {
                    return k_Arg->second;
                }
                return t;
            }
            if (t.m_Form == Type::Form::Named && NeedsSubstitution(t))
            {
                Type mapped = SubstituteInstanceType(m_Program, t, map);
                if (HasThreadBail())
                {
                    bail = CurrentThreadBail();
                }
                return mapped;
            }
            if (t.m_Form == Type::Form::Tuple && t.m_Params)
            {
                std::vector<Type> elements;
                elements.reserve(t.m_Params->size());
                bool changed = false;
                for (const auto& elem : *t.m_Params)
                {
                    Type mapped = map(elem);
                    if (bail != SemaBailKind::None)
                    {
                        return Type{};
                    }
                    if (mapped != elem)
                    {
                        changed = true;
                    }
                    elements.push_back(std::move(mapped));
                }
                return changed ? Type::Tuple(std::move(elements)) : t;
            }
            if (t.SignatureLeaf())
            {
                Type mapped = t.MapSignature(
                    [&](const Type& p)
                    {
                        return map(p);
                    });
                if (bail != SemaBailKind::None)
                {
                    return Type{};
                }
                return mapped;
            }
            if (t.m_Element && t.m_Form != Type::Form::Named)
            {
                auto element = map(*t.m_Element);
                if (bail != SemaBailKind::None)
                {
                    return Type{};
                }
                if (t.m_Form == Type::Form::Result && t.m_Error)
                {
                    auto error = map(*t.m_Error);
                    if (bail != SemaBailKind::None)
                    {
                        return Type{};
                    }
                    return Type::Result(std::move(element), std::move(error));
                }
                if (t.m_Form == Type::Form::Array)
                {
                    return RebuildArrayType(std::move(element), t);
                }
                return Type::Compose(t.m_Form, std::move(element));
            }
            return t;
        };
        const Type k_Mapped = map(k_Parametric);
        if (bail != SemaBailKind::None || HasThreadBail())
        {
            if (bail == SemaBailKind::None)
            {
                bail = CurrentThreadBail();
            }
            return false;
        }
        return k_Mapped == got;
    }
    if (want.m_Form == Type::Form::Named)
    {
        if (want.m_Name == "Self")
        {
            return got == *c.m_Self;
        }
        if (const auto k_Argument = c.m_Arguments.find(want.m_Name.Str()); k_Argument != c.m_Arguments.end())
        {
            return got == k_Argument->second;
        }
        const auto k_AssocName = std::string(want.m_Name).substr(5);
        const auto k_Resolved = LookupAssociatedType(m_Program, c, k_AssocName, span, bail);
        return k_Resolved.has_value() && got == *k_Resolved;
    }
    if (want.SignatureLeaf())
    {
        if (!got.SignatureLeaf() || got.m_Form != want.m_Form || got.m_Params->size() != want.m_Params->size() ||
            (want.m_Form == Type::Form::FnPointer &&
             (got.CFnPointer() != want.CFnPointer() || got.CVariadic() != want.CVariadic() ||
              got.FnAbi() != want.FnAbi())))
        {
            return false;
        }
        if (want.m_Form == Type::Form::Interface && (got.FnInterfaceTransfer() != want.FnInterfaceTransfer() ||
                                                     got.m_Name.Str().substr(0, got.m_Name.Str().find('(')) !=
                                                         want.m_Name.Str().substr(0, want.m_Name.Str().find('('))))
        {
            return false;
        }
        for (size_t i = 0; i < want.m_Params->size(); ++i)
        {
            if (!MatchesType((*want.m_Params)[i], (*got.m_Params)[i], c, span, bail))
            {
                return false;
            }
        }
        if (!want.m_Element)
        {
            return !got.m_Element;
        }
        return got.m_Element && MatchesType(*want.m_Element, *got.m_Element, c, span, bail);
    }
    if (want.IsTupleType())
    {
        if (!got.IsTupleType() || !got.m_Params || want.m_Params->size() != got.m_Params->size())
        {
            return false;
        }
        for (size_t i = 0; i < want.m_Params->size(); ++i)
        {
            if (!MatchesType((*want.m_Params)[i], (*got.m_Params)[i], c, span, bail))
            {
                return false;
            }
        }
        return true;
    }
    if (want.m_Form == Type::Form::Array)
    { // RF2.d.7 (F-047): same length, matching element
        uint64_t length = want.m_Length;
        if (want.m_Length != Type::k_Unsized && want.m_LengthExpr)
        {
            const auto k_Found = m_Lengths.find({c.m_Interface, &want});
            length = k_Found != m_Lengths.end() ? k_Found->second
                                                : FoldLength(m_Program, *c.m_Owner, *want.m_LengthExpr, nullptr);
        }
        return got.m_Form == Type::Form::Array && !got.m_LengthExpr && got.m_Element && got.m_Length == length &&
               MatchesType(*want.m_Element, *got.m_Element, c, span, bail);
    }
    if (want.m_Form != got.m_Form || !got.m_Element)
    {
        return false;
    }
    if (want.m_Form == Type::Form::Result && !MatchesType(*want.m_Error, *got.m_Error, c, span, bail))
    {
        return false;
    }
    return MatchesType(*want.m_Element, *got.m_Element, c, span, bail);
}
auto RequirementMatcher::Matches(const Function& r, const Function& f, const RequirementBindings& c) const -> bool
{
    SemaBailKind bail = SemaBailKind::None;
    const bool k_Ok = MatchesNonThrowing(r, f, c, bail);
    if (bail != SemaBailKind::None)
    {
        SetThreadBail(bail);
    }
    return k_Ok;
}
auto RequirementMatcher::MatchesNonThrowing(const Function& r, const Function& f, const RequirementBindings& c,
                                            SemaBailKind& bail) const -> bool
{
    bail = SemaBailKind::None;
    // The impl target and associated types were resolved in the owner's scope.
    // Match them in the method's scope, just as we would instantiate a generic
    // call. The declaration and method parameters already agree in spelling and
    // order.
    if (f.m_OwnerGenerics && (!f.m_OwnerBounds.empty() || f.m_ConformanceStatement))
    {
        Bindings owner(f.m_Generics.size());
        for (size_t i = 0; i < f.m_OwnerGenerics; ++i)
        {
            owner[i] = f.m_Generics[i].m_Type;
        }
        auto local = c;
        const auto k_Self = SubstituteGeneric(m_Program, f, *c.m_Self, owner);
        local.m_Self = &k_Self;
        for (auto& [k_Key, type] : local.m_Types)
        {
            type = SubstituteGeneric(m_Program, f, type, owner);
        }
        for (auto& [k_Key, type] : local.m_Arguments)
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
    const bool k_ReqReceiver = !r.m_AssociatedSyntax && HasSelfParameter(r.m_Parameters);
    const bool k_ImplReceiver = !f.m_AssociatedSyntax && HasSelfParameter(f.m_Parameters);
    if (k_ReqReceiver != k_ImplReceiver)
    {
        return false;
    }
    bool same = r.m_Parameters.size() == f.m_Parameters.size() &&
                f.m_Generics.size() - std::min(f.m_OwnerGenerics, f.m_Generics.size()) == r.m_Generics.size() &&
                r.m_UnsafeFunction == f.m_UnsafeFunction && r.m_AsyncFunction == f.m_AsyncFunction &&
                MatchesType(r.m_Result, f.m_Result, c, r.m_Span, bail);
    if (bail != SemaBailKind::None)
    {
        return false;
    }
    for (size_t i = 0; same && i < f.m_Parameters.size(); ++i)
    {
        same = MatchesType(r.m_Parameters[i].m_Type, f.m_Parameters[i].m_Type, c, r.m_Parameters[i].m_Span, bail);
        if (bail != SemaBailKind::None)
        {
            return false;
        }
    }
    // The returned borrow's source, explicit `from` or implicit (receiver, else
    // the one borrowed input), on the written types (Self never borrows). A
    // requirement's named parts borrow as resolved: a written `StringView` is a
    // ref struct only once resolved (SA.7: `fmt::Describe.description` returns
    // one).
    const auto k_Borrows = [&](const Function& g, const Type& t)
    {
        if (&g != &r || t.ContainsBorrow() || MentionsRequirementSelf(*c.m_Interface, t))
        {
            return t.ContainsBorrow();
        }
        const auto k_Found = m_Parts.find({c.m_Interface, &t});
        return (k_Found != m_Parts.end() ? k_Found->second : ResolveType(m_Program, *c.m_Owner, t, r.m_Span))
            .ContainsBorrow();
    };
    const auto k_From = [&](const Function& g) -> std::optional<size_t>
    {
        const bool k_HasSelf = !g.m_AssociatedSyntax && HasSelfParameter(g.m_Parameters);
        std::optional<size_t> found;
        for (size_t i = 0; i < g.m_Parameters.size(); ++i)
        {
            const auto& p = g.m_Parameters[i];
            if (!g.m_BorrowFrom.empty() ? p.m_Name == g.m_BorrowFrom : k_Borrows(g, p.m_Type) && !found)
            {
                found = i;
            }
            if (g.m_BorrowFrom.empty() && i == 0 && found && k_HasSelf)
            {
                break;
            }
        }
        return k_Borrows(g, g.m_Result) ? found : std::nullopt;
    };
    // R4-14 (D949): `from a, b` sets match in any order.
    const auto k_More = [](const Function& g)
    {
        std::vector<size_t> listed;
        for (size_t i = 0; i < g.m_Parameters.size(); ++i)
        {
            const auto& name = g.m_Parameters[i].m_Name;
            if (name == g.m_BorrowFrom ||
                std::find(g.m_BorrowFromMore.begin(), g.m_BorrowFromMore.end(), name) != g.m_BorrowFromMore.end())
            {
                listed.push_back(i);
            }
        }
        return listed;
    };
    if (MentionsRefAssociated(*c.m_Interface, r.m_Result))
    {
        return same; // CheckLendingImplementation checked the impl's contract
                     // (D124)
    }
    if (!r.m_BorrowFromMore.empty() || !f.m_BorrowFromMore.empty())
    {
        same = same && k_More(r) == k_More(f);
    }
    else
    {
        same = same && k_From(r) == k_From(f);
    }
    same = same && r.m_BorrowFromFields == f.m_BorrowFromFields;
    return same;
}

} // namespace Agni

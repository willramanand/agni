#include "sema/conformance/Delegation.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/StorePlan.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{

auto MentionsBareSelf(const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Named && t.m_Name == "Self" && !t.m_Args)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Parameter && t.m_Name == "Self")
    {
        return true;
    }
    if (t.m_Params && std::ranges::any_of(*t.m_Params, MentionsBareSelf))
    {
        return true;
    }
    if (t.m_Args && std::ranges::any_of(*t.m_Args,
                                        [](const TypeArgument& a)
                                        {
                                            return MentionsBareSelf(a.m_Type);
                                        }))
    {
        return true;
    }
    return (t.m_Element && MentionsBareSelf(*t.m_Element)) || (t.m_Error && MentionsBareSelf(*t.m_Error));
}

auto FormatAvailableFields(const Structure& owner) -> std::string
{
    if (owner.m_Fields.empty())
    {
        return "(none)";
    }
    std::string out;
    for (size_t i = 0; i < owner.m_Fields.size(); ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        out += owner.m_Fields[i].m_Name;
    }
    return out;
}

auto ParameterSatisfiesInterface(Program& program, const Type& paramType, const Interface& required,
                                 const std::vector<Type>& requiredArgs) -> bool
{
    const std::string k_ReqArgs = CanonicalInterfaceArgs(requiredArgs);
    bool met = false;
    EachNamedParameter(
        ActiveTypeParameters(program), paramType.m_Name.Str(),
        [&](const GenericParam& gp)
        {
            for (size_t j = 0; j < gp.m_Interfaces.size() && !met; ++j)
            {
                const Interface* bound = gp.m_Interfaces[j].second;
                if (!bound)
                {
                    continue;
                }
                const std::vector<Type> k_BoundArgs =
                    j < gp.m_InterfaceArgs.size() ? gp.m_InterfaceArgs[j] : std::vector<Type>{};
                if (bound == &required &&
                    (required.m_Generics.empty() || CanonicalInterfaceArgs(k_BoundArgs) == k_ReqArgs))
                {
                    met = true;
                    break;
                }
                const auto k_Parents = CollectTransitiveParents(*bound, k_BoundArgs, program, &paramType);
                for (const auto& reach : k_Parents)
                {
                    if (reach.m_Interface == &required &&
                        (required.m_Generics.empty() || CanonicalInterfaceArgs(reach.m_Args) == k_ReqArgs))
                    {
                        met = true;
                        break;
                    }
                }
            }
        });
    return met;
}

auto FieldSatisfiesInterfaceNominal(Program& program, const Type& fieldType, const Interface& required,
                                    const std::vector<Type>& requiredArgs) -> bool
{
    if (fieldType.Reference())
    {
        return false;
    }
    if (fieldType.m_Form == Type::Form::Parameter)
    {
        return ParameterSatisfiesInterface(program, fieldType, required, requiredArgs);
    }
    return SatisfiesBound(program, fieldType, &required, requiredArgs);
}

auto CheckDelegationCycleDfs(Program& program, const Structure* current, const Interface* required,
                             std::vector<const Structure*>& stack, std::set<const Structure*>& visited)
    -> std::optional<std::string>
{
    if (!current || !required)
    {
        return std::nullopt;
    }
    if (const auto k_Hit = std::ranges::find(stack, current); k_Hit != stack.end())
    {
        std::string path;
        for (auto it = k_Hit; it != stack.end(); ++it)
        {
            if (!path.empty())
            {
                path += " -> ";
            }
            path += (*it)->m_Name;
        }
        path += " -> " + current->m_Name;
        return path;
    }
    if (!visited.insert(current).second)
    {
        return std::nullopt;
    }
    stack.push_back(current);
    // Find any delegated conformance on `current` (in its defining module) whose interface
    // equals `required` or transitively inherits from `required`.
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name != current->m_ModuleName)
        {
            continue;
        }
        for (const auto& c : u->m_Module.m_Conformances)
        {
            if (c.m_Statement || c.m_Negated || c.m_DelegateField.empty() || !c.m_Owner || c.m_OwnerEnumeration)
            {
                continue;
            }
            if (&u->m_Module.m_Structures[*c.m_Owner] != current)
            {
                continue;
            }
            bool covers = false;
            const Interface* candIface = FindWrittenInterface(program, *u, c.m_InterfaceType);
            if (candIface)
            {
                if (candIface == required)
                {
                    covers = true;
                }
                else
                {
                    for (const auto& reach : CollectTransitiveParents(*candIface, {}, program))
                    {
                        if (reach.m_Interface == required)
                        {
                            covers = true;
                            break;
                        }
                    }
                }
            }
            if (!covers)
            {
                continue;
            }
            for (const auto& f : current->m_Fields)
            {
                if (f.m_Name != c.m_DelegateField)
                {
                    continue;
                }
                if (const auto k_Next = program.m_Structures->find(f.m_Type.m_Name);
                    k_Next != program.m_Structures->end())
                {
                    const Structure* nextStruct =
                        k_Next->second->m_InstanceOf ? k_Next->second->m_InstanceOf : k_Next->second;
                    if (auto cyc = CheckDelegationCycleDfs(program, nextStruct, required, stack, visited))
                    {
                        stack.pop_back();
                        return cyc;
                    }
                }
            }
        }
    }
    stack.pop_back();
    return std::nullopt;
}

auto ResolveRequirementType(Program& program, Unit& unit, Unit* interfaceUnit, const Interface& interface,
                            const RequirementMatcher& requirements, const Type& want, const Type& target,
                            const std::map<std::string, Type>& namedInterfaceArgs,
                            const std::map<std::string, Type>& associatedTypes, Span span) -> Type
{
    if (!MentionsRequirementSelf(interface, want))
    {
        if (const auto k_Found = requirements.Parts().find({&interface, &want}); k_Found != requirements.Parts().end())
        {
            return k_Found->second;
        }
        return interfaceUnit ? ResolveType(program, *interfaceUnit, want, span)
                             : ResolveType(program, unit, want, span);
    }
    if (want.m_Form == Type::Form::Named && want.m_Args)
    {
        Unit* resolveUnit = interfaceUnit ? interfaceUnit : &unit;
        const Type k_Parametric = ResolveSelfArgs(program, *resolveUnit, &interface, want,
                                                  ScopedParameter(*resolveUnit, interface.m_Span, "Self"), span);
        const auto k_Map = [&](const auto& self, const Type& t) -> Type
        {
            if (t.m_Form == Type::Form::Parameter)
            {
                if (const auto k_Parts = ProjectionParts(t); k_Parts && k_Parts->first == "Self")
                {
                    if (const auto k_At = associatedTypes.find(k_Parts->second); k_At != associatedTypes.end())
                    {
                        return k_At->second;
                    }
                    return t;
                }
                if (t.m_Name == "Self")
                {
                    return target;
                }
                if (const auto k_Arg = namedInterfaceArgs.find(t.m_Name.Str()); k_Arg != namedInterfaceArgs.end())
                {
                    return k_Arg->second;
                }
                return t;
            }
            if (t.m_Form == Type::Form::Named && NeedsSubstitution(t))
            {
                return SubstituteInstanceType(program, t,
                                              [&](const Type& arg)
                                              {
                                                  return self(self, arg);
                                              });
            }
            if (t.SignatureLeaf())
            {
                return t.MapSignature(
                    [&](const Type& p)
                    {
                        return self(self, p);
                    });
            }
            if (t.m_Form == Type::Form::Tuple && t.m_Params)
            {
                std::vector<Type> elems;
                elems.reserve(t.m_Params->size());
                for (const auto& elem : *t.m_Params)
                {
                    elems.push_back(self(self, elem));
                }
                return Type::Tuple(std::move(elems));
            }
            if (t.m_Element && t.m_Form != Type::Form::Named && !t.SignatureLeaf())
            {
                auto elem = self(self, *t.m_Element);
                if (t.m_Form == Type::Form::Result && t.m_Error)
                {
                    return Type::Result(std::move(elem), self(self, *t.m_Error));
                }
                if (t.m_Form == Type::Form::Array)
                {
                    return RebuildArrayType(std::move(elem), t);
                }
                return Type::Compose(t.m_Form, std::move(elem));
            }
            return t;
        };
        return k_Map(k_Map, k_Parametric);
    }
    if (want.m_Form == Type::Form::Named)
    {
        if (want.m_Name == "Self")
        {
            return target;
        }
        if (const auto k_Arg = namedInterfaceArgs.find(want.m_Name.Str()); k_Arg != namedInterfaceArgs.end())
        {
            return k_Arg->second;
        }
        if (want.m_Name.StartsWith("Self."))
        {
            const auto k_AssocName = want.m_Name.Str().substr(5);
            if (const auto k_At = associatedTypes.find(k_AssocName); k_At != associatedTypes.end())
            {
                return k_At->second;
            }
        }
        return interfaceUnit ? ResolveType(program, *interfaceUnit, want, span)
                             : ResolveType(program, unit, want, span);
    }
    if (want.m_Form == Type::Form::Tuple && want.m_Params)
    {
        std::vector<Type> elems;
        elems.reserve(want.m_Params->size());
        for (const auto& elem : *want.m_Params)
        {
            elems.push_back(ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, elem, target,
                                                   namedInterfaceArgs, associatedTypes, span));
        }
        return Type::Tuple(std::move(elems));
    }
    if (want.m_Form == Type::Form::Array && want.m_Element)
    {
        auto elem = ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, *want.m_Element,
                                           target, namedInterfaceArgs, associatedTypes, span);
        return RebuildArrayType(std::move(elem), want);
    }
    if (want.m_Form == Type::Form::Result && want.m_Element && want.m_Error)
    {
        auto ok = ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, *want.m_Element, target,
                                         namedInterfaceArgs, associatedTypes, span);
        auto err = ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, *want.m_Error, target,
                                          namedInterfaceArgs, associatedTypes, span);
        return Type::Result(std::move(ok), std::move(err));
    }
    if (want.m_Element)
    {
        auto elem = ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, *want.m_Element,
                                           target, namedInterfaceArgs, associatedTypes, span);
        return Type::Compose(want.m_Form, std::move(elem));
    }
    return want;
}

auto ComputeBorrowSource(const Function& f) -> std::optional<size_t>
{
    if (!f.m_Result.ContainsBorrow())
    {
        return std::nullopt;
    }
    if (!f.m_BorrowFrom.empty())
    {
        for (size_t i = 0; i < f.m_Parameters.size(); ++i)
        {
            if (f.m_Parameters[i].m_Name == f.m_BorrowFrom)
            {
                return i;
            }
        }
    }
    if (!f.m_Parameters.empty() && f.m_Parameters[0].m_Type.ContainsBorrow())
    {
        return size_t{0};
    }
    return std::nullopt;
}

} // namespace

auto ValidateDelegationTarget(Program& program, Unit& unit, const ConformanceDecl& decl, const Interface& interface,
                              const std::vector<Type>& interfaceArgs, const std::string& interfacePath)
    -> std::expected<ValidatedDelegation, SemaBailKind>
{
    auto& source = *unit.m_Source;
    if (!decl.m_Owner || decl.m_OwnerEnumeration)
    {
        return std::unexpected(
            FailNonThrowing(source, "E0102", "field delegation is only supported on structs", decl.m_DelegateSpan));
    }
    const Structure& owner = unit.m_Module.m_Structures[*decl.m_Owner];
    std::optional<TypeParameters> scope;
    if (!owner.m_Generics.empty())
    {
        scope.emplace(program, owner.m_Generics);
    }

    const Field* foundField = nullptr;
    size_t foundIndex = 0;
    for (size_t i = 0; i < owner.m_Fields.size(); ++i)
    {
        if (owner.m_Fields[i].m_Name == decl.m_DelegateField)
        {
            foundField = &owner.m_Fields[i];
            foundIndex = i;
            break;
        }
    }
    if (!foundField)
    {
        return std::unexpected(FailNonThrowing(source, "E0100",
                                               "struct '" + owner.m_Name + "' has no field '" + decl.m_DelegateField +
                                                   "' to delegate " + interfacePath +
                                                   " to; available fields: " + FormatAvailableFields(owner),
                                               decl.m_DelegateSpan));
    }

    // D06: Detect delegation cycles (direct A -> A and multi-hop A -> B -> A).
    {
        std::vector<const Structure*> stack;
        std::set<const Structure*> visited;
        if (auto cyc = CheckDelegationCycleDfs(program, &owner, &interface, stack, visited))
        {
            return std::unexpected(FailNonThrowing(
                source, "E0102", "delegation cycle detected for " + interfacePath + ": " + *cyc, decl.m_DelegateSpan));
        }
    }

    // D05: Nominal conformance verification only (NEVER structural method-name matching).
    const Type k_FieldType = foundField->m_Type;
    if (k_FieldType.Reference())
    {
        return std::unexpected(FailNonThrowing(
            source, "E0413",
            "field '" + foundField->m_Name + "' of reference type '" + DisplayDiagnosticType(program, k_FieldType) +
                "' cannot be delegated for " + interfacePath + "; delegate to an owned value field instead",
            decl.m_DelegateSpan));
    }
    if (!FieldSatisfiesInterfaceNominal(program, k_FieldType, interface, interfaceArgs))
    {
        std::string tail;
        if (!interface.m_Requirements.empty())
        {
            tail = " (missing required conformance for '" + interface.m_Requirements.front().m_Name + "')";
        }
        return std::unexpected(FailNonThrowing(source, "E0413",
                                               "field '" + foundField->m_Name + "' of type '" +
                                                   DisplayDiagnosticType(program, k_FieldType) +
                                                   "' does not implement " + interfacePath + tail,
                                               decl.m_DelegateSpan));
    }

    return ValidatedDelegation{&owner, foundField, foundIndex, k_FieldType};
}

auto IsDelegationEligibleRequirement(const Function& r) -> std::optional<std::string>
{
    if (r.m_AssociatedSyntax || !HasSelfParameter(r.m_Parameters))
    {
        return "type-level (associated) function has no `self` receiver";
    }
    const ReceiverMode k_Mode = ClassifyReceiverMode(r.m_Parameters, false);
    if (k_Mode == ReceiverMode::ByValue)
    {
        return "by-value receiver (`move fn` / `self: Self`) cannot be forwarded through a field borrow";
    }
    if (k_Mode == ReceiverMode::Owner)
    {
        return "owning receiver (`self: own Self`) cannot be forwarded through a field borrow";
    }
    if (k_Mode != ReceiverMode::Shared && k_Mode != ReceiverMode::Mutable)
    {
        return "receiver mode cannot be forwarded through a field borrow";
    }
    if (r.m_AsyncFunction)
    {
        return "async method requirement cannot be delegated automatically";
    }
    for (size_t i = 1; i < r.m_Parameters.size(); ++i)
    {
        if (MentionsBareSelf(r.m_Parameters[i].m_Type))
        {
            return "parameter '" + r.m_Parameters[i].m_Name + "' mentions `Self`";
        }
    }
    if (MentionsBareSelf(r.m_Result))
    {
        return "return type mentions `Self`";
    }
    return std::nullopt;
}

auto SynthesizeDelegatedMethod(Program& program, Unit& unit, const RequirementMatcher& requirements,
                               const Structure& owner, const ValidatedDelegation& targetField,
                               const Interface& interface, Unit* interfaceUnit, const Function& r, const Type& target,
                               const std::string& targetSpelling, const std::string& linkName, Span conformanceSpan,
                               bool exposed, const std::vector<GenericParam>* ownerGenerics,
                               const std::vector<Type>& interfaceArgs,
                               const std::map<std::string, Type>& associatedTypes,
                               const std::map<std::string, Type>& namedInterfaceArgs) -> Function*
{
    const AstArenaScope k_ArenaScope(EnsureArena(unit.m_Module).get());
    auto made = std::make_unique<Function>();
    made->m_Name = targetSpelling + '.' + r.m_Name;
    made->m_LinkName = linkName;
    made->m_Span = conformanceSpan;
    made->m_PublicSymbol = exposed;
    made->m_UnsafeFunction = r.m_UnsafeFunction;
    made->m_AsyncFunction = r.m_AsyncFunction;
    made->m_Receiver = true;
    made->m_WrittenReceiverMode = r.m_WrittenReceiverMode;
    made->m_AssociatedSyntax = false;
    made->m_ExpressionBody = false;
    made->m_MethodType = target;
    made->m_InlineHint = "inline";

    if (ownerGenerics && !ownerGenerics->empty())
    {
        made->m_Generics = *ownerGenerics;
        made->m_OwnerGenerics = ownerGenerics->size();
    }
    const size_t k_MemberBegin = made->m_Generics.size();
    for (const auto& g : r.m_Generics)
    {
        GenericParam gp = g;
        gp.m_Type = ScopedParameter(unit, conformanceSpan, gp.m_Name);
        made->m_Generics.push_back(std::move(gp));
    }

    // Substitute requirement parameters & return type with Self = outer target.
    std::optional<TypeParameters> fnScope;
    if (!made->m_Generics.empty())
    {
        fnScope.emplace(program, made->m_Generics);
    }
    made->m_Parameters.reserve(r.m_Parameters.size());
    for (size_t i = 0; i < r.m_Parameters.size(); ++i)
    {
        Parameter p = r.m_Parameters[i];
        p.m_Type = ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, p.m_Type, target,
                                          namedInterfaceArgs, associatedTypes, p.m_Span);
        p.m_Symbol = static_cast<int>(i);
        made->m_Parameters.push_back(std::move(p));
    }
    made->m_Result = ResolveRequirementType(program, unit, interfaceUnit, interface, requirements, r.m_Result, target,
                                            namedInterfaceArgs, associatedTypes, r.m_Span);
    made->m_NeverResult = r.m_NeverResult;
    if (made->m_Result.m_Form == Type::Form::Result && !program.m_Enumerations->contains(made->m_Result.m_Name))
    {
        made->m_Result = ResolveResultShape(program, unit, made->m_Result, conformanceSpan);
    }

    made->m_BorrowFrom = r.m_BorrowFrom;
    made->m_BorrowFromMore = r.m_BorrowFromMore;
    made->m_BorrowFromFields = r.m_BorrowFromFields;
    made->m_BorrowField = r.m_BorrowField;
    made->m_BorrowCarried = r.m_BorrowCarried;
    made->m_BorrowSource = ComputeBorrowSource(*made);
    if (!made->m_BorrowFromMore.empty())
    {
        auto more = std::make_shared<std::vector<size_t>>();
        for (size_t i = 0; i < made->m_Parameters.size(); ++i)
        {
            if (std::ranges::find(made->m_BorrowFromMore, made->m_Parameters[i].m_Name) != made->m_BorrowFromMore.end())
            {
                more->push_back(i);
            }
        }
        made->m_BorrowSourcesMore = std::move(more);
    }
    made->m_StoreInto = BuildStorePlan(program, *made);

    const ReceiverMode k_RecvMode = ClassifyReceiverMode(made->m_Parameters, false);
    const bool k_MutableRecv = (k_RecvMode == ReceiverMode::Mutable);

    // Build `self.<field>` place and borrow it as `&` or `&mut`.
    auto selfRef = MakeExpr();
    selfRef->m_Kind = Expr::Kind::Name;
    selfRef->m_Span = conformanceSpan;
    selfRef->m_Text = "self";
    selfRef->m_Type = made->m_Parameters[0].m_Type;
    selfRef->m_Symbol = 0;
    selfRef->m_IsPlace = true;

    auto deref = MakeExpr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = conformanceSpan;
    deref->m_Type = target;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = k_MutableRecv;
    deref->m_Args.push_back(std::move(selfRef));

    auto member = MakeExpr();
    member->m_Kind = Expr::Kind::Member;
    member->m_Span = conformanceSpan;
    member->m_Text = targetField.m_Field->m_Name;
    member->m_Type = targetField.m_FieldType;
    member->m_FieldNames.push_back(targetField.m_Field->m_Name);
    member->m_FieldIndices.push_back(targetField.m_FieldIndex);
    member->m_IsPlace = true;
    member->m_MutablePlace = k_MutableRecv;
    member->m_Args.push_back(std::move(deref));

    auto recvBorrow = MakeExpr();
    recvBorrow->m_Kind = Expr::Kind::Borrow;
    recvBorrow->m_Span = conformanceSpan;
    recvBorrow->m_Text = k_MutableRecv ? "&mut" : "&";
    recvBorrow->m_Type = Type::Compose(k_MutableRecv ? Type::Form::MutableReference : Type::Form::SharedReference,
                                       targetField.m_FieldType);
    recvBorrow->m_Args.push_back(std::move(member));

    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::Call;
    call->m_Span = conformanceSpan;
    call->m_Text = r.m_Name;
    call->m_Type = made->m_Result;
    call->m_BoundInterface = &interface;
    call->m_BorrowSource = made->m_BorrowSource;
    call->m_BorrowField = made->m_BorrowField;
    call->m_BorrowSourcesMore = made->m_BorrowSourcesMore;
    call->m_BorrowCarried = made->m_BorrowCarried;
    if (!interfaceArgs.empty())
    {
        call->m_BoundArguments = std::make_shared<std::vector<Type>>(interfaceArgs);
    }

    const Type k_FieldType = targetField.m_FieldType;
    const std::string k_FieldArgsText = CanonicalInterfaceArgs(interfaceArgs);
    if (k_FieldType.m_Form == Type::Form::Parameter || NeedsSubstitution(k_FieldType))
    {
        // Generic field: defer exact method resolution to Instantiator with interface provenance.
        call->m_LinkName = "agni_bound$" + interface.m_ModuleName + '.' + interface.m_Name + '.' + r.m_Name;
    }
    else
    {
        const std::string k_FieldKey = ConformanceKey(program, k_FieldType);
        const auto k_Found = program.m_ConformanceMethods.find({&interface, k_FieldKey, k_FieldArgsText, r.m_Name});
        const Function* targetFn = k_Found != program.m_ConformanceMethods.end() ? k_Found->second.first : nullptr;
        if (!targetFn && interface.m_Generics.empty() && !k_FieldArgsText.empty())
        {
            const auto k_NoArgs = program.m_ConformanceMethods.find({&interface, k_FieldKey, "", r.m_Name});
            if (k_NoArgs != program.m_ConformanceMethods.end())
            {
                targetFn = k_NoArgs->second.first;
            }
        }
        if (!targetFn && !interface.m_Generics.empty())
        {
            // Match template conformance args (e.g. `Reader<T>` on `Inner<T>`) against a
            // concrete generic field's `m_InstanceArgs` (e.g. `Inner<i32>` vs `Reader<i32>`).
            const std::vector<GenericParam>* templateParams = nullptr;
            const std::vector<Type>* fieldInstanceArgs = nullptr;
            if (const auto k_St = program.m_Structures->find(k_FieldType.m_Name);
                k_St != program.m_Structures->end() && k_St->second->m_InstanceOf)
            {
                templateParams = &k_St->second->m_InstanceOf->m_Generics;
                fieldInstanceArgs = &k_St->second->m_InstanceArgs;
            }
            else if (const auto k_En = program.m_Enumerations->find(k_FieldType.m_Name);
                     k_En != program.m_Enumerations->end() && k_En->second->m_InstanceOf)
            {
                templateParams = &k_En->second->m_InstanceOf->m_Generics;
                fieldInstanceArgs = &k_En->second->m_InstanceArgs;
            }
            if (templateParams && fieldInstanceArgs)
            {
                const auto k_SubstituteArgText = [&](std::string text) -> std::string
                {
                    for (size_t gi = 0; gi < templateParams->size() && gi < fieldInstanceArgs->size(); ++gi)
                    {
                        const std::string& pName = (*templateParams)[gi].m_Name;
                        const std::string k_PVal = DisplayType((*fieldInstanceArgs)[gi]);
                        size_t pos = 0;
                        while ((pos = text.find(pName, pos)) != std::string::npos)
                        {
                            const bool k_LeftOk =
                                pos == 0 ||
                                (!std::isalnum(static_cast<unsigned char>(text[pos - 1])) && text[pos - 1] != '_');
                            const size_t k_End = pos + pName.size();
                            const bool k_RightOk =
                                k_End == text.size() ||
                                (!std::isalnum(static_cast<unsigned char>(text[k_End])) && text[k_End] != '_');
                            if (k_LeftOk && k_RightOk)
                            {
                                text.replace(pos, pName.size(), k_PVal);
                                pos += k_PVal.size();
                            }
                            else
                            {
                                pos = k_End;
                            }
                        }
                    }
                    return text;
                };
                for (auto it = program.m_ConformanceMethods.lower_bound({&interface, k_FieldKey, "", ""});
                     it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == &interface &&
                     std::get<1>(it->first) == k_FieldKey;
                     ++it)
                {
                    if (std::get<3>(it->first) == r.m_Name &&
                        k_SubstituteArgText(std::get<2>(it->first)) == k_FieldArgsText)
                    {
                        targetFn = it->second.first;
                        break;
                    }
                }
            }
            else if ((k_FieldType.m_Form == Type::Form::Optional || k_FieldType.m_Form == Type::Form::Result ||
                      (k_FieldType.Slice() && k_FieldType.m_Form == Type::Form::SharedReference)) &&
                     (interfaceArgs.empty() || (interfaceArgs.size() == 1 && interfaceArgs[0] == k_FieldType)))
            {
                const auto k_StripOuter = [](const Type* t) -> const Type*
                {
                    return (t->Reference() && t->m_Element && !(t->Slice() && t->m_Form == Type::Form::SharedReference))
                               ? t->m_Element.get()
                               : t;
                };
                for (auto it = program.m_ConformanceMethods.lower_bound({&interface, k_FieldKey, "", ""});
                     it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == &interface &&
                     std::get<1>(it->first) == k_FieldKey;
                     ++it)
                {
                    const Function* candidate = it->second.first;
                    if (std::get<3>(it->first) == r.m_Name && candidate && !candidate->m_Parameters.empty())
                    {
                        const Type& methodSelf = *k_StripOuter(&candidate->m_Parameters[0].m_Type);
                        if (std::get<2>(it->first) == BoundArgumentsText(interface, {}, methodSelf))
                        {
                            targetFn = candidate;
                            break;
                        }
                    }
                }
            }
        }
        if (targetFn)
        {
            std::vector<Type> callArgs;
            if (k_FieldType.m_Form == Type::Form::Optional && k_FieldType.m_Element)
            {
                callArgs.push_back(*k_FieldType.m_Element);
            }
            else if (k_FieldType.m_Form == Type::Form::Result && k_FieldType.m_Element && k_FieldType.m_Error)
            {
                callArgs.push_back(*k_FieldType.m_Element);
                callArgs.push_back(*k_FieldType.m_Error);
            }
            else if (k_FieldType.Slice() && k_FieldType.m_Form == Type::Form::SharedReference &&
                     k_FieldType.m_Element && k_FieldType.m_Element->m_Element)
            {
                callArgs.push_back(*k_FieldType.m_Element->m_Element);
            }
            else if (const auto k_St = program.m_Structures->find(k_FieldType.m_Name);
                     k_St != program.m_Structures->end() && k_St->second->m_InstanceOf)
            {
                callArgs = k_St->second->m_InstanceArgs;
            }
            else if (const auto k_En = program.m_Enumerations->find(k_FieldType.m_Name);
                     k_En != program.m_Enumerations->end() && k_En->second->m_InstanceOf)
            {
                callArgs = k_En->second->m_InstanceArgs;
            }
            if (!r.m_Generics.empty())
            {
                if (targetFn->m_Generics.size() - std::min(targetFn->m_OwnerGenerics, targetFn->m_Generics.size()) !=
                    r.m_Generics.size())
                {
                    RecordFailure(*unit.m_Source,
                                  Diagnostic{"E0413",
                                             "generic method '" + r.m_Name +
                                                 "' cannot be delegated automatically; write an explicit method",
                                             conformanceSpan, unit.m_Source->Locate(conformanceSpan)});
                    return nullptr;
                }
                for (size_t mi = k_MemberBegin; mi < made->m_Generics.size(); ++mi)
                {
                    callArgs.push_back(made->m_Generics[mi].m_Type);
                }
            }
            if (!callArgs.empty())
            {
                auto ic = std::make_shared<InstanceCall>();
                ic->m_Generic = targetFn;
                ic->m_Args = callArgs;
                if (std::ranges::none_of(callArgs, TypeMentionsParameter))
                {
                    call->m_LinkName = InstanceLinkName(targetFn->m_LinkName, callArgs);
                }
                call->m_InstanceCall = std::move(ic);
            }
            else
            {
                call->m_LinkName = targetFn->m_LinkName;
            }
        }
        else
        {
            call->m_LinkName = "agni_bound$" + interface.m_ModuleName + '.' + interface.m_Name + '.' + r.m_Name;
        }
    }

    call->m_Args.push_back(std::move(recvBorrow));
    for (size_t i = 1; i < made->m_Parameters.size(); ++i)
    {
        auto arg = MakeExpr();
        arg->m_Kind = Expr::Kind::Name;
        arg->m_Span = conformanceSpan;
        arg->m_Text = made->m_Parameters[i].m_Name;
        arg->m_Type = made->m_Parameters[i].m_Type;
        arg->m_Symbol = made->m_Parameters[i].m_Symbol;
        arg->m_IsPlace = true;
        if (!made->m_Parameters[i].m_Type.Reference())
        {
            // Wrap non-reference forwarded parameters in Move (matching DefaultMethods.cpp)
            // because Copy traits are not finalized yet during Registration.
            auto mv = MakeExpr();
            mv->m_Kind = Expr::Kind::Move;
            mv->m_Span = conformanceSpan;
            mv->m_Text = "move";
            mv->m_Type = made->m_Parameters[i].m_Type;
            mv->m_Args.push_back(std::move(arg));
            call->m_Args.push_back(std::move(mv));
        }
        else
        {
            call->m_Args.push_back(std::move(arg));
        }
    }

    auto blk = MakeStmt();
    blk->m_Kind = Stmt::Kind::Block;
    blk->m_Span = conformanceSpan;
    if (made->m_Result.m_Form == Type::Form::Result && made->m_Result.m_Element)
    {
        // Propagate errors via `Expr::Kind::Try` with zero hidden conversion (`m_Wrap = -1`).
        const bool k_VoidOk =
            made->m_Result.m_Element->m_Name == "void" && made->m_Result.m_Element->m_Form == Type::Form::Named;
        auto attempt = MakeExpr();
        attempt->m_Kind = Expr::Kind::Try;
        attempt->m_Text = "$return";
        attempt->m_Span = conformanceSpan;
        attempt->m_Type = *made->m_Result.m_Element;
        attempt->m_Wrap = -1;
        attempt->m_Args.push_back(std::move(call));

        auto okVariant = MakeExpr();
        okVariant->m_Kind = Expr::Kind::Variant;
        okVariant->m_Text = ".ok";
        okVariant->m_Span = conformanceSpan;
        okVariant->m_Type = made->m_Result;
        okVariant->m_Symbol = 0;
        okVariant->m_ResultConstructor = true;
        if (k_VoidOk)
        {
            auto tryStmt = MakeStmt();
            tryStmt->m_Kind = Stmt::Kind::Expression;
            tryStmt->m_Span = conformanceSpan;
            tryStmt->m_Expr = std::move(attempt);
            blk->m_Statements.push_back(std::move(tryStmt));
        }
        else
        {
            okVariant->m_FieldNames.emplace_back("payload");
            okVariant->m_FieldIndices.push_back(0);
            okVariant->m_Args.push_back(std::move(attempt));
        }
        auto retStmt = MakeStmt();
        retStmt->m_Kind = Stmt::Kind::Return;
        retStmt->m_Span = conformanceSpan;
        retStmt->m_Expr = std::move(okVariant);
        blk->m_Statements.push_back(std::move(retStmt));
    }
    else
    {
        auto stmt = MakeStmt();
        stmt->m_Kind = made->m_Result.m_Name == "void" ? Stmt::Kind::Expression : Stmt::Kind::Return;
        stmt->m_Span = conformanceSpan;
        stmt->m_Expr = std::move(call);
        blk->m_Statements.push_back(std::move(stmt));
    }
    made->m_Body = std::move(blk);

    Function* raw = made.get();
    unit.m_Module.m_SynthesizedMethods.push_back(std::move(made));
    unit.m_Module.m_DelegatedForwarders.push_back(
        {raw, owner.m_Name, targetField.m_Field->m_Name, &interface, conformanceSpan});
    return raw;
}

} // namespace Agni

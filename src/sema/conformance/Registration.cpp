#include "sema/conformance/Registration.hpp"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/Substitution.hpp"
#include "sema/body/AsyncOperations.hpp"
#include "sema/conformance/AssociatedChecks.hpp"
#include "sema/conformance/AssociatedConstants.hpp"
#include "sema/conformance/DefaultMethods.hpp"
#include "sema/conformance/Delegation.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Rules.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/passes/MarkerDeclarations.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/types/TemplateResolution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
[[nodiscard]]
auto FindMutableInterface(Unit* owner, const Interface* target) -> Interface*
{
    if (!owner || !target)
    {
        return nullptr;
    }
    for (auto& iface : owner->m_Module.m_Interfaces)
    {
        if (&iface == target)
        {
            return &iface;
        }
    }
    return nullptr;
}
auto ReceiverModeLabel(ReceiverMode mode) noexcept -> std::string_view
{
    switch (mode)
    {
    case ReceiverMode::None:
        return "an associated function (no `self` receiver)";
    case ReceiverMode::Shared:
        return "a shared receiver (`fn` / `self: &Self`)";
    case ReceiverMode::Mutable:
        return "a mutable receiver (`mut fn` / `self: &mut Self`)";
    case ReceiverMode::ByValue:
        return "a by-value receiver (`move fn` / `self: Self`)";
    case ReceiverMode::Owner:
        return "an owning receiver (`self: own Self`)";
    case ReceiverMode::FieldView:
        return "a field-view receiver";
    }
    return "a receiver";
}
auto NormalizeReceiverForMismatch(const Function& f) noexcept -> ReceiverMode
{
    return f.m_AssociatedSyntax ? ReceiverMode::None : ClassifyReceiverMode(f.m_Parameters, false);
}
auto ReceiverMismatchDetail(const Function& req, const Function& impl) -> std::string
{
    const ReceiverMode k_Req = NormalizeReceiverForMismatch(req);
    const ReceiverMode k_Impl = NormalizeReceiverForMismatch(impl);
    if (k_Req == k_Impl)
    {
        return {};
    }
    if (k_Req == ReceiverMode::None)
    {
        return ": requirement is " + std::string(ReceiverModeLabel(k_Req)) +
               ", but implementation is an instance method taking " + std::string(ReceiverModeLabel(k_Impl));
    }
    if (k_Impl == ReceiverMode::None)
    {
        return ": requirement is an instance method taking " + std::string(ReceiverModeLabel(k_Req)) +
               ", but implementation is " + std::string(ReceiverModeLabel(k_Impl));
    }
    return ": requirement expects " + std::string(ReceiverModeLabel(k_Req)) + ", but implementation has " +
           std::string(ReceiverModeLabel(k_Impl));
}
auto RejectInterfaceImplDefaults(Source& source, const Function& f, const std::string& interfacePath,
                                 const std::string& reqName, const std::string& targetDesc) -> SemaBailKind
{
    for (const auto& p : f.m_Parameters)
    {
        if (p.m_HasDefault)
        {
            const Span k_Span = p.m_DefaultSpan.m_End > p.m_DefaultSpan.m_Start ? p.m_DefaultSpan : p.m_Span;
            std::string message = "parameter default on '";
            message += p.m_Name;
            message += "' is not allowed because '";
            message += f.m_Name;
            message += "' implements interface requirement '";
            message += interfacePath;
            message += "::";
            message += reqName;
            message += "' (declared in conformance ";
            message += targetDesc;
            message += "); remove the default or add a separate convenience method";
            return FailNonThrowing(source, "E0413", std::move(message), k_Span);
        }
    }
    return SemaBailKind::None;
}
void CheckConformanceSafetyWithParents(Source& source, bool unsafeMarker, const Interface& interface,
                                       const std::vector<ReachableInterface>& parents, Span span, bool beta2026 = false)
{
    if (interface.m_UnsafeInterface)
    {
        if (beta2026 && !unsafeMarker)
        {
            std::string message = "interface ";
            message += interface.m_Name;
            message += " is an unsafe interface; write `: unsafe ";
            message += interface.m_Name;
            message += "` and keep its documented contract";
            RecordFailure(source, Diagnostic{"E0422", std::move(message), span, source.Locate(span)});
            return;
        }
        CheckConformanceSafety(source, unsafeMarker, interface, span);
        return;
    }
    for (const auto& reach : parents)
    {
        if (reach.m_UnsafeRequired && reach.m_Interface)
        {
            if (!unsafeMarker)
            {
                std::string message = "interface ";
                message += interface.m_Name;
                message += " inherits from unsafe interface ";
                message += reach.m_Interface->m_Name;
                message += beta2026 ? "; write `: unsafe " : "; write `impl unsafe ";
                message += interface.m_Name;
                message += "` and keep its documented contract";
                RecordFailure(source, Diagnostic{"E0422", std::move(message), span, source.Locate(span)});
            }
            return;
        }
    }
    CheckConformanceSafety(source, unsafeMarker, interface, span);
}
auto SanitizeLinkToken(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        const unsigned char k_U = static_cast<unsigned char>(k_Ch);
        if (std::isalnum(k_U) || k_Ch == '_' || k_Ch == '.')
        {
            out.push_back(k_Ch);
        }
        else
        {
            out.push_back('_');
        }
    }
    return out;
}
auto SubstituteFieldInstanceArgs(Program& program, const Type& fieldType, const Type& assocType) -> Type
{
    if (!TypeMentionsParameter(assocType))
    {
        return assocType;
    }
    const std::vector<GenericParam>* templateParams = nullptr;
    const std::vector<Type>* instanceArgs = nullptr;
    if (const auto k_S = program.m_Structures->find(fieldType.m_Name);
        k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
    {
        templateParams = &k_S->second->m_InstanceOf->m_Generics;
        instanceArgs = &k_S->second->m_InstanceArgs;
    }
    else if (const auto k_E = program.m_Enumerations->find(fieldType.m_Name);
             k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
    {
        templateParams = &k_E->second->m_InstanceOf->m_Generics;
        instanceArgs = &k_E->second->m_InstanceArgs;
    }
    if (!templateParams || !instanceArgs)
    {
        return assocType;
    }
    std::function<Type(const Type&)> map = [&](const Type& t) -> Type
    {
        if (t.m_Form == Type::Form::Parameter)
        {
            const auto k_Inner = ProjectionParts(t);
            for (size_t i = 0; i < templateParams->size() && i < instanceArgs->size(); ++i)
            {
                if (k_Inner && (*templateParams)[i].m_Name == k_Inner->first)
                {
                    return ProjectAssociated(program, (*templateParams)[i], (*instanceArgs)[i], t, templateParams,
                                             instanceArgs);
                }
                if ((*templateParams)[i].m_Name == t.m_Name.Str())
                {
                    return (*instanceArgs)[i];
                }
            }
            return t;
        }
        if (!TypeMentionsParameter(t))
        {
            return t;
        }
        if (t.m_Form == Type::Form::Named)
        {
            return SubstituteInstanceType(program, t, map);
        }
        if (t.SignatureLeaf())
        {
            return t.MapSignature(map);
        }
        if (t.m_Form == Type::Form::Tuple && t.m_Params)
        {
            std::vector<Type> elems;
            elems.reserve(t.m_Params->size());
            for (const auto& elem : *t.m_Params)
            {
                elems.push_back(map(elem));
            }
            return Type::Tuple(std::move(elems));
        }
        if (!t.m_Element)
        {
            return t;
        }
        auto element = map(*t.m_Element);
        if (t.m_Form == Type::Form::Result && t.m_Error)
        {
            return Type::Result(std::move(element), map(*t.m_Error));
        }
        if (t.m_Form == Type::Form::Array)
        {
            return RebuildArrayType(std::move(element), t);
        }
        return Type::Compose(t.m_Form, std::move(element));
    };
    return map(assocType);
}
auto MergeParentAssociatedTypes(Program& program, const Interface& interface, const std::vector<Type>& interfaceArgs,
                                const Type& target, const std::string& targetKey,
                                const std::map<std::string, Type>& ownTypes) -> std::map<std::string, Type>
{
    std::map<std::string, Type> merged = ownTypes;
    if (interface.m_Parents.empty())
    {
        return merged;
    }
    const auto k_Parents = CollectTransitiveParents(interface, interfaceArgs, program, &target);
    for (const auto& reach : k_Parents)
    {
        if (!reach.m_Interface || reach.m_Interface->m_Poisoned)
        {
            continue;
        }
        auto table = program.m_AssociatedTypes.end();
        if (!reach.m_Interface->m_Generics.empty())
        {
            table = program.m_AssociatedTypes.find(
                {reach.m_Interface, targetKey + '|' + CanonicalInterfaceArgs(reach.m_Args)});
        }
        if (table == program.m_AssociatedTypes.end())
        {
            table = program.m_AssociatedTypes.find({reach.m_Interface, targetKey});
        }
        if (table == program.m_AssociatedTypes.end())
        {
            continue;
        }
        for (const auto& [k_Name, k_Type] : table->second)
        {
            merged.emplace(k_Name, k_Type);
        }
    }
    return merged;
}
} // namespace

void ConformanceRegistration::Register(Unit& unit, Source* operationSource)
{
    CheckStatements(unit, operationSource);
    CheckListed(unit, operationSource);
    m_Constants.CheckUnclaimed(m_Recovery, unit);
}
void ConformanceRegistration::CheckStatements(Unit& unit, Source* operationSource)
{
    auto& program = m_Program;
    auto& module = unit.m_Module;
    auto& source = *unit.m_Source;
    m_Declared.clear();
    for (size_t index = 0; index < module.m_StatementRecords.size(); ++index)
    {
        auto& impl = module.m_StatementRecords[index];
        m_Recovery.Check(
            source, impl,
            [&]() -> SemaBailKind
            {
                const std::string k_Path = impl.m_InterfaceType.m_Name;
                auto resolved = ResolveInterface(program, unit, impl.m_InterfaceType, impl.m_InterfaceSpan,
                                                 [&]() -> std::expected<Type, SemaBailKind>
                                                 {
                                                     return *impl.m_ResolvedTarget;
                                                 });
                if (resolved.m_Bail != SemaBailKind::None)
                {
                    return resolved.m_Bail;
                }
                Interface* interface = resolved.m_Interface;
                const Module* home = resolved.m_Home;
                Unit* owner = resolved.m_Owner;
                const std::string& instance = resolved.m_Instance;
                const std::map<std::string, Type>& arguments = resolved.m_Arguments;
                auto& instanceArguments = resolved.m_InstanceArguments;
                const bool k_LocalArgument = resolved.m_LocalArgument;
                const auto& target = *impl.m_ResolvedTarget;
                const auto k_TransitiveParents =
                    CollectTransitiveParents(*interface, instanceArguments, program, &target);
                CheckConformanceSafetyWithParents(source, impl.m_UnsafeMarker, *interface, k_TransitiveParents,
                                                  impl.m_Span);
                const bool k_IsOption = target.m_Form == Type::Form::Optional;
                const bool k_IsResult = target.m_Form == Type::Form::Result;
                const bool k_IsSlice = target.Slice() && target.m_Form == Type::Form::SharedReference;
                const bool k_IsBuiltinGeneric = k_IsOption || k_IsResult || k_IsSlice;
                // A statement reads in its own spelling (`u32 impl Hash`, D715).
                const std::string k_What = DisplayType(target) + " impl " + k_Path;
                const auto k_Structure = program.m_Structures->find(target.m_Name);
                const auto k_Enumeration = program.m_Enumerations->find(target.m_Name);
                const bool k_Primitive = k_IsBuiltinGeneric || (k_Structure == program.m_Structures->end() &&
                                                                IsStatementMethodTarget(program, target) &&
                                                                k_Enumeration == program.m_Enumerations->end());
                if (!k_IsBuiltinGeneric && k_Structure == program.m_Structures->end() &&
                    !IsStatementMethodTarget(program, target))
                {
                    return FailNonThrowing(source, "E0901", "impls for this kind of type are not implemented",
                                           impl.m_TargetSpan);
                }
                // A primitive or built-in optional has no defining module: only the
                // interface's module may impl for it (D570; spec 11 coherence).
                std::string typeModule;
                std::string typeName = k_IsOption   ? std::string("Option")
                                       : k_IsResult ? std::string("Result")
                                       : k_IsSlice  ? std::string("Slice")
                                                    : target.m_Name.Str();
                bool typePublic = true;
                if (k_IsBuiltinGeneric)
                {
                }
                else if (k_Structure != program.m_Structures->end())
                {
                    typeModule = k_Structure->second->m_ModuleName;
                    typeName = k_Structure->second->m_Name;
                    typePublic = k_Structure->second->m_PublicSymbol;
                }
                else if (!k_Primitive)
                {
                    typeModule = k_Enumeration->second->m_ModuleName;
                    typeName = k_Enumeration->second->m_Name;
                    typePublic = k_Enumeration->second->m_PublicSymbol;
                }
                const bool k_Foreign = typeModule != module.m_Name;
                // Spec 11 coherence, one rule (D700): the module defines T, I or a type
                // in I's arguments (`f32 impl Mul<Vec3>;` lives in Vec3's module).
                if (k_Foreign && home != &module && !k_LocalArgument)
                {
                    return FailNonThrowing(source, "E0415",
                                           "conformance " + k_What +
                                               " must be in the module defining one of its parts: "
                                               "the interface (" +
                                               home->m_Name + ")" +
                                               (k_Primitive ? "" : ", the type (" + typeModule + ")") +
                                               " or a type in the interface's arguments" +
                                               (k_Primitive ? "; a primitive has no module" : ""),
                                           impl.m_Span);
                }
                // The parser names each method after the written target; only the bare
                // local type name, or a module path to a foreign type, finds its type in
                // the signature pass (an alias or a path through the module's own name
                // poisons the methods quietly).
                if (k_Primitive && !k_IsBuiltinGeneric && impl.m_Target.m_Name != target.m_Name)
                {
                    return FailNonThrowing(source, "E0111",
                                           "conformance through an alias is not supported; name the "
                                           "primitive '" +
                                               DisplayType(target) + "'",
                                           impl.m_TargetSpan);
                }
                if (k_Foreign && !k_Primitive &&
                    !NamesForeignType(program, unit, impl.m_Target.m_Name, typeName, typeModule))
                {
                    return FailNonThrowing(source, "E0111",
                                           "conformance through an alias is not supported; name the type "
                                           "by its module path",
                                           impl.m_TargetSpan);
                }
                const auto k_Key = ConformanceKey(program, target); // D479: template's name
                if (!k_Foreign && module.m_Name + '.' + impl.m_Target.m_Name != k_Key)
                {
                    return FailNonThrowing(source, "E0111",
                                           std::string(impl.m_Target.m_Name.Find('.') != std::string::npos
                                                           ? "conformance through a qualified path"
                                                           : "conformance through an alias") +
                                               " is not supported; name the struct '" +
                                               target.m_Name.Substr(module.m_Name.size() + 1) + "'",
                                           impl.m_TargetSpan);
                }
                const std::string k_TargetKey = k_IsOption   ? std::string("Option")
                                                : k_IsResult ? std::string("Result")
                                                : k_IsSlice  ? std::string("Slice")
                                                             : target.m_Name.Str();
                auto& lists = m_Declared[{instance, k_TargetKey}];
                if (std::ranges::find(lists, instanceArguments) != lists.end())
                {
                    return FailNonThrowing(source, "E0418",
                                           "interface " + k_Path + " is already implemented for " + DisplayType(target),
                                           impl.m_Span);
                }
                if (const auto k_Bail = ClaimConformance(program, source, interface, k_Key, instanceArguments, module,
                                                         impl.m_Span, k_Path, target);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                // IS1 A6 slice 3: the conformance_methods args text
                // (check_conformances').
                std::string argumentsText;
                for (const auto& a : instanceArguments)
                {
                    argumentsText += DisplayType(a) + ',';
                }
                lists.push_back(std::move(instanceArguments));
                // Bound satisfaction (c3 slice 2) trusts the declaration; its body errors
                // are reported here, not again at every generic call. Bounds never name a
                // generic interface, so this key is (interface, type) only; the
                // `declared` lists above compare the interface's arguments structurally
                // (E0418), so `Into<A>` and `Into<B>` for one type are two impls sharing
                // this one conformance entry.
                if (program.m_Conformances.emplace(interface, k_Key).second && &unit == program.m_Units[0].get())
                {
                    program.m_RootConformances.emplace(interface, k_Key);
                }
                if (const auto k_Bail =
                        RegisterConditions(program, unit, impl.m_StatementGenerics, interface, k_Key, argumentsText);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                struct StatementContract
                {
                    const Interface* m_Interface = nullptr;
                    Unit* m_Owner = nullptr;
                    std::map<std::string, Type> m_NamedArgs;
                    std::vector<Type> m_InstanceArgs;
                    std::string m_ArgumentsText;
                    std::map<std::string, Type> m_Types;
                    bool m_Reused = false;
                };
                std::vector<StatementContract> contracts;
                contracts.reserve(1 + k_TransitiveParents.size());
                contracts.push_back({interface, owner, arguments, lists.back(), argumentsText, {}, false});
                for (const auto& reach : k_TransitiveParents)
                {
                    if (!reach.m_Interface || reach.m_Interface->m_Poisoned)
                    {
                        continue;
                    }
                    const std::string k_ParentArgsText = CanonicalInterfaceArgs(reach.m_Args);
                    const std::string k_ParentInstance =
                        reach.m_Interface->m_ModuleName + '.' + reach.m_Interface->m_Name;
                    bool reused = false;
                    if (program.m_ConformanceHomes.contains({reach.m_Interface, k_Key, k_ParentArgsText}))
                    {
                        reused = true;
                    }
                    else
                    {
                        auto& parentLists = m_Declared[{k_ParentInstance, k_TargetKey}];
                        if (std::ranges::find(parentLists, reach.m_Args) != parentLists.end())
                        {
                            reused = true;
                        }
                        else
                        {
                            parentLists.push_back(reach.m_Args);
                            program.m_ConformanceHomes.emplace(
                                std::tuple<const Interface*, std::string, std::string>{reach.m_Interface, k_Key,
                                                                                       k_ParentArgsText},
                                &module);
                        }
                    }
                    if (program.m_Conformances.emplace(reach.m_Interface, k_Key).second &&
                        &unit == program.m_Units[0].get())
                    {
                        program.m_RootConformances.emplace(reach.m_Interface, k_Key);
                    }
                    if (!reused)
                    {
                        if (const auto k_Bail = RegisterConditions(program, unit, impl.m_StatementGenerics,
                                                                   reach.m_Interface, k_Key, k_ParentArgsText);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                    }
                    std::map<std::string, Type> parentNamedArgs;
                    for (size_t gi = 0; gi < reach.m_Interface->m_Generics.size() && gi < reach.m_Args.size(); ++gi)
                    {
                        parentNamedArgs.emplace(reach.m_Interface->m_Generics[gi].m_Name, reach.m_Args[gi]);
                    }
                    contracts.push_back({reach.m_Interface,
                                         FindInterfaceUnit(program, *reach.m_Interface),
                                         std::move(parentNamedArgs),
                                         reach.m_Args,
                                         k_ParentArgsText,
                                         {},
                                         reused});
                }
                std::optional<TypeParameters> stmtScope;
                if (!impl.m_StatementGenerics.empty())
                {
                    stmtScope.emplace(program, impl.m_StatementGenerics);
                }
                for (auto& a : impl.m_Types)
                {
                    std::vector<StatementContract*> owners;
                    for (auto& sc : contracts)
                    {
                        if (sc.m_Reused)
                        {
                            continue;
                        }
                        if (std::ranges::any_of(sc.m_Interface->m_Types,
                                                [&](const auto& r)
                                                {
                                                    return r.m_Name == a.m_Name;
                                                }))
                        {
                            owners.push_back(&sc);
                        }
                    }
                    if (owners.empty())
                    {
                        return FailNonThrowing(source, "E0413",
                                               "'" + a.m_Name + "' is not an associated type of " + k_Path, a.m_Span);
                    }
                    if (owners.size() > 1)
                    {
                        return FailNonThrowing(source, "E0416",
                                               "associated type '" + a.m_Name + "' is ambiguous for " + k_Path +
                                                   ": declared by both " + owners[0]->m_Interface->m_Name + " and " +
                                                   owners[1]->m_Interface->m_Name,
                                               a.m_Span);
                    }
                    auto& targetContract = *owners.front();
                    const auto k_AssocType = ResolveType(program, unit, *a.m_Type, a.m_Span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                    a.m_Resolved = k_AssocType;
                    if (!targetContract.m_Types.emplace(a.m_Name, k_AssocType).second)
                    {
                        return FailNonThrowing(source, "E0101", "duplicate associated type '" + a.m_Name + "'",
                                               a.m_Span);
                    }
                    if (const auto k_Bail = CheckAssociatedOwnership(source, *targetContract.m_Interface, a.m_Name,
                                                                     k_AssocType, a.m_Span);
                        k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    m_AssociatedChecks.Enqueue(
                        {&unit, targetContract.m_Owner, targetContract.m_Interface, a.m_Name, k_AssocType, a.m_Span});
                }
                for (const auto& sc : contracts)
                {
                    if (sc.m_Reused)
                    {
                        continue;
                    }
                    const std::string k_ContractWhat = DisplayType(target) + " impl " +
                                                       (sc.m_Interface == interface ? k_Path : sc.m_Interface->m_Name);
                    for (const auto& r : sc.m_Interface->m_Types)
                    {
                        if (!sc.m_Types.contains(r.m_Name))
                        {
                            return RecordStop(source,
                                              MissingRequirementDiagnostic(
                                                  source, *sc.m_Interface, impl.m_Target.m_Name.Str(),
                                                  MissingRequirement::Kind::AssocType, r.m_Name,
                                                  k_ContractWhat + " is missing associated type '" + r.m_Name + "'",
                                                  impl.m_Span));
                        }
                    }
                    Interface* mutableInterface = FindMutableInterface(
                        sc.m_Owner ? sc.m_Owner : FindInterfaceUnit(program, *sc.m_Interface), sc.m_Interface);
                    assert(mutableInterface != nullptr);
                    if (mutableInterface)
                    {
                        if (const auto k_Bail = m_Constants.CheckNonThrowing(
                                program, unit, sc.m_Owner, *mutableInterface, impl.m_Target.m_Name.Str(), k_Key,
                                k_ContractWhat, impl.m_Span);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                    }
                    // D475: `T.Name` maps through this once a generic instance binds T.
                    if (&unit == program.m_Units[0].get() &&
                        !program.m_AssociatedTypes.contains({sc.m_Interface, k_TargetKey}))
                    {
                        program.m_RootAssociatedTypes.emplace(sc.m_Interface, k_TargetKey);
                    }
                    program.m_AssociatedTypes[{sc.m_Interface, k_TargetKey}] = sc.m_Types;
                    if (!sc.m_Interface->m_Generics.empty())
                    { // D737: also keyed with the args
                        const std::string k_WithArgs =
                            std::string(k_TargetKey).append(1, '|').append(sc.m_ArgumentsText);
                        if (&unit == program.m_Units[0].get() &&
                            !program.m_AssociatedTypes.contains({sc.m_Interface, k_WithArgs}))
                        {
                            program.m_RootAssociatedTypes.emplace(sc.m_Interface, k_WithArgs);
                        }
                        program.m_AssociatedTypes[{sc.m_Interface, k_WithArgs}] = sc.m_Types;
                    }
                }
                const bool k_Exposed = interface->m_PublicSymbol && typePublic;
                std::map<std::pair<const Interface*, std::string>, std::set<std::string>> implemented;
                for (auto& f : module.m_Functions)
                {
                    if (f.m_ConformanceStatement != index &&
                        std::ranges::find(f.m_AlsoImplements, index) == f.m_AlsoImplements.end())
                    {
                        continue;
                    }
                    const auto k_Method = f.m_Name.substr(f.m_Name.rfind('.') + 1);
                    if (f.m_Poisoned)
                    {
                        for (const auto& sc : contracts)
                        {
                            if (std::ranges::any_of(sc.m_Interface->m_Requirements,
                                                    [&](const auto& cand)
                                                    {
                                                        return cand.m_Name == k_Method;
                                                    }))
                            {
                                implemented[{sc.m_Interface, sc.m_ArgumentsText}].insert(k_Method);
                            }
                        }
                        continue; // its own error is reported
                    }
                    std::vector<std::pair<StatementContract*, const Function*>> matchedReqs;
                    for (auto& sc : contracts)
                    {
                        for (const auto& candidate : sc.m_Interface->m_Requirements)
                        {
                            if (candidate.m_Name == k_Method)
                            {
                                matchedReqs.emplace_back(&sc, &candidate);
                            }
                        }
                    }
                    if (matchedReqs.empty())
                    {
                        std::string message = "'" + k_Method;
                        message += "' is not a requirement of ";
                        message += k_Path;
                        return FailNonThrowing(source, "E0413", std::move(message), f.m_Span);
                    }
                    bool anyFresh = false;
                    for (auto& [sc, r] : matchedReqs)
                    {
                        implemented[{sc->m_Interface, sc->m_ArgumentsText}].insert(k_Method);
                        const std::string k_ReqPath = sc->m_Interface == interface ? k_Path : sc->m_Interface->m_Name;
                        if (const auto k_Bail = RejectInterfaceImplDefaults(source, f, k_ReqPath, r->m_Name, k_What);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                        if (sc->m_Reused)
                        {
                            continue;
                        }
                        anyFresh = true;
                        if (const auto k_Bail = CheckOperatorResult(program, source, *sc->m_Interface, f);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                        if (const auto k_Bail = CheckRequirementBounds(source, k_ReqPath, f, impl.m_StatementGenerics);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                        const RequirementBindings k_C{sc->m_Owner, &target, sc->m_Types, sc->m_Interface,
                                                      sc->m_NamedArgs};
                        if (const auto k_Bail = CheckLendingImplementation(source, *k_C.m_Interface, *r, f);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                        SemaBailKind matchBail = SemaBailKind::None;
                        const bool k_Same = m_Requirements.MatchesNonThrowing(*r, f, k_C, matchBail);
                        if (matchBail != SemaBailKind::None)
                        {
                            return matchBail;
                        }
                        if (!k_Same)
                        {
                            std::string message = "'" + k_Method;
                            message += "' does not match the signature ";
                            message += k_ReqPath;
                            message += " requires (after Self = ";
                            message += DisplayType(target);
                            message += ')';
                            message += ReceiverMismatchDetail(*r, f);
                            return FailNonThrowing(source, "E0413", std::move(message), f.m_Span);
                        }
                        const bool k_ReqExposed = sc->m_Interface->m_PublicSymbol && typePublic;
                        if ((k_Exposed || k_ReqExposed) && !f.m_PublicSymbol)
                        {
                            std::string message = "'" + k_Method;
                            message += "' implements public interface ";
                            message += k_ReqPath;
                            message += " for a public type, so it must be 'pub'";
                            return FailNonThrowing(source, "E0417", std::move(message), f.m_Span);
                        }
                        // IS1 A6 slice 3: bound dispatch reaches a statement's method by key
                        // (a qualified member has no `T.m` link name).
                        program.m_ConformanceMethods[{sc->m_Interface, k_Key, sc->m_ArgumentsText, k_Method}] = {
                            &f, &module};
                        if (r->m_AsyncFunction)
                        {
                            RecordAssociatedOperation(program, unit, operationSource, f, r->m_Name, sc->m_Types);
                        }
                    }
                    (void)anyFresh;
                }
                for (auto& sc : contracts)
                {
                    if (sc.m_Reused)
                    {
                        continue;
                    }
                    const std::string k_ContractPath = sc.m_Interface == interface ? k_Path : sc.m_Interface->m_Name;
                    const std::string k_ContractWhat = DisplayType(target) + " impl " + k_ContractPath;
                    const bool k_ContractExposed = sc.m_Interface->m_PublicSymbol && typePublic;
                    for (const auto& r : sc.m_Interface->m_Requirements)
                    {
                        if (!implemented[{sc.m_Interface, sc.m_ArgumentsText}].contains(r.m_Name))
                        {
                            if (r.m_DefaultTemplate)
                            {
                                // C05/C06: diamond defaults sharing the same origin template are not ambiguous;
                                // distinct competing defaults without an explicit method are E0416.
                                for (const auto& otherSc : contracts)
                                {
                                    if (otherSc.m_Interface == sc.m_Interface &&
                                        otherSc.m_ArgumentsText == sc.m_ArgumentsText)
                                    {
                                        continue;
                                    }
                                    for (const auto& o : otherSc.m_Interface->m_Requirements)
                                    {
                                        if (o.m_Name == r.m_Name && o.m_DefaultTemplate &&
                                            o.m_DefaultTemplate != r.m_DefaultTemplate)
                                        {
                                            return FailNonThrowing(
                                                source, "E0416",
                                                "'" + r.m_Name + "' has colliding default implementations from " +
                                                    k_ContractPath + " and " + otherSc.m_Interface->m_Name + " for " +
                                                    DisplayType(target) + "; implement `fn " +
                                                    impl.m_Target.m_Name.Str() + '.' + r.m_Name + "` explicitly",
                                                impl.m_Span);
                                        }
                                    }
                                }
                                std::string link =
                                    "agni_fn_" + unit.m_Module.m_Name + "$stmt$" + std::to_string(index) + '$' + k_Key;
                                if (contracts.size() > 1 || !sc.m_ArgumentsText.empty())
                                {
                                    link += '$' + SanitizeLinkToken(sc.m_Interface->m_Name);
                                    if (!sc.m_ArgumentsText.empty())
                                    {
                                        link += '$' + SanitizeLinkToken(sc.m_ArgumentsText);
                                    }
                                }
                                link += '.' + r.m_Name;
                                const auto k_MergedTypes = MergeParentAssociatedTypes(
                                    program, *sc.m_Interface, sc.m_InstanceArgs, target, k_TargetKey, sc.m_Types);
                                Function* fn = SynthesizeDefaultMethod(
                                    program, m_Defaults, unit, *sc.m_Interface, r, target, impl.m_Target.m_Name.Str(),
                                    link, impl.m_Span, k_ContractExposed,
                                    impl.m_StatementGenerics.empty() ? nullptr : &impl.m_StatementGenerics,
                                    sc.m_InstanceArgs, k_MergedTypes, index);
                                program.m_ConformanceMethods[{sc.m_Interface, k_Key, sc.m_ArgumentsText, r.m_Name}] = {
                                    fn, &module};
                                if (r.m_AsyncFunction)
                                {
                                    RecordAssociatedOperation(program, unit, operationSource, *fn, r.m_Name,
                                                              sc.m_Types);
                                }
                                if (const auto k_StIt = program.m_Structures->find(k_Key);
                                    k_StIt != program.m_Structures->end())
                                {
                                    if (!k_StIt->second->m_InterfaceMethods)
                                    {
                                        k_StIt->second->m_InterfaceMethods = std::make_unique<
                                            std::map<std::string, std::pair<Function*, const Module*>>>();
                                    }
                                    (*k_StIt->second->m_InterfaceMethods)[r.m_Name] = {fn, &module};
                                }
                                continue;
                            }
                            return RecordStop(source, MissingRequirementDiagnostic(
                                                          source, *sc.m_Interface, impl.m_Target.m_Name.Str(),
                                                          MissingRequirement::Kind::Method, r.m_Name,
                                                          k_ContractWhat + " is missing method '" + r.m_Name + "'",
                                                          impl.m_Span));
                        }
                    }
                    program.m_AssociatedTypes[{sc.m_Interface, k_TargetKey}] = sc.m_Types;
                    if (!sc.m_Interface->m_Generics.empty())
                    {
                        const std::string k_WithArgs =
                            std::string(k_TargetKey).append(1, '|').append(sc.m_ArgumentsText);
                        program.m_AssociatedTypes[{sc.m_Interface, k_WithArgs}] = sc.m_Types;
                    }
                }
                return SemaBailKind::None;
            });
    }
}
namespace
{
// IS1 A2 (spec 11): list conformances `struct T impl I, J` / `enum E impl I`
// (T's module by construction, so coherence holds) and module-scope `type
// T.Name = X;`. Requirement `m` of (I, T) is the inherent `fn T.m`; one method
// may meet several interfaces. Runs after the unit's signature pass, before
// instance bounds are checked (D478).
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
// (Conformance)
struct ListConformance
{
    ConformanceDecl* m_Declaration;
    ResolvedInterface m_Interface;
    RequirementBindings m_Bindings;
    std::string m_Key;
    std::string m_Arguments;
    bool m_IsInherited = false;
    std::string m_DelegateField = {};
    Span m_DelegateSpan = {};
    std::vector<std::pair<std::string, std::string>> m_ConflictingDelegates = {};
};
} // namespace
void ConformanceRegistration::CheckListed(Unit& unit, Source* operationSource)
{
    auto& program = m_Program;
    auto& module = unit.m_Module;
    auto& source = *unit.m_Source;
    // Owner -> its module-scope methods, built once (no impls x fns scan).
    std::map<std::string, std::map<std::string, Function*>> methods;
    for (auto& f : module.m_Functions)
    {
        const auto k_Dot = f.m_Name.find('.');
        if (!f.m_ConformanceStatement && !f.m_ReceiverPath && k_Dot != std::string::npos)
        {
            methods[f.m_Name.substr(0, k_Dot)].emplace(f.m_Name.substr(k_Dot + 1), &f);
        }
    }
    // IS1 A6: (owner, interface, resolved args, method) -> the qualified member.
    std::map<std::tuple<std::string, const Interface*, std::string, std::string>, Function*> qualified;
    std::set<const Function*> qualifiedUsed;
    for (auto& f : module.m_Functions)
    {
        if (!f.m_ConformanceQualifier || f.m_Poisoned || f.m_ConformanceStatement ||
            f.m_ReceiverPath->m_Name.Str().find('.') != std::string::npos)
        {
            continue;
        }
        m_Recovery.Enter(
            source, f,
            [&]() -> SemaBailKind
            {
                const auto k_Resolved = ResolveInterface(program, unit, *f.m_ConformanceQualifier, f.m_Span,
                                                         [&]() -> std::expected<Type, SemaBailKind>
                                                         {
                                                             return ResolveConformanceTargetNonThrowing(
                                                                 program, unit, *f.m_ReceiverPath, f.m_Span);
                                                         });
                if (k_Resolved.m_Bail != SemaBailKind::None)
                {
                    return k_Resolved.m_Bail;
                }
                std::string arguments;
                for (const auto& a : k_Resolved.m_InstanceArguments)
                {
                    arguments += DisplayType(a) + ',';
                }
                const auto k_Dot = f.m_Name.rfind('.');
                qualified[{f.m_Name.substr(0, k_Dot), k_Resolved.m_Interface, arguments, f.m_Name.substr(k_Dot + 1)}] =
                    &f;
                return SemaBailKind::None;
            });
    }
    std::vector<ListConformance> list;
    list.reserve(module.m_Conformances.size());
    // Targets with a conformance whose interface failed to resolve: their `type
    // T.Name` cannot be matched, so it stays silent (one diagnostic per mistake).
    std::set<std::string> failedTargets;
    for (auto& decl : module.m_Conformances)
    {
        if (decl.m_Statement)
        {
            continue; // IS1 A3
        }
        bool resolving = false;
        const auto k_NoteFailure = [&]
        {
            if (decl.m_Poisoned && resolving)
            {
                failedTargets.insert(decl.m_Target.m_Name.Str());
            }
        };
        m_Recovery.Check(
            source, decl,
            [&]() -> SemaBailKind
            {
                const std::string k_Path = decl.m_InterfaceType.m_Name;
                if (decl.m_Negated || IsMarkerOverride(unit, decl))
                {
                    return SemaBailKind::None; // H4.1 / LC3 / LC6: capability override or opt-out
                }
                resolving = true;
                // is1-c3b: `struct Wrap<T> impl Tag<T>` / `enum E<T> impl I<T>` -> the
                // declaration's own generic parameters are in scope in the item's
                // arguments. The decl names its declaration (no name scan); the opaque
                // parameter types are keyed by the declaration's own GenericParam
                // addresses.
                const std::vector<GenericParam>* generics = nullptr;
                bool ownerDeprecated = false;
                if (decl.m_Owner)
                {
                    assert(decl.m_OwnerEnumeration ? module.m_Enumerations[*decl.m_Owner].m_Name == decl.m_Target.m_Name
                                                   : module.m_Structures[*decl.m_Owner].m_Name == decl.m_Target.m_Name);
                    generics = decl.m_OwnerEnumeration ? &module.m_Enumerations[*decl.m_Owner].m_Generics
                                                       : &module.m_Structures[*decl.m_Owner].m_Generics;
                    ownerDeprecated =
                        decl.m_OwnerEnumeration
                            ? FindDeprecation(module.m_Enumerations[*decl.m_Owner].m_Annotations).has_value()
                            : FindDeprecation(module.m_Structures[*decl.m_Owner].m_Annotations).has_value();
                }
                const DeprecatedSuppressGuard k_OwnerDep(ownerDeprecated);
                auto resolved = [&]
                {
                    std::optional<TypeParameters> scope;
                    if (generics && !generics->empty())
                    {
                        scope.emplace(program, *generics);
                    }
                    return ResolveInterface(program, unit, decl.m_InterfaceType, decl.m_InterfaceSpan,
                                            [&]() -> std::expected<Type, SemaBailKind>
                                            {
                                                return ResolveConformanceTargetNonThrowing(program, unit, decl.m_Target,
                                                                                           decl.m_TargetSpan);
                                            });
                }();
                if (resolved.m_Bail != SemaBailKind::None)
                {
                    return resolved.m_Bail;
                }
                resolving = false;
                auto resolvedTarget =
                    ResolveConformanceTargetNonThrowing(program, unit, decl.m_Target, decl.m_TargetSpan);
                if (!resolvedTarget)
                {
                    return resolvedTarget.error();
                }
                decl.m_ResolvedTarget = std::move(*resolvedTarget);
                const auto& target = *decl.m_ResolvedTarget;
                const auto k_TransitiveParents =
                    CollectTransitiveParents(*resolved.m_Interface, resolved.m_InstanceArguments, program, &target);
                CheckConformanceSafetyWithParents(source, decl.m_UnsafeMarker, *resolved.m_Interface,
                                                  k_TransitiveParents, decl.m_Span,
                                                  module.m_LanguageMode == LanguageMode::Beta2026);
                auto& lists = m_Declared[{resolved.m_Instance, target.m_Name.Str()}];
                if (std::ranges::find(lists, resolved.m_InstanceArguments) != lists.end())
                {
                    return FailNonThrowing(source, "E0418",
                                           "interface " + k_Path + " is already declared for " + DisplayType(target),
                                           decl.m_Span);
                }
                const auto k_Key = ConformanceKey(program, target); // D479: template's name
                if (const auto k_Bail =
                        ClaimConformance(program, source, resolved.m_Interface, k_Key, resolved.m_InstanceArguments,
                                         module, decl.m_Span, k_Path, target);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                lists.push_back(resolved.m_InstanceArguments);
                if (program.m_Conformances.emplace(resolved.m_Interface, k_Key).second &&
                    &unit == program.m_Units[0].get())
                {
                    program.m_RootConformances.emplace(resolved.m_Interface, k_Key);
                }
                std::string arguments;
                for (const auto& a : resolved.m_InstanceArguments)
                {
                    arguments += DisplayType(a) + ',';
                }
                if (const auto k_Bail = RegisterConditions(program, unit, decl.m_StatementGenerics,
                                                           resolved.m_Interface, k_Key, arguments);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                RequirementBindings c{resolved.m_Owner, &target, {}, resolved.m_Interface, resolved.m_Arguments};
                list.push_back({&decl, std::move(resolved), std::move(c), k_Key, arguments, false, decl.m_DelegateField,
                                decl.m_DelegateSpan});
                return SemaBailKind::None;
            });
        k_NoteFailure();
    }
    // Stage D (§3.2, C04-C07): expand transitive parent conformances for every listed declaration.
    // Explicit parent listings and diamond paths reuse the single entry without E0418.
    const size_t k_ExplicitCount = list.size();
    std::vector<ListConformance> inheritedEntries;
    for (size_t i = 0; i < k_ExplicitCount; ++i)
    {
        const auto& entry = list[i];
        auto& decl = *entry.m_Declaration;
        if (decl.m_Poisoned || !entry.m_Interface.m_Interface || !decl.m_ResolvedTarget)
        {
            continue;
        }
        const auto& target = *decl.m_ResolvedTarget;
        const std::string k_EntryKey = entry.m_Key;
        const std::string k_DelegateField = entry.m_DelegateField;
        const Span k_DelegateSpan = entry.m_DelegateSpan;
        const std::string k_OriginName = decl.m_InterfaceType.m_Name.Str();
        const auto k_Parents = CollectTransitiveParents(*entry.m_Interface.m_Interface,
                                                        entry.m_Interface.m_InstanceArguments, program, &target);
        for (const auto& reach : k_Parents)
        {
            if (!reach.m_Interface || reach.m_Interface->m_Poisoned)
            {
                continue;
            }
            const std::string k_ParentArgs = CanonicalInterfaceArgs(reach.m_Args);
            const std::string k_ParentInstance = reach.m_Interface->m_ModuleName + '.' + reach.m_Interface->m_Name;
            auto& parentLists = m_Declared[{k_ParentInstance, target.m_Name.Str()}];
            if (std::ranges::find(parentLists, reach.m_Args) != parentLists.end())
            {
                // Track conflicting delegated fields converging on the same deduplicated parent.
                if (!k_DelegateField.empty())
                {
                    const auto k_RecordConflict = [&](ListConformance& existing)
                    {
                        if (existing.m_IsInherited && existing.m_Interface.m_Interface == reach.m_Interface &&
                            existing.m_Arguments == k_ParentArgs &&
                            existing.m_Declaration->m_Target.m_Name == decl.m_Target.m_Name &&
                            !existing.m_DelegateField.empty() && existing.m_DelegateField != k_DelegateField)
                        {
                            existing.m_ConflictingDelegates.emplace_back(k_DelegateField, k_OriginName);
                        }
                    };
                    for (auto& existing : list)
                    {
                        k_RecordConflict(existing);
                    }
                    for (auto& existing : inheritedEntries)
                    {
                        k_RecordConflict(existing);
                    }
                }
                continue; // explicit listing or diamond path already added
            }
            if (program.m_ConformanceHomes.contains({reach.m_Interface, k_EntryKey, k_ParentArgs}))
            {
                // Registered in another module or statement; ensure m_Conformances has it and reuse cleanly.
                if (program.m_Conformances.emplace(reach.m_Interface, k_EntryKey).second &&
                    &unit == program.m_Units[0].get())
                {
                    program.m_RootConformances.emplace(reach.m_Interface, k_EntryKey);
                }
                continue;
            }
            parentLists.push_back(reach.m_Args);
            program.m_ConformanceHomes.emplace(
                std::tuple<const Interface*, std::string, std::string>{reach.m_Interface, k_EntryKey, k_ParentArgs},
                &module);
            if (program.m_Conformances.emplace(reach.m_Interface, k_EntryKey).second &&
                &unit == program.m_Units[0].get())
            {
                program.m_RootConformances.emplace(reach.m_Interface, k_EntryKey);
            }
            m_Recovery.Check(source, decl,
                             [&]() -> SemaBailKind
                             {
                                 return RegisterConditions(program, unit, decl.m_StatementGenerics, reach.m_Interface,
                                                           k_EntryKey, k_ParentArgs);
                             });
            Unit* parentOwner = FindInterfaceUnit(program, *reach.m_Interface);
            Module* parentHome = parentOwner ? &parentOwner->m_Module : nullptr;
            std::map<std::string, Type> parentNamedArgs;
            for (size_t gi = 0; gi < reach.m_Interface->m_Generics.size() && gi < reach.m_Args.size(); ++gi)
            {
                parentNamedArgs.emplace(reach.m_Interface->m_Generics[gi].m_Name, reach.m_Args[gi]);
            }
            Interface* mutableParent = FindMutableInterface(parentOwner, reach.m_Interface);
            ResolvedInterface parentResolved{mutableParent,   parentHome,   parentOwner, k_ParentInstance,
                                             parentNamedArgs, reach.m_Args, false,       SemaBailKind::None};
            RequirementBindings parentBindings{parentOwner, &target, {}, reach.m_Interface, std::move(parentNamedArgs)};
            inheritedEntries.push_back({&decl, std::move(parentResolved), std::move(parentBindings), k_EntryKey,
                                        k_ParentArgs, true, k_DelegateField, k_DelegateSpan});
        }
    }
    for (auto& inherited : inheritedEntries)
    {
        list.push_back(std::move(inherited));
    }
    // `type T.Name = X;` / `type T.I<A>.Name = X;`: the short form belongs to the
    // one conformance of T whose interface declares Name (E0416 when several do).
    // One diagnostic per mistake: an unresolved interface silences T's unmatched
    // `type T.Name`, a failed `type T.Name` the missing-type report (is1-a2
    // review).
    std::set<std::pair<std::string, std::string>> failedDefinitions;
    for (auto& d : module.m_AssociatedDefinitions)
    {
        if (d.m_Statement)
        {
            continue; // a statement's (check_statements)
        }
        m_Recovery.Check(
            source, d,
            [&]() -> SemaBailKind
            {
                std::optional<ResolvedInterface> qualifier;
                if (d.m_Interface)
                {
                    qualifier = ResolveInterface(program, unit, *d.m_Interface, d.m_Span,
                                                 [&]() -> std::expected<Type, SemaBailKind>
                                                 {
                                                     return ResolveConformanceTargetNonThrowing(program, unit,
                                                                                                d.m_Owner, d.m_Span);
                                                 });
                    if (qualifier->m_Bail != SemaBailKind::None)
                    {
                        return qualifier->m_Bail;
                    }
                }
                std::vector<ListConformance*> found;
                for (auto& entry : list)
                {
                    if (entry.m_Declaration->m_Poisoned || entry.m_Declaration->m_Target.m_Name != d.m_Owner.m_Name)
                    {
                        continue;
                    }
                    if (qualifier ? entry.m_Interface.m_Interface == qualifier->m_Interface &&
                                        entry.m_Interface.m_InstanceArguments == qualifier->m_InstanceArguments
                                  : std::ranges::any_of(entry.m_Interface.m_Interface->m_Types,
                                                        [&](const auto& a)
                                                        {
                                                            return a.m_Name == d.m_Name;
                                                        }))
                    {
                        found.push_back(&entry);
                    }
                }
                if (found.empty() && failedTargets.contains(d.m_Owner.m_Name.Str()))
                {
                    return SemaBailKind::Poisoned;
                }
                if (found.empty())
                {
                    return FailNonThrowing(source, "E0413",
                                           "'" + d.m_Name + "' is not an associated type of " +
                                               (qualifier ? "interface " + d.m_Interface->m_Name.Str() +
                                                                " as declared for " + d.m_Owner.m_Name.Str()
                                                          : "any interface " + d.m_Owner.m_Name.Str() + " declares"),
                                           d.m_Span);
                }
                // c7 slice 4 (D736): `std::ops` Index + IndexMut with the same `Idx`
                // share one `type T.Output = X;` (IndexMut's place is the Index one, so
                // the two agree).
                const auto k_IndexPair = [&]
                {
                    if (qualifier || found.size() != 2)
                    {
                        return false;
                    }
                    const Interface* a = found[0]->m_Interface.m_Interface;
                    const Interface* b = found[1]->m_Interface.m_Interface;
                    if (found[0]->m_Interface.m_InstanceArguments != found[1]->m_Interface.m_InstanceArguments)
                    {
                        return false;
                    }
                    return (program.IsLangItem(LangItem::Index, a) && program.IsLangItem(LangItem::IndexMut, b)) ||
                           (program.IsLangItem(LangItem::IndexMut, a) && program.IsLangItem(LangItem::Index, b)) ||
                           (program.IsLangItem(LangItem::Deref, a) && program.IsLangItem(LangItem::DerefMut, b)) ||
                           (program.IsLangItem(LangItem::DerefMut, a) && program.IsLangItem(LangItem::Deref, b));
                };
                ListConformance* partner = k_IndexPair() ? found[1] : nullptr;
                if (partner)
                {
                    found.resize(1); // the partner gets the same type below
                }
                if (found.size() > 1)
                {
                    return FailNonThrowing(source, "E0416",
                                           "associated type '" + d.m_Name +
                                               "' is declared by several "
                                               "conformances of " +
                                               d.m_Owner.m_Name.Str() + "; qualify: type " + d.m_Owner.m_Name.Str() +
                                               ".I<A>." + d.m_Name,
                                           d.m_Span);
                }
                auto& entry = *found.front();
                if (!entry.m_Interface.m_Interface->m_Types.empty() &&
                    !std::ranges::any_of(entry.m_Interface.m_Interface->m_Types,
                                         [&](const auto& a)
                                         {
                                             return a.m_Name == d.m_Name;
                                         }))
                {
                    return FailNonThrowing(source, "E0413",
                                           "'" + d.m_Name + "' is not an associated type of " +
                                               entry.m_Declaration->m_InterfaceType.m_Name.Str(),
                                           d.m_Span);
                }
                Module* home = nullptr;
                auto [structure, enumeration] = FindTemplate(program, unit, d.m_Owner.m_Name.Str(), &home);
                const std::vector<GenericParam> k_None;
                const auto& scopeGenerics =
                    structure ? structure->m_Generics : (enumeration ? enumeration->m_Generics : k_None);
                const TypeParameters k_Scope(program, scopeGenerics);
                d.m_Resolved = ResolveType(program, unit, d.m_Type, d.m_Span);
                if (HasThreadBail())
                {
                    return CurrentThreadBail();
                }
                // A bound's `T.Name` maps the template's parameters (bare `T` or compound
                // `Pair<T>`) to the instance's arguments (project_associated, is1-a7).
                if (!entry.m_Bindings.m_Types.emplace(d.m_Name, *d.m_Resolved).second ||
                    (partner && !partner->m_Bindings.m_Types.emplace(d.m_Name, *d.m_Resolved).second))
                {
                    return FailNonThrowing(source, "E0101", "duplicate associated type '" + d.m_Name + "'", d.m_Span);
                }
                // After the emplace: a refused type still answers `Self.Name` (no
                // cascade).
                if (const auto k_Bail = CheckAssociatedOwnership(source, *entry.m_Interface.m_Interface, d.m_Name,
                                                                 *d.m_Resolved, d.m_Span);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                m_AssociatedChecks.Enqueue({&unit, entry.m_Interface.m_Owner, entry.m_Interface.m_Interface, d.m_Name,
                                            *d.m_Resolved, d.m_Span});
                return SemaBailKind::None;
            });
        if (d.m_Poisoned)
        {
            failedDefinitions.emplace(d.m_Owner.m_Name.Str(), d.m_Name);
        }
    }
    // Build processing order:
    // - Non-delegated entries first (inherited parents deepest-first before child interfaces)
    // - Delegated entries topologically sorted so `A` delegating `I` to field `b: B` runs
    //   after `B`, and within each struct inherited parents run deepest-first before children.
    std::vector<size_t> order;
    order.reserve(list.size());
    std::vector<size_t> nonDelegatedInherited;
    std::vector<size_t> nonDelegatedDirect;
    std::vector<size_t> delegatedIndices;
    for (size_t i = 0; i < list.size(); ++i)
    {
        if (!list[i].m_DelegateField.empty())
        {
            delegatedIndices.push_back(i);
        }
        else if (list[i].m_IsInherited)
        {
            nonDelegatedInherited.push_back(i);
        }
        else
        {
            nonDelegatedDirect.push_back(i);
        }
    }
    for (auto it = nonDelegatedInherited.rbegin(); it != nonDelegatedInherited.rend(); ++it)
    {
        order.push_back(*it);
    }
    for (const size_t k_Idx : nonDelegatedDirect)
    {
        order.push_back(k_Idx);
    }
    if (!delegatedIndices.empty())
    {
        std::map<const Structure*, std::vector<size_t>> delegatedByStruct;
        for (const size_t k_Idx : delegatedIndices)
        {
            const auto& decl = *list[k_Idx].m_Declaration;
            if (decl.m_Owner && !decl.m_OwnerEnumeration)
            {
                delegatedByStruct[&module.m_Structures[*decl.m_Owner]].push_back(k_Idx);
            }
        }
        for (auto& [k_Unused, indices] : delegatedByStruct)
        {
            std::ranges::stable_sort(indices,
                                     [&](size_t a, size_t b)
                                     {
                                         if (list[a].m_IsInherited != list[b].m_IsInherited)
                                         {
                                             return list[a].m_IsInherited;
                                         }
                                         return list[a].m_IsInherited ? (a > b) : (a < b);
                                     });
        }
        std::set<size_t> placed;
        std::set<size_t> visiting;
        const auto k_TopoVisit = [&](const auto& self, size_t idx) -> void
        {
            if (placed.contains(idx) || visiting.contains(idx))
            {
                return;
            }
            visiting.insert(idx);
            const auto& entry = list[idx];
            const auto& decl = *entry.m_Declaration;
            if (decl.m_Owner && !decl.m_OwnerEnumeration)
            {
                const auto& ownerStruct = module.m_Structures[*decl.m_Owner];
                for (const auto& field : ownerStruct.m_Fields)
                {
                    if (field.m_Name != entry.m_DelegateField)
                    {
                        continue;
                    }
                    if (const auto k_Ft = program.m_Structures->find(field.m_Type.m_Name);
                        k_Ft != program.m_Structures->end())
                    {
                        const Structure* depStruct =
                            k_Ft->second->m_InstanceOf ? k_Ft->second->m_InstanceOf : k_Ft->second;
                        if (const auto k_Deps = delegatedByStruct.find(depStruct); k_Deps != delegatedByStruct.end())
                        {
                            for (const size_t k_DepIdx : k_Deps->second)
                            {
                                self(self, k_DepIdx);
                            }
                        }
                    }
                }
            }
            visiting.erase(idx);
            placed.insert(idx);
            order.push_back(idx);
        };
        for (const auto& [k_Unused, k_Indices] : delegatedByStruct)
        {
            for (const size_t k_Idx : k_Indices)
            {
                k_TopoVisit(k_TopoVisit, k_Idx);
            }
        }
        for (const size_t k_Idx : delegatedIndices)
        {
            k_TopoVisit(k_TopoVisit, k_Idx);
        }
    }
    for (const size_t k_OrderIdx : order)
    {
        auto& entry = list[k_OrderIdx];
        auto& decl = *entry.m_Declaration;
        if (decl.m_Poisoned)
        {
            continue;
        }
        m_Recovery.Check(
            source, decl,
            [&]() -> SemaBailKind
            {
                Interface& interface = *entry.m_Interface.m_Interface;
                const auto& target = *decl.m_ResolvedTarget;
                const std::string k_Path = entry.m_IsInherited ? interface.m_Name : decl.m_InterfaceType.m_Name.Str();
                const auto k_RequirementSite = [&](Diagnostic d, Span span, const char* what) -> SemaBailKind
                {
                    if (entry.m_Interface.m_Owner)
                    {
                        d.m_Related.emplace_back(entry.m_Interface.m_Owner->m_Source->Locate(span), what);
                    }
                    return RecordStop(source, std::move(d));
                };
                std::optional<ValidatedDelegation> validatedDelegation;
                if (!entry.m_DelegateField.empty())
                {
                    auto val = ValidateDelegationTarget(program, unit, decl, interface,
                                                        entry.m_Interface.m_InstanceArguments, k_Path);
                    if (!val)
                    {
                        return val.error();
                    }
                    validatedDelegation = std::move(*val);
                }
                // This conformance owns its qualified members even when a check below
                // fails first: no follow-on "not a requirement" E0413 for them (cascade).
                for (const auto& r : interface.m_Requirements)
                {
                    if (const auto k_Q =
                            qualified.find({decl.m_Target.m_Name.Str(), &interface, entry.m_Arguments, r.m_Name});
                        k_Q != qualified.end())
                    {
                        qualifiedUsed.insert(k_Q->second);
                    }
                }
                const char* const k_ConfSep = module.m_LanguageMode == LanguageMode::Beta2026 ? ": " : " impl ";
                for (const auto& r : interface.m_Types)
                {
                    if (!entry.m_Bindings.m_Types.contains(r.m_Name) &&
                        !failedDefinitions.contains({decl.m_Target.m_Name.Str(), r.m_Name}))
                    {
                        // For delegated conformances, inherit the field's associated type if unambiguous.
                        if (validatedDelegation)
                        {
                            const std::string k_FieldKey = ConformanceKey(program, validatedDelegation->m_FieldType);
                            const std::string k_FieldWithArgs = k_FieldKey + '|' + entry.m_Arguments;
                            auto table = program.m_AssociatedTypes.find({&interface, k_FieldWithArgs});
                            if (table == program.m_AssociatedTypes.end())
                            {
                                table = program.m_AssociatedTypes.find({&interface, k_FieldKey});
                            }
                            if (table != program.m_AssociatedTypes.end())
                            {
                                if (const auto k_At = table->second.find(r.m_Name); k_At != table->second.end())
                                {
                                    Type resolvedAssoc = SubstituteFieldInstanceArgs(
                                        program, validatedDelegation->m_FieldType, k_At->second);
                                    entry.m_Bindings.m_Types.emplace(r.m_Name, std::move(resolvedAssoc));
                                    continue;
                                }
                            }
                        }
                        return k_RequirementSite(MissingRequirementDiagnostic(
                                                     source, interface, decl.m_Target.m_Name.Str(),
                                                     MissingRequirement::Kind::AssocType, r.m_Name,
                                                     DisplayType(target) + k_ConfSep + k_Path +
                                                         " is missing associated type '" + r.m_Name + "'; add `type " +
                                                         decl.m_Target.m_Name.Str() + "::" + r.m_Name + " = ..;`",
                                                     decl.m_Span),
                                                 r.m_Span, "associated type declared here");
                    }
                }
                if (const auto k_Bail = m_Constants.CheckNonThrowing(
                        program, unit, entry.m_Interface.m_Owner, interface, decl.m_Target.m_Name.Str(), entry.m_Key,
                        DisplayType(target) + k_ConfSep + k_Path, decl.m_Span);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                // Keyed by the template for a generic target (project_associated maps
                // it).
                if (&unit == program.m_Units[0].get() && !program.m_AssociatedTypes.contains({&interface, entry.m_Key}))
                {
                    program.m_RootAssociatedTypes.emplace(&interface, entry.m_Key);
                }
                program.m_AssociatedTypes[{&interface, entry.m_Key}] = entry.m_Bindings.m_Types;
                // c7 slice 5 (D737): also keyed with the args, so a bound with args
                // (`T: ops::Mul<f32>`) projects its own conformance's `T.Output`.
                if (!interface.m_Generics.empty())
                {
                    const std::string k_WithArgs = entry.m_Key + '|' + entry.m_Arguments;
                    if (&unit == program.m_Units[0].get() &&
                        !program.m_AssociatedTypes.contains({&interface, k_WithArgs}))
                    {
                        program.m_RootAssociatedTypes.emplace(&interface, k_WithArgs);
                    }
                    program.m_AssociatedTypes[{&interface, k_WithArgs}] = entry.m_Bindings.m_Types;
                }
                bool typePublic = true;
                if (const auto k_S = program.m_Structures->find(target.m_Name); k_S != program.m_Structures->end())
                {
                    typePublic = k_S->second->m_PublicSymbol;
                }
                else if (const auto k_E = program.m_Enumerations->find(target.m_Name);
                         k_E != program.m_Enumerations->end())
                {
                    typePublic = k_E->second->m_PublicSymbol;
                }
                const std::vector<GenericParam>* ownerGenerics = nullptr;
                if (decl.m_Owner)
                {
                    ownerGenerics = decl.m_OwnerEnumeration ? &module.m_Enumerations[*decl.m_Owner].m_Generics
                                                            : &module.m_Structures[*decl.m_Owner].m_Generics;
                }
                const bool k_Exposed = interface.m_PublicSymbol && typePublic;
                const auto k_Owned = methods.find(decl.m_Target.m_Name.Str());
                bool hadIneligible = false;
                for (const auto& r : interface.m_Requirements)
                {
                    Function* f = nullptr;
                    // Level 1 (§4.3): explicit outer method (`fn T.I<A>.m` first, then `fn T.m`).
                    if (const auto k_Q =
                            qualified.find({decl.m_Target.m_Name.Str(), &interface, entry.m_Arguments, r.m_Name});
                        k_Q != qualified.end())
                    {
                        f = k_Q->second;
                        qualifiedUsed.insert(f);
                    }
                    else if (k_Owned != methods.end())
                    {
                        if (const auto k_M = k_Owned->second.find(r.m_Name); k_M != k_Owned->second.end())
                        {
                            f = k_M->second;
                        }
                    }
                    // Level 2 (§4.3): unique interface default runs with OUTER instance as `self`.
                    if (!f && r.m_DefaultTemplate)
                    {
                        for (const auto& other : list)
                        {
                            if (&other == &entry || other.m_Declaration->m_Poisoned ||
                                other.m_Declaration->m_Target.m_Name != decl.m_Target.m_Name ||
                                !other.m_Interface.m_Interface || other.m_Interface.m_Interface == &interface)
                            {
                                continue;
                            }
                            if (qualified.contains({decl.m_Target.m_Name.Str(), other.m_Interface.m_Interface,
                                                    other.m_Arguments, r.m_Name}))
                            {
                                continue;
                            }
                            for (const auto& o : other.m_Interface.m_Interface->m_Requirements)
                            {
                                // C05: identical (origin, defaultTemplate) via diamond is NOT an ambiguity.
                                if (o.m_Name == r.m_Name && o.m_DefaultTemplate &&
                                    o.m_DefaultTemplate != r.m_DefaultTemplate)
                                {
                                    const std::string k_OtherPath =
                                        other.m_IsInherited ? other.m_Interface.m_Interface->m_Name
                                                            : other.m_Declaration->m_InterfaceType.m_Name.Str();
                                    std::string message = "'";
                                    message += r.m_Name;
                                    message += "' has colliding default implementations from ";
                                    message += k_Path;
                                    message += " and ";
                                    message += k_OtherPath;
                                    message += " for ";
                                    message += DisplayType(target);
                                    message += "; implement `fn ";
                                    message += decl.m_Target.m_Name.Str();
                                    message += '.';
                                    message += r.m_Name;
                                    message += "` or qualified members explicitly";
                                    return FailNonThrowing(source, "E0416", std::move(message), decl.m_Span);
                                }
                            }
                        }
                        const bool k_NeedsLinkQualify =
                            !interface.m_Generics.empty() ||
                            std::ranges::any_of(list,
                                                [&](const ListConformance& other)
                                                {
                                                    if (&other == &entry || other.m_Declaration->m_Poisoned ||
                                                        other.m_Declaration->m_Target.m_Name != decl.m_Target.m_Name ||
                                                        !other.m_Interface.m_Interface)
                                                    {
                                                        return false;
                                                    }
                                                    return std::ranges::any_of(
                                                        other.m_Interface.m_Interface->m_Requirements,
                                                        [&](const Function& o)
                                                        {
                                                            return o.m_Name == r.m_Name;
                                                        });
                                                });
                        std::string link = "agni_fn_" + unit.m_Module.m_Name + '$' + decl.m_Target.m_Name.Str();
                        if (k_NeedsLinkQualify)
                        {
                            link += '$' + SanitizeLinkToken(interface.m_Name);
                            if (!entry.m_Arguments.empty())
                            {
                                link += '$' + SanitizeLinkToken(entry.m_Arguments);
                            }
                        }
                        link += '.' + r.m_Name;
                        const auto k_MergedTypes =
                            MergeParentAssociatedTypes(program, interface, entry.m_Interface.m_InstanceArguments,
                                                       target, entry.m_Key, entry.m_Bindings.m_Types);
                        f = SynthesizeDefaultMethod(program, m_Defaults, unit, interface, r, target,
                                                    decl.m_Target.m_Name.Str(), link, decl.m_Span, k_Exposed,
                                                    ownerGenerics, entry.m_Interface.m_InstanceArguments,
                                                    k_MergedTypes);
                        if (const auto k_StIt = program.m_Structures->find(entry.m_Key);
                            k_StIt != program.m_Structures->end())
                        {
                            if (!k_StIt->second->m_InterfaceMethods)
                            {
                                k_StIt->second->m_InterfaceMethods =
                                    std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
                            }
                            (*k_StIt->second->m_InterfaceMethods)[r.m_Name] = {f, &module};
                            if (!TypeMentionsParameter(target) && k_StIt->second->m_Linear && !f->m_AssociatedSyntax &&
                                IsByValueSelfParameter(f->m_Parameters))
                            {
                                f->m_LinearConsumer = true;
                                auto& consumers = k_StIt->second->m_LinearConsumers;
                                if (std::ranges::find(consumers, f->m_Name) == consumers.end())
                                {
                                    consumers.push_back(f->m_Name);
                                }
                            }
                        }
                        program.m_ConformanceMethods[{&interface, entry.m_Key, entry.m_Arguments, r.m_Name}] = {
                            f, &module};
                        if (r.m_AsyncFunction)
                        {
                            RecordAssociatedOperation(program, unit, operationSource, *f, r.m_Name,
                                                      entry.m_Bindings.m_Types);
                        }
                        continue;
                    }
                    // Level 3 (§4.3): delegated field forwarder synthesis.
                    if (!f && validatedDelegation)
                    {
                        // D06: check for conflicting delegated fields converging on the same deduplicated parent.
                        if (!entry.m_ConflictingDelegates.empty())
                        {
                            return FailNonThrowing(source, "E0416",
                                                   "'" + r.m_Name + "' is ambiguously delegated for " +
                                                       DisplayType(target) + " through field '" +
                                                       entry.m_DelegateField + "' (" + k_Path + ") and field '" +
                                                       entry.m_ConflictingDelegates[0].first + "' (" +
                                                       entry.m_ConflictingDelegates[0].second + "); implement `fn " +
                                                       decl.m_Target.m_Name.Str() + '.' + r.m_Name + "` explicitly",
                                                   decl.m_Span);
                        }
                        // D06: check for competing distinct delegated fields providing the same requirement name.
                        for (const auto& other : list)
                        {
                            if (&other == &entry || other.m_Declaration->m_Poisoned ||
                                other.m_Declaration->m_Target.m_Name != decl.m_Target.m_Name ||
                                other.m_DelegateField.empty() || other.m_DelegateField == entry.m_DelegateField ||
                                !other.m_Interface.m_Interface)
                            {
                                continue;
                            }
                            if (qualified.contains({decl.m_Target.m_Name.Str(), other.m_Interface.m_Interface,
                                                    other.m_Arguments, r.m_Name}))
                            {
                                continue;
                            }
                            const bool k_OtherRequires =
                                std::ranges::any_of(other.m_Interface.m_Interface->m_Requirements,
                                                    [&](const Function& o)
                                                    {
                                                        return o.m_Name == r.m_Name && !o.m_DefaultTemplate;
                                                    });
                            if (k_OtherRequires)
                            {
                                const std::string k_OtherPath = other.m_IsInherited
                                                                    ? other.m_Interface.m_Interface->m_Name
                                                                    : other.m_Declaration->m_InterfaceType.m_Name.Str();
                                std::string message = "'";
                                message += r.m_Name;
                                message += "' is ambiguously delegated for ";
                                message += DisplayType(target);
                                message += " through field '";
                                message += entry.m_DelegateField;
                                message += "' (";
                                message += k_Path;
                                message += ") and field '";
                                message += other.m_DelegateField;
                                message += "' (";
                                message += k_OtherPath;
                                message += "); implement `fn ";
                                message += decl.m_Target.m_Name.Str();
                                message += '.';
                                message += r.m_Name;
                                message += "` explicitly";
                                return FailNonThrowing(source, "E0416", std::move(message), decl.m_Span);
                            }
                        }
                        // D07: verify requirement eligibility; report E0413 on ineligible requirements
                        // while still allowing all other eligible requirements to delegate.
                        if (auto reason = IsDelegationEligibleRequirement(r))
                        {
                            hadIneligible = true;
                            RecordFailure(source,
                                          Diagnostic{"E0413",
                                                     "requirement '" + r.m_Name + "' of " + k_Path +
                                                         " cannot be delegated through field '" +
                                                         entry.m_DelegateField + "' (" + *reason + "); write `fn " +
                                                         decl.m_Target.m_Name.Str() + '.' + r.m_Name + "` explicitly",
                                                     entry.m_DelegateSpan, source.Locate(entry.m_DelegateSpan)});
                            continue;
                        }
                        const bool k_NeedsLinkQualify =
                            !interface.m_Generics.empty() ||
                            std::ranges::any_of(list,
                                                [&](const ListConformance& other)
                                                {
                                                    if (&other == &entry || other.m_Declaration->m_Poisoned ||
                                                        other.m_Declaration->m_Target.m_Name != decl.m_Target.m_Name ||
                                                        !other.m_Interface.m_Interface)
                                                    {
                                                        return false;
                                                    }
                                                    return std::ranges::any_of(
                                                        other.m_Interface.m_Interface->m_Requirements,
                                                        [&](const Function& o)
                                                        {
                                                            return o.m_Name == r.m_Name;
                                                        });
                                                });
                        std::string baseLink = "agni_fn_" + unit.m_Module.m_Name + '$' + decl.m_Target.m_Name.Str();
                        if (k_NeedsLinkQualify)
                        {
                            baseLink += '$' + SanitizeLinkToken(interface.m_Name);
                            if (!entry.m_Arguments.empty())
                            {
                                baseLink += '$' + SanitizeLinkToken(entry.m_Arguments);
                            }
                        }
                        baseLink += '.' + r.m_Name;
                        const auto k_MergedTypes =
                            MergeParentAssociatedTypes(program, interface, entry.m_Interface.m_InstanceArguments,
                                                       target, entry.m_Key, entry.m_Bindings.m_Types);
                        f = SynthesizeDelegatedMethod(
                            program, unit, m_Requirements, *validatedDelegation->m_Owner, *validatedDelegation,
                            interface, entry.m_Interface.m_Owner, r, target, decl.m_Target.m_Name.Str(), baseLink,
                            entry.m_DelegateSpan, k_Exposed, ownerGenerics, entry.m_Interface.m_InstanceArguments,
                            k_MergedTypes, entry.m_Bindings.m_Arguments);
                        if (!f)
                        {
                            hadIneligible = true;
                            continue;
                        }
                        if (const auto k_StIt = program.m_Structures->find(entry.m_Key);
                            k_StIt != program.m_Structures->end())
                        {
                            if (!k_StIt->second->m_InterfaceMethods)
                            {
                                k_StIt->second->m_InterfaceMethods =
                                    std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
                            }
                            (*k_StIt->second->m_InterfaceMethods)[r.m_Name] = {f, &module};
                        }
                        program.m_ConformanceMethods[{&interface, entry.m_Key, entry.m_Arguments, r.m_Name}] = {
                            f, &module};
                        if (r.m_AsyncFunction)
                        {
                            RecordAssociatedOperation(program, unit, operationSource, *f, r.m_Name,
                                                      entry.m_Bindings.m_Types);
                        }
                        continue;
                    }
                    // Level 4 (§4.3): missing requirement.
                    if (!f)
                    {
                        const char* const k_ReqSep =
                            (r.m_AssociatedSyntax && module.m_LanguageMode == LanguageMode::Beta2026) ? "::" : ".";
                        return k_RequirementSite(
                            MissingRequirementDiagnostic(source, interface, decl.m_Target.m_Name.Str(),
                                                         MissingRequirement::Kind::Method, r.m_Name,
                                                         DisplayType(target) + k_ConfSep + k_Path +
                                                             " is missing method '" + r.m_Name + "'; define `fn " +
                                                             decl.m_Target.m_Name.Str() + k_ReqSep + r.m_Name + "`",
                                                         decl.m_Span),
                            r.m_Span, "requirement declared here");
                    }
                    if (f->m_Poisoned)
                    {
                        return SemaBailKind::Poisoned; // its own error is reported
                    }
                    if (const auto k_Bail = RejectInterfaceImplDefaults(source, *f, k_Path, r.m_Name,
                                                                        DisplayType(target) + k_ConfSep + k_Path);
                        k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    if (const auto k_Bail = CheckOperatorResult(program, source, interface, *f);
                        k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    if (const auto k_Bail = CheckRequirementBounds(source, k_Path, *f, decl.m_StatementGenerics);
                        k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    if (const auto k_Bail = CheckLendingImplementation(source, *entry.m_Bindings.m_Interface, r, *f);
                        k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    SemaBailKind matchBail = SemaBailKind::None;
                    const bool k_Matched = m_Requirements.MatchesNonThrowing(r, *f, entry.m_Bindings, matchBail);
                    if (matchBail != SemaBailKind::None)
                    {
                        return matchBail;
                    }
                    if (!k_Matched)
                    {
                        // Another conformance of T requiring the same name: one method can
                        // not meet both (spec 11, E0416).
                        for (const auto& other : list)
                        {
                            // A qualified member answers only its own conformance (E0413).
                            if (f->m_ConformanceQualifier)
                            {
                                break;
                            }
                            if (&other == &entry || other.m_Declaration->m_Target.m_Name != decl.m_Target.m_Name ||
                                !other.m_Interface.m_Interface || other.m_Interface.m_Interface == &interface)
                            {
                                continue;
                            }
                            for (const auto& o : other.m_Interface.m_Interface->m_Requirements)
                            {
                                if (o.m_Name == r.m_Name)
                                {
                                    const std::string k_OtherPath =
                                        other.m_IsInherited ? other.m_Interface.m_Interface->m_Name
                                                            : other.m_Declaration->m_InterfaceType.m_Name.Str();
                                    std::string message = "'";
                                    message += r.m_Name;
                                    message += "' is required by ";
                                    message += k_Path;
                                    message += " and ";
                                    message += k_OtherPath;
                                    message += " with incompatible signatures for ";
                                    message += DisplayType(target);
                                    message += "; one method cannot meet both";
                                    return FailNonThrowing(source, "E0416", std::move(message), f->m_Span);
                                }
                            }
                        }
                        return k_RequirementSite({"E0413",
                                                  "'" + r.m_Name + "' does not match the signature " + k_Path +
                                                      " requires (after Self = " + DisplayType(target) + ')' +
                                                      ReceiverMismatchDetail(r, *f),
                                                  f->m_Span, source.Locate(f->m_Span)},
                                                 r.m_Span, "requirement declared here");
                    }
                    if (k_Exposed && !f->m_PublicSymbol)
                    {
                        return FailNonThrowing(source, "E0417",
                                               "'" + r.m_Name + "' implements public interface " + k_Path +
                                                   " for a public type, so it must be 'pub'",
                                               f->m_Span);
                    }
                    program.m_ConformanceMethods[{&interface, entry.m_Key, entry.m_Arguments, r.m_Name}] = {f, &module};
                    if (r.m_AsyncFunction)
                    {
                        RecordAssociatedOperation(program, unit, operationSource, *f, r.m_Name,
                                                  entry.m_Bindings.m_Types);
                    }
                }
                program.m_AssociatedTypes[{&interface, entry.m_Key}] = entry.m_Bindings.m_Types;
                if (!interface.m_Generics.empty())
                {
                    const std::string k_WithArgs = entry.m_Key + '|' + entry.m_Arguments;
                    program.m_AssociatedTypes[{&interface, k_WithArgs}] = entry.m_Bindings.m_Types;
                }
                (void)hadIneligible;
                return SemaBailKind::None;
            });
    }
    for (const auto& [k_Key, k_F] : qualified)
    {
        if (!qualifiedUsed.contains(k_F) && !failedTargets.contains(std::get<0>(k_Key)))
        {
            m_Recovery.Enter(source, *k_F,
                             [&]() -> SemaBailKind
                             {
                                 return FailNonThrowing(
                                     source, "E0413",
                                     "'" + QualifiedMemberName(*k_F) + "' is not a requirement of a conformance of " +
                                         std::get<0>(k_Key) + " (qualifier names no listed conformance)",
                                     k_F->m_Span);
                             });
        }
    }
}

} // namespace Agni

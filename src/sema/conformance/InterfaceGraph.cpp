#include "sema/conformance/InterfaceGraph.hpp"

#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{

constexpr size_t k_MaxParentExpansionDepth = 32;

auto SubstituteParamType(Program& program, const Type& t, const std::map<std::string, Type>& paramMap,
                         const Type* selfType) -> Type
{
    if (t.m_Form == Type::Form::Parameter)
    {
        if (selfType && t.m_Name == "Self")
        {
            return *selfType;
        }
        if (const auto k_It = paramMap.find(t.m_Name.Str()); k_It != paramMap.end())
        {
            return k_It->second;
        }
        return t;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (selfType && t.m_Name == "Self" && !t.m_Args)
        {
            return *selfType;
        }
        if (const auto k_It = paramMap.find(t.m_Name.Str()); k_It != paramMap.end() && !t.m_Args)
        {
            return k_It->second;
        }
        if (NeedsSubstitution(t))
        {
            return SubstituteInstanceType(program, t,
                                          [&](const Type& arg)
                                          {
                                              return SubstituteParamType(program, arg, paramMap, selfType);
                                          });
        }
        return t;
    }
    if (!NeedsSubstitution(t))
    {
        return t;
    }
    if (t.SignatureLeaf())
    {
        return t.MapSignature(
            [&](const Type& p)
            {
                return SubstituteParamType(program, p, paramMap, selfType);
            });
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elems;
        elems.reserve(t.m_Params->size());
        for (const auto& elem : *t.m_Params)
        {
            elems.push_back(SubstituteParamType(program, elem, paramMap, selfType));
        }
        return Type::Tuple(std::move(elems));
    }
    if (!t.m_Element)
    {
        return t;
    }
    auto elem = SubstituteParamType(program, *t.m_Element, paramMap, selfType);
    if (t.m_Form == Type::Form::Result && t.m_Error)
    {
        return Type::Result(std::move(elem), SubstituteParamType(program, *t.m_Error, paramMap, selfType));
    }
    if (t.m_Form == Type::Form::Array)
    {
        return RebuildArrayType(std::move(elem), t);
    }
    return Type::Compose(t.m_Form, std::move(elem));
}

auto BuildParentArgs(Program& program, const Interface& iface, const std::vector<Type>& ifaceArgs,
                     const std::vector<Type>& writtenParentArgs, const Type* selfType) -> std::vector<Type>
{
    if (writtenParentArgs.empty())
    {
        return {};
    }
    std::map<std::string, Type> paramMap;
    for (size_t i = 0; i < iface.m_Generics.size() && i < ifaceArgs.size(); ++i)
    {
        paramMap.emplace(iface.m_Generics[i].m_Name, ifaceArgs[i]);
    }
    std::vector<Type> out;
    out.reserve(writtenParentArgs.size());
    for (const auto& arg : writtenParentArgs)
    {
        out.push_back(SubstituteParamType(program, arg, paramMap, selfType));
    }
    return out;
}

auto FormatCyclePath(const std::vector<std::pair<const Interface*, std::string>>& stack, size_t startIdx,
                     const Interface& closing, const std::string& closingArgsText) -> std::string
{
    const auto k_Label = [](const Interface& iface, const std::string& argsText) -> std::string
    {
        if (argsText.empty())
        {
            return iface.m_Name;
        }
        std::string trimmed = argsText;
        if (trimmed.ends_with(','))
        {
            trimmed.pop_back();
        }
        return iface.m_Name + '<' + trimmed + '>';
    };
    std::string path;
    for (size_t i = startIdx; i < stack.size(); ++i)
    {
        if (!path.empty())
        {
            path += " -> ";
        }
        path += k_Label(*stack[i].first, stack[i].second);
    }
    if (!path.empty())
    {
        path += " -> ";
    }
    path += k_Label(closing, closingArgsText);
    return path;
}

struct CycleFrame
{
    const Interface* m_Interface = nullptr;
    std::vector<Type> m_Args;
    std::string m_ArgsText;
};

void PoisonInterface(const Program& program, const Interface* target)
{
    if (!target)
    {
        return;
    }
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name != target->m_ModuleName)
        {
            continue;
        }
        for (auto& iface : u->m_Module.m_Interfaces)
        {
            if (&iface == target)
            {
                iface.m_Poisoned = true;
                return;
            }
        }
    }
}

auto CheckCyclesDfs(Program& program, const Interface& current, const std::vector<Type>& currentArgs,
                    const std::string& currentArgsText, std::vector<CycleFrame>& stack,
                    std::set<std::pair<const Interface*, std::string>>& clean) -> bool
{
    if (current.m_Poisoned)
    {
        return true;
    }
    if (clean.contains({&current, currentArgsText}))
    {
        return false;
    }
    stack.push_back({&current, currentArgs, currentArgsText});
    bool subtreePoisoned = false;
    for (const auto& parent : current.m_Parents)
    {
        if (!parent.m_Resolved)
        {
            continue;
        }
        const Interface* nextIface = parent.m_Resolved;
        const auto k_NextArgs = BuildParentArgs(program, current, currentArgs, parent.m_Args, nullptr);
        const auto k_NextArgsText = CanonicalInterfaceArgs(k_NextArgs);

        bool foundCycle = false;
        size_t cycleStart = 0;
        size_t sameIfaceCount = 0;
        size_t firstSameIface = stack.size();
        for (size_t i = 0; i < stack.size(); ++i)
        {
            if (stack[i].m_Interface == nextIface)
            {
                if (firstSameIface == stack.size())
                {
                    firstSameIface = i;
                }
                ++sameIfaceCount;
                if (stack[i].m_ArgsText == k_NextArgsText)
                {
                    foundCycle = true;
                    cycleStart = i;
                    break;
                }
            }
        }
        bool expansionLimitExceeded = false;
        if (!foundCycle && sameIfaceCount >= k_MaxParentExpansionDepth)
        {
            expansionLimitExceeded = true;
            cycleStart = firstSameIface;
        }
        if (foundCycle || expansionLimitExceeded)
        {
            std::vector<std::pair<const Interface*, std::string>> pathFrames;
            pathFrames.reserve(stack.size());
            for (const auto& f : stack)
            {
                pathFrames.emplace_back(f.m_Interface, f.m_ArgsText);
            }
            const std::string k_Path = FormatCyclePath(pathFrames, cycleStart, *nextIface, k_NextArgsText);
            const std::string k_Message = expansionLimitExceeded
                                              ? "expanding generic interface inheritance exceeds expansion limit (" +
                                                    std::to_string(k_MaxParentExpansionDepth) + "): " + k_Path
                                              : "interface inheritance cycle detected: " + k_Path;
            if (const Unit* owner = FindInterfaceUnit(program, current))
            {
                RecordFailure(*owner->m_Source,
                              Diagnostic{"E0102", k_Message, parent.m_Span, owner->m_Source->Locate(parent.m_Span)});
            }
            for (size_t i = cycleStart; i < stack.size(); ++i)
            {
                PoisonInterface(program, stack[i].m_Interface);
            }
            PoisonInterface(program, nextIface);
            subtreePoisoned = true;
            continue;
        }
        // Memoize completed interface instantiations (generic and non-generic) by
        // (interface, canonical args) to avoid exponential re-traversal of diamonds.
        if (clean.contains({nextIface, k_NextArgsText}))
        {
            continue;
        }
        if (CheckCyclesDfs(program, *nextIface, k_NextArgs, k_NextArgsText, stack, clean))
        {
            subtreePoisoned = true;
        }
    }
    stack.pop_back();
    if (!current.m_Poisoned && !subtreePoisoned)
    {
        clean.emplace(&current, currentArgsText);
    }
    return current.m_Poisoned || subtreePoisoned;
}

} // namespace

auto CanonicalInterfaceArgs(const std::vector<Type>& args) -> std::string
{
    std::string text;
    for (const auto& a : args)
    {
        text += DisplayType(a);
        text.push_back(',');
    }
    return text;
}

auto FindInterfaceUnit(const Program& program, const Interface& interface) -> Unit*
{
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name == interface.m_ModuleName)
        {
            return u.get();
        }
    }
    return nullptr;
}

void ResolveInterfaceParents(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    // Pass 1: Resolve each parent edge (imports, visibility, generic arity, private parent leakage).
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
        auto& unit = program.m_Units[k_Index];
        for (auto& interface : unit->m_Module.m_Interfaces)
        {
            if (interface.m_Parents.empty())
            {
                interface.m_EffectiveSlots.clear();
                continue;
            }
            interface.m_EffectiveSlots.clear();
            recovery.Check(
                *unit->m_Source, interface,
                [&]() -> SemaBailKind
                {
                    std::vector<GenericParam> parentScope = interface.m_Generics;
                    for (auto& gp : parentScope)
                    {
                        if (gp.m_Type.m_Form != Type::Form::Parameter)
                        {
                            gp.m_Type = ScopedParameter(*unit, interface.m_Span, gp.m_Name);
                        }
                    }
                    GenericParam selfParam;
                    selfParam.m_Name = "Self";
                    selfParam.m_Span = interface.m_Span;
                    selfParam.m_Type = ScopedParameter(*unit, interface.m_Span, "Self");
                    parentScope.push_back(std::move(selfParam));
                    const TypeParameters k_Scope(program, parentScope);
                    const bool k_IfacePkgOnly = unit->m_Module.IsPkgOnly(interface.m_Name);
                    for (auto& parent : interface.m_Parents)
                    {
                        parent.m_Resolved = nullptr;
                        parent.m_Args.clear();
                        const auto k_Resolved =
                            ResolveInterface(program, *unit, parent.m_Type, parent.m_Span,
                                             [&]() -> std::expected<Type, SemaBailKind>
                                             {
                                                 return ScopedParameter(*unit, interface.m_Span, "Self");
                                             });
                        if (k_Resolved.m_Bail != SemaBailKind::None)
                        {
                            return k_Resolved.m_Bail;
                        }
                        if (!k_Resolved.m_Interface)
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102",
                                                   "unknown parent interface '" + parent.m_Type.m_Name.Str() + "'",
                                                   parent.m_Span);
                        }
                        const Interface* parentIface = k_Resolved.m_Interface;
                        const Unit* parentOwner = k_Resolved.m_Owner;
                        const bool k_ParentPkgOnly =
                            parentOwner && parentOwner->m_Module.IsPkgOnly(parentIface->m_Name);
                        // C07: public and pub(pkg) interfaces must not leak private parent interfaces;
                        // public (non-pub(pkg)) interfaces must not leak pub(pkg) parent interfaces either.
                        if (interface.m_PublicSymbol)
                        {
                            if (!parentIface->m_PublicSymbol)
                            {
                                return FailNonThrowing(*unit->m_Source, "E0111",
                                                       "public interface '" + interface.m_Name +
                                                           "' cannot inherit from private interface '" +
                                                           parent.m_Type.m_Name.Str() + "'",
                                                       parent.m_Span);
                            }
                            if (!k_IfacePkgOnly && k_ParentPkgOnly)
                            {
                                return FailNonThrowing(*unit->m_Source, "E0111",
                                                       "public interface '" + interface.m_Name +
                                                           "' cannot inherit from package-private interface '" +
                                                           parent.m_Type.m_Name.Str() + "'",
                                                       parent.m_Span);
                            }
                        }
                        if (k_ParentPkgOnly && parentOwner && !SamePackage(*unit, *parentOwner))
                        {
                            return FailNonThrowing(*unit->m_Source, "E0111",
                                                   "interface '" + interface.m_Name +
                                                       "' cannot inherit from package-private interface '" +
                                                       parent.m_Type.m_Name.Str() + "' from another package",
                                                   parent.m_Span);
                        }
                        parent.m_Resolved = parentIface;
                        parent.m_Args = k_Resolved.m_InstanceArguments;
                    }
                    return SemaBailKind::None;
                });
        }
    }

    // Pass 2: Detect direct, indirect, and expanding generic inheritance cycles (C05).
    std::set<std::pair<const Interface*, std::string>> clean;
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const auto& unit = program.m_Units[k_Index];
        for (const auto& interface : unit->m_Module.m_Interfaces)
        {
            if (interface.m_Parents.empty() || interface.m_Poisoned)
            {
                continue;
            }
            std::vector<Type> selfArgs;
            selfArgs.reserve(interface.m_Generics.size());
            for (const auto& g : interface.m_Generics)
            {
                selfArgs.push_back(ScopedParameter(*unit, interface.m_Span, g.m_Name));
            }
            std::vector<CycleFrame> stack;
            (void)CheckCyclesDfs(program, interface, selfArgs, CanonicalInterfaceArgs(selfArgs), stack, clean);
        }
    }

    // Pass 3: Populate deterministic flattened vtable slots for non-generic interfaces with parents.
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const auto& unit = program.m_Units[k_Index];
        for (auto& interface : unit->m_Module.m_Interfaces)
        {
            if (interface.m_Parents.empty() || interface.m_Poisoned || !interface.m_Generics.empty())
            {
                continue;
            }
            interface.m_EffectiveSlots.clear();
            for (size_t ri = 0; ri < interface.m_Requirements.size(); ++ri)
            {
                interface.m_EffectiveSlots.push_back({&interface, ri, {}});
            }
            const auto k_Parents = CollectTransitiveParents(interface, {}, program);
            for (const auto& reach : k_Parents)
            {
                if (!reach.m_Interface || reach.m_Interface->m_Poisoned)
                {
                    continue;
                }
                for (size_t ri = 0; ri < reach.m_Interface->m_Requirements.size(); ++ri)
                {
                    interface.m_EffectiveSlots.push_back({reach.m_Interface, ri, reach.m_Args});
                }
            }
        }
    }
}

auto CollectTransitiveParents(const Interface& root, const std::vector<Type>& rootArgs, Program& program,
                              const Type* selfType) -> std::vector<ReachableInterface>
{
    std::vector<ReachableInterface> out;
    if (root.m_Parents.empty() || root.m_Poisoned)
    {
        return out;
    }
    struct ParentLink
    {
        const Interface* m_Interface = nullptr;
        size_t m_Prev = 0;
        bool m_HasPrev = false;
    };
    struct QueueItem
    {
        const Interface* m_Interface = nullptr;
        std::vector<Type> m_Args;
        Span m_OriginSpan = {};
        size_t m_Depth = 0;
        size_t m_LinkIndex = 0;
    };
    std::vector<ParentLink> links;
    links.push_back({&root, 0, false});
    std::set<std::pair<const Interface*, std::string>> seen;
    seen.emplace(&root, CanonicalInterfaceArgs(rootArgs));
    std::deque<QueueItem> queue;
    for (const auto& parent : root.m_Parents)
    {
        if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
        {
            continue;
        }
        std::vector<Type> args = BuildParentArgs(program, root, rootArgs, parent.m_Args, selfType);
        std::string argsText = CanonicalInterfaceArgs(args);
        if (seen.emplace(parent.m_Resolved, std::move(argsText)).second)
        {
            const size_t k_Link = links.size();
            links.push_back({parent.m_Resolved, 0, true});
            queue.push_back({parent.m_Resolved, std::move(args), parent.m_Span, 1, k_Link});
        }
    }
    const auto k_ExceedsSameInterfaceLimit = [&](size_t linkIndex, const Interface* next) -> bool
    {
        size_t repeats = 0;
        size_t cursor = linkIndex;
        while (true)
        {
            const ParentLink& link = links[cursor];
            if (link.m_Interface == next)
            {
                ++repeats;
                if (repeats >= k_MaxParentExpansionDepth)
                {
                    return true;
                }
            }
            if (!link.m_HasPrev)
            {
                break;
            }
            cursor = link.m_Prev;
        }
        return false;
    };
    while (!queue.empty())
    {
        const QueueItem k_Cur = std::move(queue.front());
        queue.pop_front();
        if (!k_Cur.m_Interface || k_Cur.m_Interface->m_Poisoned)
        {
            continue;
        }
        out.push_back({k_Cur.m_Interface, k_Cur.m_Args, k_Cur.m_OriginSpan, k_Cur.m_Interface->m_UnsafeInterface});
        for (const auto& parent : k_Cur.m_Interface->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                continue;
            }
            if (k_Cur.m_Depth >= k_MaxParentExpansionDepth &&
                k_ExceedsSameInterfaceLimit(k_Cur.m_LinkIndex, parent.m_Resolved))
            {
                if (const Unit* owner = FindInterfaceUnit(program, *k_Cur.m_Interface))
                {
                    const std::string k_Message = "expanding generic interface inheritance exceeds expansion limit (" +
                                                  std::to_string(k_MaxParentExpansionDepth) +
                                                  "): " + parent.m_Resolved->m_Name;
                    RecordFailure(*owner->m_Source, Diagnostic{"E0102", k_Message, parent.m_Span,
                                                               owner->m_Source->Locate(parent.m_Span)});
                }
                PoisonInterface(program, parent.m_Resolved);
                continue;
            }
            std::vector<Type> args =
                BuildParentArgs(program, *k_Cur.m_Interface, k_Cur.m_Args, parent.m_Args, selfType);
            std::string argsText = CanonicalInterfaceArgs(args);
            if (seen.emplace(parent.m_Resolved, std::move(argsText)).second)
            {
                const size_t k_Link = links.size();
                links.push_back({parent.m_Resolved, k_Cur.m_LinkIndex, true});
                queue.push_back({parent.m_Resolved, std::move(args), parent.m_Span, k_Cur.m_Depth + 1, k_Link});
            }
        }
    }
    return out;
}

} // namespace Agni

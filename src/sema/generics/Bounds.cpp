#include "sema/generics/Bounds.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/Resolve.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// Resolve all linear parameters before reading bounds. A function signature
// in one bound can name a parameter declared later in the same list.
void SyncParameterTraits(GenericParam& p)
{
    if (p.m_Type.m_Form != Type::Form::Parameter)
    {
        return;
    }
    if (!p.m_CopyBound && !p.m_PlainBound && !p.m_ShareBound && !p.m_TransferBound && !p.m_ReloadSafeBound &&
        !p.m_LinearBound && !p.m_Ref && (!p.m_FnSignature || p.m_TransferBound || p.m_OwnedBound))
    {
        return;
    }
    if (!p.m_Type.m_Traits)
    {
        p.m_Type.m_Traits = std::make_shared<TypeTraits>();
    }
    p.m_Type.m_Traits->m_Copyable = !p.m_LinearBound && (p.m_CopyBound || p.m_PlainBound);
    p.m_Type.m_Traits->m_Linear = p.m_LinearBound;
    p.m_Type.m_Traits->m_LinearRoot = p.m_LinearBound;
    p.m_Type.m_Traits->m_Plain = p.m_PlainBound;
    p.m_Type.m_Traits->m_Share = p.m_ShareBound;
    p.m_Type.m_Traits->m_Transfer = p.m_TransferBound;
    p.m_Type.m_Traits->m_ReloadSafe = p.m_ReloadSafeBound;
    p.m_Type.m_Traits->m_Borrows = p.m_Ref || (p.m_FnSignature && !p.m_TransferBound && !p.m_OwnedBound);
    p.m_Type.m_Traits->m_MutableBorrows = p.m_Type.m_Traits->m_Borrows && !p.m_Type.m_Traits->m_Copyable;
    p.m_Type.m_Traits->m_ZeroValid = false;
}
void PrepareParameterTraits(std::vector<GenericParam>& generics)
{
    for (auto& p : generics)
    {
        if (!p.m_Interfaces.empty() && p.m_Bounds.empty())
        {
            continue;
        }
        p.m_LinearBound = p.m_Linear;
        p.m_Type.m_Traits.reset();
        if (p.m_Linear && p.m_Type.m_Form == Type::Form::Parameter)
        {
            p.m_Type.m_Traits = std::make_shared<TypeTraits>();
            p.m_Type.m_Traits->m_Copyable = false;
            p.m_Type.m_Traits->m_Linear = true;
            p.m_Type.m_Traits->m_LinearRoot = true;
            p.m_Type.m_Traits->m_Share = false;
            p.m_Type.m_Traits->m_Transfer = false;
            p.m_Type.m_Traits->m_ReloadSafe = false;
            p.m_Type.m_Traits->m_Plain = false;
            p.m_Type.m_Traits->m_ZeroValid = false;
        }
    }
}
// Plain implies copyable (D677), which a Linear bound forbids (either order).
void RejectPlainLinear(Source& source, const GenericParam& p)
{
    if (p.m_PlainBound && p.m_LinearBound)
    {
        RecordThreadStop(source, "E0102",
                         "type parameter '" + p.m_Name + "' cannot be both Plain and Linear (Plain types are copyable)",
                         p.m_Span);
        return;
    }
}
// Spec 11 gives the shipped Order one prerequisite. Resolve it after all
// written bounds so explicit Eq works in either order. Both lang items live in
// std.ops.
void ImplyOrderEquality(const Program& program, Source& source, GenericParam& p)
{
    const auto* eq = program.LangInterface(LangItem::Eq);
    Unit* owner = nullptr;
    for (const auto& [k_Unit, k_Bound] : p.m_Interfaces)
    {
        if (program.IsLangItem(LangItem::Order, k_Bound))
        {
            owner = k_Unit;
            break;
        }
    }
    if (!owner || !eq)
    {
        return;
    }
    for (size_t i = 0; i < p.m_Interfaces.size(); ++i)
    {
        if (p.m_Interfaces[i].second == eq)
        {
            const auto& eqArgs = p.m_InterfaceArgs[i];
            if (!eqArgs.empty())
            {
                const Type& arg = eqArgs.front();
                const bool k_IsSelf = eqArgs.size() == 1 && arg == p.m_Type &&
                                      (p.m_Type.m_ParameterScope.Empty() || arg.m_ParameterScope.Empty() ||
                                       arg.m_ParameterScope == p.m_Type.m_ParameterScope);
                if (!k_IsSelf)
                {
                    RecordThreadStop(source, "E0101",
                                     "Order requires Eq with Self; a bound cannot also name Eq with "
                                     "another argument",
                                     p.m_Span);
                    return;
                }
            }
            return;
        }
    }
    // bounded_requirement_fails reads the member's added bounds from the end.
    p.m_Interfaces.emplace(p.m_Interfaces.begin(), owner, eq);
    p.m_InterfaceArgs.emplace(p.m_InterfaceArgs.begin());
}

auto FindInterfaceUnit(const Program& program, const Interface* interface) -> Unit*
{
    if (!interface)
    {
        return nullptr;
    }
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name == interface->m_ModuleName)
        {
            return u.get();
        }
    }
    return nullptr;
}

constexpr size_t k_MaxParentExpansionDepth = 32;

auto TypeMentionsSelf(const Program& program, const Type& t) -> bool
{
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && t.m_Name == "Self" && !t.m_Args)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args)
        {
            return std::ranges::any_of(*t.m_Args,
                                       [&](const TypeArgument& a)
                                       {
                                           return TypeMentionsSelf(program, a.m_Type);
                                       });
        }
        if (const auto k_S = program.m_Structures->find(t.m_Name);
            k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
        {
            return std::ranges::any_of(k_S->second->m_InstanceArgs,
                                       [&](const Type& a)
                                       {
                                           return TypeMentionsSelf(program, a);
                                       });
        }
        if (const auto k_E = program.m_Enumerations->find(t.m_Name);
            k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
        {
            return std::ranges::any_of(k_E->second->m_InstanceArgs,
                                       [&](const Type& a)
                                       {
                                           return TypeMentionsSelf(program, a);
                                       });
        }
        return false;
    }
    return (t.m_Element && TypeMentionsSelf(program, *t.m_Element)) ||
           (t.m_Error && TypeMentionsSelf(program, *t.m_Error)) ||
           (t.m_Params && std::ranges::any_of(*t.m_Params,
                                              [&](const Type& tp)
                                              {
                                                  return TypeMentionsSelf(program, tp);
                                              }));
}

auto SubstituteSelfInType(Program& program, const Type& t, const Type& selfType) -> Type
{
    if (!TypeMentionsSelf(program, t))
    {
        return t;
    }
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && t.m_Name == "Self" && !t.m_Args)
    {
        return selfType;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args && !t.m_Args->empty())
        {
            std::vector<TypeArgument> newArgs;
            newArgs.reserve(t.m_Args->size());
            for (const auto& a : *t.m_Args)
            {
                newArgs.push_back(
                    TypeArgument{SubstituteSelfInType(program, a.m_Type, selfType), a.m_Value, a.m_Span, a.m_Resolved});
            }
            Type copy = t;
            copy.m_Args = std::make_shared<TypeArguments>(std::move(newArgs));
            return copy;
        }
        return SubstituteInstanceType(program, t,
                                      [&](const Type& arg)
                                      {
                                          return SubstituteSelfInType(program, arg, selfType);
                                      });
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elems;
        elems.reserve(t.m_Params->size());
        bool changed = false;
        for (const auto& elem : *t.m_Params)
        {
            Type mapped = SubstituteSelfInType(program, elem, selfType);
            if (mapped != elem)
            {
                changed = true;
            }
            elems.push_back(std::move(mapped));
        }
        return changed ? Type::Tuple(std::move(elems)) : t;
    }
    if (t.SignatureLeaf())
    {
        return t.MapSignature(
            [&](const Type& tp)
            {
                return SubstituteSelfInType(program, tp, selfType);
            });
    }
    if (!t.m_Element)
    {
        return t;
    }
    Type element = SubstituteSelfInType(program, *t.m_Element, selfType);
    if (t.m_Form == Type::Form::Result && t.m_Error)
    {
        return Type::Result(std::move(element), SubstituteSelfInType(program, *t.m_Error, selfType));
    }
    if (t.m_Form == Type::Form::Array)
    {
        return RebuildArrayType(std::move(element), t);
    }
    return Type::Compose(t.m_Form, std::move(element));
}

auto SubstituteInterfaceArg(Program& program, const Interface& child, const std::vector<Type>& childArgs, const Type& t,
                            const Type& selfType) -> Type
{
    Type withSelf = SubstituteSelfInType(program, t, selfType);
    if (child.m_Generics.empty())
    {
        return withSelf;
    }
    std::vector<Type> fullArgs = childArgs;
    for (size_t i = fullArgs.size(); i < child.m_Generics.size(); ++i)
    {
        const auto& def = child.m_Generics[i].m_DefaultType;
        if (!def)
        {
            break;
        }
        fullArgs.push_back(SubstituteSelfInType(program, *def, selfType));
    }
    if (fullArgs.empty())
    {
        return withSelf;
    }
    return SubstituteTypeParams(program, child.m_Generics, fullArgs, withSelf);
}

void ExpandParentInterfaces(Program& program, GenericParam& p)
{
    if (p.m_Interfaces.empty())
    {
        return;
    }
    p.m_InterfaceArgs.resize(p.m_Interfaces.size());
    struct Entry
    {
        Unit* m_Owner = nullptr;
        const Interface* m_Interface = nullptr;
        std::vector<Type> m_Args;
        std::string m_Key;
        size_t m_Depth = 0;
        size_t m_Prev = 0;
        bool m_HasPrev = false;
    };
    std::vector<Entry> expanded;
    std::vector<Entry> worklist;
    const size_t k_Initial = p.m_Interfaces.size();
    for (size_t i = 0; i < k_Initial; ++i)
    {
        const Interface* iface = p.m_Interfaces[i].second;
        if (!iface)
        {
            continue;
        }
        Entry e{p.m_Interfaces[i].first,
                iface,
                p.m_InterfaceArgs[i],
                BoundArgumentsText(*iface, p.m_InterfaceArgs[i], p.m_Type),
                0,
                0,
                false};
        expanded.push_back(e);
        worklist.push_back(std::move(e));
    }
    const auto k_ExceedsSameInterfaceLimit = [&](size_t startIdx, const Interface* next) -> bool
    {
        size_t repeats = 0;
        size_t idx = startIdx;
        while (true)
        {
            const Entry& cur = worklist[idx];
            if (cur.m_Interface == next)
            {
                ++repeats;
                if (repeats >= k_MaxParentExpansionDepth)
                {
                    return true;
                }
            }
            if (!cur.m_HasPrev)
            {
                break;
            }
            idx = cur.m_Prev;
        }
        return false;
    };
    for (size_t cursor = 0; cursor < worklist.size(); ++cursor)
    {
        const Interface* current = worklist[cursor].m_Interface;
        const size_t k_Depth = worklist[cursor].m_Depth;
        if (!current || current->m_Poisoned)
        {
            continue;
        }
        const std::vector<Type> k_CurrentArgs = worklist[cursor].m_Args;
        for (const auto& parent : current->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                continue;
            }
            if (k_Depth >= k_MaxParentExpansionDepth && k_ExceedsSameInterfaceLimit(cursor, parent.m_Resolved))
            {
                continue;
            }
            std::vector<Type> parentArgs;
            parentArgs.reserve(parent.m_Args.size());
            for (const auto& arg : parent.m_Args)
            {
                parentArgs.push_back(SubstituteInterfaceArg(program, *current, k_CurrentArgs, arg, p.m_Type));
            }
            const std::string k_ParentKey = BoundArgumentsText(*parent.m_Resolved, parentArgs, p.m_Type);
            const bool k_Already =
                std::ranges::any_of(expanded,
                                    [&](const Entry& seen)
                                    {
                                        return seen.m_Interface == parent.m_Resolved && seen.m_Key == k_ParentKey;
                                    });
            if (k_Already)
            {
                continue;
            }
            Entry next{FindInterfaceUnit(program, parent.m_Resolved),
                       parent.m_Resolved,
                       std::move(parentArgs),
                       k_ParentKey,
                       k_Depth + 1,
                       cursor,
                       true};
            p.m_Interfaces.emplace_back(next.m_Owner, next.m_Interface);
            p.m_InterfaceArgs.push_back(next.m_Args);
            expanded.push_back(next);
            worklist.push_back(std::move(next));
        }
    }
}

} // namespace
auto AssociatedTypeBound(Program& program, Unit& owner, const AssociatedType& a) -> const GenericParam*
{
    if (a.m_Bound.empty())
    {
        return nullptr;
    }
    if (!a.m_BoundResolved)
    {
        if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
        {
            DeferNonInstanceTask();
            return nullptr;
        }
        a.m_BoundResolved = true;
        const auto* scope = ActiveTypeParameters(program);
        SetActiveTypeParameters(program, nullptr);
        const struct Restore
        {
            Program& m_Program;
            const std::vector<GenericParam>* m_Scope;
            ~Restore()
            {
                SetActiveTypeParameters(m_Program, m_Scope);
            }
        } k_Restore{program, scope};
        ResolveBounds(program, owner, a.m_Bound, BoundSite::Local);
        if (HasThreadBail())
        {
            return nullptr;
        }
        // RF2.d.7 (F-049): Copy / Plain / Share / Transfer join the interface
        // bounds.
        const auto& b = a.m_Bound.front();
        if (b.m_LinearBound || b.m_ReloadSafeBound || b.m_RecordBound || b.m_EnumBound)
        {
            RecordThreadStop(*owner.m_Source, "E0901",
                             "a linear / ReloadSafe / Record bound on associated type '" + a.m_Name +
                                 "' is not supported",
                             a.m_Span);
            return nullptr;
        }
    }
    return &a.m_Bound.front();
}

void ResolveBounds(Program& program, Unit& unit, std::vector<GenericParam>& generics, BoundSite site)
{
    const bool k_Local = site == BoundSite::Local;
    Source* sourcePtr = k_Local ? ActiveUnitSource(unit) : unit.m_Source;
    if (!sourcePtr)
    {
        return;
    }
    auto& source = *sourcePtr;
    PrepareParameterTraits(generics);
    for (auto& p : generics)
    {
        if (!p.m_Interfaces.empty() && p.m_Bounds.empty())
        {
            if (!k_Local)
            {
                SyncParameterTraits(p);
            }
            continue;
        }
        p.m_Interfaces.clear();
        p.m_InterfaceArgs.clear();
        p.m_FnSignature.Reset();
        p.m_FnBoundMutable = p.m_FnBoundOnce = false;
        p.m_CopyBound = p.m_PlainBound = false;
        p.m_ShareBound = p.m_TransferBound = p.m_ReloadSafeBound = false;
        p.m_RecordBound = p.m_EnumBound = false;
        p.m_NoDropBound = p.m_OwnedBound = false;
        if (p.m_DefaultType)
        {
            RecordThreadStop(source, "E0102",
                             "type parameter '" + p.m_Name +
                                 "' cannot have a default (defaults are for interface parameters)",
                             p.m_Span);
            return;
        }
        for (size_t boundIndex = 0; boundIndex < p.m_Bounds.size(); ++boundIndex)
        {
            const auto& path = p.m_Bounds[boundIndex];
            const TypeArguments* writtenArgs =
                boundIndex < p.m_BoundArgs.size() ? p.m_BoundArgs[boundIndex].get() : nullptr;
            // R4d d3 slice 2 (D747): `F: Fn(A): R` / `FnMut(A): R` on a generic fn's
            // own parameter or `ref struct` type parameter; static dispatch per
            // closure type.
            if (path == "Fn" || path == "FnMut" || path == "FnOnce")
            {
                if (!p.m_FnBound)
                {
                    std::string message = "bound '" + path + "' needs its signature: write `";
                    message += p.m_Name;
                    message += ": ";
                    message += path;
                    message += "(A): R`";
                    RecordThreadStop(source, "E0102", std::move(message), p.m_Span);
                    return;
                }
                const bool k_HasOwnedOrTransfer =
                    !k_Local && std::ranges::any_of(p.m_Bounds,
                                                    [&](const std::string& bound)
                                                    {
                                                        return (bound == "Transfer" || bound == "Owned") &&
                                                               !HasScopeItem(unit, bound);
                                                    });
                if (site != BoundSite::Function &&
                    (site != BoundSite::RefStruct || (!p.m_Ref && !k_HasOwnedOrTransfer)))
                {
                    RecordThreadStop(source, "E0901",
                                     "a closure bound on a type's parameter is not implemented; "
                                     "bound a generic fn's parameter",
                                     p.m_Span);
                    return;
                }
                // R8.1 (D861): the Share / Transfer / Owned markers may join the Fn bound
                // (`F: FnOnce(): R + Transfer`, `F: Fn(u32): u32 + Owned`); markers read the
                // closure's captures.
                const auto k_OtherBound = [&](const std::string& bound)
                {
                    if (bound == "Owned" && !HasScopeItem(unit, bound))
                    {
                        return false;
                    }
                    return bound != "Share" && bound != "Transfer";
                };
                const auto k_Others = std::count_if(p.m_Bounds.begin(), p.m_Bounds.end(), k_OtherBound);
                if (k_Others != 1 || p.m_Linear)
                {
                    RecordThreadStop(source, "E0901",
                                     "a closure bound '" + path +
                                         "' combined with other bounds "
                                         "is not implemented; give '" +
                                         p.m_Name + "' only the Fn bound",
                                     p.m_Span);
                    return;
                }
                // Part by part: the signature may name type parameters (`Fn(T): U`),
                // which a `fn(..)` pointer type may not (E0901).
                std::vector<Type> params;
                for (const auto& t : *p.m_FnBound->m_Params)
                {
                    auto resolved = ResolveType(program, unit, t, p.m_Span);
                    if (HasThreadBail())
                    {
                        return;
                    }
                    params.push_back(std::move(resolved));
                }
                const Type k_FnRes = ResolveType(program, unit, *p.m_FnBound->m_Element, p.m_Span);
                if (HasThreadBail())
                {
                    return;
                }
                ValidateFnBoundLending(source, p, path, k_FnRes);
                if (HasThreadBail())
                {
                    return;
                }
                p.m_FnSignature = Type::FunctionPointer(std::move(params), k_FnRes, false);
                p.m_FnBoundMutable = path == "FnMut";
                p.m_FnBoundOnce = path == "FnOnce";
                continue;
            }
            // D-C130: the old bound spelling is an error whose fix is the prefix.
            if (path == "Linear")
            {
                RecordThreadStop(source, "E0102",
                                 "'Linear' is not a bound: write the prefix `<linear " + p.m_Name +
                                     ">` (linear admission is a parameter prefix)",
                                 p.m_Span);
                return;
            }
            // H2.3b (D575): `Plain` = builtin marker bound, satisfied exactly when
            // the inferred property holds (PlainType); no impl can grant it.
            if (path == "Plain")
            {
                if (p.m_PlainBound)
                {
                    RecordThreadStop(source, "E0101", "duplicate bound 'Plain'", p.m_Span);
                    return;
                }
                p.m_PlainBound = true;
                RejectPlainLinear(source, p);
                if (HasThreadBail())
                {
                    return;
                }
                // D677: every Plain type is copyable, so `T: Plain` values copy.
                if (!p.m_Type.m_Traits)
                {
                    p.m_Type.m_Traits = std::make_shared<TypeTraits>();
                }
                continue;
            }
            // H4.1: `Share` / `Transfer` = builtin marker bounds, satisfied exactly
            // when the structural property holds (MarkerType) or the type opts in
            // unsafely. A user item of that name in scope (declared or imported) is
            // not the builtin.
            if ((path == "Share" || path == "Transfer" || path == "ReloadSafe") && !HasScopeItem(unit, path))
            {
                bool& flag = path == "Share"      ? p.m_ShareBound
                             : path == "Transfer" ? p.m_TransferBound
                                                  : p.m_ReloadSafeBound;
                if (flag)
                {
                    RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'", p.m_Span);
                    return;
                }
                flag = true;
                continue;
            }
            // D458 / D121: `Copy` is the builtin marker bound (stdlib/std/ops.agni
            // names it).
            if (path == "Copy")
            {
                if (p.m_CopyBound)
                {
                    if (k_Local)
                    {
                        RecordThreadStop(source, "E0101", "duplicate bound 'Copy'", p.m_Span);
                        return;
                    }
                    RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'", p.m_Span);
                    return;
                }
                p.m_CopyBound = true;
                if (p.m_LinearBound)
                {
                    RecordThreadStop(source, "E0102",
                                     "type parameter '" + p.m_Name +
                                         "' cannot be both linear and Copy (linear types are "
                                         "never copyable)",
                                     p.m_Span);
                    return;
                }
                if (p.m_CopyBound && !p.m_Type.m_Traits)
                {
                    // A fresh traits object: the parameter's memoized facts are its own.
                    p.m_Type.m_Traits = std::make_shared<TypeTraits>();
                }
                continue;
            }
            if (TryStructuralBound(source, p, path, HasScopeItem(unit, path)))
            {
                if (HasThreadBail())
                {
                    return;
                }
                continue;
            }
            Module* home = &unit.m_Module;
            std::string name = path;
            if (const auto k_Dot = path.rfind('.'); k_Dot != std::string::npos)
            {
                std::tie(home, name) = ExactMember(program, unit, path.substr(0, k_Dot), path.substr(k_Dot + 1));
            }
            else if (Module* imported = FindImportedInterface(program, unit, name))
            {
                home = imported;
            }
            if (!home)
            {
                RecordThreadStop(source, "E0102", "unknown interface '" + DisplayName(path) + "'", p.m_Span);
                return;
            }
            const Interface* interface = nullptr;
            for (const auto& candidate : home->m_Interfaces)
            {
                if (candidate.m_Name == name)
                {
                    interface = &candidate;
                }
            }
            if (!interface)
            {
                RecordThreadStop(source, "E0102",
                                 "unknown interface '" + DisplayName(path) + "' in the bounds of '" + p.m_Name + "'",
                                 p.m_Span);
                return;
            }
            if (interface->m_Poisoned)
            {
                RecordThreadPoisoned();
                return;
            }
            if (home != &unit.m_Module && !interface->m_PublicSymbol)
            {
                RecordThreadStop(source, "E0111",
                                 "interface '" + DisplayName(path) + "' is private to module " + home->m_Name,
                                 p.m_Span);
                return;
            }
            if (!k_Local)
            {
                if (const auto k_Info = FindDeprecation(interface->m_Annotations))
                {
                    EmitDeprecationWarning(program, unit, source, p.m_Span, interface->m_Name, *k_Info, interface);
                }
            }
            if (program.IsLangItem(LangItem::Record, interface))
            {
                if (p.m_RecordBound)
                {
                    RecordThreadStop(source, "E0101", "duplicate bound 'Record'", p.m_Span);
                    return;
                }
                p.m_RecordBound = true;
                continue;
            }
            if (program.IsLangItem(LangItem::Enum, interface))
            {
                if (p.m_EnumBound)
                {
                    RecordThreadStop(source, "E0101", "duplicate bound 'Enum'", p.m_Span);
                    return;
                }
                p.m_EnumBound = true;
                continue;
            }
            // c7 slice 3: an omitted interface arg takes its default (`T: ops::Add` =
            // `ops::Add<T>`). FR-50: written args may be concrete types or mention
            // enclosing generic parameters (`L: Loader<T>`), substituted at check sites.
            std::vector<Type> arguments;
            const size_t k_Given = writtenArgs ? writtenArgs->size() : 0;
            if (k_Given > interface->m_Generics.size())
            {
                RecordThreadStop(source, "E0102",
                                 "interface " + DisplayName(path) + " takes " +
                                     std::to_string(interface->m_Generics.size()) + " type argument(s), " +
                                     std::to_string(k_Given) + " given",
                                 p.m_Span);
                return;
            }
            for (size_t i = 0; i < k_Given; ++i)
            {
                const auto& argument = (*writtenArgs)[i];
                if (argument.m_Value)
                {
                    RecordThreadStop(source, "E0102", "interface type arguments are types", argument.m_Span);
                    return;
                }
                auto resolved = ResolveType(program, unit, argument.m_Type, argument.m_Span);
                if (HasThreadBail())
                {
                    return;
                }
                arguments.push_back(std::move(resolved));
            }
            for (size_t i = k_Given; i < interface->m_Generics.size(); ++i)
            {
                if (!interface->m_Generics[i].m_DefaultType)
                {
                    RecordThreadStop(source, "E0102",
                                     "bound " + DisplayName(path) + " needs its type argument(s): " + "write `" +
                                         p.m_Name + ": " + DisplayName(path) + "<..>`",
                                     p.m_Span);
                    return;
                }
            }
            Unit* owner = nullptr;
            for (const auto& u : program.m_Units)
            {
                if (&u->m_Module == home)
                {
                    owner = u.get();
                }
            }
            for (const auto& [k_Unused, k_Earlier] : p.m_Interfaces)
            {
                if (k_Earlier == interface)
                {
                    RecordThreadStop(source, "E0101", "duplicate bound '" + DisplayName(path) + "'", p.m_Span);
                    return;
                }
            }
            p.m_Interfaces.emplace_back(owner, interface);
            p.m_InterfaceArgs.push_back(std::move(arguments));
        }
        ExpandParentInterfaces(program, p);
        ImplyOrderEquality(program, source, p);
        if (HasThreadBail())
        {
            return;
        }
        // R4-2 (D1013): each bounded associated type of a bound gives the
        // projection `T.Name` its bounds (one level), so `T.Device` meets `D:
        // Device` and its methods dispatch per instance like `T`'s.
        p.m_Projections.clear();
        // R8.1 (D861) / FR-51: `F: FnOnce(): R + Transfer` and `F: Fn(..): R + Owned`
        // may outlive the caller's frame (or reject borrows), so neither implies `ref`:
        // the closure must own its captures and the body may box or store it.
        SyncParameterTraits(p);
        if (p.m_Type.m_Form == Type::Form::Parameter)
        {
            const bool k_ReceiverBorrows = p.m_Type.BorrowParameter();
            for (const auto& [k_Owner, k_Interface] : p.m_Interfaces)
            {
                for (const auto& a : k_Interface->m_Types)
                {
                    const auto* bound = k_Owner ? AssociatedTypeBound(program, *k_Owner, a) : nullptr;
                    if (HasThreadBail())
                    {
                        return;
                    }
                    if (!bound)
                    {
                        continue;
                    }
                    GenericParam q;
                    q.m_Name = p.m_Name + "." + a.m_Name;
                    q.m_Span = p.m_Span;
                    q.m_Type = ProjectionType(p.m_Type, a.m_Name, a.m_Ref, AssociatedCopies(a), bound->m_PlainBound,
                                              bound->m_ShareBound, bound->m_TransferBound, bound->m_ReloadSafeBound);
                    q.m_Interfaces = bound->m_Interfaces;
                    q.m_InterfaceArgs = bound->m_InterfaceArgs;
                    // RF2.d.7 (F-049): the markers too (MarkerRule / PlainRule / bound
                    // checks read them off the scope's projection).
                    q.m_CopyBound = bound->m_CopyBound;
                    q.m_PlainBound = bound->m_PlainBound;
                    q.m_ShareBound = bound->m_ShareBound;
                    q.m_TransferBound = bound->m_TransferBound;
                    q.m_ReloadSafeBound = bound->m_ReloadSafeBound;
                    p.m_Projections.push_back(std::move(q));
                }
                AppendAsyncOpProjections(program, p, p.m_Type, k_Owner, *k_Interface, p.m_Span, p.m_Name + ".",
                                         k_ReceiverBorrows);
                if (HasThreadBail())
                {
                    return;
                }
            }
        }
    }
}

} // namespace Agni

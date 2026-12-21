#include "cache/snapshot/HydrateInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"

namespace Agni::SnapshotInternal
{

auto ApplyUnitFixups(HydrateContext& ctx, StdSnapshotHydration& hydration) -> bool
{
    Program& program = ctx.m_Program;
    auto& undoSteps = ctx.m_UndoSteps;
    const auto k_IsTargetUnit = [&](size_t idx, const Unit& u)
    {
        return ctx.IsTargetUnit(idx, u);
    };
    const auto k_ResolveUnit = [&](const SnapUnitRef& ref)
    {
        return ctx.ResolveUnit(ref);
    };
    const auto k_ResolveIface = [&](const SnapIfaceRef& ref)
    {
        return ctx.ResolveIface(ref);
    };
    const auto k_ResolveFn = [&](const SnapFnRef& ref)
    {
        return ctx.ResolveFn(ref);
    };
    const auto k_SaveMapWrite = [&](auto& mp, const auto& key, auto newVal)
    {
        ctx.SaveMapWrite(mp, key, std::move(newVal));
    };
    // G5.0: attach every hydrated async fn's poll first, so kind-3 fn refs (an
    // `await` of a generic async fn's instance names its poll) resolve in any
    // unit's fixups below.
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (!program.m_Units[i]->m_SnapshotHydrated || !k_IsTargetUnit(i, *program.m_Units[i]))
        {
            continue;
        }
        for (auto& a : hydration.m_UnitFixups[i]->m_AsyncFns)
        {
            Function* fnPtr = a.m_Fn;
            if (!AttachStdAsyncPoll(program, a))
            {
                return false;
            }
            undoSteps.emplace_back(
                [fnPtr]()
                {
                    fnPtr->m_AsyncPoll = nullptr;
                });
        }
    }

    // 2. Apply all per-unit pointer fixups and populate base
    // structures/enumerations/sealed/const.
    if (!program.m_Structures)
    {
        program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    }
    if (!program.m_Enumerations)
    {
        program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    }
    if (!program.m_NominalLayouts)
    {
        program.m_NominalLayouts = std::make_unique<StringUnorderedMap<StorageLayout>>();
    }
    if (!program.m_NominalDepths)
    {
        program.m_NominalDepths = std::make_unique<StringUnorderedMap<size_t>>();
    }

    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (!program.m_Units[i]->m_SnapshotHydrated || !k_IsTargetUnit(i, *program.m_Units[i]))
        {
            continue;
        }
        auto& u = *program.m_Units[i];
        const auto& fx = *hydration.m_UnitFixups[i];

        for (auto& g : u.m_Module.m_Globals)
        {
            if (g.m_IsStatic)
            {
                g.m_Unit = i;
            }
        }
        for (const auto& modName : fx.m_ImplicitImportModules)
        {
            if (const Unit* im = k_ResolveUnit({modName}))
            {
                u.m_ImplicitImportUses.push_back(&im->m_Module);
            }
            else
            {
                return false;
            }
        }
        for (const auto& f : fx.m_StructDestructors)
        {
            Function* fn = k_ResolveFn(f.m_Fn);
            if (!fn || f.m_StructIdx >= u.m_Module.m_Structures.size())
            {
                return false;
            }
            u.m_Module.m_Structures[f.m_StructIdx].m_Destructor = fn;
        }
        for (const auto& f : fx.m_StructGenericUnits)
        {
            Unit* gu = k_ResolveUnit(f.m_Unit);
            if (!gu || f.m_StructIdx >= u.m_Module.m_Structures.size())
            {
                return false;
            }
            u.m_Module.m_Structures[f.m_StructIdx].m_GenericUnit = gu;
        }
        for (const auto& f : fx.m_StructClosures)
        {
            Function* fn = k_ResolveFn(f.m_Fn);
            if (!fn || f.m_StructIdx >= u.m_Module.m_Structures.size())
            {
                return false;
            }
            u.m_Module.m_Structures[f.m_StructIdx].m_Closure = fn;
        }
        for (const auto& f : fx.m_EnumDestructors)
        {
            Function* fn = k_ResolveFn(f.m_Fn);
            if (!fn || f.m_EnumIdx >= u.m_Module.m_Enumerations.size())
            {
                return false;
            }
            u.m_Module.m_Enumerations[f.m_EnumIdx].m_Destructor = fn;
        }
        for (const auto& f : fx.m_EnumGenericUnits)
        {
            Unit* gu = k_ResolveUnit(f.m_Unit);
            if (!gu || f.m_EnumIdx >= u.m_Module.m_Enumerations.size())
            {
                return false;
            }
            u.m_Module.m_Enumerations[f.m_EnumIdx].m_GenericUnit = gu;
        }
        for (const auto& f : fx.m_IfaceParentFixups)
        {
            const auto k_Resolved = k_ResolveIface(f.m_Resolved);
            if (!k_Resolved.second || f.m_IfaceIdx >= u.m_Module.m_Interfaces.size() ||
                f.m_ParentIdx >= u.m_Module.m_Interfaces[f.m_IfaceIdx].m_Parents.size())
            {
                return false;
            }
            u.m_Module.m_Interfaces[f.m_IfaceIdx].m_Parents[f.m_ParentIdx].m_Resolved = k_Resolved.second;
        }
        for (const auto& f : fx.m_IfaceSlotFixups)
        {
            const auto k_Resolved = k_ResolveIface(f.m_Interface);
            if (!k_Resolved.second || f.m_IfaceIdx >= u.m_Module.m_Interfaces.size() ||
                f.m_SlotIdx >= u.m_Module.m_Interfaces[f.m_IfaceIdx].m_EffectiveSlots.size())
            {
                return false;
            }
            auto& slot = u.m_Module.m_Interfaces[f.m_IfaceIdx].m_EffectiveSlots[f.m_SlotIdx];
            if (slot.m_RequirementIndex >= k_Resolved.second->m_Requirements.size())
            {
                return false;
            }
            slot.m_Interface = k_Resolved.second;
        }
        for (const auto& f : fx.m_GenericParamIfaces)
        {
            f.m_Param->m_Interfaces.clear();
            f.m_Param->m_Interfaces.reserve(f.m_Ifaces.size());
            for (const auto& ref : f.m_Ifaces)
            {
                const auto k_Resolved = k_ResolveIface(ref);
                if (!k_Resolved.second)
                {
                    return false;
                }
                f.m_Param->m_Interfaces.push_back(k_Resolved);
            }
        }
        for (const auto& f : fx.m_ValueRequirements)
        {
            auto& site = *f.m_Requirement;
            site.m_Unit = k_ResolveUnit(f.m_Unit);
            if (!site.m_Unit || site.m_Span.m_Start >= site.m_Span.m_End ||
                site.m_Span.m_End > site.m_Unit->m_Source->m_Text.size())
            {
                return false;
            }
        }
        for (const auto& f : fx.m_ResultMembers)
        {
            const auto* target = k_ResolveFn(f.m_Target);
            if (!target || f.m_Member->m_Parameter >= target->m_Generics.size())
            {
                return false;
            }
            f.m_Member->m_Target = target;
        }
        for (const auto& f : fx.m_FnPtrs)
        {
            if (!f.m_BoundIface.m_ModuleName.empty())
            {
                f.m_Fn->m_BoundInterface = k_ResolveIface(f.m_BoundIface).second;
                if (!f.m_Fn->m_BoundInterface)
                {
                    return false;
                }
            }
            if (!f.m_DynIface.m_ModuleName.empty())
            {
                f.m_Fn->m_DynInterface = k_ResolveIface(f.m_DynIface).second;
                if (!f.m_Fn->m_DynInterface)
                {
                    return false;
                }
            }
            if (f.m_DefaultTemplate.m_Kind != 0)
            {
                f.m_Fn->m_DefaultTemplate = k_ResolveFn(f.m_DefaultTemplate);
                if (!f.m_Fn->m_DefaultTemplate)
                {
                    return false;
                }
            }
        }
        for (const auto& f : fx.m_ExprPtrs)
        {
            if (!f.m_BoundIface.m_ModuleName.empty())
            {
                f.m_Expr->m_BoundInterface = k_ResolveIface(f.m_BoundIface).second;
                if (!f.m_Expr->m_BoundInterface)
                {
                    return false;
                }
            }
            if (!f.m_DynIface.m_ModuleName.empty())
            {
                f.m_Expr->m_DynInterface = k_ResolveIface(f.m_DynIface).second;
                if (!f.m_Expr->m_DynInterface)
                {
                    return false;
                }
            }
            if (f.m_InstanceCall)
            {
                const Function* g = k_ResolveFn(f.m_InstanceCall->first);
                if (!g)
                {
                    return false;
                }
                auto ic = std::make_shared<InstanceCall>();
                ic->m_Generic = g;
                ic->m_Args = f.m_InstanceCall->second;
                f.m_Expr->m_InstanceCall = std::move(ic);
            }
            if (f.m_HasDynSlotCalls)
            {
                auto vec = std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
                vec->resize(f.m_DynSlotCalls.size());
                for (size_t k = 0; k < f.m_DynSlotCalls.size(); ++k)
                {
                    if (f.m_DynSlotCalls[k])
                    {
                        const Function* g = k_ResolveFn(f.m_DynSlotCalls[k]->first);
                        if (!g)
                        {
                            return false;
                        }
                        auto ic = std::make_shared<InstanceCall>();
                        ic->m_Generic = g;
                        ic->m_Args = f.m_DynSlotCalls[k]->second;
                        (*vec)[k] = std::move(ic);
                    }
                }
                f.m_Expr->m_DynSlotCalls = std::move(vec);
            }
        }

        // Register unit's declared structures, enumerations, sealed methods,
        // const_functions.
        for (auto& st : u.m_Module.m_Structures)
        {
            if (!st.m_Poisoned && !st.m_Type.m_Name.Empty())
            {
                k_SaveMapWrite(*program.m_Structures, st.m_Type.m_Name, &st);
            }
        }
        for (auto& en : u.m_Module.m_Enumerations)
        {
            if (!en.m_Poisoned && !en.m_Type.m_Name.Empty())
            {
                k_SaveMapWrite(*program.m_Enumerations, en.m_Type.m_Name, &en);
            }
        }
        for (auto& fn : u.m_Module.m_Functions)
        {
            if (fn.m_ConstFn && !fn.m_Poisoned)
            {
                k_SaveMapWrite(program.m_ConstFunctions, fn.m_LinkName, &fn);
            }
            if (fn.m_SealedBuiltin && !fn.m_Poisoned)
            {
                const auto k_Dot = fn.m_Name.rfind('.');
                if (k_Dot != std::string::npos)
                {
                    std::string method = fn.m_Name.substr(k_Dot + 1);
                    auto& bucket = program.m_SealedMethods[method];
                    if (std::ranges::find(bucket, &fn) == bucket.end())
                    {
                        const size_t k_PrevSz = bucket.size();
                        bucket.push_back(&fn);
                        undoSteps.emplace_back(
                            [&program, method = std::move(method), k_PrevSz]()
                            {
                                if (k_PrevSz == 0)
                                {
                                    program.m_SealedMethods.erase(method);
                                }
                                else if (const auto k_It = program.m_SealedMethods.find(method);
                                         k_It != program.m_SealedMethods.end())
                                {
                                    k_It->second.resize(k_PrevSz);
                                }
                            });
                    }
                }
            }
        }
    }
    return true;
}

auto HydrateNominalTables(HydrateContext& ctx, const StdSnapshotHydration& hydration, const ProgramTablesBlob& pt)
    -> bool
{
    Program& program = ctx.m_Program;
    auto& liveByMod = ctx.m_LiveByMod;
    auto& undoSteps = ctx.m_UndoSteps;
    const auto k_IsTargetUnit = [&](size_t idx, const Unit& u)
    {
        return ctx.IsTargetUnit(idx, u);
    };
    auto saveMapWrite = [&](auto& mp, const auto& key, auto newVal)
    {
        ctx.SaveMapWrite(mp, key, std::move(newVal));
    };
    Unit* fallbackStdUnit = nullptr;
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i]->m_SnapshotHydrated && k_IsTargetUnit(i, *program.m_Units[i]))
        {
            fallbackStdUnit = program.m_Units[i].get();
            break;
        }
    }

    const auto k_DecodeStructList = [&](const std::vector<RawProgramEntry>& src,
                                        std::vector<std::unique_ptr<Structure>>& dst, bool countNameBytes,
                                        bool isTupleList = false) -> bool
    {
        for (const auto& entry : src)
        {
            if (!AllReqsLive(entry.m_ReqModules, liveByMod))
            {
                continue;
            }
            BinReader br(entry.m_Payload.data(), entry.m_Payload.size());
            if (!br.ReadStringTable())
            {
                return false;
            }
            auto made = std::make_unique<Structure>();
            AstReader ar{br, nullptr, &liveByMod, &program};
            ar.ReadStructure(*made, true, 0, isTupleList ? fallbackStdUnit : nullptr);
            if (br.m_Failed || br.Remaining() != 0)
            {
                return false;
            }
            if (program.m_Structures->contains(made->m_Type.m_Name))
            {
                continue;
            }
            if (countNameBytes)
            {
                program.m_InstanceNameBytes += made->m_Type.m_Name.Str().size();
            }
            saveMapWrite(*program.m_Structures, made->m_Type.m_Name, made.get());
            dst.push_back(std::move(made));
        }
        return true;
    };
    const auto k_DecodeEnumList = [&](const std::vector<RawProgramEntry>& src,
                                      std::vector<std::unique_ptr<Enumeration>>& dst, bool countNameBytes,
                                      bool keyByName) -> bool
    {
        for (const auto& entry : src)
        {
            if (!AllReqsLive(entry.m_ReqModules, liveByMod))
            {
                continue;
            }
            BinReader br(entry.m_Payload.data(), entry.m_Payload.size());
            if (!br.ReadStringTable())
            {
                return false;
            }
            auto made = std::make_unique<Enumeration>();
            AstReader ar{br, nullptr, &liveByMod, &program};
            ar.ReadEnumeration(*made, true, 0);
            if (br.m_Failed || br.Remaining() != 0)
            {
                return false;
            }
            if (keyByName && fallbackStdUnit && !liveByMod.contains(made->m_ModuleName))
            {
                made->m_ModuleName = fallbackStdUnit->m_Module.m_Name;
            }
            const auto& ekey = keyByName ? TypeName(made->m_Name) : made->m_Type.m_Name;
            if (program.m_Enumerations->contains(ekey))
            {
                continue;
            }
            if (countNameBytes)
            {
                program.m_InstanceNameBytes += made->m_Type.m_Name.Str().size();
            }
            saveMapWrite(*program.m_Enumerations, ekey, made.get());
            dst.push_back(std::move(made));
        }
        return true;
    };

    // Closure envs first: a generic closure's env instance resolves its template
    // by name.
    if (!k_DecodeStructList(pt.m_ClosureEnvironments, program.m_ClosureEnvironments, false) ||
        !k_DecodeStructList(pt.m_StructInstances, program.m_StructureInstances, true) ||
        !k_DecodeEnumList(pt.m_EnumInstances, program.m_EnumerationInstances, true, false) ||
        !k_DecodeStructList(pt.m_TupleStructures, program.m_TupleStructures, true, true) ||
        !k_DecodeEnumList(pt.m_ResultShapes, program.m_ResultShapes, false, true))
    {
        return false;
    }
    // G5.0: link each hydrated async fn to its operation type (decoded just above
    // as a `closure_environments` entry whose `async_fn` already names that fn).
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (!program.m_Units[i]->m_SnapshotHydrated || !k_IsTargetUnit(i, *program.m_Units[i]))
        {
            continue;
        }
        const auto& fixup = hydration.m_UnitFixups[i];
        if (!fixup)
        {
            return false;
        }
        for (const auto& a : fixup->m_AsyncFns)
        {
            const auto k_Found = program.m_Structures->find(a.m_Op.m_EnvName);
            Structure* op = k_Found == program.m_Structures->end() ? nullptr : k_Found->second;
            if (!op || op->m_AsyncFn != a.m_Fn || op->m_InstanceOf || op->m_ModuleName != a.m_Op.m_ModuleName)
            {
                return false;
            }
            Function* fnPtr = a.m_Fn;
            fnPtr->m_AsyncOp = op;
            undoSteps.emplace_back(
                [fnPtr]()
                {
                    fnPtr->m_AsyncOp = nullptr;
                });
        }
    }

    // Nominal layouts & depths for hydrated structures / enumerations.
    for (const auto& [k_K, k_Lay] : pt.m_NominalLayouts)
    {
        if (k_K.empty() || k_Lay.m_Align == 0)
        {
            return false;
        }
        if (program.m_Structures->contains(k_K) || program.m_Enumerations->contains(k_K))
        {
            saveMapWrite(*program.m_NominalLayouts, k_K, k_Lay);
        }
    }
    for (const auto& [k_K, k_D] : pt.m_NominalDepths)
    {
        if (k_K.empty())
        {
            return false;
        }
        if (program.m_Structures->contains(k_K) || program.m_Enumerations->contains(k_K))
        {
            saveMapWrite(*program.m_NominalDepths, k_K, static_cast<size_t>(k_D));
        }
    }
    return true;
}

} // namespace Agni::SnapshotInternal

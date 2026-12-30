#include "cache/snapshot/HydrateInternal.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Arena.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni::SnapshotInternal
{

auto HydrateConformanceAndChecks(HydrateContext& ctx, const ProgramTablesBlob& pt) -> bool
{
    Program& program = ctx.m_Program;
    const auto& liveByMod = ctx.m_LiveByMod;
    auto& undoSteps = ctx.m_UndoSteps;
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
    const auto k_ResolveConst = [&](const SnapConstRef& ref)
    {
        return ctx.ResolveConst(ref);
    };
    // Conformances
    for (const auto& entry : pt.m_Conformances)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        const auto k_Iface = k_ResolveIface(ar.ReadIfaceRef()).second;
        const std::string k_Target = br.ReadString();
        const size_t k_HeadCount = br.Count(k_MaxVecItems, 2);
        if (br.m_Failed || !k_Iface)
        {
            return false;
        }
        Program::ConformanceHeads heads;
        for (size_t h = 0; h < k_HeadCount; ++h)
        {
            const auto k_Specialization = br.ReadString();
            const size_t k_Pn = br.Count(k_MaxVecItems, 1);
            if (br.m_Failed || !k_Pn || heads.contains(k_Specialization))
            {
                return false;
            }
            auto& conditions = heads[k_Specialization];
            conditions.resize(k_Pn);
            for (auto& bounds : conditions)
            {
                const size_t k_Bn = br.Count(k_MaxVecItems, 2);
                if (br.m_Failed)
                {
                    return false;
                }
                bounds.resize(k_Bn);
                for (auto& [bound, arguments] : bounds)
                {
                    bound = k_ResolveIface(ar.ReadIfaceRef()).second;
                    const size_t k_N = br.Count(k_MaxVecItems, 4);
                    if (br.m_Failed || !bound || k_N > bound->m_Generics.size())
                    {
                        return false;
                    }
                    arguments.resize(k_N);
                    for (auto& argument : arguments)
                    {
                        ar.ReadType(argument, false);
                        if (br.m_Failed)
                        {
                            return false;
                        }
                    }
                }
            }
        }
        if (br.Remaining() != 0)
        {
            return false;
        }
        if (program.m_Conformances.emplace(k_Iface, k_Target).second)
        {
            undoSteps.emplace_back(
                [&program, k_Iface, t = k_Target]()
                {
                    program.m_Conformances.erase({k_Iface, t});
                });
        }
        if (!heads.empty())
        {
            auto ckey = std::pair{k_Iface, k_Target};
            const auto k_Cit = program.m_ConformanceConditions.find(ckey);
            if (k_Cit == program.m_ConformanceConditions.end())
            {
                undoSteps.emplace_back(
                    [&program, ckey]()
                    {
                        program.m_ConformanceConditions.erase(ckey);
                    });
            }
            else
            {
                auto prevHeads = std::make_shared<Program::ConformanceHeads>(k_Cit->second);
                undoSteps.emplace_back(
                    [&program, ckey, prevHeads = std::move(prevHeads)]() mutable
                    {
                        program.m_ConformanceConditions[ckey] = std::move(*prevHeads);
                    });
            }
            program.m_ConformanceConditions[ckey].merge(heads);
            if (!heads.empty())
            {
                return false;
            }
        }
    }
    for (const auto& entry : pt.m_AssociatedTypes)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        const auto k_Iface = k_ResolveIface(ar.ReadIfaceRef()).second;
        const std::string k_Target = br.ReadString();
        const size_t k_N = br.Count(k_MaxVecItems, 4);
        if (br.m_Failed || !k_Iface)
        {
            return false;
        }
        auto akey = std::pair{k_Iface, k_Target};
        const auto k_Ait = program.m_AssociatedTypes.find(akey);
        if (k_Ait == program.m_AssociatedTypes.end())
        {
            undoSteps.emplace_back(
                [&program, akey]()
                {
                    program.m_AssociatedTypes.erase(akey);
                });
        }
        else
        {
            auto prevMp = std::make_shared<std::decay_t<decltype(k_Ait->second)>>(k_Ait->second);
            undoSteps.emplace_back(
                [&program, akey, prevMp = std::move(prevMp)]() mutable
                {
                    program.m_AssociatedTypes[akey] = std::move(*prevMp);
                });
        }
        auto& mp = program.m_AssociatedTypes[akey];
        for (size_t i = 0; i < k_N; ++i)
        {
            std::string aname = br.ReadString();
            Type t;
            ar.ReadType(t, false);
            if (br.m_Failed)
            {
                return false;
            }
            mp.emplace(std::move(aname), std::move(t));
        }
    }
    for (const auto& entry : pt.m_AssociatedConsts)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        const auto k_Iface = k_ResolveIface(ar.ReadIfaceRef()).second;
        const std::string k_Target = br.ReadString();
        const size_t k_N = br.Count(k_MaxVecItems, 2);
        if (br.m_Failed || !k_Iface)
        {
            return false;
        }
        auto ackey = std::pair{k_Iface, k_Target};
        const auto k_Acit = program.m_AssociatedConsts.find(ackey);
        if (k_Acit == program.m_AssociatedConsts.end())
        {
            undoSteps.emplace_back(
                [&program, ackey]()
                {
                    program.m_AssociatedConsts.erase(ackey);
                });
        }
        else
        {
            auto prevMp = std::make_shared<std::decay_t<decltype(k_Acit->second)>>(k_Acit->second);
            undoSteps.emplace_back(
                [&program, ackey, prevMp = std::move(prevMp)]() mutable
                {
                    program.m_AssociatedConsts[ackey] = std::move(*prevMp);
                });
        }
        auto& mp = program.m_AssociatedConsts[ackey];
        for (size_t i = 0; i < k_N; ++i)
        {
            std::string cname = br.ReadString();
            const Constant* c = k_ResolveConst(ar.ReadConstRef());
            if (br.m_Failed || !c)
            {
                return false;
            }
            mp.emplace(std::move(cname), c);
        }
    }
    for (const auto& entry : pt.m_ConformanceMethods)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        const auto k_Iface = k_ResolveIface(ar.ReadIfaceRef()).second;
        const std::string k_Target = br.ReadString();
        const std::string k_ArgsText = br.ReadString();
        const std::string k_Req = br.ReadString();
        Function* fn = k_ResolveFn(ar.ReadFnRef());
        Unit* home = k_ResolveUnit(ar.ReadUnitRef());
        if (br.m_Failed || !k_Iface || !fn || !home)
        {
            return false;
        }
        auto mkey = std::tuple{k_Iface, k_Target, k_ArgsText, k_Req};
        if (program.m_ConformanceMethods.emplace(mkey, std::pair{fn, &home->m_Module}).second)
        {
            undoSteps.emplace_back(
                [&program, mkey = std::move(mkey)]()
                {
                    program.m_ConformanceMethods.erase(mkey);
                });
        }
    }
    for (const auto& entry : pt.m_ConformanceHomes)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        const auto k_Iface = k_ResolveIface(ar.ReadIfaceRef()).second;
        const std::string k_Target = br.ReadString();
        const std::string k_ArgsText = br.ReadString();
        Unit* home = k_ResolveUnit(ar.ReadUnitRef());
        if (br.m_Failed || !k_Iface || !home)
        {
            return false;
        }
        auto hkey = std::tuple{k_Iface, k_Target, k_ArgsText};
        if (program.m_ConformanceHomes.emplace(hkey, &home->m_Module).second)
        {
            undoSteps.emplace_back(
                [&program, hkey = std::move(hkey)]()
                {
                    program.m_ConformanceHomes.erase(hkey);
                });
        }
    }
    // Union-merged `Structure::interface_methods` (covers both module-owned
    // structures and instantiated structures; cross-module impls like `std.path`
    // -> `StringView impl PathLike` hydrate cleanly whenever both the struct and
    // home module are live).
    for (const auto& entry : pt.m_StructInterfaceMethods)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        const std::string k_StructName = br.ReadString();
        std::string methodName = br.ReadString();
        Function* fn = k_ResolveFn(ar.ReadFnRef());
        Unit* home = k_ResolveUnit(ar.ReadUnitRef());
        if (br.m_Failed || !fn || !home)
        {
            return false;
        }
        const auto k_Sit = program.m_Structures->find(k_StructName);
        if (k_Sit == program.m_Structures->end() || !k_Sit->second)
        {
            return false;
        }
        auto& st = *k_Sit->second;
        const bool k_HadMap = (st.m_InterfaceMethods != nullptr);
        if (!k_HadMap)
        {
            st.m_InterfaceMethods = std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
        }
        const auto k_Mit = st.m_InterfaceMethods->find(methodName);
        if (k_Mit == st.m_InterfaceMethods->end())
        {
            undoSteps.emplace_back(
                [stPtr = &st, k_HadMap, methodName]()
                {
                    if (!k_HadMap)
                    {
                        stPtr->m_InterfaceMethods.reset();
                    }
                    else if (stPtr->m_InterfaceMethods)
                    {
                        stPtr->m_InterfaceMethods->erase(methodName);
                    }
                });
            st.m_InterfaceMethods->emplace(std::move(methodName), std::pair{fn, &home->m_Module});
        }
        else
        {
            auto prevPair = k_Mit->second;
            undoSteps.emplace_back(
                [stPtr = &st, methodName, prevPair]()
                {
                    if (stPtr->m_InterfaceMethods)
                    {
                        (*stPtr->m_InterfaceMethods)[methodName] = prevPair;
                    }
                });
            k_Mit->second = {fn, &home->m_Module};
        }
    }

    // Non-root body checks (`const for`, generic call edges, deferred
    // `static_assert`).
    auto checks = program.m_NonRootBodyChecks ? program.m_NonRootBodyChecks : std::make_shared<ProgramBodyChecks>();
    for (const auto& entry : pt.m_ConstForReqs)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        ProgramConstForReq req;
        req.m_Fn = k_ResolveFn(ar.ReadFnRef());
        ar.ReadType(req.m_Target, false);
        ar.ReadGenericParam(req.m_Bound);
        req.m_LoopSpan = br.ReadSpan();
        req.m_SiteModule = br.ReadString();
        req.m_IsEnum = br.ReadBool();
        if (br.m_Failed || !req.m_Fn)
        {
            return false;
        }
        checks->m_ConstForReqs.push_back(std::move(req));
    }
    for (const auto& entry : pt.m_GenericEdges)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        ProgramGenericCallEdge edge;
        edge.m_Caller = k_ResolveFn(ar.ReadFnRef());
        edge.m_Callee = k_ResolveFn(ar.ReadFnRef());
        const size_t k_N = br.Count(k_MaxVecItems, 3);
        if (br.m_Failed || !edge.m_Caller || !edge.m_Callee)
        {
            return false;
        }
        edge.m_Args.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ar.ReadType(edge.m_Args[i], false);
        }
        if (br.m_Failed)
        {
            return false;
        }
        checks->m_GenericEdges.push_back(std::move(edge));
    }
    for (const auto& entry : pt.m_StaticAssertReqs)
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
        AstReader ar{br, nullptr, &liveByMod, &program};
        ProgramStaticAssertReq req;
        req.m_Fn = k_ResolveFn(ar.ReadFnRef());
        auto cond = ar.ReadOptExpr();
        req.m_Message = br.ReadString();
        req.m_SiteModule = br.ReadString();
        if (br.m_Failed || !req.m_Fn || !cond)
        {
            return false;
        }
        req.m_OwnedCondition = ToSharedExpr(std::move(cond));
        req.m_Condition = req.m_OwnedCondition.get();
        checks->m_StaticAssertReqs.push_back(std::move(req));
    }
    program.m_NonRootBodyChecks = std::move(checks);
    return true;
}

auto CheckHydrationCompleteness(HydrateContext& ctx) -> bool
{
    Program& program = ctx.m_Program;
    const auto k_IsTargetUnit = [&](size_t idx, const Unit& u)
    {
        return ctx.IsTargetUnit(idx, u);
    };
    const auto k_HasConf = [&](const Interface* iface, const std::string& tgt) -> bool
    {
        if (program.m_Conformances.contains({iface, tgt}))
        {
            return true;
        }
        if (const auto k_Pipe = tgt.find('|'); k_Pipe != std::string::npos)
        {
            return program.m_Conformances.contains({iface, tgt.substr(0, k_Pipe)});
        }
        return false;
    };
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto& u = *program.m_Units[i];
        if (!u.m_SnapshotHydrated || !k_IsTargetUnit(i, u))
        {
            continue;
        }
        for (const auto& st : u.m_Module.m_Structures)
        {
            if (!st.m_Poisoned && st.m_Generics.empty() && !st.m_Type.m_Name.Empty())
            {
                const std::string& nm = st.m_Type.m_Name.Str();
                if (!program.m_NominalLayouts->contains(nm) || !program.m_NominalDepths->contains(nm))
                {
                    {
                        ctx.m_AbortWhy = ("missing_struct_layout_or_depth:" + nm);
                        return false;
                    }
                }
            }
        }
        for (const auto& en : u.m_Module.m_Enumerations)
        {
            if (!en.m_Poisoned && en.m_Generics.empty() && !en.m_Type.m_Name.Empty())
            {
                const std::string& nm = en.m_Type.m_Name.Str();
                if (!program.m_NominalLayouts->contains(nm) || !program.m_NominalDepths->contains(nm))
                {
                    {
                        ctx.m_AbortWhy = ("missing_enum_layout_or_depth:" + nm);
                        return false;
                    }
                }
            }
        }
        for (const auto& fn : u.m_Module.m_Functions)
        {
            if (fn.m_AsyncFunction && !fn.m_Poisoned)
            {
                if (!fn.m_AsyncOp || !fn.m_AsyncPoll)
                {
                    {
                        ctx.m_AbortWhy = "missing_async_wiring";
                        return false;
                    }
                }
            }
        }
    }
    for (const auto& [k_Key, k_Unused] : program.m_AssociatedTypes)
    {
        if (!k_HasConf(k_Key.first, k_Key.second))
        {
            {
                ctx.m_AbortWhy = ("missing_conf_for_assoc_type:" + k_Key.second);
                return false;
            }
        }
    }
    for (const auto& [k_Key, k_Unused] : program.m_AssociatedConsts)
    {
        if (!k_HasConf(k_Key.first, k_Key.second))
        {
            {
                ctx.m_AbortWhy = ("missing_conf_for_assoc_const:" + k_Key.second);
                return false;
            }
        }
    }
    for (const auto& [k_Key, k_Unused] : program.m_ConformanceConditions)
    {
        if (!k_HasConf(k_Key.first, k_Key.second))
        {
            {
                ctx.m_AbortWhy = ("missing_conf_for_cond:" + k_Key.second);
                return false;
            }
        }
    }
    for (const auto& [k_Key, k_Unused] : program.m_ConformanceHomes)
    {
        const auto& [k_Iface, k_Tgt, k_ArgsText] = k_Key;
        bool found = k_HasConf(k_Iface, k_Tgt);
        if (!found && !k_ArgsText.empty())
        {
            std::string fullTgt;
            fullTgt.reserve(k_Tgt.size() + 1 + k_ArgsText.size());
            fullTgt.append(k_Tgt);
            fullTgt.push_back('|');
            fullTgt.append(k_ArgsText);
            found = k_HasConf(k_Iface, fullTgt);
        }
        if (!found)
        {
            std::string msg = "missing_conf_for_home:";
            msg.append(k_Tgt);
            msg.push_back('|');
            msg.append(k_ArgsText);
            {
                ctx.m_AbortWhy = msg;
                return false;
            }
        }
    }
    return true;
}

} // namespace Agni::SnapshotInternal

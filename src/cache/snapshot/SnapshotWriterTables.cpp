#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"

namespace Agni::SnapshotInternal
{

auto WriteProgramConformanceTables(const Program& program, const PtrLookup& ptrs,
                                   const std::vector<size_t>& validUnitIndices, const PureStdSelection& selection,
                                   const std::unordered_set<std::string>& ownedNominals,
                                   const std::unordered_set<const Structure*>& writtenEnvs,
                                   const std::unordered_set<std::string>& stdAsyncOps, bool isPkgMode,
                                   bool strictStdAudit, ProgramTablesBlob& pt) -> bool
{
    const auto& pureNominals = selection.m_PureNominals;
    const auto& instanceDeps = selection.m_InstanceDeps;

    const auto k_TouchesOwned = [&](const std::set<std::string>& deps) -> bool
    {
        if (!isPkgMode)
        {
            return true;
        }
        for (const auto& d : deps)
        {
            if (ptrs.m_StdModules.contains(d))
            {
                return true;
            }
        }
        return false;
    };

    // `<op>|<Iface>` / `<op>|<Iface>.<Assoc>` written below, for the STRICT audit
    // (review S2).
    std::unordered_set<std::string> opTablesWritten;

    // Track which (iface, target[, args_text]) conformances are owned by
    // `shipped_std` via `conformance_homes`, mapping to their defining home
    // module(s) so cross-module stdlib conformances NEVER leak when their home
    // module is not imported!
    std::map<std::tuple<const Interface*, std::string, std::string>, std::string> stdHomesExact;
    std::map<std::pair<const Interface*, std::string>, std::set<std::string>> stdHomesPair;
    for (const auto& [k_Key, k_Home] : program.m_ConformanceHomes)
    {
        const auto& [k_Iface, k_Target, k_ArgsText] = k_Key;
        const auto k_Iit = ptrs.m_IfaceToRef.find(k_Iface);
        const auto k_Mit = ptrs.m_ModToName.find(k_Home);
        if (k_Iit == ptrs.m_IfaceToRef.end() || k_Mit == ptrs.m_ModToName.end())
        {
            continue;
        }
        std::set<std::string> deps{k_Iit->second.m_ModuleName, k_Mit->second};
        if (!CollectTargetKeyStdModules(k_Target, ptrs, pureNominals, instanceDeps, deps) ||
            !CollectArgsTextStdModules(k_ArgsText, ptrs, pureNominals, instanceDeps, deps))
        {
            continue;
        }
        stdHomesExact.emplace(std::tuple{k_Iface, k_Target, k_ArgsText}, k_Mit->second);
        stdHomesPair[{k_Iface, k_Target}].insert(k_Mit->second);
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteIfaceRef(k_Iface);
        bw.WriteString(k_Target);
        bw.WriteString(k_ArgsText);
        aw.WriteModRef(k_Home);
        if (!aw.m_Ok || bw.m_Failed)
        {
            continue;
        }
        if (k_TouchesOwned(deps))
        {
            std::string k = k_Iit->second.m_ModuleName;
            k.push_back('#');
            k += std::to_string(k_Iit->second.m_IfaceIdx);
            k.push_back('|');
            k += k_Target;
            k.push_back('|');
            k += k_ArgsText;
            pt.m_ConformanceHomes.push_back({std::move(k), ToSortedVec(deps), bw.FinishWithStrings()});
        }
    }

    const auto k_SplitTargetArgs = [](const std::string& fullTarget, std::string& baseTarget,
                                      std::string& argsText) -> bool
    {
        if (const auto k_Pipe = fullTarget.find('|'); k_Pipe != std::string::npos)
        {
            baseTarget = fullTarget.substr(0, k_Pipe);
            argsText = fullTarget.substr(k_Pipe + 1);
            return true;
        }
        baseTarget = fullTarget;
        argsText.clear();
        return false;
    };
    const auto k_LookupConformanceHomes = [&](const Interface* iface, const std::string& baseTarget,
                                              const std::string& argsText, bool hasArgs,
                                              bool allowDirectNominal) -> std::vector<std::string>
    {
        std::vector<std::string> homes;
        if (hasArgs)
        {
            if (const auto k_It = stdHomesExact.find({iface, baseTarget, argsText}); k_It != stdHomesExact.end())
            {
                homes.push_back(k_It->second);
                return homes;
            }
        }
        if (const auto k_Pit = stdHomesPair.find({iface, baseTarget});
            k_Pit != stdHomesPair.end() && !k_Pit->second.empty())
        {
            homes.assign(k_Pit->second.begin(), k_Pit->second.end());
            return homes;
        }
        if (allowDirectNominal && (ptrs.m_NominalToMod.contains(baseTarget) || pureNominals.contains(baseTarget)))
        {
            homes.emplace_back(); // empty = owned directly by the nominal's own
                                  // module
        }
        return homes;
    };

    for (const auto& [k_Iface, k_Target] : program.m_Conformances)
    {
        const auto k_Iit = ptrs.m_IfaceToRef.find(k_Iface);
        if (k_Iit == ptrs.m_IfaceToRef.end())
        {
            continue;
        }
        std::string baseTarget;
        std::string argsText;
        const bool k_HasArgs = k_SplitTargetArgs(k_Target, baseTarget, argsText);
        const auto k_Homes = k_LookupConformanceHomes(k_Iface, baseTarget, argsText, k_HasArgs, true);
        if (k_Homes.empty())
        {
            continue;
        }
        std::set<std::string> baseDeps{k_Iit->second.m_ModuleName};
        if (!CollectTargetKeyStdModules(baseTarget, ptrs, pureNominals, instanceDeps, baseDeps) ||
            !CollectArgsTextStdModules(argsText, ptrs, pureNominals, instanceDeps, baseDeps))
        {
            continue;
        }
        for (const auto& homeMod : k_Homes)
        {
            std::set<std::string> deps = baseDeps;
            if (!homeMod.empty())
            {
                deps.insert(homeMod);
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.WriteIfaceRef(k_Iface);
            bw.WriteString(k_Target);
            // Keep a conformance and its head in one entry. A partial hydration
            // must never restore a conditional implementation without its bounds.
            const auto k_Heads = program.m_ConformanceConditions.find({k_Iface, k_Target});
            std::vector<const Program::ConformanceHeads::value_type*> localHeads;
            if (k_Heads != program.m_ConformanceConditions.end())
            {
                for (const auto& head : k_Heads->second)
                {
                    const auto k_Owner = stdHomesExact.find({k_Iface, k_Target, head.first});
                    if (k_Owner == stdHomesExact.end())
                    {
                        // Coherence permits a user module to add a specialization
                        // for its own operand even when target and interface ship.
                        const auto k_Registered = program.m_ConformanceHomes.find({k_Iface, k_Target, head.first});
                        if (k_Registered != program.m_ConformanceHomes.end() &&
                            std::ranges::any_of(program.m_Units,
                                                [&](const auto& unit)
                                                {
                                                    return !ptrs.m_StdModules.contains(unit->m_Module.m_Name) &&
                                                           &unit->m_Module == k_Registered->second;
                                                }))
                        {
                            continue;
                        }
                        if (const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
                            k_Trace && *k_Trace == "1")
                        {
                            std::fprintf(stderr, "[pkg-snap] drop conf head missing owner: %s|%s\n", k_Target.c_str(),
                                         head.first.c_str());
                        }
                        return false;
                    }
                    if (k_Owner->second == homeMod)
                    {
                        localHeads.push_back(&head);
                    }
                }
                if (homeMod.empty() && localHeads.empty())
                {
                    // A direct nominal fallback must not invent an unconditional
                    // implementation when the only head belongs to the user.
                    continue;
                }
            }
            bw.WriteVarUint(localHeads.size());
            for (const auto* head : localHeads)
            {
                bw.WriteString(head->first);
                bw.WriteVarUint(head->second.size());
                for (const auto& bounds : head->second)
                {
                    bw.WriteVarUint(bounds.size());
                    for (const auto& [k_Bound, k_Arguments] : bounds)
                    {
                        aw.WriteIfaceRef(k_Bound);
                        bw.WriteVarUint(k_Arguments.size());
                        for (const auto& argument : k_Arguments)
                        {
                            if (!CollectTypeStdModules(argument, program, ptrs, pureNominals, instanceDeps, deps))
                            {
                                if (const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
                                    k_Trace && *k_Trace == "1")
                                {
                                    std::fprintf(stderr, "[pkg-snap] drop conf arg collect: %s\n", k_Target.c_str());
                                }
                                return false;
                            }
                            aw.WriteType(argument);
                        }
                    }
                }
            }
            if (!aw.m_Ok || bw.m_Failed)
            {
                if (const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
                    k_Trace && *k_Trace == "1")
                {
                    std::fprintf(stderr, "[pkg-snap] drop conf aw: %s\n", k_Target.c_str());
                }
                return false;
            }
            std::string k =
                k_Iit->second.m_ModuleName + "#" + std::to_string(k_Iit->second.m_IfaceIdx) + "|" + k_Target;
            if (!homeMod.empty())
            {
                k += "|@" + homeMod;
            }
            if (k_TouchesOwned(deps))
            {
                pt.m_Conformances.push_back({k, ToSortedVec(deps), bw.FinishWithStrings()});
            }
            if (!k_HasArgs && stdAsyncOps.contains(baseTarget))
            {
                opTablesWritten.insert(baseTarget + "|" + k_Iface->m_Name);
            }
        }
    }

    for (const auto& [k_Key, k_Mp] : program.m_AssociatedTypes)
    {
        const auto& [k_Iface, k_Target] = k_Key;
        const auto k_Iit = ptrs.m_IfaceToRef.find(k_Iface);
        if (k_Iit == ptrs.m_IfaceToRef.end())
        {
            continue;
        }
        std::string baseTarget;
        std::string argsText;
        const bool k_HasArgs = k_SplitTargetArgs(k_Target, baseTarget, argsText);
        auto homes = k_LookupConformanceHomes(k_Iface, baseTarget, argsText, k_HasArgs, false);
        if (homes.empty() && !k_HasArgs && stdAsyncOps.contains(baseTarget))
        {
            // G5.0: an async fn's operation type gets its `Operation.Output` /
            // `Iterator.Item` from the checker (no conformance statement, so no
            // home): owned by the op itself.
            homes.emplace_back();
        }
        if (homes.empty())
        {
            continue;
        }
        std::set<std::string> baseDeps{k_Iit->second.m_ModuleName};
        if (!CollectTargetKeyStdModules(baseTarget, ptrs, pureNominals, instanceDeps, baseDeps) ||
            !CollectArgsTextStdModules(argsText, ptrs, pureNominals, instanceDeps, baseDeps) ||
            !k_TouchesOwned(baseDeps))
        {
            continue;
        }
        bool ok = true;
        for (const auto& [k_Unused, k_T] : k_Mp)
        {
            if (!CollectTypeStdModules(k_T, program, ptrs, pureNominals, instanceDeps, baseDeps))
            {
                ok = false;
                break;
            }
        }
        if (!ok)
        {
            continue;
        }
        for (const auto& homeMod : homes)
        {
            std::set<std::string> deps = baseDeps;
            if (!homeMod.empty())
            {
                deps.insert(homeMod);
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.WriteIfaceRef(k_Iface);
            bw.WriteString(k_Target);
            bw.WriteVarUint(k_Mp.size());
            for (const auto& [k_Aname, k_T] : k_Mp)
            {
                bw.WriteString(k_Aname);
                aw.WriteType(k_T);
            }
            if (!aw.m_Ok || bw.m_Failed)
            {
                continue;
            }
            std::string k =
                k_Iit->second.m_ModuleName + "#" + std::to_string(k_Iit->second.m_IfaceIdx) + "|" + k_Target;
            if (!homeMod.empty())
            {
                k += "|@" + homeMod;
            }
            pt.m_AssociatedTypes.push_back({k, ToSortedVec(deps), bw.FinishWithStrings()});
            if (!k_HasArgs && stdAsyncOps.contains(baseTarget))
            {
                for (const auto& [k_Aname, k_Unused] : k_Mp)
                {
                    std::string tableKey = baseTarget;
                    tableKey += '|';
                    tableKey += k_Iface->m_Name;
                    tableKey += '.';
                    tableKey += k_Aname;
                    opTablesWritten.insert(std::move(tableKey));
                }
            }
        }
    }
    // G5.0 review S2: a std operation type without its conformance or associated
    // type is a warm-build type error waiting to happen; the STRICT audit names
    // every gap.
    if (strictStdAudit)
    {
        std::vector<std::string> gaps;
        for (const Structure* s : selection.m_KeepClosures)
        {
            if (!s->m_AsyncFn || !writtenEnvs.contains(s))
            {
                continue;
            }
            const std::string k_Name = s->m_Type.m_Name.Str();
            const std::string k_ConformanceKey = k_Name + "|Operation";
            const std::string k_AssocKey = k_ConformanceKey + ".Output";
            if (!opTablesWritten.contains(k_ConformanceKey))
            {
                gaps.push_back(k_Name + " (conformance Operation)");
            }
            if (!opTablesWritten.contains(k_AssocKey))
            {
                gaps.push_back(k_Name + " (associated type Operation.Output)");
            }
        }
        if (!gaps.empty())
        {
            std::sort(gaps.begin(), gaps.end());
            std::string names;
            for (const auto& n : gaps)
            {
                names += (names.empty() ? "" : ", ") + n;
            }
            std::fprintf(stderr,
                         "internal: std.agnimod drops %zu std async operation table "
                         "entr(ies): %s\n",
                         gaps.size(), names.c_str());
            std::fflush(stderr);
            std::_Exit(70);
        }
    }

    for (const auto& [k_Key, k_Mp] : program.m_AssociatedConsts)
    {
        const auto& [k_Iface, k_Target] = k_Key;
        const auto k_Iit = ptrs.m_IfaceToRef.find(k_Iface);
        if (k_Iit == ptrs.m_IfaceToRef.end())
        {
            continue;
        }
        std::string baseTarget;
        std::string argsText;
        const bool k_HasArgs = k_SplitTargetArgs(k_Target, baseTarget, argsText);
        const auto k_Homes = k_LookupConformanceHomes(k_Iface, baseTarget, argsText, k_HasArgs, false);
        if (k_Homes.empty())
        {
            continue;
        }
        std::set<std::string> baseDeps{k_Iit->second.m_ModuleName};
        if (!CollectTargetKeyStdModules(baseTarget, ptrs, pureNominals, instanceDeps, baseDeps) ||
            !CollectArgsTextStdModules(argsText, ptrs, pureNominals, instanceDeps, baseDeps) ||
            !k_TouchesOwned(baseDeps))
        {
            continue;
        }
        bool ok = true;
        for (const auto& [k_Unused, k_C] : k_Mp)
        {
            const auto k_Cit = ptrs.m_ConstToRef.find(k_C);
            if (k_Cit == ptrs.m_ConstToRef.end())
            {
                ok = false;
                break;
            }
            baseDeps.insert(k_Cit->second.m_ModuleName);
        }
        if (!ok)
        {
            continue;
        }
        for (const auto& homeMod : k_Homes)
        {
            std::set<std::string> deps = baseDeps;
            if (!homeMod.empty())
            {
                deps.insert(homeMod);
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.WriteIfaceRef(k_Iface);
            bw.WriteString(k_Target);
            bw.WriteVarUint(k_Mp.size());
            for (const auto& [k_Cname, k_C] : k_Mp)
            {
                bw.WriteString(k_Cname);
                aw.WriteConstRef(k_C);
            }
            if (!aw.m_Ok || bw.m_Failed)
            {
                continue;
            }
            std::string k =
                k_Iit->second.m_ModuleName + "#" + std::to_string(k_Iit->second.m_IfaceIdx) + "|" + k_Target;
            if (!homeMod.empty())
            {
                k += "|@" + homeMod;
            }
            pt.m_AssociatedConsts.push_back({k, ToSortedVec(deps), bw.FinishWithStrings()});
        }
    }

    for (const auto& [k_Key, k_Val] : program.m_ConformanceMethods)
    {
        const auto& [k_Iface, k_Target, k_ArgsText, k_Req] = k_Key;
        const auto& [k_Fn, k_Home] = k_Val;
        const auto k_Iit = ptrs.m_IfaceToRef.find(k_Iface);
        const auto k_Fit = ptrs.m_FnToRef.find(k_Fn);
        const auto k_Mit = ptrs.m_ModToName.find(k_Home);
        if (k_Iit == ptrs.m_IfaceToRef.end() || k_Fit == ptrs.m_FnToRef.end() || k_Mit == ptrs.m_ModToName.end())
        {
            continue;
        }
        std::set<std::string> deps{k_Iit->second.m_ModuleName, k_Fit->second.m_ModuleName, k_Mit->second};
        if (!CollectTargetKeyStdModules(k_Target, ptrs, pureNominals, instanceDeps, deps) ||
            !CollectArgsTextStdModules(k_ArgsText, ptrs, pureNominals, instanceDeps, deps) || !k_TouchesOwned(deps))
        {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteIfaceRef(k_Iface);
        bw.WriteString(k_Target);
        bw.WriteString(k_ArgsText);
        bw.WriteString(k_Req);
        aw.WriteFnRef(k_Fn);
        aw.WriteModRef(k_Home);
        if (!aw.m_Ok || bw.m_Failed)
        {
            continue;
        }
        std::string k = k_Iit->second.m_ModuleName;
        k.push_back('#');
        k += std::to_string(k_Iit->second.m_IfaceIdx);
        k.push_back('|');
        k += k_Target;
        k.push_back('|');
        k += k_ArgsText;
        k.push_back('|');
        k += k_Req;
        pt.m_ConformanceMethods.push_back({std::move(k), ToSortedVec(deps), bw.FinishWithStrings()});
    }

    // Union-merged `Structure::interface_methods` for all module-owned stdlib
    // structures and pure-stdlib instantiated structures/tuples/closures.
    const auto k_EmitStructIfaceMethods = [&](const Structure& st, const std::set<std::string>& structDeps)
    {
        if (!st.m_InterfaceMethods || st.m_Type.m_Name.Empty())
        {
            return;
        }
        const std::string k_StructName = st.m_Type.m_Name.Str();
        for (const auto& [k_Mname, k_Pair] : *st.m_InterfaceMethods)
        {
            const auto k_Fit = k_Pair.first ? ptrs.m_FnToRef.find(k_Pair.first) : ptrs.m_FnToRef.end();
            const auto k_Mit = k_Pair.second ? ptrs.m_ModToName.find(k_Pair.second) : ptrs.m_ModToName.end();
            if (k_Fit == ptrs.m_FnToRef.end() || k_Mit == ptrs.m_ModToName.end())
            {
                continue;
            }
            std::set<std::string> deps = structDeps;
            deps.insert(k_Fit->second.m_ModuleName);
            deps.insert(k_Mit->second);
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            bw.WriteString(k_StructName);
            bw.WriteString(k_Mname);
            aw.WriteFnRef(k_Pair.first);
            aw.WriteModRef(k_Pair.second);
            if (!aw.m_Ok || bw.m_Failed)
            {
                continue;
            }
            std::string k = k_StructName;
            k.push_back('|');
            k += k_Mname;
            k.push_back('|');
            k += k_Mit->second;
            pt.m_StructInterfaceMethods.push_back({std::move(k), ToSortedVec(deps), bw.FinishWithStrings()});
        }
    };
    for (const size_t k_Idx : validUnitIndices)
    {
        const auto& u = *program.m_Units[k_Idx];
        const std::set<std::string> k_UDeps{u.m_Module.m_Name};
        for (const auto& st : u.m_Module.m_Structures)
        {
            k_EmitStructIfaceMethods(st, k_UDeps);
        }
    }
    for (const Structure* s : selection.m_KeepStructInsts)
    {
        const auto& deps = instanceDeps.at(s->m_Type.m_Name.Str());
        if (!isPkgMode || (ownedNominals.contains(s->m_Type.m_Name.Str()) && k_TouchesOwned(deps)))
        {
            k_EmitStructIfaceMethods(*s, deps);
        }
    }
    for (const Structure* s : selection.m_KeepTuples)
    {
        const auto& deps = instanceDeps.at(s->m_Type.m_Name.Str());
        if (!isPkgMode || (ownedNominals.contains(s->m_Type.m_Name.Str()) && k_TouchesOwned(deps)))
        {
            k_EmitStructIfaceMethods(*s, deps);
        }
    }
    for (const Structure* s : selection.m_KeepClosures)
    {
        const auto& deps = instanceDeps.at(s->m_Type.m_Name.Str());
        if (!isPkgMode || (ownedNominals.contains(s->m_Type.m_Name.Str()) && k_TouchesOwned(deps)))
        {
            k_EmitStructIfaceMethods(*s, deps);
        }
    }

    if (program.m_NonRootBodyChecks)
    {
        const auto& checks = *program.m_NonRootBodyChecks;
        for (size_t idx = 0; idx < checks.m_ConstForReqs.size(); ++idx)
        {
            const auto& req = checks.m_ConstForReqs[idx];
            const auto k_Fit = ptrs.m_FnToRef.find(req.m_Fn);
            if (k_Fit == ptrs.m_FnToRef.end() || !ptrs.m_StdModules.contains(req.m_SiteModule))
            {
                continue;
            }
            std::set<std::string> deps{k_Fit->second.m_ModuleName, req.m_SiteModule};
            if (!CollectTypeStdModules(req.m_Target, program, ptrs, pureNominals, instanceDeps, deps))
            {
                continue;
            }
            for (const auto& [k_Unused, k_Bi] : req.m_Bound.m_Interfaces)
            {
                if (const auto k_Bit = ptrs.m_IfaceToRef.find(k_Bi); k_Bit != ptrs.m_IfaceToRef.end())
                {
                    deps.insert(k_Bit->second.m_ModuleName);
                }
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.WriteFnRef(req.m_Fn);
            aw.WriteType(req.m_Target);
            aw.WriteGenericParam(req.m_Bound);
            bw.WriteSpan(req.m_LoopSpan);
            bw.WriteString(req.m_SiteModule);
            bw.WriteBool(req.m_IsEnum);
            if (!aw.m_Ok || bw.m_Failed)
            {
                continue;
            }
            const std::string k_K = k_Fit->second.m_ModuleName + ":" + std::to_string(k_Fit->second.m_Kind) + ":" +
                                    std::to_string(k_Fit->second.m_FnIdx) + ":" +
                                    std::to_string(req.m_LoopSpan.m_Start) + ":" + req.m_Bound.m_Name;
            pt.m_ConstForReqs.push_back({k_K, ToSortedVec(deps), bw.FinishWithStrings()});
        }
        for (size_t idx = 0; idx < checks.m_GenericEdges.size(); ++idx)
        {
            const auto& edge = checks.m_GenericEdges[idx];
            const auto k_CallerIt = ptrs.m_FnToRef.find(edge.m_Caller);
            const auto k_CalleeIt = ptrs.m_FnToRef.find(edge.m_Callee);
            if (k_CallerIt == ptrs.m_FnToRef.end() || k_CalleeIt == ptrs.m_FnToRef.end())
            {
                continue;
            }
            std::set<std::string> deps{k_CallerIt->second.m_ModuleName, k_CalleeIt->second.m_ModuleName};
            bool ok = k_TouchesOwned(deps);
            for (const auto& a : edge.m_Args)
            {
                if (!CollectTypeStdModules(a, program, ptrs, pureNominals, instanceDeps, deps))
                {
                    ok = false;
                    break;
                }
            }
            if (!ok)
            {
                continue;
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.WriteFnRef(edge.m_Caller);
            aw.WriteFnRef(edge.m_Callee);
            bw.WriteVarUint(edge.m_Args.size());
            for (const auto& a : edge.m_Args)
            {
                aw.WriteType(a);
            }
            if (!aw.m_Ok || bw.m_Failed)
            {
                continue;
            }
            const std::string k_Payload = bw.FinishWithStrings();
            Hasher kh;
            kh.Update(k_Payload);
            const std::string k_K = k_CallerIt->second.m_ModuleName + ":" + std::to_string(k_CallerIt->second.m_Kind) +
                                    ":" + std::to_string(k_CallerIt->second.m_FnIdx) + "->" +
                                    k_CalleeIt->second.m_ModuleName + ":" + std::to_string(k_CalleeIt->second.m_Kind) +
                                    ":" + std::to_string(k_CalleeIt->second.m_FnIdx) + ":" + kh.GetHexDigest();
            pt.m_GenericEdges.push_back({k_K, ToSortedVec(deps), k_Payload});
        }
        for (size_t idx = 0; idx < checks.m_StaticAssertReqs.size(); ++idx)
        {
            const auto& req = checks.m_StaticAssertReqs[idx];
            const auto k_Fit = ptrs.m_FnToRef.find(req.m_Fn);
            if (k_Fit == ptrs.m_FnToRef.end() || !req.m_Condition || !ptrs.m_StdModules.contains(req.m_SiteModule))
            {
                continue;
            }
            std::set<std::string> deps{k_Fit->second.m_ModuleName, req.m_SiteModule};
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.WriteFnRef(req.m_Fn);
            aw.WriteOptExpr(req.m_Condition);
            bw.WriteString(req.m_Message);
            bw.WriteString(req.m_SiteModule);
            if (!aw.m_Ok || bw.m_Failed)
            {
                continue;
            }
            const std::string k_K = k_Fit->second.m_ModuleName + ":" + std::to_string(k_Fit->second.m_Kind) + ":" +
                                    std::to_string(k_Fit->second.m_FnIdx) + ":" +
                                    std::to_string(req.m_Condition->m_Span.m_Start) + ":" + req.m_Message;
            pt.m_StaticAssertReqs.push_back({k_K, ToSortedVec(deps), bw.FinishWithStrings()});
        }
    }
    return true;
}

} // namespace Agni::SnapshotInternal

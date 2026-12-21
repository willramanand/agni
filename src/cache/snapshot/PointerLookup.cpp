#include "cache/snapshot/PointerLookup.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cache/snapshot/References.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/PackageSpelling.hpp"

namespace Agni::SnapshotInternal
{

auto NormalizeDisplayDots(std::string_view tv) -> std::string
{
    std::string out;
    out.reserve(tv.size());
    for (size_t i = 0; i < tv.size(); ++i)
    {
        if (tv[i] == ':' && i + 1 < tv.size() && tv[i + 1] == ':')
        {
            out.push_back('.');
            ++i;
        }
        else
        {
            out.push_back(tv[i]);
        }
    }
    return out;
}

auto PtrLookup::BuildFiltered(const Program& program, const std::unordered_set<size_t>& ownedIndices,
                              bool allowExternal) -> PtrLookup
{
    PtrLookup p;
    const auto k_IndexUnit = [&](const Unit& u, bool isOwned)
    {
        const std::string& mname = u.m_Module.m_Name;
        if (isOwned)
        {
            p.m_StdModules.insert(mname);
        }
        else
        {
            p.m_ExternalModules.insert(mname);
        }
        p.m_UnitToMod.emplace(&u, mname);
        p.m_ModToName.emplace(&u.m_Module, mname);
        for (size_t k = 0; k < u.m_Module.m_Interfaces.size(); ++k)
        {
            p.m_IfaceToRef.emplace(&u.m_Module.m_Interfaces[k], SnapIfaceRef{mname, static_cast<uint32_t>(k)});
        }
        for (size_t k = 0; k < u.m_Module.m_Functions.size(); ++k)
        {
            p.m_FnToRef.emplace(&u.m_Module.m_Functions[k], SnapFnRef{mname, 1, static_cast<uint32_t>(k)});
            if (const Function* poll = u.m_Module.m_Functions[k].m_AsyncPoll)
            {
                p.m_FnToRef.emplace(poll, SnapFnRef{mname, 3, static_cast<uint32_t>(k)});
            }
        }
        for (size_t k = 0; k < u.m_Module.m_SynthesizedMethods.size(); ++k)
        {
            if (u.m_Module.m_SynthesizedMethods[k])
            {
                p.m_FnToRef.emplace(u.m_Module.m_SynthesizedMethods[k].get(),
                                    SnapFnRef{mname, 2, static_cast<uint32_t>(k)});
            }
        }
        const auto k_IndexNominalName = [&](const std::string& nm)
        {
            p.m_NominalToMod.emplace(nm, mname);
            if (!u.m_ShippedStd)
            {
                const std::string k_Disp = NormalizeDisplayDots(DisplayName(nm));
                if (k_Disp != nm)
                {
                    p.m_NominalToMod.try_emplace(k_Disp, mname);
                }
            }
        };
        for (size_t k = 0; k < u.m_Module.m_Structures.size(); ++k)
        {
            p.m_StructToRef.emplace(&u.m_Module.m_Structures[k], SnapStructRef{mname, static_cast<uint32_t>(k), {}});
            k_IndexNominalName(u.m_Module.m_Structures[k].m_Type.m_Name.Str());
        }
        for (size_t k = 0; k < u.m_Module.m_Enumerations.size(); ++k)
        {
            p.m_EnumToRef.emplace(&u.m_Module.m_Enumerations[k], SnapEnumRef{mname, static_cast<uint32_t>(k)});
            k_IndexNominalName(u.m_Module.m_Enumerations[k].m_Type.m_Name.Str());
        }
        for (size_t k = 0; k < u.m_Module.m_Constants.size(); ++k)
        {
            p.m_ConstToRef.emplace(&u.m_Module.m_Constants[k], SnapConstRef{mname, static_cast<uint32_t>(k)});
        }
    };

    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (ownedIndices.contains(i))
        {
            k_IndexUnit(*program.m_Units[i], true);
        }
    }
    if (allowExternal)
    {
        // Index imported upstream units reachable from `owned_indices` so
        // cross-package types, interfaces, and symbols resolve cleanly without
        // duplicating upstream units.
        std::vector<size_t> q(ownedIndices.begin(), ownedIndices.end());
        std::unordered_set<size_t> visited = ownedIndices;
        for (size_t qi = 0; qi < q.size(); ++qi)
        {
            const auto& u = *program.m_Units[q[qi]];
            for (const auto& [k_Unused, k_DepIdx] : u.m_Imports)
            {
                if (k_DepIdx < program.m_Units.size() && visited.insert(k_DepIdx).second)
                {
                    q.push_back(k_DepIdx);
                }
            }
            for (const auto& [k_Unused, k_Sym] : u.m_ImportedSymbols)
            {
                if (k_Sym.m_Unit < program.m_Units.size() && visited.insert(k_Sym.m_Unit).second)
                {
                    q.push_back(k_Sym.m_Unit);
                }
            }
        }
        for (const size_t k_Idx : visited)
        {
            if (!ownedIndices.contains(k_Idx))
            {
                k_IndexUnit(*program.m_Units[k_Idx], false);
            }
        }
    }
    for (const auto& env : program.m_ClosureEnvironments)
    {
        const Function* owner = env ? (env->m_Closure ? env->m_Closure : env->m_AsyncFn) : nullptr;
        if (!owner)
        {
            continue;
        }
        if (const auto k_It = p.m_FnToRef.find(owner); k_It != p.m_FnToRef.end())
        {
            p.m_ClosureEnvToMod.emplace(env.get(), k_It->second.m_ModuleName);
        }
    }
    return p;
}

auto PtrLookup::Build(const Program& program) -> PtrLookup
{
    std::unordered_set<size_t> stdIndices;
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i]->m_ShippedStd)
        {
            stdIndices.insert(i);
        }
    }
    return BuildFiltered(program, stdIndices, false);
}

} // namespace Agni::SnapshotInternal

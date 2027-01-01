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
                              bool allowExternal, const std::unordered_set<std::string>* allowedExternalPackages)
    -> PtrLookup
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
        const auto k_FnIdentity = [](const Function& fn) -> std::string
        {
            return fn.m_LinkName.empty() ? fn.m_Name : fn.m_LinkName;
        };
        const auto k_StructIdentity = [](const Structure& st) -> std::string
        {
            return st.m_Type.m_Name.Empty() ? st.m_Name : st.m_Type.m_Name.Str();
        };
        const auto k_EnumIdentity = [](const Enumeration& en) -> std::string
        {
            return en.m_Type.m_Name.Empty() ? en.m_Name : en.m_Type.m_Name.Str();
        };
        const auto k_ConstIdentity = [](const Constant& c) -> std::string
        {
            return c.m_LinkName.empty() ? c.m_Name : c.m_LinkName;
        };
        for (size_t k = 0; k < u.m_Module.m_Interfaces.size(); ++k)
        {
            const auto& iface = u.m_Module.m_Interfaces[k];
            p.m_IfaceToRef.emplace(&iface, SnapIfaceRef{mname, static_cast<uint32_t>(k), iface.m_Name});
        }
        for (size_t k = 0; k < u.m_Module.m_Functions.size(); ++k)
        {
            const std::string k_Id = k_FnIdentity(u.m_Module.m_Functions[k]);
            p.m_FnToRef.emplace(&u.m_Module.m_Functions[k], SnapFnRef{mname, 1, static_cast<uint32_t>(k), k_Id});
            if (const Function* poll = u.m_Module.m_Functions[k].m_AsyncPoll)
            {
                p.m_FnToRef.emplace(poll, SnapFnRef{mname, 3, static_cast<uint32_t>(k), k_Id});
            }
        }
        for (size_t k = 0; k < u.m_Module.m_SynthesizedMethods.size(); ++k)
        {
            if (u.m_Module.m_SynthesizedMethods[k])
            {
                p.m_FnToRef.emplace(
                    u.m_Module.m_SynthesizedMethods[k].get(),
                    SnapFnRef{mname, 2, static_cast<uint32_t>(k), k_FnIdentity(*u.m_Module.m_SynthesizedMethods[k])});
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
            const auto& st = u.m_Module.m_Structures[k];
            p.m_StructToRef.emplace(&st, SnapStructRef{mname, static_cast<uint32_t>(k), {}, k_StructIdentity(st)});
            k_IndexNominalName(st.m_Type.m_Name.Str());
        }
        for (size_t k = 0; k < u.m_Module.m_Enumerations.size(); ++k)
        {
            const auto& en = u.m_Module.m_Enumerations[k];
            p.m_EnumToRef.emplace(&en, SnapEnumRef{mname, static_cast<uint32_t>(k), k_EnumIdentity(en)});
            k_IndexNominalName(en.m_Type.m_Name.Str());
        }
        for (size_t k = 0; k < u.m_Module.m_Constants.size(); ++k)
        {
            const auto& c = u.m_Module.m_Constants[k];
            p.m_ConstToRef.emplace(&c, SnapConstRef{mname, static_cast<uint32_t>(k), k_ConstIdentity(c)});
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
        std::unordered_map<const Module*, size_t> modPtrToIdx;
        std::unordered_map<std::string, size_t> modNameToIdx;
        modPtrToIdx.reserve(program.m_Units.size());
        modNameToIdx.reserve(program.m_Units.size() * 2);
        for (size_t i = 0; i < program.m_Units.size(); ++i)
        {
            const auto& u = *program.m_Units[i];
            modPtrToIdx.emplace(&u.m_Module, i);
            modNameToIdx.emplace(u.m_Module.m_Name, i);
            const std::string k_Disp = NormalizeDisplayDots(DisplayName(u.m_Module.m_Name));
            if (k_Disp != u.m_Module.m_Name)
            {
                modNameToIdx.try_emplace(k_Disp, i);
            }
        }

        // Index all shipped std units, all declared upstream dependency package
        // units, and every unit transitively reachable from them (including
        // hydrated upstream packages whose `u.m_Imports` omit cross-package
        // edges, `m_ImplicitImportUses`, `m_ImportPaths`, and `m_SymbolPaths`).
        std::vector<size_t> q(ownedIndices.begin(), ownedIndices.end());
        std::unordered_set<size_t> visited = ownedIndices;
        const auto k_Enqueue = [&](size_t idx)
        {
            if (idx < program.m_Units.size() && visited.insert(idx).second)
            {
                q.push_back(idx);
            }
        };
        for (size_t i = 0; i < program.m_Units.size(); ++i)
        {
            const auto& u = *program.m_Units[i];
            if (u.m_ShippedStd || (allowedExternalPackages != nullptr && !u.m_PackageId.empty() &&
                                   allowedExternalPackages->contains(u.m_PackageId)))
            {
                k_Enqueue(i);
            }
        }
        for (size_t qi = 0; qi < q.size(); ++qi)
        {
            const auto& u = *program.m_Units[q[qi]];
            for (const auto& [k_Unused, k_DepIdx] : u.m_Imports)
            {
                k_Enqueue(k_DepIdx);
            }
            for (const auto& [k_Unused, k_DepIdx] : u.m_ImportPaths)
            {
                k_Enqueue(k_DepIdx);
            }
            for (const auto& [k_Unused, k_Sym] : u.m_ImportedSymbols)
            {
                k_Enqueue(k_Sym.m_Unit);
            }
            for (const auto& [k_Unused, k_Sym] : u.m_SymbolPaths)
            {
                k_Enqueue(k_Sym.m_Unit);
            }
            for (const Module* im : u.m_ImplicitImportUses)
            {
                if (const auto k_It = modPtrToIdx.find(im); k_It != modPtrToIdx.end())
                {
                    k_Enqueue(k_It->second);
                }
            }
            for (const auto& imp : u.m_Module.m_Imports)
            {
                const std::string k_Norm = NormalizeDisplayDots(imp.m_Path);
                if (const auto k_It = modNameToIdx.find(imp.m_Path); k_It != modNameToIdx.end())
                {
                    k_Enqueue(k_It->second);
                }
                else if (const auto k_Nit = modNameToIdx.find(k_Norm); k_Nit != modNameToIdx.end())
                {
                    k_Enqueue(k_Nit->second);
                }
                else if (const size_t k_Dot = k_Norm.rfind('.'); k_Dot != std::string::npos)
                {
                    if (const auto k_Pit = modNameToIdx.find(k_Norm.substr(0, k_Dot)); k_Pit != modNameToIdx.end())
                    {
                        k_Enqueue(k_Pit->second);
                    }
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

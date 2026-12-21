#include "sema/DeclarationIndex.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ArchIntrinsics.hpp"
#include "base/StringHash.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

DeclarationIndex::DeclarationIndex(const Program& program)
{
    m_UnitsByName.reserve(program.m_Units.size());
    m_ModuleToUnit.reserve(program.m_Units.size());
    m_FnRanges.reserve(program.m_Units.size());
    for (auto& u : program.m_Units)
    {
        m_UnitsByName[u->m_Module.m_Name].push_back(u.get());
        if (u->m_ShippedStd)
        {
            if (u->m_Module.m_Name == k_FastMathModule)
            {
                m_FastMathOwner = &u->m_Module;
            }
            for (size_t i = 0; i < k_ArchModules.size(); ++i)
            {
                if (u->m_Module.m_Name == k_ArchModules[i].m_Path)
                {
                    m_ArchOwners[i] = &u->m_Module;
                }
            }
        }
        m_ModuleToUnit.emplace(&u->m_Module, u.get());
        if (!u->m_Module.m_Functions.empty())
        {
            m_FnRanges.push_back({u->m_Module.m_Functions.data(),
                                  u->m_Module.m_Functions.data() + u->m_Module.m_Functions.size(), u.get()});
        }
    }
    std::sort(m_FnRanges.begin(), m_FnRanges.end(),
              [](const FnRange& a, const FnRange& b)
              {
                  return std::less<const Function*>{}(a.m_Begin, b.m_Begin);
              });
}
void DeclarationIndex::BuildBodyIndexes(const Program& program)
{
    m_ModFns.clear();
    m_ModFns.reserve(program.m_Units.size());
    for (auto& u : program.m_Units)
    {
        ModuleFnIndex idx;
        const size_t k_N = u->m_Module.m_Functions.size() + u->m_Module.m_SynthesizedMethods.size();
        idx.m_ByName.reserve(k_N);
        const auto k_AddFn = [&](Function& f)
        {
            idx.m_ByName[f.m_Name].push_back(&f);
            if (f.m_ConformanceStatement)
            {
                const auto k_Dot = f.m_Name.rfind('.');
                const std::string_view k_Bare = k_Dot == std::string::npos
                                                    ? std::string_view(f.m_Name)
                                                    : std::string_view(f.m_Name).substr(k_Dot + 1);
                auto it = idx.m_ImplByMethod.find(k_Bare);
                if (it == idx.m_ImplByMethod.end())
                {
                    it = idx.m_ImplByMethod.emplace(std::string(k_Bare), std::vector<Function*>{}).first;
                }
                it->second.push_back(&f);
            }
        };
        for (auto& f : u->m_Module.m_Functions)
        {
            k_AddFn(f);
        }
        for (const auto& fp : u->m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                k_AddFn(*fp);
            }
        }
        m_ModFns.emplace(&u->m_Module, std::move(idx));
    }
    m_ConformanceTargetMethod.clear();
    m_ConformanceTargetMethod.reserve(program.m_ConformanceMethods.size());
    for (const auto& [k_Key, k_Unused] : program.m_ConformanceMethods)
    {
        const auto& [k_Interface, k_Target, k_Arguments, k_Requirement] = k_Key;
        m_ConformanceTargetMethod.emplace(k_Target, k_Requirement);
    }
    m_BodyIndexesReady = true;
}
auto DeclarationIndex::IsDeclaredFunction(const Module& m, const Function* f) noexcept -> bool
{
    if (m.m_Functions.empty())
    {
        return false;
    }
    constexpr std::less<const Function*> k_PtrLess{};
    return !k_PtrLess(f, m.m_Functions.data()) && k_PtrLess(f, m.m_Functions.data() + m.m_Functions.size());
}
auto DeclarationIndex::UnitFor(const Function* f) const -> const Unit*
{
    constexpr std::less<const Function*> k_PtrLess{};
    auto it = std::upper_bound(m_FnRanges.begin(), m_FnRanges.end(), f,
                               [](const Function* ptr, const FnRange& r)
                               {
                                   return std::less<const Function*>{}(ptr, r.m_Begin);
                               });
    if (it != m_FnRanges.begin())
    {
        --it;
        if (!k_PtrLess(f, it->m_Begin) && k_PtrLess(f, it->m_End))
        {
            return it->m_Unit;
        }
    }
    return nullptr;
}

namespace
{
template <class T>
auto Named(const StringUnorderedMap<std::vector<T*>>& table, std::string_view name) -> std::span<T* const>
{
    if (const auto k_It = table.find(name); k_It != table.end())
    {
        return k_It->second;
    }
    return {};
}
} // namespace

auto DeclarationIndex::UnitsNamed(std::string_view name) const -> std::span<Unit* const>
{
    return Named(m_UnitsByName, name);
}

auto DeclarationIndex::UnitFor(const Module& module) const -> Unit*
{
    const auto k_It = m_ModuleToUnit.find(&module);
    return k_It != m_ModuleToUnit.end() ? k_It->second : nullptr;
}

auto DeclarationIndex::FunctionsNamed(const Module* module, std::string_view name) const -> std::span<Function* const>
{
    if (const auto k_It = m_ModFns.find(module); k_It != m_ModFns.end())
    {
        return Named(k_It->second.m_ByName, name);
    }
    return {};
}

auto DeclarationIndex::ImplementationsNamed(const Module* module, std::string_view name) const
    -> std::span<Function* const>
{
    if (const auto k_It = m_ModFns.find(module); k_It != m_ModFns.end())
    {
        return Named(k_It->second.m_ImplByMethod, name);
    }
    return {};
}

auto DeclarationIndex::HasConformanceMethod(std::string_view target, std::string_view method) const -> bool
{
    return m_ConformanceTargetMethod.contains({target, method});
}

} // namespace Agni

#ifndef AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_
#define AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni::SnapshotInternal
{

struct HydrateContext
{
    Program& m_Program;
    std::string_view m_PkgIdFilter;
    StringUnorderedMap<size_t>& m_LiveByMod;
    std::vector<std::function<void()>>& m_UndoSteps;
    std::string m_AbortWhy;

    [[nodiscard]]
    auto IsTargetUnit(size_t idx, const Unit& u) const -> bool
    {
        return !m_PkgIdFilter.empty() ? (!u.m_ShippedStd && u.m_PackageId == m_PkgIdFilter)
                                      : (u.m_ShippedStd && idx > 0);
    }

    [[nodiscard]]
    auto ResolveUnit(const SnapUnitRef& ref) const -> Unit*
    {
        if (ref.m_ModuleName.empty())
        {
            return nullptr;
        }
        const auto k_It = m_LiveByMod.find(ref.m_ModuleName);
        return k_It == m_LiveByMod.end() ? nullptr : m_Program.m_Units[k_It->second].get();
    }

    [[nodiscard]]
    auto ResolveIface(const SnapIfaceRef& ref) const -> std::pair<Unit*, const Interface*>
    {
        if (ref.m_ModuleName.empty())
        {
            return {nullptr, nullptr};
        }
        const auto k_It = m_LiveByMod.find(ref.m_ModuleName);
        if (k_It == m_LiveByMod.end())
        {
            return {nullptr, nullptr};
        }
        Unit* u = m_Program.m_Units[k_It->second].get();
        if (ref.m_IfaceIdx >= u->m_Module.m_Interfaces.size())
        {
            return {nullptr, nullptr};
        }
        return {u, &u->m_Module.m_Interfaces[ref.m_IfaceIdx]};
    }

    [[nodiscard]]
    auto ResolveFn(const SnapFnRef& ref) const -> Function*
    {
        if (ref.m_Kind == 0 || ref.m_ModuleName.empty())
        {
            return nullptr;
        }
        const auto k_It = m_LiveByMod.find(ref.m_ModuleName);
        if (k_It == m_LiveByMod.end())
        {
            return nullptr;
        }
        Unit* u = m_Program.m_Units[k_It->second].get();
        return ResolveUnitFn(*u, ref);
    }

    [[nodiscard]]
    auto ResolveConst(const SnapConstRef& ref) const -> const Constant*
    {
        if (ref.m_ModuleName.empty())
        {
            return nullptr;
        }
        const auto k_It = m_LiveByMod.find(ref.m_ModuleName);
        if (k_It == m_LiveByMod.end())
        {
            return nullptr;
        }
        const Unit& u = *m_Program.m_Units[k_It->second];
        return ref.m_ConstIdx < u.m_Module.m_Constants.size() ? &u.m_Module.m_Constants[ref.m_ConstIdx] : nullptr;
    }

    template <typename Map, typename Key, typename Value>
    void SaveMapWrite(Map& mp, const Key& key, Value newVal)
    {
        const auto k_It = mp.find(key);
        if (k_It == mp.end())
        {
            m_UndoSteps.emplace_back(
                [&mp, k = key]()
                {
                    mp.erase(k);
                });
            mp.emplace(key, std::move(newVal));
        }
        else
        {
            const auto k_Prev = k_It->second;
            m_UndoSteps.emplace_back(
                [&mp, k = key, prev = std::move(k_Prev)]() mutable
                {
                    mp[k] = std::move(prev);
                });
            k_It->second = std::move(newVal);
        }
    }
};

auto ApplyUnitFixups(HydrateContext& ctx, StdSnapshotHydration& hydration) -> bool;
auto HydrateNominalTables(HydrateContext& ctx, const StdSnapshotHydration& hydration, const ProgramTablesBlob& pt)
    -> bool;
auto HydrateConformanceAndChecks(HydrateContext& ctx, const ProgramTablesBlob& pt) -> bool;
auto CheckHydrationCompleteness(HydrateContext& ctx) -> bool;

} // namespace Agni::SnapshotInternal

#endif // AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_

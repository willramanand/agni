#include "driver/ModuleSnapshots.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Program.hpp"
#include "modules/Candidate.hpp"
#include "modules/PathScope.hpp"
#include "modules/SnapshotProvider.hpp"
#include "source/ExportRoute.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

struct DeferredModuleLinks
{
    StdSnapshotUnitFixups m_Fixups;
};

SessionSnapshots::SessionSnapshots(const StdSnapshot* standard,
                                   const std::unordered_map<std::string, const PackageSnapshot*>* packages,
                                   const std::unordered_map<std::string, Fs::path>* roots)
    : SnapshotProvider(standard != nullptr, packages && !packages->empty()), m_Standard(standard), m_Packages(packages),
      m_Roots(roots)
{
}

void SessionSnapshots::Start()
{
    if (k_Enabled)
    {
        m_ReadTimeNs = StdSnapshotNowNs();
        m_Hydration = std::make_shared<StdSnapshotHydration>();
    }
}
auto SessionSnapshots::Resolve(bool isStd, const std::string& package, const StdSnapshot*& outBundle,
                               Fs::path& outRoot) const -> bool
{
    if (isStd)
    {
        if (!m_Standard || ShippedStdRoot().empty())
        {
            return false;
        }
        outBundle = m_Standard;
        outRoot = ShippedStdRoot();
        return true;
    }
    if (!m_Packages || !m_Roots || package.empty())
    {
        return false;
    }
    const auto k_Sit = m_Packages->find(package);
    const auto k_Rit = m_Roots->find(package);
    if (k_Sit == m_Packages->end() || !k_Sit->second || k_Rit == m_Roots->end() || k_Rit->second.empty())
    {
        return false;
    }
    outBundle = &k_Sit->second->m_Bundle;
    outRoot = k_Rit->second;
    return true;
}

auto SessionSnapshots::CanRead(bool isStd, const std::string& package) const -> bool
{
    const StdSnapshot* bundle = nullptr;
    Fs::path root;
    return Resolve(isStd, package, bundle, root);
}
auto SessionSnapshots::NamesPackage(const std::string& package) const -> bool
{
    return m_Packages && m_Packages->contains(package);
}
auto SessionSnapshots::Read(bool isStd, const std::string& package, const Fs::path& path,
                            SnapshotDestination destination, Fs::path* directPath) const -> bool
{
    const StdSnapshot* bundle = nullptr;
    Fs::path root;
    if (!Resolve(isStd, package, bundle, root) || !WithinRoot(path, root))
    {
        return false;
    }
    const auto k_Rel = path.lexically_relative(root);
    if (k_Rel.empty() || *k_Rel.begin() == "..")
    {
        return false;
    }
    const auto k_Index = bundle->FindRelPath(k_Rel.generic_string());
    if (!k_Index)
    {
        return false;
    }
    const auto& unit = bundle->m_Units[*k_Index];
    Fs::path canonical = path;
    if (directPath)
    {
        const Fs::path k_Candidate = (root / Fs::path(unit.m_RelPath)).make_preferred();
        std::error_code ec;
        const Fs::path k_CanonRoot = Fs::canonical(root, ec);
        if (ec)
        {
            return false;
        }
        const Fs::path k_CanonPath = Fs::canonical(k_Candidate, ec);
        if (ec || !WithinRoot(k_CanonPath, k_CanonRoot))
        {
            return false;
        }
        const auto k_Status = Fs::status(k_CanonPath, ec);
        if (ec || !Fs::is_regular_file(k_Status))
        {
            return false;
        }
        canonical = k_CanonPath;
    }
    if (!VerifyStdSnapshotUnitFresh(unit, canonical, m_ReadTimeNs, destination.m_Stat))
    {
        destination.m_Stale = true;
        return false;
    }
    auto source = std::make_unique<Source>();
    ModuleLinks links(new DeferredModuleLinks{},
                      DeleteModuleLinks{[](DeferredModuleLinks* payload) noexcept
                                        {
                                            std::default_delete<DeferredModuleLinks>{}(payload);
                                        }});
    if (!bundle->DecodeUnit(*k_Index, canonical, *source, destination.m_Module, destination.m_Inactive,
                            links->m_Fixups))
    {
        destination.m_Stale = true;
        return false;
    }
    if (directPath)
    {
        *directPath = std::move(canonical);
    }
    destination.m_Source = std::move(source);
    destination.m_Links = std::move(links);
    return true;
}

void SessionSnapshots::EnqueueDependencies(const Fs::path& seed, const std::string& package, bool isStd,
                                           std::set<Fs::path>& seen, std::vector<ModuleCandidate>& wave) const
{
    const StdSnapshot* bundle = nullptr;
    Fs::path snapRoot;
    if (!Resolve(isStd, package, bundle, snapRoot) || !WithinRoot(seed, snapRoot))
    {
        return;
    }
    const Fs::path k_Rel = seed.lexically_relative(snapRoot);
    if (k_Rel.empty() || *k_Rel.begin() == "..")
    {
        return;
    }
    const auto k_SeedIdx = bundle->FindRelPath(k_Rel.generic_string());
    if (!k_SeedIdx)
    {
        return;
    }
    std::vector<size_t> stack{*k_SeedIdx};
    while (!stack.empty())
    {
        const size_t k_Cur = stack.back();
        stack.pop_back();
        for (const auto& depMod : bundle->m_Units[k_Cur].m_DepModules)
        {
            const auto k_DepIdx = bundle->FindModule(depMod);
            if (!k_DepIdx)
            {
                continue;
            }
            const Fs::path k_DepPath = snapRoot / bundle->m_Units[*k_DepIdx].m_RelPath;
            if (seen.insert(k_DepPath).second)
            {
                wave.push_back({k_DepPath, package, isStd});
                stack.push_back(*k_DepIdx);
            }
        }
    }
}

auto SessionSnapshots::FindRoute(std::string_view module, std::string_view symbol) const -> const ModuleExportRoute*
{
    return m_Standard ? m_Standard->FindExportRoute(module, symbol) : nullptr;
}
auto SessionSnapshots::NowNs() const -> int64_t
{
    return StdSnapshotNowNs();
}
auto SessionSnapshots::HopFresh(const ModuleExportHop& hop, const Fs::path& path, int64_t nowNs) const -> bool
{
    FileStatMeta outStat{};
    return VerifyStdSnapshotFileFresh(hop.m_SourceBlake3, hop.m_Stat, hop.m_SourceSize, hop.m_StoredAtNs, path, nowNs,
                                      outStat);
}

void SessionSnapshots::MarkStale()
{
    if (m_Hydration)
    {
        m_Hydration->m_AnyStaleOnDisk = true;
    }
}
void SessionSnapshots::Attach(size_t index, ModuleLinks links)
{
    if (m_Hydration->m_UnitFixups.size() <= index)
    {
        m_Hydration->m_UnitFixups.resize(index + 1);
    }
    m_Hydration->m_UnitFixups[index] = std::move(links->m_Fixups);
}
void SessionSnapshots::Trim(size_t size)
{
    if (m_Hydration && m_Hydration->m_UnitFixups.size() > size)
    {
        m_Hydration->m_UnitFixups.resize(size);
    }
}
void SessionSnapshots::Finish(Program& program, DiscoveredRoutes& routes)
{
    if (!routes.empty())
    {
        if (!m_Hydration)
        {
            m_Hydration = std::make_shared<StdSnapshotHydration>();
        }
        for (auto& [k_Key, route] : routes)
        {
            m_Hydration->m_ExportRoutes.push_back(std::move(route));
        }
    }
    if (m_Hydration)
    {
        m_Hydration->m_UnitFixups.resize(program.m_Units.size());
        program.m_SnapshotHydration = std::move(m_Hydration);
    }
}

} // namespace Agni

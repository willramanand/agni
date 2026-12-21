#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "model/Program.hpp"
#include "modules/Candidate.hpp"
#include "modules/SnapshotProvider.hpp"
#include "source/ExportRoute.hpp"

namespace Agni
{

struct StdSnapshot;
struct StdSnapshotHydration;
struct PackageSnapshot;

class SessionSnapshots final : public SnapshotProvider
{
public:
    SessionSnapshots(const StdSnapshot* standard,
                     const std::unordered_map<std::string, const PackageSnapshot*>* packages,
                     const std::unordered_map<std::string, std::filesystem::path>* roots);
    void Start() override;
    [[nodiscard]]
    auto CanRead(bool isStd, const std::string& package) const -> bool override;
    [[nodiscard]]
    auto NamesPackage(const std::string& package) const -> bool override;
    auto Read(bool isStd, const std::string& package, const std::filesystem::path& path,
              SnapshotDestination destination, std::filesystem::path* directPath) const -> bool override;
    void EnqueueDependencies(const std::filesystem::path& seed, const std::string& package, bool isStd,
                             std::set<std::filesystem::path>& seen, std::vector<ModuleCandidate>& wave) const override;
    [[nodiscard]]
    auto FindRoute(std::string_view module, std::string_view symbol) const -> const ModuleExportRoute* override;
    [[nodiscard]]
    auto NowNs() const -> int64_t override;
    [[nodiscard]]
    auto HopFresh(const ModuleExportHop& hop, const std::filesystem::path& path, int64_t nowNs) const -> bool override;
    void MarkStale() override;
    void Attach(size_t index, ModuleLinks links) override;
    void Trim(size_t size) override;
    void Finish(Program& program, DiscoveredRoutes& routes) override;

private:
    auto Resolve(bool isStd, const std::string& package, const StdSnapshot*& outBundle,
                 std::filesystem::path& outRoot) const -> bool;
    const StdSnapshot* m_Standard;
    const std::unordered_map<std::string, const PackageSnapshot*>* m_Packages;
    const std::unordered_map<std::string, std::filesystem::path>* m_Roots;
    int64_t m_ReadTimeNs = 0;
    std::shared_ptr<StdSnapshotHydration> m_Hydration;
};

} // namespace Agni

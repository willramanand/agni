#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "modules/Candidate.hpp"
#include "source/ExportRoute.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Only the producing session interprets these references. A prefetch worker
// can discard its own result, but only the serial walk can attach it.
struct DeferredModuleLinks;
// Move-only from worker to walk. Destruction stays with the originating
// provider, including when an unused candidate is dropped.
struct DeleteModuleLinks
{
    void (*m_Release)(DeferredModuleLinks*) noexcept = nullptr;
    void operator()(DeferredModuleLinks* links) const noexcept
    {
        m_Release(links);
    }
};
using ModuleLinks = std::unique_ptr<DeferredModuleLinks, DeleteModuleLinks>;

struct SnapshotDestination
{
    std::unique_ptr<Source>& m_Source;
    Module& m_Module;
    std::vector<Span>& m_Inactive;
    ModuleLinks& m_Links;
    FileStatMeta& m_Stat;
    bool& m_Stale;
};

using DiscoveredRoutes = std::map<std::pair<std::string, std::string>, ModuleExportRoute>;

struct SnapshotProvider
{
    // Start after validating the root unit and before scheduling workers.
    virtual void Start() = 0;
    [[nodiscard]]
    virtual auto CanRead(bool isStd, const std::string& package) const -> bool = 0;
    [[nodiscard]]
    virtual auto NamesPackage(const std::string& package) const -> bool = 0;
    // The first prefetch probe reconstructs the canonical path from the index.
    // Later probes already have a canonical path and leave direct_path null.
    virtual auto Read(bool isStd, const std::string& package, const std::filesystem::path& path,
                      SnapshotDestination destination, std::filesystem::path* directPath = nullptr) const -> bool = 0;
    virtual void EnqueueDependencies(const std::filesystem::path& seed, const std::string& package, bool isStd,
                                     std::set<std::filesystem::path>& seen,
                                     std::vector<ModuleCandidate>& wave) const = 0;
    [[nodiscard]]
    virtual auto FindRoute(std::string_view module, std::string_view symbol) const -> const ModuleExportRoute* = 0;
    [[nodiscard]]
    virtual auto NowNs() const -> int64_t = 0;
    [[nodiscard]]
    virtual auto HopFresh(const ModuleExportHop& hop, const std::filesystem::path& path, int64_t nowNs) const
        -> bool = 0;

    // Walk order determines fixup indices, including rollback after an error.
    virtual void MarkStale() = 0;
    virtual void Attach(size_t index, ModuleLinks links) = 0;
    virtual void Trim(size_t size) = 0;
    virtual void Finish(Program& program, DiscoveredRoutes& routes) = 0;

    const bool k_HasStd;
    const bool k_Enabled;

protected:
    SnapshotProvider(bool stdEnabled, bool packageEnabled)
        : k_HasStd(stdEnabled), k_Enabled(stdEnabled || packageEnabled)
    {
    }
    ~SnapshotProvider() = default;
};

} // namespace Agni

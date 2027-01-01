#include "lsp/internal/ProjectContext.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "modules/SourcePlan.hpp"
#include "package/CImports.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "package/Resolve.hpp"
#include "source/PackagePlan.hpp"
#include "support/Fingerprint.hpp"

namespace Agni::Lsp
{
namespace Cp = Agni::Project;
namespace Fs = std::filesystem;
namespace
{
auto IsInside(const Fs::path& child, const Fs::path& parent) -> bool
{
    auto at = child.begin();
    for (const auto& part : parent)
    {
        if (at == child.end() || *at++ != part)
        {
            return false;
        }
    }
    return true;
}
// What a cached resolution read, as last seen on disk (D239): existence, size
// and write time.
struct Stamp
{
    Fs::path m_Path;
    bool m_Exists = false;
    uintmax_t m_Size = 0;
    Fs::file_time_type m_Time;
    bool m_ExistenceOnly = false;
    bool m_DirectoryOnly = false;
    auto operator==(const Stamp&) const -> bool = default;
};
// `existenceOnly`: resolution checks whether the file is there, never what it
// holds (the package entry, the default entry candidates), so editing it keeps
// the cache. `directoryOnly`: matches `Fs::is_directory` (e.g. vendored
// c-import directory precedence).
auto ReadStamp(const Fs::path& path, bool existenceOnly = false, bool directoryOnly = false) -> Stamp
{
    Stamp result;
    result.m_Path = path;
    result.m_ExistenceOnly = existenceOnly;
    result.m_DirectoryOnly = directoryOnly;
    std::error_code error;
    if (directoryOnly)
    {
        result.m_Exists = Fs::is_directory(path, error);
        return result;
    }
    if (existenceOnly)
    {
        // Any entry counts, as in Cp::Resolve (a dangling link included); an
        // unreadable status reads as present so the answer stays stable.
        result.m_Exists = Fs::symlink_status(path, error).type() != Fs::file_type::not_found;
        return result;
    }
    result.m_Exists = Fs::is_regular_file(path, error);
    if (result.m_Exists)
    {
        result.m_Size = Fs::file_size(path, error);
        result.m_Time = Fs::last_write_time(path, error);
    }
    return result;
}
struct StampKey
{
    Fs::path m_Path;
    bool m_ExistenceOnly = false;
    bool m_DirectoryOnly = false;
    auto operator==(const StampKey&) const -> bool = default;
};
auto KeyOf(const Stamp& stamp) -> StampKey
{
    return {stamp.m_Path, stamp.m_ExistenceOnly, stamp.m_DirectoryOnly};
}
void AddUniqueStamp(std::vector<Stamp>& stamps, Stamp stamp)
{
    const auto k_Key = KeyOf(stamp);
    const bool k_Exists = std::any_of(stamps.begin(), stamps.end(),
                                      [&](const Stamp& seen)
                                      {
                                          return KeyOf(seen) == k_Key;
                                      });
    if (!k_Exists)
    {
        stamps.push_back(std::move(stamp));
    }
}
// Manifest/lock paths resolution may read: the manifest root plus any ancestor
// directory containing `agni.toml` (for workspace members, resolution reads the
// workspace root's `agni.lock` rather than a member lock, CR-272).
auto CandidateRootKeys(const Fs::path& root) -> std::vector<StampKey>
{
    std::vector<StampKey> keys;
    keys.push_back({root / "agni.toml", false, false});
    keys.push_back({root / "agni.lock", false, false});
    for (auto dir = root.parent_path(); !dir.empty(); dir = dir.parent_path())
    {
        std::error_code error;
        if (Fs::is_regular_file(dir / "agni.toml", error))
        {
            keys.push_back({dir / "agni.toml", false, false});
            keys.push_back({dir / "agni.lock", false, false});
        }
        if (dir == dir.parent_path())
        {
            break;
        }
    }
    return keys;
}
void AppendCImportStamps(const Cp::Graph& graph, std::vector<Stamp>& stamps)
{
    // R6a.9e / CR-269: track both vendored binding precedence (directory + file)
    // and the generated cache output.
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        (void)k_Id;
        const auto k_VendorBase = k_Package.m_Root / "vendor" / "c-import";
        for (const auto& [k_Name, k_Import] : k_Package.m_CImports)
        {
            (void)k_Name;
            const auto k_Vendored = Cp::CImportVendored(k_Package.m_Root, k_Import);
            const auto k_Relative = k_Vendored.lexically_relative(k_VendorBase);
            if (!k_Relative.empty())
            {
                const auto k_VendorDir = k_VendorBase / k_Relative.begin()->stem();
                AddUniqueStamp(stamps, ReadStamp(k_VendorDir, false, true));
            }
            AddUniqueStamp(stamps, ReadStamp(k_Vendored, true));
            AddUniqueStamp(stamps, ReadStamp(Cp::CImportOutput(k_Package.m_Root, k_Import), true));
        }
    }
}
auto CollectGraphStamps(const Fs::path& root, const Cp::Graph& graph) -> std::vector<Stamp>
{
    std::vector<Stamp> stamps;
    AddUniqueStamp(stamps, ReadStamp(root / "agni.toml"));
    // CR-272: stamp the lock root resolution actually consumed (workspace root
    // for a workspace member).
    const Fs::path k_LockRoot = graph.m_Root.empty() ? root : graph.m_Root;
    if (k_LockRoot != root)
    {
        AddUniqueStamp(stamps, ReadStamp(k_LockRoot / "agni.toml"));
    }
    AddUniqueStamp(stamps, ReadStamp(k_LockRoot / "agni.lock"));
    // What the manifest reader reads besides the manifest: the entry
    // (PKG0002) and, without an explicit entry, which of src/main.agni and
    // src/lib.agni exists (the lock's declaration fingerprint includes the
    // entry). No watcher is needed for these.
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        (void)k_Id;
        AddUniqueStamp(stamps, ReadStamp(k_Package.m_Root / "agni.toml"));
        for (const auto* candidate : {"src/main.agni", "src/lib.agni"})
        {
            AddUniqueStamp(stamps, ReadStamp(k_Package.m_Root / candidate, true));
        }
        AddUniqueStamp(stamps, ReadStamp(k_Package.m_Entry, true));
    }
    AppendCImportStamps(graph, stamps);
    return stamps;
}
struct CachedGraph
{
    std::optional<ProjectNavigation> m_Navigation;
    Cp::Graph m_Graph;
    std::vector<Stamp> m_Stamps;
};
struct ContextCache
{
    std::mutex m_Lock;
    std::map<Fs::path, std::shared_ptr<const CachedGraph>> m_Graphs; // by canonical manifest root
    std::atomic<int64_t> m_Resolutions{0};
};
auto GetContextCache() -> ContextCache&
{
    static ContextCache cache;
    return cache;
}
auto IsFresh(const CachedGraph& cached) -> bool
{
    return std::all_of(cached.m_Stamps.begin(), cached.m_Stamps.end(),
                       [](const Stamp& seen)
                       {
                           return ReadStamp(seen.m_Path, seen.m_ExistenceOnly, seen.m_DirectoryOnly) == seen;
                       });
}
auto StampsMatch(const std::vector<Stamp>& before, const std::vector<Stamp>& after) -> bool
{
    return std::all_of(before.begin(), before.end(),
                       [&](const Stamp& prev)
                       {
                           const auto k_Key = KeyOf(prev);
                           const auto k_Found = std::find_if(after.begin(), after.end(),
                                                             [&](const Stamp& cur)
                                                             {
                                                                 return KeyOf(cur) == k_Key;
                                                             });
                           return k_Found == after.end() || *k_Found == prev;
                       });
}
// The package graph of `root`, resolved once and reused while fresh. Failures
// are not cached: the next analysis resolves again, as before the cache.
auto ResolvedGraph(const Fs::path& root) -> std::expected<std::shared_ptr<const CachedGraph>, Cp::Error>
{
    auto& cache = GetContextCache();
    std::vector<StampKey> watchKeys = CandidateRootKeys(root);
    {
        const std::lock_guard k_Guard(cache.m_Lock);
        if (const auto k_Found = cache.m_Graphs.find(root); k_Found != cache.m_Graphs.end())
        {
            if (IsFresh(*k_Found->second))
            {
                return k_Found->second;
            }
            for (const auto& seen : k_Found->second->m_Stamps)
            {
                watchKeys.push_back(KeyOf(seen));
            }
            cache.m_Graphs.erase(k_Found);
        }
    }
    const auto k_SnapshotWatch = [&](const std::vector<StampKey>& keys)
    {
        std::vector<Stamp> snapshot;
        snapshot.reserve(keys.size());
        for (const auto& key : keys)
        {
            AddUniqueStamp(snapshot, ReadStamp(key.m_Path, key.m_ExistenceOnly, key.m_DirectoryOnly));
        }
        return snapshot;
    };
    const auto k_StillFresh = [](const std::vector<Stamp>& stamps)
    {
        return std::all_of(stamps.begin(), stamps.end(),
                           [](const Stamp& seen)
                           {
                               return ReadStamp(seen.m_Path, seen.m_ExistenceOnly, seen.m_DirectoryOnly) == seen;
                           });
    };
    constexpr int k_MaxAttempts = 3;
    std::shared_ptr<CachedGraph> entry;
    bool drifted = false;
    std::vector<Stamp> before;
    for (int attempt = 0; attempt < k_MaxAttempts; ++attempt)
    {
        before = k_SnapshotWatch(watchKeys);
        std::vector<Cp::ResolvedInputStamp> consumedStamps;
        cache.m_Resolutions.fetch_add(1, std::memory_order_relaxed);
        auto resolved = Cp::TryResolve(root, false, false, false, {}, &consumedStamps);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        entry = std::make_shared<CachedGraph>();
        entry->m_Graph = *resolved;
        // CR-265: bind stamps to the exact versions captured by TryResolve
        // before parsing manifests/lockfiles; never overwrite with newer
        // post-resolution stat reads.
        entry->m_Stamps.reserve(consumedStamps.size());
        for (const auto& seen : consumedStamps)
        {
            Stamp stamp;
            stamp.m_Path = seen.m_Path;
            stamp.m_Exists = seen.m_Exists;
            stamp.m_Size = seen.m_Size;
            stamp.m_Time = seen.m_Time;
            stamp.m_ExistenceOnly = seen.m_ExistenceOnly;
            AddUniqueStamp(entry->m_Stamps, std::move(stamp));
        }
        for (auto& fallback : CollectGraphStamps(root, entry->m_Graph))
        {
            AddUniqueStamp(entry->m_Stamps, std::move(fallback));
        }
        drifted = !StampsMatch(before, entry->m_Stamps) || !k_StillFresh(before) || !k_StillFresh(entry->m_Stamps);
        if (!drifted)
        {
            break;
        }
        for (const auto& seen : entry->m_Stamps)
        {
            watchKeys.push_back(KeyOf(seen));
        }
    }
    // CR-266: always complete C-import attachment and navigation loading even
    // when drift prevents caching this generation.
    std::vector<Stamp> cImportBefore;
    AppendCImportStamps(entry->m_Graph, cImportBefore);
    // R6a.9e: c-import modules come from the build cache only (never libclang); a
    // cold cache is one PKG0002 "run agni build" project diagnostic.
    if (auto attached = Cp::TryAttachCImports(entry->m_Graph); !attached)
    {
        return std::unexpected(attached.error());
    }
    auto navigation = TryLoadProjectNavigation(entry->m_Graph,
                                               [&](const Fs::path& pointer)
                                               {
                                                   AddUniqueStamp(entry->m_Stamps, ReadStamp(pointer));
                                               });
    if (!navigation)
    {
        return std::unexpected(navigation.error());
    }
    entry->m_Navigation = std::move(*navigation);
    if (!drifted && k_StillFresh(before) && k_StillFresh(cImportBefore))
    {
        const std::lock_guard k_Guard(cache.m_Lock);
        cache.m_Graphs[root] = entry;
    }
    return entry;
}
auto PlanFor(const Cp::Graph& graph, const Cp::Package& owner, const Fs::path& entry)
    -> std::expected<std::unique_ptr<SourcePlan>, Cp::Error>
{
    auto rendered = Cp::TryRenderSourcePlan(graph);
    if (!rendered)
    {
        return std::unexpected(rendered.error());
    }
    auto plan = std::make_unique<SourcePlan>();
    plan->m_EntryPackage = owner.m_Id;
    plan->m_Identity = Fingerprint(*rendered);
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        CompilerPackage compiler;
        compiler.m_Root = NormalizeProjectPath(k_Package.m_Root);
        compiler.m_SourceRoot = NormalizeProjectPath(k_Package.m_SourceRoot);
        compiler.m_Entry = &k_Package == &owner ? entry : NormalizeProjectPath(k_Package.m_Entry);
        compiler.m_Dependencies = k_Package.m_Dependencies;
        compiler.m_Name = k_Package.m_Name;
        compiler.m_Version = k_Package.m_Version;
        plan->m_Packages.emplace(k_Id, compiler);
    }
    AssignPackageLabels(*plan); // hover / diagnostics spell packages by name (D237)
    return plan;
}
} // namespace
void ForgetProjectContexts()
{
    auto& cache = GetContextCache();
    const std::lock_guard k_Guard(cache.m_Lock);
    cache.m_Graphs.clear();
}
auto ProjectResolutions() -> int64_t
{
    return GetContextCache().m_Resolutions.load(std::memory_order_relaxed);
}
auto NormalizeProjectPath(const Fs::path& path) -> Fs::path
{
    std::error_code error;
    const auto k_Result = Fs::weakly_canonical(path, error);
    return error ? path.lexically_normal() : k_Result;
}
// Mirrors `agni check`: offline local resolution without writing a lock. A
// project that needs preparation degrades to single-file analysis with an
// explicit note.
auto ResolveProjectContext(const Fs::path& file) -> ProjectContext
{
    ProjectContext context;
    context.m_Root = file.parent_path();
    std::optional<Fs::path> manifestRoot;
    for (auto directory = file.parent_path();; directory = directory.parent_path())
    {
        std::error_code error;
        if (Fs::is_regular_file(directory / "agni.toml", error))
        {
            manifestRoot = directory;
            break;
        }
        if (directory == directory.parent_path() || directory.empty())
        {
            break;
        }
    }
    if (!manifestRoot)
    {
        return context;
    }
    std::error_code canonicalError;
    const auto k_CanonicalRoot = Fs::canonical(*manifestRoot, canonicalError);
    if (canonicalError)
    {
        context.m_Note =
            "project context unavailable (" + canonicalError.message() + "); analyzing this file as a standalone file";
        return context;
    }
    auto cached = ResolvedGraph(k_CanonicalRoot);
    if (!cached)
    {
        const auto& error = cached.error();
        const std::string k_Detail =
            error.m_Code.empty() ? std::string(error.what()) : error.m_Code + ": " + error.what();
        context.m_Note = "project context unavailable (" + k_Detail + "); analyzing this file as a standalone file";
        return context;
    }
    const auto& graph = (*cached)->m_Graph;
    const Cp::Package* owner = nullptr;
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        (void)k_Id;
        if (IsInside(file, NormalizeProjectPath(k_Package.m_SourceRoot)) &&
            (!owner || DisplayPath(NormalizeProjectPath(k_Package.m_SourceRoot)).size() >
                           DisplayPath(NormalizeProjectPath(owner->m_SourceRoot)).size()))
        {
            owner = &k_Package;
        }
    }
    if (!owner)
    {
        // Only a resolved graph proves the file is outside every source root; a
        // broken manifest (resolution fails above) says nothing about the index.
        context.m_OutsideRoots = true;
        context.m_Note = "file is outside the package source roots of " + DisplayPath(*manifestRoot) +
                         "; analyzing it as a standalone file";
        return context;
    }
    auto plan = PlanFor(graph, *owner, file);
    if (!plan)
    {
        const auto& error = plan.error();
        const std::string k_Detail =
            error.m_Code.empty() ? std::string(error.what()) : error.m_Code + ": " + error.what();
        context.m_Note = "project context unavailable (" + k_Detail + "); analyzing this file as a standalone file";
        return context;
    }
    // The open document is analyzed as the root of its own package.
    context.m_Navigation = (*cached)->m_Navigation;
    context.m_Plan = std::move(*plan);
    context.m_Root = NormalizeProjectPath(owner->m_SourceRoot);
    context.m_LanguageMode = owner->m_LanguageMode;
    return context;
}
auto WorkspacePackages(const Fs::path& manifestRoot, const std::string& entryName, std::string& note)
    -> std::vector<WorkspacePackage>
{
    std::vector<WorkspacePackage> result;
    std::error_code canonicalError;
    const auto k_CanonicalRoot = Fs::canonical(manifestRoot, canonicalError);
    if (canonicalError)
    {
        note = DisplayPath(manifestRoot) + ": project context unavailable (" + canonicalError.message() + ")";
        return result;
    }
    auto cached = ResolvedGraph(k_CanonicalRoot);
    if (!cached)
    {
        const auto& error = cached.error();
        const std::string k_Detail =
            error.m_Code.empty() ? std::string(error.what()) : error.m_Code + ": " + error.what();
        note = DisplayPath(manifestRoot) + ": project context unavailable (" + k_Detail + ")";
        return result;
    }
    const auto& graph = (*cached)->m_Graph;
    if (graph.m_Packages.empty())
    {
        return result;
    }
    // Only the selected entry changes across views of this graph. Resolve
    // real paths, render the plan and assign labels once per manifest.
    const auto& first = graph.m_Packages.begin()->second;
    auto base = PlanFor(graph, first, NormalizeProjectPath(first.m_Entry));
    if (!base)
    {
        const auto& error = base.error();
        const std::string k_Detail =
            error.m_Code.empty() ? std::string(error.what()) : error.m_Code + ": " + error.what();
        note = DisplayPath(manifestRoot) + ": project context unavailable (" + k_Detail + ")";
        return result;
    }
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        WorkspacePackage found;
        found.m_Id = k_Id;
        const auto& package = (*base)->m_Packages.at(k_Id);
        found.m_SourceRoot = package.m_SourceRoot;
        found.m_Entry = k_Package.m_Entry.empty() ? Fs::path{} : package.m_Entry;
        found.m_LanguageMode = k_Package.m_LanguageMode;
        if (!entryName.empty())
        {
            found.m_Plan = std::make_unique<SourcePlan>();
            found.m_Plan->m_Identity = (*base)->m_Identity;
            found.m_Plan->m_Profiles = (*base)->m_Profiles;
            found.m_Plan->m_EntryPackage = k_Id;
            found.m_Plan->m_Packages = (*base)->m_Packages;
            found.m_Plan->m_Packages.at(k_Id).m_Entry = found.m_SourceRoot / entryName;
        }
        result.push_back(std::move(found));
    }
    return result;
}
} // namespace Agni::Lsp

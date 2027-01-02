#include "package/Resolve.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "GitSource.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/LockFormat.hpp"
#include "package/LockWriter.hpp"
#include "package/PackageGraph.hpp"
#include "package/Pins.hpp"
#include "package/ResolveFresh.hpp"
#include "package/ResolveLocked.hpp"
#include "package/Workspace.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "support/ToolName.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;

namespace
{
auto ReadInputStamp(const Fs::path& path, bool existenceOnly = false) -> ResolvedInputStamp
{
    ResolvedInputStamp result;
    result.m_Path = path;
    result.m_ExistenceOnly = existenceOnly;
    std::error_code error;
    if (existenceOnly)
    {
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
void AddInputStamp(std::vector<ResolvedInputStamp>* out, ResolvedInputStamp stamp)
{
    if (!out)
    {
        return;
    }
    const bool k_Seen =
        std::any_of(out->begin(), out->end(),
                    [&](const ResolvedInputStamp& existing)
                    {
                        return existing.m_Path == stamp.m_Path && existing.m_ExistenceOnly == stamp.m_ExistenceOnly;
                    });
    if (!k_Seen)
    {
        out->push_back(std::move(stamp));
    }
}
void StampPackageRoot(std::vector<ResolvedInputStamp>* out, const Fs::path& pkgRoot)
{
    if (!out || pkgRoot.empty())
    {
        return;
    }
    AddInputStamp(out, ReadInputStamp(pkgRoot / "agni.toml"));
    AddInputStamp(out, ReadInputStamp(pkgRoot / "src/main.agni", true));
    AddInputStamp(out, ReadInputStamp(pkgRoot / "src/lib.agni", true));
}
void PrestampLockedPackages(std::vector<ResolvedInputStamp>* out, const Fs::path& logicalBase, const toml::table& data)
{
    if (!out)
    {
        return;
    }
    const auto* nodes = data["packages"].as_array();
    if (!nodes)
    {
        return;
    }
    for (const auto& node : *nodes)
    {
        const auto* selection = node.as_table();
        if (!selection || (*selection)["source"].value_or(std::string{}) != "path")
        {
            continue;
        }
        const auto k_Rel = (*selection)["path"].value<std::string>();
        if (!k_Rel)
        {
            continue;
        }
        std::error_code ec;
        const Fs::path k_Candidate = (logicalBase / *k_Rel).lexically_normal();
        const Fs::path k_Canonical = Fs::canonical(k_Candidate, ec);
        StampPackageRoot(out, ec ? k_Candidate : k_Canonical);
    }
}
void PrestampFreshTree(std::vector<ResolvedInputStamp>* out, const std::vector<Fs::path>& seeds)
{
    if (!out)
    {
        return;
    }
    constexpr size_t k_MaxVisited = 256;
    std::set<Fs::path> visited;
    std::vector<Fs::path> work = seeds;
    while (!work.empty() && visited.size() < k_MaxVisited)
    {
        const Fs::path k_Raw = std::move(work.back());
        work.pop_back();
        if (k_Raw.empty())
        {
            continue;
        }
        std::error_code ec;
        const Fs::path k_Canon = Fs::canonical(k_Raw, ec);
        const Fs::path k_Dir = ec ? k_Raw.lexically_normal() : k_Canon;
        if (!visited.insert(k_Dir).second)
        {
            continue;
        }
        // Capture pre-read stamps strictly before reading this manifest (CR-265).
        StampPackageRoot(out, k_Dir);
        const Fs::path k_Manifest = k_Dir / "agni.toml";
        const auto k_Data = Internal::ReadDocument(k_Manifest);
        if (!k_Data)
        {
            continue;
        }
        const auto* deps = (*k_Data)["dependencies"].as_table();
        if (!deps)
        {
            continue;
        }
        for (const auto& entry : *deps)
        {
            const auto* depTable = entry.second.as_table();
            if (!depTable)
            {
                continue;
            }
            const auto k_Rel = (*depTable)["path"].value<std::string>();
            if (!k_Rel || k_Rel->empty())
            {
                continue;
            }
            work.push_back((k_Dir / *k_Rel).lexically_normal());
        }
    }
}
void AppendPostGraphEntries(std::vector<ResolvedInputStamp>* out, const Graph& graph)
{
    if (!out)
    {
        return;
    }
    for (const auto& entry : graph.m_Packages)
    {
        const auto& package = entry.second;
        // Keeps any pre-read stamp intact; only fills entries not known before
        // resolution (e.g., explicit entry path or immutable git/registry checkout).
        StampPackageRoot(out, package.m_Root);
        if (!package.m_Entry.empty())
        {
            AddInputStamp(out, ReadInputStamp(package.m_Entry, true));
        }
    }
}
} // namespace

auto TryResolve(const Fs::path& root, bool locked, bool prepare, bool offline, const Fs::path& logicalRoot,
                std::vector<ResolvedInputStamp>* outStamps) -> std::expected<Graph, Error>
{
    AddInputStamp(outStamps, ReadInputStamp(root / "agni.toml"));
    const auto k_GitFetch = !prepare ? GitFetch::Unprepared : offline ? GitFetch::Offline : GitFetch::Allowed;
    const auto k_Scope = Internal::FindLockScope(root, logicalRoot);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    if (k_Scope->m_Root != root)
    {
        AddInputStamp(outStamps, ReadInputStamp(k_Scope->m_Root / "agni.toml"));
    }
    AddInputStamp(outStamps, ReadInputStamp(k_Lock));
    std::error_code ec;
    if (Fs::is_regular_file(k_Lock, ec) && !ec)
    {
        auto data = Internal::ReadDocument(k_Lock);
        if (!data)
        {
            return std::unexpected(data.error());
        }
        if (auto ok = Internal::CheckLockFormat(*data, k_Lock); !ok)
        {
            return std::unexpected(ok.error());
        }
        // Pre-stamp all locked path dependency manifests and workspace members
        // strictly before ReadLockedGraph parses them (CR-265).
        if (outStamps)
        {
            StampPackageRoot(outStamps, root);
            for (const auto& member : k_Scope->m_Members)
            {
                StampPackageRoot(outStamps, member);
            }
            PrestampLockedPackages(outStamps, k_Scope->m_LogicalRoot, *data);
        }
        auto maybeGraph = Internal::ReadLockedGraph(k_GitFetch, k_Scope->m_Root, *data, k_Scope->m_Members,
                                                    k_Scope->m_LogicalRoot, locked, offline);
        if (!maybeGraph)
        {
            return std::unexpected(maybeGraph.error());
        }
        if (*maybeGraph)
        {
            if (prepare && !locked)
            {
                const auto k_Raw = ReadBounded(k_Lock, MetadataSizeLimit());
                if (k_Raw.m_Status == BoundedRead::Status::Ok && k_Raw.m_Text.find('\r') != std::string::npos)
                {
                    if (auto ok = Internal::WriteMetadata(k_Lock, Internal::NormalizeLf(k_Raw.m_Text)); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
            }
            Internal::MemberView(**maybeGraph, root, *k_Scope);
            AppendPostGraphEntries(outStamps, **maybeGraph);
            return std::move(**maybeGraph);
        }
        if (locked || !prepare)
        {
            return Internal::PackageError("PKG0007", "lockfile is stale; run " + std::string(k_ToolName) +
                                                         " fetch without --locked to resolve the declaration change");
        }
        std::map<std::pair<std::string, std::string>, Internal::RegistryKeepPin> keptRegPins;
        const auto k_KeptPins =
            Internal::ExtractLockPins(*data, k_Scope->m_Root, k_Scope->m_LogicalRoot, root, {}, nullptr, &keptRegPins);
        auto graph =
            Internal::ResolveFreshGraph(k_GitFetch, k_Scope->m_Root, nullptr, k_Scope->m_Members, {},
                                        k_Scope->m_LogicalRoot, k_Scope->m_LogicalMembers, &k_KeptPins, &keptRegPins);
        if (!graph)
        {
            return std::unexpected(graph.error());
        }
        auto encoded = Internal::EncodeLock(*graph);
        if (!encoded)
        {
            return std::unexpected(encoded.error());
        }
        if (auto ok = Internal::WriteMetadata(
                k_Lock, Internal::FormatDocument(Internal::WithCImportRows(std::move(*encoded), *data)));
            !ok)
        {
            return std::unexpected(ok.error());
        }
        Internal::MemberView(*graph, root, *k_Scope);
        AppendPostGraphEntries(outStamps, *graph);
        return std::move(*graph);
    }
    if (locked)
    {
        return Internal::PackageError("PKG0007", "missing " + k_Lock.filename().string() + "; run " +
                                                     std::string(k_ToolName) + " fetch before using --locked");
    }
    if (outStamps)
    {
        std::vector<Fs::path> seeds{root};
        for (const auto& member : k_Scope->m_Members)
        {
            seeds.push_back(member);
        }
        PrestampFreshTree(outStamps, seeds);
    }
    auto graph = Internal::ResolveFreshGraph(k_GitFetch, k_Scope->m_Root, nullptr, k_Scope->m_Members, {},
                                             k_Scope->m_LogicalRoot, k_Scope->m_LogicalMembers);
    if (!graph)
    {
        return std::unexpected(graph.error());
    }
    if (!prepare && graph->m_Packages.size() > 1)
    {
        return Internal::PackageError("PKG0007", "dependencies are not prepared; run " + std::string(k_ToolName) +
                                                     " fetch explicitly before checking");
    }
    if (prepare)
    {
        auto encoded = Internal::EncodeLock(*graph);
        if (!encoded)
        {
            return std::unexpected(encoded.error());
        }
        if (auto ok = Internal::WriteMetadata(k_Lock, Internal::FormatDocument(*encoded)); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    Internal::MemberView(*graph, root, *k_Scope);
    AppendPostGraphEntries(outStamps, *graph);
    return std::move(*graph);
}

auto TryCreateProject(const Fs::path& destination, bool library) -> std::expected<void, Error>
{
    std::error_code ec;
    if (Fs::exists(destination, ec) && !ec)
    {
        return Internal::PackageError("PKG0003", "new project destination already exists: " + destination.string());
    }
    const auto k_Name = destination.filename().string();
    if (k_Name.empty() || !std::all_of(k_Name.begin(), k_Name.end(),
                                       [](char c)
                                       {
                                           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                                  (c >= '0' && c <= '9') || c == '_' || c == '-';
                                       }))
    {
        return Internal::PackageError("PKG0001", "new project requires a directory name");
    }
    const auto k_Entry = library ? "src/lib.agni" : "src/main.agni";
    const auto k_Manifest = Internal::FormatDocument(
        toml::table{{"package", toml::table{{"name", k_Name}, {"version", "0.1.0"}, {"entry", k_Entry}}}});
    if (auto ok = TryWriteWholeFile(destination / "agni.toml", k_Manifest); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    if (auto ok = TryWriteWholeFile(destination / k_Entry,
                                    library ? "module lib;\n\npub fn value(): i32 {\n    return 42;\n}\n"
                                            : "module main;\n\nfn main(): i32 {\n    return 0;\n}\n");
        !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    if (auto ok = TryWriteWholeFile(destination / ".gitignore", "/.agni/\n"); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    const auto k_Canonical = Fs::canonical(destination, ec);
    if (ec)
    {
        return Internal::PackageError("PKG0003", "cannot resolve directory: " + destination.string());
    }
    auto resolved = TryResolve(k_Canonical, false, true);
    if (!resolved)
    {
        return std::unexpected(resolved.error());
    }
    return {};
}

} // namespace Agni::Project

#include "package/Resolve.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <utility>

#include "git_source.hpp"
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
#include "toml_include.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;

auto TryResolve(const Fs::path& root, bool locked, bool prepare, bool offline, const Fs::path& logicalRoot)
    -> std::expected<Graph, Error>
{
    const auto k_GitFetch = !prepare ? GitFetch::unprepared : offline ? GitFetch::offline : GitFetch::allowed;
    const auto k_Scope = Internal::FindLockScope(root, logicalRoot);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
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
        return std::move(*graph);
    }
    if (locked)
    {
        return Internal::PackageError("PKG0007", "missing " + k_Lock.filename().string() + "; run " +
                                                     std::string(k_ToolName) + " fetch before using --locked");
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
    if (auto ok =
            TryWriteWholeFile(destination / k_Entry, library ? "module lib;\n\npub fn value(): i32 { return 42; }\n"
                                                             : "module main;\n\nfn main(): i32 { return 0; }\n");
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

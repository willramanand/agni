#include "package/CImports.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/LockFormat.hpp"
#include "package/PackageGraph.hpp"
#include "package/Workspace.hpp"
#include "support/ToolName.hpp"
#include "toml_include.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;

auto CImportOutput(const Fs::path& root, const CImport& import) -> Fs::path
{
    auto path = root / std::string(".agni") / "c-import";
    const auto k_Segments = Internal::CImportSegments(import.m_Module);
    for (const auto& segment : k_Segments)
    {
        path /= segment;
    }
    if (k_Segments.size() == 1)
    {
        path /= "lib";
    }
    path += ".agni";
    return path;
}

auto CImportModuleDeclaration(const CImport& import) -> std::string
{
    const auto k_Pos = import.m_Module.find("::");
    return k_Pos == std::string::npos ? import.m_Module : import.m_Module.substr(k_Pos + 2);
}

auto CImportVendored(const Fs::path& root, const CImport& import) -> Fs::path
{
    auto path = root / "vendor" / "c-import";
    for (const auto& segment : Internal::CImportSegments(import.m_Module))
    {
        path /= segment;
    }
    path += ".agni";
    return path;
}

auto CImportIsVendored(const Fs::path& root, const CImport& import) -> bool
{
    std::error_code error;
    return Fs::is_directory(root / "vendor" / "c-import" / Internal::CImportSegments(import.m_Module).front(), error);
}

} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

constexpr std::string_view k_CImportLockKey = "c_import";

// D791 trust boundary: agni.lock is checked in and may be hand edited or
// hostile.
auto CImportRows(const toml::table& data) -> std::expected<std::vector<CImportLock>, Error>
{
    std::vector<CImportLock> rows;
    const auto* node = data.get(k_CImportLockKey);
    if (!node)
    {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list)
    {
        return PackageError("PKG0007", "lockfile c_import must be an array of tables");
    }
    if (list->size() > k_MaxCImportLockEntries)
    {
        return PackageError("PKG0007",
                            "lockfile holds at most " + std::to_string(k_MaxCImportLockEntries) + " c_import rows");
    }
    std::set<std::pair<std::string, std::string>> seen;
    for (size_t i = 0; i < list->size(); ++i)
    {
        const auto k_Bad = [&](const char* what)
        {
            std::string message = "lockfile c_import row ";
            message += std::to_string(i + 1);
            message += ": ";
            message += what;
            return PackageError("PKG0007", message);
        };
        const auto* row = list->get(i)->as_table();
        if (!row || row->size() != 5)
        {
            return k_Bad("must be a table of name, target, generator, headers and "
                         "output");
        }
        CImportLock entry;
        const auto k_Text = [&](const char* key) -> std::expected<std::string, Error>
        {
            const auto* value = row->get(key);
            const auto* string = value ? value->as_string() : nullptr;
            if (!string)
            {
                return k_Bad("name, target, headers and output must be strings");
            }
            return string->get();
        };
        auto name = k_Text("name");
        if (!name)
        {
            return std::unexpected(name.error());
        }
        auto target = k_Text("target");
        if (!target)
        {
            return std::unexpected(target.error());
        }
        auto headers = k_Text("headers");
        if (!headers)
        {
            return std::unexpected(headers.error());
        }
        auto output = k_Text("output");
        if (!output)
        {
            return std::unexpected(output.error());
        }
        entry.m_Name = std::move(*name);
        entry.m_Target = std::move(*target);
        entry.m_Headers = std::move(*headers);
        entry.m_Output = std::move(*output);
        const auto* generator = row->get("generator");
        if (!generator || !generator->as_integer() || generator->as_integer()->get() < 1 ||
            generator->as_integer()->get() > static_cast<int64_t>(uint64_t{1} << 31U))
        {
            return k_Bad("generator must be a positive integer");
        }
        entry.m_Generator = generator->as_integer()->get();
        if (!CImportIdentifier(entry.m_Name))
        {
            return k_Bad("name must be a c-import table name");
        }
        if (entry.m_Target.empty() || entry.m_Target.size() > k_MaxCImportTargetBytes ||
            !std::all_of(entry.m_Target.begin(), entry.m_Target.end(),
                         [](char c)
                         {
                             return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
                         }))
        {
            return k_Bad("target must be a target name");
        }
        if (!LowerHex64(entry.m_Headers) || !LowerHex64(entry.m_Output))
        {
            return k_Bad("headers and output must be 64 lower-case hex digits");
        }
        if (!seen.emplace(entry.m_Name, entry.m_Target).second)
        {
            return k_Bad("repeats a name and target");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto TryReadCImportLock(const Fs::path& root) -> std::expected<std::vector<CImportLock>, Error>
{
    const auto k_Scope = Internal::FindLockScope(root); // D-B20: workspace lock
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    std::error_code ec;
    if (!Fs::is_regular_file(k_Lock, ec) || ec)
    {
        return std::vector<CImportLock>{};
    }
    auto data = Internal::ReadDocument(k_Lock);
    if (!data)
    {
        return std::unexpected(data.error());
    }
    return Internal::CImportRows(*data);
}

auto TryRecordCImportLock(const Fs::path& root, const Package& package, const std::string& target,
                          const std::vector<CImportLock>& current, bool locked,
                          const std::set<std::string>& extraKnownNames) -> std::expected<void, Error>
{
    const auto k_Scope = Internal::FindLockScope(root); // D-B20: workspace lock
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    std::error_code ec;
    if (!Fs::is_regular_file(k_Lock, ec) || ec)
    {
        if (locked)
        {
            return Internal::PackageError("PKG0007", "missing " + k_Lock.filename().string() + "; run " +
                                                         std::string(k_ToolName) + " fetch before using --locked");
        }
        return {}; // resolve writes the lock first; nothing to record into
    }
    auto data = Internal::ReadDocument(k_Lock);
    if (!data)
    {
        return std::unexpected(data.error());
    }
    const auto k_Old = Internal::CImportRows(*data);
    if (!k_Old)
    {
        return std::unexpected(k_Old.error());
    }
    if (locked)
    {
        for (const auto& row : current)
        {
            const auto k_Found = std::find_if(k_Old->begin(), k_Old->end(),
                                              [&](const CImportLock& o)
                                              {
                                                  return o.m_Name == row.m_Name && o.m_Target == row.m_Target;
                                              });
            std::string message = "[c-import.";
            message += row.m_Name;
            if (k_Found == k_Old->end())
            {
                message += "] has no " + k_Lock.filename().string() + " row for target ";
                message += target;
            }
            else if (!row.m_Stale.empty() && !row.m_Vendored)
            {
                // CI.1: a cache table whose `[c-import]` config changed since the last
                // build
                // (`check --locked` reads the cached output and never runs bind-c).
                message += "] drifted from " + k_Lock.filename().string() + " (" + row.m_Stale +
                           "): its [c-import] options changed since the last build; run " + std::string(k_ToolName) +
                           " build";
                return Internal::PackageError("PKG0007", message);
            }
            else if (!row.m_Stale.empty())
            {
                // CI.1: the vendored output was bound from other header bytes or other
                // options; only re-vendoring makes the output, its manifest and the
                // lock agree.
                message += "] drifted from " + k_Lock.filename().string() + " (" + row.m_Stale +
                           (row.m_Stale == "options" ? "): its [c-import] options changed since it was vendored"
                                                     : "): a header changed since it was vendored") +
                           "; run " + std::string(k_ToolName) + " bind-c --vendor";
                return Internal::PackageError("PKG0007", message);
            }
            else if (k_Found->m_Generator != row.m_Generator || k_Found->m_Headers != row.m_Headers ||
                     k_Found->m_Output != row.m_Output)
            {
                message += "] drifted from " + k_Lock.filename().string() + " (";
                message += k_Found->m_Generator != row.m_Generator ? "generator"
                           : k_Found->m_Headers != row.m_Headers   ? "headers"
                                                                   : "output";
                message += ')';
            }
            else
            {
                continue;
            }
            message += "; run " + std::string(k_ToolName) + " build without --locked to update the lock";
            return Internal::PackageError("PKG0007", message);
        }
        return {};
    }
    std::vector<CImportLock> rows;
    for (const auto& row : *k_Old)
    {
        if (row.m_Target != target && (package.m_CImports.contains(row.m_Name) || extraKnownNames.contains(row.m_Name)))
        {
            rows.push_back(row);
        }
    }
    rows.insert(rows.end(), current.begin(), current.end());
    std::sort(rows.begin(), rows.end(),
              [](const CImportLock& a, const CImportLock& b)
              {
                  return std::tie(a.m_Name, a.m_Target) < std::tie(b.m_Name, b.m_Target);
              });
    data->erase(Internal::k_CImportLockKey);
    if (!rows.empty())
    {
        toml::array list;
        for (const auto& row : rows)
        {
            list.push_back(toml::table{{"name", row.m_Name},
                                       {"target", row.m_Target},
                                       {"generator", row.m_Generator},
                                       {"headers", row.m_Headers},
                                       {"output", row.m_Output}});
        }
        data->insert(Internal::k_CImportLockKey, std::move(list));
    }
    return Internal::WriteMetadata(k_Lock, Internal::FormatDocument(*data));
}

auto TryAttachCImports(Graph& graph, const std::vector<CImport>& extra,
                       const std::map<std::string, std::vector<CImport>>& perPkgExtra) -> std::expected<void, Error>
{
    auto& entry = graph.m_Packages.at(graph.m_Entry);
    const auto k_AttachForPkg = [&](Package& owner, const std::vector<const CImport*>& list,
                                    const Fs::path& depSubdir) -> std::expected<void, Error>
    {
        for (const auto* importPtr : list)
        {
            const auto& import = *importPtr;
            const auto& name = import.m_Name;
            const auto k_Segments = Internal::CImportSegments(import.m_Module);
            const auto& alias = k_Segments.front();
            const std::string k_PkgPrefix =
                depSubdir.empty() ? std::string("c_import_") : ("c_import_" + depSubdir.filename().string() + "_");
            const auto k_Id = k_PkgPrefix + alias;
            if (const auto k_Found = owner.m_Dependencies.find(alias);
                k_Found != owner.m_Dependencies.end() && k_Found->second != k_Id)
            {
                std::string message = "[c-import.";
                message += name;
                message += "] module root '";
                message += alias;
                message += "' is also the alias of [dependencies] ";
                message += alias;
                return Internal::PackageError("PKG0001", message);
            }
            const bool k_Vendored = depSubdir.empty() && CImportIsVendored(owner.m_Root, import);
            Fs::path output;
            if (!depSubdir.empty())
            {
                output = entry.m_Root / std::string(".agni") / "c-import" / depSubdir;
                for (const auto& seg : k_Segments)
                {
                    output /= seg;
                }
                if (k_Segments.size() == 1)
                {
                    output /= "lib";
                }
                output += ".agni";
            }
            else
            {
                output = k_Vendored ? CImportVendored(owner.m_Root, import) : CImportOutput(owner.m_Root, import);
            }
            std::error_code error;
            if (!Fs::is_regular_file(output, error))
            {
                return Internal::PackageError(
                    "PKG0002",
                    "[c-import." + name +
                        (k_Vendored ? "] is not vendored; run " + std::string(k_ToolName) + " bind-c --vendor"
                                    : "] is not generated yet; run " + std::string(k_ToolName) + " build"));
            }
            if (!graph.m_Packages.contains(k_Id))
            {
                Package synthetic;
                synthetic.m_Id = k_Id;
                synthetic.m_Name = alias;
                synthetic.m_Version = "0.0.0";
                const auto k_StateDir = std::string(".agni");
                const Fs::path k_ModRoot =
                    depSubdir.empty()
                        ? (owner.m_Root / (k_Vendored ? std::string("vendor") : k_StateDir) / "c-import" / alias)
                        : (entry.m_Root / k_StateDir / "c-import" / depSubdir / alias);
                auto canonicalMod = Fs::canonical(k_ModRoot, error);
                if (error)
                {
                    return Internal::PackageError("PKG0002",
                                                  "cannot resolve c-import directory: " + k_ModRoot.string());
                }
                synthetic.m_Root = std::move(canonicalMod);
                synthetic.m_LogicalRoot = synthetic.m_Root;
                synthetic.m_SourceRoot = synthetic.m_Root;
                if (k_Segments.size() == 1)
                {
                    auto canonicalOut = Fs::canonical(output, error);
                    if (error)
                    {
                        return Internal::PackageError("PKG0002", "cannot resolve c-import output: " + output.string());
                    }
                    synthetic.m_Entry = std::move(canonicalOut);
                }
                graph.m_Packages.emplace(k_Id, std::move(synthetic));
            }
            else if (k_Segments.size() == 1)
            {
                auto canonicalOut = Fs::canonical(output, error);
                if (error)
                {
                    return Internal::PackageError("PKG0002", "cannot resolve c-import output: " + output.string());
                }
                graph.m_Packages.at(k_Id).m_Entry = std::move(canonicalOut);
            }
            owner.m_Dependencies.emplace(alias, k_Id);
        }
        return {};
    };
    std::vector<const CImport*> entryAll;
    for (const auto& [k_UnusedName, k_Import] : entry.m_CImports)
    {
        (void)k_UnusedName;
        entryAll.push_back(&k_Import);
    }
    for (const auto& import : extra)
    {
        entryAll.push_back(&import);
    }
    if (auto ok = k_AttachForPkg(entry, entryAll, {}); !ok)
    {
        return ok;
    }
    for (const auto& [k_PkgId, k_DepImports] : perPkgExtra)
    {
        if (k_PkgId == graph.m_Entry || k_DepImports.empty() || !graph.m_Packages.contains(k_PkgId))
        {
            continue;
        }
        std::vector<const CImport*> ptrs;
        ptrs.reserve(k_DepImports.size());
        for (const auto& item : k_DepImports)
        {
            ptrs.push_back(&item);
        }
        std::string safeId;
        safeId.reserve(k_PkgId.size());
        for (const char k_C : k_PkgId)
        {
            safeId.push_back(((k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') ||
                              k_C == '_' || k_C == '-')
                                 ? k_C
                                 : '_');
        }
        if (auto ok = k_AttachForPkg(graph.m_Packages.at(k_PkgId), ptrs, Fs::path("deps") / safeId); !ok)
        {
            return ok;
        }
    }
    return {};
}

} // namespace Agni::Project

#include "package/CSourceLock.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/LockFormat.hpp"
#include "package/Workspace.hpp"
#include "support/ToolName.hpp"
#include "toml_include.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;

auto TryReadCSourceLock(const Fs::path& root) -> std::expected<std::vector<CSourceLock>, Error>
{
    const auto k_Scope = Internal::FindLockScope(root);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    std::vector<CSourceLock> rows;
    std::error_code ec;
    if (!Fs::is_regular_file(k_Lock, ec) || ec)
    {
        return rows;
    }
    const auto k_Data = Internal::ReadDocument(k_Lock);
    if (!k_Data)
    {
        return std::unexpected(k_Data.error());
    }
    const auto* node = k_Data->get("c_source");
    if (!node)
    {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list || list->size() > k_MaxCSourceLockEntries)
    {
        return Internal::PackageError("PKG0007", "lockfile c_source must be a bounded array of tables");
    }
    for (size_t i = 0; i < list->size(); ++i)
    {
        const auto* row = list->get(i)->as_table();
        if (!row)
        {
            return Internal::PackageError("PKG0007", "lockfile c_source entry must be a table");
        }
        const auto k_StrField = [&](const char* k, bool requiredNonempty) -> std::expected<std::string, Error>
        {
            const auto* v = row->get(k);
            if (!v)
            {
                if (requiredNonempty)
                {
                    return Internal::PackageError("PKG0007", "lockfile c_source missing required field");
                }
                return std::string{};
            }
            const auto* s = v->as_string();
            if (!s || s->get().size() > 2048 || (requiredNonempty && s->get().empty()))
            {
                return Internal::PackageError("PKG0007", "lockfile c_source field must be a bounded string");
            }
            return s->get();
        };
        CSourceLock entry;
        auto fName = k_StrField("name", true);
        if (!fName)
        {
            return std::unexpected(fName.error());
        }
        auto fSource = k_StrField("source", true);
        if (!fSource)
        {
            return std::unexpected(fSource.error());
        }
        auto fGit = k_StrField("git", false);
        if (!fGit)
        {
            return std::unexpected(fGit.error());
        }
        auto fRev = k_StrField("rev", false);
        if (!fRev)
        {
            return std::unexpected(fRev.error());
        }
        auto fChecksum = k_StrField("checksum", false);
        if (!fChecksum)
        {
            return std::unexpected(fChecksum.error());
        }
        auto fLicense = k_StrField("license", false);
        if (!fLicense)
        {
            return std::unexpected(fLicense.error());
        }
        auto fNotice = k_StrField("notice", false);
        if (!fNotice)
        {
            return std::unexpected(fNotice.error());
        }
        entry.m_Name = std::move(*fName);
        entry.m_Source = std::move(*fSource);
        entry.m_Git = std::move(*fGit);
        entry.m_Rev = std::move(*fRev);
        entry.m_Checksum = std::move(*fChecksum);
        entry.m_License = std::move(*fLicense);
        entry.m_Notice = std::move(*fNotice);
        if (!Internal::CImportIdentifier(entry.m_Name) || (entry.m_Source != "git" && entry.m_Source != "path"))
        {
            return Internal::PackageError("PKG0007", "lockfile c_source entry has invalid name or source");
        }
        if (entry.m_Source == "git" &&
            (!Internal::LowerHex64(entry.m_Checksum) || !valid_git_url(entry.m_Git) || !valid_git_rev(entry.m_Rev)))
        {
            return Internal::PackageError("PKG0007", "lockfile c_source git entry has invalid checksum, url, or rev");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}

auto TryRecordCSourceLock(const Fs::path& root, const std::vector<CSourceLock>& current, bool locked)
    -> std::expected<void, Error>
{
    const auto k_Scope = Internal::FindLockScope(root);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    std::error_code ec;
    if (!Fs::is_regular_file(k_Lock, ec) || ec)
    {
        if (locked && !current.empty())
        {
            return Internal::PackageError("PKG0007", "missing " + k_Lock.filename().string() + "; run " +
                                                         std::string(k_ToolName) + " fetch before using --locked");
        }
        return {};
    }
    const auto k_Old = TryReadCSourceLock(root);
    if (!k_Old)
    {
        return std::unexpected(k_Old.error());
    }
    if (locked)
    {
        for (const auto& row : current)
        {
            const auto k_Found = std::find_if(k_Old->begin(), k_Old->end(),
                                              [&](const CSourceLock& o)
                                              {
                                                  return o.m_Name == row.m_Name;
                                              });
            if (k_Found == k_Old->end() || k_Found->m_Source != row.m_Source || k_Found->m_Git != row.m_Git ||
                k_Found->m_Rev != row.m_Rev || k_Found->m_Checksum != row.m_Checksum)
            {
                return Internal::PackageError("PKG0007", "[c-source." + row.m_Name + "] drifted from " +
                                                             k_Lock.filename().string() +
                                                             "; run without --locked to update");
            }
        }
        return {};
    }
    auto data = Internal::ReadDocument(k_Lock);
    if (!data)
    {
        return std::unexpected(data.error());
    }
    data->erase("c_source");
    if (!current.empty())
    {
        toml::array list;
        for (const auto& row : current)
        {
            toml::table t{{"name", row.m_Name}, {"source", row.m_Source}};
            if (!row.m_Git.empty())
            {
                t.insert("git", row.m_Git);
                t.insert("rev", row.m_Rev);
                t.insert("checksum", row.m_Checksum);
            }
            if (!row.m_License.empty())
            {
                t.insert("license", row.m_License);
            }
            if (!row.m_Notice.empty())
            {
                t.insert("notice", row.m_Notice);
            }
            list.push_back(std::move(t));
        }
        data->insert("c_source", std::move(list));
    }
    return Internal::WriteMetadata(k_Lock, Internal::FormatDocument(*data));
}

} // namespace Agni::Project

#include "package/CSourceTable.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

#include "git_source.hpp"
#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/PanicPolicy.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;

auto CSourcesFromToml(const toml::node& node) -> std::expected<std::map<std::string, CSource>, Error>
{
    const auto* tables = node.as_table();
    if (!tables)
    {
        return PackageError("PKG0001", "[c-source] must be a table of [c-source.<name>] tables");
    }
    if (tables->size() > k_MaxCSources)
    {
        return PackageError("PKG0001", "[c-source] holds at most " + std::to_string(k_MaxCSources) + " tables");
    }
    size_t total = 0;
    const auto k_TextOf = [&](const toml::node& value, const std::string& where) -> std::expected<std::string, Error>
    {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty())
        {
            return PackageError("PKG0001", where + " must be a non-empty string");
        }
        const auto& s = entry->get();
        if (s.find('\0') != std::string::npos || s.find('\n') != std::string::npos || s.find('\r') != std::string::npos)
        {
            return PackageError("PKG0001", where + " must not contain control characters");
        }
        total += s.size();
        if (total > k_MaxCSourceTotalBytes)
        {
            return PackageError("PKG0001", "[c-source] strings exceed " + std::to_string(k_MaxCSourceTotalBytes) +
                                               " bytes together");
        }
        return s;
    };
    const auto k_RelPath = [&](const std::string& raw, const std::string& where) -> std::expected<Fs::path, Error>
    {
        if (raw.front() == '-')
        {
            return PackageError("PKG0001", where + " path must not start with '-'");
        }
        Fs::path path(raw);
        if (path.is_absolute() || path.has_root_name() || path.has_root_directory())
        {
            return PackageError("PKG0001", where + " must be a relative path");
        }
        for (const auto& seg : path)
        {
            if (seg == "..")
            {
                return PackageError("PKG0001", where + " must not contain '..'");
            }
        }
        return path;
    };
    std::map<std::string, CSource> result;
    for (const auto& [key, value] : *tables)
    {
        const std::string k_Name(key.str());
        if (k_Name.size() > 64 || !CImportIdentifier(k_Name))
        {
            return PackageError("PKG0001", "[c-source.*] names must be ASCII identifiers (<= 64 bytes)");
        }
        const std::string k_Where = "[c-source." + k_Name + "]";
        const auto* table = value.as_table();
        if (!table)
        {
            return PackageError("PKG0001", k_Where + " must be a table");
        }
        CSource cs;
        cs.m_Name = k_Name;
        for (const auto& [field, entry] : *table)
        {
            const auto k_K = field.str();
            if (k_K == "lang")
            {
                auto s = k_TextOf(entry, k_Where + " lang");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_Lang = std::move(*s);
                if (cs.m_Lang != "c" && cs.m_Lang != "c++")
                {
                    return PackageError("PKG0001", k_Where + " lang must be \"c\" or \"c++\"");
                }
            }
            else if (k_K == "std")
            {
                auto s = k_TextOf(entry, k_Where + " std");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_StdVer = std::move(*s);
            }
            else if (k_K == "git")
            {
                auto s = k_TextOf(entry, k_Where + " git");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_Git = std::move(*s);
                if (!valid_git_url(cs.m_Git))
                {
                    return PackageError("PKG0001", k_Where + " git must be a valid https://, ssh://, or file:// URL");
                }
            }
            else if (k_K == "rev")
            {
                auto s = k_TextOf(entry, k_Where + " rev");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_Rev = std::move(*s);
                if (!valid_git_rev(cs.m_Rev))
                {
                    return PackageError("PKG0001", k_Where + " rev must be a full 40- or 64-digit commit hash");
                }
            }
            else if (k_K == "path")
            {
                auto s = k_TextOf(entry, k_Where + " path");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                auto p = k_RelPath(*s, k_Where + " path");
                if (!p)
                {
                    return std::unexpected(p.error());
                }
                cs.m_Path = std::move(*p);
            }
            else if (k_K == "subdir")
            {
                auto s = k_TextOf(entry, k_Where + " subdir");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                auto p = k_RelPath(*s, k_Where + " subdir");
                if (!p)
                {
                    return std::unexpected(p.error());
                }
                cs.m_Subdir = std::move(*p);
            }
            else if (k_K == "files")
            {
                const auto* list = entry.as_array();
                if (!list || list->size() > k_MaxCSourceFiles)
                {
                    return PackageError("PKG0001", k_Where + " files must be an array of at most " +
                                                       std::to_string(k_MaxCSourceFiles) + " paths");
                }
                for (const auto& item : *list)
                {
                    auto s = k_TextOf(item, k_Where + " files");
                    if (!s)
                    {
                        return std::unexpected(s.error());
                    }
                    auto p = k_RelPath(*s, k_Where + " files");
                    if (!p)
                    {
                        return std::unexpected(p.error());
                    }
                    cs.m_Files.push_back(std::move(*p));
                }
            }
            else if (k_K == "includes")
            {
                const auto* list = entry.as_array();
                if (!list || list->size() > k_MaxCSourceIncludes)
                {
                    return PackageError("PKG0001", k_Where + " includes holds at most " +
                                                       std::to_string(k_MaxCSourceIncludes) + " dirs");
                }
                for (const auto& item : *list)
                {
                    auto s = k_TextOf(item, k_Where + " includes");
                    if (!s)
                    {
                        return std::unexpected(s.error());
                    }
                    auto p = k_RelPath(*s, k_Where + " includes");
                    if (!p)
                    {
                        return std::unexpected(p.error());
                    }
                    cs.m_Includes.push_back(std::move(*p));
                }
            }
            else if (k_K == "headers")
            {
                const auto* list = entry.as_array();
                if (!list || list->size() > k_MaxCSourceIncludes)
                {
                    return PackageError("PKG0001", k_Where + " headers holds at most " +
                                                       std::to_string(k_MaxCSourceIncludes) + " headers");
                }
                for (const auto& item : *list)
                {
                    auto s = k_TextOf(item, k_Where + " headers");
                    if (!s)
                    {
                        return std::unexpected(s.error());
                    }
                    auto p = k_RelPath(*s, k_Where + " headers");
                    if (!p)
                    {
                        return std::unexpected(p.error());
                    }
                    cs.m_Headers.push_back(std::move(*p));
                }
            }
            else if (k_K == "defines")
            {
                const auto* defs = entry.as_table();
                if (!defs || defs->size() > k_MaxCSourceDefines)
                {
                    return PackageError("PKG0001", k_Where + " defines must be a table of at most " +
                                                       std::to_string(k_MaxCSourceDefines) + " entries");
                }
                for (const auto& [dk, dv] : *defs)
                {
                    if (!ValidCSymbol(dk.str()))
                    {
                        return PackageError("PKG0001", k_Where + " define key must be a valid C identifier");
                    }
                    const auto k_Val = k_TextOf(dv, k_Where + " defines." + std::string(dk.str()));
                    if (!k_Val)
                    {
                        return std::unexpected(k_Val.error());
                    }
                    const bool k_Printable = std::all_of(k_Val->begin(), k_Val->end(),
                                                         [](char c)
                                                         {
                                                             return c >= ' ' && c <= '~';
                                                         });
                    if (k_Val->size() > k_MaxCSourceDefineBytes || !k_Printable)
                    {
                        return PackageError("PKG0001", k_Where + " define value must be printable ASCII (<= " +
                                                           std::to_string(k_MaxCSourceDefineBytes) + " bytes)");
                    }
                    cs.m_Defines.emplace(std::string(dk.str()), *k_Val);
                }
            }
            else if (k_K == "module")
            {
                auto s = k_TextOf(entry, k_Where + " module");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_Module = std::move(*s);
                const auto k_Segs = CImportSegments(cs.m_Module);
                if (k_Segs.empty() || !std::all_of(k_Segs.begin(), k_Segs.end(), CImportIdentifier) ||
                    k_Segs.front() == "std" || k_Segs.front() == "crux" || k_Segs.front() == "agni")
                {
                    return PackageError("PKG0001", k_Where + " module must be valid Agni identifier segments");
                }
            }
            else if (k_K == "license")
            {
                auto s = k_TextOf(entry, k_Where + " license");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_License = std::move(*s);
                if (cs.m_License.size() > 128)
                {
                    return PackageError("PKG0001", k_Where + " license exceeds 128 bytes");
                }
            }
            else if (k_K == "notice")
            {
                auto s = k_TextOf(entry, k_Where + " notice");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                auto p = k_RelPath(*s, k_Where + " notice");
                if (!p)
                {
                    return std::unexpected(p.error());
                }
                cs.m_Notice = std::move(*p);
            }
            else if (k_K == "links")
            {
                const auto* ltbl = entry.as_table();
                if (!ltbl)
                {
                    return PackageError("PKG0001", k_Where + " links must be a table by OS "
                                                             "(windows/linux/macos/all)");
                }
                for (const auto& [osKey, osVal] : *ltbl)
                {
                    const auto k_Os = osKey.str();
                    if (k_Os != "windows" && k_Os != "linux" && k_Os != "macos" && k_Os != "all")
                    {
                        return PackageError("PKG0001", k_Where + " links keys may only be windows, linux, macos, all");
                    }
                    const auto* list = osVal.as_array();
                    if (!list || list->size() > max_link_libraries)
                    {
                        return PackageError("PKG0001", k_Where + " links." + std::string(k_Os) +
                                                           " must be an array of library names");
                    }
                    auto& libs = cs.m_Links[std::string(k_Os)];
                    for (const auto& libItem : *list)
                    {
                        const auto k_Lib = k_TextOf(libItem, k_Where + " links");
                        if (!k_Lib)
                        {
                            return std::unexpected(k_Lib.error());
                        }
                        if (!valid_link_library(*k_Lib))
                        {
                            return PackageError("PKG0001", k_Where + " link library name is invalid");
                        }
                        libs.push_back(*k_Lib);
                    }
                }
            }
            else if (k_K == "feature")
            {
                auto s = k_TextOf(entry, k_Where + " feature");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_Feature = std::move(*s);
                if (!Agni::valid_build_name(cs.m_Feature))
                {
                    return PackageError("PKG0001", k_Where + " feature must be a valid feature identifier");
                }
            }
            else if (k_K == "symbol_prefix")
            {
                auto s = k_TextOf(entry, k_Where + " symbol_prefix");
                if (!s)
                {
                    return std::unexpected(s.error());
                }
                cs.m_SymbolPrefix = std::move(*s);
                if (cs.m_SymbolPrefix.size() > 64 || !ValidCSymbol(cs.m_SymbolPrefix))
                {
                    return PackageError("PKG0001", k_Where + " symbol_prefix must be a valid C identifier (<= 64)");
                }
            }
            else
            {
                return PackageError("PKG0001", k_Where +
                                                   " supports only typed fields (raw compiler "
                                                   "flags and unknown key '" +
                                                   ShownKey(k_K) + "' are forbidden)");
            }
        }
        if (cs.m_Git.empty() != cs.m_Rev.empty())
        {
            return PackageError("PKG0001", k_Where + " git and rev must be specified together");
        }
        if (!cs.m_Git.empty() && !cs.m_Path.empty())
        {
            return PackageError("PKG0001", k_Where + " cannot specify both git and path");
        }
        if (cs.m_Git.empty() && !cs.m_Subdir.empty())
        {
            return PackageError("PKG0001", k_Where + " subdir is only valid with git");
        }
        if (cs.m_Files.empty())
        {
            return PackageError("PKG0001", k_Where + " requires at least one entry in files");
        }
        if (!cs.m_StdVer.empty())
        {
            if (cs.m_Lang == "c" && cs.m_StdVer != "c99" && cs.m_StdVer != "c11" && cs.m_StdVer != "c17" &&
                cs.m_StdVer != "c23")
            {
                return PackageError("PKG0001", k_Where + " std for C must be one of c99, c11, c17, c23");
            }
            if (cs.m_Lang == "c++" && cs.m_StdVer != "c++17" && cs.m_StdVer != "c++20")
            {
                return PackageError("PKG0001", k_Where + " std for C++ must be one of c++17, c++20");
            }
        }
        if (!cs.m_Module.empty() && cs.m_Headers.empty())
        {
            return PackageError("PKG0001", k_Where + " module requires at least one header in headers");
        }
        result.emplace(k_Name, std::move(cs));
    }
    return result;
}

} // namespace Agni::Project::Internal

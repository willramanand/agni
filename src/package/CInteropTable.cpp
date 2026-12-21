#include "package/CInteropTable.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/LinkInputs.hpp"
#include "package/PanicPolicy.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;

auto CInteropFromToml(const toml::node& node, bool isRoot) -> std::expected<CInteropSpec, Error>
{
    const auto* rootTable = node.as_table();
    if (!rootTable)
    {
        return PackageError("PKG0001", "[c-interop] must be a table");
    }
    size_t totalBytes = 0;
    const auto k_TextOf = [&](const toml::node& value, const std::string& where) -> std::expected<std::string, Error>
    {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty())
        {
            return PackageError("PKG0001", where + " must be a non-empty string");
        }
        const auto& s = entry->get();
        if (!std::all_of(s.begin(), s.end(),
                         [](unsigned char c)
                         {
                             return c >= 0x20 && c < 0x7f;
                         }))
        {
            return PackageError("PKG0001", where + " must contain printable ASCII only");
        }
        totalBytes += s.size();
        if (totalBytes > k_MaxCImportTotalBytes)
        {
            return PackageError("PKG0001", "[c-interop] strings exceed " + std::to_string(k_MaxCImportTotalBytes) +
                                               " bytes together");
        }
        return s;
    };
    const auto k_ListOf = [&](const toml::node& value, const std::string& where,
                              size_t limit) -> std::expected<const toml::array*, Error>
    {
        const auto* list = value.as_array();
        if (!list)
        {
            return PackageError("PKG0001", where + " must be an array of strings");
        }
        if (list->size() > limit)
        {
            return PackageError("PKG0001", where + " holds at most " + std::to_string(limit) + " entries");
        }
        return list;
    };
    const auto k_CheckInteropPath = [&](const std::string& raw, const std::string& where) -> std::expected<void, Error>
    {
        if (raw.size() > 4096)
        {
            return PackageError("PKG0001", where + " path exceeds 4096 bytes");
        }
        if (raw.starts_with("${"))
        {
            if (!isRoot)
            {
                return PackageError("PKG0001", where + ": ${ENV} path roots are restricted to the root package");
            }
            const size_t k_Close = raw.find('}');
            if (k_Close == std::string::npos || k_Close == 2)
            {
                return PackageError("PKG0001", where + ": malformed ${ENV} path syntax");
            }
            const std::string_view k_EnvName = std::string_view(raw).substr(2, k_Close - 2);
            if (!ValidCSymbol(k_EnvName))
            {
                return PackageError("PKG0001", where + ": invalid environment variable name in ${ENV}");
            }
            const std::string_view k_Rest = std::string_view(raw).substr(k_Close + 1);
            if (!k_Rest.empty())
            {
                if (k_Rest.front() != '/')
                {
                    return PackageError("PKG0001", where + ": ${ENV} sub-path must use '/' separator");
                }
                const std::string_view k_Sub = k_Rest.substr(1);
                if (k_Sub.find('\\') != std::string_view::npos || k_Sub.find(':') != std::string_view::npos)
                {
                    return PackageError("PKG0001", where + ": ${ENV} sub-path contains invalid characters");
                }
                const Fs::path k_Rel{std::string(k_Sub)};
                for (const auto& seg : k_Rel)
                {
                    if (seg == "..")
                    {
                        return PackageError("PKG0001", where + ": ${ENV} sub-path cannot contain "
                                                               "'..'");
                    }
                }
            }
            return {};
        }
        if (raw.find("${") != std::string::npos)
        {
            return PackageError("PKG0001", where + ": ${ENV} interpolation is only valid at path start");
        }
        if (raw.front() == '/' || raw.front() == '\\' || raw.front() == '-' || raw.find('\\') != std::string::npos ||
            raw.find(':') != std::string::npos)
        {
            return PackageError("PKG0001", where + " must be a package-relative path");
        }
        for (const auto& seg : Fs::path(raw))
        {
            if (seg == "..")
            {
                return PackageError("PKG0001", where + " path cannot contain '..'");
            }
        }
        return {};
    };
    const auto k_CheckHeaderSpec = [&](const std::string& raw, const std::string& where) -> std::expected<void, Error>
    {
        if (raw.size() > 512)
        {
            return PackageError("PKG0001", where + " header specifier exceeds 512 bytes");
        }
        std::string_view inner = raw;
        if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
        {
            inner = inner.substr(1, inner.size() - 2);
        }
        if (inner.empty() || inner.front() == '/' || inner.front() == '\\' ||
            inner.find('\\') != std::string_view::npos || inner.find(':') != std::string_view::npos ||
            inner.find('<') != std::string_view::npos || inner.find('>') != std::string_view::npos)
        {
            return PackageError("PKG0001", where + " invalid header specifier");
        }
        for (const auto& seg : Fs::path(std::string(inner)))
        {
            if (seg == "." || seg == "..")
            {
                return PackageError("PKG0001", where + " header specifier cannot contain '.' or '..'");
            }
        }
        return {};
    };
    const auto k_StemAlias = [&](const std::string& raw, const std::string& where) -> std::expected<std::string, Error>
    {
        std::string_view inner = raw;
        if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
        {
            inner = inner.substr(1, inner.size() - 2);
        }
        const std::string k_Stem = Fs::path(std::string(inner)).stem().string();
        std::string alias;
        alias.reserve(k_Stem.size());
        for (const char k_C : k_Stem)
        {
            const bool k_Alnum = (k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9');
            alias.push_back((k_Alnum || k_C == '_') ? k_C : '_');
        }
        if (!CImportIdentifier(alias))
        {
            return PackageError("PKG0001", where + " derived header alias '" + ShownKey(alias) +
                                               "' is not a valid Agni identifier");
        }
        return alias;
    };
    const auto k_CanonicalTargetKey = [&](std::string_view raw,
                                          const std::string& where) -> std::expected<std::string, Error>
    {
        if (const auto* t = find_target(raw))
        {
            return std::string(t->name);
        }
        for (const auto& desc : target_descriptions())
        {
            if (desc.llvm_triple == raw)
            {
                return std::string(desc.name);
            }
        }
        return PackageError("PKG0001", where + " unknown target '" + ShownKey(raw) + "'");
    };
    const auto k_ParseConfigFields =
        [&](const toml::table& tbl, const std::string& where, bool allowSubtables, CInteropConfig& out,
            CInteropSpec* specRoot, std::map<std::string, CInteropConfig>* subTargets) -> std::expected<void, Error>
    {
        for (const auto& [field, value] : tbl)
        {
            const auto k_K = field.str();
            if (k_K == "include_dirs" || k_K == "include")
            {
                const auto k_List = k_ListOf(value, where + " " + std::string(k_K), k_MaxCImportIncludes);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_S = k_TextOf(item, where + " " + std::string(k_K));
                    if (!k_S)
                    {
                        return std::unexpected(k_S.error());
                    }
                    if (auto ok = k_CheckInteropPath(*k_S, where + " " + std::string(k_K)); !ok)
                    {
                        return ok;
                    }
                    out.m_IncludeDirs.push_back(*k_S);
                }
            }
            else if (k_K == "system_includes" || k_K == "system_include")
            {
                const auto k_List = k_ListOf(value, where + " " + std::string(k_K), k_MaxCImportIncludes);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_S = k_TextOf(item, where + " " + std::string(k_K));
                    if (!k_S)
                    {
                        return std::unexpected(k_S.error());
                    }
                    if (auto ok = k_CheckInteropPath(*k_S, where + " " + std::string(k_K)); !ok)
                    {
                        return ok;
                    }
                    out.m_SystemIncludes.push_back(*k_S);
                }
            }
            else if (k_K == "defines" || k_K == "define")
            {
                const auto k_List = k_ListOf(value, where + " " + std::string(k_K), k_MaxCImportDefines);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_Def = k_TextOf(item, where + " " + std::string(k_K));
                    if (!k_Def)
                    {
                        return std::unexpected(k_Def.error());
                    }
                    const auto k_Eq = k_Def->find('=');
                    if (k_Def->size() > k_MaxCImportDefineBytes ||
                        !ValidCSymbol(std::string_view(*k_Def).substr(0, k_Eq)))
                    {
                        return PackageError("PKG0001", where + " defines must be NAME or NAME=VALUE with "
                                                               "valid C identifier");
                    }
                    out.m_Defines.push_back(*k_Def);
                }
            }
            else if (k_K == "libs")
            {
                const auto k_List = k_ListOf(value, where + " libs", max_link_libraries);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_Lib = k_TextOf(item, where + " libs");
                    if (!k_Lib)
                    {
                        return std::unexpected(k_Lib.error());
                    }
                    if (!valid_link_library(*k_Lib) || k_Lib->find("..") != std::string::npos)
                    {
                        return PackageError("PKG0001", where + " libs must be bare library names");
                    }
                    out.m_Libs.push_back(*k_Lib);
                }
            }
            else if (k_K == "library_dirs" || k_K == "library-dirs")
            {
                const auto k_List = k_ListOf(value, where + " " + std::string(k_K), k_MaxLibraryDirs);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_S = k_TextOf(item, where + " " + std::string(k_K));
                    if (!k_S)
                    {
                        return std::unexpected(k_S.error());
                    }
                    if (auto ok = k_CheckInteropPath(*k_S, where + " " + std::string(k_K)); !ok)
                    {
                        return ok;
                    }
                    out.m_LibraryDirs.push_back(*k_S);
                }
            }
            else if (k_K == "pkg_config" || k_K == "pkg-config")
            {
                if (!isRoot)
                {
                    return PackageError("PKG0001", where + ": pkg_config is restricted to the root package");
                }
                const auto k_List = k_ListOf(value, where + " " + std::string(k_K), 64);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_Pkg = k_TextOf(item, where + " " + std::string(k_K));
                    if (!k_Pkg)
                    {
                        return std::unexpected(k_Pkg.error());
                    }
                    if (k_Pkg->size() > 256 || k_Pkg->front() == '-')
                    {
                        return PackageError("PKG0001", where + " pkg_config entry cannot start with '-'");
                    }
                    out.m_PkgConfig.push_back(*k_Pkg);
                }
            }
            else if (k_K == "overlay")
            {
                const auto k_Ov = k_TextOf(value, where + " overlay");
                if (!k_Ov)
                {
                    return std::unexpected(k_Ov.error());
                }
                if (auto ok = k_CheckInteropPath(*k_Ov, where + " overlay"); !ok)
                {
                    return ok;
                }
                out.m_Overlay = *k_Ov;
            }
            else if (k_K == "clang_builtins" || k_K == "clang-builtins")
            {
                const auto* flag = value.as_boolean();
                if (!flag)
                {
                    return PackageError("PKG0001", where + " clang_builtins must be true or false");
                }
                out.m_ClangBuiltins = flag->get();
            }
            else if (k_K == "strip_prefix" || k_K == "strip-prefix")
            {
                const auto k_Prefix = k_TextOf(value, where + " strip_prefix");
                if (!k_Prefix)
                {
                    return std::unexpected(k_Prefix.error());
                }
                if (k_Prefix->size() > 255 || !ValidCSymbol(*k_Prefix))
                {
                    return PackageError("PKG0001", where + " strip_prefix must be an ASCII C identifier");
                }
                out.m_StripPrefix = *k_Prefix;
            }
            else if (k_K == "dylib_table" || k_K == "dylib-table")
            {
                const auto k_Dylib = k_TextOf(value, where + " dylib_table");
                if (!k_Dylib)
                {
                    return std::unexpected(k_Dylib.error());
                }
                if (k_Dylib->size() > 255 || !CImportIdentifier(*k_Dylib))
                {
                    return PackageError("PKG0001", where + " dylib_table must be an ASCII identifier");
                }
                out.m_DylibTable = *k_Dylib;
            }
            else if (k_K == "headers")
            {
                if (const auto* arr = value.as_array())
                {
                    if (arr->size() > k_MaxCImports)
                    {
                        return PackageError("PKG0001", where + " headers holds at most " +
                                                           std::to_string(k_MaxCImports) + " entries");
                    }
                    for (const auto& item : *arr)
                    {
                        const auto k_H = k_TextOf(item, where + " headers");
                        if (!k_H)
                        {
                            return std::unexpected(k_H.error());
                        }
                        if (auto ok = k_CheckHeaderSpec(*k_H, where + " headers"); !ok)
                        {
                            return ok;
                        }
                        const auto k_Alias = k_StemAlias(*k_H, where + " headers");
                        if (!k_Alias)
                        {
                            return std::unexpected(k_Alias.error());
                        }
                        if (!out.m_Headers.emplace(*k_Alias, *k_H).second)
                        {
                            std::string msg = where;
                            msg += " headers derives duplicate alias '";
                            msg += *k_Alias;
                            msg += '\'';
                            return PackageError("PKG0001", msg);
                        }
                    }
                }
                else if (const auto* htbl = value.as_table())
                {
                    if (htbl->size() > k_MaxCImports)
                    {
                        return PackageError("PKG0001", where + " headers holds at most " +
                                                           std::to_string(k_MaxCImports) + " entries");
                    }
                    for (const auto& [hk, hv] : *htbl)
                    {
                        const std::string k_Alias(hk.str());
                        if (!CImportIdentifier(k_Alias))
                        {
                            return PackageError("PKG0001", where + " headers alias must be an Agni identifier");
                        }
                        std::string fieldWhere = where;
                        fieldWhere += " headers.";
                        fieldWhere += k_Alias;
                        const auto k_H = k_TextOf(hv, fieldWhere);
                        if (!k_H)
                        {
                            return std::unexpected(k_H.error());
                        }
                        if (auto ok = k_CheckHeaderSpec(*k_H, fieldWhere); !ok)
                        {
                            return ok;
                        }
                        out.m_Headers.emplace(k_Alias, *k_H);
                    }
                }
                else
                {
                    return PackageError("PKG0001", where + " headers must be an array or table");
                }
            }
            else if (!allowSubtables && k_K == "header")
            {
                const auto k_H = k_TextOf(value, where + " header");
                if (!k_H)
                {
                    return std::unexpected(k_H.error());
                }
                if (auto ok = k_CheckHeaderSpec(*k_H, where + " header"); !ok)
                {
                    return ok;
                }
                out.m_Header = *k_H;
            }
            else if (!allowSubtables && k_K == "module")
            {
                const auto k_Mod = k_TextOf(value, where + " module");
                if (!k_Mod)
                {
                    return std::unexpected(k_Mod.error());
                }
                const auto k_Segs = CImportSegments(*k_Mod);
                if (k_Segs.size() < 2 || !std::all_of(k_Segs.begin(), k_Segs.end(), CImportIdentifier))
                {
                    return PackageError("PKG0001", where + " module must be identifiers joined by ::");
                }
                if (k_Segs.front() == "std" || k_Segs.front() == "crux" || k_Segs.front() == "agni")
                {
                    return PackageError("PKG0001", where + " module must not use reserved root");
                }
                out.m_Module = *k_Mod;
            }
            else if (k_K == "target" && (specRoot || subTargets))
            {
                const auto* ttbl = value.as_table();
                if (!ttbl)
                {
                    return PackageError("PKG0001", where + ".target must be a table of target tables");
                }
                (void)ttbl; // handled in target pass below
            }
            else if (allowSubtables && value.is_table())
            {
                // handled as named sub-table below
            }
            else
            {
                return PackageError("PKG0001", where + " unsupported key: " + ShownKey(k_K));
            }
        }
        return {};
    };
    const auto k_ParseTargetMap = [&](const toml::table& parent, const std::string& parentWhere,
                                      std::map<std::string, CInteropConfig>& dest) -> std::expected<void, Error>
    {
        if (!parent.contains("target"))
        {
            return {};
        }
        const auto* ttbl = parent["target"].as_table();
        for (const auto& [tk, tv] : *ttbl)
        {
            const auto k_Tkey = k_CanonicalTargetKey(tk.str(), parentWhere + ".target");
            if (!k_Tkey)
            {
                return std::unexpected(k_Tkey.error());
            }
            const auto* child = tv.as_table();
            std::string targetWhere = parentWhere;
            targetWhere += ".target.";
            targetWhere += *k_Tkey;
            if (!child)
            {
                return PackageError("PKG0001", targetWhere + " must be a table");
            }
            CInteropConfig cfg;
            if (auto ok = k_ParseConfigFields(*child, targetWhere, false, cfg, nullptr, nullptr); !ok)
            {
                return ok;
            }
            dest.emplace(*k_Tkey, std::move(cfg));
        }
        return {};
    };

    CInteropSpec spec;
    spec.m_Present = true;
    if (auto ok = k_ParseConfigFields(*rootTable, "[c-interop]", true, spec.m_Base, &spec, nullptr); !ok)
    {
        return std::unexpected(ok.error());
    }
    if (auto ok = k_ParseTargetMap(*rootTable, "[c-interop]", spec.m_Targets); !ok)
    {
        return std::unexpected(ok.error());
    }
    for (const auto& [k, v] : *rootTable)
    {
        if (!v.is_table() || k.str() == "target" || k.str() == "headers")
        {
            continue;
        }
        const std::string k_Name(k.str());
        if (!CImportIdentifier(k_Name))
        {
            return PackageError("PKG0001", "[c-interop." + ShownKey(k_Name) + "] must be an ASCII identifier");
        }
        if (spec.m_Named.size() >= k_MaxCImports)
        {
            return PackageError("PKG0001",
                                "[c-interop] holds at most " + std::to_string(k_MaxCImports) + " sub-tables");
        }
        const std::string k_SubWhere = "[c-interop." + k_Name + "]";
        CInteropConfig subCfg;
        std::map<std::string, CInteropConfig> subTmap;
        if (auto ok = k_ParseConfigFields(*v.as_table(), k_SubWhere, false, subCfg, nullptr, &subTmap); !ok)
        {
            return std::unexpected(ok.error());
        }
        if (auto ok = k_ParseTargetMap(*v.as_table(), k_SubWhere, subTmap); !ok)
        {
            return std::unexpected(ok.error());
        }
        spec.m_Named.emplace(k_Name, std::move(subCfg));
        if (!subTmap.empty())
        {
            spec.m_NamedTargets.emplace(k_Name, std::move(subTmap));
        }
    }
    return spec;
}

} // namespace Agni::Project::Internal

#include "package/Add.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/GraphChecks.hpp"
#include "package/LockFormat.hpp"
#include "package/LockWriter.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "package/Pins.hpp"
#include "package/Resolve.hpp"
#include "package/ResolveFresh.hpp"
#include "package/Workspace.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "registry_source.hpp"
#include "toml_include.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

auto TomlBasicString(std::string_view text) -> std::string
{
    std::string out = "\"";
    for (const char k_Ch : text)
    {
        const auto k_C = static_cast<unsigned char>(k_Ch);
        if (k_Ch == '\\')
        {
            out += "\\\\";
        }
        else if (k_Ch == '"')
        {
            out += "\\\"";
        }
        else if (k_Ch == '\b')
        {
            out += "\\b";
        }
        else if (k_Ch == '\f')
        {
            out += "\\f";
        }
        else if (k_Ch == '\n')
        {
            out += "\\n";
        }
        else if (k_Ch == '\r')
        {
            out += "\\r";
        }
        else if (k_Ch == '\t')
        {
            out += "\\t";
        }
        else if (k_C < 0x20 || k_C == 0x7f)
        {
            static constexpr char k_Hex[] = "0123456789ABCDEF";
            out += "\\u00";
            out.push_back(k_Hex[(static_cast<unsigned>(k_C) >> 4U) & 0xfU]);
            out.push_back(k_Hex[static_cast<unsigned>(k_C) & 0xfU]);
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    out.push_back('"');
    return out;
}

auto FormatInlineDependency(const toml::table& entry) -> std::string
{
    if (!entry.contains("path") && !entry.contains("git"))
    {
        const auto k_Ver = entry["version"].value<std::string>();
        if (k_Ver && !entry.contains("registry") && !entry.contains("package"))
        {
            return TomlBasicString(*k_Ver);
        }
    }
    std::string out = "{ ";
    bool first = true;
    const auto k_AppendStr = [&](std::string_view key)
    {
        if (const auto k_Val = entry[key].value<std::string>())
        {
            if (!first)
            {
                out += ", ";
            }
            first = false;
            out += std::string(key) + " = " + TomlBasicString(*k_Val);
        }
    };
    if (entry.contains("path"))
    {
        k_AppendStr("path");
    }
    else if (entry.contains("git"))
    {
        k_AppendStr("git");
        k_AppendStr("rev");
        k_AppendStr("tag");
        k_AppendStr("branch");
        k_AppendStr("version");
        k_AppendStr("subdir");
        k_AppendStr("package");
    }
    else
    {
        k_AppendStr("version");
        k_AppendStr("registry");
        k_AppendStr("package");
    }
    out += " }";
    return out;
}

auto UpdateManifestDependency(const Fs::path& manifestPath, const std::string& alias, const toml::table& entry)
    -> std::expected<std::string, Error>
{
    const auto k_RawRead = ReadBounded(manifestPath, MetadataSizeLimit());
    if (k_RawRead.m_Status != BoundedRead::Status::Ok)
    {
        return PackageError("PKG0002", "cannot read package manifest: " + manifestPath.string());
    }
    const std::string& raw = k_RawRead.m_Text;
    const auto k_SkipInlineWs = [&](size_t pos)
    {
        while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t'))
        {
            ++pos;
        }
        return pos;
    };
    const auto k_LineEndFrom = [&](size_t pos)
    {
        while (pos < raw.size() && raw[pos] != '\n' && raw[pos] != '\r')
        {
            ++pos;
        }
        return pos;
    };
    const auto k_SkipLineBreak = [&](size_t pos)
    {
        if (pos < raw.size() && raw[pos] == '\r')
        {
            ++pos;
        }
        if (pos < raw.size() && raw[pos] == '\n')
        {
            ++pos;
        }
        return pos;
    };
    const auto k_SkipWsAndComments = [&](size_t pos)
    {
        while (pos < raw.size())
        {
            const char k_C = raw[pos];
            if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n')
            {
                ++pos;
            }
            else if (k_C == '#')
            {
                pos = k_SkipLineBreak(k_LineEndFrom(pos));
            }
            else
            {
                break;
            }
        }
        return pos;
    };
    const auto k_SkipString = [&](size_t pos)
    {
        if (pos + 2 < raw.size() && raw.compare(pos, 3, "\"\"\"") == 0)
        {
            pos += 3;
            while (pos < raw.size())
            {
                if (raw[pos] == '\\' && pos + 1 < raw.size())
                {
                    pos += 2;
                    continue;
                }
                if (raw.compare(pos, 3, "\"\"\"") == 0)
                {
                    pos += 3;
                    for (int extra = 0; extra < 2 && pos < raw.size() && raw[pos] == '"'; ++extra, ++pos)
                    {
                    }
                    return pos;
                }
                ++pos;
            }
            return raw.size();
        }
        if (pos + 2 < raw.size() && raw.compare(pos, 3, "'''") == 0)
        {
            pos += 3;
            const auto k_Close = raw.find("'''", pos);
            if (k_Close == std::string::npos)
            {
                return raw.size();
            }
            pos = k_Close + 3;
            for (int extra = 0; extra < 2 && pos < raw.size() && raw[pos] == '\''; ++extra, ++pos)
            {
            }
            return pos;
        }
        const char k_Quote = raw[pos++];
        while (pos < raw.size())
        {
            if (k_Quote == '"' && raw[pos] == '\\' && pos + 1 < raw.size())
            {
                pos += 2;
                continue;
            }
            if (raw[pos] == k_Quote)
            {
                return pos + 1;
            }
            ++pos;
        }
        return raw.size();
    };
    const auto k_ParseKeyPart = [&](size_t& pos) -> std::optional<std::string>
    {
        pos = k_SkipInlineWs(pos);
        if (pos >= raw.size())
        {
            return std::nullopt;
        }
        if (raw[pos] == '"')
        {
            std::string key;
            ++pos;
            while (pos < raw.size() && raw[pos] != '"')
            {
                if (raw[pos] == '\\' && pos + 1 < raw.size())
                {
                    const char k_Esc = raw[++pos];
                    if (k_Esc == 'n')
                    {
                        key.push_back('\n');
                    }
                    else if (k_Esc == 'r')
                    {
                        key.push_back('\r');
                    }
                    else if (k_Esc == 't')
                    {
                        key.push_back('\t');
                    }
                    else
                    {
                        key.push_back(k_Esc);
                    }
                    ++pos;
                }
                else
                {
                    key.push_back(raw[pos++]);
                }
            }
            if (pos >= raw.size() || raw[pos] != '"')
            {
                return std::nullopt;
            }
            ++pos;
            return key;
        }
        if (raw[pos] == '\'')
        {
            ++pos;
            const auto k_Close = raw.find('\'', pos);
            if (k_Close == std::string::npos)
            {
                return std::nullopt;
            }
            std::string key = raw.substr(pos, k_Close - pos);
            pos = k_Close + 1;
            return key;
        }
        const size_t k_Start = pos;
        while (pos < raw.size())
        {
            const char k_C = raw[pos];
            if ((k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') || k_C == '_' ||
                k_C == '-')
            {
                ++pos;
            }
            else
            {
                break;
            }
        }
        if (pos == k_Start)
        {
            return std::nullopt;
        }
        return raw.substr(k_Start, pos - k_Start);
    };
    const auto k_ParseDottedKey = [&](size_t& pos, char stopChar) -> std::optional<std::vector<std::string>>
    {
        std::vector<std::string> parts;
        for (;;)
        {
            auto part = k_ParseKeyPart(pos);
            if (!part)
            {
                return std::nullopt;
            }
            parts.push_back(std::move(*part));
            pos = k_SkipInlineWs(pos);
            if (pos < raw.size() && raw[pos] == '.')
            {
                ++pos;
                continue;
            }
            if (pos < raw.size() && raw[pos] == stopChar)
            {
                return parts;
            }
            return std::nullopt;
        }
    };

    bool atRoot = true;
    bool inDeps = false;
    bool foundDeps = false;
    size_t lastDepLineEnd = 0;
    std::optional<std::pair<size_t, size_t>> matchedSpan;

    for (size_t pos = k_SkipWsAndComments(0); pos < raw.size(); pos = k_SkipWsAndComments(pos))
    {
        if (raw[pos] == '[')
        {
            atRoot = false;
            const bool k_IsArray = pos + 1 < raw.size() && raw[pos + 1] == '[';
            size_t k = pos + (k_IsArray ? 2 : 1);
            const auto k_Parts = k_ParseDottedKey(k, ']');
            const size_t k_LineEnd = k_LineEndFrom(k);
            const size_t k_AfterNl = k_SkipLineBreak(k_LineEnd);
            if (!k_IsArray && k_Parts && k_Parts->size() == 1 && (*k_Parts)[0] == "dependencies")
            {
                inDeps = true;
                foundDeps = true;
                lastDepLineEnd = k_LineEnd;
            }
            else
            {
                if (k_Parts && k_Parts->size() >= 2 && (*k_Parts)[0] == "dependencies" && (*k_Parts)[1] == alias)
                {
                    return PackageError("PKG0001", "cannot update [dependencies." + alias +
                                                       "] subtable; use an inline table under [dependencies]");
                }
                inDeps = false;
            }
            pos = k_AfterNl;
            continue;
        }

        const size_t k_StmtStart = pos;
        size_t k = pos;
        const auto k_Parts = k_ParseDottedKey(k, '=');
        if (!k_Parts)
        {
            pos = k_SkipLineBreak(k_LineEndFrom(pos));
            continue;
        }
        ++k; // skip '='
        k = k_SkipInlineWs(k);
        int braceDepth = 0;
        int bracketDepth = 0;
        size_t valueEnd = k;
        while (k < raw.size())
        {
            const char k_C = raw[k];
            if (k_C == '"' || k_C == '\'')
            {
                k = k_SkipString(k);
                valueEnd = k;
                continue;
            }
            if (k_C == '{')
            {
                ++braceDepth;
                ++k;
                valueEnd = k;
                continue;
            }
            if (k_C == '}' && braceDepth > 0)
            {
                --braceDepth;
                ++k;
                valueEnd = k;
                continue;
            }
            if (k_C == '[')
            {
                ++bracketDepth;
                ++k;
                valueEnd = k;
                continue;
            }
            if (k_C == ']' && bracketDepth > 0)
            {
                --bracketDepth;
                ++k;
                valueEnd = k;
                continue;
            }
            if (k_C == '#')
            {
                if (braceDepth > 0 || bracketDepth > 0)
                {
                    k = k_SkipLineBreak(k_LineEndFrom(k));
                    continue;
                }
                break;
            }
            if (k_C == '\r' || k_C == '\n')
            {
                if (braceDepth > 0 || bracketDepth > 0)
                {
                    ++k;
                    continue;
                }
                break;
            }
            ++k;
            if (k_C != ' ' && k_C != '\t')
            {
                valueEnd = k;
            }
        }
        const size_t k_LineEnd = k_LineEndFrom(k);
        const size_t k_AfterNl = k_SkipLineBreak(k_LineEnd);
        if (atRoot && k_Parts->size() >= 2 && (*k_Parts)[0] == "dependencies" && (*k_Parts)[1] == alias)
        {
            return PackageError("PKG0001", "cannot update dotted key dependencies." + alias +
                                               "; use an inline table under [dependencies]");
        }
        if (inDeps)
        {
            lastDepLineEnd = k_LineEnd;
            if ((*k_Parts)[0] == alias)
            {
                if (k_Parts->size() > 1)
                {
                    return PackageError("PKG0001", "cannot update dotted dependency key " + alias +
                                                       ".*; use an inline table under "
                                                       "[dependencies]");
                }
                matchedSpan = {k_StmtStart, valueEnd};
            }
        }
        pos = k_AfterNl;
    }

    const std::string k_Nl = raw.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    const std::string k_Formatted = alias + " = " + FormatInlineDependency(entry);
    std::string updated;
    if (matchedSpan)
    {
        updated = raw.substr(0, matchedSpan->first) + k_Formatted + raw.substr(matchedSpan->second);
    }
    else if (foundDeps)
    {
        updated = raw.substr(0, lastDepLineEnd) + k_Nl + k_Formatted + raw.substr(lastDepLineEnd);
    }
    else
    {
        updated = raw;
        if (!updated.empty() && updated.back() != '\n')
        {
            updated += k_Nl;
        }
        if (!updated.empty() && !updated.ends_with("\n\n") && !updated.ends_with("\r\n\r\n"))
        {
            updated += k_Nl;
        }
        updated += "[dependencies]" + k_Nl + k_Formatted + k_Nl;
    }
    if (const auto k_Parsed = TryParseToml(updated); !k_Parsed)
    {
        return PackageError("PKG0001", "cannot update manifest dependencies without corrupting TOML "
                                       "structure");
    }
    return updated;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto TryAddDependency(const Fs::path& root, const std::string& alias, const AddSource& source, bool locked,
                      bool offline, const Fs::path& logicalRoot) -> std::expected<void, Error>
{
    if (auto ok = Internal::RequireDependencyAlias(alias); !ok)
    {
        return ok;
    }
    const Fs::path k_EffLogicalRoot =
        logicalRoot.empty() ? Internal::NormalizeLogical(root) : Internal::NormalizeLogical(logicalRoot);
    const auto k_Scope = Internal::FindLockScope(root, k_EffLogicalRoot);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    if (auto ok = Internal::RefuseVirtualRoot(*k_Scope, root, "add"); !ok)
    {
        return ok;
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    const auto k_ManifestPath = Internal::RequiredManifestIn(root);
    const bool k_FromGit = !source.m_Git.empty();
    const bool k_FromRegistry = source.m_IsRegistry;
    const int k_GitSelectors = (!source.m_Rev.empty() ? 1 : 0) + (!source.m_Tag.empty() ? 1 : 0) +
                               (!source.m_Branch.empty() ? 1 : 0) + (!source.m_Version.empty() ? 1 : 0);
    if (!k_FromRegistry && k_FromGit == !source.m_Path.empty())
    {
        return Internal::PackageError("PKG0001", "add requires an alias and either --path DIRECTORY, --git URL "
                                                 "[--rev H | --tag T | --branch B | --version V], or a registry "
                                                 "package");
    }
    if (k_FromRegistry && (k_FromGit || !source.m_Path.empty()))
    {
        return Internal::PackageError("PKG0001", "add cannot combine registry package with --path or --git");
    }
    if (k_FromGit && k_GitSelectors != 1)
    {
        return Internal::PackageError("PKG0001", "add --git requires exactly one of --rev, --tag, "
                                                 "--branch, or --version");
    }
    if (k_FromGit && !source.m_Subdir.empty() && !source.m_Package.empty())
    {
        return Internal::PackageError("PKG0001", "add --git cannot combine --subdir and --package");
    }
    if (!k_FromGit && !k_FromRegistry && (k_GitSelectors != 0 || !source.m_Subdir.empty() || !source.m_Package.empty()))
    {
        return Internal::PackageError("PKG0001", "add --rev, --tag, --branch, --version, --subdir, "
                                                 "and --package require "
                                                 "--git");
    }
    Fs::path selected;
    toml::table entry;
    if (k_FromRegistry)
    {
        const std::string k_PkgName = source.m_Package.empty() ? alias : source.m_Package;
        if (!valid_registry_package_name(k_PkgName))
        {
            return Internal::PackageError("PKG0001",
                                          "add registry package name is invalid: " + Internal::ShownKey(k_PkgName));
        }
        const auto k_RegCfg = try_resolve_registry_config(k_Scope->m_Root, source.m_Registry, offline, !offline);
        if (!k_RegCfg)
        {
            return std::unexpected(k_RegCfg.error());
        }
        std::string reqVer = source.m_Version;
        if (reqVer.empty())
        {
            const auto k_Versions = try_fetch_sparse_index(*k_RegCfg, k_PkgName, offline);
            if (!k_Versions)
            {
                return std::unexpected(k_Versions.error());
            }
            std::optional<SemVer> bestSv;
            std::string bestStr;
            for (const auto& v : *k_Versions)
            {
                if (v.yanked)
                {
                    continue;
                }
                const auto k_Sv = parse_semver(v.vers);
                if (k_Sv && (!bestSv || *k_Sv > *bestSv))
                {
                    bestSv = *k_Sv;
                    bestStr = v.vers;
                }
            }
            if (!bestSv)
            {
                return Internal::PackageError("PKG0002", "no non-yanked versions available for registry package '" +
                                                             k_PkgName + "' in " + k_RegCfg->canonical_url);
            }
            reqVer = "^" + bestStr;
        }
        else if (!valid_semver_req(reqVer))
        {
            return Internal::PackageError("PKG0001", "add registry version must be a valid semver requirement");
        }
        entry.insert("version", reqVer);
        if (!source.m_Registry.empty())
        {
            entry.insert("registry", source.m_Registry);
        }
        if (k_PkgName != alias)
        {
            entry.insert("package", k_PkgName);
        }
    }
    else if (k_FromGit)
    {
        // Untrusted URL / selectors: the same checks as a manifest row, before
        // anything is written.
        if (!valid_git_url(source.m_Git))
        {
            return Internal::PackageError("PKG0001", "add --git takes an https://, ssh://, file://, or user@host:path "
                                                     "URL (<= 2048 bytes)");
        }
        entry = toml::table{{"git", source.m_Git}};
        if (!source.m_Rev.empty())
        {
            if (!valid_git_rev_spec(source.m_Rev))
            {
                return Internal::PackageError("PKG0001", "add --rev takes a 7- to 64-digit lower-case hex commit hash");
            }
            entry.insert("rev", source.m_Rev);
        }
        else if (!source.m_Tag.empty())
        {
            if (!valid_git_ref(source.m_Tag))
            {
                return Internal::PackageError("PKG0001", "add --tag takes 1..256 bytes of safe printable ASCII without "
                                                         "whitespace, '..', or leading '-'");
            }
            entry.insert("tag", source.m_Tag);
        }
        else if (!source.m_Branch.empty())
        {
            if (!valid_git_ref(source.m_Branch))
            {
                return Internal::PackageError("PKG0001",
                                              "add --branch takes 1..256 bytes of safe printable ASCII without "
                                              "whitespace, '..', or leading '-'");
            }
            entry.insert("branch", source.m_Branch);
        }
        else
        {
            if (!valid_semver_req(source.m_Version))
            {
                return Internal::PackageError("PKG0001",
                                              "add --version takes a valid semver requirement (1..256 bytes)");
            }
            entry.insert("version", source.m_Version);
        }
        if (!source.m_Subdir.empty())
        {
            if (!valid_git_subdir(source.m_Subdir))
            {
                return Internal::PackageError("PKG0001", "add --subdir takes a safe relative path (1..256 bytes)");
            }
            entry.insert("subdir", source.m_Subdir);
        }
        else if (!source.m_Package.empty())
        {
            if (!valid_git_package_name(source.m_Package))
            {
                return Internal::PackageError("PKG0001", "add --package takes a valid package name (1..256 bytes)");
            }
            entry.insert("package", source.m_Package);
        }
    }
    else
    {
        const Fs::path k_LogicalSelected = Internal::NormalizeLogical(source.m_Path);
        std::error_code ec;
        selected = Fs::weakly_canonical(k_LogicalSelected, ec);
        if (ec || !Fs::is_directory(selected, ec) || ec)
        {
            return Internal::PackageError("PKG0002", "local dependency is unavailable: " +
                                                         (ec ? k_LogicalSelected.string() : selected.string()));
        }
        const std::string k_DepPath = k_LogicalSelected.lexically_relative(k_EffLogicalRoot).empty()
                                          ? Internal::PortablePath(selected, root)
                                          : Internal::PortablePath(k_LogicalSelected, k_EffLogicalRoot);
        entry = toml::table{{"path", k_DepPath}};
    }
    auto manifest = Internal::ReadDocument(k_ManifestPath);
    if (!manifest)
    {
        return std::unexpected(manifest.error());
    }
    auto* dependencies = (*manifest)["dependencies"].as_table();
    if (!dependencies)
    {
        manifest->insert("dependencies", toml::table{});
        dependencies = (*manifest)["dependencies"].as_table();
    }
    if (const auto* existingNode = dependencies->get(alias))
    {
        bool same = false;
        if (k_FromRegistry)
        {
            const auto k_NewVer = entry["version"].value<std::string>().value_or("");
            const auto k_NewReg = entry["registry"].value<std::string>().value_or("");
            const auto k_NewPkg = entry["package"].value<std::string>().value_or("");
            if (const auto* s = existingNode->as_string())
            {
                same = k_NewReg.empty() && k_NewPkg.empty() && s->get() == k_NewVer;
            }
            else if (const auto* t = existingNode->as_table())
            {
                same = !t->contains("path") && !t->contains("git") &&
                       (*t)["version"].value<std::string>().value_or("") == k_NewVer &&
                       (*t)["registry"].value<std::string>().value_or("") == k_NewReg &&
                       (*t)["package"].value<std::string>().value_or("") == k_NewPkg;
            }
        }
        else if (const auto* existing = existingNode->as_table())
        {
            const auto k_OldPath = (*existing)["path"].value<std::string>();
            const auto k_OldGit = (*existing)["git"].value<std::string>();
            const auto k_OldRev = (*existing)["rev"].value<std::string>().value_or("");
            const auto k_OldTag = (*existing)["tag"].value<std::string>().value_or("");
            const auto k_OldBranch = (*existing)["branch"].value<std::string>().value_or("");
            const auto k_OldVersion = (*existing)["version"].value<std::string>().value_or("");
            const auto k_OldSubdir = (*existing)["subdir"].value<std::string>().value_or("");
            const auto k_OldPackage = (*existing)["package"].value<std::string>().value_or("");
            const auto k_OldResolved = [&]() -> Fs::path
            {
                if (!k_OldPath)
                {
                    return {};
                }
                const Fs::path k_Given(*k_OldPath);
                std::error_code ec;
                return Fs::weakly_canonical(k_Given.is_absolute() || k_Given.has_root_name() ||
                                                    k_Given.has_root_directory()
                                                ? k_Given
                                                : Internal::NormalizeLogical(k_EffLogicalRoot / k_Given),
                                            ec);
            };
            same = k_FromGit ? !k_OldPath && k_OldGit == source.m_Git && k_OldRev == source.m_Rev &&
                                   k_OldTag == source.m_Tag && k_OldBranch == source.m_Branch &&
                                   k_OldVersion == source.m_Version && k_OldSubdir == source.m_Subdir &&
                                   k_OldPackage == source.m_Package
                             : !k_OldGit && k_OldPath && k_OldResolved() == selected;
        }
        if (same)
        {
            auto resolved = TryResolve(root, locked, true, offline, k_EffLogicalRoot);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            return {};
        }
    }
    if (locked)
    {
        return Internal::PackageError("PKG0007", "add would change dependency resolution under "
                                                 "--locked; no files were modified");
    }
    std::optional<toml::table> existingLock;
    std::error_code ec;
    if (Fs::is_regular_file(k_Lock, ec) && !ec)
    {
        auto doc = Internal::ReadDocument(k_Lock);
        if (!doc)
        {
            return std::unexpected(doc.error());
        }
        if (auto ok = Internal::CheckLockFormat(*doc, k_Lock); !ok)
        {
            return std::unexpected(ok.error());
        }
        existingLock = std::move(*doc);
    }
    std::map<std::pair<std::string, std::string>, Internal::GitKeepPin> keptPins;
    std::map<std::pair<std::string, std::string>, Internal::RegistryKeepPin> keptRegPins;
    if (existingLock)
    {
        keptPins = Internal::ExtractLockPins(*existingLock, k_Scope->m_Root, k_Scope->m_LogicalRoot, root, alias,
                                             nullptr, &keptRegPins);
    }
    const auto k_ManifestText = Internal::UpdateManifestDependency(k_ManifestPath, alias, entry);
    if (!k_ManifestText)
    {
        return std::unexpected(k_ManifestText.error());
    }
    dependencies->insert_or_assign(alias, entry);
    const auto k_GitFetch = offline ? GitFetch::offline : GitFetch::allowed;
    auto candidate = Internal::ResolveFreshGraph(
        k_GitFetch, k_Scope->m_Root, &*manifest, k_Scope->m_Members, root, k_Scope->m_LogicalRoot,
        k_Scope->m_LogicalMembers, existingLock ? &keptPins : nullptr, existingLock ? &keptRegPins : nullptr);
    if (!candidate)
    {
        return std::unexpected(candidate.error());
    }
    if (auto ok = Internal::WritableMetadata(k_ManifestPath); !ok)
    {
        return ok;
    }
    if (auto ok = Internal::WritableMetadata(k_Lock); !ok)
    {
        return ok;
    }
    // Check both sizes before writing either, so a refusal leaves the pair
    // consistent.
    auto encodedLock = Internal::EncodeLock(*candidate);
    if (!encodedLock)
    {
        return std::unexpected(encodedLock.error());
    }
    auto freshLock = std::move(*encodedLock);
    if (existingLock)
    {
        freshLock = Internal::WithCImportRows(std::move(freshLock), *existingLock);
    }
    const auto k_LockText = Internal::FormatDocument(freshLock);
    if (auto ok = Internal::CheckMetadataSize(k_ManifestPath, *k_ManifestText); !ok)
    {
        return ok;
    }
    if (auto ok = Internal::CheckMetadataSize(k_Lock, k_LockText); !ok)
    {
        return ok;
    }
    // Both are staged before either is published; lock first, so a failed second
    // rename leaves the user-authored manifest exactly as it was.
    return Internal::WriteIfChanged({{k_Lock, k_LockText}, {k_ManifestPath, *k_ManifestText}});
}

auto TryUpdate(const Fs::path& root, const std::string& alias, bool offline, const Fs::path& logicalRoot)
    -> std::expected<Graph, Error>
{
    const auto k_GitFetch = offline ? GitFetch::offline : GitFetch::allowed;
    const auto k_Scope = Internal::FindLockScope(root, logicalRoot);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root);
    std::optional<toml::table> old;
    std::map<std::pair<std::string, std::string>, std::string> pinned;
    std::map<std::tuple<std::string, std::string, std::string>, std::pair<std::string, std::string>> pinnedReg;
    std::map<std::tuple<std::string, std::string, std::string>, std::string> oldTags;
    std::error_code ec;
    if (Fs::is_regular_file(k_Lock, ec) && !ec)
    {
        auto doc = Internal::ReadDocument(k_Lock);
        if (!doc)
        {
            return std::unexpected(doc.error());
        }
        if (auto ok = Internal::CheckLockFormat(*doc, k_Lock); !ok)
        {
            return std::unexpected(ok.error());
        }
        old = std::move(*doc);
        // The old lock is untrusted: validate every row strictly before using any
        // pin or warning text, and never echo untrusted values or open paths from
        // it.
        const auto* rows = (*old)["packages"].as_array();
        if (!rows)
        {
            return Internal::PackageError("PKG0007", "invalid locked packages metadata");
        }
        for (const auto& node : *rows)
        {
            const auto* row = node.as_table();
            if (!row)
            {
                return Internal::PackageError("PKG0007", "invalid locked package entry");
            }
            const auto k_Source = (*row)["source"].value<std::string>();
            if (!k_Source || (*k_Source != "path" && *k_Source != "git" && *k_Source != "registry"))
            {
                return Internal::PackageError("PKG0007", "invalid locked package source");
            }
            if (*k_Source == "registry")
            {
                const auto k_Reg = (*row)["registry"].value<std::string>();
                const auto k_Nm = (*row)["name"].value<std::string>();
                const auto k_Ver = (*row)["version"].value<std::string>();
                const auto k_Sha = (*row)["archive_sha256"].value<std::string>();
                const auto k_Sum = (*row)["checksum"].value<std::string>();
                if (!k_Reg || !k_Nm || !k_Ver || !k_Sha || !k_Sum || !valid_registry_url(*k_Reg) ||
                    !valid_registry_package_name(*k_Nm) || !parse_semver(*k_Ver) ||
                    !Internal::ValidLockChecksum(*k_Sha) || !Internal::ValidLockChecksum(*k_Sum))
                {
                    return Internal::PackageError("PKG0007", "invalid locked registry source");
                }
                pinnedReg.emplace(std::tuple{*k_Reg, *k_Nm, *k_Ver}, std::pair{*k_Sha, *k_Sum});
                continue;
            }
            if (*k_Source != "git")
            {
                continue;
            }
            const auto k_Git = (*row)["git"].value<std::string>();
            const auto k_Rev = (*row)["rev"].value<std::string>();
            const auto k_Sum = (*row)["checksum"].value<std::string>();
            if (!k_Git || !k_Rev || !k_Sum || !valid_git_url(*k_Git) || !valid_git_rev(*k_Rev) ||
                !Internal::ValidLockChecksum(*k_Sum))
            {
                return Internal::PackageError("PKG0007", "invalid locked git source");
            }
            std::string sub;
            if (row->contains("subdir"))
            {
                const auto k_ParsedSub = (*row)["subdir"].value<std::string>();
                if (!k_ParsedSub || !Internal::LockedSubdir(*k_ParsedSub))
                {
                    return Internal::PackageError("PKG0007", "invalid locked git subdirectory");
                }
                sub = *k_ParsedSub;
            }
            const auto k_Tags = Internal::ReadLockGitRefs(*row, "tag", "tags", "invalid locked git tag");
            if (!k_Tags)
            {
                return std::unexpected(k_Tags.error());
            }
            const auto k_Branches = Internal::ReadLockGitRefs(*row, "branch", "branches", "invalid locked git branch");
            if (!k_Branches)
            {
                return std::unexpected(k_Branches.error());
            }
            pinned.emplace(std::pair{*k_Git, *k_Rev}, *k_Sum);
            for (const auto& t : *k_Tags)
            {
                oldTags.emplace(std::tuple{*k_Git, sub, t}, *k_Rev);
            }
        }
    }
    std::map<std::pair<std::string, std::string>, Internal::GitKeepPin> keptPins;
    std::map<std::pair<std::string, std::string>, Internal::RegistryKeepPin> keptRegPins;
    if (!alias.empty())
    {
        if (auto ok = Internal::RefuseVirtualRoot(*k_Scope, root, "update ALIAS"); !ok)
        {
            return std::unexpected(ok.error());
        }
        const auto k_Manifest = Internal::ReadDocument(Internal::RequiredManifestIn(root));
        if (!k_Manifest)
        {
            return std::unexpected(k_Manifest.error());
        }
        const auto* depsTbl = (*k_Manifest)["dependencies"].as_table();
        const auto* depNode = depsTbl ? depsTbl->get(alias) : nullptr;
        if (!ValidAlias(alias) || !depNode)
        {
            return Internal::PackageError("PKG0001", "update names no dependency of the root package: " +
                                                         Internal::ShownKey(alias));
        }
        std::string lockedRev;
        if (old)
        {
            keptPins = Internal::ExtractLockPins(*old, k_Scope->m_Root, k_Scope->m_LogicalRoot, root, alias, &lockedRev,
                                                 &keptRegPins);
        }
        if (const auto* entry = depNode->as_table())
        {
            const auto k_Url = (*entry)["git"].value<std::string>();
            if (k_Url && !offline)
            {
                const auto k_ManifestRev = (*entry)["rev"].value<std::string>().value_or("");
                const std::string& discardRev = valid_git_rev(k_ManifestRev) ? k_ManifestRev : lockedRev;
                if (!discardRev.empty())
                {
                    if (auto ok = try_discard_git_checkout(*k_Url, discardRev); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
            }
        }
    }
    auto graph = Internal::ResolveFreshGraph(
        k_GitFetch, k_Scope->m_Root, nullptr, k_Scope->m_Members, {}, k_Scope->m_LogicalRoot, k_Scope->m_LogicalMembers,
        (!alias.empty() && old) ? &keptPins : nullptr, (!alias.empty() && old) ? &keptRegPins : nullptr);
    if (!graph)
    {
        return std::unexpected(graph.error());
    }
    if (old)
    {
        for (const auto& [k_Id, k_Package] : graph->m_Packages)
        {
            (void)k_Id;
            if (!k_Package.m_Registry.empty())
            {
                const auto k_FoundReg = pinnedReg.find({k_Package.m_Registry, k_Package.m_Name, k_Package.m_Version});
                if (k_FoundReg != pinnedReg.end() && (k_FoundReg->second.first != k_Package.m_ArchiveSha256 ||
                                                      k_FoundReg->second.second != k_Package.m_Checksum))
                {
                    return Internal::PackageError("PKG0007", "registry package content changed under locked version " +
                                                                 k_Package.m_Name + "@" + k_Package.m_Version);
                }
            }
            const auto k_Found = pinned.find({k_Package.m_Git, k_Package.m_Rev});
            if (!k_Package.m_Git.empty() && k_Found != pinned.end() && k_Found->second != k_Package.m_Checksum)
            {
                return Internal::PackageError("PKG0007", "git dependency content changed under its locked rev (history "
                                                         "rewritten or cache tampered); " +
                                                             k_Lock.filename().string() + " was not changed: " +
                                                             k_Package.m_Git + " " + k_Package.m_Rev);
            }
            if (!k_Package.m_Git.empty())
            {
                for (const auto& tag : k_Package.m_GitTags)
                {
                    if (const auto k_Prev = oldTags.find({k_Package.m_Git, k_Package.m_Subdir, tag});
                        k_Prev != oldTags.end() && k_Prev->second != k_Package.m_Rev)
                    {
                        graph->m_Warnings.push_back("git tag '" + tag + "' for " + k_Package.m_Git + " moved from " +
                                                    k_Prev->second + " to " + k_Package.m_Rev);
                    }
                }
            }
        }
    }
    auto encoded = Internal::EncodeLock(*graph);
    if (!encoded)
    {
        return std::unexpected(encoded.error());
    }
    auto fresh = std::move(*encoded);
    if (old)
    {
        fresh = Internal::WithCImportRows(std::move(fresh), *old);
    }
    if (auto ok = Internal::WriteMetadata(k_Lock, Internal::FormatDocument(fresh)); !ok)
    {
        return std::unexpected(ok.error());
    }
    auto warnings = std::move(graph->m_Warnings);
    Internal::MemberView(*graph, root, *k_Scope);
    graph->m_Warnings = std::move(warnings);
    return std::move(*graph);
}

} // namespace Agni::Project

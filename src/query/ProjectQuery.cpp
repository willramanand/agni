#include "query/ProjectQuery.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "DiagnosticRender.hpp"
#include "GitSource.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"
#include "doc/DocComment.hpp"
#include "doc/Model.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/Load.hpp"
#include "modules/SourcePlan.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/Features.hpp"
#include "package/LockFormat.hpp"
#include "package/Manifest.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "package/Resolve.hpp"
#include "package/Workspace.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "query/QueryTypes.hpp"
#include "query/SymbolExtract.hpp"
#include "query/SymbolModel.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "support/Fingerprint.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni::Query
{
namespace
{

namespace Fs = std::filesystem;

constexpr std::array<std::string_view, 3> k_InstructionFileNames = {
    "AGENTS.md",
    "CLAUDE.md",
    ".github/copilot-instructions.md",
};

constexpr std::array<std::string_view, 2> k_FormatterConfigFileNames = {
    ".agni-fmt.toml",
    "agni-fmt.toml",
};

auto ParseStrictLanguageMode(std::string_view text) noexcept -> std::optional<LanguageMode>
{
    if (text == "2026")
    {
        return LanguageMode::Beta2026;
    }
    if (text == "legacy")
    {
        return LanguageMode::Legacy;
    }
    return std::nullopt;
}

auto KnownTargetsText() -> std::string
{
    std::string out;
    for (const auto& desc : TargetDescriptions())
    {
        if (desc.m_Name == nullptr)
        {
            continue;
        }
        if (!out.empty())
        {
            out.append(", ");
        }
        out.append(desc.m_Name);
    }
    return out;
}

auto NormalizeSlashPath(std::string path) -> std::string
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

auto IsHostAbsolutePathString(const Fs::path& p) -> bool
{
    return p.is_absolute() || p.has_root_name() || p.has_root_directory();
}

auto AsciiLower(char c) noexcept -> char
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

auto IsAsciiAlpha(char c) noexcept -> bool
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

auto IsAsciiAlnum(char c) noexcept -> bool
{
    return IsAsciiAlpha(c) || (c >= '0' && c <= '9');
}

auto IsSanitizeDelimiter(char c) noexcept -> bool
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\'' || c == '"' || c == ')' || c == ']' ||
           c == '>' || c == ',' || c == ';';
}

auto IsUnixPathStartBoundary(std::string_view text, size_t pos) noexcept -> bool
{
    if (pos == 0)
    {
        return true;
    }
    const char k_Prev = text[pos - 1];
    return k_Prev == ' ' || k_Prev == '\t' || k_Prev == '\r' || k_Prev == '\n' || k_Prev == '\'' || k_Prev == '"' ||
           k_Prev == '(' || k_Prev == '[' || k_Prev == ':' || k_Prev == '=' || k_Prev == '<';
}

auto IsUnixPathChar(char c) noexcept -> bool
{
    return IsAsciiAlnum(c) || c == '.' || c == '_' || c == '-';
}

auto StartsWithCaseInsensitive(std::string_view text, size_t pos, std::string_view needle) noexcept -> bool
{
    if (pos + needle.size() > text.size())
    {
        return false;
    }
    for (size_t i = 0; i < needle.size(); ++i)
    {
        if (AsciiLower(text[pos + i]) != AsciiLower(needle[i]))
        {
            return false;
        }
    }
    return true;
}

auto MatchKnownPrefix(std::string_view text, size_t pos, std::string_view prefix) noexcept -> bool
{
    if (pos + prefix.size() > text.size())
    {
        return false;
    }
    if (pos > 0 && (IsAsciiAlnum(text[pos - 1]) || text[pos - 1] == '_'))
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        const char k_Tc = text[pos + i] == '\\' ? '/' : text[pos + i];
        const char k_Pc = prefix[i];
        if (i == 0 && prefix.size() >= 2 && prefix[1] == ':')
        {
            if (AsciiLower(k_Tc) != AsciiLower(k_Pc))
            {
                return false;
            }
        }
        else if (k_Tc != k_Pc)
        {
            return false;
        }
    }
    const size_t k_End = pos + prefix.size();
    if (k_End == text.size())
    {
        return true;
    }
    const char k_Next = text[k_End];
    return k_Next == '/' || k_Next == '\\' || k_Next == ':' || IsSanitizeDelimiter(k_Next);
}

auto SanitizeProjectText(std::string_view text, const Fs::path& root, const Fs::path& wsRoot) -> std::string
{
    if (text.empty())
    {
        return {};
    }

    std::vector<std::string> prefixes;
    const auto k_AddPrefix = [&](const Fs::path& p)
    {
        if (p.empty() || !IsHostAbsolutePathString(p))
        {
            return;
        }
        const auto k_PushUnique = [&](const Fs::path& candidate)
        {
            std::string s = NormalizeSlashPath(candidate.lexically_normal().generic_string());
            while (s.size() > 1 && s.back() == '/')
            {
                s.pop_back();
            }
            if (s.size() <= 3)
            {
                return;
            }
            if (std::find(prefixes.begin(), prefixes.end(), s) == prefixes.end())
            {
                prefixes.push_back(std::move(s));
            }
        };
        k_PushUnique(p);
        std::error_code ec;
        const Fs::path k_Canon = Fs::weakly_canonical(p, ec);
        if (!ec && !k_Canon.empty() && IsHostAbsolutePathString(k_Canon))
        {
            k_PushUnique(k_Canon);
        }
    };
    k_AddPrefix(wsRoot);
    k_AddPrefix(root);

    constexpr std::array<std::string_view, 5> k_UrlSchemes = {
        "https://", "http://", "ssh://", "git://", "file://",
    };

    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size())
    {
        // 1. Redact URLs and SCP-style git@ URLs (including embedded credentials).
        bool matchedUrl = false;
        for (const std::string_view k_Scheme : k_UrlSchemes)
        {
            if (StartsWithCaseInsensitive(text, i, k_Scheme))
            {
                size_t end = i + k_Scheme.size();
                while (end < text.size() && !IsSanitizeDelimiter(text[end]))
                {
                    ++end;
                }
                out.append("<url>");
                i = end;
                matchedUrl = true;
                break;
            }
        }
        if (matchedUrl)
        {
            continue;
        }
        if (StartsWithCaseInsensitive(text, i, "git@") &&
            (i == 0 || (!IsAsciiAlnum(text[i - 1]) && text[i - 1] != '_')))
        {
            size_t end = i + 4;
            while (end < text.size() && !IsSanitizeDelimiter(text[end]))
            {
                ++end;
            }
            out.append("<url>");
            i = end;
            continue;
        }

        // 2. Replace known wsRoot/root absolute prefixes with relative paths.
        bool matchedPrefix = false;
        for (const std::string& prefix : prefixes)
        {
            if (MatchKnownPrefix(text, i, prefix))
            {
                size_t next = i + prefix.size();
                if (next < text.size() && (text[next] == '/' || text[next] == '\\'))
                {
                    while (next < text.size() && (text[next] == '/' || text[next] == '\\'))
                    {
                        ++next;
                    }
                    const size_t k_RelStart = next;
                    while (next < text.size() && !IsSanitizeDelimiter(text[next]))
                    {
                        out.push_back(text[next] == '\\' ? '/' : text[next]);
                        ++next;
                    }
                    if (next == k_RelStart)
                    {
                        out.push_back('.');
                    }
                }
                else
                {
                    out.push_back('.');
                }
                i = next;
                matchedPrefix = true;
                break;
            }
        }
        if (matchedPrefix)
        {
            continue;
        }

        // 3. Redact generic Windows absolute paths (X:\... or X:/...) and UNC paths (\\...).
        const bool k_WinDrive = (i + 2 < text.size() && IsAsciiAlpha(text[i]) && text[i + 1] == ':' &&
                                 (text[i + 2] == '\\' || text[i + 2] == '/') &&
                                 (i == 0 || (!IsAsciiAlnum(text[i - 1]) && text[i - 1] != '_')));
        const bool k_WinUnc = (i + 2 < text.size() && text[i] == '\\' && text[i + 1] == '\\' &&
                               IsUnixPathStartBoundary(text, i) && IsUnixPathChar(text[i + 2]));
        if (k_WinDrive || k_WinUnc)
        {
            size_t end = i + (k_WinDrive ? 3 : 2);
            while (end < text.size() && !IsSanitizeDelimiter(text[end]))
            {
                ++end;
            }
            out.append("<path>");
            i = end;
            continue;
        }

        // 4. Redact generic Unix absolute paths (/...).
        if (text[i] == '/' && i + 1 < text.size() && IsUnixPathStartBoundary(text, i) && IsUnixPathChar(text[i + 1]))
        {
            size_t end = i + 1;
            while (end < text.size() && !IsSanitizeDelimiter(text[end]))
            {
                ++end;
            }
            out.append("<path>");
            i = end;
            continue;
        }

        out.push_back(text[i]);
        ++i;
    }
    return out;
}

auto RelativePosixPath(const Fs::path& path, const Fs::path& base) -> std::string
{
    if (path.empty())
    {
        return {};
    }
    if (!base.empty())
    {
        std::error_code ec;
        const Fs::path k_NormBase = Fs::weakly_canonical(base, ec);
        if (!ec)
        {
            ec.clear();
            const Fs::path k_NormPath = Fs::weakly_canonical(path, ec);
            if (!ec)
            {
                std::error_code relEc;
                const Fs::path k_Rel = Fs::relative(k_NormPath, k_NormBase, relEc);
                if (!relEc && !k_Rel.empty() && !IsHostAbsolutePathString(k_Rel))
                {
                    return NormalizeSlashPath(k_Rel.generic_string());
                }
            }
        }
        std::error_code relEc;
        const Fs::path k_LexRel = Fs::relative(path, base, relEc);
        if (!relEc && !k_LexRel.empty() && !IsHostAbsolutePathString(k_LexRel))
        {
            return NormalizeSlashPath(k_LexRel.generic_string());
        }
    }
    const Fs::path k_Normal = path.lexically_normal();
    if (!IsHostAbsolutePathString(k_Normal))
    {
        return NormalizeSlashPath(k_Normal.generic_string());
    }
    const Fs::path k_Filename = k_Normal.filename();
    if (!k_Filename.empty())
    {
        return NormalizeSlashPath(k_Filename.generic_string());
    }
    return "<path>";
}

auto JoinCsv(const std::vector<std::string>& items) -> std::string
{
    std::string out;
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i > 0)
        {
            out.push_back(',');
        }
        out.append(items[i]);
    }
    return out;
}

auto OptionalCauseCode(const Project::Error& err) -> std::optional<std::string>
{
    if (err.m_Code.empty())
    {
        return std::nullopt;
    }
    return err.m_Code;
}

auto MakeProjectErrorSnapshot(ProjectSnapshot snap, std::string code, std::string message,
                              std::optional<std::string> causeCode = std::nullopt,
                              std::vector<std::string> candidates = {}) -> ProjectSnapshot
{
    snap.m_Kind = ProjectSnapshot::Kind::Error;
    snap.m_Status = QueryStatus::Error;
    snap.m_Error = QueryError{
        .m_Code = std::move(code),
        .m_Message = std::move(message),
        .m_CauseCode = std::move(causeCode),
        .m_Candidates = std::move(candidates),
        .m_NextArgv = {},
    };
    return snap;
}

auto IsRegularFileNoThrow(const Fs::path& path) -> bool
{
    std::error_code ec;
    return Fs::is_regular_file(path, ec) && !ec;
}

auto IsDirectoryNoThrow(const Fs::path& path) -> bool
{
    std::error_code ec;
    return Fs::is_directory(path, ec) && !ec;
}

auto CollectRelativeFiles(const Fs::path& pkgRoot, const Fs::path& wsRoot, const auto& fileNames)
    -> std::vector<std::string>
{
    std::set<std::string> found;
    const Fs::path k_Base = wsRoot.empty() ? pkgRoot : wsRoot;
    const auto k_CheckRoot = [&](const Fs::path& dir)
    {
        if (dir.empty())
        {
            return;
        }
        for (const std::string_view k_Name : fileNames)
        {
            const Fs::path k_Candidate = dir / k_Name;
            if (IsRegularFileNoThrow(k_Candidate))
            {
                std::string rel = RelativePosixPath(k_Candidate, k_Base);
                if (rel.empty() || rel == ".")
                {
                    rel = std::string(k_Name);
                }
                found.insert(std::move(rel));
            }
        }
    };
    k_CheckRoot(pkgRoot);
    if (!wsRoot.empty() && wsRoot != pkgRoot)
    {
        k_CheckRoot(wsRoot);
    }
    return {found.begin(), found.end()};
}

auto InspectLockFileState(const Fs::path& scopeRoot, const Fs::path& wsBase, std::optional<std::string>& outRelPath)
    -> std::string
{
    const Fs::path k_Lock = Project::LockPath(scopeRoot);
    if (!IsRegularFileNoThrow(k_Lock))
    {
        outRelPath = std::nullopt;
        return "none";
    }
    outRelPath = RelativePosixPath(k_Lock, wsBase);
    if (outRelPath->empty() || *outRelPath == ".")
    {
        outRelPath = "agni.lock";
    }
    const auto k_Doc = Project::Internal::ReadDocument(k_Lock);
    if (!k_Doc)
    {
        return "invalid";
    }
    const auto k_FormatOk = Project::Internal::CheckLockFormat(*k_Doc, k_Lock);
    if (!k_FormatOk)
    {
        return "invalid";
    }
    return "valid";
}

auto ClassifyFailedResolveLockState(const Fs::path& lockFile, const Project::Error& err) -> std::string
{
    if (!IsRegularFileNoThrow(lockFile))
    {
        return "missing";
    }
    if (std::string_view(err.what()).find("stale") != std::string_view::npos)
    {
        return "stale";
    }
    return "invalid";
}

auto ResolveProfileChain(const std::optional<std::string>& requested, const Project::Package& pkg,
                         std::string& outProfile, std::vector<std::string>& outChain, std::string& outError) -> bool
{
    const std::string k_Name = (requested.has_value() && !requested->empty()) ? *requested : std::string("dev");
    if (k_Name == "dev" || k_Name == "release")
    {
        outProfile = k_Name;
        outChain = {k_Name};
        return true;
    }

    std::vector<std::string> chain;
    std::set<std::string> seen;
    std::string current = k_Name;
    for (;;)
    {
        if (!seen.insert(current).second)
        {
            outError = "profile inheritance cycle involving '" + current + "'";
            return false;
        }
        chain.push_back(current);
        if (current == "dev" || current == "release")
        {
            break;
        }
        const auto k_It = pkg.m_ProfileInherits.find(current);
        if (k_It == pkg.m_ProfileInherits.end())
        {
            outError = "unknown profile '" + k_Name + "'";
            return false;
        }
        current = k_It->second;
    }
    outProfile = k_Name;
    outChain = std::move(chain);
    return true;
}

auto BuildVerificationCommands(const ProjectSnapshot& snap, const ProjectQueryOptions& opts) -> VerificationCommands
{
    VerificationCommands cmds;
    std::string manifestArg;
    const bool k_HasExplicitManifest = opts.m_ManifestPath.has_value() && !opts.m_ManifestPath->empty();
    if (k_HasExplicitManifest)
    {
        if (!snap.m_PackageRoot.empty())
        {
            std::error_code cwdEc;
            const Fs::path k_Cwd = Fs::current_path(cwdEc);
            if (!cwdEc && !k_Cwd.empty())
            {
                const std::string k_Rel = RelativePosixPath(snap.m_PackageRoot / "agni.toml", k_Cwd);
                if (!k_Rel.empty() && !IsHostAbsolutePathString(k_Rel))
                {
                    manifestArg = k_Rel;
                }
            }
        }
        if (manifestArg.empty())
        {
            manifestArg = SanitizeManifestDisplayPath(*opts.m_ManifestPath);
        }
    }
    else if (!snap.m_ManifestRelPath.empty() && snap.m_ManifestRelPath != "agni.toml")
    {
        if (!snap.m_PackageRoot.empty())
        {
            std::error_code cwdEc;
            const Fs::path k_Cwd = Fs::current_path(cwdEc);
            if (!cwdEc && !k_Cwd.empty())
            {
                const std::string k_Rel = RelativePosixPath(snap.m_PackageRoot / "agni.toml", k_Cwd);
                if (!k_Rel.empty() && !IsHostAbsolutePathString(k_Rel))
                {
                    manifestArg = k_Rel;
                }
            }
        }
        if (manifestArg.empty())
        {
            manifestArg = snap.m_ManifestRelPath;
        }
    }
    const bool k_NonDefaultManifest = !manifestArg.empty() && manifestArg != "agni.toml";
    const bool k_NonHostTarget = !snap.m_HostTarget.empty() && snap.m_SelectedTarget != snap.m_HostTarget;
    const bool k_NonDevProfile = !snap.m_Profile.empty() && snap.m_Profile != "dev";
    const bool k_HasFeatures = !opts.m_Features.empty();

    const auto k_AppendCommon = [&](std::vector<std::string>& argv)
    {
        if (k_NonDefaultManifest)
        {
            argv.emplace_back("--manifest-path");
            argv.push_back(manifestArg);
        }
        if (snap.m_LanguageSource == "cli" && !snap.m_LanguageName.empty())
        {
            argv.emplace_back("--language");
            argv.push_back(snap.m_LanguageName);
        }
        if (k_NonDevProfile)
        {
            argv.emplace_back("--profile");
            argv.push_back(snap.m_Profile);
        }
        if (k_HasFeatures)
        {
            argv.emplace_back("--features");
            argv.push_back(JoinCsv(opts.m_Features));
        }
        if (opts.m_AllFeatures)
        {
            argv.emplace_back("--all-features");
        }
        if (opts.m_NoDefaultFeatures)
        {
            argv.emplace_back("--no-default-features");
        }
        if (opts.m_Locked)
        {
            argv.emplace_back("--locked");
        }
    };

    cmds.m_CheckArgv = {"agni", "check"};
    k_AppendCommon(cmds.m_CheckArgv);
    if (k_NonHostTarget)
    {
        cmds.m_CheckArgv.emplace_back("--target");
        cmds.m_CheckArgv.push_back(snap.m_SelectedTarget);
    }

    cmds.m_FormatCheckArgv = {"agni", "fmt", "--check"};

    if (!k_NonHostTarget)
    {
        std::vector<std::string> testArgv = {"agni", "test"};
        k_AppendCommon(testArgv);
        cmds.m_TestArgv = std::move(testArgv);
        cmds.m_TestUnavailableReason = std::nullopt;
    }
    else
    {
        cmds.m_TestArgv = std::nullopt;
        cmds.m_TestUnavailableReason = "cross-target execution tests cannot run on host target";
    }
    return cmds;
}

auto ComputeFallbackPackageId(const Project::Package& pkg, const Fs::path& wsLogical) -> std::string
{
    const std::string k_Portable = !pkg.m_LogicalRoot.empty() && !wsLogical.empty()
                                       ? Project::Internal::PortablePath(pkg.m_LogicalRoot, wsLogical)
                                       : pkg.m_Root.generic_string();
    return "p_" + LockFingerprint(pkg.m_Name + '\n' + pkg.m_Version + '\n' + k_Portable);
}

auto SourceKindForResolvedPackage(const Project::Package& depPkg) -> std::string
{
    if (!depPkg.m_Git.empty())
    {
        return "git";
    }
    if (!depPkg.m_Registry.empty())
    {
        return "registry";
    }
    return "path";
}

auto PopulateDependenciesFromGraph(const Project::Graph& graph, const Project::Package& entryPkg,
                                   std::vector<DependencyInfo>& outDeps) -> void
{
    outDeps.clear();
    outDeps.reserve(entryPkg.m_Dependencies.size());
    for (const auto& [k_Alias, k_TargetId] : entryPkg.m_Dependencies)
    {
        DependencyInfo info;
        info.m_Alias = k_Alias;
        info.m_PackageId = k_TargetId;

        const auto k_PkgIt = graph.m_Packages.find(k_TargetId);
        if (k_PkgIt == graph.m_Packages.end())
        {
            info.m_SourceKind = "unknown";
            info.m_Availability = "missing";
            info.m_IndexCoverage = "unavailable";
            info.m_Reason = "resolved package missing from package graph";
            outDeps.push_back(std::move(info));
            continue;
        }
        const Project::Package& depPkg = k_PkgIt->second;
        info.m_Name = depPkg.m_Name;
        info.m_Version = depPkg.m_Version;
        info.m_SourceKind = SourceKindForResolvedPackage(depPkg);
        info.m_Root = depPkg.m_Root;
        info.m_LogicalRoot = depPkg.m_LogicalRoot.empty() ? depPkg.m_Root : depPkg.m_LogicalRoot;
        info.m_SourceRoot = depPkg.m_SourceRoot;
        info.m_Entry = depPkg.m_Entry;
        info.m_LanguageMode = depPkg.m_LanguageModeExplicit ? depPkg.m_LanguageMode : k_DefaultLanguageMode;

        if (!depPkg.m_Entry.empty() && IsRegularFileNoThrow(depPkg.m_Entry))
        {
            info.m_Availability = "available";
            info.m_IndexCoverage = "on_demand";
        }
        else
        {
            info.m_Availability = "missing";
            info.m_IndexCoverage = "unavailable";
            info.m_Reason = "dependency entry source file is missing";
        }
        outDeps.push_back(std::move(info));
    }
}

auto PopulateDependenciesFromManifestReadOnly(const Fs::path& manifestPath, const Fs::path& pkgRoot,
                                              const Fs::path& wsRoot, const Fs::path& wsLogical,
                                              const std::string& lockState, const std::string& resolveErrMsg,
                                              std::vector<DependencyInfo>& outDeps, bool& outAnyUnavailable) -> void
{
    outDeps.clear();
    outAnyUnavailable = false;
    const auto k_Doc = Project::Internal::ReadDocument(manifestPath);
    if (!k_Doc)
    {
        return;
    }
    const auto* depsTable = (*k_Doc)["dependencies"].as_table();
    if (depsTable == nullptr)
    {
        return;
    }

    outDeps.reserve(depsTable->size());
    for (const auto& [key, node] : *depsTable)
    {
        DependencyInfo info;
        info.m_Alias = std::string(key.str());

        const auto* req = node.as_table();
        const auto* shorthand = node.as_string();
        if (shorthand != nullptr)
        {
            info.m_SourceKind = "registry";
            info.m_Version = shorthand->get();
            info.m_Availability = lockState == "stale" ? "stale_lock" : "unprepared";
            info.m_IndexCoverage = "unavailable";
            info.m_Reason = resolveErrMsg.empty() ? "registry dependency is not prepared"
                                                  : SanitizeProjectText(resolveErrMsg, pkgRoot, wsRoot);
            outAnyUnavailable = true;
            outDeps.push_back(std::move(info));
            continue;
        }
        if (req == nullptr)
        {
            info.m_SourceKind = "unknown";
            info.m_Availability = "missing";
            info.m_IndexCoverage = "unavailable";
            info.m_Reason = "invalid dependency requirement";
            outAnyUnavailable = true;
            outDeps.push_back(std::move(info));
            continue;
        }

        if (req->contains("git"))
        {
            info.m_SourceKind = "git";
            if (const auto* pkgName = (*req)["package"].as_string())
            {
                info.m_Name = pkgName->get();
            }
            if (const auto* ver = (*req)["version"].as_string())
            {
                info.m_Version = ver->get();
            }
            info.m_Availability = lockState == "stale" ? "stale_lock" : "unprepared";
            info.m_IndexCoverage = "unavailable";
            info.m_Reason = lockState == "stale" ? "lockfile is stale; git dependency unavailable read-only"
                                                 : "git dependency is not prepared in cache";
            outAnyUnavailable = true;
            outDeps.push_back(std::move(info));
            continue;
        }

        if (req->contains("path"))
        {
            info.m_SourceKind = "path";
            const auto* pathNode = (*req)["path"].as_string();
            if (pathNode == nullptr || pathNode->get().empty())
            {
                info.m_Availability = "missing";
                info.m_IndexCoverage = "unavailable";
                info.m_Reason = "dependency path is missing or invalid";
                outAnyUnavailable = true;
                outDeps.push_back(std::move(info));
                continue;
            }
            const Fs::path k_RawPath{pathNode->get()};
            const Fs::path k_LogicalDep = Project::Internal::NormalizeLogical(pkgRoot / k_RawPath);
            std::error_code ec;
            const Fs::path k_CanonDep = Fs::canonical(k_LogicalDep, ec);
            if (ec || !IsDirectoryNoThrow(k_CanonDep))
            {
                info.m_Availability = "missing";
                info.m_IndexCoverage = "unavailable";
                info.m_Reason = "path dependency directory not found";
                outAnyUnavailable = true;
                outDeps.push_back(std::move(info));
                continue;
            }
            const auto k_DepManifest = Project::FindManifestFile(k_CanonDep);
            if (!k_DepManifest.has_value())
            {
                info.m_Availability = "missing";
                info.m_IndexCoverage = "unavailable";
                info.m_Reason = "path dependency has no agni.toml";
                outAnyUnavailable = true;
                outDeps.push_back(std::move(info));
                continue;
            }
            const auto k_DepPkg = Project::Internal::ReadPackage(Project::GitFetch::Unprepared, k_CanonDep, wsRoot,
                                                                 k_LogicalDep, wsLogical, nullptr, nullptr, false);
            if (!k_DepPkg)
            {
                info.m_Availability = "missing";
                info.m_IndexCoverage = "unavailable";
                info.m_Reason = SanitizeProjectText(k_DepPkg.error().what(), pkgRoot, wsRoot);
                outAnyUnavailable = true;
                outDeps.push_back(std::move(info));
                continue;
            }
            info.m_Name = k_DepPkg->m_Name;
            info.m_Version = k_DepPkg->m_Version;
            info.m_PackageId = ComputeFallbackPackageId(*k_DepPkg, wsLogical);
            info.m_Root = k_DepPkg->m_Root;
            info.m_LogicalRoot = k_DepPkg->m_LogicalRoot.empty() ? k_DepPkg->m_Root : k_DepPkg->m_LogicalRoot;
            info.m_SourceRoot = k_DepPkg->m_SourceRoot;
            info.m_Entry = k_DepPkg->m_Entry;
            info.m_LanguageMode = k_DepPkg->m_LanguageModeExplicit ? k_DepPkg->m_LanguageMode : k_DefaultLanguageMode;
            if (!info.m_Entry.empty() && IsRegularFileNoThrow(info.m_Entry))
            {
                info.m_Availability = lockState == "stale" ? "stale_lock" : "unprepared";
                info.m_IndexCoverage = "on_demand";
                info.m_Reason = lockState == "stale" ? "lockfile is stale; local path dependency read directly"
                                                     : "lockfile is missing; local path dependency read directly";
            }
            else
            {
                info.m_Availability = "missing";
                info.m_IndexCoverage = "unavailable";
                info.m_Reason = "path dependency entry source file is missing";
                outAnyUnavailable = true;
            }
            outDeps.push_back(std::move(info));
            continue;
        }

        if (req->contains("registry") || req->contains("version"))
        {
            info.m_SourceKind = "registry";
            if (const auto* pkgName = (*req)["package"].as_string())
            {
                info.m_Name = pkgName->get();
            }
            if (const auto* ver = (*req)["version"].as_string())
            {
                info.m_Version = ver->get();
            }
            info.m_Availability = lockState == "stale" ? "stale_lock" : "unprepared";
            info.m_IndexCoverage = "unavailable";
            info.m_Reason = lockState == "stale" ? "lockfile is stale; registry dependency unavailable read-only"
                                                 : "registry dependency is not prepared in cache";
            outAnyUnavailable = true;
            outDeps.push_back(std::move(info));
            continue;
        }

        info.m_SourceKind = "unknown";
        info.m_Availability = "missing";
        info.m_IndexCoverage = "unavailable";
        info.m_Reason = "unsupported dependency source";
        outAnyUnavailable = true;
        outDeps.push_back(std::move(info));
    }
}

auto CollectDeclaredFeatures(const Project::Package& pkg) -> std::vector<std::string>
{
    std::vector<std::string> declared;
    declared.reserve(pkg.m_Features.size());
    for (const auto& [k_Name, k_Unused] : pkg.m_Features)
    {
        (void)k_Unused;
        declared.push_back(k_Name);
    }
    return declared;
}

auto BuildInMemorySourcePlan(const Project::Graph& graph, const std::string& entryId,
                             const std::map<std::string, std::vector<std::string>>& featureSets,
                             const std::vector<std::string>& profileChain, SourcePlan& plan) -> void
{
    plan.m_EntryPackage = entryId;
    plan.m_Profiles = profileChain;
    plan.m_Packages.clear();

    // Include only packages reachable from `entryId`.
    std::set<std::string> reached;
    std::vector<std::string> work = {entryId};
    while (!work.empty())
    {
        const std::string k_Cur = std::move(work.back());
        work.pop_back();
        if (!reached.insert(k_Cur).second)
        {
            continue;
        }
        const auto k_It = graph.m_Packages.find(k_Cur);
        if (k_It == graph.m_Packages.end())
        {
            continue;
        }
        for (const auto& [k_Alias, k_TargetId] : k_It->second.m_Dependencies)
        {
            (void)k_Alias;
            if (!reached.contains(k_TargetId))
            {
                work.push_back(k_TargetId);
            }
        }
    }

    for (const std::string& id : reached)
    {
        const auto k_PkgIt = graph.m_Packages.find(id);
        if (k_PkgIt == graph.m_Packages.end())
        {
            continue;
        }
        const Project::Package& pkg = k_PkgIt->second;
        CompilerPackage cpkg;
        cpkg.m_Root = pkg.m_Root;
        cpkg.m_SourceRoot = pkg.m_SourceRoot;
        cpkg.m_Entry = pkg.m_Entry;
        cpkg.m_Name = pkg.m_Name;
        cpkg.m_Version = pkg.m_Version;
        if (pkg.m_LanguageModeExplicit)
        {
            cpkg.m_Language = std::string(LanguageModeName(pkg.m_LanguageMode));
        }
        cpkg.m_Dependencies = pkg.m_Dependencies;
        cpkg.m_DeclaredFeatures = CollectDeclaredFeatures(pkg);
        if (const auto k_FeatIt = featureSets.find(id); k_FeatIt != featureSets.end())
        {
            cpkg.m_Features = k_FeatIt->second;
        }
        plan.m_Packages.emplace(id, std::move(cpkg));
    }

    AssignPackageLabels(plan);
    std::string idInput = entryId;
    for (const auto& [k_Id, k_Cpkg] : plan.m_Packages)
    {
        idInput.push_back('\n');
        idInput.append(k_Id);
        idInput.push_back('=');
        idInput.append(k_Cpkg.m_Name);
        idInput.push_back('@');
        idInput.append(k_Cpkg.m_Version);
    }
    plan.m_Identity = Fingerprint(idInput);
}

auto BuildFallbackGraphFromPathDeps(const Fs::path& root, const Fs::path& logicalRoot, const Fs::path& wsRoot,
                                    const Fs::path& wsLogical, Project::Graph& outGraph, std::string& outError) -> bool
{
    outGraph = Project::Graph{};
    outGraph.m_Root = wsRoot.empty() ? root : wsRoot;
    outGraph.m_LogicalRoot = wsLogical.empty() ? (logicalRoot.empty() ? root : logicalRoot) : wsLogical;

    std::map<Fs::path, std::string> rootToId;
    const auto k_LoadRecursive = [&](const auto& self, const Fs::path& pkgRoot,
                                     const Fs::path& pkgLogical) -> std::optional<std::string>
    {
        std::error_code ec;
        const Fs::path k_Canon = Fs::canonical(pkgRoot, ec);
        if (ec)
        {
            outError = "cannot resolve package directory: " + RelativePosixPath(pkgRoot, outGraph.m_Root);
            return std::nullopt;
        }
        if (const auto k_SeenIt = rootToId.find(k_Canon); k_SeenIt != rootToId.end())
        {
            return k_SeenIt->second;
        }
        const auto k_Manifest = Project::FindManifestFile(k_Canon);
        if (!k_Manifest.has_value())
        {
            outError = "manifest not found in package directory: " + RelativePosixPath(k_Canon, outGraph.m_Root);
            return std::nullopt;
        }
        auto pkgRes = Project::Internal::ReadPackage(Project::GitFetch::Unprepared, k_Canon, outGraph.m_Root,
                                                     pkgLogical.empty() ? Project::Internal::NormalizeLogical(k_Canon)
                                                                        : pkgLogical,
                                                     outGraph.m_LogicalRoot, nullptr, nullptr, false);
        if (!pkgRes)
        {
            outError = SanitizeProjectText(pkgRes.error().what(), outGraph.m_Root, outGraph.m_Root);
            return std::nullopt;
        }
        Project::Package pkg = *pkgRes;
        pkg.m_Id = ComputeFallbackPackageId(pkg, outGraph.m_LogicalRoot);
        std::string pkgId = pkg.m_Id;
        rootToId.emplace(k_Canon, pkgId);

        const auto k_Doc = Project::Internal::ReadDocument(*k_Manifest);
        if (k_Doc)
        {
            if (const auto* depsTable = (*k_Doc)["dependencies"].as_table())
            {
                for (const auto& [key, node] : *depsTable)
                {
                    const auto* req = node.as_table();
                    if (req == nullptr || !req->contains("path"))
                    {
                        continue;
                    }
                    const auto* pathNode = (*req)["path"].as_string();
                    if (pathNode == nullptr || pathNode->get().empty())
                    {
                        continue;
                    }
                    const Fs::path k_DepLogical = Project::Internal::NormalizeLogical(k_Canon / pathNode->get());
                    std::error_code depEc;
                    const Fs::path k_DepCanon = Fs::canonical(k_DepLogical, depEc);
                    if (depEc || !IsDirectoryNoThrow(k_DepCanon) || !Project::FindManifestFile(k_DepCanon).has_value())
                    {
                        continue;
                    }
                    Project::Dependency depReq;
                    depReq.m_Path = k_DepCanon;
                    depReq.m_LogicalPath = k_DepLogical;
                    if (const auto* defaultFeat = (*req)["default_features"].as_boolean())
                    {
                        depReq.m_DefaultFeatures = defaultFeat->get();
                    }
                    if (const auto* featArr = (*req)["features"].as_array())
                    {
                        for (const auto& elem : *featArr)
                        {
                            if (const auto* featStr = elem.as_string())
                            {
                                depReq.m_Features.push_back(featStr->get());
                            }
                        }
                    }
                    const auto k_DepId = self(self, k_DepCanon, k_DepLogical);
                    if (k_DepId.has_value())
                    {
                        const std::string k_Alias{key.str()};
                        pkg.m_Requirements.emplace(k_Alias, std::move(depReq));
                        pkg.m_Dependencies.emplace(k_Alias, *k_DepId);
                    }
                }
            }
        }
        outGraph.m_Packages.emplace(pkgId, std::move(pkg));
        return pkgId;
    };

    const auto k_EntryId = k_LoadRecursive(k_LoadRecursive, root, logicalRoot);
    if (!k_EntryId.has_value())
    {
        return false;
    }
    outGraph.m_Entry = *k_EntryId;
    return true;
}

auto BuildPackageBuildConfig(const TargetDescription& target, const SourcePlan& plan,
                             const std::vector<std::string>& profileChain) -> BuildConfig
{
    const std::string k_Profile = profileChain.empty() ? std::string("dev") : profileChain.front();
    const bool k_Release = !profileChain.empty() && profileChain.back() == "release";

    std::vector<std::string> entryEnabled;
    std::vector<std::string> entryDeclared;
    bool entryCheckDeclared = false;
    if (const auto k_EntryIt = plan.m_Packages.find(plan.m_EntryPackage); k_EntryIt != plan.m_Packages.end())
    {
        entryEnabled = k_EntryIt->second.m_Features;
        entryDeclared = k_EntryIt->second.m_DeclaredFeatures;
        entryCheckDeclared = true;
    }

    BuildConfig build = MakeBuildConfig(target, k_Profile, k_Release, std::move(entryEnabled), std::move(entryDeclared),
                                        entryCheckDeclared);
    if (!profileChain.empty())
    {
        build.m_Profiles = profileChain;
    }
    build.m_Packages.reserve(plan.m_Packages.size());
    for (const auto& [k_Id, k_Pkg] : plan.m_Packages)
    {
        BuildConfig::PackageFeatures pf;
        pf.m_Id = k_Id;
        pf.m_Features = k_Pkg.m_Features;
        pf.m_Declared = k_Pkg.m_DeclaredFeatures;
        build.m_Packages.push_back(std::move(pf));
    }
    return build;
}

auto AttachDocs(const Program& program) -> void
{
    for (const auto& unit : program.m_Units)
    {
        if (unit == nullptr || unit->m_Source == nullptr || unit->m_Module.m_Inactive || unit->m_ShippedStd)
        {
            continue;
        }
        Source lexCopy;
        lexCopy.m_Path = unit->m_Source->m_Path;
        lexCopy.m_Text = unit->m_Source->m_Text;
        std::vector<Trivia> trivia;
        std::vector<Token> tokens;
        if (!TryLex(lexCopy, tokens, &trivia))
        {
            continue;
        }
        (void)Doc::AttachDocComments(lexCopy, tokens, trivia, unit->m_Module);
    }
}

auto FindFirstFatalDiagnostic(const Source& entrySrc, const Program& program, const Fs::path& pkgRoot,
                              const Fs::path& wsRoot) -> std::optional<QueryError>
{
    if (!entrySrc.m_Diagnostics.empty())
    {
        const auto& diag = entrySrc.m_Diagnostics.front();
        return QueryError{
            .m_Code = "project_error",
            .m_Message = SanitizeProjectText(diag.m_Message, pkgRoot, wsRoot),
            .m_CauseCode = diag.m_Code.empty() ? std::nullopt : std::optional<std::string>(diag.m_Code),
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }
    for (const auto& unitPtr : program.m_Units)
    {
        if (unitPtr == nullptr || unitPtr->m_Module.m_Inactive || unitPtr->m_ShippedStd || unitPtr->m_Source == nullptr)
        {
            continue;
        }
        if (!unitPtr->m_Source->m_Diagnostics.empty())
        {
            const auto& diag = unitPtr->m_Source->m_Diagnostics.front();
            return QueryError{
                .m_Code = "project_error",
                .m_Message = SanitizeProjectText(diag.m_Message, pkgRoot, wsRoot),
                .m_CauseCode = diag.m_Code.empty() ? std::nullopt : std::optional<std::string>(diag.m_Code),
                .m_Candidates = {},
                .m_NextArgv = {},
            };
        }
    }
    return std::nullopt;
}

auto ComputeProgramInputDigest(const Program& program, const Fs::path& pkgRoot, const Fs::path& manifestPath,
                               const std::optional<Fs::path>& lockPath, const TargetDescription& target,
                               LanguageMode mode, const std::vector<std::string>& profileChain,
                               const std::vector<std::string>& enabledFeatures, std::string_view extraTag = {})
    -> std::string
{
    std::string input;
    input += target.m_Name != nullptr ? target.m_Name : "";
    input.push_back('\0');
    input += LanguageModeName(mode);
    input.push_back('\0');
    if (!extraTag.empty())
    {
        input.append(extraTag);
        input.push_back('\0');
    }
    input += JoinCsv(profileChain);
    input.push_back('\0');
    input += JoinCsv(enabledFeatures);
    input.push_back('\0');

    const auto k_AppendFile = [&](const std::string& label, const Fs::path& path)
    {
        input.append(label);
        input.push_back('\0');
        if (!path.empty() && IsRegularFileNoThrow(path))
        {
            const BoundedRead k_Read = ReadBounded(path, MetadataSizeLimit());
            if (k_Read.m_Status == BoundedRead::Status::Ok)
            {
                input.append(std::to_string(k_Read.m_Text.size()));
                input.push_back('\0');
                input.append(k_Read.m_Text);
            }
            else
            {
                input.append("ERR");
            }
        }
        else
        {
            input.append("NONE");
        }
        input.push_back('\0');
    };

    k_AppendFile("manifest", manifestPath);
    if (lockPath.has_value())
    {
        k_AppendFile("lock", *lockPath);
    }

    std::vector<std::pair<std::string, std::string_view>> units;
    units.reserve(program.m_Units.size());
    for (const auto& unitPtr : program.m_Units)
    {
        if (unitPtr == nullptr || unitPtr->m_Module.m_Inactive || unitPtr->m_ShippedStd || unitPtr->m_Source == nullptr)
        {
            continue;
        }
        const std::string k_Rel = RelativePosixPath(Fs::path(unitPtr->m_Source->m_Path), pkgRoot);
        units.emplace_back(k_Rel, std::string_view(unitPtr->m_Source->m_Text));
    }
    std::sort(units.begin(), units.end(),
              [](const auto& a, const auto& b)
              {
                  return a.first < b.first;
              });
    for (const auto& [k_Rel, k_Text] : units)
    {
        input.append(k_Rel);
        input.push_back('\0');
        input.append(std::to_string(k_Text.size()));
        input.push_back('\0');
        input.append(k_Text);
        input.push_back('\0');
    }
    return Sha256Hex(input);
}

auto ReplaceLeadingSegment(std::string_view path, std::string_view prefix, std::string_view alias)
    -> std::optional<std::string>
{
    if (prefix.empty())
    {
        return std::nullopt;
    }
    if (path == prefix)
    {
        return std::string(alias);
    }
    if (path.size() > prefix.size() && path.starts_with(prefix) && path.compare(prefix.size(), 2, "::") == 0)
    {
        std::string out(alias);
        out.append(path.substr(prefix.size()));
        return out;
    }
    return std::nullopt;
}

auto StartsWithSegment(std::string_view path, std::string_view prefix) -> bool
{
    if (prefix.empty())
    {
        return false;
    }
    return path == prefix ||
           (path.size() > prefix.size() && path.starts_with(prefix) && path.compare(prefix.size(), 2, "::") == 0);
}

auto RewriteDependencyPath(const std::string& path, std::string_view depAlias, std::string_view depName,
                           std::string_view depPkgId, std::string_view entryModSpelling,
                           const std::set<std::string>& localModSpellings,
                           const std::set<std::string>& otherPkgPrefixes) -> std::string
{
    if (path.empty())
    {
        return path;
    }
    if (auto r = ReplaceLeadingSegment(path, depPkgId, depAlias))
    {
        return *r;
    }
    if (auto r = ReplaceLeadingSegment(path, depName, depAlias))
    {
        return *r;
    }
    if (auto r = ReplaceLeadingSegment(path, entryModSpelling, depAlias))
    {
        return *r;
    }
    if (StartsWithSegment(path, depAlias))
    {
        return path;
    }
    for (const std::string& localMod : localModSpellings)
    {
        if (StartsWithSegment(path, localMod))
        {
            std::string out(depAlias);
            out.append("::");
            out.append(path);
            return out;
        }
    }
    for (const std::string& otherPrefix : otherPkgPrefixes)
    {
        if (StartsWithSegment(path, otherPrefix))
        {
            return path;
        }
    }
    return path;
}

auto RewriteDependencyImport(const std::string& imp, std::string_view depAlias, std::string_view depName,
                             std::string_view depPkgId, std::string_view entryModSpelling,
                             const std::set<std::string>& localModSpellings,
                             const std::set<std::string>& otherPkgPrefixes) -> std::string
{
    constexpr std::string_view k_Prefix = "import ";
    if (!imp.starts_with(k_Prefix))
    {
        return imp;
    }
    const bool k_HasSemi = imp.ends_with(';');
    const size_t k_PathLen = imp.size() - k_Prefix.size() - (k_HasSemi ? 1 : 0);
    const std::string k_OrigPath = imp.substr(k_Prefix.size(), k_PathLen);
    std::string out(k_Prefix);
    out.append(RewriteDependencyPath(k_OrigPath, depAlias, depName, depPkgId, entryModSpelling, localModSpellings,
                                     otherPkgPrefixes));
    if (k_HasSemi)
    {
        out.push_back(';');
    }
    return out;
}

auto RewriteDependencyIndexForAlias(SymbolIndex& index, std::string_view depAlias, std::string_view depName,
                                    std::string_view depPkgId, std::string_view entryModSpelling,
                                    const std::set<std::string>& localModSpellings,
                                    const std::set<std::string>& otherPkgPrefixes, const Fs::path& depRoot) -> void
{
    const auto k_Rewrite = [&](const std::string& p) -> std::string
    {
        return RewriteDependencyPath(p, depAlias, depName, depPkgId, entryModSpelling, localModSpellings,
                                     otherPkgPrefixes);
    };

    for (auto& rec : index.m_Records)
    {
        rec.m_Package = std::string(depAlias);
        rec.m_Module = k_Rewrite(rec.m_Module);
        rec.m_Path = k_Rewrite(rec.m_Path);
        for (auto& pubPath : rec.m_PublicPaths)
        {
            pubPath = k_Rewrite(pubPath);
        }
        std::sort(rec.m_PublicPaths.begin(), rec.m_PublicPaths.end());
        rec.m_PublicPaths.erase(std::unique(rec.m_PublicPaths.begin(), rec.m_PublicPaths.end()),
                                rec.m_PublicPaths.end());
        if (rec.m_Kind == "module")
        {
            rec.m_Signature = "module " + rec.m_Path + ";";
        }
        else if (!rec.m_PublicPaths.empty())
        {
            const auto k_SegmentCount = [](const std::string& p) -> size_t
            {
                size_t count = 1;
                size_t pos = 0;
                while ((pos = p.find("::", pos)) != std::string::npos)
                {
                    ++count;
                    pos += 2;
                }
                return count;
            };
            const auto k_Shortest = std::min_element(rec.m_PublicPaths.begin(), rec.m_PublicPaths.end(),
                                                     [&](const std::string& a, const std::string& b)
                                                     {
                                                         const size_t k_SegA = k_SegmentCount(a);
                                                         const size_t k_SegB = k_SegmentCount(b);
                                                         if (k_SegA != k_SegB)
                                                         {
                                                             return k_SegA < k_SegB;
                                                         }
                                                         if (a.size() != b.size())
                                                         {
                                                             return a.size() < b.size();
                                                         }
                                                         return a < b;
                                                     });
            const bool k_IsMemberKind = rec.m_Kind == "method" || rec.m_Kind == "associated_fn" ||
                                        rec.m_Kind == "field" || rec.m_Kind == "variant";
            const std::string& bestPath = *k_Shortest;
            if (bestPath != rec.m_Path)
            {
                rec.m_Path = bestPath;
                if (k_IsMemberKind)
                {
                    const size_t k_Dot = bestPath.rfind('.');
                    const std::string k_Owner =
                        k_Dot != std::string::npos
                            ? bestPath.substr(0, k_Dot)
                            : (bestPath.rfind("::") != std::string::npos ? bestPath.substr(0, bestPath.rfind("::"))
                                                                         : std::string{});
                    const size_t k_OwnerSep = k_Owner.rfind("::");
                    if (k_OwnerSep != std::string::npos)
                    {
                        rec.m_Module = k_Owner.substr(0, k_OwnerSep);
                    }
                }
                else
                {
                    const size_t k_LastSep = bestPath.rfind("::");
                    if (k_LastSep != std::string::npos)
                    {
                        rec.m_Module = bestPath.substr(0, k_LastSep);
                    }
                }
            }
        }
        for (auto& imp : rec.m_Imports)
        {
            imp = RewriteDependencyImport(imp, depAlias, depName, depPkgId, entryModSpelling, localModSpellings,
                                          otherPkgPrefixes);
        }
        if (rec.m_Kind != "module" && !rec.m_Path.empty())
        {
            const bool k_IsMemberKind = rec.m_Kind == "method" || rec.m_Kind == "associated_fn" ||
                                        rec.m_Kind == "field" || rec.m_Kind == "variant";
            std::string importTarget = rec.m_Path;
            if (k_IsMemberKind)
            {
                const size_t k_Dot = rec.m_Path.rfind('.');
                if (k_Dot != std::string::npos)
                {
                    importTarget = rec.m_Path.substr(0, k_Dot);
                }
                else if (const size_t k_LastSep = rec.m_Path.rfind("::"); k_LastSep != std::string::npos)
                {
                    importTarget = rec.m_Path.substr(0, k_LastSep);
                }
            }
            const std::string k_CanonicalImport = "import " + importTarget + ";";
            if (std::find(rec.m_Imports.begin(), rec.m_Imports.end(), k_CanonicalImport) == rec.m_Imports.end())
            {
                rec.m_Imports.insert(rec.m_Imports.begin(), k_CanonicalImport);
            }
        }
        for (auto& rel : rec.m_Related)
        {
            rel = k_Rewrite(rel);
        }
        for (auto& member : rec.m_Members)
        {
            member.m_Path = k_Rewrite(member.m_Path);
        }
        if (auto& src = rec.m_Source; src.has_value() && !src->m_Path.empty())
        {
            const Fs::path k_SrcPath{src->m_Path};
            if (k_SrcPath.is_absolute())
            {
                src->m_Path = RelativePosixPath(k_SrcPath, depRoot);
            }
            else
            {
                src->m_Path = NormalizeSlashPath(src->m_Path);
            }
        }
    }

    std::sort(index.m_Records.begin(), index.m_Records.end(),
              [](const SymbolRecord& a, const SymbolRecord& b)
              {
                  if (a.m_Path != b.m_Path)
                  {
                      return a.m_Path < b.m_Path;
                  }
                  if (a.m_Kind != b.m_Kind)
                  {
                      return a.m_Kind < b.m_Kind;
                  }
                  return a.m_Id < b.m_Id;
              });
}

} // namespace

auto SanitizeManifestDisplayPath(std::string_view rawPath) -> std::string
{
    if (rawPath.empty())
    {
        return {};
    }
    const Fs::path k_Input{rawPath};
    if (!k_Input.is_absolute() && !IsHostAbsolutePathString(rawPath))
    {
        return NormalizeSlashPath(std::string(rawPath));
    }
    std::error_code ec;
    const Fs::path k_Cwd = Fs::current_path(ec);
    if (!ec && !k_Cwd.empty())
    {
        const std::string k_Rel = RelativePosixPath(k_Input, k_Cwd);
        if (!k_Rel.empty())
        {
            return k_Rel;
        }
    }
    const std::string k_Base = k_Input.filename().generic_string();
    return k_Base.empty() ? std::string("agni.toml") : k_Base;
}

auto InspectProjectReadOnly(const ProjectQueryOptions& opts) -> ProjectSnapshot
{
    ProjectSnapshot snap;
    const TargetDescription& host = HostTarget();
    snap.m_HostTarget = host.m_Name != nullptr ? std::string(host.m_Name) : std::string{};
    snap.m_SelectedTarget = snap.m_HostTarget;

    // 1. Validate --target first.
    if (opts.m_Target.has_value())
    {
        const TargetDescription* const k_Target = FindTarget(*opts.m_Target);
        if (k_Target == nullptr || k_Target->m_Name == nullptr)
        {
            return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments",
                                            "unknown target; supported targets are " + KnownTargetsText());
        }
        snap.m_SelectedTarget = k_Target->m_Name;
    }

    // 2. Validate --language first.
    std::optional<LanguageMode> cliLanguage;
    if (opts.m_Language.has_value())
    {
        cliLanguage = ParseStrictLanguageMode(*opts.m_Language);
        if (!cliLanguage.has_value())
        {
            return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments",
                                            "invalid language mode; expected \"2026\" or \"legacy\"");
        }
        snap.m_LanguageMode = *cliLanguage;
        snap.m_LanguageName = std::string(LanguageModeName(*cliLanguage));
        snap.m_LanguageSource = "cli";
    }

    // 3. Validate --release / --profile conflict.
    if (opts.m_Release && opts.m_Profile.has_value() && *opts.m_Profile != "release")
    {
        return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments",
                                        "--release conflicts with --profile '" + *opts.m_Profile + "'");
    }
    const std::optional<std::string> k_EffectiveProfile =
        opts.m_Release ? std::optional<std::string>("release") : opts.m_Profile;

    // 4. Discover project root strictly read-only.
    Fs::path root;
    Fs::path logicalRoot;
    if (opts.m_ManifestPath.has_value())
    {
        if (opts.m_ManifestPath->empty())
        {
            return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments", "--manifest-path must not be empty");
        }
        Fs::path candidate{*opts.m_ManifestPath};
        if (IsDirectoryNoThrow(candidate))
        {
            candidate /= "agni.toml";
        }
        else if (candidate.filename() != "agni.toml")
        {
            return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                            "--manifest-path must name agni.toml or its containing directory",
                                            "PKG0001");
        }
        if (!IsRegularFileNoThrow(candidate))
        {
            return MakeProjectErrorSnapshot(
                std::move(snap), "project_error",
                "manifest not found: " + SanitizeProjectText(*opts.m_ManifestPath, Fs::path{}, Fs::path{}), "PKG0002");
        }
        const Fs::path k_ParentRaw = candidate.parent_path();
        const Fs::path k_ParentDir = k_ParentRaw.empty() ? Fs::path(".") : k_ParentRaw;
        const auto k_DocCheck = Project::Internal::ReadDocument(candidate);
        if (!k_DocCheck)
        {
            return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                            SanitizeProjectText(k_DocCheck.error().what(), k_ParentDir, Fs::path{}),
                                            OptionalCauseCode(k_DocCheck.error()));
        }
        logicalRoot = Project::Internal::NormalizeLogical(k_ParentDir);
        std::error_code ec;
        root = Fs::canonical(k_ParentDir, ec);
        if (ec)
        {
            return MakeProjectErrorSnapshot(
                std::move(snap), "project_error",
                "cannot resolve directory: " +
                    SanitizeProjectText(k_ParentDir.generic_string(), Fs::path{}, Fs::path{}),
                "PKG0002");
        }
    }
    else
    {
        std::error_code cwdEc;
        const Fs::path k_Cwd = Fs::current_path(cwdEc);
        if (cwdEc)
        {
            return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                            "cannot determine current working directory: " +
                                                SanitizeProjectText(cwdEc.message(), Fs::path{}, Fs::path{}));
        }
        const auto k_Discovered = Project::TryDiscover(k_Cwd, &logicalRoot);
        if (!k_Discovered)
        {
            if (std::string_view(k_Discovered.error().what()).find("no agni.toml found") != std::string_view::npos)
            {
                snap.m_Kind = ProjectSnapshot::Kind::OutsideProject;
                snap.m_Status = QueryStatus::Ok;
                return snap;
            }
            return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                            SanitizeProjectText(k_Discovered.error().what(), k_Cwd, Fs::path{}),
                                            OptionalCauseCode(k_Discovered.error()));
        }
        root = *k_Discovered;
        const auto k_ManifestFile = Project::FindManifestFile(root);
        if (!k_ManifestFile.has_value())
        {
            snap.m_Kind = ProjectSnapshot::Kind::OutsideProject;
            snap.m_Status = QueryStatus::Ok;
            return snap;
        }
        const auto k_DocCheck = Project::Internal::ReadDocument(*k_ManifestFile);
        if (!k_DocCheck)
        {
            return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                            SanitizeProjectText(k_DocCheck.error().what(), root, Fs::path{}),
                                            OptionalCauseCode(k_DocCheck.error()));
        }
    }

    // 5. Check virtual workspace root.
    const auto k_IsVirtual = Project::TryVirtualWorkspaceRoot(root);
    if (!k_IsVirtual)
    {
        return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                        SanitizeProjectText(k_IsVirtual.error().what(), root, Fs::path{}),
                                        OptionalCauseCode(k_IsVirtual.error()));
    }
    const auto k_Scope = Project::Internal::FindLockScope(root, logicalRoot);
    if (!k_Scope)
    {
        return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                        SanitizeProjectText(k_Scope.error().what(), root, Fs::path{}),
                                        OptionalCauseCode(k_Scope.error()));
    }
    snap.m_WorkspaceRoot = k_Scope->m_Root;

    if (*k_IsVirtual)
    {
        snap.m_Kind = ProjectSnapshot::Kind::VirtualWorkspace;
        snap.m_Status = QueryStatus::Partial;
        snap.m_SelectionRequired = true;
        snap.m_ManifestRelPath = "agni.toml";
        snap.m_MissingScopes = {"project", "deps"};
        snap.m_Warnings.push_back(QueryWarning{
            .m_Code = "selection_required",
            .m_Message = "virtual workspace root requires selecting a member via --manifest-path <member>/agni.toml",
        });
        snap.m_LockState = InspectLockFileState(k_Scope->m_Root, k_Scope->m_Root, snap.m_LockRelPath);
        snap.m_Members.reserve(k_Scope->m_Members.size());
        for (const Fs::path& memberRoot : k_Scope->m_Members)
        {
            WorkspaceMemberInfo member;
            member.m_Root = memberRoot;
            member.m_Selected = false;
            const auto k_MemberName = Project::TryManifestPackageName(memberRoot);
            member.m_Name = k_MemberName ? *k_MemberName : memberRoot.filename().generic_string();
            const std::string k_RelDir = RelativePosixPath(memberRoot, k_Scope->m_Root);
            member.m_ManifestRelPath =
                (k_RelDir.empty() || k_RelDir == ".") ? std::string("agni.toml") : (k_RelDir + "/agni.toml");
            snap.m_Members.push_back(std::move(member));
        }
        snap.m_InstructionPaths = CollectRelativeFiles(k_Scope->m_Root, k_Scope->m_Root, k_InstructionFileNames);
        snap.m_FormatterConfigPaths =
            CollectRelativeFiles(k_Scope->m_Root, k_Scope->m_Root, k_FormatterConfigFileNames);
        return snap;
    }

    // 5. Package (standalone or workspace member). Read manifest first so facts survive lock failures.
    const auto k_ManifestPkg =
        Project::Internal::ReadPackage(Project::GitFetch::Unprepared, root, k_Scope->m_Root, logicalRoot,
                                       k_Scope->m_LogicalRoot, nullptr, nullptr, false);
    if (!k_ManifestPkg)
    {
        return MakeProjectErrorSnapshot(std::move(snap), "project_error",
                                        SanitizeProjectText(k_ManifestPkg.error().what(), root, k_Scope->m_Root),
                                        OptionalCauseCode(k_ManifestPkg.error()));
    }

    snap.m_Kind = ProjectSnapshot::Kind::Package;
    snap.m_PackageRoot = root;
    snap.m_PackageName = k_ManifestPkg->m_Name;
    snap.m_PackageVersion = k_ManifestPkg->m_Version;
    const std::string k_RelPkgDir = RelativePosixPath(root, k_Scope->m_Root);
    snap.m_ManifestRelPath =
        (k_RelPkgDir.empty() || k_RelPkgDir == ".") ? std::string("agni.toml") : (k_RelPkgDir + "/agni.toml");
    snap.m_EntryRelPath = RelativePosixPath(k_ManifestPkg->m_Entry, root);
    snap.m_DeclaredFeatures = CollectDeclaredFeatures(*k_ManifestPkg);

    if (!cliLanguage.has_value())
    {
        if (k_ManifestPkg->m_LanguageModeExplicit)
        {
            snap.m_LanguageMode = k_ManifestPkg->m_LanguageMode;
            snap.m_LanguageName = std::string(LanguageModeName(k_ManifestPkg->m_LanguageMode));
            snap.m_LanguageSource = "manifest";
        }
        else
        {
            snap.m_LanguageMode = k_DefaultLanguageMode;
            snap.m_LanguageName = std::string(LanguageModeName(k_DefaultLanguageMode));
            snap.m_LanguageSource = "default";
        }
    }

    // Populate workspace member list when inside a workspace.
    if (k_Scope->m_Workspace.has_value())
    {
        snap.m_Members.reserve(k_Scope->m_Members.size());
        for (const Fs::path& memberRoot : k_Scope->m_Members)
        {
            WorkspaceMemberInfo member;
            member.m_Root = memberRoot;
            member.m_Selected = (memberRoot == root);
            const auto k_MemberName = Project::TryManifestPackageName(memberRoot);
            member.m_Name = k_MemberName ? *k_MemberName : memberRoot.filename().generic_string();
            const std::string k_RelDir = RelativePosixPath(memberRoot, k_Scope->m_Root);
            member.m_ManifestRelPath =
                (k_RelDir.empty() || k_RelDir == ".") ? std::string("agni.toml") : (k_RelDir + "/agni.toml");
            snap.m_Members.push_back(std::move(member));
        }
    }

    // Validate profile chain against manifest `[profile.*]`.
    std::string profileErr;
    if (!ResolveProfileChain(k_EffectiveProfile, *k_ManifestPkg, snap.m_Profile, snap.m_ProfileChain, profileErr))
    {
        return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments", std::move(profileErr));
    }

    // Instruction and formatter config paths ONLY (never read contents!).
    snap.m_InstructionPaths = CollectRelativeFiles(root, k_Scope->m_Root, k_InstructionFileNames);
    snap.m_FormatterConfigPaths = CollectRelativeFiles(root, k_Scope->m_Root, k_FormatterConfigFileNames);

    // 6. Attempt strictly read-only resolution: locked=opts.m_Locked, prepare=false, offline=true.
    const Fs::path k_LockPath = Project::LockPath(k_Scope->m_Root);
    const bool k_HasLockFile = IsRegularFileNoThrow(k_LockPath);
    if (k_HasLockFile)
    {
        std::string relLock = RelativePosixPath(k_LockPath, k_Scope->m_Root);
        snap.m_LockRelPath = (relLock.empty() || relLock == ".") ? std::string("agni.lock") : std::move(relLock);
    }

    auto graphRes = Project::TryResolve(root, opts.m_Locked, false, true, logicalRoot);
    if (graphRes)
    {
        snap.m_LockState = k_HasLockFile ? "valid" : "none";
        snap.m_Graph = std::move(*graphRes);

        Project::FeatureRequest featReq;
        featReq.m_Features = opts.m_Features;
        featReq.m_Defaults = !opts.m_NoDefaultFeatures;
        featReq.m_All = opts.m_AllFeatures;

        auto featRes = Project::TryResolveFeatures(*snap.m_Graph, featReq);
        if (!featRes)
        {
            return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments",
                                            SanitizeProjectText(featRes.error().what(), root, k_Scope->m_Root),
                                            OptionalCauseCode(featRes.error()));
        }
        snap.m_FeatureSets = std::move(*featRes);
        if (const auto k_EntryFeatIt = snap.m_FeatureSets.find(snap.m_Graph->m_Entry);
            k_EntryFeatIt != snap.m_FeatureSets.end())
        {
            snap.m_EnabledFeatures = k_EntryFeatIt->second;
        }
        if (const auto k_EntryPkgIt = snap.m_Graph->m_Packages.find(snap.m_Graph->m_Entry);
            k_EntryPkgIt != snap.m_Graph->m_Packages.end())
        {
            PopulateDependenciesFromGraph(*snap.m_Graph, k_EntryPkgIt->second, snap.m_Dependencies);
        }
        snap.m_Status = QueryStatus::Ok;
    }
    else
    {
        const std::string k_SanitizedResolveErr = SanitizeProjectText(graphRes.error().what(), root, k_Scope->m_Root);
        snap.m_LockState = ClassifyFailedResolveLockState(k_LockPath, graphRes.error());
        if (opts.m_Locked)
        {
            return MakeProjectErrorSnapshot(std::move(snap), "project_error", k_SanitizedResolveErr,
                                            OptionalCauseCode(graphRes.error()));
        }

        snap.m_Status = QueryStatus::Partial;
        snap.m_Warnings.push_back(QueryWarning{
            .m_Code = graphRes.error().m_Code.empty() ? std::string("project_warning") : graphRes.error().m_Code,
            .m_Message = k_SanitizedResolveErr,
        });

        // Build fallback graph from local path dependencies so --features validation
        // and transitive dependency feature sets stay consistent with full resolution.
        Project::Graph fallbackGraph;
        std::string fallbackErr;
        if (BuildFallbackGraphFromPathDeps(root, logicalRoot, k_Scope->m_Root, k_Scope->m_LogicalRoot, fallbackGraph,
                                           fallbackErr))
        {
            Project::FeatureRequest featReq;
            featReq.m_Features = opts.m_Features;
            featReq.m_Defaults = !opts.m_NoDefaultFeatures;
            featReq.m_All = opts.m_AllFeatures;

            auto featRes = Project::TryResolveFeatures(fallbackGraph, featReq);
            if (!featRes)
            {
                return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments",
                                                SanitizeProjectText(featRes.error().what(), root, k_Scope->m_Root),
                                                OptionalCauseCode(featRes.error()));
            }
            snap.m_FeatureSets = std::move(*featRes);
            if (const auto k_EntryFeatIt = snap.m_FeatureSets.find(fallbackGraph.m_Entry);
                k_EntryFeatIt != snap.m_FeatureSets.end())
            {
                snap.m_EnabledFeatures = k_EntryFeatIt->second;
            }
        }
        else
        {
            std::set<std::string> enabled;
            if (opts.m_AllFeatures)
            {
                for (const auto& [k_Name, k_Unused] : k_ManifestPkg->m_Features)
                {
                    (void)k_Unused;
                    enabled.insert(k_Name);
                }
            }
            else if (!opts.m_NoDefaultFeatures)
            {
                enabled.insert(k_ManifestPkg->m_DefaultFeatures.begin(), k_ManifestPkg->m_DefaultFeatures.end());
            }
            for (const std::string& reqFeat : opts.m_Features)
            {
                if (!k_ManifestPkg->m_Features.contains(reqFeat))
                {
                    return MakeProjectErrorSnapshot(std::move(snap), "invalid_arguments",
                                                    "unknown feature '" + reqFeat + "'");
                }
                enabled.insert(reqFeat);
            }
            snap.m_EnabledFeatures.assign(enabled.begin(), enabled.end());
        }

        bool anyUnavailable = false;
        const auto k_ManifestFile = Project::FindManifestFile(root);
        if (k_ManifestFile.has_value())
        {
            PopulateDependenciesFromManifestReadOnly(*k_ManifestFile, root, k_Scope->m_Root, k_Scope->m_LogicalRoot,
                                                     snap.m_LockState, k_SanitizedResolveErr, snap.m_Dependencies,
                                                     anyUnavailable);
        }
        (void)anyUnavailable;
        snap.m_MissingScopes.emplace_back("deps");
    }

    snap.m_Verification = BuildVerificationCommands(snap, opts);
    return snap;
}

auto ExtractProjectSymbols(const ProjectSnapshot& snap, const TargetDescription& target, LanguageMode mode,
                           SymbolIndex& outIndex, std::optional<QueryError>& outError) -> bool
{
    outIndex = SymbolIndex{};
    outError = std::nullopt;

    if (snap.m_Kind != ProjectSnapshot::Kind::Package)
    {
        outError = QueryError{
            .m_Code = "scope_unavailable",
            .m_Message = "project symbol extraction requires a selected package",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    Project::Graph localGraph;
    const Project::Graph* activeGraph = nullptr;
    std::map<std::string, std::vector<std::string>> activeFeatureSets;

    if (snap.m_Graph.has_value())
    {
        activeGraph = &(*snap.m_Graph);
        activeFeatureSets = snap.m_FeatureSets;
    }
    else
    {
        std::string fallbackErr;
        if (!BuildFallbackGraphFromPathDeps(snap.m_PackageRoot, snap.m_PackageRoot, snap.m_WorkspaceRoot,
                                            snap.m_WorkspaceRoot, localGraph, fallbackErr))
        {
            outError = QueryError{
                .m_Code = "project_error",
                .m_Message = fallbackErr.empty()
                                 ? "failed to build in-memory package graph"
                                 : SanitizeProjectText(fallbackErr, snap.m_PackageRoot, snap.m_WorkspaceRoot),
                .m_CauseCode = std::nullopt,
                .m_Candidates = {},
                .m_NextArgv = {},
            };
            return false;
        }
        activeGraph = &localGraph;
        if (!snap.m_FeatureSets.empty())
        {
            activeFeatureSets = snap.m_FeatureSets;
        }
        else if (!snap.m_EnabledFeatures.empty())
        {
            activeFeatureSets.emplace(localGraph.m_Entry, snap.m_EnabledFeatures);
        }
    }

    const auto k_EntryPkgIt = activeGraph->m_Packages.find(activeGraph->m_Entry);
    if (k_EntryPkgIt == activeGraph->m_Packages.end())
    {
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = "entry package missing from package graph",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }
    const Project::Package& entryPkg = k_EntryPkgIt->second;

    const BoundedRead k_Read = ReadBounded(entryPkg.m_Entry, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = "cannot read entry source file: " + RelativePosixPath(entryPkg.m_Entry, snap.m_PackageRoot),
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    Source entrySrc;
    entrySrc.m_Path = entryPkg.m_Entry.string();
    entrySrc.m_Text = k_Read.m_Text;
    Module entryMod;
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = mode;
    if (!TryValidateLexParse(entrySrc, nullptr, parseOpts, entryMod))
    {
        const std::string k_Msg =
            entrySrc.m_Diagnostics.empty()
                ? ("failed to parse entry file: " + RelativePosixPath(entryPkg.m_Entry, snap.m_PackageRoot))
                : SanitizeProjectText(entrySrc.m_Diagnostics.front().m_Message, snap.m_PackageRoot,
                                      snap.m_WorkspaceRoot);
        const std::optional<std::string> k_Cause =
            entrySrc.m_Diagnostics.empty() || entrySrc.m_Diagnostics.front().m_Code.empty()
                ? std::nullopt
                : std::optional<std::string>(entrySrc.m_Diagnostics.front().m_Code);
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = k_Msg,
            .m_CauseCode = k_Cause,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    SourcePlan plan;
    BuildInMemorySourcePlan(*activeGraph, activeGraph->m_Entry, activeFeatureSets, snap.m_ProfileChain, plan);
    if (const auto k_CpkgIt = plan.m_Packages.find(plan.m_EntryPackage); k_CpkgIt != plan.m_Packages.end())
    {
        k_CpkgIt->second.m_Language = std::string(LanguageModeName(mode));
    }

    const PackageSpellingScope k_Spellings(BuildPackageSpellings(plan));
    const BuildConfig k_Build = BuildPackageBuildConfig(target, plan, snap.m_ProfileChain);
    Program program = LoadProgram(entrySrc, std::move(entryMod), entryPkg.m_SourceRoot, &plan, k_Build);
    if (!program.m_Units.empty())
    {
        Check(program, false);
    }

    if (auto diagErr = FindFirstFatalDiagnostic(entrySrc, program, snap.m_PackageRoot, snap.m_WorkspaceRoot))
    {
        outError = std::move(*diagErr);
        return false;
    }
    if (program.m_Units.empty())
    {
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = "project loaded no compilation units",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    AttachDocs(program);

    ExtractOptions extractOpts;
    extractOpts.m_PackageName = snap.m_PackageName;
    extractOpts.m_PackageRoot = snap.m_PackageRoot;
    extractOpts.m_TargetName = target.m_Name != nullptr ? std::string(target.m_Name) : std::string{};
    extractOpts.m_LanguageMode = mode;
    extractOpts.m_StdMode = false;

    outIndex = ExtractProgramSymbols(program, extractOpts);
    const std::optional<Fs::path> k_LockOpt = snap.m_LockRelPath.has_value()
                                                  ? std::optional<Fs::path>(Project::LockPath(snap.m_WorkspaceRoot))
                                                  : std::nullopt;
    const Fs::path k_ManifestPath = snap.m_PackageRoot / "agni.toml";
    outIndex.m_InputDigest = ComputeProgramInputDigest(program, snap.m_PackageRoot, k_ManifestPath, k_LockOpt, target,
                                                       mode, snap.m_ProfileChain, snap.m_EnabledFeatures);
    return true;
}

auto ExtractDependencySymbols(const ProjectSnapshot& snap, std::string_view depAlias, const TargetDescription& target,
                              LanguageMode mode, SymbolIndex& outIndex, std::optional<QueryError>& outError) -> bool
{
    outIndex = SymbolIndex{};
    outError = std::nullopt;

    const DependencyInfo* dep = nullptr;
    std::vector<std::string> aliases;
    aliases.reserve(snap.m_Dependencies.size());
    for (const auto& info : snap.m_Dependencies)
    {
        aliases.push_back(info.m_Alias);
        if (info.m_Alias == depAlias)
        {
            dep = &info;
        }
    }
    if (dep == nullptr)
    {
        std::sort(aliases.begin(), aliases.end());
        outError = QueryError{
            .m_Code = "not_found",
            .m_Message = "unknown dependency alias '" + std::string(depAlias) + "'",
            .m_CauseCode = std::nullopt,
            .m_Candidates = std::move(aliases),
            .m_NextArgv = {},
        };
        return false;
    }

    if (dep->m_IndexCoverage != "on_demand" || dep->m_Entry.empty() || !IsRegularFileNoThrow(dep->m_Entry))
    {
        outError = QueryError{
            .m_Code = "scope_unavailable",
            .m_Message = dep->m_Reason.has_value() && !dep->m_Reason->empty()
                             ? SanitizeProjectText(*dep->m_Reason, snap.m_PackageRoot, snap.m_WorkspaceRoot)
                             : ("dependency '" + std::string(depAlias) + "' is unavailable"),
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    Project::Graph depGraph;
    std::string entryPkgId;
    std::map<std::string, std::vector<std::string>> featureSets;

    if (snap.m_Graph.has_value() && !dep->m_PackageId.empty() && snap.m_Graph->m_Packages.contains(dep->m_PackageId))
    {
        depGraph = *snap.m_Graph;
        entryPkgId = dep->m_PackageId;
        depGraph.m_Entry = entryPkgId;
        featureSets = snap.m_FeatureSets;
    }
    else
    {
        std::string fallbackErr;
        if (!BuildFallbackGraphFromPathDeps(dep->m_Root, dep->m_LogicalRoot, snap.m_WorkspaceRoot, snap.m_WorkspaceRoot,
                                            depGraph, fallbackErr))
        {
            outError = QueryError{
                .m_Code = "project_error",
                .m_Message = fallbackErr.empty() ? "failed to build in-memory dependency graph"
                                                 : SanitizeProjectText(fallbackErr, dep->m_Root, snap.m_WorkspaceRoot),
                .m_CauseCode = std::nullopt,
                .m_Candidates = {},
                .m_NextArgv = {},
            };
            return false;
        }
        entryPkgId = depGraph.m_Entry;
        if (snap.m_FeatureSets.contains(entryPkgId))
        {
            featureSets = snap.m_FeatureSets;
        }
        else
        {
            Project::FeatureRequest featReq;
            featReq.m_Defaults = true;
            if (auto featRes = Project::TryResolveFeatures(depGraph, featReq))
            {
                featureSets = std::move(*featRes);
            }
        }
    }

    const auto k_DepPkgIt = depGraph.m_Packages.find(entryPkgId);
    if (k_DepPkgIt == depGraph.m_Packages.end())
    {
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = "dependency package missing from package graph",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }
    const Project::Package& depPkg = k_DepPkgIt->second;

    const BoundedRead k_Read = ReadBounded(depPkg.m_Entry, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message =
                "cannot read dependency entry source file: " + RelativePosixPath(depPkg.m_Entry, depPkg.m_Root),
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    const LanguageMode k_DepMode = dep->m_LanguageMode;
    Source entrySrc;
    entrySrc.m_Path = depPkg.m_Entry.string();
    entrySrc.m_Text = k_Read.m_Text;
    Module entryMod;
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = k_DepMode;
    if (!TryValidateLexParse(entrySrc, nullptr, parseOpts, entryMod))
    {
        const std::string k_Msg =
            entrySrc.m_Diagnostics.empty()
                ? ("failed to parse dependency entry file: " + RelativePosixPath(depPkg.m_Entry, depPkg.m_Root))
                : SanitizeProjectText(entrySrc.m_Diagnostics.front().m_Message, depPkg.m_Root, snap.m_WorkspaceRoot);
        const std::optional<std::string> k_Cause =
            entrySrc.m_Diagnostics.empty() || entrySrc.m_Diagnostics.front().m_Code.empty()
                ? std::nullopt
                : std::optional<std::string>(entrySrc.m_Diagnostics.front().m_Code);
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = k_Msg,
            .m_CauseCode = k_Cause,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    SourcePlan plan;
    BuildInMemorySourcePlan(depGraph, entryPkgId, featureSets, snap.m_ProfileChain, plan);
    const PackageSpellingScope k_Spellings(BuildPackageSpellings(plan));
    const BuildConfig k_Build = BuildPackageBuildConfig(target, plan, snap.m_ProfileChain);
    Program program = LoadProgram(entrySrc, std::move(entryMod), depPkg.m_SourceRoot, &plan, k_Build);
    if (!program.m_Units.empty())
    {
        Check(program, false);
    }

    if (auto diagErr = FindFirstFatalDiagnostic(entrySrc, program, depPkg.m_Root, snap.m_WorkspaceRoot))
    {
        outError = std::move(*diagErr);
        return false;
    }
    if (program.m_Units.empty())
    {
        outError = QueryError{
            .m_Code = "project_error",
            .m_Message = "dependency loaded no compilation units",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    AttachDocs(program);

    std::string entryModSpelling;
    std::set<std::string> localModSpellings;
    for (const auto& unitPtr : program.m_Units)
    {
        if (unitPtr == nullptr || unitPtr->m_Module.m_Inactive || unitPtr->m_ShippedStd)
        {
            continue;
        }
        if (unitPtr->m_PackageId == entryPkgId)
        {
            const std::string k_Spelled = Doc::SpellModule(unitPtr->m_Module.m_Name);
            if (unitPtr->m_Source == &entrySrc)
            {
                entryModSpelling = k_Spelled;
            }
            localModSpellings.insert(k_Spelled);
        }
    }
    std::set<std::string> otherPkgPrefixes;
    for (const auto& [k_Id, k_Cpkg] : plan.m_Packages)
    {
        if (k_Id != entryPkgId && !k_Cpkg.m_Label.empty())
        {
            otherPkgPrefixes.insert(k_Cpkg.m_Label);
        }
    }

    std::vector<std::string> depFeatures;
    if (const auto k_FeatIt = featureSets.find(entryPkgId); k_FeatIt != featureSets.end())
    {
        depFeatures = k_FeatIt->second;
    }

    ExtractOptions extractOpts;
    extractOpts.m_PackageName = std::string(depAlias);
    extractOpts.m_PackageRoot = depPkg.m_Root;
    extractOpts.m_TargetName = target.m_Name != nullptr ? std::string(target.m_Name) : std::string{};
    extractOpts.m_LanguageMode = k_DepMode;
    extractOpts.m_StdMode = false;

    outIndex = ExtractProgramSymbols(program, extractOpts);
    RewriteDependencyIndexForAlias(outIndex, depAlias, depPkg.m_Name, entryPkgId, entryModSpelling, localModSpellings,
                                   otherPkgPrefixes, depPkg.m_Root);

    const Fs::path k_DepManifest = depPkg.m_Root / "agni.toml";
    std::string extraTag = "dep:";
    extraTag.append(depAlias);
    extraTag.push_back(':');
    extraTag.append(LanguageModeName(mode));
    outIndex.m_InputDigest = ComputeProgramInputDigest(program, depPkg.m_Root, k_DepManifest, std::nullopt, target,
                                                       k_DepMode, snap.m_ProfileChain, depFeatures, extraTag);
    return true;
}

} // namespace Agni::Query

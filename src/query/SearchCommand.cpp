#include "query/SearchCommand.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Target.hpp"
#include "protocol/Json.hpp"
#include "query/LanguageSelect.hpp"
#include "query/ProjectQuery.hpp"
#include "query/QueryJson.hpp"
#include "query/SymbolExtract.hpp"
#include "query/SymbolModel.hpp"
#include "query/SymbolSearch.hpp"

namespace Agni::Query
{
namespace
{

namespace Fs = std::filesystem;

struct SearchArgs
{
    bool m_Help = false;
    bool m_Offline = false;
    bool m_Release = false;
    bool m_Locked = false;
    bool m_AllFeatures = false;
    bool m_NoDefaultFeatures = false;
    bool m_HasLimit = false;
    bool m_HasOffset = false;
    size_t m_Limit = k_DefaultLimit;
    size_t m_Offset = 0;
    OutputFormat m_Format = OutputFormat::Text;
    std::optional<std::string> m_Query;
    std::optional<std::string> m_Module;
    std::optional<std::string> m_Kind;
    std::optional<std::string> m_Scope;
    std::optional<std::string> m_Dependency;
    std::optional<std::string> m_SourceFile;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Profile;
    std::vector<std::string> m_Features;
};

auto IsValidLanguageFlag(std::string_view value) -> bool
{
    return value == "2026" || value == "legacy";
}

auto IsValidScopeFlag(std::string_view value) -> bool
{
    return value == "std" || value == "project" || value == "deps" || value == "all";
}

auto ParseFormatFlag(std::string_view value) -> std::optional<OutputFormat>
{
    if (value == "text")
    {
        return OutputFormat::Text;
    }
    if (value == "json")
    {
        return OutputFormat::Json;
    }
    return std::nullopt;
}

auto ParseUnsignedSize(std::string_view text) -> std::optional<size_t>
{
    if (text.empty() || text.front() == '-' || text.front() == '+')
    {
        return std::nullopt;
    }
    size_t value = 0;
    const char* const k_Begin = text.data();
    const char* const k_End = text.data() + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, value);
    if (k_Ec != std::errc{} || k_Ptr != k_End)
    {
        return std::nullopt;
    }
    return value;
}

auto MatchesFlag(std::string_view arg, std::string_view flag) -> bool
{
    if (arg == flag)
    {
        return true;
    }
    return arg.starts_with(flag) && arg.size() > flag.size() && arg[flag.size()] == '=';
}

auto ReadFlagValue(int argc, const char* const* argv, int& index, std::string_view flag,
                   std::optional<std::string>& out, std::string& errorMessage) -> bool
{
    const std::string_view k_Arg(argv[index]);
    std::string_view value;
    if (k_Arg == flag)
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for " + std::string(flag);
            return false;
        }
        value = std::string_view(argv[++index]);
    }
    else if (k_Arg.starts_with(flag) && k_Arg.size() > flag.size() && k_Arg[flag.size()] == '=')
    {
        value = k_Arg.substr(flag.size() + 1);
    }
    else
    {
        return false;
    }

    if (out.has_value())
    {
        errorMessage = "duplicate flag " + std::string(flag);
        return false;
    }
    out = std::string(value);
    return true;
}

auto AppendFeaturesFlag(int argc, const char* const* argv, int& index, std::vector<std::string>& out,
                        std::string& errorMessage) -> bool
{
    const std::string_view k_Arg(argv[index]);
    std::string_view value;
    if (k_Arg == "--features")
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for --features";
            return false;
        }
        value = std::string_view(argv[++index]);
    }
    else if (k_Arg.starts_with("--features="))
    {
        value = k_Arg.substr(std::string_view("--features=").size());
    }
    else
    {
        return false;
    }

    if (value.empty())
    {
        errorMessage = "invalid --features value (must be non-empty)";
        return false;
    }

    size_t pos = 0;
    while (pos <= value.size())
    {
        const size_t k_Comma = value.find(',', pos);
        const size_t k_End = (k_Comma == std::string_view::npos) ? value.size() : k_Comma;
        const std::string_view k_Item = value.substr(pos, k_End - pos);
        if (k_Item.empty())
        {
            errorMessage = "invalid --features value (empty feature name)";
            return false;
        }
        out.emplace_back(k_Item);
        if (k_Comma == std::string_view::npos)
        {
            break;
        }
        pos = k_Comma + 1;
    }
    return true;
}

auto ToOptionalView(const std::optional<std::string>& value) -> std::optional<std::string_view>
{
    if (!value.has_value())
    {
        return std::nullopt;
    }
    return std::string_view(*value);
}

auto MakeSelectionInfoFromArgs(const SearchArgs& args) -> SelectionInfo
{
    SelectionInfo sel;
    if (args.m_SourceFile.has_value())
    {
        sel.m_Scope = "file";
    }
    else if (args.m_Scope.has_value())
    {
        sel.m_Scope = args.m_Scope;
    }
    else if (args.m_Dependency.has_value())
    {
        sel.m_Scope = "deps";
    }
    sel.m_Language = args.m_Language;
    sel.m_Target = args.m_Target;
    if (args.m_ManifestPath.has_value())
    {
        sel.m_ManifestPath = SanitizeManifestDisplayPath(*args.m_ManifestPath);
    }
    sel.m_Profile = args.m_Profile;
    return sel;
}

auto MakeSelectionInfoFromSnapshot(const ProjectSnapshot& snap, std::string_view scope) -> SelectionInfo
{
    SelectionInfo sel;
    sel.m_Scope = std::string(scope);
    if (!snap.m_LanguageName.empty())
    {
        sel.m_Language = snap.m_LanguageName;
    }
    if (!snap.m_LanguageSource.empty())
    {
        sel.m_LanguageSource = snap.m_LanguageSource;
    }
    if (!snap.m_SelectedTarget.empty())
    {
        sel.m_Target = snap.m_SelectedTarget;
    }
    if (!snap.m_ManifestRelPath.empty())
    {
        sel.m_ManifestPath = snap.m_ManifestRelPath;
    }
    if (snap.m_Kind == ProjectSnapshot::Kind::Package && !snap.m_PackageName.empty())
    {
        sel.m_Member = snap.m_PackageName;
    }
    if (!snap.m_Profile.empty())
    {
        sel.m_Profile = snap.m_Profile;
    }
    return sel;
}

auto MakeProjectQueryOptions(const SearchArgs& args) -> ProjectQueryOptions
{
    ProjectQueryOptions opts;
    opts.m_ManifestPath = args.m_ManifestPath;
    opts.m_Language = args.m_Language;
    opts.m_Target = args.m_Target;
    opts.m_Profile = args.m_Profile;
    opts.m_Release = args.m_Release;
    opts.m_Locked = args.m_Locked;
    opts.m_Features = args.m_Features;
    opts.m_AllFeatures = args.m_AllFeatures;
    opts.m_NoDefaultFeatures = args.m_NoDefaultFeatures;
    return opts;
}

auto JoinCommaRaw(const std::vector<std::string>& items) -> std::string
{
    std::string out;
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(',');
        }
        out.append(items[i]);
    }
    return out;
}

void AppendActiveSelectionFlags(const SearchArgs& args, std::vector<std::string>& argv)
{
    if (args.m_Scope.has_value())
    {
        argv.emplace_back("--scope");
        argv.push_back(*args.m_Scope);
    }
    if (args.m_Dependency.has_value())
    {
        argv.emplace_back("--dependency");
        argv.push_back(*args.m_Dependency);
    }
    if (args.m_SourceFile.has_value())
    {
        argv.emplace_back("--source-file");
        argv.push_back(*args.m_SourceFile);
    }
    if (args.m_ManifestPath.has_value())
    {
        argv.emplace_back("--manifest-path");
        argv.push_back(SanitizeManifestDisplayPath(*args.m_ManifestPath));
    }
    if (args.m_Language.has_value())
    {
        argv.emplace_back("--language");
        argv.push_back(*args.m_Language);
    }
    if (args.m_Target.has_value())
    {
        argv.emplace_back("--target");
        argv.push_back(*args.m_Target);
    }
    if (args.m_Profile.has_value())
    {
        argv.emplace_back("--profile");
        argv.push_back(*args.m_Profile);
    }
    if (args.m_Release)
    {
        argv.emplace_back("--release");
    }
    if (!args.m_Features.empty())
    {
        argv.emplace_back("--features");
        argv.push_back(JoinCommaRaw(args.m_Features));
    }
    if (args.m_AllFeatures)
    {
        argv.emplace_back("--all-features");
    }
    if (args.m_NoDefaultFeatures)
    {
        argv.emplace_back("--no-default-features");
    }
    if (args.m_Locked)
    {
        argv.emplace_back("--locked");
    }
}

auto FormatArgvTailForText(const std::vector<std::string>& argv) -> std::string
{
    std::string out;
    for (const auto& raw : argv)
    {
        out.push_back(' ');
        const std::string k_Clean = SanitizeTerminalText(raw);
        const bool k_NeedsQuotes = k_Clean.empty() || k_Clean.find_first_of(" \t\n\"'") != std::string::npos;
        if (!k_NeedsQuotes)
        {
            out.append(k_Clean);
            continue;
        }
        out.push_back('"');
        for (const char k_Ch : k_Clean)
        {
            if (k_Ch == '"' || k_Ch == '\\')
            {
                out.push_back('\\');
            }
            out.push_back(k_Ch);
        }
        out.push_back('"');
    }
    return out;
}

auto MakeFetchNextArgv(const SearchArgs& args) -> std::vector<std::string>
{
    std::vector<std::string> argv = {"agni", "fetch"};
    if (args.m_ManifestPath.has_value())
    {
        argv.emplace_back("--manifest-path");
        argv.push_back(SanitizeManifestDisplayPath(*args.m_ManifestPath));
    }
    if (args.m_Locked)
    {
        argv.emplace_back("--locked");
    }
    if (args.m_Offline)
    {
        argv.emplace_back("--offline");
    }
    return argv;
}

auto MakeMemberCandidates(const ProjectSnapshot& snap) -> std::vector<std::string>
{
    std::vector<std::string> candidates;
    candidates.reserve(snap.m_Members.size());
    for (const auto& member : snap.m_Members)
    {
        if (!member.m_ManifestRelPath.empty())
        {
            candidates.push_back(member.m_ManifestRelPath);
        }
    }
    return candidates;
}

auto MakeOutsideProjectError() -> QueryError
{
    return QueryError{"scope_unavailable",
                      "not inside an Agni project; pass --manifest-path or use --scope std",
                      std::nullopt,
                      {},
                      {}};
}

auto MakeVirtualWorkspaceError(const ProjectSnapshot& snap) -> QueryError
{
    return QueryError{"scope_unavailable",
                      "virtual workspace root requires selecting a member via --manifest-path <member>/agni.toml",
                      "selection_required",
                      MakeMemberCandidates(snap),
                      {}};
}

auto ProjectErrorExitCode(const QueryError& err) -> int
{
    return err.m_Code == "invalid_arguments" ? 2 : 1;
}

void AddUniqueMissingScope(std::vector<std::string>& missingScopes, std::string_view scope)
{
    for (const auto& existing : missingScopes)
    {
        if (existing == scope)
        {
            return;
        }
    }
    missingScopes.emplace_back(scope);
}

void MergeSymbolRecords(SymbolIndex& dst, const SymbolIndex& src, std::set<std::string>& seenIds)
{
    if (dst.m_Target.empty() && !src.m_Target.empty())
    {
        dst.m_Target = src.m_Target;
    }
    if (dst.m_LanguageMode.empty() && !src.m_LanguageMode.empty())
    {
        dst.m_LanguageMode = src.m_LanguageMode;
    }
    dst.m_Records.reserve(dst.m_Records.size() + src.m_Records.size());
    for (const auto& rec : src.m_Records)
    {
        if (!rec.m_Id.empty())
        {
            if (!seenIds.insert(rec.m_Id).second)
            {
                continue;
            }
        }
        dst.m_Records.push_back(rec);
    }
}

void SortSymbolIndexRecords(SymbolIndex& index)
{
    std::sort(index.m_Records.begin(), index.m_Records.end(),
              [](const SymbolRecord& lhs, const SymbolRecord& rhs)
              {
                  return std::tie(lhs.m_Path, lhs.m_Kind, lhs.m_Id) < std::tie(rhs.m_Path, rhs.m_Kind, rhs.m_Id);
              });
}

auto MakeSelectionInfo(const ModeSelection& modeSel, std::string_view scope) -> SelectionInfo
{
    SelectionInfo sel;
    sel.m_Scope = std::string(scope);
    sel.m_Language = modeSel.m_ModeName;
    sel.m_LanguageSource = modeSel.m_Source;
    if (!modeSel.m_Target.empty())
    {
        sel.m_Target = modeSel.m_Target;
    }
    sel.m_ManifestPath = modeSel.m_ManifestPath;
    return sel;
}

void PrintSearchUsage()
{
    std::cout << "usage: agni search QUERY [--module MOD] [--kind KIND] [--scope std|project|deps|all]\n"
              << "                   [--dependency ALIAS] [--source-file PATH] [--language 2026|legacy]\n"
              << "                   [--target T] [--manifest-path PATH] [--profile PROFILE] [--release]\n"
              << "                   [--features F1,F2] [--all-features] [--no-default-features] [--locked]\n"
              << "                   [--limit N] [--offset N] [--format text|json] [--offline]\n";
}

auto ParseSearchArgs(int argc, const char* const* argv, SearchArgs& args) -> std::optional<QueryError>
{
    std::optional<std::string> formatStr;
    std::optional<std::string> limitStr;
    std::optional<std::string> offsetStr;
    bool positionalOnly = false;

    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        const std::string_view k_Arg(argv[i]);
        std::string errMsg;
        if (!positionalOnly && k_Arg == "--")
        {
            positionalOnly = true;
            continue;
        }
        if (!positionalOnly && (k_Arg == "--help" || k_Arg == "-h"))
        {
            args.m_Help = true;
            return std::nullopt;
        }
        if (!positionalOnly && k_Arg == "--offline")
        {
            args.m_Offline = true;
        }
        else if (!positionalOnly && k_Arg == "--release")
        {
            args.m_Release = true;
        }
        else if (!positionalOnly && k_Arg == "--locked")
        {
            args.m_Locked = true;
        }
        else if (!positionalOnly && k_Arg == "--all-features")
        {
            args.m_AllFeatures = true;
        }
        else if (!positionalOnly && k_Arg == "--no-default-features")
        {
            args.m_NoDefaultFeatures = true;
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--module"))
        {
            if (!ReadFlagValue(argc, argv, i, "--module", args.m_Module, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--kind"))
        {
            if (!ReadFlagValue(argc, argv, i, "--kind", args.m_Kind, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--scope"))
        {
            if (!ReadFlagValue(argc, argv, i, "--scope", args.m_Scope, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--dependency"))
        {
            if (!ReadFlagValue(argc, argv, i, "--dependency", args.m_Dependency, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--source-file"))
        {
            if (!ReadFlagValue(argc, argv, i, "--source-file", args.m_SourceFile, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--language"))
        {
            if (!ReadFlagValue(argc, argv, i, "--language", args.m_Language, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--target"))
        {
            if (!ReadFlagValue(argc, argv, i, "--target", args.m_Target, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--manifest-path"))
        {
            if (!ReadFlagValue(argc, argv, i, "--manifest-path", args.m_ManifestPath, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--profile"))
        {
            if (!ReadFlagValue(argc, argv, i, "--profile", args.m_Profile, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--features"))
        {
            if (!AppendFeaturesFlag(argc, argv, i, args.m_Features, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--limit"))
        {
            if (!ReadFlagValue(argc, argv, i, "--limit", limitStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
            args.m_HasLimit = true;
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--offset"))
        {
            if (!ReadFlagValue(argc, argv, i, "--offset", offsetStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
            args.m_HasOffset = true;
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--format"))
        {
            if (!ReadFlagValue(argc, argv, i, "--format", formatStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && k_Arg.starts_with('-'))
        {
            return QueryError{
                "invalid_arguments", "unknown flag '" + SanitizeTerminalText(k_Arg) + "'", std::nullopt, {}, {}};
        }
        else
        {
            if (args.m_Query.has_value())
            {
                return QueryError{"invalid_arguments", "expected at most one query argument", std::nullopt, {}, {}};
            }
            args.m_Query = std::string(k_Arg);
        }
    }

    if (formatStr.has_value())
    {
        const auto k_Fmt = ParseFormatFlag(*formatStr);
        if (!k_Fmt.has_value())
        {
            return QueryError{
                "invalid_arguments", "invalid --format value (expected text or json)", std::nullopt, {}, {}};
        }
        args.m_Format = *k_Fmt;
    }

    if (args.m_Language.has_value() && !IsValidLanguageFlag(*args.m_Language))
    {
        return QueryError{
            "invalid_arguments", "invalid --language value (expected 2026 or legacy)", std::nullopt, {}, {}};
    }

    if (args.m_Target.has_value() && (args.m_Target->empty() || args.m_Target->size() > k_MaxQueryLength))
    {
        return QueryError{"invalid_arguments", "invalid --target value", std::nullopt, {}, {}};
    }

    if (args.m_ManifestPath.has_value() && args.m_ManifestPath->empty())
    {
        return QueryError{
            "invalid_arguments", "invalid --manifest-path value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_Profile.has_value() && args.m_Profile->empty())
    {
        return QueryError{"invalid_arguments", "invalid --profile value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (limitStr.has_value())
    {
        const auto k_Limit = ParseUnsignedSize(*limitStr);
        if (!k_Limit.has_value() || *k_Limit < 1 || *k_Limit > k_MaxLimit)
        {
            return QueryError{"invalid_arguments",
                              "invalid --limit value (expected integer between 1 and " + std::to_string(k_MaxLimit) +
                                  ")",
                              std::nullopt,
                              {},
                              {}};
        }
        args.m_Limit = *k_Limit;
    }

    if (offsetStr.has_value())
    {
        const auto k_Offset = ParseUnsignedSize(*offsetStr);
        if (!k_Offset.has_value() || *k_Offset > static_cast<size_t>(std::numeric_limits<int64_t>::max()))
        {
            return QueryError{
                "invalid_arguments", "invalid --offset value (expected non-negative integer)", std::nullopt, {}, {}};
        }
        args.m_Offset = *k_Offset;
    }

    if (args.m_Scope.has_value() && !IsValidScopeFlag(*args.m_Scope))
    {
        return QueryError{
            "invalid_arguments", "invalid --scope value (expected std, project, deps, or all)", std::nullopt, {}, {}};
    }

    if (args.m_Module.has_value() && args.m_Module->empty())
    {
        return QueryError{"invalid_arguments", "invalid --module value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_Kind.has_value() && args.m_Kind->empty())
    {
        return QueryError{"invalid_arguments", "invalid --kind value (must be non-empty)", std::nullopt, {}, {}};
    }
    if (args.m_Release && args.m_Profile.has_value() && *args.m_Profile != "release")
    {
        return QueryError{"invalid_arguments",
                          "--release cannot be combined with --profile '" + *args.m_Profile + "'",
                          std::nullopt,
                          {},
                          {}};
    }

    if (args.m_Dependency.has_value() && args.m_Dependency->empty())
    {
        return QueryError{"invalid_arguments", "invalid --dependency value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_SourceFile.has_value() && args.m_SourceFile->empty())
    {
        return QueryError{"invalid_arguments", "invalid --source-file value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_SourceFile.has_value())
    {
        if (args.m_Dependency.has_value() ||
            (args.m_Scope.has_value() && (*args.m_Scope == "project" || *args.m_Scope == "deps")))
        {
            return QueryError{"invalid_arguments",
                              "--source-file cannot be combined with --dependency or --scope project|deps",
                              std::nullopt,
                              {},
                              {}};
        }
    }

    if (args.m_Dependency.has_value() && args.m_Scope.has_value() &&
        (*args.m_Scope == "std" || *args.m_Scope == "project"))
    {
        return QueryError{
            "invalid_arguments", "--dependency cannot be combined with --scope " + *args.m_Scope, std::nullopt, {}, {}};
    }

    if (!args.m_Query.has_value())
    {
        return QueryError{"invalid_arguments", "missing required QUERY argument", std::nullopt, {}, {}};
    }
    if (args.m_Query->empty() || args.m_Query->size() > k_MaxQueryLength)
    {
        return QueryError{"invalid_arguments",
                          "QUERY must be between 1 and " + std::to_string(k_MaxQueryLength) + " bytes",
                          std::nullopt,
                          {},
                          {}};
    }

    return std::nullopt;
}

auto ResolveTargetPtrFromName(std::string_view targetName) -> const TargetDescription*
{
    if (!targetName.empty())
    {
        if (const TargetDescription* const k_Found = FindTarget(targetName); k_Found != nullptr)
        {
            return k_Found;
        }
    }
    return &HostTarget();
}

auto ResolveTargetPtr(const ModeSelection& modeSel) -> const TargetDescription*
{
    return ResolveTargetPtrFromName(modeSel.m_Target);
}

} // namespace

auto RunSearch(int argc, const char* const* argv, const CommandContext& ctx) -> int
{
    const OutputFormat k_InitialFormat = WantsJsonFormat(argc, argv) ? OutputFormat::Json : OutputFormat::Text;
    const ToolchainInfo k_Toolchain = MakeToolchainInfo(ctx.m_BuildId);

    SearchArgs args;
    const auto k_ParseErr = ParseSearchArgs(argc, argv, args);
    if (k_ParseErr.has_value())
    {
        const OutputFormat k_ErrFormat = k_InitialFormat == OutputFormat::Json ? OutputFormat::Json : args.m_Format;
        return EmitError("search", k_ErrFormat, k_Toolchain, MakeSelectionInfoFromArgs(args), *k_ParseErr, 2);
    }

    if (args.m_Help)
    {
        PrintSearchUsage();
        return 0;
    }

    const std::string_view k_RequestedScope =
        args.m_SourceFile.has_value()
            ? std::string_view("file")
            : (args.m_Scope.has_value()
                   ? std::string_view(*args.m_Scope)
                   : (args.m_Dependency.has_value() ? std::string_view("deps") : std::string_view("std")));

    SelectionInfo sel = MakeSelectionInfoFromArgs(args);
    sel.m_Scope = std::string(k_RequestedScope);

    SymbolIndex index;
    QueryStatus status = QueryStatus::Ok;
    std::vector<QueryWarning> warnings;
    std::vector<std::string> missingScopes;

    if (k_RequestedScope == "file" || k_RequestedScope == "std")
    {
        const ModeSelection k_ModeSel = ResolveModeAndTarget(
            ToOptionalView(args.m_Language), ToOptionalView(args.m_Target), ToOptionalView(args.m_ManifestPath));
        sel = MakeSelectionInfo(k_ModeSel, k_RequestedScope);
        sel.m_Profile = args.m_Profile;
        if (k_ModeSel.m_Error.has_value())
        {
            const QueryError k_Err{"invalid_arguments", *k_ModeSel.m_Error, std::nullopt, {}, {}};
            return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, 2);
        }

        const TargetDescription* const k_Target = ResolveTargetPtr(k_ModeSel);
        if (k_RequestedScope == "file")
        {
            if (!args.m_SourceFile.has_value())
            {
                const QueryError k_Err{"invalid_arguments", "missing --source-file value", std::nullopt, {}, {}};
                return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, 2);
            }
            std::string extractErr;
            if (!ExtractSourceFileSymbols(Fs::path(*args.m_SourceFile), *k_Target, k_ModeSel.m_Mode, index, extractErr))
            {
                const QueryError k_Err{"source_error",
                                       extractErr.empty() ? "failed to extract symbols from source file" : extractErr,
                                       std::nullopt,
                                       {},
                                       {}};
                return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, 1);
            }
        }
        else
        {
            std::optional<QueryError> loadErr;
            if (!LoadOrBuildStdIndexForSearch(*k_Target, k_ModeSel.m_Mode, index, loadErr))
            {
                const QueryError k_Err = loadErr.has_value()
                                             ? *loadErr
                                             : QueryError{"index_unavailable",
                                                          "standard library symbol index is unavailable",
                                                          std::nullopt,
                                                          {},
                                                          {}};
                return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, 1);
            }
        }
    }
    else
    {
        const ProjectSnapshot k_Snap = InspectProjectReadOnly(MakeProjectQueryOptions(args));
        sel = MakeSelectionInfoFromSnapshot(k_Snap, k_RequestedScope);
        if (k_Snap.m_Kind == ProjectSnapshot::Kind::Error)
        {
            if (!sel.m_ManifestPath.has_value() && args.m_ManifestPath.has_value())
            {
                sel.m_ManifestPath = SanitizeManifestDisplayPath(*args.m_ManifestPath);
            }
            if (!sel.m_Profile.has_value())
            {
                sel.m_Profile = args.m_Profile;
            }
            const QueryError k_Err =
                k_Snap.m_Error.has_value()
                    ? *k_Snap.m_Error
                    : QueryError{"project_error", "failed to inspect project metadata", std::nullopt, {}, {}};
            return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, ProjectErrorExitCode(k_Err));
        }

        const TargetDescription* const k_Target = ResolveTargetPtrFromName(k_Snap.m_SelectedTarget);
        const LanguageMode k_EffectiveMode = k_Snap.m_LanguageMode;

        if (k_RequestedScope == "project")
        {
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
            {
                return EmitError("search", args.m_Format, k_Toolchain, sel, MakeOutsideProjectError(), 1);
            }
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::VirtualWorkspace)
            {
                return EmitError("search", args.m_Format, k_Toolchain, sel, MakeVirtualWorkspaceError(k_Snap), 1);
            }
            std::optional<QueryError> projErr;
            if (!ExtractProjectSymbols(k_Snap, *k_Target, k_EffectiveMode, index, projErr))
            {
                const QueryError k_Err =
                    projErr.has_value()
                        ? *projErr
                        : QueryError{"project_error", "failed to extract project symbols", std::nullopt, {}, {}};
                return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, ProjectErrorExitCode(k_Err));
            }
        }
        else if (k_RequestedScope == "deps")
        {
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
            {
                return EmitError("search", args.m_Format, k_Toolchain, sel, MakeOutsideProjectError(), 1);
            }
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::VirtualWorkspace)
            {
                return EmitError("search", args.m_Format, k_Toolchain, sel, MakeVirtualWorkspaceError(k_Snap), 1);
            }
            if (args.m_Dependency.has_value())
            {
                std::optional<QueryError> depErr;
                if (!ExtractDependencySymbols(k_Snap, *args.m_Dependency, *k_Target, k_EffectiveMode, index, depErr))
                {
                    const QueryError k_Err =
                        depErr.has_value()
                            ? *depErr
                            : QueryError{"dependency_unavailable",
                                         "dependency '" + SanitizeTerminalText(*args.m_Dependency) + "' is unavailable",
                                         std::nullopt,
                                         {},
                                         {}};
                    return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, ProjectErrorExitCode(k_Err));
                }
            }
            else
            {
                std::set<std::string> seenIds;
                size_t loadedDeps = 0;
                for (const auto& dep : k_Snap.m_Dependencies)
                {
                    SymbolIndex depIdx;
                    std::optional<QueryError> depErr;
                    if (ExtractDependencySymbols(k_Snap, dep.m_Alias, *k_Target, k_EffectiveMode, depIdx, depErr))
                    {
                        MergeSymbolRecords(index, depIdx, seenIds);
                        ++loadedDeps;
                    }
                    else
                    {
                        AddUniqueMissingScope(missingScopes, "deps:" + dep.m_Alias);
                        const std::string k_Code = depErr.has_value() ? depErr->m_Code : "dependency_unavailable";
                        std::string msg;
                        if (depErr.has_value() && !depErr->m_Message.empty())
                        {
                            msg = depErr->m_Message;
                        }
                        else
                        {
                            msg = "dependency '" + SanitizeTerminalText(dep.m_Alias) + "' is unavailable";
                            if (dep.m_Reason.has_value() && !dep.m_Reason->empty())
                            {
                                msg.append(": " + *dep.m_Reason);
                            }
                        }
                        warnings.push_back(QueryWarning{k_Code, std::move(msg)});
                        status = QueryStatus::Partial;
                    }
                }
                if (!k_Snap.m_Dependencies.empty() && loadedDeps == 0)
                {
                    std::string errMsg = "no direct dependencies are available locally for indexing";
                    if (!warnings.empty())
                    {
                        errMsg.append(": " + warnings[0].m_Message);
                    }
                    const QueryError k_Err{
                        "scope_unavailable", std::move(errMsg), std::nullopt, {}, MakeFetchNextArgv(args)};
                    return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, 1);
                }
                SortSymbolIndexRecords(index);
            }
        }
        else // "all"
        {
            std::set<std::string> seenIds;

            SymbolIndex stdIdx;
            std::optional<QueryError> stdErr;
            if (LoadOrBuildStdIndexForSearch(*k_Target, k_EffectiveMode, stdIdx, stdErr))
            {
                MergeSymbolRecords(index, stdIdx, seenIds);
            }
            else
            {
                AddUniqueMissingScope(missingScopes, "std");
                warnings.push_back(QueryWarning{stdErr.has_value() ? stdErr->m_Code : "index_unavailable",
                                                stdErr.has_value() && !stdErr->m_Message.empty()
                                                    ? stdErr->m_Message
                                                    : "standard library symbol index is unavailable"});
                status = QueryStatus::Partial;
            }

            if (k_Snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
            {
                AddUniqueMissingScope(missingScopes, "project");
                AddUniqueMissingScope(missingScopes, "deps");
                warnings.push_back(QueryWarning{
                    "scope_unavailable", "not inside an Agni project; project and dependency scopes are unavailable"});
                status = QueryStatus::Partial;
            }
            else if (k_Snap.m_Kind == ProjectSnapshot::Kind::VirtualWorkspace)
            {
                AddUniqueMissingScope(missingScopes, "project");
                AddUniqueMissingScope(missingScopes, "deps");
                warnings.push_back(QueryWarning{
                    "selection_required", "virtual workspace root requires selecting a member via --manifest-path "
                                          "<member>/agni.toml"});
                status = QueryStatus::Partial;
            }
            else
            {
                SymbolIndex projIdx;
                std::optional<QueryError> projErr;
                if (ExtractProjectSymbols(k_Snap, *k_Target, k_EffectiveMode, projIdx, projErr))
                {
                    MergeSymbolRecords(index, projIdx, seenIds);
                }
                else
                {
                    AddUniqueMissingScope(missingScopes, "project");
                    warnings.push_back(QueryWarning{projErr.has_value() ? projErr->m_Code : "project_error",
                                                    projErr.has_value() && !projErr->m_Message.empty()
                                                        ? projErr->m_Message
                                                        : "failed to extract project symbols"});
                    status = QueryStatus::Partial;
                }

                if (args.m_Dependency.has_value())
                {
                    SymbolIndex depIdx;
                    std::optional<QueryError> depErr;
                    if (ExtractDependencySymbols(k_Snap, *args.m_Dependency, *k_Target, k_EffectiveMode, depIdx,
                                                 depErr))
                    {
                        MergeSymbolRecords(index, depIdx, seenIds);
                    }
                    else
                    {
                        AddUniqueMissingScope(missingScopes, "deps:" + *args.m_Dependency);
                        warnings.push_back(QueryWarning{
                            depErr.has_value() ? depErr->m_Code : "dependency_unavailable",
                            depErr.has_value() && !depErr->m_Message.empty()
                                ? depErr->m_Message
                                : "dependency '" + SanitizeTerminalText(*args.m_Dependency) + "' is unavailable"});
                        status = QueryStatus::Partial;
                    }
                }
                else
                {
                    for (const auto& dep : k_Snap.m_Dependencies)
                    {
                        SymbolIndex depIdx;
                        std::optional<QueryError> depErr;
                        if (ExtractDependencySymbols(k_Snap, dep.m_Alias, *k_Target, k_EffectiveMode, depIdx, depErr))
                        {
                            MergeSymbolRecords(index, depIdx, seenIds);
                        }
                        else
                        {
                            AddUniqueMissingScope(missingScopes, "deps:" + dep.m_Alias);
                            std::string msg;
                            if (depErr.has_value() && !depErr->m_Message.empty())
                            {
                                msg = depErr->m_Message;
                            }
                            else
                            {
                                msg = "dependency '" + SanitizeTerminalText(dep.m_Alias) + "' is unavailable";
                                if (dep.m_Reason.has_value() && !dep.m_Reason->empty())
                                {
                                    msg.append(": " + *dep.m_Reason);
                                }
                            }
                            warnings.push_back(QueryWarning{
                                depErr.has_value() ? depErr->m_Code : "dependency_unavailable", std::move(msg)});
                            status = QueryStatus::Partial;
                        }
                    }
                }
            }

            SortSymbolIndexRecords(index);
        }
    }

    if (!args.m_Query.has_value() || args.m_Query->empty())
    {
        const QueryError k_Err{"invalid_arguments", "missing required QUERY argument", std::nullopt, {}, {}};
        return EmitError("search", args.m_Format, k_Toolchain, sel, k_Err, 2);
    }
    const std::string k_Query = *args.m_Query;

    LookupFilter filter;
    filter.m_Module = args.m_Module;
    filter.m_Kind = args.m_Kind;

    const std::vector<SearchHit> k_AllHits = SearchSymbols(index, k_Query, filter);
    std::vector<SearchHit> validHits;
    validHits.reserve(k_AllHits.size());
    for (const auto& hit : k_AllHits)
    {
        if (hit.m_Record != nullptr)
        {
            validHits.push_back(hit);
        }
    }

    const size_t k_Total = validHits.size();
    const size_t k_Start = std::min(args.m_Offset, k_Total);
    const size_t k_Remaining = k_Total - k_Start;
    const size_t k_Returned = std::min(k_Remaining, args.m_Limit);
    const size_t k_End = k_Start + k_Returned;
    const std::optional<size_t> k_NextOffset = (k_End < k_Total) ? std::optional<size_t>{k_End} : std::nullopt;

    const auto k_PrintWarnings = [&warnings]()
    {
        for (const auto& warning : warnings)
        {
            std::cerr << "warning[" << SanitizeTerminalText(warning.m_Code)
                      << "]: " << SanitizeTerminalText(warning.m_Message) << '\n';
        }
    };

    if (args.m_Format == OutputFormat::Json)
    {
        Protocol::Json items = Protocol::Json::Array();
        for (size_t i = k_Start; i < k_End; ++i)
        {
            const auto& hit = validHits[i];
            const SymbolRecord& rec = *hit.m_Record;
            Protocol::Json item = Protocol::Json::Object();
            item.Set("path", Protocol::Json::String(rec.m_Path));
            item.Set("definition", Protocol::Json::String(rec.m_Definition));
            item.Set("kind", Protocol::Json::String(rec.m_Kind));
            item.Set("package", Protocol::Json::String(rec.m_Package));
            item.Set("module", Protocol::Json::String(rec.m_Module));
            item.Set("signature", Protocol::Json::String(rec.m_Signature));
            item.Set("summary", Protocol::Json::String(rec.m_Summary));
            item.Set("match_reason", Protocol::Json::String(hit.m_MatchReason));
            std::vector<std::string> nextArgvVec = {"agni", "api", rec.m_Path};
            AppendActiveSelectionFlags(args, nextArgvVec);
            Protocol::Json nextArgv = Protocol::Json::Array();
            for (const auto& arg : nextArgvVec)
            {
                nextArgv.Push(Protocol::Json::String(arg));
            }
            item.Set("next_argv", std::move(nextArgv));
            items.Push(std::move(item));
        }

        Protocol::Json data = Protocol::Json::Object();
        data.Set("items", std::move(items));
        data.Set("offset", Protocol::Json::Number(static_cast<int64_t>(args.m_Offset)));
        data.Set("returned", Protocol::Json::Number(static_cast<int64_t>(k_Returned)));
        data.Set("total", Protocol::Json::Number(static_cast<int64_t>(k_Total)));
        data.Set("next_offset", k_NextOffset.has_value() ? Protocol::Json::Number(static_cast<int64_t>(*k_NextOffset))
                                                         : Protocol::Json{});
        if (status == QueryStatus::Partial && !missingScopes.empty())
        {
            Protocol::Json missingJson = Protocol::Json::Array();
            for (const auto& missing : missingScopes)
            {
                missingJson.Push(Protocol::Json::String(missing));
            }
            data.Set("missing_scopes", std::move(missingJson));
        }

        const auto k_Env = BuildEnvelope("search", status, k_Toolchain, sel, std::move(data), warnings, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    if (k_Total == 0)
    {
        std::cout << "No results for '" << SanitizeTerminalText(k_Query) << "'.\n";
        k_PrintWarnings();
        return 0;
    }

    if (k_Returned == 0)
    {
        std::cout << "Search results 0 of " << k_Total << " (offset " << args.m_Offset << " past end)\n";
        k_PrintWarnings();
        return 0;
    }

    std::cout << "Search results " << (k_Start + 1) << "-" << k_End << " of " << k_Total << '\n';
    for (size_t i = k_Start; i < k_End; ++i)
    {
        const SymbolRecord& rec = *validHits[i].m_Record;
        std::cout << "  " << SanitizeTerminalText(rec.m_Path);
        if (!rec.m_Kind.empty())
        {
            std::cout << "  [" << SanitizeTerminalText(rec.m_Kind) << "]";
        }
        if (!rec.m_Summary.empty())
        {
            std::cout << "  " << SanitizeTerminalText(rec.m_Summary);
        }
        std::cout << '\n';
    }
    std::vector<std::string> activeFlags;
    AppendActiveSelectionFlags(args, activeFlags);
    const std::string k_ActiveFlagsText = FormatArgvTailForText(activeFlags);
    std::cout << "Next: agni api " << SanitizeTerminalText(validHits[k_Start].m_Record->m_Path) << k_ActiveFlagsText
              << '\n';
    if (k_NextOffset.has_value())
    {
        std::cout << "More: agni search \"" << SanitizeTerminalText(k_Query) << "\" --offset " << *k_NextOffset;
        if (args.m_Limit != k_DefaultLimit)
        {
            std::cout << " --limit " << args.m_Limit;
        }
        if (args.m_Module.has_value())
        {
            std::cout << " --module " << SanitizeTerminalText(*args.m_Module);
        }
        if (args.m_Kind.has_value())
        {
            std::cout << " --kind " << SanitizeTerminalText(*args.m_Kind);
        }
        std::cout << k_ActiveFlagsText << '\n';
    }
    k_PrintWarnings();
    return 0;
}

} // namespace Agni::Query

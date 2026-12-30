#include "query/ApiCommand.hpp"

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
#include "platform/Files.hpp"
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

constexpr size_t k_LabelWidth = 13;

struct ApiArgs
{
    bool m_Help = false;
    bool m_Full = false;
    bool m_Offline = false;
    bool m_EmitStdIndex = false;
    bool m_Release = false;
    bool m_Locked = false;
    bool m_AllFeatures = false;
    bool m_NoDefaultFeatures = false;
    bool m_HasLimit = false;
    bool m_HasOffset = false;
    size_t m_Limit = k_DefaultLimit;
    size_t m_Offset = 0;
    OutputFormat m_Format = OutputFormat::Text;
    std::optional<std::string> m_Symbol;
    std::optional<std::string> m_Scope;
    std::optional<std::string> m_Dependency;
    std::optional<std::string> m_SourceFile;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Profile;
    std::vector<std::string> m_Features;
    std::optional<std::string> m_OutDir;
    std::optional<std::string> m_StdRoot;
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

auto MakeSelectionInfoFromArgs(const ApiArgs& args) -> SelectionInfo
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

auto MakeProjectQueryOptions(const ApiArgs& args) -> ProjectQueryOptions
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

void AppendActiveSelectionFlags(const ApiArgs& args, std::vector<std::string>& argv, bool includeScope = true)
{
    if (includeScope)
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

auto MakeFetchNextArgv(const ApiArgs& args) -> std::vector<std::string>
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

auto HasMissingDependencyScope(const std::vector<std::string>& missingScopes) -> bool
{
    return std::any_of(missingScopes.begin(), missingScopes.end(),
                       [](const std::string& scope)
                       {
                           return scope.starts_with("deps:");
                       });
}

auto ContainsScope(const std::vector<std::string>& scopes, std::string_view target) -> bool
{
    return std::find(scopes.begin(), scopes.end(), target) != scopes.end();
}

auto MakeIncompleteScopeError(const ApiArgs& args, std::string_view symbol,
                              const std::vector<std::string>& missingScopes,
                              const std::vector<std::string>& suggestions) -> QueryError
{
    QueryError err;
    err.m_Code = "incomplete_scope";
    std::string missingList;
    for (size_t i = 0; i < missingScopes.size(); ++i)
    {
        if (i != 0)
        {
            missingList.append(", ");
        }
        missingList.append(missingScopes[i]);
    }
    err.m_Candidates = suggestions;
    if (HasMissingDependencyScope(missingScopes))
    {
        err.m_Message = "symbol '" + SanitizeTerminalText(symbol) +
                        "' was not found in available scopes (missing: " + missingList +
                        "); run 'agni fetch' or retry with an explicit --scope";
        err.m_NextArgv = MakeFetchNextArgv(args);
    }
    else if (!ContainsScope(missingScopes, "std"))
    {
        err.m_Message = "symbol '" + SanitizeTerminalText(symbol) +
                        "' was not found in available scopes (missing: " + missingList +
                        "); retry with --scope std or fix the missing scope";
        err.m_NextArgv = {"agni", "api", std::string(symbol), "--scope", "std"};
        AppendActiveSelectionFlags(args, err.m_NextArgv, false);
    }
    else if (!ContainsScope(missingScopes, "project"))
    {
        err.m_Message = "symbol '" + SanitizeTerminalText(symbol) +
                        "' was not found in available scopes (missing: " + missingList +
                        "); retry with --scope project or fix the missing scope";
        err.m_NextArgv = {"agni", "api", std::string(symbol), "--scope", "project"};
        AppendActiveSelectionFlags(args, err.m_NextArgv, false);
    }
    else
    {
        err.m_Message = "symbol '" + SanitizeTerminalText(symbol) +
                        "' was not found in available scopes (missing: " + missingList +
                        "); fix the missing scope and retry";
        err.m_NextArgv = {"agni", "search", std::string(symbol)};
        AppendActiveSelectionFlags(args, err.m_NextArgv, true);
    }
    return err;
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

auto IsUnqualifiedShortName(std::string_view symbol) -> bool
{
    return symbol.find("::") == std::string_view::npos && symbol.find('.') == std::string_view::npos;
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

void PrintApiUsage()
{
    std::cout << "usage: agni api SYMBOL [--scope std|project|deps|all] [--dependency ALIAS] [--source-file PATH]\n"
              << "                [--language 2026|legacy] [--target T] [--manifest-path PATH]\n"
              << "                [--profile PROFILE] [--release] [--features F1,F2] [--all-features]\n"
              << "                [--no-default-features] [--locked] [--limit N] [--offset N] [--full]\n"
              << "                [--format text|json] [--offline]\n"
              << "       agni api --emit-std-index --out-dir DIR [--target T] [--language 2026|legacy]\n"
              << "                [--std-root DIR] [--format text|json]\n";
}

auto ParseApiArgs(int argc, const char* const* argv, ApiArgs& args) -> std::optional<QueryError>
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
        if (!positionalOnly && k_Arg == "--full")
        {
            args.m_Full = true;
        }
        else if (!positionalOnly && k_Arg == "--offline")
        {
            args.m_Offline = true;
        }
        else if (!positionalOnly && k_Arg == "--emit-std-index")
        {
            args.m_EmitStdIndex = true;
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
        else if (!positionalOnly && MatchesFlag(k_Arg, "--out-dir"))
        {
            if (!ReadFlagValue(argc, argv, i, "--out-dir", args.m_OutDir, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (!positionalOnly && MatchesFlag(k_Arg, "--std-root"))
        {
            if (!ReadFlagValue(argc, argv, i, "--std-root", args.m_StdRoot, errMsg))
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
            if (args.m_Symbol.has_value())
            {
                return QueryError{"invalid_arguments", "expected at most one symbol argument", std::nullopt, {}, {}};
            }
            args.m_Symbol = std::string(k_Arg);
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
    if (args.m_Release && args.m_Profile.has_value() && *args.m_Profile != "release")
    {
        return QueryError{"invalid_arguments",
                          "--release cannot be combined with --profile '" + *args.m_Profile + "'",
                          std::nullopt,
                          {},
                          {}};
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

    if (args.m_Dependency.has_value() && args.m_Dependency->empty())
    {
        return QueryError{"invalid_arguments", "invalid --dependency value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_SourceFile.has_value() && args.m_SourceFile->empty())
    {
        return QueryError{"invalid_arguments", "invalid --source-file value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_EmitStdIndex)
    {
        if (!args.m_OutDir.has_value() || args.m_OutDir->empty())
        {
            return QueryError{"invalid_arguments", "--emit-std-index requires --out-dir DIR", std::nullopt, {}, {}};
        }
        if (args.m_StdRoot.has_value() && args.m_StdRoot->empty())
        {
            return QueryError{
                "invalid_arguments", "invalid --std-root value (must be non-empty)", std::nullopt, {}, {}};
        }
        if (args.m_Symbol.has_value() || args.m_Scope.has_value() || args.m_Dependency.has_value() ||
            args.m_SourceFile.has_value() || args.m_ManifestPath.has_value() || args.m_Profile.has_value() ||
            args.m_Release || args.m_Locked || !args.m_Features.empty() || args.m_AllFeatures ||
            args.m_NoDefaultFeatures || args.m_HasLimit || args.m_HasOffset || args.m_Full)
        {
            return QueryError{"invalid_arguments",
                              "--emit-std-index cannot be combined with SYMBOL or query flags",
                              std::nullopt,
                              {},
                              {}};
        }
        return std::nullopt;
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

    if (args.m_OutDir.has_value() || args.m_StdRoot.has_value())
    {
        return QueryError{
            "invalid_arguments", "--out-dir and --std-root require --emit-std-index", std::nullopt, {}, {}};
    }

    if (!args.m_Symbol.has_value())
    {
        return QueryError{"invalid_arguments", "missing required SYMBOL argument", std::nullopt, {}, {}};
    }
    if (args.m_Symbol->empty() || args.m_Symbol->size() > k_MaxQueryLength)
    {
        return QueryError{"invalid_arguments",
                          "SYMBOL must be between 1 and " + std::to_string(k_MaxQueryLength) + " bytes",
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

void PrintLabelRow(std::string_view label, std::string_view value)
{
    const std::string k_Label = SanitizeTerminalText(label);
    std::cout << k_Label;
    if (k_Label.size() < k_LabelWidth)
    {
        std::cout << std::string(k_LabelWidth - k_Label.size(), ' ');
    }
    else
    {
        std::cout << "  ";
    }
    std::cout << SanitizeTerminalText(value) << '\n';
}

auto FormatCommaList(const std::vector<std::string>& items) -> std::string
{
    std::string out;
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i != 0)
        {
            out.append(", ");
        }
        out.append(items[i]);
    }
    return out;
}

auto FormatReceiverValue(const ReceiverFact& recv) -> std::string
{
    std::string out;
    if (!recv.m_Mode.empty())
    {
        out.append(recv.m_Mode);
    }
    if (!recv.m_Type.empty())
    {
        if (!out.empty())
        {
            out.append(" (");
            out.append(recv.m_Type);
            out.push_back(')');
        }
        else
        {
            out.append(recv.m_Type);
        }
    }
    if (!recv.m_Origin.empty())
    {
        if (!out.empty())
        {
            out.push_back(' ');
        }
        out.push_back('[');
        out.append(recv.m_Origin);
        out.push_back(']');
    }
    if (recv.m_Pinned)
    {
        out.append(" [pinned]");
    }
    if (!recv.m_FieldView.empty())
    {
        out.append(" [fields: ");
        out.append(FormatCommaList(recv.m_FieldView));
        out.push_back(']');
    }
    return out;
}

auto FormatParameterValue(const ParameterFact& param, bool full) -> std::string
{
    std::string out = param.m_Type;
    std::vector<std::string> details;
    if (!param.m_Mode.empty())
    {
        details.push_back(param.m_Mode);
    }
    if (!param.m_Transfer.empty())
    {
        details.push_back("transfer: " + param.m_Transfer);
    }
    if (param.m_Pinned)
    {
        details.emplace_back("pinned");
    }
    if (param.m_Params)
    {
        details.emplace_back("params");
    }
    if (param.m_Default.has_value())
    {
        std::string defText = "default: " + param.m_Default->m_Spelling;
        if (full && !param.m_Default->m_ValueKind.empty())
        {
            defText.append(" [" + param.m_Default->m_ValueKind + "]");
        }
        details.push_back(std::move(defText));
    }
    if (!details.empty())
    {
        out.append(" (");
        out.append(FormatCommaList(details));
        out.push_back(')');
    }
    return out;
}

auto FormatFlags(const SymbolRecord& rec) -> std::string
{
    std::vector<std::string> flags;
    if (rec.m_Unsafe)
    {
        flags.emplace_back("unsafe");
    }
    if (rec.m_Async)
    {
        flags.emplace_back("async");
    }
    if (rec.m_Const)
    {
        flags.emplace_back("const");
    }
    if (rec.m_LinearType)
    {
        flags.emplace_back("linear");
    }
    if (rec.m_LinearConsumer)
    {
        flags.emplace_back("linear_consumer");
    }
    if (rec.m_Builtin)
    {
        flags.emplace_back("builtin");
    }
    if (rec.m_Associated)
    {
        flags.emplace_back("associated");
    }
    return FormatCommaList(flags);
}

auto BuildPaginatedRecordJson(const SymbolRecord& rec, size_t offset, size_t limit) -> Protocol::Json
{
    Protocol::Json base = SymbolRecordToJson(rec);
    if (rec.m_Members.empty())
    {
        return base;
    }

    const size_t k_Total = rec.m_Members.size();
    const size_t k_Start = std::min(offset, k_Total);
    const size_t k_Remaining = k_Total - k_Start;
    const size_t k_Returned = std::min(k_Remaining, limit);
    const size_t k_End = k_Start + k_Returned;
    const std::optional<size_t> k_NextOffset = (k_End < k_Total) ? std::optional<size_t>{k_End} : std::nullopt;

    Protocol::Json out = Protocol::Json::Object();
    for (const auto& [k_Key, k_Val] : base.Members())
    {
        if (k_Key == "members")
        {
            Protocol::Json pageMembers = Protocol::Json::Array();
            if (k_Val.IsArray())
            {
                const auto& items = k_Val.Items();
                const size_t k_SliceEnd = std::min(k_End, items.size());
                for (size_t i = k_Start; i < k_SliceEnd; ++i)
                {
                    pageMembers.Push(items[i]);
                }
            }
            out.Set("members", std::move(pageMembers));
        }
        else
        {
            out.Set(k_Key, k_Val);
        }
    }

    out.Set("members_offset", Protocol::Json::Number(static_cast<int64_t>(offset)));
    out.Set("members_returned", Protocol::Json::Number(static_cast<int64_t>(k_Returned)));
    out.Set("members_total", Protocol::Json::Number(static_cast<int64_t>(k_Total)));
    out.Set("members_next_offset",
            k_NextOffset.has_value() ? Protocol::Json::Number(static_cast<int64_t>(*k_NextOffset)) : Protocol::Json{});
    return out;
}

auto HandleEmitStdIndex(const ApiArgs& args, const ToolchainInfo& toolchain) -> int
{
    const ModeSelection k_ModeSel =
        ResolveModeAndTarget(ToOptionalView(args.m_Language), ToOptionalView(args.m_Target), std::nullopt);
    const SelectionInfo k_Sel = MakeSelectionInfo(k_ModeSel, "std");
    if (k_ModeSel.m_Error.has_value())
    {
        const QueryError k_Err{"invalid_arguments", *k_ModeSel.m_Error, std::nullopt, {}, {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 2);
    }

    std::optional<Fs::path> stdRoot;
    if (args.m_StdRoot.has_value())
    {
        stdRoot = Fs::path(*args.m_StdRoot);
    }
    else
    {
        stdRoot = LocateStdlibRoot();
    }
    if (!stdRoot.has_value())
    {
        const QueryError k_Err{"stdlib_unavailable", "unable to locate standard library root", std::nullopt, {}, {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 1);
    }

    std::error_code ec;
    if (!Fs::is_directory(*stdRoot, ec) || ec)
    {
        const QueryError k_Err{"stdlib_unavailable",
                               "standard library root does not exist: " +
                                   SanitizeTerminalText(stdRoot->generic_string()),
                               std::nullopt,
                               {},
                               {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 1);
    }

    const TargetDescription* const k_Target = ResolveTargetPtr(k_ModeSel);
    SymbolIndex index;
    std::string buildError;
    if (!BuildStdlibIndex(*k_Target, k_ModeSel.m_Mode, *stdRoot, index, buildError))
    {
        const QueryError k_Err{"index_build_failed",
                               buildError.empty() ? "failed to build standard library index" : buildError,
                               std::nullopt,
                               {},
                               {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 1);
    }

    if (!args.m_OutDir.has_value() || args.m_OutDir->empty())
    {
        const QueryError k_Err{"invalid_arguments", "--emit-std-index requires --out-dir DIR", std::nullopt, {}, {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 2);
    }
    const Fs::path k_OutDir(*args.m_OutDir);
    Fs::create_directories(k_OutDir, ec);
    if (ec)
    {
        const QueryError k_Err{"io_error",
                               "failed to create output directory '" + SanitizeTerminalText(k_OutDir.generic_string()) +
                                   "': " + ec.message(),
                               std::nullopt,
                               {},
                               {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 1);
    }

    const Fs::path k_IndexPath = k_OutDir / "std-index.json";
    const Fs::path k_CoveragePath = k_OutDir / "std-coverage.json";

    const Protocol::Json k_IndexJson = SymbolIndexToJson(index);
    const Protocol::Json k_CoverageJson = StdCoverageToJson(index);

    const std::string k_IndexText = k_IndexJson.Dump() + "\n";
    const std::string k_CoverageText = k_CoverageJson.Dump() + "\n";

    if (const auto k_WriteRes = TryReplaceFileContents(k_IndexPath, k_IndexText); !k_WriteRes)
    {
        const QueryError k_Err{"io_error",
                               "failed to write '" + SanitizeTerminalText(k_IndexPath.generic_string()) +
                                   "': " + k_WriteRes.error(),
                               std::nullopt,
                               {},
                               {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 1);
    }

    if (const auto k_WriteRes = TryReplaceFileContents(k_CoveragePath, k_CoverageText); !k_WriteRes)
    {
        const QueryError k_Err{"io_error",
                               "failed to write '" + SanitizeTerminalText(k_CoveragePath.generic_string()) +
                                   "': " + k_WriteRes.error(),
                               std::nullopt,
                               {},
                               {}};
        return EmitError("api", args.m_Format, toolchain, k_Sel, k_Err, 1);
    }

    if (args.m_Format == OutputFormat::Json)
    {
        auto data = Protocol::Json::Object();
        data.Set("out_dir", Protocol::Json::String(k_OutDir.generic_string()));
        data.Set("index_path", Protocol::Json::String(k_IndexPath.generic_string()));
        data.Set("coverage_path", Protocol::Json::String(k_CoveragePath.generic_string()));
        data.Set("target", Protocol::Json::String(index.m_Target));
        data.Set("language_mode", Protocol::Json::String(index.m_LanguageMode));
        data.Set("input_digest", Protocol::Json::String(index.m_InputDigest));
        data.Set("symbol_count", Protocol::Json::Number(static_cast<int64_t>(index.m_Records.size())));
        data.Set("coverage_count", Protocol::Json::Number(static_cast<int64_t>(index.m_Coverage.size())));
        const auto k_Env = BuildEnvelope("api", QueryStatus::Ok, toolchain, k_Sel, std::move(data), {}, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    std::cout << "std-index written: " << SanitizeTerminalText(k_IndexPath.generic_string()) << " ("
              << index.m_Records.size() << " symbols, " << index.m_Coverage.size() << " modules)\n";
    return 0;
}

void PrintSymbolText(const SymbolRecord& rec, const ApiArgs& args)
{
    std::cout << SanitizeTerminalText(rec.m_Path) << '\n';
    if (!rec.m_Imports.empty())
    {
        for (const auto& imp : rec.m_Imports)
        {
            std::cout << SanitizeTerminalText(imp) << '\n';
        }
    }

    if (!rec.m_Signature.empty())
    {
        std::cout << '\n' << SanitizeTerminalText(rec.m_Signature) << '\n';
    }

    std::cout << '\n';

    if (rec.m_Receiver.has_value())
    {
        PrintLabelRow("Receiver", FormatReceiverValue(*rec.m_Receiver));
    }

    for (const auto& param : rec.m_Parameters)
    {
        const std::string k_Name = param.m_Name.empty() ? ("arg" + std::to_string(param.m_Position)) : param.m_Name;
        PrintLabelRow(k_Name, FormatParameterValue(param, args.m_Full));
    }

    if (rec.m_Arity.has_value() &&
        (args.m_Full || rec.m_Arity->m_UnavailableReason.has_value() || rec.m_Arity->m_ParamsVariadic ||
         rec.m_Arity->m_CVariadic ||
         (rec.m_Arity->m_RequiredDirect.has_value() && *rec.m_Arity->m_RequiredDirect != rec.m_Arity->m_Full)))
    {
        std::string arityText;
        if (rec.m_Arity->m_RequiredDirect.has_value())
        {
            arityText = std::to_string(*rec.m_Arity->m_RequiredDirect) + ".." + std::to_string(rec.m_Arity->m_Full);
        }
        else if (rec.m_Arity->m_UnavailableReason.has_value())
        {
            arityText = "unavailable (" + *rec.m_Arity->m_UnavailableReason + ")";
        }
        else
        {
            arityText = std::to_string(rec.m_Arity->m_Full);
        }
        if (rec.m_Arity->m_ParamsVariadic)
        {
            arityText.append(" [params");
            if (!rec.m_Arity->m_ParamsElementType.empty())
            {
                arityText.append(": " + rec.m_Arity->m_ParamsElementType);
            }
            arityText.push_back(']');
        }
        if (rec.m_Arity->m_CVariadic)
        {
            arityText.append(" [c_variadic]");
        }
        PrintLabelRow("Arity", arityText);
    }

    if (args.m_Full && rec.m_ReturnType.has_value() && !rec.m_ReturnType->empty())
    {
        PrintLabelRow("Returns", *rec.m_ReturnType);
    }

    if (!rec.m_FailsKnown)
    {
        PrintLabelRow("Failure", "unknown");
    }
    else if (rec.m_Fails.has_value() && !rec.m_Fails->empty())
    {
        PrintLabelRow("Failure", *rec.m_Fails);
    }
    else if (args.m_Full)
    {
        PrintLabelRow("Failure", "none");
    }

    if (const std::string k_Flags = FormatFlags(rec); !k_Flags.empty())
    {
        PrintLabelRow("Flags", k_Flags);
    }

    if (!rec.m_From.empty())
    {
        PrintLabelRow("From", FormatCommaList(rec.m_From));
    }

    if (rec.m_Dispatch.has_value() &&
        (args.m_Full || rec.m_Dispatch->m_Interface.has_value() || rec.m_Dispatch->m_DelegatedVia.has_value() ||
         (!rec.m_Dispatch->m_Origin.empty() && rec.m_Dispatch->m_Origin != "inherent")))
    {
        std::string disp = rec.m_Dispatch->m_Origin;
        if (rec.m_Dispatch->m_Interface.has_value() && !rec.m_Dispatch->m_Interface->empty())
        {
            disp.append(" (interface: " + *rec.m_Dispatch->m_Interface + ")");
        }
        if (rec.m_Dispatch->m_DelegatedVia.has_value() && !rec.m_Dispatch->m_DelegatedVia->empty())
        {
            disp.append(" (via: " + *rec.m_Dispatch->m_DelegatedVia + ")");
        }
        PrintLabelRow("Dispatch", disp);
    }

    if (rec.m_Contract.has_value())
    {
        std::string contractText = "alloc=" + rec.m_Contract->m_Alloc + ", panics=" + rec.m_Contract->m_Panics +
                                   ", blocks=" + rec.m_Contract->m_Blocks + ", thread=" + rec.m_Contract->m_Thread;
        if (!rec.m_Contract->m_Provenance.empty())
        {
            contractText.append(" (source: " + rec.m_Contract->m_Provenance + ")");
        }
        PrintLabelRow("Contract", contractText);
    }

    if (args.m_Full && !rec.m_Doc.empty())
    {
        PrintLabelRow("Docs", rec.m_Doc);
    }
    else if (!rec.m_Summary.empty())
    {
        PrintLabelRow("Docs", rec.m_Summary);
    }

    if (rec.m_Source.has_value() && !rec.m_Source->m_Path.empty())
    {
        std::string loc = rec.m_Source->m_Path;
        if (rec.m_Source->m_Line > 0)
        {
            loc.push_back(':');
            loc.append(std::to_string(rec.m_Source->m_Line));
        }
        PrintLabelRow("Defined in", loc);
    }

    if (args.m_Full && rec.m_PublicPaths.size() > 1)
    {
        PrintLabelRow("Public paths", FormatCommaList(rec.m_PublicPaths));
    }

    if (args.m_Full && !rec.m_Targets.empty())
    {
        PrintLabelRow("Targets", FormatCommaList(rec.m_Targets));
    }

    if (!rec.m_Related.empty())
    {
        PrintLabelRow("Related", "agni api " + rec.m_Related[0]);
        for (size_t i = 1; i < rec.m_Related.size(); ++i)
        {
            PrintLabelRow("", "agni api " + rec.m_Related[i]);
        }
    }

    if (!rec.m_Members.empty())
    {
        const size_t k_Total = rec.m_Members.size();
        const size_t k_Start = std::min(args.m_Offset, k_Total);
        const size_t k_Remaining = k_Total - k_Start;
        const size_t k_Returned = std::min(k_Remaining, args.m_Limit);
        const size_t k_End = k_Start + k_Returned;

        std::cout << '\n';
        if (k_Returned == 0)
        {
            std::cout << "Members (0 of " << k_Total << ", offset " << args.m_Offset << " past end):\n";
        }
        else
        {
            std::cout << "Members (" << (k_Start + 1) << "-" << k_End << " of " << k_Total << "):\n";
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& member = rec.m_Members[i];
                std::cout << "  " << SanitizeTerminalText(member.m_Name);
                if (!member.m_Kind.empty())
                {
                    std::cout << "  [" << SanitizeTerminalText(member.m_Kind) << "]";
                }
                if (!member.m_Signature.empty())
                {
                    std::cout << "  " << SanitizeTerminalText(member.m_Signature);
                }
                std::cout << '\n';
            }
        }
        if (k_End < k_Total)
        {
            std::vector<std::string> extraFlags;
            AppendActiveSelectionFlags(args, extraFlags, true);
            std::cout << "More: agni api " << SanitizeTerminalText(rec.m_Path) << " --offset " << k_End;
            if (args.m_Limit != k_DefaultLimit)
            {
                std::cout << " --limit " << args.m_Limit;
            }
            std::cout << FormatArgvTailForText(extraFlags) << '\n';
        }
    }
}

} // namespace

auto RunApi(int argc, const char* const* argv, const CommandContext& ctx) -> int
{
    const OutputFormat k_InitialFormat = WantsJsonFormat(argc, argv) ? OutputFormat::Json : OutputFormat::Text;
    const ToolchainInfo k_Toolchain = MakeToolchainInfo(ctx.m_BuildId);

    ApiArgs args;
    const auto k_ParseErr = ParseApiArgs(argc, argv, args);
    if (k_ParseErr.has_value())
    {
        const OutputFormat k_ErrFormat = k_InitialFormat == OutputFormat::Json ? OutputFormat::Json : args.m_Format;
        return EmitError("api", k_ErrFormat, k_Toolchain, MakeSelectionInfoFromArgs(args), *k_ParseErr, 2);
    }

    if (args.m_Help)
    {
        PrintApiUsage();
        return 0;
    }

    if (args.m_EmitStdIndex)
    {
        return HandleEmitStdIndex(args, k_Toolchain);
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
    StdIndexLookupSession stdSession;
    bool useStdSessionDirectly = false;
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
            return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 2);
        }

        const TargetDescription* const k_Target = ResolveTargetPtr(k_ModeSel);
        if (k_RequestedScope == "file")
        {
            if (!args.m_SourceFile.has_value())
            {
                const QueryError k_Err{"invalid_arguments", "missing --source-file value", std::nullopt, {}, {}};
                return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 2);
            }
            std::string extractErr;
            if (!ExtractSourceFileSymbols(Fs::path(*args.m_SourceFile), *k_Target, k_ModeSel.m_Mode, index, extractErr))
            {
                const QueryError k_Err{"source_error",
                                       extractErr.empty() ? "failed to extract symbols from source file" : extractErr,
                                       std::nullopt,
                                       {},
                                       {}};
                return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
            }
        }
        else
        {
            std::optional<QueryError> loadErr;
            if (!LoadOrBuildStdIndexForApi(*k_Target, k_ModeSel.m_Mode, stdSession, loadErr))
            {
                const QueryError k_Err = loadErr.has_value()
                                             ? *loadErr
                                             : QueryError{"index_unavailable",
                                                          "standard library symbol index is unavailable",
                                                          std::nullopt,
                                                          {},
                                                          {}};
                return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
            }
            useStdSessionDirectly = true;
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
            return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, ProjectErrorExitCode(k_Err));
        }

        const TargetDescription* const k_Target = ResolveTargetPtrFromName(k_Snap.m_SelectedTarget);
        const LanguageMode k_EffectiveMode = k_Snap.m_LanguageMode;

        if (k_RequestedScope == "project")
        {
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
            {
                return EmitError("api", args.m_Format, k_Toolchain, sel, MakeOutsideProjectError(), 1);
            }
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::VirtualWorkspace)
            {
                return EmitError("api", args.m_Format, k_Toolchain, sel, MakeVirtualWorkspaceError(k_Snap), 1);
            }
            std::optional<QueryError> projErr;
            if (!ExtractProjectSymbols(k_Snap, *k_Target, k_EffectiveMode, index, projErr))
            {
                const QueryError k_Err =
                    projErr.has_value()
                        ? *projErr
                        : QueryError{"project_error", "failed to extract project symbols", std::nullopt, {}, {}};
                return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, ProjectErrorExitCode(k_Err));
            }
        }
        else if (k_RequestedScope == "deps")
        {
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
            {
                return EmitError("api", args.m_Format, k_Toolchain, sel, MakeOutsideProjectError(), 1);
            }
            if (k_Snap.m_Kind == ProjectSnapshot::Kind::VirtualWorkspace)
            {
                return EmitError("api", args.m_Format, k_Toolchain, sel, MakeVirtualWorkspaceError(k_Snap), 1);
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
                    return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, ProjectErrorExitCode(k_Err));
                }
            }
            else
            {
                for (const auto& ms : k_Snap.m_MissingScopes)
                {
                    AddUniqueMissingScope(missingScopes, ms);
                    status = QueryStatus::Partial;
                }
                for (const auto& w : k_Snap.m_Warnings)
                {
                    warnings.push_back(w);
                }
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
                    return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
                }
                SortSymbolIndexRecords(index);
            }
        }
        else // "all"
        {
            std::set<std::string> seenIds;

            std::optional<QueryError> stdErr;
            if (LoadOrBuildStdIndexForApi(*k_Target, k_EffectiveMode, stdSession, stdErr))
            {
                MergeSymbolRecords(index, stdSession.m_Index, seenIds);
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
                for (const auto& ms : k_Snap.m_MissingScopes)
                {
                    AddUniqueMissingScope(missingScopes, ms);
                    status = QueryStatus::Partial;
                }
                for (const auto& w : k_Snap.m_Warnings)
                {
                    warnings.push_back(w);
                }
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

    if (!args.m_Symbol.has_value() || args.m_Symbol->empty())
    {
        const QueryError k_Err{"invalid_arguments", "missing required SYMBOL argument", std::nullopt, {}, {}};
        return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 2);
    }
    const std::string k_Symbol = *args.m_Symbol;

    const LookupFilter k_Filter{};
    const SymbolIndex& lookupIndex = useStdSessionDirectly ? stdSession.m_Index : index;
    const ExactLookupResult k_Res = ResolveExactApi(lookupIndex, k_Symbol, k_Filter);
    if (k_Res.m_Status == ExactLookupResult::Status::NotFound)
    {
        if (!missingScopes.empty())
        {
            const QueryError k_Err = MakeIncompleteScopeError(args, k_Symbol, missingScopes, k_Res.m_Suggestions);
            return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
        }

        QueryError err;
        err.m_Code = "not_found";
        err.m_Message = "symbol not found: '" + SanitizeTerminalText(k_Symbol) + "'";
        err.m_Candidates = k_Res.m_Suggestions;
        if (!k_Res.m_Suggestions.empty())
        {
            err.m_NextArgv = {"agni", "api", k_Res.m_Suggestions[0]};
        }
        else
        {
            err.m_NextArgv = {"agni", "search", k_Symbol};
        }
        AppendActiveSelectionFlags(args, err.m_NextArgv, true);
        return EmitError("api", args.m_Format, k_Toolchain, sel, err, 1);
    }

    if (k_Res.m_Status == ExactLookupResult::Status::Ambiguous)
    {
        QueryError err;
        err.m_Code = "ambiguous";
        err.m_Message = "ambiguous symbol: '" + SanitizeTerminalText(k_Symbol) + "' (" +
                        std::to_string(k_Res.m_Candidates.size()) + " matches)";
        err.m_Candidates.reserve(k_Res.m_Candidates.size());
        for (const SymbolRecord* const k_Cand : k_Res.m_Candidates)
        {
            if (k_Cand != nullptr)
            {
                err.m_Candidates.push_back(k_Cand->m_Path);
            }
        }
        if (!err.m_Candidates.empty())
        {
            err.m_NextArgv = {"agni", "api", err.m_Candidates[0]};
            AppendActiveSelectionFlags(args, err.m_NextArgv, true);
        }
        return EmitError("api", args.m_Format, k_Toolchain, sel, err, 1);
    }

    if (k_Res.m_Match == nullptr)
    {
        if (!missingScopes.empty())
        {
            const QueryError k_Err = MakeIncompleteScopeError(args, k_Symbol, missingScopes, k_Res.m_Suggestions);
            return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
        }
        std::vector<std::string> nextArgv = {"agni", "search", k_Symbol};
        AppendActiveSelectionFlags(args, nextArgv, true);
        const QueryError k_Err{
            "not_found", "symbol not found: '" + SanitizeTerminalText(k_Symbol) + "'", std::nullopt, {}, nextArgv};
        return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
    }

    if (!missingScopes.empty() && IsUnqualifiedShortName(k_Symbol))
    {
        QueryError err;
        err.m_Code = "incomplete_scope";
        err.m_Message = "unqualified symbol '" + SanitizeTerminalText(k_Symbol) + "' matched '" +
                        k_Res.m_Match->m_Path + "', but missing scopes may contain another definition (" +
                        FormatCommaList(missingScopes) + ")";
        err.m_Candidates = {k_Res.m_Match->m_Path};
        err.m_NextArgv = {"agni", "api", k_Res.m_Match->m_Path};
        AppendActiveSelectionFlags(args, err.m_NextArgv, true);
        return EmitError("api", args.m_Format, k_Toolchain, sel, err, 1);
    }

    SymbolRecord hydratedMatch;
    const SymbolRecord* matchedRec = k_Res.m_Match;
    if (stdSession.m_HasRawSlices)
    {
        const HydrateStdStatus k_HydrateStatus = HydrateStdRecord(stdSession, *k_Res.m_Match, hydratedMatch);
        if (k_HydrateStatus == HydrateStdStatus::Error ||
            (useStdSessionDirectly && k_HydrateStatus != HydrateStdStatus::Hydrated))
        {
            const QueryError k_Err{"index_mismatch",
                                   "failed to hydrate standard library symbol record '" +
                                       SanitizeTerminalText(k_Res.m_Match->m_Path) +
                                       "' from agent bundle; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR",
                                   std::nullopt,
                                   {},
                                   {}};
            return EmitError("api", args.m_Format, k_Toolchain, sel, k_Err, 1);
        }
        if (k_HydrateStatus == HydrateStdStatus::Hydrated)
        {
            matchedRec = &hydratedMatch;
        }
    }

    if (args.m_Format == OutputFormat::Json)
    {
        Protocol::Json data = BuildPaginatedRecordJson(*matchedRec, args.m_Offset, args.m_Limit);
        if (status == QueryStatus::Partial && !missingScopes.empty())
        {
            Protocol::Json missingJson = Protocol::Json::Array();
            for (const auto& missing : missingScopes)
            {
                missingJson.Push(Protocol::Json::String(missing));
            }
            data.Set("missing_scopes", std::move(missingJson));
        }
        const auto k_Env = BuildEnvelope("api", status, k_Toolchain, sel, std::move(data), warnings, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    PrintSymbolText(*matchedRec, args);
    for (const auto& warning : warnings)
    {
        std::cerr << "warning[" << SanitizeTerminalText(warning.m_Code)
                  << "]: " << SanitizeTerminalText(warning.m_Message) << '\n';
    }
    return 0;
}

} // namespace Agni::Query

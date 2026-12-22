#include "query/SearchCommand.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "Target.hpp"
#include "protocol/Json.hpp"
#include "query/LanguageSelect.hpp"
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
    sel.m_ManifestPath = args.m_ManifestPath;
    return sel;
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
              << "                   [--target T] [--manifest-path PATH] [--limit N] [--offset N]\n"
              << "                   [--format text|json] [--offline]\n";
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

    if (args.m_Dependency.has_value() && args.m_Dependency->empty())
    {
        return QueryError{"invalid_arguments", "invalid --dependency value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_SourceFile.has_value() && args.m_SourceFile->empty())
    {
        return QueryError{"invalid_arguments", "invalid --source-file value (must be non-empty)", std::nullopt, {}, {}};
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

auto ResolveTargetPtr(const ModeSelection& modeSel) -> const TargetDescription*
{
    if (!modeSel.m_Target.empty())
    {
        if (const TargetDescription* const k_Found = FindTarget(modeSel.m_Target); k_Found != nullptr)
        {
            return k_Found;
        }
    }
    return &HostTarget();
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

    const ModeSelection k_ModeSel = ResolveModeAndTarget(ToOptionalView(args.m_Language), ToOptionalView(args.m_Target),
                                                         ToOptionalView(args.m_ManifestPath));
    const std::string_view k_RequestedScope =
        args.m_Scope.has_value() ? std::string_view(*args.m_Scope)
                                 : (args.m_Dependency.has_value() ? std::string_view("deps") : std::string_view("std"));
    const bool k_ScopeAll = !args.m_SourceFile.has_value() && k_RequestedScope == "all";
    const std::string_view k_EffectiveScope = args.m_SourceFile.has_value()
                                                  ? std::string_view("file")
                                                  : (k_ScopeAll ? std::string_view("all") : std::string_view("std"));
    const SelectionInfo k_Sel = MakeSelectionInfo(
        k_ModeSel, args.m_Dependency.has_value() || k_RequestedScope == "project" || k_RequestedScope == "deps"
                       ? k_RequestedScope
                       : k_EffectiveScope);
    if (k_ModeSel.m_Error.has_value())
    {
        const QueryError k_Err{"invalid_arguments", *k_ModeSel.m_Error, std::nullopt, {}, {}};
        return EmitError("search", args.m_Format, k_Toolchain, k_Sel, k_Err, 2);
    }

    if (args.m_Dependency.has_value() || k_RequestedScope == "project" || k_RequestedScope == "deps")
    {
        const QueryError k_Err{"scope_unavailable",
                               "project and dependency scopes require project indexing (not yet enabled in this scope)",
                               std::nullopt,
                               {},
                               {}};
        return EmitError("search", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
    }

    const TargetDescription* const k_Target = ResolveTargetPtr(k_ModeSel);
    SymbolIndex index;
    if (args.m_SourceFile.has_value())
    {
        std::string extractErr;
        if (!ExtractSourceFileSymbols(Fs::path(*args.m_SourceFile), *k_Target, k_ModeSel.m_Mode, index, extractErr))
        {
            const QueryError k_Err{"source_error",
                                   extractErr.empty() ? "failed to extract symbols from source file" : extractErr,
                                   std::nullopt,
                                   {},
                                   {}};
            return EmitError("search", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
        }
    }
    else
    {
        std::optional<QueryError> loadErr;
        if (!LoadOrBuildStdIndex(*k_Target, k_ModeSel.m_Mode, index, loadErr))
        {
            const QueryError k_Err =
                loadErr.has_value()
                    ? *loadErr
                    : QueryError{
                          "index_unavailable", "standard library symbol index is unavailable", std::nullopt, {}, {}};
            return EmitError("search", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
        }
    }

    if (!args.m_Query.has_value() || args.m_Query->empty())
    {
        const QueryError k_Err{"invalid_arguments", "missing required QUERY argument", std::nullopt, {}, {}};
        return EmitError("search", args.m_Format, k_Toolchain, k_Sel, k_Err, 2);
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

    const QueryStatus k_Status = k_ScopeAll ? QueryStatus::Partial : QueryStatus::Ok;
    std::vector<QueryWarning> warnings;
    if (k_ScopeAll)
    {
        warnings.push_back(
            QueryWarning{"scope_unavailable", "project and dependency scopes are unavailable; showing std only"});
    }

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
            Protocol::Json nextArgv = Protocol::Json::Array();
            nextArgv.Push(Protocol::Json::String("agni"));
            nextArgv.Push(Protocol::Json::String("api"));
            nextArgv.Push(Protocol::Json::String(rec.m_Path));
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
        if (k_ScopeAll)
        {
            Protocol::Json missingScopes = Protocol::Json::Array();
            missingScopes.Push(Protocol::Json::String("project"));
            missingScopes.Push(Protocol::Json::String("deps"));
            data.Set("missing_scopes", std::move(missingScopes));
        }

        const auto k_Env =
            BuildEnvelope("search", k_Status, k_Toolchain, k_Sel, std::move(data), warnings, std::nullopt);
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
    std::cout << "Next: agni api " << SanitizeTerminalText(validHits[k_Start].m_Record->m_Path) << '\n';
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
        if (args.m_SourceFile.has_value())
        {
            std::cout << " --source-file " << SanitizeTerminalText(*args.m_SourceFile);
        }
        std::cout << '\n';
    }
    k_PrintWarnings();
    return 0;
}

} // namespace Agni::Query

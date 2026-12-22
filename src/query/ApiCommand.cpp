#include "query/ApiCommand.hpp"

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
#include "platform/Files.hpp"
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

constexpr size_t k_LabelWidth = 13;

struct ApiArgs
{
    bool m_Help = false;
    bool m_Full = false;
    bool m_Offline = false;
    bool m_EmitStdIndex = false;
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

void PrintApiUsage()
{
    std::cout << "usage: agni api SYMBOL [--scope std|project|deps|all] [--dependency ALIAS] [--source-file PATH]\n"
              << "                [--language 2026|legacy] [--target T] [--manifest-path PATH]\n"
              << "                [--limit N] [--offset N] [--full] [--format text|json] [--offline]\n"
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
            args.m_SourceFile.has_value() || args.m_ManifestPath.has_value() || args.m_HasLimit || args.m_HasOffset ||
            args.m_Full)
        {
            return QueryError{"invalid_arguments",
                              "--emit-std-index cannot be combined with SYMBOL or query flags",
                              std::nullopt,
                              {},
                              {}};
        }
        return std::nullopt;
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
            std::cout << "More: agni api " << SanitizeTerminalText(rec.m_Path) << " --offset " << k_End;
            if (args.m_Limit != k_DefaultLimit)
            {
                std::cout << " --limit " << args.m_Limit;
            }
            if (args.m_SourceFile.has_value())
            {
                std::cout << " --source-file " << SanitizeTerminalText(*args.m_SourceFile);
            }
            std::cout << '\n';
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
        return EmitError("api", args.m_Format, k_Toolchain, k_Sel, k_Err, 2);
    }

    if (args.m_Dependency.has_value() || k_RequestedScope == "project" || k_RequestedScope == "deps")
    {
        const QueryError k_Err{"scope_unavailable",
                               "project and dependency scopes require project indexing (not yet enabled in this scope)",
                               std::nullopt,
                               {},
                               {}};
        return EmitError("api", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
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
            return EmitError("api", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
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
            return EmitError("api", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
        }
    }

    if (!args.m_Symbol.has_value() || args.m_Symbol->empty())
    {
        const QueryError k_Err{"invalid_arguments", "missing required SYMBOL argument", std::nullopt, {}, {}};
        return EmitError("api", args.m_Format, k_Toolchain, k_Sel, k_Err, 2);
    }
    const std::string k_Symbol = *args.m_Symbol;

    const LookupFilter k_Filter{};
    const ExactLookupResult k_Res = ResolveExactApi(index, k_Symbol, k_Filter);
    if (k_Res.m_Status == ExactLookupResult::Status::NotFound)
    {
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
        return EmitError("api", args.m_Format, k_Toolchain, k_Sel, err, 1);
    }

    if (k_Res.m_Status == ExactLookupResult::Status::Ambiguous)
    {
        QueryError err;
        err.m_Code = "ambiguous";
        err.m_Message = "ambiguous symbol: '" + SanitizeTerminalText(k_Symbol) + "' (" +
                        std::to_string(k_Res.m_Candidates.size()) + " matches)";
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
        }
        return EmitError("api", args.m_Format, k_Toolchain, k_Sel, err, 1);
    }

    if (k_Res.m_Match == nullptr)
    {
        const QueryError k_Err{"not_found",
                               "symbol not found: '" + SanitizeTerminalText(k_Symbol) + "'",
                               std::nullopt,
                               {},
                               {"agni", "search", k_Symbol}};
        return EmitError("api", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
    }

    const QueryStatus k_Status = k_ScopeAll ? QueryStatus::Partial : QueryStatus::Ok;
    std::vector<QueryWarning> warnings;
    if (k_ScopeAll)
    {
        warnings.push_back(
            QueryWarning{"scope_unavailable", "project and dependency scopes are unavailable; showing std only"});
    }

    if (args.m_Format == OutputFormat::Json)
    {
        Protocol::Json data = BuildPaginatedRecordJson(*k_Res.m_Match, args.m_Offset, args.m_Limit);
        if (k_ScopeAll)
        {
            Protocol::Json missingScopes = Protocol::Json::Array();
            missingScopes.Push(Protocol::Json::String("project"));
            missingScopes.Push(Protocol::Json::String("deps"));
            data.Set("missing_scopes", std::move(missingScopes));
        }
        const auto k_Env = BuildEnvelope("api", k_Status, k_Toolchain, k_Sel, std::move(data), warnings, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    PrintSymbolText(*k_Res.m_Match, args);
    for (const auto& warning : warnings)
    {
        std::cerr << "warning[" << SanitizeTerminalText(warning.m_Code)
                  << "]: " << SanitizeTerminalText(warning.m_Message) << '\n';
    }
    return 0;
}

} // namespace Agni::Query

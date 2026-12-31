#include "query/ContextCommand.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Target.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "doc/Model.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/Load.hpp"
#include "modules/SourcePlan.hpp"
#include "modules/SourceProvider.hpp"
#include "package/Discovery.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "query/ProjectQuery.hpp"
#include "query/QueryJson.hpp"
#include "query/QueryTypes.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/Fingerprint.hpp"
#include "syntax/Parser.hpp"

namespace Agni::Query
{
namespace
{

constexpr std::string_view k_LanguageVersion = "0.2-draft";
constexpr std::array<std::string_view, 2> k_DiagnosticSchemas = {"1.1", "1.2"};
constexpr std::array<std::string_view, 6> k_QueryCommands = {"guide", "examples", "explain",
                                                             "api",   "search",   "context"};

enum class ContextFormat : uint8_t
{
    Text = 0,
    Json = 1,
    Markdown = 2,
};

inline constexpr size_t k_DefaultTokenBudget = 2000;

struct ContextArgs
{
    bool m_Help = false;
    bool m_Release = false;
    bool m_Locked = false;
    bool m_AllFeatures = false;
    bool m_NoDefaultFeatures = false;
    bool m_Offline = false;
    OutputFormat m_Format = OutputFormat::Text;
    ContextFormat m_ContextFormat = ContextFormat::Text;
    bool m_FormatExplicit = false;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_Profile;
    std::optional<std::string> m_For;
    std::optional<std::string> m_TokensStr;
    size_t m_TokenBudget = k_DefaultTokenBudget;
    std::vector<std::string> m_Features;
};

auto IsValidLanguageFlag(std::string_view value) -> bool
{
    return value == "2026" || value == "legacy";
}

auto ParseFormatFlag(std::string_view value) -> std::optional<ContextFormat>
{
    if (value == "text")
    {
        return ContextFormat::Text;
    }
    if (value == "json")
    {
        return ContextFormat::Json;
    }
    if (value == "markdown" || value == "md")
    {
        return ContextFormat::Markdown;
    }
    return std::nullopt;
}

auto ParsePositiveSize(std::string_view text) -> std::optional<size_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    size_t value = 0;
    for (const char k_Ch : text)
    {
        if (k_Ch < '0' || k_Ch > '9')
        {
            return std::nullopt;
        }
        const size_t k_Digit = static_cast<size_t>(k_Ch - '0');
        if (value > (std::numeric_limits<size_t>::max() - k_Digit) / 10)
        {
            return std::nullopt;
        }
        value = value * 10 + k_Digit;
    }
    return value > 0 ? std::optional<size_t>(value) : std::nullopt;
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

auto ReadRepeatableFlagValue(int argc, const char* const* argv, int& index, std::string_view flag, std::string& out,
                             std::string& errorMessage) -> bool
{
    const std::string_view k_Arg(argv[index]);
    if (k_Arg == flag)
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for " + std::string(flag);
            return false;
        }
        out = std::string(argv[++index]);
        return true;
    }
    if (k_Arg.starts_with(flag) && k_Arg.size() > flag.size() && k_Arg[flag.size()] == '=')
    {
        out = std::string(k_Arg.substr(flag.size() + 1));
        return true;
    }
    return false;
}

auto TrimAsciiWhitespace(std::string_view value) -> std::string_view
{
    size_t start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\t'))
    {
        ++start;
    }
    size_t end = value.size();
    while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t'))
    {
        --end;
    }
    return value.substr(start, end - start);
}

auto AppendFeatureList(std::string_view rawList, std::vector<std::string>& out, std::string& errorMessage) -> bool
{
    if (rawList.empty())
    {
        errorMessage = "invalid --features value (must be non-empty)";
        return false;
    }
    size_t pos = 0;
    while (pos <= rawList.size())
    {
        const size_t k_Comma = rawList.find(',', pos);
        const size_t k_End = k_Comma == std::string_view::npos ? rawList.size() : k_Comma;
        const std::string_view k_Item = TrimAsciiWhitespace(rawList.substr(pos, k_End - pos));
        if (k_Item.empty())
        {
            errorMessage = "invalid --features value (empty feature name)";
            return false;
        }
        if (k_Item.size() > k_MaxQueryLength)
        {
            errorMessage = "invalid --features value (feature name too long)";
            return false;
        }
        const std::string k_Feature(k_Item);
        if (std::find(out.begin(), out.end(), k_Feature) == out.end())
        {
            out.push_back(k_Feature);
        }
        if (k_Comma == std::string_view::npos)
        {
            break;
        }
        pos = k_Comma + 1;
    }
    return true;
}

auto MakeSelectionInfoFromArgs(const ContextArgs& args) -> SelectionInfo
{
    SelectionInfo sel;
    sel.m_Language = args.m_Language;
    sel.m_Target = args.m_Target;
    if (args.m_ManifestPath.has_value())
    {
        sel.m_ManifestPath = SanitizeManifestDisplayPath(*args.m_ManifestPath);
    }
    sel.m_Profile = args.m_Profile;
    return sel;
}

auto MakeSelectionInfo(const ProjectSnapshot& snap) -> SelectionInfo
{
    SelectionInfo sel;
    switch (snap.m_Kind)
    {
    case ProjectSnapshot::Kind::OutsideProject:
        sel.m_Scope = "none";
        break;
    case ProjectSnapshot::Kind::VirtualWorkspace:
        sel.m_Scope = "workspace";
        break;
    case ProjectSnapshot::Kind::Package:
        sel.m_Scope = "project";
        break;
    case ProjectSnapshot::Kind::Error:
        break;
    }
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
    if (snap.m_Kind == ProjectSnapshot::Kind::Package && !snap.m_Members.empty())
    {
        sel.m_Member = snap.m_PackageName;
    }
    if (!snap.m_Profile.empty())
    {
        sel.m_Profile = snap.m_Profile;
    }
    return sel;
}

void PrintContextUsage()
{
    std::cout << "usage: agni context [--manifest-path PATH] [--language 2026|legacy] [--target T] [--profile P]\n"
              << "                    [--release] [--features F1,F2] [--all-features] [--no-default-features]\n"
              << "                    [--locked] [--format text|json] [--offline]\n"
              << "       agni context --for <file:line> [--tokens N] [--format json|markdown|text]\n"
              << "                    [--manifest-path PATH] [--language 2026|legacy] [--target T]\n"
              << "                    [--profile P] [--release] [--features F1,F2] [--all-features]\n"
              << "                    [--no-default-features] [--locked] [--offline]\n";
}

auto ParseContextArgs(int argc, const char* const* argv, ContextArgs& args) -> std::optional<QueryError>
{
    std::optional<std::string> formatStr;
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        const std::string_view k_Arg(argv[i]);
        std::string errMsg;
        if (k_Arg == "--help" || k_Arg == "-h")
        {
            args.m_Help = true;
            return std::nullopt;
        }
        if (k_Arg == "--release")
        {
            args.m_Release = true;
        }
        else if (k_Arg == "--locked")
        {
            args.m_Locked = true;
        }
        else if (k_Arg == "--all-features")
        {
            args.m_AllFeatures = true;
        }
        else if (k_Arg == "--no-default-features")
        {
            args.m_NoDefaultFeatures = true;
        }
        else if (k_Arg == "--offline")
        {
            args.m_Offline = true;
        }
        else if (MatchesFlag(k_Arg, "--manifest-path"))
        {
            if (!ReadFlagValue(argc, argv, i, "--manifest-path", args.m_ManifestPath, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--language"))
        {
            if (!ReadFlagValue(argc, argv, i, "--language", args.m_Language, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--target"))
        {
            if (!ReadFlagValue(argc, argv, i, "--target", args.m_Target, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--profile"))
        {
            if (!ReadFlagValue(argc, argv, i, "--profile", args.m_Profile, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--features"))
        {
            std::string rawFeatures;
            if (!ReadRepeatableFlagValue(argc, argv, i, "--features", rawFeatures, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
            if (!AppendFeatureList(rawFeatures, args.m_Features, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--for"))
        {
            if (!ReadFlagValue(argc, argv, i, "--for", args.m_For, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--tokens"))
        {
            if (!ReadFlagValue(argc, argv, i, "--tokens", args.m_TokensStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--format"))
        {
            if (!ReadFlagValue(argc, argv, i, "--format", formatStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (k_Arg.starts_with('-'))
        {
            return QueryError{
                "invalid_arguments", "unknown flag '" + SanitizeTerminalText(k_Arg) + "'", std::nullopt, {}, {}};
        }
        else
        {
            return QueryError{
                "invalid_arguments",
                "unexpected positional argument '" + SanitizeTerminalText(k_Arg) + "'",
                std::nullopt,
                {},
                {},
            };
        }
    }

    if (formatStr.has_value())
    {
        const auto k_Fmt = ParseFormatFlag(*formatStr);
        if (!k_Fmt.has_value() || (!args.m_For.has_value() && *k_Fmt == ContextFormat::Markdown))
        {
            return QueryError{
                "invalid_arguments",
                args.m_For.has_value() ? "invalid --format value (expected text, json, or markdown)"
                                       : "invalid --format value (expected text or json)",
                std::nullopt,
                {},
                {},
            };
        }
        args.m_FormatExplicit = true;
        args.m_ContextFormat = *k_Fmt;
        args.m_Format = (*k_Fmt == ContextFormat::Json) ? OutputFormat::Json : OutputFormat::Text;
    }

    if (args.m_TokensStr.has_value())
    {
        const auto k_ParsedTokens = ParsePositiveSize(*args.m_TokensStr);
        if (!k_ParsedTokens.has_value())
        {
            return QueryError{
                "invalid_arguments", "invalid --tokens value (expected positive integer)", std::nullopt, {}, {}};
        }
        args.m_TokenBudget = *k_ParsedTokens;
    }

    if (args.m_For.has_value() && args.m_For->empty())
    {
        return QueryError{"invalid_arguments", "invalid --for value (expected <file:line>)", std::nullopt, {}, {}};
    }

    if (args.m_Language.has_value() && !IsValidLanguageFlag(*args.m_Language))
    {
        return QueryError{
            "invalid_arguments", "invalid --language value (expected 2026 or legacy)", std::nullopt, {}, {}};
    }

    if (args.m_ManifestPath.has_value() && args.m_ManifestPath->empty())
    {
        return QueryError{
            "invalid_arguments", "invalid --manifest-path value (must be non-empty)", std::nullopt, {}, {}};
    }

    if (args.m_Target.has_value() && (args.m_Target->empty() || args.m_Target->size() > k_MaxQueryLength))
    {
        return QueryError{"invalid_arguments", "invalid --target value", std::nullopt, {}, {}};
    }

    if (args.m_Profile.has_value() && (args.m_Profile->empty() || args.m_Profile->size() > k_MaxQueryLength))
    {
        return QueryError{"invalid_arguments", "invalid --profile value", std::nullopt, {}, {}};
    }
    if (args.m_Release && args.m_Profile.has_value() && *args.m_Profile != "release")
    {
        return QueryError{"invalid_arguments",
                          "--release cannot be combined with --profile '" + *args.m_Profile + "'",
                          std::nullopt,
                          {},
                          {}};
    }

    return std::nullopt;
}

auto MakeStringArray(const std::vector<std::string>& items) -> Protocol::Json
{
    auto arr = Protocol::Json::Array();
    for (const auto& item : items)
    {
        arr.Push(Protocol::Json::String(item));
    }
    return arr;
}

template <size_t N>
auto MakeStringArrayFromSpan(const std::array<std::string_view, N>& items) -> Protocol::Json
{
    auto arr = Protocol::Json::Array();
    for (const auto k_Item : items)
    {
        arr.Push(Protocol::Json::String(std::string(k_Item)));
    }
    return arr;
}

auto MakeOptionalStringJson(const std::optional<std::string>& value) -> Protocol::Json
{
    return value.has_value() ? Protocol::Json::String(*value) : Protocol::Json{};
}

auto BuildContextJsonData(const ToolchainInfo& toolchain, const ProjectSnapshot& snap) -> Protocol::Json
{
    auto data = Protocol::Json::Object();

    auto toolchainJson = Protocol::Json::Object();
    toolchainJson.Set("version", Protocol::Json::String(toolchain.m_Version));
    toolchainJson.Set("build_id", Protocol::Json::String(toolchain.m_BuildId));
    toolchainJson.Set("language_version", Protocol::Json::String(std::string(k_LanguageVersion)));
    toolchainJson.Set("diagnostic_schemas", MakeStringArrayFromSpan(k_DiagnosticSchemas));
    toolchainJson.Set("query_commands", MakeStringArrayFromSpan(k_QueryCommands));
    data.Set("toolchain", std::move(toolchainJson));

    auto selectionJson = Protocol::Json::Object();
    selectionJson.Set("language", Protocol::Json::String(snap.m_LanguageName));
    selectionJson.Set("language_source", Protocol::Json::String(snap.m_LanguageSource));
    selectionJson.Set("host_target", Protocol::Json::String(snap.m_HostTarget));
    selectionJson.Set("target", Protocol::Json::String(snap.m_SelectedTarget));
    selectionJson.Set("profile", Protocol::Json::String(snap.m_Profile));
    selectionJson.Set("profile_chain", MakeStringArray(snap.m_ProfileChain));
    selectionJson.Set("features", MakeStringArray(snap.m_EnabledFeatures));
    selectionJson.Set("declared_features", MakeStringArray(snap.m_DeclaredFeatures));
    selectionJson.Set("selection_required", Protocol::Json::Boolean(snap.m_SelectionRequired));
    data.Set("selection", std::move(selectionJson));

    if (snap.m_Kind == ProjectSnapshot::Kind::Package)
    {
        auto projectJson = Protocol::Json::Object();
        projectJson.Set("name", Protocol::Json::String(snap.m_PackageName));
        projectJson.Set("version", Protocol::Json::String(snap.m_PackageVersion));
        projectJson.Set("entry", Protocol::Json::String(snap.m_EntryRelPath));
        projectJson.Set("manifest_path", Protocol::Json::String(snap.m_ManifestRelPath));
        data.Set("project", std::move(projectJson));
    }
    else
    {
        data.Set("project", Protocol::Json{});
    }

    if (snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
    {
        data.Set("workspace", Protocol::Json{});
    }
    else
    {
        auto workspaceJson = Protocol::Json::Object();
        workspaceJson.Set("manifest_path", Protocol::Json::String("agni.toml"));
        workspaceJson.Set("lock_path", MakeOptionalStringJson(snap.m_LockRelPath));
        workspaceJson.Set("lock_state", Protocol::Json::String(snap.m_LockState));
        workspaceJson.Set("selection_required", Protocol::Json::Boolean(snap.m_SelectionRequired));

        auto membersJson = Protocol::Json::Array();
        for (const auto& member : snap.m_Members)
        {
            auto memberJson = Protocol::Json::Object();
            memberJson.Set("name", Protocol::Json::String(member.m_Name));
            memberJson.Set("manifest_path", Protocol::Json::String(member.m_ManifestRelPath));
            memberJson.Set("selected", Protocol::Json::Boolean(member.m_Selected));
            membersJson.Push(std::move(memberJson));
        }
        workspaceJson.Set("members", std::move(membersJson));
        workspaceJson.Set("instruction_paths", MakeStringArray(snap.m_InstructionPaths));
        workspaceJson.Set("formatter_config_paths", MakeStringArray(snap.m_FormatterConfigPaths));
        data.Set("workspace", std::move(workspaceJson));
    }

    auto depsJson = Protocol::Json::Array();
    for (const auto& dep : snap.m_Dependencies)
    {
        auto depJson = Protocol::Json::Object();
        depJson.Set("alias", Protocol::Json::String(dep.m_Alias));
        depJson.Set("name", Protocol::Json::String(dep.m_Name));
        depJson.Set("version", Protocol::Json::String(dep.m_Version));
        depJson.Set("source_kind", Protocol::Json::String(dep.m_SourceKind));
        depJson.Set("availability", Protocol::Json::String(dep.m_Availability));
        depJson.Set("index_coverage", Protocol::Json::String(dep.m_IndexCoverage));
        depJson.Set("reason", MakeOptionalStringJson(dep.m_Reason));
        depsJson.Push(std::move(depJson));
    }
    data.Set("dependencies", std::move(depsJson));

    if (snap.m_Kind == ProjectSnapshot::Kind::Package)
    {
        auto verificationJson = Protocol::Json::Object();
        verificationJson.Set("check_argv", MakeStringArray(snap.m_Verification.m_CheckArgv));
        verificationJson.Set("format_check_argv", MakeStringArray(snap.m_Verification.m_FormatCheckArgv));
        if (snap.m_Verification.m_TestArgv.has_value())
        {
            verificationJson.Set("test_argv", MakeStringArray(*snap.m_Verification.m_TestArgv));
        }
        else
        {
            verificationJson.Set("test_argv", Protocol::Json{});
        }
        verificationJson.Set("test_unavailable_reason",
                             MakeOptionalStringJson(snap.m_Verification.m_TestUnavailableReason));
        data.Set("verification", std::move(verificationJson));
    }
    else
    {
        data.Set("verification", Protocol::Json{});
    }

    if (snap.m_Status == QueryStatus::Partial)
    {
        data.Set("missing_scopes", MakeStringArray(snap.m_MissingScopes));
    }

    return data;
}

auto JoinSanitized(const std::vector<std::string>& items, std::string_view separator) -> std::string
{
    std::string out;
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i != 0)
        {
            out.append(separator);
        }
        out.append(SanitizeTerminalText(items[i]));
    }
    return out;
}

template <size_t N>
auto JoinSanitizedSpan(const std::array<std::string_view, N>& items, std::string_view separator) -> std::string
{
    std::string out;
    for (size_t i = 0; i < N; ++i)
    {
        if (i != 0)
        {
            out.append(separator);
        }
        out.append(SanitizeTerminalText(items[i]));
    }
    return out;
}

auto FormatArgvForText(const std::vector<std::string>& argv) -> std::string
{
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(' ');
        }
        const std::string k_Clean = SanitizeTerminalText(argv[i]);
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

void PrintContextText(const ToolchainInfo& toolchain, const ProjectSnapshot& snap)
{
    std::cout << "Toolchain:\n";
    std::cout << "  version: " << SanitizeTerminalText(toolchain.m_Version);
    if (!toolchain.m_BuildId.empty())
    {
        std::cout << " (" << SanitizeTerminalText(toolchain.m_BuildId) << ")";
    }
    std::cout << '\n';
    std::cout << "  language_version: " << SanitizeTerminalText(k_LanguageVersion) << '\n';
    std::cout << "  diagnostic_schemas: " << JoinSanitizedSpan(k_DiagnosticSchemas, ", ") << '\n';
    std::cout << "  query_commands: " << JoinSanitizedSpan(k_QueryCommands, ", ") << '\n';

    std::cout << "\nSelection:\n";
    std::cout << "  language: " << SanitizeTerminalText(snap.m_LanguageName);
    if (!snap.m_LanguageSource.empty())
    {
        std::cout << " (" << SanitizeTerminalText(snap.m_LanguageSource) << ")";
    }
    std::cout << '\n';
    if (!snap.m_HostTarget.empty())
    {
        std::cout << "  host_target: " << SanitizeTerminalText(snap.m_HostTarget) << '\n';
    }
    std::cout << "  target: " << SanitizeTerminalText(snap.m_SelectedTarget) << '\n';
    std::cout << "  profile: " << SanitizeTerminalText(snap.m_Profile) << '\n';
    if (!snap.m_ProfileChain.empty())
    {
        std::cout << "  profile_chain: " << JoinSanitized(snap.m_ProfileChain, " -> ") << '\n';
    }
    std::cout << "  features: "
              << (snap.m_EnabledFeatures.empty() ? "none" : JoinSanitized(snap.m_EnabledFeatures, ", ")) << '\n';
    if (!snap.m_DeclaredFeatures.empty())
    {
        std::cout << "  declared_features: " << JoinSanitized(snap.m_DeclaredFeatures, ", ") << '\n';
    }
    if (snap.m_SelectionRequired)
    {
        std::cout << "  selection_required: true\n";
    }

    if (snap.m_Kind == ProjectSnapshot::Kind::Package)
    {
        std::cout << "\nProject:\n";
        std::cout << "  name: " << SanitizeTerminalText(snap.m_PackageName) << '\n';
        std::cout << "  version: " << SanitizeTerminalText(snap.m_PackageVersion) << '\n';
        std::cout << "  entry: " << SanitizeTerminalText(snap.m_EntryRelPath) << '\n';
        std::cout << "  manifest_path: " << SanitizeTerminalText(snap.m_ManifestRelPath) << '\n';
    }
    else
    {
        std::cout << "\nProject: none\n";
    }

    if (snap.m_Kind == ProjectSnapshot::Kind::OutsideProject)
    {
        std::cout << "\nWorkspace: none\n";
    }
    else
    {
        std::cout << "\nWorkspace:\n";
        std::cout << "  manifest_path: agni.toml\n";
        std::cout << "  lock_path: "
                  << (snap.m_LockRelPath.has_value() ? SanitizeTerminalText(*snap.m_LockRelPath) : "none") << '\n';
        std::cout << "  lock_state: " << SanitizeTerminalText(snap.m_LockState) << '\n';
        std::cout << "  selection_required: " << (snap.m_SelectionRequired ? "true" : "false") << '\n';
        if (!snap.m_InstructionPaths.empty())
        {
            std::cout << "  instruction_paths: " << JoinSanitized(snap.m_InstructionPaths, ", ") << '\n';
        }
        if (!snap.m_FormatterConfigPaths.empty())
        {
            std::cout << "  formatter_config_paths: " << JoinSanitized(snap.m_FormatterConfigPaths, ", ") << '\n';
        }
        if (!snap.m_Members.empty())
        {
            std::cout << "  Members:\n";
            for (const auto& member : snap.m_Members)
            {
                std::cout << "    - " << SanitizeTerminalText(member.m_Name) << " ("
                          << SanitizeTerminalText(member.m_ManifestRelPath) << ")";
                if (member.m_Selected)
                {
                    std::cout << " [selected]";
                }
                std::cout << '\n';
            }
            if (snap.m_Kind == ProjectSnapshot::Kind::VirtualWorkspace)
            {
                std::cout << "  Select a member: agni context --manifest-path "
                          << FormatArgvForText({snap.m_Members[0].m_ManifestRelPath}) << '\n';
            }
        }
    }

    if (snap.m_Dependencies.empty())
    {
        std::cout << "\nDependencies: none\n";
    }
    else
    {
        std::cout << "\nDependencies:\n";
        for (const auto& dep : snap.m_Dependencies)
        {
            std::cout << "  - " << SanitizeTerminalText(dep.m_Alias) << " (" << SanitizeTerminalText(dep.m_Name) << ' '
                      << SanitizeTerminalText(dep.m_Version) << ", source=" << SanitizeTerminalText(dep.m_SourceKind)
                      << ", availability=" << SanitizeTerminalText(dep.m_Availability)
                      << ", index=" << SanitizeTerminalText(dep.m_IndexCoverage);
            if (dep.m_Reason.has_value() && !dep.m_Reason->empty())
            {
                std::cout << ", reason=" << SanitizeTerminalText(*dep.m_Reason);
            }
            std::cout << ")\n";
        }
    }

    if (snap.m_Kind == ProjectSnapshot::Kind::Package)
    {
        std::cout << "\nVerification:\n";
        std::cout << "  check: " << FormatArgvForText(snap.m_Verification.m_CheckArgv) << '\n';
        std::cout << "  format_check: " << FormatArgvForText(snap.m_Verification.m_FormatCheckArgv) << '\n';
        if (snap.m_Verification.m_TestArgv.has_value())
        {
            std::cout << "  test: " << FormatArgvForText(*snap.m_Verification.m_TestArgv) << '\n';
        }
        else if (snap.m_Verification.m_TestUnavailableReason.has_value())
        {
            std::cout << "  test: unavailable (" << SanitizeTerminalText(*snap.m_Verification.m_TestUnavailableReason)
                      << ")\n";
        }
        else
        {
            std::cout << "  test: unavailable\n";
        }
    }
    else
    {
        std::cout << "\nVerification: none\n";
    }

    if (snap.m_Status == QueryStatus::Partial && !snap.m_MissingScopes.empty())
    {
        std::cout << "\nMissing scopes: " << JoinSanitized(snap.m_MissingScopes, ", ") << '\n';
    }

    if (!snap.m_Warnings.empty())
    {
        std::cout << "\nWarnings:\n";
        for (const auto& warning : snap.m_Warnings)
        {
            std::cout << "  - [" << SanitizeTerminalText(warning.m_Code) << "] "
                      << SanitizeTerminalText(warning.m_Message) << '\n';
        }
    }
}

namespace Fs = std::filesystem;

struct NullSourceProvider final : SourceProvider
{
    [[nodiscard]]
    auto Text(const Fs::path& /*path*/) const -> const std::string* override
    {
        return nullptr;
    }
};

struct ForTargetSpec
{
    Fs::path m_FilePath;
    size_t m_Line = 1;
    std::string m_DisplayTarget;
};

struct EnclosingItem
{
    std::string m_Kind;
    std::string m_Name;
    std::string m_Signature;
    std::string m_File;
    size_t m_StartLine = 1;
    size_t m_EndLine = 1;
    std::string m_Snippet;
    bool m_IsTest = false;
};

struct ReferencedContract
{
    std::string m_Kind; // "fn" | "struct" | "enum" | "interface" | "type"
    std::string m_Name;
    std::string m_Signature;
    std::optional<std::string> m_Fails;
    std::string m_ImportPath;
    std::string m_File;
    size_t m_Line = 1;
    size_t m_Distance = 0;
    size_t m_Frequency = 1;
    bool m_IsLocal = false;
};

struct ContextDiagnostic
{
    std::string m_Severity; // "error" | "warning"
    std::string m_Code;
    std::string m_Message;
    size_t m_Line = 1;
    size_t m_Column = 1;
};

struct ContextSlice
{
    std::string m_Target;
    size_t m_TokenBudget = k_DefaultTokenBudget;
    size_t m_EstimatedTokens = 0;
    EnclosingItem m_Enclosing;
    std::vector<ReferencedContract> m_Contracts;
    size_t m_TruncatedContracts = 0;
    std::vector<ContextDiagnostic> m_Diagnostics;
    size_t m_TruncatedDiagnostics = 0;
    std::string m_VerificationCommand;
};

struct RefUsage
{
    size_t m_MinDistance = std::numeric_limits<size_t>::max();
    size_t m_Frequency = 0;
};

auto EstimateTokens(std::string_view text) -> size_t
{
    // Conservative ceil(chars / 3.5) using exact integer arithmetic.
    return (text.size() * 2 + 6) / 7;
}

auto NormalizeSlashPath(std::string path) -> std::string
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

auto RelativeDisplayPath(const Fs::path& filePath, const Fs::path& baseDir) -> std::string
{
    if (!baseDir.empty())
    {
        std::error_code ec;
        const Fs::path k_NormBase = Fs::weakly_canonical(baseDir, ec);
        if (!ec)
        {
            ec.clear();
            const Fs::path k_NormFile = Fs::weakly_canonical(filePath, ec);
            if (!ec)
            {
                std::error_code relEc;
                const Fs::path k_Rel = Fs::relative(k_NormFile, k_NormBase, relEc);
                if (!relEc && !k_Rel.empty())
                {
                    const std::string k_S = NormalizeSlashPath(k_Rel.generic_string());
                    if (!k_S.starts_with("../"))
                    {
                        return k_S;
                    }
                }
            }
        }
    }
    return NormalizeSlashPath(filePath.generic_string());
}

auto ParseForTarget(std::string_view raw, ForTargetSpec& out, std::string& errorMessage) -> bool
{
    // Split on the LAST ':' to preserve Windows drive letters like C:\path\file.agni:42.
    const size_t k_Colon = raw.rfind(':');
    if (k_Colon == std::string_view::npos || k_Colon == 0 || k_Colon + 1 >= raw.size())
    {
        errorMessage = "invalid --for value (expected <file:line>)";
        return false;
    }
    const std::string_view k_FilePart = raw.substr(0, k_Colon);
    const std::string_view k_LinePart = raw.substr(k_Colon + 1);
    const auto k_LineNum = ParsePositiveSize(k_LinePart);
    if (!k_LineNum.has_value())
    {
        errorMessage = "invalid line number in --for value '" + std::string(raw) + "'";
        return false;
    }
    out.m_FilePath = Fs::path(k_FilePart);
    out.m_Line = *k_LineNum;
    out.m_DisplayTarget = NormalizeSlashPath(std::string(k_FilePart)) + ":" + std::to_string(*k_LineNum);
    return true;
}

auto SplitLines(std::string_view text) -> std::vector<std::string_view>
{
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start <= text.size())
    {
        const size_t k_Nl = text.find('\n', start);
        if (k_Nl == std::string_view::npos)
        {
            lines.push_back(text.substr(start));
            break;
        }
        std::string_view line = text.substr(start, k_Nl - start);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        start = k_Nl + 1;
    }
    return lines;
}

auto SliceLinesText(const std::vector<std::string_view>& lines, size_t startLine, size_t endLine) -> std::string
{
    if (lines.empty())
    {
        return {};
    }
    const size_t k_Start = std::max<size_t>(1, startLine);
    const size_t k_End = std::min<size_t>(lines.size(), std::max(k_Start, endLine));
    std::string out;
    for (size_t ln = k_Start; ln <= k_End; ++ln)
    {
        if (ln > k_Start)
        {
            out.push_back('\n');
        }
        out.append(lines[ln - 1]);
    }
    return out;
}

auto CollectDeclaredFeaturesForContext(const Project::Package& pkg) -> std::vector<std::string>
{
    std::set<std::string> names;
    for (const auto& [k_Name, k_Targets] : pkg.m_Features)
    {
        (void)k_Targets;
        names.insert(k_Name);
    }
    for (const auto& name : pkg.m_DefaultFeatures)
    {
        names.insert(name);
    }
    return {names.begin(), names.end()};
}

auto BuildContextSourcePlan(const Project::Graph& graph, const std::string& entryId,
                            const std::map<std::string, std::vector<std::string>>& featureSets,
                            const std::vector<std::string>& profileChain, SourcePlan& plan) -> void
{
    plan.m_EntryPackage = entryId;
    plan.m_Profiles = profileChain;
    plan.m_Packages.clear();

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
        cpkg.m_DeclaredFeatures = CollectDeclaredFeaturesForContext(pkg);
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

auto BuildContextBuildConfig(const TargetDescription& target, const SourcePlan& plan,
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

auto IsPrimitiveTypeName(std::string_view name) -> bool
{
    static constexpr std::array<std::string_view, 18> k_Prims = {
        "void",  "bool", "char", "never", "i8",  "i16",  "i32",   "i64", "i128",
        "isize", "u8",   "u16",  "u32",   "u64", "u128", "usize", "f16", "bf16",
    };
    if (name == "f32" || name == "f64" || name == "Self")
    {
        return true;
    }
    for (const auto k_P : k_Prims)
    {
        if (name == k_P)
        {
            return true;
        }
    }
    return false;
}

auto LineDistance(size_t a, size_t b) -> size_t
{
    return a > b ? (a - b) : (b - a);
}

void RecordRefUsage(std::unordered_map<std::string, RefUsage>& map, const std::string& key, size_t distance)
{
    if (key.empty())
    {
        return;
    }
    auto& usage = map[key];
    usage.m_MinDistance = std::min(usage.m_MinDistance, distance);
    ++usage.m_Frequency;
}

void CollectTypeRefs(const Type& type, size_t distance, std::unordered_map<std::string, RefUsage>& typeRefs)
{
    switch (type.m_Form)
    {
    case Type::Form::Named:
    case Type::Form::Interface:
    {
        const std::string k_Name = type.m_Name.Str();
        if (!k_Name.empty() && !IsPrimitiveTypeName(k_Name) && k_Name.find('$') == std::string::npos)
        {
            RecordRefUsage(typeRefs, k_Name, distance);
        }
        break;
    }
    case Type::Form::Optional:
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Array:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
        if (type.m_Element != nullptr)
        {
            CollectTypeRefs(*type.m_Element, distance, typeRefs);
        }
        break;
    case Type::Form::Result:
        if (type.m_Element != nullptr)
        {
            CollectTypeRefs(*type.m_Element, distance, typeRefs);
        }
        if (type.m_Error != nullptr)
        {
            CollectTypeRefs(*type.m_Error, distance, typeRefs);
        }
        break;
    case Type::Form::FnPointer:
        if (type.m_Element != nullptr)
        {
            CollectTypeRefs(*type.m_Element, distance, typeRefs);
        }
        if (type.m_Params != nullptr)
        {
            for (const auto& p : *type.m_Params)
            {
                CollectTypeRefs(p, distance, typeRefs);
            }
        }
        break;
    case Type::Form::Tuple:
        if (type.m_Params != nullptr)
        {
            for (const auto& p : *type.m_Params)
            {
                CollectTypeRefs(p, distance, typeRefs);
            }
        }
        break;
    case Type::Form::Parameter:
        break;
    }

    if (type.m_Args != nullptr)
    {
        for (const auto& arg : *type.m_Args)
        {
            CollectTypeRefs(arg.m_Type, distance, typeRefs);
        }
    }
}

void CollectRefsFromStmt(const Source& src, size_t targetLine, const Stmt* stmt,
                         std::unordered_map<std::string, RefUsage>& fnLinkRefs,
                         std::unordered_map<std::string, RefUsage>& fnNameRefs,
                         std::unordered_map<std::string, RefUsage>& typeRefs);

void CollectRefsFromExpr(const Source& src, size_t targetLine, const Expr* expr,
                         std::unordered_map<std::string, RefUsage>& fnLinkRefs,
                         std::unordered_map<std::string, RefUsage>& fnNameRefs,
                         std::unordered_map<std::string, RefUsage>& typeRefs)
{
    if (expr == nullptr)
    {
        return;
    }
    const auto [k_Line, k_Col] = src.Position(expr->m_Span.m_Start);
    (void)k_Col;
    const size_t k_Dist = LineDistance(k_Line, targetLine);

    CollectTypeRefs(expr->m_Type, k_Dist, typeRefs);
    if (expr->m_CastType.Present())
    {
        CollectTypeRefs(expr->m_CastType.Get(), k_Dist, typeRefs);
    }
    if (expr->m_TypeArgs != nullptr)
    {
        for (const auto& ta : *expr->m_TypeArgs)
        {
            CollectTypeRefs(ta.m_Type, k_Dist, typeRefs);
        }
    }
    if (expr->m_OwnerTypeArgs != nullptr)
    {
        for (const auto& ta : *expr->m_OwnerTypeArgs)
        {
            CollectTypeRefs(ta.m_Type, k_Dist, typeRefs);
        }
    }
    bool hasResolvedLink = false;
    if (!expr->m_LinkName.Empty())
    {
        RecordRefUsage(fnLinkRefs, expr->m_LinkName.Str(), k_Dist);
        hasResolvedLink = true;
    }
    if (expr->m_InstanceCall != nullptr && expr->m_InstanceCall->m_Generic != nullptr)
    {
        const Function* gen = expr->m_InstanceCall->m_Generic;
        if (!gen->m_LinkName.empty())
        {
            RecordRefUsage(fnLinkRefs, gen->m_LinkName, k_Dist);
            hasResolvedLink = true;
        }
        else if (!hasResolvedLink && !gen->m_Name.empty())
        {
            RecordRefUsage(fnNameRefs, gen->m_Name, k_Dist);
        }
    }
    if (!hasResolvedLink && (expr->m_Kind == Expr::Kind::Call || expr->m_Kind == Expr::Kind::MethodCall))
    {
        if (!expr->m_Text.empty())
        {
            RecordRefUsage(fnNameRefs, expr->m_Text, k_Dist);
        }
    }
    if (expr->m_UpdateBase != nullptr)
    {
        CollectRefsFromExpr(src, targetLine, expr->m_UpdateBase.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    }
    for (const auto& arg : expr->m_Args)
    {
        CollectRefsFromExpr(src, targetLine, arg.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    }
    for (const auto& arm : expr->m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        for (const auto& t : arm->m_Types)
        {
            CollectTypeRefs(t, k_Dist, typeRefs);
        }
        CollectRefsFromExpr(src, targetLine, arm->m_Guard.Get(), fnLinkRefs, fnNameRefs, typeRefs);
        CollectRefsFromExpr(src, targetLine, arm->m_Expr.Get(), fnLinkRefs, fnNameRefs, typeRefs);
        CollectRefsFromStmt(src, targetLine, arm->m_Body.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    }
}

void CollectRefsFromStmt(const Source& src, size_t targetLine, const Stmt* stmt,
                         std::unordered_map<std::string, RefUsage>& fnLinkRefs,
                         std::unordered_map<std::string, RefUsage>& fnNameRefs,
                         std::unordered_map<std::string, RefUsage>& typeRefs)
{
    if (stmt == nullptr)
    {
        return;
    }
    const auto [k_Line, k_Col] = src.Position(stmt->m_Span.m_Start);
    (void)k_Col;
    const size_t k_Dist = LineDistance(k_Line, targetLine);

    if (stmt->m_Annotation.HasValue())
    {
        CollectTypeRefs(*stmt->m_Annotation, k_Dist, typeRefs);
    }
    CollectTypeRefs(stmt->m_Type, k_Dist, typeRefs);

    CollectRefsFromExpr(src, targetLine, stmt->m_Expr.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    CollectRefsFromExpr(src, targetLine, stmt->m_Condition.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    CollectRefsFromExpr(src, targetLine, stmt->m_Place.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    CollectRefsFromStmt(src, targetLine, stmt->m_Body.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    CollectRefsFromStmt(src, targetLine, stmt->m_Otherwise.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    CollectRefsFromStmt(src, targetLine, stmt->m_Init.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    CollectRefsFromStmt(src, targetLine, stmt->m_Increment.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    for (const auto& s : stmt->m_Statements)
    {
        CollectRefsFromStmt(src, targetLine, s.Get(), fnLinkRefs, fnNameRefs, typeRefs);
    }
}

auto FormatStructSignature(const Structure& st) -> std::string
{
    std::string sig;
    if (st.m_PublicSymbol)
    {
        sig += "pub ";
    }
    if (st.m_Linear)
    {
        sig += "linear ";
    }
    if (st.m_RefStruct)
    {
        sig += "ref ";
    }
    if (st.m_CLayout)
    {
        sig += "c ";
    }
    sig += st.m_CUnion ? "union " : "struct ";
    sig += st.m_Name;
    if (!st.m_Fields.empty())
    {
        sig += " { ";
        for (size_t i = 0; i < st.m_Fields.size(); ++i)
        {
            if (i != 0)
            {
                sig += ", ";
            }
            if (st.m_Fields[i].m_PublicSymbol)
            {
                sig += "pub ";
            }
            sig += st.m_Fields[i].m_Name + ": " + DisplayType(st.m_Fields[i].m_Type);
        }
        sig += " }";
    }
    return sig;
}

auto FormatEnumSignature(const Enumeration& en) -> std::string
{
    std::string sig;
    if (en.m_PublicSymbol)
    {
        sig += "pub ";
    }
    if (en.m_Linear)
    {
        sig += "linear ";
    }
    if (en.m_RefEnum)
    {
        sig += "ref ";
    }
    sig += "enum " + en.m_Name;
    if (!en.m_Variants.empty())
    {
        sig += " { ";
        for (size_t i = 0; i < en.m_Variants.size(); ++i)
        {
            if (i != 0)
            {
                sig += ", ";
            }
            sig += en.m_Variants[i].m_Name;
            if (!en.m_Variants[i].m_Fields.empty())
            {
                sig += " { ";
                for (size_t j = 0; j < en.m_Variants[i].m_Fields.size(); ++j)
                {
                    if (j != 0)
                    {
                        sig += ", ";
                    }
                    sig +=
                        en.m_Variants[i].m_Fields[j].m_Name + ": " + DisplayType(en.m_Variants[i].m_Fields[j].m_Type);
                }
                sig += " }";
            }
        }
        sig += " }";
    }
    return sig;
}

auto FormatInterfaceSignature(const Interface& iface, std::string_view srcText) -> std::string
{
    std::string sig;
    if (iface.m_PublicSymbol)
    {
        sig += "pub ";
    }
    if (iface.m_UnsafeInterface)
    {
        sig += "unsafe ";
    }
    sig += "interface " + iface.m_Name;
    if (!iface.m_Requirements.empty())
    {
        sig += " { ";
        for (size_t i = 0; i < iface.m_Requirements.size(); ++i)
        {
            if (i != 0)
            {
                sig += "; ";
            }
            sig += DisplayFunction(iface.m_Requirements[i], srcText);
        }
        sig += " }";
    }
    return sig;
}

auto FormatFnContractSignature(const Function& fn, std::string_view srcText, std::optional<std::string>& outFails)
    -> std::string
{
    outFails = std::nullopt;
    if (fn.m_Result.m_Form == Type::Form::Result && fn.m_Result.m_Error != nullptr)
    {
        outFails = DisplayType(*fn.m_Result.m_Error);
    }
    std::string sig = DisplayFunction(fn, srcText);
    if (sig.empty())
    {
        if (fn.m_PublicSymbol)
        {
            sig += "pub ";
        }
        sig += "fn " + fn.m_Name + "()";
    }
    return sig;
}

auto ShortNameOf(std::string_view qualified) -> std::string_view
{
    const size_t k_Dot = qualified.rfind('.');
    if (k_Dot != std::string_view::npos)
    {
        return qualified.substr(k_Dot + 1);
    }
    return qualified;
}

auto BuildContextJsonPayload(const ContextSlice& slice) -> Protocol::Json
{
    auto root = Protocol::Json::Object();
    root.Set("schema_version", Protocol::Json::String(std::string(k_QuerySchemaVersion)));
    root.Set("target", Protocol::Json::String(slice.m_Target));
    root.Set("token_budget", Protocol::Json::Number(static_cast<int64_t>(slice.m_TokenBudget)));
    root.Set("estimated_tokens", Protocol::Json::Number(static_cast<int64_t>(slice.m_EstimatedTokens)));

    auto enc = Protocol::Json::Object();
    enc.Set("kind", Protocol::Json::String(slice.m_Enclosing.m_Kind));
    enc.Set("name", Protocol::Json::String(slice.m_Enclosing.m_Name));
    enc.Set("signature", Protocol::Json::String(slice.m_Enclosing.m_Signature));
    enc.Set("file", Protocol::Json::String(slice.m_Enclosing.m_File));
    enc.Set("start_line", Protocol::Json::Number(static_cast<int64_t>(slice.m_Enclosing.m_StartLine)));
    enc.Set("end_line", Protocol::Json::Number(static_cast<int64_t>(slice.m_Enclosing.m_EndLine)));
    enc.Set("snippet", Protocol::Json::String(slice.m_Enclosing.m_Snippet));
    root.Set("enclosing", std::move(enc));

    auto contracts = Protocol::Json::Array();
    for (const auto& c : slice.m_Contracts)
    {
        auto obj = Protocol::Json::Object();
        obj.Set("kind", Protocol::Json::String(c.m_Kind));
        obj.Set("name", Protocol::Json::String(c.m_Name));
        obj.Set("signature", Protocol::Json::String(c.m_Signature));
        if (c.m_Fails.has_value())
        {
            obj.Set("fails", Protocol::Json::String(*c.m_Fails));
        }
        obj.Set("import_path", Protocol::Json::String(c.m_ImportPath));
        obj.Set("file", Protocol::Json::String(c.m_File));
        obj.Set("line", Protocol::Json::Number(static_cast<int64_t>(c.m_Line)));
        contracts.Push(std::move(obj));
    }
    root.Set("referenced_contracts", std::move(contracts));
    root.Set("truncated_contracts", Protocol::Json::Number(static_cast<int64_t>(slice.m_TruncatedContracts)));

    auto diags = Protocol::Json::Array();
    for (const auto& d : slice.m_Diagnostics)
    {
        auto obj = Protocol::Json::Object();
        obj.Set("severity", Protocol::Json::String(d.m_Severity));
        obj.Set("code", Protocol::Json::String(d.m_Code));
        obj.Set("message", Protocol::Json::String(d.m_Message));
        obj.Set("line", Protocol::Json::Number(static_cast<int64_t>(d.m_Line)));
        obj.Set("column", Protocol::Json::Number(static_cast<int64_t>(d.m_Column)));
        diags.Push(std::move(obj));
    }
    root.Set("diagnostics", std::move(diags));
    root.Set("verification_command", Protocol::Json::String(slice.m_VerificationCommand));
    return root;
}

auto RenderContextMarkdown(const ContextSlice& slice) -> std::string
{
    std::string out;
    out += "# Context: " + slice.m_Target + "\n\n";
    out += "Tokens: " + std::to_string(slice.m_EstimatedTokens) + "/" + std::to_string(slice.m_TokenBudget) + "\n\n";
    out += "## Verification\n```sh\n" + slice.m_VerificationCommand + "\n```\n\n";
    out += "## Enclosing " + slice.m_Enclosing.m_Kind;
    if (!slice.m_Enclosing.m_Name.empty())
    {
        out += ": " + slice.m_Enclosing.m_Name;
    }
    out += "\nFile: `" + slice.m_Enclosing.m_File + ":" + std::to_string(slice.m_Enclosing.m_StartLine) + "-" +
           std::to_string(slice.m_Enclosing.m_EndLine) + "`\n";
    if (!slice.m_Enclosing.m_Signature.empty())
    {
        out += "Signature: `" + slice.m_Enclosing.m_Signature + "`\n";
    }
    out += "\n```agni\n" + slice.m_Enclosing.m_Snippet + "\n```\n";

    if (!slice.m_Diagnostics.empty() || slice.m_TruncatedDiagnostics > 0)
    {
        out += "\n## Diagnostics\n";
        for (const auto& d : slice.m_Diagnostics)
        {
            out += "- [" + d.m_Severity + "] " + d.m_Code + " (line " + std::to_string(d.m_Line) + ":" +
                   std::to_string(d.m_Column) + "): " + d.m_Message + "\n";
        }
        if (slice.m_TruncatedDiagnostics > 0)
        {
            out += "- (" + std::to_string(slice.m_TruncatedDiagnostics) + " diagnostics truncated)\n";
        }
    }

    if (!slice.m_Contracts.empty() || slice.m_TruncatedContracts > 0)
    {
        out += "\n## Referenced Contracts\n";
        for (const auto& c : slice.m_Contracts)
        {
            out += "- `" + c.m_Signature + "`";
            if (!c.m_ImportPath.empty())
            {
                out += " (`" + c.m_ImportPath + "`)";
            }
            if (!c.m_File.empty())
            {
                out += " — `" + c.m_File + ":" + std::to_string(c.m_Line) + "`";
            }
            out += '\n';
        }
        if (slice.m_TruncatedContracts > 0)
        {
            out += "- (" + std::to_string(slice.m_TruncatedContracts) + " contracts truncated)\n";
        }
    }
    return out;
}

auto EnforceTokenBudget(ContextSlice& slice, ContextFormat format, size_t targetLine) -> std::string
{
    auto renderOnce = [&](const ContextSlice& s) -> std::string
    {
        if (format == ContextFormat::Json)
        {
            return BuildContextJsonPayload(s).Dump();
        }
        return RenderContextMarkdown(s);
    };

    const auto k_Finalize = [&]() -> std::string
    {
        std::string rendered;
        for (int iter = 0; iter < 4; ++iter)
        {
            rendered = renderOnce(slice);
            const size_t k_Est = EstimateTokens(rendered);
            if (k_Est == slice.m_EstimatedTokens)
            {
                break;
            }
            slice.m_EstimatedTokens = k_Est;
        }
        return rendered;
    };

    std::string rendered = k_Finalize();
    if (slice.m_EstimatedTokens <= slice.m_TokenBudget)
    {
        return rendered;
    }

    // 1. Trim lowest-priority referenced contracts first.
    while (!slice.m_Contracts.empty() && slice.m_EstimatedTokens > slice.m_TokenBudget)
    {
        slice.m_Contracts.pop_back();
        ++slice.m_TruncatedContracts;
        rendered = k_Finalize();
    }
    if (slice.m_EstimatedTokens <= slice.m_TokenBudget)
    {
        return rendered;
    }

    // 2. Trim lowest-priority diagnostics next (back of sorted list).
    while (!slice.m_Diagnostics.empty() && slice.m_EstimatedTokens > slice.m_TokenBudget)
    {
        slice.m_Diagnostics.pop_back();
        ++slice.m_TruncatedDiagnostics;
        rendered = k_Finalize();
    }
    if (slice.m_EstimatedTokens <= slice.m_TokenBudget)
    {
        return rendered;
    }

    // 3. Trim enclosing snippet lines furthest from targetLine.
    const std::string k_OrigSnippet = slice.m_Enclosing.m_Snippet;
    const std::vector<std::string_view> k_OrigLines = SplitLines(k_OrigSnippet);
    size_t keepRadius = k_OrigLines.size();
    const size_t k_RelTarget =
        targetLine >= slice.m_Enclosing.m_StartLine ? (targetLine - slice.m_Enclosing.m_StartLine) : 0;
    while (keepRadius > 0 && slice.m_EstimatedTokens > slice.m_TokenBudget)
    {
        keepRadius = keepRadius / 2;
        const size_t k_Low = k_RelTarget > keepRadius ? (k_RelTarget - keepRadius) : 0;
        const size_t k_High = std::min(k_OrigLines.size(), k_RelTarget + keepRadius + 1);
        std::string trimmed;
        if (k_Low > 0)
        {
            trimmed += "// ... [truncated]\n";
        }
        for (size_t i = k_Low; i < k_High; ++i)
        {
            if (i > k_Low)
            {
                trimmed.push_back('\n');
            }
            trimmed.append(k_OrigLines[i]);
        }
        if (k_High < k_OrigLines.size())
        {
            trimmed += "\n// ... [truncated]";
        }
        slice.m_Enclosing.m_Snippet = std::move(trimmed);
        rendered = k_Finalize();
    }

    if (slice.m_EstimatedTokens > slice.m_TokenBudget)
    {
        slice.m_Enclosing.m_Snippet.clear();
        rendered = k_Finalize();
    }

    // 4. Truncate signature and remaining metadata fields if still over budget.
    if (slice.m_EstimatedTokens > slice.m_TokenBudget && !slice.m_Enclosing.m_Signature.empty())
    {
        const std::string k_OrigSig = slice.m_Enclosing.m_Signature;
        size_t keepLen = k_OrigSig.size();
        while (keepLen > 0 && slice.m_EstimatedTokens > slice.m_TokenBudget)
        {
            keepLen /= 2;
            slice.m_Enclosing.m_Signature = keepLen > 3 ? (k_OrigSig.substr(0, keepLen - 3) + "...") : std::string{};
            rendered = k_Finalize();
        }
    }
    if (slice.m_EstimatedTokens > slice.m_TokenBudget && !slice.m_Enclosing.m_Name.empty())
    {
        slice.m_Enclosing.m_Name.clear();
        rendered = k_Finalize();
    }
    if (slice.m_EstimatedTokens > slice.m_TokenBudget && !slice.m_Enclosing.m_File.empty())
    {
        slice.m_Enclosing.m_File.clear();
        rendered = k_Finalize();
    }
    if (slice.m_EstimatedTokens > slice.m_TokenBudget && !slice.m_VerificationCommand.empty())
    {
        slice.m_VerificationCommand.clear();
        rendered = k_Finalize();
    }
    if (slice.m_EstimatedTokens > slice.m_TokenBudget && !slice.m_Target.empty())
    {
        slice.m_Target.clear();
        rendered = k_Finalize();
    }
    return rendered;
}

auto RunContextForTarget(const ContextArgs& args, const ToolchainInfo& toolchain) -> int
{
    ForTargetSpec spec;
    std::string parseErr;
    if (!ParseForTarget(*args.m_For, spec, parseErr))
    {
        return EmitError("context", args.m_Format, toolchain, MakeSelectionInfoFromArgs(args),
                         QueryError{"invalid_arguments", parseErr, std::nullopt, {}, {}}, 2);
    }

    const BoundedRead k_Read = ReadBounded(spec.m_FilePath, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return EmitError(
            "context", args.m_Format, toolchain, MakeSelectionInfoFromArgs(args),
            QueryError{"io_error", "cannot read source file: " + spec.m_FilePath.string(), std::nullopt, {}, {}}, 1);
    }

    // Detect enclosing package (if any) without mutating disk state.
    std::optional<ProjectSnapshot> pkgSnap;
    Fs::path loadRoot = spec.m_FilePath.parent_path();
    Fs::path baseRoot = spec.m_FilePath.parent_path();
    LanguageMode langMode = k_DefaultLanguageMode;
    const TargetDescription* targetPtr = &HostTarget();

    if (args.m_Language.has_value())
    {
        langMode = (*args.m_Language == "legacy") ? LanguageMode::Legacy : LanguageMode::Beta2026;
    }
    if (args.m_Target.has_value())
    {
        if (const TargetDescription* found = FindTarget(*args.m_Target); found != nullptr)
        {
            targetPtr = found;
        }
    }

    std::optional<std::string> manifestToInspect = args.m_ManifestPath;
    if (!manifestToInspect.has_value())
    {
        std::error_code ec;
        const Fs::path k_StartDir =
            spec.m_FilePath.has_parent_path() ? spec.m_FilePath.parent_path() : Fs::current_path(ec);
        if (const auto k_Disc = Project::TryDiscover(k_StartDir); k_Disc.has_value())
        {
            manifestToInspect = (*k_Disc / "agni.toml").string();
        }
    }

    SourcePlan plan;
    const SourcePlan* planPtr = nullptr;
    BuildConfig build = MakeBuildConfig(*targetPtr, "dev", false, {}, {});
    if (manifestToInspect.has_value())
    {
        ProjectQueryOptions opts;
        opts.m_ManifestPath = manifestToInspect;
        opts.m_Language = args.m_Language;
        opts.m_Target = args.m_Target;
        opts.m_Profile = args.m_Profile;
        opts.m_Release = args.m_Release;
        opts.m_Locked = args.m_Locked;
        opts.m_Features = args.m_Features;
        opts.m_AllFeatures = args.m_AllFeatures;
        opts.m_NoDefaultFeatures = args.m_NoDefaultFeatures;
        ProjectSnapshot snap = InspectProjectReadOnly(opts);
        if (snap.m_Kind == ProjectSnapshot::Kind::Package)
        {
            if (!args.m_Language.has_value())
            {
                langMode = snap.m_LanguageMode;
            }
            if (const TargetDescription* found = FindTarget(snap.m_SelectedTarget); found != nullptr)
            {
                targetPtr = found;
            }
            baseRoot = snap.m_PackageRoot;
            if (snap.m_Graph.has_value())
            {
                if (const auto k_It = snap.m_Graph->m_Packages.find(snap.m_Graph->m_Entry);
                    k_It != snap.m_Graph->m_Packages.end())
                {
                    loadRoot = k_It->second.m_SourceRoot;
                }
                BuildContextSourcePlan(*snap.m_Graph, snap.m_Graph->m_Entry, snap.m_FeatureSets, snap.m_ProfileChain,
                                       plan);
                build = BuildContextBuildConfig(*targetPtr, plan, snap.m_ProfileChain);
                planPtr = &plan;
            }
            else
            {
                build = MakeBuildConfig(*targetPtr, snap.m_Profile, args.m_Release, {}, {});
            }
            pkgSnap = std::move(snap);
        }
    }

    Source targetSrc;
    targetSrc.m_Path = spec.m_FilePath.string();
    targetSrc.m_Text = k_Read.m_Text;
    Module targetMod;
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = langMode;
    const bool k_ParsedOk = TryValidateLexParse(targetSrc, nullptr, parseOpts, targetMod);
    const std::vector<std::string_view> k_Lines = SplitLines(targetSrc.m_Text);
    const std::string k_DisplayFile = RelativeDisplayPath(spec.m_FilePath, baseRoot);
    const size_t k_TargetLine = std::clamp<size_t>(spec.m_Line, 1, std::max<size_t>(1, k_Lines.size()));

    Program program;
    const Unit* targetUnit = nullptr;
    const NullSourceProvider k_NullSources;
    if (k_ParsedOk)
    {
        program = LoadProgramPartial(targetSrc, std::move(targetMod), loadRoot, planPtr, build, k_NullSources);
        Check(program, false);
        if (!program.m_Units.empty() && program.m_Units[0] != nullptr)
        {
            targetUnit = program.m_Units[0].get();
        }
    }

    // 1. Find enclosing declaration covering k_TargetLine.
    ContextSlice slice;
    slice.m_Target = k_DisplayFile + ":" + std::to_string(spec.m_Line);
    slice.m_TokenBudget = args.m_TokenBudget;

    std::unordered_map<std::string, RefUsage> fnLinkRefs;
    std::unordered_map<std::string, RefUsage> fnNameRefs;
    std::unordered_map<std::string, RefUsage> typeRefs;
    std::string enclosingKey;

    if (targetUnit != nullptr && targetUnit->m_Source != nullptr)
    {
        const Source& uSrc = *targetUnit->m_Source;
        const Module& uMod = targetUnit->m_Module;
        size_t bestSpanLines = std::numeric_limits<size_t>::max();

        const auto k_ConsiderRange = [&](size_t startByte, size_t endByte, const std::string& kind,
                                         const std::string& name, const std::string& sig, bool isTest,
                                         const std::string& selfKey) -> bool
        {
            const auto [k_SLine, k_SCol] = uSrc.Position(startByte);
            const auto [k_ELine, k_ECol] = uSrc.Position(endByte > startByte ? endByte : startByte);
            (void)k_SCol;
            (void)k_ECol;
            if (k_SLine == 0 || k_ELine < k_SLine)
            {
                return false;
            }
            if (k_TargetLine < k_SLine || k_TargetLine > k_ELine)
            {
                return false;
            }
            const size_t k_Width = k_ELine - k_SLine + 1;
            if (k_Width <= bestSpanLines)
            {
                bestSpanLines = k_Width;
                slice.m_Enclosing.m_Kind = kind;
                slice.m_Enclosing.m_Name = name;
                slice.m_Enclosing.m_Signature = sig;
                slice.m_Enclosing.m_File = k_DisplayFile;
                slice.m_Enclosing.m_StartLine = k_SLine;
                slice.m_Enclosing.m_EndLine = k_ELine;
                slice.m_Enclosing.m_Snippet = SliceLinesText(k_Lines, k_SLine, k_ELine);
                slice.m_Enclosing.m_IsTest = isTest;
                enclosingKey = selfKey;
                return true;
            }
            return false;
        };

        const Function* bestFn = nullptr;
        const Structure* bestStruct = nullptr;
        const Enumeration* bestEnum = nullptr;
        const Interface* bestIface = nullptr;
        const TypeAlias* bestAlias = nullptr;
        const Constant* bestConst = nullptr;
        const GlobalDeclaration* bestGlobal = nullptr;

        for (const auto& fn : uMod.m_Functions)
        {
            if (fn.m_Instance || fn.m_DefaultBodyTemplate || fn.m_Closure || fn.m_Placeholder)
            {
                continue;
            }
            size_t startB = fn.m_Span.m_Start;
            size_t endB = fn.m_Span.m_End;
            if (fn.m_Body != nullptr && fn.m_Body->m_Span.m_End > endB)
            {
                endB = fn.m_Body->m_Span.m_End;
            }
            if (fn.m_Body != nullptr && fn.m_Body->m_Span.m_Start < startB && fn.m_Body->m_Span.m_End > 0)
            {
                startB = fn.m_Body->m_Span.m_Start;
            }
            std::optional<std::string> failsOpt;
            const std::string k_Sig = FormatFnContractSignature(fn, uSrc.m_Text, failsOpt);
            const std::string k_Key = fn.m_LinkName.empty() ? (uMod.m_Name + "::" + fn.m_Name) : fn.m_LinkName;
            if (k_ConsiderRange(startB, endB, fn.m_Test ? "test" : "fn", fn.m_Name, k_Sig, fn.m_Test, k_Key))
            {
                bestFn = &fn;
                bestStruct = nullptr;
                bestEnum = nullptr;
                bestIface = nullptr;
                bestAlias = nullptr;
                bestConst = nullptr;
                bestGlobal = nullptr;
            }
        }
        for (const auto& st : uMod.m_Structures)
        {
            if (st.m_Closure != nullptr || st.m_AsyncFn != nullptr || st.m_Tuple || st.m_InstanceOf != nullptr)
            {
                continue;
            }
            if (k_ConsiderRange(st.m_Span.m_Start, st.m_Span.m_End, "struct", st.m_Name, FormatStructSignature(st),
                                false, st.m_Name))
            {
                bestFn = nullptr;
                bestStruct = &st;
                bestEnum = nullptr;
                bestIface = nullptr;
                bestAlias = nullptr;
                bestConst = nullptr;
                bestGlobal = nullptr;
            }
        }
        for (const auto& en : uMod.m_Enumerations)
        {
            if (en.m_InstanceOf != nullptr)
            {
                continue;
            }
            if (k_ConsiderRange(en.m_Span.m_Start, en.m_Span.m_End, "enum", en.m_Name, FormatEnumSignature(en), false,
                                en.m_Name))
            {
                bestFn = nullptr;
                bestStruct = nullptr;
                bestEnum = &en;
                bestIface = nullptr;
                bestAlias = nullptr;
                bestConst = nullptr;
                bestGlobal = nullptr;
            }
        }
        for (const auto& iface : uMod.m_Interfaces)
        {
            if (k_ConsiderRange(iface.m_Span.m_Start, iface.m_Span.m_End, "interface", iface.m_Name,
                                FormatInterfaceSignature(iface, uSrc.m_Text), false, iface.m_Name))
            {
                bestFn = nullptr;
                bestStruct = nullptr;
                bestEnum = nullptr;
                bestIface = &iface;
                bestAlias = nullptr;
                bestConst = nullptr;
                bestGlobal = nullptr;
            }
        }
        for (const auto& al : uMod.m_Aliases)
        {
            if (bestSpanLines == std::numeric_limits<size_t>::max())
            {
                const std::string k_Sig = (al.m_PublicSymbol ? "pub " : "") + std::string("type ") + al.m_Name + " = " +
                                          DisplayType(al.m_Target);
                if (k_ConsiderRange(al.m_Span.m_Start, al.m_Span.m_End, "type", al.m_Name, k_Sig, false, al.m_Name))
                {
                    bestAlias = &al;
                }
            }
        }
        for (const auto& c : uMod.m_Constants)
        {
            if (bestSpanLines == std::numeric_limits<size_t>::max() && !c.m_Placeholder)
            {
                const std::string k_Sig =
                    (c.m_PublicSymbol ? "pub " : "") + std::string("const ") + c.m_Name + ": " + DisplayType(c.m_Type);
                if (k_ConsiderRange(c.m_Span.m_Start, c.m_Span.m_End, "const", c.m_Name, k_Sig, false, c.m_Name))
                {
                    bestConst = &c;
                }
            }
        }
        for (const auto& g : uMod.m_Globals)
        {
            if (bestSpanLines == std::numeric_limits<size_t>::max())
            {
                const std::string k_Sig =
                    (g.m_PublicSymbol ? "pub " : "") + std::string(g.m_IsStatic ? "static " : "let ") + g.m_Name;
                if (k_ConsiderRange(g.m_Span.m_Start, g.m_Span.m_End, "global", g.m_Name, k_Sig, false, g.m_Name))
                {
                    bestGlobal = &g;
                }
            }
        }

        // Collect direct references inside the enclosing item.
        if (bestFn != nullptr)
        {
            for (const auto& p : bestFn->m_Parameters)
            {
                CollectTypeRefs(p.m_Type, 0, typeRefs);
            }
            CollectTypeRefs(bestFn->m_Result, 0, typeRefs);
            CollectRefsFromStmt(uSrc, k_TargetLine, bestFn->m_Body.Get(), fnLinkRefs, fnNameRefs, typeRefs);
        }
        else if (bestStruct != nullptr)
        {
            for (const auto& f : bestStruct->m_Fields)
            {
                CollectTypeRefs(f.m_Type, 0, typeRefs);
            }
        }
        else if (bestEnum != nullptr)
        {
            for (const auto& v : bestEnum->m_Variants)
            {
                for (const auto& f : v.m_Fields)
                {
                    CollectTypeRefs(f.m_Type, 0, typeRefs);
                }
            }
        }
        else if (bestIface != nullptr)
        {
            for (const auto& req : bestIface->m_Requirements)
            {
                for (const auto& p : req.m_Parameters)
                {
                    CollectTypeRefs(p.m_Type, 0, typeRefs);
                }
                CollectTypeRefs(req.m_Result, 0, typeRefs);
            }
        }
        else if (bestAlias != nullptr)
        {
            CollectTypeRefs(bestAlias->m_Target, 0, typeRefs);
        }
        else if (bestConst != nullptr)
        {
            CollectTypeRefs(bestConst->m_Type, 0, typeRefs);
            CollectRefsFromExpr(uSrc, k_TargetLine, bestConst->m_Expr.Get(), fnLinkRefs, fnNameRefs, typeRefs);
        }
        else if (bestGlobal != nullptr)
        {
            CollectTypeRefs(bestGlobal->m_Type, 0, typeRefs);
            CollectRefsFromExpr(uSrc, k_TargetLine, bestGlobal->m_Initializer.Get(), fnLinkRefs, fnNameRefs, typeRefs);
        }
    }

    if (slice.m_Enclosing.m_Kind.empty())
    {
        const size_t k_WinStart = k_TargetLine > 15 ? (k_TargetLine - 15) : 1;
        const size_t k_WinEnd = std::min<size_t>(std::max<size_t>(1, k_Lines.size()), k_TargetLine + 15);
        slice.m_Enclosing.m_Kind = "snippet";
        slice.m_Enclosing.m_Name = spec.m_FilePath.filename().generic_string();
        slice.m_Enclosing.m_Signature = {};
        slice.m_Enclosing.m_File = k_DisplayFile;
        slice.m_Enclosing.m_StartLine = k_WinStart;
        slice.m_Enclosing.m_EndLine = k_WinEnd;
        slice.m_Enclosing.m_Snippet = SliceLinesText(k_Lines, k_WinStart, k_WinEnd);
    }

    // 2. Resolve directly referenced contracts across all loaded units in program.
    std::unordered_set<std::string> emittedContracts;
    const auto k_PushContract = [&](ReferencedContract rc)
    {
        const std::string k_DedupKey = rc.m_Kind + "|" + rc.m_ImportPath + "|" + rc.m_Name;
        if (!emittedContracts.insert(k_DedupKey).second)
        {
            return;
        }
        slice.m_Contracts.push_back(std::move(rc));
    };

    for (size_t ui = 0; ui < program.m_Units.size(); ++ui)
    {
        if (program.m_Units[ui] == nullptr || program.m_Units[ui]->m_Source == nullptr ||
            program.m_Units[ui]->m_Module.m_Inactive)
        {
            continue;
        }
        const Unit& u = *program.m_Units[ui];
        const Source& uSrc = *u.m_Source;
        const Module& uMod = u.m_Module;
        const bool k_IsLocal = (ui == 0);
        const std::string k_ModDisplay = Doc::SpellModule(uMod.m_Name);
        const std::string k_UnitFile = RelativeDisplayPath(Fs::path(uSrc.m_Path), baseRoot);

        for (const auto& fn : uMod.m_Functions)
        {
            if (fn.m_Instance || fn.m_DefaultBodyTemplate || fn.m_Closure || fn.m_Placeholder)
            {
                continue;
            }
            const std::string k_SelfKey = fn.m_LinkName.empty() ? (uMod.m_Name + "::" + fn.m_Name) : fn.m_LinkName;
            if (k_IsLocal && k_SelfKey == enclosingKey)
            {
                continue;
            }
            const RefUsage* usage = nullptr;
            if (!fn.m_LinkName.empty())
            {
                if (const auto k_It = fnLinkRefs.find(fn.m_LinkName); k_It != fnLinkRefs.end())
                {
                    usage = &k_It->second;
                }
            }
            if (usage == nullptr)
            {
                if (const auto k_It = fnNameRefs.find(fn.m_Name); k_It != fnNameRefs.end())
                {
                    usage = &k_It->second;
                }
            }
            if (usage == nullptr)
            {
                continue;
            }
            std::optional<std::string> failsOpt;
            const std::string k_Sig = FormatFnContractSignature(fn, uSrc.m_Text, failsOpt);
            const auto [k_Line, k_Col] = uSrc.Position(fn.m_Span.m_Start);
            (void)k_Col;
            ReferencedContract rc;
            rc.m_Kind = "fn";
            rc.m_Name = fn.m_Name;
            rc.m_Signature = k_Sig;
            rc.m_Fails = std::move(failsOpt);
            rc.m_ImportPath = k_ModDisplay.empty() ? fn.m_Name : (k_ModDisplay + "::" + fn.m_Name);
            rc.m_File = k_UnitFile;
            rc.m_Line = k_Line > 0 ? k_Line : 1;
            rc.m_Distance = usage->m_MinDistance;
            rc.m_Frequency = usage->m_Frequency;
            rc.m_IsLocal = k_IsLocal;
            k_PushContract(std::move(rc));
        }

        const auto k_MatchTypeUsage = [&](const std::string& fullName) -> const RefUsage*
        {
            if (const auto k_It = typeRefs.find(fullName); k_It != typeRefs.end())
            {
                return &k_It->second;
            }
            const std::string_view k_Short = ShortNameOf(fullName);
            if (const auto k_It = typeRefs.find(std::string(k_Short)); k_It != typeRefs.end())
            {
                return &k_It->second;
            }
            return nullptr;
        };

        for (const auto& st : uMod.m_Structures)
        {
            if (st.m_Closure != nullptr || st.m_AsyncFn != nullptr || st.m_Tuple || st.m_InstanceOf != nullptr)
            {
                continue;
            }
            if (k_IsLocal && st.m_Name == enclosingKey)
            {
                continue;
            }
            const RefUsage* usage = k_MatchTypeUsage(st.m_Name);
            if (usage == nullptr)
            {
                continue;
            }
            const auto [k_Line, k_Col] = uSrc.Position(st.m_Span.m_Start);
            (void)k_Col;
            ReferencedContract rc;
            rc.m_Kind = "struct";
            rc.m_Name = std::string(ShortNameOf(st.m_Name));
            rc.m_Signature = FormatStructSignature(st);
            rc.m_ImportPath = k_ModDisplay.empty() ? rc.m_Name : (k_ModDisplay + "::" + rc.m_Name);
            rc.m_File = k_UnitFile;
            rc.m_Line = k_Line > 0 ? k_Line : 1;
            rc.m_Distance = usage->m_MinDistance;
            rc.m_Frequency = usage->m_Frequency;
            rc.m_IsLocal = k_IsLocal;
            k_PushContract(std::move(rc));
        }

        for (const auto& en : uMod.m_Enumerations)
        {
            if (en.m_InstanceOf != nullptr)
            {
                continue;
            }
            if (k_IsLocal && en.m_Name == enclosingKey)
            {
                continue;
            }
            const RefUsage* usage = k_MatchTypeUsage(en.m_Name);
            if (usage == nullptr)
            {
                continue;
            }
            const auto [k_Line, k_Col] = uSrc.Position(en.m_Span.m_Start);
            (void)k_Col;
            ReferencedContract rc;
            rc.m_Kind = "enum";
            rc.m_Name = std::string(ShortNameOf(en.m_Name));
            rc.m_Signature = FormatEnumSignature(en);
            rc.m_ImportPath = k_ModDisplay.empty() ? rc.m_Name : (k_ModDisplay + "::" + rc.m_Name);
            rc.m_File = k_UnitFile;
            rc.m_Line = k_Line > 0 ? k_Line : 1;
            rc.m_Distance = usage->m_MinDistance;
            rc.m_Frequency = usage->m_Frequency;
            rc.m_IsLocal = k_IsLocal;
            k_PushContract(std::move(rc));
        }

        for (const auto& iface : uMod.m_Interfaces)
        {
            if (k_IsLocal && iface.m_Name == enclosingKey)
            {
                continue;
            }
            const RefUsage* usage = k_MatchTypeUsage(iface.m_Name);
            if (usage == nullptr)
            {
                continue;
            }
            const auto [k_Line, k_Col] = uSrc.Position(iface.m_Span.m_Start);
            (void)k_Col;
            ReferencedContract rc;
            rc.m_Kind = "interface";
            rc.m_Name = std::string(ShortNameOf(iface.m_Name));
            rc.m_Signature = FormatInterfaceSignature(iface, uSrc.m_Text);
            rc.m_ImportPath = k_ModDisplay.empty() ? rc.m_Name : (k_ModDisplay + "::" + rc.m_Name);
            rc.m_File = k_UnitFile;
            rc.m_Line = k_Line > 0 ? k_Line : 1;
            rc.m_Distance = usage->m_MinDistance;
            rc.m_Frequency = usage->m_Frequency;
            rc.m_IsLocal = k_IsLocal;
            k_PushContract(std::move(rc));
        }

        for (const auto& al : uMod.m_Aliases)
        {
            if (k_IsLocal && al.m_Name == enclosingKey)
            {
                continue;
            }
            const RefUsage* usage = k_MatchTypeUsage(al.m_Name);
            if (usage == nullptr)
            {
                continue;
            }
            const auto [k_Line, k_Col] = uSrc.Position(al.m_Span.m_Start);
            (void)k_Col;
            ReferencedContract rc;
            rc.m_Kind = "type";
            rc.m_Name = al.m_Name;
            rc.m_Signature =
                (al.m_PublicSymbol ? "pub " : "") + std::string("type ") + al.m_Name + " = " + DisplayType(al.m_Target);
            rc.m_ImportPath = k_ModDisplay.empty() ? al.m_Name : (k_ModDisplay + "::" + al.m_Name);
            rc.m_File = k_UnitFile;
            rc.m_Line = k_Line > 0 ? k_Line : 1;
            rc.m_Distance = usage->m_MinDistance;
            rc.m_Frequency = usage->m_Frequency;
            rc.m_IsLocal = k_IsLocal;
            k_PushContract(std::move(rc));
        }
    }

    std::sort(slice.m_Contracts.begin(), slice.m_Contracts.end(),
              [](const ReferencedContract& a, const ReferencedContract& b)
              {
                  if (a.m_Distance != b.m_Distance)
                  {
                      return a.m_Distance < b.m_Distance;
                  }
                  if (a.m_Frequency != b.m_Frequency)
                  {
                      return a.m_Frequency > b.m_Frequency;
                  }
                  if (a.m_IsLocal != b.m_IsLocal)
                  {
                      return a.m_IsLocal > b.m_IsLocal;
                  }
                  return std::tie(a.m_ImportPath, a.m_Name) < std::tie(b.m_ImportPath, b.m_Name);
              });

    // 3. Collect active diagnostics (errors + warnings) on target file.
    const auto k_AppendDiags = [&](const Source& src, const std::vector<Diagnostic>& list, const std::string& severity)
    {
        for (const auto& d : list)
        {
            size_t line = 1;
            size_t col = 1;
            if (d.m_Location.has_value())
            {
                line = d.m_Location->m_Start.first;
                col = d.m_Location->m_Start.second;
            }
            else
            {
                const auto [k_L, k_C] = src.Position(d.m_Span.m_Start);
                line = k_L;
                col = k_C;
            }
            slice.m_Diagnostics.push_back(ContextDiagnostic{severity, d.m_Code, d.m_Message, line, col});
        }
    };

    const Source& diagSrc =
        (targetUnit != nullptr && targetUnit->m_Source != nullptr) ? *targetUnit->m_Source : targetSrc;
    k_AppendDiags(diagSrc, diagSrc.m_Diagnostics, "error");
    k_AppendDiags(diagSrc, diagSrc.m_Warnings, "warning");
    std::sort(slice.m_Diagnostics.begin(), slice.m_Diagnostics.end(),
              [k_TargetLine](const ContextDiagnostic& a, const ContextDiagnostic& b)
              {
                  const bool k_AErr = (a.m_Severity == "error");
                  const bool k_BErr = (b.m_Severity == "error");
                  if (k_AErr != k_BErr)
                  {
                      return k_AErr > k_BErr;
                  }
                  const size_t k_ADist = LineDistance(a.m_Line, k_TargetLine);
                  const size_t k_BDist = LineDistance(b.m_Line, k_TargetLine);
                  if (k_ADist != k_BDist)
                  {
                      return k_ADist < k_BDist;
                  }
                  return std::tie(a.m_Line, a.m_Column, a.m_Code, a.m_Message) <
                         std::tie(b.m_Line, b.m_Column, b.m_Code, b.m_Message);
              });

    // 4. Minimal verification command.
    const bool k_IsTestFile = k_DisplayFile.starts_with("tests/") || k_DisplayFile.find("/tests/") != std::string::npos;
    if (pkgSnap.has_value() && (slice.m_Enclosing.m_IsTest || k_IsTestFile))
    {
        const std::string k_ModName = (targetUnit != nullptr && !targetUnit->m_Module.m_Name.empty())
                                          ? Doc::SpellModule(targetUnit->m_Module.m_Name)
                                          : spec.m_FilePath.stem().generic_string();
        slice.m_VerificationCommand = "agni test " + k_ModName;
    }
    else if (pkgSnap.has_value() && !pkgSnap->m_ManifestRelPath.empty() && pkgSnap->m_ManifestRelPath != "agni.toml")
    {
        slice.m_VerificationCommand = "agni check --manifest-path " + pkgSnap->m_ManifestRelPath;
    }
    else
    {
        slice.m_VerificationCommand = "agni check " + k_DisplayFile;
    }

    // 5. Enforce strict token budget.
    const ContextFormat k_EmitFmt = args.m_FormatExplicit ? args.m_ContextFormat : ContextFormat::Markdown;
    const std::string k_Output = EnforceTokenBudget(slice, k_EmitFmt, k_TargetLine);
    std::cout << k_Output << '\n';
    return 0;
}

} // namespace

auto RunContext(int argc, const char* const* argv, const CommandContext& ctx) -> int
{
    const OutputFormat k_InitialFormat = WantsJsonFormat(argc, argv) ? OutputFormat::Json : OutputFormat::Text;
    const ToolchainInfo k_Toolchain = MakeToolchainInfo(ctx.m_BuildId);

    ContextArgs args;
    const auto k_ParseErr = ParseContextArgs(argc, argv, args);
    if (k_ParseErr.has_value())
    {
        const OutputFormat k_ErrFormat = k_InitialFormat == OutputFormat::Json ? OutputFormat::Json : args.m_Format;
        return EmitError("context", k_ErrFormat, k_Toolchain, MakeSelectionInfoFromArgs(args), *k_ParseErr, 2);
    }

    if (args.m_Help)
    {
        PrintContextUsage();
        return 0;
    }

    if (args.m_For.has_value())
    {
        return RunContextForTarget(args, k_Toolchain);
    }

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

    const ProjectSnapshot k_Snap = InspectProjectReadOnly(opts);
    const SelectionInfo k_Sel = MakeSelectionInfo(k_Snap);

    if (k_Snap.m_Kind == ProjectSnapshot::Kind::Error)
    {
        const QueryError k_Err =
            k_Snap.m_Error.has_value()
                ? *k_Snap.m_Error
                : QueryError{"project_error", "failed to inspect project context", std::nullopt, {}, {}};
        const int k_ExitCode = k_Err.m_Code == "invalid_arguments" ? 2 : 1;
        return EmitError("context", args.m_Format, k_Toolchain, k_Sel, k_Err, k_ExitCode);
    }

    if (args.m_Format == OutputFormat::Json)
    {
        const QueryStatus k_Status = k_Snap.m_Status == QueryStatus::Partial ? QueryStatus::Partial : QueryStatus::Ok;
        auto data = BuildContextJsonData(k_Toolchain, k_Snap);
        const auto k_Env =
            BuildEnvelope("context", k_Status, k_Toolchain, k_Sel, std::move(data), k_Snap.m_Warnings, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    PrintContextText(k_Toolchain, k_Snap);
    return 0;
}

} // namespace Agni::Query

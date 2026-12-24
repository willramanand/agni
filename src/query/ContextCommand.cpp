#include "query/ContextCommand.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "protocol/Json.hpp"
#include "query/ProjectQuery.hpp"
#include "query/QueryJson.hpp"
#include "query/QueryTypes.hpp"

namespace Agni::Query
{
namespace
{

constexpr std::string_view k_LanguageVersion = "0.2-draft";
constexpr std::array<std::string_view, 2> k_DiagnosticSchemas = {"1.1", "1.2"};
constexpr std::array<std::string_view, 6> k_QueryCommands = {"guide", "examples", "explain",
                                                             "api",   "search",   "context"};

struct ContextArgs
{
    bool m_Help = false;
    bool m_Release = false;
    bool m_Locked = false;
    bool m_AllFeatures = false;
    bool m_NoDefaultFeatures = false;
    bool m_Offline = false;
    OutputFormat m_Format = OutputFormat::Text;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_Profile;
    std::vector<std::string> m_Features;
};

auto IsValidLanguageFlag(std::string_view value) -> bool
{
    return value == "2026" || value == "legacy";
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
              << "                    [--locked] [--format text|json] [--offline]\n";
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

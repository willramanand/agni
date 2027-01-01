#include "query/ExamplesCommand.hpp"

#include "protocol/Json.hpp"
#include "query/Bundle.hpp"
#include "query/LanguageSelect.hpp"
#include "query/QueryJson.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::Query
{
namespace
{

constexpr size_t k_MaxCandidates = 5;
constexpr size_t k_MaxEditDistance = 3;

struct ExamplesArgs
{
    bool m_Help = false;
    bool m_Negative = false;
    bool m_Offline = false;
    bool m_HasLimit = false;
    bool m_HasOffset = false;
    size_t m_Limit = k_DefaultLimit;
    size_t m_Offset = 0;
    OutputFormat m_Format = OutputFormat::Text;
    std::optional<std::string> m_Topic;
    std::optional<std::string> m_Id;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_ManifestPath;
};

struct CandidateScore
{
    int m_Rank = 0;
    size_t m_Distance = 0;
    std::string m_Id;
};

struct MatchedExample
{
    int m_Score = 0;
    std::string m_Id;
    const Protocol::Json* m_Item = nullptr;
};

auto ToLowerAscii(std::string_view input) -> std::string
{
    std::string out;
    out.reserve(input.size());
    for (const char k_Ch : input)
    {
        const auto k_Unsigned = static_cast<unsigned char>(k_Ch);
        out.push_back(static_cast<char>(std::tolower(k_Unsigned)));
    }
    return out;
}

auto BoundedLevenshtein(std::string_view lhs, std::string_view rhs, size_t maxDist) -> size_t
{
    const size_t k_M = lhs.size();
    const size_t k_N = rhs.size();
    const size_t k_Diff = k_M > k_N ? k_M - k_N : k_N - k_M;
    if (k_Diff > maxDist)
    {
        return maxDist + 1;
    }

    std::vector<size_t> prev(k_N + 1);
    std::vector<size_t> curr(k_N + 1);
    for (size_t j = 0; j <= k_N; ++j)
    {
        prev[j] = j;
    }

    for (size_t i = 1; i <= k_M; ++i)
    {
        curr[0] = i;
        size_t rowMin = curr[0];
        for (size_t j = 1; j <= k_N; ++j)
        {
            const size_t k_Cost = lhs[i - 1] == rhs[j - 1] ? 0 : 1;
            const size_t k_Delete = prev[j] + 1;
            const size_t k_Insert = curr[j - 1] + 1;
            const size_t k_Sub = prev[j - 1] + k_Cost;
            const size_t k_Best = std::min(k_Delete, std::min(k_Insert, k_Sub));
            curr[j] = k_Best;
            rowMin = std::min(rowMin, k_Best);
        }
        if (rowMin > maxDist)
        {
            return maxDist + 1;
        }
        std::swap(prev, curr);
    }

    return prev[k_N];
}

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
        if (index + 1 >= argc)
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

auto MakeSelectionInfo(const ModeSelection& modeSel) -> SelectionInfo
{
    SelectionInfo sel;
    sel.m_Language = modeSel.m_ModeName;
    sel.m_LanguageSource = modeSel.m_Source;
    if (!modeSel.m_Target.empty())
    {
        sel.m_Target = modeSel.m_Target;
    }
    sel.m_ManifestPath = modeSel.m_ManifestPath;
    return sel;
}

auto MakeSelectionInfoFromArgs(const ExamplesArgs& args) -> SelectionInfo
{
    SelectionInfo sel;
    sel.m_Language = args.m_Language;
    sel.m_Target = args.m_Target;
    sel.m_ManifestPath = args.m_ManifestPath;
    return sel;
}

void PrintExamplesUsage()
{
    std::cout << "usage: agni examples [TOPIC | --topic TOPIC] [--id ID] [--negative] [--language 2026|legacy]\n"
              << "                     [--target T] [--manifest-path PATH] [--limit N] [--offset N]\n"
              << "                     [--format text|json] [--offline]\n";
}

auto ParseExamplesArgs(int argc, const char* const* argv, ExamplesArgs& args) -> std::optional<QueryError>
{
    std::optional<std::string> formatStr;
    std::optional<std::string> limitStr;
    std::optional<std::string> offsetStr;

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        std::string errMsg;
        if (k_Arg == "--help" || k_Arg == "-h")
        {
            args.m_Help = true;
            return std::nullopt;
        }
        if (k_Arg == "--negative")
        {
            args.m_Negative = true;
        }
        else if (k_Arg == "--offline")
        {
            args.m_Offline = true;
        }
        else if (MatchesFlag(k_Arg, "--id"))
        {
            if (!ReadFlagValue(argc, argv, i, "--id", args.m_Id, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--topic"))
        {
            if (!ReadFlagValue(argc, argv, i, "--topic", args.m_Topic, errMsg))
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
        else if (MatchesFlag(k_Arg, "--manifest-path"))
        {
            if (!ReadFlagValue(argc, argv, i, "--manifest-path", args.m_ManifestPath, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
        }
        else if (MatchesFlag(k_Arg, "--limit"))
        {
            if (!ReadFlagValue(argc, argv, i, "--limit", limitStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
            args.m_HasLimit = true;
        }
        else if (MatchesFlag(k_Arg, "--offset"))
        {
            if (!ReadFlagValue(argc, argv, i, "--offset", offsetStr, errMsg))
            {
                return QueryError{"invalid_arguments", errMsg, std::nullopt, {}, {}};
            }
            args.m_HasOffset = true;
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
            if (args.m_Topic.has_value())
            {
                return QueryError{"invalid_arguments", "expected at most one topic argument", std::nullopt, {}, {}};
            }
            args.m_Topic = std::string(k_Arg);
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

    if (args.m_Id.has_value())
    {
        if (args.m_Id->empty() || args.m_Id->size() > k_MaxQueryLength)
        {
            return QueryError{"invalid_arguments", "--id must be between 1 and 256 bytes", std::nullopt, {}, {}};
        }
        if (args.m_Topic.has_value())
        {
            return QueryError{"invalid_arguments", "--id cannot be combined with a topic", std::nullopt, {}, {}};
        }
        if (args.m_HasLimit || args.m_HasOffset)
        {
            return QueryError{
                "invalid_arguments", "--id cannot be combined with --limit or --offset", std::nullopt, {}, {}};
        }
    }

    if (args.m_Topic.has_value() && (args.m_Topic->empty() || args.m_Topic->size() > k_MaxQueryLength))
    {
        return QueryError{"invalid_arguments", "topic must be between 1 and 256 bytes", std::nullopt, {}, {}};
    }

    if (limitStr.has_value())
    {
        const auto k_Parsed = ParseUnsignedSize(*limitStr);
        if (!k_Parsed.has_value() || *k_Parsed < 1 || *k_Parsed > k_MaxLimit)
        {
            return QueryError{"invalid_arguments", "--limit must be an integer between 1 and 50", std::nullopt, {}, {}};
        }
        args.m_Limit = *k_Parsed;
    }

    if (offsetStr.has_value())
    {
        const auto k_Parsed = ParseUnsignedSize(*offsetStr);
        if (!k_Parsed.has_value() || *k_Parsed > static_cast<size_t>(std::numeric_limits<int64_t>::max()))
        {
            return QueryError{"invalid_arguments", "--offset must be a non-negative integer", std::nullopt, {}, {}};
        }
        args.m_Offset = *k_Parsed;
    }

    return std::nullopt;
}

auto StringAtOrEmpty(const Protocol::Json& obj, std::string_view key) -> std::string
{
    const auto* val = obj.StringAt(key);
    return val != nullptr ? *val : std::string{};
}

auto CopyStringArray(const Protocol::Json* value) -> Protocol::Json
{
    auto arr = Protocol::Json::Array();
    if (value != nullptr && value->IsArray())
    {
        for (const auto& item : value->Items())
        {
            if (item.IsString())
            {
                arr.Push(Protocol::Json::String(item.Text()));
            }
        }
    }
    return arr;
}

auto MatchesTarget(const Protocol::Json& item, std::string_view activeTarget) -> bool
{
    const auto* targets = item.Get("targets");
    if (targets == nullptr || !targets->IsArray() || targets->Items().empty())
    {
        return true;
    }
    for (const auto& entry : targets->Items())
    {
        if (entry.IsString() && (entry.Text() == "*" || entry.Text() == activeTarget))
        {
            return true;
        }
    }
    return false;
}

auto ResolveGuideAlias(const Protocol::Json& guideJson, std::string_view lowerTopic) -> std::optional<std::string>
{
    if (!guideJson.IsObject())
    {
        return std::nullopt;
    }
    const auto* aliases = guideJson.Get("aliases");
    if (aliases == nullptr || !aliases->IsObject())
    {
        return std::nullopt;
    }
    for (const auto& [k_AliasKey, k_TargetVal] : aliases->Members())
    {
        if (k_TargetVal.IsString() && ToLowerAscii(k_AliasKey) == lowerTopic)
        {
            return ToLowerAscii(k_TargetVal.Text());
        }
    }
    return std::nullopt;
}

auto GetExamplesArray(const Protocol::Json& examplesJson) -> const Protocol::Json*
{
    if (const auto* arr = examplesJson.Get("examples"); arr != nullptr && arr->IsArray())
    {
        return arr;
    }
    if (const auto* arr = examplesJson.Get("items"); arr != nullptr && arr->IsArray())
    {
        return arr;
    }
    return nullptr;
}

auto FindNearestExampleIds(const Protocol::Json& examplesJson, std::string_view query) -> std::vector<std::string>
{
    const std::string k_LowerQuery = ToLowerAscii(query);
    std::vector<CandidateScore> scored;
    const auto* items = GetExamplesArray(examplesJson);
    if (items == nullptr)
    {
        return {};
    }

    for (const auto& item : items->Items())
    {
        const auto* idVal = item.StringAt("id");
        if (idVal == nullptr)
        {
            continue;
        }
        const std::string k_LowerId = ToLowerAscii(*idVal);
        const bool k_IsSub = !k_LowerQuery.empty() && (k_LowerId.find(k_LowerQuery) != std::string::npos ||
                                                       k_LowerQuery.find(k_LowerId) != std::string::npos);
        const size_t k_Dist = BoundedLevenshtein(k_LowerQuery, k_LowerId, k_MaxEditDistance);
        if (!k_IsSub && k_Dist > k_MaxEditDistance)
        {
            continue;
        }
        scored.push_back(CandidateScore{k_IsSub ? 0 : 1, k_Dist, *idVal});
    }

    std::sort(scored.begin(), scored.end(),
              [](const CandidateScore& a, const CandidateScore& b)
              {
                  if (a.m_Rank != b.m_Rank)
                  {
                      return a.m_Rank < b.m_Rank;
                  }
                  if (a.m_Distance != b.m_Distance)
                  {
                      return a.m_Distance < b.m_Distance;
                  }
                  return a.m_Id < b.m_Id;
              });

    std::vector<std::string> out;
    for (const auto& entry : scored)
    {
        out.push_back(entry.m_Id);
        if (out.size() >= k_MaxCandidates)
        {
            break;
        }
    }
    return out;
}

auto CopyJsonValue(const Protocol::Json& value) -> Protocol::Json
{
    switch (value.GetKind())
    {
    case Protocol::Json::Kind::Null:
        return Protocol::Json{};
    case Protocol::Json::Kind::Boolean:
        return Protocol::Json::Boolean(value.AsBoolean());
    case Protocol::Json::Kind::Number:
        if (const auto k_Int = value.Integer(); k_Int.has_value())
        {
            return Protocol::Json::Number(*k_Int);
        }
        return Protocol::Json::String(value.Text());
    case Protocol::Json::Kind::String:
        return Protocol::Json::String(value.Text());
    case Protocol::Json::Kind::Array:
    {
        auto arr = Protocol::Json::Array();
        for (const auto& elem : value.Items())
        {
            arr.Push(CopyJsonValue(elem));
        }
        return arr;
    }
    case Protocol::Json::Kind::Object:
    {
        auto obj = Protocol::Json::Object();
        for (const auto& [k_Key, k_Val] : value.Members())
        {
            obj.Set(k_Key, CopyJsonValue(k_Val));
        }
        return obj;
    }
    }
    return Protocol::Json{};
}

auto BuildFullExampleJson(const Protocol::Json& item) -> Protocol::Json
{
    auto out = Protocol::Json::Object();
    out.Set("id", Protocol::Json::String(StringAtOrEmpty(item, "id")));
    out.Set("title", Protocol::Json::String(StringAtOrEmpty(item, "title")));
    out.Set("topics", CopyStringArray(item.Get("topics")));
    out.Set("symbol_ids", CopyStringArray(item.Get("symbol_ids")));
    out.Set("source_anchor", Protocol::Json::String(StringAtOrEmpty(item, "source_anchor")));
    out.Set("language_mode", Protocol::Json::String(StringAtOrEmpty(item, "language_mode")));
    out.Set("verification_mode", Protocol::Json::String(StringAtOrEmpty(item, "verification_mode")));
    if (const auto* expRes = item.Get("expected_result"); expRes != nullptr)
    {
        out.Set("expected_result", CopyJsonValue(*expRes));
    }
    else
    {
        out.Set("expected_result", Protocol::Json{});
    }
    if (const auto* cp = item.StringAt("counterpart_id"); cp != nullptr)
    {
        out.Set("counterpart_id", Protocol::Json::String(*cp));
    }
    else
    {
        out.Set("counterpart_id", Protocol::Json{});
    }
    out.Set("prerequisites", CopyStringArray(item.Get("prerequisites")));
    out.Set("targets", CopyStringArray(item.Get("targets")));
    out.Set("sha256", Protocol::Json::String(StringAtOrEmpty(item, "sha256")));
    out.Set("entry_file", Protocol::Json::String(StringAtOrEmpty(item, "entry_file")));

    auto filesOut = Protocol::Json::Array();
    if (const auto* files = item.Get("files"); files != nullptr && files->IsArray())
    {
        for (const auto& file : files->Items())
        {
            if (!file.IsObject())
            {
                continue;
            }
            auto fileObj = Protocol::Json::Object();
            fileObj.Set("name", Protocol::Json::String(StringAtOrEmpty(file, "name")));
            fileObj.Set("content", Protocol::Json::String(StringAtOrEmpty(file, "content")));
            filesOut.Push(std::move(fileObj));
        }
    }
    out.Set("files", std::move(filesOut));
    return out;
}

auto BuildSummaryExampleJson(const Protocol::Json& item) -> Protocol::Json
{
    auto out = Protocol::Json::Object();
    out.Set("id", Protocol::Json::String(StringAtOrEmpty(item, "id")));
    out.Set("title", Protocol::Json::String(StringAtOrEmpty(item, "title")));
    out.Set("topics", CopyStringArray(item.Get("topics")));
    out.Set("language_mode", Protocol::Json::String(StringAtOrEmpty(item, "language_mode")));
    out.Set("verification_mode", Protocol::Json::String(StringAtOrEmpty(item, "verification_mode")));
    if (const auto* expRes = item.Get("expected_result"); expRes != nullptr)
    {
        out.Set("expected_result", CopyJsonValue(*expRes));
    }
    if (const auto* cp = item.StringAt("counterpart_id"); cp != nullptr)
    {
        out.Set("counterpart_id", Protocol::Json::String(*cp));
    }
    out.Set("targets", CopyStringArray(item.Get("targets")));
    out.Set("source_anchor", Protocol::Json::String(StringAtOrEmpty(item, "source_anchor")));
    out.Set("entry_file", Protocol::Json::String(StringAtOrEmpty(item, "entry_file")));
    out.Set("sha256", Protocol::Json::String(StringAtOrEmpty(item, "sha256")));
    return out;
}

auto HandleExampleById(const Protocol::Json& examplesJson, std::string_view idArg, OutputFormat format,
                       const ToolchainInfo& toolchain, const ModeSelection& modeSel, const SelectionInfo& sel) -> int
{
    const Protocol::Json* found = nullptr;
    if (const auto* items = GetExamplesArray(examplesJson); items != nullptr)
    {
        for (const auto& item : items->Items())
        {
            if (const auto* idVal = item.StringAt("id"); idVal != nullptr && *idVal == idArg)
            {
                found = &item;
                break;
            }
        }
    }

    if (found == nullptr)
    {
        auto candidates = FindNearestExampleIds(examplesJson, idArg);
        std::vector<std::string> nextArgv;
        if (!candidates.empty())
        {
            nextArgv = {"agni", "examples", "--id", candidates[0]};
        }
        QueryError err;
        err.m_Code = "not_found";
        err.m_Message = "unknown example id '" + SanitizeTerminalText(idArg) + "'";
        err.m_Candidates = std::move(candidates);
        err.m_NextArgv = std::move(nextArgv);
        return EmitError("examples", format, toolchain, sel, err, 1);
    }

    std::vector<QueryWarning> warnings;
    const std::string k_ExLang = StringAtOrEmpty(*found, "language_mode");
    if (!k_ExLang.empty() && k_ExLang != modeSel.m_ModeName)
    {
        warnings.push_back(QueryWarning{
            "language_mode_mismatch", "example targets language mode '" + SanitizeTerminalText(k_ExLang) +
                                          "', active selection is '" + SanitizeTerminalText(modeSel.m_ModeName) + "'"});
    }
    if (!MatchesTarget(*found, modeSel.m_Target))
    {
        warnings.push_back(QueryWarning{"target_mismatch", "example does not list active target '" +
                                                               SanitizeTerminalText(modeSel.m_Target) + "'"});
    }

    if (format == OutputFormat::Json)
    {
        auto data = BuildFullExampleJson(*found);
        const auto k_Env =
            BuildEnvelope("examples", QueryStatus::Ok, toolchain, sel, std::move(data), warnings, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    const std::string k_Id = StringAtOrEmpty(*found, "id");
    const std::string k_Title = StringAtOrEmpty(*found, "title");
    const std::string k_Verify = StringAtOrEmpty(*found, "verification_mode");
    const std::string k_Anchor = StringAtOrEmpty(*found, "source_anchor");
    const std::string k_Entry = StringAtOrEmpty(*found, "entry_file");
    const std::string k_Sha = StringAtOrEmpty(*found, "sha256");

    std::cout << SanitizeTerminalText(k_Id) << ": " << SanitizeTerminalText(k_Title) << '\n';
    std::cout << "  language_mode: " << SanitizeTerminalText(k_ExLang)
              << "  verification_mode: " << SanitizeTerminalText(k_Verify) << '\n';
    if (!k_Anchor.empty())
    {
        std::cout << "  source_anchor: " << SanitizeTerminalText(k_Anchor) << '\n';
    }
    if (!k_Entry.empty())
    {
        std::cout << "  entry_file: " << SanitizeTerminalText(k_Entry) << '\n';
    }
    if (!k_Sha.empty())
    {
        std::cout << "  sha256: " << SanitizeTerminalText(k_Sha) << '\n';
    }
    if (const auto* cp = found->StringAt("counterpart_id"); cp != nullptr && !cp->empty())
    {
        std::cout << "  counterpart_id: " << SanitizeTerminalText(*cp) << '\n';
    }
    if (const auto* expRes = found->Get("expected_result"); expRes != nullptr && !expRes->IsNull())
    {
        if (expRes->IsString())
        {
            std::cout << "  expected_result: " << SanitizeTerminalText(expRes->Text()) << '\n';
        }
        else
        {
            std::cout << "  expected_result: " << SanitizeTerminalText(expRes->Dump()) << '\n';
        }
    }
    for (const auto& warning : warnings)
    {
        std::cout << "  warning [" << SanitizeTerminalText(warning.m_Code)
                  << "]: " << SanitizeTerminalText(warning.m_Message) << '\n';
    }

    if (const auto* files = found->Get("files"); files != nullptr && files->IsArray())
    {
        for (const auto& file : files->Items())
        {
            if (!file.IsObject())
            {
                continue;
            }
            const std::string k_Name = StringAtOrEmpty(file, "name");
            const std::string k_Content = SanitizeTerminalText(StringAtOrEmpty(file, "content"));
            std::cout << "\n--- " << SanitizeTerminalText(k_Name) << " ---\n";
            std::cout.write(k_Content.data(), static_cast<std::streamsize>(k_Content.size()));
            if (k_Content.empty() || k_Content.back() != '\n')
            {
                std::cout << '\n';
            }
        }
    }
    return 0;
}

auto ScoreTokenMatch(const Protocol::Json& item, std::string_view lowerTopic,
                     const std::optional<std::string>& resolvedTopic) -> std::optional<int>
{
    const auto k_MatchesExact = [&](std::string_view candidate) -> bool
    {
        return candidate == lowerTopic || (resolvedTopic.has_value() && candidate == *resolvedTopic);
    };
    const auto k_MatchesPrefix = [&](std::string_view candidate) -> bool
    {
        return candidate.starts_with(lowerTopic) ||
               (resolvedTopic.has_value() && candidate.starts_with(*resolvedTopic));
    };
    const auto k_MatchesSub = [&](std::string_view candidate) -> bool
    {
        return candidate.find(lowerTopic) != std::string_view::npos ||
               (resolvedTopic.has_value() && candidate.find(*resolvedTopic) != std::string_view::npos);
    };

    std::optional<int> best;
    const auto k_UpdateBest = [&](int score)
    {
        if (!best.has_value() || score < *best)
        {
            best = score;
        }
    };

    if (const auto* topics = item.Get("topics"); topics != nullptr && topics->IsArray())
    {
        for (const auto& t : topics->Items())
        {
            if (!t.IsString())
            {
                continue;
            }
            const std::string k_Lower = ToLowerAscii(t.Text());
            if (k_MatchesExact(k_Lower))
            {
                k_UpdateBest(0);
            }
            else if (k_MatchesPrefix(k_Lower))
            {
                k_UpdateBest(1);
            }
            else if (k_MatchesSub(k_Lower))
            {
                k_UpdateBest(2);
            }
        }
    }

    const std::string k_LowerId = ToLowerAscii(StringAtOrEmpty(item, "id"));
    if (k_MatchesExact(k_LowerId))
    {
        k_UpdateBest(1);
    }
    else if (k_MatchesSub(k_LowerId))
    {
        k_UpdateBest(3);
    }

    const std::string k_LowerTitle = ToLowerAscii(StringAtOrEmpty(item, "title"));
    if (k_MatchesSub(k_LowerTitle))
    {
        k_UpdateBest(3);
    }

    return best;
}

auto HandleExamplesList(const LoadedBundle& bundle, const Protocol::Json& guideJson, const ExamplesArgs& args,
                        const ToolchainInfo& toolchain, const ModeSelection& modeSel, const SelectionInfo& sel) -> int
{
    const std::optional<std::string> k_LowerTopic =
        args.m_Topic.has_value() ? std::optional<std::string>(ToLowerAscii(*args.m_Topic)) : std::nullopt;
    const std::optional<std::string> k_ResolvedTopic =
        k_LowerTopic.has_value() ? ResolveGuideAlias(guideJson, *k_LowerTopic) : std::nullopt;

    const bool k_IsMigration = (k_LowerTopic.has_value() && *k_LowerTopic == "migration") ||
                               (k_ResolvedTopic.has_value() && *k_ResolvedTopic == "migration");

    std::vector<MatchedExample> matched;
    if (const auto* items = GetExamplesArray(bundle.m_Examples); items != nullptr)
    {
        for (const auto& item : items->Items())
        {
            if (!item.IsObject())
            {
                continue;
            }
            const std::string k_ExLang = StringAtOrEmpty(item, "language_mode");
            if (!k_IsMigration && k_ExLang != modeSel.m_ModeName)
            {
                continue;
            }
            const std::string k_Verify = StringAtOrEmpty(item, "verification_mode");
            if (!args.m_Negative && k_Verify == "expected_rejection")
            {
                continue;
            }
            if (!MatchesTarget(item, modeSel.m_Target))
            {
                continue;
            }

            int score = 0;
            if (k_LowerTopic.has_value())
            {
                const auto k_Score = ScoreTokenMatch(item, *k_LowerTopic, k_ResolvedTopic);
                if (!k_Score.has_value())
                {
                    continue;
                }
                score = *k_Score;
            }
            matched.push_back(MatchedExample{score, StringAtOrEmpty(item, "id"), &item});
        }
    }

    std::sort(matched.begin(), matched.end(),
              [](const MatchedExample& a, const MatchedExample& b)
              {
                  if (a.m_Score != b.m_Score)
                  {
                      return a.m_Score < b.m_Score;
                  }
                  return a.m_Id < b.m_Id;
              });

    const size_t k_Total = matched.size();
    const size_t k_Start = std::min(args.m_Offset, k_Total);
    const size_t k_Returned = std::min(args.m_Limit, k_Total - k_Start);
    const std::optional<size_t> k_NextOffset =
        (k_Start + k_Returned < k_Total) ? std::optional<size_t>(k_Start + k_Returned) : std::nullopt;

    if (args.m_Format == OutputFormat::Json)
    {
        auto itemsOut = Protocol::Json::Array();
        for (size_t i = k_Start; i < k_Start + k_Returned; ++i)
        {
            itemsOut.Push(BuildSummaryExampleJson(*matched[i].m_Item));
        }
        auto data = Protocol::Json::Object();
        data.Set("items", std::move(itemsOut));
        data.Set("offset", Protocol::Json::Number(static_cast<int64_t>(args.m_Offset)));
        data.Set("returned", Protocol::Json::Number(static_cast<int64_t>(k_Returned)));
        data.Set("total", Protocol::Json::Number(static_cast<int64_t>(k_Total)));
        if (k_NextOffset.has_value())
        {
            data.Set("next_offset", Protocol::Json::Number(static_cast<int64_t>(*k_NextOffset)));
        }
        else
        {
            data.Set("next_offset", Protocol::Json{});
        }
        const auto k_Env =
            BuildEnvelope("examples", QueryStatus::Ok, toolchain, sel, std::move(data), {}, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    if (k_Returned == 0)
    {
        std::cout << "No examples matched";
        if (args.m_Topic.has_value())
        {
            std::cout << " topic '" << SanitizeTerminalText(*args.m_Topic) << "'";
        }
        std::cout << " (total=" << k_Total << ", offset=" << args.m_Offset << ", mode="
                  << (k_IsMigration ? std::string("2026+legacy") : SanitizeTerminalText(modeSel.m_ModeName))
                  << ", target=" << SanitizeTerminalText(modeSel.m_Target) << ").\n";
        return 0;
    }

    std::cout << "Examples " << (k_Start + 1) << "-" << (k_Start + k_Returned) << " of " << k_Total
              << " (mode=" << (k_IsMigration ? std::string("2026+legacy") : SanitizeTerminalText(modeSel.m_ModeName))
              << ", target=" << SanitizeTerminalText(modeSel.m_Target) << "):\n";

    for (size_t i = k_Start; i < k_Start + k_Returned; ++i)
    {
        const auto& item = *matched[i].m_Item;
        const std::string k_Id = StringAtOrEmpty(item, "id");
        const std::string k_Title = StringAtOrEmpty(item, "title");
        const std::string k_Lang = StringAtOrEmpty(item, "language_mode");
        const std::string k_Verify = StringAtOrEmpty(item, "verification_mode");
        std::cout << "  " << SanitizeTerminalText(k_Id);
        if (k_IsMigration && !k_Lang.empty())
        {
            std::cout << " [" << SanitizeTerminalText(k_Lang) << "]";
        }
        std::cout << "  " << SanitizeTerminalText(k_Title);
        if (!k_Verify.empty())
        {
            std::cout << "  (" << SanitizeTerminalText(k_Verify) << ")";
        }
        std::cout << '\n';
    }

    const std::optional<std::string> k_LangFlag =
        args.m_Language.has_value()
            ? args.m_Language
            : (modeSel.m_Source == "manifest" ? std::optional<std::string>(modeSel.m_ModeName) : std::nullopt);
    const std::optional<std::string> k_ManifestFlag =
        args.m_ManifestPath.has_value() ? modeSel.m_ManifestPath : std::nullopt;

    std::vector<std::string> nextArgv = {"agni", "examples", "--id", matched[k_Start].m_Id};
    AppendSelectionFlags(k_LangFlag, args.m_Target, k_ManifestFlag, nextArgv);
    std::cout << "Next: " << FormatArgvForShell(nextArgv) << '\n';
    if (k_NextOffset.has_value())
    {
        std::vector<std::string> moreArgv = {"agni", "examples"};
        if (args.m_Topic.has_value())
        {
            moreArgv.emplace_back("--topic");
            moreArgv.push_back(*args.m_Topic);
        }
        if (args.m_Negative)
        {
            moreArgv.emplace_back("--negative");
        }
        moreArgv.emplace_back("--offset");
        moreArgv.push_back(std::to_string(*k_NextOffset));
        moreArgv.emplace_back("--limit");
        moreArgv.push_back(std::to_string(args.m_Limit));
        AppendSelectionFlags(k_LangFlag, args.m_Target, k_ManifestFlag, moreArgv);
        std::cout << "More: " << FormatArgvForShell(moreArgv) << '\n';
    }
    return 0;
}

} // namespace

auto RunExamples(int argc, const char* const* argv, const CommandContext& ctx) -> int
{
    const OutputFormat k_InitialFormat = WantsJsonFormat(argc, argv) ? OutputFormat::Json : OutputFormat::Text;
    const ToolchainInfo k_Toolchain = MakeToolchainInfo(ctx.m_BuildId);

    ExamplesArgs args;
    const auto k_ParseErr = ParseExamplesArgs(argc, argv, args);
    if (k_ParseErr.has_value())
    {
        const OutputFormat k_ErrFormat = k_InitialFormat == OutputFormat::Json ? OutputFormat::Json : args.m_Format;
        return EmitError("examples", k_ErrFormat, k_Toolchain, MakeSelectionInfoFromArgs(args), *k_ParseErr, 2);
    }

    if (args.m_Help)
    {
        PrintExamplesUsage();
        return 0;
    }

    const ModeSelection k_ModeSel = ResolveModeAndTarget(ToOptionalView(args.m_Language), ToOptionalView(args.m_Target),
                                                         ToOptionalView(args.m_ManifestPath));
    const SelectionInfo k_Sel = MakeSelectionInfo(k_ModeSel);
    if (k_ModeSel.m_Error.has_value())
    {
        const QueryError k_Err{"invalid_arguments", *k_ModeSel.m_Error, std::nullopt, {}, {}};
        return EmitError("examples", args.m_Format, k_Toolchain, k_Sel, k_Err, 2);
    }

    const BundleResult k_BundleRes = LoadAgentBundle(args.m_Topic.has_value(), true, false);
    if (!k_BundleRes.m_Bundle.has_value())
    {
        const QueryError k_Err =
            k_BundleRes.m_Error.has_value()
                ? *k_BundleRes.m_Error
                : QueryError{"bundle_unavailable", "agent examples bundle is unavailable", std::nullopt, {}, {}};
        return EmitError("examples", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
    }

    if (args.m_Id.has_value())
    {
        return HandleExampleById(k_BundleRes.m_Bundle->m_Examples, *args.m_Id, args.m_Format, k_Toolchain, k_ModeSel,
                                 k_Sel);
    }
    return HandleExamplesList(*k_BundleRes.m_Bundle, k_BundleRes.m_Bundle->m_Guide, args, k_Toolchain, k_ModeSel,
                              k_Sel);
}

} // namespace Agni::Query

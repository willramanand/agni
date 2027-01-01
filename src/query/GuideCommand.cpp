#include "query/GuideCommand.hpp"

#include "protocol/Json.hpp"
#include "query/Bundle.hpp"
#include "query/LanguageSelect.hpp"
#include "query/QueryJson.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Query
{
namespace
{

constexpr size_t k_MaxRootTextLines = 30;
constexpr size_t k_MaxCandidates = 5;
constexpr size_t k_MaxEditDistance = 3;
constexpr size_t k_TopicWrapWidth = 96;

struct GuideArgs
{
    bool m_Help = false;
    bool m_Full = false;
    bool m_Offline = false;
    OutputFormat m_Format = OutputFormat::Text;
    std::optional<std::string> m_Topic;
    std::optional<std::string> m_Template;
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

auto FlattenSingleLine(std::string_view input) -> std::string
{
    const std::string k_Sanitized = SanitizeTerminalText(input);
    std::string out;
    out.reserve(k_Sanitized.size());
    bool lastWasSpace = false;
    for (const char k_Ch : k_Sanitized)
    {
        if (k_Ch == '\n' || k_Ch == '\r' || k_Ch == '\t' || k_Ch == ' ')
        {
            if (!out.empty() && !lastWasSpace)
            {
                out.push_back(' ');
                lastWasSpace = true;
            }
        }
        else
        {
            out.push_back(k_Ch);
            lastWasSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ')
    {
        out.pop_back();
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

auto MatchesFlag(std::string_view arg, std::string_view flag) -> bool
{
    if (arg == flag)
    {
        return true;
    }
    return arg.starts_with(flag) && arg.size() > flag.size() && arg[flag.size()] == '=';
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

auto MakeSelectionInfoFromArgs(const GuideArgs& args) -> SelectionInfo
{
    SelectionInfo sel;
    sel.m_Language = args.m_Language;
    sel.m_Target = args.m_Target;
    sel.m_ManifestPath = args.m_ManifestPath;
    return sel;
}

void PrintGuideUsage()
{
    std::cout << "usage: agni guide [TOPIC] [--template agents] [--language 2026|legacy] [--target T]\n"
              << "                  [--manifest-path PATH] [--format text|json] [--full] [--offline]\n";
}

auto ParseGuideArgs(int argc, const char* const* argv, GuideArgs& args) -> std::optional<QueryError>
{
    std::optional<std::string> formatStr;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        std::string errMsg;
        if (k_Arg == "--help" || k_Arg == "-h")
        {
            args.m_Help = true;
            return std::nullopt;
        }
        if (k_Arg == "--full")
        {
            args.m_Full = true;
        }
        else if (k_Arg == "--offline")
        {
            args.m_Offline = true;
        }
        else if (MatchesFlag(k_Arg, "--template"))
        {
            if (!ReadFlagValue(argc, argv, i, "--template", args.m_Template, errMsg))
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

    if (args.m_Template.has_value())
    {
        if (*args.m_Template != "agents")
        {
            return QueryError{"invalid_arguments",
                              "invalid --template value '" + SanitizeTerminalText(*args.m_Template) +
                                  "' (expected agents)",
                              std::nullopt,
                              {},
                              {}};
        }
        if (args.m_Topic.has_value())
        {
            return QueryError{"invalid_arguments", "--template cannot be combined with a topic", std::nullopt, {}, {}};
        }
    }

    if (args.m_Topic.has_value())
    {
        if (args.m_Topic->empty() || args.m_Topic->size() > k_MaxQueryLength)
        {
            return QueryError{"invalid_arguments", "topic must be between 1 and 256 bytes", std::nullopt, {}, {}};
        }
    }

    return std::nullopt;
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

auto ExtractStringVector(const Protocol::Json* value) -> std::vector<std::string>
{
    std::vector<std::string> out;
    if (value != nullptr && value->IsArray())
    {
        for (const auto& item : value->Items())
        {
            if (item.IsString())
            {
                out.push_back(item.Text());
            }
        }
    }
    return out;
}

auto StringAtOrEmpty(const Protocol::Json* obj, std::string_view key) -> std::string
{
    if (obj == nullptr || !obj->IsObject())
    {
        return {};
    }
    const auto* val = obj->StringAt(key);
    return val != nullptr ? *val : std::string{};
}

auto HandleRootGuide(const Protocol::Json& guideJson, OutputFormat format, const ToolchainInfo& toolchain,
                     const SelectionInfo& sel) -> int
{
    const auto* root = guideJson.Get("root");
    const std::string k_Title = root != nullptr ? StringAtOrEmpty(root, "title") : std::string{};
    const std::string k_EffectiveTitle = k_Title.empty() ? std::string("Agni Language Guide") : k_Title;
    const std::string k_Summary = root != nullptr ? StringAtOrEmpty(root, "summary") : std::string{};
    const std::vector<std::string> k_Rules =
        root != nullptr ? ExtractStringVector(root->Get("rules")) : std::vector<std::string>{};

    std::vector<std::string> topicIds;
    auto topicsJson = Protocol::Json::Array();
    if (root != nullptr)
    {
        if (const auto* rootTopics = root->Get("topics"); rootTopics != nullptr && rootTopics->IsArray())
        {
            for (const auto& item : rootTopics->Items())
            {
                if (item.IsString())
                {
                    topicIds.push_back(item.Text());
                    topicsJson.Push(Protocol::Json::String(item.Text()));
                }
                else if (item.IsObject())
                {
                    const auto* idVal = item.StringAt("id");
                    if (idVal != nullptr)
                    {
                        topicIds.push_back(*idVal);
                    }
                    auto entry = Protocol::Json::Object();
                    entry.Set("id", Protocol::Json::String(idVal != nullptr ? *idVal : std::string{}));
                    if (const auto* t = item.StringAt("title"); t != nullptr)
                    {
                        entry.Set("title", Protocol::Json::String(*t));
                    }
                    if (const auto* s = item.StringAt("summary"); s != nullptr)
                    {
                        entry.Set("summary", Protocol::Json::String(*s));
                    }
                    topicsJson.Push(std::move(entry));
                }
            }
        }
    }
    if (topicIds.empty())
    {
        if (const auto* allTopics = guideJson.Get("topics"); allTopics != nullptr && allTopics->IsArray())
        {
            for (const auto& item : allTopics->Items())
            {
                if (const auto* idVal = item.StringAt("id"); idVal != nullptr)
                {
                    topicIds.push_back(*idVal);
                    topicsJson.Push(Protocol::Json::String(*idVal));
                }
            }
        }
    }

    if (format == OutputFormat::Json)
    {
        auto data = Protocol::Json::Object();
        data.Set("kind", Protocol::Json::String("root"));
        data.Set("title", Protocol::Json::String(k_EffectiveTitle));
        data.Set("summary", Protocol::Json::String(k_Summary));
        auto rulesJson = Protocol::Json::Array();
        for (const auto& rule : k_Rules)
        {
            rulesJson.Push(Protocol::Json::String(rule));
        }
        data.Set("rules", std::move(rulesJson));
        data.Set("topics", std::move(topicsJson));
        const auto k_Env = BuildEnvelope("guide", QueryStatus::Ok, toolchain, sel, std::move(data), {}, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    std::vector<std::string> lines;
    lines.reserve(k_MaxRootTextLines);
    lines.push_back(FlattenSingleLine(k_EffectiveTitle));
    if (!k_Summary.empty())
    {
        lines.push_back(FlattenSingleLine(k_Summary));
    }

    const size_t k_ReservedTail = 2;
    if (!k_Rules.empty() && lines.size() + 2 + k_ReservedTail <= k_MaxRootTextLines)
    {
        lines.emplace_back("Rules:");
        for (const auto& rule : k_Rules)
        {
            if (lines.size() + k_ReservedTail + 2 > k_MaxRootTextLines)
            {
                break;
            }
            lines.push_back("  - " + FlattenSingleLine(rule));
        }
    }

    if (!topicIds.empty() && lines.size() + 2 < k_MaxRootTextLines)
    {
        lines.emplace_back("Topics:");
        std::string current = "  ";
        for (size_t i = 0; i < topicIds.size(); ++i)
        {
            const std::string k_Piece = FlattenSingleLine(topicIds[i]) + (i + 1 < topicIds.size() ? ", " : "");
            if (current.size() > 2 && current.size() + k_Piece.size() > k_TopicWrapWidth)
            {
                if (lines.size() + 2 >= k_MaxRootTextLines)
                {
                    break;
                }
                lines.push_back(current);
                current = "  ";
            }
            current += k_Piece;
        }
        if (current.size() > 2 && lines.size() + 1 < k_MaxRootTextLines)
        {
            lines.push_back(current);
        }
    }

    if (lines.size() < k_MaxRootTextLines)
    {
        lines.emplace_back("Next: agni guide <topic>  |  agni examples <topic>");
    }

    for (const auto& line : lines)
    {
        std::cout << line << '\n';
    }
    return 0;
}

auto FindTopicById(const Protocol::Json& guideJson, std::string_view lowerId) -> const Protocol::Json*
{
    const auto* topics = guideJson.Get("topics");
    if (topics == nullptr || !topics->IsArray())
    {
        return nullptr;
    }
    for (const auto& topic : topics->Items())
    {
        if (!topic.IsObject())
        {
            continue;
        }
        const auto* idVal = topic.StringAt("id");
        if (idVal != nullptr && ToLowerAscii(*idVal) == lowerId)
        {
            return &topic;
        }
    }
    return nullptr;
}

auto ResolveAlias(const Protocol::Json& guideJson, std::string_view lowerQuery) -> std::optional<std::string>
{
    const auto* aliases = guideJson.Get("aliases");
    if (aliases == nullptr || !aliases->IsObject())
    {
        return std::nullopt;
    }
    for (const auto& [k_AliasKey, k_TargetVal] : aliases->Members())
    {
        if (k_TargetVal.IsString() && ToLowerAscii(k_AliasKey) == lowerQuery)
        {
            return k_TargetVal.Text();
        }
    }
    return std::nullopt;
}

auto FindNearestTopics(const Protocol::Json& guideJson, std::string_view query) -> std::vector<std::string>
{
    const std::string k_LowerQuery = ToLowerAscii(query);
    std::vector<CandidateScore> scored;

    const auto k_Consider = [&](const std::string& candidateId, std::string_view matchText)
    {
        const std::string k_LowerText = ToLowerAscii(matchText);
        const bool k_IsSub = !k_LowerQuery.empty() && (k_LowerText.find(k_LowerQuery) != std::string::npos ||
                                                       k_LowerQuery.find(k_LowerText) != std::string::npos);
        const size_t k_Dist = BoundedLevenshtein(k_LowerQuery, k_LowerText, k_MaxEditDistance);
        if (!k_IsSub && k_Dist > k_MaxEditDistance)
        {
            return;
        }
        const int k_Rank = k_IsSub ? 0 : 1;
        for (auto& existing : scored)
        {
            if (existing.m_Id == candidateId)
            {
                if (k_Rank < existing.m_Rank || (k_Rank == existing.m_Rank && k_Dist < existing.m_Distance))
                {
                    existing.m_Rank = k_Rank;
                    existing.m_Distance = k_Dist;
                }
                return;
            }
        }
        scored.push_back(CandidateScore{k_Rank, k_Dist, candidateId});
    };

    if (const auto* topics = guideJson.Get("topics"); topics != nullptr && topics->IsArray())
    {
        for (const auto& topic : topics->Items())
        {
            if (const auto* idVal = topic.StringAt("id"); idVal != nullptr)
            {
                k_Consider(*idVal, *idVal);
            }
        }
    }

    if (const auto* aliases = guideJson.Get("aliases"); aliases != nullptr && aliases->IsObject())
    {
        for (const auto& [k_AliasKey, k_TargetVal] : aliases->Members())
        {
            if (k_TargetVal.IsString())
            {
                const auto* canonical = FindTopicById(guideJson, ToLowerAscii(k_TargetVal.Text()));
                if (canonical != nullptr)
                {
                    if (const auto* idVal = canonical->StringAt("id"); idVal != nullptr)
                    {
                        k_Consider(*idVal, k_AliasKey);
                    }
                }
            }
        }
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
    for (const auto& item : scored)
    {
        out.push_back(item.m_Id);
        if (out.size() >= k_MaxCandidates)
        {
            break;
        }
    }
    return out;
}

auto JsonValueToLines(const Protocol::Json* val) -> std::vector<std::string>
{
    std::vector<std::string> lines;
    if (val == nullptr)
    {
        return lines;
    }
    if (val->IsString() && !val->Text().empty())
    {
        lines.push_back(val->Text());
    }
    else if (val->IsArray())
    {
        for (const auto& item : val->Items())
        {
            if (item.IsString() && !item.Text().empty())
            {
                lines.push_back(item.Text());
            }
        }
    }
    return lines;
}

auto HandleTopicGuide(const Protocol::Json& guideJson, std::string_view topicQuery, const GuideArgs& args,
                      const ToolchainInfo& toolchain, const ModeSelection& modeSel, const SelectionInfo& sel) -> int
{
    const bool k_Full = args.m_Full;
    const OutputFormat k_Format = args.m_Format;
    const std::string k_LowerQuery = ToLowerAscii(topicQuery);
    const Protocol::Json* topicObj = FindTopicById(guideJson, k_LowerQuery);
    std::optional<std::string> resolvedFrom;
    if (topicObj == nullptr)
    {
        const auto k_AliasTarget = ResolveAlias(guideJson, k_LowerQuery);
        if (k_AliasTarget.has_value())
        {
            topicObj = FindTopicById(guideJson, ToLowerAscii(*k_AliasTarget));
            if (topicObj != nullptr)
            {
                resolvedFrom = std::string(topicQuery);
            }
        }
    }

    if (topicObj == nullptr)
    {
        auto candidates = FindNearestTopics(guideJson, topicQuery);
        std::vector<std::string> nextArgv;
        if (!candidates.empty())
        {
            nextArgv = {"agni", "guide", candidates[0]};
            if (k_Full)
            {
                nextArgv.emplace_back("--full");
            }
            const std::optional<std::string> k_LangFlag =
                args.m_Language.has_value()
                    ? args.m_Language
                    : (modeSel.m_Source == "manifest" ? std::optional<std::string>(modeSel.m_ModeName) : std::nullopt);
            const std::optional<std::string> k_ManifestFlag =
                args.m_ManifestPath.has_value() ? modeSel.m_ManifestPath : std::nullopt;
            AppendSelectionFlags(k_LangFlag, args.m_Target, k_ManifestFlag, nextArgv);
        }
        QueryError err;
        err.m_Code = "not_found";
        err.m_Message = "unknown guide topic '" + SanitizeTerminalText(topicQuery) + "'";
        err.m_Candidates = std::move(candidates);
        err.m_NextArgv = std::move(nextArgv);
        return EmitError("guide", k_Format, toolchain, sel, err, 1);
    }

    const std::string k_Id = StringAtOrEmpty(topicObj, "id");
    const std::string k_Title = StringAtOrEmpty(topicObj, "title");
    const std::string k_Summary = StringAtOrEmpty(topicObj, "summary");
    std::string idiom = StringAtOrEmpty(topicObj, "idiom");
    std::string modeNote;
    std::string mistake = StringAtOrEmpty(topicObj, "mistake");
    std::vector<std::string> notes = JsonValueToLines(topicObj->Get("notes"));
    std::vector<std::string> extra = JsonValueToLines(topicObj->Get("extra"));

    if (const auto* modes = topicObj->Get("modes"); modes != nullptr && modes->IsObject())
    {
        if (const auto* modeEntry = modes->Get(modeSel.m_ModeName); modeEntry != nullptr)
        {
            if (modeEntry->IsString())
            {
                modeNote = modeEntry->Text();
            }
            else if (modeEntry->IsObject())
            {
                if (const auto* mIdiom = modeEntry->StringAt("idiom"); mIdiom != nullptr)
                {
                    idiom = *mIdiom;
                }
                if (const auto* mNote = modeEntry->StringAt("note"); mNote != nullptr)
                {
                    modeNote = *mNote;
                }
                if (const auto* mMistake = modeEntry->StringAt("mistake"); mMistake != nullptr)
                {
                    mistake = *mMistake;
                }
                if (const auto* mNotes = modeEntry->Get("notes"); mNotes != nullptr)
                {
                    notes = JsonValueToLines(mNotes);
                }
                if (const auto* mExtra = modeEntry->Get("extra"); mExtra != nullptr)
                {
                    extra = JsonValueToLines(mExtra);
                }
            }
        }
    }

    const auto k_CapabilityIds = ExtractStringVector(topicObj->Get("capability_ids"));
    const auto k_ManualLinks = ExtractStringVector(topicObj->Get("manual_links"));
    const auto k_ExampleIds = ExtractStringVector(topicObj->Get("example_ids"));
    const auto k_RelatedTopics = ExtractStringVector(topicObj->Get("related_topics"));

    if (k_Format == OutputFormat::Json)
    {
        auto data = Protocol::Json::Object();
        data.Set("kind", Protocol::Json::String("topic"));
        data.Set("id", Protocol::Json::String(k_Id));
        data.Set("title", Protocol::Json::String(k_Title));
        data.Set("summary", Protocol::Json::String(k_Summary));
        data.Set("language_mode", Protocol::Json::String(modeSel.m_ModeName));
        if (resolvedFrom.has_value())
        {
            data.Set("resolved_from", Protocol::Json::String(*resolvedFrom));
        }
        data.Set("idiom", Protocol::Json::String(idiom));
        if (!modeNote.empty())
        {
            data.Set("mode_note", Protocol::Json::String(modeNote));
        }
        data.Set("mistake", Protocol::Json::String(mistake));
        data.Set("capability_ids", CopyStringArray(topicObj->Get("capability_ids")));
        data.Set("manual_links", CopyStringArray(topicObj->Get("manual_links")));
        data.Set("example_ids", CopyStringArray(topicObj->Get("example_ids")));
        data.Set("related_topics", CopyStringArray(topicObj->Get("related_topics")));
        if (k_Full)
        {
            auto notesArr = Protocol::Json::Array();
            for (const auto& line : notes)
            {
                notesArr.Push(Protocol::Json::String(line));
            }
            auto extraArr = Protocol::Json::Array();
            for (const auto& line : extra)
            {
                extraArr.Push(Protocol::Json::String(line));
            }
            data.Set("notes", std::move(notesArr));
            data.Set("extra", std::move(extraArr));
        }
        const auto k_Env = BuildEnvelope("guide", QueryStatus::Ok, toolchain, sel, std::move(data), {}, std::nullopt);
        WriteJsonLine(k_Env);
        return 0;
    }

    const auto k_PrintList = [](std::string_view label, const std::vector<std::string>& items)
    {
        if (items.empty())
        {
            return;
        }
        std::cout << label << ": ";
        for (size_t i = 0; i < items.size(); ++i)
        {
            if (i > 0)
            {
                std::cout << ", ";
            }
            std::cout << SanitizeTerminalText(items[i]);
        }
        std::cout << '\n';
    };

    std::cout << SanitizeTerminalText(k_Title.empty() ? k_Id : k_Title) << " [" << SanitizeTerminalText(k_Id)
              << ", mode=" << SanitizeTerminalText(modeSel.m_ModeName) << "]\n";
    if (!k_Summary.empty())
    {
        std::cout << SanitizeTerminalText(k_Summary) << '\n';
    }
    if (!idiom.empty())
    {
        std::cout << "\nIdiom:\n" << SanitizeTerminalText(idiom) << '\n';
    }
    if (!modeNote.empty())
    {
        std::cout << "\nMode (" << SanitizeTerminalText(modeSel.m_ModeName) << "):\n"
                  << SanitizeTerminalText(modeNote) << '\n';
    }
    if (!mistake.empty())
    {
        std::cout << "\nCommon mistake:\n" << SanitizeTerminalText(mistake) << '\n';
    }
    if (k_Full && !notes.empty())
    {
        std::cout << "\nNotes:\n";
        for (const auto& line : notes)
        {
            std::cout << "  - " << SanitizeTerminalText(line) << '\n';
        }
    }
    if (k_Full && !extra.empty())
    {
        std::cout << "\nExtra:\n";
        for (const auto& line : extra)
        {
            std::cout << "  " << SanitizeTerminalText(line) << '\n';
        }
    }

    if (!k_CapabilityIds.empty() || !k_ManualLinks.empty() || !k_ExampleIds.empty() || !k_RelatedTopics.empty())
    {
        std::cout << '\n';
        k_PrintList("Capabilities", k_CapabilityIds);
        k_PrintList("Manual", k_ManualLinks);
        k_PrintList("Examples", k_ExampleIds);
        k_PrintList("Related", k_RelatedTopics);
    }
    return 0;
}

} // namespace

auto RunGuide(int argc, const char* const* argv, const CommandContext& ctx) -> int
{
    const OutputFormat k_InitialFormat = WantsJsonFormat(argc, argv) ? OutputFormat::Json : OutputFormat::Text;
    const ToolchainInfo k_Toolchain = MakeToolchainInfo(ctx.m_BuildId);

    GuideArgs args;
    const auto k_ParseErr = ParseGuideArgs(argc, argv, args);
    if (k_ParseErr.has_value())
    {
        const OutputFormat k_ErrFormat = k_InitialFormat == OutputFormat::Json ? OutputFormat::Json : args.m_Format;
        return EmitError("guide", k_ErrFormat, k_Toolchain, MakeSelectionInfoFromArgs(args), *k_ParseErr, 2);
    }

    if (args.m_Help)
    {
        PrintGuideUsage();
        return 0;
    }

    if (args.m_Template.has_value() && *args.m_Template == "agents")
    {
        const std::string_view k_Template = AgentsTemplateText();
        if (args.m_Format == OutputFormat::Json)
        {
            auto data = Protocol::Json::Object();
            data.Set("template", Protocol::Json::String("agents"));
            data.Set("filename", Protocol::Json::String("AGENTS.md"));
            data.Set("content", Protocol::Json::String(std::string(k_Template)));
            const auto k_Env = BuildEnvelope("guide", QueryStatus::Ok, k_Toolchain, MakeSelectionInfoFromArgs(args),
                                             std::move(data), {}, std::nullopt);
            WriteJsonLine(k_Env);
        }
        else
        {
            std::cout.write(k_Template.data(), static_cast<std::streamsize>(k_Template.size()));
        }
        return 0;
    }

    const ModeSelection k_ModeSel = ResolveModeAndTarget(ToOptionalView(args.m_Language), ToOptionalView(args.m_Target),
                                                         ToOptionalView(args.m_ManifestPath));
    const SelectionInfo k_Sel = MakeSelectionInfo(k_ModeSel);
    if (k_ModeSel.m_Error.has_value())
    {
        const QueryError k_Err{"invalid_arguments", *k_ModeSel.m_Error, std::nullopt, {}, {}};
        return EmitError("guide", args.m_Format, k_Toolchain, k_Sel, k_Err, 2);
    }

    const BundleResult k_BundleRes = LoadAgentBundle(true, false, false);
    if (!k_BundleRes.m_Bundle.has_value())
    {
        const QueryError k_Err =
            k_BundleRes.m_Error.has_value()
                ? *k_BundleRes.m_Error
                : QueryError{"bundle_unavailable", "agent guide bundle is unavailable", std::nullopt, {}, {}};
        return EmitError("guide", args.m_Format, k_Toolchain, k_Sel, k_Err, 1);
    }

    if (!args.m_Topic.has_value())
    {
        return HandleRootGuide(k_BundleRes.m_Bundle->m_Guide, args.m_Format, k_Toolchain, k_Sel);
    }
    return HandleTopicGuide(k_BundleRes.m_Bundle->m_Guide, *args.m_Topic, args, k_Toolchain, k_ModeSel, k_Sel);
}

} // namespace Agni::Query

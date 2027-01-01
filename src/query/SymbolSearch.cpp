#include "query/SymbolSearch.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "query/Bundle.hpp"
#include "query/SymbolExtract.hpp"

namespace Agni::Query
{
namespace
{

constexpr size_t k_MaxSuggestions = 6;
constexpr size_t k_FuzzyMinTokenLen = 3;
constexpr size_t k_FuzzyMaxDist = 2;
constexpr size_t k_FuzzyMinNonFuzzyHits = 5;

auto IsAsciiUpper(char ch) noexcept -> bool
{
    return ch >= 'A' && ch <= 'Z';
}

auto IsAsciiLower(char ch) noexcept -> bool
{
    return ch >= 'a' && ch <= 'z';
}

auto IsAsciiDigit(char ch) noexcept -> bool
{
    return ch >= '0' && ch <= '9';
}

auto IsAsciiAlnum(char ch) noexcept -> bool
{
    return IsAsciiUpper(ch) || IsAsciiLower(ch) || IsAsciiDigit(ch);
}

auto IsAsciiWhitespace(char ch) noexcept -> bool
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
}

auto AsciiLower(char ch) noexcept -> char
{
    return IsAsciiUpper(ch) ? static_cast<char>(ch - 'A' + 'a') : ch;
}

auto TrimAscii(std::string_view text) noexcept -> std::string_view
{
    while (!text.empty() && IsAsciiWhitespace(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && IsAsciiWhitespace(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

auto ToLowerAscii(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        out.push_back(AsciiLower(k_Ch));
    }
    return out;
}

void ToLowerAsciiInto(std::string_view text, std::string& out)
{
    out.resize(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        out[i] = AsciiLower(text[i]);
    }
}

auto EqualsLowerAscii(std::string_view raw, std::string_view lowerTarget) noexcept -> bool
{
    if (raw.size() != lowerTarget.size())
    {
        return false;
    }
    for (size_t i = 0; i < raw.size(); ++i)
    {
        if (AsciiLower(raw[i]) != lowerTarget[i])
        {
            return false;
        }
    }
    return true;
}

auto EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (AsciiLower(a[i]) != AsciiLower(b[i]))
        {
            return false;
        }
    }
    return true;
}

auto StartsWithIgnoreCaseAscii(std::string_view text, std::string_view prefix) noexcept -> bool
{
    if (prefix.size() > text.size())
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (AsciiLower(text[i]) != AsciiLower(prefix[i]))
        {
            return false;
        }
    }
    return true;
}

auto AsciiLess(std::string_view a, std::string_view b) noexcept -> bool
{
    const size_t k_MinLen = std::min(a.size(), b.size());
    for (size_t i = 0; i < k_MinLen; ++i)
    {
        const auto k_Ca = static_cast<unsigned char>(a[i]);
        const auto k_Cb = static_cast<unsigned char>(b[i]);
        if (k_Ca != k_Cb)
        {
            return k_Ca < k_Cb;
        }
    }
    return a.size() < b.size();
}

auto CompareRecordOrder(const SymbolRecord& a, const SymbolRecord& b) noexcept -> bool
{
    if (a.m_Path != b.m_Path)
    {
        return AsciiLess(a.m_Path, b.m_Path);
    }
    if (a.m_Package != b.m_Package)
    {
        return AsciiLess(a.m_Package, b.m_Package);
    }
    if (a.m_Kind != b.m_Kind)
    {
        return AsciiLess(a.m_Kind, b.m_Kind);
    }
    return AsciiLess(a.m_Id, b.m_Id);
}

auto RecordIdentityLess(const SymbolRecord& a, const SymbolRecord& b) noexcept -> bool
{
    if (!a.m_Id.empty() && !b.m_Id.empty())
    {
        if (a.m_Id != b.m_Id)
        {
            return AsciiLess(a.m_Id, b.m_Id);
        }
        return CompareRecordOrder(a, b);
    }
    if (a.m_Id.empty() != b.m_Id.empty())
    {
        return !a.m_Id.empty();
    }
    return CompareRecordOrder(a, b);
}

auto SameRecordIdentity(const SymbolRecord& a, const SymbolRecord& b) noexcept -> bool
{
    if (!a.m_Id.empty() || !b.m_Id.empty())
    {
        return a.m_Id == b.m_Id;
    }
    return a.m_Path == b.m_Path && a.m_Package == b.m_Package && a.m_Kind == b.m_Kind;
}

auto DisplayPath(const SymbolRecord& rec) noexcept -> std::string_view
{
    if (!rec.m_Path.empty())
    {
        return rec.m_Path;
    }
    if (!rec.m_PublicPaths.empty() && !rec.m_PublicPaths.front().empty())
    {
        return rec.m_PublicPaths.front();
    }
    if (!rec.m_Definition.empty())
    {
        return rec.m_Definition;
    }
    return rec.m_Name;
}

auto OwnerView(const SymbolRecord& rec) noexcept -> std::string_view
{
    return rec.m_Owner.has_value() ? std::string_view(*rec.m_Owner) : std::string_view{};
}

auto IsInModule(std::string_view candidate, std::string_view mod) noexcept -> bool
{
    if (candidate == mod)
    {
        return true;
    }
    return candidate.size() > mod.size() + 2 && candidate.starts_with(mod) && candidate.substr(mod.size(), 2) == "::";
}

auto HasModuleSegment(std::string_view modPath, std::string_view segment) noexcept -> bool
{
    size_t pos = 0;
    while (pos <= modPath.size())
    {
        const size_t k_Next = modPath.find("::", pos);
        const std::string_view k_Part =
            k_Next == std::string_view::npos ? modPath.substr(pos) : modPath.substr(pos, k_Next - pos);
        if (EqualsIgnoreCaseAscii(k_Part, segment))
        {
            return true;
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        pos = k_Next + 2;
    }
    return false;
}

auto LastSegment(std::string_view path) noexcept -> std::string_view
{
    const size_t k_ColonPos = path.rfind("::");
    const size_t k_DotPos = path.rfind('.');
    size_t split = std::string_view::npos;
    if (k_ColonPos != std::string_view::npos && k_DotPos != std::string_view::npos)
    {
        split = k_ColonPos + 2 > k_DotPos + 1 ? k_ColonPos + 2 : k_DotPos + 1;
    }
    else if (k_ColonPos != std::string_view::npos)
    {
        split = k_ColonPos + 2;
    }
    else if (k_DotPos != std::string_view::npos)
    {
        split = k_DotPos + 1;
    }
    return split == std::string_view::npos ? path : path.substr(split);
}

auto EndsWithSegment(std::string_view path, std::string_view segment) noexcept -> bool
{
    if (path == segment)
    {
        return true;
    }
    if (path.size() <= segment.size() + 2 || !path.ends_with(segment))
    {
        return false;
    }
    return path.substr(path.size() - segment.size() - 2, 2) == "::";
}

auto ReplaceDotsWithDoubleColon(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size() + 4);
    for (const char k_Ch : text)
    {
        if (k_Ch == '.')
        {
            out.append("::");
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    return out;
}

auto MatchesFilter(const SymbolRecord& rec, const LookupFilter& filter) noexcept -> bool
{
    if (filter.m_Package.has_value() && !filter.m_Package->empty())
    {
        if (rec.m_Package != *filter.m_Package)
        {
            return false;
        }
    }
    if (filter.m_Kind.has_value() && !filter.m_Kind->empty())
    {
        if (rec.m_Kind != *filter.m_Kind)
        {
            return false;
        }
    }
    if (filter.m_Module.has_value() && !filter.m_Module->empty())
    {
        const std::string_view k_Mod = *filter.m_Module;
        bool matched = IsInModule(rec.m_Module, k_Mod) || IsInModule(rec.m_Path, k_Mod);
        if (!matched)
        {
            for (const auto& pubPath : rec.m_PublicPaths)
            {
                if (IsInModule(pubPath, k_Mod))
                {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
        {
            return false;
        }
    }
    return true;
}

auto MatchesExactPathField(const SymbolRecord& rec, std::string_view candidate) noexcept -> bool
{
    if (rec.m_Path == candidate || rec.m_Definition == candidate)
    {
        return true;
    }
    for (const auto& pubPath : rec.m_PublicPaths)
    {
        if (pubPath == candidate)
        {
            return true;
        }
    }
    return false;
}

auto OwnerPrefixMatches(std::string_view fullPath, std::string_view ownerQuery, std::string_view memberName) noexcept
    -> bool
{
    if (!fullPath.ends_with(memberName))
    {
        return false;
    }
    const size_t k_PrefixLen = fullPath.size() - memberName.size();
    if (k_PrefixLen >= 2 && fullPath.substr(k_PrefixLen - 2, 2) == "::")
    {
        return fullPath.substr(0, k_PrefixLen - 2) == ownerQuery;
    }
    if (k_PrefixLen >= 1 && fullPath[k_PrefixLen - 1] == '.')
    {
        return fullPath.substr(0, k_PrefixLen - 1) == ownerQuery;
    }
    return false;
}

auto MatchesQualifiedOwner(const SymbolRecord& rec, std::string_view ownerQuery, std::string_view memberName) -> bool
{
    const std::string_view k_Owner = OwnerView(rec);
    if (k_Owner == ownerQuery)
    {
        return true;
    }
    if (!rec.m_Module.empty() && k_Owner.find("::") == std::string_view::npos)
    {
        const std::string k_QualifiedOwner = rec.m_Module + "::" + std::string(k_Owner);
        if (k_QualifiedOwner == ownerQuery)
        {
            return true;
        }
    }
    if (OwnerPrefixMatches(rec.m_Path, ownerQuery, memberName) ||
        OwnerPrefixMatches(rec.m_Definition, ownerQuery, memberName))
    {
        return true;
    }
    for (const auto& pubPath : rec.m_PublicPaths)
    {
        if (OwnerPrefixMatches(pubPath, ownerQuery, memberName))
        {
            return true;
        }
    }
    return false;
}

auto MatchesExactPathFieldIgnoreCase(const SymbolRecord& rec, std::string_view candidate) noexcept -> int
{
    if (rec.m_Path == candidate)
    {
        return 0;
    }
    for (const auto& pubPath : rec.m_PublicPaths)
    {
        if (pubPath == candidate)
        {
            return 0;
        }
    }
    if (rec.m_Definition == candidate)
    {
        return 0;
    }
    if (EqualsIgnoreCaseAscii(rec.m_Path, candidate) || EqualsIgnoreCaseAscii(rec.m_Definition, candidate))
    {
        return 1;
    }
    for (const auto& pubPath : rec.m_PublicPaths)
    {
        if (EqualsIgnoreCaseAscii(pubPath, candidate))
        {
            return 1;
        }
    }
    return -1;
}

void DeduplicateAndSortRecords(std::vector<const SymbolRecord*>& records)
{
    const auto k_IdLess = [](const SymbolRecord* a, const SymbolRecord* b) noexcept -> bool
    {
        return RecordIdentityLess(*a, *b);
    };
    const auto k_SameId = [](const SymbolRecord* a, const SymbolRecord* b) noexcept -> bool
    {
        return SameRecordIdentity(*a, *b);
    };
    std::sort(records.begin(), records.end(), k_IdLess);
    records.erase(std::unique(records.begin(), records.end(), k_SameId), records.end());

    const auto k_OrderLess = [](const SymbolRecord* a, const SymbolRecord* b) noexcept -> bool
    {
        return CompareRecordOrder(*a, *b);
    };
    std::sort(records.begin(), records.end(), k_OrderLess);
}

auto MakeExactResult(std::vector<const SymbolRecord*> matches) -> ExactLookupResult
{
    DeduplicateAndSortRecords(matches);
    ExactLookupResult result;
    if (matches.empty())
    {
        result.m_Status = ExactLookupResult::Status::NotFound;
        return result;
    }
    if (matches.size() == 1)
    {
        result.m_Status = ExactLookupResult::Status::Found;
        result.m_Match = matches.front();
        result.m_Candidates = std::move(matches);
        return result;
    }
    result.m_Status = ExactLookupResult::Status::Ambiguous;
    result.m_Match = nullptr;
    result.m_Candidates = std::move(matches);
    return result;
}

auto BoundedEditDistanceIgnoreCase(std::string_view a, std::string_view b, size_t maxDist) -> size_t
{
    const size_t k_LenA = a.size();
    const size_t k_LenB = b.size();
    const size_t k_Diff = k_LenA > k_LenB ? k_LenA - k_LenB : k_LenB - k_LenA;
    if (k_Diff > maxDist)
    {
        return maxDist + 1;
    }
    if (k_LenA == 0)
    {
        return k_LenB;
    }
    if (k_LenB == 0)
    {
        return k_LenA;
    }

    std::vector<size_t> prev(k_LenB + 1);
    std::vector<size_t> curr(k_LenB + 1);
    for (size_t j = 0; j <= k_LenB; ++j)
    {
        prev[j] = j;
    }

    for (size_t i = 1; i <= k_LenA; ++i)
    {
        curr[0] = i;
        size_t rowMin = curr[0];
        const char k_Ca = AsciiLower(a[i - 1]);
        for (size_t j = 1; j <= k_LenB; ++j)
        {
            const size_t k_Cost = k_Ca == AsciiLower(b[j - 1]) ? 0U : 1U;
            const size_t k_Del = prev[j] + 1U;
            const size_t k_Ins = curr[j - 1] + 1U;
            const size_t k_Sub = prev[j - 1] + k_Cost;
            const size_t k_Val = std::min({k_Del, k_Ins, k_Sub});
            curr[j] = k_Val;
            if (k_Val < rowMin)
            {
                rowMin = k_Val;
            }
        }
        if (rowMin > maxDist)
        {
            return maxDist + 1;
        }
        prev.swap(curr);
    }

    return prev[k_LenB] <= maxDist ? prev[k_LenB] : maxDist + 1;
}

struct SplitQualified
{
    bool m_HasSep = false;
    bool m_IsDot = false;
    bool m_IsDoubleColon = false;
    std::string_view m_Owner;
    std::string_view m_Member;
};

auto TrySplitQualified(std::string_view query) noexcept -> SplitQualified
{
    const size_t k_DotPos = query.rfind('.');
    if (k_DotPos != std::string_view::npos && k_DotPos > 0 && k_DotPos + 1 < query.size())
    {
        return SplitQualified{
            .m_HasSep = true,
            .m_IsDot = true,
            .m_IsDoubleColon = false,
            .m_Owner = query.substr(0, k_DotPos),
            .m_Member = query.substr(k_DotPos + 1),
        };
    }
    const size_t k_ColonPos = query.rfind("::");
    if (k_ColonPos != std::string_view::npos && k_ColonPos > 0 && k_ColonPos + 2 < query.size())
    {
        return SplitQualified{
            .m_HasSep = true,
            .m_IsDot = false,
            .m_IsDoubleColon = true,
            .m_Owner = query.substr(0, k_ColonPos),
            .m_Member = query.substr(k_ColonPos + 2),
        };
    }
    return SplitQualified{};
}

auto BuildSuggestions(const std::vector<const SymbolRecord*>& filtered, std::string_view query,
                      const SplitQualified& split) -> std::vector<std::string>
{
    struct Candidate
    {
        int m_Tier = 0;
        size_t m_Dist = 0;
        std::string m_Text;
    };

    const bool k_HasQualifier = query.find("::") != std::string_view::npos || query.find('.') != std::string_view::npos;
    const std::string k_ColonQuery = split.m_IsDot ? ReplaceDotsWithDoubleColon(query) : std::string(query);
    const size_t k_MaxDist = std::min<size_t>(3, std::max<size_t>(1, (query.size() / 2) + 1));

    std::vector<Candidate> ranked;
    for (const SymbolRecord* const k_Rec : filtered)
    {
        const std::string_view k_Display = DisplayPath(*k_Rec);
        if (k_Display.empty())
        {
            continue;
        }

        const std::string_view k_Owner = OwnerView(*k_Rec);
        const std::string k_OwnerColon =
            !k_Owner.empty() ? std::string(LastSegment(k_Owner)) + "::" + k_Rec->m_Name : std::string{};
        const std::string k_OwnerDot =
            !k_Owner.empty() ? std::string(LastSegment(k_Owner)) + "." + k_Rec->m_Name : std::string{};

        const bool k_ExactCaseInsensitive = MatchesExactPathFieldIgnoreCase(*k_Rec, query) >= 0 ||
                                            MatchesExactPathFieldIgnoreCase(*k_Rec, k_ColonQuery) >= 0 ||
                                            EqualsIgnoreCaseAscii(k_Rec->m_Name, query) ||
                                            (!k_OwnerColon.empty() && EqualsIgnoreCaseAscii(k_OwnerColon, query)) ||
                                            (!k_OwnerDot.empty() && EqualsIgnoreCaseAscii(k_OwnerDot, query));
        if (k_ExactCaseInsensitive)
        {
            ranked.push_back(Candidate{.m_Tier = 0, .m_Dist = 0, .m_Text = std::string(k_Display)});
            continue;
        }

        bool prefixHit = StartsWithIgnoreCaseAscii(k_Rec->m_Name, query) ||
                         StartsWithIgnoreCaseAscii(k_Display, k_ColonQuery) ||
                         (!k_OwnerColon.empty() && StartsWithIgnoreCaseAscii(k_OwnerColon, k_ColonQuery));
        if (!prefixHit)
        {
            for (const auto& pubPath : k_Rec->m_PublicPaths)
            {
                if (StartsWithIgnoreCaseAscii(pubPath, k_ColonQuery))
                {
                    prefixHit = true;
                    break;
                }
            }
        }
        if (prefixHit)
        {
            ranked.push_back(Candidate{.m_Tier = 1, .m_Dist = 0, .m_Text = std::string(k_Display)});
            continue;
        }

        size_t bestDist = k_MaxDist + 1;
        if (!k_HasQualifier)
        {
            bestDist = std::min(bestDist, BoundedEditDistanceIgnoreCase(query, k_Rec->m_Name, k_MaxDist));
            if (!k_Owner.empty())
            {
                bestDist = std::min(bestDist, BoundedEditDistanceIgnoreCase(query, LastSegment(k_Owner), k_MaxDist));
            }
        }
        else
        {
            bestDist = std::min(bestDist, BoundedEditDistanceIgnoreCase(k_ColonQuery, k_Display, k_MaxDist));
            for (const auto& pubPath : k_Rec->m_PublicPaths)
            {
                bestDist = std::min(bestDist, BoundedEditDistanceIgnoreCase(k_ColonQuery, pubPath, k_MaxDist));
            }
            if (!k_OwnerColon.empty())
            {
                bestDist = std::min(bestDist, BoundedEditDistanceIgnoreCase(k_ColonQuery, k_OwnerColon, k_MaxDist));
            }
        }

        if (bestDist <= k_MaxDist)
        {
            ranked.push_back(Candidate{.m_Tier = 2, .m_Dist = bestDist, .m_Text = std::string(k_Display)});
        }
    }

    const auto k_CandLess = [](const Candidate& a, const Candidate& b) noexcept -> bool
    {
        if (a.m_Tier != b.m_Tier)
        {
            return a.m_Tier < b.m_Tier;
        }
        if (a.m_Dist != b.m_Dist)
        {
            return a.m_Dist < b.m_Dist;
        }
        return AsciiLess(a.m_Text, b.m_Text);
    };
    std::sort(ranked.begin(), ranked.end(), k_CandLess);

    std::vector<std::string> suggestions;
    suggestions.reserve(k_MaxSuggestions);
    for (const auto& cand : ranked)
    {
        if (std::find(suggestions.begin(), suggestions.end(), cand.m_Text) != suggestions.end())
        {
            continue;
        }
        suggestions.push_back(cand.m_Text);
        if (suggestions.size() >= k_MaxSuggestions)
        {
            break;
        }
    }
    return suggestions;
}

void PushUniqueTokenInto(std::vector<std::string>& out, std::string_view token, std::string& scratch)
{
    if (token.empty())
    {
        return;
    }
    ToLowerAsciiInto(token, scratch);
    for (const auto& existing : out)
    {
        if (existing == scratch)
        {
            return;
        }
    }
    out.push_back(scratch);
}

void SplitCamelAndPushInto(std::vector<std::string>& out, std::string_view chunk, bool keepJoined, std::string& scratch)
{
    if (chunk.empty())
    {
        return;
    }
    size_t start = 0;
    size_t parts = 0;
    for (size_t i = 1; i < chunk.size(); ++i)
    {
        const char k_Prev = chunk[i - 1];
        const char k_Curr = chunk[i];
        const bool k_HasNext = i + 1 < chunk.size();
        const bool k_NextLower = k_HasNext && IsAsciiLower(chunk[i + 1]);
        const bool k_LowerToUpper = (IsAsciiLower(k_Prev) || IsAsciiDigit(k_Prev)) && IsAsciiUpper(k_Curr);
        const bool k_AcronymEnd = IsAsciiUpper(k_Prev) && IsAsciiUpper(k_Curr) && k_NextLower;
        if (k_LowerToUpper || k_AcronymEnd)
        {
            PushUniqueTokenInto(out, chunk.substr(start, i - start), scratch);
            start = i;
            ++parts;
        }
    }
    PushUniqueTokenInto(out, chunk.substr(start), scratch);
    ++parts;
    if (keepJoined && parts > 1)
    {
        PushUniqueTokenInto(out, chunk, scratch);
    }
}

void TokenizeTextInto(std::string_view text, bool keepJoined, std::vector<std::string>& out, std::string& scratch)
{
    out.clear();
    size_t pos = 0;
    while (pos < text.size())
    {
        while (pos < text.size() && !IsAsciiAlnum(text[pos]))
        {
            ++pos;
        }
        const size_t k_Start = pos;
        while (pos < text.size() && IsAsciiAlnum(text[pos]))
        {
            ++pos;
        }
        if (pos > k_Start)
        {
            SplitCamelAndPushInto(out, text.substr(k_Start, pos - k_Start), keepJoined, scratch);
        }
    }
}

auto TokenizeText(std::string_view text, bool keepJoined) -> std::vector<std::string>
{
    std::vector<std::string> tokens;
    std::string scratch;
    TokenizeTextInto(text, keepJoined, tokens, scratch);
    return tokens;
}

auto SummaryContainsToken(std::string_view summary, std::string_view lowerTerm) noexcept -> bool
{
    if (lowerTerm.empty() || summary.size() < lowerTerm.size())
    {
        return false;
    }
    size_t pos = 0;
    while (pos < summary.size())
    {
        while (pos < summary.size() && !IsAsciiAlnum(summary[pos]))
        {
            ++pos;
        }
        const size_t k_ChunkStart = pos;
        while (pos < summary.size() && IsAsciiAlnum(summary[pos]))
        {
            ++pos;
        }
        if (pos - k_ChunkStart < lowerTerm.size())
        {
            continue;
        }
        const std::string_view k_Chunk = summary.substr(k_ChunkStart, pos - k_ChunkStart);
        size_t start = 0;
        for (size_t i = 1; i < k_Chunk.size(); ++i)
        {
            const char k_Prev = k_Chunk[i - 1];
            const char k_Curr = k_Chunk[i];
            const bool k_HasNext = i + 1 < k_Chunk.size();
            const bool k_NextLower = k_HasNext && IsAsciiLower(k_Chunk[i + 1]);
            const bool k_LowerToUpper = (IsAsciiLower(k_Prev) || IsAsciiDigit(k_Prev)) && IsAsciiUpper(k_Curr);
            const bool k_AcronymEnd = IsAsciiUpper(k_Prev) && IsAsciiUpper(k_Curr) && k_NextLower;
            if (k_LowerToUpper || k_AcronymEnd)
            {
                if (EqualsLowerAscii(k_Chunk.substr(start, i - start), lowerTerm))
                {
                    return true;
                }
                start = i;
            }
        }
        if (EqualsLowerAscii(k_Chunk.substr(start), lowerTerm))
        {
            return true;
        }
    }
    return false;
}

auto SplitQueryChunks(std::string_view query) -> std::vector<std::string>
{
    std::vector<std::string> chunks;
    size_t pos = 0;
    const auto k_IsDelim = [](char ch) noexcept -> bool
    {
        return IsAsciiWhitespace(ch) || ch == ':' || ch == '.';
    };
    while (pos < query.size())
    {
        while (pos < query.size() && k_IsDelim(query[pos]))
        {
            ++pos;
        }
        const size_t k_Start = pos;
        while (pos < query.size() && !k_IsDelim(query[pos]))
        {
            ++pos;
        }
        if (pos > k_Start)
        {
            chunks.push_back(ToLowerAscii(query.substr(k_Start, pos - k_Start)));
        }
    }
    return chunks;
}

auto ContainsToken(const std::vector<std::string>& tokens, std::string_view term) noexcept -> bool
{
    return std::find(tokens.begin(), tokens.end(), term) != tokens.end();
}

auto ContainsPrefixToken(const std::vector<std::string>& tokens, std::string_view term) noexcept -> bool
{
    if (term.empty())
    {
        return false;
    }
    for (const auto& token : tokens)
    {
        if (token.starts_with(term))
        {
            return true;
        }
    }
    return false;
}

constexpr std::array<std::string_view, 4> k_SynAppend = {"append", "push", "add", "insert"};
constexpr std::array<std::string_view, 7> k_SynSequence = {"vec",       "vector", "list", "array",
                                                           "arraylist", "slice",  "deque"};
constexpr std::array<std::string_view, 5> k_SynRead = {"read", "load", "open", "parse", "get"};
constexpr std::array<std::string_view, 6> k_SynText = {"text", "str", "string", "stringview", "utf8", "read_to_string"};
constexpr std::array<std::string_view, 6> k_SynFile = {"file",      "fs",         "path",
                                                       "read_file", "write_file", "read_to_string"};
constexpr std::array<std::string_view, 4> k_SynMap = {"map", "dict", "hash", "orderedmap"};
constexpr std::array<std::string_view, 6> k_SynDelete = {"delete", "remove", "erase", "pop", "clear", "remove_file"};
constexpr std::array<std::string_view, 5> k_SynWrite = {"write", "save", "write_file", "write_atomic", "fmt"};
constexpr std::array<std::string_view, 6> k_SynError = {"err", "error", "fail", "result", "fails", "try"};
constexpr std::array<std::string_view, 5> k_SynAsync = {"async", "task", "spawn", "await", "future"};

constexpr std::array<std::span<const std::string_view>, 10> k_SynonymGroups = {
    std::span<const std::string_view>{k_SynAppend}, std::span<const std::string_view>{k_SynSequence},
    std::span<const std::string_view>{k_SynRead},   std::span<const std::string_view>{k_SynText},
    std::span<const std::string_view>{k_SynFile},   std::span<const std::string_view>{k_SynMap},
    std::span<const std::string_view>{k_SynDelete}, std::span<const std::string_view>{k_SynWrite},
    std::span<const std::string_view>{k_SynError},  std::span<const std::string_view>{k_SynAsync},
};

auto CollectSynonyms(std::string_view term) -> std::vector<std::string_view>
{
    std::vector<std::string_view> result;
    for (const auto k_Group : k_SynonymGroups)
    {
        bool inGroup = false;
        for (const std::string_view k_Entry : k_Group)
        {
            if (k_Entry == term)
            {
                inGroup = true;
                break;
            }
        }
        if (!inGroup)
        {
            continue;
        }
        for (const std::string_view k_Entry : k_Group)
        {
            if (k_Entry == term)
            {
                continue;
            }
            if (std::find(result.begin(), result.end(), k_Entry) == result.end())
            {
                result.push_back(k_Entry);
            }
        }
    }
    return result;
}

auto IsModuleBoostTerm(std::string_view term) noexcept -> bool
{
    return term == "json" || term == "toml" || term == "xml" || term == "csv";
}

struct RecordTokens
{
    std::string m_LowerName;
    std::string m_LowerOwnerLast;
    std::vector<std::string> m_NameTokens;
    std::vector<std::string> m_OwnerTokens;
    std::vector<std::string> m_ModuleTokens;
    std::vector<std::string> m_PathTokens;
    std::vector<std::string> m_ExtraPathScratch;
    std::string m_TokenScratch;
};

void BuildRecordTokensInto(const SymbolRecord& rec, RecordTokens& rt, bool includeModAndPath = true)
{
    const std::string_view k_Owner = OwnerView(rec);
    ToLowerAsciiInto(rec.m_Name, rt.m_LowerName);
    ToLowerAsciiInto(LastSegment(k_Owner), rt.m_LowerOwnerLast);
    TokenizeTextInto(rec.m_Name, true, rt.m_NameTokens, rt.m_TokenScratch);
    TokenizeTextInto(k_Owner, true, rt.m_OwnerTokens, rt.m_TokenScratch);
    if (!includeModAndPath)
    {
        return;
    }
    TokenizeTextInto(rec.m_Module, true, rt.m_ModuleTokens, rt.m_TokenScratch);
    TokenizeTextInto(rec.m_Path, true, rt.m_PathTokens, rt.m_TokenScratch);
    for (const auto& pubPath : rec.m_PublicPaths)
    {
        if (pubPath == rec.m_Path)
        {
            continue;
        }
        TokenizeTextInto(pubPath, true, rt.m_ExtraPathScratch, rt.m_TokenScratch);
        for (const auto& tok : rt.m_ExtraPathScratch)
        {
            PushUniqueTokenInto(rt.m_PathTokens, tok, rt.m_TokenScratch);
        }
    }
}

auto SynonymMatchesRecord(std::string_view syn, const SymbolRecord& rec, const RecordTokens& rt) noexcept -> int
{
    // Returns: 2 = matches name/owner, 1 = matches module/path, 0 = no match.
    if (rt.m_LowerName == syn || rt.m_LowerOwnerLast == syn || ContainsToken(rt.m_NameTokens, syn) ||
        ContainsToken(rt.m_OwnerTokens, syn))
    {
        return 2;
    }
    if (ContainsToken(rt.m_ModuleTokens, syn) || ContainsToken(rt.m_PathTokens, syn) ||
        HasModuleSegment(rec.m_Module, syn))
    {
        return 1;
    }
    if (syn == "fails" && rec.m_FailsKnown && rec.m_Fails.has_value() && !rec.m_Fails->empty())
    {
        return 1;
    }
    return 0;
}

auto ClampScore(int score, int minScore, int maxScore) noexcept -> int
{
    return std::max(minScore, std::min(maxScore, score));
}

auto NextSegmentReverse(std::string_view& path) noexcept -> std::string_view
{
    while (!path.empty() && (path.back() == ':' || path.back() == '.'))
    {
        path.remove_suffix(1);
    }
    if (path.empty())
    {
        return {};
    }
    const size_t k_ColonPos = path.rfind("::");
    const size_t k_DotPos = path.rfind('.');
    size_t segStart = 0;
    size_t trimTo = 0;
    if (k_ColonPos != std::string_view::npos && (k_DotPos == std::string_view::npos || k_ColonPos + 2 > k_DotPos + 1))
    {
        segStart = k_ColonPos + 2;
        trimTo = k_ColonPos;
    }
    else if (k_DotPos != std::string_view::npos)
    {
        segStart = k_DotPos + 1;
        trimTo = k_DotPos;
    }
    const std::string_view k_Seg = path.substr(segStart);
    path = path.substr(0, trimTo);
    return k_Seg;
}

auto OwnerMatchesQualified(std::string_view recOwner, std::string_view recModule, std::string_view queryOwner,
                           bool& outExactCase) noexcept -> bool
{
    const bool k_OwnerHasQual =
        recOwner.find("::") != std::string_view::npos || recOwner.find('.') != std::string_view::npos;
    std::string_view qRem = queryOwner;
    std::string_view oRem = recOwner;
    std::string_view mRem = k_OwnerHasQual ? std::string_view{} : recModule;
    size_t matchedSegments = 0;
    bool exactCase = true;

    for (;;)
    {
        const std::string_view k_QSeg = NextSegmentReverse(qRem);
        if (k_QSeg.empty())
        {
            if (matchedSegments == 0)
            {
                return false;
            }
            outExactCase = exactCase;
            return true;
        }
        std::string_view cSeg = NextSegmentReverse(oRem);
        if (cSeg.empty())
        {
            cSeg = NextSegmentReverse(mRem);
        }
        if (cSeg.empty() || !EqualsIgnoreCaseAscii(cSeg, k_QSeg))
        {
            return false;
        }
        if (cSeg != k_QSeg)
        {
            exactCase = false;
        }
        ++matchedSegments;
    }
}

auto MatchTier0Or1(const SymbolRecord& rec, const RecordTokens& rt, std::string_view trimmed,
                   const SplitQualified& split, std::string_view colonQuery, const std::vector<std::string>& chunks,
                   std::string_view& outReason) -> int
{
    // Tier 0: exact public path match (case-insensitive, or '.' normalized to '::').
    const int k_ExactPath = MatchesExactPathFieldIgnoreCase(rec, trimmed);
    if (k_ExactPath >= 0)
    {
        outReason = "exact_path";
        return k_ExactPath;
    }
    if (split.m_IsDot)
    {
        const int k_NormPath = MatchesExactPathFieldIgnoreCase(rec, colonQuery);
        if (k_NormPath >= 0)
        {
            outReason = "exact_path";
            return 2 + k_NormPath;
        }
    }

    const std::string_view k_RecOwner = OwnerView(rec);

    // Tier 1: exact Owner + member match (from Owner::member, Owner.member, or "Owner member").
    if (split.m_HasSep && !k_RecOwner.empty())
    {
        bool exactOwnerCase = false;
        if (OwnerMatchesQualified(k_RecOwner, rec.m_Module, split.m_Owner, exactOwnerCase) &&
            EqualsIgnoreCaseAscii(rec.m_Name, split.m_Member))
        {
            const bool k_ExactCase = exactOwnerCase && rec.m_Name == split.m_Member;
            const bool k_SepMatches = split.m_IsDoubleColon ? rec.m_Associated : !rec.m_Associated;
            outReason = "owner_and_member";
            return (k_ExactCase && k_SepMatches) ? 10 : 11;
        }
    }
    if (chunks.size() == 2 && !k_RecOwner.empty())
    {
        bool exactOwnerCase = false;
        if (OwnerMatchesQualified(k_RecOwner, rec.m_Module, chunks[0], exactOwnerCase) && rt.m_LowerName == chunks[1])
        {
            outReason = "owner_and_member";
            return 10;
        }
    }

    // Tier 1: exact unqualified symbol name match.
    if (chunks.size() == 1 && !split.m_HasSep && EqualsIgnoreCaseAscii(rec.m_Name, trimmed))
    {
        const int k_CasePenalty = rec.m_Name == trimmed ? 0 : 1;
        const int k_OwnerPenalty = k_RecOwner.empty() ? 0 : 1;
        outReason = "exact_name";
        return 10 + k_CasePenalty + k_OwnerPenalty;
    }

    return -1;
}

auto EvaluateQueryScore(const SymbolRecord& rec, const RecordTokens& rt, const std::vector<std::string>& terms,
                        const std::vector<std::vector<std::string_view>>& termSynonyms, bool hasModuleBoostTerm,
                        std::string_view& outReason) -> int
{
    if (terms.empty())
    {
        return -1;
    }

    size_t directHits = 0;
    size_t directExactHits = 0;
    size_t nameExactHits = 0;
    size_t ownerExactHits = 0;
    size_t prefixOnlyHits = 0;
    size_t synHits = 0;
    size_t synNameHits = 0;
    size_t summaryHits = 0;
    bool moduleBoostMatch = false;

    for (size_t termIdx = 0; termIdx < terms.size(); ++termIdx)
    {
        const auto& term = terms[termIdx];
        if (hasModuleBoostTerm && IsModuleBoostTerm(term) && HasModuleSegment(rec.m_Module, term))
        {
            moduleBoostMatch = true;
        }

        const bool k_InNameExact = ContainsToken(rt.m_NameTokens, term) || rt.m_LowerName == term;
        const bool k_InOwnerExact = ContainsToken(rt.m_OwnerTokens, term) || rt.m_LowerOwnerLast == term;
        const bool k_InModExact = ContainsToken(rt.m_ModuleTokens, term);
        const bool k_InPathExact = ContainsToken(rt.m_PathTokens, term);

        if (k_InNameExact || k_InOwnerExact || k_InModExact || k_InPathExact)
        {
            ++directHits;
            ++directExactHits;
            if (k_InNameExact)
            {
                ++nameExactHits;
            }
            if (k_InOwnerExact)
            {
                ++ownerExactHits;
            }
            continue;
        }

        const bool k_InAnyPrefix =
            ContainsPrefixToken(rt.m_NameTokens, term) || ContainsPrefixToken(rt.m_OwnerTokens, term) ||
            ContainsPrefixToken(rt.m_ModuleTokens, term) || ContainsPrefixToken(rt.m_PathTokens, term);
        if (k_InAnyPrefix)
        {
            ++directHits;
            ++prefixOnlyHits;
            continue;
        }

        const auto& syns = termSynonyms[termIdx];
        int bestSyn = 0;
        for (const std::string_view k_Syn : syns)
        {
            bestSyn = std::max(bestSyn, SynonymMatchesRecord(k_Syn, rec, rt));
            if (bestSyn == 2)
            {
                break;
            }
        }
        if (bestSyn > 0)
        {
            ++synHits;
            if (bestSyn == 2)
            {
                ++synNameHits;
            }
            continue;
        }

        if (SummaryContainsToken(rec.m_Summary, term))
        {
            ++summaryHits;
            continue;
        }
        for (const std::string_view k_Syn : syns)
        {
            if (SummaryContainsToken(rec.m_Summary, k_Syn))
            {
                ++summaryHits;
                break;
            }
        }
    }

    const size_t k_Total = terms.size();
    const size_t k_CoveredNoSummary = directHits + synHits;
    const size_t k_CoveredAll = k_CoveredNoSummary + summaryHits;
    if (k_CoveredAll == 0)
    {
        return -1;
    }

    const int k_Boost = moduleBoostMatch ? 4 : 0;
    const int k_ExtraNameTokens =
        rt.m_NameTokens.size() > nameExactHits ? static_cast<int>(rt.m_NameTokens.size() - nameExactHits) : 0;

    // Tier 2 (20..39): all query terms match directly in path/module/owner/name tokens.
    if (directHits == k_Total)
    {
        const int k_Base = prefixOnlyHits == 0 ? 20 : 26;
        outReason = prefixOnlyHits == 0 ? "all_terms" : "token_prefix";
        const int k_NotInNamePenalty = static_cast<int>((k_Total - nameExactHits) * 2);
        const int k_OwnerBonus = ownerExactHits > 0 ? -1 : 0;
        const int k_LenPenalty = std::min(k_ExtraNameTokens, 6);
        const int k_Score = k_Base + k_NotInNamePenalty + k_LenPenalty + k_OwnerBonus - k_Boost;
        return ClampScore(k_Score, 20, 39);
    }

    // Tier 3 (40..59): all query terms covered via (path/owner/name + synonyms [+ summary]).
    if (k_CoveredAll == k_Total)
    {
        if (k_CoveredNoSummary == k_Total)
        {
            outReason = "synonym";
            const int k_SynPenalty = static_cast<int>(synHits * 2);
            const int k_ModSynPenalty = static_cast<int>(synHits - synNameHits);
            const int k_DirectBonus = nameExactHits > 0 ? -1 : 0;
            const int k_LenPenalty = std::min(k_ExtraNameTokens, 4);
            const int k_Score = 40 + k_SynPenalty + k_ModSynPenalty + k_LenPenalty + k_DirectBonus - k_Boost;
            return ClampScore(k_Score, 40, 49);
        }
        outReason = "summary";
        const int k_SumPenalty = static_cast<int>(summaryHits * 2 + synHits);
        const int k_LenPenalty = std::min(k_ExtraNameTokens, 3);
        const int k_Score = 50 + k_SumPenalty + k_LenPenalty - k_Boost;
        return ClampScore(k_Score, 50, 59);
    }

    // Tier 4 (60..79): partial multi-term, synonym, prefix, or summary match.
    const size_t k_Missed = k_Total - k_CoveredAll;
    const int k_MissPenalty = static_cast<int>((k_Missed * 10) / k_Total);
    const int k_KindPenalty = (directExactHits > 0) ? 0 : (prefixOnlyHits > 0 ? 2 : (synHits > 0 ? 3 : 6));
    const int k_LenPenalty = std::min(k_ExtraNameTokens, 4);
    if (directHits > 0)
    {
        outReason = prefixOnlyHits > directExactHits ? "token_prefix" : "all_terms";
    }
    else if (synHits > 0)
    {
        outReason = "synonym";
    }
    else
    {
        outReason = "summary";
    }
    const int k_Score = 60 + k_MissPenalty + k_KindPenalty + k_LenPenalty - k_Boost;
    return ClampScore(k_Score, 60, 79);
}

auto EvaluateFuzzyScore(const RecordTokens& rt, const std::vector<std::string>& terms) -> int
{
    if (terms.empty() || terms.size() > 2)
    {
        return -1;
    }

    bool anyEligible = false;
    size_t bestDist = k_FuzzyMaxDist + 1;
    bool matchedOwner = false;

    for (const auto& term : terms)
    {
        if (term.size() < k_FuzzyMinTokenLen)
        {
            continue;
        }
        anyEligible = true;

        const size_t k_NameDist = BoundedEditDistanceIgnoreCase(term, rt.m_LowerName, k_FuzzyMaxDist);
        if (k_NameDist < bestDist)
        {
            bestDist = k_NameDist;
            matchedOwner = false;
        }
        for (const auto& tok : rt.m_NameTokens)
        {
            if (tok.size() < k_FuzzyMinTokenLen)
            {
                continue;
            }
            const size_t k_TokDist = BoundedEditDistanceIgnoreCase(term, tok, k_FuzzyMaxDist);
            if (k_TokDist < bestDist)
            {
                bestDist = k_TokDist;
                matchedOwner = false;
            }
        }
        if (!rt.m_LowerOwnerLast.empty())
        {
            const size_t k_OwnerDist = BoundedEditDistanceIgnoreCase(term, rt.m_LowerOwnerLast, k_FuzzyMaxDist);
            if (k_OwnerDist < bestDist)
            {
                bestDist = k_OwnerDist;
                matchedOwner = true;
            }
        }
        for (const auto& tok : rt.m_OwnerTokens)
        {
            if (tok.size() < k_FuzzyMinTokenLen)
            {
                continue;
            }
            const size_t k_TokDist = BoundedEditDistanceIgnoreCase(term, tok, k_FuzzyMaxDist);
            if (k_TokDist < bestDist)
            {
                bestDist = k_TokDist;
                matchedOwner = true;
            }
        }
    }

    if (!anyEligible || bestDist > k_FuzzyMaxDist)
    {
        return -1;
    }

    const int k_Score = 80 + static_cast<int>(bestDist * 5) + (matchedOwner ? 1 : 0);
    return ClampScore(k_Score, 80, 99);
}

void DeduplicateAndSortHits(std::vector<SearchHit>& hits)
{
    const auto k_IdScoreLess = [](const SearchHit& a, const SearchHit& b) noexcept -> bool
    {
        if (SameRecordIdentity(*a.m_Record, *b.m_Record))
        {
            return a.m_Score < b.m_Score;
        }
        return RecordIdentityLess(*a.m_Record, *b.m_Record);
    };
    const auto k_SameId = [](const SearchHit& a, const SearchHit& b) noexcept -> bool
    {
        return SameRecordIdentity(*a.m_Record, *b.m_Record);
    };
    std::sort(hits.begin(), hits.end(), k_IdScoreLess);
    hits.erase(std::unique(hits.begin(), hits.end(), k_SameId), hits.end());

    const auto k_RankLess = [](const SearchHit& a, const SearchHit& b) noexcept -> bool
    {
        if (a.m_Score != b.m_Score)
        {
            return a.m_Score < b.m_Score;
        }
        return CompareRecordOrder(*a.m_Record, *b.m_Record);
    };
    std::sort(hits.begin(), hits.end(), k_RankLess);
}

} // namespace

auto ResolveExactApi(const SymbolIndex& index, std::string_view query, const LookupFilter& filter) -> ExactLookupResult
{
    const std::string_view k_Trimmed = TrimAscii(query);
    if (k_Trimmed.empty())
    {
        return ExactLookupResult{};
    }

    std::vector<const SymbolRecord*> filtered;
    filtered.reserve(index.m_Records.size());
    for (const auto& rec : index.m_Records)
    {
        if (MatchesFilter(rec, filter))
        {
            filtered.push_back(&rec);
        }
    }

    // Tier A: exact match against m_Path, m_Definition, or any m_PublicPaths.
    std::vector<const SymbolRecord*> exactMatches;
    for (const SymbolRecord* const k_Rec : filtered)
    {
        if (MatchesExactPathField(*k_Rec, k_Trimmed))
        {
            exactMatches.push_back(k_Rec);
        }
    }
    if (!exactMatches.empty())
    {
        return MakeExactResult(std::move(exactMatches));
    }

    // Tier B: Owner::member or Owner.member lookup.
    const SplitQualified k_Split = TrySplitQualified(k_Trimmed);
    if (k_Split.m_HasSep)
    {
        std::vector<const SymbolRecord*> colonPathMatches;
        if (k_Split.m_IsDot)
        {
            const std::string k_ColonQuery = ReplaceDotsWithDoubleColon(k_Trimmed);
            for (const SymbolRecord* const k_Rec : filtered)
            {
                if (MatchesExactPathField(*k_Rec, k_ColonQuery))
                {
                    colonPathMatches.push_back(k_Rec);
                }
            }
        }

        const auto k_SelectBySep = [&](std::vector<const SymbolRecord*> matches) -> ExactLookupResult
        {
            DeduplicateAndSortRecords(matches);
            if (matches.empty())
            {
                return ExactLookupResult{};
            }
            std::vector<const SymbolRecord*> preferred;
            for (const SymbolRecord* const k_Rec : matches)
            {
                const bool k_Pref = k_Split.m_IsDoubleColon ? k_Rec->m_Associated : !k_Rec->m_Associated;
                if (k_Pref)
                {
                    preferred.push_back(k_Rec);
                }
            }
            if (!preferred.empty())
            {
                return MakeExactResult(std::move(preferred));
            }
            return MakeExactResult(std::move(matches));
        };

        if (!colonPathMatches.empty())
        {
            return k_SelectBySep(std::move(colonPathMatches));
        }

        const bool k_OwnerQualified = k_Split.m_Owner.find("::") != std::string_view::npos;
        std::vector<const SymbolRecord*> ownerMemberMatches;
        for (const SymbolRecord* const k_Rec : filtered)
        {
            const std::string_view k_Owner = OwnerView(*k_Rec);
            if (k_Rec->m_Name != k_Split.m_Member || k_Owner.empty())
            {
                continue;
            }
            if (k_OwnerQualified)
            {
                if (MatchesQualifiedOwner(*k_Rec, k_Split.m_Owner, k_Split.m_Member))
                {
                    ownerMemberMatches.push_back(k_Rec);
                }
            }
            else if (k_Owner == k_Split.m_Owner || EndsWithSegment(k_Owner, k_Split.m_Owner))
            {
                ownerMemberMatches.push_back(k_Rec);
            }
        }
        if (!ownerMemberMatches.empty())
        {
            return k_SelectBySep(std::move(ownerMemberMatches));
        }
    }

    // Tier C: short unqualified name (no "::" and no ".").
    const bool k_HasQualifier =
        k_Trimmed.find("::") != std::string_view::npos || k_Trimmed.find('.') != std::string_view::npos;
    if (!k_HasQualifier)
    {
        std::vector<const SymbolRecord*> shortMatches;
        for (const SymbolRecord* const k_Rec : filtered)
        {
            if (k_Rec->m_Name == k_Trimmed)
            {
                shortMatches.push_back(k_Rec);
            }
        }
        if (!shortMatches.empty())
        {
            return MakeExactResult(std::move(shortMatches));
        }
    }

    // Tier D: not found — return bounded deterministic suggestions without fabricating declarations.
    return ExactLookupResult{
        .m_Status = ExactLookupResult::Status::NotFound,
        .m_Match = nullptr,
        .m_Candidates = {},
        .m_Suggestions = BuildSuggestions(filtered, k_Trimmed, k_Split),
    };
}

auto SearchSymbols(const SymbolIndex& index, std::string_view query, const LookupFilter& filter)
    -> std::vector<SearchHit>
{
    const std::string_view k_Trimmed = TrimAscii(query);
    if (k_Trimmed.empty())
    {
        return {};
    }

    const SplitQualified k_Split = TrySplitQualified(k_Trimmed);
    const std::string k_ColonQuery = k_Split.m_IsDot ? ReplaceDotsWithDoubleColon(k_Trimmed) : std::string{};
    const std::vector<std::string> k_Chunks = SplitQueryChunks(k_Trimmed);
    const std::vector<std::string> k_Terms = TokenizeText(k_Trimmed, false);

    std::vector<std::vector<std::string_view>> termSynonyms;
    termSynonyms.reserve(k_Terms.size());
    bool hasModuleBoostTerm = false;
    for (const auto& term : k_Terms)
    {
        if (IsModuleBoostTerm(term))
        {
            hasModuleBoostTerm = true;
        }
        termSynonyms.push_back(CollectSynonyms(term));
    }

    const bool k_MayNeedFuzzy = k_Terms.size() >= 1 && k_Terms.size() <= 2;
    std::vector<const SymbolRecord*> filtered;
    if (k_MayNeedFuzzy)
    {
        filtered.reserve(index.m_Records.size());
    }

    RecordTokens rt;
    std::vector<SearchHit> hits;
    for (const auto& rec : index.m_Records)
    {
        if (!MatchesFilter(rec, filter))
        {
            continue;
        }
        BuildRecordTokensInto(rec, rt, true);

        std::string_view reason;
        int score = MatchTier0Or1(rec, rt, k_Trimmed, k_Split, k_ColonQuery, k_Chunks, reason);
        if (score < 0)
        {
            score = EvaluateQueryScore(rec, rt, k_Terms, termSynonyms, hasModuleBoostTerm, reason);
        }
        if (score >= 0)
        {
            hits.push_back(SearchHit{
                .m_Score = score,
                .m_MatchReason = std::string(reason),
                .m_Record = &rec,
            });
        }

        if (k_MayNeedFuzzy)
        {
            filtered.push_back(&rec);
        }
    }

    DeduplicateAndSortHits(hits);

    // Tier 5 (80..99): fuzzy edit-distance <= 2 only when query has 1-2 tokens and non-fuzzy hits are scarce.
    if (k_MayNeedFuzzy && hits.size() < k_FuzzyMinNonFuzzyHits)
    {
        for (const SymbolRecord* const k_Rec : filtered)
        {
            BuildRecordTokensInto(*k_Rec, rt, false);
            const int k_FuzzyScore = EvaluateFuzzyScore(rt, k_Terms);
            if (k_FuzzyScore >= 0)
            {
                hits.push_back(SearchHit{
                    .m_Score = k_FuzzyScore,
                    .m_MatchReason = "fuzzy",
                    .m_Record = k_Rec,
                });
            }
        }
        DeduplicateAndSortHits(hits);
    }

    return hits;
}

namespace
{

auto LoadOrBuildStdIndexImpl(const TargetDescription& target, LanguageMode mode, SymbolIndexParseMode parseMode,
                             SymbolIndex& outIndex, std::string* outRawText,
                             std::vector<std::pair<size_t, size_t>>* outSpans, bool* outHasRawSlices,
                             std::optional<QueryError>& outError) -> bool
{
    outError.reset();
    if (outHasRawSlices != nullptr)
    {
        *outHasRawSlices = false;
    }
    const std::string_view k_TargetName =
        target.m_Name != nullptr ? std::string_view(target.m_Name) : std::string_view{};
    const std::string_view k_ModeName = LanguageModeName(mode);

    auto bundleRes = LoadAgentStdIndex(k_TargetName, false);
    if (bundleRes.m_Error.has_value())
    {
        outError = std::move(bundleRes.m_Error);
        return false;
    }

    std::string bundledTarget;
    std::string bundledMode;
    if (bundleRes.m_StdIndexText.has_value())
    {
        auto parsed = SymbolIndexFromJsonText(*bundleRes.m_StdIndexText, parseMode, outSpans);
        if (!parsed.has_value())
        {
            outError = QueryError{
                .m_Code = "index_mismatch",
                .m_Message = "invalid standard library symbol index schema in agent bundle; reinstall Agni or set "
                             "AGNI_AGENT_BUNDLE_DIR",
                .m_CauseCode = std::nullopt,
                .m_Candidates = {},
                .m_NextArgv = {},
            };
            return false;
        }
        if (parsed->m_Target == k_TargetName && parsed->m_LanguageMode == k_ModeName)
        {
            outIndex = std::move(*parsed);
            if (outRawText != nullptr)
            {
                *outRawText = std::move(*bundleRes.m_StdIndexText);
            }
            if (outHasRawSlices != nullptr)
            {
                *outHasRawSlices = true;
            }
            return true;
        }
        bundledTarget = parsed->m_Target;
        bundledMode = parsed->m_LanguageMode;
    }

    const auto k_StdRoot = LocateStdlibRoot();
    if (!k_StdRoot.has_value())
    {
        std::string message = "standard library sources are unavailable to build symbol index for target \"" +
                              std::string(k_TargetName) + "\" (language mode \"" + std::string(k_ModeName) + "\")";
        if (!bundledTarget.empty())
        {
            message += "; bundled index targets \"" + bundledTarget + "\" (language mode \"" + bundledMode + "\")";
        }
        outError = QueryError{
            .m_Code = "scope_unavailable",
            .m_Message = std::move(message),
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    std::string buildError;
    if (!BuildStdlibIndex(target, mode, *k_StdRoot, outIndex, buildError))
    {
        outError = QueryError{
            .m_Code = "scope_unavailable",
            .m_Message = "failed to build standard library symbol index for target \"" + std::string(k_TargetName) +
                         "\": " + buildError,
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
        return false;
    }

    return true;
}

} // namespace

auto LoadOrBuildStdIndex(const TargetDescription& target, LanguageMode mode, SymbolIndex& outIndex,
                         std::optional<QueryError>& outError) -> bool
{
    return LoadOrBuildStdIndexImpl(target, mode, SymbolIndexParseMode::Full, outIndex, nullptr, nullptr, nullptr,
                                   outError);
}

auto LoadOrBuildStdIndexForSearch(const TargetDescription& target, LanguageMode mode, SymbolIndex& outIndex,
                                  std::optional<QueryError>& outError) -> bool
{
    return LoadOrBuildStdIndexImpl(target, mode, SymbolIndexParseMode::SearchFields, outIndex, nullptr, nullptr,
                                   nullptr, outError);
}

auto LoadOrBuildStdIndexForApi(const TargetDescription& target, LanguageMode mode, StdIndexLookupSession& outSession,
                               std::optional<QueryError>& outError) -> bool
{
    outSession.m_RawJsonText.clear();
    outSession.m_RecordSpans.clear();
    outSession.m_HasRawSlices = false;
    return LoadOrBuildStdIndexImpl(target, mode, SymbolIndexParseMode::LookupHeader, outSession.m_Index,
                                   &outSession.m_RawJsonText, &outSession.m_RecordSpans, &outSession.m_HasRawSlices,
                                   outError);
}

auto HydrateStdRecord(const StdIndexLookupSession& session, const SymbolRecord& headerRec, SymbolRecord& outFullRec)
    -> HydrateStdStatus
{
    if (!session.m_HasRawSlices)
    {
        return HydrateStdStatus::NotStdRecord;
    }
    const auto& records = session.m_Index.m_Records;
    if (records.empty())
    {
        return HydrateStdStatus::NotStdRecord;
    }

    size_t idx = records.size();
    const SymbolRecord* const k_Begin = records.data();
    const SymbolRecord* const k_End = k_Begin + records.size();
    if (std::greater_equal<const SymbolRecord*>{}(&headerRec, k_Begin) &&
        std::less<const SymbolRecord*>{}(&headerRec, k_End))
    {
        idx = static_cast<size_t>(&headerRec - k_Begin);
    }
    else
    {
        for (size_t i = 0; i < records.size(); ++i)
        {
            const auto& r = records[i];
            if (r.m_Id == headerRec.m_Id && r.m_Path == headerRec.m_Path && r.m_Kind == headerRec.m_Kind &&
                r.m_Package == headerRec.m_Package)
            {
                idx = i;
                break;
            }
        }
    }

    if (idx >= records.size())
    {
        return HydrateStdStatus::NotStdRecord;
    }
    if (session.m_RecordSpans.size() != records.size())
    {
        return HydrateStdStatus::Error;
    }
    const auto [k_Start, k_Stop] = session.m_RecordSpans[idx];
    if (k_Stop < k_Start || k_Stop > session.m_RawJsonText.size())
    {
        return HydrateStdStatus::Error;
    }
    auto hydrated =
        SymbolRecordFromJsonSlice(std::string_view(session.m_RawJsonText).substr(k_Start, k_Stop - k_Start));
    if (!hydrated.has_value())
    {
        return HydrateStdStatus::Error;
    }
    outFullRec = std::move(*hydrated);
    return HydrateStdStatus::Hydrated;
}

} // namespace Agni::Query

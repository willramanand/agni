#include "cache/SummaryReach.hpp"

#include <charconv>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "platform/Files.hpp"

namespace Agni
{

using CacheInternal::DigestBytes;

namespace
{
constexpr std::string_view k_ReachHeader = "agni-summary-reach-1\n";
constexpr std::string_view k_ReachMacDomain = "agni-summary-reach-mac-1\n";
constexpr size_t k_HexDigits = 2 * k_HashSize;

auto ReachMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_ReachMacDomain).Update(body);
    return hasher.GetDigest();
}

auto ParseDigestHex(std::string_view text) -> std::optional<Digest>
{
    if (text.size() != k_HexDigits)
    {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < k_HashSize; ++i)
    {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j)
        {
            const char k_C = text[2 * i + j];
            unsigned nibble = 0;
            if (k_C >= '0' && k_C <= '9')
            {
                nibble = static_cast<unsigned>(k_C - '0');
            }
            else if (k_C >= 'a' && k_C <= 'f')
            {
                nibble = static_cast<unsigned>(k_C - 'a' + 10);
            }
            else
            {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}

auto ParseUint(std::string_view text, size_t limit) -> std::optional<size_t>
{
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0'))
    {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [k_End, k_Error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Error != std::errc{} || k_End != text.data() + text.size() || value > limit)
    {
        return std::nullopt;
    }
    return value;
}

auto NextLine(std::string_view& bytes) -> std::optional<std::string_view>
{
    const auto k_End = bytes.find('\n');
    if (k_End == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Line = bytes.substr(0, k_End);
    bytes.remove_prefix(k_End + 1);
    return k_Line;
}

auto NextWord(std::string_view& line) -> std::optional<std::string_view>
{
    const auto k_End = line.find(' ');
    if (k_End == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Token = line.substr(0, k_End);
    line.remove_prefix(k_End + 1);
    return k_Token;
}

auto ParseLenStr(std::string_view& bytes, size_t limit) -> std::optional<std::string_view>
{
    const auto k_Colon = bytes.find(':');
    if (k_Colon == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Len = ParseUint(bytes.substr(0, k_Colon), limit);
    if (!k_Len)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_Colon + 1);
    if (bytes.size() < *k_Len)
    {
        return std::nullopt;
    }
    const auto k_Str = bytes.substr(0, *k_Len);
    bytes.remove_prefix(*k_Len);
    return k_Str;
}
} // namespace

auto ParseSummaryReach(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<SummaryReachMap>
{
    if (bytes.size() > maxBytes || !bytes.starts_with(k_ReachHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_ReachHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexDigits + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexDigits] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseDigestHex(bytes.substr(k_MacTag.size(), k_HexDigits));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexDigits + 1);
    if (!DigestEqual(*k_Recorded, ReachMac(secret, bytes)))
    {
        return std::nullopt;
    }
    constexpr size_t k_MinFnBytes = 9;   // "fn 0: 0 0\n"
    constexpr size_t k_MinEdgeBytes = 5; // "c 0:\n" or "t 0:\n"
    SummaryReachMap map;
    while (!bytes.empty())
    {
        auto line = NextLine(bytes);
        if (!line || !line->starts_with("unit ") || map.m_Units.size() >= k_SummaryUnitLimit)
        {
            return std::nullopt;
        }
        line->remove_prefix(5);
        const auto k_PredictText = NextWord(*line);
        if (!k_PredictText)
        {
            return std::nullopt;
        }
        const auto k_Predict = ParseDigestHex(*k_PredictText);
        const auto k_FnCount = ParseUint(*line, k_SummaryFunctionLimit);
        if (!k_Predict || !k_FnCount || *k_FnCount > bytes.size() / k_MinFnBytes)
        {
            return std::nullopt;
        }
        auto& unitMap = map.m_Units[DigestBytes(*k_Predict)];
        for (size_t i = 0; i < *k_FnCount; ++i)
        {
            auto fnLine = NextLine(bytes);
            if (!fnLine || !fnLine->starts_with("fn "))
            {
                return std::nullopt;
            }
            fnLine->remove_prefix(3);
            const auto k_Name = ParseLenStr(*fnLine, k_SummaryNameLimit);
            if (!k_Name || fnLine->empty() || (*fnLine)[0] != ' ')
            {
                return std::nullopt;
            }
            fnLine->remove_prefix(1);
            const auto k_NCallees = NextWord(*fnLine);
            if (!k_NCallees)
            {
                return std::nullopt;
            }
            const auto k_CCount = ParseUint(*k_NCallees, k_SummaryFunctionLimit);
            const auto k_TCount = ParseUint(*fnLine, k_SummaryFunctionLimit);
            if (!k_CCount || !k_TCount)
            {
                return std::nullopt;
            }
            const size_t k_MaxEdges = bytes.size() / k_MinEdgeBytes;
            if (*k_CCount > k_MaxEdges || *k_TCount > k_MaxEdges || *k_CCount + *k_TCount > k_MaxEdges)
            {
                return std::nullopt;
            }
            SummaryFunctionReach fnReach;
            fnReach.m_LinkName = std::string(*k_Name);
            fnReach.m_Callees.reserve(*k_CCount);
            fnReach.m_NominalTypes.reserve(*k_TCount);
            for (size_t j = 0; j < *k_CCount; ++j)
            {
                auto cLine = NextLine(bytes);
                if (!cLine || !cLine->starts_with("c "))
                {
                    return std::nullopt;
                }
                cLine->remove_prefix(2);
                const auto k_CName = ParseLenStr(*cLine, k_SummaryNameLimit);
                if (!k_CName || !cLine->empty())
                {
                    return std::nullopt;
                }
                fnReach.m_Callees.emplace_back(*k_CName);
            }
            for (size_t j = 0; j < *k_TCount; ++j)
            {
                auto tLine = NextLine(bytes);
                if (!tLine || !tLine->starts_with("t "))
                {
                    return std::nullopt;
                }
                tLine->remove_prefix(2);
                const auto k_TName = ParseLenStr(*tLine, k_SummaryNameLimit);
                if (!k_TName || !tLine->empty())
                {
                    return std::nullopt;
                }
                fnReach.m_NominalTypes.emplace_back(*k_TName);
            }
            unitMap.emplace(fnReach.m_LinkName, std::move(fnReach));
        }
    }
    return map;
}

auto ReadSummaryReach(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<SummaryReachMap>
{
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseSummaryReach(secret, k_Read.m_Text, maxBytes);
}

auto FormatSummaryReach(const Digest& secret, const Program& program, const BodySummaries& summaries,
                        const SummaryReachMap* previous) -> std::string
{
    std::string body;
    std::unordered_set<std::string> seenPredict;
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        if (summaries.m_Tainted[index] || index >= summaries.m_Predict.size())
        {
            continue;
        }
        const std::string k_Pbytes = DigestBytes(summaries.m_Predict[index]);
        if (!seenPredict.insert(k_Pbytes).second)
        {
            continue;
        }
        const auto& functions = program.m_Units[index]->m_Module.m_Functions;
        std::vector<SummaryFunctionReach> entries;
        const std::unordered_map<std::string, SummaryFunctionReach>* prevUnit = nullptr;
        if (previous)
        {
            if (const auto k_Found = previous->m_Units.find(k_Pbytes); k_Found != previous->m_Units.end())
            {
                prevUnit = &k_Found->second;
            }
        }
        bool ok = true;
        for (const auto& f : functions)
        {
            if (!SummaryPlainFunction(f))
            {
                continue;
            }
            if (f.m_LinkName.size() > k_SummaryNameLimit)
            {
                ok = false;
                break;
            }
            if (f.m_SummarySkipped)
            {
                if (!prevUnit)
                {
                    ok = false;
                    break;
                }
                const auto k_Found = prevUnit->find(f.m_LinkName);
                if (k_Found == prevUnit->end())
                {
                    ok = false;
                    break;
                }
                entries.push_back(k_Found->second);
            }
            else
            {
                entries.push_back(ExtractFunctionReach(program, f));
            }
        }
        if (!ok)
        {
            continue;
        }
        body += "unit " + ToHex(summaries.m_Predict[index]) + ' ' + std::to_string(entries.size()) + '\n';
        for (const auto& e : entries)
        {
            body += "fn " + std::to_string(e.m_LinkName.size()) + ':' + e.m_LinkName + ' ' +
                    std::to_string(e.m_Callees.size()) + ' ' + std::to_string(e.m_NominalTypes.size()) + '\n';
            for (const auto& c : e.m_Callees)
            {
                body += "c " + std::to_string(c.size()) + ':' + c + '\n';
            }
            for (const auto& t : e.m_NominalTypes)
            {
                body += "t " + std::to_string(t.size()) + ':' + t + '\n';
            }
        }
    }
    return std::string(k_ReachHeader) + "mac " + ToHex(ReachMac(secret, body)) + '\n' + body;
}

} // namespace Agni

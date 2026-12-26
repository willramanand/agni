#include "cache/FnSummary.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/RecordFields.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::HashField;
using CacheInternal::k_HexSize;
using CacheInternal::ParseHex;

namespace
{

constexpr std::string_view k_FnSummaryHeader = "agni-fn-summary 1\n";
constexpr std::string_view k_FnSummaryMacDomain = "agni-fn-summary-mac-1\n";
constexpr std::string_view k_FnContextDomain = "agni-fn-context-1\n";
constexpr std::string_view k_MacTag = "mac ";
constexpr std::string_view k_EndLine = "end\n";

constexpr std::array<std::string_view, 13> k_EffectWireNames{
    "type_instance", "tuple",           "result_shape",     "dynamic_call",   "generic_call",
    "closure",       "async_operation", "async_poll",       "operation_poll", "write_instance",
    "diagnostic",    "registry",        "borrow_diagnostic"};
static_assert(k_EffectWireNames.size() == static_cast<size_t>(SummaryEffect::Count));

auto FnSummaryMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_FnSummaryMacDomain).Update(body);
    return hasher.GetDigest();
}

auto IsValidFacet(FnDepFacet facet) -> bool
{
    switch (facet)
    {
    case FnDepFacet::Declaration:
    case FnDepFacet::LookupSet:
    case FnDepFacet::Ownership:
    case FnDepFacet::Representation:
    case FnDepFacet::CompileTime:
    case FnDepFacet::CodeAvailability:
        return true;
    }
    return false;
}

auto ParseFacetByte(char c) -> std::optional<FnDepFacet>
{
    if (c < '0' || c > '5')
    {
        return std::nullopt;
    }
    return static_cast<FnDepFacet>(c - '0');
}

auto IsValidStage(FnReuseStage stage) -> bool
{
    switch (stage)
    {
    case FnReuseStage::LeafA:
    case FnReuseStage::CallsB:
    case FnReuseStage::NonProjectionSingleReturnC:
        return true;
    }
    return false;
}

auto ParseStageByte(char c) -> std::optional<FnReuseStage>
{
    if (c < '0' || c > '2')
    {
        return std::nullopt;
    }
    return static_cast<FnReuseStage>(c - '0');
}

auto ParseEffectKind(std::string_view name) -> std::optional<SummaryEffect>
{
    for (size_t i = 0; i <= static_cast<size_t>(SummaryEffect::WriteInstance); ++i)
    {
        if (k_EffectWireNames[i] == name)
        {
            return static_cast<SummaryEffect>(i);
        }
    }
    return std::nullopt;
}

auto ReceiverViewsEqual(const ReceiverView& lhs, const ReceiverView& rhs) -> bool
{
    if (lhs.m_Active != rhs.m_Active || lhs.m_Entries.size() != rhs.m_Entries.size())
    {
        return false;
    }
    for (size_t i = 0; i < lhs.m_Entries.size(); ++i)
    {
        const auto& a = lhs.m_Entries[i];
        const auto& b = rhs.m_Entries[i];
        if (a.m_Exclusive != b.m_Exclusive || a.m_FieldNames != b.m_FieldNames || a.m_FieldIndices != b.m_FieldIndices)
        {
            return false;
        }
    }
    return true;
}

auto TryAppend(std::string& out, std::string_view bytes, size_t maxBytes) -> bool
{
    if (out.size() > maxBytes || maxBytes - out.size() < bytes.size())
    {
        return false;
    }
    out += bytes;
    return true;
}

auto TryAppendChar(std::string& out, char c, size_t maxBytes) -> bool
{
    if (out.size() >= maxBytes)
    {
        return false;
    }
    out.push_back(c);
    return true;
}

auto TryPutField(std::string& out, std::string_view bytes, size_t maxBytes) -> bool
{
    const auto k_LenText = std::to_string(bytes.size());
    if (out.size() > maxBytes || maxBytes - out.size() < k_LenText.size() + 1)
    {
        return false;
    }
    if (maxBytes - out.size() - k_LenText.size() - 1 < bytes.size())
    {
        return false;
    }
    out += k_LenText;
    out.push_back(':');
    out += bytes;
    return true;
}

auto TryAppendDigest(std::string& out, const Digest& digest, size_t maxBytes) -> bool
{
    return TryAppend(out, ToHex(digest), maxBytes);
}

auto ParseCountBounded(std::string_view text, size_t limit) -> std::optional<size_t>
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

struct FnSummaryReader
{
    std::string_view m_Rest;

    auto ReadLiteral(std::string_view text) -> bool
    {
        if (!m_Rest.starts_with(text))
        {
            return false;
        }
        m_Rest.remove_prefix(text.size());
        return true;
    }

    auto ReadDigest() -> std::optional<Digest>
    {
        if (m_Rest.size() < k_HexSize)
        {
            return std::nullopt;
        }
        auto value = ParseHex(m_Rest.substr(0, k_HexSize));
        if (!value)
        {
            return std::nullopt;
        }
        m_Rest.remove_prefix(k_HexSize);
        return value;
    }

    auto ReadCount(char end, size_t limit) -> std::optional<size_t>
    {
        const auto k_Stop = m_Rest.find(end);
        if (k_Stop == std::string_view::npos)
        {
            return std::nullopt;
        }
        auto value = ParseCountBounded(m_Rest.substr(0, k_Stop), limit);
        if (!value)
        {
            return std::nullopt;
        }
        m_Rest.remove_prefix(k_Stop + 1);
        return value;
    }

    auto ReadField(size_t maxLen) -> std::optional<std::string>
    {
        const auto k_Size = ReadCount(':', maxLen);
        if (!k_Size || *k_Size > m_Rest.size())
        {
            return std::nullopt;
        }
        std::string value(m_Rest.substr(0, *k_Size));
        m_Rest.remove_prefix(*k_Size);
        return value;
    }

    auto ReadBool() -> std::optional<bool>
    {
        if (m_Rest.empty())
        {
            return std::nullopt;
        }
        const char k_C = m_Rest.front();
        if (k_C != '0' && k_C != '1')
        {
            return std::nullopt;
        }
        m_Rest.remove_prefix(1);
        return k_C == '1';
    }

    auto ReadByte() -> std::optional<char>
    {
        if (m_Rest.empty())
        {
            return std::nullopt;
        }
        const char k_C = m_Rest.front();
        m_Rest.remove_prefix(1);
        return k_C;
    }

    auto ReadWord(char end) -> std::optional<std::string_view>
    {
        const auto k_Stop = m_Rest.find(end);
        if (k_Stop == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto k_Token = m_Rest.substr(0, k_Stop);
        m_Rest.remove_prefix(k_Stop + 1);
        return k_Token;
    }
};

auto ParseReplacesBits(FnSummaryReader& in, std::vector<bool>& out) -> bool
{
    const auto k_Bits = in.ReadWord(' ');
    if (!k_Bits || k_Bits->empty())
    {
        return false;
    }
    if (*k_Bits == "-")
    {
        return true;
    }
    if (k_Bits->size() > k_SummaryParameterLimit)
    {
        return false;
    }
    out.reserve(k_Bits->size());
    for (const char k_C : *k_Bits)
    {
        if (k_C != '0' && k_C != '1')
        {
            return false;
        }
        out.push_back(k_C == '1');
    }
    return true;
}

auto ParseReceiverViewEntry(FnSummaryReader& in, ReceiverViewEntry& entry) -> bool
{
    if (!in.ReadLiteral("rve "))
    {
        return false;
    }
    const auto k_Exclusive = in.ReadBool();
    if (!k_Exclusive || !in.ReadLiteral(" "))
    {
        return false;
    }
    const auto k_NameCount = in.ReadCount(' ', k_SummaryParameterLimit);
    if (!k_NameCount || *k_NameCount > in.m_Rest.size() / 3)
    {
        return false;
    }
    entry.m_Exclusive = *k_Exclusive;
    entry.m_FieldNames.reserve(*k_NameCount);
    for (size_t i = 0; i < *k_NameCount; ++i)
    {
        auto name = in.ReadField(k_SummaryNameLimit);
        if (!name || !in.ReadLiteral(" "))
        {
            return false;
        }
        entry.m_FieldNames.push_back(std::move(*name));
    }

    const auto k_Space = in.m_Rest.find(' ');
    const auto k_Newline = in.m_Rest.find('\n');
    if (k_Newline == std::string_view::npos)
    {
        return false;
    }
    const bool k_HasIndices = (k_Space != std::string_view::npos && k_Space < k_Newline);
    const auto k_IndexCount = in.ReadCount(k_HasIndices ? ' ' : '\n', k_SummaryParameterLimit);
    if (!k_IndexCount || (k_HasIndices && *k_IndexCount == 0) || (!k_HasIndices && *k_IndexCount != 0))
    {
        return false;
    }
    if (*k_IndexCount == 0)
    {
        return true;
    }
    if (*k_IndexCount > in.m_Rest.size() / 2)
    {
        return false;
    }
    entry.m_FieldIndices.reserve(*k_IndexCount);
    for (size_t i = 0; i < *k_IndexCount; ++i)
    {
        const char k_Sep = (i + 1 < *k_IndexCount) ? ' ' : '\n';
        const auto k_Idx = in.ReadCount(k_Sep, k_SummaryParameterLimit);
        if (!k_Idx)
        {
            return false;
        }
        entry.m_FieldIndices.push_back(*k_Idx);
    }
    return true;
}

auto ParseDependency(FnSummaryReader& in, FnDependency& dep) -> bool
{
    if (!in.ReadLiteral("dep "))
    {
        return false;
    }
    const auto k_FacetChar = in.ReadByte();
    const auto k_Facet = k_FacetChar ? ParseFacetByte(*k_FacetChar) : std::nullopt;
    if (!k_Facet || !in.ReadLiteral(" "))
    {
        return false;
    }
    const auto k_Digest = in.ReadDigest();
    if (!k_Digest || !in.ReadLiteral(" "))
    {
        return false;
    }
    auto targetId = in.ReadField(k_SummaryNameLimit);
    if (!targetId || targetId->empty() || !in.ReadLiteral("\n"))
    {
        return false;
    }
    dep.m_Facet = *k_Facet;
    dep.m_Digest = *k_Digest;
    dep.m_TargetId = std::move(*targetId);
    return true;
}

auto ParseEffect(FnSummaryReader& in, RecordedEffect& effect) -> bool
{
    if (!in.ReadLiteral("fx "))
    {
        return false;
    }
    const auto k_KindToken = in.ReadWord(' ');
    const auto k_Kind = k_KindToken ? ParseEffectKind(*k_KindToken) : std::nullopt;
    if (!k_Kind)
    {
        return false;
    }
    auto primary = in.ReadField(k_SummaryEffectStrLimit);
    if (!primary || !in.ReadLiteral(" "))
    {
        return false;
    }
    auto member = in.ReadField(k_SummaryEffectStrLimit);
    if (!member || !in.ReadLiteral(" "))
    {
        return false;
    }
    const auto k_Space = in.m_Rest.find(' ');
    const auto k_Newline = in.m_Rest.find('\n');
    if (k_Newline == std::string_view::npos)
    {
        return false;
    }
    const bool k_HasArgs = (k_Space != std::string_view::npos && k_Space < k_Newline);
    const auto k_ArgCount = in.ReadCount(k_HasArgs ? ' ' : '\n', k_SummaryEffectArgLimit);
    if (!k_ArgCount)
    {
        return false;
    }
    if (k_HasArgs && *k_ArgCount == 0)
    {
        return false;
    }
    if (!k_HasArgs && *k_ArgCount != 0)
    {
        return false;
    }
    if (*k_ArgCount > in.m_Rest.size() / 3)
    {
        return false;
    }
    effect.m_Kind = *k_Kind;
    effect.m_Primary = std::move(*primary);
    effect.m_Member = std::move(*member);
    effect.m_Args.reserve(*k_ArgCount);
    for (size_t i = 0; i < *k_ArgCount; ++i)
    {
        auto arg = in.ReadField(k_SummaryEffectStrLimit);
        const char k_Sep = (i + 1 < *k_ArgCount) ? ' ' : '\n';
        if (!arg || !in.ReadLiteral(std::string_view(&k_Sep, 1)))
        {
            return false;
        }
        effect.m_Args.push_back(std::move(*arg));
    }
    return ValidateRecordedEffect(effect);
}

auto FormatReceiverViewEntry(std::string& body, const ReceiverViewEntry& entry, size_t maxBytes) -> bool
{
    if (entry.m_FieldNames.size() > k_SummaryParameterLimit || entry.m_FieldIndices.size() > k_SummaryParameterLimit)
    {
        return false;
    }
    if (!TryAppend(body, "rve ", maxBytes) || !TryAppendChar(body, entry.m_Exclusive ? '1' : '0', maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppend(body, std::to_string(entry.m_FieldNames.size()), maxBytes))
    {
        return false;
    }
    for (const auto& name : entry.m_FieldNames)
    {
        if (name.size() > k_SummaryNameLimit || !TryAppendChar(body, ' ', maxBytes) ||
            !TryPutField(body, name, maxBytes))
        {
            return false;
        }
    }
    if (!TryAppendChar(body, ' ', maxBytes) || !TryAppend(body, std::to_string(entry.m_FieldIndices.size()), maxBytes))
    {
        return false;
    }
    for (const size_t k_Idx : entry.m_FieldIndices)
    {
        if (k_Idx > k_SummaryParameterLimit || !TryAppendChar(body, ' ', maxBytes) ||
            !TryAppend(body, std::to_string(k_Idx), maxBytes))
        {
            return false;
        }
    }
    return TryAppendChar(body, '\n', maxBytes);
}

auto FormatRecord(std::string& body, const FnBodyRecord& record, size_t maxBytes) -> bool
{
    if (record.m_StableId.empty() || record.m_StableId.size() > k_SummaryNameLimit || !IsValidStage(record.m_Stage) ||
        record.m_ReplacesParameters.size() > k_SummaryParameterLimit ||
        record.m_InferredReceiverView.m_Entries.size() > k_SummaryParameterLimit ||
        record.m_Dependencies.size() > k_FnSummaryDepLimit || record.m_Effects.size() > k_SummaryEffectLimit)
    {
        return false;
    }
    if (!TryAppend(body, "rec ", maxBytes) || !TryPutField(body, record.m_StableId, maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppendDigest(body, record.m_ContextDigest, maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppendDigest(body, record.m_UnitDeclDigest, maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppendDigest(body, record.m_UpstreamDigest, maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppendDigest(body, record.m_BodyDigest, maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppendDigest(body, record.m_OwnershipKey, maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) ||
        !TryAppendChar(body, static_cast<char>('0' + std::to_underlying(record.m_Stage)), maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppendChar(body, record.m_IsProjection ? '1' : '0', maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes))
    {
        return false;
    }
    if (record.m_ReplacesParameters.empty())
    {
        if (!TryAppendChar(body, '-', maxBytes))
        {
            return false;
        }
    }
    else
    {
        for (const bool k_Bit : record.m_ReplacesParameters)
        {
            if (!TryAppendChar(body, k_Bit ? '1' : '0', maxBytes))
            {
                return false;
            }
        }
    }
    if (!TryAppendChar(body, ' ', maxBytes) ||
        !TryAppendChar(body, record.m_InferredReceiverView.m_Active ? '1' : '0', maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) ||
        !TryAppend(body, std::to_string(record.m_InferredReceiverView.m_Entries.size()), maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) ||
        !TryAppend(body, std::to_string(record.m_Dependencies.size()), maxBytes) ||
        !TryAppendChar(body, ' ', maxBytes) || !TryAppend(body, std::to_string(record.m_Effects.size()), maxBytes) ||
        !TryAppendChar(body, '\n', maxBytes))
    {
        return false;
    }

    for (const auto& entry : record.m_InferredReceiverView.m_Entries)
    {
        if (!FormatReceiverViewEntry(body, entry, maxBytes))
        {
            return false;
        }
    }
    for (const auto& dep : record.m_Dependencies)
    {
        if (!IsValidFacet(dep.m_Facet) || dep.m_TargetId.empty() || dep.m_TargetId.size() > k_SummaryNameLimit)
        {
            return false;
        }
        if (!TryAppend(body, "dep ", maxBytes) ||
            !TryAppendChar(body, static_cast<char>('0' + std::to_underlying(dep.m_Facet)), maxBytes) ||
            !TryAppendChar(body, ' ', maxBytes) || !TryAppendDigest(body, dep.m_Digest, maxBytes) ||
            !TryAppendChar(body, ' ', maxBytes) || !TryPutField(body, dep.m_TargetId, maxBytes) ||
            !TryAppendChar(body, '\n', maxBytes))
        {
            return false;
        }
    }
    for (const auto& fx : record.m_Effects)
    {
        if (!ValidateRecordedEffect(fx))
        {
            return false;
        }
        const auto k_KindName = k_EffectWireNames[static_cast<size_t>(fx.m_Kind)];
        if (!TryAppend(body, "fx ", maxBytes) || !TryAppend(body, k_KindName, maxBytes) ||
            !TryAppendChar(body, ' ', maxBytes) || !TryPutField(body, fx.m_Primary, maxBytes) ||
            !TryAppendChar(body, ' ', maxBytes) || !TryPutField(body, fx.m_Member, maxBytes) ||
            !TryAppendChar(body, ' ', maxBytes) || !TryAppend(body, std::to_string(fx.m_Args.size()), maxBytes))
        {
            return false;
        }
        for (const auto& arg : fx.m_Args)
        {
            if (!TryAppendChar(body, ' ', maxBytes) || !TryPutField(body, arg, maxBytes))
            {
                return false;
            }
        }
        if (!TryAppendChar(body, '\n', maxBytes))
        {
            return false;
        }
    }
    return true;
}

} // namespace

auto FnBodyRecord::operator==(const FnBodyRecord& other) const -> bool
{
    return m_StableId == other.m_StableId && m_ContextDigest == other.m_ContextDigest &&
           m_UnitDeclDigest == other.m_UnitDeclDigest && m_UpstreamDigest == other.m_UpstreamDigest &&
           m_BodyDigest == other.m_BodyDigest && m_OwnershipKey == other.m_OwnershipKey && m_Stage == other.m_Stage &&
           m_IsProjection == other.m_IsProjection && m_ReplacesParameters == other.m_ReplacesParameters &&
           ReceiverViewsEqual(m_InferredReceiverView, other.m_InferredReceiverView) &&
           m_Dependencies == other.m_Dependencies && m_Effects == other.m_Effects;
}

auto FnSummarySizeBound() -> size_t
{
    return MetadataSizeLimit();
}

auto FnContextDigest(const Digest& secret, const std::vector<std::string>& fields) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_FnContextDomain);
    HashField(hasher, std::to_string(fields.size()));
    for (const auto& value : fields)
    {
        HashField(hasher, value);
    }
    return hasher.GetDigest();
}

auto FormatFnSummaries(const Digest& secret, const FnSummaryFile& file, size_t maxBytes) -> std::optional<std::string>
{
    if (file.m_Records.size() > k_FnSummaryRecordLimit)
    {
        return std::nullopt;
    }

    constexpr size_t k_HeaderAndMacSize = k_FnSummaryHeader.size() + k_MacTag.size() + k_HexSize + 1;
    if (maxBytes < k_HeaderAndMacSize)
    {
        return std::nullopt;
    }
    const size_t k_BodyLimit = maxBytes - k_HeaderAndMacSize;

    std::string body;
    constexpr size_t k_RecordEstimate = 400;
    const size_t k_ReserveCap = std::min(k_BodyLimit, k_MetadataSizeCeiling);
    const size_t k_MaxRecords = k_ReserveCap / k_RecordEstimate;
    const size_t k_RecordEst = std::min(file.m_Records.size(), k_MaxRecords);
    body.reserve(std::min(k_ReserveCap, size_t{64} + k_RecordEst * k_RecordEstimate));

    if (!TryAppend(body, "records ", k_BodyLimit) ||
        !TryAppend(body, std::to_string(file.m_Records.size()), k_BodyLimit) || !TryAppendChar(body, '\n', k_BodyLimit))
    {
        return std::nullopt;
    }

    const std::string* previousId = nullptr;
    for (const auto& record : file.m_Records)
    {
        if (previousId != nullptr && record.m_StableId <= *previousId)
        {
            return std::nullopt;
        }
        previousId = &record.m_StableId;
        if (!FormatRecord(body, record, k_BodyLimit))
        {
            return std::nullopt;
        }
    }

    if (!TryAppend(body, k_EndLine, k_BodyLimit))
    {
        return std::nullopt;
    }

    std::string text;
    text.reserve(k_HeaderAndMacSize + body.size());
    text += k_FnSummaryHeader;
    text += k_MacTag;
    text += ToHex(FnSummaryMac(secret, body));
    text.push_back('\n');
    text += body;
    return text;
}

auto ParseFnSummaries(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<FnSummaryFile>
{
    if (bytes.size() > maxBytes || !bytes.starts_with(k_FnSummaryHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_FnSummaryHeader.size());

    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseHex(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);

    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!DigestEqual(*k_Recorded, FnSummaryMac(secret, bytes)))
    {
        return std::nullopt;
    }

    FnSummaryReader in{bytes};
    if (!in.ReadLiteral("records "))
    {
        return std::nullopt;
    }
    const auto k_RecordCount = in.ReadCount('\n', k_FnSummaryRecordLimit);
    if (!k_RecordCount || *k_RecordCount > in.m_Rest.size() / 64)
    {
        return std::nullopt;
    }

    FnSummaryFile file;
    file.m_Records.reserve(*k_RecordCount);
    for (size_t i = 0; i < *k_RecordCount; ++i)
    {
        if (!in.ReadLiteral("rec "))
        {
            return std::nullopt;
        }
        auto stableId = in.ReadField(k_SummaryNameLimit);
        if (!stableId || stableId->empty() || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        if (!file.m_Records.empty() && *stableId <= file.m_Records.back().m_StableId)
        {
            return std::nullopt;
        }

        const auto k_Context = in.ReadDigest();
        if (!k_Context || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        const auto k_UnitDecl = in.ReadDigest();
        if (!k_UnitDecl || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        const auto k_Upstream = in.ReadDigest();
        if (!k_Upstream || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        const auto k_Body = in.ReadDigest();
        if (!k_Body || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        const auto k_Ownership = in.ReadDigest();
        if (!k_Ownership || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }

        const auto k_StageChar = in.ReadByte();
        const auto k_Stage = k_StageChar ? ParseStageByte(*k_StageChar) : std::nullopt;
        if (!k_Stage || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        const auto k_IsProjection = in.ReadBool();
        if (!k_IsProjection || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }

        FnBodyRecord record;
        record.m_StableId = std::move(*stableId);
        record.m_ContextDigest = *k_Context;
        record.m_UnitDeclDigest = *k_UnitDecl;
        record.m_UpstreamDigest = *k_Upstream;
        record.m_BodyDigest = *k_Body;
        record.m_OwnershipKey = *k_Ownership;
        record.m_Stage = *k_Stage;
        record.m_IsProjection = *k_IsProjection;

        if (!ParseReplacesBits(in, record.m_ReplacesParameters))
        {
            return std::nullopt;
        }
        const auto k_ViewActive = in.ReadBool();
        if (!k_ViewActive || !in.ReadLiteral(" "))
        {
            return std::nullopt;
        }
        const auto k_ViewCount = in.ReadCount(' ', k_SummaryParameterLimit);
        if (!k_ViewCount)
        {
            return std::nullopt;
        }
        const auto k_DepCount = in.ReadCount(' ', k_FnSummaryDepLimit);
        if (!k_DepCount)
        {
            return std::nullopt;
        }
        const auto k_EffectCount = in.ReadCount('\n', k_SummaryEffectLimit);
        if (!k_EffectCount || *k_ViewCount > in.m_Rest.size() / 10 || *k_DepCount > in.m_Rest.size() / 64 ||
            *k_EffectCount > in.m_Rest.size() / 16)
        {
            return std::nullopt;
        }

        record.m_InferredReceiverView.m_Active = *k_ViewActive;
        record.m_InferredReceiverView.m_Entries.reserve(*k_ViewCount);
        for (size_t vi = 0; vi < *k_ViewCount; ++vi)
        {
            ReceiverViewEntry entry;
            if (!ParseReceiverViewEntry(in, entry))
            {
                return std::nullopt;
            }
            record.m_InferredReceiverView.m_Entries.push_back(std::move(entry));
        }

        record.m_Dependencies.reserve(*k_DepCount);
        for (size_t di = 0; di < *k_DepCount; ++di)
        {
            FnDependency dep;
            if (!ParseDependency(in, dep))
            {
                return std::nullopt;
            }
            record.m_Dependencies.push_back(std::move(dep));
        }

        record.m_Effects.reserve(*k_EffectCount);
        for (size_t ei = 0; ei < *k_EffectCount; ++ei)
        {
            RecordedEffect effect;
            if (!ParseEffect(in, effect))
            {
                return std::nullopt;
            }
            record.m_Effects.push_back(std::move(effect));
        }

        file.m_Records.push_back(std::move(record));
    }

    if (!in.ReadLiteral(k_EndLine) || !in.m_Rest.empty())
    {
        return std::nullopt;
    }
    return file;
}

auto ReadFnSummaries(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<FnSummaryFile>
{
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseFnSummaries(secret, k_Read.m_Text, maxBytes);
}

} // namespace Agni

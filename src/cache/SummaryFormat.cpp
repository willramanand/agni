#include "cache/SummaryFormat.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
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
#include "model/BodyEffects.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni
{

using CacheInternal::DigestBytes;
namespace
{
constexpr std::string_view k_SummaryHeaderV3 = "crux-summary-3\n";
constexpr std::string_view k_SummaryMacDomainV3 = "crux-summary-mac-3\n";
constexpr std::string_view k_SummaryHeaderV4 = "crux-summary-4\n";
constexpr std::string_view k_SummaryMacDomainV4 = "crux-summary-mac-4\n";
constexpr std::string_view k_SummaryHeaderV5 = "crux-summary-5\n";
constexpr std::string_view k_SummaryMacDomainV5 = "crux-summary-mac-5\n";
constexpr std::string_view k_SizeHeader = "crux-summary-size-1 ";
constexpr std::string_view k_SizeMacDomain = "crux-summary-size-mac-1\n";
constexpr size_t k_HexDigits = 2 * k_HashSize;

constexpr std::array<std::string_view, 13> k_SummaryEffectWireNames{
    "type_instance", "tuple",           "result_shape",     "dynamic_call",   "generic_call",
    "closure",       "async_operation", "async_poll",       "operation_poll", "write_instance",
    "diagnostic",    "registry",        "borrow_diagnostic"};
static_assert(k_SummaryEffectWireNames.size() == static_cast<size_t>(SummaryEffect::Count));

auto ParseEffectKind(std::string_view name) -> std::optional<SummaryEffect>
{
    for (size_t i = 0; i <= static_cast<size_t>(SummaryEffect::WriteInstance); ++i)
    {
        if (k_SummaryEffectWireNames[i] == name)
        {
            return static_cast<SummaryEffect>(i);
        }
    }
    return std::nullopt;
}

auto SummaryMac(const Digest& secret, std::string_view domain, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(domain).Update(body);
    return hasher.GetDigest();
}
auto ParseDigest(std::string_view text) -> std::optional<Digest>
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
// Decimal without sign or leading zeros, at most `limit`.
auto ParseCount(std::string_view text, size_t limit) -> std::optional<size_t>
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
// The next `\n`-terminated line (without it), or nothing at the end / on a
// missing newline.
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
// Splits off the text up to the next space.
auto Word(std::string_view& line) -> std::optional<std::string_view>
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
auto SizeMac(const Digest& secret, uint64_t size) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_SizeMacDomain).Update(std::to_string(size));
    return hasher.GetDigest();
}
// "<start>:<end>" with start < end <= summary_offset_limit, or "-".
auto ParseBodySpan(std::string_view text, SummaryFunction& function) -> bool
{
    if (text == "-")
    {
        return true;
    }
    const auto k_Colon = text.find(':');
    if (k_Colon == std::string_view::npos)
    {
        return false;
    }
    const auto k_Start = ParseCount(text.substr(0, k_Colon), k_SummaryOffsetLimit);
    const auto k_End = ParseCount(text.substr(k_Colon + 1), k_SummaryOffsetLimit);
    if (!k_Start || !k_End || *k_Start >= *k_End)
    {
        return false;
    }
    function.m_BodyStart = static_cast<uint32_t>(*k_Start);
    function.m_BodyEnd = static_cast<uint32_t>(*k_End);
    return true;
}
auto ParseSizedField(std::string_view& line, size_t maxLen, bool requireTrailingSpace)
    -> std::optional<std::string_view>
{
    const auto k_Colon = line.find(':');
    if (k_Colon == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Len = ParseCount(line.substr(0, k_Colon), maxLen);
    if (!k_Len || line.size() - k_Colon - 1 < *k_Len)
    {
        return std::nullopt;
    }
    const auto k_Value = line.substr(k_Colon + 1, *k_Len);
    line.remove_prefix(k_Colon + 1 + *k_Len);
    if (requireTrailingSpace)
    {
        if (line.empty() || line[0] != ' ')
        {
            return std::nullopt;
        }
        line.remove_prefix(1);
    }
    return k_Value;
}
} // namespace
auto FormatSummaries(const Digest& secret, const SummaryFile& file) -> std::string
{
    std::string body;
    bool hasSurfaceDeps = false;
    for (const auto& unit : file.m_Units)
    {
        if (unit.m_Effects.size() > k_SummaryEffectLimit || unit.m_SurfaceDeps.size() > k_SummaryUnitLimit ||
            unit.m_InferredViews.size() > k_SummaryFunctionLimit ||
            !std::all_of(unit.m_Effects.begin(), unit.m_Effects.end(), ValidateRecordedEffect))
        {
            continue;
        }
        bool sdepsOk = true;
        std::unordered_set<std::string> seenSdeps;
        seenSdeps.reserve(unit.m_SurfaceDeps.size());
        for (const auto& sd : unit.m_SurfaceDeps)
        {
            if (!ValidSurfaceMask(sd.m_ConsumedMask) || DigestEqual(sd.m_UnitKey, unit.m_Predict) ||
                !seenSdeps.emplace(DigestBytes(sd.m_UnitKey)).second)
            {
                sdepsOk = false;
                break;
            }
        }
        if (!sdepsOk)
        {
            continue;
        }
        if (!unit.m_SurfaceDeps.empty() || !unit.m_InferredViews.empty())
        {
            hasSurfaceDeps = true;
        }
        body += "unit " + ToHex(unit.m_Predict) + ' ' + ToHex(unit.m_Input) + ' ' + ToHex(unit.m_Source) + ' ' +
                std::to_string(unit.m_Functions.size()) + '\n';
        for (const auto& f : unit.m_Functions)
        {
            body += "fn " + std::to_string(f.m_Index) + ' ';
            if (f.m_Replaces.empty())
            {
                body += '-';
            }
            for (const bool k_Bit : f.m_Replaces)
            {
                body += k_Bit ? '1' : '0';
            }
            if (f.m_BodyEnd != 0)
            {
                body += ' ' + std::to_string(f.m_BodyStart) + ':' + std::to_string(f.m_BodyEnd);
            }
            else
            {
                body += " -";
            }
            body += ' ' + std::to_string(f.m_Name.size()) + ':' + f.m_Name + '\n';
        }
        for (const auto& dep : unit.m_Deps)
        {
            body += "dep " + ToHex(dep) + '\n';
        }
        for (const auto& fx : unit.m_Effects)
        {
            const auto k_KindName = k_SummaryEffectWireNames[static_cast<size_t>(fx.m_Kind)];
            body += "fx ";
            body.append(k_KindName);
            body += ' ' + std::to_string(fx.m_Primary.size()) + ':' + fx.m_Primary + ' ' +
                    std::to_string(fx.m_Member.size()) + ':' + fx.m_Member + ' ' + std::to_string(fx.m_Args.size());
            for (const auto& arg : fx.m_Args)
            {
                body += ' ' + std::to_string(arg.size()) + ':' + arg;
            }
            body += '\n';
        }
        for (const auto& sd : unit.m_SurfaceDeps)
        {
            body += "sdep " + ToHex(sd.m_UnitKey) + ' ' + std::to_string(static_cast<unsigned>(sd.m_ConsumedMask)) +
                    ' ' + (sd.m_ReplaceBit ? '1' : '0') + ' ' + ToHex(sd.m_Surface.m_Decl) + ' ' +
                    ToHex(sd.m_Surface.m_Layout) + ' ' + ToHex(sd.m_Surface.m_BorrowExport) + ' ' +
                    ToHex(sd.m_Surface.m_InlineBody) + '\n';
        }
        for (const auto& iv : unit.m_InferredViews)
        {
            body += "irv " + std::to_string(iv.m_FnIndex) + ' ' + std::to_string(iv.m_LinkName.size()) + ':' +
                    iv.m_LinkName + ' ' + (iv.m_IsSynthesized ? '1' : '0') + ' ' + (iv.m_View.m_Active ? '1' : '0') +
                    ' ' + std::to_string(iv.m_View.m_Entries.size());
            for (const auto& e : iv.m_View.m_Entries)
            {
                body += ' ' + std::to_string(e.m_Exclusive ? 1 : 0) + ' ' + std::to_string(e.m_FieldIndices.size());
                for (const size_t k_Idx : e.m_FieldIndices)
                {
                    body += ' ' + std::to_string(k_Idx);
                }
            }
            body += '\n';
        }
    }
    const std::string_view k_Hdr = hasSurfaceDeps ? k_SummaryHeaderV5 : k_SummaryHeaderV4;
    const std::string_view k_MacDom = hasSurfaceDeps ? k_SummaryMacDomainV5 : k_SummaryMacDomainV4;
    return std::string(k_Hdr) + "mac " + ToHex(SummaryMac(secret, k_MacDom, body)) + '\n' + body;
}

auto ParseSummaries(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<SummaryFile>
{
    if (bytes.size() > maxBytes)
    {
        return std::nullopt;
    }
    bool allowEffects = false;
    bool allowSurfaceDeps = false;
    std::string_view macDomain;
    if (bytes.starts_with(k_SummaryHeaderV5))
    {
        bytes.remove_prefix(k_SummaryHeaderV5.size());
        macDomain = k_SummaryMacDomainV5;
        allowEffects = true;
        allowSurfaceDeps = true;
    }
    else if (bytes.starts_with(k_SummaryHeaderV4))
    {
        bytes.remove_prefix(k_SummaryHeaderV4.size());
        macDomain = k_SummaryMacDomainV4;
        allowEffects = true;
    }
    else if (bytes.starts_with(k_SummaryHeaderV3))
    {
        bytes.remove_prefix(k_SummaryHeaderV3.size());
        macDomain = k_SummaryMacDomainV3;
    }
    else
    {
        return std::nullopt;
    }
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexDigits + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexDigits] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseDigest(bytes.substr(k_MacTag.size(), k_HexDigits));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexDigits + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!DigestEqual(*k_Recorded, SummaryMac(secret, macDomain, bytes)))
    {
        return std::nullopt;
    }
    SummaryFile file;
    std::unordered_map<std::string, bool> seen;
    std::unordered_map<std::string, bool> seenSource;
    while (!bytes.empty())
    {
        auto line = NextLine(bytes);
        if (!line || !line->starts_with("unit ") || file.m_Units.size() >= k_SummaryUnitLimit)
        {
            return std::nullopt;
        }
        line->remove_prefix(5);
        const auto k_PredictText = Word(*line);
        const auto k_InputText = Word(*line);
        const auto k_SourceText = Word(*line);
        if (!k_PredictText || !k_InputText || !k_SourceText)
        {
            return std::nullopt;
        }
        const auto k_Predict = ParseDigest(*k_PredictText);
        const auto k_Input = ParseDigest(*k_InputText);
        const auto k_Source = ParseDigest(*k_SourceText);
        const auto k_Count = ParseCount(*line, k_SummaryFunctionLimit);
        if (!k_Predict || !k_Input || !k_Source || !k_Count || *k_Count > bytes.size() / 5 ||
            !seen.emplace(DigestBytes(*k_Predict), true).second ||
            !seenSource.emplace(DigestBytes(*k_Source), true).second)
        {
            return std::nullopt;
        }
        UnitSummary unit{*k_Predict, *k_Input, *k_Source, {}, {}, {}, {}, {}};
        for (size_t i = 0; i < *k_Count; ++i)
        {
            auto fn = NextLine(bytes);
            if (!fn || !fn->starts_with("fn "))
            {
                return std::nullopt;
            }
            fn->remove_prefix(3);
            const auto k_IndexText = Word(*fn);
            const auto k_Bits = Word(*fn);
            const auto k_SpanText = Word(*fn);
            if (!k_IndexText || !k_Bits || !k_SpanText)
            {
                return std::nullopt;
            }
            const auto k_Index = ParseCount(*k_IndexText, k_SummaryFunctionLimit - 1);
            if (!k_Index || (!unit.m_Functions.empty() && *k_Index <= unit.m_Functions.back().m_Index))
            {
                return std::nullopt;
            }
            SummaryFunction function;
            function.m_Index = static_cast<uint32_t>(*k_Index);
            if (!ParseBodySpan(*k_SpanText, function))
            {
                return std::nullopt;
            }
            if (*k_Bits != "-")
            {
                if (k_Bits->empty() || k_Bits->size() > k_SummaryParameterLimit)
                {
                    return std::nullopt;
                }
                for (const char k_C : *k_Bits)
                {
                    if (k_C != '0' && k_C != '1')
                    {
                        return std::nullopt;
                    }
                    function.m_Replaces.push_back(k_C == '1');
                }
            }
            const auto k_Colon = fn->find(':');
            if (k_Colon == std::string_view::npos)
            {
                return std::nullopt;
            }
            const auto k_Length = ParseCount(fn->substr(0, k_Colon), k_SummaryNameLimit);
            if (!k_Length || fn->size() - k_Colon - 1 != *k_Length)
            {
                return std::nullopt;
            }
            function.m_Name = std::string(fn->substr(k_Colon + 1));
            unit.m_Functions.push_back(std::move(function));
        }
        // P2 a4b: the unit's copy deps, strictly ascending (hex order = byte
        // order). a7: never the unit itself (summary_copies skips copies from the
        // own unit), so a self dep is forged or corrupt: the file is refused like
        // any other grammar break.
        constexpr std::string_view k_DepTag = "dep ";
        while (bytes.starts_with(k_DepTag))
        {
            auto dep = NextLine(bytes);
            if (!dep || unit.m_Deps.size() >= k_SummaryUnitLimit)
            {
                return std::nullopt;
            }
            dep->remove_prefix(k_DepTag.size());
            const auto k_Digest = ParseDigest(*dep);
            if (!k_Digest || *k_Digest == unit.m_Predict || (!unit.m_Deps.empty() && !(unit.m_Deps.back() < *k_Digest)))
            {
                return std::nullopt;
            }
            unit.m_Deps.push_back(*k_Digest);
        }
        // L4.2 (v4 only): bounded "fx <kind> <plen>:<primary> <mlen>:<member>
        // <arg_count>
        // [<alen>:<arg>...]\n".
        constexpr std::string_view k_FxTag = "fx ";
        while (bytes.starts_with(k_FxTag))
        {
            if (!allowEffects)
            {
                return std::nullopt;
            }
            auto fx = NextLine(bytes);
            if (!fx || unit.m_Effects.size() >= k_SummaryEffectLimit)
            {
                return std::nullopt;
            }
            fx->remove_prefix(k_FxTag.size());
            const auto k_KindText = Word(*fx);
            if (!k_KindText)
            {
                return std::nullopt;
            }
            const auto k_Kind = ParseEffectKind(*k_KindText);
            if (!k_Kind)
            {
                return std::nullopt;
            }
            const auto k_Primary = ParseSizedField(*fx, k_SummaryEffectStrLimit, true);
            const auto k_Member = ParseSizedField(*fx, k_SummaryEffectStrLimit, true);
            if (!k_Primary || !k_Member)
            {
                return std::nullopt;
            }
            std::optional<size_t> argCount;
            const auto k_Space = fx->find(' ');
            if (k_Space == std::string_view::npos)
            {
                argCount = ParseCount(*fx, k_SummaryEffectArgLimit);
                fx->remove_prefix(fx->size());
            }
            else
            {
                argCount = ParseCount(fx->substr(0, k_Space), k_SummaryEffectArgLimit);
                if (!argCount || *argCount == 0)
                {
                    return std::nullopt;
                }
                fx->remove_prefix(k_Space + 1);
            }
            if (!argCount || *argCount > fx->size() / 2)
            {
                return std::nullopt;
            }
            if (*argCount == 0 && !fx->empty())
            {
                return std::nullopt;
            }
            RecordedEffect effect;
            effect.m_Kind = *k_Kind;
            effect.m_Primary = std::string(*k_Primary);
            effect.m_Member = std::string(*k_Member);
            effect.m_Args.reserve(*argCount);
            for (size_t a = 0; a < *argCount; ++a)
            {
                const bool k_NeedSpace = (a + 1 < *argCount);
                const auto k_Arg = ParseSizedField(*fx, k_SummaryEffectStrLimit, k_NeedSpace);
                if (!k_Arg)
                {
                    return std::nullopt;
                }
                effect.m_Args.emplace_back(*k_Arg);
            }
            if (!fx->empty() || !ValidateRecordedEffect(effect))
            {
                return std::nullopt;
            }
            unit.m_Effects.push_back(std::move(effect));
        }
        // L4.4 (v5 only): bounded split surface deps for early cutoff.
        constexpr std::string_view k_SdepTag = "sdep ";
        std::unordered_set<std::string> seenSdeps;
        while (bytes.starts_with(k_SdepTag))
        {
            if (!allowSurfaceDeps || unit.m_SurfaceDeps.size() >= k_SummaryUnitLimit)
            {
                return std::nullopt;
            }
            auto sdLine = NextLine(bytes);
            if (!sdLine)
            {
                return std::nullopt;
            }
            sdLine->remove_prefix(k_SdepTag.size());
            const auto k_UnitKeyTok = Word(*sdLine);
            const auto k_MaskTok = Word(*sdLine);
            const auto k_RepTok = Word(*sdLine);
            const auto k_DeclTok = Word(*sdLine);
            const auto k_LayoutTok = Word(*sdLine);
            const auto k_BorrowTok = Word(*sdLine);
            if (!k_UnitKeyTok || !k_MaskTok || !k_RepTok || !k_DeclTok || !k_LayoutTok || !k_BorrowTok ||
                sdLine->empty())
            {
                return std::nullopt;
            }
            const auto k_UnitKey = ParseDigest(*k_UnitKeyTok);
            const auto k_Mask = ParseCount(*k_MaskTok, SurfaceFacetMask(SurfaceFacet::All));
            const auto k_Decl = ParseDigest(*k_DeclTok);
            const auto k_Layout = ParseDigest(*k_LayoutTok);
            const auto k_BorrowExport = ParseDigest(*k_BorrowTok);
            const auto k_InlineBody = ParseDigest(*sdLine);
            if (!k_UnitKey || !k_Mask || !ValidSurfaceMask(static_cast<uint8_t>(*k_Mask)) ||
                (*k_RepTok != "0" && *k_RepTok != "1") || !k_Decl || !k_Layout || !k_BorrowExport || !k_InlineBody ||
                DigestEqual(*k_UnitKey, unit.m_Predict) || !seenSdeps.emplace(DigestBytes(*k_UnitKey)).second)
            {
                return std::nullopt;
            }
            SurfaceDependency sd;
            sd.m_UnitKey = *k_UnitKey;
            sd.m_ConsumedMask = static_cast<uint8_t>(*k_Mask);
            sd.m_ReplaceBit = (*k_RepTok == "1");
            sd.m_Surface = {*k_Decl, *k_Layout, *k_BorrowExport, *k_InlineBody};
            unit.m_SurfaceDeps.push_back(sd);
        }
        // L-OWN.8 (v5 only): package-internal inferred receiver views (never hashed
        // externally).
        const auto k_NextTok = [](std::string_view& cur) -> std::optional<std::string_view>
        {
            while (!cur.empty() && cur.front() == ' ')
            {
                cur.remove_prefix(1);
            }
            if (cur.empty())
            {
                return std::nullopt;
            }
            const auto k_Sp = cur.find(' ');
            const auto k_Tok = k_Sp == std::string_view::npos ? cur : cur.substr(0, k_Sp);
            cur.remove_prefix(k_Sp == std::string_view::npos ? cur.size() : k_Sp + 1);
            return k_Tok;
        };
        constexpr std::string_view k_IrvTag = "irv ";
        while (bytes.starts_with(k_IrvTag))
        {
            if (!allowSurfaceDeps || unit.m_InferredViews.size() >= k_SummaryFunctionLimit)
            {
                return std::nullopt;
            }
            auto ivLine = NextLine(bytes);
            if (!ivLine)
            {
                return std::nullopt;
            }
            ivLine->remove_prefix(k_IrvTag.size());
            const auto k_FnTok = k_NextTok(*ivLine);
            const auto k_NameTok = k_NextTok(*ivLine);
            const auto k_SynthTok = k_NextTok(*ivLine);
            const auto k_ActTok = k_NextTok(*ivLine);
            const auto k_CntTok = k_NextTok(*ivLine);
            if (!k_FnTok || !k_NameTok || !k_SynthTok || !k_ActTok || !k_CntTok)
            {
                return std::nullopt;
            }
            const auto k_FnIdx = ParseCount(*k_FnTok, k_SummaryFunctionLimit - 1);
            const auto k_Colon = k_NameTok->find(':');
            const auto k_NameLen = k_Colon == std::string_view::npos
                                       ? std::nullopt
                                       : ParseCount(k_NameTok->substr(0, k_Colon), k_SummaryNameLimit);
            const auto k_Cnt = ParseCount(*k_CntTok, k_SummaryParameterLimit);
            if (!k_FnIdx || !k_NameLen || k_NameTok->size() != k_Colon + 1 + *k_NameLen ||
                (*k_SynthTok != "0" && *k_SynthTok != "1") || (*k_ActTok != "0" && *k_ActTok != "1") || !k_Cnt)
            {
                return std::nullopt;
            }
            SummaryReceiverView iv;
            iv.m_FnIndex = static_cast<uint32_t>(*k_FnIdx);
            iv.m_LinkName = std::string(k_NameTok->substr(k_Colon + 1));
            iv.m_IsSynthesized = (*k_SynthTok == "1");
            iv.m_View.m_Active = (*k_ActTok == "1");
            iv.m_View.m_Entries.reserve(*k_Cnt);
            for (size_t ei = 0; ei < *k_Cnt; ++ei)
            {
                const auto k_ExclTok = k_NextTok(*ivLine);
                const auto k_PlenTok = k_NextTok(*ivLine);
                if (!k_ExclTok || !k_PlenTok || (*k_ExclTok != "0" && *k_ExclTok != "1"))
                {
                    return std::nullopt;
                }
                const auto k_Plen = ParseCount(*k_PlenTok, k_SummaryParameterLimit);
                if (!k_Plen || *k_Plen == 0)
                {
                    return std::nullopt;
                }
                ReceiverViewEntry entry;
                entry.m_Exclusive = (*k_ExclTok == "1");
                entry.m_FieldIndices.reserve(*k_Plen);
                for (size_t pi = 0; pi < *k_Plen; ++pi)
                {
                    const auto k_IdxTok = k_NextTok(*ivLine);
                    if (!k_IdxTok)
                    {
                        return std::nullopt;
                    }
                    const auto k_Fidx = ParseCount(*k_IdxTok, k_SummaryParameterLimit);
                    if (!k_Fidx)
                    {
                        return std::nullopt;
                    }
                    entry.m_FieldIndices.push_back(*k_Fidx);
                }
                iv.m_View.m_Entries.push_back(std::move(entry));
            }
            if (!ivLine->empty())
            {
                return std::nullopt;
            }
            unit.m_InferredViews.push_back(std::move(iv));
        }
        file.m_Units.push_back(std::move(unit));
    }
    return file;
}

auto ParseSummariesChecked(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::expected<SummaryFile, SummaryStale>
{
    auto parsed = ParseSummaries(secret, bytes, maxBytes);
    if (!parsed)
    {
        return std::unexpected(SummaryStale{});
    }
    return *parsed;
}

auto FormatSummarySize(const Digest& secret, uint64_t size) -> std::string
{
    return std::string(k_SizeHeader) + std::to_string(size) + ' ' + ToHex(SizeMac(secret, size)) + '\n';
}

auto ParseSummarySize(const Digest& secret, std::string_view bytes) -> std::optional<uint64_t>
{
    if (bytes.size() > k_SummarySizeFileBound || !bytes.starts_with(k_SizeHeader) || !bytes.ends_with('\n'))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_SizeHeader.size());
    bytes.remove_suffix(1);
    const auto k_SizeText = Word(bytes);
    if (!k_SizeText)
    {
        return std::nullopt;
    }
    const auto k_Size = ParseCount(*k_SizeText, SummarySizeBound(uint64_t{1} << 41U));
    const auto k_Recorded = ParseDigest(bytes);
    if (!k_Size || !k_Recorded || !DigestEqual(*k_Recorded, SizeMac(secret, *k_Size)))
    {
        return std::nullopt;
    }
    return static_cast<uint64_t>(*k_Size);
}

} // namespace Agni

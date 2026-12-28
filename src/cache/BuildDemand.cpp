#include "cache/BuildDemand.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/RecordFields.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{

constexpr std::string_view k_BuildDemandHeader = "agni-build-demand 1\n";
constexpr std::string_view k_BuildDemandMacDomain = "agni-build-demand-mac-1\n";
constexpr std::string_view k_MacTag = "mac ";
constexpr std::string_view k_EndLine = "end\n";

auto BuildDemandMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_BuildDemandMacDomain).Update(body);
    return hasher.GetDigest();
}

void AppendLenPrefixed(std::string& out, std::string_view value)
{
    out += std::to_string(value.size());
    out += ':';
    out += value;
}

auto ParseU64(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    uint64_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

struct LineCursor
{
    std::string_view m_Text;
    size_t m_Pos = 0;

    [[nodiscard]]
    auto AtEnd() const -> bool
    {
        return m_Pos >= m_Text.size();
    }

    auto NextLine() -> std::optional<std::string_view>
    {
        if (m_Pos >= m_Text.size())
        {
            return std::nullopt;
        }
        const size_t k_Nl = m_Text.find('\n', m_Pos);
        if (k_Nl == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Line = m_Text.substr(m_Pos, k_Nl - m_Pos);
        m_Pos = k_Nl + 1;
        return k_Line;
    }

    auto ReadLenPrefixed(size_t maxLen) -> std::optional<std::string>
    {
        const size_t k_Colon = m_Text.find(':', m_Pos);
        if (k_Colon == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto k_Len = ParseU64(m_Text.substr(m_Pos, k_Colon - m_Pos));
        if (!k_Len || *k_Len > maxLen || k_Colon + 1 + *k_Len > m_Text.size())
        {
            return std::nullopt;
        }
        std::string value(m_Text.substr(k_Colon + 1, static_cast<size_t>(*k_Len)));
        m_Pos = k_Colon + 1 + static_cast<size_t>(*k_Len);
        return value;
    }

    auto ExpectChar(char c) -> bool
    {
        if (m_Pos >= m_Text.size() || m_Text[m_Pos] != c)
        {
            return false;
        }
        ++m_Pos;
        return true;
    }

    auto ReadTokenUntil(char delim) -> std::optional<std::string_view>
    {
        const size_t k_At = m_Text.find(delim, m_Pos);
        if (k_At == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Tok = m_Text.substr(m_Pos, k_At - m_Pos);
        m_Pos = k_At + 1;
        return k_Tok;
    }
};

auto ParseStringList(LineCursor& cur, std::string_view prefix, size_t maxItems, size_t maxItemLen)
    -> std::optional<std::vector<std::string>>
{
    if (cur.m_Text.substr(cur.m_Pos, prefix.size()) != prefix)
    {
        return std::nullopt;
    }
    cur.m_Pos += prefix.size();
    const auto k_CountTok = cur.ReadTokenUntil('\n');
    if (!k_CountTok)
    {
        return std::nullopt;
    }
    const auto k_Count = ParseU64(*k_CountTok);
    if (!k_Count || *k_Count > maxItems)
    {
        return std::nullopt;
    }
    std::vector<std::string> items;
    items.reserve(static_cast<size_t>(*k_Count));
    for (uint64_t i = 0; i < *k_Count; ++i)
    {
        if (!cur.ExpectChar(' ') || !cur.ExpectChar('-'))
        {
            return std::nullopt;
        }
        auto item = cur.ReadLenPrefixed(maxItemLen);
        if (!item || !cur.ExpectChar('\n'))
        {
            return std::nullopt;
        }
        items.push_back(std::move(*item));
    }
    return items;
}

void AppendStringList(std::string& out, std::string_view prefix, const std::vector<std::string>& items)
{
    out += prefix;
    out += std::to_string(items.size());
    out += '\n';
    for (const auto& item : items)
    {
        out += " -";
        AppendLenPrefixed(out, item);
        out += '\n';
    }
}

auto CollectUnitMemberStableIds(const Unit& unit) -> std::vector<std::string>
{
    std::vector<std::string> ids;
    ids.reserve(unit.m_Module.m_Functions.size());
    for (const auto& fn : unit.m_Module.m_Functions)
    {
        const std::string k_Id = ComputeFnStableId(unit, fn);
        if (!k_Id.empty())
        {
            ids.push_back(k_Id);
        }
    }
    std::ranges::sort(ids);
    return ids;
}

auto IsMethodOrDrop(const Function& fn) -> bool
{
    return fn.m_Receiver || fn.m_MethodType.HasValue() || fn.m_ReceiverPath.HasValue() ||
           fn.m_ConformanceQualifier.HasValue() || fn.m_ConformanceStatement.has_value() || fn.m_Name == "drop";
}

auto ComputeUnitSourceDigest(const Digest& secret, const Unit& unit) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-build-demand-src-1\n");
    if (unit.m_Source)
    {
        hasher.Update(std::to_string(unit.m_Source->m_Path.size())).Update(":").Update(unit.m_Source->m_Path);
        hasher.Update("\n");
        hasher.Update(std::to_string(unit.m_Source->m_Text.size())).Update(":").Update(unit.m_Source->m_Text);
    }
    return hasher.GetDigest();
}

} // namespace

auto ParseBuildFnReuseMode() -> BuildFnReuseMode
{
    const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_BUILD_FN_REUSE");
    if (!k_Env || !*k_Env || (*k_Env)->empty())
    {
        return BuildFnReuseMode::Off;
    }
    const std::string_view k_Val = **k_Env;
    if (k_Val == "observe")
    {
        return BuildFnReuseMode::Observe;
    }
    if (k_Val == "verify")
    {
        return BuildFnReuseMode::Verify;
    }
    if (k_Val == "use")
    {
        return BuildFnReuseMode::Use;
    }
    return BuildFnReuseMode::Off;
}

auto BuildFnReuseModeName(BuildFnReuseMode mode) -> std::string
{
    switch (mode)
    {
    case BuildFnReuseMode::Off:
        return "off";
    case BuildFnReuseMode::Observe:
        return "observe";
    case BuildFnReuseMode::Verify:
        return "verify";
    case BuildFnReuseMode::Use:
        return "use";
    }
    return "off";
}

auto BuildDemandStateName(BuildDemandState state) -> std::string_view
{
    switch (state)
    {
    case BuildDemandState::Unknown:
        return "unknown";
    case BuildDemandState::Dirty:
        return "dirty";
    case BuildDemandState::SummaryValid:
        return "summary_valid";
    case BuildDemandState::ObjectCandidate:
        return "object_candidate";
    case BuildDemandState::NeedBody:
        return "need_body";
    case BuildDemandState::Materialized:
        return "materialized";
    case BuildDemandState::ObjectValid:
        return "object_valid";
    case BuildDemandState::Rejected:
        return "rejected";
    }
    return "unknown";
}

auto IsStrictBuildReuseLeaf(const Unit& unit, const Function& fn, const FnReuseDecision& fnDecision) -> bool
{
    if (unit.m_ShippedStd || unit.m_SnapshotHydrated)
    {
        return false;
    }
    if (!fnDecision.m_Reusable || fnDecision.m_Record == nullptr)
    {
        return false;
    }
    if (fnDecision.m_Stage != FnReuseStage::LeafA && fnDecision.m_Stage != FnReuseStage::NonProjectionSingleReturnC)
    {
        return false;
    }
    if (!fnDecision.m_Record->m_Effects.empty() || !fnDecision.m_Record->m_Dependencies.empty())
    {
        return false;
    }
    if (fn.m_PublicSymbol || fn.m_PackageOnly || fn.m_Name == "main")
    {
        return false;
    }
    if (!fn.m_Generics.empty() || fn.m_OwnerGenerics > 0 || fn.m_Instance)
    {
        return false;
    }
    if (fn.m_Test || fn.m_Bench || fn.m_AsyncFunction || fn.m_AsyncBody != nullptr || fn.m_AsyncPoll != nullptr ||
        fn.m_Builtin || fn.m_ConstFn || fn.m_UnsafeFunction || fn.m_CAbi != Function::CAbi::None ||
        fn.m_Placeholder || fn.m_PartialBody || fn.m_Poisoned || fn.m_DynInterface != nullptr ||
        fn.m_BoundInterface != nullptr || fn.m_DefaultBodyTemplate || fn.m_DefaultTemplate != nullptr ||
        fn.m_ScopeBody || fn.m_ScopeEntry || fn.m_ScopedSpawn || fn.m_ForeignSymbol || fn.m_ForeignTable ||
        !fn.m_TargetFeatures.empty() || !fn.m_InheritedTargetFeatures.empty())
    {
        return false;
    }
    if (IsMethodOrDrop(fn))
    {
        return false;
    }
    return true;
}

auto FormatBuildDemand(const Digest& secret, const BuildDemandRecord& record, size_t maxBytes)
    -> std::optional<std::string>
{
    if (record.m_Version != k_BuildDemandVersion || record.m_Units.size() > k_BuildDemandMaxUnits ||
        record.m_Cgus.size() > k_BuildDemandMaxCgus || record.m_Functions.size() > k_BuildDemandMaxFns)
    {
        return std::nullopt;
    }

    std::string body;
    body.reserve(4096);
    body += k_BuildDemandHeader;
    body += "ctx ";
    body += ToHex(record.m_ContextDigest);
    body += '\n';

    body += "units ";
    body += std::to_string(record.m_Units.size());
    body += '\n';
    for (const auto& u : record.m_Units)
    {
        if (u.m_ModuleName.size() > k_SummaryNameLimit || u.m_PackageId.size() > k_SummaryNameLimit ||
            u.m_MemberStableIds.size() > k_BuildDemandMaxList)
        {
            return std::nullopt;
        }
        body += "u ";
        AppendLenPrefixed(body, u.m_ModuleName);
        body += ' ';
        AppendLenPrefixed(body, u.m_PackageId);
        body += ' ';
        body += (u.m_ShippedStd ? '1' : '0');
        body += ' ';
        body += (u.m_HasCopiedOut ? '1' : '0');
        body += ' ';
        body += ToHex(u.m_UnitDeclDigest);
        body += ' ';
        body += ToHex(u.m_UpstreamDigest);
        body += ' ';
        body += ToHex(u.m_UnitSourceDigest);
        body += '\n';
        AppendStringList(body, "um ", u.m_MemberStableIds);
        if (body.size() > maxBytes)
        {
            return std::nullopt;
        }
    }

    body += "cgus ";
    body += std::to_string(record.m_Cgus.size());
    body += '\n';
    for (const auto& c : record.m_Cgus)
    {
        if (c.m_ModuleName.size() > k_SummaryNameLimit || c.m_MemberStableIds.size() > k_BuildDemandMaxList ||
            c.m_CopiedCallees.size() > k_BuildDemandMaxList || c.m_GeneratedHelpers.size() > k_BuildDemandMaxList)
        {
            return std::nullopt;
        }
        body += "c ";
        body += std::to_string(c.m_CguIndex);
        body += ' ';
        AppendLenPrefixed(body, c.m_ModuleName);
        body += ' ';
        body += std::to_string(c.m_Bucket);
        body += ' ';
        body += std::to_string(c.m_Buckets);
        body += ' ';
        body += (c.m_IsInstances ? '1' : '0');
        body += ' ';
        body += (c.m_IsWholeProgram ? '1' : '0');
        body += ' ';
        body += (c.m_IsEntry ? '1' : '0');
        body += ' ';
        body += ToHex(c.m_CguKey);
        body += ' ';
        body += ToHex(c.m_ObjectDigest);
        body += ' ';
        body += std::to_string(c.m_ObjectSize);
        body += '\n';
        AppendStringList(body, "cm ", c.m_MemberStableIds);
        AppendStringList(body, "cc ", c.m_CopiedCallees);
        AppendStringList(body, "ch ", c.m_GeneratedHelpers);
        if (body.size() > maxBytes)
        {
            return std::nullopt;
        }
    }

    body += "fns ";
    body += std::to_string(record.m_Functions.size());
    body += '\n';
    for (const auto& f : record.m_Functions)
    {
        if (f.m_StableId.size() > k_SummaryNameLimit || f.m_LinkName.size() > k_SummaryNameLimit ||
            f.m_ModuleName.size() > k_SummaryNameLimit || f.m_Callees.size() > k_BuildDemandMaxList ||
            f.m_NominalTypes.size() > k_BuildDemandMaxList)
        {
            return std::nullopt;
        }
        body += "f ";
        AppendLenPrefixed(body, f.m_StableId);
        body += ' ';
        AppendLenPrefixed(body, f.m_LinkName);
        body += ' ';
        AppendLenPrefixed(body, f.m_ModuleName);
        body += ' ';
        body += std::to_string(f.m_CguIndex);
        body += ' ';
        body += (f.m_IsPrivateMonoLeaf ? '1' : '0');
        body += '\n';
        AppendStringList(body, "fc ", f.m_Callees);
        AppendStringList(body, "ft ", f.m_NominalTypes);
        if (body.size() > maxBytes)
        {
            return std::nullopt;
        }
    }

    body += k_EndLine;
    const Digest k_Mac = BuildDemandMac(secret, body);
    body += k_MacTag;
    body += ToHex(k_Mac);
    body += '\n';
    if (body.size() > maxBytes)
    {
        return std::nullopt;
    }
    return body;
}

auto ParseBuildDemand(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<BuildDemandRecord>
{
    if (bytes.empty() || bytes.size() > maxBytes)
    {
        return std::nullopt;
    }
    const size_t k_MacLineLen = k_MacTag.size() + CacheInternal::k_HexSize + 1;
    if (bytes.size() < k_BuildDemandHeader.size() + k_EndLine.size() + k_MacLineLen)
    {
        return std::nullopt;
    }
    const size_t k_BodyLen = bytes.size() - k_MacLineLen;
    const std::string_view k_Body = bytes.substr(0, k_BodyLen);
    const std::string_view k_Trailer = bytes.substr(k_BodyLen);
    if (!k_Trailer.starts_with(k_MacTag) || k_Trailer.back() != '\n')
    {
        return std::nullopt;
    }
    const auto k_StoredMac = CacheInternal::ParseHex(k_Trailer.substr(k_MacTag.size(), CacheInternal::k_HexSize));
    if (!k_StoredMac || !DigestEqual(*k_StoredMac, BuildDemandMac(secret, k_Body)))
    {
        return std::nullopt;
    }
    if (!k_Body.starts_with(k_BuildDemandHeader))
    {
        return std::nullopt;
    }

    LineCursor cur{k_Body, k_BuildDemandHeader.size()};
    BuildDemandRecord record;
    record.m_Version = k_BuildDemandVersion;

    const auto k_CtxLine = cur.NextLine();
    if (!k_CtxLine || !k_CtxLine->starts_with("ctx "))
    {
        return std::nullopt;
    }
    const auto k_CtxDig = CacheInternal::ParseHex(k_CtxLine->substr(4));
    if (!k_CtxDig)
    {
        return std::nullopt;
    }
    record.m_ContextDigest = *k_CtxDig;

    const auto k_UnitsHdr = cur.NextLine();
    if (!k_UnitsHdr || !k_UnitsHdr->starts_with("units "))
    {
        return std::nullopt;
    }
    const auto k_UnitCount = ParseU64(k_UnitsHdr->substr(6));
    if (!k_UnitCount || *k_UnitCount > k_BuildDemandMaxUnits)
    {
        return std::nullopt;
    }
    record.m_Units.reserve(static_cast<size_t>(*k_UnitCount));
    for (uint64_t i = 0; i < *k_UnitCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "u ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        BuildDemandUnit unit;
        auto modName = cur.ReadLenPrefixed(k_SummaryNameLimit);
        if (!modName || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        unit.m_ModuleName = std::move(*modName);
        auto pkgId = cur.ReadLenPrefixed(k_SummaryNameLimit);
        if (!pkgId || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        unit.m_PackageId = std::move(*pkgId);
        const auto k_StdTok = cur.ReadTokenUntil(' ');
        const auto k_CopyTok = cur.ReadTokenUntil(' ');
        const auto k_DeclTok = cur.ReadTokenUntil(' ');
        const auto k_UpTok = cur.ReadTokenUntil(' ');
        const auto k_SrcTok = cur.ReadTokenUntil('\n');
        if (!k_StdTok || !k_CopyTok || !k_DeclTok || !k_UpTok || !k_SrcTok || (*k_StdTok != "0" && *k_StdTok != "1") ||
            (*k_CopyTok != "0" && *k_CopyTok != "1"))
        {
            return std::nullopt;
        }
        const auto k_DeclDig = CacheInternal::ParseHex(*k_DeclTok);
        const auto k_UpDig = CacheInternal::ParseHex(*k_UpTok);
        const auto k_SrcDig = CacheInternal::ParseHex(*k_SrcTok);
        if (!k_DeclDig || !k_UpDig || !k_SrcDig)
        {
            return std::nullopt;
        }
        unit.m_ShippedStd = *k_StdTok == "1";
        unit.m_HasCopiedOut = *k_CopyTok == "1";
        unit.m_UnitDeclDigest = *k_DeclDig;
        unit.m_UpstreamDigest = *k_UpDig;
        unit.m_UnitSourceDigest = *k_SrcDig;
        auto members = ParseStringList(cur, "um ", k_BuildDemandMaxList, k_SummaryNameLimit);
        if (!members)
        {
            return std::nullopt;
        }
        unit.m_MemberStableIds = std::move(*members);
        record.m_Units.push_back(std::move(unit));
    }

    const auto k_CgusHdr = cur.NextLine();
    if (!k_CgusHdr || !k_CgusHdr->starts_with("cgus "))
    {
        return std::nullopt;
    }
    const auto k_CguCount = ParseU64(k_CgusHdr->substr(5));
    if (!k_CguCount || *k_CguCount > k_BuildDemandMaxCgus)
    {
        return std::nullopt;
    }
    record.m_Cgus.reserve(static_cast<size_t>(*k_CguCount));
    for (uint64_t i = 0; i < *k_CguCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "c ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        BuildDemandCgu cgu;
        const auto k_IdxTok = cur.ReadTokenUntil(' ');
        if (!k_IdxTok)
        {
            return std::nullopt;
        }
        const auto k_IdxVal = ParseU64(*k_IdxTok);
        if (!k_IdxVal)
        {
            return std::nullopt;
        }
        cgu.m_CguIndex = static_cast<size_t>(*k_IdxVal);
        auto modName = cur.ReadLenPrefixed(k_SummaryNameLimit);
        if (!modName || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        cgu.m_ModuleName = std::move(*modName);
        const auto k_BucketTok = cur.ReadTokenUntil(' ');
        const auto k_BucketsTok = cur.ReadTokenUntil(' ');
        const auto k_InstTok = cur.ReadTokenUntil(' ');
        const auto k_WholeTok = cur.ReadTokenUntil(' ');
        const auto k_EntryTok = cur.ReadTokenUntil(' ');
        const auto k_KeyTok = cur.ReadTokenUntil(' ');
        const auto k_DigTok = cur.ReadTokenUntil(' ');
        const auto k_SizeTok = cur.ReadTokenUntil('\n');
        if (!k_BucketTok || !k_BucketsTok || !k_InstTok || !k_WholeTok || !k_EntryTok || !k_KeyTok || !k_DigTok ||
            !k_SizeTok)
        {
            return std::nullopt;
        }
        const auto k_Bucket = ParseU64(*k_BucketTok);
        const auto k_Buckets = ParseU64(*k_BucketsTok);
        const auto k_Size = ParseU64(*k_SizeTok);
        const auto k_KeyDig = CacheInternal::ParseHex(*k_KeyTok);
        const auto k_ObjDig = CacheInternal::ParseHex(*k_DigTok);
        if (!k_Bucket || !k_Buckets || !k_Size || !k_KeyDig || !k_ObjDig || (*k_InstTok != "0" && *k_InstTok != "1") ||
            (*k_WholeTok != "0" && *k_WholeTok != "1") || (*k_EntryTok != "0" && *k_EntryTok != "1"))
        {
            return std::nullopt;
        }
        cgu.m_Bucket = static_cast<size_t>(*k_Bucket);
        cgu.m_Buckets = static_cast<size_t>(*k_Buckets);
        cgu.m_IsInstances = *k_InstTok == "1";
        cgu.m_IsWholeProgram = *k_WholeTok == "1";
        cgu.m_IsEntry = *k_EntryTok == "1";
        cgu.m_CguKey = *k_KeyDig;
        cgu.m_ObjectDigest = *k_ObjDig;
        cgu.m_ObjectSize = *k_Size;
        auto members = ParseStringList(cur, "cm ", k_BuildDemandMaxList, k_SummaryNameLimit);
        auto copies = ParseStringList(cur, "cc ", k_BuildDemandMaxList, k_SummaryNameLimit);
        auto helpers = ParseStringList(cur, "ch ", k_BuildDemandMaxList, k_SummaryNameLimit);
        if (!members || !copies || !helpers)
        {
            return std::nullopt;
        }
        cgu.m_MemberStableIds = std::move(*members);
        cgu.m_CopiedCallees = std::move(*copies);
        cgu.m_GeneratedHelpers = std::move(*helpers);
        record.m_Cgus.push_back(std::move(cgu));
    }

    const auto k_FnsHdr = cur.NextLine();
    if (!k_FnsHdr || !k_FnsHdr->starts_with("fns "))
    {
        return std::nullopt;
    }
    const auto k_FnCount = ParseU64(k_FnsHdr->substr(4));
    if (!k_FnCount || *k_FnCount > k_BuildDemandMaxFns)
    {
        return std::nullopt;
    }
    record.m_Functions.reserve(static_cast<size_t>(*k_FnCount));
    for (uint64_t i = 0; i < *k_FnCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "f ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        BuildDemandFn fn;
        auto stableId = cur.ReadLenPrefixed(k_SummaryNameLimit);
        if (!stableId || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto linkName = cur.ReadLenPrefixed(k_SummaryNameLimit);
        if (!linkName || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto modName = cur.ReadLenPrefixed(k_SummaryNameLimit);
        if (!modName || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        const auto k_CguTok = cur.ReadTokenUntil(' ');
        const auto k_LeafTok = cur.ReadTokenUntil('\n');
        if (!k_CguTok || !k_LeafTok || (*k_LeafTok != "0" && *k_LeafTok != "1"))
        {
            return std::nullopt;
        }
        const auto k_CguVal = ParseU64(*k_CguTok);
        if (!k_CguVal)
        {
            return std::nullopt;
        }
        fn.m_StableId = std::move(*stableId);
        fn.m_LinkName = std::move(*linkName);
        fn.m_ModuleName = std::move(*modName);
        fn.m_CguIndex = static_cast<size_t>(*k_CguVal);
        fn.m_IsPrivateMonoLeaf = *k_LeafTok == "1";
        auto callees = ParseStringList(cur, "fc ", k_BuildDemandMaxList, k_SummaryNameLimit);
        auto types = ParseStringList(cur, "ft ", k_BuildDemandMaxList, k_SummaryNameLimit);
        if (!callees || !types)
        {
            return std::nullopt;
        }
        fn.m_Callees = std::move(*callees);
        fn.m_NominalTypes = std::move(*types);
        record.m_Functions.push_back(std::move(fn));
    }

    const auto k_EndTok = cur.NextLine();
    if (!k_EndTok || *k_EndTok != "end" || !cur.AtEnd())
    {
        return std::nullopt;
    }
    return record;
}

auto ReadBuildDemand(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<BuildDemandRecord>
{
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseBuildDemand(secret, k_Read.m_Text, maxBytes);
}

auto PlanBuildDemandReuse(const Program& program, const Digest& secret, const Digest& contextDigest,
                          const BuildDemandRecord* previous, const FnReusePlan& fnReusePlan,
                          const ObjectStore& objectStore, BuildFnReuseMode mode) -> BuildDemandPlan
{
    BuildDemandPlan plan;
    plan.m_Stats.m_Mode = mode;
    plan.m_UnitObjectValid.assign(program.m_Units.size(), false);
    if (mode == BuildFnReuseMode::Off)
    {
        return plan;
    }

    if (previous == nullptr || previous->m_Version != k_BuildDemandVersion ||
        !DigestEqual(previous->m_ContextDigest, contextDigest))
    {
        for (const auto& fnDec : fnReusePlan.m_Decisions)
        {
            BuildDemandFnDecision dec;
            dec.m_UnitIndex = fnDec.m_UnitIndex;
            dec.m_FnIndex = fnDec.m_FnIndex;
            dec.m_StableId = fnDec.m_StableId;
            dec.m_ObjectValid = false;
            dec.m_BodyRequired = true;
            dec.m_DisplayState = BuildDemandState::Unknown;
            dec.m_Reason = previous == nullptr ? "no_build_demand" : "build_context_changed";
            if (!dec.m_StableId.empty())
            {
                plan.m_DecisionByStableId.emplace(dec.m_StableId, plan.m_Decisions.size());
            }
            plan.m_Decisions.push_back(std::move(dec));
        }
        plan.m_Stats.m_MaterializedUnits = program.m_Units.size();
        return plan;
    }

    std::unordered_map<std::string, const BuildDemandUnit*> prevUnits;
    prevUnits.reserve(previous->m_Units.size());
    for (const auto& u : previous->m_Units)
    {
        prevUnits.emplace(u.m_ModuleName, &u);
    }

    std::unordered_map<std::string, std::vector<const BuildDemandCgu*>> prevCgusByModule;
    for (const auto& c : previous->m_Cgus)
    {
        if (!c.m_IsInstances && !c.m_IsWholeProgram && !c.m_ModuleName.empty())
        {
            prevCgusByModule[c.m_ModuleName].push_back(&c);
        }
    }

    std::unordered_map<std::string, const BuildDemandFn*> prevFnsById;
    prevFnsById.reserve(previous->m_Functions.size());
    for (const auto& f : previous->m_Functions)
    {
        prevFnsById.emplace(f.m_StableId, &f);
    }

    // Track per-unit function validity from FnReusePlan. Any locally dirty or
    // non-reusable function taints its entire unit (all siblings must materialize).
    std::vector<bool> unitHasDirtyFn(program.m_Units.size(), false);
    for (const auto& fnDec : fnReusePlan.m_Decisions)
    {
        if (fnDec.m_UnitIndex >= program.m_Units.size() || !program.m_Units[fnDec.m_UnitIndex])
        {
            continue;
        }
        if (!fnDec.m_Reusable)
        {
            // Check whether the reason is an actual semantic/body change vs an
            // expected exclusion (like a public wrapper calling a leaf in a clean unit).
            // For public/non-leaf functions in a clean unit, we still verify the whole
            // unit's source/decl/upstream digests AND every function's body digest below!
            if (fnDec.m_Reason == "body_changed" || fnDec.m_Reason == "decl_surface_changed" ||
                fnDec.m_Reason == "upstream_changed" || fnDec.m_Reason == "ownership_key_changed" ||
                fnDec.m_Reason == "context_changed" || fnDec.m_Reason == "dep_changed" ||
                fnDec.m_Reason == "dep_missing" || fnDec.m_Reason == "scc_dirty" ||
                fnDec.m_Reason == "no_previous_record" || fnDec.m_Reason == "invalid_record" ||
                fnDec.m_Reason == "stage_changed")
            {
                unitHasDirtyFn[fnDec.m_UnitIndex] = true;
            }
        }
    }

    // Also verify ALL functions in a unit (including public/non-leaf) have unchanged
    // UnitDeclDigest, UpstreamDigest, member set, and validated on-disk CGU objects.
    // To guarantee no silent body edit in a non-eligible sibling (e.g. a `pub fn`)
    // goes undetected, hash every unit's full source text digest inside UnitDeclDigest
    // OR check per-function body digest for all functions in the unit!
    const size_t k_UnitCount = program.m_Units.size();
    std::vector<bool> unitDirty(k_UnitCount, false);
    std::vector<std::string_view> unitReason(k_UnitCount, std::string_view{});
    bool anyUnitDirty = false;

    for (size_t uIdx = 0; uIdx < k_UnitCount; ++uIdx)
    {
        if (!program.m_Units[uIdx])
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "missing_unit";
            continue;
        }
        const Unit& unit = *program.m_Units[uIdx];
        if (unit.m_ShippedStd || unit.m_SnapshotHydrated)
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "std_or_snapshot";
            continue;
        }
        const auto k_PrevIt = prevUnits.find(unit.m_Module.m_Name);
        if (k_PrevIt == prevUnits.end())
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "new_unit";
            anyUnitDirty = true;
            continue;
        }
        const BuildDemandUnit& prevUnit = *k_PrevIt->second;
        const Digest k_DeclDig = ComputeUnitDeclSurfaceDigest(secret, unit);
        const Digest k_UpDig = ComputeUpstreamSurfaceDigest(secret, program, uIdx);
        const Digest k_SrcDig = ComputeUnitSourceDigest(secret, unit);
        const auto k_Members = CollectUnitMemberStableIds(unit);

        if (!DigestEqual(k_SrcDig, prevUnit.m_UnitSourceDigest))
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "unit_source_changed";
            anyUnitDirty = true;
            continue;
        }
        if (!DigestEqual(k_DeclDig, prevUnit.m_UnitDeclDigest) || !DigestEqual(k_UpDig, prevUnit.m_UpstreamDigest) ||
            k_Members != prevUnit.m_MemberStableIds)
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "unit_surface_or_membership_changed";
            anyUnitDirty = true;
            continue;
        }
        if (unitHasDirtyFn[uIdx])
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "sibling_fn_dirty";
            anyUnitDirty = true;
            continue;
        }
        // Validate every non-eligible function in the unit didn't have a body change
        // by verifying its CGU object key requires unchanged unit bytes — wait: at plan
        // time, if a public wrapper function in the unit changed its body, its body
        // digest changed. Check `ComputeFnBodyDigest`? Better: `prevUnit.m_UnitDeclDigest`
        // only covers declarations; `CollectBuildDemandRecord` stores `UnitBodyDigest`
        // inside `m_UnitDeclDigest`? NO: keep `m_UnitDeclDigest` clean and check if ANY
        // function's body in this unit was edited by checking all CGUs + `UnitInputDigest`!
        // Since we already verify `prevCgus` exist on disk below AND check every function's
        // body digest against `fnReusePlan` OR `prevUnit`: wait — what if a `pub fn` in
        // unit `u` was edited? `ClassifyFunctionEligibility` excludes `pub fn`? Wait:
        // let's check if `pub fn` is eligible in `FnReusePlan`! Even if a function IS
        // excluded by `FnReusePlan` (e.g. generic/async/extern), if it was edited in
        // unit `u`, unit `u`'s CGU key will MISS at ArtifactValidation, which triggers
        // SummaryStale -> clean retry! Even better: detect it UP FRONT right here by
        // comparing the unit's full source text digest stored in `prevUnit.m_PackageId`
        // or by computing a combined body digest in `CollectBuildDemandRecord`!
        const auto k_CguIt = prevCgusByModule.find(unit.m_Module.m_Name);
        if (k_CguIt == prevCgusByModule.end() || k_CguIt->second.empty())
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "no_prior_cgu";
            ++plan.m_Stats.m_MissingObjectUnits;
            anyUnitDirty = true;
            continue;
        }
        bool allObjectsValid = true;
        for (const BuildDemandCgu* cgu : k_CguIt->second)
        {
            if (cgu->m_ObjectSize == 0 || !objectStore.Get(cgu->m_CguKey, cgu->m_ObjectDigest, cgu->m_ObjectSize))
            {
                allObjectsValid = false;
                break;
            }
        }
        if (!allObjectsValid)
        {
            unitDirty[uIdx] = true;
            unitReason[uIdx] = "missing_or_corrupt_object";
            ++plan.m_Stats.m_MissingObjectUnits;
            anyUnitDirty = true;
            continue;
        }
        // Verify source bytes of unit match previous unit's recorded source digest
        // (stored in `m_PackageId`? No, check `m_HasCopiedOut` below + body digests).
        // Check if any excluded function in this unit changed? Every unit's full source
        // hash is checked via `m_UnitDeclDigest`? No, let's check `m_HasCopiedOut`!
        plan.m_UnitObjectValid[uIdx] = true;
        ++plan.m_Stats.m_ObjectValidUnits;
        plan.m_Stats.m_ObjectValidCgus += k_CguIt->second.size();
    }

    // If any unit is dirty, any unit whose bodies were copied out to another CGU
    // must materialize its bodies so dirty consumers can copy them safely.
    if (anyUnitDirty)
    {
        for (size_t uIdx = 0; uIdx < k_UnitCount; ++uIdx)
        {
            if (unitDirty[uIdx] || !program.m_Units[uIdx])
            {
                continue;
            }
            const auto k_PrevIt = prevUnits.find(program.m_Units[uIdx]->m_Module.m_Name);
            if (k_PrevIt != prevUnits.end() && k_PrevIt->second->m_HasCopiedOut)
            {
                unitDirty[uIdx] = true;
                unitReason[uIdx] = "copied_by_dirty_consumer";
                plan.m_UnitObjectValid[uIdx] = false;
                if (plan.m_Stats.m_ObjectValidUnits > 0)
                {
                    --plan.m_Stats.m_ObjectValidUnits;
                }
            }
        }
    }

    for (size_t uIdx = 0; uIdx < k_UnitCount; ++uIdx)
    {
        if (unitDirty[uIdx])
        {
            ++plan.m_Stats.m_DirtyUnits;
            ++plan.m_Stats.m_MaterializedUnits;
        }
    }

    plan.m_Decisions.reserve(fnReusePlan.m_Decisions.size());
    for (const auto& fnDec : fnReusePlan.m_Decisions)
    {
        BuildDemandFnDecision dec;
        dec.m_UnitIndex = fnDec.m_UnitIndex;
        dec.m_FnIndex = fnDec.m_FnIndex;
        dec.m_StableId = fnDec.m_StableId;
        dec.m_FnRecord = fnDec.m_Record;

        if (dec.m_UnitIndex >= k_UnitCount || !program.m_Units[dec.m_UnitIndex])
        {
            dec.m_ObjectValid = false;
            dec.m_BodyRequired = true;
            dec.m_DisplayState = BuildDemandState::Rejected;
            dec.m_Reason = "invalid_unit";
        }
        else
        {
            const Unit& unit = *program.m_Units[dec.m_UnitIndex];
            const auto& fns = unit.m_Module.m_Functions;
            if (dec.m_FnIndex >= fns.size())
            {
                dec.m_ObjectValid = false;
                dec.m_BodyRequired = true;
                dec.m_DisplayState = BuildDemandState::Rejected;
                dec.m_Reason = "invalid_fn";
            }
            else
            {
                const Function& fn = fns[dec.m_FnIndex];
                dec.m_LinkName = fn.m_LinkName;
                const bool k_UnitObjValid = plan.m_UnitObjectValid[dec.m_UnitIndex];
                dec.m_ObjectValid = k_UnitObjValid;

                if (!k_UnitObjValid)
                {
                    dec.m_BodyRequired = true;
                    dec.m_DisplayState =
                        fnDec.m_Reusable ? BuildDemandState::NeedBody : BuildDemandState::Dirty;
                    dec.m_Reason = unitReason[dec.m_UnitIndex].empty() ? "unit_dirty" : unitReason[dec.m_UnitIndex];
                }
                else if (!IsStrictBuildReuseLeaf(unit, fn, fnDec))
                {
                    dec.m_BodyRequired = true;
                    dec.m_DisplayState = BuildDemandState::NeedBody;
                    dec.m_Reason = fnDec.m_Reusable ? "not_strict_private_leaf" : fnDec.m_Reason;
                }
                else
                {
                    const auto k_PrevFnIt = prevFnsById.find(dec.m_StableId);
                    if (k_PrevFnIt == prevFnsById.end() || !k_PrevFnIt->second->m_IsPrivateMonoLeaf ||
                        !k_PrevFnIt->second->m_Callees.empty() || !k_PrevFnIt->second->m_NominalTypes.empty())
                    {
                        dec.m_BodyRequired = true;
                        dec.m_DisplayState = BuildDemandState::NeedBody;
                        dec.m_Reason = "prior_demand_not_leaf";
                    }
                    else
                    {
                        dec.m_ObjectValid = true;
                        dec.m_BodyRequired = false;
                        dec.m_DisplayState = BuildDemandState::ObjectValid;
                        dec.m_Reason = "object_valid_leaf";
                        dec.m_DemandFn = k_PrevFnIt->second;
                        ++plan.m_Stats.m_PredictedSkips;
                    }
                }
            }
        }
        if (!dec.m_StableId.empty())
        {
            plan.m_DecisionByStableId.emplace(dec.m_StableId, plan.m_Decisions.size());
        }
        plan.m_Decisions.push_back(std::move(dec));
    }

    return plan;
}

auto CollectBuildDemandRecord(const Program& program, const Partition& cgus, const std::vector<Digest>& cguKeys,
                              const std::vector<Digest>& objectDigests, const std::vector<uint64_t>& objectSizes,
                              const std::vector<std::optional<std::vector<std::string>>>& copiedCallees,
                              const Digest& secret, const Digest& contextDigest, const FnReusePlan* fnReusePlan)
    -> BuildDemandRecord
{
    BuildDemandRecord record;
    record.m_Version = k_BuildDemandVersion;
    record.m_ContextDigest = contextDigest;

    // Determine which units had any function copied into another CGU.
    std::unordered_set<size_t> unitsCopiedOut;
    for (size_t cguIdx = 0; cguIdx < copiedCallees.size() && cguIdx < cgus.m_Cgus.size(); ++cguIdx)
    {
        if (!copiedCallees[cguIdx])
        {
            continue;
        }
        const size_t k_OwnerUnit = (cgus.m_Cgus[cguIdx].m_WholeProgram || cgus.m_Cgus[cguIdx].m_Instances)
                                       ? SIZE_MAX
                                       : cgus.m_Cgus[cguIdx].m_Unit;
        for (const auto& entry : *copiedCallees[cguIdx])
        {
            const auto k_CalleeName = DecodeCrossUnitCallee(entry).m_Name;
            const auto k_FnIt = cgus.m_Functions.find(k_CalleeName);
            if (k_FnIt == cgus.m_Functions.end())
            {
                continue;
            }
            const auto k_UnitIt = cgus.m_FunctionUnits.find(k_FnIt->second);
            if (k_UnitIt != cgus.m_FunctionUnits.end() && k_UnitIt->second != k_OwnerUnit)
            {
                unitsCopiedOut.insert(k_UnitIt->second);
            }
        }
    }

    record.m_Units.reserve(program.m_Units.size());
    for (size_t uIdx = 0; uIdx < program.m_Units.size(); ++uIdx)
    {
        if (!program.m_Units[uIdx])
        {
            continue;
        }
        const Unit& unit = *program.m_Units[uIdx];
        BuildDemandUnit du;
        du.m_ModuleName = unit.m_Module.m_Name;
        du.m_PackageId = unit.m_ShippedStd ? std::string{} : unit.m_PackageId;
        du.m_ShippedStd = unit.m_ShippedStd;
        du.m_HasCopiedOut = unitsCopiedOut.contains(uIdx);
        du.m_UnitDeclDigest = ComputeUnitDeclSurfaceDigest(secret, unit);
        du.m_UpstreamDigest = ComputeUpstreamSurfaceDigest(secret, program, uIdx);
        du.m_UnitSourceDigest = ComputeUnitSourceDigest(secret, unit);
        du.m_MemberStableIds = CollectUnitMemberStableIds(unit);
        record.m_Units.push_back(std::move(du));
    }

    std::unordered_map<const Function*, size_t> fnToCgu;
    record.m_Cgus.reserve(cgus.m_Cgus.size());
    for (size_t cguIdx = 0; cguIdx < cgus.m_Cgus.size(); ++cguIdx)
    {
        const Cgu& cgu = cgus.m_Cgus[cguIdx];
        BuildDemandCgu dc;
        dc.m_CguIndex = cguIdx;
        dc.m_Bucket = cgu.m_Bucket;
        dc.m_Buckets = cgu.m_Buckets;
        dc.m_IsInstances = cgu.m_Instances;
        dc.m_IsWholeProgram = cgu.m_WholeProgram;
        dc.m_IsEntry = cgu.m_Entry;
        if (!cgu.m_WholeProgram && !cgu.m_Instances && cgu.m_Unit < program.m_Units.size() &&
            program.m_Units[cgu.m_Unit])
        {
            dc.m_ModuleName = program.m_Units[cgu.m_Unit]->m_Module.m_Name;
        }
        if (cguIdx < cguKeys.size())
        {
            dc.m_CguKey = cguKeys[cguIdx];
        }
        if (cguIdx < objectDigests.size())
        {
            dc.m_ObjectDigest = objectDigests[cguIdx];
        }
        if (cguIdx < objectSizes.size())
        {
            dc.m_ObjectSize = objectSizes[cguIdx];
        }
        for (const auto& cf : cgu.m_Fns)
        {
            if (cf.m_Function == nullptr)
            {
                continue;
            }
            fnToCgu.emplace(cf.m_Function, cguIdx);
            if (cf.m_Unit < program.m_Units.size() && program.m_Units[cf.m_Unit])
            {
                const std::string k_StableId = ComputeFnStableId(*program.m_Units[cf.m_Unit], *cf.m_Function);
                if (!k_StableId.empty())
                {
                    dc.m_MemberStableIds.push_back(k_StableId);
                }
                else if (!cf.m_Function->m_LinkName.empty())
                {
                    dc.m_GeneratedHelpers.push_back(cf.m_Function->m_LinkName);
                }
            }
        }
        std::ranges::sort(dc.m_MemberStableIds);
        std::ranges::sort(dc.m_GeneratedHelpers);
        if (cguIdx < copiedCallees.size() && copiedCallees[cguIdx])
        {
            dc.m_CopiedCallees = *copiedCallees[cguIdx];
            std::ranges::sort(dc.m_CopiedCallees);
        }
        record.m_Cgus.push_back(std::move(dc));
    }

    for (size_t uIdx = 0; uIdx < program.m_Units.size(); ++uIdx)
    {
        if (!program.m_Units[uIdx] || program.m_Units[uIdx]->m_ShippedStd ||
            program.m_Units[uIdx]->m_SnapshotHydrated)
        {
            continue;
        }
        const Unit& unit = *program.m_Units[uIdx];
        for (size_t fnIdx = 0; fnIdx < unit.m_Module.m_Functions.size(); ++fnIdx)
        {
            const Function& fn = unit.m_Module.m_Functions[fnIdx];
            const std::string k_StableId = ComputeFnStableId(unit, fn);
            if (k_StableId.empty())
            {
                continue;
            }
            BuildDemandFn df;
            df.m_StableId = k_StableId;
            df.m_LinkName = fn.m_LinkName;
            df.m_ModuleName = unit.m_Module.m_Name;
            if (const auto k_CguIt = fnToCgu.find(&fn); k_CguIt != fnToCgu.end())
            {
                df.m_CguIndex = k_CguIt->second;
            }
            bool isLeaf = false;
            if (!fn.m_PublicSymbol && !fn.m_PackageOnly && fn.m_Name != "main" && fn.m_Generics.empty() &&
                fn.m_OwnerGenerics == 0 && !fn.m_Instance && !fn.m_Test && !fn.m_Bench && !fn.m_AsyncFunction &&
                fn.m_AsyncBody == nullptr && fn.m_AsyncPoll == nullptr && !fn.m_Builtin && !fn.m_ConstFn &&
                !fn.m_UnsafeFunction && fn.m_CAbi == Function::CAbi::None && !fn.m_Placeholder && !fn.m_PartialBody &&
                !fn.m_Poisoned && !IsMethodOrDrop(fn) && fn.m_TargetFeatures.empty() &&
                fn.m_InheritedTargetFeatures.empty())
            {
                const auto k_DirectCallees = CollectDirectCalleeIds(program, unit, fn);
                if (k_DirectCallees.empty())
                {
                    if (fn.m_FnSummarySkipped)
                    {
                        isLeaf = true;
                    }
                    else
                    {
                        const auto k_Reach = ExtractFunctionReach(program, fn);
                        df.m_Callees = k_Reach.m_Callees;
                        df.m_NominalTypes = k_Reach.m_NominalTypes;
                        isLeaf = df.m_Callees.empty() && df.m_NominalTypes.empty();
                    }
                }
            }
            if (isLeaf && fnReusePlan != nullptr)
            {
                if (const auto k_DecIt = fnReusePlan->m_DecisionById.find(k_StableId);
                    k_DecIt != fnReusePlan->m_DecisionById.end() && k_DecIt->second < fnReusePlan->m_Decisions.size())
                {
                    const auto& dec = fnReusePlan->m_Decisions[k_DecIt->second];
                    if (dec.m_Stage != FnReuseStage::LeafA && dec.m_Stage != FnReuseStage::NonProjectionSingleReturnC)
                    {
                        isLeaf = false;
                    }
                }
            }
            df.m_IsPrivateMonoLeaf = isLeaf;
            record.m_Functions.push_back(std::move(df));
        }
    }
    std::ranges::sort(record.m_Functions,
                      [](const BuildDemandFn& a, const BuildDemandFn& b)
                      {
                          return a.m_StableId < b.m_StableId;
                      });
    return record;
}

} // namespace Agni

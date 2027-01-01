#include "cache/InstanceVerdict.hpp"

#include <algorithm>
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
#include "base/LengthPrefix.hpp"
#include "cache/Files.hpp"
#include "cache/PartitionEffects.hpp"
#include "cache/RecordFields.hpp"
#include "model/BodyEffects.hpp"
#include "model/Program.hpp"
#include "partition/InstanceVerdict.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Target.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::AtomicWriteFile;
using CacheInternal::HashField;
using CacheInternal::ParseHex;
using CacheInternal::PartitionCompilerFingerprint;

namespace
{
constexpr std::string_view k_InstanceVerdictHeader = "agni-instance-verdict 1\n";
constexpr std::string_view k_InstanceVerdictMacDomain = "agni-instance-verdict-mac-1\n";
} // namespace

auto InstanceVerdictSizeBound(size_t entries) -> size_t
{
    constexpr uint64_t k_MaxU64Digits = 20;
    constexpr uint64_t k_MacLine = 4 + 64 + 1;
    constexpr uint64_t k_SlotLine = 5 + 64 + 1;
    constexpr uint64_t k_EntriesLine = 8 + k_MaxU64Digits + 1;
    constexpr uint64_t k_Overhead = k_InstanceVerdictHeader.size() + k_MacLine + k_SlotLine + k_EntriesLine;
    // "e " + "<len>:<id>" + " 0 0" + 7 * (" " + 64 hex) + " <deps>\n" + deps * ("d " + 64 hex + "\n")
    constexpr uint64_t k_EntryHeader =
        2 + (k_MaxU64Digits + 1 + k_SummaryEffectStrLimit) + 4 + (uint64_t{7} * 65) + (1 + k_MaxU64Digits + 1);
    constexpr uint64_t k_DepLine = 2 + 64 + 1;
    constexpr uint64_t k_PerEntry = k_EntryHeader + static_cast<uint64_t>(k_InstanceVerdictDepLimit) * k_DepLine;
    constexpr uint64_t k_Max = k_InstanceVerdictMaxBytes;
    if (entries >= (k_Max - k_Overhead) / k_PerEntry)
    {
        return k_InstanceVerdictMaxBytes;
    }
    return static_cast<size_t>(std::min<uint64_t>(k_Overhead + static_cast<uint64_t>(entries) * k_PerEntry, k_Max));
}

auto InstanceVerdictCacheEnabled() -> bool
{
    if (const auto k_Val = TryEnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_CACHE"); k_Val && *k_Val)
    {
        if (**k_Val == "off" || **k_Val == "0" || **k_Val == "false")
        {
            return false;
        }
    }
    return true;
}

auto InstanceVerdictCacheDirectory() -> std::optional<Fs::path>
{
    if (const auto k_Custom = TryAgniEnv("INSTANCE_VERDICT_CACHE"); k_Custom && *k_Custom && !(*k_Custom)->empty())
    {
        return Fs::path(**k_Custom);
    }
    const auto k_SecretPath = TryCacheSecretPath();
    if (!k_SecretPath || k_SecretPath->empty())
    {
        return std::nullopt;
    }
    return k_SecretPath->parent_path() / "instance-verdicts";
}

auto ComputeInstanceVerdictSlotKey(const Digest& secret, const Program& program, bool wholeProgram,
                                   bool crossUnitInline, bool recheckBorrows) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-instance-verdict-slot-1\n");
    HashField(hasher, PartitionCompilerFingerprint(program));
    HashField(hasher, wholeProgram ? "1" : "0");
    HashField(hasher, crossUnitInline ? "1" : "0");
    HashField(hasher, recheckBorrows ? "1" : "0");
    HashField(hasher, program.m_ExecutableBuild ? "1" : "0");
    HashField(hasher, program.m_LibraryBuild ? "1" : "0");
    HashField(hasher, program.m_Target ? TargetDescriptionJson(*program.m_Target) : "");
    if (!program.m_Units.empty())
    {
        HashField(hasher, program.m_Units[0]->m_Source ? program.m_Units[0]->m_Source->m_Path : "");
        HashField(hasher, program.m_Units[0]->m_PackageId);
    }
    return hasher.GetDigest();
}

auto FormatInstanceVerdictCache(const Digest& secret, const InstanceVerdictCache& cache) -> std::optional<std::string>
{
    if (cache.m_Entries.size() > k_InstanceVerdictEntryLimit)
    {
        return std::nullopt;
    }
    constexpr size_t k_HeaderPrefix = k_InstanceVerdictHeader.size() + 69;
    static_assert(k_HeaderPrefix < k_InstanceVerdictMaxBytes);
    constexpr size_t k_MaxBody = k_InstanceVerdictMaxBytes - k_HeaderPrefix;
    std::string body;
    body.reserve(std::min<size_t>(1024 + cache.m_Entries.size() * 640, k_MaxBody));
    body += "slot " + ToHex(cache.m_SlotKey) + '\n';
    body += "entries " + std::to_string(cache.m_Entries.size()) + '\n';
    for (const auto& entry : cache.m_Entries)
    {
        if (entry.m_DepKeys.size() > k_InstanceVerdictDepLimit || entry.m_InstanceId.size() > k_SummaryEffectStrLimit)
        {
            return std::nullopt;
        }
        body += "e ";
        AppendLengthPrefixed(body, entry.m_InstanceId);
        body += ' ';
        body += entry.m_Passed ? '1' : '0';
        body += ' ';
        body += entry.m_IsAsync ? '1' : '0';
        body += ' ' + ToHex(entry.m_VerdictKey);
        body += ' ' + ToHex(entry.m_TemplateDigest);
        body += ' ' + ToHex(entry.m_SubstitutionDigest);
        body += ' ' + ToHex(entry.m_LayoutDigest);
        body += ' ' + ToHex(entry.m_ImplDigest);
        body += ' ' + ToHex(entry.m_ConstDigest);
        body += ' ' + ToHex(entry.m_ReceiverResultDigest);
        body += ' ' + std::to_string(entry.m_DepKeys.size()) + '\n';
        for (const auto& dep : entry.m_DepKeys)
        {
            body += "d " + ToHex(dep) + '\n';
        }
        if (body.size() > k_MaxBody)
        {
            return std::nullopt;
        }
    }
    if (body.size() > k_MaxBody)
    {
        return std::nullopt;
    }
    Hasher macHasher(secret);
    macHasher.Update(k_InstanceVerdictMacDomain).Update(body);
    return std::string(k_InstanceVerdictHeader) + "mac " + ToHex(macHasher.GetDigest()) + '\n' + body;
}

auto ParseInstanceVerdictCache(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<InstanceVerdictCache>
{
    if (bytes.size() > maxBytes || bytes.size() > k_InstanceVerdictMaxBytes ||
        !bytes.starts_with(k_InstanceVerdictHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_InstanceVerdictHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + 64 + 1 || !bytes.starts_with(k_MacTag) || bytes[k_MacTag.size() + 64] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseHex(bytes.substr(k_MacTag.size(), 64));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + 64 + 1);
    Hasher macHasher(secret);
    macHasher.Update(k_InstanceVerdictMacDomain).Update(bytes);
    const Digest k_Computed = macHasher.GetDigest();
    if (!DigestEqual(*k_Recorded, k_Computed))
    {
        return std::nullopt;
    }

    const auto k_NextLine = [&](std::string_view& line) -> bool
    {
        if (bytes.empty())
        {
            return false;
        }
        const size_t k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return false;
        }
        line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return true;
    };
    auto takeTok = [](std::string_view& cur) -> std::optional<std::string_view>
    {
        if (cur.empty())
        {
            return std::nullopt;
        }
        const size_t k_Sp = cur.find(' ');
        if (k_Sp == std::string_view::npos)
        {
            auto out = cur;
            cur = {};
            return out;
        }
        auto out = cur.substr(0, k_Sp);
        cur.remove_prefix(k_Sp + 1);
        return out;
    };
    const auto k_TakeDigest = [&](std::string_view& cur) -> std::optional<Digest>
    {
        const auto k_Tok = takeTok(cur);
        return k_Tok ? ParseHex(*k_Tok) : std::nullopt;
    };
    const auto k_ParseU64 = [](std::string_view sv, size_t maxVal) -> std::optional<size_t>
    {
        if (sv.empty())
        {
            return std::nullopt;
        }
        size_t v = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        if (k_Ec != std::errc{} || k_Ptr != sv.data() + sv.size() || v > maxVal)
        {
            return std::nullopt;
        }
        return v;
    };

    InstanceVerdictCache cache;
    std::string_view line;
    if (!k_NextLine(line) || !line.starts_with("slot "))
    {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto k_Slot = ParseHex(line);
    if (!k_Slot)
    {
        return std::nullopt;
    }
    cache.m_SlotKey = *k_Slot;

    if (!k_NextLine(line) || !line.starts_with("entries "))
    {
        return std::nullopt;
    }
    line.remove_prefix(8);
    const auto k_Count = k_ParseU64(line, k_InstanceVerdictEntryLimit);
    if (!k_Count)
    {
        return std::nullopt;
    }
    cache.m_Entries.reserve(*k_Count);

    for (size_t i = 0; i < *k_Count; ++i)
    {
        if (!k_NextLine(line) || !line.starts_with("e "))
        {
            return std::nullopt;
        }
        line.remove_prefix(2);
        const auto k_IdSv = TakeLengthPrefixed(line, k_SummaryEffectStrLimit);
        if (!k_IdSv || line.empty() || line.front() != ' ')
        {
            return std::nullopt;
        }
        line.remove_prefix(1);
        const auto k_PassedTok = takeTok(line);
        const auto k_AsyncTok = takeTok(line);
        if (!k_PassedTok || !k_AsyncTok || (*k_PassedTok != "0" && *k_PassedTok != "1") ||
            (*k_AsyncTok != "0" && *k_AsyncTok != "1"))
        {
            return std::nullopt;
        }
        const auto k_Vk = k_TakeDigest(line);
        const auto k_Td = k_TakeDigest(line);
        const auto k_Sd = k_TakeDigest(line);
        const auto k_Ld = k_TakeDigest(line);
        const auto k_Id = k_TakeDigest(line);
        const auto k_Cd = k_TakeDigest(line);
        const auto k_Rd = k_TakeDigest(line);
        const auto k_DepTok = takeTok(line);
        if (!k_Vk || !k_Td || !k_Sd || !k_Ld || !k_Id || !k_Cd || !k_Rd || !k_DepTok || !line.empty())
        {
            return std::nullopt;
        }
        const auto k_DepCount = k_ParseU64(*k_DepTok, k_InstanceVerdictDepLimit);
        if (!k_DepCount)
        {
            return std::nullopt;
        }
        InstanceVerdictEntry entry;
        entry.m_InstanceId = std::string(*k_IdSv);
        entry.m_Passed = (*k_PassedTok == "1");
        entry.m_IsAsync = (*k_AsyncTok == "1");
        entry.m_VerdictKey = *k_Vk;
        entry.m_TemplateDigest = *k_Td;
        entry.m_SubstitutionDigest = *k_Sd;
        entry.m_LayoutDigest = *k_Ld;
        entry.m_ImplDigest = *k_Id;
        entry.m_ConstDigest = *k_Cd;
        entry.m_ReceiverResultDigest = *k_Rd;
        entry.m_DepKeys.reserve(*k_DepCount);
        for (size_t d = 0; d < *k_DepCount; ++d)
        {
            if (!k_NextLine(line) || !line.starts_with("d "))
            {
                return std::nullopt;
            }
            line.remove_prefix(2);
            const auto k_DepD = ParseHex(line);
            if (!k_DepD)
            {
                return std::nullopt;
            }
            entry.m_DepKeys.push_back(*k_DepD);
        }
        cache.m_Entries.push_back(std::move(entry));
    }

    if (!bytes.empty())
    {
        return std::nullopt;
    }
    return cache;
}

auto ReadInstanceVerdictCache(const Digest& secret, const Fs::path& file, size_t maxBytes)
    -> std::optional<InstanceVerdictCache>
{
    maxBytes = std::min(maxBytes, k_InstanceVerdictMaxBytes);
    if (file.empty())
    {
        return std::nullopt;
    }
    const Fs::path k_Parent = file.parent_path();
    if (!k_Parent.empty())
    {
        if (!TryRequireNoLinks(k_Parent, file.filename(), "instance verdict file"))
        {
            return std::nullopt;
        }
    }
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseInstanceVerdictCache(secret, k_Read.m_Text, maxBytes);
}

auto WriteInstanceVerdictCache(const Digest& secret, const Fs::path& dir, const InstanceVerdictCache& cache) -> bool
{
    const auto k_Formatted = FormatInstanceVerdictCache(secret, cache);
    if (!k_Formatted)
    {
        return false;
    }
    return AtomicWriteFile(dir, ToHex(cache.m_SlotKey) + ".iver", "instance verdict", *k_Formatted);
}

} // namespace Agni

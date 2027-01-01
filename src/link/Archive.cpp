#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/Products.hpp"
#include "link/CoffBytes.hpp"
#include "link/ParseDecimal.hpp"
#include "link/StdBundle.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
enum class CoffSectionKind : std::uint8_t
{
    Undefined,
    Section,
    Absolute,
    Debug,
    Reserved,
};

struct DecodedCoffSection
{
    CoffSectionKind m_Kind = CoffSectionKind::Reserved;
    std::uint16_t m_Index = 0; // 1-based when m_Kind == CoffSectionKind::Section
};

// Matches CoffInspection.cpp: PE/COFF real 1-based sections span 0x0001..0xFEFF;
// 0x0000, 0xFFFE, 0xFFFF, and 0xFF00..0xFFFD are sentinels.
auto DecodeCoffSectionNumber(std::uint16_t raw) -> DecodedCoffSection
{
    if (raw == 0U)
    {
        return {CoffSectionKind::Undefined, 0U};
    }
    if (raw <= 0xFEFFU)
    {
        return {CoffSectionKind::Section, raw};
    }
    if (raw == 0xFFFFU)
    {
        return {CoffSectionKind::Absolute, 0U};
    }
    if (raw == 0xFFFEU)
    {
        return {CoffSectionKind::Debug, 0U};
    }
    return {CoffSectionKind::Reserved, 0U};
}

void AppendBe32(std::string& out, std::uint32_t v)
{
    out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(v & 0xFFU));
}

void AppendArHeader(std::string& out, std::string_view name, std::size_t size)
{
    char header[60];
    std::memset(header, ' ', sizeof(header));
    const std::size_t k_NameLen = std::min<std::size_t>(name.size(), 16);
    std::memcpy(header, name.data(), k_NameLen);
    header[16] = '0'; // mtime
    header[28] = '0'; // uid
    header[34] = '0'; // gid
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar mode field
    std::memcpy(header + 40, "100644", 6);
    const std::string k_Sz = std::to_string(size);
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar size field
    std::memcpy(header + 48, k_Sz.data(), std::min<std::size_t>(k_Sz.size(), 10));
    header[58] = '`';
    header[59] = '\n';
    out.append(header, sizeof(header));
}

// Extracts defined external symbol names from a regular COFF object file.
// Returns false if the object is BigObj, malformed, or contains `.CRT$` /
// `.drectve` sections (caller falls back cleanly to linking loose object
// files).
auto ExtractCoffDefinedExternals(std::string_view bytes, std::vector<std::string_view>& out) -> bool
{
    if (bytes.size() < 20)
    {
        return false;
    }
    const char* raw = bytes.data();
    const std::uint16_t k_Machine = LinkInternal::ReadLe16(raw + 0);
    const std::uint16_t k_NumSections = LinkInternal::ReadLe16(raw + 2);
    const std::uint32_t k_SymOffset = LinkInternal::ReadLe32(raw + 8);
    const std::uint32_t k_NumSymbols = LinkInternal::ReadLe32(raw + 12);
    const std::uint16_t k_OptHeaderSize = LinkInternal::ReadLe16(raw + 16);
    if (k_Machine == 0 && k_NumSections == 0xFFFFU)
    {
        return false; // BigObj COFF: fall back to loose objects
    }
    const std::size_t k_SecTable = 20U + static_cast<std::size_t>(k_OptHeaderSize);
    const std::size_t k_SecBytes = static_cast<std::size_t>(k_NumSections) * 40U;
    if (k_SecTable > bytes.size() || k_SecBytes > bytes.size() - k_SecTable)
    {
        return false;
    }
    bool hasStrTable = false;
    std::size_t strOffset = 0;
    std::uint32_t strSize = 0;
    if (k_SymOffset != 0 && k_NumSymbols != 0)
    {
        const std::uint64_t k_SymTableBytes = static_cast<std::uint64_t>(k_NumSymbols) * 18U;
        if (k_SymOffset > bytes.size() || k_SymTableBytes > bytes.size() - k_SymOffset)
        {
            return false;
        }
        strOffset = static_cast<std::size_t>(k_SymOffset) + static_cast<std::size_t>(k_SymTableBytes);
        if (strOffset + 4U > bytes.size())
        {
            return false;
        }
        strSize = LinkInternal::ReadLe32(raw + strOffset);
        if (strSize < 4U || strSize > bytes.size() - strOffset)
        {
            return false;
        }
        hasStrTable = true;
    }
    const auto k_LookupStr = [&](std::uint64_t offset) -> std::optional<std::string_view>
    {
        if (!hasStrTable || offset < 4U || offset >= strSize)
        {
            return std::nullopt;
        }
        const std::size_t k_Start = strOffset + static_cast<std::size_t>(offset);
        const std::size_t k_StrEnd = strOffset + static_cast<std::size_t>(strSize);
        const std::size_t k_Nul = bytes.find('\0', k_Start);
        if (k_Nul == std::string_view::npos || k_Nul >= k_StrEnd)
        {
            return std::nullopt;
        }
        return bytes.substr(k_Start, k_Nul - k_Start);
    };
    for (std::uint16_t s = 0; s < k_NumSections; ++s)
    {
        const std::string_view k_RawName(bytes.data() + k_SecTable + static_cast<std::size_t>(s) * 40U, 8);
        const std::size_t k_Nul = k_RawName.find('\0');
        std::string_view secName = k_Nul == std::string_view::npos ? k_RawName : k_RawName.substr(0, k_Nul);
        if (secName.starts_with('/'))
        {
            // COFF long section name (`/<decimal-offset>` into the string table).
            const auto k_Off = LinkInternal::ParseBundleU64(secName.substr(1), strSize);
            if (!k_Off)
            {
                return false;
            }
            const auto k_Resolved = k_LookupStr(*k_Off);
            if (!k_Resolved)
            {
                return false;
            }
            secName = *k_Resolved;
        }
        if (secName.starts_with(".CRT$") || secName.starts_with(".drectve"))
        {
            return false; // Never risk dropping static constructors or linker
                          // directives.
        }
    }
    if (k_SymOffset == 0 || k_NumSymbols == 0)
    {
        return true;
    }
    for (std::uint32_t i = 0; i < k_NumSymbols;)
    {
        const std::size_t k_Off = static_cast<std::size_t>(k_SymOffset) + static_cast<std::size_t>(i) * 18U;
        const std::uint32_t k_NZeros = LinkInternal::ReadLe32(raw + k_Off);
        const std::uint32_t k_NStrOff = LinkInternal::ReadLe32(raw + k_Off + 4);
        const std::uint32_t k_Value = LinkInternal::ReadLe32(raw + k_Off + 8);
        const DecodedCoffSection k_Sec = DecodeCoffSectionNumber(LinkInternal::ReadLe16(raw + k_Off + 12));
        const auto k_Sclass = static_cast<std::uint8_t>(raw[k_Off + 16]);
        const auto k_Naux = static_cast<std::uint8_t>(raw[k_Off + 17]);
        if (k_Sclass == 105U)
        {
            return false; // IMAGE_SYM_CLASS_WEAK_EXTERNAL: fall back cleanly to
                          // loose objects.
        }
        // IMAGE_SYM_CLASS_EXTERNAL == 2; defined if real section (0x0001..0xFEFF),
        // absolute (0xFFFF), or common (0x0000 with value > 0).
        if (k_Sclass == 2U)
        {
            bool isDefined = false;
            switch (k_Sec.m_Kind)
            {
            case CoffSectionKind::Undefined:
                isDefined = k_Value > 0;
                break;
            case CoffSectionKind::Section:
                if (static_cast<std::size_t>(k_Sec.m_Index) > k_NumSections)
                {
                    return false;
                }
                isDefined = true;
                break;
            case CoffSectionKind::Absolute:
                isDefined = true;
                break;
            case CoffSectionKind::Debug:
            case CoffSectionKind::Reserved:
                isDefined = false;
                break;
            }
            if (isDefined)
            {
                if (k_NZeros == 0)
                {
                    const auto k_Resolved = k_LookupStr(k_NStrOff);
                    if (!k_Resolved)
                    {
                        return false;
                    }
                    if (!k_Resolved->empty())
                    {
                        out.push_back(*k_Resolved);
                    }
                }
                else
                {
                    const std::string_view k_ShortName(bytes.data() + k_Off, 8);
                    const std::size_t k_Nul = k_ShortName.find('\0');
                    const std::string_view k_Trimmed =
                        k_Nul == std::string_view::npos ? k_ShortName : k_ShortName.substr(0, k_Nul);
                    if (!k_Trimmed.empty())
                    {
                        out.push_back(k_Trimmed);
                    }
                }
            }
        }
        const std::uint32_t k_Step = 1U + static_cast<std::uint32_t>(k_Naux);
        if (k_Step > k_NumSymbols - i)
        {
            return false;
        }
        i += k_Step;
    }
    return true;
}
} // namespace
auto WriteStdBundleArchive(const Digest& secret, const std::vector<StdBundleMember>& members, const Fs::path& output,
                           bool coffIndexed) -> std::optional<FileDigest>
{
    if (members.empty())
    {
        return std::nullopt;
    }
    std::vector<std::string> blobs;
    blobs.reserve(members.size());
    std::uint64_t totalPayload = 0;
    for (const auto& m : members)
    {
        if (!QueryFileStat(m.m_Path))
        {
            return std::nullopt;
        }
        const std::uint64_t k_Remaining = totalPayload < k_StdBundleMaxBytes ? (k_StdBundleMaxBytes - totalPayload) : 0;
        auto read = ReadBounded(m.m_Path, static_cast<std::size_t>(k_Remaining));
        if (read.m_Status != BoundedRead::Status::Ok)
        {
            return std::nullopt;
        }
        if (!DigestEqual(ProductDigest(secret, read.m_Text), m.m_ProductDigest))
        {
            return std::nullopt;
        }
        totalPayload += read.m_Text.size();
        blobs.push_back(std::move(read.m_Text));
    }

    std::vector<std::pair<std::size_t, std::string_view>> symEntries;
    std::size_t namesBytes = 0;
    if (coffIndexed)
    {
        std::vector<std::string_view> memberSyms;
        for (std::size_t idx = 0; idx < blobs.size(); ++idx)
        {
            memberSyms.clear();
            if (!ExtractCoffDefinedExternals(blobs[idx], memberSyms))
            {
                return std::nullopt;
            }
            for (const std::string_view k_Sym : memberSyms)
            {
                symEntries.emplace_back(idx, k_Sym);
                namesBytes += k_Sym.size() + 1U;
            }
        }
    }

    std::uint64_t symBodyLen = 0;
    std::uint64_t symPaddedLen = 0;
    std::uint64_t firstMemberOffset = 8U;
    if (coffIndexed)
    {
        symBodyLen = 4U + 4U * static_cast<std::uint64_t>(symEntries.size()) + static_cast<std::uint64_t>(namesBytes);
        symPaddedLen = symBodyLen + (symBodyLen & 1U);
        firstMemberOffset = 8U + 60U + symPaddedLen;
    }

    std::vector<std::uint32_t> memberOffsets;
    memberOffsets.reserve(blobs.size());
    std::uint64_t cursor = firstMemberOffset;
    for (const auto& blob : blobs)
    {
        if (cursor > std::numeric_limits<std::uint32_t>::max())
        {
            return std::nullopt;
        }
        memberOffsets.push_back(static_cast<std::uint32_t>(cursor));
        cursor += 60U + static_cast<std::uint64_t>(blob.size()) + (static_cast<std::uint64_t>(blob.size()) & 1U);
    }
    if (cursor > k_StdBundleMaxBytes)
    {
        return std::nullopt;
    }

    std::string archive;
    archive.reserve(static_cast<std::size_t>(cursor));
    archive.append("!<arch>\n", 8);
    if (coffIndexed)
    {
        AppendArHeader(archive, "/", static_cast<std::size_t>(symBodyLen));
        AppendBe32(archive, static_cast<std::uint32_t>(symEntries.size()));
        for (const auto& [k_MIdx, k_Sym] : symEntries)
        {
            (void)k_Sym;
            AppendBe32(archive, memberOffsets[k_MIdx]);
        }
        for (const auto& [k_MIdx, k_Sym] : symEntries)
        {
            (void)k_MIdx;
            archive.append(k_Sym.data(), k_Sym.size());
            archive.push_back('\0');
        }
        if ((symBodyLen & 1U) != 0U)
        {
            archive.push_back('\n');
        }
    }
    for (std::size_t idx = 0; idx < blobs.size(); ++idx)
    {
        const std::string k_Name = "m" + std::to_string(idx) + ".o/";
        AppendArHeader(archive, k_Name, blobs[idx].size());
        archive.append(blobs[idx]);
        if ((blobs[idx].size() & 1U) != 0U)
        {
            archive.push_back('\n');
        }
    }

    const Digest k_Prod = ProductDigest(secret, archive);
    std::ofstream out(output, std::ios::binary);
    if (!out)
    {
        return std::nullopt;
    }
    out.write(archive.data(), static_cast<std::streamsize>(archive.size()));
    if (!out.flush())
    {
        return std::nullopt;
    }
    return FileDigest{k_Prod, archive.size()};
}

} // namespace Agni

#include "link/CoffInspection.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "link/CoffBytes.hpp"
#include "link/ParseDecimal.hpp"
#include "link/SortUnique.hpp"

namespace Agni
{

auto InspectCoffObject(std::string_view bytes, CoffSymbolSummary& out) -> bool
{
    out = {};
    if (bytes.size() < 20)
    {
        return false;
    }
    const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::uint16_t k_Machine = LinkInternal::ReadLe16(raw + 0);
    const std::uint16_t k_NumSections = LinkInternal::ReadLe16(raw + 2);
    const std::uint32_t k_SymOffset = LinkInternal::ReadLe32(raw + 8);
    const std::uint32_t k_NumSymbols = LinkInternal::ReadLe32(raw + 12);
    const std::uint16_t k_OptHeaderSize = LinkInternal::ReadLe16(raw + 16);
    // Validate known COFF target machines (also rejects BigObj/import header
    // where machine == 0).
    if (k_Machine != 0x8664U /*AMD64*/ && k_Machine != 0xAA64U /*ARM64*/ && k_Machine != 0x014CU /*I386*/)
    {
        return false;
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
    auto lookupStr = [&](std::uint64_t offset) -> std::optional<std::string_view>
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
    std::vector<bool> secIsCode(k_NumSections, false);
    for (std::uint16_t s = 0; s < k_NumSections; ++s)
    {
        const std::size_t k_Sh = k_SecTable + static_cast<std::size_t>(s) * 40U;
        const std::string_view k_RawName(bytes.data() + k_Sh, 8);
        const std::size_t k_Nul = k_RawName.find('\0');
        std::string_view secName = k_Nul == std::string_view::npos ? k_RawName : k_RawName.substr(0, k_Nul);
        if (secName.starts_with('/'))
        {
            const auto k_Off = LinkInternal::ParseBundleU64(secName.substr(1), strSize);
            if (!k_Off)
            {
                return false;
            }
            const auto k_Resolved = lookupStr(*k_Off);
            if (!k_Resolved)
            {
                return false;
            }
            secName = *k_Resolved;
        }
        if (secName.starts_with(".CRT$"))
        {
            out.m_HasCrtSection = true;
        }
        else if (secName.starts_with(".drectve"))
        {
            out.m_HasDrectve = true;
        }
        const std::uint32_t k_Chars = LinkInternal::ReadLe32(raw + k_Sh + 36U);
        // IMAGE_SCN_CNT_CODE (0x20) | IMAGE_SCN_MEM_EXECUTE (0x20000000)
        secIsCode[s] = (k_Chars & 0x20000020U) != 0U;
    }
    if (k_SymOffset == 0 || k_NumSymbols == 0)
    {
        return true;
    }
    const auto k_ResolveSym = [&](std::size_t off) -> std::optional<std::string_view>
    {
        const std::uint32_t k_NZeros = LinkInternal::ReadLe32(raw + off);
        const std::uint32_t k_NStrOff = LinkInternal::ReadLe32(raw + off + 4U);
        if (k_NZeros == 0)
        {
            return lookupStr(k_NStrOff);
        }
        const std::string_view k_ShortName(bytes.data() + off, 8);
        const std::size_t k_Nul = k_ShortName.find('\0');
        return k_Nul == std::string_view::npos ? k_ShortName : k_ShortName.substr(0, k_Nul);
    };
    for (std::uint32_t i = 0; i < k_NumSymbols;)
    {
        const std::size_t k_Off = static_cast<std::size_t>(k_SymOffset) + static_cast<std::size_t>(i) * 18U;
        const std::uint32_t k_Value = LinkInternal::ReadLe32(raw + k_Off + 8U);
        const auto k_SecNum = static_cast<std::int16_t>(LinkInternal::ReadLe16(raw + k_Off + 12U));
        const std::uint8_t k_Sclass = raw[k_Off + 16U];
        const std::uint8_t k_Naux = raw[k_Off + 17U];
        if (k_Sclass == 105U)
        {
            out.m_HasWeakExternal = true;
            const auto k_Name = k_ResolveSym(k_Off);
            if (!k_Name)
            {
                return false;
            }
            if (!k_Name->empty())
            {
                out.m_Undefined.emplace_back(*k_Name);
            }
        }
        else if (k_Sclass == 2U)
        {
            const auto k_Name = k_ResolveSym(k_Off);
            if (!k_Name)
            {
                return false;
            }
            if (!k_Name->empty())
            {
                if (k_SecNum == 0 && k_Value == 0)
                {
                    out.m_Undefined.emplace_back(*k_Name);
                }
                else if (k_SecNum > 0)
                {
                    if (static_cast<std::size_t>(k_SecNum) > k_NumSections)
                    {
                        return false;
                    }
                    if (secIsCode[static_cast<std::size_t>(k_SecNum - 1)])
                    {
                        out.m_DefinedCode.emplace_back(*k_Name);
                    }
                    else
                    {
                        out.m_DefinedData.emplace_back(*k_Name);
                    }
                }
                else if (k_SecNum == -1 || (k_SecNum == 0 && k_Value > 0))
                {
                    out.m_DefinedData.emplace_back(*k_Name);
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
    LinkInternal::SortUniqueStrings(out.m_DefinedCode);
    LinkInternal::SortUniqueStrings(out.m_DefinedData);
    LinkInternal::SortUniqueStrings(out.m_Undefined);
    if (!out.m_DefinedData.empty() && !out.m_DefinedCode.empty())
    {
        std::unordered_set<std::string_view> dataSet(out.m_DefinedData.begin(), out.m_DefinedData.end());
        out.m_DefinedCode.erase(std::remove_if(out.m_DefinedCode.begin(), out.m_DefinedCode.end(),
                                               [&](const std::string& s)
                                               {
                                                   return dataSet.contains(s);
                                               }),
                                out.m_DefinedCode.end());
    }
    return true;
}

auto InspectCoffArchive(std::string_view bytes, CoffSymbolSummary& out) -> bool
{
    out = {};
    if (bytes.size() < 8U || !bytes.starts_with("!<arch>\n"))
    {
        return false;
    }
    std::unordered_set<std::string> codeSet;
    std::unordered_set<std::string> dataSet;
    std::unordered_set<std::string> undefSet;
    std::size_t memberCount = 0;
    std::size_t pos = 8U;
    while (pos < bytes.size())
    {
        if (bytes.size() - pos < 60U)
        {
            return false;
        }
        const std::string_view k_Hdr = bytes.substr(pos, 60U);
        if (k_Hdr[58] != '`' || k_Hdr[59] != '\n')
        {
            return false;
        }
        std::string_view name = k_Hdr.substr(0, 16);
        while (!name.empty() && name.back() == ' ')
        {
            name.remove_suffix(1);
        }
        std::string_view szText = k_Hdr.substr(48, 10);
        while (!szText.empty() && szText.back() == ' ')
        {
            szText.remove_suffix(1);
        }
        while (!szText.empty() && szText.front() == ' ')
        {
            szText.remove_prefix(1);
        }
        if (szText.empty())
        {
            return false;
        }
        std::uint64_t sz = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(szText.data(), szText.data() + szText.size(), sz);
        if (k_Ec != std::errc{} || k_Ptr != szText.data() + szText.size())
        {
            return false;
        }
        pos += 60U;
        if (sz > bytes.size() - pos)
        {
            return false;
        }
        const std::string_view k_Body = bytes.substr(pos, static_cast<std::size_t>(sz));
        pos += static_cast<std::size_t>(sz);
        if ((sz & 1U) != 0U && pos < bytes.size())
        {
            ++pos;
        }
        if (name == "/" || name == "//" || name == "/<ECSYMBOLS>/" || name == "/SYM64/")
        {
            continue;
        }
        if (name.starts_with("#1/"))
        {
            return false; // BSD extended member name: reject cleanly
        }
        CoffSymbolSummary member;
        if (!InspectCoffObject(k_Body, member))
        {
            return false;
        }
        ++memberCount;
        out.m_HasCrtSection = out.m_HasCrtSection || member.m_HasCrtSection;
        out.m_HasDrectve = out.m_HasDrectve || member.m_HasDrectve;
        out.m_HasWeakExternal = out.m_HasWeakExternal || member.m_HasWeakExternal;
        for (auto& s : member.m_DefinedCode)
        {
            codeSet.insert(std::move(s));
        }
        for (auto& s : member.m_DefinedData)
        {
            dataSet.insert(std::move(s));
        }
        for (auto& s : member.m_Undefined)
        {
            undefSet.insert(std::move(s));
        }
    }
    if (memberCount == 0)
    {
        return false;
    }
    for (const auto& s : dataSet)
    {
        codeSet.erase(s);
    }
    for (const auto& s : codeSet)
    {
        undefSet.erase(s);
    }
    for (const auto& s : dataSet)
    {
        undefSet.erase(s);
    }
    out.m_DefinedCode.assign(codeSet.begin(), codeSet.end());
    out.m_DefinedData.assign(dataSet.begin(), dataSet.end());
    out.m_Undefined.assign(undefSet.begin(), undefSet.end());
    LinkInternal::SortUniqueStrings(out.m_DefinedCode);
    LinkInternal::SortUniqueStrings(out.m_DefinedData);
    LinkInternal::SortUniqueStrings(out.m_Undefined);
    return true;
}

} // namespace Agni

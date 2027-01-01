// The panic runtime objects embedded in agni (src/RuntimeEmbed.cpp): present for every
// native target profile, absent for the analysis-only ones, well-formed host objects that
// define the runtime entry points, built per optimization level x resource tracing x sanitizer,
// and resolved through the target-keyed provider contract (embedded OR verified external SDK).
#include "RuntimeEmbed.hpp"

#include "Target.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
namespace Fs = std::filesystem;

void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        std::fprintf(stderr, "runtime embed test failed: %s\n", message.c_str());
        std::fflush(stderr);
        std::_Exit(1);
    }
}
auto Byte(std::string_view bytes, size_t at) -> unsigned
{
    return static_cast<unsigned char>(bytes[at]);
}
auto ReadLe16(std::string_view bytes, size_t at) -> uint16_t
{
    return static_cast<uint16_t>(Byte(bytes, at) | (Byte(bytes, at + 1) << 8U));
}
auto ReadLe32(std::string_view bytes, size_t at) -> uint32_t
{
    return static_cast<uint32_t>(Byte(bytes, at) | (Byte(bytes, at + 1) << 8U) | (Byte(bytes, at + 2) << 16U) |
                                 (Byte(bytes, at + 3) << 24U));
}
auto ReadLe64(std::string_view bytes, size_t at) -> uint64_t
{
    return static_cast<uint64_t>(ReadLe32(bytes, at)) | (static_cast<uint64_t>(ReadLe32(bytes, at + 4)) << 32U);
}
void AppendLe16(std::string& out, uint16_t value)
{
    const unsigned k_Val = static_cast<unsigned>(value);
    out.push_back(static_cast<char>(k_Val & 0xFFU));
    out.push_back(static_cast<char>((k_Val >> 8U) & 0xFFU));
}
void AppendLe32(std::string& out, uint32_t value)
{
    for (unsigned shift = 0; shift < 32U; shift += 8U)
    {
        out.push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
}
void AppendLe64(std::string& out, uint64_t value)
{
    for (unsigned shift = 0; shift < 64U; shift += 8U)
    {
        out.push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
}
struct ObjectSymbols
{
    std::vector<std::string> m_DefinedCode;
    std::vector<std::string> m_DefinedData;
    std::vector<std::string> m_Undefined;
};
auto ContainsSymbol(const std::vector<std::string>& symbols, std::string_view target) -> bool
{
    return std::find(symbols.begin(), symbols.end(), target) != symbols.end();
}
// Parses a regular COFF object file's symbol table (matches src/link/CoffInspection.cpp rules)
// so tests check real external symbol definitions instead of raw byte substrings.
auto ParseCoffObjectSymbols(std::string_view bytes, uint16_t expectedMachine, ObjectSymbols& out) -> bool
{
    out = {};
    if (bytes.size() < 20U)
    {
        return false;
    }
    const uint16_t k_Machine = ReadLe16(bytes, 0);
    const uint16_t k_NumSections = ReadLe16(bytes, 2);
    const uint32_t k_SymOffset = ReadLe32(bytes, 8);
    const uint32_t k_NumSymbols = ReadLe32(bytes, 12);
    const uint16_t k_OptHeaderSize = ReadLe16(bytes, 16);
    if (k_Machine != expectedMachine)
    {
        return false;
    }
    const size_t k_SecTable = 20U + static_cast<size_t>(k_OptHeaderSize);
    const size_t k_SecBytes = static_cast<size_t>(k_NumSections) * 40U;
    if (k_SecTable > bytes.size() || k_SecBytes > bytes.size() - k_SecTable)
    {
        return false;
    }
    std::vector<bool> secIsCode(k_NumSections, false);
    for (uint16_t s = 0; s < k_NumSections; ++s)
    {
        const size_t k_Sh = k_SecTable + static_cast<size_t>(s) * 40U;
        const uint32_t k_Chars = ReadLe32(bytes, k_Sh + 36U);
        // IMAGE_SCN_CNT_CODE (0x20) | IMAGE_SCN_MEM_EXECUTE (0x20000000)
        secIsCode[s] = (k_Chars & 0x20000020U) != 0U;
    }
    if (k_SymOffset == 0 || k_NumSymbols == 0)
    {
        return true;
    }
    const uint64_t k_SymTableBytes = static_cast<uint64_t>(k_NumSymbols) * 18U;
    if (k_SymOffset > bytes.size() || k_SymTableBytes > bytes.size() - k_SymOffset)
    {
        return false;
    }
    const size_t k_StrOffset = static_cast<size_t>(k_SymOffset) + static_cast<size_t>(k_SymTableBytes);
    if (k_StrOffset + 4U > bytes.size())
    {
        return false;
    }
    const uint32_t k_StrSize = ReadLe32(bytes, k_StrOffset);
    if (k_StrSize < 4U || k_StrSize > bytes.size() - k_StrOffset)
    {
        return false;
    }
    const auto k_LookupStr = [&](uint32_t offset) -> std::optional<std::string_view>
    {
        if (offset < 4U || offset >= k_StrSize)
        {
            return std::nullopt;
        }
        const size_t k_Start = k_StrOffset + static_cast<size_t>(offset);
        const size_t k_End = k_StrOffset + static_cast<size_t>(k_StrSize);
        const size_t k_Nul = bytes.find('\0', k_Start);
        if (k_Nul == std::string_view::npos || k_Nul >= k_End)
        {
            return std::nullopt;
        }
        return bytes.substr(k_Start, k_Nul - k_Start);
    };
    const auto k_ResolveName = [&](size_t symOff) -> std::optional<std::string_view>
    {
        if (ReadLe32(bytes, symOff) == 0)
        {
            return k_LookupStr(ReadLe32(bytes, symOff + 4U));
        }
        const std::string_view k_ShortName = bytes.substr(symOff, 8U);
        const size_t k_Nul = k_ShortName.find('\0');
        return k_Nul == std::string_view::npos ? k_ShortName : k_ShortName.substr(0, k_Nul);
    };
    for (uint32_t i = 0; i < k_NumSymbols;)
    {
        const size_t k_Off = static_cast<size_t>(k_SymOffset) + static_cast<size_t>(i) * 18U;
        const uint32_t k_Value = ReadLe32(bytes, k_Off + 8U);
        const auto k_SecNum = static_cast<int16_t>(ReadLe16(bytes, k_Off + 12U));
        const uint8_t k_Sclass = static_cast<uint8_t>(bytes[k_Off + 16U]);
        const uint8_t k_Naux = static_cast<uint8_t>(bytes[k_Off + 17U]);
        if (k_Sclass == 2U) // IMAGE_SYM_CLASS_EXTERNAL
        {
            const auto k_Name = k_ResolveName(k_Off);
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
                    if (static_cast<size_t>(k_SecNum) > k_NumSections)
                    {
                        return false;
                    }
                    if (secIsCode[static_cast<size_t>(k_SecNum - 1)])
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
        const uint32_t k_Step = 1U + static_cast<uint32_t>(k_Naux);
        if (k_Step > k_NumSymbols - i)
        {
            return false;
        }
        i += k_Step;
    }
    return true;
}
// Parses a little-endian ELF64 ET_REL object's SHT_SYMTAB section into code/data definitions
// and undefined external references.
auto ParseElf64ObjectSymbols(std::string_view bytes, uint16_t expectedMachine, ObjectSymbols& out) -> bool
{
    out = {};
    if (bytes.size() < 64U ||
        !bytes.starts_with("\x7f"
                           "ELF") ||
        Byte(bytes, 4) != 2U || Byte(bytes, 5) != 1U)
    {
        return false;
    }
    if (ReadLe16(bytes, 16) != 1U /*ET_REL*/ || ReadLe16(bytes, 18) != expectedMachine)
    {
        return false;
    }
    const uint64_t k_ShOff = ReadLe64(bytes, 40);
    const uint16_t k_ShEntSize = ReadLe16(bytes, 58);
    const uint16_t k_ShNum = ReadLe16(bytes, 60);
    if (k_ShNum == 0 || k_ShEntSize < 64U)
    {
        return false;
    }
    const uint64_t k_ShTableBytes = static_cast<uint64_t>(k_ShNum) * static_cast<uint64_t>(k_ShEntSize);
    if (k_ShOff > bytes.size() || k_ShTableBytes > bytes.size() - k_ShOff)
    {
        return false;
    }
    const auto k_SecHeader = [&](uint16_t idx) -> size_t
    {
        return static_cast<size_t>(k_ShOff + static_cast<uint64_t>(idx) * static_cast<uint64_t>(k_ShEntSize));
    };
    bool foundSymtab = false;
    for (uint16_t s = 0; s < k_ShNum; ++s)
    {
        const size_t k_Sh = k_SecHeader(s);
        const uint32_t k_ShType = ReadLe32(bytes, k_Sh + 4U);
        if (k_ShType != 2U /*SHT_SYMTAB*/)
        {
            continue;
        }
        foundSymtab = true;
        const uint64_t k_SymOff = ReadLe64(bytes, k_Sh + 24U);
        const uint64_t k_SymSize = ReadLe64(bytes, k_Sh + 32U);
        const uint32_t k_StrIdx = ReadLe32(bytes, k_Sh + 40U);
        const uint64_t k_SymEntSize = ReadLe64(bytes, k_Sh + 56U);
        if (k_SymEntSize < 24U || k_SymOff > bytes.size() || k_SymSize > bytes.size() - k_SymOff ||
            k_SymSize % k_SymEntSize != 0 || k_StrIdx >= k_ShNum)
        {
            return false;
        }
        const size_t k_StrSh = k_SecHeader(static_cast<uint16_t>(k_StrIdx));
        if (ReadLe32(bytes, k_StrSh + 4U) != 3U /*SHT_STRTAB*/)
        {
            return false;
        }
        const uint64_t k_StrOff = ReadLe64(bytes, k_StrSh + 24U);
        const uint64_t k_StrSize = ReadLe64(bytes, k_StrSh + 32U);
        if (k_StrOff > bytes.size() || k_StrSize > bytes.size() - k_StrOff)
        {
            return false;
        }
        const uint64_t k_Count = k_SymSize / k_SymEntSize;
        for (uint64_t i = 1; i < k_Count; ++i)
        {
            const size_t k_Off = static_cast<size_t>(k_SymOff + i * k_SymEntSize);
            const uint32_t k_NameOff = ReadLe32(bytes, k_Off);
            const uint8_t k_Info = static_cast<uint8_t>(bytes[k_Off + 4U]);
            const uint16_t k_Shndx = ReadLe16(bytes, k_Off + 6U);
            const uint8_t k_Bind = static_cast<uint8_t>(k_Info >> 4U);
            const uint8_t k_Type = static_cast<uint8_t>(k_Info & 0x0FU);
            if (k_Bind != 1U /*STB_GLOBAL*/ && k_Bind != 2U /*STB_WEAK*/)
            {
                continue;
            }
            if (k_NameOff >= k_StrSize)
            {
                return false;
            }
            const size_t k_NameStart = static_cast<size_t>(k_StrOff) + static_cast<size_t>(k_NameOff);
            const size_t k_StrEnd = static_cast<size_t>(k_StrOff + k_StrSize);
            const size_t k_Nul = bytes.find('\0', k_NameStart);
            if (k_Nul == std::string_view::npos || k_Nul >= k_StrEnd)
            {
                return false;
            }
            const std::string_view k_Name = bytes.substr(k_NameStart, k_Nul - k_NameStart);
            if (k_Name.empty())
            {
                continue;
            }
            if (k_Shndx == 0U /*SHN_UNDEF*/)
            {
                out.m_Undefined.emplace_back(k_Name);
            }
            else if (k_Shndx < k_ShNum)
            {
                const size_t k_TargetSh = k_SecHeader(k_Shndx);
                const uint64_t k_Flags = ReadLe64(bytes, k_TargetSh + 8U);
                if ((k_Flags & 0x4U /*SHF_EXECINSTR*/) != 0U || k_Type == 2U /*STT_FUNC*/)
                {
                    out.m_DefinedCode.emplace_back(k_Name);
                }
                else
                {
                    out.m_DefinedData.emplace_back(k_Name);
                }
            }
            else if (k_Shndx == 0xFFF1U /*SHN_ABS*/ || k_Shndx == 0xFFF2U /*SHN_COMMON*/)
            {
                out.m_DefinedData.emplace_back(k_Name);
            }
        }
    }
    return foundSymtab;
}
auto ParseHostObjectSymbols(std::string_view object, const std::string& name) -> ObjectSymbols
{
    const auto& host = Agni::HostTarget();
    const std::string_view k_Os(host.m_Os);
    const std::string_view k_Arch(host.m_Arch);
    ObjectSymbols symbols;
    if (k_Os == "windows")
    {
        const uint16_t k_ExpectedMachine = static_cast<uint16_t>(k_Arch == "aarch64" ? 0xAA64U : 0x8664U);
        const std::string k_Label = k_Arch == "aarch64" ? "aarch64" : "x86-64";
        Require(ParseCoffObjectSymbols(object, k_ExpectedMachine, symbols),
                name + ": expected a valid " + k_Label + " COFF object with symbol table");
    }
    else
    {
        const uint16_t k_ExpectedMachine = static_cast<uint16_t>(k_Arch == "aarch64" ? 183U : 62U);
        const std::string k_Label = k_Arch == "aarch64" ? "aarch64" : "x86-64";
        Require(ParseElf64ObjectSymbols(object, k_ExpectedMachine, symbols),
                name + ": expected a valid " + k_Label + " ELF relocatable object with symbol table");
    }
    return symbols;
}
auto RequireHostObject(std::string_view object, const std::string& name) -> ObjectSymbols
{
    const ObjectSymbols k_Symbols = ParseHostObjectSymbols(object, name);
    for (const char* symbol : {"agni_panic", "agni_allocate", "agni_deallocate", "agni_note_drop"})
    {
        Require(ContainsSymbol(k_Symbols.m_DefinedCode, symbol),
                name + ": missing defined code runtime symbol " + symbol);
    }
    return k_Symbols;
}
auto BuildMinimalCoffFixture(std::string_view symbolName, bool defined) -> std::string
{
    std::string obj;
    // COFF header (20 bytes): AMD64, 1 section, symtab at 60, 1 symbol, no opt header.
    AppendLe16(obj, 0x8664U);
    AppendLe16(obj, 1U);
    AppendLe32(obj, 0U);
    AppendLe32(obj, 60U);
    AppendLe32(obj, 1U);
    AppendLe16(obj, 0U);
    AppendLe16(obj, 0U);
    // Section header (40 bytes): `.text` with IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE.
    obj.append(".text\0\0\0", 8U);
    AppendLe32(obj, 0U);
    AppendLe32(obj, 0U);
    AppendLe32(obj, 0U);
    AppendLe32(obj, 0U);
    AppendLe32(obj, 0U);
    AppendLe32(obj, 0U);
    AppendLe16(obj, 0U);
    AppendLe16(obj, 0U);
    AppendLe32(obj, 0x60000020U);
    // Symbol entry (18 bytes): long name at string table offset 4.
    AppendLe32(obj, 0U);
    AppendLe32(obj, 4U);
    AppendLe32(obj, 0U);
    AppendLe16(obj, static_cast<uint16_t>(defined ? 1U : 0U));
    AppendLe16(obj, 0U);                  // Type
    obj.push_back(static_cast<char>(2U)); // IMAGE_SYM_CLASS_EXTERNAL
    obj.push_back(static_cast<char>(0U));
    // String table: uint32 size + NUL-terminated symbolName.
    AppendLe32(obj, static_cast<uint32_t>(5U + symbolName.size()));
    obj.append(symbolName);
    obj.push_back('\0');
    return obj;
}
auto BuildMinimalElf64Fixture(std::string_view symbolName, bool defined) -> std::string
{
    std::string obj;
    // strtab: "\0<symbolName>\0"
    std::string strtab;
    strtab.push_back('\0');
    strtab.append(symbolName);
    strtab.push_back('\0');
    // symtab: STN_UNDEF (24 bytes) + one STB_GLOBAL symbol (24 bytes).
    std::string symtab(24U, '\0');
    AppendLe32(symtab, 1U); // st_name
    symtab.push_back(static_cast<char>((1U << 4U) | (defined ? 2U : 0U)));
    symtab.push_back('\0');
    AppendLe16(symtab, static_cast<uint16_t>(defined ? 1U : 0U)); // st_shndx
    AppendLe64(symtab, 0U);                                       // st_value
    AppendLe64(symtab, 0U);                                       // st_size
    const uint64_t k_SymOff = 64U;
    const uint64_t k_StrOff = k_SymOff + symtab.size();
    const uint64_t k_ShOff = k_StrOff + strtab.size();
    // ELF64 header (64 bytes).
    obj.append("\x7f"
               "ELF",
               4U);
    obj.push_back(2); // ELFCLASS64
    obj.push_back(1); // ELFDATA2LSB
    obj.push_back(1); // EV_CURRENT
    obj.append(9U, '\0');
    AppendLe16(obj, 1U);  // ET_REL
    AppendLe16(obj, 62U); // EM_X86_64
    AppendLe32(obj, 1U);  // EV_CURRENT
    AppendLe64(obj, 0U);
    AppendLe64(obj, 0U);
    AppendLe64(obj, k_ShOff);
    AppendLe32(obj, 0U);
    AppendLe16(obj, 64U);
    AppendLe16(obj, 0U);
    AppendLe16(obj, 0U);
    AppendLe16(obj, 64U); // e_shentsize
    AppendLe16(obj, 4U);  // e_shnum (NULL, .text, .symtab, .strtab)
    AppendLe16(obj, 0U);
    obj.append(symtab);
    obj.append(strtab);
    const auto k_AppendShdr =
        [&](uint32_t type, uint64_t flags, uint64_t offset, uint64_t size, uint32_t link, uint64_t entsize)
    {
        AppendLe32(obj, 0U);
        AppendLe32(obj, type);
        AppendLe64(obj, flags);
        AppendLe64(obj, 0U);
        AppendLe64(obj, offset);
        AppendLe64(obj, size);
        AppendLe32(obj, link);
        AppendLe32(obj, 0U);
        AppendLe64(obj, 0U);
        AppendLe64(obj, entsize);
    };
    k_AppendShdr(0U, 0U, 0U, 0U, 0U, 0U);                   // 0: SHT_NULL
    k_AppendShdr(1U, 0x6U, 64U, 0U, 0U, 0U);                // 1: SHT_PROGBITS SHF_ALLOC|SHF_EXECINSTR
    k_AppendShdr(2U, 0U, k_SymOff, symtab.size(), 3U, 24U); // 2: SHT_SYMTAB -> .strtab
    k_AppendShdr(3U, 0U, k_StrOff, strtab.size(), 0U, 0U);  // 3: SHT_STRTAB
    return obj;
}
void TestObjectSymbolDefinitionCheck()
{
    const std::string k_CoffDef = BuildMinimalCoffFixture("agni_panic", true);
    const std::string k_CoffRef = BuildMinimalCoffFixture("agni_panic", false);
    ObjectSymbols coffDefSyms;
    ObjectSymbols coffRefSyms;
    Require(ParseCoffObjectSymbols(k_CoffDef, 0x8664U, coffDefSyms) &&
                ContainsSymbol(coffDefSyms.m_DefinedCode, "agni_panic") &&
                !ContainsSymbol(coffDefSyms.m_Undefined, "agni_panic"),
            "COFF fixture defining agni_panic must be accepted");
    Require(k_CoffRef.find("agni_panic") != std::string::npos &&
                ParseCoffObjectSymbols(k_CoffRef, 0x8664U, coffRefSyms) &&
                !ContainsSymbol(coffRefSyms.m_DefinedCode, "agni_panic") &&
                ContainsSymbol(coffRefSyms.m_Undefined, "agni_panic"),
            "COFF fixture merely referencing agni_panic must be rejected as undefined");

    const std::string k_ElfDef = BuildMinimalElf64Fixture("agni_panic", true);
    const std::string k_ElfRef = BuildMinimalElf64Fixture("agni_panic", false);
    ObjectSymbols elfDefSyms;
    ObjectSymbols elfRefSyms;
    Require(ParseElf64ObjectSymbols(k_ElfDef, 62U, elfDefSyms) &&
                ContainsSymbol(elfDefSyms.m_DefinedCode, "agni_panic") &&
                !ContainsSymbol(elfDefSyms.m_Undefined, "agni_panic"),
            "ELF64 fixture defining agni_panic must be accepted");
    Require(k_ElfRef.find("agni_panic") != std::string::npos && ParseElf64ObjectSymbols(k_ElfRef, 62U, elfRefSyms) &&
                !ContainsSymbol(elfRefSyms.m_DefinedCode, "agni_panic") &&
                ContainsSymbol(elfRefSyms.m_Undefined, "agni_panic"),
            "ELF64 fixture merely referencing agni_panic must be rejected as undefined");
}
// The names in an ar archive's first linker member ("/": big-endian count, count member
// offsets, then NUL-terminated names). GNU and COFF archives share this layout; a symbol
// listed there is defined by some member, so the linker resolves it from the archive.
auto ArchiveSymbols(std::string_view archive, const std::string& name) -> std::vector<std::string>
{
    Require(archive.starts_with("!<arch>\n"), name + ": int128 helpers are no archive");
    Require(archive.size() >= 68 && archive.substr(8, 2) == "/ ", name + ": int128 archive has no symbol table");
    std::string_view sizeText = archive.substr(8 + 48, 10);
    while (!sizeText.empty() && sizeText.back() == ' ')
    {
        sizeText.remove_suffix(1);
    }
    size_t parsedSize = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(sizeText.data(), sizeText.data() + sizeText.size(), parsedSize);
    Require(k_Ec == std::errc{} && k_Ptr == sizeText.data() + sizeText.size(),
            name + ": int128 archive member size invalid");
    const size_t k_Size = parsedSize;
    const auto k_Table = archive.substr(68, k_Size);
    Require(k_Table.size() == k_Size && k_Size >= 4, name + ": int128 symbol table truncated");
    const size_t k_Count =
        (Byte(k_Table, 0) << 24U) | (Byte(k_Table, 1) << 16U) | (Byte(k_Table, 2) << 8U) | Byte(k_Table, 3);
    Require(4 + k_Count * 4 <= k_Size, name + ": int128 symbol table count out of range");
    std::vector<std::string> names;
    size_t at = 4 + k_Count * 4;
    for (size_t i = 0; i < k_Count; ++i)
    {
        const size_t k_End = k_Table.find('\0', at);
        Require(k_End != std::string_view::npos, name + ": int128 symbol name unterminated");
        names.emplace_back(k_Table.substr(at, k_End - at));
        at = k_End + 1;
    }
    return names;
}

void WriteBytes(const Fs::path& path, std::string_view bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::out | std::ios::trunc); // NOLINT(bugprone-signed-bitwise)
    Require(static_cast<bool>(out), "cannot write temp test file " + path.string());
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    Require(static_cast<bool>(out), "failed writing temp test file " + path.string());
}

void TestTargetKeyedProvider()
{
    using namespace Agni;
    // Known FIPS 180-4 vectors for RuntimeSha256Hex.
    Require(RuntimeSha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "SHA-256 empty vector mismatch");
    Require(RuntimeSha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 'abc' vector mismatch");

    const std::string_view k_HostTriple = EmbeddedRuntimeTriple();
    if (!k_HostTriple.empty())
    {
        const auto k_Ok = ResolveRuntimeForTarget(k_HostTriple, RuntimeVariantKey{true, false, false, false});
        Require(k_Ok.has_value(), "embedded host O2 resolve failed");
        Require(k_Ok->m_IsEmbedded && k_Ok->m_VariantName == "O2" && k_Ok->m_RuntimeAbi == k_ExpectedRuntimeAbi,
                "embedded host O2 metadata mismatch");
        Require(k_Ok->m_RuntimeSha256.size() == 64 && k_Ok->m_BuiltinsSha256.size() == 64,
                "embedded host SHA-256 fingerprint missing");

        const auto k_Invalid = ResolveRuntimeForTarget(k_HostTriple, RuntimeVariantKey{false, false, true, true});
        Require(!k_Invalid && k_Invalid.error().m_Code == RuntimeProviderError::InvalidVariant,
                "ASan+TSan must be rejected as InvalidVariant");

        if (!EmbeddedRuntimeHasTsan())
        {
            const auto k_NoTsan = ResolveRuntimeForTarget(k_HostTriple, RuntimeVariantKey{false, false, false, true});
            Require(!k_NoTsan && k_NoTsan.error().m_Code == RuntimeProviderError::VariantMissing,
                    "missing TSan must fail with VariantMissing (no uninstrumented fallback)");
        }
    }

    // External SDK runtime provider tests using a temp directory.
    std::error_code ec;
    const Fs::path k_TempDir = Fs::temp_directory_path() / "agni-runtime-embed-provider-test";
    Fs::remove_all(k_TempDir, ec);
    Fs::create_directories(k_TempDir, ec);
    Require(!ec, "failed to create temp directory for external SDK test");

    const Fs::path k_O0Path = k_TempDir / "panic-O0.o";
    const Fs::path k_O2Path = k_TempDir / "panic-O2.o";
    const Fs::path k_BuiltinsPath = k_TempDir / "builtins.a";
    const std::string_view k_O0Bytes = "fake-o0-bytes-for-hash-verification";
    const std::string_view k_O2Bytes = "fake-o2-bytes-for-hash-verification";
    const std::string_view k_BuiltinsBytes = "!<arch>\nbuiltins-test";
    WriteBytes(k_O0Path, k_O0Bytes);
    WriteBytes(k_O2Path, k_O2Bytes);
    WriteBytes(k_BuiltinsPath, k_BuiltinsBytes);

    const std::string k_O0Sha = RuntimeSha256Hex(k_O0Bytes);
    const std::string k_O2Sha = RuntimeSha256Hex(k_O2Bytes);
    const std::string k_BuiltinsSha = RuntimeSha256Hex(k_BuiltinsBytes);
    const std::string k_ForeignTriple = "aarch64-unknown-linux-gnu";

    const ExternalRuntimeBundle k_Bundle{
        k_ForeignTriple,
        k_ExpectedRuntimeAbi,
        {
            {"O0", RuntimeArtifactRef{k_O0Path, k_O0Sha, k_ExpectedRuntimeAbi}},
            {"O2", RuntimeArtifactRef{k_O2Path, k_O2Sha, k_ExpectedRuntimeAbi}},
        },
        RuntimeArtifactRef{k_BuiltinsPath, k_BuiltinsSha, k_ExpectedRuntimeAbi},
    };

    const auto k_ExtOk =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, false, false}, &k_Bundle);
    Require(k_ExtOk.has_value() && !k_ExtOk->m_IsEmbedded && k_ExtOk->m_RuntimePath == k_O2Path &&
                k_ExtOk->m_BuiltinsPath == k_BuiltinsPath && k_ExtOk->m_RuntimeSha256 == k_O2Sha &&
                k_ExtOk->m_BuiltinsSha256 == k_BuiltinsSha,
            "external SDK O2 resolution failed");

    // Unavailable ASan in external SDK must fail with VariantMissing (NEVER fall back to O0/O2!).
    const auto k_ExtNoAsan =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, true, false}, &k_Bundle);
    Require(!k_ExtNoAsan && k_ExtNoAsan.error().m_Code == RuntimeProviderError::VariantMissing,
            "external SDK missing ASan must not fall back to uninstrumented O2");

    // Wrong target must fail with TargetMismatch even if host runtime exists.
    const auto k_ExtWrongTarget =
        ResolveRuntimeForTarget("x86_64-unknown-freebsd", RuntimeVariantKey{false, false, false, false}, &k_Bundle);
    Require(!k_ExtWrongTarget && k_ExtWrongTarget.error().m_Code == RuntimeProviderError::TargetMismatch,
            "external SDK wrong target must fail with TargetMismatch");

    // ABI mismatch must fail.
    ExternalRuntimeBundle badAbi = k_Bundle;
    badAbi.m_RuntimeAbi = k_ExpectedRuntimeAbi + 1;
    const auto k_ExtBadAbi =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{false, false, false, false}, &badAbi);
    Require(!k_ExtBadAbi && k_ExtBadAbi.error().m_Code == RuntimeProviderError::AbiMismatch,
            "external SDK ABI mismatch must fail");

    // Duplicate variant entry must fail with DuplicateRuntime.
    ExternalRuntimeBundle dupVariant = k_Bundle;
    dupVariant.m_Variants.emplace_back("O2", RuntimeArtifactRef{k_O2Path, k_O2Sha, k_ExpectedRuntimeAbi});
    const auto k_ExtDup =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{false, false, false, false}, &dupVariant);
    Require(!k_ExtDup && k_ExtDup.error().m_Code == RuntimeProviderError::DuplicateRuntime,
            "duplicate variant entry must fail with DuplicateRuntime");

    // Same file for runtime and builtins must fail with DuplicateRuntime.
    ExternalRuntimeBundle sameFile = k_Bundle;
    sameFile.m_Builtins = RuntimeArtifactRef{k_O0Path, k_O0Sha, k_ExpectedRuntimeAbi};
    const auto k_ExtSameFile =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{false, false, false, false}, &sameFile);
    Require(!k_ExtSameFile && k_ExtSameFile.error().m_Code == RuntimeProviderError::DuplicateRuntime,
            "identical runtime and builtins paths must fail with DuplicateRuntime");

    // Tampered file must fail with DigestMismatch.
    WriteBytes(k_O2Path, "tampered-o2-bytes");
    const auto k_ExtTampered =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, false, false}, &k_Bundle);
    Require(!k_ExtTampered && k_ExtTampered.error().m_Code == RuntimeProviderError::DigestMismatch,
            "tampered external SDK file must fail with DigestMismatch");

    // Missing file must fail with FileMissing.
    Fs::remove(k_O2Path, ec);
    const auto k_ExtMissing =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, false, false}, &k_Bundle);
    Require(!k_ExtMissing && k_ExtMissing.error().m_Code == RuntimeProviderError::FileMissing,
            "missing external SDK file must fail with FileMissing");

    Fs::remove_all(k_TempDir, ec);
}

void Run()
{
    using namespace Agni;
    size_t native = 0;
    for (const auto& target : TargetDescriptions())
    {
        const std::string k_Name = target.m_Name;
        std::vector<std::string_view> variants;
        for (const bool k_Optimized : {false, true})
        {
            for (const bool k_Trace : {false, true})
            {
                variants.push_back(EmbeddedRuntime(target.m_LlvmTriple, k_Optimized, k_Trace));
            }
        }
        if (!NativeTargetAvailable(target))
        {
            // Analysis-only profiles (check) never reach a link: nothing is embedded for them,
            // and agni refuses to build them before looking (E0901).
            for (const auto k_Variant : variants)
            {
                Require(k_Variant.empty(), k_Name + ": analysis-only profile has an embedded runtime");
            }
            continue;
        }
        ++native;
        Require(EmbeddedRuntimeTriple() == target.m_LlvmTriple, k_Name + ": embedded runtime built for another triple");
        // R1d step 2 (D531): the int128 helper archive, with every measured helper symbol.
        const auto k_Int128 = EmbeddedInt128(target.m_LlvmTriple);
        const auto k_Defined = ArchiveSymbols(k_Int128, k_Name);
        for (const char* symbol :
             {"__divti3", "__modti3", "__udivti3", "__umodti3", "__udivmodti4", "__clzti2", "__fixdfti", "__fixsfti",
              "__fixunsdfti", "__fixunssfti", "__floattidf", "__floattisf", "__floatuntidf", "__floatuntisf"})
        {
            Require(std::find(k_Defined.begin(), k_Defined.end(), symbol) != k_Defined.end(),
                    k_Name + ": int128 archive symbol table lacks " + symbol);
        }
        const char* labels[] = {"O0", "O0 trace", "O2", "O2 trace"};
        std::vector<ObjectSymbols> plainSymbols;
        plainSymbols.reserve(variants.size());
        for (size_t i = 0; i < variants.size(); ++i)
        {
            const auto k_Label = k_Name + " " + labels[i];
            plainSymbols.push_back(RequireHostObject(variants[i], k_Label));
            // The tracing variants print allocation events; the plain ones carry no such code.
            const bool k_Traced = variants[i].find("agni.alloc %llu") != std::string_view::npos;
            Require(k_Traced == (i % 2 == 1), k_Label + ": resource tracing variant mismatch");
            // runtime/panic.c records the optimization level clang actually used and the
            // tracing switch: catches O0/O2 (or trace) objects embedded under the wrong slot.
            std::string marker = "agni-runtime-variant opt=";
            marker += (i >= 2 ? "O2" : "O0");
            marker += " trace=";
            marker += (i % 2 ? "1" : "0");
            std::string missing = k_Label + ": missing variant marker '";
            missing += marker;
            missing += '\'';
            Require(variants[i].find(marker) != std::string_view::npos, missing);
            for (size_t j = 0; j < i; ++j)
            {
                Require(variants[i] != variants[j], k_Label + " and " + labels[j] + ": variants must differ");
            }
        }
        // D883: Linux hosts embed TSan-instrumented twins; elsewhere a TSan request must be
        // rejected (empty view), never silently falling back to the uninstrumented object.
        for (size_t i = 0; i < variants.size(); ++i)
        {
            const auto k_Tsan = EmbeddedRuntime(target.m_LlvmTriple, i >= 2, i % 2 == 1, false, true);
            const auto k_Label = k_Name + " " + labels[i] + " tsan";
            if (!EmbeddedRuntimeHasTsan())
            {
                Require(k_Tsan.empty(), k_Label + ": no TSan objects, must reject instead of falling back");
                continue;
            }
            const ObjectSymbols k_TsanSymbols = RequireHostObject(k_Tsan, k_Label);
            Require(ContainsSymbol(k_TsanSymbols.m_Undefined, "__tsan_func_entry"),
                    k_Label + ": not TSan-instrumented");
            Require(!ContainsSymbol(plainSymbols[i].m_DefinedCode, "__tsan_func_entry") &&
                        !ContainsSymbol(plainSymbols[i].m_DefinedData, "__tsan_func_entry") &&
                        !ContainsSymbol(plainSymbols[i].m_Undefined, "__tsan_func_entry"),
                    k_Label + ": plain variant is TSan-instrumented");
        }
        // Mutually exclusive ASan+TSan must always be rejected.
        Require(EmbeddedRuntime(target.m_LlvmTriple, false, false, true, true).empty(),
                k_Name + ": ASan+TSan must be rejected");
    }
    // Exactly the host profile builds natively (target.cpp); a host without a native backend
    // embeds nothing at all.
    Require(native == (EmbeddedRuntimeTriple().empty() ? 0u : 1u), "one native profile per embedded runtime");
    Require(EmbeddedRuntime("", false, false).empty(), "empty triple has no runtime");
    Require(EmbeddedInt128("x86_64-unknown-freebsd").empty(), "unknown triple has no helpers");
    Require(EmbeddedRuntime("x86_64-unknown-freebsd", true, false).empty(), "unknown triple has no runtime");
    TestObjectSymbolDefinitionCheck();
    TestTargetKeyedProvider();
}
} // namespace

auto main() -> int
{
    Run();
    std::puts("runtime embed tests passed");
    return 0;
}

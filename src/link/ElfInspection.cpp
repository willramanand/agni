#include "link/ElfInspection.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "link/CoffBytes.hpp"
#include "link/FlagMatch.hpp"
#include "link/ParseDecimal.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
inline constexpr std::uint32_t k_PtLoad = 1;
inline constexpr std::uint32_t k_PtDynamic = 2;
inline constexpr std::uint32_t k_PtInterp = 3;
inline constexpr std::uint32_t k_PtNote = 4;

inline constexpr std::uint32_t k_ShtDynamic = 6;
inline constexpr std::uint32_t k_ShtStrtab = 3;

inline constexpr std::uint64_t k_DtNull = 0;
inline constexpr std::uint64_t k_DtNeeded = 1;
inline constexpr std::uint64_t k_DtStrtab = 5;
inline constexpr std::uint64_t k_DtStrsz = 10;
inline constexpr std::uint64_t k_DtSoname = 14;
inline constexpr std::uint64_t k_DtRpath = 15;
inline constexpr std::uint64_t k_DtRunpath = 29;
inline constexpr std::uint64_t k_DtFlags1 = 0x6FFFFFFBU;
inline constexpr std::uint64_t k_Df1Pie = 0x08000000U;

inline constexpr std::uint32_t k_NtGnuBuildId = 3;
inline constexpr std::string_view k_ArMagic = "!<arch>\n";
inline constexpr std::string_view k_ThinArMagic = "!<thin>\n";
inline constexpr std::size_t k_ArHeaderSize = 60;
inline constexpr std::size_t k_Elf64EhdrSize = 64;
inline constexpr std::size_t k_Elf64PhdrSize = 56;
inline constexpr std::size_t k_Elf64ShdrSize = 64;

auto ReadLe16At(std::string_view bytes, std::size_t offset) -> std::uint16_t
{
    const auto k_B0 = static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset]));
    const auto k_B1 = static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset + 1]));
    return static_cast<std::uint16_t>(k_B0 | static_cast<std::uint16_t>(k_B1 << 8U));
}

auto ReadLe64(const char* p) -> std::uint64_t
{
    const auto k_Lo = static_cast<std::uint64_t>(LinkInternal::ReadLe32(p));
    const auto k_Hi = static_cast<std::uint64_t>(LinkInternal::ReadLe32(p + 4));
    return k_Lo | (k_Hi << 32U);
}

auto AlignUp(std::size_t value, std::size_t align) -> std::optional<std::size_t>
{
    if (align <= 1)
    {
        return value;
    }
    const std::size_t k_Rem = value % align;
    if (k_Rem == 0)
    {
        return value;
    }
    const std::size_t k_Pad = align - k_Rem;
    if (value > std::numeric_limits<std::size_t>::max() - k_Pad)
    {
        return std::nullopt;
    }
    return value + k_Pad;
}

auto CheckBounds(std::string_view bytes, std::uint64_t offset, std::uint64_t size) -> bool
{
    return offset <= bytes.size() && size <= bytes.size() - offset;
}

auto HasElfMagic(std::string_view bytes) -> bool
{
    return bytes.size() >= 4 && bytes[0] == '\x7f' && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F';
}

auto HasBitcodeMagic(std::string_view bytes) -> bool
{
    if (bytes.size() < 4)
    {
        return false;
    }
    const auto k_B0 = static_cast<unsigned char>(bytes[0]);
    const auto k_B1 = static_cast<unsigned char>(bytes[1]);
    const auto k_B2 = static_cast<unsigned char>(bytes[2]);
    const auto k_B3 = static_cast<unsigned char>(bytes[3]);
    return (k_B0 == 'B' && k_B1 == 'C' && k_B2 == 0xC0 && k_B3 == 0xDE) ||
           (k_B0 == 0xDE && k_B1 == 0xC0 && k_B2 == 0x17 && k_B3 == 0x0B);
}

auto IsKnownCoffMachine(std::uint16_t machine) -> bool
{
    return machine == 0x8664U || machine == 0xAA64U || machine == 0x014CU;
}

auto CoffMachineName(std::uint16_t machine) -> std::string_view
{
    switch (machine)
    {
    case 0x8664U:
        return "COFF_AMD64";
    case 0xAA64U:
        return "COFF_ARM64";
    case 0x014CU:
        return "COFF_I386";
    default:
        return "COFF_UNKNOWN";
    }
}

auto ReadCString(std::string_view table, std::uint64_t offset) -> std::optional<std::string>
{
    if (offset >= table.size())
    {
        return std::nullopt;
    }
    const std::size_t k_Start = static_cast<std::size_t>(offset);
    const std::size_t k_Nul = table.find('\0', k_Start);
    const std::size_t k_Len = k_Nul == std::string_view::npos ? (table.size() - k_Start) : (k_Nul - k_Start);
    return std::string(table.substr(k_Start, k_Len));
}

auto TrimTrailingSpaces(std::string_view text) -> std::string_view
{
    while (!text.empty() && text.back() == ' ')
    {
        text.remove_suffix(1);
    }
    return text;
}

auto EndsWithInsensitive(std::string_view text, std::string_view suffix) -> bool
{
    if (text.size() < suffix.size())
    {
        return false;
    }
    return LinkInternal::AsciiIStartsWith(text.substr(text.size() - suffix.size()), suffix);
}

auto LooksLikeWindowsPath(std::string_view text) -> bool
{
    if (text.size() >= 3)
    {
        const unsigned char k_C0 = static_cast<unsigned char>(text[0]);
        const bool k_Alpha = (k_C0 >= 'A' && k_C0 <= 'Z') || (k_C0 >= 'a' && k_C0 <= 'z');
        if (k_Alpha && text[1] == ':' && (text[2] == '\\' || text[2] == '/'))
        {
            return true;
        }
    }
    return text.starts_with("\\\\");
}

auto LooksLikeWindowsLibrary(std::string_view text) -> bool
{
    return EndsWithInsensitive(text, ".dll") || EndsWithInsensitive(text, ".lib");
}

auto CheckContamination(std::string_view label, std::string_view value, const std::vector<std::string>& forbidden,
                        bool forbidAbsolutePath) -> std::expected<void, std::string>
{
    if (LooksLikeWindowsPath(value))
    {
        return std::unexpected(std::string(label) + " contains Windows path: " + std::string(value));
    }
    if (LooksLikeWindowsLibrary(value))
    {
        return std::unexpected(std::string(label) + " references Windows library: " + std::string(value));
    }
    if (forbidAbsolutePath && value.starts_with('/'))
    {
        return std::unexpected(std::string(label) + " contains absolute host path: " + std::string(value));
    }
    for (const auto& bad : forbidden)
    {
        if (!bad.empty() && value.find(bad) != std::string_view::npos)
        {
            return std::unexpected(std::string(label) + " contains forbidden substring '" + bad +
                                   "': " + std::string(value));
        }
    }
    return {};
}

struct LoadSegment
{
    std::uint64_t m_Vaddr = 0;
    std::uint64_t m_Filesz = 0;
    std::uint64_t m_Offset = 0;
};

auto MapVaddrToFileOffset(const std::vector<LoadSegment>& loads, std::uint64_t vaddr, std::uint64_t size)
    -> std::optional<std::uint64_t>
{
    for (const auto& seg : loads)
    {
        if (vaddr >= seg.m_Vaddr && (vaddr - seg.m_Vaddr) <= seg.m_Filesz)
        {
            const std::uint64_t k_Delta = vaddr - seg.m_Vaddr;
            if (size <= seg.m_Filesz - k_Delta)
            {
                return seg.m_Offset + k_Delta;
            }
        }
    }
    return std::nullopt;
}

auto NoteContainsGnuBuildId(std::string_view noteBytes, std::uint64_t pAlign) -> bool
{
    const std::size_t k_Align = (pAlign == 8) ? 8 : 4;
    std::size_t pos = 0;
    while (pos + 12 <= noteBytes.size())
    {
        const std::uint32_t k_Namesz = LinkInternal::ReadLe32(noteBytes.data() + pos);
        const std::uint32_t k_Descsz = LinkInternal::ReadLe32(noteBytes.data() + pos + 4);
        const std::uint32_t k_Type = LinkInternal::ReadLe32(noteBytes.data() + pos + 8);
        const std::size_t k_NameStart = pos + 12;
        const auto k_NameAligned = AlignUp(k_Namesz, k_Align);
        const auto k_DescAligned = AlignUp(k_Descsz, k_Align);
        if (!k_NameAligned || !k_DescAligned)
        {
            break;
        }
        if (k_NameStart > noteBytes.size() || *k_NameAligned > noteBytes.size() - k_NameStart)
        {
            break;
        }
        const std::size_t k_DescStart = k_NameStart + *k_NameAligned;
        if (k_DescStart > noteBytes.size() || *k_DescAligned > noteBytes.size() - k_DescStart)
        {
            break;
        }
        const std::string_view k_Name = noteBytes.substr(k_NameStart, k_Namesz);
        if (k_Type == k_NtGnuBuildId && (k_Name == std::string_view("GNU\0", 4) || k_Name == "GNU") && k_Descsz > 0)
        {
            return true;
        }
        pos = k_DescStart + *k_DescAligned;
    }
    return false;
}

auto ResolveArchiveMemberName(std::string_view rawField, std::string_view longNames)
    -> std::expected<std::string, std::string>
{
    const std::string_view k_Trimmed = TrimTrailingSpaces(rawField);
    if (k_Trimmed.size() > 1 && k_Trimmed[0] == '/' && k_Trimmed[1] != '/')
    {
        const auto k_Off = LinkInternal::ParseBundleU64(k_Trimmed.substr(1), longNames.size());
        if (!k_Off)
        {
            return std::unexpected("invalid GNU archive extended filename offset: " + std::string(k_Trimmed));
        }
        const std::size_t k_Start = static_cast<std::size_t>(*k_Off);
        std::size_t end = longNames.find('\n', k_Start);
        if (end == std::string_view::npos)
        {
            end = longNames.size();
        }
        std::string_view name = longNames.substr(k_Start, end - k_Start);
        if (name.ends_with('/'))
        {
            name.remove_suffix(1);
        }
        return std::string(name);
    }
    std::string_view name = k_Trimmed;
    if (name.ends_with('/'))
    {
        name.remove_suffix(1);
    }
    return std::string(name);
}

auto ClassifyArchivePayload(std::string_view payload, ArchiveMemberArch& member) -> void
{
    if (payload.starts_with(k_ArMagic) || payload.starts_with(k_ThinArMagic))
    {
        member.m_IsNestedArchive = true;
        return;
    }
    if (HasBitcodeMagic(payload))
    {
        member.m_IsBitcode = true;
        return;
    }
    if (HasElfMagic(payload))
    {
        member.m_IsElfObject = true;
        if (payload.size() >= 20)
        {
            member.m_Class = static_cast<std::uint8_t>(payload[4]);
            member.m_Data = static_cast<std::uint8_t>(payload[5]);
            if (member.m_Data == k_ElfData2Lsb)
            {
                member.m_Machine = ReadLe16At(payload, 18);
            }
        }
        return;
    }
    if (payload.size() >= 20)
    {
        const std::uint16_t k_Machine = ReadLe16At(payload, 0);
        const std::uint16_t k_NumSections = ReadLe16At(payload, 2);
        if (IsKnownCoffMachine(k_Machine) && k_NumSections != 0xFFFFU)
        {
            member.m_IsCoffObject = true;
            member.m_Machine = k_Machine;
        }
    }
}

auto IsWholeArchiveFlag(std::string_view arg) -> bool
{
    return arg == "--whole-archive" || arg == "--no-whole-archive" || arg == "--start-lib" || arg == "--end-lib";
}

auto ReadHeaderBytes(const Fs::path& path, std::size_t maxBytes) -> std::expected<std::string, std::string>
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return std::unexpected("cannot open input '" + path.string() + "'");
    }
    std::string buf(maxBytes, '\0');
    in.read(buf.data(), static_cast<std::streamsize>(maxBytes));
    const auto k_Read = static_cast<std::size_t>(in.gcount());
    buf.resize(k_Read);
    return buf;
}

} // namespace

auto ElfMachineName(std::uint16_t machine) -> std::string_view
{
    switch (machine)
    {
    case 3:
        return "EM_386";
    case 40:
        return "EM_ARM";
    case k_ElfMachineX64:
        return "EM_X86_64";
    case k_ElfMachineAArch64:
        return "EM_AARCH64";
    case 243:
        return "EM_RISCV";
    default:
        return "EM_UNKNOWN";
    }
}

auto ElfMachineForArch(std::string_view arch) -> std::uint16_t
{
    if (arch == "aarch64" || arch == "arm64")
    {
        return k_ElfMachineAArch64;
    }
    if (arch == "x86_64" || arch == "x64" || arch == "amd64")
    {
        return k_ElfMachineX64;
    }
    return 0;
}

auto IsElfArchiveBytes(std::string_view bytes) -> bool
{
    return bytes.starts_with(k_ArMagic) || bytes.starts_with(k_ThinArMagic);
}

auto InspectElf(std::string_view bytes) -> std::expected<ElfInfo, std::string>
{
    if (!HasElfMagic(bytes))
    {
        return std::unexpected("not an ELF binary (missing \\x7fELF magic)");
    }
    if (bytes.size() < k_Elf64EhdrSize)
    {
        return std::unexpected("truncated ELF header");
    }
    ElfInfo info;
    info.m_IsElf = true;
    info.m_Class = static_cast<std::uint8_t>(bytes[4]);
    info.m_Data = static_cast<std::uint8_t>(bytes[5]);
    if (info.m_Class != k_ElfClass64)
    {
        return std::unexpected("expected ELF64 (ELFCLASS64), got class " + std::to_string(info.m_Class));
    }
    if (info.m_Data != k_ElfData2Lsb)
    {
        return std::unexpected("expected little-endian ELF (ELFDATA2LSB), got data encoding " +
                               std::to_string(info.m_Data));
    }
    const char* raw = bytes.data();
    info.m_Type = LinkInternal::ReadLe16(raw + 16);
    info.m_Machine = LinkInternal::ReadLe16(raw + 18);

    const std::uint64_t k_Phoff = ReadLe64(raw + 32);
    const std::uint64_t k_Shoff = ReadLe64(raw + 40);
    const std::uint16_t k_Phentsize = LinkInternal::ReadLe16(raw + 54);
    const std::uint16_t k_Phnum = LinkInternal::ReadLe16(raw + 56);
    const std::uint16_t k_Shentsize = LinkInternal::ReadLe16(raw + 58);
    const std::uint16_t k_Shnum = LinkInternal::ReadLe16(raw + 60);

    std::vector<LoadSegment> loads;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> dynamicRange;
    if (k_Phnum > 0)
    {
        if (k_Phentsize < k_Elf64PhdrSize)
        {
            return std::unexpected("invalid ELF64 program header entry size");
        }
        const std::uint64_t k_PhBytes = static_cast<std::uint64_t>(k_Phnum) * static_cast<std::uint64_t>(k_Phentsize);
        if (!CheckBounds(bytes, k_Phoff, k_PhBytes))
        {
            return std::unexpected("ELF64 program header table out of bounds");
        }
        for (std::uint16_t i = 0; i < k_Phnum; ++i)
        {
            const std::size_t k_Pos = static_cast<std::size_t>(k_Phoff) + static_cast<std::size_t>(i) * k_Phentsize;
            const std::uint32_t k_PType = LinkInternal::ReadLe32(raw + k_Pos);
            const std::uint64_t k_POffset = ReadLe64(raw + k_Pos + 8);
            const std::uint64_t k_PVaddr = ReadLe64(raw + k_Pos + 16);
            const std::uint64_t k_PFilesz = ReadLe64(raw + k_Pos + 32);
            const std::uint64_t k_PAlign = ReadLe64(raw + k_Pos + 48);
            if (!CheckBounds(bytes, k_POffset, k_PFilesz))
            {
                return std::unexpected("ELF64 segment " + std::to_string(i) + " out of bounds");
            }
            if (k_PType == k_PtLoad)
            {
                loads.push_back({k_PVaddr, k_PFilesz, k_POffset});
            }
            else if (k_PType == k_PtInterp)
            {
                info.m_HasPtInterp = true;
                const std::string_view k_Interp =
                    bytes.substr(static_cast<std::size_t>(k_POffset), static_cast<std::size_t>(k_PFilesz));
                const std::size_t k_Nul = k_Interp.find('\0');
                info.m_Interpreter =
                    std::string(k_Nul == std::string_view::npos ? k_Interp : k_Interp.substr(0, k_Nul));
            }
            else if (k_PType == k_PtDynamic)
            {
                dynamicRange = {k_POffset, k_PFilesz};
            }
            else if (k_PType == k_PtNote)
            {
                const std::string_view k_Note =
                    bytes.substr(static_cast<std::size_t>(k_POffset), static_cast<std::size_t>(k_PFilesz));
                if (NoteContainsGnuBuildId(k_Note, k_PAlign))
                {
                    info.m_HasGnuBuildId = true;
                }
            }
        }
    }

    // Try finding .dynstr directly via section headers if present.
    std::optional<std::string_view> dynstrFromSections;
    if (k_Shnum > 0 && k_Shentsize >= k_Elf64ShdrSize)
    {
        const std::uint64_t k_ShBytes = static_cast<std::uint64_t>(k_Shnum) * static_cast<std::uint64_t>(k_Shentsize);
        if (!CheckBounds(bytes, k_Shoff, k_ShBytes))
        {
            return std::unexpected("ELF64 section header table out of bounds");
        }
        for (std::uint16_t s = 0; s < k_Shnum; ++s)
        {
            const std::size_t k_Sh = static_cast<std::size_t>(k_Shoff) + static_cast<std::size_t>(s) * k_Shentsize;
            const std::uint32_t k_ShType = LinkInternal::ReadLe32(raw + k_Sh + 4);
            if (k_ShType == k_ShtDynamic)
            {
                const std::uint32_t k_ShLink = LinkInternal::ReadLe32(raw + k_Sh + 40);
                if (!dynamicRange)
                {
                    const std::uint64_t k_DynOff = ReadLe64(raw + k_Sh + 24);
                    const std::uint64_t k_DynSize = ReadLe64(raw + k_Sh + 32);
                    if (CheckBounds(bytes, k_DynOff, k_DynSize))
                    {
                        dynamicRange = {k_DynOff, k_DynSize};
                    }
                }
                if (k_ShLink < k_Shnum)
                {
                    const std::size_t k_StrSh =
                        static_cast<std::size_t>(k_Shoff) + static_cast<std::size_t>(k_ShLink) * k_Shentsize;
                    if (LinkInternal::ReadLe32(raw + k_StrSh + 4) == k_ShtStrtab)
                    {
                        const std::uint64_t k_StrOff = ReadLe64(raw + k_StrSh + 24);
                        const std::uint64_t k_StrSize = ReadLe64(raw + k_StrSh + 32);
                        if (CheckBounds(bytes, k_StrOff, k_StrSize))
                        {
                            dynstrFromSections =
                                bytes.substr(static_cast<std::size_t>(k_StrOff), static_cast<std::size_t>(k_StrSize));
                        }
                    }
                }
                break;
            }
        }
    }

    if (dynamicRange)
    {
        const auto [k_DynOff, k_DynSize] = *dynamicRange;
        std::vector<std::uint64_t> neededOffsets;
        std::optional<std::uint64_t> sonameOffset;
        std::vector<std::uint64_t> runpathOffsets;
        std::optional<std::uint64_t> dtStrtab;
        std::optional<std::uint64_t> dtStrsz;
        for (std::uint64_t rel = 0; rel + 16 <= k_DynSize; rel += 16)
        {
            const std::size_t k_Entry = static_cast<std::size_t>(k_DynOff + rel);
            const std::uint64_t k_Tag = ReadLe64(raw + k_Entry);
            const std::uint64_t k_Val = ReadLe64(raw + k_Entry + 8);
            if (k_Tag == k_DtNull)
            {
                break;
            }
            if (k_Tag == k_DtNeeded)
            {
                neededOffsets.push_back(k_Val);
            }
            else if (k_Tag == k_DtSoname)
            {
                sonameOffset = k_Val;
            }
            else if (k_Tag == k_DtRpath || k_Tag == k_DtRunpath)
            {
                runpathOffsets.push_back(k_Val);
            }
            else if (k_Tag == k_DtStrtab)
            {
                dtStrtab = k_Val;
            }
            else if (k_Tag == k_DtStrsz)
            {
                dtStrsz = k_Val;
            }
            else if (k_Tag == k_DtFlags1 && (k_Val & k_Df1Pie) != 0)
            {
                info.m_HasDtFlags1Pie = true;
            }
        }
        std::string_view dynstr;
        if (dynstrFromSections)
        {
            dynstr = *dynstrFromSections;
        }
        else if (dtStrtab && dtStrsz)
        {
            if (const auto k_FileOff = MapVaddrToFileOffset(loads, *dtStrtab, *dtStrsz);
                k_FileOff && CheckBounds(bytes, *k_FileOff, *dtStrsz))
            {
                dynstr = bytes.substr(static_cast<std::size_t>(*k_FileOff), static_cast<std::size_t>(*dtStrsz));
            }
        }
        if (!dynstr.empty())
        {
            for (const std::uint64_t k_Off : neededOffsets)
            {
                if (auto name = ReadCString(dynstr, k_Off))
                {
                    info.m_Needed.push_back(std::move(*name));
                }
                else
                {
                    return std::unexpected("DT_NEEDED string offset out of bounds");
                }
            }
            if (sonameOffset)
            {
                if (auto soname = ReadCString(dynstr, *sonameOffset))
                {
                    info.m_Soname = std::move(*soname);
                }
                else
                {
                    return std::unexpected("DT_SONAME string offset out of bounds");
                }
            }
            for (const std::uint64_t k_Off : runpathOffsets)
            {
                if (auto rp = ReadCString(dynstr, k_Off))
                {
                    info.m_Runpaths.push_back(std::move(*rp));
                }
                else
                {
                    return std::unexpected("DT_RUNPATH/DT_RPATH string offset out of bounds");
                }
            }
        }
        else if (!neededOffsets.empty() || sonameOffset.has_value() || !runpathOffsets.empty())
        {
            return std::unexpected("ELF dynamic string table (DT_STRTAB) could not be resolved");
        }
    }

    return info;
}

auto InspectElfArchiveMembers(std::string_view bytes) -> std::expected<std::vector<ArchiveMemberArch>, std::string>
{
    if (bytes.starts_with(k_ThinArMagic))
    {
        return std::unexpected("thin archive (!<thin>) is not self-contained and is rejected");
    }
    if (!bytes.starts_with(k_ArMagic))
    {
        return std::unexpected("not an archive (missing !<arch>\\n magic)");
    }
    std::vector<ArchiveMemberArch> members;
    std::string_view longNames;
    std::size_t cursor = k_ArMagic.size();
    while (cursor < bytes.size())
    {
        if (bytes.size() - cursor < k_ArHeaderSize)
        {
            return std::unexpected("truncated archive member header at offset " + std::to_string(cursor));
        }
        const std::string_view k_Hdr = bytes.substr(cursor, k_ArHeaderSize);
        if (k_Hdr[58] != '`' || k_Hdr[59] != '\n')
        {
            return std::unexpected("corrupt archive member header terminator at offset " + std::to_string(cursor));
        }
        const std::string_view k_RawName = k_Hdr.substr(0, 16);
        const std::string_view k_SizeText = TrimTrailingSpaces(k_Hdr.substr(48, 10));
        const auto k_SizeOpt = LinkInternal::ParseBundleU64(k_SizeText, bytes.size());
        if (!k_SizeOpt)
        {
            return std::unexpected("invalid archive member size '" + std::string(k_SizeText) + "'");
        }
        const std::size_t k_Size = static_cast<std::size_t>(*k_SizeOpt);
        const std::size_t k_DataStart = cursor + k_ArHeaderSize;
        if (k_Size > bytes.size() - k_DataStart)
        {
            return std::unexpected("truncated archive member payload at offset " + std::to_string(k_DataStart));
        }
        const std::string_view k_Payload = bytes.substr(k_DataStart, k_Size);
        const std::string_view k_TrimmedName = TrimTrailingSpaces(k_RawName);
        if (k_TrimmedName == "/" || k_TrimmedName == "/SYM64/")
        {
            // Symbol table member.
        }
        else if (k_TrimmedName == "//")
        {
            longNames = k_Payload;
        }
        else
        {
            std::string memberName;
            std::string_view objPayload = k_Payload;
            std::size_t objOffset = k_DataStart;
            if (k_TrimmedName.starts_with("#1/"))
            {
                const auto k_NameLenOpt = LinkInternal::ParseBundleU64(k_TrimmedName.substr(3), k_Size);
                if (!k_NameLenOpt)
                {
                    return std::unexpected("invalid BSD extended archive member name length");
                }
                const std::size_t k_NameLen = static_cast<std::size_t>(*k_NameLenOpt);
                std::string_view bsdName = k_Payload.substr(0, k_NameLen);
                const std::size_t k_Nul = bsdName.find('\0');
                if (k_Nul != std::string_view::npos)
                {
                    bsdName = bsdName.substr(0, k_Nul);
                }
                memberName = std::string(bsdName);
                objPayload = k_Payload.substr(k_NameLen);
                objOffset = k_DataStart + k_NameLen;
            }
            else
            {
                auto nameRes = ResolveArchiveMemberName(k_RawName, longNames);
                if (!nameRes)
                {
                    return std::unexpected(nameRes.error());
                }
                memberName = std::move(*nameRes);
            }
            ArchiveMemberArch member;
            member.m_Name = std::move(memberName);
            member.m_Offset = objOffset;
            member.m_Size = objPayload.size();
            ClassifyArchivePayload(objPayload, member);
            members.push_back(std::move(member));
        }
        const std::size_t k_Padded = k_Size + (k_Size & 1U);
        if (k_Padded > bytes.size() - k_DataStart)
        {
            return std::unexpected("truncated archive member padding");
        }
        cursor = k_DataStart + k_Padded;
    }
    return members;
}

auto ValidateElfArtifact(std::string_view bytes, const ElfValidationExpectations& expected)
    -> std::expected<ElfInfo, std::string>
{
    auto infoRes = InspectElf(bytes);
    if (!infoRes)
    {
        return std::unexpected(infoRes.error());
    }
    const ElfInfo& info = *infoRes;
    if (expected.m_ExpectedMachine != 0 && info.m_Machine != expected.m_ExpectedMachine)
    {
        return std::unexpected("ELF machine mismatch: got " + std::string(ElfMachineName(info.m_Machine)) + " (" +
                               std::to_string(info.m_Machine) + "), expected " +
                               std::string(ElfMachineName(expected.m_ExpectedMachine)) + " (" +
                               std::to_string(expected.m_ExpectedMachine) + ")");
    }
    if (expected.m_ProductKind == "executable" || expected.m_ProductKind == "test")
    {
        if (expected.m_RequirePie && info.m_Type != k_ElfTypeDyn)
        {
            return std::unexpected("expected PIE ELF (ET_DYN), got ELF type " + std::to_string(info.m_Type));
        }
        if (!expected.m_RequirePie && info.m_Type != k_ElfTypeExec && info.m_Type != k_ElfTypeDyn)
        {
            return std::unexpected("expected executable ELF (ET_EXEC or ET_DYN), got type " +
                                   std::to_string(info.m_Type));
        }
        if (!info.m_HasPtInterp)
        {
            return std::unexpected("ELF executable is missing PT_INTERP dynamic interpreter segment");
        }
        if (!expected.m_ExpectedInterpreter.empty() && info.m_Interpreter != expected.m_ExpectedInterpreter)
        {
            return std::unexpected("ELF PT_INTERP mismatch: got '" + info.m_Interpreter + "', expected '" +
                                   expected.m_ExpectedInterpreter + "'");
        }
    }
    else if (expected.m_ProductKind == "shared" || expected.m_ProductKind == "reloadable")
    {
        if (info.m_Type != k_ElfTypeDyn)
        {
            return std::unexpected("expected shared library ELF (ET_DYN), got type " + std::to_string(info.m_Type));
        }
        if (info.m_HasPtInterp)
        {
            return std::unexpected("ELF shared library must not contain PT_INTERP segment (found '" +
                                   info.m_Interpreter + "')");
        }
        if (info.m_Soname.empty())
        {
            return std::unexpected("ELF shared library is missing DT_SONAME");
        }
        if (!expected.m_ExpectedSoname.empty() && info.m_Soname != expected.m_ExpectedSoname)
        {
            return std::unexpected("ELF DT_SONAME mismatch: got '" + info.m_Soname + "', expected '" +
                                   expected.m_ExpectedSoname + "'");
        }
    }
    else if (expected.m_ProductKind == "object")
    {
        if (info.m_Type != k_ElfTypeRel)
        {
            return std::unexpected("expected relocatable ELF object (ET_REL), got type " + std::to_string(info.m_Type));
        }
    }
    else if (!expected.m_ProductKind.empty())
    {
        return std::unexpected("unknown ELF product kind '" + expected.m_ProductKind + "'");
    }

    if (expected.m_RequireBuildId && !info.m_HasGnuBuildId)
    {
        return std::unexpected("ELF artifact is missing NT_GNU_BUILD_ID note");
    }

    if (info.m_HasPtInterp)
    {
        if (auto ok = CheckContamination("PT_INTERP", info.m_Interpreter, expected.m_ForbiddenSubstrings, false); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    if (!info.m_Soname.empty())
    {
        if (auto ok = CheckContamination("DT_SONAME", info.m_Soname, expected.m_ForbiddenSubstrings, true); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    for (const auto& needed : info.m_Needed)
    {
        if (auto ok = CheckContamination("DT_NEEDED", needed, expected.m_ForbiddenSubstrings, true); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    for (const auto& rp : info.m_Runpaths)
    {
        // Split colon-delimited RUNPATH entries; allow $ORIGIN relative paths only.
        std::string_view remaining = rp;
        while (!remaining.empty())
        {
            const std::size_t k_Colon = remaining.find(':');
            const std::string_view k_Part =
                k_Colon == std::string_view::npos ? remaining : remaining.substr(0, k_Colon);
            const bool k_IsOrigin = k_Part == "$ORIGIN" || k_Part.starts_with("$ORIGIN/");
            if (!k_IsOrigin)
            {
                if (auto ok = CheckContamination("DT_RUNPATH", k_Part, expected.m_ForbiddenSubstrings,
                                                 expected.m_ForbidAbsoluteRunpath);
                    !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            if (k_Colon == std::string_view::npos)
            {
                break;
            }
            remaining.remove_prefix(k_Colon + 1);
        }
    }
    return infoRes;
}

auto ValidateArchiveMachine(std::string_view bytes, std::uint16_t expectedMachine, std::string_view archiveLabel,
                            bool rejectNested) -> std::expected<std::size_t, std::string>
{
    auto membersRes = InspectElfArchiveMembers(bytes);
    if (!membersRes)
    {
        return std::unexpected("archive '" + std::string(archiveLabel) + "': " + membersRes.error());
    }
    for (const auto& member : *membersRes)
    {
        if (member.m_IsNestedArchive)
        {
            if (rejectNested)
            {
                return std::unexpected("archive '" + std::string(archiveLabel) + "' contains nested opaque archive '" +
                                       member.m_Name + "'");
            }
            continue;
        }
        if (member.m_IsCoffObject)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + member.m_Name +
                                   "' is a COFF object (" + std::string(CoffMachineName(member.m_Machine)) +
                                   "), expected ELF " + std::string(ElfMachineName(expectedMachine)));
        }
        if (member.m_IsBitcode)
        {
            continue;
        }
        if (!member.m_IsElfObject)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + member.m_Name +
                                   "' is not a recognized ELF object");
        }
        if (member.m_Class != k_ElfClass64 || member.m_Data != k_ElfData2Lsb)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + member.m_Name +
                                   "' is not ELF64 little-endian");
        }
        if (expectedMachine != 0 && member.m_Machine != expectedMachine)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + member.m_Name +
                                   "' has machine " + std::string(ElfMachineName(member.m_Machine)) + " (" +
                                   std::to_string(member.m_Machine) + "), expected " +
                                   std::string(ElfMachineName(expectedMachine)) + " (" +
                                   std::to_string(expectedMachine) + ")");
        }
    }
    return membersRes->size();
}

auto ValidateInputObjectsMachine(const std::vector<std::string>& inputs, std::uint16_t expectedMachine)
    -> std::expected<void, std::string>
{
    for (const auto& input : inputs)
    {
        if (IsWholeArchiveFlag(input))
        {
            continue;
        }
        const Fs::path k_Path(input);
        auto hdrRes = ReadHeaderBytes(k_Path, 64);
        if (!hdrRes)
        {
            return std::unexpected(hdrRes.error());
        }
        const std::string_view k_Hdr = *hdrRes;
        if (IsElfArchiveBytes(k_Hdr))
        {
            auto full = TryReadWholeFile(k_Path);
            if (!full)
            {
                return std::unexpected("cannot read archive '" + input + "': " + full.error());
            }
            if (auto ok = ValidateArchiveMachine(*full, expectedMachine, input, true); !ok)
            {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (HasBitcodeMagic(k_Hdr))
        {
            continue;
        }
        if (HasElfMagic(k_Hdr))
        {
            if (k_Hdr.size() < 20)
            {
                return std::unexpected("truncated ELF object '" + input + "'");
            }
            const auto k_Class = static_cast<std::uint8_t>(k_Hdr[4]);
            const auto k_Data = static_cast<std::uint8_t>(k_Hdr[5]);
            if (k_Class != k_ElfClass64 || k_Data != k_ElfData2Lsb)
            {
                return std::unexpected("object '" + input + "' is not ELF64 little-endian");
            }
            const std::uint16_t k_Machine = ReadLe16At(k_Hdr, 18);
            if (expectedMachine != 0 && k_Machine != expectedMachine)
            {
                return std::unexpected("object '" + input + "' has machine " + std::string(ElfMachineName(k_Machine)) +
                                       " (" + std::to_string(k_Machine) + "), expected " +
                                       std::string(ElfMachineName(expectedMachine)) + " (" +
                                       std::to_string(expectedMachine) + ")");
            }
            continue;
        }
        if (k_Hdr.size() >= 20 && IsKnownCoffMachine(ReadLe16At(k_Hdr, 0)))
        {
            const std::uint16_t k_Machine = ReadLe16At(k_Hdr, 0);
            return std::unexpected("object '" + input + "' is a COFF object (" +
                                   std::string(CoffMachineName(k_Machine)) + "), expected ELF " +
                                   std::string(ElfMachineName(expectedMachine)));
        }
        return std::unexpected("input '" + input + "' is not a recognized ELF object or archive");
    }
    return {};
}

auto FlattenArchiveInputs(const std::vector<std::string>& inputs, const Fs::path& extractDir,
                          std::uint16_t expectedMachine) -> std::expected<std::vector<std::string>, std::string>
{
    std::vector<std::string> flattened;
    std::size_t extractedCount = 0;
    bool dirCreated = false;
    for (const auto& input : inputs)
    {
        if (IsWholeArchiveFlag(input))
        {
            continue;
        }
        const Fs::path k_Path(input);
        auto hdrRes = ReadHeaderBytes(k_Path, 64);
        if (!hdrRes)
        {
            return std::unexpected(hdrRes.error());
        }
        if (!IsElfArchiveBytes(*hdrRes))
        {
            if (auto ok = ValidateInputObjectsMachine({input}, expectedMachine); !ok)
            {
                return std::unexpected(ok.error());
            }
            flattened.push_back(input);
            continue;
        }
        auto full = TryReadWholeFile(k_Path);
        if (!full)
        {
            return std::unexpected("cannot read archive '" + input + "': " + full.error());
        }
        if (auto ok = ValidateArchiveMachine(*full, expectedMachine, input, true); !ok)
        {
            return std::unexpected(ok.error());
        }
        auto membersRes = InspectElfArchiveMembers(*full);
        if (!membersRes)
        {
            return std::unexpected("archive '" + input + "': " + membersRes.error());
        }
        if (extractDir.empty())
        {
            return std::unexpected("cannot flatten archive '" + input + "': no staging extraction directory");
        }
        if (!dirCreated)
        {
            std::error_code ec;
            Fs::create_directories(extractDir, ec);
            if (ec)
            {
                return std::unexpected("cannot create archive flatten directory '" + extractDir.string() +
                                       "': " + ec.message());
            }
            dirCreated = true;
        }
        for (const auto& member : *membersRes)
        {
            std::string leaf = std::to_string(extractedCount++) + "-";
            for (const char k_C : member.m_Name)
            {
                const bool k_Safe = (k_C >= 'A' && k_C <= 'Z') || (k_C >= 'a' && k_C <= 'z') ||
                                    (k_C >= '0' && k_C <= '9') || k_C == '.' || k_C == '_' || k_C == '-';
                leaf.push_back(k_Safe ? k_C : '_');
            }
            if (!leaf.ends_with(".o") && !leaf.ends_with(".bc"))
            {
                leaf += member.m_IsBitcode ? ".bc" : ".o";
            }
            const Fs::path k_Dest = extractDir / leaf;
            const std::string_view k_Payload = std::string_view(*full).substr(member.m_Offset, member.m_Size);
            if (auto wr = TryWriteWholeFile(k_Dest, k_Payload); !wr)
            {
                return std::unexpected("cannot write flattened member '" + member.m_Name + "' from '" + input +
                                       "': " + wr.error());
            }
            flattened.push_back(k_Dest.string());
        }
    }
    return flattened;
}

} // namespace Agni

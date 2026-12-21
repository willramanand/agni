#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "backend/x64/Bytes.hpp"
#include "backend/x64/Object.hpp"

namespace Agni::X64
{

namespace
{
auto CoffAlignFlag(uint32_t align) -> std::expected<uint32_t, std::string>
{
    const uint32_t k_A = std::max<uint32_t>(1, align);
    if (k_A > 8192)
    {
        return std::unexpected("COFF section alignment > 8192");
    }
    uint32_t p = 0;
    while ((uint32_t{1} << p) < k_A)
    {
        ++p;
    }
    return (p + 1U) << 20U;
}

} // namespace

auto ObjBuilder::EmitCoff(bool forceBigobj) const -> std::expected<std::string, std::string>
{
    // Regular COFF supports 16-bit section numbers up to 65279 (0xFEFF); emit
    // COFF BigObj (ANON_OBJECT_HEADER_BIGOBJ + 20-byte IMAGE_SYMBOL_EX) when
    // exceeded.
    const bool k_Bigobj = forceBigobj || m_Sections.size() > 65279U;
    // Collect unique external (undefined) symbols in deterministic order of first
    // reference.
    std::vector<std::string> externs;
    std::unordered_map<std::string, uint32_t> externSeen;
    for (const auto& sec : m_Sections)
    {
        for (const auto& rel : sec.m_Relocs)
        {
            if (rel.m_SectionTarget >= 0)
            {
                continue;
            }
            if (!m_DefinedByName.contains(rel.m_Symbol) && !externSeen.contains(rel.m_Symbol))
            {
                externSeen.emplace(rel.m_Symbol, static_cast<uint32_t>(externs.size()));
                externs.push_back(rel.m_Symbol);
            }
        }
    }

    // Build COFF string table (starts with 4-byte total size).
    std::vector<uint8_t> strtab(4, 0);
    auto internStr = [&](const std::string& s) -> uint32_t
    {
        const auto k_Off = static_cast<uint32_t>(strtab.size());
        strtab.insert(strtab.end(), s.begin(), s.end());
        strtab.push_back(0);
        return k_Off;
    };

    // Pre-encode section names (<= 8 chars inline, else "/<decimal offset>").
    std::vector<std::array<char, 8>> secShortNames(m_Sections.size());
    for (size_t i = 0; i < m_Sections.size(); ++i)
    {
        secShortNames[i].fill('\0');
        const std::string& nm = m_Sections[i].m_Name;
        if (nm.size() <= 8)
        {
            std::memcpy(secShortNames[i].data(), nm.data(), nm.size());
        }
        else if (nm.starts_with(".text$") && strtab.size() + nm.size() + 1 > 9999999U)
        {
            std::memcpy(secShortNames[i].data(), ".text", 5);
        }
        else
        {
            const uint32_t k_Off = internStr(nm);
            const std::string k_Ref = "/" + std::to_string(k_Off);
            if (k_Ref.size() > 8)
            {
                return std::unexpected("COFF string table too large for long section name");
            }
            std::memcpy(secShortNames[i].data(), k_Ref.data(), k_Ref.size());
        }
    }

    // Build COFF symbol table records (18 bytes regular, 20 bytes BigObj):
    //   1. Section symbols (1 entry + 1 aux entry per section)
    //   2. Defined symbols (1 entry each)
    //   3. Undefined external symbols (1 entry each)
    std::vector<uint8_t> symtab;
    std::unordered_map<std::string, uint32_t> symIndex;
    uint32_t symCount = 0;

    const auto k_PushSym = [&](const std::string& name, uint32_t value, int32_t secNum, uint16_t type, uint8_t sclass,
                               uint8_t naux) -> uint32_t
    {
        const uint32_t k_Idx = symCount++;
        if (name.size() <= 8)
        {
            for (size_t i = 0; i < 8; ++i)
            {
                symtab.push_back(i < name.size() ? static_cast<uint8_t>(name[i]) : 0);
            }
        }
        else
        {
            AppendLe32(symtab, 0);
            AppendLe32(symtab, internStr(name));
        }
        AppendLe32(symtab, value);
        if (k_Bigobj)
        {
            AppendLe32(symtab, static_cast<uint32_t>(secNum));
        }
        else
        {
            AppendLe16(symtab, static_cast<uint16_t>(secNum));
        }
        AppendLe16(symtab, type);
        symtab.push_back(sclass);
        symtab.push_back(naux);
        return k_Idx;
    };

    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        const auto& sec = m_Sections[s];
        const uint32_t k_RawSize =
            sec.m_Kind == ObjSectionKind::Bss ? sec.m_BssSize : static_cast<uint32_t>(sec.m_Data.size());
        k_PushSym(sec.m_Name, 0, static_cast<int32_t>(s + 1), 0, 3 /* STATIC */, 1);
        // Aux section definition (18 bytes regular, 20 bytes BigObj)
        AppendLe32(symtab, k_RawSize);
        AppendLe16(symtab, static_cast<uint16_t>(std::min<size_t>(sec.m_Relocs.size(), 0xFFFFU)));
        AppendLe16(symtab, 0); // NumberOfLinenumbers
        AppendLe32(symtab, 0); // CheckSum
        AppendLe16(symtab, static_cast<uint16_t>(sec.m_AssociativeSection & 0xFFFFU));
        const uint8_t k_Sel = sec.m_AssociativeSection != 0 ? 5U /* IMAGE_COMDAT_SELECT_ASSOCIATIVE */
                              : sec.m_CoffComdatSelect != 0 ? sec.m_CoffComdatSelect
                              : sec.m_IsComdat              ? 2U /* IMAGE_COMDAT_SELECT_ANY */
                                                            : 0U;
        symtab.push_back(k_Sel);
        symtab.push_back(0); // bReserved
        if (k_Bigobj)
        {
            AppendLe16(symtab, static_cast<uint16_t>(sec.m_AssociativeSection >> 16U));
            AppendLe16(symtab, 0); // rgbReserved[2]
        }
        else
        {
            symtab.push_back(0);
            symtab.push_back(0);
        }
        ++symCount;
    }

    for (const auto& def : m_Symbols)
    {
        const uint8_t k_Sclass = def.m_Linkage == ObjLinkage::Local ? 3 : 2;
        const uint16_t k_Type = def.m_IsFunction ? 0x20U : 0U;
        const uint32_t k_Idx =
            k_PushSym(def.m_Name, def.m_Offset, static_cast<int32_t>(def.m_Section + 1), k_Type, k_Sclass, 0);
        symIndex.emplace(def.m_Name, k_Idx);
    }

    for (const auto& ext : externs)
    {
        const uint32_t k_Idx = k_PushSym(ext, 0, 0, 0, 2 /* EXTERNAL */, 0);
        symIndex.emplace(ext, k_Idx);
    }

    PatchLe32(strtab, 0, static_cast<uint32_t>(strtab.size()));

    // Prepare per-section raw data (with COFF inline addends applied) and
    // relocation bytes.
    std::vector<std::vector<uint8_t>> secRaw(m_Sections.size());
    std::vector<std::vector<uint8_t>> secRelBytes(m_Sections.size());
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        const auto& sec = m_Sections[s];
        secRaw[s] = sec.m_Data;
        if (!sec.m_Relocs.empty())
        {
            const bool k_Ovfl = sec.m_Relocs.size() >= 0xFFFFU;
            if (k_Ovfl)
            {
                // IMAGE_SCN_LNK_NRELOC_OVFL sentinel record
                AppendLe32(secRelBytes[s], static_cast<uint32_t>(sec.m_Relocs.size() + 1));
                AppendLe32(secRelBytes[s], 0);
                AppendLe16(secRelBytes[s], 0);
            }
            for (const auto& rel : sec.m_Relocs)
            {
                const uint32_t k_TargetIdx = rel.m_SectionTarget >= 0 ? static_cast<uint32_t>(rel.m_SectionTarget) * 2U
                                                                      : symIndex.at(rel.m_Symbol);
                uint16_t rtype = 0;
                if (rel.m_Kind == ObjRelocKind::Addr64)
                {
                    rtype = 0x0001U; // IMAGE_REL_AMD64_ADDR64
                    if (rel.m_Addend != 0)
                    {
                        const uint64_t k_Val = static_cast<uint64_t>(rel.m_Addend);
                        for (unsigned b = 0; b < 8; ++b)
                        {
                            secRaw[s][rel.m_Offset + b] = static_cast<uint8_t>((k_Val >> (b * 8U)) & 0xFFU);
                        }
                    }
                }
                else if (rel.m_Kind == ObjRelocKind::Addr32Nb)
                {
                    rtype = 0x0003U; // IMAGE_REL_AMD64_ADDR32NB
                    if (rel.m_Addend < std::numeric_limits<int32_t>::min() ||
                        rel.m_Addend > std::numeric_limits<int32_t>::max())
                    {
                        return std::unexpected("COFF ADDR32NB addend out of int32 range");
                    }
                    if (rel.m_Addend != 0)
                    {
                        PatchLe32(secRaw[s], rel.m_Offset, static_cast<uint32_t>(static_cast<int32_t>(rel.m_Addend)));
                    }
                }
                else if (rel.m_Kind == ObjRelocKind::CoffSection)
                {
                    rtype = 0x000AU; // IMAGE_REL_AMD64_SECTION
                }
                else if (rel.m_Kind == ObjRelocKind::CoffSecRel)
                {
                    rtype = 0x000BU; // IMAGE_REL_AMD64_SECREL
                    if (rel.m_Addend < std::numeric_limits<int32_t>::min() ||
                        rel.m_Addend > std::numeric_limits<int32_t>::max())
                    {
                        return std::unexpected("COFF SECREL addend out of int32 range");
                    }
                    if (rel.m_Addend != 0)
                    {
                        PatchLe32(secRaw[s], rel.m_Offset, static_cast<uint32_t>(static_cast<int32_t>(rel.m_Addend)));
                    }
                }
                else if (rel.m_Kind == ObjRelocKind::GotPcRel || rel.m_Kind == ObjRelocKind::Elf32)
                {
                    return std::unexpected("ELF-only relocation in COFF object");
                }
                else
                {
                    rtype = 0x0004U; // IMAGE_REL_AMD64_REL32
                    if (rel.m_Addend < std::numeric_limits<int32_t>::min() ||
                        rel.m_Addend > std::numeric_limits<int32_t>::max())
                    {
                        return std::unexpected("COFF REL32 addend out of int32 range");
                    }
                    if (rel.m_Addend != 0)
                    {
                        PatchLe32(secRaw[s], rel.m_Offset, static_cast<uint32_t>(static_cast<int32_t>(rel.m_Addend)));
                    }
                }
                AppendLe32(secRelBytes[s], rel.m_Offset);
                AppendLe32(secRelBytes[s], k_TargetIdx);
                AppendLe16(secRelBytes[s], rtype);
            }
        }
    }

    // Compute file offsets deterministically.
    const uint32_t k_HeaderSize = (k_Bigobj ? 56U : 20U) + static_cast<uint32_t>(m_Sections.size()) * 40U;
    uint32_t cursor = k_HeaderSize;
    std::vector<uint32_t> rawOffsets(m_Sections.size(), 0);
    std::vector<uint32_t> relOffsets(m_Sections.size(), 0);
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        if (m_Sections[s].m_Kind != ObjSectionKind::Bss && !secRaw[s].empty())
        {
            cursor = static_cast<uint32_t>(RoundUpU64(cursor, 4));
            rawOffsets[s] = cursor;
            cursor += static_cast<uint32_t>(secRaw[s].size());
        }
        if (!secRelBytes[s].empty())
        {
            cursor = static_cast<uint32_t>(RoundUpU64(cursor, 4));
            relOffsets[s] = cursor;
            cursor += static_cast<uint32_t>(secRelBytes[s].size());
        }
    }
    cursor = static_cast<uint32_t>(RoundUpU64(cursor, 4));
    const uint32_t k_SymOffset = cursor;

    std::vector<uint8_t> out;
    out.reserve(k_SymOffset + symtab.size() + strtab.size());

    if (k_Bigobj)
    {
        // ANON_OBJECT_HEADER_BIGOBJ (56 bytes)
        static constexpr uint8_t k_BigObjClassId[16] = {
            0xC7, 0xA1, 0xBA, 0xD1, 0xEE, 0xBA, 0xA9, 0x4B, 0xAF, 0x20, 0xFA, 0xF6, 0x6A, 0xA4, 0xDC, 0xB8,
        };
        AppendLe16(out, 0x0000U); // Sig1 = IMAGE_FILE_MACHINE_UNKNOWN
        AppendLe16(out, 0xFFFFU); // Sig2 = 0xFFFF
        AppendLe16(out, 2U);      // Version = 2
        AppendLe16(out, 0x8664U); // Machine = IMAGE_FILE_MACHINE_AMD64
        AppendLe32(out, 0U);      // TimeDateStamp = 0 (deterministic)
        out.insert(out.end(), std::begin(k_BigObjClassId), std::end(k_BigObjClassId));
        AppendLe32(out, 0U); // SizeOfData
        AppendLe32(out, 0U); // Flags
        AppendLe32(out, 0U); // MetaDataSize
        AppendLe32(out, 0U); // MetaDataOffset
        AppendLe32(out, static_cast<uint32_t>(m_Sections.size()));
        AppendLe32(out, k_SymOffset);
        AppendLe32(out, symCount);
    }
    else
    {
        // COFF Header (20 bytes)
        AppendLe16(out, 0x8664U); // IMAGE_FILE_MACHINE_AMD64
        AppendLe16(out, static_cast<uint16_t>(m_Sections.size()));
        AppendLe32(out, 0); // TimeDateStamp = 0 (deterministic)
        AppendLe32(out, k_SymOffset);
        AppendLe32(out, symCount);
        AppendLe16(out, 0); // SizeOfOptionalHeader
        AppendLe16(out, 0); // Characteristics
    }

    // Section Headers (40 bytes each)
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        const auto& sec = m_Sections[s];
        out.insert(out.end(), secShortNames[s].begin(), secShortNames[s].end());
        AppendLe32(out, 0); // VirtualSize
        AppendLe32(out, 0); // VirtualAddress
        const uint32_t k_RawSize =
            sec.m_Kind == ObjSectionKind::Bss ? sec.m_BssSize : static_cast<uint32_t>(secRaw[s].size());
        AppendLe32(out, k_RawSize);
        AppendLe32(out, rawOffsets[s]);
        AppendLe32(out, relOffsets[s]);
        AppendLe32(out, 0); // PointerToLinenumbers
        const bool k_Ovfl = sec.m_Relocs.size() >= 0xFFFFU;
        AppendLe16(out, k_Ovfl ? uint16_t{0xFFFFU} : static_cast<uint16_t>(sec.m_Relocs.size()));
        AppendLe16(out, 0); // NumberOfLinenumbers
        const auto k_AlignFlag = CoffAlignFlag(sec.m_Align);
        if (!k_AlignFlag)
        {
            return std::unexpected(k_AlignFlag.error());
        }
        uint32_t flags = *k_AlignFlag;
        switch (sec.m_Kind)
        {
        case ObjSectionKind::Text:
            flags |= 0x00000020U | 0x20000000U | 0x40000000U; // CODE | EXEC | READ
            break;
        case ObjSectionKind::RData:
            flags |= 0x00000040U | 0x40000000U; // INIT_DATA | READ
            break;
        case ObjSectionKind::Data:
            flags |= 0x00000040U | 0x40000000U | 0x80000000U; // INIT_DATA | READ | WRITE
            break;
        case ObjSectionKind::Bss:
            flags |= 0x00000080U | 0x40000000U | 0x80000000U; // UNINIT_DATA | READ | WRITE
            break;
        case ObjSectionKind::Debug:
            flags |= 0x00000040U | 0x02000000U | 0x40000000U; // INIT_DATA | DISCARDABLE | READ
            break;
        }
        if (sec.m_IsComdat || sec.m_AssociativeSection != 0)
        {
            flags |= 0x00001000U; // IMAGE_SCN_LNK_COMDAT
        }
        if (k_Ovfl)
        {
            flags |= 0x01000000U; // IMAGE_SCN_LNK_NRELOC_OVFL
        }
        AppendLe32(out, flags);
    }

    // Section payloads and relocations
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        if (rawOffsets[s] != 0)
        {
            out.resize(rawOffsets[s], 0);
            out.insert(out.end(), secRaw[s].begin(), secRaw[s].end());
        }
        if (relOffsets[s] != 0)
        {
            out.resize(relOffsets[s], 0);
            out.insert(out.end(), secRelBytes[s].begin(), secRelBytes[s].end());
        }
    }

    out.resize(k_SymOffset, 0);
    out.insert(out.end(), symtab.begin(), symtab.end());
    out.insert(out.end(), strtab.begin(), strtab.end());
    std::string bytes(out.size(), '\0');
    if (!out.empty())
    {
        std::memcpy(bytes.data(), out.data(), out.size());
    }
    return bytes;
}

} // namespace Agni::X64

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/x64/Bytes.hpp"
#include "backend/x64/Object.hpp"

namespace Agni::X64
{

auto ObjBuilder::EmitElf64() const -> std::expected<std::string, std::string>
{
    // Map COFF-style section names to ELF64 names.
    // Any RData section containing relocations is emitted into `.data.rel.ro`
    // (SHF_WRITE) so `ld.lld -pie` never rejects it as a TEXTREL in read-only
    // `.rodata`.
    const auto k_ElfSecName = [](const ObjSection& sec) -> std::string
    {
        if (sec.m_Kind == ObjSectionKind::RData && !sec.m_Relocs.empty())
        {
            if (sec.m_Name == ".rdata" || sec.m_Name == ".rdata$rel")
            {
                return ".data.rel.ro";
            }
            if (sec.m_Name.starts_with(".rdata$"))
            {
                return ".data.rel.ro." + sec.m_Name.substr(7);
            }
            return ".data.rel.ro." + sec.m_Name;
        }
        if (sec.m_Name == ".rdata")
        {
            return ".rodata";
        }
        if (sec.m_Name.starts_with(".rdata$"))
        {
            return ".rodata." + sec.m_Name.substr(7);
        }
        if (sec.m_Name.starts_with(".text$"))
        {
            return ".text." + sec.m_Name.substr(6);
        }
        return sec.m_Name;
    };

    // Collect unique external (undefined) symbols in deterministic order.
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

    struct ElfSec
    {
        std::string m_Name;
        uint32_t m_Type = 0;
        uint64_t m_Flags = 0;
        uint32_t m_Link = 0;
        uint32_t m_Info = 0;
        uint64_t m_Align = 1;
        uint64_t m_Entsize = 0;
        std::vector<uint8_t> m_Data;
        uint64_t m_NobitsSize = 0;
        uint32_t m_NameOff = 0;
        uint64_t m_FileOff = 0;
    };

    std::vector<ElfSec> elfSecs;
    elfSecs.push_back(ElfSec{}); // section 0: SHT_NULL

    // First assign indices to SHT_GROUP sections (for COMDATs) so they precede
    // members, as required by ELF tooling.
    std::vector<uint32_t> comdatGroupIdx(m_Sections.size(), 0);
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        if (m_Sections[s].m_IsComdat)
        {
            comdatGroupIdx[s] = static_cast<uint32_t>(elfSecs.size());
            ElfSec grp;
            grp.m_Name = ".group";
            grp.m_Type = 17U; // SHT_GROUP
            grp.m_Align = 4;
            grp.m_Entsize = 4;
            elfSecs.push_back(std::move(grp));
        }
    }

    // Content sections
    std::vector<uint32_t> objToElfSec(m_Sections.size(), 0);
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        const auto& sec = m_Sections[s];
        objToElfSec[s] = static_cast<uint32_t>(elfSecs.size());
        ElfSec es;
        es.m_Name = k_ElfSecName(sec);
        es.m_Align = std::max<uint32_t>(1, sec.m_Align);
        switch (sec.m_Kind)
        {
        case ObjSectionKind::Text:
            es.m_Type = 1U;           // SHT_PROGBITS
            es.m_Flags = 0x2U | 0x4U; // SHF_ALLOC | SHF_EXECINSTR
            es.m_Data = sec.m_Data;
            break;
        case ObjSectionKind::RData:
            es.m_Type = 1U;
            // Relocated read-only data goes in `.data.rel.ro` with SHF_WRITE for
            // PIE safety.
            es.m_Flags = sec.m_Relocs.empty() ? 0x2U /* SHF_ALLOC */
                                              : (0x2U | 0x1U) /* SHF_ALLOC | SHF_WRITE */;
            es.m_Data = sec.m_Data;
            break;
        case ObjSectionKind::Data:
            es.m_Type = 1U;
            es.m_Flags = 0x2U | 0x1U; // SHF_ALLOC | SHF_WRITE
            es.m_Data = sec.m_Data;
            break;
        case ObjSectionKind::Bss:
            es.m_Type = 8U; // SHT_NOBITS
            es.m_Flags = 0x2U | 0x1U;
            es.m_NobitsSize = sec.m_BssSize;
            break;
        case ObjSectionKind::Debug:
            es.m_Type = 1U; // SHT_PROGBITS
            es.m_Flags = 0; // non-alloc debug section
            es.m_Data = sec.m_Data;
            break;
        }
        if (sec.m_IsComdat)
        {
            es.m_Flags |= 0x200U; // SHF_GROUP
        }
        elfSecs.push_back(std::move(es));
    }

    // .note.GNU-stack (non-executable stack)
    {
        ElfSec note;
        note.m_Name = ".note.GNU-stack";
        note.m_Type = 1U; // SHT_PROGBITS
        note.m_Flags = 0;
        note.m_Align = 1;
        elfSecs.push_back(std::move(note));
    }

    // Build .strtab and .symtab (ALL locals first, then globals/weaks/externs!).
    std::vector<uint8_t> strtab(1, 0);
    const auto k_AddStr = [&](const std::string& s) -> uint32_t
    {
        if (s.empty())
        {
            return 0;
        }
        const auto k_Off = static_cast<uint32_t>(strtab.size());
        strtab.insert(strtab.end(), s.begin(), s.end());
        strtab.push_back(0);
        return k_Off;
    };

    std::vector<uint8_t> symtab;
    std::vector<uint32_t> symShndx;
    bool needSymtabShndx = false;
    uint32_t symCount = 0;
    const auto k_PushElfSym = [&](uint32_t stName, uint8_t bind, uint8_t type, uint8_t vis, uint32_t shndx,
                                  uint64_t value, uint64_t size) -> uint32_t
    {
        const uint32_t k_Idx = symCount++;
        symShndx.push_back(shndx >= 0xFF00U ? shndx : 0U);
        uint16_t shortShndx = 0;
        if (shndx >= 0xFF00U)
        {
            shortShndx = 0xFFFFU; // SHN_XINDEX
            needSymtabShndx = true;
        }
        else
        {
            shortShndx = static_cast<uint16_t>(shndx);
        }
        AppendLe32(symtab, stName);
        symtab.push_back(
            static_cast<uint8_t>((static_cast<unsigned>(bind) << 4U) | (static_cast<unsigned>(type) & 0xFU)));
        symtab.push_back(vis);
        AppendLe16(symtab, shortShndx);
        AppendLe64(symtab, value);
        AppendLe64(symtab, size);
        return k_Idx;
    };

    // Symbol 0: STN_UNDEF
    k_PushElfSym(0, 0, 0, 0, 0, 0, 0);

    std::unordered_map<std::string, uint32_t> symIndex;
    std::vector<uint32_t> secSymIdx(m_Sections.size(), 0);
    // Local section symbols
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        secSymIdx[s] = k_PushElfSym(0, 0 /* LOCAL */, 3 /* STT_SECTION */, 0, objToElfSec[s], 0, 0);
    }
    // Local defined symbols
    for (const auto& def : m_Symbols)
    {
        if (def.m_Linkage != ObjLinkage::Local)
        {
            continue;
        }
        const uint8_t k_Stype = def.m_IsFunction ? 2U /* STT_FUNC */ : 1U /* STT_OBJECT */;
        const uint32_t k_Idx = k_PushElfSym(k_AddStr(def.m_Name), 0 /* LOCAL */, k_Stype, 0, objToElfSec[def.m_Section],
                                            def.m_Offset, def.m_Size);
        symIndex.emplace(def.m_Name, k_Idx);
    }
    const uint32_t k_FirstNonLocal = symCount;
    // Global / hidden / weak defined symbols
    for (const auto& def : m_Symbols)
    {
        if (def.m_Linkage == ObjLinkage::Local)
        {
            continue;
        }
        const uint8_t k_Bind = def.m_Linkage == ObjLinkage::LinkOnceOdr ? 2U /* STB_WEAK */
                                                                        : 1U /* STB_GLOBAL */;
        const uint8_t k_Vis = (def.m_Linkage == ObjLinkage::Hidden || def.m_Linkage == ObjLinkage::LinkOnceOdr)
                                  ? 2U /* STV_HIDDEN */
                                  : 0U /* STV_DEFAULT */;
        const uint8_t k_Stype = def.m_IsFunction ? 2U : 1U;
        const uint32_t k_Idx = k_PushElfSym(k_AddStr(def.m_Name), k_Bind, k_Stype, k_Vis, objToElfSec[def.m_Section],
                                            def.m_Offset, def.m_Size);
        symIndex.emplace(def.m_Name, k_Idx);
    }
    // Undefined external symbols
    for (const auto& ext : externs)
    {
        const uint32_t k_Idx =
            k_PushElfSym(k_AddStr(ext), 1U /* STB_GLOBAL */, 0 /* NOTYPE */, 0, 0 /* SHN_UNDEF */, 0, 0);
        symIndex.emplace(ext, k_Idx);
    }

    const uint32_t k_SymtabIdx = static_cast<uint32_t>(elfSecs.size());
    {
        ElfSec st;
        st.m_Name = ".symtab";
        st.m_Type = 2U; // SHT_SYMTAB
        st.m_Link = k_SymtabIdx + 1;
        st.m_Info = k_FirstNonLocal;
        st.m_Align = 8;
        st.m_Entsize = 24;
        st.m_Data = std::move(symtab);
        elfSecs.push_back(std::move(st));
    }
    {
        ElfSec str;
        str.m_Name = ".strtab";
        str.m_Type = 3U; // SHT_STRTAB
        str.m_Align = 1;
        str.m_Data = std::move(strtab);
        elfSecs.push_back(std::move(str));
    }
    if (needSymtabShndx)
    {
        ElfSec shx;
        shx.m_Name = ".symtab_shndx";
        shx.m_Type = 18U; // SHT_SYMTAB_SHNDX
        shx.m_Link = k_SymtabIdx;
        shx.m_Align = 4;
        shx.m_Entsize = 4;
        for (const uint32_t k_Sh : symShndx)
        {
            AppendLe32(shx.m_Data, k_Sh);
        }
        elfSecs.push_back(std::move(shx));
    }

    // Fill SHT_GROUP data now that symtab_idx and sym_index are known.
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        if (!m_Sections[s].m_IsComdat)
        {
            continue;
        }
        auto& grp = elfSecs[comdatGroupIdx[s]];
        grp.m_Link = k_SymtabIdx;
        grp.m_Info = symIndex.at(m_Sections[s].m_ComdatSymbol);
        AppendLe32(grp.m_Data, 1U); // GRP_COMDAT
        AppendLe32(grp.m_Data, objToElfSec[s]);
    }

    // Add .rela.<sec> sections for sections with relocations.
    for (size_t s = 0; s < m_Sections.size(); ++s)
    {
        const auto& sec = m_Sections[s];
        if (sec.m_Relocs.empty())
        {
            continue;
        }
        ElfSec rela;
        rela.m_Name = ".rela" + k_ElfSecName(sec);
        rela.m_Type = 4U;     // SHT_RELA
        rela.m_Flags = 0x40U; // SHF_INFO_LINK
        if (sec.m_IsComdat)
        {
            rela.m_Flags |= 0x200U; // SHF_GROUP
        }
        rela.m_Link = k_SymtabIdx;
        rela.m_Info = objToElfSec[s];
        rela.m_Align = 8;
        rela.m_Entsize = 24;
        for (const auto& rel : sec.m_Relocs)
        {
            const uint32_t k_Sidx = rel.m_SectionTarget >= 0 ? secSymIdx[static_cast<size_t>(rel.m_SectionTarget)]
                                                             : symIndex.at(rel.m_Symbol);
            uint32_t rtype = 0;
            int64_t raddend = rel.m_Addend;
            switch (rel.m_Kind)
            {
            case ObjRelocKind::Addr64:
                rtype = 1U; // R_X86_64_64
                break;
            case ObjRelocKind::Rel32Data:
                rtype = 2U; // R_X86_64_PC32
                raddend -= 4;
                break;
            case ObjRelocKind::Rel32Call:
                rtype = 4U; // R_X86_64_PLT32
                raddend -= 4;
                break;
            case ObjRelocKind::Elf32:
                rtype = 10U; // R_X86_64_32
                break;
            case ObjRelocKind::GotPcRel:
                rtype = 42U; // R_X86_64_REX_GOTPCRELX
                raddend -= 4;
                break;
            case ObjRelocKind::Addr32Nb:
            case ObjRelocKind::CoffSection:
            case ObjRelocKind::CoffSecRel:
                return std::unexpected("COFF-only relocation in ELF64 object");
            }
            AppendLe64(rela.m_Data, rel.m_Offset);
            AppendLe64(rela.m_Data, (static_cast<uint64_t>(k_Sidx) << 32U) | rtype);
            AppendLe64(rela.m_Data, static_cast<uint64_t>(raddend));
        }
        const uint32_t k_RelaIdx = static_cast<uint32_t>(elfSecs.size());
        elfSecs.push_back(std::move(rela));
        if (sec.m_IsComdat)
        {
            AppendLe32(elfSecs[comdatGroupIdx[s]].m_Data, k_RelaIdx);
        }
    }

    // Emit DWARF `.eh_frame` (1 CIE + 1 FDE per defined function) and
    // `.rela.eh_frame` for Linux stack unwinding / backtraces across our uniform
    // `push rbp; mov rbp, rsp` frames.
    std::vector<const ObjSymbolDef*> ehFuncs;
    for (const auto& def : m_Symbols)
    {
        if (def.m_IsFunction && def.m_Size > 0)
        {
            ehFuncs.push_back(&def);
        }
    }
    if (!ehFuncs.empty())
    {
        ElfSec eh;
        eh.m_Name = ".eh_frame";
        eh.m_Type = 1U;    // SHT_PROGBITS
        eh.m_Flags = 0x2U; // SHF_ALLOC
        eh.m_Align = 8;

        // CIE (24 bytes, 8-byte aligned):
        //   length=20, CIE_id=0, version=1, aug="zR\0", code_align=1, data_align=-8
        //   (0x78), ret_reg=RIP(16), aug_len=1,
        //   FDE_enc=DW_EH_PE_pcrel|DW_EH_PE_sdata4 (0x1B), DW_CFA_def_cfa RSP(7)+8,
        //   DW_CFA_offset RIP(16) at -8, 2x DW_CFA_nop.
        static constexpr uint8_t k_Cie[24] = {
            0x14, 0x00, 0x00, 0x00, // length = 20
            0x00, 0x00, 0x00, 0x00, // CIE_id = 0
            0x01,                   // version = 1
            'z',  'R',  0x00,       // augmentation "zR"
            0x01,                   // code_alignment_factor = 1
            0x78,                   // data_alignment_factor = -8 (SLEB128)
            0x10,                   // return_address_register = 16 (RIP)
            0x01,                   // augmentation_data_length = 1
            0x1B,                   // DW_EH_PE_pcrel | DW_EH_PE_sdata4
            0x0C, 0x07, 0x08,       // DW_CFA_def_cfa RSP(7), 8
            0x90, 0x01,             // DW_CFA_offset RIP(16), 1 (* -8 = -8)
            0x00, 0x00,             // DW_CFA_nop padding
        };
        eh.m_Data.insert(eh.m_Data.end(), std::begin(k_Cie), std::end(k_Cie));

        ElfSec ehRela;
        ehRela.m_Name = ".rela.eh_frame";
        ehRela.m_Type = 4U;     // SHT_RELA
        ehRela.m_Flags = 0x40U; // SHF_INFO_LINK
        ehRela.m_Link = k_SymtabIdx;
        ehRela.m_Align = 8;
        ehRela.m_Entsize = 24;

        for (const ObjSymbolDef* fn : ehFuncs)
        {
            const uint32_t k_FdeOff = static_cast<uint32_t>(eh.m_Data.size());
            // FDE (32 bytes, 8-byte aligned): length = 28
            AppendLe32(eh.m_Data, 28U);
            AppendLe32(eh.m_Data,
                       k_FdeOff + 4U);         // CIE_pointer (relative back to offset 0)
            AppendLe32(eh.m_Data, 0U);         // pc_begin (relocated via R_X86_64_PC32)
            AppendLe32(eh.m_Data, fn->m_Size); // pc_range
            eh.m_Data.push_back(0x00U);        // augmentation_data_length = 0
            if (fn->m_Size >= 4U)
            {
                // Uniform SysV prologue: `push rbp` (1B), `mov rbp, rsp` (3B)
                static constexpr uint8_t k_FdeOps[15] = {
                    0x41,                                     // DW_CFA_advance_loc(1)
                    0x0E, 0x10,                               // DW_CFA_def_cfa_offset(16)
                    0x86, 0x02,                               // DW_CFA_offset(RBP=6, 2 * -8 = -16)
                    0x43,                                     // DW_CFA_advance_loc(3)
                    0x0D, 0x06,                               // DW_CFA_def_cfa_register(RBP=6)
                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // DW_CFA_nop padding
                };
                eh.m_Data.insert(eh.m_Data.end(), std::begin(k_FdeOps), std::end(k_FdeOps));
            }
            else
            {
                eh.m_Data.insert(eh.m_Data.end(), 15U, 0x00U);
            }

            // R_X86_64_PC32 at `fde_off + 8` referencing the text section symbol +
            // fn->offset (DW_EH_PE_pcrel is relative to the relocation address P
            // itself, so addend = fn->offset).
            const uint32_t k_TargetSidx = secSymIdx[fn->m_Section];
            AppendLe64(ehRela.m_Data, static_cast<uint64_t>(k_FdeOff) + 8ULL);
            AppendLe64(ehRela.m_Data, (static_cast<uint64_t>(k_TargetSidx) << 32U) | 2U /* R_X86_64_PC32 */);
            AppendLe64(ehRela.m_Data, static_cast<uint64_t>(fn->m_Offset));
        }

        const uint32_t k_EhIdx = static_cast<uint32_t>(elfSecs.size());
        elfSecs.push_back(std::move(eh));
        ehRela.m_Info = k_EhIdx;
        elfSecs.push_back(std::move(ehRela));
    }

    // .shstrtab
    const uint32_t k_ShstrtabIdx = static_cast<uint32_t>(elfSecs.size());
    {
        ElfSec shs;
        shs.m_Name = ".shstrtab";
        shs.m_Type = 3U; // SHT_STRTAB
        shs.m_Align = 1;
        elfSecs.push_back(std::move(shs));
    }
    std::vector<uint8_t> shstr(1, 0);
    for (size_t i = 1; i < elfSecs.size(); ++i)
    {
        elfSecs[i].m_NameOff = static_cast<uint32_t>(shstr.size());
        shstr.insert(shstr.end(), elfSecs[i].m_Name.begin(), elfSecs[i].m_Name.end());
        shstr.push_back(0);
    }
    elfSecs[k_ShstrtabIdx].m_Data = std::move(shstr);
    const bool k_ExtShnum = elfSecs.size() >= 0xFF00U;
    const bool k_ExtShstrndx = k_ShstrtabIdx >= 0xFF00U;
    if (k_ExtShnum)
    {
        elfSecs[0].m_NobitsSize = elfSecs.size();
    }
    if (k_ExtShstrndx)
    {
        elfSecs[0].m_Link = k_ShstrtabIdx;
    }

    // Layout file bytes: ELF64 header (64 bytes), then section payloads, then
    // section headers.
    uint64_t cursor = 64;
    for (size_t i = 1; i < elfSecs.size(); ++i)
    {
        if (elfSecs[i].m_Type == 8U)
        { // SHT_NOBITS
            elfSecs[i].m_FileOff = cursor;
        }
        else
        {
            cursor = RoundUpU64(cursor, std::max<uint64_t>(1, elfSecs[i].m_Align));
            elfSecs[i].m_FileOff = cursor;
            cursor += elfSecs[i].m_Data.size();
        }
    }
    cursor = RoundUpU64(cursor, 8);
    const uint64_t k_Shoff = cursor;

    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(k_Shoff + elfSecs.size() * 64));

    // ELF64 Header (64 bytes)
    const uint8_t k_EIdent[16] = {0x7F, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    out.insert(out.end(), std::begin(k_EIdent), std::end(k_EIdent));
    AppendLe16(out, 1U);  // ET_REL
    AppendLe16(out, 62U); // EM_X86_64
    AppendLe32(out, 1U);  // EV_CURRENT
    AppendLe64(out, 0);   // e_entry
    AppendLe64(out, 0);   // e_phoff
    AppendLe64(out, k_Shoff);
    AppendLe32(out, 0);  // e_flags
    AppendLe16(out, 64); // e_ehsize
    AppendLe16(out, 0);  // e_phentsize
    AppendLe16(out, 0);  // e_phnum
    AppendLe16(out, 64); // e_shentsize
    AppendLe16(out, k_ExtShnum ? uint16_t{0} : static_cast<uint16_t>(elfSecs.size()));
    AppendLe16(out, k_ExtShstrndx ? uint16_t{0xFFFFU} : static_cast<uint16_t>(k_ShstrtabIdx));

    // Section contents
    for (size_t i = 1; i < elfSecs.size(); ++i)
    {
        if (elfSecs[i].m_Type != 8U && !elfSecs[i].m_Data.empty())
        {
            out.resize(static_cast<size_t>(elfSecs[i].m_FileOff), 0);
            out.insert(out.end(), elfSecs[i].m_Data.begin(), elfSecs[i].m_Data.end());
        }
    }

    // Section headers (64 bytes each)
    out.resize(static_cast<size_t>(k_Shoff), 0);
    for (size_t i = 0; i < elfSecs.size(); ++i)
    {
        const auto& es = elfSecs[i];
        AppendLe32(out, es.m_NameOff);
        AppendLe32(out, es.m_Type);
        AppendLe64(out, es.m_Flags);
        AppendLe64(out, 0); // sh_addr
        AppendLe64(out, es.m_FileOff);
        AppendLe64(out, (es.m_Type == 8U || i == 0) ? es.m_NobitsSize : es.m_Data.size());
        AppendLe32(out, es.m_Link);
        AppendLe32(out, es.m_Info);
        AppendLe64(out, es.m_Align);
        AppendLe64(out, es.m_Entsize);
    }

    std::string bytes(out.size(), '\0');
    if (!out.empty())
    {
        std::memcpy(bytes.data(), out.data(), out.size());
    }
    return bytes;
}

} // namespace Agni::X64

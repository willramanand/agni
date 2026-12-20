#include "backend/x64/object.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "backend/x64/bytes.h"
#include "backend/x64/unsupported.h"

namespace crux::x64 {

std::string ObjBuilder::EmitElf64() const {
    // Map COFF-style section names to ELF64 names.
    // Any RData section containing relocations is emitted into `.data.rel.ro` (SHF_WRITE)
    // so `ld.lld -pie` never rejects it as a TEXTREL in read-only `.rodata`.
    auto elf_sec_name = [](const ObjSection& sec) -> std::string {
        if (sec.kind == ObjSectionKind::kRData && !sec.relocs.empty()) {
            if (sec.name == ".rdata" || sec.name == ".rdata$rel") {
                return ".data.rel.ro";
            }
            if (sec.name.starts_with(".rdata$")) {
                return ".data.rel.ro." + sec.name.substr(7);
            }
            return ".data.rel.ro." + sec.name;
        }
        if (sec.name == ".rdata") {
            return ".rodata";
        }
        if (sec.name.starts_with(".rdata$")) {
            return ".rodata." + sec.name.substr(7);
        }
        if (sec.name.starts_with(".text$")) {
            return ".text." + sec.name.substr(6);
        }
        return sec.name;
    };

    // Collect unique external (undefined) symbols in deterministic order.
    std::vector<std::string> externs;
    std::unordered_map<std::string, uint32_t> extern_seen;
    for (const auto& sec : sections) {
        for (const auto& rel : sec.relocs) {
            if (rel.section_target >= 0) {
                continue;
            }
            if (!defined_by_name.contains(rel.symbol) && !extern_seen.contains(rel.symbol)) {
                extern_seen.emplace(rel.symbol, static_cast<uint32_t>(externs.size()));
                externs.push_back(rel.symbol);
            }
        }
    }

    struct ElfSec {
        std::string name;
        uint32_t type = 0;
        uint64_t flags = 0;
        uint32_t link = 0;
        uint32_t info = 0;
        uint64_t align = 1;
        uint64_t entsize = 0;
        std::vector<uint8_t> data;
        uint64_t nobits_size = 0;
        uint32_t name_off = 0;
        uint64_t file_off = 0;
    };

    std::vector<ElfSec> elf_secs;
    elf_secs.push_back(ElfSec{}); // section 0: SHT_NULL

    // First assign indices to SHT_GROUP sections (for COMDATs) so they precede members,
    // as required by ELF tooling.
    std::vector<uint32_t> comdat_group_idx(sections.size(), 0);
    for (size_t s = 0; s < sections.size(); ++s) {
        if (sections[s].is_comdat) {
            comdat_group_idx[s] = static_cast<uint32_t>(elf_secs.size());
            ElfSec grp;
            grp.name = ".group";
            grp.type = 17U; // SHT_GROUP
            grp.align = 4;
            grp.entsize = 4;
            elf_secs.push_back(std::move(grp));
        }
    }

    // Content sections
    std::vector<uint32_t> obj_to_elf_sec(sections.size(), 0);
    for (size_t s = 0; s < sections.size(); ++s) {
        const auto& sec = sections[s];
        obj_to_elf_sec[s] = static_cast<uint32_t>(elf_secs.size());
        ElfSec es;
        es.name = elf_sec_name(sec);
        es.align = std::max<uint32_t>(1, sec.align);
        switch (sec.kind) {
        case ObjSectionKind::kText:
            es.type = 1U;           // SHT_PROGBITS
            es.flags = 0x2U | 0x4U; // SHF_ALLOC | SHF_EXECINSTR
            es.data = sec.data;
            break;
        case ObjSectionKind::kRData:
            es.type = 1U;
            // Relocated read-only data goes in `.data.rel.ro` with SHF_WRITE for PIE safety.
            es.flags = sec.relocs.empty() ? 0x2U /* SHF_ALLOC */
                                          : (0x2U | 0x1U) /* SHF_ALLOC | SHF_WRITE */;
            es.data = sec.data;
            break;
        case ObjSectionKind::kData:
            es.type = 1U;
            es.flags = 0x2U | 0x1U; // SHF_ALLOC | SHF_WRITE
            es.data = sec.data;
            break;
        case ObjSectionKind::kBss:
            es.type = 8U; // SHT_NOBITS
            es.flags = 0x2U | 0x1U;
            es.nobits_size = sec.bss_size;
            break;
        case ObjSectionKind::kDebug:
            es.type = 1U; // SHT_PROGBITS
            es.flags = 0; // non-alloc debug section
            es.data = sec.data;
            break;
        }
        if (sec.is_comdat) {
            es.flags |= 0x200U; // SHF_GROUP
        }
        elf_secs.push_back(std::move(es));
    }

    // .note.GNU-stack (non-executable stack)
    {
        ElfSec note;
        note.name = ".note.GNU-stack";
        note.type = 1U; // SHT_PROGBITS
        note.flags = 0;
        note.align = 1;
        elf_secs.push_back(std::move(note));
    }

    // Build .strtab and .symtab (ALL locals first, then globals/weaks/externs!).
    std::vector<uint8_t> strtab(1, 0);
    auto add_str = [&](const std::string& s) -> uint32_t {
        if (s.empty()) {
            return 0;
        }
        const auto off = static_cast<uint32_t>(strtab.size());
        strtab.insert(strtab.end(), s.begin(), s.end());
        strtab.push_back(0);
        return off;
    };

    std::vector<uint8_t> symtab;
    std::vector<uint32_t> sym_shndx;
    bool need_symtab_shndx = false;
    uint32_t sym_count = 0;
    auto push_elf_sym = [&](uint32_t st_name, uint8_t bind, uint8_t type, uint8_t vis,
                            uint32_t shndx, uint64_t value, uint64_t size) -> uint32_t {
        const uint32_t idx = sym_count++;
        sym_shndx.push_back(shndx >= 0xFF00U ? shndx : 0U);
        uint16_t short_shndx = 0;
        if (shndx >= 0xFF00U) {
            short_shndx = 0xFFFFU; // SHN_XINDEX
            need_symtab_shndx = true;
        } else {
            short_shndx = static_cast<uint16_t>(shndx);
        }
        AppendLe32(symtab, st_name);
        symtab.push_back(static_cast<uint8_t>((static_cast<unsigned>(bind) << 4U) |
                                              (static_cast<unsigned>(type) & 0xFU)));
        symtab.push_back(vis);
        AppendLe16(symtab, short_shndx);
        AppendLe64(symtab, value);
        AppendLe64(symtab, size);
        return idx;
    };

    // Symbol 0: STN_UNDEF
    push_elf_sym(0, 0, 0, 0, 0, 0, 0);

    std::unordered_map<std::string, uint32_t> sym_index;
    std::vector<uint32_t> sec_sym_idx(sections.size(), 0);
    // Local section symbols
    for (size_t s = 0; s < sections.size(); ++s) {
        sec_sym_idx[s] =
            push_elf_sym(0, 0 /* LOCAL */, 3 /* STT_SECTION */, 0, obj_to_elf_sec[s], 0, 0);
    }
    // Local defined symbols
    for (const auto& def : symbols) {
        if (def.linkage != ObjLinkage::kLocal) {
            continue;
        }
        const uint8_t stype = def.is_function ? 2U /* STT_FUNC */ : 1U /* STT_OBJECT */;
        const uint32_t idx = push_elf_sym(add_str(def.name), 0 /* LOCAL */, stype, 0,
                                          obj_to_elf_sec[def.section], def.offset, def.size);
        sym_index.emplace(def.name, idx);
    }
    const uint32_t first_non_local = sym_count;
    // Global / hidden / weak defined symbols
    for (const auto& def : symbols) {
        if (def.linkage == ObjLinkage::kLocal) {
            continue;
        }
        const uint8_t bind =
            def.linkage == ObjLinkage::kLinkOnceOdr ? 2U /* STB_WEAK */ : 1U /* STB_GLOBAL */;
        const uint8_t vis =
            (def.linkage == ObjLinkage::kHidden || def.linkage == ObjLinkage::kLinkOnceOdr)
                ? 2U /* STV_HIDDEN */
                : 0U /* STV_DEFAULT */;
        const uint8_t stype = def.is_function ? 2U : 1U;
        const uint32_t idx = push_elf_sym(add_str(def.name), bind, stype, vis,
                                          obj_to_elf_sec[def.section], def.offset, def.size);
        sym_index.emplace(def.name, idx);
    }
    // Undefined external symbols
    for (const auto& ext : externs) {
        const uint32_t idx = push_elf_sym(add_str(ext), 1U /* STB_GLOBAL */, 0 /* NOTYPE */, 0,
                                          0 /* SHN_UNDEF */, 0, 0);
        sym_index.emplace(ext, idx);
    }

    const uint32_t symtab_idx = static_cast<uint32_t>(elf_secs.size());
    {
        ElfSec st;
        st.name = ".symtab";
        st.type = 2U; // SHT_SYMTAB
        st.link = symtab_idx + 1;
        st.info = first_non_local;
        st.align = 8;
        st.entsize = 24;
        st.data = std::move(symtab);
        elf_secs.push_back(std::move(st));
    }
    {
        ElfSec str;
        str.name = ".strtab";
        str.type = 3U; // SHT_STRTAB
        str.align = 1;
        str.data = std::move(strtab);
        elf_secs.push_back(std::move(str));
    }
    if (need_symtab_shndx) {
        ElfSec shx;
        shx.name = ".symtab_shndx";
        shx.type = 18U; // SHT_SYMTAB_SHNDX
        shx.link = symtab_idx;
        shx.align = 4;
        shx.entsize = 4;
        for (const uint32_t sh : sym_shndx) {
            AppendLe32(shx.data, sh);
        }
        elf_secs.push_back(std::move(shx));
    }

    // Fill SHT_GROUP data now that symtab_idx and sym_index are known.
    for (size_t s = 0; s < sections.size(); ++s) {
        if (!sections[s].is_comdat) {
            continue;
        }
        auto& grp = elf_secs[comdat_group_idx[s]];
        grp.link = symtab_idx;
        grp.info = sym_index.at(sections[s].comdat_symbol);
        AppendLe32(grp.data, 1U); // GRP_COMDAT
        AppendLe32(grp.data, obj_to_elf_sec[s]);
    }

    // Add .rela.<sec> sections for sections with relocations.
    for (size_t s = 0; s < sections.size(); ++s) {
        const auto& sec = sections[s];
        if (sec.relocs.empty()) {
            continue;
        }
        ElfSec rela;
        rela.name = ".rela" + elf_sec_name(sec);
        rela.type = 4U;     // SHT_RELA
        rela.flags = 0x40U; // SHF_INFO_LINK
        if (sec.is_comdat) {
            rela.flags |= 0x200U; // SHF_GROUP
        }
        rela.link = symtab_idx;
        rela.info = obj_to_elf_sec[s];
        rela.align = 8;
        rela.entsize = 24;
        for (const auto& rel : sec.relocs) {
            const uint32_t sidx = rel.section_target >= 0
                                      ? sec_sym_idx[static_cast<size_t>(rel.section_target)]
                                      : sym_index.at(rel.symbol);
            uint32_t rtype = 0;
            int64_t raddend = rel.addend;
            switch (rel.kind) {
            case ObjRelocKind::kAddr64:
                rtype = 1U; // R_X86_64_64
                break;
            case ObjRelocKind::kRel32Data:
                rtype = 2U; // R_X86_64_PC32
                raddend -= 4;
                break;
            case ObjRelocKind::kRel32Call:
                rtype = 4U; // R_X86_64_PLT32
                raddend -= 4;
                break;
            case ObjRelocKind::kElf32:
                rtype = 10U; // R_X86_64_32
                break;
            case ObjRelocKind::kGotPcRel:
                rtype = 42U; // R_X86_64_REX_GOTPCRELX
                raddend -= 4;
                break;
            case ObjRelocKind::kAddr32Nb:
            case ObjRelocKind::kCoffSection:
            case ObjRelocKind::kCoffSecRel:
                Unsupported("COFF-only relocation in ELF64 object");
            }
            AppendLe64(rela.data, rel.offset);
            AppendLe64(rela.data, (static_cast<uint64_t>(sidx) << 32U) | rtype);
            AppendLe64(rela.data, static_cast<uint64_t>(raddend));
        }
        const uint32_t rela_idx = static_cast<uint32_t>(elf_secs.size());
        elf_secs.push_back(std::move(rela));
        if (sec.is_comdat) {
            AppendLe32(elf_secs[comdat_group_idx[s]].data, rela_idx);
        }
    }

    // Emit DWARF `.eh_frame` (1 CIE + 1 FDE per defined function) and `.rela.eh_frame`
    // for Linux stack unwinding / backtraces across our uniform `push rbp; mov rbp, rsp`
    // frames.
    std::vector<const ObjSymbolDef*> eh_funcs;
    for (const auto& def : symbols) {
        if (def.is_function && def.size > 0) {
            eh_funcs.push_back(&def);
        }
    }
    if (!eh_funcs.empty()) {
        ElfSec eh;
        eh.name = ".eh_frame";
        eh.type = 1U;    // SHT_PROGBITS
        eh.flags = 0x2U; // SHF_ALLOC
        eh.align = 8;

        // CIE (24 bytes, 8-byte aligned):
        //   length=20, CIE_id=0, version=1, aug="zR\0", code_align=1, data_align=-8 (0x78),
        //   ret_reg=RIP(16), aug_len=1, FDE_enc=DW_EH_PE_pcrel|DW_EH_PE_sdata4 (0x1B),
        //   DW_CFA_def_cfa RSP(7)+8, DW_CFA_offset RIP(16) at -8, 2x DW_CFA_nop.
        static constexpr uint8_t kCie[24] = {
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
        eh.data.insert(eh.data.end(), std::begin(kCie), std::end(kCie));

        ElfSec eh_rela;
        eh_rela.name = ".rela.eh_frame";
        eh_rela.type = 4U;     // SHT_RELA
        eh_rela.flags = 0x40U; // SHF_INFO_LINK
        eh_rela.link = symtab_idx;
        eh_rela.align = 8;
        eh_rela.entsize = 24;

        for (const ObjSymbolDef* fn : eh_funcs) {
            const uint32_t fde_off = static_cast<uint32_t>(eh.data.size());
            // FDE (32 bytes, 8-byte aligned): length = 28
            AppendLe32(eh.data, 28U);
            AppendLe32(eh.data, fde_off + 4U); // CIE_pointer (relative back to offset 0)
            AppendLe32(eh.data, 0U);           // pc_begin (relocated via R_X86_64_PC32)
            AppendLe32(eh.data, fn->size);     // pc_range
            eh.data.push_back(0x00U);           // augmentation_data_length = 0
            if (fn->size >= 4U) {
                // Uniform SysV prologue: `push rbp` (1B), `mov rbp, rsp` (3B)
                static constexpr uint8_t kFdeOps[15] = {
                    0x41,       // DW_CFA_advance_loc(1)
                    0x0E, 0x10, // DW_CFA_def_cfa_offset(16)
                    0x86, 0x02, // DW_CFA_offset(RBP=6, 2 * -8 = -16)
                    0x43,       // DW_CFA_advance_loc(3)
                    0x0D, 0x06, // DW_CFA_def_cfa_register(RBP=6)
                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // DW_CFA_nop padding
                };
                eh.data.insert(eh.data.end(), std::begin(kFdeOps), std::end(kFdeOps));
            } else {
                eh.data.insert(eh.data.end(), 15U, 0x00U);
            }

            // R_X86_64_PC32 at `fde_off + 8` referencing the text section symbol + fn->offset
            // (DW_EH_PE_pcrel is relative to the relocation address P itself, so addend =
            // fn->offset).
            const uint32_t target_sidx = sec_sym_idx[fn->section];
            AppendLe64(eh_rela.data, static_cast<uint64_t>(fde_off) + 8ULL);
            AppendLe64(eh_rela.data,
                        (static_cast<uint64_t>(target_sidx) << 32U) | 2U /* R_X86_64_PC32 */);
            AppendLe64(eh_rela.data, static_cast<uint64_t>(fn->offset));
        }

        const uint32_t eh_idx = static_cast<uint32_t>(elf_secs.size());
        elf_secs.push_back(std::move(eh));
        eh_rela.info = eh_idx;
        elf_secs.push_back(std::move(eh_rela));
    }

    // .shstrtab
    const uint32_t shstrtab_idx = static_cast<uint32_t>(elf_secs.size());
    {
        ElfSec shs;
        shs.name = ".shstrtab";
        shs.type = 3U; // SHT_STRTAB
        shs.align = 1;
        elf_secs.push_back(std::move(shs));
    }
    std::vector<uint8_t> shstr(1, 0);
    for (size_t i = 1; i < elf_secs.size(); ++i) {
        elf_secs[i].name_off = static_cast<uint32_t>(shstr.size());
        shstr.insert(shstr.end(), elf_secs[i].name.begin(), elf_secs[i].name.end());
        shstr.push_back(0);
    }
    elf_secs[shstrtab_idx].data = std::move(shstr);
    const bool ext_shnum = elf_secs.size() >= 0xFF00U;
    const bool ext_shstrndx = shstrtab_idx >= 0xFF00U;
    if (ext_shnum) {
        elf_secs[0].nobits_size = elf_secs.size();
    }
    if (ext_shstrndx) {
        elf_secs[0].link = shstrtab_idx;
    }

    // Layout file bytes: ELF64 header (64 bytes), then section payloads, then section headers.
    uint64_t cursor = 64;
    for (size_t i = 1; i < elf_secs.size(); ++i) {
        if (elf_secs[i].type == 8U) { // SHT_NOBITS
            elf_secs[i].file_off = cursor;
        } else {
            cursor = RoundUpU64(cursor, std::max<uint64_t>(1, elf_secs[i].align));
            elf_secs[i].file_off = cursor;
            cursor += elf_secs[i].data.size();
        }
    }
    cursor = RoundUpU64(cursor, 8);
    const uint64_t shoff = cursor;

    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(shoff + elf_secs.size() * 64));

    // ELF64 Header (64 bytes)
    const uint8_t e_ident[16] = {0x7F, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    out.insert(out.end(), std::begin(e_ident), std::end(e_ident));
    AppendLe16(out, 1U);  // ET_REL
    AppendLe16(out, 62U); // EM_X86_64
    AppendLe32(out, 1U);  // EV_CURRENT
    AppendLe64(out, 0);   // e_entry
    AppendLe64(out, 0);   // e_phoff
    AppendLe64(out, shoff);
    AppendLe32(out, 0);  // e_flags
    AppendLe16(out, 64); // e_ehsize
    AppendLe16(out, 0);  // e_phentsize
    AppendLe16(out, 0);  // e_phnum
    AppendLe16(out, 64); // e_shentsize
    AppendLe16(out, ext_shnum ? uint16_t{0} : static_cast<uint16_t>(elf_secs.size()));
    AppendLe16(out, ext_shstrndx ? uint16_t{0xFFFFU} : static_cast<uint16_t>(shstrtab_idx));

    // Section contents
    for (size_t i = 1; i < elf_secs.size(); ++i) {
        if (elf_secs[i].type != 8U && !elf_secs[i].data.empty()) {
            out.resize(static_cast<size_t>(elf_secs[i].file_off), 0);
            out.insert(out.end(), elf_secs[i].data.begin(), elf_secs[i].data.end());
        }
    }

    // Section headers (64 bytes each)
    out.resize(static_cast<size_t>(shoff), 0);
    for (size_t i = 0; i < elf_secs.size(); ++i) {
        const auto& es = elf_secs[i];
        AppendLe32(out, es.name_off);
        AppendLe32(out, es.type);
        AppendLe64(out, es.flags);
        AppendLe64(out, 0); // sh_addr
        AppendLe64(out, es.file_off);
        AppendLe64(out, (es.type == 8U || i == 0) ? es.nobits_size : es.data.size());
        AppendLe32(out, es.link);
        AppendLe32(out, es.info);
        AppendLe64(out, es.align);
        AppendLe64(out, es.entsize);
    }

    return std::string(reinterpret_cast<const char*>(out.data()), out.size());
}

}  // namespace crux::x64

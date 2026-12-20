#include "backend/x64/object.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>
#include "backend/x64/bytes.h"
#include "backend/x64/unsupported.h"

namespace crux::x64 {

namespace {
uint32_t CoffAlignFlag(uint32_t align) {
    uint32_t a = std::max<uint32_t>(1, align);
    if (a > 8192) {
        Unsupported("COFF section alignment > 8192");
    }
    uint32_t p = 0;
    while ((uint32_t{1} << p) < a) {
        ++p;
    }
    return (p + 1U) << 20U;
}

}  // namespace

std::string ObjBuilder::EmitCoff(bool force_bigobj) const {
    // Regular COFF supports 16-bit section numbers up to 65279 (0xFEFF); emit COFF BigObj
    // (ANON_OBJECT_HEADER_BIGOBJ + 20-byte IMAGE_SYMBOL_EX) when exceeded.
    const bool bigobj = force_bigobj || sections.size() > 65279U;
    // Collect unique external (undefined) symbols in deterministic order of first reference.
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

    // Build COFF string table (starts with 4-byte total size).
    std::vector<uint8_t> strtab(4, 0);
    auto intern_str = [&](const std::string& s) -> uint32_t {
        const auto off = static_cast<uint32_t>(strtab.size());
        strtab.insert(strtab.end(), s.begin(), s.end());
        strtab.push_back(0);
        return off;
    };

    // Pre-encode section names (<= 8 chars inline, else "/<decimal offset>").
    std::vector<std::array<char, 8>> sec_short_names(sections.size());
    for (size_t i = 0; i < sections.size(); ++i) {
        sec_short_names[i].fill('\0');
        const std::string& nm = sections[i].name;
        if (nm.size() <= 8) {
            std::memcpy(sec_short_names[i].data(), nm.data(), nm.size());
        } else if (nm.starts_with(".text$") && strtab.size() + nm.size() + 1 > 9999999U) {
            std::memcpy(sec_short_names[i].data(), ".text", 5);
        } else {
            const uint32_t off = intern_str(nm);
            const std::string ref = "/" + std::to_string(off);
            if (ref.size() > 8) {
                Unsupported("COFF string table too large for long section name");
            }
            std::memcpy(sec_short_names[i].data(), ref.data(), ref.size());
        }
    }

    // Build COFF symbol table records (18 bytes regular, 20 bytes BigObj):
    //   1. Section symbols (1 entry + 1 aux entry per section)
    //   2. Defined symbols (1 entry each)
    //   3. Undefined external symbols (1 entry each)
    std::vector<uint8_t> symtab;
    std::unordered_map<std::string, uint32_t> sym_index;
    uint32_t sym_count = 0;

    auto push_sym = [&](const std::string& name, uint32_t value, int32_t sec_num, uint16_t type,
                        uint8_t sclass, uint8_t naux) -> uint32_t {
        const uint32_t idx = sym_count++;
        if (name.size() <= 8) {
            for (size_t i = 0; i < 8; ++i) {
                symtab.push_back(i < name.size() ? static_cast<uint8_t>(name[i]) : 0);
            }
        } else {
            AppendLe32(symtab, 0);
            AppendLe32(symtab, intern_str(name));
        }
        AppendLe32(symtab, value);
        if (bigobj) {
            AppendLe32(symtab, static_cast<uint32_t>(sec_num));
        } else {
            AppendLe16(symtab, static_cast<uint16_t>(sec_num));
        }
        AppendLe16(symtab, type);
        symtab.push_back(sclass);
        symtab.push_back(naux);
        return idx;
    };

    for (size_t s = 0; s < sections.size(); ++s) {
        const auto& sec = sections[s];
        const uint32_t raw_size = sec.kind == ObjSectionKind::kBss
                                      ? sec.bss_size
                                      : static_cast<uint32_t>(sec.data.size());
        push_sym(sec.name, 0, static_cast<int32_t>(s + 1), 0, 3 /* STATIC */, 1);
        // Aux section definition (18 bytes regular, 20 bytes BigObj)
        AppendLe32(symtab, raw_size);
        AppendLe16(symtab,
                    static_cast<uint16_t>(std::min<size_t>(sec.relocs.size(), 0xFFFFU)));
        AppendLe16(symtab, 0); // NumberOfLinenumbers
        AppendLe32(symtab, 0); // CheckSum
        AppendLe16(symtab, static_cast<uint16_t>(sec.associative_section & 0xFFFFU));
        const uint8_t sel = sec.associative_section != 0
                                ? 5U /* IMAGE_COMDAT_SELECT_ASSOCIATIVE */
                            : sec.coff_comdat_select != 0 ? sec.coff_comdat_select
                            : sec.is_comdat               ? 2U /* IMAGE_COMDAT_SELECT_ANY */
                                                          : 0U;
        symtab.push_back(sel);
        symtab.push_back(0); // bReserved
        if (bigobj) {
            AppendLe16(symtab, static_cast<uint16_t>(sec.associative_section >> 16U));
            AppendLe16(symtab, 0); // rgbReserved[2]
        } else {
            symtab.push_back(0);
            symtab.push_back(0);
        }
        ++sym_count;
    }

    for (const auto& def : symbols) {
        const uint8_t sclass = def.linkage == ObjLinkage::kLocal ? 3 : 2;
        const uint16_t type = def.is_function ? 0x20U : 0U;
        const uint32_t idx = push_sym(def.name, def.offset,
                                      static_cast<int32_t>(def.section + 1), type, sclass, 0);
        sym_index.emplace(def.name, idx);
    }

    for (const auto& ext : externs) {
        const uint32_t idx = push_sym(ext, 0, 0, 0, 2 /* EXTERNAL */, 0);
        sym_index.emplace(ext, idx);
    }

    PatchLe32(strtab, 0, static_cast<uint32_t>(strtab.size()));

    // Prepare per-section raw data (with COFF inline addends applied) and relocation bytes.
    std::vector<std::vector<uint8_t>> sec_raw(sections.size());
    std::vector<std::vector<uint8_t>> sec_rel_bytes(sections.size());
    for (size_t s = 0; s < sections.size(); ++s) {
        const auto& sec = sections[s];
        sec_raw[s] = sec.data;
        if (!sec.relocs.empty()) {
            const bool ovfl = sec.relocs.size() >= 0xFFFFU;
            if (ovfl) {
                // IMAGE_SCN_LNK_NRELOC_OVFL sentinel record
                AppendLe32(sec_rel_bytes[s], static_cast<uint32_t>(sec.relocs.size() + 1));
                AppendLe32(sec_rel_bytes[s], 0);
                AppendLe16(sec_rel_bytes[s], 0);
            }
            for (const auto& rel : sec.relocs) {
                const uint32_t target_idx = rel.section_target >= 0
                                                ? static_cast<uint32_t>(rel.section_target) * 2U
                                                : sym_index.at(rel.symbol);
                uint16_t rtype = 0;
                if (rel.kind == ObjRelocKind::kAddr64) {
                    rtype = 0x0001U; // IMAGE_REL_AMD64_ADDR64
                    if (rel.addend != 0) {
                        const uint64_t val = static_cast<uint64_t>(rel.addend);
                        for (unsigned b = 0; b < 8; ++b) {
                            sec_raw[s][rel.offset + b] =
                                static_cast<uint8_t>((val >> (b * 8U)) & 0xFFU);
                        }
                    }
                } else if (rel.kind == ObjRelocKind::kAddr32Nb) {
                    rtype = 0x0003U; // IMAGE_REL_AMD64_ADDR32NB
                    if (rel.addend < std::numeric_limits<int32_t>::min() ||
                        rel.addend > std::numeric_limits<int32_t>::max()) {
                        Unsupported("COFF ADDR32NB addend out of int32 range");
                    }
                    if (rel.addend != 0) {
                        PatchLe32(sec_raw[s], rel.offset,
                                   static_cast<uint32_t>(static_cast<int32_t>(rel.addend)));
                    }
                } else if (rel.kind == ObjRelocKind::kCoffSection) {
                    rtype = 0x000AU; // IMAGE_REL_AMD64_SECTION
                } else if (rel.kind == ObjRelocKind::kCoffSecRel) {
                    rtype = 0x000BU; // IMAGE_REL_AMD64_SECREL
                    if (rel.addend < std::numeric_limits<int32_t>::min() ||
                        rel.addend > std::numeric_limits<int32_t>::max()) {
                        Unsupported("COFF SECREL addend out of int32 range");
                    }
                    if (rel.addend != 0) {
                        PatchLe32(sec_raw[s], rel.offset,
                                   static_cast<uint32_t>(static_cast<int32_t>(rel.addend)));
                    }
                } else if (rel.kind == ObjRelocKind::kGotPcRel ||
                           rel.kind == ObjRelocKind::kElf32) {
                    Unsupported("ELF-only relocation in COFF object");
                } else {
                    rtype = 0x0004U; // IMAGE_REL_AMD64_REL32
                    if (rel.addend < std::numeric_limits<int32_t>::min() ||
                        rel.addend > std::numeric_limits<int32_t>::max()) {
                        Unsupported("COFF REL32 addend out of int32 range");
                    }
                    if (rel.addend != 0) {
                        PatchLe32(sec_raw[s], rel.offset,
                                   static_cast<uint32_t>(static_cast<int32_t>(rel.addend)));
                    }
                }
                AppendLe32(sec_rel_bytes[s], rel.offset);
                AppendLe32(sec_rel_bytes[s], target_idx);
                AppendLe16(sec_rel_bytes[s], rtype);
            }
        }
    }

    // Compute file offsets deterministically.
    const uint32_t header_size =
        (bigobj ? 56U : 20U) + static_cast<uint32_t>(sections.size()) * 40U;
    uint32_t cursor = header_size;
    std::vector<uint32_t> raw_offsets(sections.size(), 0);
    std::vector<uint32_t> rel_offsets(sections.size(), 0);
    for (size_t s = 0; s < sections.size(); ++s) {
        if (sections[s].kind != ObjSectionKind::kBss && !sec_raw[s].empty()) {
            cursor = static_cast<uint32_t>(RoundUpU64(cursor, 4));
            raw_offsets[s] = cursor;
            cursor += static_cast<uint32_t>(sec_raw[s].size());
        }
        if (!sec_rel_bytes[s].empty()) {
            cursor = static_cast<uint32_t>(RoundUpU64(cursor, 4));
            rel_offsets[s] = cursor;
            cursor += static_cast<uint32_t>(sec_rel_bytes[s].size());
        }
    }
    cursor = static_cast<uint32_t>(RoundUpU64(cursor, 4));
    const uint32_t sym_offset = cursor;

    std::vector<uint8_t> out;
    out.reserve(sym_offset + symtab.size() + strtab.size());

    if (bigobj) {
        // ANON_OBJECT_HEADER_BIGOBJ (56 bytes)
        static constexpr uint8_t kBigObjClassId[16] = {
            0xC7, 0xA1, 0xBA, 0xD1, 0xEE, 0xBA, 0xA9, 0x4B,
            0xAF, 0x20, 0xFA, 0xF6, 0x6A, 0xA4, 0xDC, 0xB8,
        };
        AppendLe16(out, 0x0000U); // Sig1 = IMAGE_FILE_MACHINE_UNKNOWN
        AppendLe16(out, 0xFFFFU); // Sig2 = 0xFFFF
        AppendLe16(out, 2U);      // Version = 2
        AppendLe16(out, 0x8664U); // Machine = IMAGE_FILE_MACHINE_AMD64
        AppendLe32(out, 0U);      // TimeDateStamp = 0 (deterministic)
        out.insert(out.end(), std::begin(kBigObjClassId), std::end(kBigObjClassId));
        AppendLe32(out, 0U); // SizeOfData
        AppendLe32(out, 0U); // Flags
        AppendLe32(out, 0U); // MetaDataSize
        AppendLe32(out, 0U); // MetaDataOffset
        AppendLe32(out, static_cast<uint32_t>(sections.size()));
        AppendLe32(out, sym_offset);
        AppendLe32(out, sym_count);
    } else {
        // COFF Header (20 bytes)
        AppendLe16(out, 0x8664U); // IMAGE_FILE_MACHINE_AMD64
        AppendLe16(out, static_cast<uint16_t>(sections.size()));
        AppendLe32(out, 0); // TimeDateStamp = 0 (deterministic)
        AppendLe32(out, sym_offset);
        AppendLe32(out, sym_count);
        AppendLe16(out, 0); // SizeOfOptionalHeader
        AppendLe16(out, 0); // Characteristics
    }

    // Section Headers (40 bytes each)
    for (size_t s = 0; s < sections.size(); ++s) {
        const auto& sec = sections[s];
        out.insert(out.end(), sec_short_names[s].begin(), sec_short_names[s].end());
        AppendLe32(out, 0); // VirtualSize
        AppendLe32(out, 0); // VirtualAddress
        const uint32_t raw_size = sec.kind == ObjSectionKind::kBss
                                      ? sec.bss_size
                                      : static_cast<uint32_t>(sec_raw[s].size());
        AppendLe32(out, raw_size);
        AppendLe32(out, raw_offsets[s]);
        AppendLe32(out, rel_offsets[s]);
        AppendLe32(out, 0); // PointerToLinenumbers
        const bool ovfl = sec.relocs.size() >= 0xFFFFU;
        AppendLe16(out, ovfl ? uint16_t{0xFFFFU} : static_cast<uint16_t>(sec.relocs.size()));
        AppendLe16(out, 0); // NumberOfLinenumbers
        uint32_t flags = CoffAlignFlag(sec.align);
        switch (sec.kind) {
        case ObjSectionKind::kText:
            flags |= 0x00000020U | 0x20000000U | 0x40000000U; // CODE | EXEC | READ
            break;
        case ObjSectionKind::kRData:
            flags |= 0x00000040U | 0x40000000U; // INIT_DATA | READ
            break;
        case ObjSectionKind::kData:
            flags |= 0x00000040U | 0x40000000U | 0x80000000U; // INIT_DATA | READ | WRITE
            break;
        case ObjSectionKind::kBss:
            flags |= 0x00000080U | 0x40000000U | 0x80000000U; // UNINIT_DATA | READ | WRITE
            break;
        case ObjSectionKind::kDebug:
            flags |= 0x00000040U | 0x02000000U | 0x40000000U; // INIT_DATA | DISCARDABLE | READ
            break;
        }
        if (sec.is_comdat || sec.associative_section != 0) {
            flags |= 0x00001000U; // IMAGE_SCN_LNK_COMDAT
        }
        if (ovfl) {
            flags |= 0x01000000U; // IMAGE_SCN_LNK_NRELOC_OVFL
        }
        AppendLe32(out, flags);
    }

    // Section payloads and relocations
    for (size_t s = 0; s < sections.size(); ++s) {
        if (raw_offsets[s] != 0) {
            out.resize(raw_offsets[s], 0);
            out.insert(out.end(), sec_raw[s].begin(), sec_raw[s].end());
        }
        if (rel_offsets[s] != 0) {
            out.resize(rel_offsets[s], 0);
            out.insert(out.end(), sec_rel_bytes[s].begin(), sec_rel_bytes[s].end());
        }
    }

    out.resize(sym_offset, 0);
    out.insert(out.end(), symtab.begin(), symtab.end());
    out.insert(out.end(), strtab.begin(), strtab.end());
    return std::string(reinterpret_cast<const char*>(out.data()), out.size());
}

}  // namespace crux::x64

#include "backend/x64/emit_x64.h"

#include "lowering/api/options.h"
#include "lowering/ir.hpp"
#include "lowering/sink.hpp"
#include "model/function.h"
#include "model/program.h"
#include "support/tool_name.h"
#include "target.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
namespace {

using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::Attribute;
using lowering::Attributes;
using lowering::BinOp;
using lowering::Callee;
using lowering::CastOp;
using lowering::FPred;
using lowering::Init;
using lowering::IrCounts;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::IrTypes;
using lowering::Parameter;
using lowering::Pred;
using lowering::Ref;
using lowering::Sink;
using lowering::StartupHooks;
using lowering::ThreadLocal;

struct FastX64Unsupported final : public std::exception {
    std::string reason;
    explicit FastX64Unsupported(std::string msg) : reason(std::move(msg)) {}
    const char* what() const noexcept override {
        return reason.c_str();
    }
};

[[noreturn]] void Unsupported(std::string msg) {
    throw FastX64Unsupported(std::move(msg));
}

// Strip leading `@` / `%` and optional outer quotes from LLVM-style spellings.
std::string Unsigiled(const std::string& spelled) {
    std::string out = spelled.empty() ? spelled : spelled.substr(1);
    if (out.size() >= 2 && out.front() == '"' && out.back() == '"') {
        out = out.substr(1, out.size() - 2);
    }
    return out;
}

uint64_t RoundUpU64(uint64_t value, uint64_t align) {
    if (align <= 1) {
        return value;
    }
    return (value + align - 1) / align * align;
}

// Compute byte offset of physical member `member_index` in struct `struct_ty`.
uint64_t PhysicalFieldOffset(const IrTypes& types, IrType struct_ty, size_t member_index) {
    const auto* body = types.fields(struct_ty);
    if (!body || member_index >= body->size()) {
        Unsupported("invalid struct field offset query");
    }
    uint64_t off = 0;
    for (size_t i = 0; i <= member_index; ++i) {
        const uint64_t a = types.alignment((*body)[i]);
        off = RoundUpU64(off, a);
        if (i < member_index) {
            off += types.alloc_size((*body)[i]);
        }
    }
    return off;
}

bool IsSupportedIntBits(unsigned bits) {
    return bits == 1 || bits == 8 || bits == 16 || bits == 32 || bits == 64 || bits == 128;
}

bool IsI128(IrType t) {
    return t->kind == IrTypeNode::Int && t->bits == 128;
}

// Check that a type contains no unsupported leaf types (f16, bf16, non-marker vectors, etc.).
void CheckSupportedType(const IrTypes& types, IrType t, int depth = 0) {
    if (depth > 64) {
        Unsupported("type nesting too deep");
    }
    switch (t->kind) {
    case IrTypeNode::Void:
    case IrTypeNode::Ptr:
    case IrTypeNode::Float:
    case IrTypeNode::Double:
        return;
    case IrTypeNode::Int:
        if (!IsSupportedIntBits(t->bits)) {
            Unsupported("unsupported integer width i" + std::to_string(t->bits));
        }
        return;
    case IrTypeNode::Half:
    case IrTypeNode::BFloat:
        Unsupported("f16/bf16 not supported in fast_x64");
    case IrTypeNode::Vector:
        Unsupported("SIMD/vector types not supported in fast_x64");
    case IrTypeNode::Array:
        if (IrTypes::is_align_marker(t)) {
            return;
        }
        CheckSupportedType(types, t->element, depth + 1);
        return;
    case IrTypeNode::Struct: {
        const auto* body = types.fields(t);
        if (!body) {
            Unsupported("opaque struct without body");
        }
        for (const auto f : *body) {
            CheckSupportedType(types, f, depth + 1);
        }
        return;
    }
    }
    Unsupported("unknown IR type");
}

bool IsScalarType(IrType t) {
    return t->kind == IrTypeNode::Int || t->kind == IrTypeNode::Ptr ||
           t->kind == IrTypeNode::Float || t->kind == IrTypeNode::Double;
}

bool IsFpType(IrType t) {
    return t->kind == IrTypeNode::Float || t->kind == IrTypeNode::Double;
}

// Parse decimal integer string (signed or unsigned, up to 128 bits) -> {lo, hi}.
std::pair<uint64_t, uint64_t> ParseDecimalU128(const std::string& digits, unsigned bits) {
    if (digits.empty() || !IsSupportedIntBits(bits)) {
        Unsupported("unsupported integer constant");
    }
    size_t pos = 0;
    bool neg = false;
    if (digits[0] == '-') {
        neg = true;
        pos = 1;
        if (pos == digits.size()) {
            Unsupported("malformed integer constant");
        }
    }
    uint64_t lo = 0;
    uint64_t hi = 0;
    for (; pos < digits.size(); ++pos) {
        const char c = digits[pos];
        if (c < '0' || c > '9') {
            Unsupported("malformed integer constant");
        }
        const uint64_t d = static_cast<uint64_t>(c - '0');
        const uint64_t lo_hi32 = lo >> 32U;
        const uint64_t lo_lo32 = lo & 0xFFFFFFFFULL;
        const uint64_t p0 = lo_lo32 * 10ULL + d;
        const uint64_t p1 = lo_hi32 * 10ULL + (p0 >> 32U);
        const uint64_t new_lo = (p1 << 32U) | (p0 & 0xFFFFFFFFULL);
        const uint64_t carry = p1 >> 32U;
        if (hi > (std::numeric_limits<uint64_t>::max() - carry) / 10ULL) {
            Unsupported("integer literal out of 128-bit range");
        }
        hi = hi * 10ULL + carry;
        lo = new_lo;
    }
    if (neg) {
        lo = ~lo + 1ULL;
        hi = ~hi + (lo == 0ULL ? 1ULL : 0ULL);
    }
    if (bits < 64) {
        return {lo & ((uint64_t{1} << bits) - 1ULL), 0ULL};
    }
    if (bits == 64) {
        return {lo, 0ULL};
    }
    return {lo, hi};
}

// Parse LLVM `0x<16 hex digits>` IEEE double bit pattern -> raw float or double bits.
uint64_t ParseFloatBits(IrType t, const std::string& hex) {
    if (hex.size() != 18 || hex.compare(0, 2, "0x") != 0) {
        Unsupported("malformed floating constant: " + hex);
    }
    uint64_t bits64 = 0;
    const auto res = std::from_chars(hex.data() + 2, hex.data() + hex.size(), bits64, 16);
    if (res.ec != std::errc() || res.ptr != hex.data() + hex.size()) {
        Unsupported("malformed floating hex constant: " + hex);
    }
    if (t->kind == IrTypeNode::Double) {
        return bits64;
    }
    if (t->kind == IrTypeNode::Float) {
        const double d = std::bit_cast<double>(bits64);
        const float f = static_cast<float>(d);
        return static_cast<uint64_t>(std::bit_cast<uint32_t>(f));
    }
    Unsupported("unsupported floating constant type");
}

void AppendLe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
}
void AppendLe32(std::vector<uint8_t>& out, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU));
    }
}
void AppendLe64(std::vector<uint8_t>& out, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU));
    }
}
void PatchLe32(std::vector<uint8_t>& out, size_t offset, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) {
        out[offset + i] = static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU);
    }
}
void AppendUleb128(std::vector<uint8_t>& out, uint64_t v) {
    do {
        uint8_t b = static_cast<uint8_t>(v & 0x7FU);
        v >>= 7U;
        if (v != 0) {
            b |= 0x80U;
        }
        out.push_back(b);
    } while (v != 0);
}
void AppendSleb128(std::vector<uint8_t>& out, int64_t v) {
    bool more = true;
    while (more) {
        uint8_t b = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        const bool sign = (b & 0x40U) != 0;
        if ((v == 0 && !sign) || (v == -1 && sign)) {
            more = false;
        } else {
            b |= 0x80U;
        }
        out.push_back(b);
    }
}

// ============================================================================
// Layer 1: Deterministic COFF (.obj) and ELF64 (.o) Object Writer
// ============================================================================

enum class ObjLinkage : uint8_t { kLocal, kHidden, kExternal, kLinkOnceOdr };
enum class ObjSectionKind : uint8_t { kText, kRData, kData, kBss, kDebug };
enum class ObjRelocKind : uint8_t {
    kRel32Call,
    kRel32Data,
    kAddr64,
    kAddr32Nb,
    kGotPcRel,
    kCoffSection,
    kCoffSecRel,
    kElf32,
};

struct ObjReloc {
    uint32_t offset = 0;
    std::string symbol;
    int64_t addend = 0;
    ObjRelocKind kind = ObjRelocKind::kRel32Call;
    int32_t section_target = -1; // >= 0: target section symbol directly (ELF DWARF)
};

struct ObjSymbolDef {
    std::string name;
    uint32_t section = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
    ObjLinkage linkage = ObjLinkage::kLocal;
    bool is_function = false;
};

struct ObjSection {
    std::string name;
    ObjSectionKind kind = ObjSectionKind::kText;
    uint32_t align = 16;
    bool is_comdat = false;
    std::string comdat_symbol;
    uint32_t associative_section =
        0; // 1-based COFF section index for IMAGE_COMDAT_SELECT_ASSOCIATIVE
    uint8_t coff_comdat_select = 0; // 0 = default (ANY if is_comdat), 1 = NODUPLICATES, 2 = ANY
    std::vector<uint8_t> data;
    uint32_t bss_size = 0;
    std::vector<ObjReloc> relocs;
};

struct ObjBuilder {
    std::vector<ObjSection> sections;
    std::vector<ObjSymbolDef> symbols;
    std::unordered_map<std::string, size_t> defined_by_name;

    uint32_t AddSection(std::string name, ObjSectionKind kind, uint32_t align,
                         bool is_comdat = false, std::string comdat_sym = {},
                         uint32_t assoc_sec_1based = 0, uint8_t coff_comdat_sel = 0) {
        const auto idx = static_cast<uint32_t>(sections.size());
        sections.push_back(ObjSection{std::move(name),
                                      kind,
                                      align,
                                      is_comdat,
                                      std::move(comdat_sym),
                                      assoc_sec_1based,
                                      coff_comdat_sel,
                                      {},
                                      0,
                                      {}});
        return idx;
    }

    void AddSymbol(std::string name, uint32_t section, uint32_t offset, uint32_t size,
                    ObjLinkage linkage, bool is_function) {
        if (defined_by_name.contains(name)) {
            Unsupported("duplicate symbol definition: " + name);
        }
        defined_by_name.emplace(name, symbols.size());
        symbols.push_back(
            ObjSymbolDef{std::move(name), section, offset, size, linkage, is_function});
    }

    static uint32_t CoffAlignFlag(uint32_t align) {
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

    std::string EmitCoff(bool force_bigobj = false) const {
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

    std::string EmitElf64() const {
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
};

// ============================================================================
// Layer 2: x86_64 Machine-Code Assembler
// ============================================================================

enum Reg : uint8_t {
    kRax = 0,
    kRcx = 1,
    kRdx = 2,
    kRbx = 3,
    kRsp = 4,
    kRbp = 5,
    kRsi = 6,
    kRdi = 7,
    kR8 = 8,
    kR9 = 9,
    kR10 = 10,
    kR11 = 11,
    kR12 = 12,
    kR13 = 13,
    kR14 = 14,
    kR15 = 15,
};

enum Xmm : uint8_t {
    kXmm0 = 0,
    kXmm1 = 1,
    kXmm2 = 2,
    kXmm3 = 3,
    kXmm4 = 4,
    kXmm5 = 5,
    kXmm6 = 6,
    kXmm7 = 7,
};

enum Cc : uint8_t {
    kCcO = 0x0,
    kCcNo = 0x1,
    kCcB = 0x2,  // CF=1 (ult)
    kCcAe = 0x3, // CF=0 (uge)
    kCcE = 0x4,  // ZF=1 (eq)
    kCcNe = 0x5, // ZF=0 (ne)
    kCcBe = 0x6, // CF=1 || ZF=1 (ule)
    kCcA = 0x7,  // CF=0 && ZF=0 (ugt)
    kCcS = 0x8,
    kCcNs = 0x9,
    kCcP = 0xA,  // PF=1 (parity / NaN)
    kCcNp = 0xB, // PF=0
    kCcL = 0xC,  // SF!=OF (slt)
    kCcGe = 0xD, // SF==OF (sge)
    kCcLe = 0xE, // ZF=1 || SF!=OF (sle)
    kCcG = 0xF,  // ZF=0 && SF==OF (sgt)
};

class X64Asm {
  public:
    std::vector<uint8_t>& Code() { return code_; }
    std::vector<ObjReloc>& Relocs() { return relocs_; }

    uint32_t NewLabel() {
        const auto id = static_cast<uint32_t>(label_pos_.size());
        label_pos_.push_back(-1);
        return id;
    }

    void Bind(uint32_t lbl) {
        if (code_.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2)) {
            Unsupported("function too large for rel32");
        }
        label_pos_[lbl] = static_cast<int32_t>(code_.size());
    }

    void FinalizeLabels() {
        if (code_.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2)) {
            Unsupported("function too large for rel32");
        }
        for (const auto& fix : fixups_) {
            const int32_t target = label_pos_[fix.label];
            if (target < 0) {
                Unsupported("branch to unbound label");
            }
            const int32_t rel = target - static_cast<int32_t>(fix.patch_off + 4);
            PatchLe32(code_, fix.patch_off, static_cast<uint32_t>(rel));
        }
        fixups_.clear();
    }

    void Emit8(uint8_t b) {
        code_.push_back(b);
    }
    void Emit32(uint32_t v) {
        AppendLe32(code_, v);
    }
    void Emit64(uint64_t v) {
        AppendLe64(code_, v);
    }

    void Rex(bool w, uint8_t reg, uint8_t index, uint8_t rm, bool force = false) {
        const unsigned r = (static_cast<unsigned>(reg) >> 3U) & 1U;
        const unsigned x = (static_cast<unsigned>(index) >> 3U) & 1U;
        const unsigned b = (static_cast<unsigned>(rm) >> 3U) & 1U;
        if (w || r || x || b || force) {
            Emit8(static_cast<uint8_t>(0x40U | (w ? 8U : 0U) | (r << 2U) | (x << 1U) | b));
        }
    }

    void ModrmRr(uint8_t reg, uint8_t rm) {
        Emit8(static_cast<uint8_t>(0xC0U | ((reg & 7U) << 3U) | (rm & 7U)));
    }

    void ModrmMem(uint8_t reg, Reg base, int32_t disp) {
        const uint8_t bl = static_cast<uint8_t>(base) & 7U;
        uint8_t mod = 0;
        if (disp == 0 && bl != 5U) {
            mod = 0;
        } else if (disp >= -128 && disp <= 127) {
            mod = 1;
        } else {
            mod = 2;
        }
        Emit8(static_cast<uint8_t>((static_cast<unsigned>(mod) << 6U) |
                                   ((static_cast<unsigned>(reg) & 7U) << 3U) |
                                   static_cast<unsigned>(bl)));
        if (bl == 4U) { // RSP or R12 needs SIB
            Emit8(0x24U);
        }
        if (mod == 1) {
            Emit8(static_cast<uint8_t>(disp & 0xFF));
        } else if (mod == 2) {
            Emit32(static_cast<uint32_t>(disp));
        }
    }

    void Push(Reg r) {
        Rex(false, 0, 0, r);
        Emit8(static_cast<uint8_t>(0x50U + (r & 7U)));
    }
    void Pop(Reg r) {
        Rex(false, 0, 0, r);
        Emit8(static_cast<uint8_t>(0x58U + (r & 7U)));
    }
    void Ret() {
        Emit8(0xC3U);
    }
    void Ud2() {
        Emit8(0x0FU);
        Emit8(0x0BU);
    }
    void Mfence() {
        Emit8(0x0FU);
        Emit8(0xAEU);
        Emit8(0xF0U);
    }
    void Pause() {
        Emit8(0xF3U);
        Emit8(0x90U);
    }
    void Cld() {
        Emit8(0xFCU);
    }
    void Std() {
        Emit8(0xFDU);
    }
    void RepMovsb() {
        Emit8(0xF3U);
        Emit8(0xA4U);
    }
    void RepStosb() {
        Emit8(0xF3U);
        Emit8(0xAAU);
    }

    void Jmp(uint32_t lbl) {
        Emit8(0xE9U);
        fixups_.push_back({static_cast<uint32_t>(code_.size()), lbl});
        Emit32(0);
    }
    void Jcc(Cc cc, uint32_t lbl) {
        Emit8(0x0FU);
        Emit8(static_cast<uint8_t>(0x80U + static_cast<uint8_t>(cc)));
        fixups_.push_back({static_cast<uint32_t>(code_.size()), lbl});
        Emit32(0);
    }
    void Setcc(Cc cc, Reg dst) {
        Rex(false, 0, 0, dst, dst >= 4);
        Emit8(0x0FU);
        Emit8(static_cast<uint8_t>(0x90U + static_cast<uint8_t>(cc)));
        ModrmRr(0, dst);
    }

    void CallSym(const std::string& sym) {
        Emit8(0xE8U);
        relocs_.push_back(
            ObjReloc{static_cast<uint32_t>(code_.size()), sym, 0, ObjRelocKind::kRel32Call});
        Emit32(0);
    }
    void CallR(Reg r) {
        Rex(false, 0, 0, r);
        Emit8(0xFFU);
        ModrmRr(2, r);
    }
    void LeaRipSym(Reg dst, const std::string& sym, int64_t addend = 0) {
        Rex(true, dst, 0, 0);
        Emit8(0x8DU);
        Emit8(static_cast<uint8_t>(((dst & 7U) << 3U) | 5U));
        relocs_.push_back(
            ObjReloc{static_cast<uint32_t>(code_.size()), sym, addend, ObjRelocKind::kRel32Data});
        Emit32(0);
    }
    // PIE/PIC-safe load of a foreign symbol address via GOT (`mov dst, [rip + sym@GOTPCREL]`).
    void MovGotSym(Reg dst, const std::string& sym, int64_t addend = 0) {
        Rex(true, dst, 0, 0);
        Emit8(0x8BU);
        Emit8(static_cast<uint8_t>(((dst & 7U) << 3U) | 5U));
        relocs_.push_back(
            ObjReloc{static_cast<uint32_t>(code_.size()), sym, 0, ObjRelocKind::kGotPcRel});
        Emit32(0);
        if (addend != 0) {
            if (addend < std::numeric_limits<int32_t>::min() ||
                addend > std::numeric_limits<int32_t>::max()) {
                Unsupported("GOT symbol addend out of int32 range");
            }
            AddR64Imm32(dst, static_cast<int32_t>(addend));
        }
    }
    void LeaMem(Reg dst, Reg base, int32_t disp) {
        Rex(true, dst, 0, base);
        Emit8(0x8DU);
        ModrmMem(dst, base, disp);
    }

    void MovR64R64(Reg dst, Reg src) {
        if (dst == src) {
            return;
        }
        Rex(true, src, 0, dst);
        Emit8(0x89U);
        ModrmRr(src, dst);
    }
    void MovR32R32(Reg dst, Reg src) {
        Rex(false, src, 0, dst);
        Emit8(0x89U);
        ModrmRr(src, dst);
    }
    void MovImm64(Reg dst, uint64_t val) {
        if (val == 0) {
            XorR32R32(dst, dst);
            return;
        }
        if (val <= 0xFFFFFFFFULL) {
            Rex(false, 0, 0, dst);
            Emit8(static_cast<uint8_t>(0xB8U + (dst & 7U)));
            Emit32(static_cast<uint32_t>(val));
            return;
        }
        if (static_cast<int64_t>(val) >= std::numeric_limits<int32_t>::min() &&
            static_cast<int64_t>(val) <= std::numeric_limits<int32_t>::max()) {
            Rex(true, 0, 0, dst);
            Emit8(0xC7U);
            ModrmRr(0, dst);
            Emit32(static_cast<uint32_t>(static_cast<int32_t>(val)));
            return;
        }
        Rex(true, 0, 0, dst);
        Emit8(static_cast<uint8_t>(0xB8U + (dst & 7U)));
        Emit64(val);
    }

    // Load 1, 2, 4, or 8 bytes from [base + disp] into dst (zero-extended for 1/2/4 bytes).
    void LoadMem(unsigned bytes, Reg dst, Reg base, int32_t disp) {
        if (bytes == 1) {
            Rex(false, dst, 0, base);
            Emit8(0x0FU);
            Emit8(0xB6U); // movzx r32, byte [base+disp]
            ModrmMem(dst, base, disp);
        } else if (bytes == 2) {
            Rex(false, dst, 0, base);
            Emit8(0x0FU);
            Emit8(0xB7U); // movzx r32, word [base+disp]
            ModrmMem(dst, base, disp);
        } else if (bytes == 4) {
            Rex(false, dst, 0, base);
            Emit8(0x8BU); // mov r32, dword [base+disp]
            ModrmMem(dst, base, disp);
        } else if (bytes == 8) {
            Rex(true, dst, 0, base);
            Emit8(0x8BU); // mov r64, qword [base+disp]
            ModrmMem(dst, base, disp);
        } else {
            Unsupported("invalid load_mem size");
        }
    }

    // Store 1, 2, 4, or 8 bytes from src into [base + disp].
    void StoreMem(unsigned bytes, Reg base, int32_t disp, Reg src) {
        if (bytes == 1) {
            Rex(false, src, 0, base, src >= 4);
            Emit8(0x88U);
            ModrmMem(src, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, src, 0, base);
            Emit8(0x89U);
            ModrmMem(src, base, disp);
        } else if (bytes == 4) {
            Rex(false, src, 0, base);
            Emit8(0x89U);
            ModrmMem(src, base, disp);
        } else if (bytes == 8) {
            Rex(true, src, 0, base);
            Emit8(0x89U);
            ModrmMem(src, base, disp);
        } else {
            Unsupported("invalid store_mem size");
        }
    }

    void MovzxR64R8(Reg dst, Reg src) {
        Rex(false, dst, 0, src, src >= 4);
        Emit8(0x0FU);
        Emit8(0xB6U);
        ModrmRr(dst, src);
    }
    void MovzxR64R16(Reg dst, Reg src) {
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xB7U);
        ModrmRr(dst, src);
    }
    void MovsxR64R8(Reg dst, Reg src) {
        Rex(true, dst, 0, src, true);
        Emit8(0x0FU);
        Emit8(0xBEU);
        ModrmRr(dst, src);
    }
    void MovsxR64R16(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xBFU);
        ModrmRr(dst, src);
    }
    void MovsxR64R32(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x63U);
        ModrmRr(dst, src);
    }

    // Width-specific ALU ops (bytes in {1, 2, 4, 8}): dst op= src.
    void AluRr(unsigned bytes, uint8_t op8, uint8_t op_wide, Reg dst, Reg src) {
        if (bytes == 1) {
            Rex(false, src, 0, dst, dst >= 4 || src >= 4);
            Emit8(op8);
            ModrmRr(src, dst);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, src, 0, dst);
            Emit8(op_wide);
            ModrmRr(src, dst);
        } else if (bytes == 4) {
            Rex(false, src, 0, dst);
            Emit8(op_wide);
            ModrmRr(src, dst);
        } else if (bytes == 8) {
            Rex(true, src, 0, dst);
            Emit8(op_wide);
            ModrmRr(src, dst);
        } else {
            Unsupported("invalid alu width");
        }
    }

    void AddRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x00U, 0x01U, d, s);
    }
    void AdcR64R64(Reg d, Reg s) {
        AluRr(8, 0x10U, 0x11U, d, s);
    }
    void SbbR64R64(Reg d, Reg s) {
        AluRr(8, 0x18U, 0x19U, d, s);
    }
    void OrRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x08U, 0x09U, d, s);
    }
    void AndRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x20U, 0x21U, d, s);
    }
    void SubRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x28U, 0x29U, d, s);
    }
    void XorRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x30U, 0x31U, d, s);
    }
    void CmpRr(unsigned b, Reg a, Reg breg) {
        AluRr(b, 0x38U, 0x39U, a, breg);
    }
    void TestRr(unsigned b, Reg a, Reg breg) {
        AluRr(b, 0x84U, 0x85U, a, breg);
    }

    void NotR(unsigned bytes, Reg r) {
        if (bytes == 1) {
            Rex(false, 0, 0, r, r >= 4);
            Emit8(0xF6U);
            ModrmRr(2, r);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(2, r);
        } else if (bytes == 4) {
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(2, r);
        } else if (bytes == 8) {
            Rex(true, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(2, r);
        } else {
            Unsupported("invalid not_r width");
        }
    }
    void NegR(unsigned bytes, Reg r) {
        if (bytes == 1) {
            Rex(false, 0, 0, r, r >= 4);
            Emit8(0xF6U);
            ModrmRr(3, r);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(3, r);
        } else if (bytes == 4) {
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(3, r);
        } else if (bytes == 8) {
            Rex(true, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(3, r);
        } else {
            Unsupported("invalid neg_r width");
        }
    }

    // x86-64 TSO atomic memory operations (1, 2, 4, or 8 bytes).
    // XCHG m, r has an implicit LOCK prefix on x86-64.
    void XchgMemR(unsigned bytes, Reg base, int32_t disp, Reg reg) {
        if (bytes == 1) {
            Rex(false, reg, 0, base, reg >= 4);
            Emit8(0x86U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, reg, 0, base);
            Emit8(0x87U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 4) {
            Rex(false, reg, 0, base);
            Emit8(0x87U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 8) {
            Rex(true, reg, 0, base);
            Emit8(0x87U);
            ModrmMem(reg, base, disp);
        } else {
            Unsupported("invalid xchg_mem_r width");
        }
    }
    void LockXaddMemR(unsigned bytes, Reg base, int32_t disp, Reg reg) {
        Emit8(0xF0U); // LOCK
        if (bytes == 1) {
            Rex(false, reg, 0, base, reg >= 4);
            Emit8(0x0FU);
            Emit8(0xC0U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, reg, 0, base);
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 4) {
            Rex(false, reg, 0, base);
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 8) {
            Rex(true, reg, 0, base);
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(reg, base, disp);
        } else {
            Unsupported("invalid lock_xadd_mem_r width");
        }
    }
    void LockCmpxchgMemR(unsigned bytes, Reg base, int32_t disp, Reg desired) {
        Emit8(0xF0U); // LOCK
        if (bytes == 1) {
            Rex(false, desired, 0, base, desired >= 4);
            Emit8(0x0FU);
            Emit8(0xB0U);
            ModrmMem(desired, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, desired, 0, base);
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(desired, base, disp);
        } else if (bytes == 4) {
            Rex(false, desired, 0, base);
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(desired, base, disp);
        } else if (bytes == 8) {
            Rex(true, desired, 0, base);
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(desired, base, disp);
        } else {
            Unsupported("invalid lock_cmpxchg_mem_r width");
        }
    }

    void XorR32R32(Reg dst, Reg src) {
        Rex(false, src, 0, dst);
        Emit8(0x31U);
        ModrmRr(src, dst);
    }

    void AddR64Imm32(Reg dst, int32_t imm) {
        if (imm == 0) {
            return;
        }
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(0, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(0, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void SubR64Imm32(Reg dst, int32_t imm) {
        if (imm == 0) {
            return;
        }
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(5, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(5, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void AndR64Imm32(Reg dst, int32_t imm) {
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(4, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(4, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void CmpR64Imm32(Reg dst, int32_t imm) {
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(7, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(7, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void NegR64(Reg dst) {
        Rex(true, 0, 0, dst);
        Emit8(0xF7U);
        ModrmRr(3, dst);
    }
    void TestR8Imm8(Reg dst, uint8_t imm) {
        Rex(false, 0, 0, dst, dst >= 4);
        Emit8(0xF6U);
        ModrmRr(0, dst);
        Emit8(imm);
    }
    void OrMem64Imm8(Reg base, int32_t disp, int8_t imm) {
        Rex(true, 0, 0, base);
        Emit8(0x83U);
        ModrmMem(1, base, disp);
        Emit8(static_cast<uint8_t>(imm));
    }

    // Signed multiply: 16/32/64 two-operand imul dst, src; for 8-bit uses `imul src` (AL * src ->
    // AX).
    void ImulRr(unsigned bytes, Reg dst, Reg src) {
        if (bytes == 1) {
            assert(dst == kRax);
            Rex(false, 0, 0, src, src >= 4);
            Emit8(0xF6U);
            ModrmRr(5, src);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, dst, 0, src);
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(dst, src);
        } else if (bytes == 4) {
            Rex(false, dst, 0, src);
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(dst, src);
        } else if (bytes == 8) {
            Rex(true, dst, 0, src);
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(dst, src);
        }
    }

    // Unsigned multiply: RAX * src -> RDX:RAX (or AX for 8-bit), sets CF/OF.
    void MulR(unsigned bytes, Reg src) {
        if (bytes == 1) {
            Rex(false, 0, 0, src, src >= 4);
            Emit8(0xF6U);
            ModrmRr(4, src);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, src);
            Emit8(0xF7U);
            ModrmRr(4, src);
        } else if (bytes == 4) {
            Rex(false, 0, 0, src);
            Emit8(0xF7U);
            ModrmRr(4, src);
        } else if (bytes == 8) {
            Rex(true, 0, 0, src);
            Emit8(0xF7U);
            ModrmRr(4, src);
        }
    }

    // Signed/unsigned divide: dividend in RAX, divisor in src (not RAX/RDX).
    // Result: quotient in RAX, remainder in RDX (or AH for 8-bit, moved to AL when `rem`).
    void Divmod(unsigned bytes, bool is_signed, bool want_rem, Reg divisor) {
        if (bytes == 1) {
            if (is_signed) {
                Emit8(0x66U);
                Emit8(0x98U); // cbw (AL -> AX)
                Rex(false, 0, 0, divisor, divisor >= 4);
                Emit8(0xF6U);
                ModrmRr(7, divisor); // idiv r8
            } else {
                MovzxR64R8(kRax, kRax); // zero AH
                Rex(false, 0, 0, divisor, divisor >= 4);
                Emit8(0xF6U);
                ModrmRr(6, divisor); // div r8
            }
            if (want_rem) {
                // shr eax, 8 -> AL = AH
                Emit8(0xC1U);
                ModrmRr(5, kRax);
                Emit8(8);
            }
            return;
        }
        if (is_signed) {
            if (bytes == 2) {
                Emit8(0x66U);
                Emit8(0x99U); // cwd
            } else if (bytes == 4) {
                Emit8(0x99U); // cdq
            } else {
                Emit8(0x48U);
                Emit8(0x99U); // cqo
            }
        } else {
            XorR32R32(kRdx, kRdx);
        }
        if (bytes == 2) {
            Emit8(0x66U);
        }
        Rex(bytes == 8, 0, 0, divisor);
        Emit8(0xF7U);
        ModrmRr(is_signed ? 7 : 6, divisor);
        if (want_rem) {
            MovR64R64(kRax, kRdx);
        }
    }

    // Shift dst by CL (ext: 4=SHL, 5=SHR, 7=SAR).
    void ShiftCl(unsigned bytes, uint8_t ext, Reg dst) {
        if (bytes == 1) {
            Rex(false, 0, 0, dst, dst >= 4);
            Emit8(0xD2U);
            ModrmRr(ext, dst);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, dst);
            Emit8(0xD3U);
            ModrmRr(ext, dst);
        } else if (bytes == 4) {
            Rex(false, 0, 0, dst);
            Emit8(0xD3U);
            ModrmRr(ext, dst);
        } else if (bytes == 8) {
            Rex(true, 0, 0, dst);
            Emit8(0xD3U);
            ModrmRr(ext, dst);
        }
    }

    void ShiftImm8(unsigned bytes, uint8_t ext, Reg dst, uint8_t count) {
        if (bytes == 2) {
            Emit8(0x66U);
        }
        Rex(bytes == 8, 0, 0, dst, bytes == 1 && dst >= 4);
        Emit8(bytes == 1 ? 0xC0U : 0xC1U);
        ModrmRr(ext, dst);
        Emit8(count);
    }
    void ShldR64R64Cl(Reg dst, Reg src) {
        Rex(true, src, 0, dst);
        Emit8(0x0FU);
        Emit8(0xA5U);
        ModrmRr(src, dst);
    }
    void ShrdR64R64Cl(Reg dst, Reg src) {
        Rex(true, src, 0, dst);
        Emit8(0x0FU);
        Emit8(0xADU);
        ModrmRr(src, dst);
    }

    void BswapR(unsigned bytes, Reg r) {
        if (bytes == 2) {
            ShiftImm8(2, 0 /* ROL */, r, 8);
        } else if (bytes == 4) {
            Rex(false, 0, 0, r);
            Emit8(0x0FU);
            Emit8(static_cast<uint8_t>(0xC8U + (r & 7U)));
        } else if (bytes == 8) {
            Rex(true, 0, 0, r);
            Emit8(0x0FU);
            Emit8(static_cast<uint8_t>(0xC8U + (r & 7U)));
        }
    }
    void BsfR64R64(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xBCU);
        ModrmRr(dst, src);
    }
    void BsrR64R64(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xBDU);
        ModrmRr(dst, src);
    }

    // SSE2 floating-point instructions
    void MovfpLoad(bool is_f64, Xmm dst, Reg base, int32_t disp) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, dst, 0, base);
        Emit8(0x0FU);
        Emit8(0x10U);
        ModrmMem(dst, base, disp);
    }
    void MovfpStore(bool is_f64, Reg base, int32_t disp, Xmm src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, src, 0, base);
        Emit8(0x0FU);
        Emit8(0x11U);
        ModrmMem(src, base, disp);
    }
    void MovfpRr(bool is_f64, Xmm dst, Xmm src) {
        if (dst == src) {
            return;
        }
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x10U);
        ModrmRr(dst, src);
    }
    void MovXmmGpr(bool is_64, Xmm dst, Reg src) {
        Emit8(0x66U);
        Rex(is_64, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x6EU);
        ModrmRr(dst, src);
    }
    void MovGprXmm(bool is_64, Reg dst, Xmm src) {
        Emit8(0x66U);
        Rex(is_64, src, 0, dst);
        Emit8(0x0FU);
        Emit8(0x7EU);
        ModrmRr(src, dst);
    }
    void Pshufd(Xmm dst, Xmm src, uint8_t imm8) {
        Emit8(0x66U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x70U);
        ModrmRr(dst, src);
        Emit8(imm8);
    }
    void FpBinop(bool is_f64, uint8_t op, Xmm dst, Xmm src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(op); // 0x58=add, 0x5C=sub, 0x59=mul, 0x5E=div, 0x51=sqrt
        ModrmRr(dst, src);
    }
    void Ucomi(bool is_f64, Xmm a, Xmm b) {
        if (is_f64) {
            Emit8(0x66U);
        }
        Rex(false, a, 0, b);
        Emit8(0x0FU);
        Emit8(0x2EU);
        ModrmRr(a, b);
    }
    void CvtSi2fp(bool is_f64, bool is_i64, Xmm dst, Reg src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(is_i64, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x2AU);
        ModrmRr(dst, src);
    }
    void CvttFp2si(bool is_f64, bool is_i64, Reg dst, Xmm src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(is_i64, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x2CU);
        ModrmRr(dst, src);
    }
    void Cvtss2sd(Xmm dst, Xmm src) {
        Emit8(0xF3U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x5AU);
        ModrmRr(dst, src);
    }
    void Cvtsd2ss(Xmm dst, Xmm src) {
        Emit8(0xF2U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x5AU);
        ModrmRr(dst, src);
    }
    // x87 FPU load/store for 3- and 4-float aggregate returns (LLVM RetCC_X86_64_C ST0/ST1).
    void X87Fld(bool is_f64, Reg base, int32_t disp) {
        Rex(false, 0, 0, base);
        Emit8(is_f64 ? 0xDDU : 0xD9U);
        ModrmMem(0, base, disp);
    }
    void X87Fstp(bool is_f64, Reg base, int32_t disp) {
        Rex(false, 0, 0, base);
        Emit8(is_f64 ? 0xDDU : 0xD9U);
        ModrmMem(3, base, disp);
    }
    void X87Fldz() {
        Emit8(0xD9U);
        Emit8(0xEEU);
    }
    void X87FstpSt0() {
        Emit8(0xDDU);
        Emit8(0xD8U);
    }

  private:
    std::vector<uint8_t> code_;
    std::vector<ObjReloc> relocs_;
    struct Fixup {
        uint32_t patch_off;
        uint32_t label;
    };
    std::vector<int32_t> label_pos_;
    std::vector<Fixup> fixups_;
};

// ============================================================================
// Layer 3: Compact Per-Function IR Recorded by FastX64Sink
// ============================================================================

// Tagged Ref encoding (non-null):
//   tag 1: module value index (globals, null ptr, function addresses)
//   tag 2: function value index (params, allocas, constants, SSA results)
Ref EncodeRef(uint32_t idx, uintptr_t tag) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr): tagged 2-bit Ref handle
    return Ref{reinterpret_cast<const void*>((static_cast<uintptr_t>(idx) << 2U) | tag)};
}
bool IsModRef(Ref r) {
    return (reinterpret_cast<uintptr_t>(r.p) & 3U) == 1U;
}
bool IsFnRef(Ref r) {
    return (reinterpret_cast<uintptr_t>(r.p) & 3U) == 2U;
}
uint32_t DecodeIdx(Ref r) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(r.p) >> 2U);
}

struct ModVal {
    enum Kind : uint8_t { kNullPtr, kSymbolAddr } kind = kNullPtr;
    std::string symbol;
};

enum class ValKind : uint8_t {
    kSlot,       // value stored in stack frame at [rbp - rbp_off]
    kAllocaPtr,  // address of stack alloca at [rbp - rbp_off] (materialized via lea)
    kImmInt,     // compile-time integer constant
    kImmFloat,   // compile-time float/double bit pattern
    kPoison,     // undef/poison (0 bytes)
    kGlobalAddr, // symbol + constant byte addend
};

struct FnVal {
    ValKind kind = ValKind::kSlot;
    IrType type;
    int32_t rbp_off = 0; // positive offset below RBP -> [rbp - rbp_off]
    uint64_t imm = 0;
    uint64_t imm_hi = 0; // upper 64 bits for i128 ImmInt
    std::string sym;
    int64_t addend = 0;
    std::optional<bool> known_bool;
    bool folded_gep = false;
    bool is_const_int = false;
};

enum class InstKind : uint8_t {
    kLoad,
    kStore,
    kAtomicLoad,
    kAtomicStore,
    kAtomicRmw,
    kCmpXchg,
    kFence,
    kGep,
    kICmp,
    kFCmp,
    kSelect,
    kBinary,
    kFNeg,
    kCast,
    kExtract,
    kInsert,
    kCall,
    kCallIndirect,
    kBr,
    kCondBr,
    kSwitch,
    kRet,
    kRetVoid,
    kUnreachable,
};

struct FastInst {
    InstKind kind = InstKind::kUnreachable;
    uint32_t result = 0; // fn val index (0 = void)
    IrType type;
    IrType type2; // from-type for Cast, source-type for Gep, aggregate for Extract/Insert, elem for
                  // CmpXchg
    Ref a{};
    Ref b{};
    Ref c{};         // sret or select-false or insert-elem or cmpxchg-desired
    uint32_t op = 0; // Pred / FPred / BinOp / CastOp / AtomicOrder / AtomicRmw / field index
    Callee callee;
    std::vector<Ref> args;
    std::vector<std::pair<IrType, Ref>> gep_indices;
    uint32_t target1 = 0;
    uint32_t target2 = 0;
    std::vector<std::pair<Ref, uint32_t>> switch_cases;
    uint32_t dbg_line = 0;
    uint32_t dbg_col = 0;
};

struct PhiEdgeCopy {
    uint32_t dest_val = 0;
    Ref src{};
    IrType type;
};

struct FastBlock {
    std::string name;
    bool begun = false;
    std::vector<FastInst> insts;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map/std::map move allocates on MSVC
struct FastFunc {
    std::string name;
    ObjLinkage linkage = ObjLinkage::kLocal;
    Callee callee;
    std::vector<std::string> param_names;          // includes "%ret" first if callee.sret
    std::vector<uint32_t> param_vals;              // fn val index per param
    std::vector<std::pair<Ref, Ref>> frame_stores; // (val, dest)
    std::vector<IrType> frame_store_types;
    std::vector<FnVal> vals;
    std::vector<FastBlock> blocks;
    std::unordered_map<std::string, uint32_t> block_map;
    // Key: (pred_block << 32) | succ_block -> list of PHI copies on that edge
    std::map<uint64_t, std::vector<PhiEdgeCopy>> phi_copies;
    std::unordered_map<std::string, uint32_t> param_map;
    // Per-function debug info (--debug=lines)
    bool has_debug = false;
    bool is_artificial = false;
    uint32_t dbg_file_idx = 0;
    std::string dbg_name;
    uint32_t dbg_line = 0;
};

// Check if a Callee signature can be lowered with exact ABI parity to LLVM on x86_64.
struct AbiReturnPlan {
    bool is_void = true;
    bool is_struct = false;
    struct Leaf {
        IrType type;
        uint64_t offset = 0;
        bool is_fp = false;
        uint8_t reg_idx = 0; // 0..2 -> RAX/RDX/RCX, or 0..1 -> XMM0/XMM1
    };
    std::vector<Leaf> leaves;
};

void CheckParamAttrs(const Attributes& attrs) {
    if (attrs.byval || attrs.stack_align != 0) {
        Unsupported("byval/alignstack ABI attribute not supported in fast_x64");
    }
    for (const auto k : attrs.kinds) {
        if (k == Attribute::InReg) {
            Unsupported("inreg attribute not supported in fast_x64");
        }
    }
}

AbiReturnPlan PlanReturnAbi(const IrTypes& types, const Callee& callee) {
    if (callee.call_conv != 0) {
        Unsupported("non-default calling convention not supported in fast_x64");
    }
    CheckParamAttrs(callee.result_attributes);
    for (const auto& pa : callee.param_attributes) {
        CheckParamAttrs(pa);
    }
    CheckSupportedType(types, callee.result);
    for (const auto pt : callee.params) {
        CheckSupportedType(types, pt);
    }
    AbiReturnPlan plan;
    if (callee.result->kind == IrTypeNode::Void) {
        plan.is_void = true;
        return plan;
    }
    if (IsI128(callee.result)) {
        plan.is_void = false;
        plan.is_struct = false;
        plan.leaves.push_back({types.i64(), 0, false, 0});
        plan.leaves.push_back({types.i64(), 8, false, 1});
        return plan;
    }
    if (IsScalarType(callee.result)) {
        plan.is_void = false;
        plan.is_struct = false;
        plan.leaves.push_back({callee.result, 0, IsFpType(callee.result), 0});
        return plan;
    }
    if (callee.result->kind == IrTypeNode::Struct || callee.result->kind == IrTypeNode::Array) {
        plan.is_void = false;
        plan.is_struct = true;
        uint8_t int_idx = 0;
        uint8_t fp_idx = 0;
        auto collect_ret = [&](auto& self, IrType t, uint64_t base_off) -> void {
            if (IrTypes::is_align_marker(t)) {
                return;
            }
            if (IsI128(t)) {
                if (int_idx + 2 > 3) {
                    Unsupported("aggregate return with >3 int leaves -> LLVM fallback");
                }
                plan.leaves.push_back({types.i64(), base_off, false, int_idx++});
                plan.leaves.push_back({types.i64(), base_off + 8, false, int_idx++});
                return;
            }
            if (IsScalarType(t)) {
                if (IsFpType(t)) {
                    if (fp_idx >= 4) {
                        Unsupported("aggregate return with >4 float leaves -> LLVM fallback");
                    }
                    plan.leaves.push_back({t, base_off, true, fp_idx++});
                } else {
                    if (int_idx >= 3) {
                        Unsupported("aggregate return with >3 int leaves -> LLVM fallback");
                    }
                    plan.leaves.push_back({t, base_off, false, int_idx++});
                }
                return;
            }
            if (t->kind == IrTypeNode::Struct) {
                const auto* fields = types.fields(t);
                if (!fields) {
                    Unsupported("opaque struct return");
                }
                for (size_t i = 0; i < fields->size(); ++i) {
                    const IrType ft = (*fields)[i];
                    if (IrTypes::is_align_marker(ft)) {
                        continue;
                    }
                    self(self, ft, base_off + PhysicalFieldOffset(types, t, i));
                }
                return;
            }
            if (t->kind == IrTypeNode::Array) {
                const uint64_t elem_sz = types.alloc_size(t->element);
                for (uint64_t i = 0; i < t->length; ++i) {
                    self(self, t->element, base_off + i * elem_sz);
                }
                return;
            }
            Unsupported("unsupported return type in fast_x64");
        };
        collect_ret(collect_ret, callee.result, 0);
        if (plan.leaves.empty()) {
            plan.is_void = true;
        }
        return plan;
    }
    Unsupported("unsupported return type in fast_x64");
}

struct AbiParamLeaf {
    uint32_t param_index = 0; // index in expanded parameter list (including sret at 0 if sret)
    uint64_t field_offset = 0;
    IrType type;
    bool is_fp = false;
    bool zext = false;
    bool sext = false;
    bool in_reg = false;
    uint8_t reg = 0;        // Reg or Xmm
    int32_t stack_slot = 0; // 0-based outgoing stack slot index
    uint8_t i128_half = 0;  // 0 = normal, 1 = i128 lo half, 2 = i128 hi half
};

struct AbiCallPlan {
    std::vector<AbiParamLeaf> leaves;
    uint32_t outgoing_bytes = 0; // bytes needed at [rsp + 0 .. outgoing_bytes)
    uint8_t xmm_args = 0;        // SysV register arguments, including fixed parameters
};

// Plan register/stack assignments for all incoming/outgoing parameters of `callee`.
AbiCallPlan PlanCallAbi(const IrTypes& types, const Callee& callee, bool is_windows) {
    AbiCallPlan plan;
    uint32_t p_idx = 0;
    auto expand_param = [&](IrType pt, const Attributes* attrs) {
        bool zext = false, sext = false;
        if (attrs) {
            for (const auto k : attrs->kinds) {
                if (k == Attribute::ZeroExt) {
                    zext = true;
                } else if (k == Attribute::SignExt) {
                    sext = true;
                }
            }
        }
        if (IsI128(pt)) {
            plan.leaves.push_back({p_idx, 0, types.i64(), false, false, false, false, 0, 0, 1});
            plan.leaves.push_back({p_idx, 8, types.i64(), false, false, false, false, 0, 0, 2});
            ++p_idx;
            return;
        }
        if (IsScalarType(pt)) {
            plan.leaves.push_back({p_idx, 0, pt, IsFpType(pt),
                                   zext || (pt->kind == IrTypeNode::Int && pt->bits == 1), sext,
                                   false, 0, 0, 0});
            ++p_idx;
            return;
        }
        if (pt->kind == IrTypeNode::Struct || pt->kind == IrTypeNode::Array) {
            auto collect_param = [&](auto& self, IrType t, uint64_t base_off) -> void {
                if (IrTypes::is_align_marker(t)) {
                    return;
                }
                if (IsI128(t)) {
                    plan.leaves.push_back(
                        {p_idx, base_off, types.i64(), false, false, false, false, 0, 0, 1});
                    plan.leaves.push_back(
                        {p_idx, base_off + 8, types.i64(), false, false, false, false, 0, 0, 2});
                    return;
                }
                if (IsScalarType(t)) {
                    plan.leaves.push_back({p_idx, base_off, t, IsFpType(t),
                                           t->kind == IrTypeNode::Int && t->bits == 1, false, false,
                                           0, 0, 0});
                    return;
                }
                if (t->kind == IrTypeNode::Struct) {
                    const auto* fields = types.fields(t);
                    if (!fields) {
                        Unsupported("opaque struct parameter in fast_x64");
                    }
                    for (size_t i = 0; i < fields->size(); ++i) {
                        const IrType ft = (*fields)[i];
                        if (IrTypes::is_align_marker(ft)) {
                            continue;
                        }
                        self(self, ft, base_off + PhysicalFieldOffset(types, t, i));
                    }
                    return;
                }
                if (t->kind == IrTypeNode::Array) {
                    const uint64_t elem_sz = types.alloc_size(t->element);
                    for (uint64_t i = 0; i < t->length; ++i) {
                        self(self, t->element, base_off + i * elem_sz);
                    }
                    return;
                }
                Unsupported("unsupported parameter type in fast_x64");
            };
            collect_param(collect_param, pt, 0);
            ++p_idx;
            return;
        }
        Unsupported("unsupported parameter type in fast_x64");
    };

    if (callee.sret) {
        expand_param(types.ptr(), nullptr);
    }
    for (size_t i = 0; i < callee.params.size(); ++i) {
        const Attributes* pa =
            i < callee.param_attributes.size() ? &callee.param_attributes[i] : nullptr;
        expand_param(callee.params[i], pa);
    }

    if (is_windows) {
        static constexpr Reg kWinInt[4] = {kRcx, kRdx, kR8, kR9};
        static constexpr Xmm kWinFp[4] = {kXmm0, kXmm1, kXmm2, kXmm3};
        uint32_t slot = 0;
        for (auto& leaf : plan.leaves) {
            if (slot < 4) {
                leaf.in_reg = true;
                leaf.reg = leaf.is_fp ? static_cast<uint8_t>(kWinFp[slot])
                                      : static_cast<uint8_t>(kWinInt[slot]);
            } else {
                leaf.in_reg = false;
                leaf.stack_slot = static_cast<int32_t>(slot - 4);
            }
            ++slot;
        }
        const uint32_t stack_slots = slot > 4 ? (slot - 4) : 0;
        plan.outgoing_bytes = 32U + stack_slots * 8U;
    } else {
        static constexpr Reg kSysVInt[6] = {kRdi, kRsi, kRdx, kRcx, kR8, kR9};
        static constexpr Xmm kSysVFp[8] = {kXmm0, kXmm1, kXmm2, kXmm3, kXmm4, kXmm5, kXmm6, kXmm7};
        uint32_t ic = 0, fc = 0, stack_slots = 0;
        for (size_t i = 0; i < plan.leaves.size(); ++i) {
            auto& leaf = plan.leaves[i];
            if (leaf.i128_half == 1 && i + 1 < plan.leaves.size() &&
                plan.leaves[i + 1].i128_half == 2) {
                auto& hi = plan.leaves[i + 1];
                if (ic + 2 <= 6) {
                    leaf.in_reg = true;
                    leaf.reg = static_cast<uint8_t>(kSysVInt[ic++]);
                    hi.in_reg = true;
                    hi.reg = static_cast<uint8_t>(kSysVInt[ic++]);
                } else {
                    if (stack_slots & 1U) {
                        ++stack_slots; // 16-byte stack alignment for i128 on SysV
                    }
                    leaf.in_reg = false;
                    leaf.stack_slot = static_cast<int32_t>(stack_slots++);
                    hi.in_reg = false;
                    hi.stack_slot = static_cast<int32_t>(stack_slots++);
                }
                ++i;
            } else if (leaf.is_fp) {
                if (fc < 8) {
                    leaf.in_reg = true;
                    leaf.reg = static_cast<uint8_t>(kSysVFp[fc++]);
                } else {
                    leaf.in_reg = false;
                    leaf.stack_slot = static_cast<int32_t>(stack_slots++);
                }
            } else {
                if (ic < 6) {
                    leaf.in_reg = true;
                    leaf.reg = static_cast<uint8_t>(kSysVInt[ic++]);
                } else {
                    leaf.in_reg = false;
                    leaf.stack_slot = static_cast<int32_t>(stack_slots++);
                }
            }
        }
        plan.xmm_args = static_cast<uint8_t>(fc);
        plan.outgoing_bytes = stack_slots * 8U;
    }
    return plan;
}

// ============================================================================
// Layer 4: FastX64Sink (implements crux::lowering::Sink) + Code Generator
// ============================================================================

class FastX64Sink final : public Sink {
  public:
    FastX64Sink(IrTypes& ir_types, bool is_windows, bool debug_lines = false)
        : types_(ir_types), is_windows_(is_windows), debug_lines_(debug_lines) {
        // Reserve module value 0 as null sentinel; 1 as NullPtr.
        mod_vals_.push_back(ModVal{ModVal::kNullPtr, {}});
        null_ptr_ref_ = EncodeRef(0, 1);
    }

    // --- Debug Info Hooks (--debug=lines) ---

    void debug_file(const std::string& directory, const std::string& file) override {
        if (!debug_lines_) {
            return;
        }
        const std::string key = directory + '\0' + file;
        if (const auto it = dbg_file_map_.find(key); it != dbg_file_map_.end()) {
            cur_dbg_file_idx_ = it->second;
            has_dbg_file_ = true;
            return;
        }
        const auto idx = static_cast<uint32_t>(dbg_files_.size());
        dbg_files_.push_back(DbgFile{directory, file});
        dbg_file_map_.emplace(key, idx);
        cur_dbg_file_idx_ = idx;
        has_dbg_file_ = true;
    }

    void debug_function(const std::string& name, const std::string& /*link_name*/, size_t line,
                        const lowering::DebugSignature& /*signature*/) override {
        if (!debug_lines_ || !has_dbg_file_) {
            return;
        }
        cur_.has_debug = true;
        cur_.is_artificial = false;
        cur_.dbg_file_idx = cur_dbg_file_idx_;
        cur_.dbg_name = name;
        cur_.dbg_line = static_cast<uint32_t>(line);
        cur_dbg_line_ = static_cast<uint32_t>(line);
        cur_dbg_col_ = 1;
    }

    void debug_artificial(const std::string& link_name) override {
        if (!debug_lines_ || !has_dbg_file_) {
            return;
        }
        cur_.has_debug = true;
        cur_.is_artificial = true;
        cur_.dbg_file_idx = cur_dbg_file_idx_;
        cur_.dbg_name = link_name;
        cur_.dbg_line = 0;
        cur_dbg_line_ = 0;
        cur_dbg_col_ = 0;
    }

    void location(size_t line, size_t column) override {
        if (!debug_lines_) {
            return;
        }
        cur_dbg_line_ = static_cast<uint32_t>(line);
        cur_dbg_col_ = static_cast<uint32_t>(column);
    }

    // --- Module-level Sink methods ---

    void named_type(IrType, IrType) override {
        // IrTypes already registered the body before calling Sink::named_type.
    }

    Ref global(const std::string& name, const std::string& linkage_str, IrType type,
               const Init& init) override {
        CheckSupportedType(types_, type);
        const std::string sym = Unsigiled(name);
        ObjLinkage link = ObjLinkage::kExternal;
        bool is_const = false;
        std::string tok;
        for (size_t i = 0; i <= linkage_str.size(); ++i) {
            if (i == linkage_str.size() || linkage_str[i] == ' ') {
                if (!tok.empty()) {
                    if (tok == "private" || tok == "internal") {
                        link = ObjLinkage::kLocal;
                    } else if (tok == "unnamed_addr") {
                        // fine
                    } else if (tok == "constant") {
                        is_const = true;
                    } else if (tok == "global") {
                        is_const = false;
                    } else if (tok == "dllexport") {
                        Unsupported("dllexport global -> LLVM fallback");
                    } else {
                        Unsupported("unsupported global linkage token: " + tok);
                    }
                    tok.clear();
                }
            } else {
                tok.push_back(linkage_str[i]);
            }
        }
        AddDataGlobal(sym, type, &init, !is_const, static_cast<uint32_t>(types_.alignment(type)),
                        link, false);
        return InternModSym(sym);
    }

    Ref external_global(const std::string& name, IrType type, bool dllimport) override {
        if (dllimport) {
            Unsupported("dllimport global -> LLVM fallback");
        }
        CheckSupportedType(types_, type);
        return InternModSym(Unsigiled(name));
    }

    Ref static_storage(const std::string& name, IrType type, const Init* init, bool writable,
                       uint64_t align, ThreadLocal tls) override {
        if (tls != ThreadLocal::none) {
            Unsupported("thread_local static -> LLVM fallback");
        }
        CheckSupportedType(types_, type);
        const std::string sym = Unsigiled(name);
        if (init) {
            const uint32_t a =
                static_cast<uint32_t>(std::max<uint64_t>(align, types_.alignment(type)));
            AddDataGlobal(sym, type, init, writable, a, ObjLinkage::kHidden, false);
        }
        return InternModSym(sym);
    }

    void declare(const Callee&) override {}
    void declare_external(const Callee&) override {}

    void entry_point(const Callee& main_callee, const Attributes&,
                     const StartupHooks& hooks) override {
        const auto main_ret_plan = PlanReturnAbi(types_, main_callee);
        (void)main_ret_plan;
        // Build a synthetic FastFunc for C `main`.
        Callee c_main;
        c_main.name = "main";
        c_main.result = types_.i32();
        std::vector<Parameter> c_params;
        if (hooks.takes_arguments()) {
            c_main.params = {types_.i32(), types_.ptr()};
            c_params = {{{}, "%argc"}, {{}, "%argv"}};
        }
        define("external", c_main, c_params, {});
        open("main", types_.i32());
        debug_artificial("main");

        auto call_hook = [&](const char* nm, std::vector<IrType> pts,
                             const std::vector<Ref>& args) {
            Callee hc;
            hc.name = nm;
            hc.result = types_.void_type();
            hc.params = std::move(pts);
            call(hc, args, {});
        };
        if (hooks.args) {
            call_hook("crux_rt_set_args", {types_.i32(), types_.ptr()},
                      {parameter("%argc"), parameter("%argv")});
        }
        if (hooks.ignore_sigpipe) {
            call_hook("crux_rt_ignore_sigpipe", {}, {});
        }
        if (hooks.main_thread) {
            call_hook("crux_rt_record_main_thread", {}, {});
        }
        if (hooks.executable) {
            call_hook("crux_rt_mark_executable", {}, {});
        }
        if (!hooks.panic_hook.empty()) {
            Callee ph;
            ph.name = hooks.panic_hook;
            ph.result = types_.void_type();
            ph.params = {types_.ptr()};
            call_hook("crux_rt_set_panic_hook", {types_.ptr()}, {function_address(ph)});
        }
        const Ref res = call(main_callee, {}, {});
        if (main_callee.result->kind == IrTypeNode::Int) {
            Ref status = res;
            if (main_callee.result->bits > 32) {
                status = cast(CastOp::Trunc, main_callee.result, res, types_.i32());
            } else if (main_callee.result->bits < 32) {
                status = cast(hooks.signed_status ? CastOp::Sext : CastOp::Zext, main_callee.result,
                              res, types_.i32());
            }
            ret(types_.i32(), status);
        } else {
            ret(types_.i32(), integer(types_.i32(), "0"));
        }
        close();
    }

    void fuzz_entry_point(const Callee&, const Attributes&) override {
        Unsupported("fuzz_entry_point -> LLVM fallback");
    }

    void test_entry_point(const std::vector<Callee>& tests, const std::string& list,
                          const Attributes& attributes) override {
        EmitRunnerEntryPoint("crux_test_main", ".test.table", ".test.list", tests, list,
                                attributes);
    }

    void bench_entry_point(const std::vector<Callee>& benches, const std::string& list,
                           const Attributes& attributes) override {
        EmitRunnerEntryPoint("crux_bench_main", ".bench.table", ".bench.list", benches, list,
                                attributes);
    }

    // --- Function-level Sink methods ---

    void define(const std::string& linkage_str, const Callee& callee,
                const std::vector<Parameter>& parameter_list, const Attributes&) override {
        if (callee.variadic) {
            Unsupported("variadic definition not supported in fast_x64");
        }
        (void)PlanReturnAbi(types_, callee);
        (void)PlanCallAbi(types_, callee, is_windows_);

        ObjLinkage link = ObjLinkage::kLocal;
        if (linkage_str == "internal" || linkage_str == "private") {
            link = ObjLinkage::kLocal;
        } else if (linkage_str == "external") {
            link = ObjLinkage::kExternal;
        } else if (linkage_str == "hidden") {
            link = ObjLinkage::kHidden;
        } else if (linkage_str == "linkonce_odr hidden") {
            link = ObjLinkage::kLinkOnceOdr;
        } else if (linkage_str == "dllexport") {
            Unsupported("dllexport function -> LLVM fallback");
        } else {
            Unsupported("unknown function linkage: " + linkage_str);
        }

        cur_ = FastFunc{};
        cur_.name = lowering::symbol_of(callee);
        cur_.linkage = link;
        cur_.callee = callee;
        // Reserve value 0 as unused sentinel
        cur_.vals.push_back(FnVal{});

        if (callee.sret) {
            const uint32_t v = AddFnVal(ValKind::kSlot, types_.ptr());
            cur_.param_names.emplace_back("%ret");
            cur_.param_vals.push_back(v);
            cur_.param_map.emplace("%ret", v);
        }
        if (parameter_list.size() != callee.params.size()) {
            Unsupported("parameter count mismatch");
        }
        for (size_t i = 0; i < parameter_list.size(); ++i) {
            const uint32_t v = AddFnVal(ValKind::kSlot, callee.params[i]);
            cur_.param_names.push_back(parameter_list[i].name);
            cur_.param_vals.push_back(v);
            cur_.param_map.emplace(parameter_list[i].name, v);
        }
    }

    void open(const std::string&, IrType) override {
        cur_.blocks.clear();
        cur_.block_map.clear();
        cur_block_ = GetOrCreateBlock("entry");
        cur_.blocks[cur_block_].begun = true;
        cur_dbg_line_ = 0;
        cur_dbg_col_ = 0;
    }

    void close() override {
        for (const auto& b : cur_.blocks) {
            if (!b.begun) {
                Unsupported("unbound basic block: " + b.name);
            }
        }
        funcs_.push_back(std::move(cur_));
        cur_ = FastFunc{};
        cur_block_ = 0;
    }

    void begin(const std::string& label) override {
        cur_block_ = GetOrCreateBlock(label);
        cur_.blocks[cur_block_].begun = true;
    }

    Ref parameter(const std::string& name) override {
        const auto it = cur_.param_map.find(name);
        if (it == cur_.param_map.end()) {
            Unsupported("unknown parameter: " + name);
        }
        return EncodeRef(it->second, 2);
    }

    Ref frame_alloca(const std::string&, IrType type) override {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kAllocaPtr, type);
        return EncodeRef(v, 2);
    }

    void frame_store(Ref value, IrType type, Ref dest) override {
        CheckSupportedType(types_, type);
        cur_.frame_stores.emplace_back(value, dest);
        cur_.frame_store_types.push_back(type);
    }

    Ref integer(IrType type, const std::string& digits) override {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kImmInt, type);
        auto& fv = cur_.vals[v];
        const auto [lo, hi] = ParseDecimalU128(digits, type->bits);
        fv.imm = lo;
        fv.imm_hi = hi;
        fv.is_const_int = true;
        if (digits == "0" || digits == "1") {
            fv.known_bool = (digits == "1");
        }
        return EncodeRef(v, 2);
    }

    Ref floating(IrType type, const std::string& bits) override {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kImmFloat, type);
        cur_.vals[v].imm = ParseFloatBits(type, bits);
        return EncodeRef(v, 2);
    }

    Ref poison(IrType type) override {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kPoison, type);
        return EncodeRef(v, 2);
    }

    Ref boolean(bool value) override {
        const uint32_t v = AddFnVal(ValKind::kImmInt, types_.i1());
        cur_.vals[v].imm = value ? 1ULL : 0ULL;
        cur_.vals[v].known_bool = value;
        cur_.vals[v].is_const_int = true;
        return EncodeRef(v, 2);
    }

    std::optional<bool> known_bool(Ref value) const override {
        if (IsFnRef(value)) {
            return cur_.vals[DecodeIdx(value)].known_bool;
        }
        return std::nullopt;
    }

    Ref load(IrType type, Ref from) override {
        return load_access(type, from, 0, false);
    }
    void store(IrType type, Ref value, Ref dest) override {
        store_access(type, value, dest, 0, false);
    }
    Ref null_pointer() override {
        return null_ptr_ref_;
    }

    Ref load_access(IrType type, Ref from, unsigned, bool) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kLoad;
        inst.result = res;
        inst.type = type;
        inst.a = from;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    void store_access(IrType type, Ref value, Ref dest, unsigned, bool) override {
        CheckSupportedType(types_, type);
        FastInst inst;
        inst.kind = InstKind::kStore;
        inst.type = type;
        inst.a = value;
        inst.b = dest;
        PushInst(std::move(inst));
    }

    static void CheckAtomicScalar(IrType type) {
        if (type->kind == IrTypeNode::Ptr) {
            return;
        }
        if (type->kind == IrTypeNode::Int &&
            (type->bits == 8 || type->bits == 16 || type->bits == 32 || type->bits == 64)) {
            return;
        }
        Unsupported("atomic on unsupported type -> LLVM fallback");
    }

    Ref atomic_load(IrType type, Ref from, unsigned /*align*/, AtomicOrder order) override {
        CheckAtomicScalar(type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kAtomicLoad;
        inst.result = res;
        inst.type = type;
        inst.a = from;
        inst.op = static_cast<uint32_t>(order);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }
    void atomic_store(IrType type, Ref value, Ref dest, unsigned /*align*/,
                      AtomicOrder order) override {
        CheckAtomicScalar(type);
        FastInst inst;
        inst.kind = InstKind::kAtomicStore;
        inst.type = type;
        inst.a = value;
        inst.b = dest;
        inst.op = static_cast<uint32_t>(order);
        PushInst(std::move(inst));
    }
    Ref atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned /*align*/,
                   AtomicOrder /*order*/) override {
        CheckAtomicScalar(type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kAtomicRmw;
        inst.result = res;
        inst.type = type;
        inst.a = dest;
        inst.b = value;
        inst.op = static_cast<uint32_t>(op);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }
    Ref cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned /*align*/,
                AtomicOrder /*success*/, AtomicOrder /*failure*/, bool /*weak*/) override {
        CheckAtomicScalar(type);
        const IrType pair_ty = types_.literal({type, types_.i1()}, true);
        const uint32_t res = AddFnVal(ValKind::kSlot, pair_ty);
        FastInst inst;
        inst.kind = InstKind::kCmpXchg;
        inst.result = res;
        inst.type = pair_ty;
        inst.type2 = type;
        inst.a = dest;
        inst.b = expected;
        inst.c = desired;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }
    void fence(AtomicOrder order, bool single_thread) override {
        FastInst inst;
        inst.kind = InstKind::kFence;
        inst.op = static_cast<uint32_t>(order);
        inst.target1 = single_thread ? 1U : 0U;
        PushInst(std::move(inst));
    }
    void black_box_barrier(Ref) override {
        // At O0 with no optimization passes, values stay in memory slots; barrier is a no-op.
    }

    Ref gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
            bool) override {
        CheckSupportedType(types_, source);
        bool all_const = true;
        // GEP sign-extends indices, then scales and adds modulo the pointer width.
        // Even checked code can contain a constant GEP on the untaken side of a guard.
        uint64_t const_off = 0;
        IrType cur_ty = source;
        for (size_t i = 0; i < indices.size(); ++i) {
            const Ref idx_ref = indices[i].second;
            const bool is_ci = IsFnRef(idx_ref) && cur_.vals[DecodeIdx(idx_ref)].is_const_int;
            int64_t ci_val = 0;
            if (is_ci) {
                const auto& fv = cur_.vals[DecodeIdx(idx_ref)];
                const unsigned bits = fv.type->bits;
                if (bits == 64) {
                    ci_val = static_cast<int64_t>(fv.imm);
                } else if (bits == 32) {
                    ci_val = static_cast<int64_t>(static_cast<int32_t>(fv.imm));
                } else if (bits == 16) {
                    ci_val = static_cast<int64_t>(static_cast<int16_t>(fv.imm));
                } else if (bits == 8) {
                    const uint8_t u8 = static_cast<uint8_t>(fv.imm);
                    ci_val =
                        (u8 & 0x80U) ? (static_cast<int64_t>(u8) - 256) : static_cast<int64_t>(u8);
                } else if (bits == 1) {
                    ci_val = (fv.imm & 1ULL) ? -1LL : 0LL;
                } else {
                    Unsupported("unsupported GEP index width");
                }
            }
            if (i == 0) {
                if (is_ci) {
                    const_off += static_cast<uint64_t>(ci_val) * types_.alloc_size(cur_ty);
                } else {
                    all_const = false;
                }
            } else if (cur_ty->kind == IrTypeNode::Array) {
                cur_ty = cur_ty->element;
                if (is_ci) {
                    const_off += static_cast<uint64_t>(ci_val) * types_.alloc_size(cur_ty);
                } else {
                    all_const = false;
                }
            } else if (cur_ty->kind == IrTypeNode::Struct) {
                if (!is_ci || ci_val < 0) {
                    Unsupported("non-constant struct GEP index");
                }
                const auto fi = static_cast<size_t>(ci_val);
                const_off += PhysicalFieldOffset(types_, cur_ty, fi);
                cur_ty = (*types_.fields(cur_ty))[fi];
            } else {
                Unsupported("GEP into non-aggregate");
            }
        }

        // Fold constant GEPs on globals / null / folded GEPs (matching LlvmSink::folded).
        const bool const_base =
            IsModRef(base) || (IsFnRef(base) && cur_.vals[DecodeIdx(base)].folded_gep);
        if (all_const && const_base) {
            if (IsModRef(base)) {
                const auto& mv = mod_vals_[DecodeIdx(base)];
                if (mv.kind == ModVal::kNullPtr) {
                    const uint32_t v = AddFnVal(ValKind::kImmInt, types_.ptr());
                    cur_.vals[v].imm = const_off;
                    cur_.vals[v].folded_gep = true;
                    return EncodeRef(v, 2);
                }
                const uint32_t v = AddFnVal(ValKind::kGlobalAddr, types_.ptr());
                cur_.vals[v].sym = mv.symbol;
                cur_.vals[v].addend = static_cast<int64_t>(const_off);
                cur_.vals[v].folded_gep = true;
                return EncodeRef(v, 2);
            }
            const FnVal base_copy = cur_.vals[DecodeIdx(base)];
            if (base_copy.kind == ValKind::kGlobalAddr) {
                const uint32_t v = AddFnVal(ValKind::kGlobalAddr, types_.ptr());
                cur_.vals[v].sym = base_copy.sym;
                cur_.vals[v].addend =
                    static_cast<int64_t>(static_cast<uint64_t>(base_copy.addend) + const_off);
                cur_.vals[v].folded_gep = true;
                return EncodeRef(v, 2);
            }
            if (base_copy.kind == ValKind::kImmInt) {
                const uint32_t v = AddFnVal(ValKind::kImmInt, types_.ptr());
                cur_.vals[v].imm = base_copy.imm + const_off;
                cur_.vals[v].folded_gep = true;
                return EncodeRef(v, 2);
            }
        }

        const uint32_t res = AddFnVal(ValKind::kSlot, types_.ptr());
        FastInst inst;
        inst.kind = InstKind::kGep;
        inst.result = res;
        inst.type = types_.ptr();
        inst.type2 = source;
        inst.a = base;
        inst.gep_indices = indices;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    bool folded(Ref value) const override {
        if (IsFnRef(value)) {
            return cur_.vals[DecodeIdx(value)].folded_gep;
        }
        return false;
    }

    Ref icmp(Pred pred, IrType type, Ref a, Ref b) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, types_.i1());
        FastInst inst;
        inst.kind = InstKind::kICmp;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        inst.b = b;
        inst.op = static_cast<uint32_t>(pred);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref fcmp(FPred pred, IrType type, Ref a, Ref b) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, types_.i1());
        FastInst inst;
        inst.kind = InstKind::kFCmp;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        inst.b = b;
        inst.op = static_cast<uint32_t>(pred);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref select(IrType type, Ref condition, Ref a, Ref b) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kSelect;
        inst.result = res;
        inst.type = type;
        inst.a = condition;
        inst.b = a;
        inst.c = b;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref binary(BinOp op, IrType type, Ref a, Ref b) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kBinary;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        inst.b = b;
        inst.op = static_cast<uint32_t>(op);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref fneg(IrType type, Ref a) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kFNeg;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref cast(CastOp op, IrType from, Ref value, IrType to) override {
        CheckSupportedType(types_, from);
        CheckSupportedType(types_, to);
        const uint32_t res = AddFnVal(ValKind::kSlot, to);
        FastInst inst;
        inst.kind = InstKind::kCast;
        inst.result = res;
        inst.type = to;
        inst.type2 = from;
        inst.a = value;
        inst.op = static_cast<uint32_t>(op);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref extract(IrType aggregate, Ref value, size_t index) override {
        CheckSupportedType(types_, aggregate);
        const auto* fields = types_.fields(aggregate);
        if (!fields || index >= fields->size()) {
            Unsupported("invalid extract index");
        }
        const IrType elem_ty = (*fields)[index];
        const uint32_t res = AddFnVal(ValKind::kSlot, elem_ty);
        FastInst inst;
        inst.kind = InstKind::kExtract;
        inst.result = res;
        inst.type = elem_ty;
        inst.type2 = aggregate;
        inst.a = value;
        inst.op = static_cast<uint32_t>(index);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref insert(IrType aggregate, Ref value, IrType element_type, Ref element,
               size_t index) override {
        CheckSupportedType(types_, aggregate);
        CheckSupportedType(types_, element_type);
        const uint32_t res = AddFnVal(ValKind::kSlot, aggregate);
        FastInst inst;
        inst.kind = InstKind::kInsert;
        inst.result = res;
        inst.type = aggregate;
        inst.type2 = element_type;
        inst.a = value;
        inst.c = element;
        inst.op = static_cast<uint32_t>(index);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

    Ref extract_element(IrType, Ref, Ref) override {
        Unsupported("extract_element (SIMD) -> LLVM fallback");
    }
    Ref insert_element(IrType, Ref, Ref, Ref) override {
        Unsupported("insert_element (SIMD) -> LLVM fallback");
    }
    Ref shuffle(IrType, Ref, Ref, IrType, const std::vector<uint32_t>&) override {
        Unsupported("shuffle (SIMD) -> LLVM fallback");
    }

    Ref phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) override {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        for (const auto& [src, label] : incoming) {
            const uint32_t pred = GetOrCreateBlock(label);
            const uint64_t edge_key = (static_cast<uint64_t>(pred) << 32U) | cur_block_;
            cur_.phi_copies[edge_key].push_back(PhiEdgeCopy{res, src, type});
        }
        return EncodeRef(res, 2);
    }

    // Internal test hook: inject an additional parallel PHI edge copy to construct a swap cycle.
    void InjectPhiEdgeForTest(const std::string& pred_label, const std::string& succ_label,
                                  Ref dest_phi, Ref src, IrType type) {
        const uint32_t pred = GetOrCreateBlock(pred_label);
        const uint32_t succ = GetOrCreateBlock(succ_label);
        const uint64_t edge_key = (static_cast<uint64_t>(pred) << 32U) | succ;
        cur_.phi_copies[edge_key].push_back(PhiEdgeCopy{DecodeIdx(dest_phi), src, type});
    }

    Ref call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) override {
        const std::string sym = lowering::symbol_of(callee);
        if (sym.starts_with("llvm.")) {
            CheckSupportedIntrinsic(sym, callee);
        } else {
            (void)PlanReturnAbi(types_, callee);
            (void)PlanCallAbi(types_, callee, is_windows_);
        }
        const bool is_void = callee.result->kind == IrTypeNode::Void;
        const uint32_t res = is_void ? 0 : AddFnVal(ValKind::kSlot, callee.result);
        FastInst inst;
        inst.kind = InstKind::kCall;
        inst.result = res;
        inst.type = callee.result;
        inst.callee = callee;
        inst.args = arguments;
        inst.c = sret;
        PushInst(std::move(inst));
        return is_void ? Ref{} : EncodeRef(res, 2);
    }

    Ref call_indirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments,
                      Ref sret) override {
        (void)PlanReturnAbi(types_, signature);
        (void)PlanCallAbi(types_, signature, is_windows_);
        const bool is_void = signature.result->kind == IrTypeNode::Void;
        const uint32_t res = is_void ? 0 : AddFnVal(ValKind::kSlot, signature.result);
        FastInst inst;
        inst.kind = InstKind::kCallIndirect;
        inst.result = res;
        inst.type = signature.result;
        inst.callee = signature;
        inst.a = target;
        inst.args = arguments;
        inst.c = sret;
        PushInst(std::move(inst));
        return is_void ? Ref{} : EncodeRef(res, 2);
    }

    Ref vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
               const std::vector<uint64_t>& words) override {
        std::vector<uint8_t> bytes;
        bytes.reserve((slots.size() + words.size()) * 8);
        std::vector<ObjReloc> rels;
        for (const auto& s : slots) {
            if (!s.name.empty()) {
                rels.push_back(ObjReloc{static_cast<uint32_t>(bytes.size()), lowering::symbol_of(s),
                                        0, ObjRelocKind::kAddr64});
            }
            AppendLe64(bytes, 0);
        }
        for (const uint64_t w : words) {
            AppendLe64(bytes, w);
        }
        if (bytes.empty()) {
            AppendLe64(bytes, 0);
        }
        if (comdat) {
            const uint32_t sec =
                obj_.AddSection(".rdata$" + name, ObjSectionKind::kRData, 8, true, name);
            obj_.sections[sec].data = std::move(bytes);
            obj_.sections[sec].relocs = std::move(rels);
            obj_.AddSymbol(name, sec, 0, static_cast<uint32_t>(obj_.sections[sec].data.size()),
                            ObjLinkage::kLinkOnceOdr, false);
        } else {
            const uint32_t sec =
                rels.empty() ? EnsureRdataSection(8) : EnsureRdataRelSection(8);
            const uint32_t off = AlignSectionData(sec, 8);
            for (auto& r : rels) {
                r.offset += off;
                obj_.sections[sec].relocs.push_back(std::move(r));
            }
            const uint32_t sz = static_cast<uint32_t>(bytes.size());
            obj_.sections[sec].data.insert(obj_.sections[sec].data.end(), bytes.begin(),
                                           bytes.end());
            obj_.AddSymbol(name, sec, off, sz, ObjLinkage::kLocal, false);
        }
        return InternModSym(name);
    }

    Ref function_address(const Callee& callee) override {
        return InternModSym(lowering::symbol_of(callee));
    }

    void br(const std::string& target) override {
        FastInst inst;
        inst.kind = InstKind::kBr;
        inst.target1 = GetOrCreateBlock(target);
        PushInst(std::move(inst));
    }

    void cond_br(Ref condition, const std::string& yes, const std::string& no) override {
        FastInst inst;
        inst.kind = InstKind::kCondBr;
        inst.a = condition;
        inst.target1 = GetOrCreateBlock(yes);
        inst.target2 = GetOrCreateBlock(no);
        PushInst(std::move(inst));
    }

    void cond_br_weighted(Ref condition, const std::string& yes, const std::string& no, uint32_t,
                          uint32_t) override {
        cond_br(condition, yes, no);
    }

    void switch_(IrType type, Ref value, const std::string& otherwise,
                 const std::vector<std::pair<Ref, std::string>>& cases) override {
        CheckSupportedType(types_, type);
        FastInst inst;
        inst.kind = InstKind::kSwitch;
        inst.type = type;
        inst.a = value;
        inst.target1 = GetOrCreateBlock(otherwise);
        inst.switch_cases.reserve(cases.size());
        for (const auto& [val, label] : cases) {
            inst.switch_cases.emplace_back(val, GetOrCreateBlock(label));
        }
        PushInst(std::move(inst));
    }

    void ret(IrType type, Ref value) override {
        CheckSupportedType(types_, type);
        FastInst inst;
        inst.kind = InstKind::kRet;
        inst.type = type;
        inst.a = value;
        PushInst(std::move(inst));
    }

    void ret_void() override {
        FastInst inst;
        inst.kind = InstKind::kRetVoid;
        PushInst(std::move(inst));
    }

    void unreachable() override {
        FastInst inst;
        inst.kind = InstKind::kUnreachable;
        PushInst(std::move(inst));
    }

    // --- Final Codegen + Object Emission ---

    std::string EmitObjectBytes() {
        // Track strictly DSO-local symbols (Local/Hidden/LinkOnceOdr) for ELF64 PIC safety:
        // default-visibility (External) defined symbols and undefined symbols must go through GOT
        // (`R_X86_64_REX_GOTPCRELX`) on ELF so static archives also link cleanly into `-shared`.
        dso_local_syms_.clear();
        for (const auto& def : obj_.symbols) {
            if (def.linkage != ObjLinkage::kExternal) {
                dso_local_syms_.insert(def.name);
            }
        }
        for (const auto& fn : funcs_) {
            if (fn.linkage != ObjLinkage::kExternal) {
                dso_local_syms_.insert(fn.name);
            }
        }
        for (auto& fn : funcs_) {
            EmitFunction(fn);
        }
        if (obj_.sections.empty()) {
            (void)EnsureTextSection();
        }
        if (debug_lines_ && !dbg_files_.empty() && !dbg_funcs_.empty()) {
            if (is_windows_) {
                EmitCodeviewDebug();
            } else {
                EmitDwarfDebug();
            }
        }
        return is_windows_ ? obj_.EmitCoff() : obj_.EmitElf64();
    }

  private:
    struct DbgFile {
        std::string dir;
        std::string file;
    };
    struct DbgLineEntry {
        uint32_t offset = 0;
        uint32_t line = 0;
        uint32_t col = 0;
    };
    struct DbgFuncRecord {
        std::string link_name;
        std::string dbg_name;
        ObjLinkage linkage = ObjLinkage::kLocal;
        uint32_t text_sec = 0;
        uint32_t code_size = 0;
        uint32_t file_idx = 0;
        bool is_comdat = false;
        bool is_artificial = false;
        std::vector<DbgLineEntry> lines;
    };

    IrTypes& types_;
    bool is_windows_ = false;
    bool debug_lines_ = false;
    ObjBuilder obj_;
    std::optional<uint32_t> text_sec_;
    std::optional<uint32_t> rdata_sec_;
    std::optional<uint32_t> rdata_rel_sec_;
    std::optional<uint32_t> data_sec_;
    std::optional<uint32_t> bss_sec_;
    std::optional<uint32_t> xdata_sec_;
    std::optional<uint32_t> pdata_sec_;
    std::unordered_set<std::string> dso_local_syms_;

    std::vector<DbgFile> dbg_files_;
    std::unordered_map<std::string, uint32_t> dbg_file_map_;
    bool has_dbg_file_ = false;
    uint32_t cur_dbg_file_idx_ = 0;
    uint32_t cur_dbg_line_ = 0;
    uint32_t cur_dbg_col_ = 0;
    std::vector<DbgFuncRecord> dbg_funcs_;

    std::vector<ModVal> mod_vals_;
    std::unordered_map<std::string, Ref> mod_sym_refs_;
    Ref null_ptr_ref_{};

    std::vector<FastFunc> funcs_;
    FastFunc cur_;
    uint32_t cur_block_ = 0;

    Ref InternModSym(const std::string& sym) {
        if (const auto it = mod_sym_refs_.find(sym); it != mod_sym_refs_.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint32_t>(mod_vals_.size());
        mod_vals_.push_back(ModVal{ModVal::kSymbolAddr, sym});
        const Ref r = EncodeRef(idx, 1);
        mod_sym_refs_.emplace(sym, r);
        return r;
    }

    uint32_t AddFnVal(ValKind kind, IrType type) {
        const auto idx = static_cast<uint32_t>(cur_.vals.size());
        cur_.vals.push_back(FnVal{kind, type, 0, 0, 0, {}, 0, std::nullopt, false, false});
        return idx;
    }

    uint32_t GetOrCreateBlock(const std::string& label) {
        if (const auto it = cur_.block_map.find(label); it != cur_.block_map.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint32_t>(cur_.blocks.size());
        cur_.blocks.push_back(FastBlock{label, false, {}});
        cur_.block_map.emplace(label, idx);
        return idx;
    }

    void PushInst(FastInst inst) {
        inst.dbg_line = cur_dbg_line_;
        inst.dbg_col = cur_dbg_col_;
        cur_.blocks[cur_block_].insts.push_back(std::move(inst));
    }

    uint32_t EnsureTextSection() {
        if (!text_sec_) {
            text_sec_ = obj_.AddSection(".text", ObjSectionKind::kText, 16);
        }
        return *text_sec_;
    }
    uint32_t EnsureRdataSection(uint32_t align) {
        if (!rdata_sec_) {
            rdata_sec_ =
                obj_.AddSection(".rdata", ObjSectionKind::kRData, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*rdata_sec_].align = std::max(obj_.sections[*rdata_sec_].align, align);
        }
        return *rdata_sec_;
    }
    uint32_t EnsureRdataRelSection(uint32_t align) {
        if (is_windows_) {
            return EnsureRdataSection(align);
        }
        if (!rdata_rel_sec_) {
            rdata_rel_sec_ =
                obj_.AddSection(".rdata$rel", ObjSectionKind::kRData, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*rdata_rel_sec_].align =
                std::max(obj_.sections[*rdata_rel_sec_].align, align);
        }
        return *rdata_rel_sec_;
    }
    uint32_t EnsureDataSection(uint32_t align) {
        if (!data_sec_) {
            data_sec_ =
                obj_.AddSection(".data", ObjSectionKind::kData, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*data_sec_].align = std::max(obj_.sections[*data_sec_].align, align);
        }
        return *data_sec_;
    }
    uint32_t EnsureBssSection(uint32_t align) {
        if (!bss_sec_) {
            bss_sec_ = obj_.AddSection(".bss", ObjSectionKind::kBss, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*bss_sec_].align = std::max(obj_.sections[*bss_sec_].align, align);
        }
        return *bss_sec_;
    }
    void EnsureWin64UnwindInfo() {
        if (xdata_sec_) {
            return;
        }
        xdata_sec_ = obj_.AddSection(".xdata", ObjSectionKind::kRData, 4);
        // UNWIND_INFO for uniform Win64 6-byte prologue `push rbp; push rdi; push rsi; mov rbp,
        // rsp`:
        //   Version=1, Flags=0, SizeOfProlog=6, CountOfCodes=4, FrameReg=RBP(5), FrameOff=0
        //   Code[0]: offset=6, UWOP_SET_FPREG(3), info=0
        //   Code[1]: offset=3, UWOP_PUSH_NONVOL(0), info=RSI(6)
        //   Code[2]: offset=2, UWOP_PUSH_NONVOL(0), info=RDI(7)
        //   Code[3]: offset=1, UWOP_PUSH_NONVOL(0), info=RBP(5)
        static constexpr uint8_t kUnwindInfo[12] = {0x01, 0x06, 0x04, 0x05, 0x06, 0x03,
                                                    0x03, 0x60, 0x02, 0x70, 0x01, 0x50};
        obj_.sections[*xdata_sec_].data.assign(std::begin(kUnwindInfo), std::end(kUnwindInfo));
        obj_.AddSymbol(".fast_x64.unwind", *xdata_sec_, 0, 12, ObjLinkage::kLocal, false);
    }
    void AddWin64Pdata(const std::string& fn_sym, uint32_t fn_size, uint32_t comdat_text_sec,
                         bool is_comdat) {
        EnsureWin64UnwindInfo();
        uint32_t psec = 0;
        if (is_comdat) {
            psec = obj_.AddSection(".pdata", ObjSectionKind::kRData, 4, false, {},
                                    comdat_text_sec + 1U);
        } else {
            if (!pdata_sec_) {
                pdata_sec_ = obj_.AddSection(".pdata", ObjSectionKind::kRData, 4);
            }
            psec = *pdata_sec_;
        }
        auto& pd = obj_.sections[psec];
        const auto off = static_cast<uint32_t>(pd.data.size());
        AppendLe32(pd.data, 0);
        AppendLe32(pd.data, 0);
        AppendLe32(pd.data, 0);
        pd.relocs.push_back(ObjReloc{off + 0, fn_sym, 0, ObjRelocKind::kAddr32Nb});
        pd.relocs.push_back(
            ObjReloc{off + 4, fn_sym, static_cast<int64_t>(fn_size), ObjRelocKind::kAddr32Nb});
        pd.relocs.push_back(ObjReloc{off + 8, ".fast_x64.unwind", 0, ObjRelocKind::kAddr32Nb});
    }

    uint32_t AlignSectionData(uint32_t sec, uint32_t align) {
        auto& data = obj_.sections[sec].data;
        const uint32_t off =
            static_cast<uint32_t>(RoundUpU64(data.size(), std::max<uint32_t>(1, align)));
        data.resize(off, 0);
        return off;
    }

    void SerializeInit(IrType ir, const Init& init, std::vector<uint8_t>& out,
                        std::vector<ObjReloc>& rels, size_t base_off) {
        const size_t total = static_cast<size_t>(types_.alloc_size(ir));
        if (out.size() < base_off + total) {
            out.resize(base_off + total, 0);
        }
        switch (init.kind) {
        case Init::Kind::Zero:
            return;
        case Init::Kind::Integer: {
            const auto [lo, hi] = ParseDecimalU128(init.text, ir->bits);
            const size_t lo_bytes = std::min<size_t>(total, 8);
            for (size_t b = 0; b < lo_bytes; ++b) {
                out[base_off + b] = static_cast<uint8_t>((lo >> (b * 8U)) & 0xFFU);
            }
            for (size_t b = 8; b < total; ++b) {
                out[base_off + b] = static_cast<uint8_t>((hi >> ((b - 8) * 8U)) & 0xFFU);
            }
            return;
        }
        case Init::Kind::Floating: {
            const uint64_t val = ParseFloatBits(ir, init.text);
            for (size_t b = 0; b < total; ++b) {
                out[base_off + b] = static_cast<uint8_t>((val >> (b * 8U)) & 0xFFU);
            }
            return;
        }
        case Init::Kind::Bytes: {
            if (init.text.size() + 1 > total) {
                Unsupported("Init::Bytes exceeds type size");
            }
            std::memcpy(out.data() + base_off, init.text.data(), init.text.size());
            out[base_off + init.text.size()] = 0;
            return;
        }
        case Init::Kind::Address: {
            if (total != 8) {
                Unsupported("Init::Address on non-8-byte type");
            }
            rels.push_back(ObjReloc{static_cast<uint32_t>(base_off), Unsigiled(init.text), 0,
                                    ObjRelocKind::kAddr64});
            return;
        }
        case Init::Kind::Array: {
            const size_t elem_sz = static_cast<size_t>(types_.alloc_size(init.element));
            for (size_t i = 0; i < init.elements.size(); ++i) {
                SerializeInit(init.element, init.elements[i], out, rels, base_off + i * elem_sz);
            }
            return;
        }
        case Init::Kind::Struct: {
            const auto* fields = types_.fields(init.element);
            if (!fields || fields->size() != init.elements.size()) {
                Unsupported("Init::Struct field count mismatch");
            }
            for (size_t i = 0; i < fields->size(); ++i) {
                const size_t foff =
                    static_cast<size_t>(PhysicalFieldOffset(types_, init.element, i));
                SerializeInit((*fields)[i], init.elements[i], out, rels, base_off + foff);
            }
            return;
        }
        }
        Unsupported("unknown Init kind");
    }

    void AddDataGlobal(const std::string& sym, IrType type, const Init* init, bool writable,
                         uint32_t align, ObjLinkage link, bool is_comdat) {
        if (align > 4096) {
            Unsupported("global alignment > 4096");
        }
        const uint64_t sz64 = types_.alloc_size(type);
        if (sz64 > (uint64_t{1} << 28U)) {
            Unsupported("global exceeds 256 MiB");
        }
        const uint32_t sz = std::max<uint32_t>(1, static_cast<uint32_t>(sz64));
        if (writable && init && init->kind == Init::Kind::Zero && !is_comdat) {
            const uint32_t sec = EnsureBssSection(align);
            auto& bss = obj_.sections[sec].bss_size;
            const uint32_t off =
                static_cast<uint32_t>(RoundUpU64(bss, std::max<uint32_t>(1, align)));
            bss = off + sz;
            obj_.AddSymbol(sym, sec, off, sz, link, false);
            return;
        }
        std::vector<uint8_t> bytes(sz, 0);
        std::vector<ObjReloc> rels;
        if (init && sz64 > 0) {
            SerializeInit(type, *init, bytes, rels, 0);
        }
        const uint32_t sec = writable        ? EnsureDataSection(align)
                             : !rels.empty() ? EnsureRdataRelSection(align)
                                             : EnsureRdataSection(align);
        const uint32_t off = AlignSectionData(sec, align);
        for (auto& r : rels) {
            r.offset += off;
            obj_.sections[sec].relocs.push_back(std::move(r));
        }
        obj_.sections[sec].data.insert(obj_.sections[sec].data.end(), bytes.begin(), bytes.end());
        obj_.AddSymbol(sym, sec, off, sz, link, false);
    }

    void EmitRunnerEntryPoint(const char* runner_name, const char* table_name,
                                 const char* list_name, const std::vector<Callee>& entries,
                                 const std::string& list, const Attributes&) {
        // Emit table global
        std::vector<uint8_t> table_bytes;
        std::vector<ObjReloc> table_rels;
        for (const auto& entry : entries) {
            table_rels.push_back(ObjReloc{static_cast<uint32_t>(table_bytes.size()),
                                          lowering::symbol_of(entry), 0, ObjRelocKind::kAddr64});
            AppendLe64(table_bytes, 0);
        }
        if (table_bytes.empty()) {
            AppendLe64(table_bytes, 0);
        }
        const uint32_t rsec =
            table_rels.empty() ? EnsureRdataSection(8) : EnsureRdataRelSection(8);
        const uint32_t toff = AlignSectionData(rsec, 8);
        for (auto& r : table_rels) {
            r.offset += toff;
            obj_.sections[rsec].relocs.push_back(std::move(r));
        }
        const uint32_t tsz = static_cast<uint32_t>(table_bytes.size());
        obj_.sections[rsec].data.insert(obj_.sections[rsec].data.end(), table_bytes.begin(),
                                        table_bytes.end());
        obj_.AddSymbol(table_name, rsec, toff, tsz, ObjLinkage::kLocal, false);

        // Emit list global
        const uint32_t lsec = EnsureRdataSection(1);
        const uint32_t loff = AlignSectionData(lsec, 1);
        obj_.sections[lsec].data.insert(obj_.sections[lsec].data.end(), list.begin(), list.end());
        obj_.sections[lsec].data.push_back(0);
        obj_.AddSymbol(list_name, lsec, loff, static_cast<uint32_t>(list.size() + 1),
                        ObjLinkage::kLocal, false);

        const Ref table_ref = InternModSym(table_name);
        const Ref list_ref = InternModSym(list_name);

        Callee c_main;
        c_main.name = "main";
        c_main.result = types_.i32();
        c_main.params = {types_.i32(), types_.ptr()};
        define("external", c_main, {{{}, "%argc"}, {{}, "%argv"}}, {});
        open("main", types_.i32());
        debug_artificial("main");
        Callee runner;
        runner.name = runner_name;
        runner.result = types_.i32();
        runner.params = {types_.i32(), types_.ptr(), types_.i64(), types_.ptr(), types_.ptr()};
        const Ref status =
            call(runner,
                 {parameter("%argc"), parameter("%argv"),
                  integer(types_.i64(), std::to_string(entries.size())), table_ref, list_ref},
                 {});
        ret(types_.i32(), status);
        close();
    }

    static bool IsSupportedOverflowIntrinsic(std::string_view sym) {
        return sym.starts_with("llvm.sadd.with.overflow.i") ||
               sym.starts_with("llvm.uadd.with.overflow.i") ||
               sym.starts_with("llvm.ssub.with.overflow.i") ||
               sym.starts_with("llvm.usub.with.overflow.i") ||
               sym.starts_with("llvm.smul.with.overflow.i") ||
               sym.starts_with("llvm.umul.with.overflow.i");
    }

    void CheckSupportedIntrinsic(std::string_view sym, const Callee& callee) {
        if (sym == "llvm.memcpy.p0.p0.i64" || sym == "llvm.memmove.p0.p0.i64" ||
            sym == "llvm.memset.p0.i64") {
            return;
        }
        if (IsSupportedOverflowIntrinsic(sym)) {
            CheckSupportedType(types_, callee.result);
            for (const auto p : callee.params) {
                CheckSupportedType(types_, p);
            }
            return;
        }
        if (sym == "llvm.fabs.f32" || sym == "llvm.fabs.f64" || sym == "llvm.sqrt.f32" ||
            sym == "llvm.sqrt.f64" || sym == "llvm.copysign.f32" || sym == "llvm.copysign.f64" ||
            sym == "llvm.x86.sse2.pause" || sym == "llvm.bswap.i16" || sym == "llvm.bswap.i32" ||
            sym == "llvm.bswap.i64" || sym == "llvm.bswap.i128" || sym == "llvm.ctlz.i8" ||
            sym == "llvm.ctlz.i16" || sym == "llvm.ctlz.i32" || sym == "llvm.ctlz.i64" ||
            sym == "llvm.ctlz.i128" || sym == "llvm.cttz.i8" || sym == "llvm.cttz.i16" ||
            sym == "llvm.cttz.i32" || sym == "llvm.cttz.i64" || sym == "llvm.cttz.i128" ||
            sym == "llvm.ctpop.i8" || sym == "llvm.ctpop.i16" || sym == "llvm.ctpop.i32" ||
            sym == "llvm.ctpop.i64" || sym == "llvm.ctpop.i128" || sym == "llvm.fshl.i8" ||
            sym == "llvm.fshl.i16" || sym == "llvm.fshl.i32" || sym == "llvm.fshl.i64" ||
            sym == "llvm.fshl.i128" || sym == "llvm.fshr.i8" || sym == "llvm.fshr.i16" ||
            sym == "llvm.fshr.i32" || sym == "llvm.fshr.i64" || sym == "llvm.fshr.i128" ||
            sym == "llvm.abs.i8" || sym == "llvm.abs.i16" || sym == "llvm.abs.i32" ||
            sym == "llvm.abs.i64" || sym == "llvm.abs.i128") {
            return;
        }
        Unsupported("unsupported intrinsic: " + std::string(sym));
    }

    // ========================================================================
    // Native --debug=lines emission: Windows CodeView (.debug$S + .debug$T)
    // and Linux DWARF v4 (.debug_abbrev + .debug_ranges + .debug_info + .debug_line)
    // ========================================================================

    std::string DbgFileFullPath(const DbgFile& f) const {
        if (f.dir.empty() || f.dir == ".") {
            return f.file;
        }
        if (f.dir.back() == '/' || f.dir.back() == '\\') {
            return f.dir + f.file;
        }
        return f.dir + "/" + f.file;
    }

    void EmitCodeviewDebug() {
        // 1. Emit minimal `.debug$T` type stream:
        //    0x1000 = LF_ARGLIST (empty)
        //    0x1001 = LF_PROCEDURE (void ())
        //    0x1002 + i = LF_FUNC_ID for dbg_funcs_[i]
        const uint32_t tsec = obj_.AddSection(".debug$T", ObjSectionKind::kDebug, 4);
        auto& tdata = obj_.sections[tsec].data;
        AppendLe32(tdata, 4U); // CV_SIGNATURE_C13

        auto push_cv_type = [&](uint16_t leaf, const std::vector<uint8_t>& body) {
            const size_t raw_total = 4 + body.size();
            const size_t pad = (4 - (raw_total & 3U)) & 3U;
            const auto rec_len = static_cast<uint16_t>(2 + body.size() + pad);
            AppendLe16(tdata, rec_len);
            AppendLe16(tdata, leaf);
            tdata.insert(tdata.end(), body.begin(), body.end());
            for (size_t p = pad; p > 0; --p) {
                tdata.push_back(static_cast<uint8_t>(0xF0U + p)); // LF_PAD3..LF_PAD1
            }
        };

        // 0x1000: LF_ARGLIST (0x1201), count = 0
        {
            std::vector<uint8_t> b;
            AppendLe32(b, 0U);
            push_cv_type(0x1201U, b);
        }
        // 0x1001: LF_PROCEDURE (0x1008), void ()
        {
            std::vector<uint8_t> b;
            AppendLe32(b, 0x0003U); // T_VOID
            b.push_back(0U);         // NearC
            b.push_back(0U);         // FunctionOptions
            AppendLe16(b, 0U);      // NumParameters
            AppendLe32(b, 0x1000U); // ArgListType
            push_cv_type(0x1008U, b);
        }
        for (const auto& df : dbg_funcs_) {
            std::vector<uint8_t> b;
            AppendLe32(b, 0U);      // ParentScope
            AppendLe32(b, 0x1001U); // FunctionType
            b.insert(b.end(), df.dbg_name.begin(), df.dbg_name.end());
            b.push_back(0U);
            push_cv_type(0x1601U, b); // LF_FUNC_ID
        }

        // Helper to append a CodeView symbol record (4-byte padded with zeros) into a subsection.
        auto append_cv_sym_record = [](std::vector<uint8_t>& sub, uint16_t kind,
                                       const std::vector<uint8_t>& body) -> uint32_t {
            const uint32_t start = static_cast<uint32_t>(sub.size());
            const size_t raw_total = 4 + body.size();
            const size_t pad = (4 - (raw_total & 3U)) & 3U;
            AppendLe16(sub, static_cast<uint16_t>(2 + body.size() + pad));
            AppendLe16(sub, kind);
            sub.insert(sub.end(), body.begin(), body.end());
            sub.insert(sub.end(), pad, 0U);
            return start;
        };

        auto append_subsection = [&](uint32_t sec_idx, uint32_t sub_type,
                                     const std::vector<uint8_t>& payload,
                                     const std::vector<ObjReloc>& sub_relocs) {
            auto& sec = obj_.sections[sec_idx];
            AppendLe32(sec.data, sub_type);
            AppendLe32(sec.data, static_cast<uint32_t>(payload.size()));
            const uint32_t base = static_cast<uint32_t>(sec.data.size());
            sec.data.insert(sec.data.end(), payload.begin(), payload.end());
            while ((sec.data.size() & 3U) != 0) {
                sec.data.push_back(0U);
            }
            for (auto rel : sub_relocs) {
                rel.offset += base;
                sec.relocs.push_back(std::move(rel));
            }
        };

        // Helper to append a function's DEBUG_S_SYMBOLS + DEBUG_S_LINES to `sec_idx`.
        auto emit_func_cv = [&](uint32_t sec_idx, const DbgFuncRecord& df, uint32_t func_id_ti) {
            // DEBUG_S_SYMBOLS (0xF1): S_GPROC32_ID / S_LPROC32_ID + S_PROC_ID_END
            {
                std::vector<uint8_t> sub;
                std::vector<ObjReloc> rels;
                std::vector<uint8_t> body;
                AppendLe32(body, 0U);           // PtrParent
                AppendLe32(body, 0U);           // PtrEnd
                AppendLe32(body, 0U);           // PtrNext
                AppendLe32(body, df.code_size); // CodeSize
                AppendLe32(body, 0U);           // DbgStart
                AppendLe32(body, 0U);           // DbgEnd
                AppendLe32(body, func_id_ti);   // FunctionType (LF_FUNC_ID)
                const uint32_t code_off_in_body = static_cast<uint32_t>(body.size());
                AppendLe32(body, 0U); // CodeOffset (SECREL)
                const uint32_t seg_off_in_body = static_cast<uint32_t>(body.size());
                AppendLe16(body, 0U); // Segment (SECTION)
                body.push_back(0U);    // Flags
                body.insert(body.end(), df.dbg_name.begin(), df.dbg_name.end());
                body.push_back(0U);

                const uint16_t proc_kind = df.linkage == ObjLinkage::kLocal
                                               ? 0x1146U /* S_LPROC32_ID */
                                               : 0x1147U /* S_GPROC32_ID */;
                const uint32_t rec_start = append_cv_sym_record(sub, proc_kind, body);
                rels.push_back(ObjReloc{rec_start + 4U + code_off_in_body, df.link_name, 0,
                                        ObjRelocKind::kCoffSecRel});
                rels.push_back(ObjReloc{rec_start + 4U + seg_off_in_body, df.link_name, 0,
                                        ObjRelocKind::kCoffSection});

                // S_PROC_ID_END (0x114F)
                append_cv_sym_record(sub, 0x114FU, {});
                append_subsection(sec_idx, 0xF1U, sub, rels);
            }

            // DEBUG_S_LINES (0xF2)
            if (!df.lines.empty() && df.code_size > 0) {
                std::vector<uint8_t> sub;
                std::vector<ObjReloc> rels;
                // Header (12 bytes)
                AppendLe32(sub, 0U); // CodeOffset (SECREL)
                AppendLe16(sub, 0U); // Segment (SECTION)
                AppendLe16(sub, 1U); // Flags: CV_LINES_HAVE_COLUMNS (0x0001)
                AppendLe32(sub, df.code_size);
                rels.push_back(ObjReloc{0U, df.link_name, 0, ObjRelocKind::kCoffSecRel});
                rels.push_back(ObjReloc{4U, df.link_name, 0, ObjRelocKind::kCoffSection});

                // File block header (12 bytes)
                const uint32_t nlines = static_cast<uint32_t>(df.lines.size());
                AppendLe32(sub, df.file_idx * 8U);                // FileChecksumOffset
                AppendLe32(sub, nlines);                          // NumLines
                AppendLe32(sub, 12U + nlines * 8U + nlines * 4U); // BlockSize (lines + cols)

                for (const auto& le : df.lines) {
                    AppendLe32(sub, le.offset);
                    const uint32_t line_bits = (le.line & 0x00FFFFFFU) | 0x80000000U;
                    AppendLe32(sub, line_bits);
                }
                for (const auto& le : df.lines) {
                    const uint16_t col = static_cast<uint16_t>(std::min<uint32_t>(le.col, 0xFFFFU));
                    AppendLe16(sub, col);
                    AppendLe16(sub, 0U);
                }
                append_subsection(sec_idx, 0xF2U, sub, rels);
            }
        };

        // 2. Primary `.debug$S` section (module symbols + string table + file checksums +
        //    all non-COMDAT functions).
        const uint32_t ssec = obj_.AddSection(".debug$S", ObjSectionKind::kDebug, 4);
        AppendLe32(obj_.sections[ssec].data, 4U); // CV_SIGNATURE_C13

        // Module-level DEBUG_S_SYMBOLS: S_OBJNAME + S_COMPILE3
        {
            std::vector<uint8_t> sub;
            // S_OBJNAME (0x1101)
            {
                std::vector<uint8_t> b;
                AppendLe32(b, 0U); // signature
                b.push_back(0U);    // empty object name (deterministic)
                append_cv_sym_record(sub, 0x1101U, b);
            }
            // S_COMPILE3 (0x113C)
            {
                std::vector<uint8_t> b;
                AppendLe32(b, 0U);      // flags (Language = C)
                AppendLe16(b, 0x00D0U); // Machine = X64
                AppendLe16(b, 0U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U); // Frontend version
                AppendLe16(b, 1U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U); // Backend version
                static constexpr std::string_view kProd = tool_name;
                b.insert(b.end(), kProd.begin(), kProd.end());
                b.push_back(0U);
                append_cv_sym_record(sub, 0x113CU, b);
            }
            append_subsection(ssec, 0xF1U, sub, {});
        }

        // Build DEBUG_S_STRINGTABLE (0xF3) and DEBUG_S_FILECHKSMS (0xF4)
        {
            std::vector<uint8_t> strtab(1, 0U);
            std::vector<uint8_t> chksms;
            for (const auto& f : dbg_files_) {
                const uint32_t off = static_cast<uint32_t>(strtab.size());
                const std::string p = DbgFileFullPath(f);
                strtab.insert(strtab.end(), p.begin(), p.end());
                strtab.push_back(0U);
                AppendLe32(chksms, off);
                chksms.push_back(0U); // checksum size = 0
                chksms.push_back(0U); // CHKSUM_TYPE_NONE = 0
                chksms.push_back(0U);
                chksms.push_back(0U); // 4-byte align
            }
            append_subsection(ssec, 0xF4U, chksms, {});
            append_subsection(ssec, 0xF3U, strtab, {});
        }

        // Emit non-COMDAT functions in primary `.debug$S`, and COMDAT functions in associative
        // `.debug$S` sections so COMDAT discarding drops their debug info cleanly.
        for (size_t i = 0; i < dbg_funcs_.size(); ++i) {
            const auto& df = dbg_funcs_[i];
            const uint32_t func_id_ti = 0x1002U + static_cast<uint32_t>(i);
            if (df.is_comdat) {
                const uint32_t csec = obj_.AddSection(".debug$S", ObjSectionKind::kDebug, 4, false,
                                                       {}, df.text_sec + 1U);
                AppendLe32(obj_.sections[csec].data, 4U); // CV_SIGNATURE_C13
                emit_func_cv(csec, df, func_id_ti);
            } else {
                emit_func_cv(ssec, df, func_id_ti);
            }
        }
    }

    void EmitDwarfDebug() {
        // Emit DWARF v4 `.debug_abbrev`, `.debug_ranges`, `.debug_line`, `.debug_info`
        // so `llvm-symbolizer` / `addr2line` resolve exact `<fn> at <file:line:col>` on Linux.
        const uint32_t abbrev_sec = obj_.AddSection(".debug_abbrev", ObjSectionKind::kDebug, 1);
        const uint32_t ranges_sec = obj_.AddSection(".debug_ranges", ObjSectionKind::kDebug, 1);
        const uint32_t line_sec = obj_.AddSection(".debug_line", ObjSectionKind::kDebug, 1);
        const uint32_t info_sec = obj_.AddSection(".debug_info", ObjSectionKind::kDebug, 1);

        // 1. `.debug_abbrev`
        {
            auto& ab = obj_.sections[abbrev_sec].data;
            // Abbrev 1: DW_TAG_compile_unit (0x11), DW_CHILDREN_yes (1)
            AppendUleb128(ab, 1);
            AppendUleb128(ab, 0x11);
            ab.push_back(1);
            const std::pair<uint64_t, uint64_t> cu_attrs[] = {
                {0x25, 0x08}, // DW_AT_producer, DW_FORM_string
                {0x13, 0x05}, // DW_AT_language, DW_FORM_data2
                {0x03, 0x08}, // DW_AT_name, DW_FORM_string
                {0x1B, 0x08}, // DW_AT_comp_dir, DW_FORM_string
                {0x10, 0x17}, // DW_AT_stmt_list, DW_FORM_sec_offset
                {0x11, 0x01}, // DW_AT_low_pc, DW_FORM_addr
                {0x55, 0x17}, // DW_AT_ranges, DW_FORM_sec_offset
            };
            for (const auto& [at, fm] : cu_attrs) {
                AppendUleb128(ab, at);
                AppendUleb128(ab, fm);
            }
            ab.push_back(0);
            ab.push_back(0);

            // Abbrev 2: DW_TAG_subprogram (0x2E), DW_CHILDREN_no (0)
            AppendUleb128(ab, 2);
            AppendUleb128(ab, 0x2E);
            ab.push_back(0);
            const std::pair<uint64_t, uint64_t> sp_attrs[] = {
                {0x03, 0x08}, // DW_AT_name, DW_FORM_string
                {0x11, 0x01}, // DW_AT_low_pc, DW_FORM_addr
                {0x12, 0x06}, // DW_AT_high_pc, DW_FORM_data4 (offset from low_pc)
            };
            for (const auto& [at, fm] : sp_attrs) {
                AppendUleb128(ab, at);
                AppendUleb128(ab, fm);
            }
            ab.push_back(0);
            ab.push_back(0);
            ab.push_back(0); // end of abbrev table
        }

        // 2. `.debug_ranges`
        {
            auto& rg = obj_.sections[ranges_sec];
            for (const auto& df : dbg_funcs_) {
                if (df.code_size == 0) {
                    continue;
                }
                const uint32_t off = static_cast<uint32_t>(rg.data.size());
                AppendLe64(rg.data, 0);
                AppendLe64(rg.data, 0);
                const auto sec_tgt = static_cast<int32_t>(df.text_sec);
                rg.relocs.push_back(ObjReloc{off, {}, 0, ObjRelocKind::kAddr64, sec_tgt});
                rg.relocs.push_back(ObjReloc{off + 8U,
                                             {},
                                             static_cast<int64_t>(df.code_size),
                                             ObjRelocKind::kAddr64,
                                             sec_tgt});
            }
            AppendLe64(rg.data, 0);
            AppendLe64(rg.data, 0);
        }

        // 3. `.debug_line` (DWARF v4)
        {
            auto& ln = obj_.sections[line_sec];
            auto& d = ln.data;
            AppendLe32(d, 0U); // unit_length placeholder
            AppendLe16(d, 4U); // version = 4
            const size_t hdr_len_off = d.size();
            AppendLe32(d, 0U); // header_length placeholder
            const size_t hdr_start = d.size();
            d.push_back(1U);                       // min_inst_len
            d.push_back(1U);                       // max_ops_per_inst
            d.push_back(1U);                       // default_is_stmt
            d.push_back(static_cast<uint8_t>(-5)); // line_base
            d.push_back(14U);                      // line_range
            d.push_back(13U);                      // opcode_base
            static constexpr uint8_t kStdOps[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
            d.insert(d.end(), std::begin(kStdOps), std::end(kStdOps));

            // Unique include directories (index 1..N; index 0 = comp_dir / ".")
            std::vector<std::string> dirs;
            std::unordered_map<std::string, uint32_t> dir_map;
            std::vector<uint32_t> file_dir_idx(dbg_files_.size(), 0);
            for (size_t i = 0; i < dbg_files_.size(); ++i) {
                const auto& dir = dbg_files_[i].dir;
                if (dir.empty() || dir == ".") {
                    file_dir_idx[i] = 0;
                    continue;
                }
                if (const auto it = dir_map.find(dir); it != dir_map.end()) {
                    file_dir_idx[i] = it->second;
                } else {
                    const uint32_t idx = static_cast<uint32_t>(dirs.size()) + 1U;
                    dirs.push_back(dir);
                    dir_map.emplace(dir, idx);
                    file_dir_idx[i] = idx;
                }
            }
            for (const auto& dir : dirs) {
                d.insert(d.end(), dir.begin(), dir.end());
                d.push_back(0U);
            }
            d.push_back(0U); // end of include_directories

            for (size_t i = 0; i < dbg_files_.size(); ++i) {
                const auto& fn = dbg_files_[i].file;
                d.insert(d.end(), fn.begin(), fn.end());
                d.push_back(0U);
                AppendUleb128(d, file_dir_idx[i]);
                AppendUleb128(d, 0); // mtime
                AppendUleb128(d, 0); // size
            }
            d.push_back(0U); // end of file_names
            PatchLe32(d, hdr_len_off, static_cast<uint32_t>(d.size() - hdr_start));

            for (const auto& df : dbg_funcs_) {
                if (df.code_size == 0 || df.lines.empty()) {
                    continue;
                }
                // DW_LNS_set_file (1-based)
                d.push_back(0x04U);
                AppendUleb128(d, static_cast<uint64_t>(df.file_idx) + 1ULL);
                // DW_LNE_set_address (extended opcode 2, length 9)
                d.push_back(0x00U);
                d.push_back(0x09U);
                d.push_back(0x02U);
                const uint32_t addr_off = static_cast<uint32_t>(d.size());
                AppendLe64(d, 0);
                ln.relocs.push_back(ObjReloc{
                    addr_off, {}, 0, ObjRelocKind::kAddr64, static_cast<int32_t>(df.text_sec)});

                uint32_t cur_pc = 0;
                int64_t cur_line = 1;
                uint32_t cur_col = 0;
                for (const auto& le : df.lines) {
                    if (le.offset > cur_pc) {
                        d.push_back(0x02U); // DW_LNS_advance_pc
                        AppendUleb128(d, le.offset - cur_pc);
                        cur_pc = le.offset;
                    }
                    if (static_cast<int64_t>(le.line) != cur_line) {
                        d.push_back(0x03U); // DW_LNS_advance_line
                        AppendSleb128(d, static_cast<int64_t>(le.line) - cur_line);
                        cur_line = static_cast<int64_t>(le.line);
                    }
                    if (le.col != cur_col) {
                        d.push_back(0x05U); // DW_LNS_set_column
                        AppendUleb128(d, le.col);
                        cur_col = le.col;
                    }
                    d.push_back(0x01U); // DW_LNS_copy
                }
                if (df.code_size > cur_pc) {
                    d.push_back(0x02U); // DW_LNS_advance_pc
                    AppendUleb128(d, df.code_size - cur_pc);
                }
                // DW_LNE_end_sequence
                d.push_back(0x00U);
                d.push_back(0x01U);
                d.push_back(0x01U);
            }
            PatchLe32(d, 0, static_cast<uint32_t>(d.size() - 4));
        }

        // 4. `.debug_info` (DWARF v4)
        {
            auto& info = obj_.sections[info_sec];
            auto& d = info.data;
            AppendLe32(d, 0U); // unit_length placeholder
            AppendLe16(d, 4U); // version = 4
            const uint32_t ab_off = static_cast<uint32_t>(d.size());
            AppendLe32(d, 0U); // debug_abbrev_offset
            info.relocs.push_back(
                ObjReloc{ab_off, {}, 0, ObjRelocKind::kElf32, static_cast<int32_t>(abbrev_sec)});
            d.push_back(8U); // address_size = 8

            // CU DIE (Abbrev 1)
            AppendUleb128(d, 1);
            static constexpr std::string_view kProd = tool_name;
            d.insert(d.end(), kProd.begin(), kProd.end());
            d.push_back(0U);
            AppendLe16(d, 0x001DU); // DW_LANG_C11
            const std::string first_path = DbgFileFullPath(dbg_files_[0]);
            d.insert(d.end(), first_path.begin(), first_path.end());
            d.push_back(0U);
            d.push_back('.'); // DW_AT_comp_dir = "." so include_directories never double-prefix
            d.push_back(0U);
            const uint32_t stmt_off = static_cast<uint32_t>(d.size());
            AppendLe32(d, 0U); // DW_AT_stmt_list
            info.relocs.push_back(
                ObjReloc{stmt_off, {}, 0, ObjRelocKind::kElf32, static_cast<int32_t>(line_sec)});
            AppendLe64(d, 0ULL); // DW_AT_low_pc = 0
            const uint32_t rng_off = static_cast<uint32_t>(d.size());
            AppendLe32(d, 0U); // DW_AT_ranges
            info.relocs.push_back(
                ObjReloc{rng_off, {}, 0, ObjRelocKind::kElf32, static_cast<int32_t>(ranges_sec)});

            // Subprogram DIEs (Abbrev 2)
            for (const auto& df : dbg_funcs_) {
                if (df.code_size == 0) {
                    continue;
                }
                AppendUleb128(d, 2);
                d.insert(d.end(), df.dbg_name.begin(), df.dbg_name.end());
                d.push_back(0U);
                const uint32_t lo_off = static_cast<uint32_t>(d.size());
                AppendLe64(d, 0ULL);
                info.relocs.push_back(ObjReloc{
                    lo_off, {}, 0, ObjRelocKind::kAddr64, static_cast<int32_t>(df.text_sec)});
                AppendLe32(d, df.code_size);
            }
            d.push_back(0U); // end of CU children
            PatchLe32(d, 0, static_cast<uint32_t>(d.size() - 4));
        }
    }

    // ========================================================================
    // Per-function x86_64 machine-code generator
    // ========================================================================
    void EmitFunction(FastFunc& fn) {
        X64Asm a;

        // 1. Frame layout:
        //    Allocate downward-aligned stack slots for all allocas, Slot SSA values, and any
        //    temporary staging slots needed to break parallel PHI write-before-read hazards.
        //    Win64 saves RBP/RDI/RSI via prologue pushes (preserving 16-byte RBP alignment), so
        //    `frame_cursor` starts at 0 on both Windows and Linux.
        uint64_t frame_cursor = 0;
        auto alloc_slot = [&](uint64_t size, uint64_t align) -> int32_t {
            const uint64_t al = std::max<uint64_t>(8, align);
            if (al > 16) {
                Unsupported("stack slot alignment > 16 -> LLVM fallback");
            }
            const uint64_t sz = std::max<uint64_t>(8, RoundUpU64(size, 8));
            frame_cursor = RoundUpU64(frame_cursor + sz, al);
            if (frame_cursor > (uint64_t{1} << 29U)) {
                Unsupported("stack frame exceeds 512 MiB");
            }
            return static_cast<int32_t>(frame_cursor);
        };

        for (size_t i = 1; i < fn.vals.size(); ++i) {
            auto& v = fn.vals[i];
            if (v.kind == ValKind::kAllocaPtr || v.kind == ValKind::kSlot) {
                const uint64_t sz = types_.alloc_size(v.type);
                const uint64_t al = types_.alignment(v.type);
                v.rbp_off = alloc_slot(sz, al);
            }
        }

        // Pre-allocate staging temp slots for any PHI edge with a write-before-read hazard
        // (e.g., swap cycles `%p1 <- %p2; %p2 <- %p1` or chains `%p1 <- %x; %p2 <- %p1`).
        struct PhiStage {
            uint32_t src_val = 0;
            IrType type{};
            int32_t tmp_rbp_off = 0;
        };
        std::unordered_map<uint64_t, std::vector<PhiStage>> phi_staged;
        for (const auto& [edge_key, copies] : fn.phi_copies) {
            if (copies.size() < 2) {
                continue;
            }
            std::unordered_set<uint32_t> written_before;
            std::unordered_set<uint32_t> staged_set;
            std::vector<PhiStage> stages;
            for (const auto& cp : copies) {
                if (IsFnRef(cp.src)) {
                    const uint32_t src_idx = DecodeIdx(cp.src);
                    if (src_idx != cp.dest_val && fn.vals[src_idx].kind == ValKind::kSlot &&
                        written_before.contains(src_idx) && !staged_set.contains(src_idx)) {
                        const int32_t tmp_off =
                            alloc_slot(types_.alloc_size(cp.type), types_.alignment(cp.type));
                        stages.push_back(PhiStage{src_idx, cp.type, tmp_off});
                        staged_set.insert(src_idx);
                    }
                }
                written_before.insert(cp.dest_val);
            }
            if (!stages.empty()) {
                phi_staged.emplace(edge_key, std::move(stages));
            }
        }

        // Compute maximum outgoing call argument area needed by any call in this function.
        uint32_t max_outgoing = 0;
        bool has_any_call = false;
        bool needs_i128_rt_temps = false;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.insts) {
                if (inst.kind == InstKind::kCall) {
                    const std::string sym = lowering::symbol_of(inst.callee);
                    if (!sym.starts_with("llvm.")) {
                        has_any_call = true;
                        const auto plan = PlanCallAbi(types_, inst.callee, is_windows_);
                        max_outgoing = std::max(max_outgoing, plan.outgoing_bytes);
                    }
                } else if (inst.kind == InstKind::kCallIndirect) {
                    has_any_call = true;
                    const auto plan = PlanCallAbi(types_, inst.callee, is_windows_);
                    max_outgoing = std::max(max_outgoing, plan.outgoing_bytes);
                } else if (inst.kind == InstKind::kBinary && IsI128(inst.type)) {
                    const auto bop = static_cast<BinOp>(inst.op);
                    if (bop == BinOp::SDiv || bop == BinOp::ExactSDiv || bop == BinOp::UDiv ||
                        bop == BinOp::SRem || bop == BinOp::URem) {
                        has_any_call = true;
                        needs_i128_rt_temps = true;
                    }
                } else if (inst.kind == InstKind::kCast) {
                    const auto cop = static_cast<CastOp>(inst.op);
                    if (((cop == CastOp::SIToFP || cop == CastOp::UIToFP) && IsI128(inst.type2)) ||
                        ((cop == CastOp::FPToSI || cop == CastOp::FPToUI) && IsI128(inst.type))) {
                        has_any_call = true;
                        needs_i128_rt_temps = true;
                    }
                }
            }
        }
        int32_t i128_tmp_a = 0;
        int32_t i128_tmp_b = 0;
        if (needs_i128_rt_temps && is_windows_) {
            i128_tmp_a = alloc_slot(16, 16);
            i128_tmp_b = alloc_slot(16, 16);
        }
        if (has_any_call && is_windows_) {
            max_outgoing = std::max<uint32_t>(max_outgoing, 32);
        }

        const uint64_t total_frame = RoundUpU64(frame_cursor + max_outgoing, 16);
        if (total_frame > (uint64_t{1} << 29U)) {
            Unsupported("total stack frame too large");
        }

        // Helper lambdas for loading/storing SSA values in this function
        auto val_bytes = [&](IrType t) -> unsigned {
            if (t->kind == IrTypeNode::Ptr) {
                return 8;
            }
            if (t->kind == IrTypeNode::Float) {
                return 4;
            }
            if (t->kind == IrTypeNode::Double) {
                return 8;
            }
            if (t->kind == IrTypeNode::Int) {
                if (t->bits == 128) {
                    Unsupported("val_bytes called on i128");
                }
                return t->bits <= 8 ? 1U : t->bits <= 16 ? 2U : t->bits <= 32 ? 4U : 8U;
            }
            Unsupported("non-scalar val_bytes");
        };

        auto load_i128 = [&](Ref r, Reg dst_lo, Reg dst_hi) {
            if (!IsFnRef(r)) {
                Unsupported("unexpected non-fn ref for i128");
            }
            const auto& fv = fn.vals[DecodeIdx(r)];
            if (fv.kind == ValKind::kImmInt) {
                a.MovImm64(dst_lo, fv.imm);
                a.MovImm64(dst_hi, fv.imm_hi);
                return;
            }
            if (fv.kind == ValKind::kPoison) {
                a.XorR32R32(dst_lo, dst_lo);
                a.XorR32R32(dst_hi, dst_hi);
                return;
            }
            if (fv.kind == ValKind::kSlot) {
                a.LoadMem(8, dst_lo, kRbp, -fv.rbp_off);
                a.LoadMem(8, dst_hi, kRbp, -fv.rbp_off + 8);
                return;
            }
            Unsupported("unexpected ValKind for i128");
        };

        auto store_slot_i128 = [&](uint32_t v_idx, Reg src_lo, Reg src_hi) {
            const auto& fv = fn.vals[v_idx];
            a.StoreMem(8, kRbp, -fv.rbp_off, src_lo);
            a.StoreMem(8, kRbp, -fv.rbp_off + 8, src_hi);
        };

        auto emit_sym_addr = [&](Reg dst, const std::string& sym, int64_t addend) {
            if (!is_windows_ && !dso_local_syms_.contains(sym)) {
                a.MovGotSym(dst, sym, addend);
            } else {
                a.LeaRipSym(dst, sym, addend);
            }
        };

        auto load_scalar_gpr = [&](Ref r, IrType t, Reg dst) {
            if (t->kind == IrTypeNode::Int && t->bits > 64) {
                Unsupported("integer width > 64 in load_scalar_gpr");
            }
            if (IsModRef(r)) {
                const auto& mv = mod_vals_[DecodeIdx(r)];
                if (mv.kind == ModVal::kNullPtr) {
                    a.XorR32R32(dst, dst);
                } else {
                    emit_sym_addr(dst, mv.symbol, 0);
                }
                return;
            }
            const auto& fv = fn.vals[DecodeIdx(r)];
            switch (fv.kind) {
            case ValKind::kImmInt:
                a.MovImm64(dst, fv.imm);
                return;
            case ValKind::kPoison:
                a.XorR32R32(dst, dst);
                return;
            case ValKind::kAllocaPtr:
                a.LeaMem(dst, kRbp, -fv.rbp_off);
                return;
            case ValKind::kGlobalAddr:
                emit_sym_addr(dst, fv.sym, fv.addend);
                return;
            case ValKind::kSlot:
                a.LoadMem(val_bytes(t), dst, kRbp, -fv.rbp_off);
                return;
            case ValKind::kImmFloat:
                a.MovImm64(dst, fv.imm);
                return;
            }
        };

        auto load_fp_xmm = [&](Ref r, bool is_f64, Xmm dst, Reg scratch_gpr) {
            if (IsFnRef(r)) {
                const auto& fv = fn.vals[DecodeIdx(r)];
                if (fv.kind == ValKind::kImmFloat) {
                    a.MovImm64(scratch_gpr, fv.imm);
                    a.MovXmmGpr(is_f64, dst, scratch_gpr);
                    return;
                }
                if (fv.kind == ValKind::kPoison) {
                    a.XorR32R32(scratch_gpr, scratch_gpr);
                    a.MovXmmGpr(is_f64, dst, scratch_gpr);
                    return;
                }
                if (fv.kind == ValKind::kSlot) {
                    a.MovfpLoad(is_f64, dst, kRbp, -fv.rbp_off);
                    return;
                }
            }
            Unsupported("unexpected fp operand kind");
        };

        auto store_slot_gpr = [&](uint32_t v_idx, IrType t, Reg src) {
            const auto& fv = fn.vals[v_idx];
            a.StoreMem(val_bytes(t), kRbp, -fv.rbp_off, src);
        };

        auto store_slot_fp = [&](uint32_t v_idx, bool is_f64, Xmm src) {
            const auto& fv = fn.vals[v_idx];
            a.MovfpStore(is_f64, kRbp, -fv.rbp_off, src);
        };

        // Copy `n` bytes from [src_ptr] to [dst_ptr] (clobbers RDI, RSI, RCX, RAX).
        auto emit_copy_bytes = [&](Reg dst_ptr, Reg src_ptr, uint64_t n) {
            if (n == 0) {
                return;
            }
            if (n <= 64) {
                uint64_t off = 0;
                while (off + 8 <= n) {
                    a.LoadMem(8, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(8, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 8;
                }
                if (off + 4 <= n) {
                    a.LoadMem(4, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(4, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 4;
                }
                if (off + 2 <= n) {
                    a.LoadMem(2, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(2, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 2;
                }
                if (off + 1 <= n) {
                    a.LoadMem(1, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(1, dst_ptr, static_cast<int32_t>(off), kRax);
                }
                return;
            }
            if (dst_ptr == kRsi && src_ptr == kRdi) {
                a.MovR64R64(kR10, src_ptr);
                a.MovR64R64(kRdi, dst_ptr);
                a.MovR64R64(kRsi, kR10);
            } else if (dst_ptr == kRsi) {
                a.MovR64R64(kRdi, dst_ptr);
                a.MovR64R64(kRsi, src_ptr);
            } else {
                a.MovR64R64(kRsi, src_ptr);
                a.MovR64R64(kRdi, dst_ptr);
            }
            a.MovImm64(kRcx, n);
            a.Cld();
            a.RepMovsb();
        };

        // Zero `n` bytes at [dst_ptr] (clobbers RDI, RCX, RAX).
        auto emit_zero_bytes = [&](Reg dst_ptr, uint64_t n) {
            if (n == 0) {
                return;
            }
            a.XorR32R32(kRax, kRax);
            if (n <= 64) {
                uint64_t off = 0;
                while (off + 8 <= n) {
                    a.StoreMem(8, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 8;
                }
                if (off + 4 <= n) {
                    a.StoreMem(4, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 4;
                }
                if (off + 2 <= n) {
                    a.StoreMem(2, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 2;
                }
                if (off + 1 <= n) {
                    a.StoreMem(1, dst_ptr, static_cast<int32_t>(off), kRax);
                }
                return;
            }
            a.MovR64R64(kRdi, dst_ptr);
            a.MovImm64(kRcx, n);
            a.Cld();
            a.RepStosb();
        };

        // Copy arbitrary value `src` of type `t` into memory at `[dst_base + dst_disp]`.
        auto store_val_to_mem = [&](Ref src, IrType t, Reg dst_base, int32_t dst_disp) {
            if (IsFpType(t)) {
                load_fp_xmm(src, t->kind == IrTypeNode::Double, kXmm0, kRax);
                a.MovfpStore(t->kind == IrTypeNode::Double, dst_base, dst_disp, kXmm0);
                return;
            }
            if (IsI128(t)) {
                load_i128(src, kRax, kRdx);
                a.StoreMem(8, dst_base, dst_disp, kRax);
                a.StoreMem(8, dst_base, dst_disp + 8, kRdx);
                return;
            }
            if (IsScalarType(t)) {
                load_scalar_gpr(src, t, kRax);
                a.StoreMem(val_bytes(t), dst_base, dst_disp, kRax);
                return;
            }
            const uint64_t sz = types_.alloc_size(t);
            if (sz == 0) {
                return;
            }
            if (IsFnRef(src) && fn.vals[DecodeIdx(src)].kind == ValKind::kPoison) {
                a.LeaMem(kR10, dst_base, dst_disp);
                emit_zero_bytes(kR10, sz);
                return;
            }
            if (!IsFnRef(src) || fn.vals[DecodeIdx(src)].kind != ValKind::kSlot) {
                Unsupported("unsupported aggregate source ref");
            }
            const int32_t src_off = fn.vals[DecodeIdx(src)].rbp_off;
            a.LeaMem(kR10, dst_base, dst_disp);
            a.LeaMem(kR11, kRbp, -src_off);
            emit_copy_bytes(kR10, kR11, sz);
        };

        // 2. Emit prologue (Win64: 6-byte `push rbp; push rdi; push rsi; mov rbp, rsp` matches
        //    `.xdata` UNWIND_INFO and keeps RBP 16-byte aligned; Linux: `push rbp; mov rbp, rsp`).
        a.Push(kRbp);
        if (is_windows_) {
            a.Push(kRdi);
            a.Push(kRsi);
        }
        a.MovR64R64(kRbp, kRsp);
        if (total_frame >= 4096) {
            if (is_windows_) {
                a.MovImm64(kRax, total_frame);
                a.CallSym("__chkstk");
                a.SubRr(8, kRsp, kRax);
            } else {
                // Inline page-probe loop for Linux (matching LLVM probe-stack=inline-asm).
                const uint32_t probe_loop = a.NewLabel();
                const uint32_t probe_done = a.NewLabel();
                a.MovImm64(kR11, total_frame);
                a.Bind(probe_loop);
                a.CmpR64Imm32(kR11, 4096);
                a.Jcc(kCcB, probe_done);
                a.SubR64Imm32(kRsp, 4096);
                a.OrMem64Imm8(kRsp, 0, 0);
                a.SubR64Imm32(kR11, 4096);
                a.Jmp(probe_loop);
                a.Bind(probe_done);
                a.SubRr(8, kRsp, kR11);
                a.OrMem64Imm8(kRsp, 0, 0);
            }
        } else if (total_frame > 0) {
            a.SubR64Imm32(kRsp, static_cast<int32_t>(total_frame));
        }

        // Spill all incoming parameters into their stack slots!
        const auto in_plan = PlanCallAbi(types_, fn.callee, is_windows_);
        for (const auto& leaf : in_plan.leaves) {
            const uint32_t pval = fn.param_vals[leaf.param_index];
            const int32_t dest_disp =
                -fn.vals[pval].rbp_off + static_cast<int32_t>(leaf.field_offset);
            if (leaf.in_reg) {
                if (leaf.is_fp) {
                    a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, dest_disp,
                                  static_cast<Xmm>(leaf.reg));
                } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                    a.MovR64R64(kRax, static_cast<Reg>(leaf.reg));
                    a.AndR64Imm32(kRax, 1);
                    a.StoreMem(1, kRbp, dest_disp, kRax);
                } else {
                    a.StoreMem(val_bytes(leaf.type), kRbp, dest_disp, static_cast<Reg>(leaf.reg));
                }
            } else {
                // Win64: [RBP+0]=RSI, +8=RDI, +16=RBP, +24=retaddr, +32..+63=shadow, +64=arg5.
                // SysV:  [RBP+0]=RBP, +8=retaddr, +16=stack arg0.
                const int32_t caller_disp = (is_windows_ ? 64 : 16) + leaf.stack_slot * 8;
                if (leaf.is_fp) {
                    a.MovfpLoad(leaf.type->kind == IrTypeNode::Double, kXmm0, kRbp, caller_disp);
                    a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, dest_disp, kXmm0);
                } else {
                    a.LoadMem(val_bytes(leaf.type), kRax, kRbp, caller_disp);
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                        a.AndR64Imm32(kRax, 1);
                    }
                    a.StoreMem(val_bytes(leaf.type), kRbp, dest_disp, kRax);
                }
            }
        }

        // Emit entry-block frame_stores
        for (size_t i = 0; i < fn.frame_stores.size(); ++i) {
            const Ref val = fn.frame_stores[i].first;
            const Ref dest = fn.frame_stores[i].second;
            const IrType st_ty = fn.frame_store_types[i];
            load_scalar_gpr(dest, types_.ptr(), kR9);
            store_val_to_mem(val, st_ty, kR9, 0);
        }

        // Allocate assembler labels for every basic block
        std::vector<uint32_t> blk_labels(fn.blocks.size());
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            blk_labels[b] = a.NewLabel();
        }

        const uint32_t epilogue_label = a.NewLabel();
        const auto ret_plan = PlanReturnAbi(types_, fn.callee);

        // Helper to emit parallel-safe PHI copies for edge (pred -> succ).
        auto copy_rbp_slot = [&](int32_t dst_off, int32_t src_off, IrType t) {
            if (dst_off == src_off) {
                return;
            }
            if (IsFpType(t)) {
                const bool is_f64 = t->kind == IrTypeNode::Double;
                a.MovfpLoad(is_f64, kXmm0, kRbp, -src_off);
                a.MovfpStore(is_f64, kRbp, -dst_off, kXmm0);
            } else if (IsI128(t)) {
                a.LoadMem(8, kRax, kRbp, -src_off);
                a.LoadMem(8, kRdx, kRbp, -src_off + 8);
                a.StoreMem(8, kRbp, -dst_off, kRax);
                a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
            } else if (IsScalarType(t)) {
                const unsigned b = val_bytes(t);
                a.LoadMem(b, kRax, kRbp, -src_off);
                a.StoreMem(b, kRbp, -dst_off, kRax);
            } else {
                const uint64_t sz = types_.alloc_size(t);
                if (sz > 0) {
                    a.LeaMem(kR10, kRbp, -dst_off);
                    a.LeaMem(kR11, kRbp, -src_off);
                    emit_copy_bytes(kR10, kR11, sz);
                }
            }
        };
        auto emit_phi_copies = [&](uint32_t pred, uint32_t succ) {
            const uint64_t key = (static_cast<uint64_t>(pred) << 32U) | succ;
            const auto it = fn.phi_copies.find(key);
            if (it == fn.phi_copies.end()) {
                return;
            }
            const auto staged_it = phi_staged.find(key);
            if (staged_it != phi_staged.end()) {
                // Phase 1: snapshot every conflicting source slot into its dedicated temp slot.
                for (const auto& st : staged_it->second) {
                    copy_rbp_slot(st.tmp_rbp_off, fn.vals[st.src_val].rbp_off, st.type);
                }
            }
            // Phase 2: write all PHI destinations, reading staged sources from their temp slots.
            for (const auto& cp : it->second) {
                if (IsFnRef(cp.src)) {
                    const uint32_t src_idx = DecodeIdx(cp.src);
                    if (src_idx == cp.dest_val) {
                        continue; // self-copy no-op
                    }
                    if (staged_it != phi_staged.end()) {
                        int32_t staged_off = 0;
                        for (const auto& st : staged_it->second) {
                            if (st.src_val == src_idx) {
                                staged_off = st.tmp_rbp_off;
                                break;
                            }
                        }
                        if (staged_off != 0) {
                            copy_rbp_slot(fn.vals[cp.dest_val].rbp_off, staged_off, cp.type);
                            continue;
                        }
                    }
                }
                store_val_to_mem(cp.src, cp.type, kRbp, -fn.vals[cp.dest_val].rbp_off);
            }
        };
        auto has_phi_copies = [&](uint32_t pred, uint32_t succ) -> bool {
            const uint64_t key = (static_cast<uint64_t>(pred) << 32U) | succ;
            return fn.phi_copies.contains(key);
        };

        // Helper to emit an intrinsic call
        auto emit_intrinsic = [&](const FastInst& inst) {
            const std::string sym = lowering::symbol_of(inst.callee);
            if (sym == "llvm.memcpy.p0.p0.i64") {
                load_scalar_gpr(inst.args[0], types_.ptr(), kRdi);
                load_scalar_gpr(inst.args[1], types_.ptr(), kRsi);
                load_scalar_gpr(inst.args[2], types_.i64(), kRcx);
                a.Cld();
                a.RepMovsb();
                return;
            }
            if (sym == "llvm.memset.p0.i64") {
                load_scalar_gpr(inst.args[0], types_.ptr(), kRdi);
                load_scalar_gpr(inst.args[1], types_.i8(), kRax);
                load_scalar_gpr(inst.args[2], types_.i64(), kRcx);
                a.Cld();
                a.RepStosb();
                return;
            }
            if (sym == "llvm.memmove.p0.p0.i64") {
                load_scalar_gpr(inst.args[0], types_.ptr(), kRdi);
                load_scalar_gpr(inst.args[1], types_.ptr(), kRsi);
                load_scalar_gpr(inst.args[2], types_.i64(), kRcx);
                const uint32_t fwd = a.NewLabel();
                const uint32_t done = a.NewLabel();
                a.TestRr(8, kRcx, kRcx);
                a.Jcc(kCcE, done);
                a.CmpRr(8, kRdi, kRsi);
                a.Jcc(kCcBe, fwd);
                // backward copy: rdi += rcx - 1; rsi += rcx - 1; std; rep movsb; cld
                a.AddRr(8, kRdi, kRcx);
                a.SubR64Imm32(kRdi, 1);
                a.AddRr(8, kRsi, kRcx);
                a.SubR64Imm32(kRsi, 1);
                a.Std();
                a.RepMovsb();
                a.Cld();
                a.Jmp(done);
                a.Bind(fwd);
                a.Cld();
                a.RepMovsb();
                a.Bind(done);
                return;
            }
            if (sym == "llvm.x86.sse2.pause") {
                a.Pause();
                return;
            }
            if (IsSupportedOverflowIntrinsic(sym)) {
                const IrType elem_ty = inst.callee.params[0];
                const int32_t dst_off = fn.vals[inst.result].rbp_off;
                const uint64_t ov_off = PhysicalFieldOffset(types_, inst.type, 1);
                if (IsI128(elem_ty)) {
                    if (sym.starts_with("llvm.sadd.") || sym.starts_with("llvm.uadd.")) {
                        const bool is_signed = sym.starts_with("llvm.sadd.");
                        load_i128(inst.args[0], kRax, kRdx);
                        load_i128(inst.args[1], kRcx, kR8);
                        a.AddRr(8, kRax, kRcx);
                        a.AdcR64R64(kRdx, kR8);
                        a.Setcc(is_signed ? kCcO : kCcB, kR9);
                        a.StoreMem(8, kRbp, -dst_off, kRax);
                        a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kR9);
                        return;
                    }
                    if (sym.starts_with("llvm.ssub.") || sym.starts_with("llvm.usub.")) {
                        const bool is_signed = sym.starts_with("llvm.ssub.");
                        load_i128(inst.args[0], kRax, kRdx);
                        load_i128(inst.args[1], kRcx, kR8);
                        a.SubRr(8, kRax, kRcx);
                        a.SbbR64R64(kRdx, kR8);
                        a.Setcc(is_signed ? kCcO : kCcB, kR9);
                        a.StoreMem(8, kRbp, -dst_off, kRax);
                        a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kR9);
                        return;
                    }
                    if (sym.starts_with("llvm.umul.") || sym.starts_with("llvm.smul.")) {
                        const bool is_signed = sym.starts_with("llvm.smul.");
                        load_i128(inst.args[0], kR8, kR9);   // a_lo, a_hi
                        load_i128(inst.args[1], kR10, kR11); // b_lo, b_hi
                        if (is_signed) {
                            // Save neg_res = (a_hi ^ b_hi) < 0 in dst ov byte temporarily.
                            a.MovR64R64(kRax, kR9);
                            a.XorRr(8, kRax, kR11);
                            a.TestRr(8, kRax, kRax);
                            a.Setcc(kCcS, kRax);
                            a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRax);
                            // |a|
                            const uint32_t a_pos = a.NewLabel();
                            a.TestRr(8, kR9, kR9);
                            a.Jcc(kCcNs, a_pos);
                            a.XorR32R32(kRax, kRax);
                            a.NotR(8, kR8);
                            a.NotR(8, kR9);
                            a.AddR64Imm32(kR8, 1);
                            a.AdcR64R64(kR9, kRax);
                            a.Bind(a_pos);
                            // |b|
                            const uint32_t b_pos = a.NewLabel();
                            a.TestRr(8, kR11, kR11);
                            a.Jcc(kCcNs, b_pos);
                            a.XorR32R32(kRax, kRax);
                            a.NotR(8, kR10);
                            a.NotR(8, kR11);
                            a.AddR64Imm32(kR10, 1);
                            a.AdcR64R64(kR11, kRax);
                            a.Bind(b_pos);
                        }
                        // Unsigned 128x128 -> (RAX = u_lo, RDX = u_hi), RDI = uov
                        a.TestRr(8, kR9, kR9);
                        a.Setcc(kCcNe, kRdi);
                        a.TestRr(8, kR11, kR11);
                        a.Setcc(kCcNe, kRsi);
                        a.AndRr(1, kRdi, kRsi);
                        // a_hi * b_lo
                        a.MovR64R64(kRax, kR9);
                        a.MulR(8, kR10);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);
                        a.MovR64R64(kRcx, kRax);
                        // a_lo * b_hi
                        a.MovR64R64(kRax, kR8);
                        a.MulR(8, kR11);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);
                        a.AddRr(8, kRcx, kRax);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);
                        // a_lo * b_lo
                        a.MovR64R64(kRax, kR8);
                        a.MulR(8, kR10);
                        a.AddRr(8, kRdx, kRcx);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);

                        if (is_signed) {
                            const uint32_t is_neg = a.NewLabel(), done_mul = a.NewLabel();
                            a.LoadMem(1, kRcx, kRbp, -dst_off + static_cast<int32_t>(ov_off));
                            a.TestR8Imm8(kRcx, 1);
                            a.Jcc(kCcNe, is_neg);
                            // Non-negative product: overflow if uov || (u_hi < 0)
                            a.TestRr(8, kRdx, kRdx);
                            a.Setcc(kCcS, kRsi);
                            a.OrRr(1, kRdi, kRsi);
                            a.Jmp(done_mul);
                            a.Bind(is_neg);
                            // Negate (RAX, RDX); overflow if uov || (neg != 0 && neg_hi >= 0)
                            a.XorR32R32(kRcx, kRcx);
                            a.NotR(8, kRax);
                            a.NotR(8, kRdx);
                            a.AddR64Imm32(kRax, 1);
                            a.AdcR64R64(kRdx, kRcx);
                            a.MovR64R64(kR8, kRax);
                            a.OrRr(8, kR8, kRdx);
                            a.Setcc(kCcNe, kRsi);
                            a.TestRr(8, kRdx, kRdx);
                            a.Setcc(kCcNs, kRcx);
                            a.AndRr(1, kRcx, kRsi);
                            a.OrRr(1, kRdi, kRcx);
                            a.Bind(done_mul);
                        }
                        a.StoreMem(8, kRbp, -dst_off, kRax);
                        a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRdi);
                        return;
                    }
                }
                const unsigned b = val_bytes(elem_ty);
                load_scalar_gpr(inst.args[0], elem_ty, kRax);
                load_scalar_gpr(inst.args[1], elem_ty, kRcx);
                if (sym.starts_with("llvm.sadd.")) {
                    a.AddRr(b, kRax, kRcx);
                    a.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.uadd.")) {
                    a.AddRr(b, kRax, kRcx);
                    a.Setcc(kCcB, kRdx);
                } else if (sym.starts_with("llvm.ssub.")) {
                    a.SubRr(b, kRax, kRcx);
                    a.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.usub.")) {
                    a.SubRr(b, kRax, kRcx);
                    a.Setcc(kCcB, kRdx);
                } else if (sym.starts_with("llvm.smul.")) {
                    a.ImulRr(b, kRax, kRcx);
                    a.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.umul.")) {
                    a.MulR(b, kRcx);
                    a.Setcc(kCcB, kRdx);
                }
                a.StoreMem(b, kRbp, -dst_off, kRax);
                a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRdx);
                return;
            }
            if (sym == "llvm.fabs.f32") {
                load_scalar_gpr(inst.args[0], types_.f32(), kRax);
                a.MovImm64(kRcx, 0x7FFFFFFFULL);
                a.AndRr(4, kRax, kRcx);
                store_slot_gpr(inst.result, types_.f32(), kRax);
                return;
            }
            if (sym == "llvm.fabs.f64") {
                load_scalar_gpr(inst.args[0], types_.f64(), kRax);
                a.MovImm64(kRcx, 0x7FFFFFFFFFFFFFFFULL);
                a.AndRr(8, kRax, kRcx);
                store_slot_gpr(inst.result, types_.f64(), kRax);
                return;
            }
            if (sym == "llvm.sqrt.f32" || sym == "llvm.sqrt.f64") {
                const bool is_f64 = sym == "llvm.sqrt.f64";
                load_fp_xmm(inst.args[0], is_f64, kXmm0, kRax);
                a.FpBinop(is_f64, 0x51U, kXmm0, kXmm0);
                store_slot_fp(inst.result, is_f64, kXmm0);
                return;
            }
            if (sym == "llvm.copysign.f32" || sym == "llvm.copysign.f64") {
                const bool is_f64 = sym == "llvm.copysign.f64";
                const unsigned b = is_f64 ? 8U : 4U;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                load_scalar_gpr(inst.args[1], inst.type, kRcx);
                a.MovImm64(kRdx, is_f64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
                a.AndRr(b, kRax, kRdx);
                a.MovImm64(kRdx, is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
                a.AndRr(b, kRcx, kRdx);
                a.OrRr(b, kRax, kRcx);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.bswap.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kRax, kRdx);
                    a.BswapR(8, kRax);
                    a.BswapR(8, kRdx);
                    store_slot_i128(inst.result, kRdx, kRax);
                    return;
                }
                const unsigned b = val_bytes(inst.type);
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                a.BswapR(b, kRax);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.ctlz.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kR8, kR9);
                    const uint32_t hi_nz = a.NewLabel(), lo_nz = a.NewLabel(),
                                   done = a.NewLabel();
                    a.TestRr(8, kR9, kR9);
                    a.Jcc(kCcNe, hi_nz);
                    a.TestRr(8, kR8, kR8);
                    a.Jcc(kCcNe, lo_nz);
                    a.MovImm64(kRax, 128);
                    a.Jmp(done);
                    a.Bind(hi_nz);
                    a.BsrR64R64(kRcx, kR9);
                    a.MovImm64(kRax, 63);
                    a.SubRr(8, kRax, kRcx);
                    a.Jmp(done);
                    a.Bind(lo_nz);
                    a.BsrR64R64(kRcx, kR8);
                    a.MovImm64(kRax, 127);
                    a.SubRr(8, kRax, kRcx);
                    a.Bind(done);
                    a.XorR32R32(kRdx, kRdx);
                    store_slot_i128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                if (bits < 64) {
                    if (bits == 8) {
                        a.MovzxR64R8(kRax, kRax);
                    } else if (bits == 16) {
                        a.MovzxR64R16(kRax, kRax);
                    } else {
                        a.MovR32R32(kRax, kRax);
                    }
                }
                const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                a.TestRr(8, kRax, kRax);
                a.Jcc(kCcNe, nonz);
                a.MovImm64(kRax, bits);
                a.Jmp(done);
                a.Bind(nonz);
                a.BsrR64R64(kRcx, kRax);
                a.MovImm64(kRax, bits - 1);
                a.SubRr(8, kRax, kRcx);
                a.Bind(done);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.cttz.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kR8, kR9);
                    const uint32_t lo_nz = a.NewLabel(), hi_nz = a.NewLabel(),
                                   done = a.NewLabel();
                    a.TestRr(8, kR8, kR8);
                    a.Jcc(kCcNe, lo_nz);
                    a.TestRr(8, kR9, kR9);
                    a.Jcc(kCcNe, hi_nz);
                    a.MovImm64(kRax, 128);
                    a.Jmp(done);
                    a.Bind(lo_nz);
                    a.BsfR64R64(kRax, kR8);
                    a.Jmp(done);
                    a.Bind(hi_nz);
                    a.BsfR64R64(kRax, kR9);
                    a.AddR64Imm32(kRax, 64);
                    a.Bind(done);
                    a.XorR32R32(kRdx, kRdx);
                    store_slot_i128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                if (bits < 64) {
                    if (bits == 8) {
                        a.MovzxR64R8(kRax, kRax);
                    } else if (bits == 16) {
                        a.MovzxR64R16(kRax, kRax);
                    } else {
                        a.MovR32R32(kRax, kRax);
                    }
                }
                const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                a.TestRr(8, kRax, kRax);
                a.Jcc(kCcNe, nonz);
                a.MovImm64(kRax, bits);
                a.Jmp(done);
                a.Bind(nonz);
                a.BsfR64R64(kRax, kRax);
                a.Bind(done);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.ctpop.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kRax, kR8);
                    a.XorR32R32(kRcx, kRcx);
                    auto pop_loop = [&](Reg r) {
                        const uint32_t lp = a.NewLabel(), dn = a.NewLabel();
                        a.Bind(lp);
                        a.TestRr(8, r, r);
                        a.Jcc(kCcE, dn);
                        a.MovR64R64(kRdx, r);
                        a.SubR64Imm32(kRdx, 1);
                        a.AndRr(8, r, kRdx);
                        a.AddR64Imm32(kRcx, 1);
                        a.Jmp(lp);
                        a.Bind(dn);
                    };
                    pop_loop(kRax);
                    pop_loop(kR8);
                    a.XorR32R32(kRdx, kRdx);
                    store_slot_i128(inst.result, kRcx, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                if (bits == 8) {
                    a.MovzxR64R8(kRax, kRax);
                } else if (bits == 16) {
                    a.MovzxR64R16(kRax, kRax);
                } else if (bits == 32) {
                    a.MovR32R32(kRax, kRax);
                }
                // Portable Kernighan bit-count loop (works on all x86_64 CPUs, zero ISA req).
                a.XorR32R32(kRcx, kRcx);
                const uint32_t lp = a.NewLabel(), dn = a.NewLabel();
                a.Bind(lp);
                a.TestRr(8, kRax, kRax);
                a.Jcc(kCcE, dn);
                a.MovR64R64(kRdx, kRax);
                a.SubR64Imm32(kRdx, 1);
                a.AndRr(8, kRax, kRdx);
                a.AddR64Imm32(kRcx, 1);
                a.Jmp(lp);
                a.Bind(dn);
                store_slot_gpr(inst.result, inst.type, kRcx);
                return;
            }
            if (sym.starts_with("llvm.fshl.i") || sym.starts_with("llvm.fshr.i")) {
                const bool is_left = sym.starts_with("llvm.fshl.");
                if (IsI128(inst.type)) {
                    // fshl(hi, lo, s): (hi << (s%128)) | (lo >> (128 - s%128))
                    // fshr(hi, lo, s): (lo >> (s%128)) | (hi << (128 - s%128))
                    load_i128(inst.args[2], kRcx, kRax); // shift in CL
                    a.AndR64Imm32(kRcx, 127);
                    const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                    a.TestRr(4, kRcx, kRcx);
                    a.Jcc(kCcNe, nonz);
                    load_i128(is_left ? inst.args[0] : inst.args[1], kRax, kRdx);
                    a.Jmp(done);
                    a.Bind(nonz);
                    // Save shift s in R11
                    a.MovR64R64(kR11, kRcx);
                    auto shl128 = [&](Reg lo, Reg hi, Reg cnt_in_rcx) {
                        (void)cnt_in_rcx;
                        const uint32_t ge64 = a.NewLabel(), sd = a.NewLabel();
                        a.TestR8Imm8(kRcx, 64);
                        a.Jcc(kCcNe, ge64);
                        a.ShldR64R64Cl(hi, lo);
                        a.ShiftCl(8, 4 /* SHL */, lo);
                        a.Jmp(sd);
                        a.Bind(ge64);
                        a.MovR64R64(hi, lo);
                        a.ShiftCl(8, 4 /* SHL */, hi);
                        a.XorR32R32(lo, lo);
                        a.Bind(sd);
                    };
                    auto lshr128 = [&](Reg lo, Reg hi, Reg cnt_in_rcx) {
                        (void)cnt_in_rcx;
                        const uint32_t ge64 = a.NewLabel(), sd = a.NewLabel();
                        a.TestR8Imm8(kRcx, 64);
                        a.Jcc(kCcNe, ge64);
                        a.ShrdR64R64Cl(lo, hi);
                        a.ShiftCl(8, 5 /* SHR */, hi);
                        a.Jmp(sd);
                        a.Bind(ge64);
                        a.MovR64R64(lo, hi);
                        a.ShiftCl(8, 5 /* SHR */, lo);
                        a.XorR32R32(hi, hi);
                        a.Bind(sd);
                    };
                    if (is_left) {
                        load_i128(inst.args[0], kR8, kR9);
                        shl128(kR8, kR9, kRcx);
                        a.MovImm64(kRcx, 128);
                        a.SubRr(4, kRcx, kR11);
                        load_i128(inst.args[1], kRax, kRdx);
                        lshr128(kRax, kRdx, kRcx);
                        a.OrRr(8, kRax, kR8);
                        a.OrRr(8, kRdx, kR9);
                    } else {
                        load_i128(inst.args[1], kR8, kR9);
                        lshr128(kR8, kR9, kRcx);
                        a.MovImm64(kRcx, 128);
                        a.SubRr(4, kRcx, kR11);
                        load_i128(inst.args[0], kRax, kRdx);
                        shl128(kRax, kRdx, kRcx);
                        a.OrRr(8, kRax, kR8);
                        a.OrRr(8, kRdx, kR9);
                    }
                    a.Bind(done);
                    store_slot_i128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                const unsigned b = val_bytes(inst.type);
                // fshl(hi, lo, s): ((hi << (s % W)) | (lo >> (W - s % W))) when s%W != 0 else hi
                // fshr(hi, lo, s): ((lo >> (s % W)) | (hi << (W - s % W))) when s%W != 0 else lo
                load_scalar_gpr(inst.args[0], inst.type, kR8);  // hi
                load_scalar_gpr(inst.args[1], inst.type, kR9);  // lo
                load_scalar_gpr(inst.args[2], inst.type, kRcx); // shift
                a.AndR64Imm32(kRcx, static_cast<int32_t>(bits - 1));
                const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                a.TestRr(4, kRcx, kRcx);
                a.Jcc(kCcNe, nonz);
                a.MovR64R64(kRax, is_left ? kR8 : kR9);
                a.Jmp(done);
                a.Bind(nonz);
                if (is_left) {
                    a.MovR64R64(kRax, kR8);
                    a.ShiftCl(b, 4 /* SHL */, kRax);
                    a.MovImm64(kRdx, bits);
                    a.SubRr(4, kRdx, kRcx);
                    a.MovR64R64(kRcx, kRdx);
                    a.MovR64R64(kRdx, kR9);
                    a.ShiftCl(b, 5 /* SHR */, kRdx);
                    a.OrRr(b, kRax, kRdx);
                } else {
                    a.MovR64R64(kRax, kR9);
                    a.ShiftCl(b, 5 /* SHR */, kRax);
                    a.MovImm64(kRdx, bits);
                    a.SubRr(4, kRdx, kRcx);
                    a.MovR64R64(kRcx, kRdx);
                    a.MovR64R64(kRdx, kR8);
                    a.ShiftCl(b, 4 /* SHL */, kRdx);
                    a.OrRr(b, kRax, kRdx);
                }
                a.Bind(done);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.abs.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kRax, kRdx);
                    a.TestRr(8, kRdx, kRdx);
                    const uint32_t done = a.NewLabel();
                    a.Jcc(kCcNs, done);
                    a.XorR32R32(kRcx, kRcx);
                    a.NegR(8, kRax);
                    a.AdcR64R64(kRdx, kRcx);
                    a.NegR(8, kRdx);
                    a.Bind(done);
                    store_slot_i128(inst.result, kRax, kRdx);
                } else {
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.args[0], inst.type, kRax);
                    a.TestRr(b, kRax, kRax);
                    const uint32_t done = a.NewLabel();
                    a.Jcc(kCcNs, done);
                    a.NegR(b, kRax);
                    a.Bind(done);
                    store_slot_gpr(inst.result, inst.type, kRax);
                }
                return;
            }
            Unsupported("unhandled intrinsic in emit: " + sym);
        };

        // Helper to emit a direct or indirect call
        auto emit_call = [&](const FastInst& inst, bool is_indirect) {
            const auto call_plan = PlanCallAbi(types_, inst.callee, is_windows_);
            const auto call_ret_plan = PlanReturnAbi(types_, inst.callee);

            // Build expanded Ref vector matching call_plan param_index (sret first if present)
            std::vector<Ref> all_args;
            all_args.reserve(inst.args.size() + (inst.callee.sret ? 1 : 0));
            if (inst.callee.sret) {
                all_args.push_back(inst.c);
            }
            for (const auto arg : inst.args) {
                all_args.push_back(arg);
            }

            // Helper to load one ABI param leaf into a target GPR or XMM
            auto load_arg_leaf_gpr = [&](const AbiParamLeaf& leaf, Reg dst) {
                const Ref arg = all_args[leaf.param_index];
                const IrType orig_ty =
                    (inst.callee.sret && leaf.param_index == 0)
                        ? types_.ptr()
                        : inst.callee.params[leaf.param_index - (inst.callee.sret ? 1 : 0)];
                if (orig_ty->kind == IrTypeNode::Struct || orig_ty->kind == IrTypeNode::Array) {
                    const auto& fv = fn.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kPoison) {
                        a.XorR32R32(dst, dst);
                    } else {
                        a.LoadMem(val_bytes(leaf.type), dst, kRbp,
                                   -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    }
                } else if (IsI128(orig_ty)) {
                    const auto& fv = fn.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kImmInt) {
                        a.MovImm64(dst, leaf.field_offset == 0 ? fv.imm : fv.imm_hi);
                    } else if (fv.kind == ValKind::kPoison) {
                        a.XorR32R32(dst, dst);
                    } else if (fv.kind == ValKind::kSlot) {
                        a.LoadMem(8, dst, kRbp,
                                   -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    } else {
                        Unsupported("unexpected i128 call arg kind");
                    }
                } else {
                    load_scalar_gpr(arg, leaf.type, dst);
                }
                if (leaf.zext) {
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                        a.AndR64Imm32(dst, 1);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 8) {
                        a.MovzxR64R8(dst, dst);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 16) {
                        a.MovzxR64R16(dst, dst);
                    }
                } else if (leaf.sext) {
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 8) {
                        a.MovsxR64R8(dst, dst);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 16) {
                        a.MovsxR64R16(dst, dst);
                    }
                }
            };

            auto load_arg_leaf_fp = [&](const AbiParamLeaf& leaf, Xmm dst) {
                const Ref arg = all_args[leaf.param_index];
                const IrType orig_ty =
                    (inst.callee.sret && leaf.param_index == 0)
                        ? types_.ptr()
                        : inst.callee.params[leaf.param_index - (inst.callee.sret ? 1 : 0)];
                const bool is_f64 = leaf.type->kind == IrTypeNode::Double;
                if (orig_ty->kind == IrTypeNode::Struct || orig_ty->kind == IrTypeNode::Array) {
                    const auto& fv = fn.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kPoison) {
                        a.XorR32R32(kRax, kRax);
                        a.MovXmmGpr(is_f64, dst, kRax);
                    } else {
                        a.MovfpLoad(is_f64, dst, kRbp,
                                     -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    }
                } else {
                    load_fp_xmm(arg, is_f64, dst, kRax);
                }
            };

            // 1. Place all stack arguments first (so we can freely use RAX / XMM0)
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg) {
                    continue;
                }
                const int32_t out_disp = (is_windows_ ? 32 : 0) + leaf.stack_slot * 8;
                if (leaf.is_fp) {
                    load_arg_leaf_fp(leaf, kXmm0);
                    a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRsp, out_disp, kXmm0);
                } else {
                    load_arg_leaf_gpr(leaf, kRax);
                    a.StoreMem(8, kRsp, out_disp, kRax);
                }
            }

            // 2. Load indirect target into R11 (never an argument register on Win64 or SysV!)
            if (is_indirect) {
                load_scalar_gpr(inst.a, types_.ptr(), kR11);
            }

            // 3. Load all register arguments (note: load FP regs first since load_fp_xmm uses RAX!)
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg && leaf.is_fp) {
                    load_arg_leaf_fp(leaf, static_cast<Xmm>(leaf.reg));
                }
            }
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg && !leaf.is_fp) {
                    load_arg_leaf_gpr(leaf, static_cast<Reg>(leaf.reg));
                }
            }

            // 4. Variadic call ABI fixups after all argument loads that can use RAX as scratch.
            // An indirect target is already safe in R11.
            if (inst.callee.variadic) {
                if (is_windows_) {
                    // Win64 variadic calls require FP register args in slots 0..3 to also be
                    // mirrored into the corresponding integer registers (RCX, RDX, R8, R9).
                    static constexpr Reg kWinInt[4] = {kRcx, kRdx, kR8, kR9};
                    for (const auto& leaf : call_plan.leaves) {
                        if (leaf.in_reg && leaf.is_fp && leaf.reg < 4) {
                            a.MovGprXmm(true, kWinInt[leaf.reg], static_cast<Xmm>(leaf.reg));
                        }
                    }
                } else {
                    // SysV variadic calls pass the XMM count in AL.
                    a.MovImm64(kRax, call_plan.xmm_args);
                }
            }
            if (is_indirect) {
                a.CallR(kR11);
            } else {
                a.CallSym(lowering::symbol_of(inst.callee));
            }

            // 5. Store return value into result slot (and always pop any x87 return leaves).
            if (!call_ret_plan.is_void) {
                if (inst.result != 0) {
                    static constexpr Reg kRetInt[3] = {kRax, kRdx, kRcx};
                    static constexpr Xmm kRetFp[2] = {kXmm0, kXmm1};
                    const int32_t base_disp = -fn.vals[inst.result].rbp_off;
                    for (const auto& leaf : call_ret_plan.leaves) {
                        const int32_t d = base_disp + static_cast<int32_t>(leaf.offset);
                        if (leaf.is_fp) {
                            if (leaf.reg_idx < 2) {
                                a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, d,
                                              kRetFp[leaf.reg_idx]);
                            } else {
                                // reg_idx 2 = ST(0), reg_idx 3 = ST(1); forward iteration pops
                                // ST(0) first, then ST(1).
                                a.X87Fstp(leaf.type->kind == IrTypeNode::Double, kRbp, d);
                            }
                        } else {
                            const Reg r = kRetInt[leaf.reg_idx];
                            if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                                a.AndR64Imm32(r, 1);
                            }
                            a.StoreMem(val_bytes(leaf.type), kRbp, d, r);
                        }
                    }
                } else {
                    for (const auto& leaf : call_ret_plan.leaves) {
                        if (leaf.is_fp && leaf.reg_idx >= 2) {
                            a.X87FstpSt0();
                        }
                    }
                }
            }
        };

        // 3. Emit each basic block (collecting --debug=lines entries if enabled)
        std::vector<DbgLineEntry> fn_lines;
        if (debug_lines_ && fn.has_debug) {
            if (fn.is_artificial) {
                fn_lines.push_back(DbgLineEntry{0U, 0U, 0U});
            } else if (fn.dbg_line > 0) {
                fn_lines.push_back(DbgLineEntry{0U, fn.dbg_line, 1U});
            }
        }
        for (uint32_t bi = 0; bi < static_cast<uint32_t>(fn.blocks.size()); ++bi) {
            a.Bind(blk_labels[bi]);
            const auto& blk = fn.blocks[bi];
            for (const auto& inst : blk.insts) {
                const uint32_t inst_start_off = static_cast<uint32_t>(a.Code().size());
                switch (inst.kind) {
                case InstKind::kLoad: {
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    if (IsFpType(inst.type)) {
                        const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                        a.MovfpLoad(is_f64, kXmm0, kR9, 0);
                        store_slot_fp(inst.result, is_f64, kXmm0);
                    } else if (IsI128(inst.type)) {
                        a.LoadMem(8, kRax, kR9, 0);
                        a.LoadMem(8, kRdx, kR9, 8);
                        store_slot_i128(inst.result, kRax, kRdx);
                    } else if (IsScalarType(inst.type)) {
                        a.LoadMem(val_bytes(inst.type), kRax, kR9, 0);
                        store_slot_gpr(inst.result, inst.type, kRax);
                    } else {
                        const uint64_t sz = types_.alloc_size(inst.type);
                        a.LeaMem(kR10, kRbp, -fn.vals[inst.result].rbp_off);
                        emit_copy_bytes(kR10, kR9, sz);
                    }
                    break;
                }
                case InstKind::kStore: {
                    load_scalar_gpr(inst.b, types_.ptr(), kR9);
                    store_val_to_mem(inst.a, inst.type, kR9, 0);
                    break;
                }
                case InstKind::kAtomicLoad: {
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    // On x86-64 TSO, naturally aligned MOV provides Acquire/SeqCst load semantics
                    // when paired with locked/XCHG SeqCst stores.
                    a.LoadMem(b, kRax, kR9, 0);
                    store_slot_gpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kAtomicStore: {
                    const unsigned b = val_bytes(inst.type);
                    const auto order = static_cast<AtomicOrder>(inst.op);
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    load_scalar_gpr(inst.b, types_.ptr(), kR9);
                    if (order == AtomicOrder::SeqCst) {
                        a.XchgMemR(b, kR9, 0, kRax); // implicitly locked full barrier
                    } else {
                        a.StoreMem(b, kR9, 0, kRax);
                    }
                    break;
                }
                case InstKind::kAtomicRmw: {
                    const unsigned b = val_bytes(inst.type);
                    const auto rmw = static_cast<AtomicRmw>(inst.op);
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    load_scalar_gpr(inst.b, inst.type, kRcx);
                    if (rmw == AtomicRmw::Xchg) {
                        a.XchgMemR(b, kR9, 0, kRcx);
                        store_slot_gpr(inst.result, inst.type, kRcx);
                    } else if (rmw == AtomicRmw::Add) {
                        a.LockXaddMemR(b, kR9, 0, kRcx);
                        store_slot_gpr(inst.result, inst.type, kRcx);
                    } else if (rmw == AtomicRmw::Sub) {
                        a.NegR(b, kRcx);
                        a.LockXaddMemR(b, kR9, 0, kRcx);
                        store_slot_gpr(inst.result, inst.type, kRcx);
                    } else {
                        // CAS retry loop: RAX = old, RDX = desired, RCX = rhs, R9 = ptr
                        a.LoadMem(b, kRax, kR9, 0);
                        const uint32_t retry = a.NewLabel();
                        a.Bind(retry);
                        a.MovR64R64(kRdx, kRax);
                        switch (rmw) {
                        case AtomicRmw::And:
                            a.AndRr(b, kRdx, kRcx);
                            break;
                        case AtomicRmw::Or:
                            a.OrRr(b, kRdx, kRcx);
                            break;
                        case AtomicRmw::Xor:
                            a.XorRr(b, kRdx, kRcx);
                            break;
                        case AtomicRmw::Nand:
                            a.AndRr(b, kRdx, kRcx);
                            a.NotR(b, kRdx);
                            break;
                        case AtomicRmw::Min: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcGe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        case AtomicRmw::Max: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcLe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        case AtomicRmw::UMin: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcAe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        case AtomicRmw::UMax: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcBe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        default:
                            Unsupported("unsupported atomic_rmw op");
                        }
                        a.LockCmpxchgMemR(b, kR9, 0, kRdx);
                        a.Jcc(kCcNe, retry);
                        store_slot_gpr(inst.result, inst.type, kRax);
                    }
                    break;
                }
                case InstKind::kCmpXchg: {
                    const unsigned b = val_bytes(inst.type2);
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    load_scalar_gpr(inst.b, inst.type2, kRax);
                    load_scalar_gpr(inst.c, inst.type2, kRcx);
                    a.LockCmpxchgMemR(b, kR9, 0, kRcx);
                    a.Setcc(kCcE, kRdx);
                    const int32_t dst_off = fn.vals[inst.result].rbp_off;
                    const uint64_t ok_off = PhysicalFieldOffset(types_, inst.type, 1);
                    a.StoreMem(b, kRbp, -dst_off, kRax);
                    a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ok_off), kRdx);
                    break;
                }
                case InstKind::kFence: {
                    const bool single_thread = inst.target1 != 0;
                    const auto order = static_cast<AtomicOrder>(inst.op);
                    if (!single_thread && order == AtomicOrder::SeqCst) {
                        a.Mfence();
                    }
                    break;
                }
                case InstKind::kGep: {
                    load_scalar_gpr(inst.a, types_.ptr(), kRax);
                    IrType cur_ty = inst.type2;
                    for (size_t i = 0; i < inst.gep_indices.size(); ++i) {
                        const IrType idx_ty = inst.gep_indices[i].first;
                        const Ref idx_ref = inst.gep_indices[i].second;
                        uint64_t stride = 0;
                        if (i == 0) {
                            stride = types_.alloc_size(cur_ty);
                        } else if (cur_ty->kind == IrTypeNode::Array) {
                            cur_ty = cur_ty->element;
                            stride = types_.alloc_size(cur_ty);
                        } else if (cur_ty->kind == IrTypeNode::Struct) {
                            const auto& fv = fn.vals[DecodeIdx(idx_ref)];
                            const auto fi = static_cast<size_t>(fv.imm);
                            const uint64_t foff = PhysicalFieldOffset(types_, cur_ty, fi);
                            if (foff != 0) {
                                if (foff >
                                    static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
                                    Unsupported("struct field offset exceeds int32");
                                }
                                a.AddR64Imm32(kRax, static_cast<int32_t>(foff));
                            }
                            cur_ty = (*types_.fields(cur_ty))[fi];
                            continue;
                        }
                        if (stride == 0) {
                            continue;
                        }
                        if (IsFnRef(idx_ref) && fn.vals[DecodeIdx(idx_ref)].is_const_int) {
                            const auto& fv = fn.vals[DecodeIdx(idx_ref)];
                            int64_t ci = 0;
                            if (fv.type->bits == 64) {
                                ci = static_cast<int64_t>(fv.imm);
                            } else if (fv.type->bits == 32) {
                                ci = static_cast<int32_t>(fv.imm);
                            } else if (fv.type->bits == 16) {
                                ci = static_cast<int16_t>(fv.imm);
                            } else if (fv.type->bits == 8) {
                                const uint8_t u8 = static_cast<uint8_t>(fv.imm);
                                ci = (u8 & 0x80U) ? (static_cast<int64_t>(u8) - 256)
                                                  : static_cast<int64_t>(u8);
                            } else if (fv.type->bits == 1) {
                                ci = (fv.imm & 1ULL) ? -1LL : 0LL;
                            } else {
                                Unsupported("unsupported GEP index width");
                            }
                            const int64_t byte_off =
                                static_cast<int64_t>(static_cast<uint64_t>(ci) * stride);
                            if (byte_off != 0) {
                                if (byte_off >= std::numeric_limits<int32_t>::min() &&
                                    byte_off <= std::numeric_limits<int32_t>::max()) {
                                    a.AddR64Imm32(kRax, static_cast<int32_t>(byte_off));
                                } else {
                                    a.MovImm64(kRcx, static_cast<uint64_t>(byte_off));
                                    a.AddRr(8, kRax, kRcx);
                                }
                            }
                        } else {
                            load_scalar_gpr(idx_ref, idx_ty, kRcx);
                            if (idx_ty->bits == 32) {
                                a.MovsxR64R32(kRcx, kRcx);
                            } else if (idx_ty->bits == 16) {
                                a.MovsxR64R16(kRcx, kRcx);
                            } else if (idx_ty->bits == 8) {
                                a.MovsxR64R8(kRcx, kRcx);
                            } else if (idx_ty->bits == 1) {
                                a.AndR64Imm32(kRcx, 1);
                                a.NegR64(kRcx);
                            } else if (idx_ty->bits != 64) {
                                Unsupported("unsupported GEP index width");
                            }
                            if (stride != 1) {
                                a.MovImm64(kRdx, stride);
                                a.ImulRr(8, kRcx, kRdx);
                            }
                            a.AddRr(8, kRax, kRcx);
                        }
                    }
                    store_slot_gpr(inst.result, types_.ptr(), kRax);
                    break;
                }
                case InstKind::kICmp: {
                    const auto pred = static_cast<Pred>(inst.op);
                    if (IsI128(inst.type)) {
                        load_i128(inst.a, kRax, kRdx);
                        load_i128(inst.b, kRcx, kR8);
                        if (pred == Pred::Eq || pred == Pred::Ne) {
                            a.XorRr(8, kRax, kRcx);
                            a.XorRr(8, kRdx, kR8);
                            a.OrRr(8, kRax, kRdx);
                            a.Setcc(pred == Pred::Eq ? kCcE : kCcNe, kRax);
                        } else {
                            Cc hi_cc = kCcL;
                            Cc lo_cc = kCcB;
                            switch (pred) {
                            case Pred::Slt:
                                hi_cc = kCcL;
                                lo_cc = kCcB;
                                break;
                            case Pred::Sle:
                                hi_cc = kCcL;
                                lo_cc = kCcBe;
                                break;
                            case Pred::Sgt:
                                hi_cc = kCcG;
                                lo_cc = kCcA;
                                break;
                            case Pred::Sge:
                                hi_cc = kCcG;
                                lo_cc = kCcAe;
                                break;
                            case Pred::Ult:
                                hi_cc = kCcB;
                                lo_cc = kCcB;
                                break;
                            case Pred::Ule:
                                hi_cc = kCcB;
                                lo_cc = kCcBe;
                                break;
                            case Pred::Ugt:
                                hi_cc = kCcA;
                                lo_cc = kCcA;
                                break;
                            case Pred::Uge:
                                hi_cc = kCcA;
                                lo_cc = kCcAe;
                                break;
                            default:
                                break;
                            }
                            const uint32_t hi_eq = a.NewLabel(), done = a.NewLabel();
                            a.CmpRr(8, kRdx, kR8);
                            a.Jcc(kCcE, hi_eq);
                            a.Setcc(hi_cc, kRax);
                            a.Jmp(done);
                            a.Bind(hi_eq);
                            a.CmpRr(8, kRax, kRcx);
                            a.Setcc(lo_cc, kRax);
                            a.Bind(done);
                        }
                        store_slot_gpr(inst.result, types_.i1(), kRax);
                        break;
                    }
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    load_scalar_gpr(inst.b, inst.type, kRcx);
                    if (inst.type->kind == IrTypeNode::Int && inst.type->bits == 1) {
                        a.AndR64Imm32(kRax, 1);
                        a.AndR64Imm32(kRcx, 1);
                        if (pred == Pred::Slt || pred == Pred::Sle || pred == Pred::Sgt ||
                            pred == Pred::Sge) {
                            a.NegR64(kRax);
                            a.NegR64(kRcx);
                        }
                    }
                    a.CmpRr(b, kRax, kRcx);
                    Cc cc = kCcE;
                    switch (pred) {
                    case Pred::Eq:
                        cc = kCcE;
                        break;
                    case Pred::Ne:
                        cc = kCcNe;
                        break;
                    case Pred::Slt:
                        cc = kCcL;
                        break;
                    case Pred::Sle:
                        cc = kCcLe;
                        break;
                    case Pred::Sgt:
                        cc = kCcG;
                        break;
                    case Pred::Sge:
                        cc = kCcGe;
                        break;
                    case Pred::Ult:
                        cc = kCcB;
                        break;
                    case Pred::Ule:
                        cc = kCcBe;
                        break;
                    case Pred::Ugt:
                        cc = kCcA;
                        break;
                    case Pred::Uge:
                        cc = kCcAe;
                        break;
                    }
                    a.Setcc(cc, kRax);
                    store_slot_gpr(inst.result, types_.i1(), kRax);
                    break;
                }
                case InstKind::kFCmp: {
                    const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                    load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                    load_fp_xmm(inst.b, is_f64, kXmm1, kRax);
                    switch (static_cast<FPred>(inst.op)) {
                    case FPred::Oeq:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcNp, kRax);
                        a.Setcc(kCcE, kRcx);
                        a.AndRr(1, kRax, kRcx);
                        break;
                    case FPred::Une:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcP, kRax);
                        a.Setcc(kCcNe, kRcx);
                        a.OrRr(1, kRax, kRcx);
                        break;
                    case FPred::Ogt:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcA, kRax);
                        break;
                    case FPred::Oge:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcAe, kRax);
                        break;
                    case FPred::Olt:
                        a.Ucomi(is_f64, kXmm1, kXmm0);
                        a.Setcc(kCcA, kRax);
                        break;
                    case FPred::Ole:
                        a.Ucomi(is_f64, kXmm1, kXmm0);
                        a.Setcc(kCcAe, kRax);
                        break;
                    case FPred::Uno:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcP, kRax);
                        break;
                    }
                    store_slot_gpr(inst.result, types_.i1(), kRax);
                    break;
                }
                case InstKind::kSelect: {
                    load_scalar_gpr(inst.a, types_.i1(), kRax);
                    const uint32_t take_b = a.NewLabel(), done = a.NewLabel();
                    a.TestR8Imm8(kRax, 1);
                    a.Jcc(kCcE, take_b);
                    store_val_to_mem(inst.b, inst.type, kRbp, -fn.vals[inst.result].rbp_off);
                    a.Jmp(done);
                    a.Bind(take_b);
                    store_val_to_mem(inst.c, inst.type, kRbp, -fn.vals[inst.result].rbp_off);
                    a.Bind(done);
                    break;
                }
                case InstKind::kBinary: {
                    const auto bop = static_cast<BinOp>(inst.op);
                    if (IsFpType(inst.type)) {
                        const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                        load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                        load_fp_xmm(inst.b, is_f64, kXmm1, kRax);
                        uint8_t fp_op = 0x58U;
                        if (bop == BinOp::FSub) {
                            fp_op = 0x5CU;
                        } else if (bop == BinOp::FMul) {
                            fp_op = 0x59U;
                        } else if (bop == BinOp::FDiv) {
                            fp_op = 0x5EU;
                        }
                        a.FpBinop(is_f64, fp_op, kXmm0, kXmm1);
                        store_slot_fp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    if (IsI128(inst.type)) {
                        if (bop == BinOp::SDiv || bop == BinOp::ExactSDiv || bop == BinOp::UDiv ||
                            bop == BinOp::SRem || bop == BinOp::URem) {
                            const char* rt_sym = (bop == BinOp::UDiv)   ? "__udivti3"
                                                 : (bop == BinOp::URem) ? "__umodti3"
                                                 : (bop == BinOp::SRem) ? "__modti3"
                                                                        : "__divti3";
                            if (is_windows_) {
                                // Win64 clang_rt.builtins ABI: (&a in RCX, &b in RDX) -> XMM0!
                                load_i128(inst.a, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_a, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_a + 8, kRdx);
                                load_i128(inst.b, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_b, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_b + 8, kRdx);
                                a.LeaMem(kRcx, kRbp, -i128_tmp_a);
                                a.LeaMem(kRdx, kRbp, -i128_tmp_b);
                                a.CallSym(rt_sym);
                                a.MovGprXmm(true, kRax, kXmm0);
                                a.Pshufd(kXmm0, kXmm0, 0xEEU);
                                a.MovGprXmm(true, kRdx, kXmm0);
                                store_slot_i128(inst.result, kRax, kRdx);
                            } else {
                                // Linux SysV ABI: (RDI:RSI, RDX:RCX) -> RAX:RDX
                                load_i128(inst.a, kRdi, kRsi);
                                load_i128(inst.b, kRdx, kRcx);
                                a.CallSym(rt_sym);
                                store_slot_i128(inst.result, kRax, kRdx);
                            }
                            break;
                        }
                        if (bop == BinOp::Mul) {
                            load_i128(inst.a, kRax, kR8);
                            load_i128(inst.b, kRcx, kR9);
                            a.ImulRr(8, kR8, kRcx); // a_hi * b_lo
                            a.ImulRr(8, kR9, kRax); // b_hi * a_lo
                            a.AddRr(8, kR8, kR9);
                            a.MulR(8, kRcx); // a_lo * b_lo -> RDX:RAX
                            a.AddRr(8, kRdx, kR8);
                            store_slot_i128(inst.result, kRax, kRdx);
                            break;
                        }
                        load_i128(inst.a, kRax, kRdx);
                        load_i128(inst.b, kRcx, kR8);
                        switch (bop) {
                        case BinOp::Add:
                            a.AddRr(8, kRax, kRcx);
                            a.AdcR64R64(kRdx, kR8);
                            break;
                        case BinOp::Sub:
                            a.SubRr(8, kRax, kRcx);
                            a.SbbR64R64(kRdx, kR8);
                            break;
                        case BinOp::And:
                            a.AndRr(8, kRax, kRcx);
                            a.AndRr(8, kRdx, kR8);
                            break;
                        case BinOp::Or:
                            a.OrRr(8, kRax, kRcx);
                            a.OrRr(8, kRdx, kR8);
                            break;
                        case BinOp::Xor:
                            a.XorRr(8, kRax, kRcx);
                            a.XorRr(8, kRdx, kR8);
                            break;
                        case BinOp::Shl: {
                            const uint32_t ge64 = a.NewLabel(), done = a.NewLabel();
                            a.TestR8Imm8(kRcx, 64);
                            a.Jcc(kCcNe, ge64);
                            a.ShldR64R64Cl(kRdx, kRax);
                            a.ShiftCl(8, 4 /* SHL */, kRax);
                            a.Jmp(done);
                            a.Bind(ge64);
                            a.MovR64R64(kRdx, kRax);
                            a.ShiftCl(8, 4 /* SHL */, kRdx);
                            a.XorR32R32(kRax, kRax);
                            a.Bind(done);
                            break;
                        }
                        case BinOp::LShr: {
                            const uint32_t ge64 = a.NewLabel(), done = a.NewLabel();
                            a.TestR8Imm8(kRcx, 64);
                            a.Jcc(kCcNe, ge64);
                            a.ShrdR64R64Cl(kRax, kRdx);
                            a.ShiftCl(8, 5 /* SHR */, kRdx);
                            a.Jmp(done);
                            a.Bind(ge64);
                            a.MovR64R64(kRax, kRdx);
                            a.ShiftCl(8, 5 /* SHR */, kRax);
                            a.XorR32R32(kRdx, kRdx);
                            a.Bind(done);
                            break;
                        }
                        case BinOp::AShr: {
                            const uint32_t ge64 = a.NewLabel(), done = a.NewLabel();
                            a.TestR8Imm8(kRcx, 64);
                            a.Jcc(kCcNe, ge64);
                            a.ShrdR64R64Cl(kRax, kRdx);
                            a.ShiftCl(8, 7 /* SAR */, kRdx);
                            a.Jmp(done);
                            a.Bind(ge64);
                            a.MovR64R64(kRax, kRdx);
                            a.ShiftCl(8, 7 /* SAR */, kRax);
                            a.ShiftImm8(8, 7 /* SAR */, kRdx, 63);
                            a.Bind(done);
                            break;
                        }
                        default:
                            Unsupported("unsupported i128 binary op");
                        }
                        store_slot_i128(inst.result, kRax, kRdx);
                        break;
                    }
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    load_scalar_gpr(inst.b, inst.type, kRcx);
                    switch (bop) {
                    case BinOp::Add:
                        a.AddRr(b, kRax, kRcx);
                        break;
                    case BinOp::Sub:
                        a.SubRr(b, kRax, kRcx);
                        break;
                    case BinOp::Mul:
                        a.ImulRr(b, kRax, kRcx);
                        break;
                    case BinOp::SDiv:
                    case BinOp::ExactSDiv:
                        a.Divmod(b, true, false, kRcx);
                        break;
                    case BinOp::UDiv:
                        a.Divmod(b, false, false, kRcx);
                        break;
                    case BinOp::SRem:
                        a.Divmod(b, true, true, kRcx);
                        break;
                    case BinOp::URem:
                        a.Divmod(b, false, true, kRcx);
                        break;
                    case BinOp::Shl:
                        a.ShiftCl(b, 4, kRax);
                        break;
                    case BinOp::LShr:
                        a.ShiftCl(b, 5, kRax);
                        break;
                    case BinOp::AShr:
                        a.ShiftCl(b, 7, kRax);
                        break;
                    case BinOp::And:
                        a.AndRr(b, kRax, kRcx);
                        break;
                    case BinOp::Or:
                        a.OrRr(b, kRax, kRcx);
                        break;
                    case BinOp::Xor:
                        a.XorRr(b, kRax, kRcx);
                        break;
                    default:
                        Unsupported("unsupported binary op");
                    }
                    if (inst.type->kind == IrTypeNode::Int && inst.type->bits == 1) {
                        a.AndR64Imm32(kRax, 1);
                    }
                    store_slot_gpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kFNeg: {
                    const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                    const unsigned b = is_f64 ? 8U : 4U;
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    a.MovImm64(kRcx, is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
                    a.XorRr(b, kRax, kRcx);
                    store_slot_gpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kCast: {
                    const auto cop = static_cast<CastOp>(inst.op);
                    const IrType from = inst.type2;
                    const IrType to = inst.type;
                    switch (cop) {
                    case CastOp::Zext:
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                        } else if (from->bits == 8) {
                            a.MovzxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            a.MovzxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            a.MovR32R32(kRax, kRax);
                        }
                        if (IsI128(to)) {
                            a.XorR32R32(kRdx, kRdx);
                            store_slot_i128(inst.result, kRax, kRdx);
                        } else {
                            store_slot_gpr(inst.result, to, kRax);
                        }
                        break;
                    case CastOp::Sext:
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                            a.NegR64(kRax);
                        } else if (from->bits == 8) {
                            a.MovsxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            a.MovsxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            a.MovsxR64R32(kRax, kRax);
                        }
                        if (IsI128(to)) {
                            a.MovR64R64(kRdx, kRax);
                            a.ShiftImm8(8, 7 /* SAR */, kRdx, 63);
                            store_slot_i128(inst.result, kRax, kRdx);
                        } else {
                            store_slot_gpr(inst.result, to, kRax);
                        }
                        break;
                    case CastOp::Trunc:
                        if (IsI128(from)) {
                            load_i128(inst.a, kRax, kRdx);
                        } else {
                            load_scalar_gpr(inst.a, from, kRax);
                        }
                        if (to->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                        }
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    case CastOp::PtrToInt:
                    case CastOp::PtrToAddr:
                    case CastOp::IntToPtr:
                        load_scalar_gpr(inst.a, from, kRax);
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    case CastOp::Bitcast: {
                        const uint64_t sz_from = types_.alloc_size(from);
                        const uint64_t sz_to = types_.alloc_size(to);
                        if (sz_from != sz_to) {
                            Unsupported("bitcast size mismatch");
                        }
                        store_val_to_mem(inst.a, from, kRbp, -fn.vals[inst.result].rbp_off);
                        break;
                    }
                    case CastOp::FPExt:
                        load_fp_xmm(inst.a, false, kXmm0, kRax);
                        a.Cvtss2sd(kXmm0, kXmm0);
                        store_slot_fp(inst.result, true, kXmm0);
                        break;
                    case CastOp::FPTrunc:
                        load_fp_xmm(inst.a, true, kXmm0, kRax);
                        a.Cvtsd2ss(kXmm0, kXmm0);
                        store_slot_fp(inst.result, false, kXmm0);
                        break;
                    case CastOp::SIToFP: {
                        const bool is_f64 = to->kind == IrTypeNode::Double;
                        if (IsI128(from)) {
                            const char* rt_sym = is_f64 ? "__floattidf" : "__floattisf";
                            if (is_windows_) {
                                load_i128(inst.a, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_a, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_a + 8, kRdx);
                                a.LeaMem(kRcx, kRbp, -i128_tmp_a);
                                a.CallSym(rt_sym);
                            } else {
                                load_i128(inst.a, kRdi, kRsi);
                                a.CallSym(rt_sym);
                            }
                            store_slot_fp(inst.result, is_f64, kXmm0);
                            break;
                        }
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                            a.NegR64(kRax);
                        } else if (from->bits == 8) {
                            a.MovsxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            a.MovsxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            a.MovsxR64R32(kRax, kRax);
                        }
                        a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                        store_slot_fp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    case CastOp::UIToFP: {
                        const bool is_f64 = to->kind == IrTypeNode::Double;
                        if (IsI128(from)) {
                            const char* rt_sym = is_f64 ? "__floatuntidf" : "__floatuntisf";
                            if (is_windows_) {
                                load_i128(inst.a, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_a, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_a + 8, kRdx);
                                a.LeaMem(kRcx, kRbp, -i128_tmp_a);
                                a.CallSym(rt_sym);
                            } else {
                                load_i128(inst.a, kRdi, kRsi);
                                a.CallSym(rt_sym);
                            }
                            store_slot_fp(inst.result, is_f64, kXmm0);
                            break;
                        }
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits < 64) {
                            if (from->bits == 1) {
                                a.AndR64Imm32(kRax, 1);
                            } else if (from->bits == 8) {
                                a.MovzxR64R8(kRax, kRax);
                            } else if (from->bits == 16) {
                                a.MovzxR64R16(kRax, kRax);
                            } else if (from->bits == 32) {
                                a.MovR32R32(kRax, kRax);
                            }
                            a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                        } else {
                            const uint32_t big = a.NewLabel(), done = a.NewLabel();
                            a.TestRr(8, kRax, kRax);
                            a.Jcc(kCcS, big);
                            a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                            a.Jmp(done);
                            a.Bind(big);
                            // (x >> 1) | (x & 1), convert, double
                            a.MovR64R64(kRcx, kRax);
                            a.ShiftImm8(8, 5 /* SHR */, kRax, 1);
                            a.AndR64Imm32(kRcx, 1);
                            a.OrRr(8, kRax, kRcx);
                            a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                            a.FpBinop(is_f64, 0x58U /* ADD */, kXmm0, kXmm0);
                            a.Bind(done);
                        }
                        store_slot_fp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    case CastOp::FPToSI: {
                        const bool is_f64 = from->kind == IrTypeNode::Double;
                        load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                        if (IsI128(to)) {
                            const char* rt_sym = is_f64 ? "__fixdfti" : "__fixsfti";
                            a.CallSym(rt_sym);
                            if (is_windows_) {
                                a.MovGprXmm(true, kRax, kXmm0);
                                a.Pshufd(kXmm0, kXmm0, 0xEEU);
                                a.MovGprXmm(true, kRdx, kXmm0);
                            }
                            store_slot_i128(inst.result, kRax, kRdx);
                            break;
                        }
                        a.CvttFp2si(is_f64, true, kRax, kXmm0);
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    }
                    case CastOp::FPToUI: {
                        const bool is_f64 = from->kind == IrTypeNode::Double;
                        load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                        if (IsI128(to)) {
                            const char* rt_sym = is_f64 ? "__fixunsdfti" : "__fixunssfti";
                            a.CallSym(rt_sym);
                            if (is_windows_) {
                                a.MovGprXmm(true, kRax, kXmm0);
                                a.Pshufd(kXmm0, kXmm0, 0xEEU);
                                a.MovGprXmm(true, kRdx, kXmm0);
                            }
                            store_slot_i128(inst.result, kRax, kRdx);
                            break;
                        }
                        if (to->bits < 64) {
                            a.CvttFp2si(is_f64, true, kRax, kXmm0);
                        } else {
                            // Compare against 2^63: 0x43E0000000000000 (f64) or 0x5F000000 (f32)
                            a.MovImm64(kRcx, is_f64 ? 0x43E0000000000000ULL : 0x5F000000ULL);
                            a.MovXmmGpr(is_f64, kXmm1, kRcx);
                            const uint32_t big = a.NewLabel(), done = a.NewLabel();
                            a.Ucomi(is_f64, kXmm0, kXmm1);
                            a.Jcc(kCcAe, big);
                            a.CvttFp2si(is_f64, true, kRax, kXmm0);
                            a.Jmp(done);
                            a.Bind(big);
                            a.FpBinop(is_f64, 0x5CU /* SUB */, kXmm0, kXmm1);
                            a.CvttFp2si(is_f64, true, kRax, kXmm0);
                            a.MovImm64(kRcx, 0x8000000000000000ULL);
                            a.XorRr(8, kRax, kRcx);
                            a.Bind(done);
                        }
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    }
                    }
                    break;
                }
                case InstKind::kExtract: {
                    const uint64_t foff = PhysicalFieldOffset(types_, inst.type2, inst.op);
                    const uint64_t fsz = types_.alloc_size(inst.type);
                    if (fsz == 0) {
                        break;
                    }
                    const auto& agg_v = fn.vals[DecodeIdx(inst.a)];
                    if (agg_v.kind == ValKind::kPoison) {
                        a.LeaMem(kR10, kRbp, -fn.vals[inst.result].rbp_off);
                        emit_zero_bytes(kR10, fsz);
                    } else {
                        a.LeaMem(kR10, kRbp, -fn.vals[inst.result].rbp_off);
                        a.LeaMem(kR11, kRbp, -agg_v.rbp_off + static_cast<int32_t>(foff));
                        emit_copy_bytes(kR10, kR11, fsz);
                    }
                    break;
                }
                case InstKind::kInsert: {
                    const uint64_t agg_sz = types_.alloc_size(inst.type);
                    const int32_t dst_off = fn.vals[inst.result].rbp_off;
                    const auto& agg_v = fn.vals[DecodeIdx(inst.a)];
                    if (agg_v.kind == ValKind::kPoison) {
                        a.LeaMem(kR10, kRbp, -dst_off);
                        emit_zero_bytes(kR10, agg_sz);
                    } else if (agg_sz > 0) {
                        a.LeaMem(kR10, kRbp, -dst_off);
                        a.LeaMem(kR11, kRbp, -agg_v.rbp_off);
                        emit_copy_bytes(kR10, kR11, agg_sz);
                    }
                    const uint64_t foff = PhysicalFieldOffset(types_, inst.type, inst.op);
                    store_val_to_mem(inst.c, inst.type2, kRbp,
                                     -dst_off + static_cast<int32_t>(foff));
                    break;
                }
                case InstKind::kCall: {
                    const std::string sym = lowering::symbol_of(inst.callee);
                    if (sym.starts_with("llvm.")) {
                        emit_intrinsic(inst);
                    } else {
                        emit_call(inst, false);
                    }
                    break;
                }
                case InstKind::kCallIndirect: {
                    emit_call(inst, true);
                    break;
                }
                case InstKind::kBr: {
                    emit_phi_copies(bi, inst.target1);
                    if (inst.target1 != bi + 1) {
                        a.Jmp(blk_labels[inst.target1]);
                    }
                    break;
                }
                case InstKind::kCondBr: {
                    load_scalar_gpr(inst.a, types_.i1(), kRax);
                    a.TestR8Imm8(kRax, 1);
                    const bool yes_phi = has_phi_copies(bi, inst.target1);
                    const bool no_phi = has_phi_copies(bi, inst.target2);
                    if (!yes_phi && !no_phi) {
                        a.Jcc(kCcNe, blk_labels[inst.target1]);
                        if (inst.target2 != bi + 1) {
                            a.Jmp(blk_labels[inst.target2]);
                        }
                    } else {
                        const uint32_t no_tramp = a.NewLabel();
                        a.Jcc(kCcE, no_tramp);
                        emit_phi_copies(bi, inst.target1);
                        a.Jmp(blk_labels[inst.target1]);
                        a.Bind(no_tramp);
                        emit_phi_copies(bi, inst.target2);
                        if (inst.target2 != bi + 1) {
                            a.Jmp(blk_labels[inst.target2]);
                        }
                    }
                    break;
                }
                case InstKind::kSwitch: {
                    if (IsI128(inst.type)) {
                        load_i128(inst.a, kR8, kR9);
                        for (const auto& [case_ref, target_blk] : inst.switch_cases) {
                            load_i128(case_ref, kRax, kRdx);
                            a.XorRr(8, kRax, kR8);
                            a.XorRr(8, kRdx, kR9);
                            a.OrRr(8, kRax, kRdx);
                            if (!has_phi_copies(bi, target_blk)) {
                                a.Jcc(kCcE, blk_labels[target_blk]);
                            } else {
                                const uint32_t next_cmp = a.NewLabel();
                                a.Jcc(kCcNe, next_cmp);
                                emit_phi_copies(bi, target_blk);
                                a.Jmp(blk_labels[target_blk]);
                                a.Bind(next_cmp);
                            }
                        }
                        emit_phi_copies(bi, inst.target1);
                        a.Jmp(blk_labels[inst.target1]);
                        break;
                    }
                    const unsigned b = val_bytes(inst.type);
                    const bool is_i1 = inst.type->kind == IrTypeNode::Int && inst.type->bits == 1;
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    if (is_i1) {
                        a.AndR64Imm32(kRax, 1);
                    }
                    for (const auto& [case_ref, target_blk] : inst.switch_cases) {
                        load_scalar_gpr(case_ref, inst.type, kRcx);
                        if (is_i1) {
                            a.AndR64Imm32(kRcx, 1);
                        }
                        a.CmpRr(b, kRax, kRcx);
                        if (!has_phi_copies(bi, target_blk)) {
                            a.Jcc(kCcE, blk_labels[target_blk]);
                        } else {
                            const uint32_t next_cmp = a.NewLabel();
                            a.Jcc(kCcNe, next_cmp);
                            emit_phi_copies(bi, target_blk);
                            a.Jmp(blk_labels[target_blk]);
                            a.Bind(next_cmp);
                        }
                    }
                    emit_phi_copies(bi, inst.target1);
                    a.Jmp(blk_labels[inst.target1]);
                    break;
                }
                case InstKind::kRet: {
                    if (!ret_plan.is_void) {
                        static constexpr Reg kRetInt[3] = {kRax, kRdx, kRcx};
                        static constexpr Xmm kRetFp[2] = {kXmm0, kXmm1};
                        if (!ret_plan.is_struct && IsI128(fn.callee.result)) {
                            load_i128(inst.a, kRax, kRdx);
                        } else if (!ret_plan.is_struct) {
                            const auto& leaf = ret_plan.leaves[0];
                            if (leaf.is_fp) {
                                load_fp_xmm(inst.a, leaf.type->kind == IrTypeNode::Double, kXmm0,
                                            kRax);
                            } else {
                                load_scalar_gpr(inst.a, leaf.type, kRax);
                                bool zext =
                                    (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1);
                                bool sext = false;
                                for (const auto k : fn.callee.result_attributes.kinds) {
                                    if (k == Attribute::ZeroExt) {
                                        zext = true;
                                    }
                                    if (k == Attribute::SignExt) {
                                        sext = true;
                                    }
                                }
                                if (zext) {
                                    if (leaf.type->bits == 1) {
                                        a.AndR64Imm32(kRax, 1);
                                    } else if (leaf.type->bits == 8) {
                                        a.MovzxR64R8(kRax, kRax);
                                    } else if (leaf.type->bits == 16) {
                                        a.MovzxR64R16(kRax, kRax);
                                    }
                                } else if (sext) {
                                    if (leaf.type->bits == 8) {
                                        a.MovsxR64R8(kRax, kRax);
                                    } else if (leaf.type->bits == 16) {
                                        a.MovsxR64R16(kRax, kRax);
                                    }
                                }
                            }
                        } else {
                            const auto& fv = fn.vals[DecodeIdx(inst.a)];
                            for (const auto& leaf : ret_plan.leaves) {
                                const int32_t d = -fv.rbp_off + static_cast<int32_t>(leaf.offset);
                                if (leaf.is_fp) {
                                    if (leaf.reg_idx < 2) {
                                        if (fv.kind == ValKind::kPoison) {
                                            a.XorR32R32(kR10, kR10);
                                            a.MovXmmGpr(leaf.type->kind == IrTypeNode::Double,
                                                          kRetFp[leaf.reg_idx], kR10);
                                        } else {
                                            a.MovfpLoad(leaf.type->kind == IrTypeNode::Double,
                                                         kRetFp[leaf.reg_idx], kRbp, d);
                                        }
                                    }
                                } else {
                                    const Reg dst = kRetInt[leaf.reg_idx];
                                    if (fv.kind == ValKind::kPoison) {
                                        a.XorR32R32(dst, dst);
                                    } else {
                                        a.LoadMem(val_bytes(leaf.type), dst, kRbp, d);
                                        if (leaf.type->kind == IrTypeNode::Int &&
                                            leaf.type->bits == 1) {
                                            a.AndR64Imm32(dst, 1);
                                        }
                                    }
                                }
                            }
                            // Push x87 return leaves in reverse order (reg_idx 3 -> ST(1),
                            // then reg_idx 2 -> ST(0)) to match LLVM RetCC_X86_64_C.
                            for (auto it = ret_plan.leaves.rbegin(); it != ret_plan.leaves.rend();
                                 ++it) {
                                if (it->is_fp && it->reg_idx >= 2) {
                                    if (fv.kind == ValKind::kPoison) {
                                        a.X87Fldz();
                                    } else {
                                        const int32_t d =
                                            -fv.rbp_off + static_cast<int32_t>(it->offset);
                                        a.X87Fld(it->type->kind == IrTypeNode::Double, kRbp, d);
                                    }
                                }
                            }
                        }
                    }
                    a.Jmp(epilogue_label);
                    break;
                }
                case InstKind::kRetVoid: {
                    if (fn.callee.sret) {
                        // Return sret pointer in RAX (matches Win64 & SysV sret ABI).
                        a.LoadMem(8, kRax, kRbp, -fn.vals[fn.param_vals[0]].rbp_off);
                    }
                    a.Jmp(epilogue_label);
                    break;
                }
                case InstKind::kUnreachable: {
                    a.Ud2();
                    break;
                }
                }
                const uint32_t inst_end_off = static_cast<uint32_t>(a.Code().size());
                if (debug_lines_ && fn.has_debug && !fn.is_artificial && inst.dbg_line > 0 &&
                    inst_end_off > inst_start_off) {
                    if (fn_lines.empty() || fn_lines.back().line != inst.dbg_line ||
                        fn_lines.back().col != inst.dbg_col) {
                        if (!fn_lines.empty() && fn_lines.back().offset == inst_start_off) {
                            fn_lines.back().line = inst.dbg_line;
                            fn_lines.back().col = inst.dbg_col;
                        } else {
                            fn_lines.push_back(
                                DbgLineEntry{inst_start_off, inst.dbg_line, inst.dbg_col});
                        }
                    }
                }
            }
        }

        // 4. Emit epilogue
        a.Bind(epilogue_label);
        a.MovR64R64(kRsp, kRbp);
        if (is_windows_) {
            a.Pop(kRsi);
            a.Pop(kRdi);
        }
        a.Pop(kRbp);
        a.Ret();

        a.FinalizeLabels();

        // 5. Place each function into its own `.text$<name>` section (COMDAT with SELECT_ANY for
        //    LinkOnceOdr or SELECT_NODUPLICATES otherwise on Windows COFF; SHT_GROUP COMDAT for
        //    LinkOnceOdr or standalone `.text.<name>` for `--gc-sections` on ELF64).
        const bool is_linkonce = fn.linkage == ObjLinkage::kLinkOnceOdr;
        const bool placed_comdat = is_windows_ || is_linkonce;
        const uint8_t coff_sel = is_linkonce ? 2U : 1U;
        const uint32_t placed_sec = obj_.AddSection(
            ".text$" + fn.name, ObjSectionKind::kText, 16, placed_comdat,
            placed_comdat ? fn.name : std::string{}, 0, is_windows_ ? coff_sel : 0U);
        const auto placed_size = static_cast<uint32_t>(a.Code().size());
        obj_.sections[placed_sec].data = std::move(a.Code());
        obj_.sections[placed_sec].relocs = std::move(a.Relocs());
        obj_.AddSymbol(fn.name, placed_sec, 0, placed_size, fn.linkage, true);
        if (is_windows_) {
            AddWin64Pdata(fn.name, placed_size, placed_sec, true);
        }
        if (debug_lines_ && fn.has_debug && placed_size > 0) {
            dbg_funcs_.push_back(DbgFuncRecord{fn.name, fn.dbg_name, fn.linkage, placed_sec,
                                               placed_size, fn.dbg_file_idx, placed_comdat,
                                               fn.is_artificial, std::move(fn_lines)});
        }
    }
};

} // namespace

bool FastX64Eligible(const TargetDescription& target, int opt_level,
                       const LoweringOptions& options, const Cgu& cgu, bool emit_llvm,
                       bool thin_lto, bool check_sinks) {
    if (opt_level != 0 || emit_llvm || thin_lto || check_sinks) {
        return false;
    }
    if (std::string_view(target.arch) != "x86_64") {
        return false;
    }
    const std::string_view os(target.os);
    if (os != "windows" && os != "linux") {
        return false;
    }
    if (options.debug == LoweringOptions::Debug::Full || options.address_sanitizer ||
        options.thread_sanitizer || !options.fuzz_target.empty() || options.dll_export ||
        options.type_fault || options.width_fault || options.verify_fault || options.fatal_fault ||
        !options.abi_symbol.empty() || lowering::error_traces_enabled()) {
        return false;
    }
    if (cgu.whole_program) {
        return false;
    }
    return true;
}

FastX64Result EmitCguFastX64(const Program& program, const Partition& partition, size_t cgu,
                                const LoweringOptions& options) {
    FastX64Result out;
    const bool is_windows = std::string_view(program.target->os) == "windows";
    const bool debug_lines = options.debug == LoweringOptions::Debug::Lines;
    try {
        IrTypes types;
        FastX64Sink sink(types, is_windows, debug_lines);
        const auto t0 = std::chrono::steady_clock::now();
        out.counts = lowering::lower(program, partition, cgu, options, types, sink);
        const auto t1 = std::chrono::steady_clock::now();
        out.object = sink.EmitObjectBytes();
        const auto t2 = std::chrono::steady_clock::now();
        out.lowering_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        out.emit_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        out.supported = true;
    } catch (const FastX64Unsupported& e) {
        out.supported = false;
        out.fallback_reason = e.reason;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        out.supported = false;
        out.fallback_reason = e.what();
    }
    return out;
}

FastObjTestResult FastX64SelftestObjects() {
    auto build = [](bool is_windows) {
        ObjBuilder obj;
        const uint32_t text = obj.AddSection(".text", ObjSectionKind::kText, 16);
        const uint32_t rdata = obj.AddSection(".rdata", ObjSectionKind::kRData, 8);
        const uint32_t rdata_vtab = obj.AddSection(".rdata$vtab", ObjSectionKind::kRData, 8);
        const uint32_t data = obj.AddSection(".data", ObjSectionKind::kData, 8);
        const uint32_t bss = obj.AddSection(".bss", ObjSectionKind::kBss, 8);

        // Minimal function referencing local `.rdata`, foreign data via GOT (ELF64),
        // calling `ext_helper`, and returning 42.
        X64Asm a;
        a.Push(kRbp);
        a.MovR64R64(kRbp, kRsp);
        a.SubR64Imm32(kRsp, 32);
        a.LeaRipSym(kRax, "msg_ro");
        if (!is_windows) {
            a.MovGotSym(kRcx, "ext_global");
        }
        a.CallSym("ext_helper");
        a.MovImm64(kRax, 42);
        a.MovR64R64(kRsp, kRbp);
        a.Pop(kRbp);
        a.Ret();

        obj.sections[text].data = a.Code();
        obj.sections[text].relocs = a.Relocs();
        obj.AddSymbol("fast_test_fn", text, 0, static_cast<uint32_t>(a.Code().size()),
                       ObjLinkage::kExternal, true);

        const std::string msg = "hello";
        obj.sections[rdata].data.assign(msg.begin(), msg.end());
        obj.sections[rdata].data.push_back(0);
        obj.AddSymbol("msg_ro", rdata, 0, static_cast<uint32_t>(msg.size() + 1), ObjLinkage::kLocal,
                       false);

        // Relocated RData section: must map to `.data.rel.ro.vtab` with SHF_WRITE on ELF64.
        AppendLe64(obj.sections[rdata_vtab].data, 0);
        obj.sections[rdata_vtab].relocs.push_back(
            ObjReloc{0, "fast_test_fn", 0, ObjRelocKind::kAddr64});
        obj.AddSymbol("vtab_ro", rdata_vtab, 0, 8, ObjLinkage::kLocal, false);

        AppendLe64(obj.sections[data].data, 0);
        obj.sections[data].relocs.push_back(ObjReloc{0, "fast_test_fn", 0, ObjRelocKind::kAddr64});
        obj.AddSymbol("fn_ptr_global", data, 0, 8, ObjLinkage::kHidden, false);

        obj.sections[bss].bss_size = 16;
        obj.AddSymbol("zero_buf", bss, 0, 16, ObjLinkage::kHidden, false);

        // COMDAT function (with a call reloc so `.rela.text.comdat_fn` joins `SHT_GROUP` with
        // SHF_GROUP)
        const uint32_t comdat_sec =
            obj.AddSection(".text$comdat_fn", ObjSectionKind::kText, 16, true, "comdat_fn");
        X64Asm ca;
        ca.Push(kRbp);
        ca.MovR64R64(kRbp, kRsp);
        ca.SubR64Imm32(kRsp, 32);
        ca.CallSym("ext_helper");
        ca.MovR64R64(kRsp, kRbp);
        ca.Pop(kRbp);
        ca.Ret();
        obj.sections[comdat_sec].data = ca.Code();
        obj.sections[comdat_sec].relocs = ca.Relocs();
        obj.AddSymbol("comdat_fn", comdat_sec, 0, static_cast<uint32_t>(ca.Code().size()),
                       ObjLinkage::kLinkOnceOdr, true);

        return is_windows ? obj.EmitCoff() : obj.EmitElf64();
    };

    // Exercise ELF64 PIC visibility policy through FastX64Sink: default-visibility defined
    // symbol (`ext_def_g`) MUST use `R_X86_64_REX_GOTPCRELX` (42), while local defined symbol
    // (`loc_def_g`) MUST use `R_X86_64_PC32` (2).
    auto build_pic_vis_elf = []() {
        IrTypes types;
        FastX64Sink sink(types, false);
        Init init_z;
        init_z.kind = Init::Kind::Integer;
        init_z.text = "7";
        const Ref ext_g = sink.global("@ext_def_g", "global", types.i64(), init_z);
        const Ref loc_g = sink.global("@loc_def_g", "internal global", types.i64(), init_z);
        Callee c;
        c.name = "pic_vis_fn";
        c.result = types.i64();
        sink.define("external", c, {}, {});
        sink.open("pic_vis_fn", types.i64());
        const Ref a = sink.load(types.i64(), ext_g);
        const Ref b = sink.load(types.i64(), loc_g);
        const Ref sum = sink.binary(BinOp::Add, types.i64(), a, b);
        sink.ret(types.i64(), sum);
        sink.close();
        return sink.EmitObjectBytes();
    };

    // Exercise parallel-safe PHI edge copies through FastX64Sink (both a write-before-read chain
    // `%p1 <- %a; %p2 <- %p1` and a 2-PHI swap cycle `%p1 <- %p2; %p2 <- %p1`).
    auto build_phi_swap = [](bool is_windows, bool& saw_staging_growth) {
        auto emit_case = [&](bool with_cycle) {
            IrTypes types;
            FastX64Sink sink(types, is_windows);
            Callee c;
            c.name = "phi_swap_test";
            c.result = types.i64();
            c.params = {types.i64(), types.i64(), types.i1()};
            sink.define("external", c, {{{}, "%a"}, {{}, "%b"}, {{}, "%cond"}}, {});
            sink.open("phi_swap_test", types.i64());
            const Ref a_ref = sink.parameter("%a");
            const Ref b_ref = sink.parameter("%b");
            const Ref cond_ref = sink.parameter("%cond");
            sink.br("loop");
            sink.begin("loop");
            // Create two PHI slots; in `with_cycle`, the backedge swaps p1 <-> p2 in parallel.
            const Ref p1 = sink.phi(types.i64(), {{a_ref, "entry"}});
            const Ref p2 = sink.phi(types.i64(), {{b_ref, "entry"}, {p1, "loop"}});
            if (with_cycle) {
                // Inject the reciprocal backedge `%p1 <- %p2` on edge `loop -> loop` to form
                // an exact 2-PHI swap cycle `[%p2 <- %p1, %p1 <- %p2]` and a chain `[%p1 <- %p2,
                // %p2 <- %p1]`.
                sink.InjectPhiEdgeForTest("loop", "loop", p1, p2, types.i64());
            }
            sink.cond_br(cond_ref, "loop", "done");
            sink.begin("done");
            const Ref diff = sink.binary(BinOp::Sub, types.i64(), p1, p2);
            sink.ret(types.i64(), diff);
            sink.close();
            return sink.EmitObjectBytes();
        };
        const std::string plain = emit_case(false);
        const std::string cycled = emit_case(true);
        // The swap cycle adds both the reciprocal copy and the temp staging copy, so it must
        // strictly increase the emitted `.text` size relative to the single-copy edge.
        saw_staging_growth = cycled.size() > plain.size();
        return cycled;
    };

    auto build_debug_lines = [](bool is_windows) {
        IrTypes types;
        FastX64Sink sink(types, is_windows, true);
        sink.debug_file("pkg", "demo.agni");
        Callee c;
        c.name = "crux_fn_demo$calc";
        c.result = types.i64();
        c.params = {types.i64()};
        sink.define("external", c, {{{}, "%x"}}, {});
        sink.open("crux_fn_demo$calc", types.i64());
        sink.debug_function("calc", c.name, 10, {});
        sink.location(11, 5);
        const Ref x = sink.parameter("%x");
        const Ref one = sink.integer(types.i64(), "1");
        const Ref sum = sink.binary(BinOp::Add, types.i64(), x, one);
        sink.location(12, 5);
        sink.ret(types.i64(), sum);
        sink.close();
        return sink.EmitObjectBytes();
    };

    auto build_large_sections = [](bool is_windows) {
        ObjBuilder obj;
        // 33000 functions * 2 sections (.text$fn + associative .pdata on Win, or 65400 .text$fn on
        // ELF) crosses both COFF 65279 (BigObj) and ELF64 0xFF00 (e_shnum=0 / SHN_XINDEX) limits.
        const uint32_t count = is_windows ? 33000U : 65400U;
        for (uint32_t i = 0; i < count; ++i) {
            const std::string sym = "f" + std::to_string(i);
            const uint32_t tsec =
                obj.AddSection(".text$" + sym, ObjSectionKind::kText, 16, is_windows,
                                is_windows ? sym : std::string{}, 0, is_windows ? 1U : 0U);
            obj.sections[tsec].data.push_back(0xC3U); // ret
            obj.AddSymbol(sym, tsec, 0, 1, ObjLinkage::kExternal, true);
            if (is_windows) {
                const uint32_t psec =
                    obj.AddSection(".pdata", ObjSectionKind::kRData, 4, false, {}, tsec + 1U);
                obj.sections[psec].data.resize(12U, 0U);
            }
        }
        return is_windows ? obj.EmitCoff() : obj.EmitElf64();
    };

    bool staged_win = false, staged_elf = false;
    std::string phi_coff = build_phi_swap(true, staged_win);
    std::string phi_elf = build_phi_swap(false, staged_elf);
    return FastObjTestResult{build(true),
                             build(false),
                             staged_win && staged_elf,
                             std::move(phi_coff),
                             std::move(phi_elf),
                             build_pic_vis_elf(),
                             build_debug_lines(true),
                             build_debug_lines(false),
                             build_large_sections(true),
                             build_large_sections(false)};
}

} // namespace crux

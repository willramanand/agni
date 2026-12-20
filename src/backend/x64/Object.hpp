#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::X64
{

enum class ObjLinkage : uint8_t
{
    Local,
    Hidden,
    External,
    LinkOnceOdr
};
enum class ObjSectionKind : uint8_t
{
    Text,
    RData,
    Data,
    Bss,
    Debug
};
enum class ObjRelocKind : uint8_t
{
    Rel32Call,
    Rel32Data,
    Addr64,
    Addr32Nb,
    GotPcRel,
    CoffSection,
    CoffSecRel,
    Elf32,
};

struct ObjReloc
{
    uint32_t m_Offset = 0;
    std::string m_Symbol;
    int64_t m_Addend = 0;
    ObjRelocKind m_Kind = ObjRelocKind::Rel32Call;
    int32_t m_SectionTarget = -1; // >= 0: target section symbol directly (ELF DWARF)
};

struct ObjSymbolDef
{
    std::string m_Name;
    uint32_t m_Section = 0;
    uint32_t m_Offset = 0;
    uint32_t m_Size = 0;
    ObjLinkage m_Linkage = ObjLinkage::Local;
    bool m_IsFunction = false;
};

struct ObjSection
{
    std::string m_Name;
    ObjSectionKind m_Kind = ObjSectionKind::Text;
    uint32_t m_Align = 16;
    bool m_IsComdat = false;
    std::string m_ComdatSymbol;
    uint32_t m_AssociativeSection = 0; // 1-based COFF section index for IMAGE_COMDAT_SELECT_ASSOCIATIVE
    uint8_t m_CoffComdatSelect = 0;    // 0 = default (ANY if is_comdat), 1 = NODUPLICATES, 2 = ANY
    std::vector<uint8_t> m_Data;
    uint32_t m_BssSize = 0;
    std::vector<ObjReloc> m_Relocs;
};

// The sink appends sections and symbols in emission order. Both writers
// preserve that order and resolve symbolic relocations only at serialization.
struct ObjBuilder
{
    std::vector<ObjSection> m_Sections;
    std::vector<ObjSymbolDef> m_Symbols;
    std::unordered_map<std::string, size_t> m_DefinedByName;

    auto AddSection(std::string name, ObjSectionKind kind, uint32_t align, bool isComdat = false,
                    std::string comdatSym = {}, uint32_t assocSec1based = 0, uint8_t coffComdatSel = 0) -> uint32_t
    {
        const auto k_Idx = static_cast<uint32_t>(m_Sections.size());
        m_Sections.push_back(ObjSection{
            std::move(name), kind, align, isComdat, std::move(comdatSym), assocSec1based, coffComdatSel, {}, 0, {}});
        return k_Idx;
    }

    [[nodiscard]]
    auto AddSymbol(std::string name, uint32_t section, uint32_t offset, uint32_t size, ObjLinkage linkage,
                   bool isFunction) -> std::expected<void, std::string>
    {
        if (m_DefinedByName.contains(name))
        {
            return std::unexpected("duplicate symbol definition: " + name);
        }
        m_DefinedByName.emplace(name, m_Symbols.size());
        m_Symbols.push_back(ObjSymbolDef{std::move(name), section, offset, size, linkage, isFunction});
        return {};
    }

    [[nodiscard]]
    auto EmitCoff(bool forceBigobj = false) const -> std::expected<std::string, std::string>;
    [[nodiscard]]
    auto EmitElf64() const -> std::expected<std::string, std::string>;
};

} // namespace Agni::X64

#ifndef AGNI_SRC_BACKEND_X64_OBJECT_H_
#define AGNI_SRC_BACKEND_X64_OBJECT_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux::x64 {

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
  int32_t section_target =
      -1;  // >= 0: target section symbol directly (ELF DWARF)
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
      0;  // 1-based COFF section index for IMAGE_COMDAT_SELECT_ASSOCIATIVE
  uint8_t coff_comdat_select =
      0;  // 0 = default (ANY if is_comdat), 1 = NODUPLICATES, 2 = ANY
  std::vector<uint8_t> data;
  uint32_t bss_size = 0;
  std::vector<ObjReloc> relocs;
};

// The sink appends sections and symbols in emission order. Both writers
// preserve that order and resolve symbolic relocations only at serialization.
struct ObjBuilder {
  std::vector<ObjSection> sections;
  std::vector<ObjSymbolDef> symbols;
  std::unordered_map<std::string, size_t> defined_by_name;

  uint32_t AddSection(std::string name, ObjSectionKind kind, uint32_t align,
                      bool is_comdat = false, std::string comdat_sym = {},
                      uint32_t assoc_sec_1based = 0,
                      uint8_t coff_comdat_sel = 0) {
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

  [[nodiscard]] std::expected<void, std::string> AddSymbol(
      std::string name, uint32_t section, uint32_t offset, uint32_t size,
      ObjLinkage linkage, bool is_function) {
    if (defined_by_name.contains(name)) {
      return std::unexpected("duplicate symbol definition: " + name);
    }
    defined_by_name.emplace(name, symbols.size());
    symbols.push_back(ObjSymbolDef{std::move(name), section, offset, size,
                                   linkage, is_function});
    return {};
  }

  [[nodiscard]] std::expected<std::string, std::string> EmitCoff(
      bool force_bigobj = false) const;
  [[nodiscard]] std::expected<std::string, std::string> EmitElf64() const;
};

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_OBJECT_H_

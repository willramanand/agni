#include "link/WindowsCtor.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace Agni {

namespace link_internal {
// Synthesizes a minimal deterministic Win64 COFF object whose `.CRT$XCU`
// constructor tail-jumps to `crux_rt_mark_executable()`. Linked ONLY into
// `dev-deps-<key32>.dll` (which is exclusively used by executable builds, never
// `--lib shared` DLLs), guaranteeing `crux_rt_is_executable() == 1` before
// `main()` even when the program does not import `std::crash` /
// `std::os::signal`.
std::string MakeWindowsMarkExecutableCtorObj() {
  auto push_le16 = [](std::string& s, std::uint16_t v) {
    s.push_back(static_cast<char>(v & 0xFFU));
    s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
  };
  auto push_le32 = [](std::string& s, std::uint32_t v) {
    s.push_back(static_cast<char>(v & 0xFFU));
    s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    s.push_back(static_cast<char>((v >> 16U) & 0xFFU));
    s.push_back(static_cast<char>((v >> 24U) & 0xFFU));
  };

  std::string strtab(4, '\0');
  auto add_str = [&](std::string_view name) -> std::uint32_t {
    const auto off = static_cast<std::uint32_t>(strtab.size());
    strtab.append(name.data(), name.size());
    strtab.push_back('\0');
    return off;
  };
  const std::uint32_t sym0_off = add_str("crux_rt_mark_executable");
  const std::uint32_t sym1_off = add_str("crux_dev_deps_mark_exe_fn");
  const std::uint32_t sym2_off = add_str("crux_dev_deps_mark_exe_ctor");
  const auto str_sz = static_cast<std::uint32_t>(strtab.size());
  strtab[0] = static_cast<char>(str_sz & 0xFFU);
  strtab[1] = static_cast<char>((str_sz >> 8U) & 0xFFU);
  strtab[2] = static_cast<char>((str_sz >> 16U) & 0xFFU);
  strtab[3] = static_cast<char>((str_sz >> 24U) & 0xFFU);

  constexpr std::uint32_t kTextOff = 20U + 2U * 40U;      // 100
  constexpr std::uint32_t kTextRelocOff = kTextOff + 5U;  // 105
  constexpr std::uint32_t kCrtOff = kTextRelocOff + 10U;  // 115
  constexpr std::uint32_t kCrtRelocOff = kCrtOff + 8U;    // 123
  constexpr std::uint32_t kSymOff = kCrtRelocOff + 10U;   // 133

  std::string obj;
  obj.reserve(kSymOff + 3U * 18U + strtab.size());
  // COFF header (20 bytes)
  push_le16(obj, 0x8664U);  // IMAGE_FILE_MACHINE_AMD64
  push_le16(obj, 2U);       // NumberOfSections
  push_le32(obj, 0U);       // TimeDateStamp
  push_le32(obj, kSymOff);  // PointerToSymbolTable
  push_le32(obj, 3U);       // NumberOfSymbols
  push_le16(obj, 0U);       // SizeOfOptionalHeader
  push_le16(obj, 0U);       // Characteristics

  // Section 1: .text (40 bytes)
  obj.append(".text\0\0\0", 8);
  push_le32(obj, 0U);             // VirtualSize
  push_le32(obj, 0U);             // VirtualAddress
  push_le32(obj, 5U);             // SizeOfRawData
  push_le32(obj, kTextOff);       // PointerToRawData
  push_le32(obj, kTextRelocOff);  // PointerToRelocations
  push_le32(obj, 0U);             // PointerToLinenumbers
  push_le16(obj, 1U);             // NumberOfRelocations
  push_le16(obj, 0U);             // NumberOfLinenumbers
  push_le32(obj,
            0x60500020U);  // CNT_CODE | ALIGN_16BYTES | MEM_EXECUTE | MEM_READ

  // Section 2: .CRT$XCU (40 bytes)
  obj.append(".CRT$XCU", 8);
  push_le32(obj, 0U);            // VirtualSize
  push_le32(obj, 0U);            // VirtualAddress
  push_le32(obj, 8U);            // SizeOfRawData
  push_le32(obj, kCrtOff);       // PointerToRawData
  push_le32(obj, kCrtRelocOff);  // PointerToRelocations
  push_le32(obj, 0U);            // PointerToLinenumbers
  push_le16(obj, 1U);            // NumberOfRelocations
  push_le16(obj, 0U);            // NumberOfLinenumbers
  push_le32(obj,
            0x40400040U);  // CNT_INITIALIZED_DATA | ALIGN_8BYTES | MEM_READ

  // .text payload: jmp rel32 (crux_rt_mark_executable)
  obj.push_back(static_cast<char>(0xE9U));
  push_le32(obj, 0U);
  // .text reloc: VirtualAddress=1, SymbolTableIndex=0,
  // Type=IMAGE_REL_AMD64_REL32 (4)
  push_le32(obj, 1U);
  push_le32(obj, 0U);
  push_le16(obj, 4U);

  // .CRT$XCU payload: 8-byte pointer slot
  push_le32(obj, 0U);
  push_le32(obj, 0U);
  // .CRT$XCU reloc: VirtualAddress=0, SymbolTableIndex=1,
  // Type=IMAGE_REL_AMD64_ADDR64 (1)
  push_le32(obj, 0U);
  push_le32(obj, 1U);
  push_le16(obj, 1U);

  // Symbol 0: extern crux_rt_mark_executable (undefined external)
  push_le32(obj, 0U);
  push_le32(obj, sym0_off);
  push_le32(obj, 0U);
  push_le16(obj, 0U);                    // IMAGE_SYM_UNDEFINED
  push_le16(obj, 0x20U);                 // function
  obj.push_back(static_cast<char>(2U));  // IMAGE_SYM_CLASS_EXTERNAL
  obj.push_back('\0');

  // Symbol 1: static crux_dev_deps_mark_exe_fn (.text + 0)
  push_le32(obj, 0U);
  push_le32(obj, sym1_off);
  push_le32(obj, 0U);
  push_le16(obj, 1U);                    // section 1 (.text)
  push_le16(obj, 0x20U);                 // function
  obj.push_back(static_cast<char>(3U));  // IMAGE_SYM_CLASS_STATIC
  obj.push_back('\0');

  // Symbol 2: extern crux_dev_deps_mark_exe_ctor (.CRT$XCU + 0)
  push_le32(obj, 0U);
  push_le32(obj, sym2_off);
  push_le32(obj, 0U);
  push_le16(obj, 2U);  // section 2 (.CRT$XCU)
  push_le16(obj, 0U);
  obj.push_back(static_cast<char>(2U));  // IMAGE_SYM_CLASS_EXTERNAL
  obj.push_back('\0');

  obj += strtab;
  return obj;
}
}  // namespace link_internal

}  // namespace Agni

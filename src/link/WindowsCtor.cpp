#include "link/WindowsCtor.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace Agni
{

namespace LinkInternal
{
// Synthesizes a minimal deterministic Win64 COFF object whose constructor
// section (`.CRT$XCU`, honored by both MSVC CRT and MinGW-w64 UCRT `_initterm`
// over `__xc_a..__xc_z` in LLD PE/COFF mode) tail-jumps to
// `agni_rt_mark_executable()`. Linked ONLY into `dev-deps-<key32>.dll` (which
// is exclusively used by executable builds, never `--lib shared` DLLs),
// guaranteeing `agni_rt_is_executable() == 1` before `main()` even when the
// program does not import `std::crash` / `std::os::signal`.
namespace
{
auto MakeCoffMarkExecutableCtorObj(std::string_view ctorSection) -> std::string
{
    const auto k_PushLe16 = [](std::string& s, std::uint16_t v)
    {
        const auto k_Uv = static_cast<std::uint32_t>(v);
        s.push_back(static_cast<char>(k_Uv & 0xFFU));
        s.push_back(static_cast<char>((k_Uv >> 8U) & 0xFFU));
    };
    const auto k_PushLe32 = [](std::string& s, std::uint32_t v)
    {
        s.push_back(static_cast<char>(v & 0xFFU));
        s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
        s.push_back(static_cast<char>((v >> 16U) & 0xFFU));
        s.push_back(static_cast<char>((v >> 24U) & 0xFFU));
    };

    std::string strtab(4, '\0');
    const auto k_AddStr = [&](std::string_view name) -> std::uint32_t
    {
        const auto k_Off = static_cast<std::uint32_t>(strtab.size());
        strtab.append(name.data(), name.size());
        strtab.push_back('\0');
        return k_Off;
    };
    const std::uint32_t k_Sym0Off = k_AddStr("agni_rt_mark_executable");
    const std::uint32_t k_Sym1Off = k_AddStr("agni_dev_deps_mark_exe_fn");
    const std::uint32_t k_Sym2Off = k_AddStr("agni_dev_deps_mark_exe_ctor");
    const auto k_StrSz = static_cast<std::uint32_t>(strtab.size());
    strtab[0] = static_cast<char>(k_StrSz & 0xFFU);
    strtab[1] = static_cast<char>((k_StrSz >> 8U) & 0xFFU);
    strtab[2] = static_cast<char>((k_StrSz >> 16U) & 0xFFU);
    strtab[3] = static_cast<char>((k_StrSz >> 24U) & 0xFFU);

    constexpr std::uint32_t k_TextOff = 20U + 2U * 40U;      // 100
    constexpr std::uint32_t k_TextRelocOff = k_TextOff + 5U; // 105
    constexpr std::uint32_t k_CrtOff = k_TextRelocOff + 10U; // 115
    constexpr std::uint32_t k_CrtRelocOff = k_CrtOff + 8U;   // 123
    constexpr std::uint32_t k_SymOff = k_CrtRelocOff + 10U;  // 133

    std::string obj;
    obj.reserve(k_SymOff + 3U * 18U + strtab.size());
    // COFF header (20 bytes)
    k_PushLe16(obj, 0x8664U);  // IMAGE_FILE_MACHINE_AMD64
    k_PushLe16(obj, 2U);       // NumberOfSections
    k_PushLe32(obj, 0U);       // TimeDateStamp
    k_PushLe32(obj, k_SymOff); // PointerToSymbolTable
    k_PushLe32(obj, 3U);       // NumberOfSymbols
    k_PushLe16(obj, 0U);       // SizeOfOptionalHeader
    k_PushLe16(obj, 0U);       // Characteristics

    // Section 1: .text (40 bytes)
    obj.append(".text\0\0\0", 8);
    k_PushLe32(obj, 0U);             // VirtualSize
    k_PushLe32(obj, 0U);             // VirtualAddress
    k_PushLe32(obj, 5U);             // SizeOfRawData
    k_PushLe32(obj, k_TextOff);      // PointerToRawData
    k_PushLe32(obj, k_TextRelocOff); // PointerToRelocations
    k_PushLe32(obj, 0U);             // PointerToLinenumbers
    k_PushLe16(obj, 1U);             // NumberOfRelocations
    k_PushLe16(obj, 0U);             // NumberOfLinenumbers
    k_PushLe32(obj,
               0x60500020U); // CNT_CODE | ALIGN_16BYTES | MEM_EXECUTE | MEM_READ

    // Section 2: ctor section padded to 8 bytes (40 bytes)
    std::string secName(8, '\0');
    const std::size_t k_Copy = ctorSection.size() < 8U ? ctorSection.size() : 8U;
    secName.replace(0, k_Copy, ctorSection.substr(0, k_Copy));
    obj.append(secName.data(), 8);
    k_PushLe32(obj, 0U);            // VirtualSize
    k_PushLe32(obj, 0U);            // VirtualAddress
    k_PushLe32(obj, 8U);            // SizeOfRawData
    k_PushLe32(obj, k_CrtOff);      // PointerToRawData
    k_PushLe32(obj, k_CrtRelocOff); // PointerToRelocations
    k_PushLe32(obj, 0U);            // PointerToLinenumbers
    k_PushLe16(obj, 1U);            // NumberOfRelocations
    k_PushLe16(obj, 0U);            // NumberOfLinenumbers
    k_PushLe32(obj,
               0x40400040U); // CNT_INITIALIZED_DATA | ALIGN_8BYTES | MEM_READ

    // .text payload: jmp rel32 (agni_rt_mark_executable)
    obj.push_back(static_cast<char>(0xE9U));
    k_PushLe32(obj, 0U);
    // .text reloc: VirtualAddress=1, SymbolTableIndex=0,
    // Type=IMAGE_REL_AMD64_REL32 (4)
    k_PushLe32(obj, 1U);
    k_PushLe32(obj, 0U);
    k_PushLe16(obj, 4U);

    // Ctor payload: 8-byte pointer slot
    k_PushLe32(obj, 0U);
    k_PushLe32(obj, 0U);
    // Ctor reloc: VirtualAddress=0, SymbolTableIndex=1,
    // Type=IMAGE_REL_AMD64_ADDR64 (1)
    k_PushLe32(obj, 0U);
    k_PushLe32(obj, 1U);
    k_PushLe16(obj, 1U);

    // Symbol 0: extern agni_rt_mark_executable (undefined external)
    k_PushLe32(obj, 0U);
    k_PushLe32(obj, k_Sym0Off);
    k_PushLe32(obj, 0U);
    k_PushLe16(obj, 0U);                  // IMAGE_SYM_UNDEFINED
    k_PushLe16(obj, 0x20U);               // function
    obj.push_back(static_cast<char>(2U)); // IMAGE_SYM_CLASS_EXTERNAL
    obj.push_back('\0');

    // Symbol 1: static agni_dev_deps_mark_exe_fn (.text + 0)
    k_PushLe32(obj, 0U);
    k_PushLe32(obj, k_Sym1Off);
    k_PushLe32(obj, 0U);
    k_PushLe16(obj, 1U);                  // section 1 (.text)
    k_PushLe16(obj, 0x20U);               // function
    obj.push_back(static_cast<char>(3U)); // IMAGE_SYM_CLASS_STATIC
    obj.push_back('\0');

    // Symbol 2: extern agni_dev_deps_mark_exe_ctor (section 2 + 0)
    k_PushLe32(obj, 0U);
    k_PushLe32(obj, k_Sym2Off);
    k_PushLe32(obj, 0U);
    k_PushLe16(obj, 2U); // section 2 (ctor section)
    k_PushLe16(obj, 0U);
    obj.push_back(static_cast<char>(2U)); // IMAGE_SYM_CLASS_EXTERNAL
    obj.push_back('\0');

    obj += strtab;
    return obj;
}
} // namespace

auto MakeWindowsMarkExecutableCtorObj() -> std::string
{
    return MakeCoffMarkExecutableCtorObj(".CRT$XCU");
}
} // namespace LinkInternal

} // namespace Agni

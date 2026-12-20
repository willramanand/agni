#pragma once

#include <string>

namespace Agni::X64
{

// The object and hash suites use these deterministic COFF and ELF fixtures.
// They cover code, rodata, relocated rodata (.data.rel.ro), data, bss,
// COMDAT, GOT relocs, and a parallel PHI swap-cycle function.
struct FastObjTestResult
{
    std::string m_CoffBytes;
    std::string m_ElfBytes;
    bool m_PhiSwapStaged = false;
    std::string m_PhiSwapCoff;
    std::string m_PhiSwapElf;
    std::string m_PicVisElf;
    std::string m_DebugLinesCoff;
    std::string m_DebugLinesElf;
    std::string m_BigobjCoff;
    std::string m_ElfXindex;
};
auto FastX64SelftestObjects() -> FastObjTestResult;

} // namespace Agni::X64

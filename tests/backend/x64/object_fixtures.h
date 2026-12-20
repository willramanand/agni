#ifndef AGNI_TESTS_BACKEND_X64_OBJECT_FIXTURES_H_
#define AGNI_TESTS_BACKEND_X64_OBJECT_FIXTURES_H_

#include <string>

namespace crux::x64 {

// Build deterministic COFF and ELF64 fixtures for the object and hash suites
// objects with code, rodata, relocated rodata (.data.rel.ro), data, bss, COMDAT, GOT relocs,
// and a parallel PHI swap-cycle function.
struct FastObjTestResult {
    std::string coff_bytes;
    std::string elf_bytes;
    bool phi_swap_staged = false;
    std::string phi_swap_coff;
    std::string phi_swap_elf;
    std::string pic_vis_elf;
    std::string debug_lines_coff;
    std::string debug_lines_elf;
    std::string bigobj_coff;
    std::string elf_xindex;
};
FastObjTestResult FastX64SelftestObjects();

}  // namespace crux::x64

#endif  // AGNI_TESTS_BACKEND_X64_OBJECT_FIXTURES_H_

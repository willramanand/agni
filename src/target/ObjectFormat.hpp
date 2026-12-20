#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace Agni
{

// The object file format LLVM picks for a triple (llvm::Triple's default: apple
// / darwin / macos / ios -> Mach-O, windows / win32 / cygwin -> COFF,
// everything else ELF). Selects the per-function section scheme (6c D-C40); the
// C API has no getter for it.
enum class ObjectFormat
{
    Coff,
    Elf,
    MachO
};
inline auto ObjectFormatForTriple(std::string_view triple) -> ObjectFormat
{
    // arch-vendor-os[-env]: match whole components, so a vendor or env named e.g.
    // "windowsfoo" never counts.
    bool coff = false;
    bool machO = false;
    size_t start = 0;
    for (int index = 0; start <= triple.size(); ++index)
    {
        const size_t k_End = std::min(triple.find('-', start), triple.size());
        const std::string_view k_Part = triple.substr(start, k_End - start);
        if (index == 1 && k_Part == "apple")
        {
            machO = true;
        }
        if (index >= 2)
        {
            if (k_Part.starts_with("darwin") || k_Part.starts_with("macos") || k_Part.starts_with("ios") ||
                k_Part.starts_with("tvos") || k_Part.starts_with("watchos"))
            {
                machO = true;
            }
            else if (k_Part == "windows" || k_Part == "win32" || k_Part == "cygwin")
            {
                coff = true;
            }
            else if (k_Part == "elf")
            {
                return ObjectFormat::Elf; // llvm::Triple: an `-elf` env overrides the
                                          // OS default
            }
        }
        start = k_End + 1;
    }
    return machO ? ObjectFormat::MachO : coff ? ObjectFormat::Coff : ObjectFormat::Elf;
}

// Whether the object format of an LLVM `triple` has COMDATs: Mach-O
// (`arm64-apple-darwin`) has none, so a `linkonce_odr` definition there carries
// no `comdat` (ld64 keeps one weak_def copy).
inline auto TripleHasComdats(std::string_view triple) -> bool
{
    return ObjectFormatForTriple(triple) != ObjectFormat::MachO;
}

} // namespace Agni

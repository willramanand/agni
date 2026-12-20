#ifndef AGNI_SRC_TARGET_OBJECT_FORMAT_H_
#define AGNI_SRC_TARGET_OBJECT_FORMAT_H_

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace Agni {

// The object file format LLVM picks for a triple (llvm::Triple's default: apple
// / darwin / macos / ios -> Mach-O, windows / win32 / cygwin -> COFF,
// everything else ELF). Selects the per-function section scheme (6c D-C40); the
// C API has no getter for it.
enum class ObjectFormat { kCoff, kElf, kMachO };
inline ObjectFormat ObjectFormatForTriple(std::string_view triple) {
  // arch-vendor-os[-env]: match whole components, so a vendor or env named e.g.
  // "windowsfoo" never counts.
  bool coff = false;
  bool mach_o = false;
  size_t start = 0;
  for (int index = 0; start <= triple.size(); ++index) {
    const size_t end = std::min(triple.find('-', start), triple.size());
    const std::string_view part = triple.substr(start, end - start);
    if (index == 1 && part == "apple") {
      mach_o = true;
    }
    if (index >= 2) {
      if (part.starts_with("darwin") || part.starts_with("macos") ||
          part.starts_with("ios") || part.starts_with("tvos") ||
          part.starts_with("watchos")) {
        mach_o = true;
      } else if (part == "windows" || part == "win32" || part == "cygwin") {
        coff = true;
      } else if (part == "elf") {
        return ObjectFormat::kElf;  // llvm::Triple: an `-elf` env overrides the
                                    // OS default
      }
    }
    start = end + 1;
  }
  return mach_o ? ObjectFormat::kMachO
         : coff ? ObjectFormat::kCoff
                : ObjectFormat::kElf;
}

// Whether the object format of an LLVM `triple` has COMDATs: Mach-O
// (`arm64-apple-darwin`) has none, so a `linkonce_odr` definition there carries
// no `comdat` (ld64 keeps one weak_def copy).
inline bool TripleHasComdats(std::string_view triple) {
  return ObjectFormatForTriple(triple) != ObjectFormat::kMachO;
}

}  // namespace Agni

#endif  // AGNI_SRC_TARGET_OBJECT_FORMAT_H_

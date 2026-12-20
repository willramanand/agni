#pragma once

#include <string_view>

namespace Agni::x64 {

// Shared by the lowering check and the matching instruction encoder.
inline bool IsSupportedOverflowIntrinsic(std::string_view sym) {
  return sym.starts_with("llvm.sadd.with.overflow.i") ||
         sym.starts_with("llvm.uadd.with.overflow.i") ||
         sym.starts_with("llvm.ssub.with.overflow.i") ||
         sym.starts_with("llvm.usub.with.overflow.i") ||
         sym.starts_with("llvm.smul.with.overflow.i") ||
         sym.starts_with("llvm.umul.with.overflow.i");
}

}  // namespace Agni::x64

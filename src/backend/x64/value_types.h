#ifndef AGNI_SRC_BACKEND_X64_VALUE_TYPES_H_
#define AGNI_SRC_BACKEND_X64_VALUE_TYPES_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <utility>

#include "ir/builder.h"

namespace Agni::x64 {

// Supported scalar shapes, aggregate layout and literal representations.

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::IrTypes;

inline bool IsI128(IrType t) {
  return t->kind == IrTypeNode::Int && t->bits == 128;
}

inline bool IsScalarType(IrType t) {
  return t->kind == IrTypeNode::Int || t->kind == IrTypeNode::Ptr ||
         t->kind == IrTypeNode::Float || t->kind == IrTypeNode::Double;
}

inline bool IsFpType(IrType t) {
  return t->kind == IrTypeNode::Float || t->kind == IrTypeNode::Double;
}

[[nodiscard]] std::expected<void, std::string> CheckSupportedType(
    const IrTypes& types, IrType type, int depth = 0);
// Compute byte offset of physical member `member_index` in struct `struct_ty`.
[[nodiscard]] std::expected<uint64_t, std::string> PhysicalFieldOffset(
    const IrTypes& types, IrType struct_ty, size_t member_index);
// Strip leading `@` / `%` and optional outer quotes from LLVM-style spellings.
std::string Unsigiled(const std::string& spelled);
// Parse decimal integer string (signed or unsigned, up to 128 bits) into its
// low and high words.
[[nodiscard]] std::expected<std::pair<uint64_t, uint64_t>, std::string>
ParseDecimalU128(const std::string& digits, unsigned bits);
[[nodiscard]] std::expected<uint64_t, std::string> ParseFloatBits(
    IrType t, const std::string& hex);

}  // namespace Agni::x64

#endif  // AGNI_SRC_BACKEND_X64_VALUE_TYPES_H_

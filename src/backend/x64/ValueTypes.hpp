#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <utility>

#include "ir/Builder.hpp"

namespace Agni::X64
{

// Supported scalar shapes, aggregate layout and literal representations.

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::IrTypes;

inline auto IsI128(IrType t) -> bool
{
    return t->m_Kind == IrTypeNode::Kind::Int && t->m_Bits == 128;
}

inline auto IsScalarType(IrType t) -> bool
{
    return t->m_Kind == IrTypeNode::Kind::Int || t->m_Kind == IrTypeNode::Kind::Ptr ||
           t->m_Kind == IrTypeNode::Kind::Float || t->m_Kind == IrTypeNode::Kind::Double;
}

inline auto IsFpType(IrType t) -> bool
{
    return t->m_Kind == IrTypeNode::Kind::Float || t->m_Kind == IrTypeNode::Kind::Double;
}

[[nodiscard]]
auto CheckSupportedType(const IrTypes& types, IrType type, int depth = 0) -> std::expected<void, std::string>;
// Compute byte offset of physical member `member_index` in struct `struct_ty`.
[[nodiscard]]
auto PhysicalFieldOffset(const IrTypes& types, IrType structTy, size_t memberIndex)
    -> std::expected<uint64_t, std::string>;
// Strip leading `@` / `%` and optional outer quotes from LLVM-style spellings.
auto Unsigiled(const std::string& spelled) -> std::string;
// Parse decimal integer string (signed or unsigned, up to 128 bits) into its
// low and high words.
[[nodiscard]]
auto ParseDecimalU128(const std::string& digits, unsigned bits)
    -> std::expected<std::pair<uint64_t, uint64_t>, std::string>;
[[nodiscard]]
auto ParseFloatBits(IrType t, const std::string& hex) -> std::expected<uint64_t, std::string>;

} // namespace Agni::X64

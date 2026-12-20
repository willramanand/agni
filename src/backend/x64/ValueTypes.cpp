#include "backend/x64/ValueTypes.hpp"

#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

#include "backend/x64/Bytes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::IrTypes;

namespace
{
auto IsSupportedIntBits(unsigned bits) -> bool
{
    return bits == 1 || bits == 8 || bits == 16 || bits == 32 || bits == 64 || bits == 128;
}

} // namespace

// Strip leading `@` / `%` and optional outer quotes from LLVM-style spellings.
auto Unsigiled(const std::string& spelled) -> std::string
{
    std::string out = spelled.empty() ? spelled : spelled.substr(1);
    if (out.size() >= 2 && out.front() == '"' && out.back() == '"')
    {
        out = out.substr(1, out.size() - 2);
    }
    return out;
}

// Compute byte offset of physical member `member_index` in struct `struct_ty`.
auto PhysicalFieldOffset(const IrTypes& types, IrType structTy, size_t memberIndex)
    -> std::expected<uint64_t, std::string>
{
    const auto* body = types.Fields(structTy);
    if (!body || memberIndex >= body->size())
    {
        return std::unexpected("invalid struct field offset query");
    }
    uint64_t off = 0;
    for (size_t i = 0; i <= memberIndex; ++i)
    {
        const uint64_t k_A = types.Alignment((*body)[i]);
        off = RoundUpU64(off, k_A);
        if (i < memberIndex)
        {
            off += types.AllocSize((*body)[i]);
        }
    }
    return off;
}

// Check that a type contains no unsupported leaf types (f16, bf16, non-marker
// vectors, etc.).
auto CheckSupportedType(const IrTypes& types, IrType t, int depth) -> std::expected<void, std::string>
{
    if (depth > 64)
    {
        return std::unexpected("type nesting too deep");
    }
    switch (t->m_Kind)
    {
    case IrTypeNode::Kind::Void:
    case IrTypeNode::Kind::Ptr:
    case IrTypeNode::Kind::Float:
    case IrTypeNode::Kind::Double:
        return {};
    case IrTypeNode::Kind::Int:
        if (!IsSupportedIntBits(t->m_Bits))
        {
            return std::unexpected("unsupported integer width i" + std::to_string(t->m_Bits));
        }
        return {};
    case IrTypeNode::Kind::Half:
    case IrTypeNode::Kind::BFloat:
        return std::unexpected("f16/bf16 not supported in fast_x64");
    case IrTypeNode::Kind::Vector:
        return std::unexpected("SIMD/vector types not supported in fast_x64");
    case IrTypeNode::Kind::Array:
        if (IrTypes::IsAlignMarker(t))
        {
            return {};
        }
        return CheckSupportedType(types, t->m_Element, depth + 1);
    case IrTypeNode::Kind::Struct:
    {
        const auto* body = types.Fields(t);
        if (!body)
        {
            return std::unexpected("opaque struct without body");
        }
        for (const auto k_F : *body)
        {
            if (auto ok = CheckSupportedType(types, k_F, depth + 1); !ok)
            {
                return ok;
            }
        }
        return {};
    }
    }
    return std::unexpected("unknown IR type");
}

// Parse decimal integer string (signed or unsigned, up to 128 bits) -> {lo,
// hi}.
auto ParseDecimalU128(const std::string& digits, unsigned bits)
    -> std::expected<std::pair<uint64_t, uint64_t>, std::string>
{
    if (digits.empty() || !IsSupportedIntBits(bits))
    {
        return std::unexpected("unsupported integer constant");
    }
    size_t pos = 0;
    bool neg = false;
    if (digits[0] == '-')
    {
        neg = true;
        pos = 1;
        if (pos == digits.size())
        {
            return std::unexpected("malformed integer constant");
        }
    }
    uint64_t lo = 0;
    uint64_t hi = 0;
    for (; pos < digits.size(); ++pos)
    {
        const char k_C = digits[pos];
        if (k_C < '0' || k_C > '9')
        {
            return std::unexpected("malformed integer constant");
        }
        const uint64_t k_D = static_cast<uint64_t>(k_C - '0');
        const uint64_t k_LoHi32 = lo >> 32U;
        const uint64_t k_LoLo32 = lo & 0xFFFFFFFFULL;
        const uint64_t k_P0 = k_LoLo32 * 10ULL + k_D;
        const uint64_t k_P1 = k_LoHi32 * 10ULL + (k_P0 >> 32U);
        const uint64_t k_NewLo = (k_P1 << 32U) | (k_P0 & 0xFFFFFFFFULL);
        const uint64_t k_Carry = k_P1 >> 32U;
        if (hi > (std::numeric_limits<uint64_t>::max() - k_Carry) / 10ULL)
        {
            return std::unexpected("integer literal out of 128-bit range");
        }
        hi = hi * 10ULL + k_Carry;
        lo = k_NewLo;
    }
    if (neg)
    {
        lo = ~lo + 1ULL;
        hi = ~hi + (lo == 0ULL ? 1ULL : 0ULL);
    }
    if (bits < 64)
    {
        return std::pair<uint64_t, uint64_t>{lo & ((uint64_t{1} << bits) - 1ULL), 0ULL};
    }
    if (bits == 64)
    {
        return std::pair<uint64_t, uint64_t>{lo, 0ULL};
    }
    return std::pair<uint64_t, uint64_t>{lo, hi};
}

// Parse LLVM `0x<16 hex digits>` IEEE double bit pattern -> raw float or double
// bits.
auto ParseFloatBits(IrType t, const std::string& hex) -> std::expected<uint64_t, std::string>
{
    if (hex.size() != 18 || !hex.starts_with("0x"))
    {
        return std::unexpected("malformed floating constant: " + hex);
    }
    uint64_t bits64 = 0;
    const auto k_Res = std::from_chars(hex.data() + 2, hex.data() + hex.size(), bits64, 16);
    if (k_Res.ec != std::errc() || k_Res.ptr != hex.data() + hex.size())
    {
        return std::unexpected("malformed floating hex constant: " + hex);
    }
    if (t->m_Kind == IrTypeNode::Kind::Double)
    {
        return bits64;
    }
    if (t->m_Kind == IrTypeNode::Kind::Float)
    {
        const double k_D = std::bit_cast<double>(bits64);
        const float k_F = static_cast<float>(k_D);
        return static_cast<uint64_t>(std::bit_cast<uint32_t>(k_F));
    }
    return std::unexpected("unsupported floating constant type");
}

} // namespace Agni::X64

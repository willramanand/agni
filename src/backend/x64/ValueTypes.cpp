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

namespace Agni::x64 {

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::IrTypes;

namespace {
bool IsSupportedIntBits(unsigned bits) {
  return bits == 1 || bits == 8 || bits == 16 || bits == 32 || bits == 64 ||
         bits == 128;
}

}  // namespace

// Strip leading `@` / `%` and optional outer quotes from LLVM-style spellings.
std::string Unsigiled(const std::string& spelled) {
  std::string out = spelled.empty() ? spelled : spelled.substr(1);
  if (out.size() >= 2 && out.front() == '"' && out.back() == '"') {
    out = out.substr(1, out.size() - 2);
  }
  return out;
}

// Compute byte offset of physical member `member_index` in struct `struct_ty`.
std::expected<uint64_t, std::string> PhysicalFieldOffset(const IrTypes& types,
                                                        IrType struct_ty,
                                                        size_t member_index) {
  const auto* body = types.fields(struct_ty);
  if (!body || member_index >= body->size()) {
    return std::unexpected("invalid struct field offset query");
  }
  uint64_t off = 0;
  for (size_t i = 0; i <= member_index; ++i) {
    const uint64_t a = types.alignment((*body)[i]);
    off = RoundUpU64(off, a);
    if (i < member_index) {
      off += types.alloc_size((*body)[i]);
    }
  }
  return off;
}

// Check that a type contains no unsupported leaf types (f16, bf16, non-marker
// vectors, etc.).
std::expected<void, std::string> CheckSupportedType(const IrTypes& types,
                                                    IrType t, int depth) {
  if (depth > 64) {
    return std::unexpected("type nesting too deep");
  }
  switch (t->kind) {
    case IrTypeNode::Void:
    case IrTypeNode::Ptr:
    case IrTypeNode::Float:
    case IrTypeNode::Double:
      return {};
    case IrTypeNode::Int:
      if (!IsSupportedIntBits(t->bits)) {
        return std::unexpected("unsupported integer width i" +
                               std::to_string(t->bits));
      }
      return {};
    case IrTypeNode::Half:
    case IrTypeNode::BFloat:
      return std::unexpected("f16/bf16 not supported in fast_x64");
    case IrTypeNode::Vector:
      return std::unexpected("SIMD/vector types not supported in fast_x64");
    case IrTypeNode::Array:
      if (IrTypes::is_align_marker(t)) {
        return {};
      }
      return CheckSupportedType(types, t->element, depth + 1);
    case IrTypeNode::Struct: {
      const auto* body = types.fields(t);
      if (!body) {
        return std::unexpected("opaque struct without body");
      }
      for (const auto f : *body) {
        if (auto ok = CheckSupportedType(types, f, depth + 1); !ok) {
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
std::expected<std::pair<uint64_t, uint64_t>, std::string> ParseDecimalU128(
    const std::string& digits, unsigned bits) {
  if (digits.empty() || !IsSupportedIntBits(bits)) {
    return std::unexpected("unsupported integer constant");
  }
  size_t pos = 0;
  bool neg = false;
  if (digits[0] == '-') {
    neg = true;
    pos = 1;
    if (pos == digits.size()) {
      return std::unexpected("malformed integer constant");
    }
  }
  uint64_t lo = 0;
  uint64_t hi = 0;
  for (; pos < digits.size(); ++pos) {
    const char c = digits[pos];
    if (c < '0' || c > '9') {
      return std::unexpected("malformed integer constant");
    }
    const uint64_t d = static_cast<uint64_t>(c - '0');
    const uint64_t lo_hi32 = lo >> 32U;
    const uint64_t lo_lo32 = lo & 0xFFFFFFFFULL;
    const uint64_t p0 = lo_lo32 * 10ULL + d;
    const uint64_t p1 = lo_hi32 * 10ULL + (p0 >> 32U);
    const uint64_t new_lo = (p1 << 32U) | (p0 & 0xFFFFFFFFULL);
    const uint64_t carry = p1 >> 32U;
    if (hi > (std::numeric_limits<uint64_t>::max() - carry) / 10ULL) {
      return std::unexpected("integer literal out of 128-bit range");
    }
    hi = hi * 10ULL + carry;
    lo = new_lo;
  }
  if (neg) {
    lo = ~lo + 1ULL;
    hi = ~hi + (lo == 0ULL ? 1ULL : 0ULL);
  }
  if (bits < 64) {
    return std::pair<uint64_t, uint64_t>{lo & ((uint64_t{1} << bits) - 1ULL),
                                         0ULL};
  }
  if (bits == 64) {
    return std::pair<uint64_t, uint64_t>{lo, 0ULL};
  }
  return std::pair<uint64_t, uint64_t>{lo, hi};
}

// Parse LLVM `0x<16 hex digits>` IEEE double bit pattern -> raw float or double
// bits.
std::expected<uint64_t, std::string> ParseFloatBits(IrType t,
                                                    const std::string& hex) {
  if (hex.size() != 18 || hex.compare(0, 2, "0x") != 0) {
    return std::unexpected("malformed floating constant: " + hex);
  }
  uint64_t bits64 = 0;
  const auto res =
      std::from_chars(hex.data() + 2, hex.data() + hex.size(), bits64, 16);
  if (res.ec != std::errc() || res.ptr != hex.data() + hex.size()) {
    return std::unexpected("malformed floating hex constant: " + hex);
  }
  if (t->kind == IrTypeNode::Double) {
    return bits64;
  }
  if (t->kind == IrTypeNode::Float) {
    const double d = std::bit_cast<double>(bits64);
    const float f = static_cast<float>(d);
    return static_cast<uint64_t>(std::bit_cast<uint32_t>(f));
  }
  return std::unexpected("unsupported floating constant type");
}

}  // namespace Agni::x64

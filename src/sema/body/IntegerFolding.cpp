#include "sema/body/IntegerFolding.hpp"

#include <cstddef>
#include <optional>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

std::optional<Wide> FoldIntegerMethod(const Program& program, Source& source,
                                      std::string_view op, Wide v, Wide n,
                                      const Type& t, Span span) {
  using Bits = unsigned _BitInt(256);
  const int w = t.Bits();
  if (w <= 0) {
    return std::nullopt;  // int_method only admits integer types (bits > 0)
  }
  const Bits mask = (Bits{1} << w) - 1;
  const Bits x = static_cast<Bits>(v) & mask;
  const auto bit = [&](int i) { return ((x >> i) & 1) != 0; };
  const auto signed_back = [&](Bits r) -> Wide {
    r &= mask;
    return t.SignedInt() && ((r >> (w - 1)) & 1)
               ? static_cast<Wide>(r) - (Wide{1} << w)
               : static_cast<Wide>(r);
  };
  const auto swapped = [&] {
    Bits r = 0;
    for (int i = 0; i < w / 8; ++i) {
      r |= ((x >> (8 * i)) & 0xff) << (w - 8 - 8 * i);
    }
    return r;
  };
  int ones = 0;
  for (int i = 0; i < w; ++i) {
    ones += bit(i) ? 1 : 0;
  }
  if (op == "count_ones" || op == "count_zeros") {
    return Wide{op == "count_ones" ? ones : w - ones};
  }
  if (op == "leading_zeros" || op == "trailing_zeros") {
    int zeros = 0;
    while (zeros < w && !bit(op == "leading_zeros" ? w - 1 - zeros : zeros)) {
      ++zeros;
    }
    return Wide{zeros};
  }
  if (op == "rotate_left" || op == "rotate_right") {
    const int k = static_cast<int>(static_cast<Bits>(n) % static_cast<Bits>(w));
    const int left = op == "rotate_left" ? k : (w - k) % w;
    return signed_back(left == 0 ? x : (x << left) | (x >> (w - left)));
  }
  if (op == "swap_bytes" || op == "to_be" || op == "from_be") {
    return signed_back(swapped());
  }
  if (op == "to_le" || op == "from_le") {
    return v;  // little-endian targets only (history.md#simd Lane semantics)
  }
  if (op == "reverse_bits") {
    Bits r = 0;
    for (int i = 0; i < w; ++i) {
      r |= static_cast<Bits>(bit(i) ? 1 : 0) << (w - 1 - i);
    }
    return signed_back(r);
  }
  if (op == "is_power_of_two") {
    return Wide{ones == 1 ? 1 : 0};
  }
  if (op == "next_power_of_two") {
    Bits p = 1;
    while (p < x) {
      p <<= 1;
    }
    if (p > mask) {
      RecordThreadStop(
          source, "E0501",
          "invalid constant arithmetic: next_power_of_two overflows " +
              DisplayDiagnosticType(program, t),
          span);
      return std::nullopt;
    }
    return static_cast<Wide>(p);
  }
  return std::nullopt;
}

std::optional<Wide> FoldIntegerBytes(std::string_view op, const Expr& bytes,
                                     const Type& t) {
  using Bits = unsigned _BitInt(256);
  const int w = t.Bits();
  if (w <= 0 || bytes.m_Args.size() != static_cast<size_t>(w / 8)) {
    return std::nullopt;
  }
  Bits r = 0;
  const bool big = op == "from_be_bytes";
  for (size_t i = 0; i < bytes.m_Args.size(); ++i) {
    const auto& b = bytes.m_Args[big ? bytes.m_Args.size() - 1 - i : i];
    if (!b || !b->m_Constant) {
      return std::nullopt;
    }
    r |= (static_cast<Bits>(*b->m_Constant) & 0xff) << (8 * i);
  }
  return t.SignedInt() && ((r >> (w - 1)) & 1)
             ? static_cast<Wide>(r) - (Wide{1} << w)
             : static_cast<Wide>(r);
}

}  // namespace Agni

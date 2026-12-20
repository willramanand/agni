#include "model/WideConstant.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>

#include "model/Type.hpp"

namespace Agni {

namespace {
[[noreturn]] void fail_non_integer_range() noexcept {
  std::fputs("internal error: integer range queried for a non-integer type\n",
             stderr);
  std::fflush(stderr);
  std::abort();
}
}  // namespace

Wide minimum(const Type& t) {
  int bits = t.bits();
  if (bits < 1 || bits > 128 || (!t.integer() && t.name != "bool")) {
    fail_non_integer_range();
  }
  return t.signed_int() ? -(Wide{1} << (bits - 1)) : 0;
}
Wide maximum(const Type& t) {
  int bits = t.bits();
  if (bits < 1 || bits > 128 || (!t.integer() && t.name != "bool")) {
    fail_non_integer_range();
  }
  return (Wide{1} << (bits - (t.signed_int() ? 1 : 0))) - 1;
}
// |v| >= 2^128 - 2^103 rounds to +-inf as f32 (halfway past FLT_MAX). One
// threshold for the double path (round_floating) and the constant integer path
// (checker, D51).
const Wide& f32_overflow_integer() {
  static const Wide threshold = (Wide{1} << 128) - (Wide{1} << 103);
  return threshold;
}
namespace {
// H7.2: binary16 (precision 11, min normal exponent -14) and bfloat16 (8, -126)
// with their largest finite value (f16 65504, bf16 0x7F7F = 255 * 2^120).
struct HalfFormat {
  int precision;
  int min_exponent;
  double max;
};
std::optional<HalfFormat> half_format(const Type& type) {
  if (type.name == "f16") {
    return HalfFormat{11, -14, 65504.0};
  }
  if (type.name == "bf16") {
    return HalfFormat{8, -126, std::ldexp(255.0, 120)};
  }
  return std::nullopt;
}
// The spacing of the format's values around finite nonzero |v| (subnormals
// share the smallest one); every quantum is an exact double.
double half_quantum(double magnitude, const HalfFormat& format) {
  const int exponent = std::max(std::ilogb(magnitude), format.min_exponent);
  return std::ldexp(1.0, exponent - format.precision + 1);
}
}  // namespace
std::optional<double> half_max(const Type& type) {
  if (const auto format = half_format(type)) {
    return format->max;
  }
  return std::nullopt;
}
bool half_midpoint(double value, const Type& type) {
  const auto format = half_format(type);
  if (!format || !std::isfinite(value) || value == 0) {
    return false;
  }
  const double scaled =
      std::abs(value) / half_quantum(std::abs(value), *format);
  return scaled - std::floor(scaled) == 0.5;
}
double round_floating(double value, const Type& type) {
  if (const auto format = half_format(type)) {
    // One RNE rounding of the double (D-H7.5 / D900): the quotient by a power
    // of two is exact, nearbyint rounds ties to even, past max (incl. the tie
    // at max) is +-inf.
    if (!std::isfinite(value) || value == 0) {
      return value;
    }
    const double quantum = half_quantum(std::abs(value), *format);
    const double rounded = std::nearbyint(value / quantum) * quantum;
    return std::abs(rounded) > format->max
               ? std::copysign(std::numeric_limits<double>::infinity(), value)
               : rounded;
  }
  if (type.name != "f32") {
    return value;
  }
  if (std::isfinite(value) &&
      std::abs(value) > std::numeric_limits<float>::max()) {
    const double threshold = std::ldexp(1.0, 128) - std::ldexp(1.0, 103);
    double rounded = std::abs(value) >= threshold
                         ? std::numeric_limits<double>::infinity()
                         : std::numeric_limits<float>::max();
    return std::copysign(rounded, value);
  }
  return static_cast<double>(static_cast<float>(value));
}
double integer_to_floating(Wide value, const Type& type) {
  if (half_format(type)) {
    // D900: round to odd at 53 bits (sticky bit), exact as a double, then one
    // RNE rounding: 53 >= 8 + 2, so no double rounding even for 128-bit values.
    Wide magnitude = value < 0 ? -value : value;
    int shift = 0;
    while ((magnitude >> 53) != 0) {
      const bool sticky = (magnitude & 1) != 0;
      magnitude >>= 1;
      magnitude |= sticky ? 1 : 0;
      ++shift;
    }
    const double exact = std::ldexp(static_cast<double>(magnitude), shift);
    return round_floating(value < 0 ? -exact : exact, type);
  }
  return type.name == "f32" ? static_cast<double>(static_cast<float>(value))
                            : static_cast<double>(value);
}
// Casts truncate toward zero, then check: valid iff trunc(value) lies in [min,
// max]. min is 0 or -2^k and the bound past max is 2^value_bits, all exact
// doubles, so the compares are exact. Lowering's runtime check (Backend::cast)
// accepts exactly the same set.
bool floating_in_integer_range(double value, const Type& type) {
  if (!std::isfinite(value)) {
    return false;
  }
  const double truncated = std::trunc(value);
  const int value_bits = type.bits() - (type.signed_int() ? 1 : 0);
  return truncated >= static_cast<double>(minimum(type)) &&
         truncated < std::ldexp(1.0, value_bits);
}
std::string floating_bits(double value) {
  std::ostringstream out;
  out << "0x" << std::hex << std::uppercase << std::setw(16)
      << std::setfill('0') << std::bit_cast<uint64_t>(value);
  return out.str();
}

}  // namespace Agni

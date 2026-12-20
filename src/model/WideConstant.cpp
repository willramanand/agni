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

namespace Agni
{

namespace
{
[[noreturn]]
void FailNonIntegerRange() noexcept
{
    std::fputs("internal error: integer range queried for a non-integer type\n", stderr);
    std::fflush(stderr);
    std::abort();
}
} // namespace

auto Minimum(const Type& type) -> Wide
{
    const int k_Bits = type.Bits();
    if (k_Bits < 1 || k_Bits > 128 || (!type.Integer() && type.m_Name != "bool"))
    {
        FailNonIntegerRange();
    }
    using UnsignedWide = unsigned _BitInt(256);
    const auto k_Shift = static_cast<unsigned>(k_Bits - 1);
    return type.SignedInt() ? -static_cast<Wide>(UnsignedWide{1} << k_Shift) : Wide{0};
}
auto Maximum(const Type& type) -> Wide
{
    const int k_Bits = type.Bits();
    if (k_Bits < 1 || k_Bits > 128 || (!type.Integer() && type.m_Name != "bool"))
    {
        FailNonIntegerRange();
    }
    using UnsignedWide = unsigned _BitInt(256);
    const auto k_Shift = static_cast<unsigned>(k_Bits - (type.SignedInt() ? 1 : 0));
    return static_cast<Wide>(UnsignedWide{1} << k_Shift) - 1;
}
// |v| >= 2^128 - 2^103 rounds to +-inf as f32 (halfway past FLT_MAX). One
// threshold for the double path (round_floating) and the constant integer path
// (checker, D51).
auto F32OverflowInteger() -> const Wide&
{
    using UnsignedWide = unsigned _BitInt(256);
    static const Wide k_Threshold = static_cast<Wide>((UnsignedWide{1} << 128u) - (UnsignedWide{1} << 103u));
    return k_Threshold;
}
namespace
{
// H7.2: binary16 (precision 11, min normal exponent -14) and bfloat16 (8, -126)
// with their largest finite value (f16 65504, bf16 0x7F7F = 255 * 2^120).
struct HalfFormat
{
    int m_Precision;
    int m_MinExponent;
    double m_Max;
};
auto LookupHalfFormat(const Type& type) -> std::optional<HalfFormat>
{
    if (type.m_Name == "f16")
    {
        return HalfFormat{11, -14, 65504.0};
    }
    if (type.m_Name == "bf16")
    {
        return HalfFormat{8, -126, std::ldexp(255.0, 120)};
    }
    return std::nullopt;
}
// The spacing of the format's values around finite nonzero |v| (subnormals
// share the smallest one); every quantum is an exact double.
auto HalfQuantum(double magnitude, const HalfFormat& format) -> double
{
    const int k_Exponent = std::max(std::ilogb(magnitude), format.m_MinExponent);
    return std::ldexp(1.0, k_Exponent - format.m_Precision + 1);
}
} // namespace
auto HalfMax(const Type& type) -> std::optional<double>
{
    if (const auto k_Format = LookupHalfFormat(type))
    {
        return k_Format->m_Max;
    }
    return std::nullopt;
}
auto HalfMidpoint(double value, const Type& type) -> bool
{
    const auto k_Format = LookupHalfFormat(type);
    if (!k_Format || !std::isfinite(value) || value == 0)
    {
        return false;
    }
    const double k_Scaled = std::abs(value) / HalfQuantum(std::abs(value), *k_Format);
    return k_Scaled - std::floor(k_Scaled) == 0.5;
}
auto RoundFloating(double value, const Type& type) -> double
{
    if (const auto k_Format = LookupHalfFormat(type))
    {
        // One RNE rounding of the double (D-H7.5 / D900): the quotient by a power
        // of two is exact, nearbyint rounds ties to even, past max (incl. the tie
        // at max) is +-inf.
        if (!std::isfinite(value) || value == 0)
        {
            return value;
        }
        const double k_Quantum = HalfQuantum(std::abs(value), *k_Format);
        const double k_Rounded = std::nearbyint(value / k_Quantum) * k_Quantum;
        return std::abs(k_Rounded) > k_Format->m_Max ? std::copysign(std::numeric_limits<double>::infinity(), value)
                                                     : k_Rounded;
    }
    if (type.m_Name != "f32")
    {
        return value;
    }
    if (std::isfinite(value) && std::abs(value) > std::numeric_limits<float>::max())
    {
        const double k_Threshold = std::ldexp(1.0, 128) - std::ldexp(1.0, 103);
        const double k_Rounded = std::abs(value) >= k_Threshold ? std::numeric_limits<double>::infinity()
                                                                : std::numeric_limits<float>::max();
        return std::copysign(k_Rounded, value);
    }
    return static_cast<double>(static_cast<float>(value));
}
auto IntegerToFloating(Wide value, const Type& type) -> double
{
    if (LookupHalfFormat(type))
    {
        // D900: round to odd at 53 bits (sticky bit), exact as a double, then one
        // RNE rounding: 53 >= 8 + 2, so no double rounding even for 128-bit values.
        using UnsignedWide = unsigned _BitInt(256);
        UnsignedWide magnitude =
            value < 0 ? (UnsignedWide{0} - static_cast<UnsignedWide>(value)) : static_cast<UnsignedWide>(value);
        int shift = 0;
        while ((magnitude >> 53u) != 0)
        {
            const bool k_Sticky = (magnitude & UnsignedWide{1}) != 0;
            magnitude >>= 1u;
            magnitude |= k_Sticky ? UnsignedWide{1} : UnsignedWide{0};
            ++shift;
        }
        const double k_Exact = std::ldexp(static_cast<double>(magnitude), shift);
        return RoundFloating(value < 0 ? -k_Exact : k_Exact, type);
    }
    return type.m_Name == "f32" ? static_cast<double>(static_cast<float>(value)) : static_cast<double>(value);
}
// Casts truncate toward zero, then check: valid iff trunc(value) lies in [min,
// max]. min is 0 or -2^k and the bound past max is 2^value_bits, all exact
// doubles, so the compares are exact. Lowering's runtime check (Backend::cast)
// accepts exactly the same set.
auto FloatingInIntegerRange(double value, const Type& type) -> bool
{
    if (!std::isfinite(value))
    {
        return false;
    }
    const double k_Truncated = std::trunc(value);
    const int k_ValueBits = type.Bits() - (type.SignedInt() ? 1 : 0);
    return k_Truncated >= static_cast<double>(Minimum(type)) && k_Truncated < std::ldexp(1.0, k_ValueBits);
}
auto FloatingBits(double value) -> std::string
{
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase << std::setw(16) << std::setfill('0') << std::bit_cast<uint64_t>(value);
    return out.str();
}

} // namespace Agni

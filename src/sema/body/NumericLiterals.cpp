#include "sema/body/NumericLiterals.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// D-H7.5: the sign of (decimal literal `digits` - v), v >= 0 finite, compared
// exactly: both become significant digits + a decimal exponent (a double's
// decimal expansion is finite; 800 digits hold every one).
auto CompareDecimal(std::string_view digits, double v) -> int
{
    const auto k_Normal = [](std::string_view text)
    {
        const auto k_ExponentAt = text.find_first_of("eE");
        int64_t exponent = 0;
        if (k_ExponentAt != std::string_view::npos)
        {
            const auto k_Tail = text.substr(k_ExponentAt + 1);
            const bool k_Negative = !k_Tail.empty() && k_Tail[0] == '-';
            for (const char k_C : k_Tail)
            {
                if (k_C >= '0' && k_C <= '9')
                {
                    exponent = std::min<int64_t>(static_cast<int64_t>(uint64_t{1} << 40U), exponent * 10 + (k_C - '0'));
                }
            }
            exponent = k_Negative ? -exponent : exponent;
            text = text.substr(0, k_ExponentAt);
        }
        // value = 0.S * 10^(integer digits - leading zeros + exponent), S without
        // the leading / trailing zeros.
        std::string significant;
        int64_t integerDigits = 0;
        int64_t leading = 0;
        bool fraction = false;
        for (const char k_C : text)
        {
            if (k_C == '.')
            {
                fraction = true;
                continue;
            }
            integerDigits += fraction ? 0 : 1;
            if (significant.empty() && k_C == '0')
            {
                ++leading;
            }
            else
            {
                significant += k_C;
            }
        }
        while (!significant.empty() && significant.back() == '0')
        {
            significant.pop_back();
        }
        return std::pair{significant.empty() ? int64_t{0} : integerDigits - leading + exponent, significant};
    };
    std::array<char, 1100> buffer{};
    const auto k_Written =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), v, std::chars_format::scientific, 800);
    const std::string_view k_Exact(buffer.data(), static_cast<size_t>(k_Written.ptr - buffer.data()));
    // "d.ddd..e+XX": the point sits after the first digit.
    const auto [k_LeftExp, k_Left] = k_Normal(digits);
    auto [rightExp, right] = k_Normal(k_Exact);
    if (k_Left.empty() || right.empty())
    {
        return k_Left.empty() == right.empty() ? 0 : k_Left.empty() ? -1 : 1;
    }
    if (k_LeftExp != rightExp)
    {
        return k_LeftExp > rightExp ? 1 : -1;
    }
    const int k_Order = k_Left.compare(right);
    return k_Order == 0 ? 0 : k_Order > 0 ? 1 : -1;
}

} // namespace
auto IntegerLiteralValue(const Expr& e, const Type& t, bool negative, Source* report) -> std::optional<Wide>
{
    const auto k_Invalid = [&](std::string code, std::string message) -> std::optional<Wide>
    {
        if (report)
        {
            RecordThreadStop(*report, std::move(code), std::move(message), e.m_Span);
        }
        return std::nullopt;
    };
    const std::string& digits = e.m_Text;
    unsigned base = 10;
    size_t i = 0;
    if (digits.starts_with("0x"))
    {
        base = 16;
        i = 2;
    }
    else if (digits.starts_with("0b"))
    {
        base = 2;
        i = 2;
    }
    if (i == digits.size())
    {
        return k_Invalid("E0003", "integer literal requires digits");
    }
    const Wide k_Limit = negative ? -Minimum(t) : Maximum(t);
    Wide value = 0;
    bool previousDigit = false;
    for (; i < digits.size(); ++i)
    {
        const char k_C = digits[i];
        if (k_C == '_')
        {
            if (!previousDigit || i + 1 == digits.size())
            {
                return k_Invalid("E0003", "numeric separators must occur between digits");
            }
            previousDigit = false;
            continue;
        }
        const unsigned k_D = k_C >= '0' && k_C <= '9'   ? static_cast<unsigned>(k_C - '0')
                             : k_C >= 'a' && k_C <= 'f' ? static_cast<unsigned>(k_C - 'a' + 10)
                             : k_C >= 'A' && k_C <= 'F' ? static_cast<unsigned>(k_C - 'A' + 10)
                                                        : 99;
        if (k_D >= base)
        {
            return k_Invalid("E0003", "invalid digit in integer literal");
        }
        // P2 b2: no _BitInt(256) division per digit (4% of the 100k frontend);
        // value <= limit < 2^129, so the product cannot overflow Wide.
        if (value * base + static_cast<Wide>(k_D) > k_Limit)
        {
            return k_Invalid("E0501", "integer literal is outside the range of " + t.m_Name);
        }
        value = value * base + k_D;
        previousDigit = true;
    }
    return negative ? -value : value;
}

auto FloatingLiteralValue(const Program& program, const Expr& e, const Type& target, Source* report)
    -> std::optional<double>
{
    const auto k_Invalid = [&](std::string code, std::string message) -> std::optional<double>
    {
        if (report)
        {
            RecordThreadStop(*report, std::move(code), std::move(message), e.m_Span);
        }
        return std::nullopt;
    };
    if (e.m_Text.starts_with("0x") || e.m_Text.starts_with("0b"))
    {
        const bool k_Binary = e.m_Text.starts_with("0b");
        std::string digits;
        bool previous = false;
        for (size_t i = 2; i < e.m_Text.size(); ++i)
        {
            const char k_C = e.m_Text[i];
            if (k_C == '_')
            {
                if (!previous || i + 1 == e.m_Text.size())
                {
                    return k_Invalid("E0003", "numeric separators must occur between digits");
                }
                previous = false;
                continue;
            }
            const bool k_Valid =
                k_Binary ? (k_C == '0' || k_C == '1')
                         : ((k_C >= '0' && k_C <= '9') || (k_C >= 'a' && k_C <= 'f') || (k_C >= 'A' && k_C <= 'F'));
            if (!k_Valid)
            {
                return k_Invalid("E0003", "invalid integer literal digit");
            }
            digits += k_C;
            previous = true;
        }
        if (digits.empty())
        {
            return k_Invalid("E0003", "integer literal requires digits");
        }
        if (k_Binary)
        {
            std::string hex;
            for (size_t end = digits.size(); end > 0;)
            {
                const size_t k_Begin = end > 4 ? end - 4 : 0;
                unsigned value = 0;
                for (size_t i = k_Begin; i < end; ++i)
                {
                    value = value * 2 + static_cast<unsigned>(digits[i] - '0');
                }
                hex += "0123456789abcdef"[value];
                end = k_Begin;
            }
            std::reverse(hex.begin(), hex.end());
            digits = std::move(hex);
        }
        double value = 0;
        if (target.m_Name == "f32")
        {
            float rounded = 0;
            const auto k_Parsed =
                std::from_chars(digits.data(), digits.data() + digits.size(), rounded, std::chars_format::hex);
            if (k_Parsed.ec != std::errc{})
            {
                return k_Invalid("E0501", "integer literal is outside the floating destination range");
            }
            value = rounded;
        }
        else if (target.Half())
        {
            // Exact integer, then one rounding (D900): a double parse first would
            // round twice past 53 significant bits. 2^128 and above is inf in both
            // formats.
            const size_t k_First = digits.find_first_not_of('0');
            if (k_First != std::string::npos && digits.size() - k_First > 32)
            {
                return k_Invalid("E0501", "integer literal is outside the floating destination range");
            }
            Wide exact = 0;
            for (size_t i = k_First == std::string::npos ? digits.size() : k_First; i < digits.size(); ++i)
            {
                const char k_C = digits[i];
                const int k_Nibble =
                    k_C <= '9' ? k_C - '0' : static_cast<int>(static_cast<unsigned char>(k_C) | 0x20U) - 'a' + 10;
                exact = exact * 16 + k_Nibble;
            }
            value = IntegerToFloating(exact, target);
            if (std::isinf(value))
            {
                return k_Invalid("E0501", "integer literal is outside the floating destination range");
            }
        }
        else
        {
            const auto k_Parsed =
                std::from_chars(digits.data(), digits.data() + digits.size(), value, std::chars_format::hex);
            if (k_Parsed.ec != std::errc{})
            {
                return k_Invalid("E0501", "integer literal is outside the floating destination range");
            }
        }
        return value;
    }
    std::string digits;
    for (size_t i = 0; i < e.m_Text.size(); ++i)
    {
        if (e.m_Text[i] == '_')
        {
            if (i == 0 || i + 1 == e.m_Text.size() || e.m_Text[i - 1] < '0' || e.m_Text[i - 1] > '9' ||
                e.m_Text[i + 1] < '0' || e.m_Text[i + 1] > '9')
            {
                return k_Invalid("E0003", "numeric separators must occur between digits");
            }
        }
        else
        {
            digits += e.m_Text[i];
        }
    }
    double value = 0;
    const auto k_Parsed =
        std::from_chars(digits.data(), digits.data() + digits.size(), value, std::chars_format::general);
    if (k_Parsed.ptr != digits.data() + digits.size() || k_Parsed.ec == std::errc::invalid_argument)
    {
        return k_Invalid("E0003", "invalid floating literal");
    }
    if (k_Parsed.ec == std::errc::result_out_of_range)
    {
        // from_chars reports both underflow and overflow. IEEE underflow rounds to
        // zero.
        const auto k_ExponentAt = digits.find_first_of("eE");
        const auto k_Mantissa = digits.substr(0, k_ExponentAt);
        const auto k_Dot = k_Mantissa.find('.');
        const int64_t k_Before = static_cast<int64_t>(k_Dot == std::string::npos ? k_Mantissa.size() : k_Dot);
        int64_t leading = 0;
        int64_t exponent = 0;
        for (const char k_C : k_Mantissa)
        {
            if (k_C == '.')
            {
                continue;
            }
            if (k_C != '0')
            {
                break;
            }
            ++leading;
        }
        if (k_ExponentAt != std::string::npos)
        {
            size_t i = k_ExponentAt + 1;
            const bool k_Negative = digits[i] == '-';
            if (digits[i] == '-' || digits[i] == '+')
            {
                ++i;
            }
            for (; i < digits.size(); ++i)
            {
                exponent = std::min<int64_t>(int64_t{16} * 1024 * 1024, exponent * 10 + digits[i] - '0');
            }
            if (k_Negative)
            {
                exponent = -exponent;
            }
        }
        if (k_Before - leading - 1 + exponent >= 0)
        {
            return k_Invalid("E0501", "floating literal is out of range");
        }
        value = 0.0;
    }
    if (target.m_Name == "f32")
    {
        float rounded = 0;
        const auto k_Conversion =
            std::from_chars(digits.data(), digits.data() + digits.size(), rounded, std::chars_format::general);
        if (k_Conversion.ec == std::errc::result_out_of_range)
        {
            if (std::abs(value) > std::numeric_limits<float>::max())
            {
                return k_Invalid("E0501", "floating literal is out of range for f32");
            }
            value = RoundFloating(value, target);
        }
        else
        {
            value = rounded;
        }
    }
    if (target.Half())
    {
        // D-H7.5: one rounding of the decimal. The double only misleads when it
        // lands on a midpoint of the format the decimal is not exactly on: step
        // past it toward it.
        double nearest = value;
        if (HalfMidpoint(nearest, target))
        {
            const int k_Side = CompareDecimal(digits, std::abs(nearest));
            if (k_Side != 0)
            {
                nearest =
                    std::nextafter(nearest, (k_Side > 0) == (nearest > 0) ? std::numeric_limits<double>::infinity()
                                                                          : -std::numeric_limits<double>::infinity());
            }
        }
        const double k_Rounded = RoundFloating(nearest, target);
        if (std::isinf(k_Rounded) && std::isfinite(value))
        {
            return k_Invalid("E0501", "floating literal is out of range for " + DisplayDiagnosticType(program, target));
        }
        value = k_Rounded;
    }
    return value;
}

auto HasUntypedNumber(const E& e) -> bool
{
    if (e->m_Kind == Expr::Kind::Float || (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Number) ||
        e->m_Kind == Expr::Kind::Match)
    {
        return true;
    }
    if (e->m_Kind == Expr::Kind::Cast)
    {
        return false;
    }
    return std::ranges::any_of(e->m_Args,
                               [&](const E& a)
                               {
                                   return HasUntypedNumber(a);
                               });
}

} // namespace Agni

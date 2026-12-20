#include "sema/body/numeric_literals.h"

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

#include "diagnostic_render.hpp"
#include "model/arena.h"
#include "model/ast.h"
#include "model/program.h"
#include "model/type.h"
#include "model/wide_constant.h"
#include "source/source_file.h"

namespace crux {

namespace {
// D-H7.5: the sign of (decimal literal `digits` - v), v >= 0 finite, compared
// exactly: both become significant digits + a decimal exponent (a double's
// decimal expansion is finite; 800 digits hold every one).
int CompareDecimal(std::string_view digits, double v) {
  const auto normal = [](std::string_view text) {
    const auto exponent_at = text.find_first_of("eE");
    int64_t exponent = 0;
    if (exponent_at != std::string_view::npos) {
      const auto tail = text.substr(exponent_at + 1);
      const bool negative = !tail.empty() && tail[0] == '-';
      for (char c : tail) {
        if (c >= '0' && c <= '9') {
          exponent =
              std::min<int64_t>(int64_t{1} << 40, exponent * 10 + (c - '0'));
        }
      }
      exponent = negative ? -exponent : exponent;
      text = text.substr(0, exponent_at);
    }
    // value = 0.S * 10^(integer digits - leading zeros + exponent), S without
    // the leading / trailing zeros.
    std::string significant;
    int64_t integer_digits = 0, leading = 0;
    bool fraction = false;
    for (char c : text) {
      if (c == '.') {
        fraction = true;
        continue;
      }
      integer_digits += fraction ? 0 : 1;
      if (significant.empty() && c == '0') {
        ++leading;
      } else {
        significant += c;
      }
    }
    while (!significant.empty() && significant.back() == '0') {
      significant.pop_back();
    }
    return std::pair{
        significant.empty() ? int64_t{0} : integer_digits - leading + exponent,
        significant};
  };
  std::array<char, 1100> buffer{};
  const auto written =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), v,
                    std::chars_format::scientific, 800);
  std::string_view exact(buffer.data(),
                         static_cast<size_t>(written.ptr - buffer.data()));
  // "d.ddd..e+XX": the point sits after the first digit.
  const auto [left_exp, left] = normal(digits);
  auto [right_exp, right] = normal(exact);
  if (left.empty() || right.empty()) {
    return left.empty() == right.empty() ? 0 : left.empty() ? -1 : 1;
  }
  if (left_exp != right_exp) {
    return left_exp > right_exp ? 1 : -1;
  }
  const int order = left.compare(right);
  return order == 0 ? 0 : order > 0 ? 1 : -1;
}

}  // namespace
std::optional<Wide> IntegerLiteralValue(const Expr& e, const Type& t,
                                        bool negative, Source* report) {
  const auto invalid = [&](std::string code,
                           std::string message) -> std::optional<Wide> {
    if (report) {
      report->fail(std::move(code), std::move(message), e.span);
    }
    return std::nullopt;
  };
  const std::string& digits = e.text;
  unsigned base = 10;
  size_t i = 0;
  if (digits.starts_with("0x")) {
    base = 16;
    i = 2;
  } else if (digits.starts_with("0b")) {
    base = 2;
    i = 2;
  }
  if (i == digits.size()) {
    return invalid("E0003", "integer literal requires digits");
  }
  Wide limit = negative ? -minimum(t) : maximum(t), value = 0;
  bool previous_digit = false;
  for (; i < digits.size(); ++i) {
    char c = digits[i];
    if (c == '_') {
      if (!previous_digit || i + 1 == digits.size()) {
        return invalid("E0003", "numeric separators must occur between digits");
      }
      previous_digit = false;
      continue;
    }
    unsigned d = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                 : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
                 : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                        : 99;
    if (d >= base) {
      return invalid("E0003", "invalid digit in integer literal");
    }
    // P2 b2: no _BitInt(256) division per digit (4% of the 100k frontend);
    // value <= limit < 2^129, so the product cannot overflow Wide.
    if (value * base + static_cast<Wide>(d) > limit) {
      return invalid("E0501",
                     "integer literal is outside the range of " + t.name);
    }
    value = value * base + d;
    previous_digit = true;
  }
  return negative ? -value : value;
}

std::optional<double> FloatingLiteralValue(const Program& program,
                                           const Expr& e, const Type& target,
                                           Source* report) {
  const auto invalid = [&](std::string code,
                           std::string message) -> std::optional<double> {
    if (report) {
      report->fail(std::move(code), std::move(message), e.span);
    }
    return std::nullopt;
  };
  if (e.text.starts_with("0x") || e.text.starts_with("0b")) {
    bool binary = e.text.starts_with("0b");
    std::string digits;
    bool previous = false;
    for (size_t i = 2; i < e.text.size(); ++i) {
      char c = e.text[i];
      if (c == '_') {
        if (!previous || i + 1 == e.text.size()) {
          return invalid("E0003",
                         "numeric separators must occur between digits");
        }
        previous = false;
        continue;
      }
      bool valid = binary ? (c == '0' || c == '1')
                          : ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                             (c >= 'A' && c <= 'F'));
      if (!valid) {
        return invalid("E0003", "invalid integer literal digit");
      }
      digits += c;
      previous = true;
    }
    if (digits.empty()) {
      return invalid("E0003", "integer literal requires digits");
    }
    if (binary) {
      std::string hex;
      for (size_t end = digits.size(); end > 0;) {
        size_t begin = end > 4 ? end - 4 : 0;
        unsigned value = 0;
        for (size_t i = begin; i < end; ++i) {
          value = value * 2 + static_cast<unsigned>(digits[i] - '0');
        }
        hex += "0123456789abcdef"[value];
        end = begin;
      }
      std::reverse(hex.begin(), hex.end());
      digits = std::move(hex);
    }
    double value = 0;
    if (target.name == "f32") {
      float rounded = 0;
      auto parsed =
          std::from_chars(digits.data(), digits.data() + digits.size(), rounded,
                          std::chars_format::hex);
      if (parsed.ec != std::errc{}) {
        return invalid(
            "E0501",
            "integer literal is outside the floating destination range");
      }
      value = rounded;
    } else if (target.half()) {
      // Exact integer, then one rounding (D900): a double parse first would
      // round twice past 53 significant bits. 2^128 and above is inf in both
      // formats.
      size_t first = digits.find_first_not_of('0');
      if (first != std::string::npos && digits.size() - first > 32) {
        return invalid(
            "E0501",
            "integer literal is outside the floating destination range");
      }
      Wide exact = 0;
      for (size_t i = first == std::string::npos ? digits.size() : first;
           i < digits.size(); ++i) {
        const char c = digits[i];
        const int nibble = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
        exact = exact * 16 + nibble;
      }
      value = integer_to_floating(exact, target);
      if (std::isinf(value)) {
        return invalid(
            "E0501",
            "integer literal is outside the floating destination range");
      }
    } else {
      auto parsed =
          std::from_chars(digits.data(), digits.data() + digits.size(), value,
                          std::chars_format::hex);
      if (parsed.ec != std::errc{}) {
        return invalid(
            "E0501",
            "integer literal is outside the floating destination range");
      }
    }
    return value;
  }
  std::string digits;
  for (size_t i = 0; i < e.text.size(); ++i) {
    if (e.text[i] == '_') {
      if (i == 0 || i + 1 == e.text.size() || e.text[i - 1] < '0' ||
          e.text[i - 1] > '9' || e.text[i + 1] < '0' || e.text[i + 1] > '9') {
        return invalid("E0003", "numeric separators must occur between digits");
      }
    } else {
      digits += e.text[i];
    }
  }
  double value = 0;
  auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(),
                                value, std::chars_format::general);
  if (parsed.ptr != digits.data() + digits.size() ||
      parsed.ec == std::errc::invalid_argument) {
    return invalid("E0003", "invalid floating literal");
  }
  if (parsed.ec == std::errc::result_out_of_range) {
    // from_chars reports both underflow and overflow. IEEE underflow rounds to
    // zero.
    auto exponent_at = digits.find_first_of("eE");
    auto mantissa = digits.substr(0, exponent_at);
    auto dot = mantissa.find('.');
    int64_t before = static_cast<int64_t>(
                dot == std::string::npos ? mantissa.size() : dot),
            leading = 0, exponent = 0;
    for (char c : mantissa) {
      if (c == '.') {
        continue;
      }
      if (c != '0') {
        break;
      }
      ++leading;
    }
    if (exponent_at != std::string::npos) {
      size_t i = exponent_at + 1;
      bool negative = digits[i] == '-';
      if (digits[i] == '-' || digits[i] == '+') {
        ++i;
      }
      for (; i < digits.size(); ++i) {
        exponent = std::min<int64_t>(int64_t{16} * 1024 * 1024,
                                     exponent * 10 + digits[i] - '0');
      }
      if (negative) {
        exponent = -exponent;
      }
    }
    if (before - leading - 1 + exponent >= 0) {
      return invalid("E0501", "floating literal is out of range");
    }
    value = 0.0;
  }
  if (target.name == "f32") {
    float rounded = 0;
    auto conversion =
        std::from_chars(digits.data(), digits.data() + digits.size(), rounded,
                        std::chars_format::general);
    if (conversion.ec == std::errc::result_out_of_range) {
      if (std::abs(value) > std::numeric_limits<float>::max()) {
        return invalid("E0501", "floating literal is out of range for f32");
      }
      value = round_floating(value, target);
    } else {
      value = rounded;
    }
  }
  if (target.half()) {
    // D-H7.5: one rounding of the decimal. The double only misleads when it
    // lands on a midpoint of the format the decimal is not exactly on: step
    // past it toward it.
    double nearest = value;
    if (half_midpoint(nearest, target)) {
      const int side = CompareDecimal(digits, std::abs(nearest));
      if (side != 0) {
        nearest = std::nextafter(
            nearest, (side > 0) == (nearest > 0)
                         ? std::numeric_limits<double>::infinity()
                         : -std::numeric_limits<double>::infinity());
      }
    }
    const double rounded = round_floating(nearest, target);
    if (std::isinf(rounded) && std::isfinite(value)) {
      return invalid("E0501", "floating literal is out of range for " +
                                  display_diagnostic_type(program, target));
    }
    value = rounded;
  }
  return value;
}

bool HasUntypedNumber(const E& e) {
  if (e->kind == Expr::Float ||
      (e->kind == Expr::Integer && e->literal == Expr::Literal::Number) ||
      e->kind == Expr::Match) {
    return true;
  }
  if (e->kind == Expr::Cast) {
    return false;
  }
  return std::ranges::any_of(e->args,
                             [&](const E& a) { return HasUntypedNumber(a); });
}

std::string WideDecimal(Wide n) {
  if (n == 0) {
    return "0";
  }
  const bool negative = n < 0;
  std::string digits;
  for (; n != 0; n /= 10) {
    auto digit = static_cast<int>(n % 10);
    digits.push_back(static_cast<char>('0' + (digit < 0 ? -digit : digit)));
  }
  if (negative) {
    digits.push_back('-');
  }
  return {digits.rbegin(), digits.rend()};
}

}  // namespace crux

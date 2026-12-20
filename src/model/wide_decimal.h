#ifndef AGNI_SRC_MODEL_WIDE_DECIMAL_H_
#define AGNI_SRC_MODEL_WIDE_DECIMAL_H_

#include <string>

#include "model/wide_constant.h"

namespace Agni {

// Spell the signed remainder one digit at a time. Negating the full value
// would overflow for the lowest representable intermediate.
inline std::string WideDecimal(Wide n) {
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

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_WIDE_DECIMAL_H_

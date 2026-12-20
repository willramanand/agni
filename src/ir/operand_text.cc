#include "ir/operand_text.h"

#include <algorithm>
#include <string>

#include "model/wide_constant.h"

namespace crux::lowering {

std::string IntegerText(Wide n) {
  if (n == 0) {
    return "0";
  }
  bool negative = n < 0;
  if (negative) {
    n = -n;
  }
  std::string out;
  while (n) {
    out += static_cast<char>('0' + n % 10);
    n /= 10;
  }
  if (negative) {
    out += '-';
  }
  std::reverse(out.begin(), out.end());
  return out;
}
std::string SlotName(int id) { return "%s" + std::to_string(id); }

}  // namespace crux::lowering

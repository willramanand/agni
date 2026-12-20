#include "ir/operand_text.h"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>

#include "model/wide_constant.h"
#include "model/wide_decimal.h"

int main() try {
  const crux::Wide bit = 1;
  const auto minimum = -(bit << 127);
  const auto maximum = (bit << 128) - 1;
  if (crux::WideDecimal(minimum) !=
          "-170141183460469231731687303715884105728" ||
      crux::WideDecimal(maximum) != "340282366920938463463374607431768211455" ||
      crux::WideDecimal(0) != "0") {
    throw std::runtime_error("integer literal spelling changed");
  }
  if (crux::lowering::SlotName(17) != "%s17" ||
      crux::lowering::SlotName(0) != "%s0") {
    throw std::runtime_error("SSA slot spelling changed");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}

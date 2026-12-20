#include "ir/OperandText.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>

#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

int main() try {
  const Agni::Wide bit = 1;
  const auto minimum = -(bit << 127);
  const auto maximum = (bit << 128) - 1;
  if (Agni::WideDecimal(minimum) !=
          "-170141183460469231731687303715884105728" ||
      Agni::WideDecimal(maximum) != "340282366920938463463374607431768211455" ||
      Agni::WideDecimal(0) != "0") {
    throw std::runtime_error("integer literal spelling changed");
  }
  if (Agni::Lowering::SlotName(17) != "%s17" ||
      Agni::Lowering::SlotName(0) != "%s0") {
    throw std::runtime_error("SSA slot spelling changed");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}

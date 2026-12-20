#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>

#include "lowering/ir.hpp"
#include "model/wide_constant.h"

int main() try {
  const crux::Wide bit = 1;
  const auto minimum = -(bit << 127);
  const auto maximum = (bit << 128) - 1;
  if (crux::lowering::number(minimum) !=
          "-170141183460469231731687303715884105728" ||
      crux::lowering::number(maximum) !=
          "340282366920938463463374607431768211455" ||
      crux::lowering::number(0) != "0") {
    throw std::runtime_error("integer literal spelling changed");
  }
  if (crux::lowering::slot(17) != "%s17" || crux::lowering::slot(0) != "%s0") {
    throw std::runtime_error("SSA slot spelling changed");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}

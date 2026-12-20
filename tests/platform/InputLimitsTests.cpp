#include "platform/InputLimits.hpp"

#include <cstddef>
#include <cstdio>
#include <limits>
#include <string>

#include "platform/Environment.hpp"

namespace {

constexpr char kVariable[] = "AGNI_TEST_INPUT_LIMIT";

bool Check(const std::string& text, size_t ceiling, size_t expected) {
  if (!Agni::ProcessVariable(kVariable, text).Apply()) {
    std::fputs("Cannot set the input limit variable\n", stderr);
    return false;
  }
  const auto actual = Agni::ReadLoweredLimit(kVariable, ceiling);
  if (actual == expected) {
    return true;
  }
  std::fprintf(stderr, "Limit '%s' with ceiling %zu gave %zu, expected %zu\n",
               text.c_str(), ceiling, actual, expected);
  return false;
}

}  // namespace

int main() {
  constexpr auto kMax = std::numeric_limits<size_t>::max();
  std::string overflow = std::to_string(kMax);
  ++overflow.back();  // Unsigned size maxima end in 5 on supported platforms.
  if (!Agni::ProcessVariable(kVariable).Apply() ||
      Agni::ReadLoweredLimit(kVariable, 7) != 7) {
    return 1;
  }
  return Check("", 7, 7) && Check("0", 7, 0) && Check("005", 7, 5) &&
                 Check("-1", 7, 7) && Check("1x", 7, 7) && Check("8", 7, 7) &&
                 Check(std::to_string(kMax), kMax, kMax) &&
                 Check(overflow, kMax, kMax) &&
                 Check(std::string(128, '9'), kMax, kMax)
             ? 0
             : 1;
}

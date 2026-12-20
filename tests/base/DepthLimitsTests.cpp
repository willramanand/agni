#include "base/DepthLimits.hpp"

#include <cstddef>
#include <stdexcept>

#include "stack.hpp"

// Exercise the calling thread's own budget, including a lowered POSIX limit.
void CheckDepthLimits() {
  const auto budget = Agni::current_stack_budget();
  const auto limits = Agni::GetDepthLimits();
  constexpr std::size_t kKibibyte = 1024;
  if (limits.nesting != budget / (192 * kKibibyte) ||
      limits.expression != budget / (256 * kKibibyte) ||
      limits.type != budget / (64 * kKibibyte) ||
      limits.alias != budget / (64 * kKibibyte) ||
      limits.aggregate != budget / (16 * kKibibyte)) {
    throw std::runtime_error("per-thread depth limits changed");
  }
}

#ifndef AGNI_SRC_BASE_DEPTH_LIMITS_H_
#define AGNI_SRC_BASE_DEPTH_LIMITS_H_

#include <cstddef>

namespace Agni {

// Recursion guards, each "levels the deepest pass can take within the calling
// thread's stack". A level's worst measured cost (all passes, clang Debug
// builds; Windows for every kind, Linux for nesting / expression / type) times
// an 8x margin gives the per-level budgets in stack.cpp (five kinds, so all at
// their limits at once still fit); docs/history.md#fast-builds "Step 1c" has
// the measurements.
struct DepthLimits {
  std::size_t nesting;     // parser recursion: blocks, parentheses, prefix
                           // operators, type syntax
  std::size_t expression;  // expression tree depth, including flat
                           // left-associative chains
  std::size_t type;        // resolved type nesting, including expanded aliases
  std::size_t
      alias;  // type alias chain (an alias whose target names an alias ...)
  std::size_t aggregate;  // by-value struct / enum layout nesting
};
// Uses the current thread budget established by the stack owner.
DepthLimits GetDepthLimits();

}  // namespace Agni

#endif  // AGNI_SRC_BASE_DEPTH_LIMITS_H_

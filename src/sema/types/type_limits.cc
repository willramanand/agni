#include "sema/types/type_limits.h"

#include <cstddef>
#include <cstdint>
#include <string>

#include "base/DepthLimits.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni {

// Aliases make short source expand to large types, so resolved types are
// bounded: structural depth and ResolveType recursion (lazy alias chains nest
// resolutions) and alias chain length by stack-derived guards, and the text of
// distinct type names (which spell out the whole tree, e.g. doubling `type B =
// Result<A, A>` chains) by a budget relative to the program's source
// (Program::type_name_budget). Alias uses are interned and cost O(1). What this
// check (and, for a root recheck, the checks before it: D243) spent on distinct
// type names. Interning is per thread; a lookup on another thread (editor
// navigation) sees no spend.
size_t TypeNamesSpent(const Program& program) {
  const size_t now = interned_type_name_bytes();
  const size_t own = now >= program.type_name_bytes_start
                         ? now - program.type_name_bytes_start
                         : 0;
  return own > SIZE_MAX - program.type_name_bytes_prior
             ? SIZE_MAX
             : program.type_name_bytes_prior + own;
}
std::string TypeNestingMessage() {
  return "type nesting exceeds the compiler's stack-derived limit of " +
         std::to_string(GetDepthLimits().m_Type) +
         " levels, including expanded type aliases";
}

}  // namespace Agni

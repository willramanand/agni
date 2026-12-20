#include "sema/types/TypeLimits.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include "base/DepthLimits.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni
{

// Aliases make short source expand to large types, so resolved types are
// bounded: structural depth and ResolveType recursion (lazy alias chains nest
// resolutions) and alias chain length by stack-derived guards, and the text of
// distinct type names (which spell out the whole tree, e.g. doubling `type B =
// Result<A, A>` chains) by a budget relative to the program's source
// (Program::type_name_budget). Alias uses are interned and cost O(1). What this
// check (and, for a root recheck, the checks before it: D243) spent on distinct
// type names. Interning is per thread; a lookup on another thread (editor
// navigation) sees no spend.
auto TypeNamesSpent(const Program& program) -> size_t
{
    const size_t k_Now = InternedTypeNameBytes();
    const size_t k_Own = k_Now >= program.m_TypeNameBytesStart ? k_Now - program.m_TypeNameBytesStart : 0;
    return k_Own > SIZE_MAX - program.m_TypeNameBytesPrior ? SIZE_MAX : program.m_TypeNameBytesPrior + k_Own;
}
auto TypeNestingMessage() -> std::string
{
    return "type nesting exceeds the compiler's stack-derived limit of " + std::to_string(GetDepthLimits().m_Type) +
           " levels, including expanded type aliases";
}

} // namespace Agni

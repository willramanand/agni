#include "model/SurfaceHash.hpp"

#include <type_traits>

static_assert(std::is_aggregate_v<Agni::SplitSurfaceHash>);

namespace
{
constexpr Agni::SplitSurfaceHash k_Hashes{{1}, {2}, {3}, {4}};
static_assert(k_Hashes.m_Decl[0] == 1 && k_Hashes.m_Layout[0] == 2 && k_Hashes.m_BorrowExport[0] == 3 &&
              k_Hashes.m_InlineBody[0] == 4);
} // namespace

#include "platform/FileStat.hpp"

#include <type_traits>

static_assert(std::is_aggregate_v<Agni::FileStatMeta>);
static_assert(std::is_trivially_copyable_v<Agni::FileStatMeta>);

namespace
{
constexpr Agni::FileStatMeta k_Sample{1, 2, 3, 4, -5, -6};
static_assert(k_Sample.m_Dev == 1 && k_Sample.m_FileIdLo == 2 && k_Sample.m_FileIdHi == 3 && k_Sample.m_Size == 4);
static_assert(k_Sample.m_MtimeNs == -5 && k_Sample.m_CtimeNs == -6);
} // namespace
